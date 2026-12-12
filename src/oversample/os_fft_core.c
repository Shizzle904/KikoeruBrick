/*
 * Pure C99 Radix-2 Cooley-Tukey FFT (float & double), modified Bessel I0,
 * Kaiser / Gaussian / Half-Band FIR designers, and cepstral minimum-phase conversion.
 */
#include "os_internal.h"
#include <stdlib.h>
#include <string.h>

double os_bessel_i0(double x) {
    double sum = 1.0;
    double term = 1.0;
    double half_x = 0.5 * x;
    for (int k = 1; k < 80; k++) {
        double r = half_x / (double)k;
        term *= r * r;
        sum += term;
        if (term < sum * 1e-16) break;
    }
    return sum;
}

static inline double os_sinc(double x) {
    if (fabs(x) < 1e-12) return 1.0;
    double px = M_PI * x;
    return sin(px) / px;
}

void os_fft_d(double *re, double *im, int n, int inverse) {
    /* Bit-reversal permutation */
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            double tr = re[i]; re[i] = re[j]; re[j] = tr;
            double ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    double sign = inverse ? 1.0 : -1.0;
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1;
        double ang = sign * (2.0 * M_PI / (double)len);
        double wlen_r = cos(ang);
        double wlen_i = sin(ang);
        for (int i = 0; i < n; i += len) {
            double wr = 1.0, wi = 0.0;
            for (int j = 0; j < half; j++) {
                int u = i + j;
                int v = u + half;
                double vr = re[v] * wr - im[v] * wi;
                double vi = re[v] * wi + im[v] * wr;
                re[v] = re[u] - vr;
                im[v] = im[u] - vi;
                re[u] += vr;
                im[u] += vi;
                double nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
    if (inverse) {
        double inv_n = 1.0 / (double)n;
        for (int i = 0; i < n; i++) {
            re[i] *= inv_n;
            im[i] *= inv_n;
        }
    }
}

void os_fft_f(float *re, float *im, int n, int inverse) {
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    double sign = inverse ? 1.0 : -1.0;
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1;
        double ang = sign * (2.0 * M_PI / (double)len);
        double wlen_r = cos(ang);
        double wlen_i = sin(ang);
        for (int i = 0; i < n; i += len) {
            double wr = 1.0, wi = 0.0;
            for (int j = 0; j < half; j++) {
                int u = i + j;
                int v = u + half;
                float fwr = (float)wr, fwi = (float)wi;
                float vr = re[v] * fwr - im[v] * fwi;
                float vi = re[v] * fwi + im[v] * fwr;
                re[v] = re[u] - vr;
                im[v] = im[u] - vi;
                re[u] += vr;
                im[u] += vi;
                double nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
    if (inverse) {
        float inv_n = 1.0f / (float)n;
        for (int i = 0; i < n; i++) {
            re[i] *= inv_n;
            im[i] *= inv_n;
        }
    }
}

void os_design_hb_kaiser(double *h, int taps, double beta, double dc_gain) {
    int mid = taps / 2;
    double inv_i0 = 1.0 / os_bessel_i0(beta);
    double sum_even = 0.0;
    for (int i = 0; i < taps; i++) {
        int k = i - mid;
        if (k == 0) {
            h[i] = 0.0; /* Set explicitly below so both polyphase branches have exact equal gain */
        } else if ((k & 1) == 0) {
            h[i] = 0.0;
        } else {
            double r = (double)k / (double)mid;
            double arg = 1.0 - r * r;
            double w = (arg > 0.0) ? os_bessel_i0(beta * sqrt(arg)) * inv_i0 : 0.0;
            h[i] = 0.5 * os_sinc(0.5 * (double)k) * w;
            sum_even += h[i];
        }
    }
    /* Normalize Branch 0 (non-zero taps) and Branch 1 (center tap) independently to 0.5 * dc_gain */
    double branch_gain = 0.5 * dc_gain;
    double scale_even = (sum_even != 0.0) ? (branch_gain / sum_even) : 1.0;
    for (int i = 0; i < taps; i++) h[i] *= scale_even;
    h[mid] = branch_gain;
}

void os_design_lp_kaiser(double *h, int taps, double fc_norm, double beta, double dc_gain) {
    double mid = 0.5 * (double)(taps - 1);
    double inv_i0 = 1.0 / os_bessel_i0(beta);
    double sum = 0.0;
    for (int i = 0; i < taps; i++) {
        double k = (double)i - mid;
        double r = (mid > 0.0) ? (k / mid) : 0.0;
        double arg = 1.0 - r * r;
        double w = (arg > 0.0) ? os_bessel_i0(beta * sqrt(arg)) * inv_i0 : 0.0;
        h[i] = 2.0 * fc_norm * os_sinc(2.0 * fc_norm * k) * w;
        sum += h[i];
    }
    double scale = (sum != 0.0) ? (dc_gain / sum) : 1.0;
    for (int i = 0; i < taps; i++) h[i] *= scale;
}

void os_design_lp_gauss(double *h, int taps, double fc_norm, double sigma_ratio, double dc_gain) {
    double mid = 0.5 * (double)(taps - 1);
    double denom = sigma_ratio * (mid > 0.0 ? mid : 1.0);
    double sum = 0.0;
    for (int i = 0; i < taps; i++) {
        double k = (double)i - mid;
        double z = k / denom;
        double w = exp(-0.5 * z * z);
        h[i] = 2.0 * fc_norm * os_sinc(2.0 * fc_norm * k) * w;
        sum += h[i];
    }
    double scale = (sum != 0.0) ? (dc_gain / sum) : 1.0;
    for (int i = 0; i < taps; i++) h[i] *= scale;
}

void os_to_min_phase(const double *h_lin, double *h_min, int taps, double dc_gain) {
    int nfft = 1024;
    while (nfft < taps * 16) nfft <<= 1;
    if (nfft > 65536) nfft = 65536;

    double *re = calloc((size_t)nfft, sizeof(double));
    double *im = calloc((size_t)nfft, sizeof(double));
    if (!re || !im) {
        free(re);
        free(im);
        memcpy(h_min, h_lin, (size_t)taps * sizeof(double));
        return;
    }

    for (int i = 0; i < taps; i++) re[i] = h_lin[i];
    os_fft_d(re, im, nfft, 0);

    double max_mag = 0.0;
    for (int i = 0; i < nfft; i++) {
        double m = hypot(re[i], im[i]);
        if (m > max_mag) max_mag = m;
    }
    double floor_mag = max_mag * 1e-8;
    if (floor_mag < 1e-15) floor_mag = 1e-15;

    for (int i = 0; i < nfft; i++) {
        double m = hypot(re[i], im[i]);
        if (m < floor_mag) m = floor_mag;
        re[i] = log(m);
        im[i] = 0.0;
    }
    os_fft_d(re, im, nfft, 1);

    /* Causal real cepstrum folding */
    for (int i = 1; i < nfft / 2; i++) {
        re[i] *= 2.0;
        im[i] = 0.0;
    }
    im[0] = 0.0;
    im[nfft / 2] = 0.0;
    for (int i = nfft / 2 + 1; i < nfft; i++) {
        re[i] = 0.0;
        im[i] = 0.0;
    }
    os_fft_d(re, im, nfft, 0);

    for (int i = 0; i < nfft; i++) {
        double er = exp(re[i]);
        double ai = im[i];
        re[i] = er * cos(ai);
        im[i] = er * sin(ai);
    }
    os_fft_d(re, im, nfft, 1);

    double sum = 0.0;
    for (int i = 0; i < taps; i++) {
        h_min[i] = re[i];
        sum += h_min[i];
    }
    double scale = (sum != 0.0) ? (dc_gain / sum) : 1.0;
    for (int i = 0; i < taps; i++) h_min[i] *= scale;

    free(re);
    free(im);
}
