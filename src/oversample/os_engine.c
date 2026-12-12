/*
 * Oversampling engine public facade:
 * - Static algorithm metadata catalog (tiers, precision specs, CPU/Eco requirements)
 * - Smart target rate & fallback planner (os_plan_target)
 * - Unified PCM (FIR / FFT / libsoxr 32-bit VHQ / r8brain 64-bit Double) & DoP DSD dispatcher
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

/* CpuMode mapping: 0=Default, 1=UltraLow(600M), 2=Low(816M), 3=Balanced(1.2G), 4=Perf(Max)
 * EcoMode mapping: 0=Off, 1=Light(816M·4C), 2=Balanced(600M·3C), 3=Extreme(408M·2C) */
static const OsAlgoMeta ALGO_TABLE[OS_ALGO_COUNT] = {
    {
        .id = OS_ALGO_OFF, .tier = OS_TIER_OFF, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "关闭 (原生直通)", .name_en = "Off (Bit-Exact)",
        .tier_zh = "原生直通", .tier_en = "Native",
        .short_badge = "",
        .spec_zh = "1x 无损直通 · 0 LSB 误差 · 零额外算力与功耗",
        .spec_en = "1x Bit-Exact · 0 LSB error · Zero CPU overhead",
        .desc_zh = "保持原始采样率无损直通给 USB DAC（由 DAC 自身滤波处理），适合极致续航与纯原声参考对比。",
        .desc_en = "Native sample-rate bit-exact passthrough directly to the DAC with zero CPU overhead."
    },
    /* ---- 轻量极速 FIR (全档位通用，无频率限制) ---- */
    {
        .id = OS_ALGO_HB191, .tier = OS_TIER_MID, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "191t 精锐半带 FIR", .name_en = "191t Sharp Half-Band FIR",
        .tier_zh = "轻量极速 FIR", .tier_en = "Fast FIR",
        .short_badge = "HB191",
        .spec_zh = "20kHz 0.00dB · 阻带 -114dB · 线性相位 · 全档位通用",
        .spec_en = "0.00dB @20k · -114dB SB · Linear Phase · All Tiers",
        .desc_zh = "半数抽头天然为零、100% 驻留 L1 缓存的对称半带滤镜；声音中正清晰无音染，全性能/省电档位均可零压力运行。",
        .desc_en = "L1-resident symmetric half-band FIR with crisp neutral balance; effortless across all CPU/Eco modes."
    },
    {
        .id = OS_ALGO_MP128, .tier = OS_TIER_MID, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "128t 最小相位 FIR", .name_en = "128t Minimum Phase FIR",
        .tier_zh = "轻量极速 FIR", .tier_en = "Fast FIR",
        .short_badge = "MinPh",
        .spec_zh = "零预振铃 · 阻带 -114.5dB · 瞬态紧实 · 全档位通用",
        .spec_en = "0ms pre-ringing · -114.5dB SB · Crisp transients · All Tiers",
        .desc_zh = "倒谱分解零预振铃最小相位滤镜，将所有振铃移至主脉冲之后；鼓点与拨弦起音干脆利落，风格接近 ESS/AKM 最小相位锐利档。",
        .desc_en = "Cepstral zero-pre-ringing minimum-phase filter; punchy, natural attack ideal for drums and acoustic strings."
    },
    {
        .id = OS_ALGO_APOD255, .tier = OS_TIER_MID, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "255t 消振砖墙 FIR", .name_en = "255t Apodizing Brickwall",
        .tier_zh = "轻量极速 FIR", .tier_en = "Fast FIR",
        .short_badge = "Apod",
        .spec_zh = "22.05kHz 即达 -128dB · 消除旧录音预振铃 · 全档位通用",
        .spec_en = "-128dB @22.05k Nyquist · Cleans ADC ringing · All Tiers",
        .desc_zh = "在奈奎斯特边界前即彻底截断镜像并抑制陡峭振铃，专为消除早期 CD/流行录音 ADC 残留毛刺而设，人声柔和耐听不刺耳。",
        .desc_en = "Full attenuation right at Nyquist to clear legacy CD ADC pre-ringing; smooth, fatigue-free vocals."
    },
    /* ---- 高精长抽头与 32-bit VHQ (全档位通用，无频率限制) ---- */
    {
        .id = OS_ALGO_GAUSS1023, .tier = OS_TIER_HIGH, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "1023t 高斯长窗 (FFT)", .name_en = "1023t Gaussian-Sinc (FFT)",
        .tier_zh = "高精长抽头", .tier_en = "High Long-Tap",
        .short_badge = "Gauss",
        .spec_zh = "类 HQPlayer Gauss · 阻带 -140dB · 指数零拖尾 · 全档位通用",
        .spec_en = "HQPlayer Gauss-class · -140dB SB · Exp decay · All Tiers",
        .desc_zh = "海森堡时频局部化最优高斯窗 Sinc，立体声 L+jR 单次 FFT 卷积；旁瓣呈指数级迅速衰减，音色顺滑自然、久听不累。",
        .desc_en = "Heisenberg-optimal Gaussian-windowed Sinc via stereo FFT; exponential decay yields liquid, natural timbre."
    },
    {
        .id = OS_ALGO_SOXR_LIN, .tier = OS_TIER_HIGH, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "SoXR 32-bit 线性超清", .name_en = "SoXR 32-bit VHQ Linear",
        .tier_zh = "高精长抽头", .tier_en = "High Long-Tap",
        .short_badge = "SoXR-L",
        .spec_zh = "libsoxr 32-bit VHQ · 阻带 -190dB · 95% 宽通带 · 全档位通用",
        .spec_en = "libsoxr 32-bit VHQ · -190dB SB · 95% BW · All Tiers",
        .desc_zh = "业界标杆 libsoxr 32-bit 极高精线性相位引擎，内部 64-bit 双精度运算；相位零偏移、高频空气感极佳，适合高解析器乐与大编制监听。",
        .desc_en = "Reference libsoxr 32-bit VHQ linear-phase engine (64-bit internal); pinpoint imaging and airy highs."
    },
    {
        .id = OS_ALGO_SOXR_INT, .tier = OS_TIER_HIGH, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "SoXR 32-bit 混合相位", .name_en = "SoXR 32-bit VHQ Interm",
        .tier_zh = "高精长抽头", .tier_en = "High Long-Tap",
        .short_badge = "SoXR-I",
        .spec_zh = "libsoxr 中间相位(25%) · 阻带 -190dB · 极短预振铃 · 全档位通用",
        .spec_en = "libsoxr Intermediate (25%) · -190dB SB · Low pre-ring · All Tiers",
        .desc_zh = "libsoxr 32-bit VHQ 中间相位模式，兼顾线性相位的声场规整与最小相位的瞬态爆发力，听感接近 HQPlayer 混合相位风格，杂食百搭。",
        .desc_en = "libsoxr 32-bit VHQ intermediate-phase mode balancing crisp transients with coherent soundstage."
    },
    {
        .id = OS_ALGO_DPSS16K, .tier = OS_TIER_HIGH, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "16383t DPSS 极长 Sinc", .name_en = "16383t DPSS Sinc (FFT)",
        .tier_zh = "高精长抽头", .tier_en = "High Long-Tap",
        .short_badge = "Sinc16k",
        .spec_zh = "类 PGGB/Sinc-M · 50Hz 极窄过渡带 · -190dB · 全档位通用",
        .spec_en = "PGGB/Sinc-M class · 50Hz trans · -190dB SB · All Tiers",
        .desc_zh = "65536 点重叠相加极长抽头 Sinc 重建，在 22.05kHz 前实现刀切般锐利截断；堂音残响、声场纵深与微动态密度达便携端理论极限。",
        .desc_en = "65536-pt Overlap-Add ultra-long Sinc; reference spatial depth, hall ambience, and micro-detail."
    },
    /* ---- 64-bit 旗舰引擎与 DoP DSD (PCM 无频率限制，DSD 建议 816M 档) ---- */
    {
        .id = OS_ALGO_R8B_LIN, .tier = OS_TIER_FLAGSHIP, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "r8brain 64-bit 线性双精度", .name_en = "r8brain 64-bit Linear",
        .tier_zh = "旗舰引擎与 DSD", .tier_en = "Flagship & DSD",
        .short_badge = "r8b-L",
        .spec_zh = "Voxengo 64-bit Double · 阻带 -206.9dB · 0.000dB 纹波 · 全档位通用",
        .spec_en = "Voxengo 64-bit Double · -206.9dB SB · 0dB ripple · All Tiers",
        .desc_zh = "全程 64-bit 双精度 FFT 分段卷积重采样（Infinite Wave 榜首级）；极低底噪与零通带纹波，提供极致纯净、丝滑透明的母带级 PCM 重建。",
        .desc_en = "Full 64-bit double-precision FFT resampler (206.9 dB SB); mastering-grade transparency and purity."
    },
    {
        .id = OS_ALGO_R8B_MIN, .tier = OS_TIER_FLAGSHIP, .is_dsd = 0, .dsd_osr = 0, .dop_rate = 0,
        .min_cpu_mhz = 0, .rec_cpu_mode = 0, .max_eco_mode = 3,
        .name_zh = "r8brain 64-bit 最小相位", .name_en = "r8brain 64-bit MinPhase",
        .tier_zh = "旗舰引擎与 DSD", .tier_en = "Flagship & DSD",
        .short_badge = "r8b-M",
        .spec_zh = "Voxengo 64-bit 最小相位 · 阻带 -206.9dB · 零预振铃 · 全档位通用",
        .spec_en = "Voxengo 64-bit MinPhase · -206.9dB SB · 0 pre-ring · All Tiers",
        .desc_zh = "结合 64-bit 双精度 206 dB 指标与零预振铃最小相位响应，既保留母带级超黑背景，又带来极佳的活生感、瞬态力度与饱满中频。",
        .desc_en = "64-bit double 206 dB stopband with zero pre-ringing; pitch-black background and vivid dynamics."
    },
    {
        .id = OS_ALGO_DSD64, .tier = OS_TIER_FLAGSHIP, .is_dsd = 1, .dsd_osr = 64, .dop_rate = 176400,
        .min_cpu_mhz = 816, .rec_cpu_mode = 2, .max_eco_mode = 1,
        .name_zh = "DoP DSD64 (CLANS-7)", .name_en = "DoP DSD64 (CLANS-7)",
        .tier_zh = "旗舰引擎与 DSD", .tier_en = "Flagship & DSD",
        .short_badge = "DSD64",
        .spec_zh = "2.82MHz 1-bit · 130dB SNR · 176.4k S32 DoP 直驱 · 建议 >=816M",
        .spec_en = "2.82MHz 1-bit · 130dB SNR · 176.4k S32 DoP · Rec >=816M",
        .desc_zh = "双核并行 7 阶 CLANS 调制器输出 2.82MHz 1-bit DSD64，绕过 DAC 内部 PCM 滤镜直入 DSD 通道；需 DAC 支持 DoP 且自动旁路 EQ，建议 816M 档。",
        .desc_en = "Dual-core 7th-order CLANS SDM to 2.82 MHz DoP DSD64; bypasses DAC PCM filter for analog warmth."
    },
    {
        .id = OS_ALGO_DSD128, .tier = OS_TIER_FLAGSHIP, .is_dsd = 1, .dsd_osr = 128, .dop_rate = 352800,
        .min_cpu_mhz = 816, .rec_cpu_mode = 2, .max_eco_mode = 1,
        .name_zh = "DoP DSD128 (CLANS-7)", .name_en = "DoP DSD128 (CLANS-7)",
        .tier_zh = "旗舰引擎与 DSD", .tier_en = "Flagship & DSD",
        .short_badge = "DSD128",
        .spec_zh = "5.64MHz 1-bit · 162dB SNR · 352.8k S32 DoP · 建议 >=816M",
        .spec_en = "5.64MHz 1-bit · 162dB SNR · 352.8k S32 DoP · Rec >=816M",
        .desc_zh = "掌机端迷你 HQPlayer 终极档：双核 7 阶 CLANS 输出 5.64MHz DSD128，将量化噪声推至极高超声段；需支持 352.8k DoP，建议 816M 档。",
        .desc_en = "Pocket HQPlayer extreme tier: dual-core CLANS-7 DSD128 (162 dB SNR) over 352.8k S32 DoP."
    }
};

