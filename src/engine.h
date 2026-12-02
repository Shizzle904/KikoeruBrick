#ifndef ENGINE_H
#define ENGINE_H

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

typedef struct {
    int use_usb;             /* 1 = route to USB DAC, 0 = built-in speaker/codec */
    int card_index;          /* ALSA card index (>= 1) when use_usb == 1 */
    int hi_res_32bit;        /* 1 = prefer F32 -> S32 -> S16 on USB DAC */
    int native_rate;         /* 1 = match track native rate against supported_rates */
    int supported_rates[16];
    int num_supported_rates;
} EngineAudioConfig;

typedef struct {
    int  using_usb;
    int  card_index;
    int  sample_rate;         /* Active output sample rate (Hz) */
    int  bit_depth;           /* Active output bit depth: 16 or 32 */
    int  is_float;            /* 1 = 32-bit float, 0 = integer PCM */
    int  playing_valid;       /* 1 if a track is currently loaded */
    char src_codec[16];       /* Probed source format: WAV/FLAC/MP3/OPUS/AAC/STREAM */
    int  src_sample_rate;     /* Probed native track sample rate (Hz, 0 if unknown) */
    int  src_bit_depth;       /* Probed native bit depth (16/24/32, 0 if lossy/unknown) */
    int  src_channels;        /* Probed channel count (1/2, 0 if unknown) */
    int  src_bitrate_kbps;    /* Probed or estimated bitrate in kbps (0 if unknown) */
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
