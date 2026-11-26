#define _POSIX_C_SOURCE 200809L
#include "platform.h"
#include "ui_gfx.h"
#include "kikoeru.h"
#include "engine.h"
#include "download.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WIN_W 1024
#define WIN_H 768

typedef enum {
    SCR_WORKS = 0,
    SCR_TRACKS,
    SCR_NOW,
    SCR_DL_QUEUE
} ScreenMode;

typedef enum {
    UI_TAB_LATEST = 0,
    UI_TAB_RELEASE,
    UI_TAB_RANDOM,
    UI_TAB_HISTORY,
    UI_TAB_REVIEW,
    UI_TAB_LOCAL,
    UI_TAB_COUNT
} UiTab;

static const SDL_Color COL_BG       = { 14, 16, 24, 255 };
static const SDL_Color COL_BG_DIM   = { 0, 0, 0, 255 };
static const SDL_Color COL_BAR      = { 22, 26, 38, 255 };
static const SDL_Color COL_CARD     = { 26, 30, 44, 255 };
static const SDL_Color COL_CARD_SEL = { 38, 48, 70, 255 };
static const SDL_Color COL_PANEL    = { 20, 24, 35, 255 };
static const SDL_Color COL_WHITE    = { 242, 245, 252, 255 };
static const SDL_Color COL_GRAY     = { 170, 176, 192, 255 };
static const SDL_Color COL_DIM      = { 108, 114, 132, 255 };
static const SDL_Color COL_ACCENT   = { 100, 210, 150, 255 };
static const SDL_Color COL_BADGE    = { 38, 86, 68, 255 };
static const SDL_Color COL_BLUE     = { 110, 180, 250, 255 };
static const SDL_Color COL_BLUE_BG  = { 34, 58, 92, 255 };
static const SDL_Color COL_ERR      = { 235, 100, 100, 255 };
static const SDL_Color COL_ERR_BG   = { 92, 34, 42, 255 };

static const char *TAB_NAMES[UI_TAB_COUNT] = {
    "最新", "发售", "随机", "历史", "收藏", "本地"
};

/* ---------------- Toast ---------------- */
static char     g_toast[160];
static Uint32   g_toast_until = 0;

static void show_toast(const char *msg) {
    if (!msg) return;
    snprintf(g_toast, sizeof(g_toast), "%s", msg);
    g_toast_until = SDL_GetTicks() + 2400;
}

/* ---------------- Settings Persistence (LED & CPU) ---------------- */
static void settings_load(void) {
    FILE *f = fopen("kikoeru.cfg", "r");
    if (!f) f = fopen("led.cfg", "r");
    if (!f) return;
    char line[64];
    while (fgets(line, sizeof(line), f)) {
        int v = 0;
        if (sscanf(line, "led_override=%d", &v) == 1) {
            platform_led_set_override(v != 0);
        } else if (sscanf(line, "cpu_mode=%d", &v) == 1) {
            if (v >= 0 && v < CPU_MODE_COUNT) {
                platform_cpu_set_mode((CpuMode)v);
            }
        }
    }
    fclose(f);
}

static void settings_save(void) {
    FILE *f = fopen("kikoeru.cfg.tmp", "w");
    if (!f) return;
    fprintf(f, "led_override=%d\ncpu_mode=%d\n",
            platform_led_get_override() ? 1 : 0,
            (int)platform_cpu_get_mode());
    fclose(f);
    rename("kikoeru.cfg.tmp", "kikoeru.cfg");
}

/* ---------------- Time formatting ---------------- */
static void fmt_time(double sec, char *buf, size_t sz) {
    if (sec < 0) sec = 0;
    int s = (int)(sec + 0.5);
    int h = s / 3600;
    int m = (s % 3600) / 60;
    int r = s % 60;
    if (h > 0) snprintf(buf, sz, "%d:%02d:%02d", h, m, r);
    else       snprintf(buf, sz, "%02d:%02d", m, r);
}

/* ---------------- Cover LRU Cache + Async Loader ---------------- */
#define COVER_CACHE_N 32
#define COVER_QUEUE_N 24

typedef struct {
    int work_id;
    int is_main;
    int valid;
    int failed;
    Uint32 last_used;
    uint8_t *rgba;
    int w, h;
    SDL_Color accent;
    SDL_Texture *tex;
} CoverSlot;

typedef struct {
    int work_id;
    int is_main;
} CoverReq;

static CoverSlot g_covers[COVER_CACHE_N];
static CoverReq  g_cqueue[COVER_QUEUE_N];
static int       g_cq_count = 0;
static SDL_Texture *g_dead_tex[64];
static int       g_dead_tex_n = 0;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ccv = PTHREAD_COND_INITIALIZER;
static pthread_t g_cover_thr;
static int       g_cover_quit = 0;
static KikoeruClient g_cover_cli;

static void cover_drain_dead_textures(void) {
    SDL_Texture *local[64];
    int n = 0;
    pthread_mutex_lock(&g_cmu);
    if (g_dead_tex_n > 0) {
        n = g_dead_tex_n;
        memcpy(local, g_dead_tex, (size_t)n * sizeof(SDL_Texture *));
        g_dead_tex_n = 0;
    }
    pthread_mutex_unlock(&g_cmu);
    for (int i = 0; i < n; i++) {
        if (local[i]) SDL_DestroyTexture(local[i]);
    }
}

static int cover_find_slot_locked(int work_id, int is_main) {
    for (int i = 0; i < COVER_CACHE_N; i++) {
        if (g_covers[i].valid && g_covers[i].work_id == work_id && g_covers[i].is_main == is_main)
            return i;
    }
    return -1;
}

static int cover_alloc_slot_locked(void) {
    for (int i = 0; i < COVER_CACHE_N; i++) {
        if (!g_covers[i].valid) return i;
    }
    int best = 0;
    Uint32 oldest = g_covers[0].last_used;
    for (int i = 1; i < COVER_CACHE_N; i++) {
        if (g_covers[i].last_used < oldest) {
            oldest = g_covers[i].last_used;
            best = i;
        }
    }
    if (g_covers[best].tex) {
        if (g_dead_tex_n < 64) {
            g_dead_tex[g_dead_tex_n++] = g_covers[best].tex;
        }
        /* If g_dead_tex is full, avoid non-main-thread SDL_DestroyTexture; wait for drain */
    }
    free(g_covers[best].rgba);
    memset(&g_covers[best], 0, sizeof(CoverSlot));
    return best;
}

static void *cover_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_cmu);
        while (g_cq_count == 0 && !g_cover_quit) {
            pthread_cond_wait(&g_ccv, &g_cmu);
        }
        if (g_cover_quit) {
            pthread_mutex_unlock(&g_cmu);
            break;
        }
        CoverReq req = g_cqueue[0];
        memmove(&g_cqueue[0], &g_cqueue[1], (size_t)(g_cq_count - 1) * sizeof(CoverReq));
        g_cq_count--;
        int already = cover_find_slot_locked(req.work_id, req.is_main);
        KikoeruClient local_cli = g_cover_cli;
        pthread_mutex_unlock(&g_cmu);

        if (already >= 0) continue;

        uint8_t *raw = NULL;
        size_t raw_len = 0;
        const char *type = req.is_main ? "main" : "240x240";
        int rc = dl_read_local_cover(req.work_id, req.is_main, &raw, &raw_len);
        if (rc != 0) {
            rc = kikoeru_fetch_cover(&local_cli, req.work_id, type, &raw, &raw_len);
        }
        uint8_t *rgba = NULL;
        int iw = 0, ih = 0;
        SDL_Color accent = COL_ACCENT;
        if (rc == 0 && raw && raw_len > 0) {
            int target = req.is_main ? 380 : 128;
            int radius = req.is_main ? 18 : 10;
            rgba = ui_decode_image_rgba(raw, raw_len, target, radius, &iw, &ih, &accent);
        }
        free(raw);

        pthread_mutex_lock(&g_cmu);
        if (cover_find_slot_locked(req.work_id, req.is_main) < 0) {
            int idx = cover_alloc_slot_locked();
            CoverSlot *s = &g_covers[idx];
            s->work_id = req.work_id;
            s->is_main = req.is_main;
            s->valid = 1;
            s->failed = (rgba == NULL);
            s->rgba = rgba;
            s->w = iw;
            s->h = ih;
            s->accent = accent;
            s->last_used = SDL_GetTicks();
        } else {
            free(rgba);
        }
        pthread_mutex_unlock(&g_cmu);
    }
    return NULL;
}

static void cover_enqueue(int work_id, int is_main) {
    if (work_id <= 0) return;
    pthread_mutex_lock(&g_cmu);
    if (cover_find_slot_locked(work_id, is_main) >= 0) {
        pthread_mutex_unlock(&g_cmu);
        return;
    }
    for (int i = 0; i < g_cq_count; i++) {
        if (g_cqueue[i].work_id == work_id && g_cqueue[i].is_main == is_main) {
            pthread_mutex_unlock(&g_cmu);
            return;
        }
    }
    if (g_cq_count < COVER_QUEUE_N) {
        g_cqueue[g_cq_count++] = (CoverReq){ work_id, is_main };
        pthread_cond_signal(&g_ccv);
    }
    pthread_mutex_unlock(&g_cmu);
}

static SDL_Texture *cover_get_tex(int work_id, int is_main, SDL_Color *out_accent) {
    SDL_Texture *ret = NULL;
    pthread_mutex_lock(&g_cmu);
    int idx = cover_find_slot_locked(work_id, is_main);
    if (idx >= 0) {
        CoverSlot *s = &g_covers[idx];
        s->last_used = SDL_GetTicks();
        if (!s->failed) {
            if (!s->tex && s->rgba) {
                s->tex = ui_tex_from_rgba(s->rgba, s->w, s->h);
                free(s->rgba);
                s->rgba = NULL;
            }
            ret = s->tex;
            if (out_accent) *out_accent = s->accent;
        }
    }
    pthread_mutex_unlock(&g_cmu);
    if (idx < 0) cover_enqueue(work_id, is_main);
    return ret;
}

static int cover_peek_accent(int work_id, SDL_Color *out_accent) {
    int found = 0;
    pthread_mutex_lock(&g_cmu);
    int idx = cover_find_slot_locked(work_id, 1);
    if (idx < 0) idx = cover_find_slot_locked(work_id, 0);
    if (idx >= 0 && !g_covers[idx].failed) {
        if (out_accent) *out_accent = g_covers[idx].accent;
        found = 1;
    }
    pthread_mutex_unlock(&g_cmu);
    return found;
}

static void cover_invalidate_failed(void) {
    pthread_mutex_lock(&g_cmu);
    for (int i = 0; i < COVER_CACHE_N; i++) {
        if (g_covers[i].valid && g_covers[i].failed) {
            free(g_covers[i].rgba);
            memset(&g_covers[i], 0, sizeof(CoverSlot));
        }
    }
    pthread_mutex_unlock(&g_cmu);
}

static void cover_shutdown(void) {
    pthread_mutex_lock(&g_cmu);
    g_cover_quit = 1;
    pthread_cond_broadcast(&g_ccv);
    pthread_mutex_unlock(&g_cmu);
    pthread_join(g_cover_thr, NULL);
    cover_drain_dead_textures();
    for (int i = 0; i < COVER_CACHE_N; i++) {
        if (g_covers[i].tex) SDL_DestroyTexture(g_covers[i].tex);
        free(g_covers[i].rgba);
    }
    memset(g_covers, 0, sizeof(g_covers));
}

/* ---------------- Async API Worker ---------------- */
typedef enum {
    API_TASK_NONE = 0,
    API_TASK_LOGIN_WORKS,
    API_TASK_WORKS,
    API_TASK_TRACKS,
    API_TASK_LRC
} ApiTaskKind;

static pthread_mutex_t g_amu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_acv = PTHREAD_COND_INITIALIZER;
static pthread_t       g_api_thr;
static int             g_api_quit = 0;

static ApiTaskKind g_req_kind = API_TASK_NONE;
static KikoeruTab  g_req_tab = TAB_LATEST;
static int         g_req_page = 1;
static int         g_req_work_id = 0;
static int         g_req_track_idx = 0;
static int         g_req_gen = 0;

/* Completed results delivered to main thread */
static KikoeruClient g_api_cli;
static int         g_works_ready = 0;
static int         g_works_rc = 0;
static KikoeruTab  g_res_tab = TAB_LATEST;
static WorkPage    g_res_works;
static char        g_res_works_err[256];

static int         g_tracks_ready = 0;
static int         g_tracks_rc = 0;
static TrackTree   g_res_tracks;
static char        g_res_tracks_err[256];

static int         g_lrc_ready = 0;
static int         g_lrc_work_id = 0;
static int         g_lrc_track_idx = -1;
static LyricList   g_res_lrc;

static volatile int g_api_busy_works = 0;
static volatile int g_api_busy_tracks = 0;
static volatile int g_api_busy_lrc = 0;

