#define _POSIX_C_SOURCE 200809L

#include "usbaudio_link.h"
#include "oversample/os_usb_dsd.h"
#include "cJSON.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define USBEQ_SHM_PATH         "/tmp/usbeq_params.bin"
#define USBEQ_BUILTIN_SHM_PATH "/tmp/usbeq_builtin_params.bin"
#define USBEQ_STATE_PATH       "/tmp/usbaudio_state.json"
#define USBEQ_DAEMON_PID       "/tmp/usbaudio_daemon.pid"
#define USBEQ_RELOAD_FLAG      "/tmp/usbaudio_reload"

#define USBEQ_MAGIC        0x55534245u
#define USBEQ_ABI_VER      1u

enum {
    EQ_TYPE_PK = 0,
    EQ_TYPE_LS = 1,
    EQ_TYPE_HS = 2
};

enum {
    EQ_MODE_GEQ = 0,
    EQ_MODE_PEQ = 1
};

typedef struct {
    int32_t type;
    int32_t enabled;
    float   freq_hz;
    float   gain_db;
    float   q;
} UsbEqBand;

typedef struct {
    uint32_t  magic;
    uint32_t  abi_ver;
    uint32_t  version;
    int32_t   enabled;
    int32_t   eq_mode;
    int32_t   auto_preamp;
    int32_t   num_bands;
    float     preamp_db;
    UsbEqBand bands[USBLINK_MAX_BANDS];
    int32_t   sw_vol_active;
    float     sw_vol_gain;
} UsbEqShm;

typedef struct {
    char      id[32];
    char      name[48];
    int       is_custom;
    int       eq_mode;
    int       auto_preamp;
    float     preamp_db;
    UsbEqBand bands[USBLINK_MAX_BANDS];
} LinkPreset;

typedef struct {
    int       eq_enabled;
    char      active_preset_id[32];
    int       eq_mode;
    int       auto_preamp;
    float     preamp_db;
    UsbEqBand bands[USBLINK_MAX_BANDS];
} EqProfile;

typedef struct {
    int       vol_curve;
    int       eq_enabled;
    int       eq_install_on_boot;
    char      active_preset_id[32];
    int       eq_mode;
    int       auto_preamp;
    float     preamp_db;
    UsbEqBand bands[USBLINK_MAX_BANDS];
    EqProfile builtin_eq;
} LinkSettings;

static const float DEFAULT_FREQS[USBLINK_MAX_BANDS] = {
    31.0f, 62.0f, 125.0f, 250.0f, 500.0f,
    1000.0f, 2000.0f, 4000.0f, 8000.0f, 16000.0f
};

static UsbLinkState g_state;
static LinkPreset   g_presets[USBLINK_MAX_PRESETS];
static int          g_preset_count = 0;
static LinkSettings g_settings;

static unsigned int g_last_poll_ms = 0;
static time_t       g_state_mtime = 0;
static off_t        g_state_size = -1;
static time_t       g_settings_mtime = 0;
static time_t       g_presets_mtime = 0;
static int          g_prev_alive = 0;
static int          g_prev_connected = 0;
static int          g_prev_card = -1;
static int          g_prev_hp_plugged = -1;

static int detect_builtin_audiocodec_card(void) {
    for (int i = 0; i < 8; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/proc/asound/card%d/id", i);
        FILE *fp = fopen(p, "r");
        if (!fp) continue;
        char id[64] = "";
        int match = 0;
        if (fgets(id, (int)sizeof(id), fp)) {
            size_t l = strlen(id);
            while (l > 0 && (id[l - 1] == '\n' || id[l - 1] == '\r' || id[l - 1] == ' ')) id[--l] = '\0';
            if (strcmp(id, "audiocodec") == 0) match = 1;
        }
        fclose(fp);
        if (match) return i;
    }
    return 0;
}

static void populate_builtin_fallback(UsbLinkState *st) {
    if (!st) return;
    if (st->builtin_card_index < 0) {
        st->builtin_card_index = detect_builtin_audiocodec_card();
    }
    if (!st->builtin_card_name[0]) {
        snprintf(st->builtin_card_name, sizeof(st->builtin_card_name), "audiocodec");
    }
    if (st->num_builtin_rates <= 0) {
        static const int def_rates[4] = { 44100, 48000, 96000, 192000 };
        for (int i = 0; i < 4; i++) st->builtin_rates[i] = def_rates[i];
        st->num_builtin_rates = 4;
    }
    if (st->builtin_fmt_mask == 0u) {
        st->builtin_fmt_mask = USBLINK_FMT_S16 | USBLINK_FMT_S24;
    }
}

