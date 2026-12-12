/*
 * Oversampling engine public facade:
 * - Curated high-precision algorithm catalog (pruned inferior low-tier filters;
 *   final ordering & safe power tiers refined from real Trimui Brick A133P hardware benchmarks)
 * - Smart target rate & dynamic Native DSD / DoP planner (os_plan_target)
 * - Unified PCM (SoXR 33-bit / r8brain 64-bit 218 dB / 64-bit FDL 65K Gauss-XLA & 131K WTA)
 *   + Dynamic Look-Ahead True-Peak ISP Limiter + Dual-Core CLANS-7 & Trellis-8 EC DSD dispatcher
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

/* CpuMode mapping: 0=Default, 1=UltraLow(600M), 2=Low(816M), 3=Balanced(1.2G), 4=Perf(Max)
 * EcoMode mapping: 0=Off, 1=Light(816M·4C), 2=Balanced(600M·3C), 3=Extreme(408M·2C) */
static const OsAlgoMeta ALGO_TABLE[OS_ALGO_COUNT] = {
    {
        .id = OS_ALGO_OFF, .tier = OS_TIER_OFF, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "关闭 (原生直通)", .name_en = "Off (Bit-Exact)",
        .tier_zh = "原生直通", .tier_en = "Native",
        .short_badge = "",
        .spec_zh = "1x 无损直通 · 0 LSB 误差 · 零额外算力与功耗",
        .spec_en = "1x Bit-Exact · 0 LSB error · Zero CPU overhead",
        .desc_zh = "保持原始采样率无损直通给 USB DAC（由 DAC 自身滤波处理），适合极致续航与纯原声参考对比。",
        .desc_en = "Native sample-rate bit-exact passthrough directly to the DAC with zero CPU overhead."
    },
    /* ---- 轻载高精 PCM (实测 408M·2C 极省全兼容, 8%~14% CPU @ 2.0G) ---- */
    {
        .id = OS_ALGO_SOXR_LIN, .tier = OS_TIER_PCM_FAST, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "SoXR 33-bit 线性超清", .name_en = "SoXR 33-bit Ultra Linear",
        .tier_zh = "轻载高精 PCM", .tier_en = "Fast High-Prec PCM",
        .short_badge = "SoXR33-L",
        .spec_zh = "实测 8% CPU · 408M 极省全兼容 · 33-bit / 99% 通带 · -180dB",
        .spec_en = "8% CPU · 408M Eco OK · 33-bit 99% BW · -180dB SB",
        .desc_zh = "满血 33-bit 精度 + 99% 极宽通带线性相位引擎，在 21.8 kHz 仍维持平直，全频段定位精准且功耗最低。",
        .desc_en = "Full 33-bit libsoxr with 99% steep passband; pinpoint imaging and lowest CPU load."
    },
    {
        .id = OS_ALGO_R8B_MIN, .tier = OS_TIER_PCM_FAST, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "r8brain 64-bit 218dB 最小相位", .name_en = "r8brain 64-bit 218dB MinPh",
        .tier_zh = "轻载高精 PCM", .tier_en = "Fast High-Prec PCM",
        .short_badge = "r8b218-M",
        .spec_zh = "实测 9% CPU · 408M 极省全兼容 · 64-bit / 0.5% 极陡 · 零预振铃",
        .spec_en = "9% CPU · 408M Eco OK · 64-bit 0.5% steep · 0 pre-ring",
        .desc_zh = "Voxengo 64-bit 双精度极限配置（0.5% 过渡带 / -218dB 阻带）叠加零预振铃最小相位，鼓点紧实、人声活生感极佳。",
        .desc_en = "64-bit double -218 dB stopband with zero pre-ringing for vivid dynamics and natural attack."
    },
    {
        .id = OS_ALGO_R8B_LIN, .tier = OS_TIER_PCM_FAST, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "r8brain 64-bit 218dB 线性", .name_en = "r8brain 64-bit 218dB Linear",
        .tier_zh = "轻载高精 PCM", .tier_en = "Fast High-Prec PCM",
        .short_badge = "r8b218-L",
        .spec_zh = "实测 9% CPU · 408M 极省全兼容 · 64-bit / 0.5% 极陡 · 0dB 纹波",
        .spec_en = "9% CPU · 408M Eco OK · 64-bit 0.5% steep · 0dB ripple",
        .desc_zh = "64-bit 双精度线性相位极限配置（-218dB 理论阻带 + 零纹波），声底漆黑纯净，大编制层次与解析丝滑透明。",
        .desc_en = "Maximum-spec Voxengo 64-bit double linear-phase resampler (0.5% transition, -218 dB SB)."
    },
    {
        .id = OS_ALGO_SOXR_INT, .tier = OS_TIER_PCM_FAST, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "SoXR 33-bit 混合相位", .name_en = "SoXR 33-bit Interm Phase",
        .tier_zh = "轻载高精 PCM", .tier_en = "Fast High-Prec PCM",
        .short_badge = "SoXR33-I",
        .spec_zh = "实测 14% CPU · 408M 极省全兼容 · 33-bit 中间相位(25%) · -182dB",
        .spec_en = "14% CPU · 408M Eco OK · 33-bit Interm (25%) · -182dB SB",
        .desc_zh = "33-bit 混合相位引擎，大幅缩短预振铃同时维持自然声场与瞬态爆发力，兼顾速度、精度与耐听度。",
        .desc_en = "33-bit intermediate-phase mode balancing crisp transients with coherent soundstage."
    },
    /* ---- 母带 64-bit 超长抽头 FDL (65K~131K, ~17%~18% CPU @ 2.0G) ---- */
    {
        .id = OS_ALGO_SINC_131K, .tier = OS_TIER_PCM_ULTRA, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "131K 64-bit 极长 Sinc (WTA 级)", .name_en = "131K 64-bit Sinc-L / WTA",
        .tier_zh = "64-bit 超长抽头", .tier_en = "64-bit Ultra-Long FDL",
        .short_badge = "Sinc131K",
        .spec_zh = "实测 17% CPU · 408M 极省可用 · 131,073t FDL · 18Hz 刀切过渡",
        .spec_en = "17% CPU · 408M Eco OK · 131,073t 64-bit FDL · 18Hz trans",
        .desc_zh = "类 HQPlayer sinc-L / Chord WTA 64-bit 分区 FFT 超长 Sinc 重建，微秒级瞬态时间对齐，极致还原堂音残响与纵深。",
        .desc_en = "HQPlayer sinc-L / Chord WTA class 131K-tap 64-bit FDL Sinc for microsecond transient alignment."
    },
    {
        .id = OS_ALGO_GAUSS_XLA, .tier = OS_TIER_PCM_ULTRA, .is_dsd = 0, .dsd_osr = 0, .is_trellis = 0, .requires_native = 0, .dop_rate = 0,
        .min_cpu_mhz = 600, .rec_cpu_mode = 1, .max_eco_mode = 2,
        .name_zh = "65K 64-bit 高斯消振 (Gauss-XLA)", .name_en = "65K 64-bit Gauss-XLA (FDL)",
        .tier_zh = "64-bit 超长抽头", .tier_en = "64-bit Ultra-Long FDL",
        .short_badge = "Gauss65K",
        .spec_zh = "实测 18% CPU · 建议 ≥600M(均衡息屏) · 65,533t FDL 指数消振",
        .spec_en = "18% CPU · >=600M (Bal Eco) · 65,533t FDL Apodizing Gauss",
        .desc_zh = "类 HQPlayer poly-sinc-gauss-xla / sinc-MGa：64-bit 分区卷积高斯消振，有效消除老录音 ADC 预振铃且毫无毛刺感。",
        .desc_en = "HQPlayer poly-sinc-gauss-xla class 64-bit FDL Gaussian apodizing filter; cleans ADC ringing."
    },
    /* ---- 1-bit DSD 与前瞻 Trellis-4 EC 调制 (按实测算力递增排列) ---- */
    {
        .id = OS_ALGO_DSD64_CLANS, .tier = OS_TIER_DSD, .is_dsd = 1, .dsd_osr = 64, .is_trellis = 0, .requires_native = 0, .dop_rate = 176400,
        .min_cpu_mhz = 816, .rec_cpu_mode = 2, .max_eco_mode = 1,
        .name_zh = "DSD64 (CLANS-7 经典)", .name_en = "DSD64 (CLANS-7)",
        .tier_zh = "1-bit DSD", .tier_en = "1-bit DSD",
        .short_badge = "DSD64",
        .spec_zh = "实测 28% CPU · 建议 ≥816M(轻度息屏) · 128dB SNR · 自动 Native/DoP",
        .spec_en = "28% CPU · >=816M (Light Eco) · 128dB SNR · Auto Native/DoP",
        .desc_zh = "双核并行 7 阶 CLANS 输出 2.82MHz DSD64，绕过 DAC 内部 PCM 滤镜；若小尾巴支持原生 DSD 则自动直驱，否则自动回退 DoP。",
        .desc_en = "Dual-core 7th-order CLANS SDM to 2.82 MHz DSD64; auto-selects Native DSD or DoP."
    },
    {
        .id = OS_ALGO_DSD64_TRELLIS, .tier = OS_TIER_DSD, .is_dsd = 1, .dsd_osr = 64, .is_trellis = 1, .requires_native = 0, .dop_rate = 176400,
        .min_cpu_mhz = 1200, .rec_cpu_mode = 3, .max_eco_mode = 0,
        .name_zh = "DSD64 (Trellis-4 前瞻 EC)", .name_en = "DSD64 (Trellis-4 EC)",
        .tier_zh = "1-bit DSD", .tier_en = "1-bit DSD",
        .short_badge = "DSD64-EC",
        .spec_zh = "实测 34% CPU · 建议 ≥1.2G(关闭息屏降频) · 129dB SNR · 前瞻 EC",
        .spec_en = "34% CPU · >=1.2G (Eco Off) · 129dB SNR · Trellis-4 EC",
        .desc_zh = "类 ASDM7EC / Philips Trellis 2 步 4 路径前瞻误差最小化调制，显著压低 DSD 基底互调与空闲音，顺滑细腻。",
        .desc_en = "Exact 2-step 4-path Trellis look-ahead SDM suppressing idle tones and modulation distortion."
    },
    {
        .id = OS_ALGO_DSD128_CLANS, .tier = OS_TIER_DSD, .is_dsd = 1, .dsd_osr = 128, .is_trellis = 0, .requires_native = 0, .dop_rate = 352800,
        .min_cpu_mhz = 1600, .rec_cpu_mode = 0, .max_eco_mode = 0,
        .name_zh = "DSD128 (CLANS-7 经典)", .name_en = "DSD128 (CLANS-7)",
        .tier_zh = "1-bit DSD", .tier_en = "1-bit DSD",
        .short_badge = "DSD128",
        .spec_zh = "实测 46% CPU · 建议默认动态/≥1.6G · 149dB SNR · 自动 Native/DoP",
        .spec_en = "46% CPU · Default/>=1.6G (Eco Off) · 149dB SNR · Auto Native/DoP",
        .desc_zh = "双核 7 阶 CLANS 输出 5.64MHz DSD128，将量化噪声推至极高超声段；小尾巴支持 Native DSD 时以 176.4k 减半带宽直驱。",
        .desc_en = "Dual-core CLANS-7 DSD128 (149 dB SNR); auto-selects Native DSD128 or 352.8k DoP."
    },
    {
        .id = OS_ALGO_DSD128_TRELLIS, .tier = OS_TIER_DSD, .is_dsd = 1, .dsd_osr = 128, .is_trellis = 1, .requires_native = 0, .dop_rate = 352800,
        .min_cpu_mhz = 1900, .rec_cpu_mode = 4, .max_eco_mode = 0,
        .name_zh = "DSD128 (Trellis-4 前瞻 EC)", .name_en = "DSD128 (Trellis-4 EC)",
        .tier_zh = "1-bit DSD", .tier_en = "1-bit DSD",
        .short_badge = "DSD128-EC",
        .spec_zh = "实测 58% CPU · 建议高性能 2.0G · 149dB SNR · 旗舰前瞻 EC",
        .spec_en = "58% CPU · Perf 2.0G (Eco Off) · 149dB SNR · Flagship EC",
        .desc_zh = "5.64MHz 双倍速率叠加 2 步 4 路径前瞻误差修正，便携端 DSD128 纯净度与微动态的天花板档位。",
        .desc_en = "5.64 MHz DSD128 paired with exact 2-step 4-path Trellis look-ahead error correction."
    },
    {
        .id = OS_ALGO_DSD256_CLANS, .tier = OS_TIER_DSD, .is_dsd = 1, .dsd_osr = 256, .is_trellis = 0, .requires_native = 1, .dop_rate = 0,
        .min_cpu_mhz = 1900, .rec_cpu_mode = 4, .max_eco_mode = 0,
        .name_zh = "Native DSD256 (CLANS-7)", .name_en = "Native DSD256 (CLANS-7)",
        .tier_zh = "1-bit DSD", .tier_en = "1-bit DSD",
        .short_badge = "DSD256",
        .spec_zh = "实测 83% CPU · 需高性能 2.0G · 11.29MHz 原生直驱 (动态解锁)",
        .spec_en = "83% CPU · Perf 2.0G · 11.29MHz Native DSD_U32 (Auto-Unlock)",
        .desc_zh = "绕过 DoP 33% 封装开销，以原生 DSD_U32 (ALSA / USB 直通) @ 352.8kHz 直驱 11.29MHz DSD256（仅在检测到兼容小尾巴时解锁）。",
        .desc_en = "Direct Native DSD_U32 (ALSA / USB Raw) @ 352.8 kHz for 11.29 MHz DSD256 (unlocked dynamically per DAC)."
    }
};

