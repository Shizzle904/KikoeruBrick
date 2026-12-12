/*
 * Decoupled SoC Oversampling & DSD Sigma-Delta Modulation Engine for SonataBrick.
 * Pure C ABI, zero SDL/UI/platform dependencies.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OS_ALGO_OFF       = 0,  /* Native Bit-Exact (1x) */
    /* Eco & Mid-Compute Sweet Spot (408M - 600M) */
    OS_ALGO_HB191     = 1,  /* 191-tap Sharp Half-Band FIR (-114 dB) */
    OS_ALGO_MP128     = 2,  /* 128-tap Minimum Phase FIR (0 pre-ringing) */
    OS_ALGO_APOD255   = 3,  /* 255-tap Apodizing Brickwall (-128 dB @ Nyquist) */
    /* High-Compute Long-Tap & 32-bit VHQ (816M - 1.2G) */
    OS_ALGO_GAUSS1023 = 4,  /* 1023-tap Gaussian-Sinc FFT */
    OS_ALGO_SOXR_LIN  = 5,  /* libsoxr 32-bit VHQ Linear Phase (-190 dB) */
    OS_ALGO_SOXR_INT  = 6,  /* libsoxr 32-bit VHQ Intermediate Phase (-190 dB) */
    OS_ALGO_DPSS16K   = 7,  /* 16383-tap DPSS/Slepian Sinc FFT (-190 dB) */
    /* Flagship 64-bit Double & DSD Direct (1.2G - 2.0G) */
    OS_ALGO_R8B_LIN   = 8,  /* r8brain-free-src 64-bit Double Linear (206 dB) */
    OS_ALGO_R8B_MIN   = 9,  /* r8brain-free-src 64-bit Double MinPhase (206 dB) */
    OS_ALGO_DSD64     = 10, /* PCM -> DoP DSD64 (7th-order CLANS-7, dual-core) */
    OS_ALGO_DSD128    = 11, /* PCM -> DoP DSD128 (7th-order CLANS-7, dual-core) */
    OS_ALGO_COUNT     = 12
} OsAlgo;

typedef enum {
    OS_MULT_2X    = 0, /* 2x (88.2 / 96 kHz) */
    OS_MULT_4X    = 1, /* 4x (176.4 / 192 kHz) */
    OS_MULT_MAX   = 2, /* Up to 8x (352.8 / 384 kHz) capped by DAC */
    OS_MULT_COUNT = 3
} OsMult;

typedef enum {
    OS_TIER_OFF      = 0, /* Native Bit-Exact */
    OS_TIER_MID      = 1, /* Eco & Mid-Compute Sweet Spot (408M - 600M) */
    OS_TIER_HIGH     = 2, /* High-Compute Long-Tap & 32-bit VHQ (816M - 1.2G) */
    OS_TIER_FLAGSHIP = 3, /* Flagship 64-bit Double & DSD Direct (1.2G - 2.0G) */
    OS_TIER_COUNT    = 4
} OsTier;

typedef struct {
    OsAlgo      id;
    OsTier      tier;
    int         is_dsd;
    int         dsd_osr;        /* 64 or 128 for DSD, 0 for PCM */
    int         dop_rate;       /* 176400 or 352800 for DoP, 0 for PCM */
    int         min_cpu_mhz;    /* Minimum recommended bright-screen CPU clock */
    int         rec_cpu_mode;   /* Maps to CpuMode: 0=Def, 1=600M, 2=816M, 3=1.2G, 4=Perf */
    int         max_eco_mode;   /* Maps to EcoMode: 0=Off, 1=Light(816M·4C), 2=Bal(600M·3C), 3=Ext(408M·2C) */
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
    int target_rate;   /* Hardware output rate (e.g. 176400 / 352800 / 384000) */
    int swr_rate;      /* Rate fed by FFmpeg swresample into oversampler (base rate) */
    int factor;        /* Oversampling multiplier (1, 2, 4, 8 for PCM; 64/128 for DSD) */
    int is_dop;        /* 1 = output buffer carries packed DoP v1.1 S32_LE pairs */
    OsAlgo eff_algo;   /* Effective algorithm (may fall back to OFF if DAC lacks capability) */
} OsPlan;

typedef struct OsContext OsContext;

/* Metadata & planning (pure functions, safe from any thread) */
const OsAlgoMeta *os_algo_meta(OsAlgo algo);
const char       *os_tier_label(OsTier tier, int zh);
const char       *os_mult_label(OsMult mult, int zh);
void              os_plan_target(int src_rate, OsAlgo algo, OsMult mult,
                                 const int *dac_rates, int num_dac_rates,
                                 unsigned int dac_fmt_mask, int sw_vol_fallback,
                                 int native_rate, int default_rate,
                                 OsPlan *out_plan);

/* Instance lifecycle (owned by decoder thread) */
OsContext *os_create(OsAlgo algo, int factor, int isp_headroom);
void       os_destroy(OsContext *ctx);
void       os_reset(OsContext *ctx);
int        os_max_output_frames(const OsContext *ctx, int in_frames);
int        os_process(OsContext *ctx, const float *in_stereo, int in_frames,
                      float *out_buf, int out_cap_frames);
int        os_flush(OsContext *ctx, float *out_buf, int out_cap_frames);

/* Helper: fill silence frames in valid DoP v1.1 idle pattern (0x05696900 / 0xFA696900) */
void       os_fill_dop_silence(int32_t *dst_stereo, int frames, uint8_t *marker_state);

#ifdef __cplusplus
}
#endif
