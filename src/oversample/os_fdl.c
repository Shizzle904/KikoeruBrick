/*
 * Direction A: 64-bit Double Partitioned Uniform Overlap-Save FDL Convolver
 * powered by PFFFT-Double (NEON/ASIMD vectorized on ARM64).
 *
 * Implements two ultra-long Stage-1 (1x -> 2x) reconstruction filters:
 * - Mode 0 (Gauss-XLA, 65,535t): Apodizing Gaussian-windowed Sinc
 *     (class of HQPlayer poly-sinc-gauss-xla / sinc-MGa; 8 partitions x 4096 per branch,
 *     fc = 0.4980 Fs_2x -> 0.000 dB flat to 21.85 kHz, -185+ dB AT 22.05 kHz Nyquist,
 *     pure Gaussian exponential time-domain decay).
 * - Mode 1 (Sinc-131K, 131,073t): Half-Band Kaiser-Bessel Sinc
 *     (class of HQPlayer sinc-L / Chord WTA; exact pure delay on even branch +
 *     16 partitions x 4096 = 65,536 odd taps, beta = 22.0 -> -200 dB stopband,
 *     ~18 Hz ultra-narrow transition band).
 */
#include "os_internal.h"
#include "r8brain/fft/pffft_double.h"
#include <stdlib.h>
#include <string.h>

#define FDL_BLOCK   4096
#define FDL_FFT_N   (FDL_BLOCK * 2) /* 8192-pt real 64-bit PFFFT */

struct OsFdl2x {
    int            mode;          /* 0 = 65K Gauss-XLA (2 branches), 1 = 131K Half-Band (delay + odd) */
    int            n_parts;       /* 8 (mode 0) or 16 (mode 1) */
    double         gain;
    PFFFTD_Setup  *fft;

    /* Precomputed partition spectra H_odd[p] (and H_even[p] for mode 0) */
    double       **H_even;        /* NULL in mode 1 (uses pure delay line) */
    double       **H_odd;

    /* Per-channel FDL spectrum ring X[ch][p] */
    double       **X[2];
    int            fdl_pos;

    /* Overlap-save previous input block & partial block accumulator */
    double        *prev_in[2];    /* FDL_BLOCK doubles */
    double        *in_acc[2];     /* FDL_BLOCK doubles */
    int            in_fill;

    /* Pure delay ring for mode 1 even branch (delay = 32768 input samples) */
    double        *even_delay[2];
    int            even_delay_len;
    int            even_delay_pos;

    /* Scratch aligned buffers */
    double        *work;          /* FDL_FFT_N doubles */
    double        *time_buf;      /* FDL_FFT_N doubles */
    double        *spec_acc;      /* FDL_FFT_N doubles */
    double        *out_even;      /* FDL_FFT_N doubles */
    double        *out_odd;       /* FDL_FFT_N doubles */

    int            delay_in_frames;
    int            skip_out_frames; /* trim initial zero latency so phase aligns cleanly */
};

static double *alloc_aligned_d(size_t count) {
    double *p = (double *)pffftd_aligned_malloc(count * sizeof(double));
    if (p) memset(p, 0, count * sizeof(double));
    return p;
}

static void free_aligned_d(double *p) {
    if (p) pffftd_aligned_free(p);
}

static double sinc_val(double x) {
    if (fabs(x) < 1e-12) return 1.0;
    double px = M_PI * x;
    return sin(px) / px;
}