const OsAlgoMeta *os_algo_meta(OsAlgo algo) {
    if ((int)algo < 0 || algo >= OS_ALGO_COUNT) algo = OS_ALGO_OFF;
    return &ALGO_TABLE[algo];
}

const char *os_tier_label(OsTier tier, int zh) {
    switch (tier) {
    case OS_TIER_OFF:       return zh ? "原生直通 · 零额外算力" : "Native Bit-Exact · Zero CPU";
    case OS_TIER_PCM_FAST:  return zh ? "轻载高精 PCM · 408M 极省全兼容 (8%~14% CPU)" : "Fast High-Prec PCM · 408M Eco OK (8-14% CPU)";
    case OS_TIER_PCM_ULTRA: return zh ? "64-bit 超长抽头 FDL · 65K~131K (17%~18% CPU)" : "64-bit Ultra-Long FDL · 65K-131K (17-18% CPU)";
    case OS_TIER_DSD:       return zh ? "1-bit DSD 与前瞻 EC 调制 (Native/DoP · 按算力升序)" : "1-bit DSD & Trellis EC (Native/DoP · CPU Asc)";
    default:                return zh ? "原生直通" : "Native";
    }
}

const char *os_mult_label(OsMult mult, int zh) {
    switch (mult) {
    case OS_MULT_2X:  return zh ? "2x (88.2 / 96 kHz)" : "2x (88.2 / 96 kHz)";
    case OS_MULT_4X:  return zh ? "4x (176.4 / 192 kHz)" : "4x (176.4 / 192 kHz)";
    default:          return zh ? "最高整数倍 (最高 8x / 384k)" : "Max Integer (up to 8x / 384k)";
    }
}