static float clamp_f(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static double clamp_d(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static char *read_whole_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz <= 0 || sz > 512 * 1024) { fclose(fp); return NULL; }
    rewind(fp);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

static int write_file_atomic(const char *path, const char *data) {
    char tmp[320];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return -1;
    size_t len = strlen(data);
    size_t w = fwrite(data, 1, len, fp);
    int rc = fflush(fp);
    fclose(fp);
    if (w != len || rc != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void fill_preset(LinkPreset *p, const char *id, const char *name,
                        int is_custom, const float gains[USBLINK_MAX_BANDS]) {
    memset(p, 0, sizeof(*p));
    snprintf(p->id, sizeof(p->id), "%s", id);
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->is_custom = is_custom;
    p->eq_mode = EQ_MODE_GEQ;
    p->auto_preamp = 1;
    p->preamp_db = 0.0f;
    for (int i = 0; i < USBLINK_MAX_BANDS; i++) {
        p->bands[i].type = EQ_TYPE_PK;
        p->bands[i].enabled = 1;
        p->bands[i].freq_hz = DEFAULT_FREQS[i];
        p->bands[i].gain_db = gains ? gains[i] : 0.0f;
        p->bands[i].q = 1.414f;
    }
}

static void init_builtin_presets(void) {
    /*                        31     62    125    250    500     1k     2k     4k     8k    16k */
    static const float G_FLAT[10]   = {  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f };
    static const float G_HARMAN[10] = {  4.5f,  5.5f,  2.5f, -2.0f, -0.5f,  0.5f,  3.0f,  4.0f,  1.0f,  2.5f };
    static const float G_BASS[10]   = {  7.5f,  8.5f,  5.5f,  1.5f, -1.5f, -2.0f, -0.5f,  0.5f,  1.5f,  1.5f };
    static const float G_VOCAL[10]  = { -4.5f, -4.0f, -2.5f,  0.0f,  2.0f,  4.5f,  5.5f,  3.0f, -3.5f,  2.0f };
    static const float G_RETRO[10]  = {  3.5f,  5.0f,  4.5f,  3.0f,  1.5f,  0.0f, -2.5f, -5.0f, -6.5f, -7.0f };
    static const float G_BRIGHT[10] = { -3.5f, -3.0f, -2.0f, -1.5f, -0.5f,  1.0f,  3.5f,  5.5f,  6.5f,  7.0f };
    static const float G_NIGHT[10]  = {  5.5f,  6.0f,  3.0f,  1.0f, -0.5f, -1.0f, -2.5f, -3.5f, -1.5f, -2.5f };

    fill_preset(&g_presets[0], "flat",   "平直原声 (Flat)",          0, G_FLAT);
    fill_preset(&g_presets[1], "harman", "哈曼目标 (Harman IEM)",    0, G_HARMAN);
    fill_preset(&g_presets[2], "bass",   "低频增强 (Bass Boost)",    0, G_BASS);
    fill_preset(&g_presets[3], "vocal",  "人声清晰 (Vocal / ASMR)",  0, G_VOCAL);
    fill_preset(&g_presets[4], "retro",  "复古暖声 (Retro Warm)",    0, G_RETRO);
    fill_preset(&g_presets[5], "bright", "通透解析 (Bright Detail)", 0, G_BRIGHT);
    fill_preset(&g_presets[6], "night",  "深夜轻听 (Late Night)",    0, G_NIGHT);

    for (int c = 0; c < USBLINK_CUSTOM_N; c++) {
        char id[32], name[48];
        snprintf(id, sizeof(id), "custom%d", c + 1);
        snprintf(name, sizeof(name), "自定义 %d", c + 1);
        fill_preset(&g_presets[USBLINK_BUILTIN_N + c], id, name, 1, G_FLAT);
    }
    g_preset_count = USBLINK_MAX_PRESETS;
}

static void eq_profile_default(EqProfile *p, int default_enabled) {
    memset(p, 0, sizeof(*p));
    p->eq_enabled = default_enabled ? 1 : 0;
    snprintf(p->active_preset_id, sizeof(p->active_preset_id), "flat");
    p->eq_mode = EQ_MODE_GEQ;
    p->auto_preamp = 1;
    p->preamp_db = 0.0f;
    for (int i = 0; i < USBLINK_MAX_BANDS; i++) {
        p->bands[i].type = EQ_TYPE_PK;
        p->bands[i].enabled = 1;
        p->bands[i].freq_hz = DEFAULT_FREQS[i];
        p->bands[i].gain_db = 0.0f;
        p->bands[i].q = 1.414f;
    }
}

static void settings_default(LinkSettings *s) {
    memset(s, 0, sizeof(*s));
    s->vol_curve = 0;
    s->eq_enabled = 1;
    s->eq_install_on_boot = 1;
    snprintf(s->active_preset_id, sizeof(s->active_preset_id), "flat");
    s->eq_mode = EQ_MODE_GEQ;
    s->auto_preamp = 1;
    s->preamp_db = 0.0f;
    for (int i = 0; i < USBLINK_MAX_BANDS; i++) {
        s->bands[i].type = EQ_TYPE_PK;
        s->bands[i].enabled = 1;
        s->bands[i].freq_hz = DEFAULT_FREQS[i];
        s->bands[i].gain_db = 0.0f;
        s->bands[i].q = 1.414f;
    }
    eq_profile_default(&s->builtin_eq, 0);
}

static void bands_from_json(const cJSON *arr, UsbEqBand *bands) {
    if (!cJSON_IsArray(arr)) return;
    int n = cJSON_GetArraySize(arr);
    if (n > USBLINK_MAX_BANDS) n = USBLINK_MAX_BANDS;
    for (int i = 0; i < n; i++) {
        cJSON *el = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(el)) continue;
        cJSON *t = cJSON_GetObjectItemCaseSensitive(el, "type");
        cJSON *en = cJSON_GetObjectItemCaseSensitive(el, "enabled");
        cJSON *f = cJSON_GetObjectItemCaseSensitive(el, "freq");
        cJSON *g = cJSON_GetObjectItemCaseSensitive(el, "gain");
        cJSON *q = cJSON_GetObjectItemCaseSensitive(el, "q");
        if (cJSON_IsNumber(t)) bands[i].type = (int32_t)clamp_d(t->valuedouble, 0, 2);
        if (cJSON_IsBool(en)) bands[i].enabled = cJSON_IsTrue(en) ? 1 : 0;
        else if (cJSON_IsNumber(en)) bands[i].enabled = en->valueint ? 1 : 0;
        if (cJSON_IsNumber(f)) bands[i].freq_hz = clamp_f((float)f->valuedouble, 20.0f, 20000.0f);
        if (cJSON_IsNumber(g)) bands[i].gain_db = clamp_f((float)g->valuedouble, -12.0f, 12.0f);
        if (cJSON_IsNumber(q)) bands[i].q = clamp_f((float)q->valuedouble, 0.3f, 10.0f);
    }
}

static cJSON *bands_to_json(const UsbEqBand *bands) {
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < USBLINK_MAX_BANDS; i++) {
        cJSON *el = cJSON_CreateObject();
        cJSON_AddNumberToObject(el, "type", bands[i].type);
        cJSON_AddBoolToObject(el, "enabled", bands[i].enabled ? 1 : 0);
        cJSON_AddNumberToObject(el, "freq", (double)bands[i].freq_hz);
        cJSON_AddNumberToObject(el, "gain", (double)bands[i].gain_db);
        cJSON_AddNumberToObject(el, "q", (double)bands[i].q);
        cJSON_AddItemToArray(arr, el);
    }
    return arr;
}

static int detect_installed_appdir(char *out_dir, size_t sz) {
    static const char *const candidates[] = {
        "/mnt/SDCARD/Apps/UsbAudio",
        "/mnt/SDCARD/Apps/UsbAudioBrick"
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        char sh_path[300], bin_path[300];
        snprintf(sh_path, sizeof(sh_path), "%s/scripts/daemon.sh", candidates[i]);
        snprintf(bin_path, sizeof(bin_path), "%s/bin/usbaudio_daemon", candidates[i]);
        if (access(sh_path, F_OK) == 0 && access(bin_path, F_OK) == 0) {
            if (out_dir && sz > 0) snprintf(out_dir, sz, "%s", candidates[i]);
            return 1;
        }
    }
    return 0;
}

static int detect_daemon_pid(void) {
    FILE *fp = fopen(USBEQ_DAEMON_PID, "r");
    if (!fp) return 0;
    int pid = 0;
    if (fscanf(fp, "%d", &pid) != 1 || pid <= 1) {
        fclose(fp);
        return 0;
    }
    fclose(fp);

    if (kill((pid_t)pid, 0) != 0 && errno != EPERM) {
        return 0;
    }

    char cmd_path[64];
    snprintf(cmd_path, sizeof(cmd_path), "/proc/%d/cmdline", pid);
    FILE *cf = fopen(cmd_path, "rb");
    if (!cf) return 0;
    char cmd[256];
    size_t n = fread(cmd, 1, sizeof(cmd) - 1, cf);
    fclose(cf);
    if (n == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        if (cmd[i] == '\0') cmd[i] = ' ';
    }
    cmd[n] = '\0';
    if (!strstr(cmd, "usbaudio_daemon")) {
        return 0;
    }
    return pid;
}

static void add_unique_rate(int *rates, int *count, int max_rates, int r) {
    if (r < 8000 || r > 384000) return;
    for (int i = 0; i < *count; i++) {
        if (rates[i] == r) return;
    }
    if (*count < max_rates) rates[(*count)++] = r;
}

static void flush_dsd_altset_caps(unsigned int dsd_fmt, const int *alt_rates, int alt_n,
                                  int *out_max_dsd_osr) {
    if (!out_max_dsd_osr || dsd_fmt == 0u || alt_n <= 0) return;
    int bpw = (dsd_fmt == USBLINK_FMT_DSD_U32_BE || dsd_fmt == USBLINK_FMT_DSD_U32_LE) ? 32 : 16;
    for (int i = 0; i < alt_n; i++) {
        int r = alt_rates[i];
        int osr = 0;
        if (bpw == 32) {
            if (r >= 352800) osr = 256;
            else if (r >= 176400) osr = 128;
            else if (r >= 88200) osr = 64;
        } else {
            if (r >= 352800) osr = 128;
            else if (r >= 176400) osr = 64;
        }
        if (osr > *out_max_dsd_osr) *out_max_dsd_osr = osr;
    }
}

static void parse_rates_inline(const char *p, int *rates, int *out_count, int max_rates) {
    if (strstr(p, "continuous")) {
        long lo = 0, hi = 0;
        if (sscanf(p, " %ld - %ld", &lo, &hi) == 2 && hi >= lo) {
            static const int std_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000 };
            for (size_t i = 0; i < sizeof(std_rates) / sizeof(std_rates[0]); i++) {
                if (std_rates[i] >= lo && std_rates[i] <= hi) {
                    add_unique_rate(rates, out_count, max_rates, std_rates[i]);
                }
            }
        }
    } else {
        while (*p) {
            while (*p && (*p < '0' || *p > '9')) p++;
            if (!*p) break;
            char *endp = NULL;
            long v = strtol(p, &endp, 10);
            if (endp == p) break;
            add_unique_rate(rates, out_count, max_rates, (int)v);
            p = endp;
        }
    }
}

