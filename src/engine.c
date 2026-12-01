/*
 * Gapless streaming audio engine for Trimui Brick (Allwinner A133P / SDL2).
 *
 * A single decoder thread spawns `ffmpeg` as a subprocess per track, decoding
 * HTTP(S)/local audio into raw 44.1 kHz stereo S16LE PCM piped over stdout
 * into a fixed ring buffer. The SDL audio callback runs with SCHED_FIFO
 * real-time priority and drains the ring buffer continuously across track
 * boundaries using position marks so track transitions remain gapless.
 */
#define _GNU_SOURCE
#include "engine.h"
#include "http.h"

#include <SDL.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OUT_RATE    48000       /* Native ALSA PlaybackDmix rate on Trimui Brick (eliminates double resampling) */
#define RING_FRAMES (1 << 21)   /* 2097152 frames ~= 43.69 s stereo S16 @ 48 kHz (8 MB RAM) */
#define RING_WAKE_LOW (RING_FRAMES * 25 / 100) /* Hysteresis low watermark (~10.9 s -> ~32.8 s sleep bursts) */
#define MAXMARK     16
#define READ_FRAMES 4096        /* 4096 stereo frames = 16384 bytes */

#define STREAM_CACHE_DIR        "/tmp/kikoeru_stream"
#define STREAM_CACHE_PART       "/tmp/kikoeru_stream/fetch.part"
#define STREAM_POOL_MAX         12
#define STREAM_PREFETCH_LOOKAHEAD 3
#define STREAM_CACHE_RESERVE    (160ULL * 1024ULL * 1024ULL) /* Keep >=160 MB free RAM/tmpfs (swapless OOM guard) */
#define STREAM_CACHE_HARD_MIN   (128ULL * 1024ULL * 1024ULL) /* Live mid-download abort threshold */
#define STREAM_CACHE_MAX_CAP    (360ULL * 1024ULL * 1024ULL) /* Max pool cap */

typedef struct {
    int64_t frame;
    int     track_idx;
    int     work_id;
    int     api_track_index;
    double  dur;
    double  offset;
} Mark;

static int16_t ring[RING_FRAMES * 2];
static int64_t rd_pos;
static int64_t wr_pos;

static pthread_mutex_t mu       = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cv_space = PTHREAD_COND_INITIALIZER;
static pthread_cond_t  cv_cmd   = PTHREAD_COND_INITIALIZER;

/* Dedicated lock for active subprocess PID/FD; never nested with `mu`. */
static pthread_mutex_t proc_mu  = PTHREAD_MUTEX_INITIALIZER;
static pid_t           child_pid = -1;
static int             child_fd  = -1;

static EngineTrack *queue_tracks;
static int          queue_count;

static int    generation;
static int    quit;
static int    req_pending;
static int    req_idx;
static double req_seek;

static int  dec_idx;
static int  dec_finished;
static int  paused = 1;
static int  buffering;
static int  ended;
static char err_msg[128];

static Mark marks[MAXMARK];
static int  nmarks;
static Mark cur;
static int  cur_valid;

static SDL_AudioDeviceID dev;
static int               dev_paused;
static Uint32            pause_since_ms;
static pthread_t         dec_thr;
static int               thr_started;
static volatile float    vu_l;
static volatile float    vu_r;
static volatile int      vu_enabled = 1;
static volatile float    master_gain = 1.0f;
static RepeatMode        repeat_mode = REPEAT_NONE;

/* Dynamic memory-aware LRU cache pool in /tmp (tmpfs) for HTTP(S) tracks */
typedef struct {
    int      valid;
    int      pinned;
    uint32_t last_used;
    uint64_t size;
    char     url[1024];
    char     path[256];
} PoolEntry;

typedef struct {
    int  count;
    char urls[STREAM_PREFETCH_LOOKAHEAD][1024];
} PrefetchBatch;

typedef struct {
    uint64_t budget;
    uint64_t last_check_dl;
    int      total_checked;
} FetchGuard;

static pthread_mutex_t   cache_mu = PTHREAD_MUTEX_INITIALIZER;
static PoolEntry         pool[STREAM_POOL_MAX];
static uint64_t          pool_bytes;
static uint32_t          pool_clock;
static uint32_t          pool_file_seq;
static volatile int      cache_cancel;
static pthread_t         cache_thr;
static int               cache_thr_active;

static void ensure_audio_resumed(void) {
    pause_since_ms = 0;
    if (dev && dev_paused) {
        SDL_PauseAudioDevice(dev, 0);
        dev_paused = 0;
    }
}

static uint64_t read_mem_available_bytes(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    uint64_t avail_kb = 0, free_kb = 0, buf_kb = 0, cache_kb = 0;
    int has_avail = 0;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        unsigned long long v = 0;
        if (sscanf(line, "MemAvailable: %llu kB", &v) == 1) {
            avail_kb = (uint64_t)v;
            has_avail = 1;
            break;
        } else if (sscanf(line, "MemFree: %llu kB", &v) == 1) {
            free_kb = (uint64_t)v;
        } else if (sscanf(line, "Buffers: %llu kB", &v) == 1) {
            buf_kb = (uint64_t)v;
        } else if (sscanf(line, "Cached: %llu kB", &v) == 1) {
            cache_kb = (uint64_t)v;
        }
    }
    fclose(f);
    return (has_avail ? avail_kb : (free_kb + buf_kb + cache_kb)) * 1024ULL;
}

