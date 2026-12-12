/*
 * Direction D (#3): Dynamic Look-Ahead True-Peak ISP Limiter.
 *
 * Operates on the oversampled float stereo stream (2x-8x, where samples ARE true peaks
 * per ITU-R BS.1770-4):
 * - 100% bit-transparent (gain == 1.000000, 0.000 dB) whenever true peak <= -0.10 dBFS
 * - 1.5 ms look-ahead delay line + O(1)-amortized sliding-window max peak detector
 * - Smooth attack over the look-ahead window before the peak exits, holding output
 *   strictly <= -0.05 dBFS (0.99426), followed by transparent 60 ms release back to 1.0.
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

#define LIM_THRESH  0.988553f  /* -0.10 dBFS: below this, gain stays exact 1.0 */
#define LIM_CEIL    0.994260f  /* -0.05 dBFS: hard output ceiling */

struct OsLimiter {
    int      delay;       /* look-ahead frames (~1.5 ms, clamped 64..512) */
    int      pos;         /* ring write/read index in [0, delay) */
    int      filled;      /* samples buffered during initial startup fill */
    float   *ring;        /* delay * 2 floats (stereo) */
    float   *peak_ring;   /* delay floats: per-slot max(|L|, |R|) */
    int     *dq_idx;      /* monotonic deque indices (ring capacity = delay + 1) */
    float   *dq_val;      /* monotonic deque peak values */
    int      dq_head;
    int      dq_tail;
    int      dq_cap;
    int64_t  sample_seq;  /* monotonically increasing sample counter */
    double   gain;        /* current envelope gain in (0, 1.0] */
    double   atk_coeff;
    double   rel_coeff;
};

OsLimiter *os_limiter_create(int out_rate_hz) {
    if (out_rate_hz < 8000) out_rate_hz = 48000;
    int d = (out_rate_hz * 15) / 10000; /* 1.5 ms */
    if (d < 64) d = 64;
    if (d > 512) d = 512;

    OsLimiter *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->delay = d;
    st->dq_cap = d + 2;
    st->ring = calloc((size_t)d * 2u, sizeof(float));
    st->peak_ring = calloc((size_t)d, sizeof(float));
    st->dq_idx = calloc((size_t)st->dq_cap, sizeof(int));
    st->dq_val = calloc((size_t)st->dq_cap, sizeof(float));
    if (!st->ring || !st->peak_ring || !st->dq_idx || !st->dq_val) {
        os_limiter_destroy(st);
        return NULL;
    }

    /* Fast attack within ~0.5 ms (3x faster than 1.5 ms look-ahead) & smooth 60 ms release */
    double atk_samples = (double)d * 0.25;
    if (atk_samples < 8.0) atk_samples = 8.0;
    double rel_samples = (double)out_rate_hz * 0.060;
    if (rel_samples < 512.0) rel_samples = 512.0;

    st->atk_coeff = 1.0 - exp(-1.0 / atk_samples);
    st->rel_coeff = 1.0 - exp(-1.0 / rel_samples);
    os_limiter_reset(st);
    return st;
}

void os_limiter_destroy(OsLimiter *st) {
    if (!st) return;
    free(st->ring);
    free(st->peak_ring);
    free(st->dq_idx);
    free(st->dq_val);
    free(st);
}

void os_limiter_reset(OsLimiter *st) {
    if (!st) return;
    memset(st->ring, 0, (size_t)st->delay * 2u * sizeof(float));
    memset(st->peak_ring, 0, (size_t)st->delay * sizeof(float));
    st->pos = 0;
    st->filled = 0;
    st->dq_head = 0;
    st->dq_tail = 0;
    st->sample_seq = 0;
    st->gain = 1.0;
}

int os_limiter_delay(const OsLimiter *st) {
    return st ? st->delay : 0;
}

static inline float limiter_push_peak(OsLimiter *st, float pk) {
    int seq = (int)(st->sample_seq & 0x3FFFFFFF);
    int cap = st->dq_cap;
    /* Evict elements older than look-ahead window */
    while (st->dq_head != st->dq_tail) {
        int age = (seq - st->dq_idx[st->dq_head]) & 0x3FFFFFFF;
        if (age >= st->delay) {
            st->dq_head++;
            if (st->dq_head >= cap) st->dq_head = 0;
        } else {
            break;
        }
    }
    /* Maintain decreasing monotonic deque */
    while (st->dq_head != st->dq_tail) {
        int last = st->dq_tail - 1;
        if (last < 0) last = cap - 1;
        if (st->dq_val[last] <= pk) {
            st->dq_tail = last;
        } else {
            break;
        }
    }
    st->dq_idx[st->dq_tail] = seq;
    st->dq_val[st->dq_tail] = pk;
    st->dq_tail++;
    if (st->dq_tail >= cap) st->dq_tail = 0;
    st->sample_seq++;
    return st->dq_val[st->dq_head];
}

int os_limiter_process(OsLimiter *st, float *in_out_stereo, int frames) {
    if (!st || !in_out_stereo || frames <= 0) return frames;

    const int d = st->delay;
    const double atk = st->atk_coeff;
    const double rel = st->rel_coeff;
    double g = st->gain;
    int pos = st->pos;
    int out_n = 0;

    for (int i = 0; i < frames; i++) {
        float in_l = in_out_stereo[i * 2];
        float in_r = in_out_stereo[i * 2 + 1];
        float al = fabsf(in_l), ar = fabsf(in_r);
        float pk = (al > ar) ? al : ar;
        float win_max = limiter_push_peak(st, pk);

        double tgt = (win_max > LIM_THRESH) ? ((double)LIM_CEIL / (double)win_max) : 1.0;
        if (tgt < g) {
            g += (tgt - g) * atk;
            if (g < tgt) g = tgt;
        } else if (g < 1.0) {
            g += (tgt - g) * rel;
            if (1.0 - g < 1e-6) g = 1.0;
        }

        float dl = st->ring[pos * 2];
        float dr = st->ring[pos * 2 + 1];
        st->ring[pos * 2]     = in_l;
        st->ring[pos * 2 + 1] = in_r;
        pos++;
        if (pos >= d) pos = 0;

        if (st->filled < d) {
            st->filled++;
        } else {
            /* Safety guarantee: if delayed sample itself still exceeds ceil, duck instantaneously */
            float dal = fabsf(dl), dar = fabsf(dr);
            float dpk = (dal > dar) ? dal : dar;
            double eff_g = g;
            if (dpk * (float)eff_g > LIM_CEIL && dpk > 1e-9f) {
                eff_g = (double)LIM_CEIL / (double)dpk;
                if (eff_g < g) g = eff_g;
            }
            if (eff_g < 0.999999) {
                in_out_stereo[out_n * 2]     = (float)((double)dl * eff_g);
                in_out_stereo[out_n * 2 + 1] = (float)((double)dr * eff_g);
            } else {
                in_out_stereo[out_n * 2]     = dl;
                in_out_stereo[out_n * 2 + 1] = dr;
            }
            out_n++;
        }
    }

    st->pos = pos;
    st->gain = g;
    return out_n;
}

int os_limiter_flush(OsLimiter *st, float *out_stereo, int out_cap_frames) {
    if (!st || !out_stereo || out_cap_frames <= 0 || st->filled <= 0) return 0;
    int n = st->filled;
    if (n > out_cap_frames) n = out_cap_frames;
    /* Feed n zero frames to drain the remaining look-ahead delay line cleanly */
    memset(out_stereo, 0, (size_t)n * 2u * sizeof(float));
    int got = os_limiter_process(st, out_stereo, n);
    os_limiter_reset(st);
    return got;
}