static void api_post_login_works(KikoeruTab tab, int page) {
    pthread_mutex_lock(&g_amu);
    g_req_kind = API_TASK_LOGIN_WORKS;
    g_req_tab = tab;
    g_req_page = page;
    g_req_gen++;
    g_api_busy_works = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_works(KikoeruTab tab, int page) {
    pthread_mutex_lock(&g_amu);
    g_req_kind = API_TASK_WORKS;
    g_req_tab = tab;
    g_req_page = page;
    g_req_gen++;
    g_api_busy_works = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_tracks(int work_id) {
    pthread_mutex_lock(&g_amu);
    g_req_kind = API_TASK_TRACKS;
    g_req_work_id = work_id;
    g_req_gen++;
    g_api_busy_tracks = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_lrc(int work_id, int track_idx) {
    pthread_mutex_lock(&g_amu);
    g_req_kind = API_TASK_LRC;
    g_req_work_id = work_id;
    g_req_track_idx = track_idx;
    g_api_busy_lrc = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void *api_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_amu);
        while (g_req_kind == API_TASK_NONE && !g_api_quit) {
            pthread_cond_wait(&g_acv, &g_amu);
        }
        if (g_api_quit) {
            pthread_mutex_unlock(&g_amu);
            break;
        }
        ApiTaskKind kind = g_req_kind;
        KikoeruTab tab = g_req_tab;
        int page = g_req_page;
        int work_id = g_req_work_id;
        int track_idx = g_req_track_idx;
        g_req_kind = API_TASK_NONE;
        pthread_mutex_unlock(&g_amu);

        if (kind == API_TASK_LOGIN_WORKS) {
            int lrc = kikoeru_login(&g_api_cli);
            if (lrc == 0) {
                pthread_mutex_lock(&g_cmu);
                snprintf(g_cover_cli.token, sizeof(g_cover_cli.token), "%s", g_api_cli.token);
                pthread_mutex_unlock(&g_cmu);
                dl_set_token(g_api_cli.token);
            }
            WorkPage wp = {0};
            int wrc = (lrc == 0) ? kikoeru_fetch_works(&g_api_cli, tab, page, &wp) : -1;
            pthread_mutex_lock(&g_amu);
            kikoeru_work_page_free(&g_res_works);
            g_res_works = wp;
            g_res_tab = tab;
            g_works_rc = wrc;
            snprintf(g_res_works_err, sizeof(g_res_works_err), "%s", g_api_cli.last_error);
            g_works_ready = 1;
            g_api_busy_works = 0;
            pthread_mutex_unlock(&g_amu);
        } else if (kind == API_TASK_WORKS) {
            WorkPage wp = {0};
            int wrc = kikoeru_fetch_works(&g_api_cli, tab, page, &wp);
            pthread_mutex_lock(&g_amu);
            kikoeru_work_page_free(&g_res_works);
            g_res_works = wp;
            g_res_tab = tab;
            g_works_rc = wrc;
            snprintf(g_res_works_err, sizeof(g_res_works_err), "%s", g_api_cli.last_error);
            g_works_ready = 1;
            g_api_busy_works = 0;
            pthread_mutex_unlock(&g_amu);
        } else if (kind == API_TASK_TRACKS) {
            TrackTree tt = {0};
            int trc = kikoeru_fetch_tracks(&g_api_cli, work_id, &tt);
            pthread_mutex_lock(&g_amu);
            kikoeru_track_tree_free(&g_res_tracks);
            g_res_tracks = tt;
            g_tracks_rc = trc;
            snprintf(g_res_tracks_err, sizeof(g_res_tracks_err), "%s", g_api_cli.last_error);
            g_tracks_ready = 1;
            g_api_busy_tracks = 0;
            pthread_mutex_unlock(&g_amu);
        } else if (kind == API_TASK_LRC) {
            LyricList ll = {0};
            kikoeru_fetch_lrc(&g_api_cli, work_id, track_idx, &ll);
            pthread_mutex_lock(&g_amu);
            kikoeru_lyric_list_free(&g_res_lrc);
            g_res_lrc = ll;
            g_lrc_work_id = work_id;
            g_lrc_track_idx = track_idx;
            g_lrc_ready = 1;
            g_api_busy_lrc = 0;
            pthread_mutex_unlock(&g_amu);
        }
    }
    return NULL;
}

/* ---------------- App UI State ---------------- */
static KikoeruConfig g_cfg = {0};
static ScreenMode g_scr = SCR_WORKS;
static int        g_want_quit = 0;
static int        g_logged_in = 0;
static int        g_startup_first_fetch = 1;

/* Works view */
static UiTab      g_tab = UI_TAB_LATEST;
static int        g_page = 1;
static WorkPage   g_works = {0};
static int        g_works_sel = 0;
static int        g_works_scroll = 0;
static char       g_works_err[256] = "";

/* Local works manager */
#define LOCAL_WORKS_MAX 512
static DlWorkEntry g_local_works[LOCAL_WORKS_MAX];
static int         g_local_count = 0;
static int         g_local_sel = 0;
static int         g_local_scroll = 0;
static DlStats     g_dl_stats = {0};
static uint32_t    g_last_dl_gen = 0;

/* Download queue view */
#define DL_QUEUE_MAX 64
static ScreenMode  g_dl_prev_scr = SCR_WORKS;
static DlJobSnap   g_dl_jobs[DL_QUEUE_MAX];
static int         g_dl_job_n = 0;
static int         g_dl_sel = 0;
static int         g_dl_scroll = 0;

/* Tracks view */
static int        g_tracks_local_mode = 0;
static WorkItem   g_browse_work = {0};
static TrackTree  g_tree = {0};
static int        g_parent_stack[16];
static int        g_stack_depth = 0;
static int        g_cur_parent = -1;
static int        g_disp_nodes[512];
static int        g_disp_count = 0;
static int        g_track_sel = 0;
static int        g_track_scroll = 0;
static char       g_tracks_err[256] = "";

/* Now playing view */
static WorkItem   g_now_work = {0};
static EngineTrack *g_queue = NULL;
static int        g_queue_n = 0;
static LyricList  g_now_lrc = {0};
static int        g_now_lrc_wid = 0;
static int        g_now_lrc_tidx = -1;
static int        g_last_snap_wid = 0;
static int        g_last_snap_tidx = -1;

/* Smooth LED accent */
static float      g_led_rgb[3] = { 100.0f, 210.0f, 150.0f };

/* Simple menu modal */
#define MENU_ITEMS 6
static int g_menu_open = 0;
static int g_menu_sel = 0;

/* Action / Confirmation modal */
typedef enum {
    ACT_NONE = 0,
    ACT_CANCEL,
    ACT_DL_WORK,
    ACT_DL_FOLDER,
    ACT_DL_CUR_FOLDER,
    ACT_DL_TRACK,
    ACT_OPEN_DL_QUEUE,
    ACT_REFRESH_WORKS,
    ACT_OPEN_LOCAL_WORK,
    ACT_RESCAN_LOCAL,
    ACT_ASK_DEL_WORK,
    ACT_ASK_DEL_FOLDER,
    ACT_ASK_DEL_CUR_FOLDER,
    ACT_ASK_DEL_TRACK,
    ACT_CONFIRM_DEL_WORK,
    ACT_CONFIRM_DEL_FOLDER,
    ACT_CONFIRM_DEL_TRACK,
    ACT_CONFIRM_CANCEL_JOB
} ModalAction;

#define MODAL_MAX_ITEMS 6
static int         g_modal_open = 0;
static char        g_modal_title[96];
static char        g_modal_sub[256];
static char        g_modal_labels[MODAL_MAX_ITEMS][128];
static ModalAction g_modal_actions[MODAL_MAX_ITEMS];
static int         g_modal_danger[MODAL_MAX_ITEMS];
static int         g_modal_count = 0;
static int         g_modal_sel = 0;
static WorkItem    g_modal_work = {0};
static int         g_modal_node_idx = -1;
static int         g_modal_job_id = 0;

static void rebuild_track_display(void) {
    g_disp_count = 0;
    for (int i = 0; i < g_tree.count && g_disp_count < 512; i++) {
        if (g_tree.nodes[i].parent_idx == g_cur_parent &&
            (g_tree.nodes[i].type == NODE_FOLDER || g_tree.nodes[i].type == NODE_AUDIO)) {
            g_disp_nodes[g_disp_count++] = i;
        }
    }
    g_track_sel = 0;
    g_track_scroll = 0;
}

static void ensure_works_visible(void) {
    if (g_works_sel < g_works_scroll) g_works_scroll = g_works_sel;
    if (g_works_sel >= g_works_scroll + 4) g_works_scroll = g_works_sel - 3;
    if (g_works_scroll < 0) g_works_scroll = 0;
}

static void ensure_local_visible(void) {
    if (g_local_sel < g_local_scroll) g_local_scroll = g_local_sel;
    if (g_local_sel >= g_local_scroll + 4) g_local_scroll = g_local_sel - 3;
    if (g_local_scroll < 0) g_local_scroll = 0;
}

static void ensure_dl_visible(void) {
    if (g_dl_sel < g_dl_scroll) g_dl_scroll = g_dl_sel;
    if (g_dl_sel >= g_dl_scroll + 4) g_dl_scroll = g_dl_sel - 3;
    if (g_dl_scroll < 0) g_dl_scroll = 0;
}

static void ensure_tracks_visible(void) {
    const int vis = 9;
    if (g_track_sel < g_track_scroll) g_track_scroll = g_track_sel;
    if (g_track_sel >= g_track_scroll + vis) g_track_scroll = g_track_sel - (vis - 1);
    if (g_track_scroll < 0) g_track_scroll = 0;
}

static void refresh_local_cache(void) {
    int prev_wid = (g_local_sel >= 0 && g_local_sel < g_local_count)
                   ? g_local_works[g_local_sel].work.id : 0;
    int prev_jid = (g_dl_sel >= 0 && g_dl_sel < g_dl_job_n)
                   ? g_dl_jobs[g_dl_sel].job_id : 0;

    g_local_count = dl_list_works(g_local_works, LOCAL_WORKS_MAX);
    dl_get_stats(&g_dl_stats);
    g_dl_job_n = dl_get_jobs(g_dl_jobs, DL_QUEUE_MAX);

    if (prev_wid > 0 && g_local_count > 0) {
        for (int i = 0; i < g_local_count; i++) {
            if (g_local_works[i].work.id == prev_wid) {
                g_local_sel = i;
                break;
            }
        }
    }
    if (g_local_sel >= g_local_count) g_local_sel = g_local_count > 0 ? g_local_count - 1 : 0;
    if (g_local_scroll > g_local_sel) g_local_scroll = g_local_sel;
    if (g_local_scroll > 0 && g_local_scroll + 4 > g_local_count) {
        g_local_scroll = g_local_count > 4 ? g_local_count - 4 : 0;
    }

    if (prev_jid > 0 && g_dl_job_n > 0) {
        for (int i = 0; i < g_dl_job_n; i++) {
            if (g_dl_jobs[i].job_id == prev_jid) {
                g_dl_sel = i;
                break;
            }
        }
    }
    if (g_dl_sel >= g_dl_job_n) g_dl_sel = g_dl_job_n > 0 ? g_dl_job_n - 1 : 0;
    if (g_dl_scroll > g_dl_sel) g_dl_scroll = g_dl_sel;
    if (g_dl_scroll > 0 && g_dl_scroll + 4 > g_dl_job_n) {
        g_dl_scroll = g_dl_job_n > 4 ? g_dl_job_n - 4 : 0;
    }
}

static void start_playing_from_current_folder(int selected_node_idx) {
    int count = 0;
    for (int i = 0; i < g_disp_count; i++) {
        if (g_tree.nodes[g_disp_nodes[i]].type == NODE_AUDIO) count++;
    }
    if (count == 0) return;

    EngineTrack *q = calloc((size_t)count, sizeof(EngineTrack));
    if (!q) return;

    int qi = 0, start_pos = 0;
    for (int i = 0; i < g_disp_count; i++) {
        int ni = g_disp_nodes[i];
        TrackNode *n = &g_tree.nodes[ni];
        if (n->type != NODE_AUDIO) continue;
        q[qi].work_id = g_tree.work_id;
        q[qi].api_track_index = n->track_index;
        q[qi].duration = n->duration;
        snprintf(q[qi].title, sizeof(q[qi].title), "%s", n->title);
        char local_path[768];
        if (!g_tracks_local_mode &&
            dl_get_local_track_path(g_tree.work_id, n->track_index, local_path, sizeof(local_path)) == 0) {
            snprintf(q[qi].stream_url, sizeof(q[qi].stream_url), "%s", local_path);
        } else {
            snprintf(q[qi].stream_url, sizeof(q[qi].stream_url), "%s", n->stream_url);
        }
        if (ni == selected_node_idx) start_pos = qi;
        qi++;
    }

    free(g_queue);
    g_queue = q;
    g_queue_n = count;
    g_now_work = g_browse_work;
    g_last_snap_wid = 0;
    g_last_snap_tidx = -1;
    kikoeru_lyric_list_free(&g_now_lrc);
    g_now_lrc_wid = 0;
    g_now_lrc_tidx = -1;

    engine_start_queue(g_queue, g_queue_n, start_pos, 0.0);
    cover_enqueue(g_now_work.id, 1);
    g_scr = SCR_NOW;
}

static int open_local_work_by_id(const WorkItem *w) {
    if (!w || w->id <= 0) return -1;
    TrackTree tt = {0};
    if (dl_load_local_tree(w->id, &tt) != 0 || tt.count == 0) {
        kikoeru_track_tree_free(&tt);
        show_toast("本地未找到可播音轨");
        return -1;
    }
    g_browse_work = *w;
    g_tracks_local_mode = 1;
    g_api_busy_tracks = 0;
    g_tracks_err[0] = '\0';
    kikoeru_track_tree_free(&g_tree);
    g_tree = tt;
    g_stack_depth = 0;
    g_cur_parent = -1;
    rebuild_track_display();
    g_scr = SCR_TRACKS;
    return 0;
}

static void safe_stop_if_playing_work(int work_id) {
    EngineSnap sn;
    engine_snapshot(&sn);
    if (sn.valid && sn.work_id == work_id) {
        engine_stop();
        free(g_queue);
        g_queue = NULL;
        g_queue_n = 0;
        g_last_snap_wid = 0;
        g_last_snap_tidx = -1;
        kikoeru_lyric_list_free(&g_now_lrc);
        g_now_lrc_wid = 0;
        g_now_lrc_tidx = -1;
    }
}

/* ---------------- Modal Helpers ---------------- */
static void modal_begin(const char *title, const char *sub, const WorkItem *w, int node_idx, int job_id) {
    g_modal_open = 1;
    g_modal_count = 0;
    g_modal_sel = 0;
    snprintf(g_modal_title, sizeof(g_modal_title), "%s", title ? title : "");
    snprintf(g_modal_sub, sizeof(g_modal_sub), "%s", sub ? sub : "");
    if (w) g_modal_work = *w;
    else memset(&g_modal_work, 0, sizeof(g_modal_work));
    g_modal_node_idx = node_idx;
    g_modal_job_id = job_id;
}

static void modal_add(const char *label, ModalAction act, int danger) {
    if (g_modal_count >= MODAL_MAX_ITEMS) return;
    snprintf(g_modal_labels[g_modal_count], sizeof(g_modal_labels[g_modal_count]), "%s", label ? label : "");
    g_modal_actions[g_modal_count] = act;
    g_modal_danger[g_modal_count] = danger;
    g_modal_count++;
}

static void open_online_work_modal(const WorkItem *w) {
    char sub[256];
    snprintf(sub, sizeof(sub), "RJ%d  ·  %s", w->id, w->title);
    modal_begin("作品操作", sub, w, -1, 0);
    int dl_n = 0, tot_n = 0;
    if (dl_get_work_status(w->id, &dl_n, &tot_n) == 0 && dl_n > 0) {
        char lbl[96];
        snprintf(lbl, sizeof(lbl), "下载/补全整部作品 (已下 %d/%d)", dl_n, tot_n > 0 ? tot_n : dl_n);
        modal_add(lbl, ACT_DL_WORK, 0);
    } else {
        modal_add("下载整部作品到本地", ACT_DL_WORK, 0);
    }
    modal_add("查看下载队列", ACT_OPEN_DL_QUEUE, 0);
    modal_add("刷新当前列表", ACT_REFRESH_WORKS, 0);
    modal_add("取消", ACT_CANCEL, 0);
}

static void open_local_work_modal(const DlWorkEntry *e) {
    char sz[32], sub[256], del_lbl[96];
    dl_fmt_bytes(e->total_bytes, sz, sizeof(sz));
    snprintf(sub, sizeof(sub), "RJ%d  ·  %d 轨  ·  %s", e->work.id, e->downloaded_tracks, sz);
    modal_begin("本地作品管理", sub, &e->work, -1, 0);
    modal_add("离线浏览 / 播放", ACT_OPEN_LOCAL_WORK, 0);
    snprintf(del_lbl, sizeof(del_lbl), "删除整部作品 (释放 %s)", sz);
    modal_add(del_lbl, ACT_ASK_DEL_WORK, 1);
    modal_add("查看下载队列", ACT_OPEN_DL_QUEUE, 0);
    modal_add("重新扫描本地文件", ACT_RESCAN_LOCAL, 0);
    modal_add("取消", ACT_CANCEL, 0);
}

static void open_online_track_modal(void) {
    if (g_track_sel < 0 || g_track_sel >= g_disp_count) return;
    int ni = g_disp_nodes[g_track_sel];
    const TrackNode *nd = &g_tree.nodes[ni];
    int work_tot = 0, work_loc = 0;
    for (int i = 0; i < g_tree.count; i++) {
        if (g_tree.nodes[i].type == NODE_AUDIO) {
            work_tot++;
            if (dl_get_local_track_path(g_tree.work_id, g_tree.nodes[i].track_index, NULL, 0) == 0) {
                work_loc++;
            }
        }
    }

    char sub[256];
    snprintf(sub, sizeof(sub), "RJ%d  ·  %s", g_browse_work.id, nd->title);
    modal_begin("选择下载范围", sub, &g_browse_work, ni, 0);

    char lbl[128];
    if (nd->type == NODE_FOLDER) {
        int ftot = 0, floc = 0;
        dl_count_subtree_audio(&g_tree, ni, &ftot, &floc);
        snprintf(lbl, sizeof(lbl), "下载所选文件夹 (%d轨, 已下%d)", ftot, floc);
        modal_add(lbl, ACT_DL_FOLDER, 0);
    } else {
        if (g_cur_parent >= 0 && g_cur_parent < g_tree.count) {
            int ctot = 0, cloc = 0;
            dl_count_subtree_audio(&g_tree, g_cur_parent, &ctot, &cloc);
            snprintf(lbl, sizeof(lbl), "下载当前文件夹 (%d轨, 已下%d)", ctot, cloc);
            modal_add(lbl, ACT_DL_CUR_FOLDER, 0);
        }
    }

    snprintf(lbl, sizeof(lbl), "下载整部作品 (%d轨, 已下%d)", work_tot, work_loc);
    modal_add(lbl, ACT_DL_WORK, 0);
    if (nd->type == NODE_AUDIO) {
        modal_add("仅下载此音轨", ACT_DL_TRACK, 0);
    }
    modal_add("查看下载队列", ACT_OPEN_DL_QUEUE, 0);
    modal_add("取消", ACT_CANCEL, 0);
}

static void open_local_track_modal(void) {
    if (g_track_sel < 0 || g_track_sel >= g_disp_count) return;
    int ni = g_disp_nodes[g_track_sel];
    const TrackNode *nd = &g_tree.nodes[ni];
    char sz[32], sub[256], lbl[128];
    dl_fmt_bytes(nd->local_size, sz, sizeof(sz));
    snprintf(sub, sizeof(sub), "RJ%d  ·  %s", g_browse_work.id, nd->title);
    modal_begin("本地内容管理", sub, &g_browse_work, ni, 0);

    if (nd->type == NODE_FOLDER) {
        snprintf(lbl, sizeof(lbl), "删除所选文件夹 (%d轨 · %s)", nd->local_track_count, sz);
        modal_add(lbl, ACT_ASK_DEL_FOLDER, 1);
    } else {
        snprintf(lbl, sizeof(lbl), "删除此音轨 (%s)", sz);
        modal_add(lbl, ACT_ASK_DEL_TRACK, 1);
        if (g_cur_parent >= 0 && g_cur_parent < g_tree.count) {
            char fsz[32];
            dl_fmt_bytes(g_tree.nodes[g_cur_parent].local_size, fsz, sizeof(fsz));
            snprintf(lbl, sizeof(lbl), "删除当前文件夹 (%d轨 · %s)",
                     g_tree.nodes[g_cur_parent].local_track_count, fsz);
            modal_add(lbl, ACT_ASK_DEL_CUR_FOLDER, 1);
        }
    }
    modal_add("删除整部作品", ACT_ASK_DEL_WORK, 1);
    modal_add("取消", ACT_CANCEL, 0);
}

static void open_confirm_modal(const char *title, const char *sub,
                               const WorkItem *w, int node_idx, int job_id,
                               const char *confirm_lbl, ModalAction confirm_act) {
    modal_begin(title, sub, w, node_idx, job_id);
    modal_add("取消", ACT_CANCEL, 0);
    modal_add(confirm_lbl, confirm_act, 1);
}

static void handle_enqueue_result(int jid, const char *label) {
    char msg[160];
    if (jid > 0) {
        snprintf(msg, sizeof(msg), "已加入下载队列: %.110s", label ? label : "作品");
        show_toast(msg);
    } else if (jid == 0) {
        show_toast("该内容已在下载队列中");
    } else {
        show_toast("加入下载队列失败");
    }
    refresh_local_cache();
}

static void reload_local_tracks_after_delete(int work_id) {
    TrackTree tt = {0};
    if (dl_load_local_tree(work_id, &tt) == 0 && tt.count > 0) {
        kikoeru_track_tree_free(&g_tree);
        g_tree = tt;
        g_stack_depth = 0;
        g_cur_parent = -1;
        rebuild_track_display();
    } else {
        kikoeru_track_tree_free(&tt);
        kikoeru_track_tree_free(&g_tree);
        g_stack_depth = 0;
        g_cur_parent = -1;
        g_disp_count = 0;
        g_scr = SCR_WORKS;
        g_tab = UI_TAB_LOCAL;
    }
    refresh_local_cache();
}

static void execute_modal_action(ModalAction act) {
    WorkItem w = g_modal_work;
    int ni = g_modal_node_idx;
    int jid = g_modal_job_id;
    g_modal_open = 0;

    switch (act) {
    case ACT_CANCEL:
    case ACT_NONE:
        break;
    case ACT_DL_WORK:
        if (g_scr == SCR_TRACKS && !g_tracks_local_mode && g_tree.work_id == w.id && g_tree.count > 0) {
            handle_enqueue_result(dl_enqueue_work_with_tree(&w, &g_tree), "整部作品");
        } else {
            handle_enqueue_result(dl_enqueue_work(&w), w.title);
        }
        break;
    case ACT_DL_FOLDER:
        if (ni >= 0 && ni < g_tree.count) {
            handle_enqueue_result(dl_enqueue_folder(&w, &g_tree, ni), g_tree.nodes[ni].title);
        }
        break;
    case ACT_DL_CUR_FOLDER:
        if (g_cur_parent >= 0 && g_cur_parent < g_tree.count) {
            handle_enqueue_result(dl_enqueue_folder(&w, &g_tree, g_cur_parent),
                                  g_tree.nodes[g_cur_parent].title);
        }
        break;
    case ACT_DL_TRACK:
        if (ni >= 0 && ni < g_tree.count) {
            handle_enqueue_result(dl_enqueue_track(&w, &g_tree, ni), g_tree.nodes[ni].title);
        }
        break;
    case ACT_OPEN_DL_QUEUE:
        g_dl_prev_scr = g_scr;
        g_scr = SCR_DL_QUEUE;
        refresh_local_cache();
        break;
    case ACT_REFRESH_WORKS:
        if (g_tab < UI_TAB_LOCAL) {
            api_post_works((KikoeruTab)g_tab, g_page);
            show_toast("正在刷新...");
        }
        break;
    case ACT_OPEN_LOCAL_WORK:
        open_local_work_by_id(&w);
        break;
    case ACT_RESCAN_LOCAL:
        dl_rescan();
        refresh_local_cache();
        show_toast("已重新扫描本地作品");
        break;
    case ACT_ASK_DEL_WORK: {
        char sub[256];
        snprintf(sub, sizeof(sub), "确定删除 RJ%d (%s) 的所有本地文件？", w.id, w.title);
        open_confirm_modal("确认删除作品", sub, &w, -1, 0, "确认删除", ACT_CONFIRM_DEL_WORK);
        break;
    }
    case ACT_ASK_DEL_FOLDER:
        if (ni >= 0 && ni < g_tree.count) {
            char sub[256];
            snprintf(sub, sizeof(sub), "确定删除文件夹「%.140s」下的 %d 个本地音轨？",
                     g_tree.nodes[ni].title, g_tree.nodes[ni].local_track_count);
            open_confirm_modal("确认删除文件夹", sub, &w, g_tree.nodes[ni].meta_idx, 0,
                               "确认删除", ACT_CONFIRM_DEL_FOLDER);
        }
        break;
    case ACT_ASK_DEL_CUR_FOLDER:
        if (g_cur_parent >= 0 && g_cur_parent < g_tree.count) {
            char sub[256];
            snprintf(sub, sizeof(sub), "确定删除当前文件夹「%.140s」下的 %d 个本地音轨？",
                     g_tree.nodes[g_cur_parent].title, g_tree.nodes[g_cur_parent].local_track_count);
            open_confirm_modal("确认删除文件夹", sub, &w, g_tree.nodes[g_cur_parent].meta_idx, 0,
                               "确认删除", ACT_CONFIRM_DEL_FOLDER);
        }
        break;
    case ACT_ASK_DEL_TRACK:
        if (ni >= 0 && ni < g_tree.count) {
            char sub[256];
            snprintf(sub, sizeof(sub), "确定删除音轨「%.160s」？", g_tree.nodes[ni].title);
            open_confirm_modal("确认删除音轨", sub, &w, g_tree.nodes[ni].track_index, 0,
                               "确认删除", ACT_CONFIRM_DEL_TRACK);
        }
        break;
    case ACT_CONFIRM_DEL_WORK: {
        if (dl_is_work_downloading(w.id)) {
            show_toast("该作品正在下载中，请先取消下载任务");
            break;
        }
        safe_stop_if_playing_work(w.id);
        int rc = dl_delete_work(w.id);
        if (rc == 0) {
            show_toast("已删除本地作品");
            if (g_scr == SCR_TRACKS && g_tracks_local_mode && g_browse_work.id == w.id) {
                reload_local_tracks_after_delete(w.id);
            } else {
                refresh_local_cache();
            }
        } else {
            show_toast(rc == -2 ? "作品正在下载中" : "删除失败");
        }
        break;
    }
    case ACT_CONFIRM_DEL_FOLDER: {
        if (dl_is_work_downloading(w.id)) {
            show_toast("该作品正在下载中，请先取消下载任务");
            break;
        }
        safe_stop_if_playing_work(w.id);
        int rc = dl_delete_folder(w.id, ni);
        if (rc == 0) {
            show_toast("已删除本地文件夹");
            reload_local_tracks_after_delete(w.id);
        } else {
            show_toast(rc == -2 ? "作品正在下载中" : "删除文件夹失败");
        }
        break;
    }
    case ACT_CONFIRM_DEL_TRACK: {
        if (dl_is_work_downloading(w.id)) {
            show_toast("该作品正在下载中，请先取消下载任务");
            break;
        }
        safe_stop_if_playing_work(w.id);
        int rc = dl_delete_track(w.id, ni);
        if (rc == 0) {
            show_toast("已删除本地音轨");
            reload_local_tracks_after_delete(w.id);
        } else {
            show_toast(rc == -2 ? "作品正在下载中" : "删除音轨失败");
        }
        break;
    }
    case ACT_CONFIRM_CANCEL_JOB:
        if (dl_cancel_job(jid) == 0) {
            show_toast("已请求取消下载");
            refresh_local_cache();
        }
        break;
    }
}

/* ---------------- Actions ---------------- */
static void step_cpu_mode(int delta) {
    int next = ((int)platform_cpu_get_mode() + delta + CPU_MODE_COUNT) % CPU_MODE_COUNT;
    platform_cpu_set_mode((CpuMode)next);
    settings_save();
    char msg[96];
    int mhz = platform_cpu_applied_mhz();
    if (mhz > 0) {
        snprintf(msg, sizeof(msg), "CPU: %s (%dMHz)", platform_cpu_mode_label((CpuMode)next), mhz);
    } else {
        snprintf(msg, sizeof(msg), "CPU: %s", platform_cpu_mode_label((CpuMode)next));
    }
    show_toast(msg);
}

static void handle_dir(int bt) {
    if (platform_is_dim_mode()) return;

    if (g_modal_open) {
        if (g_modal_count > 0) {
            if (bt == BT_UP) g_modal_sel = (g_modal_sel + g_modal_count - 1) % g_modal_count;
            else if (bt == BT_DOWN) g_modal_sel = (g_modal_sel + 1) % g_modal_count;
        }
        return;
    }

    if (g_menu_open) {
        if (bt == BT_UP) g_menu_sel = (g_menu_sel + MENU_ITEMS - 1) % MENU_ITEMS;
        else if (bt == BT_DOWN) g_menu_sel = (g_menu_sel + 1) % MENU_ITEMS;
        else if (bt == BT_LEFT || bt == BT_RIGHT) {
            if (g_menu_sel == 3) {
                int next_led = !platform_led_get_override();
                platform_led_set_override(next_led);
                settings_save();
                show_toast(next_led ? "全局灯光已开启" : "全局灯光已关闭");
            } else if (g_menu_sel == 4) {
                step_cpu_mode(bt == BT_RIGHT ? 1 : -1);
            }
        }
        return;
    }

    if (g_scr == SCR_WORKS) {
        if (g_tab == UI_TAB_LOCAL) {
            if (g_local_count == 0) return;
            if (bt == BT_UP) {
                g_local_sel = (g_local_sel > 0) ? g_local_sel - 1 : g_local_count - 1;
                ensure_local_visible();
            } else if (bt == BT_DOWN) {
                g_local_sel = (g_local_sel + 1 < g_local_count) ? g_local_sel + 1 : 0;
                ensure_local_visible();
            }
            return;
        }
        if (g_works.count == 0) return;
        if (bt == BT_UP) {
            if (g_works_sel > 0) {
                g_works_sel--;
                ensure_works_visible();
            } else if (g_page > 1 && !g_api_busy_works) {
                g_page--;
                api_post_works((KikoeruTab)g_tab, g_page);
            }
        } else if (bt == BT_DOWN) {
            if (g_works_sel + 1 < g_works.count) {
                g_works_sel++;
                ensure_works_visible();
            } else if (g_works.page_size > 0 && g_page * g_works.page_size < g_works.total_count && !g_api_busy_works) {
                g_page++;
                api_post_works((KikoeruTab)g_tab, g_page);
            }
        }
    } else if (g_scr == SCR_TRACKS) {
        if (g_disp_count == 0) return;
        if (bt == BT_UP) {
            g_track_sel = (g_track_sel > 0) ? g_track_sel - 1 : g_disp_count - 1;
            ensure_tracks_visible();
        } else if (bt == BT_DOWN) {
            g_track_sel = (g_track_sel + 1 < g_disp_count) ? g_track_sel + 1 : 0;
            ensure_tracks_visible();
        }
    } else if (g_scr == SCR_DL_QUEUE) {
        if (g_dl_job_n == 0) return;
        if (bt == BT_UP) {
            g_dl_sel = (g_dl_sel > 0) ? g_dl_sel - 1 : g_dl_job_n - 1;
            ensure_dl_visible();
        } else if (bt == BT_DOWN) {
            g_dl_sel = (g_dl_sel + 1 < g_dl_job_n) ? g_dl_sel + 1 : 0;
            ensure_dl_visible();
        }
    } else if (g_scr == SCR_NOW) {
        if (bt == BT_LEFT) engine_seek(-10.0);
        else if (bt == BT_RIGHT) engine_seek(10.0);
    }
}

static void handle_press(int bt) {
    if (bt == BT_SELECT) {
        if (platform_is_screen_off()) platform_screen_wake();
        else platform_screen_off(ui_renderer());
        return;
    }
    if (platform_is_screen_off()) return;

    if (platform_is_dim_mode()) {
        if (bt == BT_START) platform_set_dim_mode(0);
        return;
    }

    if (g_modal_open) {
        if (bt == BT_B || bt == BT_MENU) {
            g_modal_open = 0;
        } else if (bt == BT_A && g_modal_sel >= 0 && g_modal_sel < g_modal_count) {
            execute_modal_action(g_modal_actions[g_modal_sel]);
        }
        return;
    }

    if (bt == BT_MENU) {
        g_menu_open = !g_menu_open;
        g_menu_sel = 0;
        return;
    }

    if (g_menu_open) {
        if (bt == BT_B) {
            g_menu_open = 0;
        } else if (bt == BT_A) {
            if (g_menu_sel == 0) {
                g_menu_open = 0;
                if (g_scr != SCR_DL_QUEUE) g_dl_prev_scr = g_scr;
                g_scr = SCR_DL_QUEUE;
                refresh_local_cache();
            } else if (g_menu_sel == 1) {
                g_menu_open = 0;
                if (g_scr == SCR_NOW) {
                    platform_set_dim_mode(0);
                    g_scr = SCR_WORKS;
                } else {
                    KikoeruTab target = (g_tab < UI_TAB_LOCAL) ? (KikoeruTab)g_tab : TAB_LATEST;
                    show_toast("重新连接服务器...");
                    api_post_login_works(target, g_page);
                }
            } else if (g_menu_sel == 2) {
                g_menu_open = 0;
                if (g_scr == SCR_TRACKS && !g_tracks_local_mode && g_browse_work.id > 0) {
                    api_post_tracks(g_browse_work.id);
                } else if (g_scr == SCR_TRACKS && g_tracks_local_mode && g_browse_work.id > 0) {
                    dl_rescan();
                    reload_local_tracks_after_delete(g_browse_work.id);
                    show_toast("已刷新本地目录");
                } else if (g_scr == SCR_WORKS && g_tab == UI_TAB_LOCAL) {
                    dl_rescan();
                    refresh_local_cache();
                    show_toast("已重新扫描本地作品");
                } else if (g_scr == SCR_DL_QUEUE) {
                    refresh_local_cache();
                    show_toast("已刷新下载队列");
                } else {
                    KikoeruTab target = (g_tab < UI_TAB_LOCAL) ? (KikoeruTab)g_tab : TAB_LATEST;
                    api_post_works(target, g_page);
                }
            } else if (g_menu_sel == 3) {
                int next_led = !platform_led_get_override();
                platform_led_set_override(next_led);
                settings_save();
                show_toast(next_led ? "全局灯光已开启" : "全局灯光已关闭");
            } else if (g_menu_sel == 4) {
                step_cpu_mode(1);
            } else if (g_menu_sel == 5) {
                g_menu_open = 0;
                g_want_quit = 1;
            }
        }
        return;
    }

    if (g_scr == SCR_WORKS) {
        if (bt == BT_L1 || bt == BT_R1) {
            int d = (bt == BT_R1) ? 1 : -1;
            g_tab = (UiTab)(((int)g_tab + d + UI_TAB_COUNT) % UI_TAB_COUNT);
            if (g_tab == UI_TAB_LOCAL) {
                refresh_local_cache();
                for (int i = 0; i < g_local_count && i < 6; i++) {
                    cover_enqueue(g_local_works[i].work.id, 0);
                }
            } else {
                g_page = 1;
                api_post_works((KikoeruTab)g_tab, g_page);
            }
        } else if (bt == BT_L2 || bt == BT_R2) {
            if (g_tab == UI_TAB_LOCAL) {
                g_dl_prev_scr = SCR_WORKS;
                g_scr = SCR_DL_QUEUE;
                refresh_local_cache();
            } else if (bt == BT_L2) {
                if (g_page > 1 && !g_api_busy_works) {
                    g_page--;
                    api_post_works((KikoeruTab)g_tab, g_page);
                }
            } else {
                int total_pages = g_works.page_size > 0 ? (g_works.total_count + g_works.page_size - 1) / g_works.page_size : 1;
                if ((g_tab == UI_TAB_RANDOM || g_page < total_pages) && !g_api_busy_works) {
                    if (g_tab != UI_TAB_RANDOM) g_page++;
                    api_post_works((KikoeruTab)g_tab, g_page);
                }
            }
        } else if (bt == BT_X) {
            if (g_tab == UI_TAB_LOCAL) {
                if (g_local_sel >= 0 && g_local_sel < g_local_count) {
                    open_local_work_modal(&g_local_works[g_local_sel]);
                } else {
                    dl_rescan();
                    refresh_local_cache();
                    show_toast("已重新扫描本地目录");
                }
            } else {
                if (g_works_sel >= 0 && g_works_sel < g_works.count) {
                    open_online_work_modal(&g_works.items[g_works_sel]);
                } else {
                    api_post_works((KikoeruTab)g_tab, g_page);
                    show_toast("正在刷新...");
                }
            }
        } else if (bt == BT_Y) {
            EngineSnap sn;
            engine_snapshot(&sn);
            if (sn.valid) g_scr = SCR_NOW;
            else show_toast("暂无正在播放的音轨");
        } else if (bt == BT_START) {
            EngineSnap sn;
            engine_snapshot(&sn);
            if (sn.valid) {
                g_menu_open = 0;
                g_scr = SCR_NOW;
                platform_set_dim_mode(1);
            } else {
                show_toast("暂无正在播放的音轨");
            }
        } else if (bt == BT_A) {
            if (g_tab == UI_TAB_LOCAL) {
                if (g_local_sel >= 0 && g_local_sel < g_local_count) {
                    open_local_work_by_id(&g_local_works[g_local_sel].work);
                }
            } else if (g_works_sel >= 0 && g_works_sel < g_works.count) {
                g_browse_work = g_works.items[g_works_sel];
                g_tracks_local_mode = 0;
                kikoeru_track_tree_free(&g_tree);
                g_stack_depth = 0;
                g_cur_parent = -1;
                g_disp_count = 0;
                g_tracks_err[0] = '\0';
                g_scr = SCR_TRACKS;
                api_post_tracks(g_browse_work.id);
            }
        }
    } else if (g_scr == SCR_TRACKS) {
        if (bt == BT_B) {
            if (g_stack_depth > 0) {
                g_cur_parent = g_parent_stack[--g_stack_depth];
                rebuild_track_display();
            } else {
                g_scr = SCR_WORKS;
            }
        } else if (bt == BT_X) {
            if (g_tracks_local_mode) {
                if (g_disp_count > 0) open_local_track_modal();
            } else {
                if (!g_api_busy_tracks && g_disp_count > 0) open_online_track_modal();
            }
        } else if (bt == BT_Y) {
            EngineSnap sn;
            engine_snapshot(&sn);
            if (sn.valid) g_scr = SCR_NOW;
        } else if (bt == BT_START) {
            EngineSnap sn;
            engine_snapshot(&sn);
            if (sn.valid) {
                g_menu_open = 0;
                g_scr = SCR_NOW;
                platform_set_dim_mode(1);
            }
        } else if (bt == BT_A) {
            if (g_track_sel >= 0 && g_track_sel < g_disp_count) {
                int ni = g_disp_nodes[g_track_sel];
                if (g_tree.nodes[ni].type == NODE_FOLDER) {
                    if (g_stack_depth < 16) {
                        g_parent_stack[g_stack_depth++] = g_cur_parent;
                        g_cur_parent = ni;
                        rebuild_track_display();
                    }
                } else if (g_tree.nodes[ni].type == NODE_AUDIO) {
                    start_playing_from_current_folder(ni);
                }
            }
        }
    } else if (g_scr == SCR_DL_QUEUE) {
        if (bt == BT_B) {
            g_scr = g_dl_prev_scr;
        } else if (bt == BT_L2) {
            dl_clear_finished_jobs();
            refresh_local_cache();
            show_toast("已清理已完成任务");
        } else if (bt == BT_Y) {
            EngineSnap sn;
            engine_snapshot(&sn);
            if (sn.valid) g_scr = SCR_NOW;
        } else if (bt == BT_START) {
            EngineSnap sn;
            engine_snapshot(&sn);
            if (sn.valid) {
                g_menu_open = 0;
                g_scr = SCR_NOW;
                platform_set_dim_mode(1);
            }
        } else if (bt == BT_A && g_dl_sel >= 0 && g_dl_sel < g_dl_job_n) {
            const DlJobSnap *j = &g_dl_jobs[g_dl_sel];
            if (j->state == DL_ST_DONE) {
                WorkItem wi = {0};
                wi.id = j->work_id;
                snprintf(wi.title, sizeof(wi.title), "%s", j->work_title);
                for (int k = 0; k < g_local_count; k++) {
                    if (g_local_works[k].work.id == j->work_id) {
                        wi = g_local_works[k].work;
                        break;
                    }
                }
                open_local_work_by_id(&wi);
            } else if (j->state == DL_ST_FAILED || j->state == DL_ST_CANCELLED) {
                if (dl_retry_job(j->job_id) == 0) {
                    show_toast("已重新加入下载队列");
                    refresh_local_cache();
                }
            } else {
                WorkItem wi = {0};
                wi.id = j->work_id;
                char sub[256];
                snprintf(sub, sizeof(sub), "确定取消「%.160s」的下载任务？", j->work_title);
                open_confirm_modal("确认取消下载", sub, &wi, -1, j->job_id,
                                   "确认取消", ACT_CONFIRM_CANCEL_JOB);
            }
        } else if (bt == BT_X && g_dl_sel >= 0 && g_dl_sel < g_dl_job_n) {
            const DlJobSnap *j = &g_dl_jobs[g_dl_sel];
            if (j->state == DL_ST_QUEUED || j->state == DL_ST_RUNNING) {
                WorkItem wi = {0};
                wi.id = j->work_id;
                char sub[256];
                snprintf(sub, sizeof(sub), "确定取消「%.160s」的下载任务？", j->work_title);
                open_confirm_modal("确认取消下载", sub, &wi, -1, j->job_id,
                                   "确认取消", ACT_CONFIRM_CANCEL_JOB);
            } else if (j->state == DL_ST_FAILED || j->state == DL_ST_CANCELLED) {
                if (dl_retry_job(j->job_id) == 0) {
                    show_toast("已重新加入下载队列");
                    refresh_local_cache();
                }
            } else {
                dl_clear_finished_jobs();
                refresh_local_cache();
                show_toast("已清理已完成任务");
            }
        }
    } else if (g_scr == SCR_NOW) {
        if (bt == BT_START) {
            g_menu_open = 0;
            platform_set_dim_mode(!platform_is_dim_mode());
        } else if (bt == BT_A) {
            engine_toggle_pause();
        } else if (bt == BT_B) {
            if (platform_is_dim_mode()) {
                platform_set_dim_mode(0);
            } else {
                g_scr = (g_tree.count > 0) ? SCR_TRACKS : SCR_WORKS;
            }
        } else if (bt == BT_L1) {
            engine_prev();
        } else if (bt == BT_R1) {
            engine_next();
        } else if (bt == BT_L2) {
            engine_seek(-60.0);
        } else if (bt == BT_R2) {
            engine_seek(60.0);
        }
    }
}

/* ---------------- Rendering Helpers ---------------- */
static int draw_badge(int x, int y, const char *txt, SDL_Color bg, SDL_Color fg) {
    int w = ui_text_width(F_XS, txt) + 18;
    if (w < 54) w = 54;
    ui_fill_round(x, y, w, 26, 6, bg);
    ui_draw_text(F_XS, txt, x + w / 2, y + 1, w - 6, ALIGN_CENTER, fg);
    return w;
}

static void draw_status_right(const PlatformStatus *st, const char *extra) {
    char dl_part[48] = "";
    if (g_dl_stats.has_active) {
        const DlJobSnap *aj = &g_dl_stats.active_snap;
        int idx = aj->done_tracks + 1;
        if (aj->total_tracks > 0 && idx > aj->total_tracks) idx = aj->total_tracks;
        if (aj->cur_total_bytes > 0) {
            int pct = (int)(aj->cur_bytes * 100ULL / aj->cur_total_bytes);
            if (pct > 100) pct = 100;
            snprintf(dl_part, sizeof(dl_part), "↓%d/%d %d%%", idx, aj->total_tracks, pct);
        } else {
            snprintf(dl_part, sizeof(dl_part), "↓%d/%d", idx, aj->total_tracks);
        }
    }

    char buf[144];
    snprintf(buf, sizeof(buf), "%s%s%s%s%s  %d%%%s  %s",
             dl_part,
             (dl_part[0] && extra && extra[0]) ? "  " : "",
             extra ? extra : "",
             (dl_part[0] || (extra && extra[0])) ? "  " : "",
             st->wifi_up ? "WiFi" : "离线",
             st->bat_pct >= 0 ? st->bat_pct : 0,
             st->charging ? "+" : "",
             st->clock_str);
    ui_draw_text(F_XS, buf, WIN_W - 24, 18, 540, ALIGN_RIGHT, COL_GRAY);
}

static void draw_footer(const char *hint) {
    ui_fill(0, WIN_H - 46, WIN_W, 46, COL_BAR);
    ui_draw_text(F_XS, hint, 24, WIN_H - 35, WIN_W - 48, ALIGN_LEFT, COL_GRAY);
}

static void draw_scrollbar(int x, int y, int w, int h, int scroll, int visible, int total, SDL_Color accent) {
    if (total <= visible || visible <= 0 || h <= 0) return;
    ui_fill_round(x, y, w, h, w / 2, (SDL_Color){ 32, 36, 52, 255 });
    int thumb_h = h * visible / total;
    if (thumb_h < 28) thumb_h = 28;
    if (thumb_h > h) thumb_h = h;
    int max_scroll = total - visible;
    int travel = h - thumb_h;
    int thumb_y = y + (max_scroll > 0 ? (travel * scroll / max_scroll) : 0);
    ui_fill_round(x, thumb_y, w, thumb_h, w / 2, accent);
}

static void draw_local_works_body(const EngineSnap *sn) {
    char used_s[32], free_s[32], info_l[128], info_r[64];
    dl_fmt_bytes(g_dl_stats.used_bytes, used_s, sizeof(used_s));
    dl_fmt_bytes(g_dl_stats.free_bytes, free_s, sizeof(free_s));
    snprintf(info_l, sizeof(info_l), "已下载 %d 部  ·  已用 %s  ·  SD卡剩余 %s",
             g_local_count, used_s, free_s);

    ui_fill(0, 64, WIN_W, 42, COL_PANEL);
    ui_draw_text(F_XS, info_l, 24, 73, 680, ALIGN_LEFT, COL_GRAY);
    if (g_dl_stats.has_active || g_dl_stats.queued_jobs > 0) {
        snprintf(info_r, sizeof(info_r), "↓ 下载中(%d) · L2/R2 队列",
                 g_dl_stats.active_jobs + g_dl_stats.queued_jobs);
        ui_draw_text(F_XS, info_r, WIN_W - 24, 73, 280, ALIGN_RIGHT, COL_ACCENT);
    } else {
        ui_draw_text(F_XS, "L2/R2 下载队列", WIN_W - 24, 73, 240, ALIGN_RIGHT, COL_DIM);
    }

    if (g_local_count == 0) {
        ui_draw_text(F_M, "暂无已下载作品", WIN_W / 2, 315, 600, ALIGN_CENTER, COL_GRAY);
        ui_draw_text(F_S, "在作品列表或目录中按 X 即可下载到本地", WIN_W / 2, 368, 760, ALIGN_CENTER, COL_DIM);
    } else {
        const int card_w = WIN_W - 60;
        for (int row = 0; row < 4; row++) {
            int idx = g_local_scroll + row;
            if (idx >= g_local_count) break;
            const DlWorkEntry *e = &g_local_works[idx];
            const WorkItem *w = &e->work;
            int sel = (idx == g_local_sel);
            int y = 114 + row * 148;
            int card_h = 138;

            ui_fill_round(24, y, card_w, card_h, 14, sel ? COL_CARD_SEL : COL_CARD);
            if (sel) ui_rect_outline(24, y, card_w, card_h, 2, COL_ACCENT);

            SDL_Color acc = COL_ACCENT;
            SDL_Texture *cov = cover_get_tex(w->id, 0, &acc);
            if (cov) {
                SDL_Rect dst = { 34, y + 9, 120, 120 };
                SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
            } else {
                ui_draw_placeholder(34, y + 9, 120, 0);
            }

            int cx = 170;
            int cw = card_w - 160;
            ui_draw_text_wrap(F_S, w->title, cx, y + 8, cw, 58, COL_WHITE);

            char meta[384];
            if (w->vas[0]) {
                snprintf(meta, sizeof(meta), "%.140s  ·  %.220s",
                         w->circle[0] ? w->circle : "未知社团", w->vas);
            } else {
                snprintf(meta, sizeof(meta), "%.255s",
                         w->circle[0] ? w->circle : "未知社团");
            }
            ui_draw_text(F_XS, meta, cx, y + 72, cw, ALIGN_LEFT, COL_GRAY);

            int bx = cx;
            if (e->is_downloading) {
                bx += draw_badge(bx, y + 102, "下载中", COL_BADGE, COL_ACCENT) + 10;
            } else if (e->total_work_tracks > 0 && e->downloaded_tracks >= e->total_work_tracks) {
                bx += draw_badge(bx, y + 102, "完整", COL_BADGE, COL_ACCENT) + 10;
            } else {
                char part_s[32];
                snprintf(part_s, sizeof(part_s), "部分 %d/%d",
                         e->downloaded_tracks,
                         e->total_work_tracks > 0 ? e->total_work_tracks : e->downloaded_tracks);
                bx += draw_badge(bx, y + 102, part_s, COL_BLUE_BG, COL_BLUE) + 10;
            }
            if (e->has_local_lrc) {
                bx += draw_badge(bx, y + 102, "字幕", COL_BADGE, COL_ACCENT) + 10;
            }

            char sz[32], sub[128];
            dl_fmt_bytes(e->total_bytes, sz, sizeof(sz));
            snprintf(sub, sizeof(sub), "RJ%d  ·  %d轨  ·  %s", w->id, e->downloaded_tracks, sz);
            ui_draw_text(F_XS, sub, bx, y + 103, cw - (bx - cx), ALIGN_LEFT, COL_DIM);
        }
        draw_scrollbar(WIN_W - 22, 114, 8, 582, g_local_scroll, 4, g_local_count, COL_ACCENT);
    }

    if (sn->valid) {
        draw_footer("A 离线打开  X 管理/删除  L2/R2 下载队列  L1/R1 切页签  Y 回播放页  Select 息屏");
    } else {
        draw_footer("A 离线打开  X 管理/删除  L2/R2 下载队列  L1/R1 切页签  Select 息屏  Menu 菜单");
    }
}

static void draw_works(const PlatformStatus *st, const EngineSnap *sn) {
    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    int tx = 24;
    for (int i = 0; i < UI_TAB_COUNT; i++) {
        int active = ((int)g_tab == i);
        int w = ui_text_width(F_S, TAB_NAMES[i]);
        ui_draw_text(F_S, TAB_NAMES[i], tx, 17, 100, ALIGN_LEFT, active ? COL_WHITE : COL_DIM);
        if (active) ui_fill_round(tx, 54, w, 4, 2, COL_ACCENT);
        tx += w + 24;
    }

    if (g_tab == UI_TAB_LOCAL) {
        char loc_str[48];
        if (g_local_count > 0) snprintf(loc_str, sizeof(loc_str), "本地 %d/%d", g_local_sel + 1, g_local_count);
        else snprintf(loc_str, sizeof(loc_str), "本地 0部");
        draw_status_right(st, loc_str);
        draw_local_works_body(sn);
        return;
    }

    int total_pages = g_works.page_size > 0 ? (g_works.total_count + g_works.page_size - 1) / g_works.page_size : 1;
    if (total_pages < 1) total_pages = 1;
    char pg_str[64];
    if (g_works.count > 0) {
        if (g_tab == UI_TAB_RANDOM) {
            snprintf(pg_str, sizeof(pg_str), "随机 %d/%d", g_works_sel + 1, g_works.count);
        } else {
            snprintf(pg_str, sizeof(pg_str), "%d/%d页 · %d/%d", g_page, total_pages, g_works_sel + 1, g_works.count);
        }
    } else {
        if (g_tab == UI_TAB_RANDOM) snprintf(pg_str, sizeof(pg_str), "随机 %d部", g_works.total_count);
        else snprintf(pg_str, sizeof(pg_str), "%d/%d页", g_page, total_pages);
    }
    draw_status_right(st, pg_str);

    if (g_api_busy_works && g_works.count == 0) {
        ui_draw_text(F_M, "正在加载作品列表...", WIN_W / 2, 340, 600, ALIGN_CENTER, COL_GRAY);
    } else if (g_works_err[0] && g_works.count == 0) {
        ui_draw_text(F_M, g_works_err, WIN_W / 2, 305, 880, ALIGN_CENTER, COL_ERR);
        ui_draw_text(F_S, "按 X 刷新重试，或按 L1/R1 切换到「本地」离线收听", WIN_W / 2, 360, 820, ALIGN_CENTER, COL_GRAY);
    } else if (g_works.count == 0) {
        ui_draw_text(F_M, "当前分类暂无作品", WIN_W / 2, 340, 600, ALIGN_CENTER, COL_GRAY);
    } else {
        const int card_w = WIN_W - 60;
        for (int row = 0; row < 4; row++) {
            int idx = g_works_scroll + row;
            if (idx >= g_works.count) break;
            const WorkItem *w = &g_works.items[idx];
            int sel = (idx == g_works_sel);
            int y = 78 + row * 158;
            int card_h = 146;

            ui_fill_round(24, y, card_w, card_h, 14, sel ? COL_CARD_SEL : COL_CARD);
            if (sel) ui_rect_outline(24, y, card_w, card_h, 2, COL_ACCENT);

            SDL_Color acc = COL_ACCENT;
            SDL_Texture *cov = cover_get_tex(w->id, 0, &acc);
            if (cov) {
                SDL_Rect dst = { 34, y + 9, 128, 128 };
                SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
            } else {
                ui_draw_placeholder(34, y + 9, 128, 0);
            }

            int cx = 180;
            int cw = card_w - 170;
            ui_draw_text_wrap(F_S, w->title, cx, y + 10, cw, 62, COL_WHITE);

            char meta[384];
            if (w->vas[0]) {
                snprintf(meta, sizeof(meta), "%.140s  ·  %.220s",
                         w->circle[0] ? w->circle : "未知社团", w->vas);
            } else {
                snprintf(meta, sizeof(meta), "%.255s",
                         w->circle[0] ? w->circle : "未知社团");
            }
            ui_draw_text(F_XS, meta, cx, y + 78, cw, ALIGN_LEFT, COL_GRAY);

            int bx = cx;
            if (w->has_lyric) {
                bx += draw_badge(bx, y + 108, "字幕", COL_BADGE, COL_ACCENT) + 10;
            }
            int dl_n = 0, tot_n = 0;
            if (dl_get_work_status(w->id, &dl_n, &tot_n) == 0 && dl_n > 0) {
                if (tot_n > 0 && dl_n >= tot_n) {
                    bx += draw_badge(bx, y + 108, "已下载", COL_BADGE, COL_ACCENT) + 10;
                } else {
                    bx += draw_badge(bx, y + 108, "部分下", COL_BLUE_BG, COL_BLUE) + 10;
                }
            }
            char dur[32];
            fmt_time(w->total_duration, dur, sizeof(dur));
            char sub[128];
            snprintf(sub, sizeof(sub), "RJ%d   %s   %s", w->id, w->release[0] ? w->release : "", w->total_duration > 0 ? dur : "");
            ui_draw_text(F_XS, sub, bx, y + 109, cw - (bx - cx), ALIGN_LEFT, COL_DIM);
        }
        draw_scrollbar(WIN_W - 22, 78, 8, 620, g_works_scroll, 4, g_works.count, COL_ACCENT);
    }

    if (sn->valid) {
        draw_footer("A 打开  X 下载/菜单  L1/R1 切页签  L2/R2 翻页  Y 回播放页  Select 息屏");
    } else {
        draw_footer("A 打开  X 下载/刷新  L1/R1 切页签  L2/R2 翻页  Select 息屏  Menu 菜单");
    }
}

static void draw_tracks(const PlatformStatus *st, const EngineSnap *sn) {
    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    int hx = 24;
    if (g_tracks_local_mode) {
        hx += draw_badge(24, 19, "本地", COL_BADGE, COL_ACCENT) + 12;
    }

    char head[160];
    if (g_cur_parent >= 0 && g_cur_parent < g_tree.count) {
        snprintf(head, sizeof(head), "RJ%d  /  %.120s", g_browse_work.id, g_tree.nodes[g_cur_parent].title);
    } else {
        snprintf(head, sizeof(head), "RJ%d  目录与音轨", g_browse_work.id);
    }
    ui_draw_text(F_S, head, hx, 17, 500 - (hx - 24), ALIGN_LEFT, COL_WHITE);

    char pos_str[32] = "";
    if (g_disp_count > 0) snprintf(pos_str, sizeof(pos_str), "%d/%d", g_track_sel + 1, g_disp_count);
    draw_status_right(st, pos_str);

    ui_fill(0, 64, WIN_W, 46, COL_PANEL);
    ui_draw_text(F_XS, g_browse_work.title, 24, 75, WIN_W - 48, ALIGN_LEFT, COL_GRAY);

    if (g_api_busy_tracks) {
        ui_draw_text(F_M, "正在加载音轨目录...", WIN_W / 2, 360, 600, ALIGN_CENTER, COL_GRAY);
    } else if (g_tracks_err[0] && g_disp_count == 0) {
        ui_draw_text(F_M, g_tracks_err, WIN_W / 2, 360, 880, ALIGN_CENTER, COL_ERR);
    } else if (g_disp_count == 0) {
        ui_draw_text(F_M, "该目录下暂无可播音频", WIN_W / 2, 360, 600, ALIGN_CENTER, COL_GRAY);
    } else {
        const int vis = 9;
        const int row_w = WIN_W - 60;
        for (int r = 0; r < vis; r++) {
            int i = g_track_scroll + r;
            if (i >= g_disp_count) break;
            int ni = g_disp_nodes[i];
            const TrackNode *n = &g_tree.nodes[ni];
            int sel = (i == g_track_sel);
            int y = 122 + r * 64;
            int playing = (n->type == NODE_AUDIO && sn->valid && sn->work_id == g_tree.work_id && sn->api_track_index == n->track_index);

            ui_fill_round(24, y, row_w, 56, 10, sel ? COL_CARD_SEL : COL_CARD);
            if (sel) ui_rect_outline(24, y, row_w, 56, 2, COL_ACCENT);

            if (n->type == NODE_FOLDER) {
                ui_fill_round(38, y + 13, 64, 30, 6, COL_BADGE);
                ui_draw_text(F_XS, "目录", 70, y + 15, 60, ALIGN_CENTER, COL_ACCENT);
                if (g_tracks_local_mode) {
                    char rinfo[48], sz[24];
                    dl_fmt_bytes(n->local_size, sz, sizeof(sz));
                    snprintf(rinfo, sizeof(rinfo), "%d轨 · %s", n->local_track_count, sz);
                    ui_draw_text(F_S, n->title, 116, y + 13, row_w - 280, ALIGN_LEFT, COL_WHITE);
                    ui_draw_text(F_XS, rinfo, 24 + row_w - 16, y + 16, 170, ALIGN_RIGHT, COL_GRAY);
                } else {
                    int ftot = 0, floc = 0;
                    dl_count_subtree_audio(&g_tree, ni, &ftot, &floc);
                    if (floc > 0) {
                        int full = (ftot > 0 && floc >= ftot);
                        draw_badge(24 + row_w - 78, y + 15, full ? "已下" : "部分",
                                   full ? COL_BADGE : COL_BLUE_BG, full ? COL_ACCENT : COL_BLUE);
                        ui_draw_text(F_S, n->title, 116, y + 13, row_w - 196, ALIGN_LEFT, COL_WHITE);
                    } else {
                        ui_draw_text(F_S, n->title, 116, y + 13, row_w - 116, ALIGN_LEFT, COL_WHITE);
                    }
                }
            } else {
                char dur[24];
                fmt_time(n->duration, dur, sizeof(dur));
                ui_draw_text(F_S, playing ? "♪" : "•", 40, y + 13, 30, ALIGN_LEFT, playing ? COL_ACCENT : COL_DIM);
                if (g_tracks_local_mode) {
                    char rinfo[48], sz[24];
                    dl_fmt_bytes(n->local_size, sz, sizeof(sz));
                    snprintf(rinfo, sizeof(rinfo), "%s · %s", dur, sz);
                    ui_draw_text(F_S, n->title, 76, y + 13, row_w - 260, ALIGN_LEFT, playing ? COL_ACCENT : COL_WHITE);
                    ui_draw_text(F_XS, rinfo, 24 + row_w - 16, y + 16, 190, ALIGN_RIGHT, COL_GRAY);
                } else {
                    int is_dl = (dl_get_local_track_path(g_tree.work_id, n->track_index, NULL, 0) == 0);
                    if (is_dl) {
                        draw_badge(24 + row_w - 178, y + 15, "已下", COL_BADGE, COL_ACCENT);
                        ui_draw_text(F_S, n->title, 76, y + 13, row_w - 252, ALIGN_LEFT, playing ? COL_ACCENT : COL_WHITE);
                    } else {
                        ui_draw_text(F_S, n->title, 76, y + 13, row_w - 160, ALIGN_LEFT, playing ? COL_ACCENT : COL_WHITE);
                    }
                    ui_draw_text(F_XS, dur, 24 + row_w - 16, y + 16, 110, ALIGN_RIGHT, COL_GRAY);
                }
            }
        }
        draw_scrollbar(WIN_W - 22, 122, 8, 568, g_track_scroll, vis, g_disp_count, COL_ACCENT);
    }

    if (g_tracks_local_mode) {
        draw_footer("A 进入/离线播放  B 返回上级  X 删除管理  Y 正在播放  Select 息屏");
    } else {
        draw_footer("A 进入/播放  B 返回上级  X 下载目录/音轨  Y 正在播放  Select 息屏");
    }
}

static void draw_dl_queue(const PlatformStatus *st) {
    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    char head[96];
    snprintf(head, sizeof(head), "下载任务管理  (%d 运行 / %d 排队)",
             g_dl_stats.active_jobs, g_dl_stats.queued_jobs);
    ui_draw_text(F_S, head, 24, 17, 500, ALIGN_LEFT, COL_WHITE);
    draw_status_right(st, NULL);

    char used_s[32], free_s[32], sub_info[384];
    dl_fmt_bytes(g_dl_stats.used_bytes, used_s, sizeof(used_s));
    dl_fmt_bytes(g_dl_stats.free_bytes, free_s, sizeof(free_s));
    snprintf(sub_info, sizeof(sub_info), "目录: %.120s   ·   已用 %s   ·   SD卡剩余 %s",
             g_cfg.download_dir[0] ? g_cfg.download_dir : "./downloads", used_s, free_s);
    ui_fill(0, 64, WIN_W, 42, COL_PANEL);
    ui_draw_text(F_XS, sub_info, 24, 73, WIN_W - 48, ALIGN_LEFT, COL_GRAY);

    if (g_dl_job_n == 0) {
        ui_draw_text(F_M, "暂无下载任务", WIN_W / 2, 315, 600, ALIGN_CENTER, COL_GRAY);
        ui_draw_text(F_S, "在作品列表或目录中按 X 即可添加到下载队列", WIN_W / 2, 368, 760, ALIGN_CENTER, COL_DIM);
    } else {
        const int card_w = WIN_W - 60;
        for (int r = 0; r < 4; r++) {
            int i = g_dl_scroll + r;
            if (i >= g_dl_job_n) break;
            const DlJobSnap *j = &g_dl_jobs[i];
            int sel = (i == g_dl_sel);
            int y = 114 + r * 148;
            int card_h = 138;

            ui_fill_round(24, y, card_w, card_h, 14, sel ? COL_CARD_SEL : COL_CARD);
            if (sel) ui_rect_outline(24, y, card_w, card_h, 2, COL_ACCENT);

            const char *st_txt = "排队中";
            SDL_Color st_bg = COL_BLUE_BG, st_fg = COL_BLUE;
            if (j->state == DL_ST_RUNNING) {
                st_txt = "下载中";
                st_bg = COL_BADGE; st_fg = COL_ACCENT;
            } else if (j->state == DL_ST_DONE) {
                st_txt = "已完成";
                st_bg = COL_BADGE; st_fg = COL_ACCENT;
            } else if (j->state == DL_ST_FAILED) {
                st_txt = "失败";
                st_bg = COL_ERR_BG; st_fg = COL_ERR;
            } else if (j->state == DL_ST_CANCELLED) {
                st_txt = "已取消";
                st_bg = (SDL_Color){ 42, 46, 58, 255 }; st_fg = COL_GRAY;
            }

            int bw = draw_badge(38, y + 12, st_txt, st_bg, st_fg);
            char title_line[300];
            snprintf(title_line, sizeof(title_line), "RJ%d  ·  %.220s", j->work_id, j->work_title);
            ui_draw_text(F_S, title_line, 38 + bw + 12, y + 11, card_w - bw - 48, ALIGN_LEFT, COL_WHITE);

            const char *scope_tag = (j->scope == DL_SCOPE_WORK) ? "整部作品"
                                  : (j->scope == DL_SCOPE_FOLDER ? "文件夹" : "单曲");
            char mid_line[384];
            if (j->state == DL_ST_FAILED && j->error[0]) {
                snprintf(mid_line, sizeof(mid_line), "[%s] %.120s  ·  错误: %.140s",
                         scope_tag, j->scope_label, j->error);
                ui_draw_text(F_XS, mid_line, 38, y + 52, card_w - 40, ALIGN_LEFT, COL_ERR);
            } else if (j->state == DL_ST_RUNNING && j->cur_track_title[0]) {
                snprintf(mid_line, sizeof(mid_line), "[%s] %.100s  ·  正在: %.160s",
                         scope_tag, j->scope_label, j->cur_track_title);
                ui_draw_text(F_XS, mid_line, 38, y + 52, card_w - 40, ALIGN_LEFT, COL_GRAY);
            } else {
                snprintf(mid_line, sizeof(mid_line), "[%s] %.200s", scope_tag, j->scope_label);
                ui_draw_text(F_XS, mid_line, 38, y + 52, card_w - 40, ALIGN_LEFT, COL_GRAY);
            }

            /* Progress bar + stats */
            int bar_x = 38, bar_y = y + 98, bar_w = card_w - 360, bar_h = 12;
            ui_fill_round(bar_x, bar_y, bar_w, bar_h, 6, (SDL_Color){ 38, 44, 62, 255 });
            double frac = 0.0;
            if (j->state == DL_ST_DONE) {
                frac = 1.0;
            } else if (j->total_tracks > 0) {
                double sub = (j->cur_total_bytes > 0)
                           ? ((double)j->cur_bytes / (double)j->cur_total_bytes) : 0.0;
                frac = ((double)j->done_tracks + sub) / (double)j->total_tracks;
            }
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            int fw = (int)(bar_w * frac);
            if (fw > 0) {
                if (fw < 12) fw = 12;
                SDL_Color bar_col = (j->state == DL_ST_FAILED) ? COL_ERR : COL_ACCENT;
                ui_fill_round(bar_x, bar_y, fw, bar_h, 6, bar_col);
            }

            char rstat[128];
            if (j->state == DL_ST_RUNNING) {
                char cb[24], tb[24], sp[24];
                dl_fmt_bytes(j->cur_bytes, cb, sizeof(cb));
                dl_fmt_bytes(j->cur_total_bytes, tb, sizeof(tb));
                dl_fmt_bytes((uint64_t)(j->speed_bps > 0 ? j->speed_bps : 0), sp, sizeof(sp));
                if (j->cur_total_bytes > 0) {
                    snprintf(rstat, sizeof(rstat), "%d/%d轨 · %s/%s · %s/s",
                             j->done_tracks, j->total_tracks, cb, tb, sp);
                } else {
                    snprintf(rstat, sizeof(rstat), "%d/%d轨 · %s · %s/s",
                             j->done_tracks, j->total_tracks, cb, sp);
                }
            } else if (j->state == DL_ST_DONE) {
                char wb[24];
                dl_fmt_bytes(j->job_bytes_written, wb, sizeof(wb));
                snprintf(rstat, sizeof(rstat), "%d/%d轨完成 · 写入 %s",
                         j->done_tracks, j->total_tracks, wb);
            } else {
                snprintf(rstat, sizeof(rstat), "%d/%d轨", j->done_tracks, j->total_tracks);
            }
            ui_draw_text(F_XS, rstat, 24 + card_w - 16, y + 92, 320, ALIGN_RIGHT, COL_GRAY);
        }
        draw_scrollbar(WIN_W - 22, 114, 8, 582, g_dl_scroll, 4, g_dl_job_n, COL_ACCENT);
    }

    draw_footer("A 打开/重试/取消  X 取消/重试  L2 清理已完成  B 返回  Select 息屏");
}

static int find_lrc_index(const LyricList *ll, int ms) {
    if (!ll || ll->count <= 0) return -1;
    int lo = 0, hi = ll->count - 1, ans = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (ll->lines[mid].time_ms <= ms) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}

static void draw_lyric_block(int bx, int by, int bw, int bh,
                             int f_side, int f_main, int gap, int max_main_h,
                             SDL_Color c_prev, SDL_Color c_curr, SDL_Color c_next, SDL_Color c_empty,
                             const EngineSnap *sn) {
    if (g_api_busy_lrc) {
        ui_draw_text(f_side, "正在加载字幕...", bx + bw / 2, by + bh / 2 - 16, bw, ALIGN_CENTER, c_empty);
        return;
    }
    if (g_now_lrc.count <= 0) {
        ui_draw_text(f_side, "当前音轨无字幕", bx + bw / 2, by + bh / 2 - 16, bw, ALIGN_CENTER, c_empty);
        return;
    }

    int ms = (int)(sn->elapsed * 1000.0);
    int li = find_lrc_index(&g_now_lrc, ms);
    const char *prev_t = (li > 0) ? g_now_lrc.lines[li - 1].text : "";
    const char *curr_t = (li >= 0) ? g_now_lrc.lines[li].text : g_now_lrc.lines[0].text;
    const char *next_t = (li >= 0 && li + 1 < g_now_lrc.count) ? g_now_lrc.lines[li + 1].text
                       : (li < 0 && g_now_lrc.count > 1) ? g_now_lrc.lines[1].text : "";

    int pad_x = 24;
    int tw = bw - pad_x * 2;
    int side_max_h = 48;
    int h_prev = (prev_t && prev_t[0]) ? ui_measure_text_wrap(f_side, prev_t, tw, side_max_h, c_prev) : 0;
    int h_curr = (curr_t && curr_t[0]) ? ui_measure_text_wrap(f_main, curr_t, tw, max_main_h, c_curr) : 0;
    int h_next = (next_t && next_t[0]) ? ui_measure_text_wrap(f_side, next_t, tw, side_max_h, c_next) : 0;

    int total_h = h_prev + h_curr + h_next;
    if (h_prev > 0 && h_curr > 0) total_h += gap;
    if (h_curr > 0 && h_next > 0) total_h += gap;

    int y = by + (bh - total_h) / 2;
    if (y < by + 8) y = by + 8;

    if (h_prev > 0) {
        ui_draw_text_wrap_align(f_side, prev_t, bx + pad_x, y, tw, side_max_h, ALIGN_CENTER, c_prev);
        y += h_prev + gap;
    }
    if (h_curr > 0) {
        ui_draw_text_wrap_align(f_main, curr_t, bx + pad_x, y, tw, max_main_h, ALIGN_CENTER, c_curr);
        y += h_curr + gap;
    }
    if (h_next > 0) {
        ui_draw_text_wrap_align(f_side, next_t, bx + pad_x, y, tw, side_max_h, ALIGN_CENTER, c_next);
    }
}

static void draw_lyric_multi(int bx, int by, int bw, int bh, const EngineSnap *sn) {
    SDL_Color c_empty = { 120, 128, 144, 255 };
    if (g_api_busy_lrc) {
        ui_draw_text(F_S, "正在加载字幕...", bx + bw / 2, by + bh / 2 - 14, bw, ALIGN_CENTER, c_empty);
        return;
    }
    if (g_now_lrc.count <= 0) {
        ui_draw_text(F_S, "当前音轨无字幕", bx + bw / 2, by + bh / 2 - 14, bw, ALIGN_CENTER, c_empty);
        return;
    }

    int ms = (int)(sn->elapsed * 1000.0);
    int li = find_lrc_index(&g_now_lrc, ms);
    int cur_idx = (li >= 0) ? li : 0;

    static const int OFFSETS[6] = { -2, -1, 0, 1, 2, 3 };
    static const SDL_Color COLS[6] = {
        { 112, 118, 134, 255 }, /* -2 */
        { 158, 165, 182, 255 }, /* -1 */
        { 245, 248, 255, 255 }, /*  0 (current) */
        { 158, 165, 182, 255 }, /* +1 */
        { 112, 118, 134, 255 }, /* +2 */
        {  84,  90, 106, 255 }  /* +3 */
    };
    /* Drop order when content exceeds panel height: +3 (slot 5), -2 (slot 0), +2 (slot 4) */
    static const int DROP_ORDER[3] = { 5, 0, 4 };

    const char *texts[6] = { NULL, NULL, NULL, NULL, NULL, NULL };
    int fonts[6];
    int maxhs[6];
    int hs[6] = { 0, 0, 0, 0, 0, 0 };
    int active[6] = { 0, 0, 0, 0, 0, 0 };

    int pad_x = 12;
    int tw = bw - pad_x * 2;
    int gap = 14;

    for (int s = 0; s < 6; s++) {
        int idx = cur_idx + OFFSETS[s];
        if (idx < 0 || idx >= g_now_lrc.count) continue;
        const char *txt = g_now_lrc.lines[idx].text;
        if (!txt || !txt[0]) continue;
        texts[s] = txt;
        fonts[s] = (OFFSETS[s] == 0) ? F_L : F_S;
        maxhs[s] = (OFFSETS[s] == 0) ? 156 : 72;
        hs[s] = ui_measure_text_wrap(fonts[s], txt, tw, maxhs[s], COLS[s]);
        if (hs[s] > 0) active[s] = 1;
    }

    int usable_h = bh - 16;
    for (int d = 0; d < 4; d++) {
        int tot = 0, cnt = 0;
        for (int s = 0; s < 6; s++) {
            if (active[s]) {
                tot += hs[s];
                cnt++;
            }
        }
        if (cnt > 1) tot += (cnt - 1) * gap;
        if (tot <= usable_h || d == 3) break;
        active[DROP_ORDER[d]] = 0;
    }

    int tot = 0, cnt = 0;
    for (int s = 0; s < 6; s++) {
        if (active[s]) {
            tot += hs[s];
            cnt++;
        }
    }
    if (cnt > 1) tot += (cnt - 1) * gap;

    int y = by + (bh - tot) / 2;
    if (y < by + 8) y = by + 8;

    for (int s = 0; s < 6; s++) {
        if (!active[s]) continue;
        if (y + hs[s] > by + bh) break;
        ui_draw_text_wrap_align(fonts[s], texts[s], bx + pad_x, y, tw, maxhs[s], ALIGN_CENTER, COLS[s]);
        y += hs[s] + gap;
    }
}

static void draw_now_dim(const EngineSnap *sn) {
    SDL_Color accent = COL_ACCENT;
    SDL_Texture *cov = cover_get_tex(g_now_work.id, 1, &accent);

    int cov_sz = 380;
    int cov_x = 32;
    int cov_y = 132;

    SDL_Color glow = { accent.r, accent.g, accent.b, 18 };
    ui_fill_round(cov_x - 8, cov_y - 8, cov_sz + 16, cov_sz + 16, 24, glow);

    if (cov) {
        SDL_Rect dst = { cov_x, cov_y, cov_sz, cov_sz };
        SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
    } else {
        ui_draw_placeholder(cov_x, cov_y, cov_sz, 1);
    }

    /* Right column: multi-line context lyrics */
    draw_lyric_multi(436, 24, 560, 616, sn);

    /* Bottom progress bar + exit hint */
    char t_cur[24], t_dur[24];
    fmt_time(sn->elapsed, t_cur, sizeof(t_cur));
    fmt_time(sn->dur, t_dur, sizeof(t_dur));

    SDL_Color c_time = { 170, 178, 194, 255 };
    SDL_Color c_hint = {
        (uint8_t)(accent.r * 75 / 100),
        (uint8_t)(accent.g * 75 / 100),
        (uint8_t)(accent.b * 75 / 100),
        255
    };
    const char *state = sn->paused ? "已暂停 · 按 Start 键退出"
                      : (sn->buffering ? "缓冲中 · 按 Start 键退出" : "暗屏专注 · 按 Start 键退出");
    ui_draw_text(F_S, t_cur, 40, 668, 140, ALIGN_LEFT, c_time);
    ui_draw_text(F_S, state, WIN_W / 2, 668, 460, ALIGN_CENTER, sn->paused ? c_time : c_hint);
    ui_draw_text(F_S, sn->dur > 0 ? t_dur : "--:--", WIN_W - 40, 668, 140, ALIGN_RIGHT, c_time);

    int bar_x = 40, bar_y = 714, bar_w = WIN_W - 80, bar_h = 12;
    ui_fill_round(bar_x, bar_y, bar_w, bar_h, 6, (SDL_Color){ 36, 40, 52, 255 });
    double frac = (sn->dur > 0.0) ? (sn->elapsed / sn->dur) : 0.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    int fw = (int)(bar_w * frac);
    if (fw > 0) {
        if (fw < 12) fw = 12;
        ui_fill_round(bar_x, bar_y, fw, bar_h, 6, c_hint);
    }

    /* Full-screen dark dimming veil so even bright artwork is comfortable in a dark room */
    int alpha = platform_dim_overlay_alpha();
    if (alpha > 0) {
        ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, (uint8_t)alpha });
    }
}

