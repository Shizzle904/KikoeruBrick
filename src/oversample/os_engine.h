/*
 * Decoupled HQPlayer-Style Two-Stage SoC Oversampling & High-Precision DSP Engine
 * Pure C/C++ module — zero coupling to SDL, UI, ALSA, or platform layers.
 *
 * Architecture:
 *   Stage 1 (OsFilter)  : Pre-filter shaping audible 0~22 kHz character
 *                         - 5 Distinct Character/Analog Styles (NOS-ZOH, Wadia Spline,
 *                           6th-Order Bessel IIR, 31t Short-MP, 127t Soft-HF Apodizing)
 *                         - 6 High-Precision Reference Filters (SoXR 33-bit L/I,
 *                           r8brain 64-bit 218 dB M/L, 65K Gauss-XLA FDL, 131K Sinc-L FDL)
 *                         - DSD Direct Lightweight Bypass (built-in 191t HB, DSD-only)
 *   Stage 2 (OsOutMode) : Output Engine / Modulator
 *                         - Bit-Exact Off (100% DSP bypass, 0 LSB)
 *                         - PCM Oversampling (2x / 4x / up to 8x 384 kHz + True-Peak ISP Limiter)
 *                         - 1-bit DSD64 / DSD128 / Native DSD256 (CLANS-7 & Trellis-4 Look-Ahead EC,
 *                           auto Native DSD via ALSA / usbdevfs Raw DSD or DoP v1.1)
 */
#ifndef OS_ENGINE_H
#define OS_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Bitmask bits for DAC format capabilities (PCM + Native DSD) */
#define OS_DAC_FMT_S16          (1u << 0)
#define OS_DAC_FMT_S24          (1u << 1)
#define OS_DAC_FMT_S32          (1u << 2)
#define OS_DAC_FMT_DSD_U32_BE   (1u << 3)
#define OS_DAC_FMT_DSD_U32_LE   (1u << 4)
#define OS_DAC_FMT_DSD_U16_BE   (1u << 5)
#define OS_DAC_FMT_DSD_U16_LE   (1u << 6)
#define OS_DAC_FMT_DSD_U8       (1u << 7)
#define OS_DAC_FMT_DSD_USBRAW   (1u << 8) /* UAC2 FORMAT_TYPE_I_RAW_DATA via usbdevfs */
#define OS_DAC_FMT_NATIVE_DSD_MASK \
    (OS_DAC_FMT_DSD_U32_BE | OS_DAC_FMT_DSD_U32_LE | OS_DAC_FMT_DSD_U16_BE | OS_DAC_FMT_DSD_U16_LE)

/* ---- Stage 2: Output Engine / Modulator ---- */
typedef enum {
    OS_OUT_OFF = 0,          /* 关闭 (原生直通 · 100% 绕过 DSP · 0 LSB) */
    OS_OUT_PCM,              /* PCM 高倍超采样 (2x / 4x / 最高 8x) */
    OS_OUT_DSD64_CLANS,      /* DSD64 (CLANS-7 · 2.82 MHz) */
    OS_OUT_DSD64_TRELLIS,    /* DSD64 (Trellis-4 前瞻 EC · 2.82 MHz) */
    OS_OUT_DSD128_CLANS,     /* DSD128 (CLANS-7 · 5.64 MHz) */
    OS_OUT_DSD128_TRELLIS,   /* DSD128 (Trellis-4 前瞻 EC · 5.64 MHz) */
    OS_OUT_DSD256_CLANS,     /* Native DSD256 (CLANS-7 · 11.29 MHz · 动态解锁) */
    OS_OUT_COUNT
} OsOutMode;

