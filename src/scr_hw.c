/*
 * Tabbed Hardware, Power & SoC Oversampling Screen (SCR_HW) for KikoeruBrick:
 *   Tab 0: 电源与性能 (Dim Night, LED, Keep-Awake, Eco, Bright CPU, CPU Undervolt)
 *   Tab 1: SoC 超采样 (Decoupled multi-tier FIR / FFT / libsoxr / r8brain / DoP DSD)
 *   Tab 2: USB 音频 (Live DAC status + quick jump to USB Audio / DAC Hardware Details)
 * Includes:
 *   - Categorized scrollable popup filter picker modal grouped by CPU/Eco performance tier
 *   - 3-option CPU/Eco tier-exceeded confirmation modal (Boost / Enable Anyway / Cancel)
 *   - Reusable opt_popup integration for all multi-option rows
 */
#include "scr_hw.h"
#include "ui_gfx.h"
#include "ui_opt_popup.h"
#include "engine.h"

#include <stdio.h>
#include <string.h>

#define WIN_W 1024
#define WIN_H 768

static const SDL_Color HW_BAR      = { 22, 26, 38, 255 };
static const SDL_Color HW_CARD     = { 26, 30, 44, 255 };
static const SDL_Color HW_CARD_SEL = { 38, 48, 70, 255 };
static const SDL_Color HW_WHITE    = { 242, 245, 252, 255 };
static const SDL_Color HW_GRAY     = { 170, 176, 192, 255 };
static const SDL_Color HW_DIM      = { 108, 114, 132, 255 };
static const SDL_Color HW_ACCENT   = { 100, 210, 150, 255 };
static const SDL_Color HW_BLUE     = { 110, 180, 250, 255 };
static const SDL_Color HW_WARN     = { 245, 190, 90, 255 };
static const SDL_Color HW_PURP     = { 188, 138, 255, 255 };

static HwHostCallbacks g_cb;
static int g_hw_tab = HW_TAB_OS;
static int g_hw_sel[HW_TAB_COUNT] = { 0, 0, 0 };

/* Categorized filter picker popup modal state */
typedef struct {
    int    is_header;
    OsTier tier;
    OsAlgo algo;
} PickerRow;

#define PICKER_MAX_ROWS     (OS_TIER_COUNT + OS_ALGO_COUNT)
#define PICKER_VISIBLE_ROWS 8

static int       g_picker_open   = 0;
static PickerRow g_picker_rows[PICKER_MAX_ROWS];
static int       g_picker_nrows  = 0;
static int       g_picker_sel    = 0;
static int       g_picker_scroll = 0;

/* 3-option CPU/Eco tier-exceeded warning modal state */
static int     g_warn_open     = 0;
static int     g_warn_sel      = 0; /* 0 = Boost & Enable, 1 = Enable Anyway, 2 = Cancel */
static OsAlgo  g_warn_algo     = OS_ALGO_OFF;
static CpuMode g_warn_want_cpu = CPU_MODE_DEFAULT;
static EcoMode g_warn_want_eco = ECO_MODE_BALANCED;
static int     g_warn_need_cpu = 0;
static int     g_warn_need_eco = 0;

/* OptPopup tags owned by SCR_HW */
enum {
    HWPOP_ECO  = 201,
    HWPOP_CPU  = 202,
    HWPOP_UV   = 203,
    HWPOP_MULT = 204,
    HWPOP_HR   = 205,
    HWPOP_DSD  = 206
};

static void fmt_rate_khz(int hz, char *out, size_t n) {
    if (hz <= 0) { snprintf(out, n, "--"); return; }
    if ((hz % 1000) == 0) snprintf(out, n, "%d kHz", hz / 1000);
    else snprintf(out, n, "%.1f kHz", (double)hz / 1000.0);
}

static void fmt_mv_x10(int mv_x10, char *out, size_t n) {
    if ((mv_x10 % 10) == 0) snprintf(out, n, "%d", mv_x10 / 10);
    else snprintf(out, n, "%d.%d", mv_x10 / 10, mv_x10 % 10);
}

static int cpu_mode_effective_mhz(CpuMode m) {
    switch (m) {
    case CPU_MODE_ULTRA_LOW: return 600;
    case CPU_MODE_LOW:       return 816;
    case CPU_MODE_BALANCED:  return 1200;
    case CPU_MODE_PERF:      return 2000;
    default:                 return 1800; /* ondemand scales dynamically */
    }
}

/* Returns 1 if selected algorithm exceeds current bright-screen CPU or screen-off Eco tier. */
static int os_check_tier_deficit(OsAlgo algo, CpuMode *out_cpu, EcoMode *out_eco,
                                 int *need_cpu_out, int *need_eco_out) {
    const OsAlgoMeta *m = os_algo_meta(algo);
    CpuMode cur_cpu = platform_cpu_get_mode();
    EcoMode cur_eco = platform_eco_get_mode();
    CpuMode want_cpu = cur_cpu;
    EcoMode want_eco = cur_eco;
    int need_cpu = 0, need_eco = 0;

    if (algo != OS_ALGO_OFF && m->min_cpu_mhz > 0) {
        if (cpu_mode_effective_mhz(cur_cpu) < m->min_cpu_mhz) {
            CpuMode rec = (CpuMode)m->rec_cpu_mode;
            if ((int)rec >= 0 && rec < CPU_MODE_COUNT) {
                want_cpu = rec;
                need_cpu = 1;
            }
        }
        /* Lower EcoMode enum = higher screen-off performance (0=Off, 1=816M·4C, 2=600M·3C, 3=408M·2C) */
        if ((int)cur_eco > m->max_eco_mode) {
            want_eco = (EcoMode)m->max_eco_mode;
            need_eco = 1;
        }
    }

    if (out_cpu) *out_cpu = want_cpu;
    if (out_eco) *out_eco = want_eco;
    if (need_cpu_out) *need_cpu_out = need_cpu;
    if (need_eco_out) *need_eco_out = need_eco;
    return (need_cpu || need_eco) ? 1 : 0;
}

static SDL_Color tier_accent_color(OsTier tier) {
    switch (tier) {
    case OS_TIER_PCM_FAST:  return HW_ACCENT;
    case OS_TIER_PCM_ULTRA: return HW_BLUE;
    case OS_TIER_DSD:       return HW_PURP;
    default:                return HW_GRAY;
    }
}

static void draw_card_frame(int x, int y, int w, int h, int r, int sel,
                            SDL_Color bg, SDL_Color border_col) {
    if (sel) {
        SDL_Color glow = { border_col.r, border_col.g, border_col.b, 34 };
        ui_fill_round(x - 2, y - 2, w + 4, h + 4, r + 2, glow);
    }
    ui_fill_round(x, y, w, h, r, bg);
    if (sel) {
        ui_round_outline(x, y, w, h, r, 2, border_col);
        int pill_h = h - 22;
        if (pill_h >= 16) {
            ui_fill_round(x + 3, y + 11, 4, pill_h, 2, border_col);
        }
    }
}

static void apply_oversample_algo_now(OsAlgo algo) {
    OsAlgo cur_algo = OS_ALGO_OFF;
    OsMult cur_mult = OS_MULT_MAX;
    int cur_hr = 1;
    if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, &cur_mult, &cur_hr);
    if (g_cb.set_os_cfg) g_cb.set_os_cfg(algo, cur_mult, cur_hr);
    if (g_cb.settings_save) g_cb.settings_save();
    if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
    const OsAlgoMeta *m = os_algo_meta(algo);
    char msg[120];
    snprintf(msg, sizeof(msg), "超采样: %s", m->name_zh);
    if (g_cb.show_toast) g_cb.show_toast(msg);
}

