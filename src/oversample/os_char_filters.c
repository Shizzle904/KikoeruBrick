/*
 * Character & Analog-Style Oversampling Filter Family (Pure C99, Zero Extra Deps)
 *
 * Designed to provide genuinely distinct, immediately audible physical signatures:
 *   - OS_CHAR_NOS      : Zero-Order Hold (true R2R NOS step reconstruction, -3.1 dB @ 20 kHz, 0 ringing)
 *   - OS_CHAR_WADIA    : Wadia DigiMaster-style 4-pt Catmull-Rom Cubic Spline (+/-0.09 ms impulse)
 *   - OS_CHAR_BESSEL   : 6th-order Analog-Prototype Bessel IIR (maximally flat group delay, 0 overshoot)
 *   - OS_CHAR_SHORT_MP : 31-tap Kaiser Minimum-Phase 2x FIR (0% pre-ringing, <0.25 ms post-ringing)
 *   - OS_CHAR_SOFT_HF  : 127-tap Apodizing Gaussian 2x FIR (-1.5 dB @ 18 kHz, -89 dB @ 22.05 kHz)
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1[2], z2[2];
} CharBiquad;

struct OsCharFilter {
    int         kind;      /* OS_CHAR_* */
    int         factor;    /* 2, 4, or 8 for direct kinds; 2 for FIR kinds */
    double      gain;
    /* Wadia cubic spline: precomputed F x 4 Catmull-Rom weights + 3-sample history */
    float       w[8][4];
    float       hist[2][3];
    /* 6th-order Bessel IIR: 3 cascaded 64-bit DF-II Transposed biquads */
    CharBiquad  bq[3];
    /* FIR-backed kinds (SHORT_MP / SOFT_HF) */
    OsFirStage *fir;
};

/* Exact 6th-order analog Bessel poles normalized for -3.01 dB at w = 1.0 */
static const double BESSEL6_POLES[3][2] = {
    { -4.248359397 / 2.703395061, 0.867509673 / 2.703395061 },
    { -3.735708356 / 2.703395061, 2.626272311 / 2.703395061 },
    { -2.515932248 / 2.703395061, 4.492672954 / 2.703395061 }
};

static void init_bessel6(OsCharFilter *st, int factor) {
    /* Lock -3 dB corner to 0.43 * f_src (~19.0 kHz @ 44.1k) across all factors */
    double oc = tan(M_PI * 0.43 / (double)factor);
    for (int s = 0; s < 3; s++) {
        double pr = BESSEL6_POLES[s][0];
        double pi = BESSEL6_POLES[s][1];
        double w0 = hypot(pr, pi);
        double q  = w0 / (-2.0 * pr);
        double k  = w0 * oc;
        double k2 = k * k;
        double a0 = 1.0 + k / q + k2;
        st->bq[s].b0 = k2 / a0;
        st->bq[s].b1 = (2.0 * k2) / a0;
        st->bq[s].b2 = k2 / a0;
        st->bq[s].a1 = (2.0 * (k2 - 1.0)) / a0;
        st->bq[s].a2 = (1.0 - k / q + k2) / a0;
        st->bq[s].z1[0] = st->bq[s].z1[1] = 0.0;
        st->bq[s].z2[0] = st->bq[s].z2[1] = 0.0;
    }
}

static void init_wadia_spline(OsCharFilter *st, int factor) {
    double inv_f = 1.0 / (double)factor;
    double g = st->gain;
    for (int k = 0; k < factor; k++) {
        double t  = (double)k * inv_f;
        double t2 = t * t;
        double t3 = t2 * t;
        st->w[k][0] = (float)(g * (-0.5 * t3 + 1.0 * t2 - 0.5 * t));
        st->w[k][1] = (float)(g * ( 1.5 * t3 - 2.5 * t2 + 1.0));
        st->w[k][2] = (float)(g * (-1.5 * t3 + 2.0 * t2 + 0.5 * t));
        st->w[k][3] = (float)(g * ( 0.5 * t3 - 0.5 * t2));
    }
}

OsCharFilter *os_char_create(int kind, int factor, double gain) {
    if (factor != 2 && factor != 4 && factor != 8) return NULL;
    OsCharFilter *st = calloc(1, sizeof(*st));
    if (!st) return NULL;

    st->kind = kind;
    st->gain = gain;

    switch (kind) {
    case OS_CHAR_NOS:
        st->factor = factor;
        break;
    case OS_CHAR_WADIA:
        st->factor = factor;
        init_wadia_spline(st, factor);
        break;
    case OS_CHAR_BESSEL:
        st->factor = factor;
        init_bessel6(st, factor);
        break;
    case OS_CHAR_SHORT_MP:
        st->factor = 2;
        st->fir = os_fir_create_minphase2x(31, 0.235, 6.2, gain);
        if (!st->fir) { free(st); return NULL; }
        break;
    case OS_CHAR_SOFT_HF:
        st->factor = 2;
        st->fir = os_fir_create_gauss2x(127, 0.212, 0.32, gain);
        if (!st->fir) { free(st); return NULL; }
        break;
    default:
        free(st);
        return NULL;
    }
    return st;
}

void os_char_destroy(OsCharFilter *st) {
    if (!st) return;
    os_fir_destroy(st->fir);
    free(st);
}

void os_char_reset(OsCharFilter *st) {
    if (!st) return;
    memset(st->hist, 0, sizeof(st->hist));
    for (int s = 0; s < 3; s++) {
        st->bq[s].z1[0] = st->bq[s].z1[1] = 0.0;
        st->bq[s].z2[0] = st->bq[s].z2[1] = 0.0;
    }
    if (st->fir) os_fir_reset(st->fir);
}