static void draw_now(const PlatformStatus *st, const EngineSnap *sn) {
    if (platform_is_dim_mode()) {
        draw_now_dim(sn);
        return;
    }

    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    char idx_str[48] = "";
    if (sn->valid && g_queue_n > 0) snprintf(idx_str, sizeof(idx_str), "正在播放  (%d / %d)", sn->track_idx + 1, g_queue_n);
    else snprintf(idx_str, sizeof(idx_str), "正在播放");
    ui_draw_text(F_S, idx_str, 24, 17, 360, ALIGN_LEFT, COL_WHITE);

    if (g_queue && sn->valid && sn->track_idx >= 0 && sn->track_idx < g_queue_n) {
        const char *u = g_queue[sn->track_idx].stream_url;
        if (strncmp(u, "http://", 7) != 0 && strncmp(u, "https://", 8) != 0) {
            int tw = ui_text_width(F_S, idx_str);
            draw_badge(24 + tw + 14, 19, "本地", COL_BADGE, COL_ACCENT);
        }
    }
    draw_status_right(st, NULL);

    SDL_Color accent = COL_ACCENT;
    SDL_Texture *cov = cover_get_tex(g_now_work.id, 1, &accent);

    SDL_Color glow = { accent.r, accent.g, accent.b, 38 };
    ui_fill_round(26, 76, 270, 270, 22, glow);

    if (cov) {
        SDL_Rect dst = { 36, 86, 250, 250 };
        SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
    } else {
        ui_draw_placeholder(36, 86, 250, 1);
    }

    int rx = 312;
    int rw = WIN_W - rx - 32;
    const char *track_title = (sn->valid && sn->track_idx >= 0 && sn->track_idx < g_queue_n)
                              ? g_queue[sn->track_idx].title : "";

    ui_draw_text_wrap(F_M, g_now_work.title, rx, 90, rw, 78, COL_WHITE);
    ui_draw_text_wrap(F_S, track_title, rx, 182, rw, 68, accent);

    char meta[384];
    if (g_now_work.vas[0]) snprintf(meta, sizeof(meta), "%.140s  ·  %.220s", g_now_work.circle, g_now_work.vas);
    else                   snprintf(meta, sizeof(meta), "%.255s", g_now_work.circle);
    ui_draw_text(F_XS, meta, rx, 266, rw, ALIGN_LEFT, COL_GRAY);

    if (sn->error[0]) {
        ui_draw_text(F_XS, sn->error, rx, 302, rw, ALIGN_LEFT, COL_ERR);
    } else if (sn->buffering) {
        ui_draw_text(F_XS, "正在缓冲音频流...", rx, 302, rw, ALIGN_LEFT, accent);
    } else if (sn->ended) {
        ui_draw_text(F_XS, "播放结束", rx, 302, rw, ALIGN_LEFT, COL_GRAY);
    }

    /* Lyric box: centered & compact */
    ui_fill_round(36, 358, WIN_W - 72, 236, 16, COL_PANEL);
    ui_rect_outline(36, 358, WIN_W - 72, 236, 1, (SDL_Color){ 48, 56, 76, 255 });
    draw_lyric_block(36, 358, WIN_W - 72, 236,
                     F_XS, F_L, 10, 128,
                     COL_DIM, COL_WHITE, COL_GRAY, COL_DIM, sn);

    /* Progress bar */
    char t_cur[24], t_dur[24];
    fmt_time(sn->elapsed, t_cur, sizeof(t_cur));
    fmt_time(sn->dur, t_dur, sizeof(t_dur));

    ui_draw_text(F_S, t_cur, 36, 616, 160, ALIGN_LEFT, COL_WHITE);
    ui_draw_text(F_S, sn->paused ? "已暂停" : (sn->buffering ? "缓冲中" : "播放中"),
                 WIN_W / 2, 616, 200, ALIGN_CENTER, sn->paused ? COL_GRAY : accent);
    ui_draw_text(F_S, sn->dur > 0 ? t_dur : "--:--", WIN_W - 36, 616, 160, ALIGN_RIGHT, COL_WHITE);

    int bar_x = 36, bar_y = 660, bar_w = WIN_W - 72, bar_h = 14;
    ui_fill_round(bar_x, bar_y, bar_w, bar_h, 7, (SDL_Color){ 42, 48, 66, 255 });
    double frac = (sn->dur > 0.0) ? (sn->elapsed / sn->dur) : 0.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    int fw = (int)(bar_w * frac);
    if (fw > 0) {
        if (fw < 14) fw = 14;
        ui_fill_round(bar_x, bar_y, fw, bar_h, 7, accent);
    }

    draw_footer("A 暂停/播  左右 ±10s  L1/R1 切轨  Start 暗屏专注  B 返回  Select 息屏");
}

