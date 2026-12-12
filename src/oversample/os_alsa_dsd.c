/*
 * Runtime-dlopen ALSA Native DSD Backend for Trimui Brick (Linux AArch64)
 * Resolves snd_pcm_* symbols from /usr/lib64/libasound.so.2 at runtime and uses
 * snd_pcm_format_value("DSD_U32_BE"...) so enum values never drift across ALSA versions.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "os_alsa_dsd.h"
#include "os_usb_dsd.h"
#include "os_engine.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Opaque ALSA types (ABI-stable pointers) */
typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;

#define ALSA_STREAM_PLAYBACK      0
#define ALSA_ACCESS_RW_INTERLEAVED 3

typedef int (*fn_pcm_open)(snd_pcm_t **, const char *, int, int);
typedef int (*fn_pcm_close)(snd_pcm_t *);
typedef int (*fn_pcm_drop)(snd_pcm_t *);
typedef int (*fn_pcm_prepare)(snd_pcm_t *);
typedef int (*fn_pcm_recover)(snd_pcm_t *, int, int);
typedef snd_pcm_sframes_t (*fn_pcm_writei)(snd_pcm_t *, const void *, snd_pcm_uframes_t);
typedef int (*fn_pcm_format_value)(const char *);
typedef int (*fn_hw_malloc)(snd_pcm_hw_params_t **);
typedef void (*fn_hw_free)(snd_pcm_hw_params_t *);
typedef int (*fn_hw_any)(snd_pcm_t *, snd_pcm_hw_params_t *);
typedef int (*fn_hw_set_access)(snd_pcm_t *, snd_pcm_hw_params_t *, int);
typedef int (*fn_hw_set_format)(snd_pcm_t *, snd_pcm_hw_params_t *, int);
typedef int (*fn_hw_set_channels)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned int);
typedef int (*fn_hw_set_rate_near)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned int *, int *);
typedef int (*fn_hw_set_buffer_time_near)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned int *, int *);
typedef int (*fn_hw_set_period_time_near)(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned int *, int *);
typedef int (*fn_hw_get_period_size)(const snd_pcm_hw_params_t *, snd_pcm_uframes_t *, int *);
typedef int (*fn_hw_apply)(snd_pcm_t *, snd_pcm_hw_params_t *);

typedef struct {
    void *dl;
    int   loaded;
    fn_pcm_open                pcm_open;
    fn_pcm_close               pcm_close;
    fn_pcm_drop                pcm_drop;
    fn_pcm_prepare             pcm_prepare;
    fn_pcm_recover             pcm_recover;
    fn_pcm_writei              pcm_writei;
    fn_pcm_format_value        pcm_format_value;
    fn_hw_malloc               hw_malloc;
    fn_hw_free                 hw_free;
    fn_hw_any                  hw_any;
    fn_hw_set_access           hw_set_access;
    fn_hw_set_format           hw_set_format;
    fn_hw_set_channels         hw_set_channels;
    fn_hw_set_rate_near        hw_set_rate_near;
    fn_hw_set_buffer_time_near hw_set_buffer_time_near;
    fn_hw_set_period_time_near hw_set_period_time_near;
    fn_hw_get_period_size      hw_get_period_size;
    fn_hw_apply                hw_apply;
} AlsaApi;

static AlsaApi g_alsa;
static pthread_mutex_t g_alsa_mu = PTHREAD_MUTEX_INITIALIZER;

static int load_alsa_api(void) {
    pthread_mutex_lock(&g_alsa_mu);
    if (g_alsa.loaded) {
        int ok = (g_alsa.dl != NULL);
        pthread_mutex_unlock(&g_alsa_mu);
        return ok;
    }
    g_alsa.loaded = 1;
    void *dl = dlopen("libasound.so.2", RTLD_LAZY);
    if (!dl) dl = dlopen("/usr/lib64/libasound.so.2", RTLD_LAZY);
    if (!dl) dl = dlopen("libasound.so", RTLD_LAZY);
    if (!dl) {
        pthread_mutex_unlock(&g_alsa_mu);
        return 0;
    }

#define LOAD_SYM(field, sym) \
    do { g_alsa.field = dlsym(dl, sym); if (!g_alsa.field) goto fail; } while (0)

    LOAD_SYM(pcm_open,                "snd_pcm_open");
    LOAD_SYM(pcm_close,               "snd_pcm_close");
    LOAD_SYM(pcm_drop,                "snd_pcm_drop");
    LOAD_SYM(pcm_prepare,             "snd_pcm_prepare");
    LOAD_SYM(pcm_recover,             "snd_pcm_recover");
    LOAD_SYM(pcm_writei,              "snd_pcm_writei");
    LOAD_SYM(pcm_format_value,        "snd_pcm_format_value");
    LOAD_SYM(hw_malloc,               "snd_pcm_hw_params_malloc");
    LOAD_SYM(hw_free,                 "snd_pcm_hw_params_free");
    LOAD_SYM(hw_any,                  "snd_pcm_hw_params_any");
    LOAD_SYM(hw_set_access,           "snd_pcm_hw_params_set_access");
    LOAD_SYM(hw_set_format,           "snd_pcm_hw_params_set_format");
    LOAD_SYM(hw_set_channels,         "snd_pcm_hw_params_set_channels");
    LOAD_SYM(hw_set_rate_near,        "snd_pcm_hw_params_set_rate_near");
    LOAD_SYM(hw_set_buffer_time_near, "snd_pcm_hw_params_set_buffer_time_near");
    LOAD_SYM(hw_set_period_time_near, "snd_pcm_hw_params_set_period_time_near");
    LOAD_SYM(hw_get_period_size,      "snd_pcm_hw_params_get_period_size");
    LOAD_SYM(hw_apply,                "snd_pcm_hw_params");
#undef LOAD_SYM

    g_alsa.dl = dl;
    pthread_mutex_unlock(&g_alsa_mu);
    return 1;

fail:
    dlclose(dl);
    g_alsa.dl = NULL;
    pthread_mutex_unlock(&g_alsa_mu);
    return 0;
}

