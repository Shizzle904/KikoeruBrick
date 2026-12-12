/*
 * Time-domain 2x polyphase FIR oversampling stages:
 * - Symmetric Half-Band 2x (191-tap S1, 23-tap S2, 11-tap S3, 7-tap S4)
 * - General Symmetric Linear-Phase 2x (255-tap Apodizing Brickwall)
 * - Asymmetric Minimum-Phase 2x (128-tap zero pre-ringing)
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

typedef enum {
    FIR_KIND_HB = 0,
    FIR_KIND_POLY2 = 1
} FirKind;

struct OsFirStage {
    FirKind kind;
    int     taps;
    int     delay_in;

    /* Half-band: M symmetric pairs + center gain (64-bit double for -200 dB floor) */
    int     hb_m;
    double  hb_center;
    double *hb_c;

    /* General 2-phase polyphase (64-bit double for -180 dB floor) */
    int     p0_len;
    int     p1_len;
    double *p0_rev;
    double *p1_rev;

    /* Per-channel sliding input history (length = hist_len) */
    int     hist_len;
    float  *hist_l;
    float  *hist_r;
    float  *work_l;
    float  *work_r;
    int     work_cap;
};

static int ensure_work(OsFirStage *st, int in_frames) {
    int need = st->hist_len + in_frames;
    if (need <= st->work_cap) return 1;
    int ncap = st->work_cap ? st->work_cap : 1024;
    while (ncap < need) ncap *= 2;
    float *wl = realloc(st->work_l, (size_t)ncap * sizeof(float));
    if (!wl) return 0;
    st->work_l = wl;
    float *wr = realloc(st->work_r, (size_t)ncap * sizeof(float));
    if (!wr) return 0;
    st->work_r = wr;
    st->work_cap = ncap;
    return 1;
}

OsFirStage *os_fir_create_hb(int taps, double beta, double gain) {
    /* Half-band requires taps = 4*M - 1 (e.g., 7, 11, 23, 31, 95, 191) */
    if (taps < 7 || (taps % 4) != 3) return NULL;
    OsFirStage *st = calloc(1, sizeof(*st));
    if (!st) return NULL;

    double *h = calloc((size_t)taps, sizeof(double));
    if (!h) { free(st); return NULL; }
    os_design_hb_kaiser(h, taps, beta, 2.0 * gain);

    int m = (taps + 1) / 4;
    st->kind = FIR_KIND_HB;
    st->taps = taps;
    st->hb_m = m;
    st->delay_in = m - 1;
    st->hb_center = h[taps / 2];
    st->hist_len = 2 * m - 1; /* need 2*M samples including current */

    st->hb_c = calloc((size_t)m, sizeof(double));
    st->hist_l = calloc((size_t)st->hist_len, sizeof(float));
    st->hist_r = calloc((size_t)st->hist_len, sizeof(float));
    if (!st->hb_c || !st->hist_l || !st->hist_r) {
        free(h);
        os_fir_destroy(st);
        return NULL;
    }
    /* Even indices of h: h[0], h[2], ..., h[2*m-2] are first M symmetric coefficients */
    for (int j = 0; j < m; j++) {
        st->hb_c[j] = h[2 * j];
    }
    free(h);
    return st;
}

static OsFirStage *create_poly2_from_kernel(const double *h, int taps, int delay_in) {
    OsFirStage *st = calloc(1, sizeof(*st));
    if (!st) return NULL;

    int p0_len = (taps + 1) / 2;
    int p1_len = taps / 2;
    st->kind = FIR_KIND_POLY2;
    st->taps = taps;
    st->delay_in = delay_in;
    st->p0_len = p0_len;
    st->p1_len = p1_len;
    st->hist_len = (p0_len > p1_len ? p0_len : p1_len) - 1;
    if (st->hist_len < 1) st->hist_len = 1;

    st->p0_rev = calloc((size_t)p0_len, sizeof(double));
    st->p1_rev = calloc((size_t)p1_len, sizeof(double));
    st->hist_l = calloc((size_t)st->hist_len, sizeof(float));
    st->hist_r = calloc((size_t)st->hist_len, sizeof(float));
    if (!st->p0_rev || !st->p1_rev || !st->hist_l || !st->hist_r) {
        os_fir_destroy(st);
        return NULL;
    }
    /* Reverse polyphase taps so inner dot product strides forward linearly */
    for (int k = 0; k < p0_len; k++) st->p0_rev[p0_len - 1 - k] = h[2 * k];
    for (int k = 0; k < p1_len; k++) st->p1_rev[p1_len - 1 - k] = h[2 * k + 1];
    return st;
}

OsFirStage *os_fir_create_sym2x(int taps, double fc_norm, double beta, double gain) {
    if (taps < 8) return NULL;
    double *h = calloc((size_t)taps, sizeof(double));
    if (!h) return NULL;
    os_design_lp_kaiser(h, taps, fc_norm, beta, 2.0 * gain);
    OsFirStage *st = create_poly2_from_kernel(h, taps, taps / 4);
    free(h);
    return st;
}