static void try_select_os_algo(OsAlgo next) {
    CpuMode want_cpu = CPU_MODE_DEFAULT;
    EcoMode want_eco = ECO_MODE_BALANCED;
    int need_cpu = 0, need_eco = 0;
    if (os_check_tier_deficit(next, &want_cpu, &want_eco, &need_cpu, &need_eco)) {
        g_warn_algo = next;
        g_warn_want_cpu = want_cpu;
        g_warn_want_eco = want_eco;
        g_warn_need_cpu = need_cpu;
        g_warn_need_eco = need_eco;
        g_warn_sel = 0;
        g_warn_open = 1;
    } else {
        apply_oversample_algo_now(next);
    }
}

/* ---- Categorized Filter Picker Helpers ---- */

static void picker_ensure_visible(void) {
    if (g_picker_nrows <= PICKER_VISIBLE_ROWS) {
        g_picker_scroll = 0;
        return;
    }
    int want_top = g_picker_sel;
    if (want_top > 0 && g_picker_rows[want_top - 1].is_header) {
        want_top--;
    }
    if (want_top < g_picker_scroll) {
        g_picker_scroll = want_top;
    } else if (g_picker_sel >= g_picker_scroll + PICKER_VISIBLE_ROWS) {
        g_picker_scroll = g_picker_sel - PICKER_VISIBLE_ROWS + 1;
    }
    int max_sc = g_picker_nrows - PICKER_VISIBLE_ROWS;
    if (g_picker_scroll < 0) g_picker_scroll = 0;
    if (g_picker_scroll > max_sc) g_picker_scroll = max_sc;
}

static void picker_open_for_current(void) {
    OsAlgo cur_algo = OS_ALGO_OFF;
    if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, NULL, NULL);
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);

    g_picker_nrows = 0;
    int cur_row = -1;
    for (int t = 0; t < OS_TIER_COUNT; t++) {
        int has_any = 0;
        for (int a = 0; a < OS_ALGO_COUNT; a++) {
            if (os_algo_meta((OsAlgo)a)->tier == (OsTier)t &&
                os_algo_available_for_dac((OsAlgo)a, ust.dac_fmt_mask, ust.max_native_dsd_osr)) {
                has_any = 1;
                break;
            }
        }
        if (!has_any) continue;
        if (g_picker_nrows < PICKER_MAX_ROWS) {
            g_picker_rows[g_picker_nrows++] = (PickerRow){ 1, (OsTier)t, OS_ALGO_OFF };
        }
        for (int a = 0; a < OS_ALGO_COUNT; a++) {
            if (os_algo_meta((OsAlgo)a)->tier != (OsTier)t) continue;
            if (!os_algo_available_for_dac((OsAlgo)a, ust.dac_fmt_mask, ust.max_native_dsd_osr)) continue;
            if (g_picker_nrows < PICKER_MAX_ROWS) {
                if ((OsAlgo)a == cur_algo) cur_row = g_picker_nrows;
                g_picker_rows[g_picker_nrows++] = (PickerRow){ 0, (OsTier)t, (OsAlgo)a };
            }
        }
    }
    if (cur_row < 0) {
        cur_row = 0;
        for (int i = 0; i < g_picker_nrows; i++) {
            if (!g_picker_rows[i].is_header) { cur_row = i; break; }
        }
    }
    g_picker_sel = cur_row;
    g_picker_scroll = 0;
    picker_ensure_visible();
    g_picker_open = 1;
}

static void picker_move(int dir) {
    if (g_picker_nrows <= 0) return;
    int idx = g_picker_sel;
    for (int step = 0; step < g_picker_nrows; step++) {
        idx = (idx + dir + g_picker_nrows) % g_picker_nrows;
        if (!g_picker_rows[idx].is_header) {
            g_picker_sel = idx;
            picker_ensure_visible();
            return;
        }
    }
}

static void picker_jump_tier(int dir) {
    if (g_picker_nrows <= 0) return;
    OsTier cur_t = g_picker_rows[g_picker_sel].tier;
    for (int step = 1; step <= OS_TIER_COUNT; step++) {
        OsTier want_t = (OsTier)(((int)cur_t + dir * step + OS_TIER_COUNT * 2) % OS_TIER_COUNT);
        for (int i = 0; i < g_picker_nrows; i++) {
            if (!g_picker_rows[i].is_header && g_picker_rows[i].tier == want_t) {
                g_picker_sel = i;
                picker_ensure_visible();
                return;
            }
        }
    }
}

/* ---- Public Lifecycle ---- */

void scr_hw_init(const HwHostCallbacks *cb) {
    if (cb) g_cb = *cb;
}

void scr_hw_open(int initial_tab) {
    if (initial_tab >= 0 && initial_tab < HW_TAB_COUNT) {
        g_hw_tab = initial_tab;
    }
    g_picker_open = 0;
    g_warn_open = 0;
    opt_popup_close();
}

int scr_hw_has_modal(void) {
    return (g_picker_open || g_warn_open) ? 1 : 0;
}

/* ---- Rendering ---- */

static void draw_hw_tabs(void) {
    const char *labels[HW_TAB_COUNT] = { "电源与性能", "SoC 超采样", "USB 音频" };
    int bar_x = 28, bar_y = 72, bar_w = WIN_W - 56, bar_h = 44;
    ui_fill_round(bar_x, bar_y, bar_w, bar_h, 10, HW_CARD);
    int tw = bar_w / HW_TAB_COUNT;
    int fh = ui_font_height(F_S);
    for (int i = 0; i < HW_TAB_COUNT; i++) {
        int tx = bar_x + i * tw;
        int active = (i == g_hw_tab);
        if (active) {
            ui_fill_round(tx + 4, bar_y + 4, tw - 8, bar_h - 8, 8, (SDL_Color){ 36, 62, 58, 255 });
            ui_round_outline(tx + 4, bar_y + 4, tw - 8, bar_h - 8, 8, 2, HW_ACCENT);
        }
        ui_draw_text(F_S, labels[i], tx + tw / 2, bar_y + (bar_h - fh) / 2, tw - 16, ALIGN_CENTER,
                     active ? HW_WHITE : HW_GRAY);
    }
}

