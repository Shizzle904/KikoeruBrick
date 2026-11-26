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

#include <SDL.h>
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
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OUT_RATE    44100
#define RING_FRAMES (1 << 18)   /* 262144 frames ~= 5.94 s stereo S16 */
#define MAXMARK     16
#define READ_FRAMES 4096        /* 4096 stereo frames = 16384 bytes */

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
static pthread_t         dec_thr;
static int               thr_started;
static volatile float    vu_l;
static volatile float    vu_r;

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

    if (n > 0) {
        pthread_cond_signal(&cv_space);
    }
    pthread_mutex_unlock(&mu);

    /* Compute smoothed stereo VU levels outside `mu` lock. */
    static float sm_l = 0.0f;
    static float sm_r = 0.0f;
    float tgt_l = 0.0f;
    float tgt_r = 0.0f;
    if (n > 0) {
        double sl = 0.0, sr = 0.0;
        for (int i = 0; i < n; i++) {
            double fl = (double)out[i * 2] / 32768.0;
            double fr = (double)out[i * 2 + 1] / 32768.0;
            sl += fl * fl;
            sr += fr * fr;
        }
        float rl = sqrtf((float)(sl / (double)n));
        float rr = sqrtf((float)(sr / (double)n));
        tgt_l = powf(rl / 0.12f, 0.55f);
        tgt_r = powf(rr / 0.12f, 0.55f);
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
        if (space <= 0) {
            wait_space(500);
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

    char seek_buf[32];
    char *argv[24];
    int argc = 0;
    int is_http = (strncmp(url_buf, "http://", 7) == 0 ||
                   strncmp(url_buf, "https://", 8) == 0);

    argv[argc++] = ff_path;
    argv[argc++] = "-hide_banner";
    argv[argc++] = "-loglevel";
    argv[argc++] = "error";
    if (is_http) {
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
    argv[argc++] = "44100";
    argv[argc++] = "pipe:1";
    argv[argc] = NULL;

    int pfd[2];
    if (pipe(pfd) != 0) {
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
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
            if (idx + 1 < queue_count) {
                idx++;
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

    dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!dev) {
        return -1;
    }
    SDL_PauseAudioDevice(dev, 0);

    if (pthread_create(&dec_thr, NULL, decoder_main, NULL) != 0) {
        SDL_CloseAudioDevice(dev);
        dev = 0;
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

    if (thr_started) {
        pthread_join(dec_thr, NULL);
        thr_started = 0;
    }
    if (dev) {
        SDL_CloseAudioDevice(dev);
        dev = 0;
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

    if (need_kill) {
        kill_child();
    }
}

void engine_toggle_pause(void) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    int p = !paused;
    if (!p && ended && queue_tracks && queue_count > 0) {
        int idx = cur_valid ? cur.track_idx : 0;
        if (idx < 0 || idx >= queue_count) idx = 0;
        play_locked(idx, 0.0, 0);
        need_kill = 1;
    } else {
        paused = p;
    }
    pthread_mutex_unlock(&mu);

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
        }
    }
    pthread_mutex_unlock(&mu);

    if (need_kill) {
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
        int target = (el > 3.0 || cur_idx == 0) ? cur_idx : (cur_idx - 1);
        play_locked(target, 0.0, 0);
        need_kill = 1;
    }
    pthread_mutex_unlock(&mu);

    if (need_kill) {
        kill_child();
    }
}

void engine_seek(double delta_sec) {
    int need_kill = 0;
    pthread_mutex_lock(&mu);
    if (cur_valid && queue_tracks && queue_count > 0) {
        int cur_idx = cur.track_idx;
        if (cur_idx >= 0 && cur_idx < queue_count) {
            double el = cur.offset + (double)(rd_pos - cur.frame) / OUT_RATE;
            if (el < 0.0) el = 0.0;
            double t = el + delta_sec;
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
                play_locked(cur_idx, t, 1);
                need_kill = 1;
            }
        }
    }
    pthread_mutex_unlock(&mu);

    if (need_kill) {
        kill_child();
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