static const char *native_fmt_name(unsigned int bit, int *out_bpf) {
    if (bit == OS_DAC_FMT_DSD_U32_BE) { *out_bpf = 8; return "DSD_U32_BE"; }
    if (bit == OS_DAC_FMT_DSD_U32_LE) { *out_bpf = 8; return "DSD_U32_LE"; }
    if (bit == OS_DAC_FMT_DSD_U16_BE) { *out_bpf = 4; return "DSD_U16_BE"; }
    if (bit == OS_DAC_FMT_DSD_U16_LE) { *out_bpf = 4; return "DSD_U16_LE"; }
    return NULL;
}

struct OsAlsaDsdDev {
    snd_pcm_t        *pcm;
    OsUsbDsdDev      *usb;     /* non-NULL when using userspace usbdevfs UAC2 Raw DSD */
    int               rate;
    int               bytes_per_frame;
    int               period_frames;
    OsAlsaDsdCallback cb;
    void             *userdata;
    uint8_t          *buf;
    int               buf_bytes;

    pthread_t         thr;
    int               thr_ok;
    volatile int      quit;
    volatile int      paused;
};

static void *alsa_dsd_writer_thread(void *arg) {
    OsAlsaDsdDev *d = (OsAlsaDsdDev *)arg;
    /* Try gentle real-time priority (best-effort; silently ignored without CAP_SYS_NICE) */
    struct sched_param sp;
    sp.sched_priority = 10;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    while (!d->quit) {
        if (d->paused) {
            /* Keep DAC DSD clock locked with silent 0x69 idle pattern to eliminate click/pop */
            memset(d->buf, 0x69, (size_t)d->buf_bytes);
        } else if (d->cb) {
            d->cb(d->userdata, d->buf, d->buf_bytes);
        } else {
            memset(d->buf, 0x69, (size_t)d->buf_bytes);
        }

        const uint8_t *p = d->buf;
        snd_pcm_uframes_t rem = (snd_pcm_uframes_t)d->period_frames;
        while (rem > 0 && !d->quit) {
            snd_pcm_sframes_t n = g_alsa.pcm_writei(d->pcm, p, rem);
            if (n > 0) {
                p += (size_t)n * (size_t)d->bytes_per_frame;
                rem -= (snd_pcm_uframes_t)n;
            } else if (n == -EAGAIN) {
                usleep(1000);
            } else {
                int rc = g_alsa.pcm_recover(d->pcm, (int)n, 1);
                if (rc < 0) {
                    /* Device disconnected or unrecoverable error — yield cleanly */
                    usleep(15000);
                    break;
                }
            }
        }
    }
    return NULL;
}

static OsAlsaDsdDev *open_usb_raw_wrapper(int card_index, int rate,
                                          OsAlsaDsdCallback cb, void *userdata) {
    OsUsbDsdDev *u = os_usb_dsd_open(card_index, rate, cb, userdata);
    if (!u) return NULL;
    OsAlsaDsdDev *d = calloc(1, sizeof(*d));
    if (!d) {
        os_usb_dsd_close(u);
        return NULL;
    }
    d->usb = u;
    d->rate = os_usb_dsd_rate(u);
    d->bytes_per_frame = os_usb_dsd_bytes_per_frame(u);
    d->paused = 1;
    return d;
}