const char *os_headroom_label(OsHeadroomMode mode, int zh) {
    switch (mode) {
    case OS_HR_OFF:       return zh ? "关闭 (0 dB 原值)" : "Off (0 dB Raw)";
    case OS_HR_STATIC:    return zh ? "静态安全裕量 (-1.5 dB)" : "Static Headroom (-1.5 dB)";
    default:              return zh ? "动态真峰值限幅 (0 dB 无损)" : "Dynamic True-Peak (0 dB)";
    }
}

const char *os_dsd_mode_label(OsDsdMode mode, int zh) {
    switch (mode) {
    case OS_DSD_MODE_DOP: return zh ? "DoP v1.1 (ALSA 封装 · 免解绑)" : "DoP v1.1 (ALSA Encap)";
    default:              return zh ? "原生 Native DSD (默认 · 直通)" : "Native DSD (Default · Direct)";
    }
}

int os_algo_available_for_dac(OsAlgo algo, unsigned int dac_fmt_mask, int max_native_dsd_osr) {
    const OsAlgoMeta *m = os_algo_meta(algo);
    if (!m->requires_native) return 1;
    if ((dac_fmt_mask & OS_DAC_FMT_NATIVE_DSD_MASK) == 0u) return 0;
    return (max_native_dsd_osr >= m->dsd_osr) ? 1 : 0;
}

