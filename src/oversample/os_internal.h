/*
 * Internal definitions for the decoupled oversampling module.
 */
#pragma once

#include "os_engine.h"
#include <math.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ---- os_fft_core.c ---- */
double os_bessel_i0(double x);
void   os_fft_d(double *re, double *im, int n, int inverse);
void   os_fft_f(float *re, float *im, int n, int inverse);

void   os_design_hb_kaiser(double *h, int taps, double beta, double dc_gain);
void   os_design_lp_kaiser(double *h, int taps, double fc_norm, double beta, double dc_gain);
void   os_design_lp_gauss(double *h, int taps, double fc_norm, double sigma_ratio, double dc_gain);
void   os_to_min_phase(const double *h_lin, double *h_min, int taps, double dc_gain);

/* ---- os_fir.c ---- */
typedef struct OsFirStage OsFirStage;

OsFirStage *os_fir_create_hb(int taps, double beta, double gain);
OsFirStage *os_fir_create_sym2x(int taps, double fc_norm, double beta, double gain);
OsFirStage *os_fir_create_gauss2x(int taps, double fc_norm, double sigma_ratio, double gain);
OsFirStage *os_fir_create_minphase2x(int taps, double fc_norm, double beta, double gain);
void        os_fir_destroy(OsFirStage *st);
void        os_fir_reset(OsFirStage *st);
int         os_fir_process(OsFirStage *st, const float *in_stereo, int in_frames, float *out_stereo);
int         os_fir_delay_in(const OsFirStage *st);

/* ---- os_char_filters.c (5 distinct character / analog-style filters) ---- */
typedef struct OsCharFilter OsCharFilter;

enum {
    OS_CHAR_NOS = 0,
    OS_CHAR_WADIA = 1,
    OS_CHAR_BESSEL = 2,
    OS_CHAR_SHORT_MP = 3,
    OS_CHAR_SOFT_HF = 4
};

OsCharFilter *os_char_create(int kind, int factor, double gain);
void          os_char_destroy(OsCharFilter *st);
void          os_char_reset(OsCharFilter *st);
int           os_char_factor(const OsCharFilter *st);
int           os_char_process(OsCharFilter *st, const float *in_stereo, int in_frames,
                              float *out_stereo, int out_cap_frames);
int           os_char_flush(OsCharFilter *st, float *out_stereo, int out_cap_frames);

/* ---- os_fdl.c (64-bit Double PFFFT Partitioned Uniform Overlap-Save FDL) ---- */
typedef struct OsFdl2x OsFdl2x;

/* mode: 0 = 65K Apodizing Gaussian-Sinc (Gauss-XLA), 1 = 131K Half-Band Kaiser/WTA Sinc */
OsFdl2x *os_fdl2x_create(int mode, double gain);
void     os_fdl2x_destroy(OsFdl2x *st);
void     os_fdl2x_reset(OsFdl2x *st);
int      os_fdl2x_process(OsFdl2x *st, const float *in_stereo, int in_frames,
                          float *out_stereo, int out_cap_frames);
int      os_fdl2x_flush(OsFdl2x *st, float *out_stereo, int out_cap_frames);
int      os_fdl2x_max_out(const OsFdl2x *st, int in_frames);

/* ---- os_soxr.c (libsoxr 33-bit VHQ 99% BW wrapper) ---- */
typedef struct OsSoxr OsSoxr;

/* phase_mode: 0 = linear, 1 = intermediate, 2 = minimum */
OsSoxr *os_soxr_create(int factor, int phase_mode, double gain);
void    os_soxr_destroy(OsSoxr *st);
void    os_soxr_reset(OsSoxr *st);
int     os_soxr_process(OsSoxr *st, const float *in_stereo, int in_frames,
                        float *out_stereo, int out_cap_frames);
int     os_soxr_flush(OsSoxr *st, float *out_stereo, int out_cap_frames);
int     os_soxr_max_out(const OsSoxr *st, int in_frames);

/* ---- os_r8brain.cpp (r8brain-free-src 64-bit Double 218 dB / 0.5% steep) ---- */
typedef struct OsR8b OsR8b;

/* min_phase: 0 = linear phase, 1 = minimum phase */
OsR8b *os_r8b_create(int factor, int min_phase, double gain);
void   os_r8b_destroy(OsR8b *st);
void   os_r8b_reset(OsR8b *st);
int    os_r8b_process(OsR8b *st, const float *in_stereo, int in_frames,
                      float *out_stereo, int out_cap_frames);
int    os_r8b_flush(OsR8b *st, float *out_stereo, int out_cap_frames);
int    os_r8b_max_out(const OsR8b *st, int in_frames);

/* ---- os_dsd.c (CLANS-7 + 2-Step 4-Path Trellis EC SDM + DoP / Native DSD) ---- */
typedef struct OsDsdMod OsDsdMod;

/* osr: 64, 128, or 256; trellis: 0=CLANS-7, 1=Trellis EC;
 * native_fmt: 0=DoP else OS_DAC_FMT_DSD_*;
 * in_mult: 1 (built-in 191t HB), 2 (Stage-1 2x), or 4 (Stage-1 4x);
 * extra_gain: linear gain multiplier before SDM (1.0 = standard SACD -6dBFS, <1.0 = anti-overload) */
OsDsdMod *os_dsd_create_v2(int osr, int trellis, unsigned int native_fmt,
                           int in_mult, double extra_gain);
OsDsdMod *os_dsd_create_ex(int osr, int trellis, unsigned int native_fmt);
void      os_dsd_destroy(OsDsdMod *st);
void      os_dsd_reset(OsDsdMod *st);
int       os_dsd_process(OsDsdMod *st, const float *in_stereo, int in_frames,
                         int32_t *out_stereo, int out_cap_frames);
int       os_dsd_flush(OsDsdMod *st, int32_t *out_stereo, int out_cap_frames);
int       os_dsd_max_out(const OsDsdMod *st, int in_frames_1x);

/* ---- os_limiter.c (Dynamic Look-Ahead True-Peak ISP Limiter, Direction D #3) ---- */
typedef struct OsLimiter OsLimiter;

OsLimiter *os_limiter_create(int out_rate_hz);
void       os_limiter_destroy(OsLimiter *st);
void       os_limiter_reset(OsLimiter *st);
int        os_limiter_process(OsLimiter *st, float *in_out_stereo, int frames);
int        os_limiter_flush(OsLimiter *st, float *out_stereo, int out_cap_frames);
int        os_limiter_delay(const OsLimiter *st);

#ifdef __cplusplus
}
#endif
