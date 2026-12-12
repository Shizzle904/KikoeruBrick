/*
 * Direction A: Decoupled r8brain-free-src 64-bit Double-Precision Extreme backend:
 * - Aleksey Vaneev's CDSPResampler pushed to maximum spec:
 *     ReqTransBand = 0.5% (~110 Hz ultra-steep transition)
 *     ReqAtten     = 218.0 dB (maximum supported stopband attenuation in 64-bit double)
 * - Supports Linear Phase (reference transparent) and Minimum Phase (zero pre-ringing)
 * - Compiled with -fno-exceptions -fno-rtti -DR8B_PFFFT_DOUBLE=1 (ARM64 NEON).
 */
#include "os_internal.h"
#include "CDSPResampler.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const int R8B_MAX_CHUNK = 1024;

struct OsR8b {
    r8b::CDSPResampler *res_l;
    r8b::CDSPResampler *res_r;
    int                 factor;
    double              gain;
    int64_t             total_in;
    int64_t             total_out;
    double              in_l[R8B_MAX_CHUNK];
    double              in_r[R8B_MAX_CHUNK];
};

extern "C" {

OsR8b *os_r8b_create(int factor, int min_phase, double gain) {
    if (factor < 2 || factor > 8) return NULL;
    OsR8b *st = (OsR8b *)calloc(1, sizeof(OsR8b));
    if (!st) return NULL;

    st->factor = factor;
    st->gain = gain;

    const r8b::EDSPFilterPhaseResponse phase =
        min_phase ? r8b::fprMinPhase : r8b::fprLinearPhase;

    /* Maximum r8brain precision: 0.5% ultra-steep transition band & 218.0 dB stopband attenuation */
    st->res_l = new r8b::CDSPResampler(44100.0, 44100.0 * (double)factor,
                                       R8B_MAX_CHUNK, 0.5, 218.0, phase);
    st->res_r = new r8b::CDSPResampler(44100.0, 44100.0 * (double)factor,
                                       R8B_MAX_CHUNK, 0.5, 218.0, phase);
    if (!st->res_l || !st->res_r) {
        os_r8b_destroy(st);
        return NULL;
    }
    return st;
}

void os_r8b_destroy(OsR8b *st) {
    if (!st) return;
    delete st->res_l;
    delete st->res_r;
    free(st);
}

void os_r8b_reset(OsR8b *st) {
    if (!st) return;
    if (st->res_l) st->res_l->clear();
    if (st->res_r) st->res_r->clear();
    st->total_in = 0;
    st->total_out = 0;
}

int os_r8b_max_out(const OsR8b *st, int in_frames) {
    if (!st) return 0;
    return in_frames * st->factor + 16384;
}

int os_r8b_process(OsR8b *st, const float *in_stereo, int in_frames,
                   float *out_stereo, int out_cap_frames) {
    if (!st || !st->res_l || !st->res_r || !in_stereo || in_frames <= 0 ||
        !out_stereo || out_cap_frames <= 0) {
        return 0;
    }

    int written = 0;
    int pos = 0;
    const double g = st->gain;
    while (pos < in_frames && written < out_cap_frames) {
        int chunk = in_frames - pos;
        if (chunk > R8B_MAX_CHUNK) chunk = R8B_MAX_CHUNK;

        for (int i = 0; i < chunk; i++) {
            st->in_l[i] = (double)in_stereo[(pos + i) * 2] * g;
            st->in_r[i] = (double)in_stereo[(pos + i) * 2 + 1] * g;
        }

        double *op_l = NULL;
        double *op_r = NULL;
        int nl = st->res_l->process(st->in_l, chunk, op_l);
        int nr = st->res_r->process(st->in_r, chunk, op_r);
        int n = (nl < nr) ? nl : nr;
        if (n > out_cap_frames - written) n = out_cap_frames - written;
        if (n > 0 && op_l && op_r) {
            float *dst = out_stereo + (size_t)written * 2u;
            for (int i = 0; i < n; i++) {
                dst[i * 2]     = (float)op_l[i];
                dst[i * 2 + 1] = (float)op_r[i];
            }
            written += n;
        }
        st->total_in += chunk;
        st->total_out += n;
        pos += chunk;
    }
    return written;
}

int os_r8b_flush(OsR8b *st, float *out_stereo, int out_cap_frames) {
    if (!st || !st->res_l || !st->res_r || !out_stereo || out_cap_frames <= 0) return 0;

    int written = 0;
    int64_t target_out = st->total_in * (int64_t)st->factor;
    int fed_zeros = 0;
    const int max_zero_in = 16384;

    while (st->total_out < target_out && fed_zeros < max_zero_in && written < out_cap_frames) {
        int chunk = 256;
        if (fed_zeros + chunk > max_zero_in) chunk = max_zero_in - fed_zeros;
        memset(st->in_l, 0, (size_t)chunk * sizeof(double));
        memset(st->in_r, 0, (size_t)chunk * sizeof(double));

        double *op_l = NULL;
        double *op_r = NULL;
        int nl = st->res_l->process(st->in_l, chunk, op_l);
        int nr = st->res_r->process(st->in_r, chunk, op_r);
        int n = (nl < nr) ? nl : nr;
        int64_t remain = target_out - st->total_out;
        if ((int64_t)n > remain) n = (int)remain;
        if (n > out_cap_frames - written) n = out_cap_frames - written;
        if (n > 0 && op_l && op_r) {
            float *dst = out_stereo + (size_t)written * 2u;
            for (int i = 0; i < n; i++) {
                dst[i * 2]     = (float)op_l[i];
                dst[i * 2 + 1] = (float)op_r[i];
            }
            written += n;
            st->total_out += n;
        }
        fed_zeros += chunk;
    }

    os_r8b_reset(st);
    return written;
}

} /* extern "C" */