static void draw_menu_overlay(void) {
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 150 });
    int mw = 500, mh = 454;
    int mx = (WIN_W - mw) / 2, my = (WIN_H - mh) / 2;
    ui_fill_round(mx, my, mw, mh, 16, COL_BAR);
    ui_rect_outline(mx, my, mw, mh, 2, COL_ACCENT);
    ui_draw_text(F_M, "功能菜单", WIN_W / 2, my + 22, 300, ALIGN_CENTER, COL_WHITE);

    char dl_item[64];
    if (g_dl_stats.has_active || g_dl_stats.queued_jobs > 0) {
        snprintf(dl_item, sizeof(dl_item), "下载管理 (进行中 %d)",
                 g_dl_stats.active_jobs + g_dl_stats.queued_jobs);
    } else if (g_local_count > 0) {
        snprintf(dl_item, sizeof(dl_item), "下载管理 (本地 %d 部)", g_local_count);
    } else {
        snprintf(dl_item, sizeof(dl_item), "下载管理");
    }

    char cpu_item[64];
    snprintf(cpu_item, sizeof(cpu_item), "CPU: %s", platform_cpu_mode_label(platform_cpu_get_mode()));

    const char *items[MENU_ITEMS] = {
        dl_item,
        g_scr == SCR_NOW ? "返回作品列表" : "重新登录服务器",
        "刷新当前页面",
        platform_led_get_override() ? "全局灯光: 开" : "全局灯光: 关",
        cpu_item,
        "退出 Kikoeru"
    };
    for (int i = 0; i < MENU_ITEMS; i++) {
        int iy = my + 78 + i * 58;
        int sel = (i == g_menu_sel);
        ui_fill_round(mx + 24, iy, mw - 48, 48, 10, sel ? COL_CARD_SEL : COL_CARD);
        if (sel) ui_rect_outline(mx + 24, iy, mw - 48, 48, 2, COL_ACCENT);
        int is_accent = ((i == 0 && (g_dl_stats.has_active || g_dl_stats.queued_jobs > 0)) ||
                         (i == 3 && platform_led_get_override()) ||
                         (i == 4 && platform_cpu_get_mode() != CPU_MODE_DEFAULT));
        SDL_Color tc = sel ? COL_WHITE : (is_accent ? COL_ACCENT : COL_GRAY);
        ui_draw_text(F_S, items[i], WIN_W / 2, iy + 10, mw - 72, ALIGN_CENTER, tc);
    }
}