static unsigned int pick_best_native_dsd_fmt(unsigned int mask) {
    if (mask & OS_DAC_FMT_DSD_U32_BE) return OS_DAC_FMT_DSD_U32_BE;
    if (mask & OS_DAC_FMT_DSD_U32_LE) return OS_DAC_FMT_DSD_U32_LE;
    if (mask & OS_DAC_FMT_DSD_U16_BE) return OS_DAC_FMT_DSD_U16_BE;
    if (mask & OS_DAC_FMT_DSD_U16_LE) return OS_DAC_FMT_DSD_U16_LE;
    return 0u;
}

static int rate_supported(const int *rates, int n, int r) {
    for (int i = 0; i < n; i++) {
        if (rates[i] == r) return 1;
    }
    return 0;
}

static int pick_native_fallback(int src_rate, const int *rates, int n, int native_rate, int def_rate) {
    if (!rates || n <= 0) return def_rate;
    if (!native_rate || src_rate <= 0) {
        if (rate_supported(rates, n, 48000)) return 48000;
        if (rate_supported(rates, n, 44100)) return 44100;
        return rates[0];
    }
    if (rate_supported(rates, n, src_rate)) return src_rate;
    for (int i = 0; i < n; i++) {
        if (rates[i] > src_rate && (rates[i] % src_rate) == 0) return rates[i];
    }
    if (rate_supported(rates, n, 48000)) return 48000;
    if (rate_supported(rates, n, 44100)) return 44100;
    int best = rates[0], diff = abs(best - src_rate);
    for (int i = 1; i < n; i++) {
        int d = abs(rates[i] - src_rate);
        if (d < diff) { diff = d; best = rates[i]; }
    }
    return best;
}