static void draw_tab_power(void) {
    OsAlgo cur_algo = OS_ALGO_OFF;
    if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, NULL, NULL);

    ui_fill_round(28, 126, WIN_W - 56, 76, 12, HW_CARD);
    int mhz = platform_cpu_applied_mhz();
    int vcpu = platform_cpu_vcpu_mv_x10();
    int uvmv = platform_cpu_uv_applied_mv_x10();
    char st1[180], st2[180];
    if (vcpu > 0) {
        char vs[16], us[16];
        fmt_mv_x10(vcpu, vs, sizeof(vs));
        fmt_mv_x10(uvmv, us, sizeof(us));
        if (mhz > 0) {
            snprintf(st1, sizeof(st1), "SoC 状态: %s (%d MHz) · 核压 %smV (-%smV)",
                     platform_cpu_mode_label(platform_cpu_get_mode()), mhz, vs, us);
        } else {
            snprintf(st1, sizeof(st1), "SoC 状态: %s · 核压 %smV (-%smV)",
                     platform_cpu_mode_label(platform_cpu_get_mode()), vs, us);
        }
    } else if (mhz > 0) {
        snprintf(st1, sizeof(st1), "SoC 状态: %s (%d MHz)",
                 platform_cpu_mode_label(platform_cpu_get_mode()), mhz);
    } else {
        snprintf(st1, sizeof(st1), "SoC 状态: %s (动态调频)",
                 platform_cpu_mode_label(platform_cpu_get_mode()));
    }

    const OsAlgoMeta *om = os_algo_meta(cur_algo);
    int def = os_check_tier_deficit(cur_algo, NULL, NULL, NULL, NULL);
    snprintf(st2, sizeof(st2), "当前超采样: %s · 息屏: %s%s",
             om->name_zh, platform_eco_mode_label(platform_eco_get_mode()),
             def ? "  [⚠ 低于推荐档位]" : "");
    ui_draw_text(F_XS, st1, 48, 136, WIN_W - 96, ALIGN_LEFT, HW_WHITE);
    ui_draw_text(F_XS, st2, 48, 166, WIN_W - 96, ALIGN_LEFT,
                 def ? HW_WARN : (cur_algo != OS_ALGO_OFF ? HW_ACCENT : HW_GRAY));

    const char *names[6] = {
        "暗夜护眼模式",
        "全局氛围灯光",
        "防休眠电源键接管",
        "息屏省电策略",
        "亮屏 CPU 性能档位",
        "CPU 独立降压 (tcs4838)"
    };
    char vals[6][96];
    int ka = g_cb.get_keep_awake ? g_cb.get_keep_awake() : 1;
    snprintf(vals[0], sizeof(vals[0]), "%s", platform_is_dim_mode() ? "开启" : "关闭");
    snprintf(vals[1], sizeof(vals[1]), "%s", platform_led_get_override() ? "开启" : "关闭");
    snprintf(vals[2], sizeof(vals[2]), "%s", ka ? "开启" : "关闭");
    snprintf(vals[3], sizeof(vals[3]), "%s  \xE2\x80\xBA", platform_eco_mode_label(platform_eco_get_mode()));
    snprintf(vals[4], sizeof(vals[4]), "%s  \xE2\x80\xBA", platform_cpu_mode_label(platform_cpu_get_mode()));
    if (!platform_cpu_uv_available()) {
        snprintf(vals[5], sizeof(vals[5]), "硬件不支持");
    } else {
        snprintf(vals[5], sizeof(vals[5]), "%s  \xE2\x80\xBA", platform_cpu_uv_mode_label(platform_cpu_uv_get_mode()));
    }

    int accent[6] = {
        platform_is_dim_mode(),
        platform_led_get_override(),
        ka,
        platform_eco_get_mode() != ECO_MODE_OFF,
        platform_cpu_get_mode() != CPU_MODE_DEFAULT,
        platform_cpu_uv_available() && platform_cpu_uv_get_mode() != CPU_UV_OFF
    };
    int fh = ui_font_height(F_S);
    for (int i = 0; i < 6; i++) {
        int ry = 214 + i * 74;
        int sel = (i == g_hw_sel[HW_TAB_POWER]);
        draw_card_frame(28, ry, WIN_W - 56, 62, 11, sel, sel ? HW_CARD_SEL : HW_CARD, HW_ACCENT);
        ui_draw_text(F_S, names[i], 52, ry + (62 - fh) / 2, 380, ALIGN_LEFT, sel ? HW_WHITE : HW_GRAY);
        ui_draw_text(F_S, vals[i], WIN_W - 52, ry + (62 - fh) / 2, 480, ALIGN_RIGHT,
                     sel ? HW_WHITE : (accent[i] ? HW_ACCENT : HW_DIM));
    }
}