static void parse_stream0_caps(int card_idx, int *rates, int *out_count, int max_rates,
                               unsigned int *out_fmt_mask, int *out_max_dsd_osr, int parse_rates) {
    if (out_fmt_mask) *out_fmt_mask = 0u;
    if (out_max_dsd_osr) *out_max_dsd_osr = 0;
    if (parse_rates && out_count) *out_count = 0;
    if (card_idx < 0) return;
    char path[64];
    snprintf(path, sizeof(path), "/proc/asound/card%d/stream0", card_idx);
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    char line[256];
    int in_playback = 0;
    unsigned int cur_dsd_fmt = 0u;
    int cur_alt_rates[USBLINK_MAX_RATES];
    int cur_alt_n = 0;

    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Playback:", 9) == 0) {
            flush_dsd_altset_caps(cur_dsd_fmt, cur_alt_rates, cur_alt_n, out_max_dsd_osr);
            cur_dsd_fmt = 0u; cur_alt_n = 0;
            in_playback = 1;
            continue;
        }
        if (strncmp(line, "Capture:", 8) == 0) {
            flush_dsd_altset_caps(cur_dsd_fmt, cur_alt_rates, cur_alt_n, out_max_dsd_osr);
            cur_dsd_fmt = 0u; cur_alt_n = 0;
            in_playback = 0;
            continue;
        }
        if (!in_playback) continue;

        if (strstr(line, "Altset ") != NULL) {
            flush_dsd_altset_caps(cur_dsd_fmt, cur_alt_rates, cur_alt_n, out_max_dsd_osr);
            cur_dsd_fmt = 0u; cur_alt_n = 0;
            continue;
        }

        char *fp_fmt = strstr(line, "Format:");
        if (fp_fmt) {
            unsigned int dsd_bit = 0u;
            int is_usbraw_alt = 0;
            if (strstr(fp_fmt, "DSD_U32_BE"))      dsd_bit = USBLINK_FMT_DSD_U32_BE;
            else if (strstr(fp_fmt, "DSD_U32_LE")) dsd_bit = USBLINK_FMT_DSD_U32_LE;
            else if (strstr(fp_fmt, "DSD_U16_BE")) dsd_bit = USBLINK_FMT_DSD_U16_BE;
            else if (strstr(fp_fmt, "DSD_U16_LE")) dsd_bit = USBLINK_FMT_DSD_U16_LE;
            else if (strstr(fp_fmt, "SPECIAL")) {
                OsUsbDsdDesc udesc;
                if (os_usb_dsd_probe(card_idx, &udesc)) {
                    dsd_bit = (udesc.subslot_size == 4) ? USBLINK_FMT_DSD_U32_BE : USBLINK_FMT_DSD_U16_BE;
                    is_usbraw_alt = 1;
                }
            }
            if (dsd_bit != 0u) {
                cur_dsd_fmt = dsd_bit;
                if (out_fmt_mask) {
                    *out_fmt_mask |= dsd_bit;
                    if (is_usbraw_alt) *out_fmt_mask |= USBLINK_FMT_DSD_USBRAW;
                }
            } else if (out_fmt_mask) {
                if (strstr(fp_fmt, "S32") || strstr(fp_fmt, "FLOAT")) *out_fmt_mask |= USBLINK_FMT_S32;
                if (strstr(fp_fmt, "S24")) *out_fmt_mask |= USBLINK_FMT_S24;
                if (strstr(fp_fmt, "S16")) *out_fmt_mask |= USBLINK_FMT_S16;
            }
        }
        char *fp_bits = strstr(line, "Bits:");
        if (fp_bits && out_fmt_mask && cur_dsd_fmt == 0u) {
            int b = atoi(fp_bits + 5);
            if (b >= 32) *out_fmt_mask |= USBLINK_FMT_S32;
            else if (b >= 24) *out_fmt_mask |= USBLINK_FMT_S24;
            else if (b >= 16) *out_fmt_mask |= USBLINK_FMT_S16;
        }

        char *p = strstr(line, "Rates:");
        if (!p) continue;
        p += 6;
        parse_rates_inline(p, cur_alt_rates, &cur_alt_n, USBLINK_MAX_RATES);
        if (parse_rates && rates && out_count && cur_dsd_fmt == 0u) {
            parse_rates_inline(p, rates, out_count, max_rates);
        }
    }
    flush_dsd_altset_caps(cur_dsd_fmt, cur_alt_rates, cur_alt_n, out_max_dsd_osr);
    fclose(fp);
    if (parse_rates && rates && out_count) {
        for (int i = 0; i < *out_count; i++) {
            for (int j = i + 1; j < *out_count; j++) {
                if (rates[j] < rates[i]) {
                    int tmp = rates[i];
                    rates[i] = rates[j];
                    rates[j] = tmp;
                }
            }
        }
    }
}

static int find_preset_index_by_id(const char *id) {
    if (!id || !id[0]) return 0;
    for (int i = 0; i < g_preset_count; i++) {
        if (strcmp(g_presets[i].id, id) == 0) return i;
    }
    return 0;
}

static void sync_preset_label_to_state(void) {
    g_state.eq_enabled = g_settings.eq_enabled ? 1 : 0;
    snprintf(g_state.active_preset_id, sizeof(g_state.active_preset_id), "%s", g_settings.active_preset_id);
    int idx = find_preset_index_by_id(g_settings.active_preset_id);
    g_state.active_preset_idx = idx;
    if (idx >= 0 && idx < g_preset_count) {
        snprintf(g_state.active_preset_name, sizeof(g_state.active_preset_name), "%s", g_presets[idx].name);
    } else {
        snprintf(g_state.active_preset_name, sizeof(g_state.active_preset_name), "平直原声 (Flat)");
    }

    g_state.builtin_eq_enabled = g_settings.builtin_eq.eq_enabled ? 1 : 0;
    snprintf(g_state.builtin_active_preset_id, sizeof(g_state.builtin_active_preset_id), "%s", g_settings.builtin_eq.active_preset_id);
    int bidx = find_preset_index_by_id(g_settings.builtin_eq.active_preset_id);
    g_state.builtin_active_preset_idx = bidx;
    if (bidx >= 0 && bidx < g_preset_count) {
        snprintf(g_state.builtin_active_preset_name, sizeof(g_state.builtin_active_preset_name), "%s", g_presets[bidx].name);
    } else {
        snprintf(g_state.builtin_active_preset_name, sizeof(g_state.builtin_active_preset_name), "平直原声 (Flat)");
    }
}