void os_plan_target_ex(int src_rate, OsAlgo algo, OsMult mult, OsDsdMode dsd_mode,
                       const int *dac_rates, int num_dac_rates,
                       unsigned int dac_fmt_mask, int max_native_dsd_osr,
                       int sw_vol_fallback,
                       int native_rate, int default_rate,
                       OsPlan *out_plan) {
    if (!out_plan) return;
    memset(out_plan, 0, sizeof(*out_plan));
    if (default_rate < 8000) default_rate = 48000;

    if (!dac_rates || num_dac_rates <= 0 || algo == OS_ALGO_OFF) {
        int r = pick_native_fallback(src_rate, dac_rates, num_dac_rates, native_rate, default_rate);
        out_plan->target_rate = r;
        out_plan->swr_rate = r;
        out_plan->factor = 1;
        out_plan->eff_algo = OS_ALGO_OFF;
        return;
    }

    const OsAlgoMeta *m = os_algo_meta(algo);

    /* DSD path:
     * - Default (OS_DSD_MODE_NATIVE): use Native DSD (ALSA or usbdevfs Raw DSD) whenever
     *   the connected DAC advertises a matching Native DSD altset & OSR.
     * - OS_DSD_MODE_DOP: prefer DoP v1.1 for DSD64/128 (zero USB driver detach), falling
     *   back to Native DSD if DoP is unavailable or if DSD256 (requires_native) is selected.
     * - Final graceful fallback: SoXR 33-bit PCM oversampling. */
    if (m->is_dsd) {
        unsigned int nfmt = pick_best_native_dsd_fmt(dac_fmt_mask);
        int is_usbraw = ((dac_fmt_mask & OS_DAC_FMT_DSD_USBRAW) != 0u);
        int nat_ok = (nfmt != 0u && max_native_dsd_osr >= m->dsd_osr);
        int can_24_32 = (dac_fmt_mask == 0u) || ((dac_fmt_mask & (OS_DAC_FMT_S32 | OS_DAC_FMT_S24)) != 0u);
        int prefer_native = (dsd_mode != OS_DSD_MODE_DOP) || m->requires_native;

        if (prefer_native && nat_ok) {
            int bpw = (nfmt == OS_DAC_FMT_DSD_U32_BE || nfmt == OS_DAC_FMT_DSD_U32_LE) ? 32 : 16;
            out_plan->target_rate = (44100 * m->dsd_osr) / bpw;
            out_plan->swr_rate = 44100;
            out_plan->factor = m->dsd_osr;
            out_plan->is_native_dsd = 1;
            out_plan->native_dsd_fmt = nfmt | (is_usbraw ? OS_DAC_FMT_DSD_USBRAW : 0u);
            out_plan->eff_algo = algo;
            return;
        }
        if (!sw_vol_fallback && can_24_32 && !m->requires_native) {
            if (m->dsd_osr == 128 && rate_supported(dac_rates, num_dac_rates, 352800)) {
                out_plan->target_rate = 352800;
                out_plan->swr_rate = 44100;
                out_plan->factor = 128;
                out_plan->is_dop = 1;
                out_plan->eff_algo = algo;
                return;
            }
            if (rate_supported(dac_rates, num_dac_rates, 176400)) {
                out_plan->target_rate = 176400;
                out_plan->swr_rate = 44100;
                out_plan->factor = 64;
                out_plan->is_dop = 1;
                out_plan->eff_algo = m->is_trellis ? OS_ALGO_DSD64_TRELLIS : OS_ALGO_DSD64_CLANS;
                return;
            }
        }
        /* Fallback to Native DSD if DoP was requested but unavailable on this DAC */
        if (nat_ok) {
            int bpw = (nfmt == OS_DAC_FMT_DSD_U32_BE || nfmt == OS_DAC_FMT_DSD_U32_LE) ? 32 : 16;
            out_plan->target_rate = (44100 * m->dsd_osr) / bpw;
            out_plan->swr_rate = 44100;
            out_plan->factor = m->dsd_osr;
            out_plan->is_native_dsd = 1;
            out_plan->native_dsd_fmt = nfmt | (is_usbraw ? OS_DAC_FMT_DSD_USBRAW : 0u);
            out_plan->eff_algo = algo;
            return;
        }
        algo = OS_ALGO_SOXR_LIN;
    }

    int want_mult = (mult == OS_MULT_2X) ? 2 : (mult == OS_MULT_4X) ? 4 : 8;
    int base = (src_rate > 0) ? src_rate : 44100;

    for (int k = want_mult; k >= 2; k >>= 1) {
        int cand = base * k;
        if (cand <= 384000 && rate_supported(dac_rates, num_dac_rates, cand)) {
            out_plan->target_rate = cand;
            out_plan->swr_rate = base;
            out_plan->factor = k;
            out_plan->eff_algo = algo;
            return;
        }
    }

    int alt_base = ((base % 44100) == 0) ? 44100 : 48000;
    if (base <= 48000) {
        int fallback_base = (alt_base == 44100) ? 48000 : 44100;
        for (int k = want_mult; k >= 2; k >>= 1) {
            int cand = fallback_base * k;
            if (cand <= 384000 && rate_supported(dac_rates, num_dac_rates, cand)) {
                out_plan->target_rate = cand;
                out_plan->swr_rate = fallback_base;
                out_plan->factor = k;
                out_plan->eff_algo = algo;
                return;
            }
        }
    }

    int r = pick_native_fallback(src_rate, dac_rates, num_dac_rates, native_rate, default_rate);
    out_plan->target_rate = r;
    out_plan->swr_rate = r;
    out_plan->factor = 1;
    out_plan->eff_algo = OS_ALGO_OFF;
}