OsFdl2x *os_fdl2x_create(int mode, double gain) {
    OsFdl2x *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->mode = (mode != 0) ? 1 : 0;
    st->n_parts = st->mode ? 16 : 8;
    st->gain = gain;

    st->fft = pffftd_new_setup(FDL_FFT_N, PFFFT_REAL);
    st->work     = alloc_aligned_d(FDL_FFT_N);
    st->time_buf = alloc_aligned_d(FDL_FFT_N);
    st->spec_acc = alloc_aligned_d(FDL_FFT_N);
    st->out_even = alloc_aligned_d(FDL_FFT_N);
    st->out_odd  = alloc_aligned_d(FDL_FFT_N);
    if (!st->fft || !st->work || !st->time_buf || !st->spec_acc || !st->out_even || !st->out_odd) {
        os_fdl2x_destroy(st);
        return NULL;
    }

    int P = st->n_parts;
    st->H_odd = calloc((size_t)P, sizeof(double *));
    if (!st->mode) st->H_even = calloc((size_t)P, sizeof(double *));
    for (int ch = 0; ch < 2; ch++) {
        st->X[ch] = calloc((size_t)P, sizeof(double *));
        st->prev_in[ch] = alloc_aligned_d(FDL_BLOCK);
        st->in_acc[ch]  = alloc_aligned_d(FDL_BLOCK);
    }
    if (!st->H_odd || (!st->mode && !st->H_even) ||
        !st->X[0] || !st->X[1] || !st->prev_in[0] || !st->prev_in[1] || !st->in_acc[0] || !st->in_acc[1]) {
        os_fdl2x_destroy(st);
        return NULL;
    }
    for (int p = 0; p < P; p++) {
        st->H_odd[p] = alloc_aligned_d(FDL_FFT_N);
        if (!st->H_odd[p]) { os_fdl2x_destroy(st); return NULL; }
        if (st->H_even) {
            st->H_even[p] = alloc_aligned_d(FDL_FFT_N);
            if (!st->H_even[p]) { os_fdl2x_destroy(st); return NULL; }
        }
        for (int ch = 0; ch < 2; ch++) {
            st->X[ch][p] = alloc_aligned_d(FDL_FFT_N);
            if (!st->X[ch][p]) { os_fdl2x_destroy(st); return NULL; }
        }
    }

    /* Design prototype & load partition spectra */
    if (st->mode == 0) {
        /* Mode 0: 65,533t Apodizing Gaussian-Sinc centered at M = 32766 (even!)
         * In 2x output rate (Fs_2x = 88.2 kHz), input Nyquist (22.05 kHz) = 0.25 * Fs_2x!
         * Setting fc = 0.2490 (2*fc = 0.4980 -> 21.96 kHz @ 44.1k) hits -185+ dB AT 22.05 kHz Nyquist! */
        const int M = 32766;
        const int sub_len = P * FDL_BLOCK; /* 32768 */
        const double fc = 0.2490;          /* 21.96 kHz @ 44.1k -> -185+ dB AT 22.05 kHz Nyquist */
        const double alpha = 10.5;         /* exp(-0.5*10.5^2) = 1.1e-24 -> zero Gibbs truncation */
        double *he = calloc((size_t)sub_len, sizeof(double));
        double *ho = calloc((size_t)sub_len, sizeof(double));
        if (!he || !ho) {
            free(he); free(ho);
            os_fdl2x_destroy(st);
            return NULL;
        }
        double sum_e = 0.0, sum_o = 0.0;
        for (int k = 0; k < sub_len; k++) {
            int n_e = 2 * k;
            if (n_e <= 2 * M) {
                double t = (double)(n_e - M);
                double u = alpha * t / (double)M;
                double v = 2.0 * fc * sinc_val(2.0 * fc * t) * exp(-0.5 * u * u);
                he[k] = v;
                sum_e += v;
            }
            int n_o = 2 * k + 1;
            if (n_o <= 2 * M) {
                double t = (double)(n_o - M);
                double u = alpha * t / (double)M;
                double v = 2.0 * fc * sinc_val(2.0 * fc * t) * exp(-0.5 * u * u);
                ho[k] = v;
                sum_o += v;
            }
        }
        /* Normalize each polyphase branch to exact unity DC gain (prevents even/odd Nyquist carrier!) */
        double sc_e = (fabs(sum_e) > 1e-12) ? (gain / sum_e) : 1.0;
        double sc_o = (fabs(sum_o) > 1e-12) ? (gain / sum_o) : 1.0;
        for (int k = 0; k < sub_len; k++) {
            he[k] *= sc_e;
            ho[k] *= sc_o;
        }
        for (int p = 0; p < P; p++) {
            memset(st->time_buf, 0, FDL_FFT_N * sizeof(double));
            memcpy(st->time_buf, he + (size_t)p * FDL_BLOCK, FDL_BLOCK * sizeof(double));
            pffftd_transform(st->fft, st->time_buf, st->H_even[p], st->work, PFFFT_FORWARD);

            memset(st->time_buf, 0, FDL_FFT_N * sizeof(double));
            memcpy(st->time_buf, ho + (size_t)p * FDL_BLOCK, FDL_BLOCK * sizeof(double));
            pffftd_transform(st->fft, st->time_buf, st->H_odd[p], st->work, PFFFT_FORWARD);
        }
        free(he);
        free(ho);
        st->delay_in_frames = 16383;
    } else {
        /* Mode 1: 131,073t Half-Band Kaiser-Bessel Sinc centered at M = 65536 (even!)
         * Even branch: exact pure delay of 32,768 input samples (zero multiplies, 0.000 dB ripple)
         * Odd branch:  65,536 taps = 16 partitions x 4096 (beta = 22.0 -> -200 dB stopband, ~18 Hz trans) */
        const int M = 65536;
        const int sub_len = P * FDL_BLOCK; /* 65536 */
        const double beta = 22.0;
        const double inv_i0 = 1.0 / os_bessel_i0(beta);
        double *ho = calloc((size_t)sub_len, sizeof(double));
        if (!ho) {
            os_fdl2x_destroy(st);
            return NULL;
        }
        double sum_o = 0.0;
        for (int k = 0; k < sub_len; k++) {
            int n_o = 2 * k + 1;
            double t = (double)(n_o - M); /* odd offset: ..., -3, -1, +1, +3, ... */
            double r = t / (double)M;
            double a = 1.0 - r * r;
            double w = (a > 0.0) ? (os_bessel_i0(beta * sqrt(a)) * inv_i0) : 0.0;
            double v = sinc_val(0.5 * t) * w;
            ho[k] = v;
            sum_o += v;
        }
        double sc_o = (fabs(sum_o) > 1e-12) ? (gain / sum_o) : 1.0;
        for (int k = 0; k < sub_len; k++) ho[k] *= sc_o;

        for (int p = 0; p < P; p++) {
            memset(st->time_buf, 0, FDL_FFT_N * sizeof(double));
            memcpy(st->time_buf, ho + (size_t)p * FDL_BLOCK, FDL_BLOCK * sizeof(double));
            pffftd_transform(st->fft, st->time_buf, st->H_odd[p], st->work, PFFFT_FORWARD);
        }
        free(ho);

        st->even_delay_len = 32768;
        st->even_delay[0] = calloc((size_t)st->even_delay_len, sizeof(double));
        st->even_delay[1] = calloc((size_t)st->even_delay_len, sizeof(double));
        if (!st->even_delay[0] || !st->even_delay[1]) {
            os_fdl2x_destroy(st);
            return NULL;
        }
        st->delay_in_frames = 32768;
    }

    os_fdl2x_reset(st);
    return st;
}