static uint64_t read_min_free_mem_tmpfs(void) {
    struct statvfs sv;
    if (statvfs("/tmp", &sv) != 0) return 0;
    uint64_t free_tmp = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    uint64_t free_mem = read_mem_available_bytes();
    if (free_mem == 0) return free_tmp;
    return (free_mem < free_tmp) ? free_mem : free_tmp;
}

/* Computes total safe cache pool budget (including currently cached pool_bytes) */
static uint64_t pool_compute_budget_locked(void) {
    uint64_t free_min = read_min_free_mem_tmpfs();
    uint64_t extra = (free_min > STREAM_CACHE_RESERVE) ? (free_min - STREAM_CACHE_RESERVE) : 0;
    uint64_t budget = pool_bytes + extra;
    if (budget > STREAM_CACHE_MAX_CAP) budget = STREAM_CACHE_MAX_CAP;
    return budget;
}

static int pool_evict_one_locked(void) {
    int victim = -1;
    uint32_t oldest = 0xFFFFFFFFu;
    for (int i = 0; i < STREAM_POOL_MAX; i++) {
        if (pool[i].valid && pool[i].pinned == 0 && pool[i].last_used < oldest) {
            oldest = pool[i].last_used;
            victim = i;
        }
    }
    if (victim < 0) return 0;
    unlink(pool[victim].path);
    if (pool_bytes >= pool[victim].size) pool_bytes -= pool[victim].size;
    else pool_bytes = 0;
    memset(&pool[victim], 0, sizeof(PoolEntry));
    return 1;
}

static int pool_make_room_locked(uint64_t need_bytes, uint64_t budget) {
    if (need_bytes > budget) return 0;
    while (pool_bytes + need_bytes > budget) {
        if (!pool_evict_one_locked()) return 0;
    }
    return 1;
}

static int pool_find_url_locked(const char *url) {
    for (int i = 0; i < STREAM_POOL_MAX; i++) {
        if (pool[i].valid && strcmp(pool[i].url, url) == 0) return i;
    }
    return -1;
}

static int cache_progress_cb(uint64_t downloaded, uint64_t total, void *ud) {
    FetchGuard *fg = (FetchGuard *)ud;
    if (cache_cancel || quit) return 1;

    if (total > 0 && !fg->total_checked) {
        fg->total_checked = 1;
        pthread_mutex_lock(&cache_mu);
        fg->budget = pool_compute_budget_locked();
        int ok = pool_make_room_locked(total, fg->budget);
        pthread_mutex_unlock(&cache_mu);
        if (!ok) return 1;
    }

    if (total == 0 && downloaded > fg->budget) return 1;

    /* Periodically (every 2 MB) verify live RAM/tmpfs never dips below hard OOM guard */
    if (downloaded - fg->last_check_dl >= (2ULL * 1024ULL * 1024ULL)) {
        fg->last_check_dl = downloaded;
        uint64_t free_min = read_min_free_mem_tmpfs();
        if (free_min < STREAM_CACHE_HARD_MIN) {
            pthread_mutex_lock(&cache_mu);
            while (read_min_free_mem_tmpfs() < STREAM_CACHE_HARD_MIN) {
                if (!pool_evict_one_locked()) break;
            }
            pthread_mutex_unlock(&cache_mu);
            if (read_min_free_mem_tmpfs() < STREAM_CACHE_HARD_MIN) {
                return 1;
            }
        }
    }
    return 0;
}

static void *cache_fetch_thread(void *arg) {
    PrefetchBatch *batch = (PrefetchBatch *)arg;
    mkdir(STREAM_CACHE_DIR, 0755);

    for (int bi = 0; bi < batch->count; bi++) {
        if (cache_cancel || quit) break;
        const char *url = batch->urls[bi];

        pthread_mutex_lock(&cache_mu);
        if (pool_find_url_locked(url) >= 0) {
            pthread_mutex_unlock(&cache_mu);
            continue;
        }
        uint64_t budget = pool_compute_budget_locked();
        pthread_mutex_unlock(&cache_mu);

        if (budget < (4ULL * 1024ULL * 1024ULL)) break;

        unlink(STREAM_CACHE_PART);
        FetchGuard fg;
        memset(&fg, 0, sizeof(fg));
        fg.budget = budget;

        int http_st = 0;
        char err[128] = "";
        int rc = http_download_file(url, NULL, STREAM_CACHE_PART,
                                    cache_progress_cb, &fg, &http_st, err, sizeof(err));

        if (rc != 0 || cache_cancel || quit) {
            unlink(STREAM_CACHE_PART);
            if (cache_cancel || quit) break;
            continue;
        }

        struct stat st;
        if (stat(STREAM_CACHE_PART, &st) != 0 || st.st_size <= 0) {
            unlink(STREAM_CACHE_PART);
            continue;
        }
        uint64_t fsz = (uint64_t)st.st_size;

        pthread_mutex_lock(&cache_mu);
        if (cache_cancel || quit || pool_find_url_locked(url) >= 0) {
            pthread_mutex_unlock(&cache_mu);
            unlink(STREAM_CACHE_PART);
            continue;
        }
        /* Find a free slot or evict LRU */
        int slot = -1;
        for (int i = 0; i < STREAM_POOL_MAX; i++) {
            if (!pool[i].valid) { slot = i; break; }
        }
        if (slot < 0 && pool_evict_one_locked()) {
            for (int i = 0; i < STREAM_POOL_MAX; i++) {
                if (!pool[i].valid) { slot = i; break; }
            }
        }
        if (slot < 0) {
            pthread_mutex_unlock(&cache_mu);
            unlink(STREAM_CACHE_PART);
            continue;
        }

        char dst[256];
        snprintf(dst, sizeof(dst), "%s/f_%u.dat", STREAM_CACHE_DIR, ++pool_file_seq);
        if (rename(STREAM_CACHE_PART, dst) == 0) {
            pool[slot].valid = 1;
            pool[slot].pinned = 0;
            pool[slot].last_used = ++pool_clock;
            pool[slot].size = fsz;
            snprintf(pool[slot].url, sizeof(pool[slot].url), "%s", url);
            snprintf(pool[slot].path, sizeof(pool[slot].path), "%s", dst);
            pool_bytes += fsz;
            fprintf(stderr, "[CACHE] cached %llu MB (pool=%llu MB / budget=%llu MB)\n",
                    (unsigned long long)(fsz / (1024ULL * 1024ULL)),
                    (unsigned long long)(pool_bytes / (1024ULL * 1024ULL)),
                    (unsigned long long)(fg.budget / (1024ULL * 1024ULL)));
        } else {
            unlink(STREAM_CACHE_PART);
        }
        pthread_mutex_unlock(&cache_mu);
    }

    free(batch);
    return NULL;
}

