/*
 * Userspace Linux usbdevfs UAC2 Raw Native DSD Backend
 * Zero extra shared library dependencies: talks directly to /dev/bus/usb/BBB/DDD
 * via <linux/usbdevice_fs.h> ioctls.
 */
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "os_usb_dsd.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/usbdevice_fs.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define USBDSD_LOCK_PATH   "/tmp/usbaudio_usbdsd.lock"
#define USBAUDIO_STATE_JSON "/tmp/usbaudio_state.json"

#define UAC2_CS_CUR        0x01
#define UAC2_CS_RANGE      0x02
#define UAC2_CS_SAM_FREQ   0x01
#define UAC2_FU_MUTE       0x01
#define UAC2_FU_VOLUME     0x02

#define NUM_OUT_URBS       8
#define PKTS_PER_URB       32    /* 32 uframes = 4 ms per URB, 32 ms pipeline */
#define NUM_FB_URBS        2

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int read_int_file(const char *path, int *out) {
    FILE *fp = fopen(path, "re");
    if (!fp) return -1;
    int v = 0;
    int ok = (fscanf(fp, "%d", &v) == 1) ? 0 : -1;
    fclose(fp);
    if (ok == 0 && out) *out = v;
    return ok;
}

/* Locate parent sysfs USB device directory containing busnum, devnum, descriptors */
static int find_usb_sysfs_dir(int card_index, char *out_dir, size_t out_sz) {
    char link_path[96];
    char resolved[PATH_MAX];
    snprintf(link_path, sizeof(link_path), "/sys/class/sound/card%d/device", card_index);
    if (!realpath(link_path, resolved)) return -1;

    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", resolved);
    for (int depth = 0; depth < 6; depth++) {
        char test_bus[PATH_MAX + 16];
        char test_desc[PATH_MAX + 24];
        snprintf(test_bus, sizeof(test_bus), "%s/busnum", cur);
        snprintf(test_desc, sizeof(test_desc), "%s/descriptors", cur);
        if (access(test_bus, R_OK) == 0 && access(test_desc, R_OK) == 0) {
            snprintf(out_dir, out_sz, "%s", cur);
            return 0;
        }
        char *slash = strrchr(cur, '/');
        if (!slash || slash == cur) break;
        *slash = '\0';
    }
    return -1;
}

