#ifndef SCR_HW_H
#define SCR_HW_H

#include "platform.h"
#include "usbaudio_link.h"
#include "oversample/os_engine.h"

enum {
    HW_TAB_POWER = 0,
    HW_TAB_OS    = 1,
    HW_TAB_USB   = 2,
    HW_TAB_COUNT = 3
};

typedef struct {
    void (*settings_save)(void);
    void (*apply_usb_audio_route)(int force_pause);
    void (*show_toast)(const char *msg);
    void (*open_usb_audio)(void);
    void (*open_usb_dac_detail)(void);
    void (*exit_hw_screen)(void);
    void (*toggle_keep_awake)(void);
    int  (*get_keep_awake)(void);
    void (*set_dim_mode)(int on);
    void (*get_usb_cfg)(UsbLinkConfig *out);
    void (*get_os_cfg)(OsOutMode *out_mode, OsFilter *filter, OsMult *mult, int *headroom);
    void (*set_os_cfg)(OsOutMode out_mode, OsFilter filter, OsMult mult, int headroom);
    OsDsdMode (*get_os_dsd_mode)(void);
    void (*set_os_dsd_mode)(OsDsdMode mode);
    void (*draw_status_right)(const PlatformStatus *st, const char *extra);
    void (*draw_footer)(const char *hint);
} HwHostCallbacks;

void scr_hw_init(const HwHostCallbacks *cb);
void scr_hw_open(int initial_tab);
int  scr_hw_has_modal(void);
void scr_hw_draw(const PlatformStatus *st);
void scr_hw_handle_dir(int bt);
void scr_hw_handle_press(int bt);
int  scr_hw_handle_popup_result(int tag, int picked);

#endif /* SCR_HW_H */