void os_plan_target(int src_rate, OsAlgo algo, OsMult mult,
                    const int *dac_rates, int num_dac_rates,
                    unsigned int dac_fmt_mask, int max_native_dsd_osr,
                    int sw_vol_fallback,
                    int native_rate, int default_rate,
                    OsPlan *out_plan) {
    os_plan_target_ex(src_rate, algo, mult, OS_DSD_MODE_NATIVE,
                      dac_rates, num_dac_rates, dac_fmt_mask, max_native_dsd_osr,
                      sw_vol_fallback, native_rate, default_rate, out_plan);
}

/* ---- Oversampling Instance Lifecycle ---- */

struct OsContext {
    OsAlgo       algo;
    int          factor;
    int          headroom_mode;
    unsigned int native_dsd_fmt;
    OsFdl2x     *fdl1;
    OsSoxr      *soxr;
    OsR8b       *r8b;
    OsFirStage  *stage2;   /* 2x -> 4x 63-tap high-precision HB for FDL */
    OsFirStage  *stage3;   /* 4x -> 8x 31-tap high-precision HB for FDL */
    OsDsdMod    *dsd;
    OsLimiter   *limiter;  /* Direction D #3: Dynamic Look-Ahead True-Peak ISP Limiter */
    float       *tmp1;
    int          tmp1_cap;
    float       *tmp2;
    int          tmp2_cap;
};

static int ensure_tmp1(OsContext *ctx, int frames) {
    if (frames <= ctx->tmp1_cap) return 1;
    int ncap = ctx->tmp1_cap ? ctx->tmp1_cap : 8192;
    while (ncap < frames) ncap *= 2;
    float *nb = realloc(ctx->tmp1, (size_t)ncap * 2u * sizeof(float));
    if (!nb) return 0;
    ctx->tmp1 = nb;
    ctx->tmp1_cap = ncap;
    return 1;
}

static int ensure_tmp2(OsContext *ctx, int frames) {
    if (frames <= ctx->tmp2_cap) return 1;
    int ncap = ctx->tmp2_cap ? ctx->tmp2_cap : 8192;
    while (ncap < frames) ncap *= 2;
    float *nb = realloc(ctx->tmp2, (size_t)ncap * 2u * sizeof(float));
    if (!nb) return 0;
    ctx->tmp2 = nb;
    ctx->tmp2_cap = ncap;
    return 1;
}