int os_usb_dsd_probe(int card_index, OsUsbDsdDesc *out_desc) {
    if (out_desc) memset(out_desc, 0, sizeof(*out_desc));
    if (card_index < 0) return 0;

    char usb_dir[PATH_MAX];
    if (find_usb_sysfs_dir(card_index, usb_dir, sizeof(usb_dir)) != 0) return 0;

    int busnum = 0, devnum = 0;
    char p[PATH_MAX + 32];
    snprintf(p, sizeof(p), "%s/busnum", usb_dir);
    if (read_int_file(p, &busnum) != 0 || busnum <= 0) return 0;
    snprintf(p, sizeof(p), "%s/devnum", usb_dir);
    if (read_int_file(p, &devnum) != 0 || devnum <= 0) return 0;

    char devnode[64];
    snprintf(devnode, sizeof(devnode), "/dev/bus/usb/%03d/%03d", busnum, devnum);
    if (access(devnode, R_OK | W_OK) != 0) return 0;

    snprintf(p, sizeof(p), "%s/descriptors", usb_dir);
    FILE *fp = fopen(p, "rbe");
    if (!fp) return 0;
    uint8_t buf[8192];
    size_t n = fread(buf, 1, sizeof(buf), fp);
    fclose(fp);
    if (n < 18) return 0;

    int ctrl_iface = -1;
    int first_clock_id = -1;
    uint8_t term_clock[256];
    memset(term_clock, 0, sizeof(term_clock));

    int fu_id = -1;
    int fu_master_vol = 0;
    int fu_ch_vol = 0;

    int cur_iface = -1;
    int cur_alt = -1;
    int cur_cls = 0, cur_sub = 0, cur_proto = 0;

    /* Candidate tracking for current AS altset */
    int     cand_active = 0;
    int     cand_term_link = 0;
    int     cand_subslot = 0;
    int     cand_bitres = 0;
    uint8_t cand_ep_out = 0;
    uint16_t cand_ep_out_max = 0;
    uint8_t cand_ep_out_intv = 1;
    uint8_t cand_ep_fb = 0;
    uint16_t cand_ep_fb_max = 0;
    uint8_t cand_ep_fb_intv = 4;

    OsUsbDsdDesc best;
    memset(&best, 0, sizeof(best));
    int best_term_link = 0;

    size_t off = 0;
    while (off + 2 <= n) {
        uint8_t dlen = buf[off];
        uint8_t dtype = buf[off + 1];
        if (dlen < 2 || off + dlen > n) break;
        const uint8_t *d = buf + off;

        /* Flush previous AS candidate on any new Interface descriptor */
        if (dtype == 0x04) {
            if (cand_active && cand_ep_out != 0 && (cand_subslot == 4 || cand_subslot == 2)) {
                if (!best.valid || cand_subslot > best.subslot_size) {
                    best.valid = 1;
                    best.stream_iface = cur_iface;
                    best.altset = cur_alt;
                    best.ep_out = cand_ep_out;
                    best.ep_out_maxpkt = cand_ep_out_max;
                    best.ep_out_binterval = cand_ep_out_intv ? cand_ep_out_intv : 1;
                    best.ep_fb = cand_ep_fb;
                    best.ep_fb_maxpkt = cand_ep_fb_max;
                    best.ep_fb_binterval = cand_ep_fb_intv ? cand_ep_fb_intv : 4;
                    best.subslot_size = cand_subslot;
                    best.bit_resolution = cand_bitres;
                    best_term_link = cand_term_link;
                }
            }
            cand_active = 0;
            cand_term_link = 0;
            cand_subslot = 0;
            cand_bitres = 0;
            cand_ep_out = 0;
            cand_ep_out_max = 0;
            cand_ep_out_intv = 1;
            cand_ep_fb = 0;
            cand_ep_fb_max = 0;
            cand_ep_fb_intv = 4;

            if (dlen >= 9) {
                cur_iface = d[2];
                cur_alt   = d[3];
                cur_cls   = d[5];
                cur_sub   = d[6];
                cur_proto = d[7];
                if (cur_cls == 0x01 && cur_sub == 0x01 && cur_proto == 0x20 && ctrl_iface < 0) {
                    ctrl_iface = cur_iface;
                }
            }
        } else if (dtype == 0x24 && cur_cls == 0x01 && cur_sub == 0x01 && cur_proto == 0x20) {
            /* UAC2 Audio Control CS_INTERFACE */
            uint8_t sub = d[2];
            if (sub == 0x0a && dlen >= 8) {
                /* CLOCK_SOURCE */
                if (first_clock_id < 0) first_clock_id = d[3];
            } else if (sub == 0x02 && dlen >= 8) {
                /* INPUT_TERMINAL: d[3]=bTerminalID, d[7]=bCSourceID */
                term_clock[d[3]] = d[7];
            } else if (sub == 0x06 && dlen >= 10) {
                /* FEATURE_UNIT: d[3]=bUnitID, bmaControls[i] = 4 bytes each at d+5 */
                int nctl = (int)(dlen - 6) / 4;
                int has_m = 0, has_c = 0;
                if (nctl >= 1) {
                    uint32_t c0 = rd_le32(d + 5);
                    if (((c0 >> 2) & 0x03u) == 0x03u) has_m = 1;
                }
                if (nctl >= 3) {
                    uint32_t c1 = rd_le32(d + 9);
                    uint32_t c2 = rd_le32(d + 13);
                    if (((c1 >> 2) & 0x03u) == 0x03u && ((c2 >> 2) & 0x03u) == 0x03u) has_c = 1;
                }
                if ((has_m || has_c) && fu_id < 0) {
                    fu_id = d[3];
                    fu_master_vol = has_m;
                    fu_ch_vol = has_c;
                }
            }
        } else if (dtype == 0x24 && cur_cls == 0x01 && cur_sub == 0x02 && cur_proto == 0x20 && cur_alt > 0) {
            /* UAC2 Audio Streaming CS_INTERFACE */
            uint8_t sub = d[2];
            if (sub == 0x01 && dlen >= 11) {
                /* AS_GENERAL: d[3]=bTerminalLink, d[5]=bFormatType, d[6..9]=bmFormats, d[10]=bNrChannels */
                uint8_t fmt_type = d[5];
                uint32_t bm_formats = rd_le32(d + 6);
                uint8_t nch = d[10];
                if (fmt_type == 1 && (bm_formats & 0x80000000u) != 0u && nch == 2) {
                    cand_active = 1;
                    cand_term_link = d[3];
                }
            } else if (sub == 0x02 && dlen >= 6 && cand_active) {
                /* FORMAT_TYPE_I: d[4]=bSubslotSize, d[5]=bBitResolution */
                cand_subslot = d[4];
                cand_bitres  = d[5];
            }
        } else if (dtype == 0x05 && dlen >= 7 && cand_active) {
            /* Endpoint descriptor inside matching UAC2 RAW_DATA altset */
            uint8_t ep = d[2];
            uint8_t attr = d[3];
            uint16_t maxp = rd_le16(d + 4) & 0x07FFu;
            uint8_t mult = (uint8_t)(((rd_le16(d + 4) >> 11) & 0x03u) + 1u);
            uint16_t eff_maxp = (uint16_t)(maxp * mult);
            uint8_t intv = d[6];
            if ((ep & 0x80u) == 0u && (attr & 0x03u) == 0x01u) {
                cand_ep_out = ep;
                cand_ep_out_max = eff_maxp;
                cand_ep_out_intv = intv ? intv : 1;
            } else if ((ep & 0x80u) != 0u && (attr & 0x33u) == 0x11u) {
                cand_ep_fb = ep;
                cand_ep_fb_max = eff_maxp;
                cand_ep_fb_intv = intv ? intv : 4;
            }
        }
        off += dlen;
    }

    /* Flush final AS candidate */
    if (cand_active && cand_ep_out != 0 && (cand_subslot == 4 || cand_subslot == 2)) {
        if (!best.valid || cand_subslot > best.subslot_size) {
            best.valid = 1;
            best.stream_iface = cur_iface;
            best.altset = cur_alt;
            best.ep_out = cand_ep_out;
            best.ep_out_maxpkt = cand_ep_out_max;
            best.ep_out_binterval = cand_ep_out_intv ? cand_ep_out_intv : 1;
            best.ep_fb = cand_ep_fb;
            best.ep_fb_maxpkt = cand_ep_fb_max;
            best.ep_fb_binterval = cand_ep_fb_intv ? cand_ep_fb_intv : 4;
            best.subslot_size = cand_subslot;
            best.bit_resolution = cand_bitres;
            best_term_link = cand_term_link;
        }
    }

    if (!best.valid || ctrl_iface < 0) return 0;

    int cid = (best_term_link > 0 && best_term_link < 256 && term_clock[best_term_link] > 0)
              ? (int)term_clock[best_term_link]
              : first_clock_id;
    if (cid <= 0) return 0;

    best.busnum = busnum;
    best.devnum = devnum;
    best.ctrl_iface = ctrl_iface;
    best.clock_id = cid;
    best.fu_id = fu_id;
    best.fu_has_master_vol = fu_master_vol;
    best.fu_has_ch_vol = fu_ch_vol;

    if (out_desc) *out_desc = best;
    return 1;
}