const OsAlgoMeta *os_algo_meta(OsAlgo algo) {
    if ((int)algo < 0 || algo >= OS_ALGO_COUNT) algo = OS_ALGO_OFF;
    return &ALGO_TABLE[algo];
}

const char *os_tier_label(OsTier tier, int zh) {
    switch (tier) {
    case OS_TIER_OFF:      return zh ? "原生直通 · 零额外算力" : "Native Bit-Exact · Zero CPU";
    case OS_TIER_MID:      return zh ? "轻量极速 FIR · 全档位通用" : "Fast FIR · All Tiers";
    case OS_TIER_HIGH:     return zh ? "高精长抽头与 32-bit VHQ · 全档位通用" : "High Long-Tap & 32-bit VHQ · All Tiers";
    case OS_TIER_FLAGSHIP: return zh ? "64-bit 旗舰引擎与 DoP DSD (DSD 建议 816M)" : "64-bit Flagship & DoP DSD (DSD >=816M)";
    default:               return zh ? "原生直通" : "Native";
    }
}

const char *os_mult_label(OsMult mult, int zh) {
    switch (mult) {
    case OS_MULT_2X:  return zh ? "2x (88.2 / 96 kHz)" : "2x (88.2 / 96 kHz)";
    case OS_MULT_4X:  return zh ? "4x (176.4 / 192 kHz)" : "4x (176.4 / 192 kHz)";
    default:          return zh ? "最高整数倍 (最高 8x / 384k)" : "Max Integer (up to 8x / 384k)";
    }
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

void os_plan_target(int src_rate, OsAlgo algo, OsMult mult,
                    const int *dac_rates, int num_dac_rates,
                    unsigned int dac_fmt_mask, int sw_vol_fallback,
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
        out_plan->is_dop = 0;
        out_plan->eff_algo = OS_ALGO_OFF;
        return;
    }

    const OsAlgoMeta *m = os_algo_meta(algo);

    /* DSD / DoP path requires >=24-bit integer path, no SW volume corruption, and 176.4k/352.8k */
    if (m->is_dsd) {
        int can_24_32 = (dac_fmt_mask == 0u) || ((dac_fmt_mask & (OS_DAC_FMT_S32 | OS_DAC_FMT_S24)) != 0u);
        if (!sw_vol_fallback && can_24_32) {
            if (algo == OS_ALGO_DSD128 && rate_supported(dac_rates, num_dac_rates, 352800)) {
                out_plan->target_rate = 352800;
                out_plan->swr_rate = 44100;
                out_plan->factor = 128;
                out_plan->is_dop = 1;
                out_plan->eff_algo = OS_ALGO_DSD128;
                return;
            }
            if (rate_supported(dac_rates, num_dac_rates, 176400)) {
                out_plan->target_rate = 176400;
                out_plan->swr_rate = 44100;
                out_plan->factor = 64;
                out_plan->is_dop = 1;
                out_plan->eff_algo = OS_ALGO_DSD64;
                return;
            }
        }
        /* Graceful fallback to HB191 PCM oversampling if DAC cannot accept DoP */
        algo = OS_ALGO_HB191;
    }

    int want_mult = (mult == OS_MULT_2X) ? 2 : (mult == OS_MULT_4X) ? 4 : 8;
    int base = (src_rate > 0) ? src_rate : 44100;

    /* Try exact integer power-of-2 multiples of source rate (8 -> 4 -> 2) */
    for (int k = want_mult; k >= 2; k >>= 1) {
        int cand = base * k;
        if (cand <= 384000 && rate_supported(dac_rates, num_dac_rates, cand)) {
            out_plan->target_rate = cand;
            out_plan->swr_rate = base;
            out_plan->factor = k;
            out_plan->is_dop = 0;
            out_plan->eff_algo = algo;
            return;
        }
    }

    /* If source rate is unsupported (e.g. 44.1k on a 48k-only DAC), rebase to 48k then oversample */
    if (!rate_supported(dac_rates, num_dac_rates, base) && rate_supported(dac_rates, num_dac_rates, 48000)) {
        for (int k = want_mult; k >= 2; k >>= 1) {
            int cand = 48000 * k;
            if (cand <= 384000 && rate_supported(dac_rates, num_dac_rates, cand)) {
                out_plan->target_rate = cand;
                out_plan->swr_rate = 48000;
                out_plan->factor = k;
                out_plan->is_dop = 0;
                out_plan->eff_algo = algo;
                return;
            }
        }
    }

    /* Source already at or above DAC's highest matching rate -> clean 1x native */
    int r = pick_native_fallback(src_rate, dac_rates, num_dac_rates, native_rate, default_rate);
    out_plan->target_rate = r;
    out_plan->swr_rate = r;
    out_plan->factor = 1;
    out_plan->is_dop = 0;
    out_plan->eff_algo = OS_ALGO_OFF;
}