void os_fdl2x_destroy(OsFdl2x *st) {
    if (!st) return;
    int P = st->n_parts;
    if (st->H_even) {
        for (int p = 0; p < P; p++) free_aligned_d(st->H_even[p]);
        free(st->H_even);
    }
    if (st->H_odd) {
        for (int p = 0; p < P; p++) free_aligned_d(st->H_odd[p]);
        free(st->H_odd);
    }
    for (int ch = 0; ch < 2; ch++) {
        if (st->X[ch]) {
            for (int p = 0; p < P; p++) free_aligned_d(st->X[ch][p]);
            free(st->X[ch]);
        }
        free_aligned_d(st->prev_in[ch]);
        free_aligned_d(st->in_acc[ch]);
        free(st->even_delay[ch]);
    }
    free_aligned_d(st->work);
    free_aligned_d(st->time_buf);
    free_aligned_d(st->spec_acc);
    free_aligned_d(st->out_even);
    free_aligned_d(st->out_odd);
    if (st->fft) pffftd_destroy_setup(st->fft);
    free(st);
}

void os_fdl2x_reset(OsFdl2x *st) {
    if (!st) return;
    int P = st->n_parts;
    for (int ch = 0; ch < 2; ch++) {
        for (int p = 0; p < P; p++) {
            memset(st->X[ch][p], 0, FDL_FFT_N * sizeof(double));
        }
        memset(st->prev_in[ch], 0, FDL_BLOCK * sizeof(double));
        memset(st->in_acc[ch], 0, FDL_BLOCK * sizeof(double));
        if (st->even_delay[ch]) {
            memset(st->even_delay[ch], 0, (size_t)st->even_delay_len * sizeof(double));
        }
    }
    st->fdl_pos = 0;
    st->in_fill = 0;
    st->even_delay_pos = 0;
    st->skip_out_frames = st->delay_in_frames * 2;
}

int os_fdl2x_max_out(const OsFdl2x *st, int in_frames) {
    (void)st;
    return ((in_frames + FDL_BLOCK) / FDL_BLOCK + 2) * FDL_BLOCK * 2;
}