/* ---- USB Control Transfer Helpers ---- */

static int usb_ctrl_xfer(int fd, uint8_t req_type, uint8_t req,
                         uint16_t val, uint16_t idx, void *data, uint16_t len) {
    struct usbdevfs_ctrltransfer ct;
    memset(&ct, 0, sizeof(ct));
    ct.bRequestType = req_type;
    ct.bRequest = req;
    ct.wValue = val;
    ct.wIndex = idx;
    ct.wLength = len;
    ct.timeout = 500;
    ct.data = data;
    return ioctl(fd, USBDEVFS_CONTROL, &ct);
}

static int usb_set_clock_rate(int fd, int ctrl_iface, int clock_id, uint32_t rate) {
    uint8_t d[4];
    d[0] = (uint8_t)(rate & 0xFFu);
    d[1] = (uint8_t)((rate >> 8) & 0xFFu);
    d[2] = (uint8_t)((rate >> 16) & 0xFFu);
    d[3] = (uint8_t)((rate >> 24) & 0xFFu);
    uint16_t wval = (uint16_t)(UAC2_CS_SAM_FREQ << 8);
    uint16_t widx = (uint16_t)(((clock_id & 0xFF) << 8) | (ctrl_iface & 0xFF));
    if (usb_ctrl_xfer(fd, 0x21, UAC2_CS_CUR, wval, widx, d, 4) < 0) return -1;
    /* Verify readback (best-effort; some bridges accept SET_CUR without GET_CUR) */
    uint8_t rb[4] = {0, 0, 0, 0};
    if (usb_ctrl_xfer(fd, 0xA1, UAC2_CS_CUR, wval, widx, rb, 4) == 4) {
        uint32_t got = rd_le32(rb);
        if (got != 0 && got != rate) {
            fprintf(stderr, "[USB-DSD] clock readback %u != requested %u\n", got, rate);
        }
    }
    return 0;
}