/* ---- Stage 1: Pre-Filter / Reconstruction Character ---- */
typedef enum {
    /* Character & Analog Styles (immediately audible differences) */
    OS_FLT_NOS_ZOH = 0,      /* NOS 零阶模拟 (R2R NOS) */
    OS_FLT_WADIA_SPLINE,     /* Wadia 时域样条 (Catmull-Rom) */
    OS_FLT_BESSEL_IIR,       /* 模拟贝塞尔 IIR (6 阶模拟原型) */
    OS_FLT_SHORT_MP,         /* 超短瞬态最小相位 (31t 零预振) */
    OS_FLT_SOFT_HF,          /* PGGB 柔和高频切趾 (127t 消振) */
    /* High-Precision Transparent Reference Filters */
    OS_FLT_SOXR_LIN,         /* SoXR 33-bit 线性超清 (默认透明) */
    OS_FLT_R8B_MIN,          /* r8brain 64-bit 218dB 最小相位 */
    OS_FLT_R8B_LIN,          /* r8brain 64-bit 218dB 线性 */
    OS_FLT_SOXR_INT,         /* SoXR 33-bit 混合相位 (25%) */
    OS_FLT_GAUSS_XLA,        /* 65K 64-bit 高斯消振 (Gauss-XLA) */
    OS_FLT_SINC_131K,        /* 131K 64-bit 极长 Sinc (WTA 级) */
    /* DSD-Only Bypass (uses built-in lightweight 191t HB) */
    OS_FLT_DSD_DIRECT,       /* DSD 轻量直连 (绕过重前置 · 最省电) */
    OS_FLT_COUNT
} OsFilter;

typedef enum {
    OS_FGRP_CHAR = 0,        /* 鲜明风格组 · 一耳可区分 */
    OS_FGRP_REF = 1,         /* 高精度透明基准组 */
    OS_FGRP_DSD_BYPASS = 2,  /* DSD 轻量直连 (仅 DSD 模式) */
    OS_FGRP_COUNT = 3
} OsFilterGroup;

typedef enum {
    OS_MULT_2X = 0,
    OS_MULT_4X = 1,
    OS_MULT_MAX = 2,
    OS_MULT_COUNT = 3
} OsMult;

typedef enum {
    OS_HR_OFF = 0,            /* 关闭 (0 dB 原值) */
    OS_HR_STATIC = 1,         /* 静态安全裕量 (-1.5 dB) */
    OS_HR_TRUE_PEAK = 2,      /* 动态真峰值前瞻限幅 (0 dB 无损响度) */
    OS_HR_COUNT = 3
} OsHeadroomMode;

typedef enum {
    OS_DSD_MODE_NATIVE = 0,   /* 原生 Native DSD 优先 (默认 · ALSA / USB 直通) */
    OS_DSD_MODE_DOP    = 1,   /* DoP v1.1 (DSD64/128 · 免驱动切换) */
    OS_DSD_MODE_COUNT  = 2
} OsDsdMode;

typedef struct {
    OsOutMode   id;
    int         is_dsd;
    int         dsd_osr;           /* 64 / 128 / 256 for DSD, 0 for PCM/Off */
    int         is_trellis;        /* 1 = 2-step 4-path Trellis Look-Ahead EC SDM */
    int         requires_native;   /* 1 = requires Native DSD (DSD256) */
    int         base_cpu_pct;      /* Measured baseline CPU% @ 2.0 GHz */
    int         min_cpu_mhz;       /* Base safe minimum MHz (0 = unrestricted) */
    int         rec_cpu_mode;      /* CpuMode: 0=Def, 1=600M, 2=816M, 3=1.2G, 4=Perf */
    int         max_eco_mode;      /* Max safe EcoMode: 0=Off, 1=816M, 2=600M, 3=408M */
    const char *name_zh;
    const char *name_en;
    const char *short_badge;
    const char *spec_zh;
    const char *spec_en;
    const char *desc_zh;
    const char *desc_en;
} OsOutMeta;

typedef struct {
    OsFilter      id;
    OsFilterGroup group;
    int           dsd_only;        /* 1 = only offered when output engine is DSD */
    int           stage1_dsd_mult; /* Stage-1 output mult when feeding DSD (1, 2, or 4) */
    double        dsd_extra_gain;  /* Anti-overload scaling into SDM (1.0 = normal, <1.0 = safe margin) */
    int           cpu_pct;         /* Measured/estimated CPU% @ 2.0 GHz */
    int           min_cpu_mhz;     /* Base safe minimum MHz for PCM mode (0 = 408M Eco OK) */
    int           rec_cpu_mode;
    int           max_eco_mode;
    const char   *name_zh;
    const char   *name_en;
    const char   *short_badge;
    const char   *spec_zh;         /* Concise objective characteristics */
    const char   *spec_en;
    const char   *desc_zh;         /* Concise objective + listening impression */
    const char   *desc_en;
} OsFilterMeta;