static void load_app_presets_if_changed(int force) {
    if (!g_state.appdir[0]) return;
    char path[320];
    snprintf(path, sizeof(path), "%s/presets.json", g_state.appdir);
    struct stat st;
    if (stat(path, &st) != 0) {
        snprintf(path, sizeof(path), "%s/eq_presets.json", g_state.appdir);
        if (stat(path, &st) != 0) return;
    }
    if (!force && st.st_mtime == g_presets_mtime) return;
    g_presets_mtime = st.st_mtime;

    init_builtin_presets();
    char *txt = read_whole_file(path);
    if (!txt) return;
    cJSON *root = cJSON_Parse(txt);
    free(txt);
    if (!root) return;

    cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "custom_presets");
    if (cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr);
        for (int i = 0; i < n; i++) {
            cJSON *item = cJSON_GetArrayItem(arr, i);
            if (!cJSON_IsObject(item)) continue;
            cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
            if (!cJSON_IsString(id) || !id->valuestring) continue;
            for (int k = USBLINK_BUILTIN_N; k < g_preset_count; k++) {
                if (strcmp(g_presets[k].id, id->valuestring) == 0) {
                    cJSON *nm = cJSON_GetObjectItemCaseSensitive(item, "name");
                    cJSON *md = cJSON_GetObjectItemCaseSensitive(item, "eq_mode");
                    cJSON *ap = cJSON_GetObjectItemCaseSensitive(item, "auto_preamp");
                    cJSON *pa = cJSON_GetObjectItemCaseSensitive(item, "preamp_db");
                    if (cJSON_IsString(nm) && nm->valuestring && nm->valuestring[0]) {
                        snprintf(g_presets[k].name, sizeof(g_presets[k].name), "%s", nm->valuestring);
                    }
                    if (cJSON_IsNumber(md)) g_presets[k].eq_mode = md->valueint ? EQ_MODE_PEQ : EQ_MODE_GEQ;
                    if (cJSON_IsBool(ap)) g_presets[k].auto_preamp = cJSON_IsTrue(ap) ? 1 : 0;
                    else if (cJSON_IsNumber(ap)) g_presets[k].auto_preamp = ap->valueint ? 1 : 0;
                    if (cJSON_IsNumber(pa)) g_presets[k].preamp_db = clamp_f((float)pa->valuedouble, -15.0f, 6.0f);
                    bands_from_json(cJSON_GetObjectItemCaseSensitive(item, "bands"), g_presets[k].bands);
                    break;
                }
            }
        }
    }
    cJSON_Delete(root);
}

static void load_app_settings_if_changed(int force) {
    if (!g_state.appdir[0]) return;
    char path[320];
    snprintf(path, sizeof(path), "%s/settings.json", g_state.appdir);
    struct stat st;
    if (stat(path, &st) != 0) {
        if (force) sync_preset_label_to_state();
        return;
    }
    if (!force && st.st_mtime == g_settings_mtime) return;
    g_settings_mtime = st.st_mtime;

    settings_default(&g_settings);
    char *txt = read_whole_file(path);
    if (!txt) {
        sync_preset_label_to_state();
        return;
    }
    cJSON *root = cJSON_Parse(txt);
    free(txt);
    if (!root) {
        sync_preset_label_to_state();
        return;
    }

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "vol_curve");
    if (cJSON_IsNumber(v)) g_settings.vol_curve = (int)clamp_d(v->valuedouble, 0, 2);
    v = cJSON_GetObjectItemCaseSensitive(root, "eq_enabled");
    if (cJSON_IsBool(v)) g_settings.eq_enabled = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_settings.eq_enabled = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "eq_install_on_boot");
    if (cJSON_IsBool(v)) g_settings.eq_install_on_boot = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_settings.eq_install_on_boot = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "active_preset_id");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_settings.active_preset_id, sizeof(g_settings.active_preset_id), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItemCaseSensitive(root, "eq_mode");
    if (cJSON_IsNumber(v)) g_settings.eq_mode = v->valueint ? EQ_MODE_PEQ : EQ_MODE_GEQ;
    v = cJSON_GetObjectItemCaseSensitive(root, "auto_preamp");
    if (cJSON_IsBool(v)) g_settings.auto_preamp = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_settings.auto_preamp = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "preamp_db");
    if (cJSON_IsNumber(v)) g_settings.preamp_db = clamp_f((float)v->valuedouble, -15.0f, 6.0f);
    bands_from_json(cJSON_GetObjectItemCaseSensitive(root, "bands"), g_settings.bands);

    cJSON *bi = cJSON_GetObjectItemCaseSensitive(root, "builtin_eq");
    if (cJSON_IsObject(bi)) {
        v = cJSON_GetObjectItemCaseSensitive(bi, "eq_enabled");
        if (cJSON_IsBool(v)) g_settings.builtin_eq.eq_enabled = cJSON_IsTrue(v) ? 1 : 0;
        else if (cJSON_IsNumber(v)) g_settings.builtin_eq.eq_enabled = v->valueint ? 1 : 0;
        v = cJSON_GetObjectItemCaseSensitive(bi, "active_preset_id");
        if (cJSON_IsString(v) && v->valuestring) {
            snprintf(g_settings.builtin_eq.active_preset_id, sizeof(g_settings.builtin_eq.active_preset_id), "%s", v->valuestring);
        }
        v = cJSON_GetObjectItemCaseSensitive(bi, "eq_mode");
        if (cJSON_IsNumber(v)) g_settings.builtin_eq.eq_mode = v->valueint ? EQ_MODE_PEQ : EQ_MODE_GEQ;
        v = cJSON_GetObjectItemCaseSensitive(bi, "auto_preamp");
        if (cJSON_IsBool(v)) g_settings.builtin_eq.auto_preamp = cJSON_IsTrue(v) ? 1 : 0;
        else if (cJSON_IsNumber(v)) g_settings.builtin_eq.auto_preamp = v->valueint ? 1 : 0;
        v = cJSON_GetObjectItemCaseSensitive(bi, "preamp_db");
        if (cJSON_IsNumber(v)) g_settings.builtin_eq.preamp_db = clamp_f((float)v->valuedouble, -15.0f, 6.0f);
        bands_from_json(cJSON_GetObjectItemCaseSensitive(bi, "bands"), g_settings.builtin_eq.bands);
    }

    cJSON_Delete(root);
    sync_preset_label_to_state();
}