static int usb_query_fu_vol_range(int fd, const OsUsbDsdDesc *desc,
                                  int16_t *out_min, int16_t *out_max, int16_t *out_res) {
    if (desc->fu_id <= 0 || (!desc->fu_has_master_vol && !desc->fu_has_ch_vol)) return -1;
    int ch = desc->fu_has_master_vol ? 0 : 1;
    uint16_t wval = (uint16_t)((UAC2_FU_VOLUME << 8) | (ch & 0xFF));
    uint16_t widx = (uint16_t)(((desc->fu_id & 0xFF) << 8) | (desc->ctrl_iface & 0xFF));
    uint8_t rb[16];
    memset(rb, 0, sizeof(rb));
    int n = usb_ctrl_xfer(fd, 0xA1, UAC2_CS_RANGE, wval, widx, rb, sizeof(rb));
    if (n < 8) return -1;
    uint16_t nsub = rd_le16(rb);
    if (nsub < 1) return -1;
    *out_min = (int16_t)rd_le16(rb + 2);
    *out_max = (int16_t)rd_le16(rb + 4);
    *out_res = (int16_t)rd_le16(rb + 6);
    return (*out_max > *out_min) ? 0 : -1;
}

static void usb_apply_fu_vol_db(int fd, const OsUsbDsdDesc *desc,
                                int16_t vmin, int16_t vmax, int16_t vres,
                                double db, int muted) {
    if (desc->fu_id <= 0 || (!desc->fu_has_master_vol && !desc->fu_has_ch_vol)) return;
    int32_t q = muted ? (int32_t)vmin : (int32_t)llround(db * 256.0);
    if (q < vmin) q = vmin;
    if (q > vmax) q = vmax;
    if (vres > 1) {
        int32_t steps = (q - vmin + vres / 2) / vres;
        q = vmin + steps * vres;
        if (q > vmax) q = vmax;
    }
    uint8_t d[2];
    d[0] = (uint8_t)(q & 0xFF);
    d[1] = (uint8_t)((q >> 8) & 0xFF);
    uint16_t widx = (uint16_t)(((desc->fu_id & 0xFF) << 8) | (desc->ctrl_iface & 0xFF));
    if (desc->fu_has_master_vol) {
        usb_ctrl_xfer(fd, 0x21, UAC2_CS_CUR, (uint16_t)((UAC2_FU_VOLUME << 8) | 0), widx, d, 2);
    }
    if (desc->fu_has_ch_vol) {
        usb_ctrl_xfer(fd, 0x21, UAC2_CS_CUR, (uint16_t)((UAC2_FU_VOLUME << 8) | 1), widx, d, 2);
        usb_ctrl_xfer(fd, 0x21, UAC2_CS_CUR, (uint16_t)((UAC2_FU_VOLUME << 8) | 2), widx, d, 2);
    }
}

/* Lightweight JSON field reader for /tmp/usbaudio_state.json (zero extra deps) */
static int read_daemon_vol_state(double *out_db, int *out_muted, int *out_sys_vol) {
    FILE *fp = fopen(USBAUDIO_STATE_JSON, "rbe");
    if (!fp) return -1;
    char buf[1536];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[n] = '\0';

    const char *p;
    if ((p = strstr(buf, "\"db_cur\":")) != NULL) {
        *out_db = strtod(p + 9, NULL);
    } else {
        return -1;
    }
    if ((p = strstr(buf, "\"muted\":")) != NULL) {
        p += 8;
        while (*p == ' ') p++;
        *out_muted = (strncmp(p, "true", 4) == 0 || *p == '1') ? 1 : 0;
    }
    if ((p = strstr(buf, "\"sys_vol\":")) != NULL) {
        *out_sys_vol = atoi(p + 10);
    }
    return 0;
}

static void write_usbdsd_lock(void) {
    FILE *fp = fopen(USBDSD_LOCK_PATH, "w");
    if (fp) {
        fprintf(fp, "%d\n", (int)getpid());
        fclose(fp);
    }
}

static void detach_and_claim(int fd, int iface, int *was_detached) {
    struct usbdevfs_ioctl cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.ifno = iface;
    cmd.ioctl_code = USBDEVFS_DISCONNECT;
    cmd.data = NULL;
    int rc = ioctl(fd, USBDEVFS_IOCTL, &cmd);
    if (was_detached) *was_detached = (rc == 0) ? 1 : 0;
}

