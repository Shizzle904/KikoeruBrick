#define _POSIX_C_SOURCE 200809L
#include "platform.h"
#include "ui_gfx.h"
#include "kikoeru.h"
#include "engine.h"
#include "download.h"
#include "usbaudio_link.h"
#include "ui_opt_popup.h"
#include "scr_hw.h"
#include "cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WIN_W 1024
#define WIN_H 768

typedef enum {
    SCR_WORKS = 0,
    SCR_TRACKS,
    SCR_NOW,
    SCR_DL_QUEUE,
    SCR_USB_AUDIO,
    SCR_USB_DAC_DETAIL,
    SCR_HW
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
static const SDL_Color COL_PURP     = { 188, 138, 255, 255 };
static const SDL_Color COL_PURP_BG  = { 54, 36, 84, 255 };

static const char *TAB_NAMES[UI_TAB_COUNT] = {
    "最新", "发售", "随机", "历史", "收藏", "本地"
};

/* ---------------- Toast & Dirty Flag ---------------- */
static char     g_toast[160];
static Uint32   g_toast_until = 0;
static int      g_ui_dirty = 1;

static void show_toast(const char *msg) {
    if (!msg) return;
    snprintf(g_toast, sizeof(g_toast), "%s", msg);
    g_toast_until = SDL_GetTicks() + 2400;
    g_ui_dirty = 1;
}

/* ---------------- Settings Persistence (LED, CPU, Eco, Sleep Action) ---------------- */
typedef enum {
    SLEEP_ACT_PAUSE = 0,
    SLEEP_ACT_POWEROFF,
    SLEEP_ACT_COUNT
} SleepAction;

static SleepAction   g_sleep_action = SLEEP_ACT_PAUSE;
static int           g_offline_mode = 0;
static int           g_net_fail_streak = 0;
static int           g_want_poweroff = 0;
static int           g_keep_awake_cfg = 1; /* Prevent Stock OS suspend & grab Power key (default ON) */

/* USB Audio linkage & SoC Oversampling settings & state */
#define USB_OPT_COUNT 8
static UsbLinkConfig g_usb_cfg = { 1, 1, 1, USB_HOTPLUG_MODE_FULL, USB_DIM_EQ_NONE };
static ScreenMode    g_usb_prev_scr = SCR_WORKS;
static ScreenMode    g_hw_prev_scr = SCR_WORKS;
static ScreenMode    g_dac_detail_prev_scr = SCR_USB_AUDIO;
static int           g_usb_sel = 0;
static UsbDacDetail  g_dac_detail;
static int           g_dac_detail_scroll = 0;
static int           g_dim_eq_applied = 0;
static int           g_dim_eq_saved_is_builtin = 0;
static char          g_dim_eq_saved_id[32] = "";
static OsOutMode     g_os_out_mode = OS_OUT_OFF;
static OsFilter      g_os_filter = OS_FLT_SOXR_LIN;
static OsMult        g_os_mult = OS_MULT_MAX;
static OsDsdMode     g_os_dsd_mode = OS_DSD_MODE_NATIVE;
static int           g_os_headroom = OS_HR_TRUE_PEAK;
static int           g_dop_saved_eq = -1;

static void apply_usb_audio_route(int force_pause) {
    EngineAudioConfig ecfg;
    memset(&ecfg, 0, sizeof(ecfg));
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    if (ust.daemon_alive && g_usb_cfg.enabled && ust.connected && ust.card_index >= 0) {
        /* Priority 1: External USB DAC exclusive direct (PCM up to 384 kHz + Native DSD / DoP) */
        ecfg.out_route = ENGINE_ROUTE_USB;
        ecfg.use_usb = 1;
        ecfg.allow_dsd = 1;
        ecfg.card_index = ust.card_index;
        ecfg.hi_res_32bit = g_usb_cfg.hi_res_32bit ? 1 : 0;
        ecfg.native_rate = g_usb_cfg.native_rate ? 1 : 0;
        ecfg.num_supported_rates = ust.num_supported_rates;
        if (ecfg.num_supported_rates > 16) ecfg.num_supported_rates = 16;
        for (int i = 0; i < ecfg.num_supported_rates; i++) {
            ecfg.supported_rates[i] = ust.supported_rates[i];
        }
        ecfg.dac_fmt_mask = ust.dac_fmt_mask;
        ecfg.max_native_dsd_osr = ust.max_native_dsd_osr;
        ecfg.sw_vol_fallback = ust.sw_vol_fallback ? 1 : 0;
        ecfg.oversample_out_mode = g_os_out_mode;
        ecfg.oversample_filter = g_os_filter;
        ecfg.oversample_mult = g_os_mult;
        ecfg.oversample_dsd_mode = g_os_dsd_mode;
        ecfg.oversample_headroom = g_os_headroom;

        /* DoP/Native DSD requires bit-exact passthrough: auto-bypass USB EQ while DSD is active */
        int want_dop = (os_out_meta(g_os_out_mode)->is_dsd && !ust.sw_vol_fallback && g_usb_cfg.hi_res_32bit);
        if (want_dop) {
            if (g_dop_saved_eq < 0 && ust.eq_enabled) {
                g_dop_saved_eq = 1;
                usbaudio_link_set_eq_enabled_for(0, 0);
            }
        } else if (g_dop_saved_eq >= 0) {
            int restore = g_dop_saved_eq;
            g_dop_saved_eq = -1;
            if (restore) usbaudio_link_set_eq_enabled_for(0, 1);
        }
    } else if (ust.builtin_card_index >= 0) {
        /* Priority 2: Built-in audiocodec exclusive 24-bit lossless direct (Route A, PCM only) */
        if (g_dop_saved_eq >= 0) {
            int restore = g_dop_saved_eq;
            g_dop_saved_eq = -1;
            if (restore && ust.daemon_alive) usbaudio_link_set_eq_enabled_for(0, 1);
        }
        ecfg.out_route = ENGINE_ROUTE_BUILTIN_DIRECT;
        ecfg.use_usb = 0;
        ecfg.allow_dsd = 0;
        ecfg.card_index = ust.builtin_card_index;
        ecfg.hi_res_32bit = g_usb_cfg.hi_res_32bit ? 1 : 0;
        ecfg.native_rate = g_usb_cfg.native_rate ? 1 : 0;
        ecfg.num_supported_rates = ust.num_builtin_rates;
        if (ecfg.num_supported_rates > 16) ecfg.num_supported_rates = 16;
        for (int i = 0; i < ecfg.num_supported_rates; i++) {
            ecfg.supported_rates[i] = ust.builtin_rates[i];
        }
        ecfg.dac_fmt_mask = ust.builtin_fmt_mask ? ust.builtin_fmt_mask : (ENGINE_DAC_FMT_S16 | ENGINE_DAC_FMT_S24);
        ecfg.max_native_dsd_osr = 0;
        ecfg.sw_vol_fallback = 0;
        ecfg.oversample_out_mode = g_os_out_mode;
        ecfg.oversample_filter = g_os_filter;
        ecfg.oversample_mult = g_os_mult;
        ecfg.oversample_dsd_mode = OS_DSD_MODE_NATIVE;
        ecfg.oversample_headroom = g_os_headroom;
    } else if (g_dop_saved_eq >= 0) {
        int restore = g_dop_saved_eq;
        g_dop_saved_eq = -1;
        if (restore && ust.daemon_alive) usbaudio_link_set_eq_enabled_for(0, 1);
    }
    engine_reconfigure_audio(&ecfg, force_pause);
}

static void set_dim_mode_with_eq(int on) {
    int was_dim = platform_is_dim_mode();
    platform_set_dim_mode(on);
    if (on && !was_dim) {
        if (g_usb_cfg.dim_eq_preset != USB_DIM_EQ_NONE && usbaudio_link_is_eq_ready(&g_usb_cfg)) {
            const char *target_id = usbaudio_link_dim_eq_preset_id(g_usb_cfg.dim_eq_preset);
            if (target_id) {
                UsbLinkState ust;
                usbaudio_link_get_state(&ust);
                int is_bi = !(g_usb_cfg.enabled && ust.connected);
                g_dim_eq_saved_is_builtin = is_bi;
                snprintf(g_dim_eq_saved_id, sizeof(g_dim_eq_saved_id), "%s",
                         is_bi ? ust.builtin_active_preset_id : ust.active_preset_id);
                if (usbaudio_link_select_preset_by_id_for(is_bi, target_id) == 0) {
                    g_dim_eq_applied = 1;
                }
            }
        }
    } else if (!on && was_dim) {
        if (g_dim_eq_applied) {
            g_dim_eq_applied = 0;
            if (usbaudio_link_daemon_alive() && g_dim_eq_saved_id[0]) {
                usbaudio_link_select_preset_by_id_for(g_dim_eq_saved_is_builtin, g_dim_eq_saved_id);
            }
            g_dim_eq_saved_id[0] = '\0';
        }
    }
}

static void settings_load(void) {
    FILE *f = fopen("kikoeru.cfg", "r");
    if (!f) f = fopen("led.cfg", "r");
    if (!f) return;
    char line[64];
    int has_os_v2 = 0;
    int legacy_os_algo = -1;
    while (fgets(line, sizeof(line), f)) {
        int v = 0;
        if (sscanf(line, "led_override=%d", &v) == 1) {
            platform_led_set_override(v != 0);
        } else if (sscanf(line, "cpu_uv_mode=%d", &v) == 1) {
            if (v >= 0 && v < CPU_UV_COUNT) {
                platform_cpu_uv_set_mode((CpuUvMode)v);
            }
        } else if (sscanf(line, "cpu_mode=%d", &v) == 1) {
            if (v >= 0 && v < CPU_MODE_COUNT) {
                platform_cpu_set_mode((CpuMode)v);
            }
        } else if (sscanf(line, "eco_mode=%d", &v) == 1) {
            if (v >= 0 && v < ECO_MODE_COUNT) {
                platform_eco_set_mode((EcoMode)v);
            }
        } else if (sscanf(line, "sleep_action=%d", &v) == 1) {
            if (v >= 0 && v < SLEEP_ACT_COUNT) {
                g_sleep_action = (SleepAction)v;
            }
        } else if (sscanf(line, "usb_link_enabled=%d", &v) == 1) {
            g_usb_cfg.enabled = (v != 0);
        } else if (sscanf(line, "usb_hi_res_32bit=%d", &v) == 1) {
            g_usb_cfg.hi_res_32bit = (v != 0);
        } else if (sscanf(line, "usb_native_rate=%d", &v) == 1) {
            g_usb_cfg.native_rate = (v != 0);
        } else if (sscanf(line, "usb_hotplug_mode=%d", &v) == 1) {
            if (v >= 0 && v < USB_HOTPLUG_MODE_COUNT) g_usb_cfg.hotplug_mode = v;
        } else if (sscanf(line, "usb_dim_eq_preset=%d", &v) == 1) {
            if (v >= 0 && v < USB_DIM_EQ_COUNT) g_usb_cfg.dim_eq_preset = v;
        } else if (sscanf(line, "keep_awake=%d", &v) == 1) {
            g_keep_awake_cfg = (v != 0);
        } else if (sscanf(line, "os_out_mode=%d", &v) == 1) {
            if (v >= 0 && v < OS_OUT_COUNT) { g_os_out_mode = (OsOutMode)v; has_os_v2 = 1; }
        } else if (sscanf(line, "os_filter=%d", &v) == 1) {
            if (v >= 0 && v < OS_FLT_COUNT) { g_os_filter = (OsFilter)v; has_os_v2 = 1; }
        } else if (sscanf(line, "os_algo=%d", &v) == 1) {
            legacy_os_algo = v;
        } else if (sscanf(line, "os_mult=%d", &v) == 1) {
            if (v >= 0 && v < OS_MULT_COUNT) g_os_mult = (OsMult)v;
        } else if (sscanf(line, "os_dsd_mode=%d", &v) == 1) {
            if (v >= 0 && v < OS_DSD_MODE_COUNT) g_os_dsd_mode = (OsDsdMode)v;
        } else if (sscanf(line, "os_headroom=%d", &v) == 1) {
            if (v >= 0 && v < OS_HR_COUNT) g_os_headroom = v;
        }
    }
    fclose(f);
    if (!has_os_v2 && legacy_os_algo >= 0) {
        os_migrate_legacy_algo(legacy_os_algo, &g_os_out_mode, &g_os_filter);
    }
    g_os_filter = os_normalize_filter_for_out(g_os_filter, g_os_out_mode);
}

static void settings_save(void) {
    FILE *f = fopen("kikoeru.cfg.tmp", "w");
    if (!f) return;
    fprintf(f,
            "led_override=%d\ncpu_uv_mode=%d\ncpu_mode=%d\neco_mode=%d\nsleep_action=%d\n"
            "usb_link_enabled=%d\nusb_hi_res_32bit=%d\nusb_native_rate=%d\n"
            "usb_hotplug_mode=%d\nusb_dim_eq_preset=%d\nkeep_awake=%d\n"
            "os_out_mode=%d\nos_filter=%d\nos_mult=%d\nos_dsd_mode=%d\nos_headroom=%d\n",
            platform_led_get_override() ? 1 : 0,
            (int)platform_cpu_uv_get_mode(),
            (int)platform_cpu_get_mode(),
            (int)platform_eco_get_mode(),
            (int)g_sleep_action,
            g_usb_cfg.enabled ? 1 : 0,
            g_usb_cfg.hi_res_32bit ? 1 : 0,
            g_usb_cfg.native_rate ? 1 : 0,
            g_usb_cfg.hotplug_mode,
            g_usb_cfg.dim_eq_preset,
            g_keep_awake_cfg ? 1 : 0,
            (int)g_os_out_mode,
            (int)g_os_filter,
            (int)g_os_mult,
            (int)g_os_dsd_mode,
            g_os_headroom);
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

/* ---------------- Cover LRU Cache + 2x Async Loader + Disk Thumb Cache (P5) ---------------- */
#define COVER_CACHE_N 48
#define COVER_QUEUE_N 32
#define COVER_WORKERS 2

typedef struct {
    int work_id;
    int is_main;
    int valid;
    int failed;
    Uint32 last_used;
    uint8_t *rgba;
    uint8_t *blur_rgba;
    int w, h;
    SDL_Color accent;
    SDL_Texture *tex;
    SDL_Texture *blur_tex;
} CoverSlot;

typedef struct {
    int work_id;
    int is_main;
} CoverReq;

static CoverSlot g_covers[COVER_CACHE_N];
static CoverReq  g_cqueue[COVER_QUEUE_N];
static int       g_cq_count = 0;
static SDL_Texture *g_dead_tex[96];
static int       g_dead_tex_n = 0;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ccv = PTHREAD_COND_INITIALIZER;
static pthread_t g_cover_thr[COVER_WORKERS];
static int       g_cover_quit = 0;
static volatile uint32_t g_cover_gen = 0;
static KikoeruClient g_cover_cli;

static int cover_disk_cache_read(int work_id, uint8_t **data, size_t *len) {
    char p[128];
    snprintf(p, sizeof(p), "./cache/covers/%d_thumb.img", work_id);
    struct stat st;
    if (stat(p, &st) != 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) return -1;
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    uint8_t *buf = malloc((size_t)st.st_size);
    if (!buf) { fclose(f); return -1; }
    size_t nr = fread(buf, 1, (size_t)st.st_size, f);
    fclose(f);
    if (nr != (size_t)st.st_size) { free(buf); return -1; }
    *data = buf;
    *len = nr;
    return 0;
}

static void cover_disk_cache_write(int work_id, const uint8_t *data, size_t len) {
    if (!data || len == 0 || len > 2 * 1024 * 1024) return;
    mkdir("./cache", 0755);
    mkdir("./cache/covers", 0755);
    char tmp[144], dst[128];
    snprintf(dst, sizeof(dst), "./cache/covers/%d_thumb.img", work_id);
    snprintf(tmp, sizeof(tmp), "./cache/covers/%d_thumb.tmp", work_id);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    if (fwrite(data, 1, len, f) == len && fflush(f) == 0 && fclose(f) == 0) {
        rename(tmp, dst);
    } else {
        fclose(f);
        unlink(tmp);
    }
}

static void cover_clear_queue(void) {
    pthread_mutex_lock(&g_cmu);
    g_cq_count = 0;
    pthread_mutex_unlock(&g_cmu);
}

static void cover_drain_dead_textures(void) {
    SDL_Texture *local[96];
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
        if (g_dead_tex_n < 96) {
            g_dead_tex[g_dead_tex_n++] = g_covers[best].tex;
        }
    }
    if (g_covers[best].blur_tex) {
        if (g_dead_tex_n < 96) {
            g_dead_tex[g_dead_tex_n++] = g_covers[best].blur_tex;
        }
    }
    free(g_covers[best].rgba);
    free(g_covers[best].blur_rgba);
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
        int from_net = 0;
        int rc = dl_read_local_cover(req.work_id, req.is_main, &raw, &raw_len);
        if (rc != 0 && !req.is_main) {
            rc = cover_disk_cache_read(req.work_id, &raw, &raw_len);
        }
        if (rc != 0 && !g_offline_mode) {
            rc = kikoeru_fetch_cover(&local_cli, req.work_id, type, &raw, &raw_len);
            if (rc == 0) from_net = 1;
        }
        if (from_net && !req.is_main && raw && raw_len > 0) {
            cover_disk_cache_write(req.work_id, raw, raw_len);
        }
        uint8_t *rgba = NULL;
        uint8_t *blur_rgba = NULL;
        int iw = 0, ih = 0;
        SDL_Color accent = COL_ACCENT;
        if (rc == 0 && raw && raw_len > 0) {
            int target = req.is_main ? 380 : 160;
            int radius = req.is_main ? 18 : 12;
            rgba = ui_decode_image_rgba(raw, raw_len, target, radius, &iw, &ih, &accent);
            if (rgba && req.is_main) {
                blur_rgba = ui_make_blur_rgba(rgba, iw, ih, 40);
            }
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
            s->blur_rgba = blur_rgba;
            s->w = iw;
            s->h = ih;
            s->accent = accent;
            s->last_used = SDL_GetTicks();
            g_cover_gen++;
        } else {
            free(rgba);
            free(blur_rgba);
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
    /* LIFO / visible-first: insert at head so current visible covers always load first */
    if (g_cq_count >= COVER_QUEUE_N) {
        g_cq_count = COVER_QUEUE_N - 1;
    }
    if (g_cq_count > 0) {
        memmove(&g_cqueue[1], &g_cqueue[0], (size_t)g_cq_count * sizeof(CoverReq));
    }
    g_cqueue[0] = (CoverReq){ work_id, is_main };
    g_cq_count++;
    pthread_cond_signal(&g_ccv);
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

static SDL_Texture *cover_get_blur_tex(int work_id) {
    SDL_Texture *ret = NULL;
    pthread_mutex_lock(&g_cmu);
    int idx = cover_find_slot_locked(work_id, 1);
    if (idx >= 0) {
        CoverSlot *s = &g_covers[idx];
        s->last_used = SDL_GetTicks();
        if (!s->failed) {
            if (!s->blur_tex && s->blur_rgba) {
                s->blur_tex = ui_tex_from_rgba(s->blur_rgba, 40, 40);
                free(s->blur_rgba);
                s->blur_rgba = NULL;
            }
            ret = s->blur_tex;
        }
    }
    pthread_mutex_unlock(&g_cmu);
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
    for (int i = 0; i < COVER_WORKERS; i++) {
        pthread_join(g_cover_thr[i], NULL);
    }
    cover_drain_dead_textures();
    for (int i = 0; i < COVER_CACHE_N; i++) {
        if (g_covers[i].tex) SDL_DestroyTexture(g_covers[i].tex);
        if (g_covers[i].blur_tex) SDL_DestroyTexture(g_covers[i].blur_tex);
        free(g_covers[i].rgba);
        free(g_covers[i].blur_rgba);
    }
    memset(g_covers, 0, sizeof(g_covers));
}

/* ---------------- Async API Worker (P5: separate slots + generation guards) ---------------- */
static pthread_mutex_t g_amu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_acv = PTHREAD_COND_INITIALIZER;
static pthread_t       g_api_thr;
static int             g_api_quit = 0;

static int            g_pend_works = 0; /* 0=none, 1=works, 2=login_works */
static KikoeruTab     g_req_tab = TAB_LATEST;
static int            g_req_page = 1;
static int            g_req_seed = 0;
static WorkFilterKind g_req_fkind = WORK_FILTER_NONE;
static char           g_req_fid[96] = "";
static int            g_works_req_gen = 0;

static int         g_pend_tracks = 0;
static int         g_req_tracks_wid = 0;
static int         g_tracks_req_gen = 0;

static int                g_pend_lrc = 0;
static int                g_req_lrc_wid = 0;
static int                g_req_lrc_tidx = 0;
static int                g_lrc_req_gen = 0;

static int                g_pend_hist = 0;
static HistorySyncPayload g_req_hist;

/* Completed results delivered to main thread */
static KikoeruClient g_api_cli;
static int         g_works_ready = 0;
static int         g_works_res_gen = 0;
static int         g_works_rc = 0;
static KikoeruTab  g_res_tab = TAB_LATEST;
static WorkPage    g_res_works;
static char        g_res_works_err[256];

static int         g_tracks_ready = 0;
static int         g_tracks_res_gen = 0;
static int         g_tracks_rc = 0;
static TrackTree   g_res_tracks;
static char        g_res_tracks_err[256];

static int         g_lrc_ready = 0;
static int         g_lrc_res_gen = 0;
static int         g_lrc_work_id = 0;
static int         g_lrc_track_idx = -1;
static LyricList   g_res_lrc;

static volatile int g_api_busy_works = 0;
static volatile int g_api_busy_tracks = 0;
static volatile int g_api_busy_lrc = 0;

static void api_post_login_works(KikoeruTab tab, int page) {
    cover_clear_queue();
    pthread_mutex_lock(&g_amu);
    g_pend_works = 2;
    g_req_tab = tab;
    g_req_page = page;
    g_req_seed = 0;
    g_req_fkind = WORK_FILTER_NONE;
    g_req_fid[0] = '\0';
    g_works_req_gen++;
    g_api_busy_works = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_works_ex(KikoeruTab tab, int page, int seed, WorkFilterKind fkind, const char *fid) {
    cover_clear_queue();
    pthread_mutex_lock(&g_amu);
    g_pend_works = 1;
    g_req_tab = tab;
    g_req_page = page;
    g_req_seed = seed;
    g_req_fkind = fkind;
    snprintf(g_req_fid, sizeof(g_req_fid), "%s", fid ? fid : "");
    g_works_req_gen++;
    g_api_busy_works = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_works(KikoeruTab tab, int page) {
    api_post_works_ex(tab, page, 0, WORK_FILTER_NONE, NULL);
}

static void api_post_tracks(int work_id) {
    pthread_mutex_lock(&g_amu);
    g_pend_tracks = 1;
    g_req_tracks_wid = work_id;
    g_tracks_req_gen++;
    g_api_busy_tracks = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_lrc(int work_id, int track_idx) {
    pthread_mutex_lock(&g_amu);
    g_pend_lrc = 1;
    g_req_lrc_wid = work_id;
    g_req_lrc_tidx = track_idx;
    g_lrc_req_gen++;
    g_api_busy_lrc = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void api_post_history(const HistorySyncPayload *p) {
    if (!p || p->work_id <= 0) return;
    pthread_mutex_lock(&g_amu);
    g_req_hist = *p;
    g_pend_hist = 1;
    pthread_cond_signal(&g_acv);
    pthread_mutex_unlock(&g_amu);
}

static void *api_thread_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_amu);
        while (!g_pend_works && !g_pend_tracks && !g_pend_lrc && !g_pend_hist && !g_api_quit) {
            pthread_cond_wait(&g_acv, &g_amu);
        }
        if (g_api_quit && !g_pend_hist) {
            pthread_mutex_unlock(&g_amu);
            break;
        }

        if (g_pend_hist) {
            HistorySyncPayload hp = g_req_hist;
            g_pend_hist = 0;
            pthread_mutex_unlock(&g_amu);

            int hrc = kikoeru_update_history(&g_api_cli, &hp);
            if (hrc != 0 && g_api_cli.last_http_status == 401 && kikoeru_login(&g_api_cli) == 0) {
                pthread_mutex_lock(&g_cmu);
                snprintf(g_cover_cli.token, sizeof(g_cover_cli.token), "%s", g_api_cli.token);
                pthread_mutex_unlock(&g_cmu);
                dl_set_token(g_api_cli.token);
                kikoeru_update_history(&g_api_cli, &hp);
            }
            continue;
        }

        if (g_pend_works) {
            int mode = g_pend_works;
            KikoeruTab tab = g_req_tab;
            int page = g_req_page;
            int seed = g_req_seed;
            WorkFilterKind fkind = g_req_fkind;
            char fid[96];
            snprintf(fid, sizeof(fid), "%s", g_req_fid);
            int gen = g_works_req_gen;
            g_pend_works = 0;
            pthread_mutex_unlock(&g_amu);

            WorkPage wp = {0};
            int wrc = -1;
            if (mode == 2) {
                int lrc = kikoeru_login(&g_api_cli);
                if (lrc == 0) {
                    pthread_mutex_lock(&g_cmu);
                    snprintf(g_cover_cli.token, sizeof(g_cover_cli.token), "%s", g_api_cli.token);
                    pthread_mutex_unlock(&g_cmu);
                    dl_set_token(g_api_cli.token);
                    wrc = kikoeru_fetch_works_seed(&g_api_cli, tab, page, seed, &wp);
                }
            } else {
                wrc = (fkind != WORK_FILTER_NONE)
                      ? kikoeru_fetch_works_filtered(&g_api_cli, fkind, fid, page, &wp)
                      : kikoeru_fetch_works_seed(&g_api_cli, tab, page, seed, &wp);
                if (wrc != 0 && g_api_cli.last_http_status == 401 && kikoeru_login(&g_api_cli) == 0) {
                    pthread_mutex_lock(&g_cmu);
                    snprintf(g_cover_cli.token, sizeof(g_cover_cli.token), "%s", g_api_cli.token);
                    pthread_mutex_unlock(&g_cmu);
                    dl_set_token(g_api_cli.token);
                    kikoeru_work_page_free(&wp);
                    wrc = (fkind != WORK_FILTER_NONE)
                          ? kikoeru_fetch_works_filtered(&g_api_cli, fkind, fid, page, &wp)
                          : kikoeru_fetch_works_seed(&g_api_cli, tab, page, seed, &wp);
                }
            }

            pthread_mutex_lock(&g_amu);
            if (gen == g_works_req_gen) {
                kikoeru_work_page_free(&g_res_works);
                g_res_works = wp;
                g_res_tab = tab;
                g_works_rc = wrc;
                g_works_res_gen = gen;
                snprintf(g_res_works_err, sizeof(g_res_works_err), "%s", g_api_cli.last_error);
                g_works_ready = 1;
                g_api_busy_works = 0;
            } else {
                kikoeru_work_page_free(&wp);
            }
            pthread_mutex_unlock(&g_amu);
        } else if (g_pend_tracks) {
            int work_id = g_req_tracks_wid;
            int gen = g_tracks_req_gen;
            g_pend_tracks = 0;
            pthread_mutex_unlock(&g_amu);

            TrackTree tt = {0};
            int trc = kikoeru_fetch_tracks(&g_api_cli, work_id, &tt);
            if (trc != 0 && g_api_cli.last_http_status == 401 && kikoeru_login(&g_api_cli) == 0) {
                pthread_mutex_lock(&g_cmu);
                snprintf(g_cover_cli.token, sizeof(g_cover_cli.token), "%s", g_api_cli.token);
                pthread_mutex_unlock(&g_cmu);
                dl_set_token(g_api_cli.token);
                kikoeru_track_tree_free(&tt);
                trc = kikoeru_fetch_tracks(&g_api_cli, work_id, &tt);
            }

            pthread_mutex_lock(&g_amu);
            if (gen == g_tracks_req_gen) {
                kikoeru_track_tree_free(&g_res_tracks);
                g_res_tracks = tt;
                g_tracks_rc = trc;
                g_tracks_res_gen = gen;
                snprintf(g_res_tracks_err, sizeof(g_res_tracks_err), "%s", g_api_cli.last_error);
                g_tracks_ready = 1;
                g_api_busy_tracks = 0;
            } else {
                kikoeru_track_tree_free(&tt);
            }
            pthread_mutex_unlock(&g_amu);
        } else if (g_pend_lrc) {
            int work_id = g_req_lrc_wid;
            int track_idx = g_req_lrc_tidx;
            int gen = g_lrc_req_gen;
            g_pend_lrc = 0;
            pthread_mutex_unlock(&g_amu);

            LyricList ll = {0};
            int lrc_rc = kikoeru_fetch_lrc(&g_api_cli, work_id, track_idx, &ll);
            if (lrc_rc != 0 && g_api_cli.last_http_status == 401 && kikoeru_login(&g_api_cli) == 0) {
                pthread_mutex_lock(&g_cmu);
                snprintf(g_cover_cli.token, sizeof(g_cover_cli.token), "%s", g_api_cli.token);
                pthread_mutex_unlock(&g_cmu);
                dl_set_token(g_api_cli.token);
                kikoeru_lyric_list_free(&ll);
                kikoeru_fetch_lrc(&g_api_cli, work_id, track_idx, &ll);
            }

            pthread_mutex_lock(&g_amu);
            if (gen == g_lrc_req_gen) {
                kikoeru_lyric_list_free(&g_res_lrc);
                g_res_lrc = ll;
                g_lrc_work_id = work_id;
                g_lrc_track_idx = track_idx;
                g_lrc_res_gen = gen;
                g_lrc_ready = 1;
                g_api_busy_lrc = 0;
            } else {
                kikoeru_lyric_list_free(&ll);
            }
            pthread_mutex_unlock(&g_amu);
        } else {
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
static UiTab          g_tab = UI_TAB_LATEST;
static int            g_page = 1;
static int            g_random_seed = 0;
static WorkFilterKind g_filter_kind = WORK_FILTER_NONE;
static char           g_filter_id[96] = "";
static char           g_filter_label[128] = "";
static int            g_jump_page = 1;
static WorkPage       g_works = {0};
static int            g_works_sel = 0;
static int            g_works_scroll = 0;
static int            g_works_nav_tail = 0;
static char           g_works_err[256] = "";

/* Local works manager */
#define LOCAL_WORKS_MAX 512
static DlWorkEntry g_local_works[LOCAL_WORKS_MAX];
static int         g_local_count = 0;
static int         g_local_sel = 0;
static int         g_local_scroll = 0;
static int         g_local_sort = 0; /* 0=recent, 1=size desc, 2=RJ id desc */
static DlStats     g_dl_stats = {0};
static uint32_t    g_last_dl_gen = 0;

static int next_random_seed(void) {
    int s = (rand() % 999999) + 1;
    if (s == g_random_seed) s = (s % 999999) + 1;
    g_random_seed = s;
    return s;
}

static void post_current_works(void) {
    if (g_offline_mode) {
        snprintf(g_works_err, sizeof(g_works_err), "当前处于离线模式（可在功能菜单关闭恢复联网）");
        g_ui_dirty = 1;
        return;
    }
    if (g_filter_kind != WORK_FILTER_NONE) {
        api_post_works_ex((KikoeruTab)g_tab, g_page, 0, g_filter_kind, g_filter_id);
    } else {
        int seed = (g_tab == UI_TAB_RANDOM) ? (g_random_seed > 0 ? g_random_seed : next_random_seed()) : 0;
        api_post_works_ex((KikoeruTab)g_tab, g_page, seed, WORK_FILTER_NONE, NULL);
    }
}

static const char *local_sort_label(int mode) {
    if (mode == 1) return "占用空间";
    if (mode == 2) return "RJ 编号";
    return "最近下载";
}

static int cmp_local_size(const void *a, const void *b) {
    const DlWorkEntry *ea = (const DlWorkEntry *)a;
    const DlWorkEntry *eb = (const DlWorkEntry *)b;
    if (eb->total_bytes > ea->total_bytes) return 1;
    if (eb->total_bytes < ea->total_bytes) return -1;
    return (eb->work.id > ea->work.id) - (eb->work.id < ea->work.id);
}

static int cmp_local_id(const void *a, const void *b) {
    const DlWorkEntry *ea = (const DlWorkEntry *)a;
    const DlWorkEntry *eb = (const DlWorkEntry *)b;
    return (eb->work.id > ea->work.id) - (eb->work.id < ea->work.id);
}

/* Download queue view */
#define DL_QUEUE_MAX 64
static ScreenMode  g_dl_prev_scr = SCR_WORKS;
static DlJobSnap   g_dl_jobs[DL_QUEUE_MAX];
static int         g_dl_job_n = 0;
static int         g_dl_sel = 0;
static int         g_dl_scroll = 0;

/* Tracks view */
typedef struct {
    int parent_idx;
    int sel;
    int scroll;
} DirStackFrame;

static int           g_tracks_local_mode = 0;
static WorkItem      g_browse_work = {0};
static TrackTree     g_tree = {0};
static DirStackFrame g_parent_stack[16];
static int           g_stack_depth = 0;
static int           g_cur_parent = -1;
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

/* ---------------- Resume Persistence (U2) ---------------- */
#define RESUME_MAX 48
typedef struct {
    int     work_id;
    int     track_index;
    double  position_sec;
    int64_t updated_at;
    int     is_local;
    char    title[256];
} ResumeEntry;

static ResumeEntry g_resumes[RESUME_MAX];
static int         g_resume_count = 0;
static Uint32      g_last_resume_save_ms = 0;
static int         g_resume_prompt_active = 0;
static double      g_resume_prompt_sec = 0.0;
static Uint32      g_resume_prompt_until = 0;

static void resume_load(void) {
    g_resume_count = 0;
    FILE *f = fopen("resume.json", "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 256 * 1024) { fclose(f); return; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return; }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nr] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!root) return;
    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "records");
    if (cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n && g_resume_count < RESUME_MAX; i++) {
            cJSON *it = cJSON_GetArrayItem(arr, i);
            if (!cJSON_IsObject(it)) continue;
            cJSON *wid = cJSON_GetObjectItemCaseSensitive(it, "work_id");
            cJSON *tidx = cJSON_GetObjectItemCaseSensitive(it, "track_index");
            cJSON *pos = cJSON_GetObjectItemCaseSensitive(it, "position_sec");
            cJSON *upd = cJSON_GetObjectItemCaseSensitive(it, "updated_at");
            cJSON *loc = cJSON_GetObjectItemCaseSensitive(it, "is_local");
            cJSON *ttl = cJSON_GetObjectItemCaseSensitive(it, "title");
            if (!cJSON_IsNumber(wid) || (int)wid->valuedouble <= 0) continue;
            ResumeEntry *e = &g_resumes[g_resume_count++];
            memset(e, 0, sizeof(*e));
            e->work_id = (int)wid->valuedouble;
            e->track_index = cJSON_IsNumber(tidx) ? (int)tidx->valuedouble : 0;
            e->position_sec = cJSON_IsNumber(pos) ? pos->valuedouble : 0.0;
            e->updated_at = cJSON_IsNumber(upd) ? (int64_t)upd->valuedouble : 0;
            e->is_local = cJSON_IsNumber(loc) ? (int)loc->valuedouble : 0;
            if (cJSON_IsString(ttl) && ttl->valuestring) {
                snprintf(e->title, sizeof(e->title), "%s", ttl->valuestring);
            }
        }
    }
    cJSON_Delete(root);
}

static void resume_save(void) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return;
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < g_resume_count; i++) {
        const ResumeEntry *e = &g_resumes[i];
        cJSON *it = cJSON_CreateObject();
        cJSON_AddNumberToObject(it, "work_id", e->work_id);
        cJSON_AddNumberToObject(it, "track_index", e->track_index);
        cJSON_AddNumberToObject(it, "position_sec", e->position_sec);
        cJSON_AddNumberToObject(it, "updated_at", (double)e->updated_at);
        cJSON_AddNumberToObject(it, "is_local", e->is_local);
        cJSON_AddStringToObject(it, "title", e->title);
        cJSON_AddItemToArray(arr, it);
    }
    cJSON_AddItemToObject(root, "records", arr);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!s) return;
    FILE *f = fopen("resume.json.tmp", "wb");
    if (f) {
        size_t len = strlen(s);
        if (fwrite(s, 1, len, f) == len && fflush(f) == 0 && fclose(f) == 0) {
            rename("resume.json.tmp", "resume.json");
        } else {
            fclose(f);
            unlink("resume.json.tmp");
        }
    }
    free(s);
}

static const ResumeEntry *resume_find(int work_id) {
    if (work_id <= 0) return NULL;
    for (int i = 0; i < g_resume_count; i++) {
        if (g_resumes[i].work_id == work_id) return &g_resumes[i];
    }
    return NULL;
}

static void resume_record(int work_id, int track_index, double pos_sec, double dur_sec,
                          const char *title, int is_local, int save_now) {
    if (work_id <= 0 || track_index < 0) return;
    double save_pos = pos_sec;
    if (dur_sec > 20.0 && pos_sec >= dur_sec - 12.0) save_pos = 0.0;
    if (save_pos < 8.0) save_pos = 0.0;

    int idx = -1;
    for (int i = 0; i < g_resume_count; i++) {
        if (g_resumes[i].work_id == work_id) { idx = i; break; }
    }
    ResumeEntry e;
    memset(&e, 0, sizeof(e));
    e.work_id = work_id;
    e.track_index = track_index;
    e.position_sec = save_pos;
    e.updated_at = (int64_t)time(NULL);
    e.is_local = is_local;
    snprintf(e.title, sizeof(e.title), "%s", title ? title : "");

    if (idx >= 0) {
        if (idx > 0) memmove(&g_resumes[1], &g_resumes[0], (size_t)idx * sizeof(ResumeEntry));
        g_resumes[0] = e;
    } else {
        int move_n = g_resume_count < RESUME_MAX ? g_resume_count : (RESUME_MAX - 1);
        if (move_n > 0) memmove(&g_resumes[1], &g_resumes[0], (size_t)move_n * sizeof(ResumeEntry));
        g_resumes[0] = e;
        if (g_resume_count < RESUME_MAX) g_resume_count++;
    }
    if (save_now) resume_save();
}

static void annotate_tree_resume_marks(TrackTree *tree) {
    if (!tree || !tree->nodes || tree->count <= 0) return;
    for (int i = 0; i < tree->count; i++) {
        tree->nodes[i].is_resume = 0;
    }
    const ResumeEntry *re = resume_find(tree->work_id);
    if (!re || re->position_sec < 8.0) return;
    for (int i = 0; i < tree->count; i++) {
        if (tree->nodes[i].type == NODE_AUDIO && tree->nodes[i].track_index == re->track_index) {
            tree->nodes[i].is_resume = 1;
            int p = tree->nodes[i].parent_idx;
            int guard = 0;
            while (p >= 0 && p < tree->count && guard++ < 64) {
                tree->nodes[p].is_resume = 1;
                p = tree->nodes[p].parent_idx;
            }
            break;
        }
    }
}

static void sync_history_current(const EngineSnap *sn) {
    if (g_offline_mode || !g_logged_in || !sn || !sn->valid || sn->work_id <= 0) return;
    HistorySyncPayload hp;
    memset(&hp, 0, sizeof(hp));
    hp.work_id = sn->work_id;
    hp.track_index = sn->api_track_index;
    hp.queue_index = sn->track_idx;
    hp.play_time = sn->elapsed;
    hp.total_time = sn->dur;
    snprintf(hp.work_title, sizeof(hp.work_title), "%.255s", g_now_work.title);
    if (g_queue && sn->track_idx >= 0 && sn->track_idx < g_queue_n) {
        snprintf(hp.file_name, sizeof(hp.file_name), "%.255s", g_queue[sn->track_idx].title);
    }
    api_post_history(&hp);
}

static void resume_capture_current(int save_now) {
    if (g_resume_prompt_active && SDL_GetTicks() < g_resume_prompt_until) return;
    EngineSnap sn;
    engine_snapshot(&sn);
    if (!sn.valid || sn.work_id <= 0) return;
    int is_loc = 0;
    if (g_queue && sn.track_idx >= 0 && sn.track_idx < g_queue_n) {
        const char *u = g_queue[sn.track_idx].stream_url;
        is_loc = (strncmp(u, "http://", 7) != 0 && strncmp(u, "https://", 8) != 0);
    }
    resume_record(sn.work_id, sn.api_track_index, sn.elapsed, sn.dur,
                  g_now_work.title, is_loc, save_now);
    if (g_tree.count > 0 && g_tree.work_id == sn.work_id) {
        annotate_tree_resume_marks(&g_tree);
    }
    if (save_now) {
        sync_history_current(&sn);
    }
}

/* ---------------- Sleep Timer (U1) ---------------- */
typedef enum {
    SLEEP_OFF = 0,
    SLEEP_15M,
    SLEEP_30M,
    SLEEP_45M,
    SLEEP_60M,
    SLEEP_END_TRACK,
    SLEEP_END_QUEUE,
    SLEEP_COUNT
} SleepMode;

static SleepMode g_sleep_mode = SLEEP_OFF;
static Uint32    g_sleep_deadline_ms = 0;
static int       g_sleep_start_tidx = -1;

static const char *sleep_mode_label(SleepMode m) {
    switch (m) {
    case SLEEP_15M:       return "15 分钟";
    case SLEEP_30M:       return "30 分钟";
    case SLEEP_45M:       return "45 分钟";
    case SLEEP_60M:       return "60 分钟";
    case SLEEP_END_TRACK: return "播完本轨";
    case SLEEP_END_QUEUE: return "播完本作";
    default:              return "关闭";
    }
}

static void format_sleep_status(char *buf, size_t sz, Uint32 now) {
    if (g_sleep_mode == SLEEP_OFF) {
        snprintf(buf, sz, "关闭");
    } else if (g_sleep_mode == SLEEP_END_TRACK) {
        snprintf(buf, sz, "播完本轨");
    } else if (g_sleep_mode == SLEEP_END_QUEUE) {
        snprintf(buf, sz, "播完本作");
    } else {
        int rem_s = (g_sleep_deadline_ms > now) ? (int)((g_sleep_deadline_ms - now + 999u) / 1000u) : 0;
        snprintf(buf, sz, "%02d:%02d", rem_s / 60, rem_s % 60);
    }
}

static void step_sleep_mode(int delta) {
    int next = ((int)g_sleep_mode + delta + SLEEP_COUNT) % SLEEP_COUNT;
    g_sleep_mode = (SleepMode)next;
    engine_set_gain(1.0f);
    Uint32 now = SDL_GetTicks();
    if (g_sleep_mode == SLEEP_15M)      g_sleep_deadline_ms = now + 15u * 60u * 1000u;
    else if (g_sleep_mode == SLEEP_30M) g_sleep_deadline_ms = now + 30u * 60u * 1000u;
    else if (g_sleep_mode == SLEEP_45M) g_sleep_deadline_ms = now + 45u * 60u * 1000u;
    else if (g_sleep_mode == SLEEP_60M) g_sleep_deadline_ms = now + 60u * 60u * 1000u;
    else g_sleep_deadline_ms = 0;

    EngineSnap sn;
    engine_snapshot(&sn);
    g_sleep_start_tidx = sn.valid ? sn.track_idx : -1;

    char msg[64];
    snprintf(msg, sizeof(msg), "睡眠定时: %s", sleep_mode_label(g_sleep_mode));
    show_toast(msg);
}

static const char *sleep_action_label(SleepAction a) {
    return (a == SLEEP_ACT_POWEROFF) ? "保存并关机" : "暂停播放";
}

static void step_sleep_action(int delta) {
    int next = ((int)g_sleep_action + delta + SLEEP_ACT_COUNT) % SLEEP_ACT_COUNT;
    g_sleep_action = (SleepAction)next;
    settings_save();
    char msg[64];
    snprintf(msg, sizeof(msg), "到时操作: %s", sleep_action_label(g_sleep_action));
    show_toast(msg);
}

static void trigger_sleep_done(const char *pause_msg) {
    engine_set_pause(1);
    engine_set_gain(1.0f);
    g_sleep_mode = SLEEP_OFF;
    g_sleep_deadline_ms = 0;
    resume_capture_current(1);
    if (g_sleep_action == SLEEP_ACT_POWEROFF) {
        g_want_poweroff = 1;
        g_want_quit = 1;
        show_toast("睡眠定时已到，正在保存并关机...");
    } else {
        show_toast(pause_msg);
    }
    g_ui_dirty = 1;
}

static void sleep_timer_tick(const EngineSnap *sn, Uint32 now) {
    if (g_sleep_mode == SLEEP_OFF) return;

    if (g_sleep_mode >= SLEEP_15M && g_sleep_mode <= SLEEP_60M) {
        if (now >= g_sleep_deadline_ms) {
            trigger_sleep_done("睡眠定时已到，已自动暂停");
        } else {
            Uint32 rem = g_sleep_deadline_ms - now;
            if (rem <= 15000u) {
                engine_set_gain((float)rem / 15000.0f);
            } else {
                engine_set_gain(1.0f);
            }
        }
    } else if (g_sleep_mode == SLEEP_END_TRACK) {
        if (sn->valid && ((g_sleep_start_tidx >= 0 && sn->track_idx != g_sleep_start_tidx) || sn->ended)) {
            trigger_sleep_done("本轨已播完，已自动暂停");
        }
    } else if (g_sleep_mode == SLEEP_END_QUEUE) {
        if (sn->valid && sn->ended) {
            trigger_sleep_done("队列已播完，已自动暂停");
        }
    }
}

/* ---------------- Seek Debounce (P6) & Now-Playing Extras (U4/V3) ---------------- */
static int    g_seek_pending = 0;
static double g_seek_target = 0.0;
static double g_seek_delta_acc = 0.0;
static Uint32 g_seek_commit_ms = 0;
static int    g_lrc_offset_ms = 0;
static Uint32 g_dim_last_a_ms = 0;
static Uint32 g_track_sel_ms = 0;
static int    g_marquee_active = 0;

/* Queue quick-picker overlay (U4) */
static int g_qpick_open = 0;
static int g_qpick_sel = 0;
static int g_qpick_scroll = 0;

static const char *repeat_mode_label(RepeatMode m) {
    switch (m) {
    case REPEAT_ONE: return "单曲循环";
    case REPEAT_ALL: return "列表循环";
    default:         return "顺序播放";
    }
}

static void queue_seek_delta(double delta) {
    EngineSnap sn;
    engine_snapshot(&sn);
    if (!sn.valid) return;
    if (!g_seek_pending) {
        g_seek_target = sn.elapsed;
        g_seek_delta_acc = 0.0;
        g_seek_pending = 1;
    }
    g_seek_target += delta;
    g_seek_delta_acc += delta;
    if (g_seek_target < 0.0) g_seek_target = 0.0;
    if (sn.dur > 1.0 && g_seek_target > sn.dur - 1.0) g_seek_target = sn.dur - 1.0;
    g_seek_commit_ms = SDL_GetTicks() + 300u;
    g_ui_dirty = 1;
}

/* Two-column categorized menu modal */
#define MENU_LEFT_ITEMS 6
static int g_menu_open = 0;
static int g_menu_col = 0; /* 0 = Audio/Content (Left), 1 = System/Hardware (Right) */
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
    ACT_CONFIRM_CANCEL_JOB,
    ACT_CONFIRM_POWEROFF,
    ACT_NOW_REPEAT,
    ACT_NOW_SLEEP,
    ACT_NOW_SLEEP_ACT,
    ACT_NOW_LRC_OFF,
    ACT_NOW_USB_EQ,
    ACT_NOW_HW_OS,
    ACT_NOW_QUEUE_PICK,
    ACT_FILTER_CIRCLE,
    ACT_FILTER_VA,
    ACT_JUMP_PAGE,
    ACT_LOCAL_SORT,
    ACT_REFRESH_RANDOM
} ModalAction;

#define MODAL_MAX_ITEMS 10

/* OptPopup tags for main.c menus / modals / USB screen */
enum {
    POP_MENU_SLEEP = 1,
    POP_MENU_SLEEP_ACT,
    POP_NOW_REPEAT,
    POP_NOW_SLEEP,
    POP_NOW_SLEEP_ACT,
    POP_NOW_USB_EQ,
    POP_LOCAL_SORT,
    POP_USB_HOTPLUG,
    POP_USB_EQ_PRESET,
    POP_USB_DIM_EQ
};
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
    if (g_local_count > 1) {
        if (g_local_sort == 1) qsort(g_local_works, (size_t)g_local_count, sizeof(DlWorkEntry), cmp_local_size);
        else if (g_local_sort == 2) qsort(g_local_works, (size_t)g_local_count, sizeof(DlWorkEntry), cmp_local_id);
    }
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

    resume_capture_current(1);

    free(g_queue);
    g_queue = q;
    g_queue_n = count;
    g_now_work = g_browse_work;
    g_last_snap_wid = 0;
    g_last_snap_tidx = -1;
    g_seek_pending = 0;
    g_lrc_offset_ms = 0;
    kikoeru_lyric_list_free(&g_now_lrc);
    g_now_lrc_wid = 0;
    g_now_lrc_tidx = -1;

    g_resume_prompt_active = 0;
    const ResumeEntry *re = resume_find(g_tree.work_id);
    if (re && re->track_index == q[start_pos].api_track_index && re->position_sec >= 8.0) {
        if (q[start_pos].duration <= 0.0 || re->position_sec < q[start_pos].duration - 12.0) {
            g_resume_prompt_active = 1;
            g_resume_prompt_sec = re->position_sec;
            g_resume_prompt_until = SDL_GetTicks() + 8000u;
        }
    }

    /* Always start from 0:00 by default; user presses A to confirm jumping to saved position */
    engine_start_queue(g_queue, g_queue_n, start_pos, 0.0);
    if (g_sleep_mode == SLEEP_END_TRACK) g_sleep_start_tidx = start_pos;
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
    annotate_tree_resume_marks(&g_tree);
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
    char sub[256], lbl[128];
    snprintf(sub, sizeof(sub), "RJ%d  ·  %.180s", w->id, w->title);
    modal_begin("作品操作", sub, w, -1, 0);
    if (g_tab == UI_TAB_RANDOM && g_filter_kind == WORK_FILTER_NONE) {
        modal_add("换一批随机作品", ACT_REFRESH_RANDOM, 0);
    }
    int dl_n = 0, tot_n = 0;
    if (dl_get_work_status(w->id, &dl_n, &tot_n) == 0 && dl_n > 0) {
        snprintf(lbl, sizeof(lbl), "下载/补全整部作品 (已下 %d/%d)", dl_n, tot_n > 0 ? tot_n : dl_n);
        modal_add(lbl, ACT_DL_WORK, 0);
    } else {
        modal_add("下载整部作品到本地", ACT_DL_WORK, 0);
    }
    modal_add("查看下载队列", ACT_OPEN_DL_QUEUE, 0);
    if (w->circle_id > 0 && w->circle[0]) {
        snprintf(lbl, sizeof(lbl), "同社团作品: %.64s", w->circle);
        modal_add(lbl, ACT_FILTER_CIRCLE, 0);
    }
    if (w->first_va_id[0] && w->first_va_name[0]) {
        snprintf(lbl, sizeof(lbl), "同声优作品: %.64s", w->first_va_name);
        modal_add(lbl, ACT_FILTER_VA, 0);
    }
    int total_pages = g_works.page_size > 0 ? (g_works.total_count + g_works.page_size - 1) / g_works.page_size : 1;
    if (total_pages > 1 && g_tab != UI_TAB_RANDOM) {
        if (g_jump_page < 1 || g_jump_page > total_pages) g_jump_page = g_page;
        snprintf(lbl, sizeof(lbl), "跳转页码: 第 %d / %d 页  (左右调节)", g_jump_page, total_pages);
        modal_add(lbl, ACT_JUMP_PAGE, 0);
    }
    modal_add("取消", ACT_CANCEL, 0);
}

static void open_local_work_modal(const DlWorkEntry *e) {
    char sz[32], sub[256], del_lbl[96], sort_lbl[96];
    dl_fmt_bytes(e->total_bytes, sz, sizeof(sz));
    snprintf(sub, sizeof(sub), "RJ%d  ·  %d 轨  ·  %s", e->work.id, e->downloaded_tracks, sz);
    modal_begin("本地作品管理", sub, &e->work, -1, 0);
    modal_add("离线浏览 / 播放", ACT_OPEN_LOCAL_WORK, 0);
    snprintf(sort_lbl, sizeof(sort_lbl), "排序方式: %s  ›", local_sort_label(g_local_sort));
    modal_add(sort_lbl, ACT_LOCAL_SORT, 0);
    modal_add("查看下载队列", ACT_OPEN_DL_QUEUE, 0);
    modal_add("重新扫描本地文件", ACT_RESCAN_LOCAL, 0);
    snprintf(del_lbl, sizeof(del_lbl), "删除整部作品 (释放 %s)", sz);
    modal_add(del_lbl, ACT_ASK_DEL_WORK, 1);
    modal_add("取消", ACT_CANCEL, 0);
}

static void open_online_track_modal(void) {
    if (g_track_sel < 0 || g_track_sel >= g_disp_count) return;
    dl_annotate_tree_local_status(&g_tree);
    int ni = g_disp_nodes[g_track_sel];
    const TrackNode *nd = &g_tree.nodes[ni];
    int work_tot = 0, work_loc = 0;
    for (int i = 0; i < g_tree.count; i++) {
        if (g_tree.nodes[i].type == NODE_AUDIO) {
            work_tot++;
            if (g_tree.nodes[i].is_local) work_loc++;
        }
    }

    char sub[256];
    snprintf(sub, sizeof(sub), "RJ%d  ·  %s", g_browse_work.id, nd->title);
    modal_begin("选择下载范围", sub, &g_browse_work, ni, 0);

    char lbl[128];
    if (nd->type == NODE_FOLDER) {
        int ftot = nd->total_track_count;
        int floc = nd->local_track_count;
        snprintf(lbl, sizeof(lbl), "下载所选文件夹 (%d轨, 已下%d)", ftot, floc);
        modal_add(lbl, ACT_DL_FOLDER, 0);
    } else {
        modal_add("仅下载此音轨", ACT_DL_TRACK, 0);
        if (g_cur_parent >= 0 && g_cur_parent < g_tree.count) {
            int ctot = g_tree.nodes[g_cur_parent].total_track_count;
            int cloc = g_tree.nodes[g_cur_parent].local_track_count;
            snprintf(lbl, sizeof(lbl), "下载当前文件夹 (%d轨, 已下%d)", ctot, cloc);
            modal_add(lbl, ACT_DL_CUR_FOLDER, 0);
        }
    }

    snprintf(lbl, sizeof(lbl), "下载整部作品 (%d轨, 已下%d)", work_tot, work_loc);
    modal_add(lbl, ACT_DL_WORK, 0);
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

static void open_now_quick_modal(int keep_sel) {
    EngineSnap sn;
    engine_snapshot(&sn);
    char sub[256], lbl[128], slp[32];
    int prev_sel = keep_sel ? g_modal_sel : 0;
    snprintf(sub, sizeof(sub), "RJ%d  ·  %.180s", g_now_work.id, g_now_work.title);
    modal_begin("播放快捷控制", sub, &g_now_work, -1, 0);

    /* Group 1: Playback & lyric controls (most frequent) */
    if (g_queue && g_queue_n > 1) {
        snprintf(lbl, sizeof(lbl), "队列选轨 (%d / %d)", sn.valid ? (sn.track_idx + 1) : 1, g_queue_n);
        modal_add(lbl, ACT_NOW_QUEUE_PICK, 0);
    }
    snprintf(lbl, sizeof(lbl), "播放模式: %s  ›", repeat_mode_label(engine_get_repeat()));
    modal_add(lbl, ACT_NOW_REPEAT, 0);

    snprintf(lbl, sizeof(lbl), "字幕偏移: %+.1fs  (左右微调 / A归零)", (double)g_lrc_offset_ms / 1000.0);
    modal_add(lbl, ACT_NOW_LRC_OFF, 0);

    if (usbaudio_link_is_eq_ready(&g_usb_cfg)) {
        UsbLinkState ust;
        usbaudio_link_get_state(&ust);
        int is_bi = !(g_usb_cfg.enabled && ust.connected);
        int eq_on = is_bi ? ust.builtin_eq_enabled : ust.eq_enabled;
        const char *pnm = is_bi ? ust.builtin_active_preset_name : ust.active_preset_name;
        const char *tag = is_bi ? "内置 EQ" : "USB EQ";
        if (eq_on) {
            snprintf(lbl, sizeof(lbl), "%s: %s  ›", tag, pnm[0] ? pnm : "已开启");
        } else {
            snprintf(lbl, sizeof(lbl), "%s: 已旁路  ›", tag);
        }
        modal_add(lbl, ACT_NOW_USB_EQ, 0);
    }

    {
        char cb[48];
        os_combo_badge(g_os_out_mode, g_os_filter, cb, sizeof(cb));
        snprintf(lbl, sizeof(lbl), "SoC 超采样: %s  ›", cb[0] ? cb : "关闭");
        modal_add(lbl, ACT_NOW_HW_OS, 0);
    }

    /* Group 2: Sleep timer & expiration action */
    format_sleep_status(slp, sizeof(slp), SDL_GetTicks());
    snprintf(lbl, sizeof(lbl), "睡眠定时: %s  ›", slp);
    modal_add(lbl, ACT_NOW_SLEEP, 0);

    snprintf(lbl, sizeof(lbl), "到时操作: %s  ›", sleep_action_label(g_sleep_action));
    modal_add(lbl, ACT_NOW_SLEEP_ACT, 0);

    /* Group 3: Offline download & close */
    if (g_now_work.id > 0) {
        modal_add("下载当前作品到本地", ACT_DL_WORK, 0);
    }
    modal_add("关闭", ACT_CANCEL, 0);
    if (prev_sel >= 0 && prev_sel < g_modal_count) g_modal_sel = prev_sel;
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
        annotate_tree_resume_marks(&g_tree);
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
    case ACT_CONFIRM_POWEROFF:
        resume_capture_current(1);
        g_want_poweroff = 1;
        g_want_quit = 1;
        break;
    case ACT_NOW_REPEAT: {
        g_modal_open = 1;
        const char *opts[REPEAT_COUNT];
        for (int i = 0; i < REPEAT_COUNT; i++) opts[i] = repeat_mode_label((RepeatMode)i);
        opt_popup_open(POP_NOW_REPEAT, "播放循环模式", opts, REPEAT_COUNT, (int)engine_get_repeat());
        break;
    }
    case ACT_NOW_SLEEP: {
        g_modal_open = 1;
        const char *opts[SLEEP_COUNT];
        for (int i = 0; i < SLEEP_COUNT; i++) opts[i] = sleep_mode_label((SleepMode)i);
        opt_popup_open(POP_NOW_SLEEP, "睡眠定时", opts, SLEEP_COUNT, (int)g_sleep_mode);
        break;
    }
    case ACT_NOW_SLEEP_ACT: {
        g_modal_open = 1;
        const char *opts[SLEEP_ACT_COUNT];
        for (int i = 0; i < SLEEP_ACT_COUNT; i++) opts[i] = sleep_action_label((SleepAction)i);
        opt_popup_open(POP_NOW_SLEEP_ACT, "定时结束动作", opts, SLEEP_ACT_COUNT, (int)g_sleep_action);
        break;
    }
    case ACT_NOW_LRC_OFF:
        g_lrc_offset_ms = 0;
        show_toast("字幕偏移已归零");
        open_now_quick_modal(1);
        break;
    case ACT_NOW_USB_EQ: {
        g_modal_open = 1;
        UsbLinkState ust;
        usbaudio_link_get_state(&ust);
        int is_bi = !(g_usb_cfg.enabled && ust.connected);
        int n = usbaudio_link_preset_count();
        const char *opts[OPT_POPUP_MAX];
        int cnt = 0;
        opts[cnt++] = "直通关闭 (Bypass)";
        for (int i = 0; i < n && cnt < OPT_POPUP_MAX; i++) {
            opts[cnt++] = usbaudio_link_preset_name(i);
        }
        int eq_on = is_bi ? ust.builtin_eq_enabled : ust.eq_enabled;
        int cur_idx = is_bi ? ust.builtin_active_preset_idx : ust.active_preset_idx;
        int cur = eq_on ? (cur_idx + 1) : 0;
        if (cur >= cnt) cur = 0;
        opt_popup_open(POP_NOW_USB_EQ, is_bi ? "内置声卡独立 EQ 预设" : "USB DAC 独立 EQ 预设", opts, cnt, cur);
        break;
    }
    case ACT_NOW_HW_OS:
        if (g_scr != SCR_HW && g_scr != SCR_USB_AUDIO && g_scr != SCR_USB_DAC_DETAIL) {
            g_hw_prev_scr = g_scr;
        }
        scr_hw_open(HW_TAB_OS);
        g_scr = SCR_HW;
        usbaudio_link_poll(SDL_GetTicks(), 0, 1, NULL);
        break;
    case ACT_NOW_QUEUE_PICK:
        if (g_queue && g_queue_n > 0) {
            EngineSnap sn;
            engine_snapshot(&sn);
            g_qpick_open = 1;
            g_qpick_sel = (sn.valid && sn.track_idx >= 0 && sn.track_idx < g_queue_n) ? sn.track_idx : 0;
            g_qpick_scroll = g_qpick_sel > 3 ? g_qpick_sel - 3 : 0;
            if (g_qpick_scroll + 7 > g_queue_n) g_qpick_scroll = g_queue_n > 7 ? g_queue_n - 7 : 0;
        }
        break;
    case ACT_FILTER_CIRCLE:
        if (w.circle_id > 0) {
            g_filter_kind = WORK_FILTER_CIRCLE;
            snprintf(g_filter_id, sizeof(g_filter_id), "%d", w.circle_id);
            snprintf(g_filter_label, sizeof(g_filter_label), "社团: %.96s", w.circle);
            g_page = 1;
            g_works_nav_tail = 0;
            post_current_works();
        }
        break;
    case ACT_FILTER_VA:
        if (w.first_va_id[0]) {
            g_filter_kind = WORK_FILTER_VA;
            snprintf(g_filter_id, sizeof(g_filter_id), "%s", w.first_va_id);
            snprintf(g_filter_label, sizeof(g_filter_label), "声优: %.96s", w.first_va_name);
            g_page = 1;
            g_works_nav_tail = 0;
            post_current_works();
        }
        break;
    case ACT_JUMP_PAGE:
        if (g_jump_page >= 1) {
            g_page = g_jump_page;
            g_works_nav_tail = 0;
            post_current_works();
        }
        break;
    case ACT_LOCAL_SORT: {
        g_modal_open = 1;
        const char *opts[3] = { local_sort_label(0), local_sort_label(1), local_sort_label(2) };
        opt_popup_open(POP_LOCAL_SORT, "本地作品排序方式", opts, 3, g_local_sort);
        break;
    }
    case ACT_REFRESH_RANDOM:
        g_page = 1;
        g_works_nav_tail = 0;
        next_random_seed();
        post_current_works();
        show_toast("正在换一批随机作品...");
        break;
    }
}

/* ---------------- Actions ---------------- */
static void set_offline_mode(int on, const char *toast_msg) {
    int want = (on != 0);
    g_offline_mode = want;
    if (want) {
        g_net_fail_streak = 0;
        g_filter_kind = WORK_FILTER_NONE;
        g_filter_id[0] = '\0';
        g_filter_label[0] = '\0';
        g_tab = UI_TAB_LOCAL;
        refresh_local_cache();
        for (int i = 0; i < g_local_count && i < 6; i++) {
            cover_enqueue(g_local_works[i].work.id, 0);
        }
        if (!g_dl_stats.has_active && g_dl_stats.queued_jobs == 0) {
            platform_wifi_set_blocked(1);
        }
        show_toast(toast_msg ? toast_msg : "已开启离线模式（仅本地）");
    } else {
        g_net_fail_streak = 0;
        platform_wifi_set_blocked(0);
        cover_invalidate_failed();
        g_works_err[0] = '\0';
        if (g_tab == UI_TAB_LOCAL) {
            g_tab = UI_TAB_LATEST;
            g_page = 1;
        }
        show_toast(toast_msg ? toast_msg : "已关闭离线模式，正在重新连接...");
        api_post_login_works((KikoeruTab)g_tab, g_page);
    }
    g_ui_dirty = 1;
}

static int menu_right_count(void) {
    return usbaudio_link_app_installed() ? 3 : 2;
}

static void open_hw_screen_tab(int tab) {
    if (g_scr != SCR_HW && g_scr != SCR_USB_AUDIO && g_scr != SCR_USB_DAC_DETAIL) {
        g_hw_prev_scr = g_scr;
    }
    scr_hw_open(tab);
    g_scr = SCR_HW;
    usbaudio_link_poll(SDL_GetTicks(), 0, 1, NULL);
    g_ui_dirty = 1;
}

static void apply_sleep_mode_exact(SleepMode next) {
    int delta = ((int)next - (int)g_sleep_mode + SLEEP_COUNT) % SLEEP_COUNT;
    if (delta == 0) {
        g_sleep_mode = next;
        char msg[64];
        snprintf(msg, sizeof(msg), "睡眠定时: %s", sleep_mode_label(g_sleep_mode));
        show_toast(msg);
        return;
    }
    step_sleep_mode(delta);
}

static void handle_opt_popup_result(int tag, int picked) {
    if (scr_hw_handle_popup_result(tag, picked)) return;
    char msg[128];
    switch (tag) {
    case POP_MENU_SLEEP:
    case POP_NOW_SLEEP:
        if (picked >= 0 && picked < SLEEP_COUNT) {
            apply_sleep_mode_exact((SleepMode)picked);
        }
        if (tag == POP_NOW_SLEEP && g_modal_open) open_now_quick_modal(1);
        break;
    case POP_MENU_SLEEP_ACT:
    case POP_NOW_SLEEP_ACT:
        if (picked >= 0 && picked < SLEEP_ACT_COUNT) {
            g_sleep_action = (SleepAction)picked;
            settings_save();
            snprintf(msg, sizeof(msg), "到时操作: %s", sleep_action_label(g_sleep_action));
            show_toast(msg);
        }
        if (tag == POP_NOW_SLEEP_ACT && g_modal_open) open_now_quick_modal(1);
        break;
    case POP_NOW_REPEAT:
        if (picked >= 0 && picked < REPEAT_COUNT) {
            engine_set_repeat((RepeatMode)picked);
            snprintf(msg, sizeof(msg), "播放模式: %s", repeat_mode_label((RepeatMode)picked));
            show_toast(msg);
        }
        if (g_modal_open) open_now_quick_modal(1);
        break;
    case POP_NOW_USB_EQ: {
        UsbLinkState ust;
        usbaudio_link_get_state(&ust);
        int is_bi = !(g_usb_cfg.enabled && ust.connected);
        const char *tag = is_bi ? "内置 EQ" : "USB EQ";
        if (picked == 0) {
            if (usbaudio_link_set_eq_enabled_for(is_bi, 0) == 0) {
                snprintf(msg, sizeof(msg), "%s 已旁路", tag);
                show_toast(msg);
            }
        } else {
            int pidx = picked - 1;
            usbaudio_link_set_eq_enabled_for(is_bi, 1);
            if (usbaudio_link_select_preset_for(is_bi, pidx) == 0) {
                snprintf(msg, sizeof(msg), "%s: %s", tag, usbaudio_link_preset_name(pidx));
                show_toast(msg);
            }
        }
        if (g_modal_open) open_now_quick_modal(1);
        break;
    }
    case POP_LOCAL_SORT:
        if (picked >= 0 && picked < 3) {
            g_local_sort = picked;
            refresh_local_cache();
            snprintf(msg, sizeof(msg), "本地排序: %s", local_sort_label(g_local_sort));
            show_toast(msg);
        }
        if (g_modal_open && g_local_sel >= 0 && g_local_sel < g_local_count) {
            open_local_work_modal(&g_local_works[g_local_sel]);
            g_modal_sel = 1;
        }
        break;
    case POP_USB_HOTPLUG:
        if (picked >= 0 && picked < USB_HOTPLUG_MODE_COUNT) {
            g_usb_cfg.hotplug_mode = picked;
            settings_save();
            snprintf(msg, sizeof(msg), "热插拔响应: %s", usbaudio_link_hotplug_mode_label(g_usb_cfg.hotplug_mode));
            show_toast(msg);
        }
        break;
    case POP_USB_EQ_PRESET:
        if (picked >= 0 && picked < usbaudio_link_preset_count()) {
            UsbLinkState ust;
            usbaudio_link_get_state(&ust);
            int is_bi = !(g_usb_cfg.enabled && ust.connected);
            if (usbaudio_link_select_preset_for(is_bi, picked) == 0) {
                snprintf(msg, sizeof(msg), "%s 预设: %s", is_bi ? "内置 EQ" : "USB EQ", usbaudio_link_preset_name(picked));
                show_toast(msg);
            }
        }
        break;
    case POP_USB_DIM_EQ:
        if (picked >= 0 && picked < USB_DIM_EQ_COUNT) {
            g_usb_cfg.dim_eq_preset = picked;
            settings_save();
            snprintf(msg, sizeof(msg), "暗夜自动切 EQ: %s", usbaudio_link_dim_eq_label(g_usb_cfg.dim_eq_preset));
            show_toast(msg);
        }
        break;
    default:
        break;
    }
}

static int menu_col_count(int col) {
    return (col == 0) ? MENU_LEFT_ITEMS : menu_right_count();
}

static void toggle_keep_awake_opt(void) {
    g_keep_awake_cfg = !g_keep_awake_cfg;
    platform_keep_awake_set(g_keep_awake_cfg);
    settings_save();
    show_toast(g_keep_awake_cfg
               ? "防休眠接管已开启 (短按电源黑屏 / 长按关机)"
               : "防休眠接管已关闭 (恢复原厂电源键休眠)");
}

static void open_usb_dac_detail(void) {
    usbaudio_link_poll(SDL_GetTicks(), 0, 1, NULL);
    if (usbaudio_link_get_dac_detail(&g_dac_detail) != 0) {
        show_toast("无法读取声卡硬件详情");
        return;
    }
    if (g_scr != SCR_USB_DAC_DETAIL) g_dac_detail_prev_scr = g_scr;
    g_dac_detail_scroll = 0;
    g_scr = SCR_USB_DAC_DETAIL;
    g_ui_dirty = 1;
}

static void step_usb_audio_option(int opt, int d) {
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    int is_bi = !(g_usb_cfg.enabled && ust.connected);
    char msg[96];
    switch (opt) {
    case 0: /* 声卡 / USB DAC 硬件详情 */
        open_usb_dac_detail();
        break;
    case 1: /* 启用 USB 音频联动 */
        g_usb_cfg.enabled = !g_usb_cfg.enabled;
        settings_save();
        apply_usb_audio_route(0);
        show_toast(g_usb_cfg.enabled ? "USB 音频联动已开启" : "USB 音频联动已关闭 (使用内置声卡直通)");
        break;
    case 2: /* 高位深音频管线 */
        g_usb_cfg.hi_res_32bit = !g_usb_cfg.hi_res_32bit;
        settings_save();
        apply_usb_audio_route(0);
        show_toast(g_usb_cfg.hi_res_32bit ? "高位深管线: 32/24-bit 整数无损直通" : "高位深管线: 标准 16-bit");
        break;
    case 3: /* 采样率策略 */
        g_usb_cfg.native_rate = !g_usb_cfg.native_rate;
        settings_save();
        apply_usb_audio_route(0);
        show_toast(g_usb_cfg.native_rate ? "采样率策略: 原生自适应直通" : "采样率策略: 固定 48 kHz");
        break;
    case 4: /* 热插拔自动响应 */
        g_usb_cfg.hotplug_mode = (g_usb_cfg.hotplug_mode + d + USB_HOTPLUG_MODE_COUNT) % USB_HOTPLUG_MODE_COUNT;
        settings_save();
        snprintf(msg, sizeof(msg), "热插拔响应: %s", usbaudio_link_hotplug_mode_label(g_usb_cfg.hotplug_mode));
        show_toast(msg);
        break;
    case 5: { /* 当前设备 EQ 开关 (USB / 内置独立) */
        int cur_on = is_bi ? ust.builtin_eq_enabled : ust.eq_enabled;
        if (usbaudio_link_set_eq_enabled_for(is_bi, !cur_on) == 0) {
            snprintf(msg, sizeof(msg), "%s %s", is_bi ? "内置全局 EQ" : "USB 全局 EQ",
                     !cur_on ? "已开启" : "已旁路");
            show_toast(msg);
        }
        break;
    }
    case 6: { /* 当前设备 EQ 预设 (USB / 内置独立) */
        int n = usbaudio_link_preset_count();
        if (n > 0) {
            int cur_idx = is_bi ? ust.builtin_active_preset_idx : ust.active_preset_idx;
            int next = (cur_idx + d + n) % n;
            if (usbaudio_link_select_preset_for(is_bi, next) == 0) {
                snprintf(msg, sizeof(msg), "%s 预设: %s", is_bi ? "内置 EQ" : "USB EQ", usbaudio_link_preset_name(next));
                show_toast(msg);
            }
        }
        break;
    }
    case 7: /* 暗夜模式自动切 EQ */
        g_usb_cfg.dim_eq_preset = (g_usb_cfg.dim_eq_preset + d + USB_DIM_EQ_COUNT) % USB_DIM_EQ_COUNT;
        settings_save();
        snprintf(msg, sizeof(msg), "暗夜自动切 EQ: %s", usbaudio_link_dim_eq_label(g_usb_cfg.dim_eq_preset));
        show_toast(msg);
        break;
    default:
        break;
    }
}

static void handle_dir(int bt) {
    if (platform_is_dim_mode()) return;

    if (opt_popup_is_open()) {
        int picked = -1;
        opt_popup_input(bt, &picked);
        return;
    }

    if (g_qpick_open) {
        if (g_queue_n > 0) {
            if (bt == BT_UP) g_qpick_sel = (g_qpick_sel > 0) ? g_qpick_sel - 1 : g_queue_n - 1;
            else if (bt == BT_DOWN) g_qpick_sel = (g_qpick_sel + 1 < g_queue_n) ? g_qpick_sel + 1 : 0;
            if (g_qpick_sel < g_qpick_scroll) g_qpick_scroll = g_qpick_sel;
            if (g_qpick_sel >= g_qpick_scroll + 7) g_qpick_scroll = g_qpick_sel - 6;
            if (g_qpick_scroll < 0) g_qpick_scroll = 0;
        }
        return;
    }

    if (g_modal_open) {
        if (g_modal_count > 0) {
            if (bt == BT_UP) g_modal_sel = (g_modal_sel + g_modal_count - 1) % g_modal_count;
            else if (bt == BT_DOWN) g_modal_sel = (g_modal_sel + 1) % g_modal_count;
            else if (bt == BT_LEFT || bt == BT_RIGHT) {
                int d = (bt == BT_RIGHT) ? 1 : -1;
                ModalAction act = g_modal_actions[g_modal_sel];
                if (act == ACT_NOW_REPEAT) {
                    RepeatMode next = (RepeatMode)(((int)engine_get_repeat() + d + REPEAT_COUNT) % REPEAT_COUNT);
                    engine_set_repeat(next);
                    open_now_quick_modal(1);
                } else if (act == ACT_NOW_SLEEP) {
                    step_sleep_mode(d);
                    open_now_quick_modal(1);
                } else if (act == ACT_NOW_SLEEP_ACT) {
                    step_sleep_action(d);
                    open_now_quick_modal(1);
                } else if (act == ACT_NOW_LRC_OFF) {
                    g_lrc_offset_ms += d * 500;
                    if (g_lrc_offset_ms < -15000) g_lrc_offset_ms = -15000;
                    if (g_lrc_offset_ms > 15000) g_lrc_offset_ms = 15000;
                    open_now_quick_modal(1);
                } else if (act == ACT_NOW_USB_EQ) {
                    int n = usbaudio_link_preset_count();
                    if (n > 0) {
                        UsbLinkState ust;
                        usbaudio_link_get_state(&ust);
                        int is_bi = !(g_usb_cfg.enabled && ust.connected);
                        int cur_on = is_bi ? ust.builtin_eq_enabled : ust.eq_enabled;
                        int cur_idx = is_bi ? ust.builtin_active_preset_idx : ust.active_preset_idx;
                        int next = (cur_idx + d + n) % n;
                        if (!cur_on) usbaudio_link_set_eq_enabled_for(is_bi, 1);
                        if (usbaudio_link_select_preset_for(is_bi, next) == 0) {
                            char msg[96];
                            snprintf(msg, sizeof(msg), "%s: %s", is_bi ? "内置 EQ" : "USB EQ", usbaudio_link_preset_name(next));
                            show_toast(msg);
                        }
                    }
                    open_now_quick_modal(1);
                } else if (act == ACT_JUMP_PAGE) {
                    int total_pages = g_works.page_size > 0 ? (g_works.total_count + g_works.page_size - 1) / g_works.page_size : 1;
                    if (total_pages < 1) total_pages = 1;
                    g_jump_page += d;
                    if (g_jump_page < 1) g_jump_page = total_pages;
                    if (g_jump_page > total_pages) g_jump_page = 1;
                    snprintf(g_modal_labels[g_modal_sel], sizeof(g_modal_labels[g_modal_sel]),
                             "跳转页码: 第 %d / %d 页  (左右调节)", g_jump_page, total_pages);
                } else if (act == ACT_LOCAL_SORT) {
                    g_local_sort = (g_local_sort + d + 3) % 3;
                    refresh_local_cache();
                    snprintf(g_modal_labels[g_modal_sel], sizeof(g_modal_labels[g_modal_sel]),
                             "排序方式: %s  ›", local_sort_label(g_local_sort));
                }
            }
        }
        return;
    }

    if (g_menu_open) {
        int rcnt = menu_col_count(g_menu_col);
        if (g_menu_sel >= rcnt) g_menu_sel = rcnt - 1;
        if (bt == BT_UP) g_menu_sel = (g_menu_sel + rcnt - 1) % rcnt;
        else if (bt == BT_DOWN) g_menu_sel = (g_menu_sel + 1) % rcnt;
        else if (bt == BT_LEFT || bt == BT_RIGHT) {
            /* D-pad defaults to pure navigation mode; Left/Right switches columns */
            g_menu_col = 1 - g_menu_col;
            int nc = menu_col_count(g_menu_col);
            if (g_menu_sel >= nc) g_menu_sel = nc - 1;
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
                g_works_nav_tail = 1;
                post_current_works();
            }
        } else if (bt == BT_DOWN) {
            if (g_works_sel + 1 < g_works.count) {
                g_works_sel++;
                ensure_works_visible();
            } else if (g_works.page_size > 0 && g_page * g_works.page_size < g_works.total_count && !g_api_busy_works) {
                g_page++;
                g_works_nav_tail = 0;
                post_current_works();
            }
        }
    } else if (g_scr == SCR_TRACKS) {
        if (g_disp_count == 0) return;
        if (bt == BT_UP) {
            g_track_sel = (g_track_sel > 0) ? g_track_sel - 1 : g_disp_count - 1;
            g_track_sel_ms = SDL_GetTicks();
            ensure_tracks_visible();
        } else if (bt == BT_DOWN) {
            g_track_sel = (g_track_sel + 1 < g_disp_count) ? g_track_sel + 1 : 0;
            g_track_sel_ms = SDL_GetTicks();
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
    } else if (g_scr == SCR_USB_AUDIO) {
        if (bt == BT_UP) g_usb_sel = (g_usb_sel + USB_OPT_COUNT - 1) % USB_OPT_COUNT;
        else if (bt == BT_DOWN) g_usb_sel = (g_usb_sel + 1) % USB_OPT_COUNT;
        else if (bt == BT_LEFT || bt == BT_RIGHT) {
            if (g_usb_sel > 0 && usbaudio_link_daemon_alive()) {
                step_usb_audio_option(g_usb_sel, (bt == BT_RIGHT) ? 1 : -1);
            }
        }
    } else if (g_scr == SCR_USB_DAC_DETAIL) {
        int max_scroll = g_dac_detail.num_altsets > 4 ? g_dac_detail.num_altsets - 4 : 0;
        if (bt == BT_UP && g_dac_detail_scroll > 0) g_dac_detail_scroll--;
        else if (bt == BT_DOWN && g_dac_detail_scroll < max_scroll) g_dac_detail_scroll++;
    } else if (g_scr == SCR_HW) {
        scr_hw_handle_dir(bt);
    } else if (g_scr == SCR_NOW) {
        if (bt == BT_LEFT) { g_resume_prompt_active = 0; queue_seek_delta(-10.0); }
        else if (bt == BT_RIGHT) { g_resume_prompt_active = 0; queue_seek_delta(10.0); }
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
        if (bt == BT_START) {
            g_dim_last_a_ms = 0;
            set_dim_mode_with_eq(0);
        } else if (bt == BT_A) {
            Uint32 now = SDL_GetTicks();
            if (g_dim_last_a_ms != 0 && (now - g_dim_last_a_ms) <= 450u) {
                g_dim_last_a_ms = 0;
                engine_toggle_pause();
                resume_capture_current(1);
                EngineSnap sn;
                engine_snapshot(&sn);
                show_toast(sn.paused ? "已暂停" : "继续播放");
            } else {
                g_dim_last_a_ms = now;
                show_toast("再按一次 A 暂停/继续");
            }
        }
        return;
    }

    if (opt_popup_is_open()) {
        int tag = opt_popup_tag();
        int picked = -1;
        int rc = opt_popup_input(bt, &picked);
        if (rc == 1) handle_opt_popup_result(tag, picked);
        return;
    }

    if (g_qpick_open) {
        if (bt == BT_B || bt == BT_X || bt == BT_MENU) {
            g_qpick_open = 0;
        } else if (bt == BT_A && g_queue && g_qpick_sel >= 0 && g_qpick_sel < g_queue_n) {
            g_qpick_open = 0;
            g_seek_pending = 0;
            g_lrc_offset_ms = 0;
            engine_jump_track(g_qpick_sel, 0.0);
            if (g_sleep_mode == SLEEP_END_TRACK) g_sleep_start_tidx = g_qpick_sel;
        }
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
        if (g_scr == SCR_HW && scr_hw_has_modal()) {
            scr_hw_handle_press(bt);
            return;
        }
        g_menu_open = !g_menu_open;
        g_menu_col = 0;
        g_menu_sel = 0;
        return;
    }

    if (g_menu_open) {
        if (bt == BT_B) {
            g_menu_open = 0;
        } else if (bt == BT_L1 || bt == BT_R1) {
            /* L1/R1 quick-steps the currently focused option in-place */
            int d = (bt == BT_R1) ? 1 : -1;
            if (g_menu_col == 0) {
                if (g_menu_sel == 0) {
                    step_sleep_mode(d);
                } else if (g_menu_sel == 1) {
                    step_sleep_action(d);
                } else if (g_menu_sel == 4) {
                    set_offline_mode(!g_offline_mode, NULL);
                }
            }
        } else if (bt == BT_A) {
            if (g_menu_col == 0) {
                if (g_menu_sel == 0) {
                    const char *opts[SLEEP_COUNT];
                    for (int i = 0; i < SLEEP_COUNT; i++) opts[i] = sleep_mode_label((SleepMode)i);
                    opt_popup_open(POP_MENU_SLEEP, "睡眠定时", opts, SLEEP_COUNT, (int)g_sleep_mode);
                } else if (g_menu_sel == 1) {
                    const char *opts[SLEEP_ACT_COUNT];
                    for (int i = 0; i < SLEEP_ACT_COUNT; i++) opts[i] = sleep_action_label((SleepAction)i);
                    opt_popup_open(POP_MENU_SLEEP_ACT, "定时结束动作", opts, SLEEP_ACT_COUNT, (int)g_sleep_action);
                } else if (g_menu_sel == 2) {
                    g_menu_open = 0;
                    if (g_scr != SCR_DL_QUEUE) g_dl_prev_scr = g_scr;
                    g_scr = SCR_DL_QUEUE;
                    refresh_local_cache();
                } else if (g_menu_sel == 3) {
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
                        if (g_tab == UI_TAB_RANDOM && g_filter_kind == WORK_FILTER_NONE) {
                            g_page = 1;
                            next_random_seed();
                            show_toast("正在换一批随机作品...");
                        }
                        post_current_works();
                    }
                } else if (g_menu_sel == 4) {
                    set_offline_mode(!g_offline_mode, NULL);
                } else if (g_menu_sel == 5) {
                    g_menu_open = 0;
                    if (g_scr == SCR_NOW) {
                        set_dim_mode_with_eq(0);
                        g_scr = SCR_WORKS;
                    } else {
                        if (g_offline_mode) {
                            set_offline_mode(0, "正在退出离线模式并重新登录...");
                        } else {
                            KikoeruTab target = (g_tab < UI_TAB_LOCAL) ? (KikoeruTab)g_tab : TAB_LATEST;
                            show_toast("重新连接服务器...");
                            api_post_login_works(target, g_page);
                        }
                    }
                }
            } else {
                int show_usb = usbaudio_link_app_installed();
                int quit_idx = menu_right_count() - 1;
                if (g_menu_sel == 0) {
                    g_menu_open = 0;
                    open_hw_screen_tab(HW_TAB_POWER);
                } else if (show_usb && g_menu_sel == 1) {
                    if (usbaudio_link_daemon_alive()) {
                        g_menu_open = 0;
                        if (g_scr != SCR_USB_AUDIO && g_scr != SCR_USB_DAC_DETAIL) g_usb_prev_scr = g_scr;
                        g_scr = SCR_USB_AUDIO;
                        g_usb_sel = 0;
                        usbaudio_link_poll(SDL_GetTicks(), 0, 1, NULL);
                    } else {
                        show_toast("正在启动 UsbAudio 后台服务...");
                        if (usbaudio_link_launch_daemon() == 0) {
                            UsbLinkState ust;
                            usbaudio_link_get_state(&ust);
                            if (g_usb_cfg.enabled && ust.connected && ust.card_index >= 0) {
                                apply_usb_audio_route(0);
                            }
                            g_menu_open = 0;
                            if (g_scr != SCR_USB_AUDIO && g_scr != SCR_USB_DAC_DETAIL) g_usb_prev_scr = g_scr;
                            g_scr = SCR_USB_AUDIO;
                            g_usb_sel = 0;
                            show_toast("UsbAudio 后台服务已启动");
                        } else {
                            show_toast("启动 UsbAudio 服务失败");
                        }
                    }
                } else if (g_menu_sel == quit_idx) {
                    g_menu_open = 0;
                    g_want_quit = 1;
                }
            }
        }
        return;
    }

    if (g_scr == SCR_WORKS) {
        if (bt == BT_B && g_tab < UI_TAB_LOCAL && g_filter_kind != WORK_FILTER_NONE) {
            g_filter_kind = WORK_FILTER_NONE;
            g_filter_id[0] = '\0';
            g_filter_label[0] = '\0';
            g_page = 1;
            g_works_nav_tail = 0;
            post_current_works();
        } else if (bt == BT_L1 || bt == BT_R1) {
            int d = (bt == BT_R1) ? 1 : -1;
            g_filter_kind = WORK_FILTER_NONE;
            g_filter_id[0] = '\0';
            g_filter_label[0] = '\0';
            g_tab = (UiTab)(((int)g_tab + d + UI_TAB_COUNT) % UI_TAB_COUNT);
            if (g_tab == UI_TAB_LOCAL) {
                refresh_local_cache();
                for (int i = 0; i < g_local_count && i < 6; i++) {
                    cover_enqueue(g_local_works[i].work.id, 0);
                }
            } else {
                g_page = 1;
                g_works_nav_tail = 0;
                if (g_tab == UI_TAB_RANDOM) next_random_seed();
                post_current_works();
            }
        } else if (bt == BT_L2 || bt == BT_R2) {
            if (g_tab == UI_TAB_LOCAL) {
                g_dl_prev_scr = SCR_WORKS;
                g_scr = SCR_DL_QUEUE;
                refresh_local_cache();
            } else if (g_tab == UI_TAB_RANDOM && g_filter_kind == WORK_FILTER_NONE) {
                if (!g_api_busy_works) {
                    g_page = 1;
                    g_works_nav_tail = 0;
                    next_random_seed();
                    post_current_works();
                    show_toast("正在换一批随机作品...");
                }
            } else if (bt == BT_L2) {
                if (g_page > 1 && !g_api_busy_works) {
                    g_page--;
                    g_works_nav_tail = 0;
                    post_current_works();
                }
            } else {
                int total_pages = g_works.page_size > 0 ? (g_works.total_count + g_works.page_size - 1) / g_works.page_size : 1;
                if (g_page < total_pages && !g_api_busy_works) {
                    g_page++;
                    g_works_nav_tail = 0;
                    post_current_works();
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
                    g_jump_page = g_page;
                    open_online_work_modal(&g_works.items[g_works_sel]);
                } else {
                    post_current_works();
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
                set_dim_mode_with_eq(1);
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
                DirStackFrame fr = g_parent_stack[--g_stack_depth];
                g_cur_parent = fr.parent_idx;
                rebuild_track_display();
                if (fr.sel >= 0 && fr.sel < g_disp_count) g_track_sel = fr.sel;
                if (fr.scroll >= 0 && fr.scroll < g_disp_count) g_track_scroll = fr.scroll;
                ensure_tracks_visible();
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
                set_dim_mode_with_eq(1);
            }
        } else if (bt == BT_A) {
            if (g_track_sel >= 0 && g_track_sel < g_disp_count) {
                int ni = g_disp_nodes[g_track_sel];
                if (g_tree.nodes[ni].type == NODE_FOLDER) {
                    if (g_stack_depth < 16) {
                        g_parent_stack[g_stack_depth].parent_idx = g_cur_parent;
                        g_parent_stack[g_stack_depth].sel = g_track_sel;
                        g_parent_stack[g_stack_depth].scroll = g_track_scroll;
                        g_stack_depth++;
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
                set_dim_mode_with_eq(1);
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
    } else if (g_scr == SCR_USB_AUDIO) {
        if (bt == BT_B) {
            g_scr = (g_usb_prev_scr == SCR_USB_AUDIO || g_usb_prev_scr == SCR_USB_DAC_DETAIL) ? SCR_WORKS : g_usb_prev_scr;
        } else if (bt == BT_A) {
            if (!usbaudio_link_daemon_alive()) {
                if (usbaudio_link_launch_daemon() == 0) {
                    apply_usb_audio_route(0);
                    show_toast("UsbAudio 后台服务已启动");
                } else {
                    show_toast("启动 UsbAudio 服务失败");
                }
            } else if (g_usb_sel == 4) {
                const char *opts[USB_HOTPLUG_MODE_COUNT];
                for (int i = 0; i < USB_HOTPLUG_MODE_COUNT; i++) opts[i] = usbaudio_link_hotplug_mode_label(i);
                opt_popup_open(POP_USB_HOTPLUG, "热插拔自动响应", opts, USB_HOTPLUG_MODE_COUNT, g_usb_cfg.hotplug_mode);
            } else if (g_usb_sel == 6) {
                UsbLinkState ust;
                usbaudio_link_get_state(&ust);
                int is_bi = !(g_usb_cfg.enabled && ust.connected);
                int n = usbaudio_link_preset_count();
                if (n > 0) {
                    const char *opts[OPT_POPUP_MAX];
                    int cnt = n < OPT_POPUP_MAX ? n : OPT_POPUP_MAX;
                    for (int i = 0; i < cnt; i++) opts[i] = usbaudio_link_preset_name(i);
                    opt_popup_open(POP_USB_EQ_PRESET, is_bi ? "当前内置 EQ 预设" : "当前 USB EQ 预设",
                                   opts, cnt, is_bi ? ust.builtin_active_preset_idx : ust.active_preset_idx);
                }
            } else if (g_usb_sel == 7) {
                const char *opts[USB_DIM_EQ_COUNT];
                for (int i = 0; i < USB_DIM_EQ_COUNT; i++) opts[i] = usbaudio_link_dim_eq_label(i);
                opt_popup_open(POP_USB_DIM_EQ, "暗夜模式自动切 EQ", opts, USB_DIM_EQ_COUNT, g_usb_cfg.dim_eq_preset);
            } else {
                step_usb_audio_option(g_usb_sel, 1);
            }
        }
    } else if (g_scr == SCR_USB_DAC_DETAIL) {
        if (bt == BT_B) {
            g_scr = (g_dac_detail_prev_scr == SCR_USB_DAC_DETAIL) ? SCR_USB_AUDIO : g_dac_detail_prev_scr;
        } else if (bt == BT_A) {
            usbaudio_link_poll(SDL_GetTicks(), 0, 1, NULL);
            if (usbaudio_link_get_dac_detail(&g_dac_detail) == 0) {
                show_toast("已刷新声卡硬件参数");
            } else {
                show_toast("无法读取声卡硬件参数");
                g_scr = SCR_USB_AUDIO;
            }
        }
    } else if (g_scr == SCR_HW) {
        scr_hw_handle_press(bt);
    } else if (g_scr == SCR_NOW) {
        if (bt == BT_START) {
            g_resume_prompt_active = 0;
            g_menu_open = 0;
            g_dim_last_a_ms = 0;
            set_dim_mode_with_eq(!platform_is_dim_mode());
        } else if (bt == BT_A) {
            if (g_resume_prompt_active && SDL_GetTicks() < g_resume_prompt_until) {
                double target = g_resume_prompt_sec;
                g_resume_prompt_active = 0;
                engine_seek_to(target);
                EngineSnap sn2;
                engine_snapshot(&sn2);
                sync_history_current(&sn2);
                char tbuf[24], msg[64];
                fmt_time(target, tbuf, sizeof(tbuf));
                snprintf(msg, sizeof(msg), "已跳转至 %s 续播", tbuf);
                show_toast(msg);
            } else {
                g_resume_prompt_active = 0;
                engine_toggle_pause();
                resume_capture_current(1);
            }
        } else if (bt == BT_X) {
            g_resume_prompt_active = 0;
            open_now_quick_modal(0);
        } else if (bt == BT_B) {
            g_resume_prompt_active = 0;
            if (platform_is_dim_mode()) {
                set_dim_mode_with_eq(0);
            } else {
                resume_capture_current(1);
                g_scr = (g_tree.count > 0) ? SCR_TRACKS : SCR_WORKS;
            }
        } else if (bt == BT_L1) {
            g_resume_prompt_active = 0;
            g_seek_pending = 0;
            g_lrc_offset_ms = 0;
            engine_prev();
        } else if (bt == BT_R1) {
            g_resume_prompt_active = 0;
            g_seek_pending = 0;
            g_lrc_offset_ms = 0;
            engine_next();
        } else if (bt == BT_L2) {
            g_resume_prompt_active = 0;
            queue_seek_delta(-60.0);
        } else if (bt == BT_R2) {
            g_resume_prompt_active = 0;
            queue_seek_delta(60.0);
        }
    }
}

/* ---------------- Rendering Helpers ---------------- */
static void draw_card_frame(int x, int y, int w, int h, int r, int sel,
                            SDL_Color bg, SDL_Color border_col) {
    if (sel) {
        SDL_Color glow = { border_col.r, border_col.g, border_col.b, 34 };
        ui_fill_round(x - 2, y - 2, w + 4, h + 4, r + 2, glow);
    }
    ui_fill_round(x, y, w, h, r, bg);
    if (sel) {
        ui_round_outline(x, y, w, h, r, 2, border_col);
        int pill_h = h - 24;
        if (pill_h >= 16) {
            ui_fill_round(x + 3, y + 12, 4, pill_h, 2, border_col);
        }
    }
}

static int draw_badge(int x, int y, const char *txt, SDL_Color bg, SDL_Color fg) {
    int fh = ui_font_height(F_XS);
    int h = fh + 4;
    if (h < 26) h = 26;
    int w = ui_text_width(F_XS, txt) + 18;
    if (w < 54) w = 54;
    ui_fill_round(x, y, w, h, 6, bg);
    ui_draw_text(F_XS, txt, x + w / 2, y + (h - fh) / 2, w - 6, ALIGN_CENTER, fg);
    return w;
}

/* 18x16 WiFi signal icon (bars bottom-aligned at y + 16) */
static void draw_wifi_icon(int x, int y, int up) {
    SDL_Color col = up ? COL_ACCENT : COL_DIM;
    SDL_Color off = { 64, 70, 86, 255 };
    ui_fill_round(x,      y + 10, 4, 6,  1, col);
    ui_fill_round(x + 7,  y + 5,  4, 11, 1, up ? col : off);
    ui_fill_round(x + 14, y,      4, 16, 1, up ? col : off);
}

/* 29x16 battery icon (body 26x16 + cap 3x6) */
static void draw_battery_icon(int x, int y, int pct, int charging) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    SDL_Color border = charging ? COL_ACCENT : (pct <= 15 ? COL_ERR : COL_GRAY);
    SDL_Color fill   = charging ? COL_ACCENT : (pct <= 15 ? COL_ERR : (pct <= 30 ? (SDL_Color){ 240, 190, 80, 255 } : COL_ACCENT));
    ui_round_outline(x, y, 26, 16, 3, 1, border);
    ui_fill(x + 26, y + 5, 3, 6, border);
    int fw = (20 * pct + 50) / 100;
    if (fw < 2 && pct > 0) fw = 2;
    if (fw > 20) fw = 20;
    if (fw > 0) ui_fill_round(x + 3, y + 3, fw, 10, 1, fill);
}

static void draw_status_right(const PlatformStatus *st, const char *extra) {
    const int bar_cy = 32;
    const int fh     = ui_font_height(F_XS);
    const int text_y = bar_cy - fh / 2;
    const int pill_h = (fh + 4 > 26) ? (fh + 4) : 26;
    const int pill_y = bar_cy - pill_h / 2;
    const int icon_y = bar_cy - 8; /* 16px icon height */
    const int gap    = 14;

    int rx = WIN_W - 24;

    /* 1. Clock */
    if (st->clock_str[0]) {
        int cw = ui_draw_text(F_XS, st->clock_str, rx, text_y, 100, ALIGN_RIGHT, COL_WHITE);
        rx -= cw + gap;
    }

    /* 2. Battery percentage + icon (tightly paired with 6px inner gap) */
    char bat_s[16];
    snprintf(bat_s, sizeof(bat_s), "%d%%%s", st->bat_pct >= 0 ? st->bat_pct : 0, st->charging ? "+" : "");
    int bw = ui_draw_text(F_XS, bat_s, rx, text_y, 64, ALIGN_RIGHT,
                          st->charging ? COL_ACCENT : (st->bat_pct >= 0 && st->bat_pct <= 15 ? COL_ERR : COL_GRAY));
    rx -= bw + 6 + 29;
    draw_battery_icon(rx, icon_y, st->bat_pct, st->charging);
    rx -= gap;

    /* 3. WiFi signal icon (18x16) */
    rx -= 18;
    draw_wifi_icon(rx, icon_y, st->wifi_up);
    rx -= gap;

    /* 4. External USB DAC or 3.5mm Headphone highlighted pill across all screens */
    if (usbaudio_link_daemon_alive()) {
        UsbLinkState ust_bar;
        usbaudio_link_get_state(&ust_bar);
        if (ust_bar.connected && ust_bar.card_index >= 0) {
            const char *dac_lbl = "DAC";
            int dw = ui_text_width(F_XS, dac_lbl) + 16;
            if (dw < 48) dw = 48;
            rx -= dw;
            SDL_Color dbg = g_usb_cfg.enabled ? COL_BADGE : COL_BLUE_BG;
            SDL_Color dfg = g_usb_cfg.enabled ? COL_ACCENT : COL_BLUE;
            ui_fill_round(rx, pill_y, dw, pill_h, 6, dbg);
            ui_round_outline(rx, pill_y, dw, pill_h, 6, 1, dfg);
            ui_draw_text(F_XS, dac_lbl, rx + dw / 2, pill_y + (pill_h - fh) / 2, dw - 4, ALIGN_CENTER, dfg);
            rx -= gap;
        } else if (ust_bar.hp_plugged) {
            const char *hp_lbl = "3.5mm";
            int dw = ui_text_width(F_XS, hp_lbl) + 16;
            if (dw < 56) dw = 56;
            rx -= dw;
            ui_fill_round(rx, pill_y, dw, pill_h, 6, COL_BLUE_BG);
            ui_round_outline(rx, pill_y, dw, pill_h, 6, 1, COL_BLUE);
            ui_draw_text(F_XS, hp_lbl, rx + dw / 2, pill_y + (pill_h - fh) / 2, dw - 4, ALIGN_CENTER, COL_BLUE);
            rx -= gap;
        }
    }

    /* 5. Sleep timer pill if active */
    if (g_sleep_mode != SLEEP_OFF) {
        char slp[32], slp_tag[44];
        format_sleep_status(slp, sizeof(slp), SDL_GetTicks());
        snprintf(slp_tag, sizeof(slp_tag), "定时 %s", slp);
        int sw = ui_text_width(F_XS, slp_tag) + 16;
        rx -= sw;
        ui_fill_round(rx, pill_y, sw, pill_h, 6, COL_BLUE_BG);
        ui_draw_text(F_XS, slp_tag, rx + sw / 2, pill_y + (pill_h - fh) / 2, sw - 4, ALIGN_CENTER, COL_BLUE);
        rx -= gap;
    }

    /* 6. Extra page/index + active download progress */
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

    char left_info[112] = "";
    if (dl_part[0] && extra && extra[0]) {
        snprintf(left_info, sizeof(left_info), "%s  ·  %s", dl_part, extra);
    } else if (dl_part[0]) {
        snprintf(left_info, sizeof(left_info), "%s", dl_part);
    } else if (extra && extra[0]) {
        snprintf(left_info, sizeof(left_info), "%s", extra);
    }
    if (left_info[0] && rx > 320) {
        ui_draw_text(F_XS, left_info, rx, text_y, rx - 300, ALIGN_RIGHT,
                     dl_part[0] ? COL_ACCENT : COL_GRAY);
    }
}

static void draw_footer(const char *hint) {
    ui_fill(0, WIN_H - 46, WIN_W, 46, COL_BAR);
    ui_fill(0, WIN_H - 46, WIN_W, 1, (SDL_Color){ 36, 42, 58, 255 });
    if (!hint || !hint[0]) return;

    int x = 22;
    const int y_pill = WIN_H - 36;
    const int y_txt = WIN_H - 35;
    const char *p = hint;
    while (*p && x < WIN_W - 40) {
        while (*p == ' ') p++;
        if (!*p) break;
        const char *sep = strstr(p, "  ");
        size_t seg_len = sep ? (size_t)(sep - p) : strlen(p);
        char seg[96];
        if (seg_len >= sizeof(seg)) seg_len = sizeof(seg) - 1;
        memcpy(seg, p, seg_len);
        seg[seg_len] = '\0';

        char *sp = strchr(seg, ' ');
        if (sp) {
            *sp = '\0';
            const char *key = seg;
            const char *desc = sp + 1;
            while (*desc == ' ') desc++;

            int kw = ui_text_width(F_XS, key) + 14;
            if (kw < 26) kw = 26;
            int dw = ui_text_width(F_XS, desc);
            if (x + kw + 6 + dw > WIN_W - 18) break;

            ui_fill_round(x, y_pill, kw, 25, 6, (SDL_Color){ 38, 44, 62, 255 });
            ui_round_outline(x, y_pill, kw, 25, 6, 1, (SDL_Color){ 66, 76, 102, 255 });
            ui_draw_text(F_XS, key, x + kw / 2, y_txt, kw - 4, ALIGN_CENTER, COL_WHITE);
            x += kw + 6;
            ui_draw_text(F_XS, desc, x, y_txt, WIN_W - x - 18, ALIGN_LEFT, COL_GRAY);
            x += dw + 16;
        } else {
            int sw = ui_draw_text(F_XS, seg, x, y_txt, WIN_W - x - 18, ALIGN_LEFT, COL_GRAY);
            x += sw + 16;
        }

        if (!sep) break;
        p = sep + 2;
    }
}

static void draw_mini_player(const EngineSnap *sn) {
    if (!sn || !sn->valid || !g_queue || sn->track_idx < 0 || sn->track_idx >= g_queue_n) return;
    SDL_Color acc = COL_ACCENT;
    if (g_now_work.id > 0) cover_peek_accent(g_now_work.id, &acc);

    const int mx = 24, my = 682, mw = WIN_W - 48, mh = 34;
    ui_fill_round(mx, my, mw, mh, 8, (SDL_Color){ 24, 29, 43, 255 });
    ui_round_outline(mx, my, mw, mh, 8, 1, (SDL_Color){ acc.r, acc.g, acc.b, 90 });

    const char *icon = sn->paused ? "⏸" : (sn->buffering ? "…" : "♪");
    ui_draw_text(F_XS, icon, mx + 14, my + 5, 24, ALIGN_LEFT, sn->paused ? COL_GRAY : acc);

    char t_cur[24], t_dur[24], rtxt[80];
    fmt_time(sn->elapsed, t_cur, sizeof(t_cur));
    fmt_time(sn->dur, t_dur, sizeof(t_dur));
    snprintf(rtxt, sizeof(rtxt), "%s / %s  ·  Y 展开", t_cur, sn->dur > 0 ? t_dur : "--:--");
    int rw = ui_text_width(F_XS, rtxt);
    ui_draw_text(F_XS, rtxt, mx + mw - 14, my + 5, 260, ALIGN_RIGHT, COL_GRAY);

    const char *title = g_queue[sn->track_idx].title;
    int tw = mw - rw - 64;
    if (tw > 80) {
        ui_draw_text(F_XS, title, mx + 38, my + 5, tw, ALIGN_LEFT, COL_WHITE);
    }

    /* Thin progress accent line along bottom edge */
    double frac = (sn->dur > 0.0) ? (sn->elapsed / sn->dur) : 0.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    int px = mx + 8, pw = mw - 16;
    ui_fill(px, my + mh - 3, pw, 2, (SDL_Color){ 42, 48, 66, 255 });
    int fw = (int)(pw * frac);
    if (fw > 0) ui_fill(px, my + mh - 3, fw, 2, acc);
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
        const int has_mini = (sn && sn->valid) ? 1 : 0;
        const int row_step = has_mini ? 142 : 148;
        const int card_h = has_mini ? 134 : 138;
        const int base_y = has_mini ? 111 : 114;
        const int cov_sz = has_mini ? 116 : 120;
        /* Two-pass Z-order: draw unselected rows first, selected row last so popped cover & glow layer cleanly above neighbors */
        for (int pass = 0; pass < 2; pass++) {
            for (int row = 0; row < 4; row++) {
                int idx = g_local_scroll + row;
                if (idx >= g_local_count) break;
                int sel = (idx == g_local_sel);
                if (sel != pass) continue;
                const DlWorkEntry *e = &g_local_works[idx];
                const WorkItem *w = &e->work;
                int y = base_y + row * row_step;

                draw_card_frame(24, y, card_w, card_h, 14, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);

                SDL_Color acc = COL_ACCENT;
                SDL_Texture *cov = cover_get_tex(w->id, 0, &acc);
                int draw_sz = sel ? (cov_sz + 26) : cov_sz;
                int cov_x = sel ? 17 : 34;
                int cov_y = y + (card_h - draw_sz) / 2;
                int cov_r = (draw_sz * 12 + 80) / 160;
                if (sel) {
                    ui_draw_cover_glow(cov_x, cov_y, draw_sz, cov_r, 38, acc, 0.45f, 0.45f, 1.38f);
                }
                if (cov) {
                    SDL_Rect dst = { cov_x, cov_y, draw_sz, draw_sz };
                    SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
                } else {
                    ui_draw_placeholder(cov_x, cov_y, draw_sz, 0);
                }
                if (sel) {
                    ui_draw_cover_rim(cov_x, cov_y, draw_sz, cov_r, acc, 0.45f, 0.45f, 1.38f);
                } else {
                    ui_round_outline(cov_x, cov_y, draw_sz, draw_sz, cov_r, 1, (SDL_Color){ 255, 255, 255, 24 });
                }

                int cx = sel ? 186 : 170;
                int cw = card_w - (sel ? 176 : 160);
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
                {
                    const ResumeEntry *re = resume_find(w->id);
                    if (re && re->position_sec >= 8.0) {
                        char rtm[20], rlbl[32];
                        fmt_time(re->position_sec, rtm, sizeof(rtm));
                        snprintf(rlbl, sizeof(rlbl), "续播 %s", rtm);
                        bx += draw_badge(bx, y + 102, rlbl, COL_BLUE_BG, COL_BLUE) + 10;
                    }
                }

                char sz[32], sub[128];
                dl_fmt_bytes(e->total_bytes, sz, sizeof(sz));
                snprintf(sub, sizeof(sub), "RJ%d  ·  %d轨  ·  %s", w->id, e->downloaded_tracks, sz);
                ui_draw_text(F_XS, sub, bx, y + 103, cw - (bx - cx), ALIGN_LEFT, COL_DIM);
            }
        }
        draw_scrollbar(WIN_W - 22, base_y, 8, row_step * 3 + card_h, g_local_scroll, 4, g_local_count, COL_ACCENT);
    }

    draw_mini_player(sn);
    if (sn->valid) {
        draw_footer("A 离线打开  X 管理/删除  L2/R2 下载队列  L1/R1 切页签  Y 回播放页  Select 息屏");
    } else {
        draw_footer("A 离线打开  X 管理/删除  L2/R2 下载队列  L1/R1 切页签  Select 息屏  Menu 菜单");
    }
}

static void draw_works(const PlatformStatus *st, const EngineSnap *sn) {
    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    if (g_tab < UI_TAB_LOCAL && g_filter_kind != WORK_FILTER_NONE) {
        int fx = 24 + draw_badge(24, 19, "筛选", COL_BLUE_BG, COL_BLUE) + 12;
        ui_draw_text(F_S, g_filter_label, fx, 17, 420, ALIGN_LEFT, COL_WHITE);
    } else {
        int tx = 24;
        for (int i = 0; i < UI_TAB_COUNT; i++) {
            int active = ((int)g_tab == i);
            int w = ui_text_width(F_S, TAB_NAMES[i]);
            ui_draw_text(F_S, TAB_NAMES[i], tx, 17, 100, ALIGN_LEFT, active ? COL_WHITE : COL_DIM);
            if (active) ui_fill_round(tx, 54, w, 4, 2, COL_ACCENT);
            tx += w + 24;
        }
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
        const int has_mini = (sn && sn->valid) ? 1 : 0;
        const int row_step = has_mini ? 151 : 158;
        const int card_h = has_mini ? 142 : 146;
        const int base_y = has_mini ? 74 : 78;
        const int cov_sz = has_mini ? 124 : 128;
        /* Two-pass Z-order: draw unselected rows first, selected row last so popped cover & glow layer cleanly above neighbors */
        for (int pass = 0; pass < 2; pass++) {
            for (int row = 0; row < 4; row++) {
                int idx = g_works_scroll + row;
                if (idx >= g_works.count) break;
                int sel = (idx == g_works_sel);
                if (sel != pass) continue;
                const WorkItem *w = &g_works.items[idx];
                int y = base_y + row * row_step;

                draw_card_frame(24, y, card_w, card_h, 14, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);

                SDL_Color acc = COL_ACCENT;
                SDL_Texture *cov = cover_get_tex(w->id, 0, &acc);
                int draw_sz = sel ? (cov_sz + 28) : cov_sz;
                int cov_x = sel ? 16 : 34;
                int cov_y = y + (card_h - draw_sz) / 2;
                int cov_r = (draw_sz * 12 + 80) / 160;
                if (sel) {
                    ui_draw_cover_glow(cov_x, cov_y, draw_sz, cov_r, 38, acc, 0.45f, 0.45f, 1.38f);
                }
                if (cov) {
                    SDL_Rect dst = { cov_x, cov_y, draw_sz, draw_sz };
                    SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
                } else {
                    ui_draw_placeholder(cov_x, cov_y, draw_sz, 0);
                }
                if (sel) {
                    ui_draw_cover_rim(cov_x, cov_y, draw_sz, cov_r, acc, 0.45f, 0.45f, 1.38f);
                } else {
                    ui_round_outline(cov_x, cov_y, draw_sz, draw_sz, cov_r, 1, (SDL_Color){ 255, 255, 255, 24 });
                }

                int cx = sel ? 196 : 180;
                int cw = card_w - (sel ? 186 : 170);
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
                {
                    const ResumeEntry *re = resume_find(w->id);
                    if (re && re->position_sec >= 8.0) {
                        char rtm[20], rlbl[32];
                        fmt_time(re->position_sec, rtm, sizeof(rtm));
                        snprintf(rlbl, sizeof(rlbl), "续播 %s", rtm);
                        bx += draw_badge(bx, y + 108, rlbl, COL_BLUE_BG, COL_BLUE) + 10;
                    }
                }
                char dur[32];
                fmt_time(w->total_duration, dur, sizeof(dur));
                char sub[128];
                snprintf(sub, sizeof(sub), "RJ%d   %s   %s", w->id, w->release[0] ? w->release : "", w->total_duration > 0 ? dur : "");
                ui_draw_text(F_XS, sub, bx, y + 109, cw - (bx - cx), ALIGN_LEFT, COL_DIM);
            }
        }
        draw_scrollbar(WIN_W - 22, base_y, 8, row_step * 3 + card_h, g_works_scroll, 4, g_works.count, COL_ACCENT);
    }

    draw_mini_player(sn);
    if (g_filter_kind != WORK_FILTER_NONE) {
        draw_footer("A 打开  B 返回全部  X 操作/跳页  L2/R2 翻页  L1/R1 切页签");
    } else if (g_tab == UI_TAB_RANDOM) {
        if (sn->valid) {
            draw_footer("A 打开  L2/R2 换一批  X 操作/换一批  L1/R1 切页签  Y 回播放页");
        } else {
            draw_footer("A 打开  L2/R2 换一批  X 操作/换一批  L1/R1 切页签  Select 息屏");
        }
    } else if (sn->valid) {
        draw_footer("A 打开  X 操作/跳页  L1/R1 切页签  L2/R2 翻页  Y 回播放页  Select 息屏");
    } else {
        draw_footer("A 打开  X 操作/跳页  L1/R1 切页签  L2/R2 翻页  Select 息屏  Menu 菜单");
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
        const int has_mini = (sn && sn->valid) ? 1 : 0;
        const int row_step = has_mini ? 62 : 64;
        const int row_h = has_mini ? 54 : 56;
        const int base_y = has_mini ? 118 : 122;
        for (int r = 0; r < vis; r++) {
            int i = g_track_scroll + r;
            if (i >= g_disp_count) break;
            int ni = g_disp_nodes[i];
            const TrackNode *n = &g_tree.nodes[ni];
            int sel = (i == g_track_sel);
            int y = base_y + r * row_step;
            int playing = (n->type == NODE_AUDIO && sn->valid && sn->work_id == g_tree.work_id && sn->api_track_index == n->track_index);

            draw_card_frame(24, y, row_w, row_h, 10, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);

            if (n->type == NODE_FOLDER) {
                ui_fill_round(38, y + 12, 64, 30, 6, COL_BADGE);
                ui_draw_text(F_XS, "目录", 70, y + 14, 60, ALIGN_CENTER, COL_ACCENT);
                int right_x = 24 + row_w - 14;
                if (g_tracks_local_mode) {
                    char rinfo[48], sz[24];
                    dl_fmt_bytes(n->local_size, sz, sizeof(sz));
                    snprintf(rinfo, sizeof(rinfo), "%d轨 · %s", n->local_track_count, sz);
                    int rw = ui_draw_text(F_XS, rinfo, right_x, y + 15, 170, ALIGN_RIGHT, COL_GRAY);
                    right_x -= rw + 10;
                } else {
                    int ftot = n->total_track_count;
                    int floc = n->local_track_count;
                    if (floc > 0) {
                        int full = (ftot > 0 && floc >= ftot);
                        const char *dl_txt = full ? "已下" : "部分";
                        int bw = ui_text_width(F_XS, dl_txt) + 18;
                        if (bw < 54) bw = 54;
                        right_x -= bw;
                        draw_badge(right_x, y + 14, dl_txt,
                                   full ? COL_BADGE : COL_BLUE_BG, full ? COL_ACCENT : COL_BLUE);
                        right_x -= 8;
                    }
                }
                if (n->is_resume) {
                    int bw = ui_text_width(F_XS, "续播") + 18;
                    if (bw < 54) bw = 54;
                    right_x -= bw;
                    draw_badge(right_x, y + 14, "续播", COL_BLUE_BG, COL_BLUE);
                    right_x -= 8;
                }
                int title_w = right_x - 116;
                if (title_w < 80) title_w = 80;
                if (sel) {
                    if (ui_draw_text_marquee(F_S, n->title, 116, y + 12, title_w, COL_WHITE, SDL_GetTicks() - g_track_sel_ms)) {
                        g_marquee_active = 1;
                    }
                } else {
                    ui_draw_text(F_S, n->title, 116, y + 12, title_w, ALIGN_LEFT, COL_WHITE);
                }
            } else {
                char dur[24];
                fmt_time(n->duration, dur, sizeof(dur));
                ui_draw_text(F_S, playing ? "♪" : "•", 40, y + 12, 30, ALIGN_LEFT, playing ? COL_ACCENT : COL_DIM);
                SDL_Color tcol = playing ? COL_ACCENT : COL_WHITE;
                int right_x = 24 + row_w - 14;
                if (g_tracks_local_mode) {
                    char rinfo[48], sz[24];
                    dl_fmt_bytes(n->local_size, sz, sizeof(sz));
                    snprintf(rinfo, sizeof(rinfo), "%s · %s", dur, sz);
                    int rw = ui_draw_text(F_XS, rinfo, right_x, y + 15, 190, ALIGN_RIGHT, COL_GRAY);
                    right_x -= rw + 10;
                } else {
                    int dw = ui_draw_text(F_XS, dur, right_x, y + 15, 110, ALIGN_RIGHT, COL_GRAY);
                    right_x -= dw + 10;
                    if (n->is_local) {
                        int bw = ui_text_width(F_XS, "已下") + 18;
                        if (bw < 54) bw = 54;
                        right_x -= bw;
                        draw_badge(right_x, y + 14, "已下", COL_BADGE, COL_ACCENT);
                        right_x -= 8;
                    }
                }
                if (n->is_resume) {
                    const ResumeEntry *re = resume_find(g_tree.work_id);
                    char rlbl[32] = "续播";
                    if (re && re->position_sec >= 8.0) {
                        char rtm[20];
                        fmt_time(re->position_sec, rtm, sizeof(rtm));
                        snprintf(rlbl, sizeof(rlbl), "续播 %s", rtm);
                    }
                    int bw = ui_text_width(F_XS, rlbl) + 18;
                    if (bw < 54) bw = 54;
                    right_x -= bw;
                    draw_badge(right_x, y + 14, rlbl, COL_BLUE_BG, COL_BLUE);
                    right_x -= 8;
                }
                int title_w = right_x - 76;
                if (title_w < 80) title_w = 80;
                if (sel) {
                    if (ui_draw_text_marquee(F_S, n->title, 76, y + 12, title_w, tcol, SDL_GetTicks() - g_track_sel_ms)) {
                        g_marquee_active = 1;
                    }
                } else {
                    ui_draw_text(F_S, n->title, 76, y + 12, title_w, ALIGN_LEFT, tcol);
                }
            }
        }
        draw_scrollbar(WIN_W - 22, base_y, 8, row_step * (vis - 1) + row_h, g_track_scroll, vis, g_disp_count, COL_ACCENT);
    }

    draw_mini_player(sn);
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

            draw_card_frame(24, y, card_w, card_h, 14, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);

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

    double disp_el = g_seek_pending ? g_seek_target : sn->elapsed;
    int ms = (int)(disp_el * 1000.0) + g_lrc_offset_ms;
    int li = find_lrc_index(&g_now_lrc, ms);
    int cur_i = (li >= 0) ? li : 0;
    const char *prev_t = (li > 0) ? g_now_lrc.lines[li - 1].text : "";
    const char *curr_t = g_now_lrc.lines[cur_i].text;
    const char *curr_tr = g_now_lrc.lines[cur_i].trans;
    const char *next_t = (cur_i + 1 < g_now_lrc.count) ? g_now_lrc.lines[cur_i + 1].text : "";

    int pad_x = 24;
    int tw = bw - pad_x * 2;
    int side_max_h = 44;
    int main_h_cap = (curr_tr && curr_tr[0]) ? 86 : max_main_h;
    SDL_Color c_trans = { 172, 206, 232, 255 };

    int h_prev = (prev_t && prev_t[0]) ? ui_measure_text_wrap(f_side, prev_t, tw, side_max_h, c_prev) : 0;
    int h_curr = (curr_t && curr_t[0]) ? ui_measure_text_wrap(f_main, curr_t, tw, main_h_cap, c_curr) : 0;
    int h_tr   = (curr_tr && curr_tr[0]) ? ui_measure_text_wrap(F_S, curr_tr, tw, 56, c_trans) : 0;
    int h_next = (next_t && next_t[0]) ? ui_measure_text_wrap(f_side, next_t, tw, side_max_h, c_next) : 0;

    int total_h = h_prev + h_curr + h_tr + h_next;
    if (h_prev > 0 && h_curr > 0) total_h += gap;
    if (h_curr > 0 && h_tr > 0)   total_h += 6;
    if ((h_curr > 0 || h_tr > 0) && h_next > 0) total_h += gap;

    int y = by + (bh - total_h) / 2;
    if (y < by + 8) y = by + 8;

    if (h_prev > 0) {
        ui_draw_text_wrap_align(f_side, prev_t, bx + pad_x, y, tw, side_max_h, ALIGN_CENTER, c_prev);
        y += h_prev + gap;
    }
    if (h_curr > 0) {
        ui_draw_text_wrap_align(f_main, curr_t, bx + pad_x, y, tw, main_h_cap, ALIGN_CENTER, c_curr);
        y += h_curr + (h_tr > 0 ? 6 : gap);
    }
    if (h_tr > 0) {
        ui_draw_text_wrap_align(F_S, curr_tr, bx + pad_x, y, tw, 56, ALIGN_CENTER, c_trans);
        y += h_tr + gap;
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

    double disp_el = g_seek_pending ? g_seek_target : sn->elapsed;
    int ms = (int)(disp_el * 1000.0) + g_lrc_offset_ms;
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

static void draw_now_dim(const PlatformStatus *st, const EngineSnap *sn) {
    SDL_Color accent = COL_ACCENT;
    SDL_Texture *cov = cover_get_tex(g_now_work.id, 1, &accent);

    int cov_sz = 340;
    int cov_x = 46;
    int cov_y = 64;

    float vu_l = 0.0f, vu_r = 0.0f;
    engine_get_vu(&vu_l, &vu_r);
    int playing_now = (sn->valid && !sn->paused && !sn->buffering && !sn->ended);
    float dim_avg_vu = playing_now ? 0.5f * (vu_l + vu_r) : 0.0f;
    int dim_spread = 42 + (int)(24.0f * dim_avg_vu + 0.5f);
    float dim_glow_int = playing_now ? 1.15f : 0.55f;
    ui_draw_cover_glow(cov_x, cov_y, cov_sz, 16, dim_spread, accent,
                       playing_now ? vu_l : 0.0f, playing_now ? vu_r : 0.0f, dim_glow_int);

    if (cov) {
        SDL_Rect dst = { cov_x, cov_y, cov_sz, cov_sz };
        SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
    } else {
        ui_draw_placeholder(cov_x, cov_y, cov_sz, 1);
    }
    ui_draw_cover_rim(cov_x, cov_y, cov_sz, 16, accent,
                      playing_now ? vu_l : 0.0f, playing_now ? vu_r : 0.0f, dim_glow_int);

    /* V4: Soft bedside clock, battery, track index & sleep timer below cover */
    int cx = cov_x + cov_sz / 2;
    SDL_Color c_clk = { 198, 206, 222, 255 };
    SDL_Color c_sub = { 138, 146, 166, 255 };
    if (st && st->clock_str[0]) {
        ui_draw_text(F_XL, st->clock_str, cx, 434, 340, ALIGN_CENTER, c_clk);
    }
    char sub_info[64];
    if (sn->valid && g_queue_n > 0) {
        snprintf(sub_info, sizeof(sub_info), "第 %d/%d 轨  ·  电量 %d%%%s",
                 sn->track_idx + 1, g_queue_n,
                 (st && st->bat_pct >= 0) ? st->bat_pct : 0,
                 (st && st->charging) ? "+" : "");
    } else {
        snprintf(sub_info, sizeof(sub_info), "电量 %d%%%s",
                 (st && st->bat_pct >= 0) ? st->bat_pct : 0,
                 (st && st->charging) ? "+" : "");
    }
    ui_draw_text(F_S, sub_info, cx, 494, 360, ALIGN_CENTER, c_sub);

    if (g_sleep_mode != SLEEP_OFF) {
        char slp[32], slp_lbl[64];
        format_sleep_status(slp, sizeof(slp), SDL_GetTicks());
        snprintf(slp_lbl, sizeof(slp_lbl), "睡眠定时 · %s", slp);
        ui_draw_text(F_S, slp_lbl, cx, 536, 360, ALIGN_CENTER, COL_BLUE);
    }

    /* Right column: multi-line context lyrics */
    draw_lyric_multi(428, 24, 568, 616, sn);

    /* Bottom progress bar + exit hint */
    double disp_el = g_seek_pending ? g_seek_target : sn->elapsed;
    char t_cur[24], t_dur[24];
    fmt_time(disp_el, t_cur, sizeof(t_cur));
    fmt_time(sn->dur, t_dur, sizeof(t_dur));

    SDL_Color c_time = { 170, 178, 194, 255 };
    SDL_Color c_hint = {
        (uint8_t)(accent.r * 75 / 100),
        (uint8_t)(accent.g * 75 / 100),
        (uint8_t)(accent.b * 75 / 100),
        255
    };
    const char *state = sn->paused ? "已暂停 · 双击A继续 · Start退出"
                      : (sn->buffering ? "缓冲中 · Start退出" : "暗屏专注 · 双击A暂停 · Start退出");
    ui_draw_text(F_S, t_cur, 40, 668, 140, ALIGN_LEFT, c_time);
    ui_draw_text(F_S, state, WIN_W / 2, 668, 520, ALIGN_CENTER, sn->paused ? c_time : c_hint);
    ui_draw_text(F_S, sn->dur > 0 ? t_dur : "--:--", WIN_W - 40, 668, 140, ALIGN_RIGHT, c_time);

    int bar_x = 40, bar_y = 714, bar_w = WIN_W - 80, bar_h = 12;
    ui_fill_round(bar_x, bar_y, bar_w, bar_h, 6, (SDL_Color){ 36, 40, 52, 255 });
    double frac = (sn->dur > 0.0) ? (disp_el / sn->dur) : 0.0;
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

static void draw_vu_bars(int cx, int cy, float vu_l, float vu_r, SDL_Color col, int active) {
    static const float WEIGHTS[5] = { 1.0f, 0.85f, 0.70f, 0.52f, 0.36f };
    SDL_Color dim = { col.r, col.g, col.b, 50 };
    for (int i = 0; i < 5; i++) {
        float lv = active ? (vu_l * WEIGHTS[i]) : 0.0f;
        float rv = active ? (vu_r * WEIGHTS[i]) : 0.0f;
        int hl = 4 + (int)(lv * 18.0f + 0.5f);
        int hr = 4 + (int)(rv * 18.0f + 0.5f);
        if (hl > 22) hl = 22;
        if (hr > 22) hr = 22;
        int lx = cx - 72 - i * 8;
        int rx = cx + 68 + i * 8;
        ui_fill_round(lx, cy - hl / 2, 4, hl, 2, (active && lv > 0.04f) ? col : dim);
        ui_fill_round(rx, cy - hr / 2, 4, hr, 2, (active && rv > 0.04f) ? col : dim);
    }
}

static void fmt_rate_khz(int rate, char *buf, size_t sz);

static void draw_now(const PlatformStatus *st, const EngineSnap *sn) {
    if (platform_is_dim_mode()) {
        draw_now_dim(st, sn);
        return;
    }

    SDL_Color accent = COL_ACCENT;
    SDL_Texture *cov = cover_get_tex(g_now_work.id, 1, &accent);

    /* V2: Ambient blurred cover background with dark scrim for high legibility */
    SDL_Texture *blur = cover_get_blur_tex(g_now_work.id);
    if (blur) {
        SDL_SetTextureAlphaMod(blur, 125);
        SDL_Rect full = { 0, 0, WIN_W, WIN_H };
        SDL_RenderCopy(ui_renderer(), blur, NULL, &full);
        ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 10, 13, 21, 185 });
    }

    ui_fill(0, 0, WIN_W, 64, (SDL_Color){ 18, 22, 34, 220 });
    char idx_str[48] = "";
    if (sn->valid && g_queue_n > 0) snprintf(idx_str, sizeof(idx_str), "正在播放  (%d / %d)", sn->track_idx + 1, g_queue_n);
    else snprintf(idx_str, sizeof(idx_str), "正在播放");
    int hx = 24 + ui_draw_text(F_S, idx_str, 24, 17, 360, ALIGN_LEFT, COL_WHITE) + 12;

    if (g_queue && sn->valid && sn->track_idx >= 0 && sn->track_idx < g_queue_n) {
        const char *u = g_queue[sn->track_idx].stream_url;
        if (strncmp(u, "http://", 7) != 0 && strncmp(u, "https://", 8) != 0) {
            hx += draw_badge(hx, 19, "本地", COL_BADGE, COL_ACCENT) + 8;
        }
    }
    RepeatMode rmode = engine_get_repeat();
    if (rmode != REPEAT_NONE) {
        hx += draw_badge(hx, 19, rmode == REPEAT_ONE ? "单曲" : "循环", COL_BLUE_BG, COL_BLUE) + 8;
    }
    {
        EngineAudioInfo ainfo;
        engine_get_audio_info(&ainfo);
        UsbLinkState ust_h;
        usbaudio_link_get_state(&ust_h);
        if (ainfo.using_usb && ainfo.os_is_native_dsd) {
            char cb[48], dsd_lbl[64];
            os_combo_badge(ainfo.os_out_mode, ainfo.os_filter, cb, sizeof(cb));
            snprintf(dsd_lbl, sizeof(dsd_lbl), "Native %s", cb);
            hx += draw_badge(hx, 19, dsd_lbl, COL_PURP_BG, COL_PURP) + 8;
        } else if (ainfo.using_usb && ainfo.os_is_dop) {
            char cb[48], dop_lbl[64];
            os_combo_badge(ainfo.os_out_mode, ainfo.os_filter, cb, sizeof(cb));
            snprintf(dop_lbl, sizeof(dop_lbl), "DoP %s", cb);
            hx += draw_badge(hx, 19, dop_lbl, COL_PURP_BG, COL_PURP) + 8;
        } else if (ainfo.out_route != ENGINE_ROUTE_DMIX && ainfo.os_out_mode != OS_OUT_OFF && ainfo.os_factor > 1) {
            char os_b[48];
            int cross_44_48 = (ainfo.out_route == ENGINE_ROUTE_BUILTIN_DIRECT &&
                               ainfo.src_sample_rate > 0 && (ainfo.src_sample_rate % 44100) == 0 &&
                               (ainfo.sample_rate % 48000) == 0);
            if (cross_44_48) snprintf(os_b, sizeof(os_b), "48k\xC3\x97%d %s", ainfo.os_factor, os_filter_meta(ainfo.os_filter)->short_badge);
            else snprintf(os_b, sizeof(os_b), "%dx %s", ainfo.os_factor, os_filter_meta(ainfo.os_filter)->short_badge);
            hx += draw_badge(hx, 19, os_b, COL_BADGE, COL_ACCENT) + 8;
        } else if (ainfo.out_route == ENGINE_ROUTE_BUILTIN_DIRECT) {
            hx += draw_badge(hx, 19, ainfo.hw_bit_depth == 24 ? "内置 24-bit" : "内置直通", COL_BLUE_BG, COL_BLUE) + 8;
        }
        int eq_on_h = (ainfo.out_route == ENGINE_ROUTE_USB)
                      ? (ust_h.daemon_alive && ust_h.eq_enabled)
                      : (ust_h.daemon_alive && ust_h.builtin_eq_enabled);
        if (eq_on_h && hx < 640) {
            hx += draw_badge(hx, 19, (ainfo.out_route == ENGINE_ROUTE_USB) ? "USB EQ" : "内置 EQ", COL_BLUE_BG, COL_BLUE) + 8;
        }
    }
    (void)hx;
    draw_status_right(st, NULL);

    float vu_l = 0.0f, vu_r = 0.0f;
    engine_get_vu(&vu_l, &vu_r);
    int playing_now = (sn->valid && !sn->paused && !sn->buffering && !sn->ended);
    float avg_vu = playing_now ? 0.5f * (vu_l + vu_r) : 0.0f;
    int glow_spread = 46 + (int)(28.0f * avg_vu + 0.5f); /* Option B: 46px idle -> 74px peak */
    float glow_int = playing_now ? 1.48f : 0.88f;

    /* Audio-reactive gradient rounded edge glow around cover artwork */
    ui_draw_cover_glow(36, 86, 250, 12, glow_spread, accent,
                       playing_now ? vu_l : 0.0f, playing_now ? vu_r : 0.0f, glow_int);

    if (cov) {
        SDL_Rect dst = { 36, 86, 250, 250 };
        SDL_RenderCopy(ui_renderer(), cov, NULL, &dst);
    } else {
        ui_draw_placeholder(36, 86, 250, 1);
    }
    ui_draw_cover_rim(36, 86, 250, 12, accent,
                      playing_now ? vu_l : 0.0f, playing_now ? vu_r : 0.0f, glow_int);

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
        ui_draw_text(F_XS, sn->error, rx, 296, rw, ALIGN_LEFT, COL_ERR);
    } else if (sn->buffering) {
        ui_draw_text(F_XS, "正在缓冲音频流...", rx, 296, rw, ALIGN_LEFT, accent);
    } else if (sn->ended) {
        ui_draw_text(F_XS, "播放结束", rx, 296, rw, ALIGN_LEFT, COL_GRAY);
    } else {
        /* Dynamic 2-line audio chain + playing file details (zero ellipsis truncation) */
        EngineAudioInfo ainfo;
        engine_get_audio_info(&ainfo);
        UsbLinkState ust_n;
        usbaudio_link_get_state(&ust_n);
        if (ainfo.playing_valid) {
            char out_sr[24], chain_s[160], file_s[160];
            fmt_rate_khz(ainfo.sample_rate, out_sr, sizeof(out_sr));
            const char *route_s = (ainfo.out_route == ENGINE_ROUTE_USB)
                                  ? (ainfo.direct_hw ? "USB DAC hw" : "USB DAC")
                                  : (ainfo.out_route == ENGINE_ROUTE_BUILTIN_DIRECT
                                     ? (ust_n.hp_plugged ? "内置 3.5mm 直通" : "内置扬声器直通")
                                     : "系统混音");
            if (ainfo.os_is_native_dsd) {
                char cb[48];
                os_combo_badge(ainfo.os_out_mode, ainfo.os_filter, cb, sizeof(cb));
                snprintf(chain_s, sizeof(chain_s), "%s · Native %s · %s", route_s, cb, out_sr);
            } else if (ainfo.os_is_dop) {
                char cb[48];
                os_combo_badge(ainfo.os_out_mode, ainfo.os_filter, cb, sizeof(cb));
                snprintf(chain_s, sizeof(chain_s), "%s · DoP %s · %s", route_s, cb, out_sr);
            } else if (ainfo.os_out_mode != OS_OUT_OFF && ainfo.os_factor > 1) {
                snprintf(chain_s, sizeof(chain_s), "%s · %d-bit · %s (%dx %s)",
                         route_s, ainfo.hw_bit_depth, out_sr, ainfo.os_factor,
                         os_filter_meta(ainfo.os_filter)->short_badge);
            } else {
                snprintf(chain_s, sizeof(chain_s), "%s · %d-bit · %s · 1x 原生",
                         route_s, ainfo.hw_bit_depth, out_sr);
            }
            ui_draw_text(F_XS, chain_s, rx, 294, rw, ALIGN_LEFT,
                         (ainfo.os_is_dop || ainfo.os_is_native_dsd) ? COL_PURP
                         : (ainfo.out_route == ENGINE_ROUTE_USB ? COL_ACCENT : COL_BLUE));

            const char *cd = ainfo.src_codec[0] ? ainfo.src_codec : "STREAM";
            char s_sr[24] = "", s_bits[20] = "", s_br[28] = "", s_ch[16] = "";
            if (ainfo.src_sample_rate > 0) fmt_rate_khz(ainfo.src_sample_rate, s_sr, sizeof(s_sr));
            if (ainfo.src_bit_depth > 0) snprintf(s_bits, sizeof(s_bits), " · %d-bit", ainfo.src_bit_depth);
            if (ainfo.src_bitrate_kbps > 0) snprintf(s_br, sizeof(s_br), " · %d kbps", ainfo.src_bitrate_kbps);
            if (ainfo.src_channels > 0) snprintf(s_ch, sizeof(s_ch), " · %dch", ainfo.src_channels);
            if (g_lrc_offset_ms != 0) {
                snprintf(file_s, sizeof(file_s), "%s%s%s%s%s · 字幕 %+.1fs",
                         cd, s_bits, s_sr[0] ? " · " : "", s_sr, s_br, (double)g_lrc_offset_ms / 1000.0);
            } else if (s_sr[0]) {
                snprintf(file_s, sizeof(file_s), "源文件: %s%s · %s%s%s", cd, s_bits, s_sr, s_br, s_ch);
            } else {
                snprintf(file_s, sizeof(file_s), "源文件: %s (流式直连)%s", cd, s_br);
            }
            ui_draw_text(F_XS, file_s, rx, 322, rw, ALIGN_LEFT, COL_GRAY);
        } else if (g_lrc_offset_ms != 0) {
            char off_s[48];
            snprintf(off_s, sizeof(off_s), "字幕偏移 %+.1fs", (double)g_lrc_offset_ms / 1000.0);
            ui_draw_text(F_XS, off_s, rx, 302, rw, ALIGN_LEFT, COL_DIM);
        }
    }

    /* Lyric box: translucent glass panel over ambient background */
    ui_fill_round(36, 358, WIN_W - 72, 236, 16, (SDL_Color){ 16, 20, 31, 195 });
    ui_round_outline(36, 358, WIN_W - 72, 236, 16, 1, (SDL_Color){ accent.r, accent.g, accent.b, 72 });
    draw_lyric_block(36, 358, WIN_W - 72, 236,
                     F_XS, F_L, 10, 128,
                     COL_DIM, COL_WHITE, COL_GRAY, COL_DIM, sn);

    /* Progress bar + V2 stereo VU bars + scrubber thumb & seek preview */
    double disp_el = g_seek_pending ? g_seek_target : sn->elapsed;
    char t_cur[24], t_dur[24];
    fmt_time(disp_el, t_cur, sizeof(t_cur));
    fmt_time(sn->dur, t_dur, sizeof(t_dur));

    ui_draw_text(F_S, t_cur, 36, 616, 160, ALIGN_LEFT, g_seek_pending ? accent : COL_WHITE);
    ui_draw_text(F_S, sn->paused ? "已暂停" : (sn->buffering ? "缓冲中" : "播放中"),
                 WIN_W / 2, 616, 140, ALIGN_CENTER, sn->paused ? COL_GRAY : accent);
    ui_draw_text(F_S, sn->dur > 0 ? t_dur : "--:--", WIN_W - 36, 616, 160, ALIGN_RIGHT, COL_WHITE);

    draw_vu_bars(WIN_W / 2, 631, vu_l, vu_r, accent, playing_now);

    int bar_x = 36, bar_y = 662, bar_w = WIN_W - 72, bar_h = 10;
    ui_fill_round(bar_x, bar_y, bar_w, bar_h, 5, (SDL_Color){ 42, 48, 66, 220 });
    double frac = (sn->dur > 0.0) ? (disp_el / sn->dur) : 0.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    int fw = (int)(bar_w * frac);
    if (fw > 0) {
        if (fw < 10) fw = 10;
        ui_fill_round(bar_x, bar_y, fw, bar_h, 5, accent);
    }

    /* Scrubber thumb */
    int thumb_x = bar_x + fw;
    if (thumb_x < bar_x + 8) thumb_x = bar_x + 8;
    if (thumb_x > bar_x + bar_w - 8) thumb_x = bar_x + bar_w - 8;
    int tr = g_seek_pending ? 11 : 8;
    ui_fill_round(thumb_x - tr - 2, bar_y + bar_h / 2 - tr - 2, (tr + 2) * 2, (tr + 2) * 2, tr + 2,
                  (SDL_Color){ accent.r, accent.g, accent.b, 90 });
    ui_fill_round(thumb_x - tr, bar_y + bar_h / 2 - tr, tr * 2, tr * 2, tr, COL_WHITE);

    if (g_seek_pending) {
        char pbuf[48];
        int ds = (int)(g_seek_delta_acc + (g_seek_delta_acc >= 0 ? 0.5 : -0.5));
        snprintf(pbuf, sizeof(pbuf), "%s (%+ds)", t_cur, ds);
        int pw = ui_text_width(F_XS, pbuf) + 22;
        int px = thumb_x - pw / 2;
        if (px < 24) px = 24;
        if (px + pw > WIN_W - 24) px = WIN_W - 24 - pw;
        ui_fill_round(px, bar_y - 38, pw, 28, 8, (SDL_Color){ 20, 26, 40, 240 });
        ui_round_outline(px, bar_y - 38, pw, 28, 8, 1, accent);
        ui_draw_text(F_XS, pbuf, px + pw / 2, bar_y - 35, pw - 8, ALIGN_CENTER, COL_WHITE);
    }

    /* Resume confirmation prompt banner (press A within 8s to jump) */
    {
        Uint32 now_ms = SDL_GetTicks();
        if (g_resume_prompt_active && now_ms < g_resume_prompt_until) {
            int rem_s = (int)((g_resume_prompt_until - now_ms + 999u) / 1000u);
            char rtm[24], rmsg[96];
            fmt_time(g_resume_prompt_sec, rtm, sizeof(rtm));
            snprintf(rmsg, sizeof(rmsg), "上次听到 %s  ·  按 A 跳转续播 (%ds)", rtm, rem_s);
            int bw = ui_text_width(F_S, rmsg) + 48;
            if (bw > WIN_W - 96) bw = WIN_W - 96;
            int bx = (WIN_W - bw) / 2;
            int by = 548;
            ui_fill_round(bx, by, bw, 42, 12, (SDL_Color){ 24, 42, 68, 242 });
            ui_round_outline(bx, by, bw, 42, 12, 2, COL_BLUE);
            ui_draw_text(F_S, rmsg, WIN_W / 2, by + 7, bw - 20, ALIGN_CENTER, COL_WHITE);
        }
    }

    draw_footer("A 暂停  左右 ±10s  L1/R1 切轨  X 快捷控制  Start 暗屏  B 返回");
}

static void fmt_rate_khz(int rate, char *buf, size_t sz) {
    if (rate <= 0) {
        snprintf(buf, sz, "--");
    } else if ((rate % 1000) == 0) {
        snprintf(buf, sz, "%d kHz", rate / 1000);
    } else {
        snprintf(buf, sz, "%.1f kHz", (double)rate / 1000.0);
    }
}

static void draw_usb_audio(const PlatformStatus *st) {
    /* Top status bar (unified 64px height) */
    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    ui_draw_text(F_S, "USB 音频联动设置", 24, 32 - ui_font_height(F_S) / 2, 420, ALIGN_LEFT, COL_WHITE);
    draw_status_right(st, NULL);

    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    EngineAudioInfo ainfo;
    engine_get_audio_info(&ainfo);

    /* Top overview card (y = 74..192): playing file params at very top + link + daemon/DAC */
    ui_fill_round(28, 74, WIN_W - 56, 118, 14, COL_CARD);
    ui_round_outline(28, 74, WIN_W - 56, 118, 14, 1,
                     (ust.daemon_alive && ust.connected) ? COL_ACCENT : COL_DIM);

    char line1[200], line2[200], line3[200];
    if (ainfo.playing_valid) {
        char sr_s[24];
        fmt_rate_khz(ainfo.src_sample_rate, sr_s, sizeof(sr_s));
        char bits_s[24] = "";
        if (ainfo.src_bit_depth > 0) snprintf(bits_s, sizeof(bits_s), " · %d-bit", ainfo.src_bit_depth);
        char ch_s[16] = "";
        if (ainfo.src_channels > 0) snprintf(ch_s, sizeof(ch_s), " · %dch", ainfo.src_channels);
        char br_s[32] = "";
        if (ainfo.src_bitrate_kbps > 0) snprintf(br_s, sizeof(br_s), " · %d kbps", ainfo.src_bitrate_kbps);
        const char *codec = ainfo.src_codec[0] ? ainfo.src_codec : "AUDIO";
        if (ainfo.src_sample_rate > 0) {
            snprintf(line1, sizeof(line1), "当前播放文件: %s · %s%s%s%s", codec, sr_s, bits_s, ch_s, br_s);
        } else {
            char out_sr[24];
            fmt_rate_khz(ainfo.sample_rate, out_sr, sizeof(out_sr));
            snprintf(line1, sizeof(line1), "当前播放文件: %s (流式直连) · 输出 %s", codec, out_sr);
        }
    } else {
        snprintf(line1, sizeof(line1), "当前播放文件: 未在播放");
    }

    char fmt_s[40];
    if (ainfo.out_route != ENGINE_ROUTE_DMIX && ainfo.hw_bit_depth > 0) {
        snprintf(fmt_s, sizeof(fmt_s), "%d-bit PCM%s", ainfo.hw_bit_depth, ainfo.direct_hw ? " (hw)" : "");
    } else {
        snprintf(fmt_s, sizeof(fmt_s), "%s",
                 ainfo.is_float ? "32-bit Float" : (ainfo.bit_depth == 32 ? "32-bit PCM" : "16-bit PCM"));
    }
    int is_bi = !(g_usb_cfg.enabled && ust.connected);
    int eq_on_cur = is_bi ? (ust.daemon_alive && ust.builtin_eq_enabled) : (ust.daemon_alive && ust.eq_enabled);
    const char *eq_nm_cur = is_bi ? ust.builtin_active_preset_name : ust.active_preset_name;
    const char *eq_s = eq_on_cur ? (eq_nm_cur[0] ? eq_nm_cur : "已开启") : "已旁路";
    char out_sr_s[24];
    fmt_rate_khz(ainfo.sample_rate, out_sr_s, sizeof(out_sr_s));
    if (ainfo.out_route == ENGINE_ROUTE_USB) {
        if (ainfo.os_is_native_dsd) {
            char cb[48];
            os_combo_badge(ainfo.os_out_mode, ainfo.os_filter, cb, sizeof(cb));
            snprintf(line2, sizeof(line2), "输出链路: Native %s · %s (hw 直驱) · USB EQ: %s",
                     cb, out_sr_s, eq_s);
        } else if (ainfo.os_is_dop) {
            char cb[48];
            os_combo_badge(ainfo.os_out_mode, ainfo.os_filter, cb, sizeof(cb));
            snprintf(line2, sizeof(line2), "输出链路: %s · %s DoP %s · USB EQ: %s",
                     fmt_s, out_sr_s, cb, eq_s);
        } else if (ainfo.os_out_mode != OS_OUT_OFF && ainfo.os_factor > 1) {
            snprintf(line2, sizeof(line2), "输出链路: %s · %s (%dx %s) · USB EQ: %s",
                     fmt_s, out_sr_s, ainfo.os_factor, os_filter_meta(ainfo.os_filter)->short_badge, eq_s);
        } else {
            snprintf(line2, sizeof(line2), "输出链路: %s · %s %s · USB EQ: %s",
                     fmt_s, out_sr_s, g_usb_cfg.native_rate ? "原生直通" : "固定", eq_s);
        }
    } else if (ainfo.out_route == ENGINE_ROUTE_BUILTIN_DIRECT) {
        const char *bi_dev = ust.hp_plugged ? "内置 3.5mm" : "内置扬声器";
        if (ainfo.os_out_mode != OS_OUT_OFF && ainfo.os_factor > 1) {
            snprintf(line2, sizeof(line2), "输出链路: %s直通 · %s · %s (%dx %s) · 内置 EQ: %s",
                     bi_dev, fmt_s, out_sr_s, ainfo.os_factor, os_filter_meta(ainfo.os_filter)->short_badge, eq_s);
        } else {
            snprintf(line2, sizeof(line2), "输出链路: %s直通 · %s · %s · 内置 EQ: %s",
                     bi_dev, fmt_s, out_sr_s, eq_s);
        }
    } else {
        snprintf(line2, sizeof(line2), "输出链路: %s · %s · 系统混音 · 内置 EQ: %s", fmt_s, out_sr_s, eq_s);
    }

    if (ust.daemon_alive && ust.connected && ust.card_index >= 0) {
        if (ust.sw_vol_fallback) {
            snprintf(line3, sizeof(line3), "守护 PID %d · %s · card %d %.44s · 软件音量",
                     ust.daemon_pid,
                     (ust.eq_plugin_installed && ust.asound_hooked) ? "EQ已挂载" : "EQ未挂载",
                     ust.card_index, ust.card_name[0] ? ust.card_name : "USB Audio");
        } else {
            snprintf(line3, sizeof(line3), "守护 PID %d · %s · card %d %.44s · %.1f dB",
                     ust.daemon_pid,
                     (ust.eq_plugin_installed && ust.asound_hooked) ? "EQ已挂载" : "EQ未挂载",
                     ust.card_index, ust.card_name[0] ? ust.card_name : "USB Audio", ust.db_cur);
        }
    } else if (ust.daemon_alive) {
        snprintf(line3, sizeof(line3), "守护 PID %d · %s · 内置 card %d (%s) · USB/内置 EQ 独立保存",
                 ust.daemon_pid,
                 (ust.eq_plugin_installed && ust.asound_hooked) ? "EQ已挂载" : "EQ未挂载",
                 ust.builtin_card_index >= 0 ? ust.builtin_card_index : 0,
                 ust.hp_plugged ? "3.5mm 已插入" : "扬声器");
    } else {
        snprintf(line3, sizeof(line3), "守护进程未运行 (按 A 立即启动 UsbAudio 后台服务)");
    }

    ui_draw_text(F_S,  line1, 48, 82,  WIN_W - 96, ALIGN_LEFT, ainfo.playing_valid ? COL_ACCENT : COL_GRAY);
    ui_draw_text(F_XS, line2, 48, 120, WIN_W - 96, ALIGN_LEFT, ainfo.out_route != ENGINE_ROUTE_DMIX ? COL_BLUE : COL_WHITE);
    ui_draw_text(F_XS, line3, 48, 154, WIN_W - 96, ALIGN_LEFT, ust.daemon_alive ? COL_GRAY : COL_ERR);

    /* 8 configurable option rows (y = 204..684) */
    const char *names[USB_OPT_COUNT] = {
        is_bi ? "内置声卡硬件详情" : "USB DAC 硬件详情",
        "启用 USB 音频联动",
        "高位深音频管线",
        "采样率自适应策略",
        "热插拔自动响应 (USB/3.5mm)",
        is_bi ? "当前内置全局 EQ 开关" : "当前 USB EQ 开关",
        is_bi ? "当前内置 EQ 预设" : "当前 USB EQ 预设",
        "暗夜模式自动切 EQ"
    };
    char vals[USB_OPT_COUNT][96];
    if (ust.daemon_alive && ust.connected && ust.card_index >= 0) {
        snprintf(vals[0], sizeof(vals[0]), "%.28s · 查看全部位深与采样率 ›",
                 ust.card_name[0] ? ust.card_name : "USB DAC");
    } else {
        snprintf(vals[0], sizeof(vals[0]), "A133P audiocodec (%s) · 查看实时参数 ›",
                 ust.hp_plugged ? "3.5mm" : "扬声器");
    }
    snprintf(vals[1], sizeof(vals[1]), "%s", g_usb_cfg.enabled ? "开" : "关");
    snprintf(vals[2], sizeof(vals[2]), "%s", g_usb_cfg.hi_res_32bit ? "32/24-bit 整数无损直通" : "标准 16-bit");
    snprintf(vals[3], sizeof(vals[3]), "%s", g_usb_cfg.native_rate ? "原生自适应直通" : "固定 48 kHz");
    snprintf(vals[4], sizeof(vals[4]), "%s  ›", usbaudio_link_hotplug_mode_label(g_usb_cfg.hotplug_mode));
    snprintf(vals[5], sizeof(vals[5]), "%s", eq_on_cur ? "开启" : "直通关闭 (Bypass)");
    snprintf(vals[6], sizeof(vals[6]), "%s  ›", eq_nm_cur[0] ? eq_nm_cur : "平直原声 (Flat)");
    snprintf(vals[7], sizeof(vals[7]), "%s  ›", usbaudio_link_dim_eq_label(g_usb_cfg.dim_eq_preset));

    int accent_flags[USB_OPT_COUNT] = {
        1,
        g_usb_cfg.enabled,
        g_usb_cfg.hi_res_32bit,
        g_usb_cfg.native_rate,
        g_usb_cfg.hotplug_mode != USB_HOTPLUG_MODE_OFF,
        eq_on_cur,
        (is_bi ? ust.builtin_active_preset_idx : ust.active_preset_idx) > 0,
        g_usb_cfg.dim_eq_preset != USB_DIM_EQ_NONE
    };

    for (int i = 0; i < USB_OPT_COUNT; i++) {
        int ry = 204 + i * 60;
        int sel = (i == g_usb_sel);
        draw_card_frame(28, ry, WIN_W - 56, 52, 11, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);
        ui_draw_text(F_S, names[i], 52, ry + 12, 340, ALIGN_LEFT, sel ? COL_WHITE : COL_GRAY);
        SDL_Color vc = sel ? COL_WHITE : (accent_flags[i] ? COL_ACCENT : COL_DIM);
        ui_draw_text(F_S, vals[i], WIN_W - 52, ry + 12, 540, ALIGN_RIGHT, vc);
    }

    draw_footer("上下 选择   左右 / A 切换或查看详情   B 返回");
}

/* Match exact Native DSD multiples supported by a DSD altset (container bits * rate) */
static int altset_is_dsd(const UsbDacAltset *a, int *out_bpw) {
    if (!a) return 0;
    int is_dsd = (strstr(a->format, "DSD") != NULL || a->bit_depth == 1);
    if (!is_dsd) return 0;
    int bpw = 32;
    if (strstr(a->format, "16")) bpw = 16;
    else if (strstr(a->format, "U8")) bpw = 8;
    if (out_bpw) *out_bpw = bpw;
    return 1;
}

static int collect_altset_dsd_osrs(const UsbDacAltset *a, int *osrs, int max_n) {
    int bpw = 32;
    if (!altset_is_dsd(a, &bpw) || max_n <= 0) return 0;
    static const int std_osrs[] = { 64, 128, 256, 512, 1024 };
    int cnt = 0;
    for (size_t s = 0; s < sizeof(std_osrs) / sizeof(std_osrs[0]) && cnt < max_n; s++) {
        int need_rate = (44100 * std_osrs[s]) / bpw;
        int matched = 0;
        if (a->continuous && a->rate_min > 0 && a->rate_max > 0) {
            if (need_rate >= a->rate_min && need_rate <= a->rate_max) matched = 1;
        }
        for (int i = 0; i < a->num_rates && !matched; i++) {
            if (a->rates[i] == need_rate) matched = 1;
        }
        if (matched) osrs[cnt++] = std_osrs[s];
    }
    return cnt;
}

static void fmt_dac_dsd_summary(const UsbDacDetail *d, char *out, size_t n) {
    int nat_osrs[8];
    int nat_n = 0;
    int dop_max = 0;
    for (int i = 0; i < d->num_altsets; i++) {
        const UsbDacAltset *a = &d->altsets[i];
        int bpw = 0;
        if (altset_is_dsd(a, &bpw)) {
            int tmp[8];
            int tn = collect_altset_dsd_osrs(a, tmp, 8);
            for (int k = 0; k < tn; k++) {
                int dup = 0;
                for (int j = 0; j < nat_n; j++) if (nat_osrs[j] == tmp[k]) dup = 1;
                if (!dup && nat_n < 8) nat_osrs[nat_n++] = tmp[k];
            }
        } else if (a->bit_depth >= 24) {
            for (int r = 0; r < a->num_rates; r++) {
                if (a->rates[r] >= 705600 && dop_max < 256) dop_max = 256;
                else if (a->rates[r] >= 352800 && dop_max < 128) dop_max = 128;
                else if (a->rates[r] >= 176400 && dop_max < 64) dop_max = 64;
            }
        }
    }
    for (int i = 0; i < nat_n; i++) {
        for (int j = i + 1; j < nat_n; j++) {
            if (nat_osrs[j] < nat_osrs[i]) { int t = nat_osrs[i]; nat_osrs[i] = nat_osrs[j]; nat_osrs[j] = t; }
        }
    }
    if (nat_n > 0) {
        char nbuf[96] = "";
        for (int i = 0; i < nat_n; i++) {
            char tk[16];
            snprintf(tk, sizeof(tk), "%sDSD%d", i > 0 ? "/" : "", nat_osrs[i]);
            strncat(nbuf, tk, sizeof(nbuf) - strlen(nbuf) - 1);
        }
        if (dop_max >= 64) snprintf(out, n, "原生 %s · DoP 最高 DSD%d", nbuf, dop_max);
        else snprintf(out, n, "原生 %s", nbuf);
    } else if (dop_max >= 64) {
        snprintf(out, n, "DoP 最高 DSD%d (无原生 DSD Altset)", dop_max);
    } else {
        snprintf(out, n, "不支持 DSD");
    }
}

static void draw_usb_dac_detail(const PlatformStatus *st) {
    ui_fill(0, 0, WIN_W, 64, COL_BAR);
    ui_draw_text(F_S, "USB DAC 硬件详情", 24, 32 - ui_font_height(F_S) / 2, 420, ALIGN_LEFT, COL_WHITE);
    draw_status_right(st, NULL);

    if (!g_dac_detail.valid) {
        ui_fill_round(28, 120, WIN_W - 56, 120, 14, COL_CARD);
        ui_draw_text(F_M, "未检测到外部 USB DAC 设备", WIN_W / 2, 162, WIN_W - 96, ALIGN_CENTER, COL_GRAY);
        draw_footer("B 返回");
        return;
    }

    /* Hardware summary card (y = 72..240) */
    ui_fill_round(28, 72, WIN_W - 56, 168, 14, COL_CARD);
    ui_round_outline(28, 72, WIN_W - 56, 168, 14, 1, COL_ACCENT);

    char h1[160], h1r[64], h2[180], h3[180];
    snprintf(h1, sizeof(h1), "设备: %s", g_dac_detail.card_name[0] ? g_dac_detail.card_name : "USB Audio DAC");
    if (g_dac_detail.usbid[0]) {
        snprintf(h1r, sizeof(h1r), "card %d · USB %s", g_dac_detail.card_index, g_dac_detail.usbid);
    } else {
        snprintf(h1r, sizeof(h1r), "card %d", g_dac_detail.card_index);
    }
    if (g_dac_detail.sw_vol_fallback) {
        snprintf(h2, sizeof(h2), "音量控制: 软件音量降级 (无硬件混音器) · 当前 %.1f dB", g_dac_detail.db_cur);
    } else {
        snprintf(h2, sizeof(h2), "硬件混音器: %s · 当前 %.1f dB (量程 %.1f ~ %.1f dB)",
                 g_dac_detail.mixer_name[0] ? g_dac_detail.mixer_name : "PCM",
                 g_dac_detail.db_cur, g_dac_detail.db_min, g_dac_detail.db_max);
    }
    EngineAudioInfo ainfo;
    engine_get_audio_info(&ainfo);
    if (g_dac_detail.hw_active) {
        char hw_sr[24];
        fmt_rate_khz(g_dac_detail.hw_rate, hw_sr, sizeof(hw_sr));
        snprintf(h3, sizeof(h3), "当前实时硬件链路 (hw_params): %s · %s · %d 声道",
                 g_dac_detail.hw_format[0] ? g_dac_detail.hw_format : "--",
                 hw_sr, g_dac_detail.hw_channels);
    } else if (ainfo.using_usb && ainfo.os_is_native_dsd && ainfo.os_factor >= 64) {
        double mhz = (44.1 * (double)ainfo.os_factor) / 1000.0;
        snprintf(h3, sizeof(h3), "当前实时硬件链路 (USB 直通): Native DSD%d (1-bit · %.2f MHz) · 2 声道",
                 ainfo.os_factor, mhz);
    } else {
        snprintf(h3, sizeof(h3), "当前实时硬件链路 (hw_params): 空闲 (未在播放)");
    }

    ui_draw_text(F_S,  h1,  48, 84,  660, ALIGN_LEFT, COL_WHITE);
    ui_draw_text(F_XS, h1r, WIN_W - 48, 88, 240, ALIGN_RIGHT, COL_ACCENT);
    ui_draw_text(F_XS, h2,  48, 122, WIN_W - 96, ALIGN_LEFT, COL_GRAY);
    ui_draw_text(F_XS, h3,  48, 152, WIN_W - 96, ALIGN_LEFT, (g_dac_detail.hw_active || ainfo.os_is_native_dsd) ? COL_BLUE : COL_DIM);

    /* Aggregated supported rates + DSD capabilities line */
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    char all_sr[280], dsd_sum[96];
    fmt_dac_dsd_summary(&g_dac_detail, dsd_sum, sizeof(dsd_sum));
    const int *rate_list = (ust.connected && ust.num_supported_rates > 0) ? ust.supported_rates : ust.builtin_rates;
    int rate_cnt = (ust.connected && ust.num_supported_rates > 0) ? ust.num_supported_rates : ust.num_builtin_rates;
    if (rate_cnt > 0) {
        char rlo[24], rhi[24];
        fmt_rate_khz(rate_list[0], rlo, sizeof(rlo));
        fmt_rate_khz(rate_list[rate_cnt - 1], rhi, sizeof(rhi));
        snprintf(all_sr, sizeof(all_sr), "PCM: %s ~ %s (%d档)  ·  DSD: %s",
                 rlo, rhi, rate_cnt, dsd_sum);
    } else {
        snprintf(all_sr, sizeof(all_sr), "DSD: %s", dsd_sum);
    }
    ui_draw_text(F_XS, all_sr, 48, 180, WIN_W - 96, ALIGN_LEFT, COL_ACCENT);

    char hid_line[320];
    if (ust.hid_connected) {
        if (ust.hid_last_key[0]) {
            snprintf(hid_line, sizeof(hid_line), "HID 实体按键: 已连接 (%s · %s) · 最近: %s",
                     ust.hid_name[0] ? ust.hid_name : "USB HID",
                     ust.hid_dev[0] ? ust.hid_dev : "event",
                     ust.hid_last_key);
        } else {
            snprintf(hid_line, sizeof(hid_line), "HID 实体按键: 已连接 (%s · %s) · 音量 / 1x暂停 2x下一曲 3x上一曲",
                     ust.hid_name[0] ? ust.hid_name : "USB HID",
                     ust.hid_dev[0] ? ust.hid_dev : "event");
        }
    } else {
        snprintf(hid_line, sizeof(hid_line), "HID 实体按键: 未检测到 USB HID 按键接口");
    }
    ui_draw_text(F_XS, hid_line, 48, 208, WIN_W - 96, ALIGN_LEFT, ust.hid_connected ? COL_BLUE : COL_DIM);

    /* Playback Altsets section */
    char sec[96];
    snprintf(sec, sizeof(sec), "支持的全部播放格式、采样率与 PCM 比特率 (共 %d 组 Altset)", g_dac_detail.num_altsets);
    ui_draw_text(F_XS, sec, 32, 248, WIN_W - 64, ALIGN_LEFT, COL_GRAY);

    const int vis = 4;
    if (g_dac_detail.num_altsets == 0) {
        ui_fill_round(28, 278, WIN_W - 56, 80, 12, COL_CARD);
        ui_draw_text(F_S, "未能从 /proc/asound/cardN/stream0 解析到 Altset 信息",
                     WIN_W / 2, 304, WIN_W - 96, ALIGN_CENTER, COL_DIM);
    } else {
        for (int r = 0; r < vis; r++) {
            int idx = g_dac_detail_scroll + r;
            if (idx >= g_dac_detail.num_altsets) break;
            const UsbDacAltset *a = &g_dac_detail.altsets[idx];
            int cy = 278 + r * 106;
            ui_fill_round(28, cy, WIN_W - 68, 98, 12, COL_CARD);
            ui_round_outline(28, cy, WIN_W - 68, 98, 12, 1, (SDL_Color){ 48, 58, 82, 255 });

            char title[160], br_range[96] = "", rates_line[256], br_detail[256];
            int ch = (a->channels > 0) ? a->channels : 2;
            int dsd_bpw = 0;
            if (altset_is_dsd(a, &dsd_bpw)) {
                int osrs[8];
                int nosr = collect_altset_dsd_osrs(a, osrs, 8);
                if (nosr > 0) {
                    int lo_osr = osrs[0], hi_osr = osrs[nosr - 1];
                    double hi_mhz = (44.1 * (double)hi_osr) / 1000.0;
                    if (lo_osr == hi_osr) {
                        snprintf(title, sizeof(title), "Altset #%d  ·  Native DSD%d · %s",
                                 a->altset_id, hi_osr, a->format);
                    } else {
                        snprintf(title, sizeof(title), "Altset #%d  ·  Native DSD%d~%d · %s",
                                 a->altset_id, lo_osr, hi_osr, a->format);
                    }
                    snprintf(br_range, sizeof(br_range), "1-bit · 最高 DSD%d (%.2f MHz)", hi_osr, hi_mhz);
                    snprintf(rates_line, sizeof(rates_line), "精准匹配 DSD: ");
                    snprintf(br_detail, sizeof(br_detail), "立体声码率: ");
                    for (int k = 0; k < nosr; k++) {
                        double mhz = (44.1 * (double)osrs[k]) / 1000.0;
                        double mbps = mhz * (double)ch;
                        char tk[36], bk[40];
                        snprintf(tk, sizeof(tk), "%sDSD%d (%.2fM)", k > 0 ? " / " : "", osrs[k], mhz);
                        snprintf(bk, sizeof(bk), "%sDSD%d=%.1fMbps", k > 0 ? " · " : "", osrs[k], mbps);
                        strncat(rates_line, tk, sizeof(rates_line) - strlen(rates_line) - 1);
                        strncat(br_detail, bk, sizeof(br_detail) - strlen(br_detail) - 1);
                    }
                    char tail[32];
                    snprintf(tail, sizeof(tail), " (%d-bit 容器)", dsd_bpw);
                    strncat(br_detail, tail, sizeof(br_detail) - strlen(br_detail) - 1);
                } else {
                    snprintf(title, sizeof(title), "Altset #%d  ·  %s (1-bit DSD)  ·  %d 声道",
                             a->altset_id, a->format, ch);
                    snprintf(br_range, sizeof(br_range), "1-bit DSD (%d-bit 容器)", dsd_bpw);
                    snprintf(rates_line, sizeof(rates_line), "容器时钟: ");
                    for (int i = 0; i < a->num_rates; i++) {
                        char tk[24];
                        fmt_rate_khz(a->rates[i], tk, sizeof(tk));
                        if (i > 0) strncat(rates_line, ", ", sizeof(rates_line) - strlen(rates_line) - 1);
                        strncat(rates_line, tk, sizeof(rates_line) - strlen(rates_line) - 1);
                    }
                    snprintf(br_detail, sizeof(br_detail), "各档比特率: 原生 1-bit DSD 封装格式");
                }
            } else {
                if (a->bit_depth > 0) {
                    snprintf(title, sizeof(title), "Altset #%d  ·  %s (%d-bit)  ·  %d 声道",
                             a->altset_id, a->format[0] ? a->format : "PCM", a->bit_depth, ch);
                } else {
                    snprintf(title, sizeof(title), "Altset #%d  ·  %s  ·  %d 声道",
                             a->altset_id, a->format[0] ? a->format : "PCM", ch);
                }
                if (a->bit_depth > 0 && a->num_rates > 0) {
                    long lo_kbps = (long)a->rates[0] * a->bit_depth * ch / 1000;
                    long hi_kbps = (long)a->rates[a->num_rates - 1] * a->bit_depth * ch / 1000;
                    if (lo_kbps == hi_kbps) {
                        snprintf(br_range, sizeof(br_range), "PCM 比特率: %ld kbps", hi_kbps);
                    } else {
                        snprintf(br_range, sizeof(br_range), "PCM 比特率: %ld ~ %ld kbps", lo_kbps, hi_kbps);
                    }
                }
                snprintf(rates_line, sizeof(rates_line), "采样率: ");
                if (a->continuous && a->rate_min > 0 && a->rate_max > 0) {
                    char rlo[24], rhi[24], rng[64];
                    fmt_rate_khz(a->rate_min, rlo, sizeof(rlo));
                    fmt_rate_khz(a->rate_max, rhi, sizeof(rhi));
                    snprintf(rng, sizeof(rng), "%s - %s (连续) · ", rlo, rhi);
                    strncat(rates_line, rng, sizeof(rates_line) - strlen(rates_line) - 1);
                }
                for (int i = 0; i < a->num_rates; i++) {
                    char tk[24];
                    fmt_rate_khz(a->rates[i], tk, sizeof(tk));
                    if (i > 0) strncat(rates_line, ", ", sizeof(rates_line) - strlen(rates_line) - 1);
                    strncat(rates_line, tk, sizeof(rates_line) - strlen(rates_line) - 1);
                }
                snprintf(br_detail, sizeof(br_detail), "各档比特率: ");
                if (a->bit_depth > 0 && a->num_rates > 0) {
                    for (int i = 0; i < a->num_rates; i++) {
                        long kbps = (long)a->rates[i] * a->bit_depth * ch / 1000;
                        char tk[36];
                        if ((a->rates[i] % 1000) == 0) snprintf(tk, sizeof(tk), "%dk=%ldk", a->rates[i] / 1000, kbps);
                        else snprintf(tk, sizeof(tk), "%.1fk=%ldk", (double)a->rates[i] / 1000.0, kbps);
                        if (i > 0) strncat(br_detail, " · ", sizeof(br_detail) - strlen(br_detail) - 1);
                        strncat(br_detail, tk, sizeof(br_detail) - strlen(br_detail) - 1);
                    }
                    strncat(br_detail, " bps", sizeof(br_detail) - strlen(br_detail) - 1);
                } else {
                    snprintf(br_detail, sizeof(br_detail), "各档比特率: 非标准线性 PCM 格式");
                }
            }

            ui_draw_text(F_S,  title,      46, cy + 10, 600, ALIGN_LEFT, COL_WHITE);
            ui_draw_text(F_XS, br_range,   WIN_W - 52, cy + 14, 340, ALIGN_RIGHT, COL_ACCENT);
            ui_draw_text(F_XS, rates_line, 46, cy + 44, WIN_W - 104, ALIGN_LEFT, COL_BLUE);
            ui_draw_text(F_XS, br_detail,  46, cy + 70, WIN_W - 104, ALIGN_LEFT, COL_GRAY);
        }
        if (g_dac_detail.num_altsets > vis) {
            draw_scrollbar(WIN_W - 28, 278, 8, vis * 106 - 8,
                           g_dac_detail_scroll, vis, g_dac_detail.num_altsets, COL_ACCENT);
        }
    }

    draw_footer("上下 滚动   A 刷新硬件状态   B 返回");
}

static void draw_menu_overlay(void) {
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 160 });
    int show_usb = usbaudio_link_app_installed();
    int rcnt = menu_right_count();
    int max_rows = (MENU_LEFT_ITEMS > rcnt) ? MENU_LEFT_ITEMS : rcnt;

    int mw = 900;
    int mh = 148 + max_rows * 54;
    int mx = (WIN_W - mw) / 2;
    int my = (WIN_H - mh) / 2;
    ui_fill_round(mx, my, mw, mh, 16, COL_BAR);
    ui_round_outline(mx, my, mw, mh, 16, 2, COL_ACCENT);
    ui_draw_text(F_M, "功能菜单", WIN_W / 2, my + 16, 300, ALIGN_CENTER, COL_WHITE);

    /* Column headers & center divider */
    int col_w = 408;
    int lx = mx + 28;
    int rx = mx + mw - 28 - col_w;
    int hdr_y = my + 60;
    int list_y = my + 96;

    ui_draw_text(F_XS, "音声与播放", lx + col_w / 2, hdr_y, col_w, ALIGN_CENTER,
                 g_menu_col == 0 ? COL_ACCENT : COL_DIM);
    ui_draw_text(F_XS, "系统与硬件", rx + col_w / 2, hdr_y, col_w, ALIGN_CENTER,
                 g_menu_col == 1 ? COL_BLUE : COL_DIM);
    ui_fill(mx + mw / 2, hdr_y + 2, 1, max_rows * 54 + 26, (SDL_Color){ 44, 52, 72, 255 });

    /* Left column items (Audio & Content) */
    char sleep_s[32], sleep_item[64], sleep_act_item[64], dl_item[64];
    format_sleep_status(sleep_s, sizeof(sleep_s), SDL_GetTicks());
    snprintf(sleep_item, sizeof(sleep_item), "睡眠定时: %s  ›", sleep_s);
    snprintf(sleep_act_item, sizeof(sleep_act_item), "到时操作: %s  ›", sleep_action_label(g_sleep_action));
    if (g_dl_stats.has_active || g_dl_stats.queued_jobs > 0) {
        snprintf(dl_item, sizeof(dl_item), "下载管理 (进行中 %d)",
                 g_dl_stats.active_jobs + g_dl_stats.queued_jobs);
    } else if (g_local_count > 0) {
        snprintf(dl_item, sizeof(dl_item), "下载管理 (本地 %d 部)", g_local_count);
    } else {
        snprintf(dl_item, sizeof(dl_item), "下载管理");
    }

    const char *l_items[MENU_LEFT_ITEMS] = {
        sleep_item,
        sleep_act_item,
        dl_item,
        "刷新当前页面",
        g_offline_mode ? "离线模式: 开 (仅本地)" : "离线模式: 关",
        g_scr == SCR_NOW ? "返回作品列表" : "重新登录服务器"
    };
    int l_accent[MENU_LEFT_ITEMS] = {
        g_sleep_mode != SLEEP_OFF,
        g_sleep_action == SLEEP_ACT_POWEROFF,
        (g_dl_stats.has_active || g_dl_stats.queued_jobs > 0),
        0,
        g_offline_mode,
        0
    };

    int fh_s = ui_font_height(F_S);
    for (int i = 0; i < MENU_LEFT_ITEMS; i++) {
        int iy = list_y + i * 54;
        int sel = (g_menu_col == 0 && i == g_menu_sel);
        draw_card_frame(lx, iy, col_w, 46, 10, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);
        SDL_Color tc = sel ? COL_WHITE : (l_accent[i] ? COL_ACCENT : COL_GRAY);
        ui_draw_text(F_S, l_items[i], lx + col_w / 2, iy + (46 - fh_s) / 2, col_w - 28, ALIGN_CENTER, tc);
    }

    /* Right column items (System & Hardware — unified HW/Oversampling + USB quick entry) */
    char hw_item[96], usb_item[96] = "";
    if (g_os_out_mode != OS_OUT_OFF) {
        char cb[48];
        os_combo_badge(g_os_out_mode, g_os_filter, cb, sizeof(cb));
        snprintf(hw_item, sizeof(hw_item), "硬件与超采样: %s  ›", cb);
    } else {
        snprintf(hw_item, sizeof(hw_item), "硬件与超采样  ›");
    }
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    if (show_usb) {
        if (ust.daemon_alive) {
            if (ust.connected && ust.card_name[0]) {
                snprintf(usb_item, sizeof(usb_item), "USB 音频: %.18s  ›", ust.card_name);
            } else {
                snprintf(usb_item, sizeof(usb_item), "USB 音频联动: 待接入  ›");
            }
        } else {
            snprintf(usb_item, sizeof(usb_item), "USB 音频: 未启动 (A启动)");
        }
    }

    const char *r_items[4];
    int r_accent[4] = { 0 };
    int r_danger[4] = { 0 };
    int ri = 0;
    r_items[ri] = hw_item;
    r_accent[ri++] = (g_os_out_mode != OS_OUT_OFF);
    if (show_usb) {
        r_items[ri] = usb_item;
        r_accent[ri++] = (ust.daemon_alive && ust.connected && g_usb_cfg.enabled);
    }
    r_items[ri] = "退出 Kikoeru";
    r_danger[ri++] = 1;

    for (int i = 0; i < ri; i++) {
        int iy = list_y + i * 54;
        int sel = (g_menu_col == 1 && i == g_menu_sel);
        SDL_Color bg = sel ? (r_danger[i] ? COL_ERR_BG : COL_CARD_SEL) : COL_CARD;
        SDL_Color bd = r_danger[i] ? COL_ERR : COL_BLUE;
        SDL_Color tc = r_danger[i] ? (sel ? COL_WHITE : COL_ERR) : (sel ? COL_WHITE : (r_accent[i] ? COL_ACCENT : COL_GRAY));
        draw_card_frame(rx, iy, col_w, 46, 10, sel, bg, bd);
        ui_draw_text(F_S, r_items[i], rx + col_w / 2, iy + (46 - fh_s) / 2, col_w - 28, ALIGN_CENTER, tc);
    }

    ui_draw_text(F_XS, "方向键 导航   A 弹窗/执行   L1/R1 快切选项   B 关闭",
                 WIN_W / 2, my + mh - 36, mw - 48, ALIGN_CENTER, COL_DIM);
}

static void draw_qpick_overlay(const EngineSnap *sn) {
    if (!g_queue || g_queue_n <= 0) return;
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 170 });
    int mw = 740, mh = 524;
    int mx = (WIN_W - mw) / 2, my = (WIN_H - mh) / 2;
    ui_fill_round(mx, my, mw, mh, 16, COL_BAR);
    ui_round_outline(mx, my, mw, mh, 16, 2, COL_ACCENT);

    char hdr[64];
    snprintf(hdr, sizeof(hdr), "当前播放队列  (%d / %d)", g_qpick_sel + 1, g_queue_n);
    ui_draw_text(F_M, hdr, WIN_W / 2, my + 20, mw - 48, ALIGN_CENTER, COL_WHITE);

    const int vis = 7;
    for (int r = 0; r < vis; r++) {
        int i = g_qpick_scroll + r;
        if (i >= g_queue_n) break;
        int iy = my + 78 + r * 58;
        int sel = (i == g_qpick_sel);
        int playing = (sn && sn->valid && sn->track_idx == i);
        draw_card_frame(mx + 24, iy, mw - 58, 48, 10, sel, sel ? COL_CARD_SEL : COL_CARD, COL_ACCENT);

        char dur[24];
        fmt_time(g_queue[i].duration, dur, sizeof(dur));
        ui_draw_text(F_XS, playing ? "♪" : "•", mx + 38, iy + 12, 24, ALIGN_LEFT, playing ? COL_ACCENT : COL_DIM);
        ui_draw_text(F_S, g_queue[i].title, mx + 64, iy + 10, mw - 210, ALIGN_LEFT,
                     playing ? COL_ACCENT : (sel ? COL_WHITE : COL_GRAY));
        ui_draw_text(F_XS, dur, mx + mw - 46, iy + 13, 96, ALIGN_RIGHT, COL_DIM);
    }
    draw_scrollbar(mx + mw - 22, my + 78, 8, vis * 58 - 10, g_qpick_scroll, vis, g_queue_n, COL_ACCENT);
    ui_draw_text(F_XS, "A 立即播放   B 返回", WIN_W / 2, my + mh - 34, mw - 48, ALIGN_CENTER, COL_DIM);
}