typedef enum {
    OS_BE_FIR   = 0,
    OS_BE_FFT   = 1,
    OS_BE_SOXR  = 2,
    OS_BE_R8B   = 3,
    OS_BE_DSD   = 4
} OsBackendKind;

struct OsContext {
    OsAlgo        algo;
    OsBackendKind kind;
    int           factor;

    OsFirStage   *s1_fir;
    OsFft2x      *s1_fft;
    OsFirStage   *s2_hb;
    OsFirStage   *s3_hb;
    OsSoxr       *soxr;
    OsR8b        *r8b;
    OsDsdMod     *dsd;

    float        *tmp1;
    int           tmp1_cap;
    float        *tmp2;
    int           tmp2_cap;
};

static int ensure_tmp1(OsContext *ctx, int frames) {
    if (frames <= ctx->tmp1_cap) return 1;
    int ncap = ctx->tmp1_cap ? ctx->tmp1_cap : 4096;
    while (ncap < frames) ncap *= 2;
    float *t1 = realloc(ctx->tmp1, (size_t)ncap * 2u * sizeof(float));
    if (!t1) return 0;
    ctx->tmp1 = t1;
    ctx->tmp1_cap = ncap;
    return 1;
}

static int ensure_tmp2(OsContext *ctx, int frames) {
    if (frames <= ctx->tmp2_cap) return 1;
    int ncap = ctx->tmp2_cap ? ctx->tmp2_cap : 4096;
    while (ncap < frames) ncap *= 2;
    float *t2 = realloc(ctx->tmp2, (size_t)ncap * 2u * sizeof(float));
    if (!t2) return 0;
    ctx->tmp2 = t2;
    ctx->tmp2_cap = ncap;
    return 1;
}

