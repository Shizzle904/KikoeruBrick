/*
 * Frequency-domain 2x Overlap-Add FFT oversampler (Stage 1):
 * - Packs stereo L + j*R into a SINGLE complex FFT pass (2x faster for real FIR kernels!)
 * - Supports 1023-tap Gaussian-Sinc (N_fft=4096) and 16383-tap DPSS/Slepian Sinc (N_fft=65536).
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

struct OsFft2x {
    int    taps;
    int    block_in;    /* B input frames -> 2*B output frames per FFT */
    int    nfft;        /* power of 2 >= 2*B + taps - 1 */
    int    ovl_len;     /* taps - 1 */

    float *h_re;        /* Precomputed FFT(h) */
    float *h_im;
    float *buf_re;      /* Working FFT real (L) */
    float *buf_im;      /* Working FFT imag (R) */
    float *ovl_l;       /* Overlap tail L */
    float *ovl_r;       /* Overlap tail R */
    float *in_acc;      /* Pending input stereo accumulator (block_in frames) */
    int    in_fill;
    int    skip_out;    /* Trim initial group-delay zeros so track start stays crisp */
};

OsFft2x *os_fft2x_create(const double *h_double, int taps, int block_in_frames) {
    if (!h_double || taps < 16 || block_in_frames < 64) return NULL;
    int need = block_in_frames * 2 + taps - 1;
    int nfft = 256;
    while (nfft < need) nfft <<= 1;

    OsFft2x *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->taps = taps;
    st->block_in = block_in_frames;
    st->nfft = nfft;
    st->ovl_len = taps - 1;

    st->h_re   = calloc((size_t)nfft, sizeof(float));
    st->h_im   = calloc((size_t)nfft, sizeof(float));
    st->buf_re = calloc((size_t)nfft, sizeof(float));
    st->buf_im = calloc((size_t)nfft, sizeof(float));
    st->ovl_l  = calloc((size_t)st->ovl_len, sizeof(float));
    st->ovl_r  = calloc((size_t)st->ovl_len, sizeof(float));
    st->in_acc = calloc((size_t)block_in_frames * 2u, sizeof(float));

    double *tmp_re = calloc((size_t)nfft, sizeof(double));
    double *tmp_im = calloc((size_t)nfft, sizeof(double));
    if (!st->h_re || !st->h_im || !st->buf_re || !st->buf_im ||
        !st->ovl_l || !st->ovl_r || !st->in_acc || !tmp_re || !tmp_im) {
        free(tmp_re);
        free(tmp_im);
        os_fft2x_destroy(st);
        return NULL;
    }

    for (int i = 0; i < taps; i++) tmp_re[i] = h_double[i];
    os_fft_d(tmp_re, tmp_im, nfft, 0);
    for (int i = 0; i < nfft; i++) {
        st->h_re[i] = (float)tmp_re[i];
        st->h_im[i] = (float)tmp_im[i];
    }
    free(tmp_re);
    free(tmp_im);

    st->skip_out = taps / 2;
    return st;
}

void os_fft2x_destroy(OsFft2x *st) {
    if (!st) return;
    free(st->h_re);
    free(st->h_im);
    free(st->buf_re);
    free(st->buf_im);
    free(st->ovl_l);
    free(st->ovl_r);
    free(st->in_acc);
    free(st);
}

void os_fft2x_reset(OsFft2x *st) {
    if (!st) return;
    memset(st->ovl_l, 0, (size_t)st->ovl_len * sizeof(float));
    memset(st->ovl_r, 0, (size_t)st->ovl_len * sizeof(float));
    st->in_fill = 0;
    st->skip_out = st->taps / 2;
}

int os_fft2x_max_out(const OsFft2x *st, int in_frames) {
    if (!st) return 0;
    int total_in = st->in_fill + in_frames;
    int blocks = (total_in + st->block_in - 1) / st->block_in + 1;
    return blocks * st->block_in * 2 + st->ovl_len;
}