static void write_eq_shm_file(const char *shm_path, int enabled, int eq_mode,
                              int auto_preamp, float preamp_db,
                              const UsbEqBand *bands, int preserve_sw_vol) {
    int fd = open(shm_path, O_RDWR | O_CREAT, 0644);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) != 0 || (size_t)st.st_size != sizeof(UsbEqShm)) {
            if (ftruncate(fd, (off_t)sizeof(UsbEqShm)) != 0) {
                close(fd);
                fd = -1;
            }
        }
    }
    if (fd < 0) return;
    void *p = mmap(NULL, sizeof(UsbEqShm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return;

    UsbEqShm *dst = (UsbEqShm *)p;
    uint32_t next_ver = 1;
    int32_t sw_act = 0;
    float sw_gain = 1.0f;
    if (dst->magic == USBEQ_MAGIC && dst->abi_ver == USBEQ_ABI_VER) {
        next_ver = dst->version + 1;
        if (preserve_sw_vol) {
            sw_act = dst->sw_vol_active;
            sw_gain = dst->sw_vol_gain;
        }
    }
    dst->magic = USBEQ_MAGIC;
    dst->abi_ver = USBEQ_ABI_VER;
    dst->enabled = enabled ? 1 : 0;
    dst->eq_mode = eq_mode;
    dst->auto_preamp = auto_preamp ? 1 : 0;
    dst->num_bands = USBLINK_MAX_BANDS;
    dst->preamp_db = clamp_f(preamp_db, -15.0f, 6.0f);
    for (int i = 0; i < USBLINK_MAX_BANDS; i++) {
        dst->bands[i] = bands[i];
    }
    dst->sw_vol_active = preserve_sw_vol ? sw_act : 0;
    dst->sw_vol_gain = preserve_sw_vol ? sw_gain : 1.0f;
    __sync_synchronize();
    dst->version = next_ver;
    munmap(dst, sizeof(UsbEqShm));
}

static int save_app_settings_and_shm(int is_builtin) {
    /* 1. Write target SHM immediately for zero-latency live EQ switch */
    if (is_builtin) {
        write_eq_shm_file(USBEQ_BUILTIN_SHM_PATH, g_settings.builtin_eq.eq_enabled,
                          g_settings.builtin_eq.eq_mode, g_settings.builtin_eq.auto_preamp,
                          g_settings.builtin_eq.preamp_db, g_settings.builtin_eq.bands, 0);
    } else {
        write_eq_shm_file(USBEQ_SHM_PATH, g_settings.eq_enabled,
                          g_settings.eq_mode, g_settings.auto_preamp,
                          g_settings.preamp_db, g_settings.bands, 1);
    }

    /* 2. Persist BOTH USB EQ and Built-in EQ to <appdir>/settings.json */
    if (g_state.appdir[0]) {
        char path[320];
        snprintf(path, sizeof(path), "%s/settings.json", g_state.appdir);
        cJSON *root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "vol_curve", g_settings.vol_curve);
        cJSON_AddBoolToObject(root, "eq_enabled", g_settings.eq_enabled ? 1 : 0);
        cJSON_AddBoolToObject(root, "eq_install_on_boot", g_settings.eq_install_on_boot ? 1 : 0);
        cJSON_AddStringToObject(root, "active_preset_id", g_settings.active_preset_id);
        cJSON_AddNumberToObject(root, "eq_mode", g_settings.eq_mode);
        cJSON_AddBoolToObject(root, "auto_preamp", g_settings.auto_preamp ? 1 : 0);
        cJSON_AddNumberToObject(root, "preamp_db", (double)g_settings.preamp_db);
        cJSON_AddItemToObject(root, "bands", bands_to_json(g_settings.bands));

        cJSON *bi = cJSON_CreateObject();
        cJSON_AddBoolToObject(bi, "eq_enabled", g_settings.builtin_eq.eq_enabled ? 1 : 0);
        cJSON_AddStringToObject(bi, "active_preset_id", g_settings.builtin_eq.active_preset_id);
        cJSON_AddNumberToObject(bi, "eq_mode", g_settings.builtin_eq.eq_mode);
        cJSON_AddBoolToObject(bi, "auto_preamp", g_settings.builtin_eq.auto_preamp ? 1 : 0);
        cJSON_AddNumberToObject(bi, "preamp_db", (double)g_settings.builtin_eq.preamp_db);
        cJSON_AddItemToObject(bi, "bands", bands_to_json(g_settings.builtin_eq.bands));
        cJSON_AddItemToObject(root, "builtin_eq", bi);

        char *out = cJSON_Print(root);
        cJSON_Delete(root);
        if (out) {
            write_file_atomic(path, out);
            free(out);
            struct stat st;
            if (stat(path, &st) == 0) g_settings_mtime = st.st_mtime;
        }
    }

    /* 3. Notify usbaudio_daemon to reload */
    int rfd = open(USBEQ_RELOAD_FLAG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (rfd >= 0) close(rfd);

    sync_preset_label_to_state();
    return 0;
}

static void parse_state_json_if_changed(int force) {
    struct stat st;
    if (stat(USBEQ_STATE_PATH, &st) != 0) return;
    if (!force && st.st_mtime == g_state_mtime && st.st_size == g_state_size) return;
    g_state_mtime = st.st_mtime;
    g_state_size = st.st_size;

    char *txt = read_whole_file(USBEQ_STATE_PATH);
    if (!txt) return;
    cJSON *root = cJSON_Parse(txt);
    free(txt);
    if (!root) return;

    cJSON *v;
    v = cJSON_GetObjectItemCaseSensitive(root, "daemon_pid");
    if (cJSON_IsNumber(v)) g_state.daemon_pid = v->valueint;
    v = cJSON_GetObjectItemCaseSensitive(root, "connected");
    if (cJSON_IsBool(v)) g_state.connected = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_state.connected = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "card_index");
    if (cJSON_IsNumber(v)) g_state.card_index = v->valueint;
    v = cJSON_GetObjectItemCaseSensitive(root, "card_name");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_state.card_name, sizeof(g_state.card_name), "%s", v->valuestring);
    } else {
        g_state.card_name[0] = '\0';
    }
    v = cJSON_GetObjectItemCaseSensitive(root, "mixer_name");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_state.mixer_name, sizeof(g_state.mixer_name), "%s", v->valuestring);
    } else {
        g_state.mixer_name[0] = '\0';
    }
    v = cJSON_GetObjectItemCaseSensitive(root, "db_min");
    if (cJSON_IsNumber(v)) g_state.db_min = v->valuedouble;
    v = cJSON_GetObjectItemCaseSensitive(root, "db_max");
    if (cJSON_IsNumber(v)) g_state.db_max = v->valuedouble;
    v = cJSON_GetObjectItemCaseSensitive(root, "db_cur");
    if (cJSON_IsNumber(v)) g_state.db_cur = v->valuedouble;
    v = cJSON_GetObjectItemCaseSensitive(root, "sys_vol");
    if (cJSON_IsNumber(v)) g_state.sys_vol = v->valueint;
    v = cJSON_GetObjectItemCaseSensitive(root, "muted");
    if (cJSON_IsBool(v)) g_state.muted = cJSON_IsTrue(v) ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "sw_vol_fallback");
    if (cJSON_IsBool(v)) g_state.sw_vol_fallback = cJSON_IsTrue(v) ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "eq_plugin_installed");
    if (cJSON_IsBool(v)) g_state.eq_plugin_installed = cJSON_IsTrue(v) ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "asound_hooked");
    if (cJSON_IsBool(v)) g_state.asound_hooked = cJSON_IsTrue(v) ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "appdir");
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        snprintf(g_state.appdir, sizeof(g_state.appdir), "%s", v->valuestring);
        g_state.app_installed = 1;
    }

    g_state.num_supported_rates = 0;
    cJSON *rarr = cJSON_GetObjectItemCaseSensitive(root, "supported_rates");
    if (cJSON_IsArray(rarr)) {
        int n = cJSON_GetArraySize(rarr);
        for (int i = 0; i < n && g_state.num_supported_rates < USBLINK_MAX_RATES; i++) {
            cJSON *el = cJSON_GetArrayItem(rarr, i);
            if (cJSON_IsNumber(el) && el->valueint >= 8000) {
                g_state.supported_rates[g_state.num_supported_rates++] = el->valueint;
            }
        }
    }

    g_state.hid_connected = 0;
    g_state.hid_dev[0] = '\0';
    g_state.hid_name[0] = '\0';
    g_state.hid_last_key[0] = '\0';
    v = cJSON_GetObjectItemCaseSensitive(root, "hid_connected");
    if (cJSON_IsBool(v)) g_state.hid_connected = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_state.hid_connected = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "hid_dev");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_state.hid_dev, sizeof(g_state.hid_dev), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItemCaseSensitive(root, "hid_name");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_state.hid_name, sizeof(g_state.hid_name), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItemCaseSensitive(root, "hid_last_key");
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(g_state.hid_last_key, sizeof(g_state.hid_last_key), "%s", v->valuestring);
    }

    /* Built-in audiocodec fields */
    v = cJSON_GetObjectItemCaseSensitive(root, "builtin_card_index");
    if (cJSON_IsNumber(v)) g_state.builtin_card_index = v->valueint;
    v = cJSON_GetObjectItemCaseSensitive(root, "builtin_card_name");
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        snprintf(g_state.builtin_card_name, sizeof(g_state.builtin_card_name), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItemCaseSensitive(root, "hp_plugged");
    if (cJSON_IsBool(v)) g_state.hp_plugged = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_state.hp_plugged = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "builtin_eq_enabled");
    if (cJSON_IsBool(v)) g_state.builtin_eq_enabled = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_state.builtin_eq_enabled = v->valueint ? 1 : 0;
    v = cJSON_GetObjectItemCaseSensitive(root, "builtin_dmix_eq_hooked");
    if (cJSON_IsBool(v)) g_state.builtin_dmix_eq_hooked = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) g_state.builtin_dmix_eq_hooked = v->valueint ? 1 : 0;

    cJSON *brarr = cJSON_GetObjectItemCaseSensitive(root, "builtin_rates");
    if (cJSON_IsArray(brarr)) {
        g_state.num_builtin_rates = 0;
        int n = cJSON_GetArraySize(brarr);
        for (int i = 0; i < n && g_state.num_builtin_rates < USBLINK_MAX_RATES; i++) {
            cJSON *el = cJSON_GetArrayItem(brarr, i);
            if (cJSON_IsNumber(el) && el->valueint >= 8000) {
                g_state.builtin_rates[g_state.num_builtin_rates++] = el->valueint;
            }
        }
    }
    cJSON *bfarr = cJSON_GetObjectItemCaseSensitive(root, "builtin_formats");
    if (cJSON_IsArray(bfarr)) {
        unsigned int bm = 0u;
        int n = cJSON_GetArraySize(bfarr);
        for (int i = 0; i < n; i++) {
            cJSON *el = cJSON_GetArrayItem(bfarr, i);
            if (cJSON_IsString(el) && el->valuestring) {
                if (strstr(el->valuestring, "S16")) bm |= USBLINK_FMT_S16;
                if (strstr(el->valuestring, "S24")) bm |= USBLINK_FMT_S24;
                if (strstr(el->valuestring, "S32")) bm |= USBLINK_FMT_S32;
            }
        }
        if (bm != 0u) g_state.builtin_fmt_mask = bm;
    }
    populate_builtin_fallback(&g_state);
    cJSON_Delete(root);

    if (g_state.connected && g_state.card_index >= 0) {
        unsigned int proc_mask = 0u;
        int proc_dsd = 0;
        parse_stream0_caps(g_state.card_index, g_state.supported_rates,
                           &g_state.num_supported_rates, USBLINK_MAX_RATES,
                           &proc_mask, &proc_dsd,
                           g_state.num_supported_rates == 0);
        if (proc_mask != 0u) {
            g_state.dac_fmt_mask = proc_mask;
            g_state.max_native_dsd_osr = proc_dsd;
        }
    } else {
        g_state.dac_fmt_mask = 0u;
        g_state.max_native_dsd_osr = 0;
    }
}