OsContext *os_create_ex(OsAlgo algo, int base_rate, int factor,
                        int headroom_mode, unsigned int native_dsd_fmt) {
    if (algo == OS_ALGO_OFF || factor <= 1) return NULL;
    if (base_rate < 8000) base_rate = 44100;

    OsContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->algo = algo;
    ctx->factor = factor;
    ctx->headroom_mode = headroom_mode;
    ctx->native_dsd_fmt = native_dsd_fmt;

    const OsAlgoMeta *m = os_algo_meta(algo);
    if (m->is_dsd) {
        ctx->dsd = os_dsd_create_ex(m->dsd_osr, m->is_trellis,
                                    native_dsd_fmt & OS_DAC_FMT_NATIVE_DSD_MASK);
        if (!ctx->dsd) { os_destroy(ctx); return NULL; }
        return ctx;
    }

    if (factor != 2 && factor != 4 && factor != 8) {
        free(ctx);
        return NULL;
    }

    /* Headroom mode:
     *   OS_HR_STATIC    -> static -1.5 dB gain (0.84139514)
     *   OS_HR_TRUE_PEAK -> 0 dB unity gain + 1.5 ms look-ahead True-Peak ISP Limiter
     *   OS_HR_OFF       -> 0 dB unity gain, no limiter */
    double gain = (headroom_mode == OS_HR_STATIC) ? 0.84139514 : 1.0;

    if (algo == OS_ALGO_SOXR_LIN || algo == OS_ALGO_SOXR_INT) {
        int pm = (algo == OS_ALGO_SOXR_INT) ? 1 : 0;
        ctx->soxr = os_soxr_create(factor, pm, gain);
        if (!ctx->soxr) { os_destroy(ctx); return NULL; }
    } else if (algo == OS_ALGO_R8B_LIN || algo == OS_ALGO_R8B_MIN) {
        int mp = (algo == OS_ALGO_R8B_MIN) ? 1 : 0;
        ctx->r8b = os_r8b_create(factor, mp, gain);
        if (!ctx->r8b) { os_destroy(ctx); return NULL; }
    } else if (algo == OS_ALGO_GAUSS_XLA || algo == OS_ALGO_SINC_131K) {
        int fdl_mode = (algo == OS_ALGO_SINC_131K) ? 1 : 0;
        ctx->fdl1 = os_fdl2x_create(fdl_mode, gain);
        if (!ctx->fdl1) { os_destroy(ctx); return NULL; }
        /* High-precision 63-tap & 39-tap 64-bit half-band post-stages for 4x/8x (-182 dB float32 floor) */
        if (factor >= 4) {
            ctx->stage2 = os_fir_create_hb(63, 17.5, 1.0);
            if (!ctx->stage2) { os_destroy(ctx); return NULL; }
        }
        if (factor >= 8) {
            ctx->stage3 = os_fir_create_hb(39, 15.5, 1.0);
            if (!ctx->stage3) { os_destroy(ctx); return NULL; }
        }
    } else {
        os_destroy(ctx);
        return NULL;
    }

    if (headroom_mode == OS_HR_TRUE_PEAK) {
        ctx->limiter = os_limiter_create(base_rate * factor);
        if (!ctx->limiter) { os_destroy(ctx); return NULL; }
    }
    return ctx;
}

OsContext *os_create(OsAlgo algo, int factor, int headroom_mode) {
    return os_create_ex(algo, 44100, factor, headroom_mode, 0u);
}

void os_destroy(OsContext *ctx) {
    if (!ctx) return;
    os_fdl2x_destroy(ctx->fdl1);
    os_soxr_destroy(ctx->soxr);
    os_r8b_destroy(ctx->r8b);
    os_fir_destroy(ctx->stage2);
    os_fir_destroy(ctx->stage3);
    os_dsd_destroy(ctx->dsd);
    os_limiter_destroy(ctx->limiter);
    free(ctx->tmp1);
    free(ctx->tmp2);
    free(ctx);
}

void os_reset(OsContext *ctx) {
    if (!ctx) return;
    if (ctx->fdl1) os_fdl2x_reset(ctx->fdl1);
    if (ctx->soxr) os_soxr_reset(ctx->soxr);
    if (ctx->r8b)  os_r8b_reset(ctx->r8b);
    if (ctx->stage2) os_fir_reset(ctx->stage2);
    if (ctx->stage3) os_fir_reset(ctx->stage3);
    if (ctx->dsd) os_dsd_reset(ctx->dsd);
    if (ctx->limiter) os_limiter_reset(ctx->limiter);
}

