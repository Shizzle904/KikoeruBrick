/*
 * Decoupled SoC Oversampling & High-Precision Audio DSP Engine
 * Pure C/C++ module — zero coupling to SDL, UI, ALSA, or platform layers.
 *
 * Includes:
 * - Direction A: SoXR 33-bit (99% BW), r8brain 64-bit 218 dB (0.5% steep),
 *                65K 64-bit FDL Poly-Sinc-Gauss-XLA (Apodizing),
 *                131K 64-bit FDL Sinc-L / WTA
 * - Direction B: CLANS-7 & 3-Step 8-Path Trellis Look-Ahead EC SDM,
 *                DoP v1.1 (DSD64/128) & Native DSD (DSD64/128/256)
 * - Direction C: Psychoacoustic Noise-Shaped Dither (os_dither.h)
 * - Direction D (#3): Dynamic Look-Ahead True-Peak ISP Limiter (0 dB lossless loudness)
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

typedef enum {
    OS_ALGO_OFF = 0,          /* 关闭 (原生直通) */
    /* Ordered strictly by measured Trimui Brick (A133P) CPU cost (low -> high) */
    OS_ALGO_SOXR_LIN,         /* #1  8.0% CPU | SoXR 33-bit 线性超清 (99% BW) */
    OS_ALGO_R8B_MIN,          /* #2  8.9% CPU | r8brain 64-bit 218dB 最小相位 */
    OS_ALGO_R8B_LIN,          /* #3  8.9% CPU | r8brain 64-bit 218dB 线性 */
    OS_ALGO_SOXR_INT,         /* #4 14.3% CPU | SoXR 33-bit 混合相位 (25%) */
    OS_ALGO_SINC_131K,        /* #5 17.3% CPU | 131K 64-bit 极长 Sinc (WTA 级) */
    OS_ALGO_GAUSS_XLA,        /* #6 17.7% CPU | 65K 64-bit 高斯消振 (Gauss-XLA) */
    /* High-Precision 1-bit DSD Engines (auto Native DSD -> DoP fallback) */
    OS_ALGO_DSD64_CLANS,      /* #7 27.5% CPU | DSD64 (CLANS-7 经典) */
    OS_ALGO_DSD64_TRELLIS,    /* #8 33.8% CPU | DSD64 (Trellis-4 前瞻 EC) */
    OS_ALGO_DSD128_CLANS,     /* #9 45.9% CPU | DSD128 (CLANS-7 经典) */
    OS_ALGO_DSD128_TRELLIS,   /* #10 58.4% CPU | DSD128 (Trellis-4 前瞻 EC) */
    OS_ALGO_DSD256_CLANS,     /* #11 83.2% CPU | Native DSD256 (CLANS-7, 动态解锁) */
    OS_ALGO_COUNT
} OsAlgo;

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

typedef enum {
    OS_TIER_OFF = 0,          /* 原生直通 */
    OS_TIER_PCM_FAST = 1,     /* 极速高精 PCM */
    OS_TIER_PCM_ULTRA = 2,    /* 64-bit 超长抽头与母带级 PCM */
    OS_TIER_DSD = 3,          /* 1-bit DSD 与前瞻 EC 调制 */
    OS_TIER_COUNT = 4
} OsTier;

typedef struct {
    OsAlgo      id;
    OsTier      tier;
    int         is_dsd;
    int         dsd_osr;           /* 64 / 128 / 256 for DSD, 0 for PCM */
    int         is_trellis;        /* 1 = 3-step 8-path Trellis Look-Ahead EC SDM */
    int         requires_native;   /* 1 = requires Native DSD (DSD256) */
    int         dop_rate;          /* 176400 / 352800 for DoP, 0 if Native-only or PCM */
    int         min_cpu_mhz;       /* Measured safe minimum MHz (0 = unrestricted) */
    int         rec_cpu_mode;      /* CpuMode enum: 0=Def, 1=600M, 2=816M, 3=1.2G, 4=Perf */
    int         max_eco_mode;      /* Max safe EcoMode: 0=Off, 1=816M, 2=600M, 3=408M */
    const char *name_zh;
    const char *name_en;
    const char *tier_zh;
    const char *tier_en;
    const char *short_badge;
    const char *spec_zh;
    const char *spec_en;
    const char *desc_zh;
    const char *desc_en;
} OsAlgoMeta;

typedef struct {
    int          target_rate;    /* ALSA hardware rate to open (Hz) */
    int          swr_rate;       /* Base rate fed into oversampler (Hz) */
    int          factor;         /* Multiplier (1,2,4,8 for PCM; 64/128/256 for DSD) */
    int          is_dop;         /* 1 = DoP v1.1 S32_LE pairs */
    int          is_native_dsd;  /* 1 = Direct ALSA Native DSD (DSD_U32_BE/LE etc.) */
    unsigned int native_dsd_fmt; /* Selected OS_DAC_FMT_DSD_* bit when is_native_dsd==1 */
    OsAlgo       eff_algo;       /* Effective algorithm (after capability fallback) */
} OsPlan;

typedef struct OsContext OsContext;

/* Metadata & planning (pure functions, safe from any thread) */
const OsAlgoMeta *os_algo_meta(OsAlgo algo);
const char       *os_tier_label(OsTier tier, int zh);
const char       *os_mult_label(OsMult mult, int zh);
const char       *os_headroom_label(OsHeadroomMode mode, int zh);
const char       *os_dsd_mode_label(OsDsdMode mode, int zh);

/* Check if an algorithm should be visible/enabled for the connected DAC */
int               os_algo_available_for_dac(OsAlgo algo, unsigned int dac_fmt_mask,
                                            int max_native_dsd_osr);

void              os_plan_target_ex(int src_rate, OsAlgo algo, OsMult mult, OsDsdMode dsd_mode,
                                    const int *dac_rates, int num_dac_rates,
                                    unsigned int dac_fmt_mask, int max_native_dsd_osr,
                                    int sw_vol_fallback,
                                    int native_rate, int default_rate,
                                    OsPlan *out_plan);

void              os_plan_target(int src_rate, OsAlgo algo, OsMult mult,
                                 const int *dac_rates, int num_dac_rates,
                                 unsigned int dac_fmt_mask, int max_native_dsd_osr,
                                 int sw_vol_fallback,
                                 int native_rate, int default_rate,
                                 OsPlan *out_plan);

/* Instance lifecycle (owned by decoder thread) */
OsContext *os_create_ex(OsAlgo algo, int base_rate, int factor,
                        int headroom_mode, unsigned int native_dsd_fmt);
OsContext *os_create(OsAlgo algo, int factor, int headroom_mode);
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