void usbaudio_link_init(void) {
    memset(&g_state, 0, sizeof(g_state));
    g_state.card_index = -1;
    g_state.builtin_card_index = -1;
    populate_builtin_fallback(&g_state);
    init_builtin_presets();
    settings_default(&g_settings);

    if (detect_installed_appdir(g_state.appdir, sizeof(g_state.appdir))) {
        g_state.app_installed = 1;
    }
    g_state_mtime = 0;
    g_state_size = -1;
    g_settings_mtime = 0;
    g_presets_mtime = 0;
    g_last_poll_ms = 0;

    usbaudio_link_poll(0, 0, 1, NULL);
    g_prev_alive = g_state.daemon_alive;
    g_prev_connected = g_state.connected;
    g_prev_card = g_state.card_index;
    g_prev_hp_plugged = g_state.hp_plugged;
}

void usbaudio_link_poll(unsigned int now_ms, int screen_off, int force,
                        UsbHotplugEvent *out_event) {
    if (out_event) *out_event = USB_HOTPLUG_NONE;

    unsigned int iv = screen_off ? 15000u : 2000u;
    if (!force && g_last_poll_ms != 0 && (now_ms - g_last_poll_ms) < iv) {
        return;
    }
    g_last_poll_ms = now_ms ? now_ms : 1u;

    int pid = detect_daemon_pid();
    int alive = (pid > 0 && access(USBEQ_STATE_PATH, R_OK) == 0);
    g_state.daemon_alive = alive;
    g_state.daemon_pid = alive ? pid : 0;

    if (alive) {
        parse_state_json_if_changed(force || !g_prev_alive);
        if (!g_state.appdir[0]) {
            detect_installed_appdir(g_state.appdir, sizeof(g_state.appdir));
        }
        if (g_state.appdir[0]) {
            g_state.app_installed = 1;
            load_app_presets_if_changed(force || !g_prev_alive);
            load_app_settings_if_changed(force || !g_prev_alive);
        }
    } else {
        g_state.connected = 0;
        g_state.card_index = -1;
        g_state.card_name[0] = '\0';
        g_state.num_supported_rates = 0;
        g_state.dac_fmt_mask = 0u;
        g_state.max_native_dsd_osr = 0;
        if (!g_state.app_installed) {
            if (detect_installed_appdir(g_state.appdir, sizeof(g_state.appdir))) {
                g_state.app_installed = 1;
            }
        }
        populate_builtin_fallback(&g_state);
    }

    if (out_event) {
        if (g_prev_alive && !alive) {
            *out_event = USB_HOTPLUG_DAEMON_LOST;
        } else if (alive) {
            if (!g_prev_connected && g_state.connected && g_state.card_index >= 0) {
                *out_event = USB_HOTPLUG_CONNECTED;
            } else if (g_prev_connected && !g_state.connected) {
                *out_event = USB_HOTPLUG_DISCONNECTED;
            } else if (g_prev_connected && g_state.connected &&
                       g_state.card_index != g_prev_card && g_state.card_index >= 0) {
                *out_event = USB_HOTPLUG_CONNECTED;
            } else if (g_prev_hp_plugged >= 0 && g_state.hp_plugged != g_prev_hp_plugged) {
                *out_event = g_state.hp_plugged ? USB_HOTPLUG_HP_PLUGGED : USB_HOTPLUG_HP_UNPLUGGED;
            }
        }
    }

    g_prev_alive = alive;
    g_prev_connected = g_state.connected;
    g_prev_card = g_state.card_index;
    g_prev_hp_plugged = g_state.hp_plugged;
}