OsContext *os_create(OsAlgo algo, int factor, int isp_headroom) {
    if (algo == OS_ALGO_OFF || factor <= 1) return NULL;
    OsContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    ctx->algo = algo;
    ctx->factor = factor;
    const OsAlgoMeta *m = os_algo_meta(algo);

    if (m->is_dsd) {
        ctx->kind = OS_BE_DSD;
        ctx->dsd = os_dsd_create(m->dsd_osr);
        if (!ctx->dsd) { os_destroy(ctx); return NULL; }
        return ctx;
    }

    /* Fold optional -1.5 dB ISP headroom directly into engine gain */
    double s1_gain = isp_headroom ? 0.841395141645195 : 1.0;

    if (algo == OS_ALGO_SOXR_LIN || algo == OS_ALGO_SOXR_INT) {
        ctx->kind = OS_BE_SOXR;
        ctx->soxr = os_soxr_create(factor, (algo == OS_ALGO_SOXR_INT) ? 1 : 0, s1_gain);
        if (!ctx->soxr) { os_destroy(ctx); return NULL; }
        return ctx;
    }

    if (algo == OS_ALGO_R8B_LIN || algo == OS_ALGO_R8B_MIN) {
        ctx->kind = OS_BE_R8B;
        ctx->r8b = os_r8b_create(factor, (algo == OS_ALGO_R8B_MIN) ? 1 : 0, s1_gain);
        if (!ctx->r8b) { os_destroy(ctx); return NULL; }
        return ctx;
    }

    if (algo == OS_ALGO_HB191) {
        ctx->kind = OS_BE_FIR;
        ctx->s1_fir = os_fir_create_hb(191, 11.5, s1_gain);
    } else if (algo == OS_ALGO_MP128) {
        ctx->kind = OS_BE_FIR;
        ctx->s1_fir = os_fir_create_minphase2x(128, 0.242, 11.5, s1_gain);
    } else if (algo == OS_ALGO_APOD255) {
        ctx->kind = OS_BE_FIR;
        ctx->s1_fir = os_fir_create_sym2x(255, 0.233, 12.5, s1_gain);
    } else if (algo == OS_ALGO_GAUSS1023) {
        ctx->kind = OS_BE_FFT;
        double *h = calloc(1023, sizeof(double));
        if (h) {
            os_design_lp_gauss(h, 1023, 0.245, 0.24, 2.0 * s1_gain);
            ctx->s1_fft = os_fft2x_create(h, 1023, 1024);
            free(h);
        }
    } else if (algo == OS_ALGO_DPSS16K) {
        ctx->kind = OS_BE_FFT;
        double *h = calloc(16383, sizeof(double));
        if (h) {
            /* Kaiser beta=16.0 is the analytical DPSS/Slepian 0th-order approximation (-190 dB) */
            os_design_lp_kaiser(h, 16383, 0.2495, 16.0, 2.0 * s1_gain);
            ctx->s1_fft = os_fft2x_create(h, 16383, 16384);
            free(h);
        }
    }

    if ((ctx->kind == OS_BE_FIR && !ctx->s1_fir) || (ctx->kind == OS_BE_FFT && !ctx->s1_fft)) {
        os_destroy(ctx);
        return NULL;
    }

    if (factor >= 4) {
        ctx->s2_hb = os_fir_create_hb(23, 12.0, 1.0);
        if (!ctx->s2_hb) { os_destroy(ctx); return NULL; }
    }
    if (factor >= 8) {
        ctx->s3_hb = os_fir_create_hb(15, 9.5, 1.0);
        if (!ctx->s3_hb) { os_destroy(ctx); return NULL; }
    }
    return ctx;
}