int os_max_output_frames(const OsContext *ctx, int in_frames) {
    if (!ctx) return in_frames;
    if (ctx->dsd)  return os_dsd_max_out(ctx->dsd, in_frames);
    int lim_pad = ctx->limiter ? (os_limiter_delay(ctx->limiter) + 64) : 0;
    if (ctx->soxr) return os_soxr_max_out(ctx->soxr, in_frames) + lim_pad;
    if (ctx->r8b)  return os_r8b_max_out(ctx->r8b, in_frames) + lim_pad;
    int s1 = ctx->fdl1 ? os_fdl2x_max_out(ctx->fdl1, in_frames) : (in_frames * 2 + 128);
    int mul = ctx->factor / 2;
    if (mul < 1) mul = 1;
    return s1 * mul + 256 + lim_pad;
}

static int run_post_stages(OsContext *ctx, const float *s1_out, int n2,
                           float *out_buf, int out_cap_frames) {
    if (n2 <= 0) return 0;
    if (ctx->factor == 2) {
        int n = (n2 > out_cap_frames) ? out_cap_frames : n2;
        memcpy(out_buf, s1_out, (size_t)n * 2u * sizeof(float));
        return n;
    }
    if (ctx->factor == 4) {
        if (n2 * 2 > out_cap_frames) n2 = out_cap_frames / 2;
        if (n2 <= 0) return 0;
        return os_fir_process(ctx->stage2, s1_out, n2, out_buf);
    }
    /* factor == 8: s1_out lives in tmp1, stage2 writes to tmp2 (independent buffers!) */
    if (!ensure_tmp2(ctx, n2 * 2)) return 0;
    int n4 = os_fir_process(ctx->stage2, s1_out, n2, ctx->tmp2);
    if (n4 * 2 > out_cap_frames) n4 = out_cap_frames / 2;
    if (n4 <= 0) return 0;
    return os_fir_process(ctx->stage3, ctx->tmp2, n4, out_buf);
}

int os_process(OsContext *ctx, const float *in_stereo, int in_frames,
               float *out_buf, int out_cap_frames) {
    if (!ctx || !in_stereo || in_frames <= 0 || !out_buf || out_cap_frames <= 0) return 0;

    if (ctx->dsd) {
        return os_dsd_process(ctx->dsd, in_stereo, in_frames, (int32_t *)out_buf, out_cap_frames);
    }

    int out_n = 0;
    if (ctx->soxr) {
        out_n = os_soxr_process(ctx->soxr, in_stereo, in_frames, out_buf, out_cap_frames);
    } else if (ctx->r8b) {
        out_n = os_r8b_process(ctx->r8b, in_stereo, in_frames, out_buf, out_cap_frames);
    } else if (ctx->fdl1) {
        int s1_need = os_fdl2x_max_out(ctx->fdl1, in_frames);
        if (!ensure_tmp1(ctx, s1_need)) return 0;
        int n2 = os_fdl2x_process(ctx->fdl1, in_stereo, in_frames, ctx->tmp1, ctx->tmp1_cap);
        out_n = run_post_stages(ctx, ctx->tmp1, n2, out_buf, out_cap_frames);
    }

    if (out_n > 0 && ctx->limiter) {
        out_n = os_limiter_process(ctx->limiter, out_buf, out_n);
    }
    return out_n;
}

int os_flush(OsContext *ctx, float *out_buf, int out_cap_frames) {
    if (!ctx || !out_buf || out_cap_frames <= 0) return 0;

    if (ctx->dsd) {
        return os_dsd_flush(ctx->dsd, (int32_t *)out_buf, out_cap_frames);
    }

    int out_n = 0;
    if (ctx->soxr) {
        out_n = os_soxr_flush(ctx->soxr, out_buf, out_cap_frames);
    } else if (ctx->r8b) {
        out_n = os_r8b_flush(ctx->r8b, out_buf, out_cap_frames);
    } else if (ctx->fdl1) {
        if (!ensure_tmp1(ctx, 131072)) return 0;
        int n2 = os_fdl2x_flush(ctx->fdl1, ctx->tmp1, ctx->tmp1_cap);
        out_n = run_post_stages(ctx, ctx->tmp1, n2, out_buf, out_cap_frames);
    }

    if (ctx->limiter) {
        if (out_n > 0) {
            out_n = os_limiter_process(ctx->limiter, out_buf, out_n);
        }
        int rem_cap = out_cap_frames - out_n;
        if (rem_cap > 0) {
            int fl = os_limiter_flush(ctx->limiter, out_buf + (size_t)out_n * 2u, rem_cap);
            out_n += fl;
        }
    }
    return out_n;
}