int usbaudio_link_app_installed(void) {
    return (g_state.app_installed || g_state.daemon_alive) ? 1 : 0;
}

int usbaudio_link_daemon_alive(void) {
    return g_state.daemon_alive ? 1 : 0;
}

int usbaudio_link_launch_daemon(void) {
    if (!g_state.appdir[0]) {
        if (!detect_installed_appdir(g_state.appdir, sizeof(g_state.appdir))) {
            return -1;
        }
        g_state.app_installed = 1;
    }

    char script[320];
    snprintf(script, sizeof(script), "%s/scripts/daemon.sh", g_state.appdir);
    if (access(script, F_OK) != 0) {
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execl("/bin/sh", "sh", script, "boot", (char *)NULL);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    /* Wait briefly for state file to appear */
    for (int i = 0; i < 15; i++) {
        usbaudio_link_poll(0, 0, 1, NULL);
        if (g_state.daemon_alive) return 0;
        usleep(100000);
    }
    usbaudio_link_poll(0, 0, 1, NULL);
    return g_state.daemon_alive ? 0 : -1;
}

static int infer_bit_depth_from_fmt(const char *fmt) {
    if (!fmt) return 0;
    if (strstr(fmt, "32") || strstr(fmt, "FLOAT")) return 32;
    if (strstr(fmt, "24")) return 24;
    if (strstr(fmt, "16")) return 16;
    if (strstr(fmt, "8"))  return 8;
    return 0;
}

static void trim_line(char *s) {
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ' || s[l - 1] == '\t')) {
        s[--l] = '\0';
    }
}

int usbaudio_link_get_dac_detail(UsbDacDetail *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->card_index = -1;

    if (!g_state.daemon_alive || !g_state.connected || g_state.card_index < 0) {
        /* Fallback: report built-in Allwinner A133P audiocodec hardware specs & live hw_params */
        populate_builtin_fallback(&g_state);
        if (g_state.builtin_card_index < 0) return -1;
        int bcard = g_state.builtin_card_index;
        out->valid = 1;
        out->card_index = bcard;
        snprintf(out->card_name, sizeof(out->card_name),
                 "Allwinner A133P audiocodec (%s)", g_state.hp_plugged ? "3.5mm" : "扬声器");
        snprintf(out->usbid, sizeof(out->usbid), "SoC Built-in");
        snprintf(out->mixer_name, sizeof(out->mixer_name), "digital volume (keymon)");
        out->db_min = -74.24;
        out->db_max = 0.0;
        out->db_cur = 0.0;
        out->sw_vol_fallback = 0;

        /* Two built-in PCM formats: S24_LE (24-bit) and S16_LE (16-bit) */
        out->num_altsets = 2;
        out->altsets[0].altset_id = 1;
        snprintf(out->altsets[0].format, sizeof(out->altsets[0].format), "S24_LE (MSB 24-bit)");
        out->altsets[0].bit_depth = 24;
        out->altsets[0].channels = 2;
        out->altsets[0].num_rates = g_state.num_builtin_rates;
        for (int i = 0; i < g_state.num_builtin_rates; i++) out->altsets[0].rates[i] = g_state.builtin_rates[i];

        out->altsets[1].altset_id = 2;
        snprintf(out->altsets[1].format, sizeof(out->altsets[1].format), "S16_LE");
        out->altsets[1].bit_depth = 16;
        out->altsets[1].channels = 2;
        out->altsets[1].num_rates = g_state.num_builtin_rates;
        for (int i = 0; i < g_state.num_builtin_rates; i++) out->altsets[1].rates[i] = g_state.builtin_rates[i];

        char bpath[96];
        snprintf(bpath, sizeof(bpath), "/proc/asound/card%d/pcm0p/sub0/hw_params", bcard);
        FILE *bfp = fopen(bpath, "r");
        if (bfp) {
            char line[128];
            while (fgets(line, sizeof(line), bfp)) {
                trim_line(line);
                if (strcmp(line, "closed") == 0) { out->hw_active = 0; break; }
                if (strncmp(line, "format:", 7) == 0) {
                    const char *p = line + 7;
                    while (*p == ' ' || *p == '\t') p++;
                    snprintf(out->hw_format, sizeof(out->hw_format), "%s", p);
                    out->hw_active = 1;
                } else if (strncmp(line, "channels:", 9) == 0) {
                    out->hw_channels = atoi(line + 9);
                } else if (strncmp(line, "rate:", 5) == 0) {
                    out->hw_rate = atoi(line + 5);
                }
            }
            fclose(bfp);
        }
        return 0;
    }

    int card = g_state.card_index;
    out->valid = 1;
    out->card_index = card;
    snprintf(out->card_name, sizeof(out->card_name), "%s", g_state.card_name);
    snprintf(out->mixer_name, sizeof(out->mixer_name), "%s", g_state.mixer_name);
    out->db_min = g_state.db_min;
    out->db_max = g_state.db_max;
    out->db_cur = g_state.db_cur;
    out->sw_vol_fallback = g_state.sw_vol_fallback;

    /* 1. Read USB VID:PID */
    char path[96];
    snprintf(path, sizeof(path), "/proc/asound/card%d/usbid", card);
    FILE *fp = fopen(path, "r");
    if (fp) {
        if (fgets(out->usbid, (int)sizeof(out->usbid), fp)) {
            trim_line(out->usbid);
        }
        fclose(fp);
    }

    /* 2. Parse /proc/asound/card<N>/stream0 Playback altsets */
    snprintf(path, sizeof(path), "/proc/asound/card%d/stream0", card);
    fp = fopen(path, "r");
    if (fp) {
        char line[256];
        int in_playback = 0;
        UsbDacAltset *cur = NULL;
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "Playback:", 9) == 0) {
                in_playback = 1;
                cur = NULL;
                continue;
            }
            if (strncmp(line, "Capture:", 8) == 0) {
                in_playback = 0;
                cur = NULL;
                continue;
            }
            if (!in_playback) continue;

            char *p;
            if ((p = strstr(line, "Altset ")) != NULL) {
                int aid = atoi(p + 7);
                if (out->num_altsets < USBLINK_MAX_ALTSETS) {
                    cur = &out->altsets[out->num_altsets++];
                    memset(cur, 0, sizeof(*cur));
                    cur->altset_id = aid;
                } else {
                    cur = NULL;
                }
                continue;
            }
            if (!cur) continue;

            if ((p = strstr(line, "Format:")) != NULL) {
                p += 7;
                while (*p == ' ' || *p == '\t') p++;
                snprintf(cur->format, sizeof(cur->format), "%s", p);
                trim_line(cur->format);
                if (strstr(cur->format, "SPECIAL") && !strstr(cur->format, "DSD")) {
                    OsUsbDsdDesc udesc;
                    if (os_usb_dsd_probe(card, &udesc)) {
                        snprintf(cur->format, sizeof(cur->format),
                                 (udesc.subslot_size == 4) ? "DSD_U32_BE (USB)" : "DSD_U16_BE (USB)");
                        cur->bit_depth = 1;
                    }
                }
                if (cur->bit_depth == 0) {
                    cur->bit_depth = infer_bit_depth_from_fmt(cur->format);
                }
            } else if ((p = strstr(line, "Channels:")) != NULL) {
                cur->channels = atoi(p + 9);
            } else if ((p = strstr(line, "Bits:")) != NULL) {
                int b = atoi(p + 5);
                if (b > 0) cur->bit_depth = b;
            } else if ((p = strstr(line, "Rates:")) != NULL) {
                p += 6;
                if (strstr(p, "continuous")) {
                    long lo = 0, hi = 0;
                    if (sscanf(p, " %ld - %ld", &lo, &hi) == 2 && hi >= lo) {
                        cur->continuous = 1;
                        cur->rate_min = (int)lo;
                        cur->rate_max = (int)hi;
                        static const int std_rates[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000 };
                        for (size_t i = 0; i < sizeof(std_rates) / sizeof(std_rates[0]); i++) {
                            if (std_rates[i] >= lo && std_rates[i] <= hi) {
                                add_unique_rate(cur->rates, &cur->num_rates, USBLINK_MAX_RATES, std_rates[i]);
                            }
                        }
                    }
                } else {
                    while (*p) {
                        while (*p && (*p < '0' || *p > '9')) p++;
                        if (!*p) break;
                        char *endp = NULL;
                        long v = strtol(p, &endp, 10);
                        if (endp == p) break;
                        add_unique_rate(cur->rates, &cur->num_rates, USBLINK_MAX_RATES, (int)v);
                        p = endp;
                    }
                }
                /* Sort ascending */
                for (int i = 0; i < cur->num_rates; i++) {
                    for (int j = i + 1; j < cur->num_rates; j++) {
                        if (cur->rates[j] < cur->rates[i]) {
                            int t = cur->rates[i];
                            cur->rates[i] = cur->rates[j];
                            cur->rates[j] = t;
                        }
                    }
                }
            }
        }
        fclose(fp);
    }

    /* 3. Read live ALSA hw_params */
    snprintf(path, sizeof(path), "/proc/asound/card%d/pcm0p/sub0/hw_params", card);
    fp = fopen(path, "r");
    if (fp) {
        char line[128];
        while (fgets(line, sizeof(line), fp)) {
            trim_line(line);
            if (strcmp(line, "closed") == 0) {
                out->hw_active = 0;
                break;
            }
            if (strncmp(line, "format:", 7) == 0) {
                const char *p = line + 7;
                while (*p == ' ' || *p == '\t') p++;
                snprintf(out->hw_format, sizeof(out->hw_format), "%s", p);
                out->hw_active = 1;
            } else if (strncmp(line, "channels:", 9) == 0) {
                out->hw_channels = atoi(line + 9);
            } else if (strncmp(line, "rate:", 5) == 0) {
                out->hw_rate = atoi(line + 5);
            }
        }
        fclose(fp);
    }

    return 0;
}