void os_destroy(OsContext *ctx) {
    if (!ctx) return;
    os_fir_destroy(ctx->s1_fir);
    os_fft2x_destroy(ctx->s1_fft);
    os_fir_destroy(ctx->s2_hb);
    os_fir_destroy(ctx->s3_hb);
    os_soxr_destroy(ctx->soxr);
    os_r8b_destroy(ctx->r8b);
    os_dsd_destroy(ctx->dsd);
    free(ctx->tmp1);
    free(ctx->tmp2);
    free(ctx);
}

void os_reset(OsContext *ctx) {
    if (!ctx) return;
    os_fir_reset(ctx->s1_fir);
    os_fft2x_reset(ctx->s1_fft);
    os_fir_reset(ctx->s2_hb);
    os_fir_reset(ctx->s3_hb);
    os_soxr_reset(ctx->soxr);
    os_r8b_reset(ctx->r8b);
    os_dsd_reset(ctx->dsd);
}

int os_max_output_frames(const OsContext *ctx, int in_frames) {
    if (!ctx) return in_frames;
    if (ctx->kind == OS_BE_DSD)  return os_dsd_max_out(ctx->dsd, in_frames);
    if (ctx->kind == OS_BE_SOXR) return os_soxr_max_out(ctx->soxr, in_frames);
    if (ctx->kind == OS_BE_R8B)  return os_r8b_max_out(ctx->r8b, in_frames);
    int n2 = (ctx->kind == OS_BE_FFT) ? os_fft2x_max_out(ctx->s1_fft, in_frames) : (in_frames * 2);
    if (ctx->factor >= 8) return n2 * 4 + 64;
    if (ctx->factor >= 4) return n2 * 2 + 64;
    return n2 + 64;
}