OsFirStage *os_fir_create_gauss2x(int taps, double fc_norm, double sigma_ratio, double gain) {
    if (taps < 8) return NULL;
    double *h = calloc((size_t)taps, sizeof(double));
    if (!h) return NULL;
    os_design_lp_gauss(h, taps, fc_norm, sigma_ratio, 2.0 * gain);
    OsFirStage *st = create_poly2_from_kernel(h, taps, taps / 4);
    free(h);
    return st;
}

OsFirStage *os_fir_create_minphase2x(int taps, double fc_norm, double beta, double gain) {
    if (taps < 8) return NULL;
    double *h_lin = calloc((size_t)taps, sizeof(double));
    double *h_min = calloc((size_t)taps, sizeof(double));
    if (!h_lin || !h_min) { free(h_lin); free(h_min); return NULL; }
    os_design_lp_kaiser(h_lin, taps, fc_norm, beta, 2.0 * gain);
    os_to_min_phase(h_lin, h_min, taps, 2.0 * gain);
    OsFirStage *st = create_poly2_from_kernel(h_min, taps, taps / 2);
    free(h_lin);
    free(h_min);
    return st;
}

void os_fir_destroy(OsFirStage *st) {
    if (!st) return;
    free(st->hb_c);
    free(st->p0_rev);
    free(st->p1_rev);
    free(st->hist_l);
    free(st->hist_r);
    free(st->work_l);
    free(st->work_r);
    free(st);
}

void os_fir_reset(OsFirStage *st) {
    if (!st) return;
    if (st->hist_l) memset(st->hist_l, 0, (size_t)st->hist_len * sizeof(float));
    if (st->hist_r) memset(st->hist_r, 0, (size_t)st->hist_len * sizeof(float));
}

int os_fir_delay_in(const OsFirStage *st) {
    return st ? st->delay_in : 0;
}

int os_fir_process(OsFirStage *st, const float *in_stereo, int in_frames, float *out_stereo) {
    if (!st || in_frames <= 0 || !in_stereo || !out_stereo) return 0;
    if (!ensure_work(st, in_frames)) return 0;

    const int hlen = st->hist_len;
    float *wl = st->work_l;
    float *wr = st->work_r;
    memcpy(wl, st->hist_l, (size_t)hlen * sizeof(float));
    memcpy(wr, st->hist_r, (size_t)hlen * sizeof(float));
    for (int i = 0; i < in_frames; i++) {
        wl[hlen + i] = in_stereo[i * 2];
        wr[hlen + i] = in_stereo[i * 2 + 1];
    }

    if (st->kind == FIR_KIND_HB) {
        const int m = st->hb_m;
        const int span = 2 * m - 1;
        const double center = st->hb_center;
        const double *c = st->hb_c;
        for (int i = 0; i < in_frames; i++) {
            /* Current sample x[n] is at index (hlen + i); x[n-k] is at (hlen + i - k) */
            const float *pl = wl + hlen + i;
            const float *pr = wr + hlen + i;
            double sl = 0.0, sr = 0.0;
            for (int j = 0; j < m; j++) {
                double cj = c[j];
                sl += cj * ((double)pl[-j] + (double)pl[-(span - j)]);
                sr += cj * ((double)pr[-j] + (double)pr[-(span - j)]);
            }
            int oi = i * 4;
            out_stereo[oi + 0] = (float)sl;
            out_stereo[oi + 1] = (float)sr;
            out_stereo[oi + 2] = (float)(center * (double)pl[-(m - 1)]);
            out_stereo[oi + 3] = (float)(center * (double)pr[-(m - 1)]);
        }
    } else {
        const int p0_len = st->p0_len;
        const int p1_len = st->p1_len;
        const double *p0 = st->p0_rev;
        const double *p1 = st->p1_rev;
        for (int i = 0; i < in_frames; i++) {
            const float *xl0 = wl + hlen + i - (p0_len - 1);
            const float *xr0 = wr + hlen + i - (p0_len - 1);
            double y0l = 0.0, y0r = 0.0;
            for (int k = 0; k < p0_len; k++) {
                double ck = p0[k];
                y0l += ck * (double)xl0[k];
                y0r += ck * (double)xr0[k];
            }
            const float *xl1 = wl + hlen + i - (p1_len - 1);
            const float *xr1 = wr + hlen + i - (p1_len - 1);
            double y1l = 0.0, y1r = 0.0;
            for (int k = 0; k < p1_len; k++) {
                double ck = p1[k];
                y1l += ck * (double)xl1[k];
                y1r += ck * (double)xr1[k];
            }
            int oi = i * 4;
            out_stereo[oi + 0] = (float)y0l;
            out_stereo[oi + 1] = (float)y0r;
            out_stereo[oi + 2] = (float)y1l;
            out_stereo[oi + 3] = (float)y1r;
        }
    }

    memcpy(st->hist_l, wl + in_frames, (size_t)hlen * sizeof(float));
    memcpy(st->hist_r, wr + in_frames, (size_t)hlen * sizeof(float));
    return in_frames * 2;
}