static void reconnect_iface(int fd, int iface) {
    struct usbdevfs_ioctl cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.ifno = iface;
    cmd.ioctl_code = USBDEVFS_CONNECT;
    cmd.data = NULL;
    ioctl(fd, USBDEVFS_IOCTL, &cmd);
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

/* ---- Streaming Handle ---- */

struct OsUsbDsdDev {
    int               fd;
    OsUsbDsdDesc      desc;
    int               rate;
    int               bytes_per_frame;
    int               ctrl_claimed;
    int               stream_claimed;

    int               has_fu_vol;
    int16_t           fu_vmin, fu_vmax, fu_vres;
    double            last_vol_db;
    int               last_vol_muted;
    int               last_sys_vol;

    OsAlsaDsdCallback cb;
    void             *userdata;

    /* Async ISO pacing (16.16 fixed-point frames per ISO packet) */
    uint32_t          nom_step_q16;
    uint32_t          cur_step_q16;
    uint32_t          min_step_q16;
    uint32_t          max_step_q16;
    uint32_t          phase_acc_q16;

    /* URB pools */
    struct usbdevfs_urb *out_urbs[NUM_OUT_URBS];
    uint8_t             *out_bufs[NUM_OUT_URBS];
    int                  out_buf_cap;
    int                  out_inflight[NUM_OUT_URBS];

    struct usbdevfs_urb *fb_urbs[NUM_FB_URBS];
    uint8_t              fb_bufs[NUM_FB_URBS][8];
    int                  fb_inflight[NUM_FB_URBS];

    pthread_t         thr;
    int               thr_ok;
    volatile int      quit;
    volatile int      paused;
};

static int fill_and_submit_out_urb(OsUsbDsdDev *d, int idx, int force_silence) {
    struct usbdevfs_urb *u = d->out_urbs[idx];
    uint8_t *buf = d->out_bufs[idx];
    int bpf = d->bytes_per_frame;
    int max_frames_pkt = (int)d->desc.ep_out_maxpkt / bpf;
    if (max_frames_pkt < 1) max_frames_pkt = 1;

    int total_frames = 0;
    for (int k = 0; k < PKTS_PER_URB; k++) {
        d->phase_acc_q16 += d->cur_step_q16;
        int pf = (int)(d->phase_acc_q16 >> 16);
        d->phase_acc_q16 &= 0xFFFFu;
        if (pf < 1) pf = 1;
        if (pf > max_frames_pkt) pf = max_frames_pkt;
        u->iso_frame_desc[k].length = (unsigned int)(pf * bpf);
        u->iso_frame_desc[k].actual_length = 0;
        u->iso_frame_desc[k].status = 0;
        total_frames += pf;
    }

    int total_bytes = total_frames * bpf;
    if (total_bytes > d->out_buf_cap) total_bytes = d->out_buf_cap;

    if (force_silence || d->paused || !d->cb) {
        memset(buf, 0x69, (size_t)total_bytes);
    } else {
        d->cb(d->userdata, buf, total_bytes);
    }

    u->type = USBDEVFS_URB_TYPE_ISO;
    u->endpoint = d->desc.ep_out;
    u->status = 0;
    u->flags = USBDEVFS_URB_ISO_ASAP;
    u->buffer = buf;
    u->buffer_length = total_bytes;
    u->actual_length = 0;
    u->start_frame = 0;
    u->number_of_packets = PKTS_PER_URB;
    u->error_count = 0;
    u->signr = 0;
    u->usercontext = (void *)(uintptr_t)(idx + 1);

    if (ioctl(d->fd, USBDEVFS_SUBMITURB, u) == 0) {
        d->out_inflight[idx] = 1;
        return 0;
    }
    return -1;
}

static int submit_fb_urb(OsUsbDsdDev *d, int idx) {
    if (!d->fb_urbs[idx] || d->desc.ep_fb == 0) return -1;
    struct usbdevfs_urb *u = d->fb_urbs[idx];
    uint16_t pkt_len = d->desc.ep_fb_maxpkt ? d->desc.ep_fb_maxpkt : 4;
    if (pkt_len > 8) pkt_len = 8;

    u->type = USBDEVFS_URB_TYPE_ISO;
    u->endpoint = d->desc.ep_fb;
    u->status = 0;
    u->flags = USBDEVFS_URB_ISO_ASAP;
    u->buffer = d->fb_bufs[idx];
    u->buffer_length = pkt_len;
    u->actual_length = 0;
    u->start_frame = 0;
    u->number_of_packets = 1;
    u->error_count = 0;
    u->signr = 0;
    u->usercontext = (void *)(uintptr_t)(100 + idx);
    u->iso_frame_desc[0].length = pkt_len;
    u->iso_frame_desc[0].actual_length = 0;
    u->iso_frame_desc[0].status = 0;

    if (ioctl(d->fd, USBDEVFS_SUBMITURB, u) == 0) {
        d->fb_inflight[idx] = 1;
        return 0;
    }
    return -1;
}

static void handle_fb_completion(OsUsbDsdDev *d, int idx) {
    struct usbdevfs_urb *u = d->fb_urbs[idx];
    if (!u) return;
    if (u->iso_frame_desc[0].status == 0) {
        unsigned int alen = u->iso_frame_desc[0].actual_length;
        const uint8_t *b = d->fb_bufs[idx];
        uint32_t fb_q16 = 0;
        if (alen >= 4) {
            /* High-Speed UAC2 16.16 feedback (frames per uframe) */
            fb_q16 = rd_le32(b);
        } else if (alen == 3) {
            /* Full-Speed 10.14 feedback -> convert to 16.16 */
            fb_q16 = ((uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16)) << 2;
        }
        if (fb_q16 != 0) {
            int uframes_per_pkt = 1 << (d->desc.ep_out_binterval > 0 ? d->desc.ep_out_binterval - 1 : 0);
            uint64_t scaled = (uint64_t)fb_q16 * (uint64_t)uframes_per_pkt;
            if (scaled >= d->min_step_q16 && scaled <= d->max_step_q16) {
                /* Gentle 1/4 IIR smoothing against USB bus jitter */
                d->cur_step_q16 = (uint32_t)((3ULL * d->cur_step_q16 + scaled + 2ULL) >> 2);
            }
        }
    }
}

static void sync_volume_from_daemon(OsUsbDsdDev *d, int force) {
    if (!d->has_fu_vol) return;
    double db = d->last_vol_db;
    int muted = d->last_vol_muted;
    int sv = d->last_sys_vol;
    if (read_daemon_vol_state(&db, &muted, &sv) == 0) {
        if (force || muted != d->last_vol_muted || sv != d->last_sys_vol ||
            fabs(db - d->last_vol_db) > 0.05) {
            d->last_vol_db = db;
            d->last_vol_muted = muted;
            d->last_sys_vol = sv;
            usb_apply_fu_vol_db(d->fd, &d->desc, d->fu_vmin, d->fu_vmax, d->fu_vres, db, muted);
        }
    }
}

static void *usb_dsd_pump_thread(void *arg) {
    OsUsbDsdDev *d = (OsUsbDsdDev *)arg;
    struct sched_param sp;
    sp.sched_priority = 12;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    /* Prime feedback + OUT pipeline (first 2 URBs silent 0x69 to lock DAC cleanly) */
    for (int i = 0; i < NUM_FB_URBS; i++) {
        if (d->desc.ep_fb) submit_fb_urb(d, i);
    }
    for (int i = 0; i < NUM_OUT_URBS; i++) {
        fill_and_submit_out_urb(d, i, i < 2 ? 1 : 0);
    }

    int64_t last_vol_poll_ms = now_ms();
    int consec_err = 0;

    while (!d->quit) {
        struct pollfd pfd;
        pfd.fd = d->fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 25);

        if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            break;
        }

        if (pr > 0) {
            struct usbdevfs_urb *reaped = NULL;
            while (!d->quit && ioctl(d->fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0 && reaped) {
                uintptr_t tag = (uintptr_t)reaped->usercontext;
                if (tag >= 1 && tag <= NUM_OUT_URBS) {
                    int idx = (int)(tag - 1);
                    d->out_inflight[idx] = 0;
                    if (reaped->status == -ENODEV || reaped->status == -ESHUTDOWN) {
                        d->quit = 1;
                        break;
                    }
                    if (fill_and_submit_out_urb(d, idx, 0) != 0) {
                        if (++consec_err > 16) { d->quit = 1; break; }
                    } else {
                        consec_err = 0;
                    }
                } else if (tag >= 100 && tag < 100 + NUM_FB_URBS) {
                    int idx = (int)(tag - 100);
                    d->fb_inflight[idx] = 0;
                    if (reaped->status == 0) handle_fb_completion(d, idx);
                    if (!d->quit) submit_fb_urb(d, idx);
                }
            }
        }

        int64_t t = now_ms();
        if (t - last_vol_poll_ms >= 80) {
            last_vol_poll_ms = t;
            sync_volume_from_daemon(d, 0);
        }
    }

    /* Discard & reap all in-flight URBs cleanly */
    for (int i = 0; i < NUM_OUT_URBS; i++) {
        if (d->out_inflight[i]) ioctl(d->fd, USBDEVFS_DISCARDURB, d->out_urbs[i]);
    }
    for (int i = 0; i < NUM_FB_URBS; i++) {
        if (d->fb_inflight[i]) ioctl(d->fd, USBDEVFS_DISCARDURB, d->fb_urbs[i]);
    }
    for (int wait_it = 0; wait_it < 40; wait_it++) {
        int any = 0;
        for (int i = 0; i < NUM_OUT_URBS; i++) any += d->out_inflight[i];
        for (int i = 0; i < NUM_FB_URBS; i++) any += d->fb_inflight[i];
        if (any == 0) break;
        struct usbdevfs_urb *reaped = NULL;
        while (ioctl(d->fd, USBDEVFS_REAPURBNDELAY, &reaped) == 0 && reaped) {
            uintptr_t tag = (uintptr_t)reaped->usercontext;
            if (tag >= 1 && tag <= NUM_OUT_URBS) d->out_inflight[tag - 1] = 0;
            else if (tag >= 100 && tag < 100 + NUM_FB_URBS) d->fb_inflight[tag - 100] = 0;
        }
        usleep(2000);
    }

    return NULL;
}