typedef struct {
    int          target_rate;      /* ALSA hardware rate to open (Hz) */
    int          swr_rate;         /* Base rate fed into oversampler (Hz) */
    int          factor;           /* Multiplier (1,2,4,8 for PCM; 64/128/256 for DSD) */
    int          is_dop;           /* 1 = DoP v1.1 S32_LE pairs */
    int          is_native_dsd;    /* 1 = Direct ALSA/USB Native DSD */
    unsigned int native_dsd_fmt;   /* Selected OS_DAC_FMT_DSD_* bit when is_native_dsd==1 */
    OsOutMode    eff_out;          /* Effective output engine after capability fallback */
    OsFilter     eff_filter;       /* Effective pre-filter after mode normalization */
} OsPlan;

typedef struct OsContext OsContext;

/* Metadata & labels (pure functions, safe from any thread) */
const OsOutMeta    *os_out_meta(OsOutMode mode);
const OsFilterMeta *os_filter_meta(OsFilter filter);
const char         *os_filter_group_label(OsFilterGroup grp, int zh);
const char         *os_mult_label(OsMult mult, int zh);
const char         *os_headroom_label(OsHeadroomMode mode, int zh);
const char         *os_dsd_mode_label(OsDsdMode mode, int zh);

/* Check DAC / mode compatibility */
int  os_out_available_for_dac(OsOutMode mode, unsigned int dac_fmt_mask, int max_native_dsd_osr);
int  os_filter_available_for_out(OsFilter filter, OsOutMode out_mode);
OsFilter os_normalize_filter_for_out(OsFilter filter, OsOutMode out_mode);

/* Combined power requirement & short display badge for any (OsOutMode, OsFilter) pair */
void os_combo_power_req(OsOutMode out_mode, OsFilter filter,
                        int *out_min_mhz, int *out_rec_cpu_mode, int *out_max_eco_mode);
void os_combo_badge(OsOutMode out_mode, OsFilter filter, char *buf, size_t sz);

/* Lossless migration from legacy v1.2.0 OsAlgo integer (0..11) */
void os_migrate_legacy_algo(int legacy_algo, OsOutMode *out_mode, OsFilter *out_filter);

/* Target planner (v2 decoupled) */
void os_plan_target_v2(int src_rate, OsOutMode out_mode, OsFilter filter,
                       OsMult mult, OsDsdMode dsd_mode,
                       const int *dac_rates, int num_dac_rates,
                       unsigned int dac_fmt_mask, int max_native_dsd_osr,
                       int sw_vol_fallback,
                       int native_rate, int default_rate,
                       OsPlan *out_plan);

/* Instance lifecycle (owned by decoder thread) */
OsContext *os_create_v2(OsOutMode out_mode, OsFilter filter, int base_rate, int factor,
                        int headroom_mode, unsigned int native_dsd_fmt);
void       os_destroy(OsContext *ctx);
void       os_reset(OsContext *ctx);
int        os_max_output_frames(const OsContext *ctx, int in_frames);
int        os_process(OsContext *ctx, const float *in_stereo, int in_frames,
                      float *out_buf, int out_cap_frames);
int        os_flush(OsContext *ctx, float *out_buf, int out_cap_frames);

/* Helpers: fill silence frames in valid DoP v1.1 or Native DSD idle pattern (0x69) */
void       os_fill_dop_silence(int32_t *dst_stereo, int frames, uint8_t *marker_state);
void       os_fill_native_dsd_silence(void *dst_stereo, int frames, int bytes_per_frame);

#ifdef __cplusplus
}
#endif

#endif /* OS_ENGINE_H */