static void cache_stop_prefetch(void) {
    pthread_mutex_lock(&cache_mu);
    cache_cancel = 1;
    int active = cache_thr_active;
    pthread_t t = cache_thr;
    cache_thr_active = 0;
    pthread_mutex_unlock(&cache_mu);

    if (active) {
        pthread_join(t, NULL);
    }
    unlink(STREAM_CACHE_PART);
}

static void cache_cleanup_all(void) {
    cache_stop_prefetch();
    pthread_mutex_lock(&cache_mu);
    for (int i = 0; i < STREAM_POOL_MAX; i++) {
        if (pool[i].valid && pool[i].path[0]) {
            unlink(pool[i].path);
        }
    }
    memset(pool, 0, sizeof(pool));
    pool_bytes = 0;
    pool_clock = 0;
    cache_cancel = 0;
    pthread_mutex_unlock(&cache_mu);

    /* Wipe any orphan files from prior runs */
    DIR *d = opendir(STREAM_CACHE_DIR);
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char p[320];
            snprintf(p, sizeof(p), "%s/%s", STREAM_CACHE_DIR, de->d_name);
            unlink(p);
        }
        closedir(d);
    }
    rmdir(STREAM_CACHE_DIR);
}

static int cache_acquire_ready(const char *url, char *out_path, size_t out_sz) {
    if (!url || !url[0]) return -1;
    int slot = -1;
    pthread_mutex_lock(&cache_mu);
    int idx = pool_find_url_locked(url);
    if (idx >= 0 && access(pool[idx].path, R_OK) == 0) {
        pool[idx].pinned++;
        pool[idx].last_used = ++pool_clock;
        snprintf(out_path, out_sz, "%s", pool[idx].path);
        slot = idx;
    } else if (idx >= 0) {
        if (pool_bytes >= pool[idx].size) pool_bytes -= pool[idx].size;
        else pool_bytes = 0;
        memset(&pool[idx], 0, sizeof(PoolEntry));
    }
    pthread_mutex_unlock(&cache_mu);
    return slot;
}

static void cache_release_slot(int slot) {
    if (slot < 0 || slot >= STREAM_POOL_MAX) return;
    pthread_mutex_lock(&cache_mu);
    if (pool[slot].valid && pool[slot].pinned > 0) {
        pool[slot].pinned--;
    }
    pthread_mutex_unlock(&cache_mu);
}

static void cache_prefetch_upcoming(int cur_idx) {
    PrefetchBatch *batch = calloc(1, sizeof(PrefetchBatch));
    if (!batch) return;

    pthread_mutex_lock(&mu);
    if (queue_tracks && queue_count > 0 && !quit) {
        int cands[STREAM_PREFETCH_LOOKAHEAD];
        int nc = 0;
        if (repeat_mode == REPEAT_ONE) {
            cands[nc++] = cur_idx;
        } else {
            for (int k = 1; k <= STREAM_PREFETCH_LOOKAHEAD; k++) {
                int ni = cur_idx + k;
                if (ni >= queue_count) {
                    if (repeat_mode == REPEAT_ALL) ni = ni % queue_count;
                    else break;
                }
                int dup = 0;
                for (int j = 0; j < nc; j++) {
                    if (cands[j] == ni) { dup = 1; break; }
                }
                if (!dup) cands[nc++] = ni;
            }
        }
        for (int i = 0; i < nc && batch->count < STREAM_PREFETCH_LOOKAHEAD; i++) {
            const char *u = queue_tracks[cands[i]].stream_url;
            if (u && (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0)) {
                snprintf(batch->urls[batch->count], sizeof(batch->urls[0]), "%s", u);
                batch->count++;
            }
        }
    }
    pthread_mutex_unlock(&mu);

    if (batch->count == 0) {
        free(batch);
        return;
    }

    /* Check if all target URLs are already in the pool */
    pthread_mutex_lock(&cache_mu);
    int need_any = 0;
    for (int i = 0; i < batch->count; i++) {
        if (pool_find_url_locked(batch->urls[i]) < 0) {
            need_any = 1;
            break;
        }
    }
    if (!need_any) {
        pthread_mutex_unlock(&cache_mu);
        free(batch);
        return;
    }
    int need_join = cache_thr_active;
    pthread_t old_t = cache_thr;
    cache_cancel = 1;
    cache_thr_active = 0;
    pthread_mutex_unlock(&cache_mu);

    if (need_join) {
        pthread_join(old_t, NULL);
    }

    pthread_mutex_lock(&cache_mu);
    if (quit) {
        pthread_mutex_unlock(&cache_mu);
        free(batch);
        return;
    }
    cache_cancel = 0;
    if (pthread_create(&cache_thr, NULL, cache_fetch_thread, batch) == 0) {
        cache_thr_active = 1;
    } else {
        free(batch);
    }
    pthread_mutex_unlock(&cache_mu);
}