int os_char_factor(const OsCharFilter *st) {
    return st ? st->factor : 1;
}

int os_char_process(OsCharFilter *st, const float *in_stereo, int in_frames,
                    float *out_stereo, int out_cap_frames) {
    if (!st || !in_stereo || in_frames <= 0 || !out_stereo || out_cap_frames <= 0) return 0;

    int max_in = out_cap_frames / st->factor;
    if (max_in <= 0) return 0;
    if (in_frames > max_in) in_frames = max_in;

    if (st->fir) {
        return os_fir_process(st->fir, in_stereo, in_frames, out_stereo);
    }

    const int F = st->factor;

    if (st->kind == OS_CHAR_NOS) {
        const float g = (float)st->gain;
        float *dst = out_stereo;
        for (int i = 0; i < in_frames; i++) {
            float l = in_stereo[i * 2]     * g;
            float r = in_stereo[i * 2 + 1] * g;
            for (int k = 0; k < F; k++) {
                dst[0] = l;
                dst[1] = r;
                dst += 2;
            }
        }
        return in_frames * F;
    }

    if (st->kind == OS_CHAR_WADIA) {
        float lm1 = st->hist[0][0], l0 = st->hist[0][1], l1 = st->hist[0][2];
        float rm1 = st->hist[1][0], r0 = st->hist[1][1], r1 = st->hist[1][2];
        float *dst = out_stereo;
        for (int i = 0; i < in_frames; i++) {
            float l2 = in_stereo[i * 2];
            float r2 = in_stereo[i * 2 + 1];
            for (int k = 0; k < F; k++) {
                const float *wk = st->w[k];
                dst[0] = wk[0] * lm1 + wk[1] * l0 + wk[2] * l1 + wk[3] * l2;
                dst[1] = wk[0] * rm1 + wk[1] * r0 + wk[2] * r1 + wk[3] * r2;
                dst += 2;
            }
            lm1 = l0; l0 = l1; l1 = l2;
            rm1 = r0; r0 = r1; r1 = r2;
        }
        st->hist[0][0] = lm1; st->hist[0][1] = l0; st->hist[0][2] = l1;
        st->hist[1][0] = rm1; st->hist[1][1] = r0; st->hist[1][2] = r1;
        return in_frames * F;
    }

    /* OS_CHAR_BESSEL: zero-stuff 1x -> Fx with gain*F, then 3 cascaded 64-bit Bessel biquads */
    const double scale = (double)F * st->gain;
    const double b0_0 = st->bq[0].b0, b1_0 = st->bq[0].b1, b2_0 = st->bq[0].b2, a1_0 = st->bq[0].a1, a2_0 = st->bq[0].a2;
    const double b0_1 = st->bq[1].b0, b1_1 = st->bq[1].b1, b2_1 = st->bq[1].b2, a1_1 = st->bq[1].a1, a2_1 = st->bq[1].a2;
    const double b0_2 = st->bq[2].b0, b1_2 = st->bq[2].b1, b2_2 = st->bq[2].b2, a1_2 = st->bq[2].a1, a2_2 = st->bq[2].a2;

    for (int ch = 0; ch < 2; ch++) {
        double z10 = st->bq[0].z1[ch], z20 = st->bq[0].z2[ch];
        double z11 = st->bq[1].z1[ch], z21 = st->bq[1].z2[ch];
        double z12 = st->bq[2].z1[ch], z22 = st->bq[2].z2[ch];
        float *dst = out_stereo + ch;
        for (int i = 0; i < in_frames; i++) {
            double x_in = (double)in_stereo[i * 2 + ch] * scale;
            for (int k = 0; k < F; k++) {
                double x = (k == 0) ? x_in : 0.0;
                double y0 = b0_0 * x  + z10;
                z10 = b1_0 * x  - a1_0 * y0 + z20;
                z20 = b2_0 * x  - a2_0 * y0;

                double y1 = b0_1 * y0 + z11;
                z11 = b1_1 * y0 - a1_1 * y1 + z21;
                z21 = b2_1 * y0 - a2_1 * y1;

                double y2 = b0_2 * y1 + z12;
                z12 = b1_2 * y1 - a1_2 * y2 + z22;
                z22 = b2_2 * y1 - a2_2 * y2;

                *dst = (float)y2;
                dst += 2;
            }
        }
        /* Flush subnormal residuals to zero between blocks */
        st->bq[0].z1[ch] = (fabs(z10) < 1e-24) ? 0.0 : z10;
        st->bq[0].z2[ch] = (fabs(z20) < 1e-24) ? 0.0 : z20;
        st->bq[1].z1[ch] = (fabs(z11) < 1e-24) ? 0.0 : z11;
        st->bq[1].z2[ch] = (fabs(z21) < 1e-24) ? 0.0 : z21;
        st->bq[2].z1[ch] = (fabs(z12) < 1e-24) ? 0.0 : z12;
        st->bq[2].z2[ch] = (fabs(z22) < 1e-24) ? 0.0 : z22;
    }
    return in_frames * F;
}

int os_char_flush(OsCharFilter *st, float *out_stereo, int out_cap_frames) {
    if (!st || !out_stereo || out_cap_frames <= 0) return 0;
    int tail = 0;
    if (st->kind == OS_CHAR_WADIA) tail = 2;
    else if (st->kind == OS_CHAR_BESSEL) tail = 16;
    else if (st->fir) tail = os_fir_delay_in(st->fir);
    if (tail <= 0) return 0;
    if (tail > 64) tail = 64;
    float zeros[64 * 2];
    memset(zeros, 0, (size_t)tail * 2u * sizeof(float));
    int n = os_char_process(st, zeros, tail, out_stereo, out_cap_frames);
    os_char_reset(st);
    return n;
}