static int run_one_block(OsFft2x *st, int valid_in, float *out_stereo, int out_cap) {
    const int nfft = st->nfft;
    const int b2 = st->block_in * 2;
    const int ovl = st->ovl_len;
    float *re = st->buf_re;
    float *im = st->buf_im;

    memset(re, 0, (size_t)nfft * sizeof(float));
    memset(im, 0, (size_t)nfft * sizeof(float));
    /* Zero-stuff 2x: L in real part, R in imag part */
    for (int i = 0; i < valid_in; i++) {
        re[i * 2] = st->in_acc[i * 2];
        im[i * 2] = st->in_acc[i * 2 + 1];
    }

    os_fft_f(re, im, nfft, 0);
    const float *hr = st->h_re;
    const float *hi = st->h_im;
    for (int i = 0; i < nfft; i++) {
        float ar = re[i], ai = im[i];
        float br = hr[i], bi = hi[i];
        re[i] = ar * br - ai * bi;
        im[i] = ar * bi + ai * br;
    }
    os_fft_f(re, im, nfft, 1);

    /* Add overlap from previous block */
    int add_n = (ovl < nfft) ? ovl : nfft;
    for (int i = 0; i < add_n; i++) {
        re[i] += st->ovl_l[i];
        im[i] += st->ovl_r[i];
    }

    int out_n = valid_in * 2;
    int emit_start = 0;
    if (st->skip_out > 0) {
        if (st->skip_out >= out_n) {
            st->skip_out -= out_n;
            emit_start = out_n;
        } else {
            emit_start = st->skip_out;
            st->skip_out = 0;
        }
    }
    int produced = 0;
    for (int i = emit_start; i < out_n && produced < out_cap; i++) {
        out_stereo[produced * 2]     = re[i];
        out_stereo[produced * 2 + 1] = im[i];
        produced++;
    }

    /* Save overlap tail beyond b2 (only for full block_in calls) */
    if (valid_in == st->block_in) {
        for (int i = 0; i < ovl; i++) {
            st->ovl_l[i] = re[b2 + i];
            st->ovl_r[i] = im[b2 + i];
        }
    }
    return produced;
}

int os_fft2x_process(OsFft2x *st, const float *in_stereo, int in_frames,
                     float *out_stereo, int out_cap_frames) {
    if (!st || !in_stereo || in_frames <= 0 || !out_stereo || out_cap_frames <= 0) return 0;
    int total_out = 0;
    int pos = 0;
    while (pos < in_frames) {
        int space = st->block_in - st->in_fill;
        int take = (in_frames - pos < space) ? (in_frames - pos) : space;
        memcpy(st->in_acc + (size_t)st->in_fill * 2u,
               in_stereo + (size_t)pos * 2u,
               (size_t)take * 2u * sizeof(float));
        st->in_fill += take;
        pos += take;
        if (st->in_fill == st->block_in) {
            int p = run_one_block(st, st->block_in,
                                  out_stereo + (size_t)total_out * 2u,
                                  out_cap_frames - total_out);
            total_out += p;
            st->in_fill = 0;
        }
    }
    return total_out;
}

int os_fft2x_flush(OsFft2x *st, float *out_stereo, int out_cap_frames) {
    if (!st || !out_stereo || out_cap_frames <= 0) return 0;
    int total_out = 0;
    if (st->in_fill > 0) {
        /* Flush remaining partial block + filter group-delay tail */
        int nfft = st->nfft;
        int ovl = st->ovl_len;
        float *re = st->buf_re;
        float *im = st->buf_im;
        memset(re, 0, (size_t)nfft * sizeof(float));
        memset(im, 0, (size_t)nfft * sizeof(float));
        for (int i = 0; i < st->in_fill; i++) {
            re[i * 2] = st->in_acc[i * 2];
            im[i * 2] = st->in_acc[i * 2 + 1];
        }
        os_fft_f(re, im, nfft, 0);
        for (int i = 0; i < nfft; i++) {
            float ar = re[i], ai = im[i];
            float br = st->h_re[i], bi = st->h_im[i];
            re[i] = ar * br - ai * bi;
            im[i] = ar * bi + ai * br;
        }
        os_fft_f(re, im, nfft, 1);
        for (int i = 0; i < ovl && i < nfft; i++) {
            re[i] += st->ovl_l[i];
            im[i] += st->ovl_r[i];
        }
        int valid_out = st->in_fill * 2 + st->taps / 2;
        if (valid_out > nfft) valid_out = nfft;
        int start = st->skip_out;
        st->skip_out = 0;
        for (int i = start; i < valid_out && total_out < out_cap_frames; i++) {
            out_stereo[total_out * 2]     = re[i];
            out_stereo[total_out * 2 + 1] = im[i];
            total_out++;
        }
        st->in_fill = 0;
    } else if (st->ovl_len > 0) {
        int tail = st->taps / 2;
        if (tail > st->ovl_len) tail = st->ovl_len;
        int start = st->skip_out;
        st->skip_out = 0;
        for (int i = start; i < tail && total_out < out_cap_frames; i++) {
            out_stereo[total_out * 2]     = st->ovl_l[i];
            out_stereo[total_out * 2 + 1] = st->ovl_r[i];
            total_out++;
        }
    }
    os_fft2x_reset(st);
    return total_out;
}
