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

typedef enum {
    REPEAT_NONE = 0,
    REPEAT_ONE,
    REPEAT_ALL,
    REPEAT_COUNT
} RepeatMode;

int        engine_init(void);
void       engine_shutdown(void);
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