static void draw_tab_oversample(void) {
    OsAlgo cur_algo = OS_ALGO_OFF;
    OsMult cur_mult = OS_MULT_MAX;
    int cur_hr = 1;
    if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, &cur_mult, &cur_hr);

    EngineAudioInfo ainfo;
    engine_get_audio_info(&ainfo);
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    const OsAlgoMeta *m = os_algo_meta(cur_algo);

    /* Live Oversampling Pipeline Card (y = 126..230) */
    int deficit = os_check_tier_deficit(cur_algo, NULL, NULL, NULL, NULL);
    ui_fill_round(28, 126, WIN_W - 56, 104, 12, HW_CARD);
    ui_round_outline(28, 126, WIN_W - 56, 104, 12, 2,
                     deficit ? HW_WARN : (cur_algo != OS_ALGO_OFF ? HW_ACCENT : (SDL_Color){ 72, 78, 96, 220 }));

    char l1[200], l2[200], l3[200];
    if (ainfo.using_usb && ainfo.playing_valid) {
        char sr_in[24], sr_out[24];
        fmt_rate_khz(ainfo.src_sample_rate > 0 ? ainfo.src_sample_rate : 44100, sr_in, sizeof(sr_in));
        fmt_rate_khz(ainfo.sample_rate, sr_out, sizeof(sr_out));
        if (ainfo.os_is_native_dsd) {
            const char *dsd_tag = (ainfo.os_factor >= 256) ? "DSD256"
                                : (ainfo.os_factor >= 128) ? "DSD128" : "DSD64";
            snprintf(l1, sizeof(l1), "实时链路: %s %s  \xE2\x86\x92  Native %s (%s hw 直驱)",
                     ainfo.src_codec[0] ? ainfo.src_codec : "PCM", sr_in, dsd_tag, sr_out);
        } else if (ainfo.os_is_dop) {
            snprintf(l1, sizeof(l1), "实时链路: %s %s  \xE2\x86\x92  DoP %s (%s %d-bit%s)",
                     ainfo.src_codec[0] ? ainfo.src_codec : "PCM", sr_in,
                     ainfo.os_factor == 128 ? "DSD128" : "DSD64", sr_out,
                     ainfo.hw_bit_depth, ainfo.direct_hw ? " hw" : "");
        } else if (ainfo.os_algo != OS_ALGO_OFF && ainfo.os_factor > 1) {
            const OsAlgoMeta *am = os_algo_meta(ainfo.os_algo);
            snprintf(l1, sizeof(l1), "实时链路: %s %s  \xE2\x86\x92  %s (%dx %s · %d-bit%s)",
                     ainfo.src_codec[0] ? ainfo.src_codec : "PCM", sr_in, sr_out,
                     ainfo.os_factor, am->short_badge, ainfo.hw_bit_depth,
                     ainfo.direct_hw ? " hw" : "");
        } else {
            snprintf(l1, sizeof(l1), "实时链路: %s %s  \xE2\x86\x92  %s 原生直通 (%d-bit%s)",
                     ainfo.src_codec[0] ? ainfo.src_codec : "PCM", sr_in, sr_out,
                     ainfo.hw_bit_depth, ainfo.direct_hw ? " hw" : "");
        }
    } else if (!ust.connected) {
        snprintf(l1, sizeof(l1), "实时链路: 未接入 USB DAC（超采样仅对外接 USB DAC 生效）");
    } else {
        snprintf(l1, sizeof(l1), "实时链路: USB DAC 就绪 (card %d · %.42s)",
                 ust.card_index, ust.card_name[0] ? ust.card_name : "USB Audio");
    }

    if (ust.connected && ust.max_native_dsd_osr > 0) {
        snprintf(l2, sizeof(l2), "性能: 亮屏 %s · 息屏 %s · 小尾巴支持 Native DSD%d",
                 platform_cpu_mode_label(platform_cpu_get_mode()),
                 platform_eco_mode_label(platform_eco_get_mode()),
                 ust.max_native_dsd_osr);
    } else {
        snprintf(l2, sizeof(l2), "当前性能: 亮屏 %s · 息屏 %s · 小尾巴 DSD: DoP",
                 platform_cpu_mode_label(platform_cpu_get_mode()),
                 platform_eco_mode_label(platform_eco_get_mode()));
    }

    if (m->is_dsd && ust.sw_vol_fallback && ust.max_native_dsd_osr < m->dsd_osr) {
        snprintf(l3, sizeof(l3), "⚠ 当前 DAC 为软件音量模式，已自动回退 PCM 以保护 DoP 信号");
    } else if (m->is_dsd && !ainfo.os_is_native_dsd && ainfo.using_usb && ainfo.hw_bit_depth > 0 && ainfo.hw_bit_depth < 24) {
        snprintf(l3, sizeof(l3), "⚠ DAC 实际硬件位深不足 24-bit，已安全拦截 DoP 输出");
    } else if (deficit) {
        snprintf(l3, sizeof(l3), "⚠ 实测建议 >= %d MHz / 息屏 <= %s，按下方提升档位防爆音",
                 m->min_cpu_mhz, platform_eco_mode_label((EcoMode)m->max_eco_mode));
    } else if (m->min_cpu_mhz > 0) {
        snprintf(l3, sizeof(l3), "档位状态: 满足实测最低算力 (>= %d MHz · 息屏 <= %s)",
                 m->min_cpu_mhz, platform_eco_mode_label((EcoMode)m->max_eco_mode));
    } else if (cur_algo != OS_ALGO_OFF) {
        snprintf(l3, sizeof(l3), "档位状态: 实测 408M·2C 极省全兼容，任意频率/息屏档位零爆音");
    } else {
        snprintf(l3, sizeof(l3), "档位状态: 原生直通模式，零额外算力开销");
    }

    ui_draw_text(F_S,  l1, 48, 134, WIN_W - 96, ALIGN_LEFT, (ainfo.os_is_dop || ainfo.os_is_native_dsd) ? HW_PURP : (ainfo.using_usb ? HW_ACCENT : HW_GRAY));
    ui_draw_text(F_XS, l2, 48, 170, WIN_W - 96, ALIGN_LEFT, HW_WHITE);
    ui_draw_text(F_XS, l3, 48, 198, WIN_W - 96, ALIGN_LEFT, (deficit || (m->is_dsd && ust.sw_vol_fallback)) ? HW_WARN : HW_GRAY);

    /* 4 Configurable Rows (y = 240..492) */
    const char *names[4] = {
        "超采样滤波算法 (按 A 列表选择)",
        m->is_dsd ? "DSD 传输模式 (原生 / DoP)" : "PCM 目标超采样倍率",
        "ISP 样本间防削波裕量",
        "当前算法算力要求与调频"
    };
    char vals[4][128];
    snprintf(vals[0], sizeof(vals[0]), "[%s] %s  \xE2\x80\xBA", m->tier_zh, m->name_zh);
    if (m->is_dsd) {
        OsDsdMode cur_dsd = g_cb.get_os_dsd_mode ? g_cb.get_os_dsd_mode() : OS_DSD_MODE_NATIVE;
        int is_usbraw = ((ust.dac_fmt_mask & USBLINK_FMT_DSD_USBRAW) != 0u);
        int dac_has_nat = (ust.max_native_dsd_osr >= m->dsd_osr);
        if (m->requires_native) {
            snprintf(vals[1], sizeof(vals[1]),
                     is_usbraw ? "原生 Native DSD%d (USB 直通 · 必选)" : "原生 Native DSD%d (hw 直驱 · 必选)",
                     m->dsd_osr);
        } else if (dac_has_nat) {
            if (cur_dsd == OS_DSD_MODE_DOP) {
                snprintf(vals[1], sizeof(vals[1]), "DoP v1.1 (DSD%d · ALSA)  \xE2\x80\xBA", m->dsd_osr);
            } else {
                snprintf(vals[1], sizeof(vals[1]),
                         is_usbraw ? "原生 Native DSD%d (USB 直通)  \xE2\x80\xBA" : "原生 Native DSD%d (hw 直驱)  \xE2\x80\xBA",
                         m->dsd_osr);
            }
        } else {
            snprintf(vals[1], sizeof(vals[1]), "DoP v1.1 (当前 DAC 无原生 DSD)");
        }
        snprintf(vals[2], sizeof(vals[2]), "固定 SACD -6.0 dB (SDM安全)");
    } else if (cur_algo == OS_ALGO_OFF) {
        snprintf(vals[1], sizeof(vals[1]), "原生 1x (未开启)");
        snprintf(vals[2], sizeof(vals[2]), "%s  \xE2\x80\xBA", os_headroom_label((OsHeadroomMode)cur_hr, 1));
    } else {
        snprintf(vals[1], sizeof(vals[1]), "%s  \xE2\x80\xBA", os_mult_label(cur_mult, 1));
        snprintf(vals[2], sizeof(vals[2]), "%s  \xE2\x80\xBA", os_headroom_label((OsHeadroomMode)cur_hr, 1));
    }
    snprintf(vals[3], sizeof(vals[3]), "%s",
             deficit ? "按 A 一键提升至推荐档位 \xE2\x80\xBA" : "按 A 前往「电源与性能」细调 \xE2\x80\xBA");

    int accent[4] = { cur_algo != OS_ALGO_OFF, cur_algo != OS_ALGO_OFF, cur_hr != 0, deficit };
    int fh = ui_font_height(F_S);
    for (int i = 0; i < 4; i++) {
        int ry = 240 + i * 64;
        int sel = (i == g_hw_sel[HW_TAB_OS]);
        draw_card_frame(28, ry, WIN_W - 56, 54, 10, sel, sel ? HW_CARD_SEL : HW_CARD, HW_ACCENT);
        ui_draw_text(F_S, names[i], 52, ry + (54 - fh) / 2, 390, ALIGN_LEFT, sel ? HW_WHITE : HW_GRAY);
        SDL_Color vc = sel ? HW_WHITE
                           : ((i == 3 && deficit) ? HW_WARN
                              : (accent[i] ? (i == 0 ? tier_accent_color(m->tier) : HW_ACCENT) : HW_DIM));
        ui_draw_text(F_S, vals[i], WIN_W - 52, ry + (54 - fh) / 2, 510, ALIGN_RIGHT, vc);
    }

    /* Bottom Algorithm Tech Spec Card (y = 504..704) */
    ui_fill_round(28, 504, WIN_W - 56, 198, 12, HW_CARD);
    ui_round_outline(28, 504, WIN_W - 56, 198, 12, 1, (SDL_Color){ 64, 72, 92, 200 });
    char hdr[160];
    snprintf(hdr, sizeof(hdr), "算法规格 · %s (%s)", m->name_zh, m->tier_zh);
    ui_draw_text(F_S,  hdr,        48, 518, WIN_W - 96, ALIGN_LEFT, tier_accent_color(m->tier));
    ui_draw_text(F_XS, m->spec_zh, 48, 558, WIN_W - 96, ALIGN_LEFT, HW_WHITE);
    ui_draw_text_wrap(F_XS, m->desc_zh, 48, 594, WIN_W - 96, 98, HW_GRAY);
}