static void draw_modal_overlay(void) {
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 165 });
    int mw = 640;
    int mh = 152 + g_modal_count * 56;
    if (mh > WIN_H - 60) mh = WIN_H - 60;
    int mx = (WIN_W - mw) / 2;
    int my = (WIN_H - mh) / 2;

    ui_fill_round(mx, my, mw, mh, 16, COL_BAR);
    ui_rect_outline(mx, my, mw, mh, 2, COL_ACCENT);
    ui_draw_text(F_M, g_modal_title, WIN_W / 2, my + 20, mw - 48, ALIGN_CENTER, COL_WHITE);
    ui_draw_text_wrap_align(F_XS, g_modal_sub, mx + 28, my + 64, mw - 56, 54, ALIGN_CENTER, COL_GRAY);

    int list_y = my + 126;
    for (int i = 0; i < g_modal_count; i++) {
        int iy = list_y + i * 56;
        int sel = (i == g_modal_sel);
        SDL_Color bg = sel ? (g_modal_danger[i] ? COL_ERR_BG : COL_CARD_SEL) : COL_CARD;
        SDL_Color bd = g_modal_danger[i] ? COL_ERR : COL_ACCENT;
        SDL_Color fg = g_modal_danger[i] ? (sel ? COL_WHITE : COL_ERR) : (sel ? COL_WHITE : COL_GRAY);
        ui_fill_round(mx + 28, iy, mw - 56, 46, 10, bg);
        if (sel) ui_rect_outline(mx + 28, iy, mw - 56, 46, 2, bd);
        ui_draw_text(F_S, g_modal_labels[i], WIN_W / 2, iy + 9, mw - 80, ALIGN_CENTER, fg);
    }
}

