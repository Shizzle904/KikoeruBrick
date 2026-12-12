/*
 * Internal definitions for the decoupled SonataBrick oversampling module.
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

/* Bitmask bits mirroring ENGINE_DAC_FMT_* without coupling to engine.h */
#define OS_DAC_FMT_S16 (1u << 0)
#define OS_DAC_FMT_S24 (1u << 1)
#define OS_DAC_FMT_S32 (1u << 2)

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
OsFirStage *os_fir_create_minphase2x(int taps, double fc_norm, double beta, double gain);
void        os_fir_destroy(OsFirStage *st);
void        os_fir_reset(OsFirStage *st);
int         os_fir_process(OsFirStage *st, const float *in_stereo, int in_frames, float *out_stereo);
int         os_fir_delay_in(const OsFirStage *st);

/* ---- os_fft.c ---- */
typedef struct OsFft2x OsFft2x;

OsFft2x *os_fft2x_create(const double *h_double, int taps, int block_in_frames);
void     os_fft2x_destroy(OsFft2x *st);
void     os_fft2x_reset(OsFft2x *st);
int      os_fft2x_process(OsFft2x *st, const float *in_stereo, int in_frames,
                          float *out_stereo, int out_cap_frames);
int      os_fft2x_flush(OsFft2x *st, float *out_stereo, int out_cap_frames);
int      os_fft2x_max_out(const OsFft2x *st, int in_frames);

/* ---- os_soxr.c (libsoxr 32-bit VHQ wrapper) ---- */
typedef struct OsSoxr OsSoxr;

/* phase_mode: 0 = linear, 1 = intermediate, 2 = minimum */
OsSoxr *os_soxr_create(int factor, int phase_mode, double gain);
void    os_soxr_destroy(OsSoxr *st);
void    os_soxr_reset(OsSoxr *st);
int     os_soxr_process(OsSoxr *st, const float *in_stereo, int in_frames,
                        float *out_stereo, int out_cap_frames);
int     os_soxr_flush(OsSoxr *st, float *out_stereo, int out_cap_frames);
int     os_soxr_max_out(const OsSoxr *st, int in_frames);

/* ---- os_r8brain.cpp (r8brain-free-src 64-bit Double wrapper) ---- */
typedef struct OsR8b OsR8b;

/* min_phase: 0 = linear phase, 1 = minimum phase */
OsR8b *os_r8b_create(int factor, int min_phase, double gain);
void   os_r8b_destroy(OsR8b *st);
void   os_r8b_reset(OsR8b *st);
int    os_r8b_process(OsR8b *st, const float *in_stereo, int in_frames,
                      float *out_stereo, int out_cap_frames);
int    os_r8b_flush(OsR8b *st, float *out_stereo, int out_cap_frames);
int    os_r8b_max_out(const OsR8b *st, int in_frames);

/* ---- os_dsd.c ---- */
typedef struct OsDsdMod OsDsdMod;

OsDsdMod *os_dsd_create(int osr); /* osr = 64 or 128 */
void      os_dsd_destroy(OsDsdMod *st);
void      os_dsd_reset(OsDsdMod *st);
int       os_dsd_process(OsDsdMod *st, const float *in_stereo, int in_frames,
                         int32_t *out_dop_stereo, int out_cap_frames);
int       os_dsd_flush(OsDsdMod *st, int32_t *out_dop_stereo, int out_cap_frames);
int       os_dsd_max_out(const OsDsdMod *st, int in_frames);

#ifdef __cplusplus
}
#endif