void usbaudio_link_get_state(UsbLinkState *out) {
    if (!out) return;
    *out = g_state;
}

int usbaudio_link_is_eq_ready(const UsbLinkConfig *cfg) {
    if (!g_state.daemon_alive || !g_state.eq_plugin_installed || !g_state.asound_hooked) return 0;
    if (cfg && cfg->enabled && g_state.connected && g_state.card_index >= 0) return 1;
    return (g_state.builtin_card_index >= 0) ? 1 : 0;
}

int usbaudio_link_preset_count(void) {
    return g_preset_count;
}

const char *usbaudio_link_preset_name(int idx) {
    if (idx < 0 || idx >= g_preset_count) return "平直原声 (Flat)";
    return g_presets[idx].name;
}

const char *usbaudio_link_preset_id(int idx) {
    if (idx < 0 || idx >= g_preset_count) return "flat";
    return g_presets[idx].id;
}

int usbaudio_link_set_eq_enabled_for(int is_builtin, int enabled) {
    if (!g_state.daemon_alive) return -1;
    if (is_builtin) g_settings.builtin_eq.eq_enabled = enabled ? 1 : 0;
    else g_settings.eq_enabled = enabled ? 1 : 0;
    return save_app_settings_and_shm(is_builtin ? 1 : 0);
}

int usbaudio_link_select_preset_for(int is_builtin, int preset_idx) {
    if (!g_state.daemon_alive) return -1;
    if (preset_idx < 0 || preset_idx >= g_preset_count) return -1;
    const LinkPreset *p = &g_presets[preset_idx];
    if (is_builtin) {
        snprintf(g_settings.builtin_eq.active_preset_id, sizeof(g_settings.builtin_eq.active_preset_id), "%s", p->id);
        g_settings.builtin_eq.eq_mode = p->eq_mode;
        g_settings.builtin_eq.auto_preamp = p->auto_preamp;
        g_settings.builtin_eq.preamp_db = p->preamp_db;
        for (int i = 0; i < USBLINK_MAX_BANDS; i++) g_settings.builtin_eq.bands[i] = p->bands[i];
    } else {
        snprintf(g_settings.active_preset_id, sizeof(g_settings.active_preset_id), "%s", p->id);
        g_settings.eq_mode = p->eq_mode;
        g_settings.auto_preamp = p->auto_preamp;
        g_settings.preamp_db = p->preamp_db;
        for (int i = 0; i < USBLINK_MAX_BANDS; i++) g_settings.bands[i] = p->bands[i];
    }
    return save_app_settings_and_shm(is_builtin ? 1 : 0);
}

int usbaudio_link_select_preset_by_id_for(int is_builtin, const char *preset_id) {
    if (!preset_id || !preset_id[0]) return -1;
    for (int i = 0; i < g_preset_count; i++) {
        if (strcmp(g_presets[i].id, preset_id) == 0) {
            return usbaudio_link_select_preset_for(is_builtin, i);
        }
    }
    return -1;
}

int usbaudio_link_set_eq_enabled(int enabled) {
    return usbaudio_link_set_eq_enabled_for(0, enabled);
}

int usbaudio_link_select_preset(int preset_idx) {
    return usbaudio_link_select_preset_for(0, preset_idx);
}

int usbaudio_link_select_preset_by_id(const char *preset_id) {
    return usbaudio_link_select_preset_by_id_for(0, preset_id);
}

const char *usbaudio_link_hotplug_mode_label(int mode) {
    switch (mode) {
    case USB_HOTPLUG_MODE_OFF:          return "关闭";
    case USB_HOTPLUG_MODE_CONNECT_ONLY: return "仅插入自动切换";
    default:                            return "插入切换 + 拔出暂停";
    }
}

const char *usbaudio_link_dim_eq_label(int mode) {
    switch (mode) {
    case USB_DIM_EQ_NIGHT: return "深夜轻听 (Late Night)";
    case USB_DIM_EQ_VOCAL: return "人声清晰 (Vocal / ASMR)";
    case USB_DIM_EQ_FLAT:  return "平直原声 (Flat)";
    default:               return "不切换";
    }
}

const char *usbaudio_link_dim_eq_preset_id(int mode) {
    switch (mode) {
    case USB_DIM_EQ_NIGHT: return "night";
    case USB_DIM_EQ_VOCAL: return "vocal";
    case USB_DIM_EQ_FLAT:  return "flat";
    default:               return NULL;
    }
}