static const char *find_ffmpeg(void) {
    if (access("./bin/ffmpeg", X_OK) == 0) {
        return "./bin/ffmpeg";
    }
    if (access("/mnt/SDCARD/Apps/Vibe/bin/ffmpeg", X_OK) == 0) {
        return "/mnt/SDCARD/Apps/Vibe/bin/ffmpeg";
    }
    return "ffmpeg";
}

static void kill_child(void) {
    pthread_mutex_lock(&proc_mu);
    pid_t pid = child_pid;
    if (pid > 0) {
        kill(pid, SIGKILL);
    }
    pthread_mutex_unlock(&proc_mu);
}

static int is_aborted(int gen) {
    pthread_mutex_lock(&mu);
    int ab = (gen != generation || quit);
    pthread_mutex_unlock(&mu);
    return ab;
}

static void wait_space(int ms) { /* mu must be held */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&cv_space, &mu, &ts);
}

/* ---------- SDL audio callback ---------- */

static void audio_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    static int rt_done;
    if (!rt_done) {
        rt_done = 1;
        struct sched_param sp;
        memset(&sp, 0, sizeof(sp));
        sp.sched_priority = 20;
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp)) {}
    }

    int want = len / 4;
    int16_t *out = (int16_t *)stream;

    pthread_mutex_lock(&mu);
    int avail = (int)(wr_pos - rd_pos);
    int n = paused ? 0 : (avail < want ? avail : want);

    if (n > 0) {
        int idx = (int)(rd_pos & (RING_FRAMES - 1));
        int first = RING_FRAMES - idx;
        if (first > n) first = n;
        memcpy(out, &ring[idx * 2], (size_t)first * 4);
        if (n > first) {
            memcpy(out + first * 2, &ring[0], (size_t)(n - first) * 4);
        }
        rd_pos += n;
    }
    if (n < want) {
        memset(out + n * 2, 0, (size_t)(want - n) * 4);
        if (!paused && !dec_finished && avail == 0 && cur_valid) {
            buffering = 1;
        }
    }

    while (nmarks > 0 && marks[0].frame <= rd_pos) {
        cur = marks[0];
        cur_valid = 1;
        if (nmarks > 1) {
            memmove(&marks[0], &marks[1], (size_t)(nmarks - 1) * sizeof(Mark));
        }
        nmarks--;
    }

    if (dec_finished && !ended && nmarks == 0 && rd_pos >= wr_pos) {
        ended = 1;
        paused = 1;
        buffering = 0;
    }

    if (n > 0 && ((wr_pos - rd_pos) < RING_WAKE_LOW || buffering)) {
        pthread_cond_signal(&cv_space);
    }
    pthread_mutex_unlock(&mu);

    /* Apply master gain (for sleep timer smooth fade-out) & compute fast float VU outside `mu` */
    float g = master_gain;
    if (n > 0 && g < 0.999f) {
        if (g <= 0.001f) {
            memset(out, 0, (size_t)n * 4);
        } else {
            int samples = n * 2;
            for (int i = 0; i < samples; i++) {
                out[i] = (int16_t)((float)out[i] * g);
            }
        }
    }

    static float sm_l = 0.0f;
    static float sm_r = 0.0f;
    if (!vu_enabled) {
        sm_l = 0.0f;
        sm_r = 0.0f;
        vu_l = 0.0f;
        vu_r = 0.0f;
        return;
    }
    float tgt_l = 0.0f;
    float tgt_r = 0.0f;
    if (n > 0) {
        float sl = 0.0f, sr = 0.0f;
        const float inv = 1.0f / 32768.0f;
        for (int i = 0; i < n; i++) {
            float fl = (float)out[i * 2] * inv;
            float fr = (float)out[i * 2 + 1] * inv;
            sl += fl * fl;
            sr += fr * fr;
        }
        float rl = sqrtf(sl / (float)n);
        float rr = sqrtf(sr / (float)n);
        tgt_l = sqrtf(rl / 0.12f);
        tgt_r = sqrtf(rr / 0.12f);
        if (tgt_l > 1.0f) tgt_l = 1.0f;
        if (tgt_r > 1.0f) tgt_r = 1.0f;
    }
    sm_l = (tgt_l > sm_l) ? (sm_l * 0.25f + tgt_l * 0.75f) : (sm_l * 0.72f + tgt_l * 0.28f);
    sm_r = (tgt_r > sm_r) ? (sm_r * 0.25f + tgt_r * 0.75f) : (sm_r * 0.72f + tgt_r * 0.28f);
    if (sm_l < 0.002f) sm_l = 0.0f;
    if (sm_r < 0.002f) sm_r = 0.0f;
    vu_l = sm_l;
    vu_r = sm_r;
}