static void draw_tab_usb(void) {
    UsbLinkState ust;
    usbaudio_link_get_state(&ust);
    EngineAudioInfo ainfo;
    engine_get_audio_info(&ainfo);
    UsbLinkConfig ucfg = {0};
    if (g_cb.get_usb_cfg) g_cb.get_usb_cfg(&ucfg);

    ui_fill_round(28, 126, WIN_W - 56, 134, 12, HW_CARD);
    ui_round_outline(28, 126, WIN_W - 56, 134, 12, 1,
                     (ust.daemon_alive && ust.connected) ? HW_ACCENT : HW_DIM);
    char u1[180], u2[180], u3[180];
    if (ust.daemon_alive && ust.connected) {
        snprintf(u1, sizeof(u1), "已连接 USB DAC: %.48s (card %d)",
                 ust.card_name[0] ? ust.card_name : "USB Audio", ust.card_index);
    } else if (ust.daemon_alive) {
        snprintf(u1, sizeof(u1), "UsbAudio 守护运行中 (PID %d) · 等待接入 DAC", ust.daemon_pid);
    } else {
        snprintf(u1, sizeof(u1), "UsbAudio 守护未运行（进入下方 USB 联动页可自动启动）");
    }

    char sr_s[24];
    fmt_rate_khz(ainfo.sample_rate, sr_s, sizeof(sr_s));
    snprintf(u2, sizeof(u2), "输出链路: %s · %s · %d-bit%s · 全局 EQ: %s",
             ainfo.using_usb ? "USB DAC" : "内置扬声器", sr_s, ainfo.hw_bit_depth,
             ainfo.direct_hw ? " (hw直驱)" : "",
             (ust.daemon_alive && ust.eq_enabled) ? ust.active_preset_name : "已旁路");

    snprintf(u3, sizeof(u3), "热插拔策略: %s · 暗夜自动 EQ: %s",
             usbaudio_link_hotplug_mode_label(ucfg.hotplug_mode),
             usbaudio_link_dim_eq_label(ucfg.dim_eq_preset));

    ui_draw_text(F_S,  u1, 48, 140, WIN_W - 96, ALIGN_LEFT, (ust.daemon_alive && ust.connected) ? HW_ACCENT : HW_GRAY);
    ui_draw_text(F_XS, u2, 48, 182, WIN_W - 96, ALIGN_LEFT, HW_WHITE);
    ui_draw_text(F_XS, u3, 48, 218, WIN_W - 96, ALIGN_LEFT, HW_GRAY);

    const char *names[2] = {
        "打开 USB 音频联动与 EQ 设置",
        "查看 USB DAC 硬件位深 / Altset 详情"
    };
    const char *vals[2] = {
        "按 A 进入完整设置 \xE2\x80\xBA",
        (ust.daemon_alive && ust.connected) ? "按 A 查看硬件参数 \xE2\x80\xBA" : "未接入 USB DAC"
    };
    int fh = ui_font_height(F_S);
    for (int i = 0; i < 2; i++) {
        int ry = 280 + i * 82;
        int sel = (i == g_hw_sel[HW_TAB_USB]);
        draw_card_frame(28, ry, WIN_W - 56, 68, 11, sel, sel ? HW_CARD_SEL : HW_CARD, HW_ACCENT);
        ui_draw_text(F_S, names[i], 52, ry + (68 - fh) / 2, 460, ALIGN_LEFT, sel ? HW_WHITE : HW_GRAY);
        ui_draw_text(F_S, vals[i], WIN_W - 52, ry + (68 - fh) / 2, 400, ALIGN_RIGHT,
                     sel ? HW_WHITE : HW_ACCENT);
    }
}

static void draw_picker_modal(void) {
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 185 });

    OsAlgo cur_algo = OS_ALGO_OFF;
    if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, NULL, NULL);

    int mw = 900, mh = 668;
    int mx = (WIN_W - mw) / 2, my = (WIN_H - mh) / 2;
    ui_fill_round(mx, my, mw, mh, 16, HW_BAR);
    ui_round_outline(mx, my, mw, mh, 16, 2, HW_ACCENT);

    ui_draw_text(F_M, "选择超采样滤波算法 (按算力档位分类)", mx + 26, my + 16, 620, ALIGN_LEFT, HW_WHITE);
    int n_avail = 0;
    for (int i = 0; i < g_picker_nrows; i++) if (!g_picker_rows[i].is_header) n_avail++;
    char cnt_s[48];
    snprintf(cnt_s, sizeof(cnt_s), "共 %d 种 · L1/R1 切组", n_avail);
    ui_draw_text(F_XS, cnt_s, mx + mw - 26, my + 22, 240, ALIGN_RIGHT, HW_GRAY);
    ui_fill(mx + 22, my + 58, mw - 44, 1, (SDL_Color){ 48, 56, 78, 255 });

    int list_x = mx + 24;
    int list_y = my + 66;
    int list_w = mw - 64;
    int row_step = 48;
    int fh_s = ui_font_height(F_S);
    int fh_xs = ui_font_height(F_XS);

    for (int vi = 0; vi < PICKER_VISIBLE_ROWS; vi++) {
        int ridx = g_picker_scroll + vi;
        if (ridx >= g_picker_nrows) break;
        const PickerRow *row = &g_picker_rows[ridx];
        int ry = list_y + vi * row_step;

        if (row->is_header) {
            SDL_Color tc = tier_accent_color(row->tier);
            ui_fill_round(list_x, ry + 8, 5, 28, 2, tc);
            ui_draw_text(F_XS, os_tier_label(row->tier, 1), list_x + 14, ry + 10, list_w - 20, ALIGN_LEFT, tc);
            ui_fill(list_x + 14, ry + 39, list_w - 20, 1, (SDL_Color){ tc.r, tc.g, tc.b, 65 });
        } else {
            const OsAlgoMeta *am = os_algo_meta(row->algo);
            int sel = (ridx == g_picker_sel);
            int is_cur = (row->algo == cur_algo);
            int def = os_check_tier_deficit(row->algo, NULL, NULL, NULL, NULL);
            SDL_Color tc = tier_accent_color(row->tier);

            draw_card_frame(list_x, ry + 2, list_w, 42, 9, sel,
                            sel ? HW_CARD_SEL : HW_CARD, sel ? tc : HW_ACCENT);

            char left[128];
            snprintf(left, sizeof(left), "%s%s", is_cur ? "\xE2\x9C\x93 " : "", am->name_zh);
            ui_draw_text(F_S, left, list_x + 18, ry + 2 + (42 - fh_s) / 2, 340, ALIGN_LEFT,
                         sel ? HW_WHITE : (is_cur ? HW_ACCENT : HW_GRAY));

            char right[128];
            if (am->id == OS_ALGO_OFF) {
                snprintf(right, sizeof(right), "零算力 · Bit-Exact");
            } else if (am->min_cpu_mhz == 0) {
                snprintf(right, sizeof(right), "408M 极省全兼容 · 零爆音");
            } else if (def) {
                snprintf(right, sizeof(right), "⚠ 实测 >=%dM · 息屏<=%s",
                         am->min_cpu_mhz, platform_eco_mode_label((EcoMode)am->max_eco_mode));
            } else {
                snprintf(right, sizeof(right), "实测 >=%dM · 息屏<=%s",
                         am->min_cpu_mhz, platform_eco_mode_label((EcoMode)am->max_eco_mode));
            }
            ui_draw_text(F_XS, right, list_x + list_w - 16, ry + 2 + (42 - fh_xs) / 2, 460, ALIGN_RIGHT,
                         def ? HW_WARN : (sel ? HW_WHITE : HW_DIM));
        }
    }

    if (g_picker_nrows > PICKER_VISIBLE_ROWS) {
        int sb_x = mx + mw - 24;
        int sb_h = PICKER_VISIBLE_ROWS * row_step - 6;
        ui_fill_round(sb_x, list_y + 2, 8, sb_h, 4, (SDL_Color){ 36, 42, 60, 255 });
        int th = sb_h * PICKER_VISIBLE_ROWS / g_picker_nrows;
        if (th < 32) th = 32;
        int max_sc = g_picker_nrows - PICKER_VISIBLE_ROWS;
        int ty = list_y + 2 + (max_sc > 0 ? ((sb_h - th) * g_picker_scroll / max_sc) : 0);
        ui_fill_round(sb_x, ty, 8, th, 4, HW_ACCENT);
    }

    /* Bottom live spec & description preview for highlighted algorithm */
    const OsAlgoMeta *sm = os_algo_meta(g_picker_rows[g_picker_sel].algo);
    int py = list_y + PICKER_VISIBLE_ROWS * row_step + 8;
    int ph = 152;
    ui_fill_round(mx + 24, py, mw - 48, ph, 11, (SDL_Color){ 18, 22, 34, 255 });
    ui_round_outline(mx + 24, py, mw - 48, ph, 11, 1, tier_accent_color(sm->tier));
    ui_draw_text(F_S,  sm->name_zh, mx + 40, py + 10, 420, ALIGN_LEFT, tier_accent_color(sm->tier));
    ui_draw_text(F_XS, sm->tier_zh, mx + mw - 40, py + 14, 260, ALIGN_RIGHT, HW_DIM);
    ui_draw_text(F_XS, sm->spec_zh, mx + 40, py + 46, mw - 80, ALIGN_LEFT, HW_WHITE);
    ui_draw_text_wrap(F_XS, sm->desc_zh, mx + 40, py + 76, mw - 80, 68, HW_GRAY);

    ui_draw_text(F_XS, "上下 选择算法   L1/R1 切换性能分类   A 应用选中算法   B 取消",
                 WIN_W / 2, my + mh - 32, mw - 48, ALIGN_CENTER, HW_DIM);
}