static void process_one_fdl_block(OsFdl2x *st, float *out_stereo, int *out_written, int out_cap) {
    const int P = st->n_parts;
    const int cur = st->fdl_pos;
    const double inv_n = 1.0 / (double)FDL_FFT_N;
    double ch_even[2][FDL_BLOCK];
    double ch_odd[2][FDL_BLOCK];

    for (int ch = 0; ch < 2; ch++) {
        /* 1. Build Overlap-Save block [prev_in, in_acc] and forward-transform ONCE */
        memcpy(st->time_buf, st->prev_in[ch], FDL_BLOCK * sizeof(double));
        memcpy(st->time_buf + FDL_BLOCK, st->in_acc[ch], FDL_BLOCK * sizeof(double));
        memcpy(st->prev_in[ch], st->in_acc[ch], FDL_BLOCK * sizeof(double));
        pffftd_transform(st->fft, st->time_buf, st->X[ch][cur], st->work, PFFFT_FORWARD);

        /* 2. Odd branch partitioned convolution */
        memset(st->spec_acc, 0, FDL_FFT_N * sizeof(double));
        for (int p = 0; p < P; p++) {
            int idx = cur - p;
            if (idx < 0) idx += P;
            pffftd_zconvolve_accumulate(st->fft, st->X[ch][idx], st->H_odd[p], st->spec_acc, inv_n);
        }
        pffftd_transform(st->fft, st->spec_acc, st->out_odd, st->work, PFFFT_BACKWARD);
        memcpy(ch_odd[ch], st->out_odd + FDL_BLOCK, FDL_BLOCK * sizeof(double));

        /* 3. Even branch: FDL convolution (mode 0) or exact pure delay (mode 1) */
        if (st->mode == 0) {
            memset(st->spec_acc, 0, FDL_FFT_N * sizeof(double));
            for (int p = 0; p < P; p++) {
                int idx = cur - p;
                if (idx < 0) idx += P;
                pffftd_zconvolve_accumulate(st->fft, st->X[ch][idx], st->H_even[p], st->spec_acc, inv_n);
            }
            pffftd_transform(st->fft, st->spec_acc, st->out_even, st->work, PFFFT_BACKWARD);
            memcpy(ch_even[ch], st->out_even + FDL_BLOCK, FDL_BLOCK * sizeof(double));
        } else {
            double *dline = st->even_delay[ch];
            int dlen = st->even_delay_len;
            int dpos = st->even_delay_pos;
            const double g = st->gain;
            for (int i = 0; i < FDL_BLOCK; i++) {
                ch_even[ch][i] = dline[dpos] * g;
                dline[dpos] = st->in_acc[ch][i];
                dpos++;
                if (dpos >= dlen) dpos = 0;
            }
            if (ch == 1) st->even_delay_pos = dpos;
        }
    }

    st->fdl_pos = (cur + 1) % P;

    /* Interleave 2x output frames, skipping startup group-delay silence cleanly */
    int total_out = FDL_BLOCK * 2;
    int start = 0;
    if (st->skip_out_frames > 0) {
        if (st->skip_out_frames >= total_out) {
            st->skip_out_frames -= total_out;
            return;
        }
        start = st->skip_out_frames;
        st->skip_out_frames = 0;
    }

    int w = *out_written;
    for (int f = start; f < total_out && w < out_cap; f++) {
        int bi = f >> 1;
        if ((f & 1) == 0) {
            out_stereo[w * 2]     = (float)ch_even[0][bi];
            out_stereo[w * 2 + 1] = (float)ch_even[1][bi];
        } else {
            out_stereo[w * 2]     = (float)ch_odd[0][bi];
            out_stereo[w * 2 + 1] = (float)ch_odd[1][bi];
        }
        w++;
    }
    *out_written = w;
}

int os_fdl2x_process(OsFdl2x *st, const float *in_stereo, int in_frames,
                     float *out_stereo, int out_cap_frames) {
    if (!st || !in_stereo || in_frames <= 0 || !out_stereo || out_cap_frames <= 0) return 0;

    int written = 0;
    int pos = 0;
    while (pos < in_frames) {
        int space = FDL_BLOCK - st->in_fill;
        int take = in_frames - pos;
        if (take > space) take = space;

        for (int i = 0; i < take; i++) {
            st->in_acc[0][st->in_fill + i] = (double)in_stereo[(pos + i) * 2];
            st->in_acc[1][st->in_fill + i] = (double)in_stereo[(pos + i) * 2 + 1];
        }
        st->in_fill += take;
        pos += take;

        if (st->in_fill == FDL_BLOCK) {
            process_one_fdl_block(st, out_stereo, &written, out_cap_frames);
            st->in_fill = 0;
        }
    }
    return written;
}

int os_fdl2x_flush(OsFdl2x *st, float *out_stereo, int out_cap_frames) {
    if (!st || !out_stereo || out_cap_frames <= 0) return 0;
    int written = 0;
    int zeros_needed = st->delay_in_frames + (st->in_fill > 0 ? (FDL_BLOCK - st->in_fill) : 0);
    int tail_blocks = (zeros_needed + FDL_BLOCK - 1) / FDL_BLOCK;
    if (tail_blocks < 1) tail_blocks = 1;

    for (int b = 0; b < tail_blocks && written < out_cap_frames; b++) {
        if (st->in_fill < FDL_BLOCK) {
            memset(st->in_acc[0] + st->in_fill, 0, (size_t)(FDL_BLOCK - st->in_fill) * sizeof(double));
            memset(st->in_acc[1] + st->in_fill, 0, (size_t)(FDL_BLOCK - st->in_fill) * sizeof(double));
        }
        process_one_fdl_block(st, out_stereo, &written, out_cap_frames);
        st->in_fill = 0;
    }
    os_fdl2x_reset(st);
    return written;
}