/* ---------- decoder helpers ---------- */

static int ring_write(int gen, const int16_t *s, int frames) {
    pthread_mutex_lock(&mu);
    while (frames > 0) {
        if (gen != generation || quit) {
            pthread_mutex_unlock(&mu);
            return 0;
        }
        int space = RING_FRAMES - (int)(wr_pos - rd_pos);
        if (space < frames) {
            /* Hysteresis sleep: once buffer is full, stay asleep until below low watermark (~3.8s)
             * so decoder/WiFi wake in coarse ~7s bursts instead of every 85ms! */
            while (gen == generation && !quit && (wr_pos - rd_pos) >= RING_WAKE_LOW) {
                wait_space(500);
            }
            continue;
        }
        int n = space < frames ? space : frames;
        int idx = (int)(wr_pos & (RING_FRAMES - 1));
        int first = RING_FRAMES - idx;
        if (first > n) first = n;
        memcpy(&ring[idx * 2], s, (size_t)first * 4);
        if (n > first) {
            memcpy(&ring[0], s + first * 2, (size_t)(n - first) * 4);
        }
        wr_pos += n;
        s += n * 2;
        frames -= n;
        buffering = 0;
    }
    pthread_mutex_unlock(&mu);
    return 1;
}

static int push_mark(int gen, int track_idx, const EngineTrack *tr, double offset) {
    pthread_mutex_lock(&mu);
    while (nmarks >= MAXMARK && gen == generation && !quit) {
        wait_space(200);
    }
    if (gen != generation || quit) {
        pthread_mutex_unlock(&mu);
        return 0;
    }
    marks[nmarks].frame = wr_pos;
    marks[nmarks].track_idx = track_idx;
    marks[nmarks].work_id = tr->work_id;
    marks[nmarks].api_track_index = tr->api_track_index;
    marks[nmarks].dur = tr->duration;
    marks[nmarks].offset = offset;
    nmarks++;
    pthread_mutex_unlock(&mu);
    return 1;
}

/*
 * Returns:
 *   1 = track decoded cleanly to EOF
 *   0 = aborted due to generation change or shutdown
 *  -1 = failed before any audio was decoded
 */