static int run_post_stages(OsContext *ctx, const float *s1_out, int n2, float *out_buf, int out_cap) {
    if (n2 <= 0) return 0;
    if (ctx->factor <= 2) {
        int cp = (n2 < out_cap) ? n2 : out_cap;
        if (s1_out != out_buf) memcpy(out_buf, s1_out, (size_t)cp * 2u * sizeof(float));
        return cp;
    }
    if (ctx->factor == 4) {
        int want = n2 * 2;
        if (want > out_cap) n2 = out_cap / 2;
        return os_fir_process(ctx->s2_hb, s1_out, n2, out_buf);
    }
    /* factor == 8: ONLY resize tmp2 so s1_out (pointing into tmp1) is NEVER invalidated! */
    if (!ensure_tmp2(ctx, n2 * 2)) return 0;
    int n4 = os_fir_process(ctx->s2_hb, s1_out, n2, ctx->tmp2);
    if (n4 * 2 > out_cap) n4 = out_cap / 2;
    return os_fir_process(ctx->s3_hb, ctx->tmp2, n4, out_buf);
}

int os_process(OsContext *ctx, const float *in_stereo, int in_frames,
               float *out_buf, int out_cap_frames) {
    if (!ctx || !in_stereo || in_frames <= 0 || !out_buf || out_cap_frames <= 0) return 0;
    if (ctx->kind == OS_BE_DSD) {
        return os_dsd_process(ctx->dsd, in_stereo, in_frames, (int32_t *)out_buf, out_cap_frames);
    }
    if (ctx->kind == OS_BE_SOXR) {
        return os_soxr_process(ctx->soxr, in_stereo, in_frames, out_buf, out_cap_frames);
    }
    if (ctx->kind == OS_BE_R8B) {
        return os_r8b_process(ctx->r8b, in_stereo, in_frames, out_buf, out_cap_frames);
    }

    int max_n2 = (ctx->kind == OS_BE_FFT) ? os_fft2x_max_out(ctx->s1_fft, in_frames) : (in_frames * 2);
    float *s1_dst = (ctx->factor <= 2) ? out_buf : NULL;
    int s1_cap = (ctx->factor <= 2) ? out_cap_frames : max_n2;
    if (!s1_dst) {
        if (!ensure_tmp1(ctx, max_n2)) return 0;
        s1_dst = ctx->tmp1;
    }

    int n2 = (ctx->kind == OS_BE_FFT)
                 ? os_fft2x_process(ctx->s1_fft, in_stereo, in_frames, s1_dst, s1_cap)
                 : os_fir_process(ctx->s1_fir, in_stereo, in_frames, s1_dst);
    return run_post_stages(ctx, s1_dst, n2, out_buf, out_cap_frames);
}

