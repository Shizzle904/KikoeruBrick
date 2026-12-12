/*
 * Userspace Linux usbdevfs UAC2 Raw Native DSD Backend
 * - Unlocks true Native DSD256 (11.2896 MHz) on modern UAC2 USB DACs
 *   (e.g. TTGK/CB5100, Savitech, Comtrue, XMOS) on older Linux 4.9 kernels
 *   where snd-usb-audio maps UAC2_FORMAT_TYPE_I_RAW_DATA to "Format: SPECIAL".
 * - Pure Linux ioctl(USBDEVFS_*) — zero external library dependencies.
 * - Supports Async Isochronous OUT + Async Feedback IN (16.16 / 10.14 clock lock)
 *   and live UAC2 Feature Unit hardware volume tracking via /tmp/usbaudio_state.json.
 */
#ifndef OS_USB_DSD_H
#define OS_USB_DSD_H

#include "os_alsa_dsd.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      valid;
    int      busnum;
    int      devnum;
    int      ctrl_iface;
    int      clock_id;
    int      fu_id;
    int      fu_has_master_vol;
    int      fu_has_ch_vol;
    int      stream_iface;
    int      altset;
    uint8_t  ep_out;
    uint16_t ep_out_maxpkt;
    uint8_t  ep_out_binterval;
    uint8_t  ep_fb;
    uint16_t ep_fb_maxpkt;
    uint8_t  ep_fb_binterval;
    int      subslot_size;    /* 4 = 32-bit (DSD_U32_BE), 2 = 16-bit (DSD_U16_BE) */
    int      bit_resolution;
} OsUsbDsdDesc;

typedef struct OsUsbDsdDev OsUsbDsdDev;

/* Read-only probe via /sys/class/sound/card<N>/device/../descriptors + busnum/devnum.
 * Returns 1 if the DAC exposes a valid 2-ch UAC2 RAW_DATA altset and /dev/bus/usb
 * is accessible, 0 otherwise. Does NOT disturb the running ALSA driver. */
int          os_usb_dsd_probe(int card_index, OsUsbDsdDesc *out_desc);

/* Open card_index in exclusive usbdevfs UAC2 Raw Native DSD mode at `rate` Hz
 * (e.g. 352800 Hz for 32-bit DSD256 = 11.2896 MHz). */
OsUsbDsdDev *os_usb_dsd_open(int card_index, int rate,
                             OsAlsaDsdCallback cb, void *userdata);

void         os_usb_dsd_close(OsUsbDsdDev *dev);
void         os_usb_dsd_pause(OsUsbDsdDev *dev, int pause_on);
int          os_usb_dsd_bytes_per_frame(const OsUsbDsdDev *dev);
int          os_usb_dsd_rate(const OsUsbDsdDev *dev);

#ifdef __cplusplus
}
#endif

#endif /* OS_USB_DSD_H */