static int decode_track(int gen, int idx, double seek) {
    EngineTrack tr;
    pthread_mutex_lock(&mu);
    if (gen != generation || quit || !queue_tracks || idx < 0 || idx >= queue_count) {
        pthread_mutex_unlock(&mu);
        return 0;
    }
    tr = queue_tracks[idx];
    pthread_mutex_unlock(&mu);

    if (tr.stream_url[0] == '\0') {
        return -1;
    }

    char ff_path[256];
    snprintf(ff_path, sizeof(ff_path), "%s", find_ffmpeg());

    char url_buf[1024];
    snprintf(url_buf, sizeof(url_buf), "%s", tr.stream_url);

    /* Use /tmp LRU memory pool when available (zero WiFi + instant seek), pinning slot until ffmpeg exits */
    char cached_path[256];
    int pinned_slot = cache_acquire_ready(url_buf, cached_path, sizeof(cached_path));
    if (pinned_slot >= 0) {
        snprintf(url_buf, sizeof(url_buf), "%s", cached_path);
    }

    char seek_buf[32];
    char *argv[32];
    int argc = 0;
    int is_http = (strncmp(url_buf, "http://", 7) == 0 ||
                   strncmp(url_buf, "https://", 8) == 0);

    argv[argc++] = ff_path;
    argv[argc++] = "-hide_banner";
    argv[argc++] = "-loglevel";
    argv[argc++] = "error";
    if (is_http) {
        argv[argc++] = "-probesize";
        argv[argc++] = "65536";
        argv[argc++] = "-analyzeduration";
        argv[argc++] = "500000";
        argv[argc++] = "-reconnect";
        argv[argc++] = "1";
        argv[argc++] = "-reconnect_streamed";
        argv[argc++] = "1";
        argv[argc++] = "-reconnect_delay_max";
        argv[argc++] = "3";
    }
    if (seek > 0.01) {
        snprintf(seek_buf, sizeof(seek_buf), "%.3f", seek);
        argv[argc++] = "-ss";
        argv[argc++] = seek_buf;
    }
    argv[argc++] = "-i";
    argv[argc++] = url_buf;
    argv[argc++] = "-vn";
    argv[argc++] = "-f";
    argv[argc++] = "s16le";
    argv[argc++] = "-ac";
    argv[argc++] = "2";
    argv[argc++] = "-ar";
    argv[argc++] = "48000";
    argv[argc++] = "pipe:1";
    argv[argc] = NULL;

    int pfd[2];
    if (pipe(pfd) != 0) {
        cache_release_slot(pinned_slot);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        cache_release_slot(pinned_slot);
        return -1;
    }

    if (pid == 0) {
        close(pfd[0]);
        if (dup2(pfd[1], STDOUT_FILENO) < 0) {
            _exit(127);
        }
        if (pfd[1] != STDOUT_FILENO) {
            close(pfd[1]);
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
        execvp(ff_path, argv);
        _exit(127);
    }

    close(pfd[1]);

    if (is_aborted(gen)) {
        kill(pid, SIGKILL);
        close(pfd[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        cache_release_slot(pinned_slot);
        return 0;
    }

    pthread_mutex_lock(&proc_mu);
    child_pid = pid;
    child_fd = pfd[0];
    pthread_mutex_unlock(&proc_mu);

    if (is_aborted(gen)) {
        kill_child();
    }

    int16_t pcm_buf[READ_FRAMES * 2];
    uint8_t *raw = (uint8_t *)pcm_buf;
    size_t carry = 0;
    int got_audio = 0;
    int aborted = 0;

    for (;;) {
        if (is_aborted(gen)) {
            aborted = 1;
            break;
        }
        ssize_t r = read(pfd[0], raw + carry, sizeof(pcm_buf) - carry);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) {
            break;
        }

        size_t total = carry + (size_t)r;
        size_t frames = total / 4;
        size_t rem = total % 4;

        if (frames > 0) {
            if (!got_audio) {
                got_audio = 1;
                if (!push_mark(gen, idx, &tr, seek)) {
                    aborted = 1;
                    break;
                }
                cache_prefetch_upcoming(idx);
            }
            if (!ring_write(gen, pcm_buf, (int)frames)) {
                aborted = 1;
                break;
            }
        }

        if (rem > 0) {
            memmove(raw, raw + frames * 4, rem);
        }
        carry = rem;
    }

    pthread_mutex_lock(&proc_mu);
    pid_t reap_pid = child_pid;
    int close_fd = child_fd;
    child_pid = -1;
    child_fd = -1;
    pthread_mutex_unlock(&proc_mu);

    if (aborted && reap_pid > 0) {
        kill(reap_pid, SIGKILL);
    }
    if (close_fd >= 0) {
        close(close_fd);
    }

    int status = 0;
    if (reap_pid > 0) {
        while (waitpid(reap_pid, &status, 0) < 0 && errno == EINTR) {}
    }

    cache_release_slot(pinned_slot);

    if (aborted || is_aborted(gen)) {
        return 0;
    }
    if (!got_audio && !(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        return -1;
    }
    return 1;
}

static void *decoder_main(void *arg) {
    (void)arg;
    if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5)) {}

    for (;;) {
        pthread_mutex_lock(&mu);
        while (!quit && !req_pending) {
            pthread_cond_wait(&cv_cmd, &mu);
        }
        if (quit) {
            pthread_mutex_unlock(&mu);
            break;
        }
        req_pending = 0;
        int gen = generation;
        int idx = req_idx;
        double seek = req_seek;
        pthread_mutex_unlock(&mu);

        for (;;) {
            pthread_mutex_lock(&mu);
            if (gen != generation || quit) {
                pthread_mutex_unlock(&mu);
                break;
            }
            dec_idx = idx;
            pthread_mutex_unlock(&mu);

            int r = decode_track(gen, idx, seek);
            seek = 0.0;

            if (r == 0) {
                break;
            }

            pthread_mutex_lock(&mu);
            if (gen != generation || quit) {
                pthread_mutex_unlock(&mu);
                break;
            }
            if (r < 0) {
                snprintf(err_msg, sizeof(err_msg), "%s", "Audio decode failed");
                buffering = 0;
                dec_finished = 1;
                if (rd_pos >= wr_pos && nmarks == 0) {
                    ended = 1;
                    paused = 1;
                }
                pthread_mutex_unlock(&mu);
                break;
            }
            if (repeat_mode == REPEAT_ONE) {
                pthread_mutex_unlock(&mu);
            } else if (idx + 1 < queue_count) {
                idx++;
                pthread_mutex_unlock(&mu);
            } else if (repeat_mode == REPEAT_ALL && queue_count > 0) {
                idx = 0;
                pthread_mutex_unlock(&mu);
            } else {
                dec_finished = 1;
                if (rd_pos >= wr_pos && nmarks == 0) {
                    ended = 1;
                    paused = 1;
                    buffering = 0;
                }
                pthread_mutex_unlock(&mu);
                break;
            }
        }
    }
    return NULL;
}

/* ---------- control API ---------- */

static void play_locked(int idx, double seek, int keep_pause) { /* mu must be held */
    generation++;
    rd_pos = 0;
    wr_pos = 0;
    nmarks = 0;
    req_pending = 1;
    req_idx = idx;
    req_seek = seek;
    if (!keep_pause) {
        paused = 0;
    }
    buffering = 1;
    ended = 0;
    dec_finished = 0;
    err_msg[0] = '\0';

    if (queue_tracks && idx >= 0 && idx < queue_count) {
        cur.frame = 0;
        cur.track_idx = idx;
        cur.work_id = queue_tracks[idx].work_id;
        cur.api_track_index = queue_tracks[idx].api_track_index;
        cur.dur = queue_tracks[idx].duration;
        cur.offset = seek;
        cur_valid = 1;
    } else {
        memset(&cur, 0, sizeof(cur));
        cur_valid = 0;
    }

    pthread_cond_signal(&cv_cmd);
    pthread_cond_broadcast(&cv_space);
}

int engine_init(void) {
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
    pthread_mutex_destroy(&mu);
    pthread_mutex_init(&mu, &ma);
    pthread_mutexattr_destroy(&ma);

    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 4096;
    want.callback = audio_cb;

    cache_cleanup_all();

    dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!dev) {
        return -1;
    }
    /* Start paused until playback begins so ALSA DMA sleeps when idle */
    SDL_PauseAudioDevice(dev, 1);
    dev_paused = 1;
    pause_since_ms = 0;

    if (pthread_create(&dec_thr, NULL, decoder_main, NULL) != 0) {
        SDL_CloseAudioDevice(dev);
        dev = 0;
        dev_paused = 0;
        return -1;
    }
    thr_started = 1;
    return 0;
}