static void draw_warn_modal(void) {
    ui_fill(0, 0, WIN_W, WIN_H, (SDL_Color){ 0, 0, 0, 190 });
    const OsAlgoMeta *m = os_algo_meta(g_warn_algo);

    int mw = 740, mh = 426;
    int mx = (WIN_W - mw) / 2, my = (WIN_H - mh) / 2;
    ui_fill_round(mx, my, mw, mh, 16, HW_BAR);
    ui_round_outline(mx, my, mw, mh, 16, 2, HW_WARN);

    ui_draw_text(F_M, "⚠ 超出当前性能 / 省电档位推荐", WIN_W / 2, my + 22, mw - 48, ALIGN_CENTER, HW_WARN);

    char msg[360];
    snprintf(msg, sizeof(msg),
             "所选算法「%s」属于「%s」，推荐至少 %d MHz（息屏 <= %s）。\n"
             "在当前频率 / 省电设置下运行可能导致实时超采样掉帧或爆音。\n"
             "你可以提升至推荐档位、直接启用，或取消。",
             m->name_zh, m->tier_zh, m->min_cpu_mhz,
             platform_eco_mode_label((EcoMode)m->max_eco_mode));
    ui_draw_text_wrap(F_XS, msg, mx + 36, my + 74, mw - 72, 112, HW_WHITE);

    char b1[128] = "";
    if (g_warn_need_cpu && g_warn_need_eco) {
        snprintf(b1, sizeof(b1), "提升 CPU -> %s & 息屏 -> %s 并启用",
                 platform_cpu_mode_label(g_warn_want_cpu),
                 platform_eco_mode_label(g_warn_want_eco));
    } else if (g_warn_need_cpu) {
        snprintf(b1, sizeof(b1), "提升亮屏 CPU -> %s 并启用算法",
                 platform_cpu_mode_label(g_warn_want_cpu));
    } else {
        snprintf(b1, sizeof(b1), "调整息屏省电 -> %s 并启用算法",
                 platform_eco_mode_label(g_warn_want_eco));
    }

    const char *btns[3] = {
        b1,
        "不修改频率档位直接开启",
        "取消 (保持当前设置)"
    };
    int fh_s = ui_font_height(F_S);
    for (int i = 0; i < 3; i++) {
        int by = my + 206 + i * 62;
        int sel = (g_warn_sel == i);
        SDL_Color bd = (i == 0) ? HW_ACCENT : ((i == 1) ? HW_WARN : HW_DIM);
        draw_card_frame(mx + 34, by, mw - 68, 50, 10, sel,
                        sel ? HW_CARD_SEL : HW_CARD, bd);
        ui_draw_text(F_S, btns[i], WIN_W / 2, by + (50 - fh_s) / 2, mw - 96, ALIGN_CENTER,
                     sel ? HW_WHITE : ((i == 0) ? HW_ACCENT : ((i == 1) ? HW_WARN : HW_GRAY)));
    }
}

void scr_hw_draw(const PlatformStatus *st) {
    ui_fill(0, 0, WIN_W, 64, HW_BAR);
    ui_draw_text(F_S, "硬件与超采样中心", 24, 32 - ui_font_height(F_S) / 2, 420, ALIGN_LEFT, HW_WHITE);
    if (g_cb.draw_status_right) g_cb.draw_status_right(st, NULL);

    draw_hw_tabs();
    if (g_hw_tab == HW_TAB_POWER) draw_tab_power();
    else if (g_hw_tab == HW_TAB_OS) draw_tab_oversample();
    else draw_tab_usb();

    if (g_cb.draw_footer) {
        if (g_hw_tab == HW_TAB_OS) {
            g_cb.draw_footer("L1/R1 切标签  上下 选择  A 列表/切换  左右 快切  B 返回");
        } else {
            g_cb.draw_footer("L1/R1 切标签  上下 选择  A 弹出菜单/确认  左右 快切  B 返回");
        }
    }

    if (g_picker_open) draw_picker_modal();
    if (g_warn_open)   draw_warn_modal();
}

/* ---- Input Handling ---- */

static void step_power_row(int row, int d) {
    char msg[128];
    if (row == 0) {
        int next = !platform_is_dim_mode();
        if (g_cb.set_dim_mode) g_cb.set_dim_mode(next);
        if (g_cb.show_toast) g_cb.show_toast(next ? "暗夜护眼模式已开启" : "暗夜护眼模式已关闭");
    } else if (row == 1) {
        int next = !platform_led_get_override();
        platform_led_set_override(next);
        if (g_cb.settings_save) g_cb.settings_save();
        if (g_cb.show_toast) g_cb.show_toast(next ? "全局氛围灯光已开启" : "全局氛围灯光已关闭");
    } else if (row == 2) {
        if (g_cb.toggle_keep_awake) g_cb.toggle_keep_awake();
    } else if (row == 3) {
        int next = ((int)platform_eco_get_mode() + d + ECO_MODE_COUNT) % ECO_MODE_COUNT;
        platform_eco_set_mode((EcoMode)next);
        if (g_cb.settings_save) g_cb.settings_save();
        snprintf(msg, sizeof(msg), "息屏省电: %s", platform_eco_mode_label((EcoMode)next));
        if (g_cb.show_toast) g_cb.show_toast(msg);
    } else if (row == 4) {
        int next = ((int)platform_cpu_get_mode() + d + CPU_MODE_COUNT) % CPU_MODE_COUNT;
        platform_cpu_set_mode((CpuMode)next);
        if (g_cb.settings_save) g_cb.settings_save();
        snprintf(msg, sizeof(msg), "亮屏 CPU: %s", platform_cpu_mode_label((CpuMode)next));
        if (g_cb.show_toast) g_cb.show_toast(msg);
    } else if (row == 5) {
        if (!platform_cpu_uv_available()) {
            if (g_cb.show_toast) g_cb.show_toast("未检测到 tcs4838 降压芯片");
            return;
        }
        int next = ((int)platform_cpu_uv_get_mode() + d + CPU_UV_COUNT) % CPU_UV_COUNT;
        platform_cpu_uv_set_mode((CpuUvMode)next);
        if (g_cb.settings_save) g_cb.settings_save();
        snprintf(msg, sizeof(msg), "CPU 降压: %s", platform_cpu_uv_mode_label((CpuUvMode)next));
        if (g_cb.show_toast) g_cb.show_toast(msg);
    }
}