static void draw_toast_overlay(void) {
    if (!g_toast[0] || SDL_GetTicks() >= g_toast_until) return;
    int tw = ui_text_width(F_S, g_toast) + 56;
    if (tw < 240) tw = 240;
    if (tw > WIN_W - 80) tw = WIN_W - 80;
    int tx = (WIN_W - tw) / 2;
    ui_fill_round(tx, WIN_H - 110, tw, 46, 12, (SDL_Color){ 20, 24, 34, 235 });
    ui_rect_outline(tx, WIN_H - 110, tw, 46, 1, COL_ACCENT);
    ui_draw_text(F_S, g_toast, WIN_W / 2, WIN_H - 99, tw - 24, ALIGN_CENTER, COL_WHITE);
}

static void crash_handler(int sig) {
    char buf[32] = "FATAL: caught signal ";
    size_t pos = 21;
    int s = sig < 0 ? 0 : sig;
    if (s >= 10) buf[pos++] = (char)('0' + (s / 10) % 10);
    buf[pos++] = (char)('0' + (s % 10));
    buf[pos++] = '\n';
    ssize_t w = write(STDERR_FILENO, buf, pos);
    (void)w;
    _exit(128 + s);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGSEGV, crash_handler);
    signal(SIGABRT, crash_handler);
    signal(SIGBUS, crash_handler);
    signal(SIGFPE, crash_handler);

    platform_load_buttons("buttons.ini");

    kikoeru_load_config("config.ini", &g_cfg);
    kikoeru_init(&g_api_cli, &g_cfg);
    kikoeru_init(&g_cover_cli, &g_cfg);
    dl_init(&g_cfg, g_cfg.download_dir);
    refresh_local_cache();
    g_last_dl_gen = dl_index_generation();

    if (ui_init(WIN_W, WIN_H, "Kikoeru Brick") != 0) {
        fprintf(stderr, "ui_init failed\n");
        dl_shutdown();
        return 1;
    }
    platform_led_init();
    platform_cpu_init();
    settings_load();

    if (engine_init() != 0) {
        fprintf(stderr, "engine_init failed\n");
        platform_cpu_shutdown();
        platform_led_shutdown();
        dl_shutdown();
        ui_shutdown();
        return 1;
    }

    pthread_create(&g_cover_thr, NULL, cover_thread_fn, NULL);
    pthread_create(&g_api_thr, NULL, api_thread_fn, NULL);

    api_post_login_works(TAB_LATEST, g_page);

    PlatformStatus pst = {0};
    int held_dir = -1;
    Uint32 next_repeat = 0;
    Uint32 next_dl_poll = 0;

    while (!g_want_quit) {
        cover_drain_dead_textures();

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            InputEvent ie;
            platform_translate_event(&ev, &ie);
            if (ie.kind == INPUT_QUIT) {
                g_want_quit = 1;
            } else if (ie.kind == INPUT_PRESS) {
                handle_press(ie.btn);
            } else if (ie.kind == INPUT_DIR_PRESS) {
                handle_dir(ie.btn);
                held_dir = ie.btn;
                next_repeat = SDL_GetTicks() + 340;
            } else if (ie.kind == INPUT_DIR_RELEASE) {
                if (held_dir == ie.btn) held_dir = -1;
            }
        }

        Uint32 now = SDL_GetTicks();
        if (held_dir >= 0 && !platform_is_screen_off() && !platform_is_dim_mode() && now >= next_repeat) {
            handle_dir(held_dir);
            next_repeat = now + 90;
        }

        /* Poll async API results */
        pthread_mutex_lock(&g_amu);
        if (g_works_ready) {
            g_works_ready = 0;
            kikoeru_work_page_free(&g_works);
            g_works = g_res_works;
            memset(&g_res_works, 0, sizeof(g_res_works));
            g_works_sel = 0;
            g_works_scroll = 0;
            if (g_works_rc != 0) {
                snprintf(g_works_err, sizeof(g_works_err), "%s",
                         g_res_works_err[0] ? g_res_works_err : "请求作品列表失败");
                if (g_startup_first_fetch) {
                    g_startup_first_fetch = 0;
                    if (g_local_count > 0) {
                        g_tab = UI_TAB_LOCAL;
                        for (int i = 0; i < g_local_count && i < 6; i++) {
                            cover_enqueue(g_local_works[i].work.id, 0);
                        }
                        show_toast("离线模式：已切换到本地已下载");
                    }
                }
            } else {
                g_logged_in = 1;
                g_startup_first_fetch = 0;
                g_works_err[0] = '\0';
                for (int i = 0; i < g_works.count && i < 6; i++) {
                    cover_enqueue(g_works.items[i].id, 0);
                }
            }
        }
        if (g_tracks_ready) {
            g_tracks_ready = 0;
            if (!g_tracks_local_mode) {
                kikoeru_track_tree_free(&g_tree);
                g_tree = g_res_tracks;
                memset(&g_res_tracks, 0, sizeof(g_res_tracks));
                g_stack_depth = 0;
                g_cur_parent = -1;
                rebuild_track_display();
                if (g_tracks_rc != 0) {
                    snprintf(g_tracks_err, sizeof(g_tracks_err), "%s",
                             g_res_tracks_err[0] ? g_res_tracks_err : "加载目录失败");
                } else {
                    g_tracks_err[0] = '\0';
                }
            } else {
                kikoeru_track_tree_free(&g_res_tracks);
            }
        }
        if (g_lrc_ready) {
            g_lrc_ready = 0;
            kikoeru_lyric_list_free(&g_now_lrc);
            g_now_lrc = g_res_lrc;
            memset(&g_res_lrc, 0, sizeof(g_res_lrc));
            g_now_lrc_wid = g_lrc_work_id;
            g_now_lrc_tidx = g_lrc_track_idx;
        }
        pthread_mutex_unlock(&g_amu);

        /* Poll local download manager updates */
        uint32_t cur_dl_gen = dl_index_generation();
        if (cur_dl_gen != g_last_dl_gen) {
            g_last_dl_gen = cur_dl_gen;
            refresh_local_cache();
            cover_invalidate_failed();
            if (g_tab == UI_TAB_LOCAL) {
                for (int i = 0; i < g_local_count && i < 6; i++) {
                    cover_enqueue(g_local_works[i].work.id, 0);
                }
            }
        } else if (now >= next_dl_poll) {
            next_dl_poll = now + 250;
            if (g_dl_stats.has_active || g_scr == SCR_DL_QUEUE || g_tab == UI_TAB_LOCAL) {
                dl_get_stats(&g_dl_stats);
                if (g_scr == SCR_DL_QUEUE) {
                    g_dl_job_n = dl_get_jobs(g_dl_jobs, DL_QUEUE_MAX);
                }
            }
        }

        EngineSnap sn;
        engine_snapshot(&sn);
        if (sn.valid && (sn.work_id != g_last_snap_wid || sn.api_track_index != g_last_snap_tidx)) {
            g_last_snap_wid = sn.work_id;
            g_last_snap_tidx = sn.api_track_index;
            if (sn.work_id != g_now_lrc_wid || sn.api_track_index != g_now_lrc_tidx) {
                kikoeru_lyric_list_free(&g_now_lrc);
                LyricList local_ll = {0};
                if (dl_load_local_lrc(sn.work_id, sn.api_track_index, &local_ll) == 0) {
                    g_now_lrc = local_ll;
                    g_now_lrc_wid = sn.work_id;
                    g_now_lrc_tidx = sn.api_track_index;
                } else if (g_logged_in) {
                    api_post_lrc(sn.work_id, sn.api_track_index);
                } else {
                    g_now_lrc_wid = sn.work_id;
                    g_now_lrc_tidx = sn.api_track_index;
                }
            }
        }

        platform_poll_status(&pst);

        /* Smooth LED accent toward playing work cover (or selection in works list) */
        SDL_Color tgt_acc = COL_ACCENT;
        if (sn.valid && g_now_work.id > 0) {
            cover_peek_accent(g_now_work.id, &tgt_acc);
        } else if (g_scr == SCR_WORKS) {
            if (g_tab == UI_TAB_LOCAL && g_local_sel >= 0 && g_local_sel < g_local_count) {
                cover_peek_accent(g_local_works[g_local_sel].work.id, &tgt_acc);
            } else if (g_tab < UI_TAB_LOCAL && g_works_sel >= 0 && g_works_sel < g_works.count) {
                cover_peek_accent(g_works.items[g_works_sel].id, &tgt_acc);
            }
        }
        g_led_rgb[0] += ((float)tgt_acc.r - g_led_rgb[0]) * 0.12f;
        g_led_rgb[1] += ((float)tgt_acc.g - g_led_rgb[1]) * 0.12f;
        g_led_rgb[2] += ((float)tgt_acc.b - g_led_rgb[2]) * 0.12f;
        SDL_Color smooth_acc = {
            (uint8_t)(g_led_rgb[0] + 0.5f),
            (uint8_t)(g_led_rgb[1] + 0.5f),
            (uint8_t)(g_led_rgb[2] + 0.5f),
            255
        };

        float vu_l = 0.0f, vu_r = 0.0f;
        engine_get_vu(&vu_l, &vu_r);
        int is_playing = (sn.valid && !sn.paused && !sn.buffering && !sn.ended);
        int low_power_dim = (platform_is_screen_off() || platform_is_dim_mode());
        platform_led_update(smooth_acc, vu_l, vu_r, is_playing, low_power_dim, pst.bat_pct, pst.charging);

        if (platform_is_screen_off()) {
            SDL_Delay(40);
            continue;
        }

        SDL_Renderer *ren = ui_renderer();
        SDL_Color bg = (g_scr == SCR_NOW && platform_is_dim_mode()) ? COL_BG_DIM : COL_BG;
        SDL_SetRenderDrawColor(ren, bg.r, bg.g, bg.b, 255);
        SDL_RenderClear(ren);

        if (g_scr == SCR_WORKS)         draw_works(&pst, &sn);
        else if (g_scr == SCR_TRACKS)    draw_tracks(&pst, &sn);
        else if (g_scr == SCR_DL_QUEUE)  draw_dl_queue(&pst);
        else                             draw_now(&pst, &sn);

        if (g_menu_open) draw_menu_overlay();
        if (g_modal_open) draw_modal_overlay();
        draw_toast_overlay();

        SDL_RenderPresent(ren);
        SDL_Delay(16);
    }

    platform_restore_brightness();
    platform_cpu_shutdown();
    platform_led_shutdown();

    engine_shutdown();
    dl_shutdown();

    pthread_mutex_lock(&g_amu);
    g_api_quit = 1;
    pthread_cond_broadcast(&g_acv);
    pthread_mutex_unlock(&g_amu);
    pthread_join(g_api_thr, NULL);

    cover_shutdown();

    kikoeru_work_page_free(&g_works);
    kikoeru_work_page_free(&g_res_works);
    kikoeru_track_tree_free(&g_tree);
    kikoeru_track_tree_free(&g_res_tracks);
    kikoeru_lyric_list_free(&g_now_lrc);
    kikoeru_lyric_list_free(&g_res_lrc);
    free(g_queue);

    ui_shutdown();
    return 0;
}