static int wait_alsa_card_reattached(int timeout_ms) {
    int waited = 0;
    while (waited < timeout_ms) {
        for (int idx = 0; idx < 8; idx++) {
            char p[64];
            snprintf(p, sizeof(p), "/proc/asound/card%d/stream0", idx);
            if (access(p, R_OK) == 0) return idx;
        }
        usleep(25000);
        waited += 25;
    }
    return -1;
}

OsUsbDsdDev *os_usb_dsd_open(int card_index, int rate,
                             OsAlsaDsdCallback cb, void *userdata) {
    if (card_index < 0 || rate < 44100 || !cb) return NULL;

    OsUsbDsdDesc desc;
    if (!os_usb_dsd_probe(card_index, &desc)) return NULL;

    char devnode[64];
    snprintf(devnode, sizeof(devnode), "/dev/bus/usb/%03d/%03d", desc.busnum, desc.devnum);

    OsUsbDsdDev *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->fd = -1;
    d->desc = desc;
    d->rate = rate;
    d->bytes_per_frame = desc.subslot_size * 2;
    d->cb = cb;
    d->userdata = userdata;
    d->paused = 1;
    d->last_vol_db = -35.0;
    d->last_sys_vol = -1;

    /* Create lock BEFORE detaching snd-usb-audio so usbaudio_daemon stays connected=true */
    write_usbdsd_lock();

    d->fd = open(devnode, O_RDWR | O_CLOEXEC);
    if (d->fd < 0) {
        fprintf(stderr, "[USB-DSD] open(%s) failed: %s\n", devnode, strerror(errno));
        unlink(USBDSD_LOCK_PATH);
        free(d);
        return NULL;
    }

    int det1 = 0, det2 = 0;
    detach_and_claim(d->fd, desc.stream_iface, &det2);
    detach_and_claim(d->fd, desc.ctrl_iface, &det1);

    int if_ctrl = desc.ctrl_iface;
    int if_strm = desc.stream_iface;
    if (ioctl(d->fd, USBDEVFS_CLAIMINTERFACE, &if_ctrl) < 0) {
        fprintf(stderr, "[USB-DSD] claim ctrl iface %d failed: %s\n", if_ctrl, strerror(errno));
        goto fail;
    }
    d->ctrl_claimed = 1;
    if (ioctl(d->fd, USBDEVFS_CLAIMINTERFACE, &if_strm) < 0) {
        fprintf(stderr, "[USB-DSD] claim stream iface %d failed: %s\n", if_strm, strerror(errno));
        goto fail;
    }
    d->stream_claimed = 1;

    /* Reset streaming altset to 0, configure clock & volume, then select RAW DSD altset */
    struct usbdevfs_setinterface si;
    si.interface = (unsigned int)desc.stream_iface;
    si.altsetting = 0;
    ioctl(d->fd, USBDEVFS_SETINTERFACE, &si);

    if (usb_set_clock_rate(d->fd, desc.ctrl_iface, desc.clock_id, (uint32_t)rate) != 0) {
        fprintf(stderr, "[USB-DSD] SET_CUR clock %d = %d Hz failed\n", desc.clock_id, rate);
        goto fail;
    }

    if (usb_query_fu_vol_range(d->fd, &desc, &d->fu_vmin, &d->fu_vmax, &d->fu_vres) == 0) {
        d->has_fu_vol = 1;
        sync_volume_from_daemon(d, 1);
    }

    si.interface = (unsigned int)desc.stream_iface;
    si.altsetting = (unsigned int)desc.altset;
    if (ioctl(d->fd, USBDEVFS_SETINTERFACE, &si) < 0) {
        fprintf(stderr, "[USB-DSD] SETINTERFACE(%d, %d) failed: %s\n",
                desc.stream_iface, desc.altset, strerror(errno));
        goto fail;
    }

    /* Compute 16.16 nominal packet cadence (High-Speed 8000 uframes/sec) */
    int uframes_per_pkt = 1 << (desc.ep_out_binterval > 0 ? desc.ep_out_binterval - 1 : 0);
    uint64_t nom = (((uint64_t)rate << 16) * (uint64_t)uframes_per_pkt + 4000ULL) / 8000ULL;
    d->nom_step_q16 = (uint32_t)nom;
    d->cur_step_q16 = d->nom_step_q16;
    d->min_step_q16 = (uint32_t)((nom * 98ULL) / 100ULL);
    d->max_step_q16 = (uint32_t)((nom * 102ULL) / 100ULL);
    d->phase_acc_q16 = 0;

    int max_pkt_bytes = (int)desc.ep_out_maxpkt;
    if (max_pkt_bytes < d->bytes_per_frame * 64) max_pkt_bytes = d->bytes_per_frame * 64;
    d->out_buf_cap = PKTS_PER_URB * max_pkt_bytes;

    size_t out_urb_sz = sizeof(struct usbdevfs_urb) + PKTS_PER_URB * sizeof(struct usbdevfs_iso_packet_desc);
    for (int i = 0; i < NUM_OUT_URBS; i++) {
        d->out_urbs[i] = calloc(1, out_urb_sz);
        d->out_bufs[i] = malloc((size_t)d->out_buf_cap);
        if (!d->out_urbs[i] || !d->out_bufs[i]) goto fail;
    }
    if (desc.ep_fb) {
        size_t fb_urb_sz = sizeof(struct usbdevfs_urb) + sizeof(struct usbdevfs_iso_packet_desc);
        for (int i = 0; i < NUM_FB_URBS; i++) {
            d->fb_urbs[i] = calloc(1, fb_urb_sz);
            if (!d->fb_urbs[i]) goto fail;
        }
    }

    if (pthread_create(&d->thr, NULL, usb_dsd_pump_thread, d) != 0) {
        goto fail;
    }
    d->thr_ok = 1;

    fprintf(stderr, "[USB-DSD] Opened %s (if=%d alt=%d ep=0x%02x fb=0x%02x clk=%d rate=%d bpf=%d fu=%d)\n",
            devnode, desc.stream_iface, desc.altset, desc.ep_out, desc.ep_fb,
            desc.clock_id, rate, d->bytes_per_frame, d->has_fu_vol ? desc.fu_id : -1);
    return d;

fail:
    os_usb_dsd_close(d);
    return NULL;
}