static void open_power_row_popup(int row) {
    if (row == 3) {
        const char *opts[ECO_MODE_COUNT];
        for (int i = 0; i < ECO_MODE_COUNT; i++) opts[i] = platform_eco_mode_label((EcoMode)i);
        opt_popup_open(HWPOP_ECO, "息屏省电策略", opts, ECO_MODE_COUNT, (int)platform_eco_get_mode());
    } else if (row == 4) {
        const char *opts[CPU_MODE_COUNT];
        for (int i = 0; i < CPU_MODE_COUNT; i++) opts[i] = platform_cpu_mode_label((CpuMode)i);
        opt_popup_open(HWPOP_CPU, "亮屏 CPU 性能档位", opts, CPU_MODE_COUNT, (int)platform_cpu_get_mode());
    } else if (row == 5) {
        if (!platform_cpu_uv_available()) {
            if (g_cb.show_toast) g_cb.show_toast("未检测到 tcs4838 降压芯片");
            return;
        }
        const char *opts[CPU_UV_COUNT];
        for (int i = 0; i < CPU_UV_COUNT; i++) opts[i] = platform_cpu_uv_mode_label((CpuUvMode)i);
        opt_popup_open(HWPOP_UV, "CPU 独立降压 (tcs4838)", opts, CPU_UV_COUNT, (int)platform_cpu_uv_get_mode());
    } else {
        step_power_row(row, 1);
    }
}

void scr_hw_handle_dir(int bt) {
    if (g_warn_open) {
        if (bt == BT_UP || bt == BT_LEFT) g_warn_sel = (g_warn_sel + 2) % 3;
        else if (bt == BT_DOWN || bt == BT_RIGHT) g_warn_sel = (g_warn_sel + 1) % 3;
        return;
    }
    if (g_picker_open) {
        if (bt == BT_UP) picker_move(-1);
        else if (bt == BT_DOWN) picker_move(1);
        else if (bt == BT_LEFT) picker_jump_tier(-1);
        else if (bt == BT_RIGHT) picker_jump_tier(1);
        return;
    }

    int counts[HW_TAB_COUNT] = { 6, 4, 2 };
    int cnt = counts[g_hw_tab];
    if (bt == BT_UP) {
        g_hw_sel[g_hw_tab] = (g_hw_sel[g_hw_tab] + cnt - 1) % cnt;
        return;
    }
    if (bt == BT_DOWN) {
        g_hw_sel[g_hw_tab] = (g_hw_sel[g_hw_tab] + 1) % cnt;
        return;
    }
    if (bt == BT_LEFT || bt == BT_RIGHT) {
        int d = (bt == BT_RIGHT) ? 1 : -1;
        if (g_hw_tab == HW_TAB_POWER) {
            step_power_row(g_hw_sel[HW_TAB_POWER], d);
        } else if (g_hw_tab == HW_TAB_OS) {
            OsAlgo cur_algo = OS_ALGO_OFF;
            OsMult cur_mult = OS_MULT_MAX;
            int cur_hr = 1;
            if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, &cur_mult, &cur_hr);
            int row = g_hw_sel[HW_TAB_OS];
            if (row == 0) {
                UsbLinkState ust;
                usbaudio_link_get_state(&ust);
                int nxt = (int)cur_algo;
                for (int step = 0; step < OS_ALGO_COUNT; step++) {
                    nxt = (nxt + d + OS_ALGO_COUNT) % OS_ALGO_COUNT;
                    if (os_algo_available_for_dac((OsAlgo)nxt, ust.dac_fmt_mask, ust.max_native_dsd_osr)) {
                        try_select_os_algo((OsAlgo)nxt);
                        break;
                    }
                }
            } else if (row == 1) {
                const OsAlgoMeta *am = os_algo_meta(cur_algo);
                if (am->is_dsd) {
                    if (am->requires_native) {
                        if (g_cb.show_toast) g_cb.show_toast("DSD256 仅支持原生 Native 直通 (DoP 需 705.6kHz)");
                        return;
                    }
                    OsDsdMode cur_dsd = g_cb.get_os_dsd_mode ? g_cb.get_os_dsd_mode() : OS_DSD_MODE_NATIVE;
                    OsDsdMode nxt_dsd = (OsDsdMode)(((int)cur_dsd + d + OS_DSD_MODE_COUNT) % OS_DSD_MODE_COUNT);
                    if (g_cb.set_os_dsd_mode) g_cb.set_os_dsd_mode(nxt_dsd);
                    if (g_cb.settings_save) g_cb.settings_save();
                    if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
                    char msg[96];
                    snprintf(msg, sizeof(msg), "DSD 传输模式: %s", os_dsd_mode_label(nxt_dsd, 1));
                    if (g_cb.show_toast) g_cb.show_toast(msg);
                    return;
                }
                if (cur_algo == OS_ALGO_OFF) {
                    if (g_cb.show_toast) g_cb.show_toast("请先选择 PCM 超采样算法");
                    return;
                }
                OsMult next = (OsMult)(((int)cur_mult + d + OS_MULT_COUNT) % OS_MULT_COUNT);
                if (g_cb.set_os_cfg) g_cb.set_os_cfg(cur_algo, next, cur_hr);
                if (g_cb.settings_save) g_cb.settings_save();
                if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
                char msg[96];
                snprintf(msg, sizeof(msg), "超采样倍率: %s", os_mult_label(next, 1));
                if (g_cb.show_toast) g_cb.show_toast(msg);
            } else if (row == 2) {
                if (os_algo_meta(cur_algo)->is_dsd) {
                    if (g_cb.show_toast) g_cb.show_toast("DSD 模式固定使用 SACD -6 dB 安全裕量");
                    return;
                }
                int next_hr = (cur_hr + d + OS_HR_COUNT) % OS_HR_COUNT;
                if (g_cb.set_os_cfg) g_cb.set_os_cfg(cur_algo, cur_mult, next_hr);
                if (g_cb.settings_save) g_cb.settings_save();
                if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
                char msg[96];
                snprintf(msg, sizeof(msg), "ISP 防削波: %s", os_headroom_label((OsHeadroomMode)next_hr, 1));
                if (g_cb.show_toast) g_cb.show_toast(msg);
            }
        }
    }
}

