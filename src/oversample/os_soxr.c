/*
 * Direction A: Decoupled libsoxr 33-bit VHQ Ultra-Steep oversampling backend:
 * - SOXR_32_BITQ + precision = 33.0 (~198 dB stopband, 64-bit internal double math)
 * - passband_end = 0.99 (preserves 20 Hz - 21.8 kHz flat with razor-sharp Nyquist cutoff)
 * - Supports Linear Phase (50%) and Intermediate Phase (25%, ultra-short pre-ringing)
 */
#include "os_internal.h"
#include <soxr.h>
#include <stdlib.h>
#include <string.h>

struct OsSoxr {
    soxr_t  soxr;
    int     factor;
    float   gain;
    float  *scaled_in;
    int     scaled_cap;
};

OsSoxr *os_soxr_create(int factor, int phase_mode, double gain) {
    if (factor < 2 || factor > 8) return NULL;
    OsSoxr *st = calloc(1, sizeof(*st));
    if (!st) return NULL;

    st->factor = factor;
    st->gain = (float)gain;

    unsigned long recipe = SOXR_32_BITQ;
    if (phase_mode == 1)      recipe |= SOXR_INTERMEDIATE_PHASE;
    else if (phase_mode == 2) recipe |= SOXR_MINIMUM_PHASE;
    else                      recipe |= SOXR_LINEAR_PHASE;

    soxr_io_spec_t io = soxr_io_spec(SOXR_FLOAT32_I, SOXR_FLOAT32_I);
    soxr_quality_spec_t q = soxr_quality_spec(recipe, 0);
    /* Push libsoxr to its maximum 33-bit double-precision accuracy & 99% steep passband */
    q.precision = 33.0;
    q.passband_end = 0.99;
    q.stopband_begin = 1.0;

    soxr_runtime_spec_t rt = soxr_runtime_spec(1);

    soxr_error_t err = NULL;
    st->soxr = soxr_create(1.0, (double)factor, 2, &err, &io, &q, &rt);
    if (err || !st->soxr) {
        if (st->soxr) soxr_delete(st->soxr);
        free(st);
        return NULL;
    }
    return st;
}

void os_soxr_destroy(OsSoxr *st) {
    if (!st) return;
    if (st->soxr) soxr_delete(st->soxr);
    free(st->scaled_in);
    free(st);
}

void os_soxr_reset(OsSoxr *st) {
    if (!st || !st->soxr) return;
    soxr_clear(st->soxr);
}

int os_soxr_max_out(const OsSoxr *st, int in_frames) {
    if (!st) return 0;
    return in_frames * st->factor + 8192;
}

int os_soxr_process(OsSoxr *st, const float *in_stereo, int in_frames,
                    float *out_stereo, int out_cap_frames) {
    if (!st || !st->soxr || !in_stereo || in_frames <= 0 || !out_stereo || out_cap_frames <= 0) {
        return 0;
    }

    const float *src = in_stereo;
    if (fabsf(st->gain - 1.0f) > 1e-6f) {
        if (in_frames > st->scaled_cap) {
            int ncap = st->scaled_cap ? st->scaled_cap : 2048;
            while (ncap < in_frames) ncap *= 2;
            float *nb = realloc(st->scaled_in, (size_t)ncap * 2u * sizeof(float));
            if (!nb) return 0;
            st->scaled_in = nb;
            st->scaled_cap = ncap;
        }
        float g = st->gain;
        int n2 = in_frames * 2;
        for (int i = 0; i < n2; i++) st->scaled_in[i] = in_stereo[i] * g;
        src = st->scaled_in;
    }

    int pos = 0;
    int written = 0;
    int stall_guard = 0;
    while (pos < in_frames && written < out_cap_frames) {
        size_t idone = 0, odone = 0;
        soxr_error_t err = soxr_process(st->soxr,
                                        src + (size_t)pos * 2u, (size_t)(in_frames - pos), &idone,
                                        out_stereo + (size_t)written * 2u, (size_t)(out_cap_frames - written), &odone);
        if (err) break;
        pos += (int)idone;
        written += (int)odone;
        if (idone == 0 && odone == 0) {
            if (++stall_guard >= 4) break;
        } else {
            stall_guard = 0;
        }
    }
    return written;
}

int os_soxr_flush(OsSoxr *st, float *out_stereo, int out_cap_frames) {
    if (!st || !st->soxr || !out_stereo || out_cap_frames <= 0) return 0;
    size_t odone = 0;
    soxr_error_t err = soxr_process(st->soxr,
                                    NULL, 0, NULL,
                                    out_stereo, (size_t)out_cap_frames, &odone);
    soxr_clear(st->soxr);
    if (err) return 0;
    return (int)odone;
}