void os_usb_dsd_close(OsUsbDsdDev *d) {
    if (!d) return;
    d->quit = 1;
    if (d->thr_ok) {
        pthread_join(d->thr, NULL);
        d->thr_ok = 0;
    }

    if (d->fd >= 0) {
        if (d->stream_claimed) {
            struct usbdevfs_setinterface si;
            si.interface = (unsigned int)d->desc.stream_iface;
            si.altsetting = 0;
            ioctl(d->fd, USBDEVFS_SETINTERFACE, &si);
            int if_s = d->desc.stream_iface;
            ioctl(d->fd, USBDEVFS_RELEASEINTERFACE, &if_s);
            d->stream_claimed = 0;
        }
        if (d->ctrl_claimed) {
            int if_c = d->desc.ctrl_iface;
            ioctl(d->fd, USBDEVFS_RELEASEINTERFACE, &if_c);
            d->ctrl_claimed = 0;
        }
        /* Re-attach kernel snd-usb-audio driver immediately */
        reconnect_iface(d->fd, d->desc.ctrl_iface);
        reconnect_iface(d->fd, d->desc.stream_iface);
        close(d->fd);
        d->fd = -1;
    }

    for (int i = 0; i < NUM_OUT_URBS; i++) {
        free(d->out_urbs[i]);
        free(d->out_bufs[i]);
    }
    for (int i = 0; i < NUM_FB_URBS; i++) {
        free(d->fb_urbs[i]);
    }
    free(d);

    /* Wait briefly for snd-usb-audio to re-enumerate before releasing lock */
    int rc = wait_alsa_card_reattached(800);
    unlink(USBDSD_LOCK_PATH);
    if (rc >= 0) {
        usleep(40000);
        fprintf(stderr, "[USB-DSD] Closed & re-attached snd-usb-audio (card %d)\n", rc);
    } else {
        fprintf(stderr, "[USB-DSD] Closed (snd-usb-audio re-attach pending)\n");
    }
}

void os_usb_dsd_pause(OsUsbDsdDev *d, int pause_on) {
    if (!d) return;
    d->paused = pause_on ? 1 : 0;
}

int os_usb_dsd_bytes_per_frame(const OsUsbDsdDev *d) {
    return d ? d->bytes_per_frame : 8;
}

int os_usb_dsd_rate(const OsUsbDsdDev *d) {
    return d ? d->rate : 0;
}