void scr_hw_handle_press(int bt) {
    if (g_warn_open) {
        if (bt == BT_B || bt == BT_MENU) {
            g_warn_open = 0;
        } else if (bt == BT_A) {
            g_warn_open = 0;
            if (g_warn_sel == 0) {
                if (g_warn_need_cpu) platform_cpu_set_mode(g_warn_want_cpu);
                if (g_warn_need_eco) platform_eco_set_mode(g_warn_want_eco);
                apply_oversample_algo_now(g_warn_algo);
            } else if (g_warn_sel == 1) {
                apply_oversample_algo_now(g_warn_algo);
                if (g_cb.show_toast) g_cb.show_toast("已按当前频率直接开启算法");
            }
        }
        return;
    }

    if (g_picker_open) {
        if (bt == BT_B || bt == BT_MENU) {
            g_picker_open = 0;
        } else if (bt == BT_L1) {
            picker_jump_tier(-1);
        } else if (bt == BT_R1) {
            picker_jump_tier(1);
        } else if (bt == BT_A) {
            OsAlgo chosen = g_picker_rows[g_picker_sel].algo;
            g_picker_open = 0;
            try_select_os_algo(chosen);
        }
        return;
    }

    if (bt == BT_B) {
        if (g_cb.exit_hw_screen) g_cb.exit_hw_screen();
        return;
    }
    if (bt == BT_L1 || bt == BT_R1) {
        int d = (bt == BT_R1) ? 1 : -1;
        g_hw_tab = (g_hw_tab + d + HW_TAB_COUNT) % HW_TAB_COUNT;
        return;
    }
    if (bt != BT_A) return;

    if (g_hw_tab == HW_TAB_POWER) {
        open_power_row_popup(g_hw_sel[HW_TAB_POWER]);
    } else if (g_hw_tab == HW_TAB_OS) {
        OsAlgo cur_algo = OS_ALGO_OFF;
        OsMult cur_mult = OS_MULT_MAX;
        int cur_hr = 1;
        if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, &cur_mult, &cur_hr);
        int row = g_hw_sel[HW_TAB_OS];
        if (row == 0) {
            picker_open_for_current();
        } else if (row == 1) {
            const OsAlgoMeta *am = os_algo_meta(cur_algo);
            if (am->is_dsd) {
                if (am->requires_native) {
                    if (g_cb.show_toast) g_cb.show_toast("DSD256 仅支持原生 Native 直通 (DoP 需 705.6kHz)");
                    return;
                }
                OsDsdMode cur_dsd = g_cb.get_os_dsd_mode ? g_cb.get_os_dsd_mode() : OS_DSD_MODE_NATIVE;
                const char *opts[OS_DSD_MODE_COUNT];
                for (int i = 0; i < OS_DSD_MODE_COUNT; i++) opts[i] = os_dsd_mode_label((OsDsdMode)i, 1);
                opt_popup_open(HWPOP_DSD, "DSD 传输模式", opts, OS_DSD_MODE_COUNT, (int)cur_dsd);
                return;
            }
            if (cur_algo == OS_ALGO_OFF) {
                if (g_cb.show_toast) g_cb.show_toast("请先选择 PCM 超采样算法");
                return;
            }
            const char *opts[OS_MULT_COUNT];
            for (int i = 0; i < OS_MULT_COUNT; i++) opts[i] = os_mult_label((OsMult)i, 1);
            opt_popup_open(HWPOP_MULT, "PCM 目标超采样倍率", opts, OS_MULT_COUNT, (int)cur_mult);
        } else if (row == 2) {
            if (os_algo_meta(cur_algo)->is_dsd) {
                if (g_cb.show_toast) g_cb.show_toast("DSD 模式固定使用 SACD -6 dB 安全裕量");
                return;
            }
            const char *opts[OS_HR_COUNT];
            for (int i = 0; i < OS_HR_COUNT; i++) opts[i] = os_headroom_label((OsHeadroomMode)i, 1);
            opt_popup_open(HWPOP_HR, "ISP 样本间防削波模式", opts, OS_HR_COUNT, cur_hr);
        } else if (row == 3) {
            CpuMode wc; EcoMode we; int nc = 0, ne = 0;
            if (os_check_tier_deficit(cur_algo, &wc, &we, &nc, &ne)) {
                if (nc) platform_cpu_set_mode(wc);
                if (ne) platform_eco_set_mode(we);
                if (g_cb.settings_save) g_cb.settings_save();
                if (g_cb.show_toast) g_cb.show_toast("已提升至算法推荐性能档位");
            } else {
                g_hw_tab = HW_TAB_POWER;
            }
        }
    } else if (g_hw_tab == HW_TAB_USB) {
        if (g_hw_sel[HW_TAB_USB] == 0) {
            if (g_cb.open_usb_audio) g_cb.open_usb_audio();
        } else {
            if (g_cb.open_usb_dac_detail) g_cb.open_usb_dac_detail();
        }
    }
}

int scr_hw_handle_popup_result(int tag, int picked) {
    char msg[128];
    if (tag == HWPOP_ECO) {
        if (picked >= 0 && picked < ECO_MODE_COUNT) {
            platform_eco_set_mode((EcoMode)picked);
            if (g_cb.settings_save) g_cb.settings_save();
            snprintf(msg, sizeof(msg), "息屏省电: %s", platform_eco_mode_label((EcoMode)picked));
            if (g_cb.show_toast) g_cb.show_toast(msg);
        }
        return 1;
    }
    if (tag == HWPOP_CPU) {
        if (picked >= 0 && picked < CPU_MODE_COUNT) {
            platform_cpu_set_mode((CpuMode)picked);
            if (g_cb.settings_save) g_cb.settings_save();
            snprintf(msg, sizeof(msg), "亮屏 CPU: %s", platform_cpu_mode_label((CpuMode)picked));
            if (g_cb.show_toast) g_cb.show_toast(msg);
        }
        return 1;
    }
    if (tag == HWPOP_UV) {
        if (picked >= 0 && picked < CPU_UV_COUNT) {
            platform_cpu_uv_set_mode((CpuUvMode)picked);
            if (g_cb.settings_save) g_cb.settings_save();
            snprintf(msg, sizeof(msg), "CPU 降压: %s", platform_cpu_uv_mode_label((CpuUvMode)picked));
            if (g_cb.show_toast) g_cb.show_toast(msg);
        }
        return 1;
    }
    if (tag == HWPOP_MULT) {
        if (picked >= 0 && picked < OS_MULT_COUNT) {
            OsAlgo cur_algo = OS_ALGO_OFF;
            OsMult cur_mult = OS_MULT_MAX;
            int cur_hr = OS_HR_TRUE_PEAK;
            if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, &cur_mult, &cur_hr);
            if (g_cb.set_os_cfg) g_cb.set_os_cfg(cur_algo, (OsMult)picked, cur_hr);
            if (g_cb.settings_save) g_cb.settings_save();
            if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
            snprintf(msg, sizeof(msg), "超采样倍率: %s", os_mult_label((OsMult)picked, 1));
            if (g_cb.show_toast) g_cb.show_toast(msg);
        }
        return 1;
    }
    if (tag == HWPOP_DSD) {
        if (picked >= 0 && picked < OS_DSD_MODE_COUNT) {
            if (g_cb.set_os_dsd_mode) g_cb.set_os_dsd_mode((OsDsdMode)picked);
            if (g_cb.settings_save) g_cb.settings_save();
            if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
            snprintf(msg, sizeof(msg), "DSD 传输模式: %s", os_dsd_mode_label((OsDsdMode)picked, 1));
            if (g_cb.show_toast) g_cb.show_toast(msg);
        }
        return 1;
    }
    if (tag == HWPOP_HR) {
        if (picked >= 0 && picked < OS_HR_COUNT) {
            OsAlgo cur_algo = OS_ALGO_OFF;
            OsMult cur_mult = OS_MULT_MAX;
            int cur_hr = OS_HR_TRUE_PEAK;
            if (g_cb.get_os_cfg) g_cb.get_os_cfg(&cur_algo, &cur_mult, &cur_hr);
            if (g_cb.set_os_cfg) g_cb.set_os_cfg(cur_algo, cur_mult, picked);
            if (g_cb.settings_save) g_cb.settings_save();
            if (g_cb.apply_usb_audio_route) g_cb.apply_usb_audio_route(0);
            snprintf(msg, sizeof(msg), "ISP 防削波: %s", os_headroom_label((OsHeadroomMode)picked, 1));
            if (g_cb.show_toast) g_cb.show_toast(msg);
        }
        return 1;
    }
    return 0;
}
