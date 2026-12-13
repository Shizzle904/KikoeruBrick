#ifndef USBAUDIO_LINK_H
#define USBAUDIO_LINK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USBLINK_MAX_RATES     16
#define USBLINK_MAX_ALTSETS   8
#define USBLINK_MAX_BANDS     10
#define USBLINK_BUILTIN_N     7
#define USBLINK_CUSTOM_N      4
#define USBLINK_MAX_PRESETS   (USBLINK_BUILTIN_N + USBLINK_CUSTOM_N)

#define USBLINK_FMT_S16        (1u << 0)
#define USBLINK_FMT_S24        (1u << 1)
#define USBLINK_FMT_S32        (1u << 2)
#define USBLINK_FMT_DSD_U32_BE (1u << 3)
#define USBLINK_FMT_DSD_U32_LE (1u << 4)
#define USBLINK_FMT_DSD_U16_BE (1u << 5)
#define USBLINK_FMT_DSD_U16_LE (1u << 6)
#define USBLINK_FMT_DSD_USBRAW (1u << 8)
#define USBLINK_FMT_NATIVE_DSD_MASK \
    (USBLINK_FMT_DSD_U32_BE | USBLINK_FMT_DSD_U32_LE | USBLINK_FMT_DSD_U16_BE | USBLINK_FMT_DSD_U16_LE)

typedef enum {
    USB_HOTPLUG_NONE = 0,
    USB_HOTPLUG_CONNECTED,
    USB_HOTPLUG_DISCONNECTED,
    USB_HOTPLUG_DAEMON_LOST,
    USB_HOTPLUG_HP_PLUGGED,
    USB_HOTPLUG_HP_UNPLUGGED
} UsbHotplugEvent;

typedef enum {
    USB_HOTPLUG_MODE_OFF = 0,          /* 关闭 */
    USB_HOTPLUG_MODE_CONNECT_ONLY = 1, /* 仅插入自动切换 */
    USB_HOTPLUG_MODE_FULL = 2,         /* 插入切换 + 拔出暂停 */
    USB_HOTPLUG_MODE_COUNT = 3
} UsbHotplugMode;

typedef enum {
    USB_DIM_EQ_NONE = 0,   /* 不切换 */
    USB_DIM_EQ_NIGHT = 1,  /* 深夜轻听 (Late Night) */
    USB_DIM_EQ_VOCAL = 2,  /* 人声清晰 (Vocal / ASMR) */
    USB_DIM_EQ_FLAT = 3,   /* 平直原声 (Flat) */
    USB_DIM_EQ_COUNT = 4
} UsbDimEqMode;

typedef struct {
    int  enabled;          /* usb_link_enabled (default 1) */
    int  hi_res_32bit;     /* usb_hi_res_32bit (default 1) */
    int  native_rate;      /* usb_native_rate (default 1) */
    int  hotplug_mode;     /* UsbHotplugMode (default 2) */
    int  dim_eq_preset;    /* UsbDimEqMode (default 0) */
} UsbLinkConfig;

typedef struct {
    int    app_installed;
    int    daemon_alive;
    int    daemon_pid;
    int    connected;
    int    card_index;
    char   card_name[128];
    char   mixer_name[64];
    double db_min;
    double db_max;
    double db_cur;
    int    sys_vol;
    int    muted;
    int    sw_vol_fallback;
    int    eq_plugin_installed;
    int    asound_hooked;
    char   appdir[256];
    int    supported_rates[USBLINK_MAX_RATES];
    int    num_supported_rates;
    unsigned int dac_fmt_mask;  /* USBLINK_FMT_* (PCM + Native DSD) */
    int    max_native_dsd_osr;  /* 0 = none, 64 / 128 / 256 from stream0 DSD altsets */

    /* USB DAC HID button capture state */
    int    hid_connected;
    char   hid_dev[32];
    char   hid_name[128];
    char   hid_last_key[48];

    /* Synced USB DAC EQ state */
    int    eq_enabled;
    int    active_preset_idx;
    char   active_preset_id[32];
    char   active_preset_name[48];

    /* Built-in audiocodec state & independent device-bound EQ */
    int          builtin_card_index;
    char         builtin_card_name[64];
    int          builtin_rates[USBLINK_MAX_RATES];
    int          num_builtin_rates;
    unsigned int builtin_fmt_mask;
    int          hp_plugged;
    int          builtin_dmix_eq_hooked;
    int          builtin_eq_enabled;
    int          builtin_active_preset_idx;
    char         builtin_active_preset_id[32];
    char         builtin_active_preset_name[48];
} UsbLinkState;

void        usbaudio_link_init(void);
void        usbaudio_link_poll(unsigned int now_ms, int screen_off, int force,
                               UsbHotplugEvent *out_event);

int         usbaudio_link_app_installed(void);
int         usbaudio_link_daemon_alive(void);
int         usbaudio_link_launch_daemon(void);

typedef struct {
    int  altset_id;
    char format[32];
    int  bit_depth;
    int  channels;
    int  rates[USBLINK_MAX_RATES];
    int  num_rates;
    int  continuous;
    int  rate_min;
    int  rate_max;
} UsbDacAltset;

typedef struct {
    int          valid;
    int          card_index;
    char         card_name[128];
    char         usbid[32];
    char         mixer_name[64];
    double       db_min;
    double       db_max;
    double       db_cur;
    int          sw_vol_fallback;
    int          hw_active;
    char         hw_format[32];
    int          hw_rate;
    int          hw_channels;
    UsbDacAltset altsets[USBLINK_MAX_ALTSETS];
    int          num_altsets;
} UsbDacDetail;

void        usbaudio_link_get_state(UsbLinkState *out);
int         usbaudio_link_get_dac_detail(UsbDacDetail *out);
int         usbaudio_link_is_eq_ready(const UsbLinkConfig *cfg);

int         usbaudio_link_preset_count(void);
const char *usbaudio_link_preset_name(int idx);
const char *usbaudio_link_preset_id(int idx);

int         usbaudio_link_set_eq_enabled(int enabled);
int         usbaudio_link_select_preset(int preset_idx);
int         usbaudio_link_select_preset_by_id(const char *preset_id);

/* Device-bound independent EQ APIs: is_builtin=0 (USB DAC) / is_builtin=1 (Built-in audiocodec) */
int         usbaudio_link_set_eq_enabled_for(int is_builtin, int enabled);
int         usbaudio_link_select_preset_for(int is_builtin, int preset_idx);
int         usbaudio_link_select_preset_by_id_for(int is_builtin, const char *preset_id);

const char *usbaudio_link_hotplug_mode_label(int mode);
const char *usbaudio_link_dim_eq_label(int mode);
const char *usbaudio_link_dim_eq_preset_id(int mode);

#ifdef __cplusplus
}
#endif

#endif /* USBAUDIO_LINK_H */
