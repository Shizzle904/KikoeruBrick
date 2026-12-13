#ifndef ENGINE_H
#define ENGINE_H

#include "oversample/os_engine.h"

#define ENGINE_DAC_FMT_S16        (1u << 0)
#define ENGINE_DAC_FMT_S24        (1u << 1)
#define ENGINE_DAC_FMT_S32        (1u << 2)
#define ENGINE_DAC_FMT_DSD_U32_BE (1u << 3)
#define ENGINE_DAC_FMT_DSD_U32_LE (1u << 4)
#define ENGINE_DAC_FMT_DSD_U16_BE (1u << 5)
#define ENGINE_DAC_FMT_DSD_U16_LE (1u << 6)
#define ENGINE_DAC_FMT_DSD_USBRAW (1u << 8)

typedef struct {
    int work_id;
    int api_track_index;
    double duration;
    char title[512];
    char stream_url[1024];
} EngineTrack;

typedef struct {
    int valid;
    int track_idx;
    int work_id;
    int api_track_index;
    int paused;
    int buffering;
    int ended;
    double elapsed;
    double dur;
    int generation;
    char error[128];
} EngineSnap;

typedef enum {
    ENGINE_ROUTE_DMIX = 0,
    ENGINE_ROUTE_BUILTIN_DIRECT = 1,
    ENGINE_ROUTE_USB = 2
} EngineAudioRoute;

typedef struct {
    EngineAudioRoute out_route;       /* DMIX / BUILTIN_DIRECT / USB */
    int          use_usb;             /* 1 = route to USB DAC, 0 = built-in speaker/codec */
    int          allow_dsd;           /* 1 = USB DAC allows Native DSD / DoP; 0 = built-in PCM only */
    int          card_index;          /* ALSA card index (>= 0) when direct route is active */
    int          hi_res_32bit;        /* 1 = prefer 32/24-bit lossless direct, 0 = standard 16-bit */
    int          native_rate;         /* 1 = match track native rate against supported_rates */
    int          supported_rates[16];
    int          num_supported_rates;
    unsigned int dac_fmt_mask;        /* ENGINE_DAC_FMT_* (PCM + Native DSD) */
    int          max_native_dsd_osr;  /* 0 = none, 64 / 128 / 256 */
    int          sw_vol_fallback;     /* 1 = DAC uses software volume (disables DoP) */
    OsOutMode    oversample_out_mode; /* Decoupled Stage-2 output engine */
    OsFilter     oversample_filter;   /* Decoupled Stage-1 pre-filter */
    OsMult       oversample_mult;     /* Target PCM multiplier (2x / 4x / Max) */
    OsDsdMode    oversample_dsd_mode; /* OS_DSD_MODE_NATIVE (default) / OS_DSD_MODE_DOP */
    int          oversample_headroom; /* OsHeadroomMode: 0=off, 1=static -1.5dB, 2=dynamic True-Peak */
} EngineAudioConfig;

typedef struct {
    EngineAudioRoute out_route;
    int    using_usb;
    int    card_index;
    int    sample_rate;         /* Active output sample rate (Hz) */
    int    bit_depth;           /* Active SDL output bit depth: 16 or 32 */
    int    hw_bit_depth;        /* Verified kernel hw_params bit depth: 16, 24, or 32 */
    int    direct_hw;           /* 1 = direct hw:N,0, 0 = plughw/default */
    int    is_float;            /* 1 = 32-bit float, 0 = integer PCM */
    OsOutMode os_out_mode;      /* Active output engine on current track */
    OsFilter  os_filter;        /* Active pre-filter on current track */
    int       os_factor;        /* Active oversampling factor (1,2,4,8,64,128,256) */
    int    os_is_dop;           /* 1 = active DoP DSD stream */
    int    os_is_native_dsd;    /* 1 = active ALSA direct Native DSD stream */
    int    playing_valid;       /* 1 if a track is currently loaded */
    char   src_codec[16];       /* Probed source format: WAV/FLAC/MP3/OPUS/AAC/STREAM */
    int    src_sample_rate;     /* Probed native track sample rate (Hz, 0 if unknown) */
    int    src_bit_depth;       /* Probed native bit depth (16/24/32, 0 if lossy/unknown) */
    int    src_channels;        /* Probed channel count (1/2, 0 if unknown) */
    int    src_bitrate_kbps;    /* Probed or estimated bitrate in kbps (0 if unknown) */
} EngineAudioInfo;

typedef enum {
    REPEAT_NONE = 0,
    REPEAT_ONE,
    REPEAT_ALL,
    REPEAT_COUNT
} RepeatMode;

int        engine_init(void);
void       engine_shutdown(void);
int        engine_reconfigure_audio(const EngineAudioConfig *cfg, int force_pause);
void       engine_get_audio_info(EngineAudioInfo *out);
void       engine_start_queue(const EngineTrack *tracks, int count, int start_idx, double seek_sec);
void       engine_stop(void);
void       engine_toggle_pause(void);
void       engine_set_pause(int paused);
void       engine_next(void);
void       engine_prev(void);
void       engine_seek(double delta_sec);
void       engine_seek_to(double target_sec);
void       engine_jump_track(int track_idx, double seek_sec);
void       engine_set_repeat(RepeatMode mode);
RepeatMode engine_get_repeat(void);
void       engine_set_gain(float gain);
void       engine_set_vu_enabled(int enabled);
void       engine_tick(unsigned int now_ms);
void       engine_snapshot(EngineSnap *out);
void       engine_get_vu(float *out_l, float *out_r);

#endif
