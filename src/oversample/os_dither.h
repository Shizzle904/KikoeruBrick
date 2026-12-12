/*
 * Direction C: Psychoacoustic Noise-Shaped Dither (Header-only, zero-dependency).
 *
 * - At 44.1 / 48 kHz (16-bit & 24-bit): Lipshitz 5-tap ATH psychoacoustic error-feedback
 *   noise shaper (Wannamaker/Lipshitz JAES 1992). Lowers 1-6 kHz audible noise floor by
 *   ~18 dB (~19-bit perceived resolution on 16-bit hardware/built-in speaker) with gentle,
 *   unconditionally stable ultrasonic rise.
 * - At >= 88.2 kHz (oversampled 24-bit DACs): 2nd-order gentle high-pass TPDF shaper
 *   (safe above 40 kHz with zero ultrasonic instability).
 */
#ifndef OS_DITHER_H
#define OS_DITHER_H

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    double   err[2][5]; /* per-channel quantization error history (LSB units) */
    uint32_t rng;
} OsDitherState;

static inline void os_dither_reset(OsDitherState *st) {
    if (!st) return;
    memset(st->err, 0, sizeof(st->err));
    if (!st->rng) st->rng = 0x2468ACE1u;
}

static inline uint32_t os_dither_xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

/* Triangular PDF dither in (-1.0, +1.0) LSB */
static inline double os_dither_tpdf(uint32_t *rng) {
    double r1 = (double)(os_dither_xorshift32(rng) & 0xFFFFu) * (1.0 / 65536.0);
    double r2 = (double)(os_dither_xorshift32(rng) & 0xFFFFu) * (1.0 / 65536.0);
    return r1 - r2;
}

/* Quantize normalized sample x in [-1, +1] to signed N-bit integer with psychoacoustic
 * noise-shaped TPDF dither.
 * scale = 32768.0 (16-bit) or 8388608.0 (24-bit)
 * lo    = -32768  or -8388608
 * hi    =  32767  or  8388607
 * high_rate = (sample_rate >= 88200)
 */
static inline long os_dither_quantize_ns(OsDitherState *st, int ch, double x,
                                         double scale, long lo, long hi, int high_rate) {
    /* Lipshitz 5-tap psychoacoustic error-feedback weights for 44.1/48 kHz */
    static const double LIP5[5] = { 2.033, -2.165, 1.959, -1.590, 0.6149 };
    double *e = st->err[ch & 1];
    double s_in = x * scale;

    double fb;
    if (high_rate) {
        /* 2nd-order gentle high-pass shaper for >= 88.2 kHz (safe ultrasonic floor) */
        fb = 1.0 * e[0] - 0.5 * e[1];
    } else {
        fb = LIP5[0] * e[0] + LIP5[1] * e[1] + LIP5[2] * e[2] + LIP5[3] * e[3] + LIP5[4] * e[4];
    }

    /* Shaped signal before quantizer (subtract filtered past error) */
    double shaped = s_in - fb;
    double d = os_dither_tpdf(&st->rng);
    long q = lrint(shaped + d);
    if (q > hi) q = hi;
    if (q < lo) q = lo;

    /* Quantization error = (quantized - shaped), clamped to prevent clip windup */
    double err = (double)q - shaped;
    if (err > 2.0) err = 2.0;
    else if (err < -2.0) err = -2.0;

    e[4] = e[3];
    e[3] = e[2];
    e[2] = e[1];
    e[1] = e[0];
    e[0] = err;
    return q;
}

#endif /* OS_DITHER_H */