OsAlsaDsdDev *os_alsa_dsd_open(int card_index, unsigned int native_fmt_bit, int rate,
                               OsAlsaDsdCallback cb, void *userdata) {
    if (card_index < 0 || rate < 44100 || !cb) return NULL;

    /* Explicit userspace usbdevfs UAC2 Raw DSD path (Linux 4.9 Format: SPECIAL DACs) */
    if ((native_fmt_bit & OS_DAC_FMT_DSD_USBRAW) != 0u) {
        return open_usb_raw_wrapper(card_index, rate, cb, userdata);
    }

    unsigned int wire_fmt = native_fmt_bit & OS_DAC_FMT_NATIVE_DSD_MASK;
    if (!load_alsa_api()) {
        return open_usb_raw_wrapper(card_index, rate, cb, userdata);
    }

    int bpf = 0;
    const char *fname = native_fmt_name(wire_fmt, &bpf);
    if (!fname) return NULL;

    int alsa_fmt = g_alsa.pcm_format_value(fname);
    if (alsa_fmt < 0) return NULL;

    char dev_name[32];
    snprintf(dev_name, sizeof(dev_name), "hw:%d,0", card_index);

    snd_pcm_t *pcm = NULL;
    if (g_alsa.pcm_open(&pcm, dev_name, ALSA_STREAM_PLAYBACK, 0) < 0 || !pcm) {
        return NULL;
    }

    snd_pcm_hw_params_t *hw = NULL;
    if (g_alsa.hw_malloc(&hw) < 0 || !hw) {
        g_alsa.pcm_close(pcm);
        return NULL;
    }

    unsigned int u_rate = (unsigned int)rate;
    unsigned int buf_us = 180000u; /* 180 ms total ring for rock-solid DSD128/256 */
    unsigned int per_us = 45000u;  /* 45 ms per period (4 periods) */
    int dir = 0;
    snd_pcm_uframes_t per_frames = 0;

    if (g_alsa.hw_any(pcm, hw) < 0 ||
        g_alsa.hw_set_access(pcm, hw, ALSA_ACCESS_RW_INTERLEAVED) < 0 ||
        g_alsa.hw_set_format(pcm, hw, alsa_fmt) < 0 ||
        g_alsa.hw_set_channels(pcm, hw, 2u) < 0 ||
        g_alsa.hw_set_rate_near(pcm, hw, &u_rate, &dir) < 0) {
        goto fail_hw;
    }
    /* Verify exact rate match (Native DSD must never be implicitly resampled) */
    if ((int)u_rate != rate) goto fail_hw;

    g_alsa.hw_set_buffer_time_near(pcm, hw, &buf_us, &dir);
    g_alsa.hw_set_period_time_near(pcm, hw, &per_us, &dir);
    if (g_alsa.hw_apply(pcm, hw) < 0) goto fail_hw;

    if (g_alsa.hw_get_period_size(hw, &per_frames, &dir) < 0 || per_frames < 256) {
        per_frames = (snd_pcm_uframes_t)(rate / 25);
        if (per_frames < 512) per_frames = 512;
    }
    if (per_frames > 16384) per_frames = 16384;
    g_alsa.hw_free(hw);
    hw = NULL;

    if (g_alsa.pcm_prepare(pcm) < 0) {
        g_alsa.pcm_close(pcm);
        return NULL;
    }

    OsAlsaDsdDev *d = calloc(1, sizeof(*d));
    if (!d) {
        g_alsa.pcm_close(pcm);
        return NULL;
    }
    d->pcm = pcm;
    d->rate = (int)u_rate;
    d->bytes_per_frame = bpf;
    d->period_frames = (int)per_frames;
    d->cb = cb;
    d->userdata = userdata;
    d->buf_bytes = d->period_frames * d->bytes_per_frame;
    d->buf = malloc((size_t)d->buf_bytes);
    if (!d->buf) {
        g_alsa.pcm_close(pcm);
        free(d);
        return NULL;
    }
    memset(d->buf, 0x69, (size_t)d->buf_bytes);
    d->paused = 1;

    if (pthread_create(&d->thr, NULL, alsa_dsd_writer_thread, d) != 0) {
        free(d->buf);
        g_alsa.pcm_close(pcm);
        free(d);
        return NULL;
    }
    d->thr_ok = 1;
    return d;

fail_hw:
    if (hw) g_alsa.hw_free(hw);
    g_alsa.pcm_close(pcm);
    /* Fallback: if ALSA rejected Native DSD (missing kernel quirk), try usbdevfs UAC2 Raw DSD */
    return open_usb_raw_wrapper(card_index, rate, cb, userdata);
}

void os_alsa_dsd_close(OsAlsaDsdDev *dev) {
    if (!dev) return;
    if (dev->usb) {
        os_usb_dsd_close(dev->usb);
        dev->usb = NULL;
        free(dev);
        return;
    }
    dev->quit = 1;
    if (dev->thr_ok) {
        pthread_join(dev->thr, NULL);
        dev->thr_ok = 0;
    }
    if (dev->pcm) {
        if (g_alsa.pcm_drop) g_alsa.pcm_drop(dev->pcm);
        if (g_alsa.pcm_close) g_alsa.pcm_close(dev->pcm);
        dev->pcm = NULL;
    }
    free(dev->buf);
    free(dev);
}

void os_alsa_dsd_pause(OsAlsaDsdDev *dev, int pause_on) {
    if (!dev) return;
    if (dev->usb) {
        os_usb_dsd_pause(dev->usb, pause_on);
        return;
    }
    dev->paused = pause_on ? 1 : 0;
}

int os_alsa_dsd_bytes_per_frame(const OsAlsaDsdDev *dev) {
    return dev ? dev->bytes_per_frame : 8;
}

int os_alsa_dsd_rate(const OsAlsaDsdDev *dev) {
    return dev ? dev->rate : 0;
}