void engine_shutdown(void) {
    pthread_mutex_lock(&mu);
    quit = 1;
    generation++;
    pthread_cond_broadcast(&cv_cmd);
    pthread_cond_broadcast(&cv_space);
    pthread_mutex_unlock(&mu);

    kill_child();
    cache_cleanup_all();

    if (thr_started) {
        pthread_join(dec_thr, NULL);
        thr_started = 0;
    }
    if (dev) {
        SDL_CloseAudioDevice(dev);
        dev = 0;
        dev_paused = 0;
    }

    pthread_mutex_lock(&mu);
    free(queue_tracks);
    queue_tracks = NULL;
    queue_count = 0;
    cur_valid = 0;
    nmarks = 0;
    pthread_mutex_unlock(&mu);
}

void engine_start_queue(const EngineTrack *tracks, int count, int start_idx, double seek_sec) {
    if (!tracks || count <= 0) {
        engine_stop();
        return;
    }
    if (start_idx < 0) start_idx = 0;
    if (start_idx >= count) start_idx = count - 1;
    if (seek_sec < 0.0) seek_sec = 0.0;

    EngineTrack *copy = malloc((size_t)count * sizeof(EngineTrack));
    if (!copy) {
        return;
    }
    memcpy(copy, tracks, (size_t)count * sizeof(EngineTrack));

    pthread_mutex_lock(&mu);
    free(queue_tracks);
    queue_tracks = copy;
    queue_count = count;
    play_locked(start_idx, seek_sec, 0);
    pthread_mutex_unlock(&mu);

    ensure_audio_resumed();
    kill_child();
}

void engine_stop(void) {
    pthread_mutex_lock(&mu);
    generation++;
    rd_pos = 0;
    wr_pos = 0;
    nmarks = 0;
    cur_valid = 0;
    memset(&cur, 0, sizeof(cur));
    free(queue_tracks);
    queue_tracks = NULL;
    queue_count = 0;
    req_pending = 0;
    paused = 1;
    buffering = 0;
    ended = 0;
    dec_finished = 0;
    err_msg[0] = '\0';
    pthread_cond_broadcast(&cv_cmd);
    pthread_cond_broadcast(&cv_space);
    pthread_mutex_unlock(&mu);

    kill_child();
}

void engine_set_pause(int p) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    if (!p && ended && queue_tracks && queue_count > 0) {
        int idx = cur_valid ? cur.track_idx : 0;
        if (idx < 0 || idx >= queue_count) idx = 0;
        play_locked(idx, 0.0, 0);
        need_kill = 1;
    } else {
        paused = (p != 0);
    }
    pthread_mutex_unlock(&mu);

    if (!p) ensure_audio_resumed();
    if (need_kill) {
        kill_child();
    }
}

void engine_toggle_pause(void) {
    int need_kill = 0;
    int now_paused = 1;
    pthread_mutex_lock(&mu);
    int p = !paused;
    if (!p && ended && queue_tracks && queue_count > 0) {
        int idx = cur_valid ? cur.track_idx : 0;
        if (idx < 0 || idx >= queue_count) idx = 0;
        play_locked(idx, 0.0, 0);
        need_kill = 1;
        now_paused = 0;
    } else {
        paused = p;
        now_paused = p;
    }
    pthread_mutex_unlock(&mu);

    if (!now_paused) ensure_audio_resumed();
    if (need_kill) {
        kill_child();
    }
}

void engine_next(void) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    if (queue_tracks && queue_count > 0) {
        int cur_idx = cur_valid ? cur.track_idx : dec_idx;
        if (cur_idx + 1 < queue_count) {
            play_locked(cur_idx + 1, 0.0, 0);
            need_kill = 1;
        } else if (repeat_mode == REPEAT_ALL) {
            play_locked(0, 0.0, 0);
            need_kill = 1;
        }
    }
    pthread_mutex_unlock(&mu);

    if (need_kill) {
        ensure_audio_resumed();
        kill_child();
    }
}