static void draw_modal_overlay(void) {
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 165 });
    int mw = 640;
    int step = (g_modal_count >= 9) ? 50 : 56;
    int btn_h = (g_modal_count >= 9) ? 42 : 46;
    int mh = 148 + g_modal_count * step;
    if (mh > WIN_H - 44) mh = WIN_H - 44;
    int mx = (WIN_W - mw) / 2;
    int my = (WIN_H - mh) / 2;

    ui_fill_round(mx, my, mw, mh, 16, COL_BAR);
    ui_round_outline(mx, my, mw, mh, 16, 2, COL_ACCENT);
    ui_draw_text(F_M, g_modal_title, WIN_W / 2, my + 18, mw - 48, ALIGN_CENTER, COL_WHITE);
    ui_draw_text_wrap_align(F_XS, g_modal_sub, mx + 28, my + 60, mw - 56, 52, ALIGN_CENTER, COL_GRAY);

    int list_y = my + 120;
    int fh_s = ui_font_height(F_S);
    for (int i = 0; i < g_modal_count; i++) {
        int iy = list_y + i * step;
        int sel = (i == g_modal_sel);
        SDL_Color bg = sel ? (g_modal_danger[i] ? COL_ERR_BG : COL_CARD_SEL) : COL_CARD;
        SDL_Color bd = g_modal_danger[i] ? COL_ERR : COL_ACCENT;
        SDL_Color fg = g_modal_danger[i] ? (sel ? COL_WHITE : COL_ERR) : (sel ? COL_WHITE : COL_GRAY);
        draw_card_frame(mx + 28, iy, mw - 56, btn_h, 10, sel, bg, bd);
        ui_draw_text(F_S, g_modal_labels[i], WIN_W / 2, iy + (btn_h - fh_s) / 2, mw - 80, ALIGN_CENTER, fg);
    }
}

