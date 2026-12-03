#ifndef PLATFORM_H
#define PLATFORM_H

#include <SDL.h>

enum {
    BT_UP = 0,
    BT_DOWN,
    BT_LEFT,
    BT_RIGHT,
    BT_A,
    BT_B,
    BT_X,
    BT_Y,
    BT_L1,
    BT_R1,
    BT_L2,
    BT_R2,
    BT_SELECT,
    BT_START,
    BT_MENU,
    BT_COUNT
};

enum {
    INPUT_NONE = 0,
    INPUT_PRESS,
    INPUT_DIR_PRESS,
    INPUT_DIR_RELEASE,
    INPUT_QUIT
};

typedef struct {
    int kind;
    int btn;
} InputEvent;

typedef struct {
    int bat_pct;
    int charging;
    int wifi_up;
    int clock_12h;
    char clock_str[16];
} PlatformStatus;

void platform_load_buttons(const char *path);
int  platform_disp_get_brightness(void);
void platform_disp_set_brightness(int v);
void platform_screen_off(SDL_Renderer *ren);
void platform_screen_wake(void);
int  platform_is_screen_off(void);
void platform_set_dim_mode(int on);
int  platform_is_dim_mode(void);
int  platform_dim_overlay_alpha(void);
void platform_restore_brightness(void);
void platform_poll_status(PlatformStatus *st);
void platform_translate_event(const SDL_Event *e, InputEvent *out);
int  platform_clock_12h(void);

/* LED synchronization & stereo VU reactive lighting */
void platform_led_init(void);
void platform_led_shutdown(void);
void platform_led_set_override(int enabled);
int  platform_led_get_override(void);
void platform_led_update(SDL_Color accent, float vu_l, float vu_r, int playing,
                         int low_power_dim, int bat_pct, int charging);

/* CPU frequency & governor management (Allwinner A133P / BrickTools compatible) */
typedef enum {
    CPU_MODE_DEFAULT = 0,
    CPU_MODE_ULTRA_LOW,
    CPU_MODE_LOW,
    CPU_MODE_BALANCED,
    CPU_MODE_PERF,
    CPU_MODE_COUNT
} CpuMode;

void        platform_cpu_init(void);
void        platform_cpu_shutdown(void);
void        platform_cpu_set_mode(CpuMode mode);
CpuMode     platform_cpu_get_mode(void);
const char *platform_cpu_mode_label(CpuMode mode);
int         platform_cpu_applied_mhz(void);

/* CPU independent undervolting (tcs4838 @ 6-0041 REG 0x00, 12.5 mV/step) */
typedef enum {
    CPU_UV_OFF = 0,          /* 关闭 (0 mV，原厂电压与动态调频) */
    CPU_UV_CONSERVATIVE,     /* 保守 (高安全裕量，锁频降压) */
    CPU_UV_RECOMMENDED,      /* 推荐 (实机满载稳压，锁频降压) */
    CPU_UV_COUNT
} CpuUvMode;

void        platform_cpu_uv_set_mode(CpuUvMode mode);
CpuUvMode   platform_cpu_uv_get_mode(void);
const char *platform_cpu_uv_mode_label(CpuUvMode mode);
int         platform_cpu_uv_available(void);
int         platform_cpu_uv_applied_mv_x10(void);
int         platform_cpu_vcpu_mv_x10(void);
int         platform_cpu_uv_steps_for_khz(int khz, CpuUvMode mode);

/* Screen-off power-saving profile (auto DVFS + CPU hotplug on screen off, auto restore on wake) */
typedef enum {
    ECO_MODE_OFF = 0,       /* 关闭（息屏不降频不关核） */
    ECO_MODE_LIGHT,         /* 轻度（816MHz 全核 + 合并唤醒） */
    ECO_MODE_BALANCED,      /* 均衡（600MHz 3核 + 合并唤醒） */
    ECO_MODE_EXTREME,       /* 极致（408MHz 双核 + 息屏关灯） */
    ECO_MODE_COUNT
} EcoMode;

void        platform_eco_set_mode(EcoMode mode);
EcoMode     platform_eco_get_mode(void);
const char *platform_eco_mode_label(EcoMode mode);

/* WiFi connectivity & offline rfkill control + clean system poweroff */
int         platform_wifi_is_connected(void);
void        platform_wifi_set_blocked(int blocked);
int         platform_wifi_is_blocked(void);
void        platform_wifi_shutdown(void);
void        platform_poweroff(void);

/* Keep-awake (prevent Stock OS S3 suspend) & exclusive power-button interception */
typedef enum {
    PWRKEY_NONE = 0,
    PWRKEY_SHORT_PRESS,   /* Short press (< 1.5s): toggle safe screen-off / wake */
    PWRKEY_LONG_PRESS     /* Long press (>= 1.5s): prompt confirm poweroff modal */
} PowerKeyEvent;

void          platform_keep_awake_set(int enabled);
int           platform_keep_awake_get(void);
void          platform_keep_awake_shutdown(void);
PowerKeyEvent platform_powerkey_poll(unsigned int now_ms);

#endif