void engine_prev(void) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    if (queue_tracks && queue_count > 0) {
        int cur_idx = cur_valid ? cur.track_idx : dec_idx;
        if (cur_idx < 0 || cur_idx >= queue_count) cur_idx = 0;
        double el = cur_valid ? cur.offset + (double)(rd_pos - cur.frame) / OUT_RATE : 0.0;
        int target;
        if (el > 3.0) {
            target = cur_idx;
        } else if (cur_idx > 0) {
            target = cur_idx - 1;
        } else if (repeat_mode == REPEAT_ALL) {
            target = queue_count - 1;
        } else {
            target = 0;
        }
        play_locked(target, 0.0, 0);
        need_kill = 1;
    }
    pthread_mutex_unlock(&mu);

    if (need_kill) {
        ensure_audio_resumed();
        kill_child();
    }
}

void engine_seek_to(double target_sec) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    if (cur_valid && queue_tracks && queue_count > 0) {
        int cur_idx = cur.track_idx;
        if (cur_idx >= 0 && cur_idx < queue_count) {
            double el = cur.offset + (double)(rd_pos - cur.frame) / OUT_RATE;
            if (el < 0.0) el = 0.0;
            double t = target_sec;
            if (t < 0.0) t = 0.0;
            if (cur.dur > 0.0 && t >= cur.dur - 0.5) {
                if (cur_idx + 1 < queue_count) {
                    play_locked(cur_idx + 1, 0.0, 1);
                    need_kill = 1;
                } else {
                    t = cur.dur > 1.0 ? cur.dur - 1.0 : 0.0;
                    play_locked(cur_idx, t, 1);
                    need_kill = 1;
                }
            } else {
                /* Fast path: if target is ahead within our buffered PCM of the SAME track, skip in-memory! */
                int64_t delta_frames = (int64_t)((t - el) * (double)OUT_RATE);
                int64_t avail = wr_pos - rd_pos;
                if (delta_frames >= 0 && nmarks == 0 && delta_frames < avail - 4096) {
                    rd_pos += delta_frames;
                    pthread_cond_signal(&cv_space);
                } else {
                    play_locked(cur_idx, t, 1);
                    need_kill = 1;
                }
            }
        }
    }
    pthread_mutex_unlock(&mu);

    if (need_kill) {
        kill_child();
    }
}

void engine_seek(double delta_sec) {
    double cur_el = 0.0;
    int ok = 0;
    pthread_mutex_lock(&mu);
    if (cur_valid) {
        cur_el = cur.offset + (double)(rd_pos - cur.frame) / OUT_RATE;
        if (cur_el < 0.0) cur_el = 0.0;
        ok = 1;
    }
    pthread_mutex_unlock(&mu);
    if (ok) {
        engine_seek_to(cur_el + delta_sec);
    }
}

void engine_jump_track(int track_idx, double seek_sec) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    if (queue_tracks && track_idx >= 0 && track_idx < queue_count) {
        if (seek_sec < 0.0) seek_sec = 0.0;
        play_locked(track_idx, seek_sec, 0);
        need_kill = 1;
    }
    pthread_mutex_unlock(&mu);
    if (need_kill) {
        ensure_audio_resumed();
        kill_child();
    }
}

void engine_set_repeat(RepeatMode mode) {
    if ((int)mode < 0 || mode >= REPEAT_COUNT) mode = REPEAT_NONE;
    pthread_mutex_lock(&mu);
    repeat_mode = mode;
    pthread_mutex_unlock(&mu);
}

RepeatMode engine_get_repeat(void) {
    RepeatMode m;
    pthread_mutex_lock(&mu);
    m = repeat_mode;
    pthread_mutex_unlock(&mu);
    return m;
}

void engine_set_gain(float gain) {
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    master_gain = gain;
}

void engine_set_vu_enabled(int enabled) {
    vu_enabled = (enabled != 0);
    if (!vu_enabled) {
        vu_l = 0.0f;
        vu_r = 0.0f;
    }
}

void engine_tick(unsigned int now_ms) {
    if (!dev) return;
    int is_idle = 0;
    pthread_mutex_lock(&mu);
    is_idle = (paused || ended || !cur_valid);
    pthread_mutex_unlock(&mu);

    if (is_idle) {
        if (!dev_paused) {
            if (pause_since_ms == 0) {
                pause_since_ms = (Uint32)now_ms;
            } else if (((Uint32)now_ms - pause_since_ms) >= 1500u) {
                SDL_PauseAudioDevice(dev, 1);
                dev_paused = 1;
                vu_l = 0.0f;
                vu_r = 0.0f;
            }
        }
    } else {
        ensure_audio_resumed();
    }
}

void engine_snapshot(EngineSnap *out) {
    if (!out) {
        return;
    }
    pthread_mutex_lock(&mu);
    memset(out, 0, sizeof(*out));
    out->valid = cur_valid;
    if (cur_valid) {
        out->track_idx = cur.track_idx;
        out->work_id = cur.work_id;
        out->api_track_index = cur.api_track_index;
        out->dur = cur.dur;
        double el = cur.offset + (double)(rd_pos - cur.frame) / OUT_RATE;
        if (el < 0.0) el = 0.0;
        if (cur.dur > 0.0 && el > cur.dur) el = cur.dur;
        out->elapsed = el;
    }
    out->paused = paused;
    out->buffering = buffering;
    out->ended = ended;
    out->generation = generation;
    snprintf(out->error, sizeof(out->error), "%s", err_msg);
    pthread_mutex_unlock(&mu);
}

void engine_get_vu(float *out_l, float *out_r) {
    if (out_l) *out_l = vu_l;
    if (out_r) *out_r = vu_r;
}