static void draw_toast_overlay(void) {
    if (!g_toast[0] || SDL_GetTicks() >= g_toast_until) return;
    int tw = ui_text_width(F_S, g_toast) + 56;
    if (tw < 240) tw = 240;
    if (tw > WIN_W - 80) tw = WIN_W - 80;
    int tx = (WIN_W - tw) / 2;
    ui_fill_round(tx, WIN_H - 110, tw, 46, 12, (SDL_Color){ 20, 24, 34, 235 });
    ui_round_outline(tx, WIN_H - 110, tw, 46, 12, 1, COL_ACCENT);
    ui_draw_text(F_S, g_toast, WIN_W / 2, WIN_H - 99, tw - 24, ALIGN_CENTER, COL_WHITE);
}

/* ============================ External control FIFO (UsbAudioBrick DAC HID) ============================ */
#define KIKOERU_PID_PATH "/tmp/kikoeru.pid"
#define KIKOERU_CTL_PATH "/tmp/kikoeru.ctl"

static Uint32       g_ctl_ev_type = 0;
static volatile int g_ctl_quit = 0;
static pthread_t    g_ctl_thr;
static int          g_ctl_thr_ok = 0;

static void *ctl_thread_fn(void *arg) {
    (void)arg;
    int fd = open(KIKOERU_CTL_PATH, O_RDWR | O_CLOEXEC);
    if (fd < 0) return NULL;
    char buf[256];
    while (!g_ctl_quit) {
        struct pollfd p = { fd, POLLIN, 0 };
        int pr = poll(&p, 1, 200);
        if (pr <= 0) continue;
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        buf[n] = '\0';
        char *saveptr = NULL;
        for (char *l = strtok_r(buf, "\r\n", &saveptr); l; l = strtok_r(NULL, "\r\n", &saveptr)) {
            int code = (strcmp(l, "toggle") == 0) ? 1 :
                       (strcmp(l, "play") == 0)   ? 2 :
                       (strcmp(l, "pause") == 0)  ? 3 :
                       (strcmp(l, "next") == 0)   ? 4 :
                       (strcmp(l, "prev") == 0)   ? 5 : 0;
            if (code && !g_ctl_quit && g_ctl_ev_type != 0 && g_ctl_ev_type != (Uint32)-1) {
                SDL_Event ev;
                SDL_zero(ev);
                ev.type = g_ctl_ev_type;
                ev.user.code = code;
                SDL_PushEvent(&ev);
            }
        }
    }
    close(fd);
    return NULL;
}