int os_flush(OsContext *ctx, float *out_buf, int out_cap_frames) {
    if (!ctx || !out_buf || out_cap_frames <= 0) return 0;
    if (ctx->kind == OS_BE_DSD) {
        return os_dsd_flush(ctx->dsd, (int32_t *)out_buf, out_cap_frames);
    }
    if (ctx->kind == OS_BE_SOXR) {
        return os_soxr_flush(ctx->soxr, out_buf, out_cap_frames);
    }
    if (ctx->kind == OS_BE_R8B) {
        return os_r8b_flush(ctx->r8b, out_buf, out_cap_frames);
    }
    if (ctx->kind == OS_BE_FFT) {
        int max_n2 = os_fft2x_max_out(ctx->s1_fft, 0);
        float *s1_dst = (ctx->factor <= 2) ? out_buf : NULL;
        int s1_cap = (ctx->factor <= 2) ? out_cap_frames : max_n2;
        if (!s1_dst) {
            if (!ensure_tmp1(ctx, max_n2)) return 0;
            s1_dst = ctx->tmp1;
        }
        int n2 = os_fft2x_flush(ctx->s1_fft, s1_dst, s1_cap);
        return run_post_stages(ctx, s1_dst, n2, out_buf, out_cap_frames);
    }
    /* Time-domain FIR flush: feed group delay zeros */
    int d = os_fir_delay_in(ctx->s1_fir) + 8;
    if (d > 256) d = 256;
    float zeros[256 * 2];
    memset(zeros, 0, (size_t)d * 2u * sizeof(float));
    int n = os_process(ctx, zeros, d, out_buf, out_cap_frames);
    os_reset(ctx);
    return n;
}