static void ctl_fifo_start(void) {
    FILE *pf = fopen(KIKOERU_PID_PATH, "w");
    if (pf) {
        fprintf(pf, "%d\n", (int)getpid());
        fclose(pf);
    }
    unlink(KIKOERU_CTL_PATH);
    mkfifo(KIKOERU_CTL_PATH, 0666);
    g_ctl_ev_type = SDL_RegisterEvents(1);
    g_ctl_quit = 0;
    if (pthread_create(&g_ctl_thr, NULL, ctl_thread_fn, NULL) == 0) {
        g_ctl_thr_ok = 1;
    }
}

static void ctl_fifo_stop(void) {
    g_ctl_quit = 1;
    if (g_ctl_thr_ok) {
        pthread_join(g_ctl_thr, NULL);
        g_ctl_thr_ok = 0;
    }
    unlink(KIKOERU_CTL_PATH);
    unlink(KIKOERU_PID_PATH);
}

static void handle_ctl_cmd(int code) {
    if (code == 1) {
        engine_toggle_pause();
    } else if (code == 2) {
        engine_set_pause(0);
    } else if (code == 3) {
        engine_set_pause(1);
    } else if (code == 4) {
        engine_next();
    } else if (code == 5) {
        engine_prev();
    }
    g_ui_dirty = 1;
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

/* ---------------- SCR_HW Host Glue ---------------- */
static void hw_cb_open_usb_audio(void) {
    if (!usbaudio_link_app_installed()) {
        show_toast("未检测到 UsbAudio 应用");
        return;
    }
    if (!usbaudio_link_daemon_alive()) {
        show_toast("正在启动 UsbAudio 后台服务...");
        if (usbaudio_link_launch_daemon() != 0) {
            show_toast("启动 UsbAudio 服务失败");
            return;
        }
        UsbLinkState ust;
        usbaudio_link_get_state(&ust);
        if (g_usb_cfg.enabled && ust.connected && ust.card_index >= 0) {
            apply_usb_audio_route(0);
        }
    }
    g_usb_prev_scr = SCR_HW;
    g_scr = SCR_USB_AUDIO;
    g_usb_sel = 0;
    usbaudio_link_poll(SDL_GetTicks(), 0, 1, NULL);
    g_ui_dirty = 1;
}

static void hw_cb_exit_hw(void) {
    g_scr = (g_hw_prev_scr == SCR_HW || g_hw_prev_scr == SCR_USB_AUDIO || g_hw_prev_scr == SCR_USB_DAC_DETAIL)
            ? SCR_WORKS : g_hw_prev_scr;
    g_ui_dirty = 1;
}

static int hw_cb_get_keep_awake(void) { return g_keep_awake_cfg; }
static void hw_cb_get_usb_cfg(UsbLinkConfig *out) { if (out) *out = g_usb_cfg; }
static void hw_cb_get_os_cfg(OsOutMode *om, OsFilter *fl, OsMult *m, int *hr) {
    if (om) *om = g_os_out_mode;
    if (fl) *fl = g_os_filter;
    if (m)  *m  = g_os_mult;
    if (hr) *hr = g_os_headroom;
}
static void hw_cb_set_os_cfg(OsOutMode om, OsFilter fl, OsMult m, int hr) {
    g_os_out_mode = om;
    g_os_filter = os_normalize_filter_for_out(fl, om);
    g_os_mult = m;
    g_os_headroom = (hr >= 0 && hr < OS_HR_COUNT) ? hr : OS_HR_TRUE_PEAK;
}
static OsDsdMode hw_cb_get_os_dsd_mode(void) { return g_os_dsd_mode; }
static void hw_cb_set_os_dsd_mode(OsDsdMode mode) {
    g_os_dsd_mode = (mode >= 0 && mode < OS_DSD_MODE_COUNT) ? mode : OS_DSD_MODE_NATIVE;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    signal(SIGPIPE, SIG_IGN);
    signal(SIGSEGV, crash_handler);
    signal(SIGABRT, crash_handler);
    signal(SIGBUS, crash_handler);
    signal(SIGFPE, crash_handler);
    srand((unsigned int)(time(NULL) ^ ((unsigned int)getpid() << 8)));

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
    platform_keep_awake_set(g_keep_awake_cfg);
    resume_load();

    if (engine_init() != 0) {
        fprintf(stderr, "engine_init failed\n");
        platform_cpu_shutdown();
        platform_led_shutdown();
        dl_shutdown();
        ui_shutdown();
        return 1;
    }

    usbaudio_link_init();
    {
        HwHostCallbacks hw_cb = {
            .settings_save        = settings_save,
            .apply_usb_audio_route = apply_usb_audio_route,
            .show_toast           = show_toast,
            .open_usb_audio       = hw_cb_open_usb_audio,
            .open_usb_dac_detail  = open_usb_dac_detail,
            .exit_hw_screen       = hw_cb_exit_hw,
            .toggle_keep_awake    = toggle_keep_awake_opt,
            .get_keep_awake       = hw_cb_get_keep_awake,
            .set_dim_mode         = set_dim_mode_with_eq,
            .get_usb_cfg          = hw_cb_get_usb_cfg,
            .get_os_cfg           = hw_cb_get_os_cfg,
            .set_os_cfg           = hw_cb_set_os_cfg,
            .get_os_dsd_mode      = hw_cb_get_os_dsd_mode,
            .set_os_dsd_mode      = hw_cb_set_os_dsd_mode,
            .draw_status_right    = draw_status_right,
            .draw_footer          = draw_footer
        };
        scr_hw_init(&hw_cb);
    }
    /* Activate best exclusive direct route on startup (USB DAC > Built-in audiocodec 24-bit) */
    apply_usb_audio_route(0);

    for (int i = 0; i < COVER_WORKERS; i++) {
        pthread_create(&g_cover_thr[i], NULL, cover_thread_fn, NULL);
    }
    pthread_create(&g_api_thr, NULL, api_thread_fn, NULL);
    ctl_fifo_start();

    if (!platform_wifi_is_connected()) {
        g_startup_first_fetch = 0;
        set_offline_mode(1, "未检测到 WiFi，已自动进入离线模式");
    } else {
        api_post_login_works(TAB_LATEST, g_page);
    }

    PlatformStatus pst = {0};
    PlatformStatus prev_pst = { -99, -1, -1, -1, "" };
    int held_dir = -1;
    Uint32 next_repeat = 0;
    Uint32 next_dl_poll = 0;
    uint32_t last_cover_gen = 0;
    int prev_screen_off = 0;
    int prev_toast_vis = 0;
    int prev_snap_sec = -1;
    int prev_lrc_idx = -2;
    int prev_snap_state = -1;
    int prev_snap_tidx = -1;
    int prev_snap_wid = -1;
    int prev_snap_err = 0;

    while (!g_want_quit) {
        Uint32 frame_start = SDL_GetTicks();
        cover_drain_dead_textures();

        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (g_ctl_ev_type != 0 && ev.type == g_ctl_ev_type) {
                handle_ctl_cmd(ev.user.code);
                continue;
            }
            InputEvent ie;
            platform_translate_event(&ev, &ie);
            if (ie.kind == INPUT_QUIT) {
                g_want_quit = 1;
            } else if (ie.kind == INPUT_PRESS) {
                handle_press(ie.btn);
                g_ui_dirty = 1;
            } else if (ie.kind == INPUT_DIR_PRESS) {
                handle_dir(ie.btn);
                held_dir = ie.btn;
                next_repeat = SDL_GetTicks() + 340;
                g_ui_dirty = 1;
            } else if (ie.kind == INPUT_DIR_RELEASE) {
                if (held_dir == ie.btn) held_dir = -1;
            }
        }

        Uint32 now = SDL_GetTicks();

        /* Handle exclusively-grabbed hardware Power button (short press = screen off/wake, long press = confirm poweroff) */
        PowerKeyEvent pkev = platform_powerkey_poll(now);
        if (pkev == PWRKEY_SHORT_PRESS) {
            if (platform_is_screen_off()) {
                platform_screen_wake();
                g_ui_dirty = 1;
            } else {
                platform_screen_off(ui_renderer());
            }
        } else if (pkev == PWRKEY_LONG_PRESS) {
            if (platform_is_screen_off()) platform_screen_wake();
            if (platform_is_dim_mode()) set_dim_mode_with_eq(0);
            g_menu_open = 0;
            g_qpick_open = 0;
            opt_popup_close();
            open_confirm_modal("确认关机",
                               "长按电源键触发关机。确认后将保存当前续播进度并安全关闭设备。",
                               NULL, -1, 0, "保存进度并关机", ACT_CONFIRM_POWEROFF);
            g_ui_dirty = 1;
        }
        if (held_dir >= 0 && !platform_is_screen_off() && !platform_is_dim_mode() && now >= next_repeat) {
            handle_dir(held_dir);
            next_repeat = now + 90;
            g_ui_dirty = 1;
        }

        /* P6: Commit debounced seek once 300ms after last seek input */
        if (g_seek_pending && now >= g_seek_commit_ms) {
            double tgt = g_seek_target;
            g_seek_pending = 0;
            g_seek_delta_acc = 0.0;
            engine_seek_to(tgt);
            g_ui_dirty = 1;
        }

        /* Poll async API results */
        pthread_mutex_lock(&g_amu);
        if (g_works_ready) {
            g_works_ready = 0;
            g_ui_dirty = 1;
            kikoeru_work_page_free(&g_works);
            g_works = g_res_works;
            memset(&g_res_works, 0, sizeof(g_res_works));
            if (g_works_nav_tail && g_works.count > 0) {
                g_works_sel = g_works.count - 1;
                g_works_scroll = g_works.count > 4 ? g_works.count - 4 : 0;
            } else {
                g_works_sel = 0;
                g_works_scroll = 0;
            }
            g_works_nav_tail = 0;
            if (g_works_rc != 0) {
                g_net_fail_streak++;
                snprintf(g_works_err, sizeof(g_works_err), "%s",
                         g_res_works_err[0] ? g_res_works_err : "请求作品列表失败");
                if (!g_offline_mode && (g_net_fail_streak >= 3 || !platform_wifi_is_connected())) {
                    g_startup_first_fetch = 0;
                    set_offline_mode(1, !platform_wifi_is_connected()
                                     ? "无活动 WiFi，已自动转入离线模式"
                                     : "多次连接服务器失败，已转入离线模式");
                } else if (g_startup_first_fetch) {
                    g_startup_first_fetch = 0;
                    if (g_local_count > 0) {
                        g_tab = UI_TAB_LOCAL;
                        for (int i = 0; i < g_local_count && i < 6; i++) {
                            cover_enqueue(g_local_works[i].work.id, 0);
                        }
                        show_toast("连接失败，已切换到本地已下载");
                    }
                }
            } else {
                g_logged_in = 1;
                g_net_fail_streak = 0;
                g_startup_first_fetch = 0;
                g_works_err[0] = '\0';
                for (int i = 0; i < g_works.count && i < 6; i++) {
                    cover_enqueue(g_works.items[i].id, 0);
                }
            }
        }
        if (g_tracks_ready) {
            g_tracks_ready = 0;
            g_ui_dirty = 1;
            if (!g_tracks_local_mode) {
                if (g_tracks_rc != 0 && g_browse_work.id > 0) {
                    TrackTree loc_tt = {0};
                    if (dl_load_local_tree(g_browse_work.id, &loc_tt) == 0 && loc_tt.count > 0) {
                        kikoeru_track_tree_free(&g_res_tracks);
                        kikoeru_track_tree_free(&g_tree);
                        g_tree = loc_tt;
                        annotate_tree_resume_marks(&g_tree);
                        g_tracks_local_mode = 1;
                        g_stack_depth = 0;
                        g_cur_parent = -1;
                        rebuild_track_display();
                        g_tracks_err[0] = '\0';
                        show_toast("网络异常，已切换为本地缓存");
                    } else {
                        kikoeru_track_tree_free(&loc_tt);
                        kikoeru_track_tree_free(&g_tree);
                        g_tree = g_res_tracks;
                        memset(&g_res_tracks, 0, sizeof(g_res_tracks));
                        g_stack_depth = 0;
                        g_cur_parent = -1;
                        rebuild_track_display();
                        snprintf(g_tracks_err, sizeof(g_tracks_err), "%s",
                                 g_res_tracks_err[0] ? g_res_tracks_err : "加载目录失败");
                    }
                } else {
                    kikoeru_track_tree_free(&g_tree);
                    g_tree = g_res_tracks;
                    memset(&g_res_tracks, 0, sizeof(g_res_tracks));
                    dl_annotate_tree_local_status(&g_tree);
                    annotate_tree_resume_marks(&g_tree);
                    g_stack_depth = 0;
                    g_cur_parent = -1;
                    rebuild_track_display();
                    g_tracks_err[0] = '\0';
                }
            } else {
                kikoeru_track_tree_free(&g_res_tracks);
            }
        }
        if (g_lrc_ready) {
            g_lrc_ready = 0;
            g_ui_dirty = 1;
            kikoeru_lyric_list_free(&g_now_lrc);
            g_now_lrc = g_res_lrc;
            memset(&g_res_lrc, 0, sizeof(g_res_lrc));
            g_now_lrc_wid = g_lrc_work_id;
            g_now_lrc_tidx = g_lrc_track_idx;
        }
        pthread_mutex_unlock(&g_amu);

        /* Cover decode completion check */
        uint32_t cur_cov_gen = g_cover_gen;
        if (cur_cov_gen != last_cover_gen) {
            last_cover_gen = cur_cov_gen;
            g_ui_dirty = 1;
        }

        /* Poll local download manager updates */
        uint32_t cur_dl_gen = dl_index_generation();
        if (cur_dl_gen != g_last_dl_gen) {
            g_last_dl_gen = cur_dl_gen;
            g_ui_dirty = 1;
            refresh_local_cache();
            if (!g_tracks_local_mode && g_tree.count > 0) {
                dl_annotate_tree_local_status(&g_tree);
            }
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
                if (g_dl_stats.has_active || g_scr == SCR_DL_QUEUE) {
                    g_ui_dirty = 1;
                }
            }
        }

        engine_tick(now);

        UsbHotplugEvent usb_ev = USB_HOTPLUG_NONE;
        usbaudio_link_poll(now, platform_is_screen_off(), 0, &usb_ev);
        if (usb_ev != USB_HOTPLUG_NONE) {
            UsbLinkState ust;
            usbaudio_link_get_state(&ust);
            if (usb_ev == USB_HOTPLUG_CONNECTED) {
                if (g_usb_cfg.enabled && g_usb_cfg.hotplug_mode >= USB_HOTPLUG_MODE_CONNECT_ONLY) {
                    apply_usb_audio_route(0);
                    char msg[128];
                    snprintf(msg, sizeof(msg), "已切换至 USB DAC: %.48s",
                             ust.card_name[0] ? ust.card_name : "USB Audio");
                    show_toast(msg);
                }
            } else if (usb_ev == USB_HOTPLUG_DISCONNECTED) {
                if (g_usb_cfg.enabled) {
                    int pause_on_unplug = (g_usb_cfg.hotplug_mode == USB_HOTPLUG_MODE_FULL);
                    if (pause_on_unplug) {
                        EngineSnap sn_hp;
                        engine_snapshot(&sn_hp);
                        if (sn_hp.valid && !sn_hp.paused) {
                            resume_capture_current(1);
                        }
                    }
                    apply_usb_audio_route(pause_on_unplug);
                    show_toast(pause_on_unplug ? "USB 音频已拔出，已自动暂停" : "USB 音频已拔出，已切回内置 24-bit 直通");
                }
                if (g_scr == SCR_USB_DAC_DETAIL) {
                    usbaudio_link_get_dac_detail(&g_dac_detail);
                }
            } else if (usb_ev == USB_HOTPLUG_HP_PLUGGED) {
                if (!ust.connected) {
                    show_toast("已接入 3.5mm 耳机");
                }
            } else if (usb_ev == USB_HOTPLUG_HP_UNPLUGGED) {
                if (!ust.connected) {
                    if (g_usb_cfg.hotplug_mode == USB_HOTPLUG_MODE_FULL) {
                        EngineSnap sn_hp;
                        engine_snapshot(&sn_hp);
                        if (sn_hp.valid && !sn_hp.paused) {
                            resume_capture_current(1);
                            engine_set_pause(1);
                        }
                        show_toast("3.5mm 耳机已拔出，已自动暂停");
                    } else {
                        show_toast("3.5mm 耳机已拔出，切回扬声器");
                    }
                }
            } else if (usb_ev == USB_HOTPLUG_DAEMON_LOST) {
                EngineAudioInfo ainfo;
                engine_get_audio_info(&ainfo);
                if (ainfo.using_usb) {
                    apply_usb_audio_route(0);
                }
                if (g_scr == SCR_USB_AUDIO || g_scr == SCR_USB_DAC_DETAIL) {
                    g_scr = (g_usb_prev_scr == SCR_USB_AUDIO || g_usb_prev_scr == SCR_USB_DAC_DETAIL) ? SCR_WORKS : g_usb_prev_scr;
                }
            }
            g_ui_dirty = 1;
        }

        EngineSnap sn;
        engine_snapshot(&sn);
        sleep_timer_tick(&sn, now);
        Uint32 save_iv = platform_is_screen_off() ? 300000u : 30000u;
        if (sn.valid && !sn.paused && (now - g_last_resume_save_ms) >= save_iv) {
            g_last_resume_save_ms = now;
            resume_capture_current(1);
        }
        if (sn.valid && (sn.work_id != g_last_snap_wid || sn.api_track_index != g_last_snap_tidx)) {
            g_last_snap_wid = sn.work_id;
            g_last_snap_tidx = sn.api_track_index;
            g_ui_dirty = 1;
            if (!(g_resume_prompt_active && now < g_resume_prompt_until)) {
                sync_history_current(&sn);
            }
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
        if (pst.bat_pct != prev_pst.bat_pct || pst.charging != prev_pst.charging ||
            pst.wifi_up != prev_pst.wifi_up || strcmp(pst.clock_str, prev_pst.clock_str) != 0) {
            prev_pst = pst;
            g_ui_dirty = 1;
        }

        int toast_vis = (g_toast[0] && now < g_toast_until) ? 1 : 0;
        if (toast_vis != prev_toast_vis) {
            prev_toast_vis = toast_vis;
            g_ui_dirty = 1;
        }

        static int prev_rp_rem = -1;
        int rp_rem = -1;
        if (g_resume_prompt_active) {
            if (now >= g_resume_prompt_until) {
                g_resume_prompt_active = 0;
                g_ui_dirty = 1;
            } else {
                rp_rem = (int)((g_resume_prompt_until - now + 999u) / 1000u);
            }
        }
        if (rp_rem != prev_rp_rem) {
            prev_rp_rem = rp_rem;
            g_ui_dirty = 1;
        }

        int snap_state = (sn.valid ? 1 : 0) | (sn.paused ? 2 : 0) | (sn.buffering ? 4 : 0) | (sn.ended ? 8 : 0);
        int snap_sec = sn.valid ? (int)sn.elapsed : -1;
        int snap_err = (sn.error[0] != '\0');
        int cur_lrc_idx = (g_scr == SCR_NOW && sn.valid && g_now_lrc.count > 0)
                          ? find_lrc_index(&g_now_lrc, (int)((g_seek_pending ? g_seek_target : sn.elapsed) * 1000.0) + g_lrc_offset_ms) : -2;
        if (snap_state != prev_snap_state || snap_err != prev_snap_err ||
            sn.track_idx != prev_snap_tidx || sn.work_id != prev_snap_wid ||
            (sn.valid && snap_sec != prev_snap_sec) ||
            (g_scr == SCR_NOW && cur_lrc_idx != prev_lrc_idx)) {
            prev_snap_state = snap_state;
            prev_snap_err = snap_err;
            prev_snap_tidx = sn.track_idx;
            prev_snap_wid = sn.work_id;
            prev_snap_sec = snap_sec;
            prev_lrc_idx = cur_lrc_idx;
            g_ui_dirty = 1;
        }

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

        int is_playing = (sn.valid && !sn.paused && !sn.buffering && !sn.ended);
        int screen_off = platform_is_screen_off();
        int low_power_dim = (screen_off || platform_is_dim_mode());
        int led_active_off = (platform_led_get_override() && platform_eco_get_mode() != ECO_MODE_EXTREME);
        engine_set_vu_enabled(!screen_off || led_active_off);

        float vu_l = 0.0f, vu_r = 0.0f;
        engine_get_vu(&vu_l, &vu_r);
        platform_led_update(smooth_acc, vu_l, vu_r, is_playing, low_power_dim, pst.bat_pct, pst.charging);

        if (screen_off) {
            prev_screen_off = 1;
            int off_wait = (is_playing && led_active_off) ? 45 : (platform_keep_awake_get() ? 80 : 500);
            SDL_WaitEventTimeout(NULL, off_wait);
            continue;
        }
        if (prev_screen_off) {
            prev_screen_off = 0;
            g_ui_dirty = 1;
            if (sn.valid && !sn.paused) {
                g_last_resume_save_ms = now;
                resume_capture_current(1);
            }
        }

        /* Smooth animations: VU bars & audio-reactive cover glow (~20Hz normal, ~8Hz dim) & marquee (~30Hz) */
        static Uint32 last_anim_ms = 0;
        if (!g_menu_open && !g_modal_open && !g_qpick_open && !opt_popup_is_open()) {
            if (g_scr == SCR_NOW && is_playing) {
                Uint32 anim_step = low_power_dim ? 120u : 50u;
                if ((now - last_anim_ms) >= anim_step) {
                    last_anim_ms = now;
                    g_ui_dirty = 1;
                }
            } else if (!low_power_dim && g_scr == SCR_TRACKS && g_marquee_active && (now - last_anim_ms) >= 33u) {
                last_anim_ms = now;
                g_ui_dirty = 1;
            }
        }

        if (g_ui_dirty) {
            g_ui_dirty = 0;
            g_marquee_active = 0;
            SDL_Renderer *ren = ui_renderer();
            SDL_Color bg = (g_scr == SCR_NOW && platform_is_dim_mode()) ? COL_BG_DIM : COL_BG;
            SDL_SetRenderDrawColor(ren, bg.r, bg.g, bg.b, 255);
            SDL_RenderClear(ren);

            if (g_scr == SCR_WORKS)               draw_works(&pst, &sn);
            else if (g_scr == SCR_TRACKS)         draw_tracks(&pst, &sn);
            else if (g_scr == SCR_DL_QUEUE)       draw_dl_queue(&pst);
            else if (g_scr == SCR_USB_AUDIO)      draw_usb_audio(&pst);
            else if (g_scr == SCR_USB_DAC_DETAIL) draw_usb_dac_detail(&pst);
            else if (g_scr == SCR_HW)             scr_hw_draw(&pst);
            else                                  draw_now(&pst, &sn);

            if (g_menu_open) draw_menu_overlay();
            if (g_modal_open) draw_modal_overlay();
            if (g_qpick_open) draw_qpick_overlay(&sn);
            if (opt_popup_is_open()) opt_popup_draw();
            draw_toast_overlay();

            SDL_RenderPresent(ren);

            /* Avoid double-sleeping when hardware VSync already paced Present */
            Uint32 elapsed_ms = SDL_GetTicks() - frame_start;
            if (elapsed_ms < 14u) {
                SDL_WaitEventTimeout(NULL, (int)(16u - elapsed_ms));
            }
        } else {
            int wait_ms = 60;
            if (held_dir >= 0 || g_seek_pending) wait_ms = 16;
            else if (g_scr == SCR_TRACKS && g_marquee_active) wait_ms = 28;
            else if (is_playing) wait_ms = low_power_dim ? 65 : 35;
            else if (g_dl_stats.has_active) wait_ms = 80;
            SDL_WaitEventTimeout(NULL, wait_ms);
        }
    }

    ctl_fifo_stop();
    set_dim_mode_with_eq(0);
    resume_capture_current(1);
    platform_keep_awake_shutdown();
    platform_restore_brightness();
    platform_cpu_shutdown();
    platform_wifi_shutdown();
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
    if (g_want_poweroff) {
        platform_poweroff();
    }
    return 0;
}
