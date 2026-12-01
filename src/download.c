#define _POSIX_C_SOURCE 200809L

#include "download.h"
#include "cJSON.h"
#include "http.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DL_MAX_JOBS 64
#define DL_MAX_PATH 768

typedef struct {
    TrackNode tn;
    int       downloaded;
    char      local_file[128];
    uint64_t  file_size;
    int       has_lrc;
} DlMetaNode;

typedef struct {
    WorkItem    work;
    int         total_work_tracks;
    int64_t     updated_at;
    DlMetaNode *nodes;
    int         count;
} DlMetaDoc;

typedef struct {
    int        job_id;
    DlScope    scope;
    DlJobState state;
    WorkItem   work;
    char       scope_label[256];
    int        has_tree;
    TrackTree  tree;
    int        target_node_idx;
    int        cancel_req;
    int        total_tracks;
    int        done_tracks;
    int        skipped_tracks;
    int        failed_tracks;
    char       cur_track_title[256];
    uint64_t   cur_bytes;
    uint64_t   cur_total_bytes;
    uint64_t   job_bytes_written;
    double     speed_bps;
    char       error[160];
} DlJob;

static pthread_mutex_t g_dl_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_dl_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t g_dl_fs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_dl_thr;
static int             g_dl_started = 0;
static int             g_dl_quit = 0;

static char            g_dl_root[256] = "./downloads";
static KikoeruClient   g_dl_cli;
static DlJob           g_jobs[DL_MAX_JOBS];
static int             g_job_count = 0;
static int             g_next_job_id = 1;
static int             g_active_job_idx = -1;

static DlWorkEntry    *g_works = NULL;
static int             g_work_count = 0;
static int             g_work_cap = 0;
static uint32_t        g_dl_gen = 1;

/* ---------------- Small Utilities ---------------- */

static void safe_copy(char *dst, size_t dst_sz, const char *src)
{
    size_t len;
    if (!dst || dst_sz == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    len = strlen(src);
    if (len >= dst_sz) len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static uint64_t now_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static int mkdir_p(const char *path)
{
    char tmp[DL_MAX_PATH];
    size_t len;

    if (!path || !path[0]) return -1;
    safe_copy(tmp, sizeof(tmp), path);
    len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static int write_bytes_atomic(const char *path, const void *data, size_t len)
{
    char tmp_path[DL_MAX_PATH];
    FILE *fp;

    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path)) {
        return -1;
    }
    fp = fopen(tmp_path, "wb");
    if (!fp) return -1;

    if (len > 0 && fwrite(data, 1, len, fp) != len) {
        fclose(fp);
        unlink(tmp_path);
        return -1;
    }
    if (fflush(fp) != 0 || fclose(fp) != 0) {
        unlink(tmp_path);
        return -1;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return 0;
}

static uint8_t *read_entire_file(const char *path, size_t *len_out)
{
    FILE *fp;
    struct stat st;
    uint8_t *buf;
    size_t got = 0;

    if (len_out) *len_out = 0;
    if (stat(path, &st) != 0 || st.st_size < 0 || st.st_size > (off_t)(32U * 1024U * 1024U)) {
        return NULL;
    }
    fp = fopen(path, "rb");
    if (!fp) return NULL;

    buf = (uint8_t *)malloc((size_t)st.st_size + 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (st.st_size > 0) {
        got = fread(buf, 1, (size_t)st.st_size, fp);
        if (got != (size_t)st.st_size) {
            free(buf);
            fclose(fp);
            return NULL;
        }
    }
    buf[got] = '\0';
    fclose(fp);
    if (len_out) *len_out = got;
    return buf;
}

static void remove_dir_recursive(const char *path)
{
    DIR *d = opendir(path);
    if (!d) {
        rmdir(path);
        return;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char sub[DL_MAX_PATH];
        if (snprintf(sub, sizeof(sub), "%s/%s", path, ent->d_name) >= (int)sizeof(sub)) continue;
        struct stat st;
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) {
            remove_dir_recursive(sub);
        } else {
            unlink(sub);
        }
    }
    closedir(d);
    rmdir(path);
}

static void extract_safe_ext(const char *title, char *ext, size_t ext_sz)
{
    const char *dot;
    size_t len;

    safe_copy(ext, ext_sz, "bin");
    if (!title || !title[0]) return;
    dot = strrchr(title, '.');
    if (!dot || dot[1] == '\0') return;
    dot++;
    len = strlen(dot);
    if (len < 1 || len > 6 || len + 1 > ext_sz) return;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)dot[i];
        if (!isalnum(c)) return;
        ext[i] = (char)tolower(c);
    }
    ext[len] = '\0';
}

static void work_dir_path(int work_id, char *dst, size_t dst_sz)
{
    snprintf(dst, dst_sz, "%s/RJ%d", g_dl_root, work_id);
}

static void meta_json_path(int work_id, char *dst, size_t dst_sz)
{
    snprintf(dst, dst_sz, "%s/RJ%d/meta.json", g_dl_root, work_id);
}

static void lrc_json_path(int work_id, int track_index, char *dst, size_t dst_sz)
{
    snprintf(dst, dst_sz, "%s/RJ%d/lrc/t_%d.json", g_dl_root, work_id, track_index);
}

static void cover_file_path(int work_id, int is_main, char *dst, size_t dst_sz)
{
    snprintf(dst, dst_sz, "%s/RJ%d/%s", g_dl_root, work_id,
             is_main ? "cover_main.img" : "cover_thumb.img");
}

static void refresh_url_token(const char *src_url, const char *token, char *dst, size_t dst_sz)
{
    char clean[1024];
    const char *tok_pos;
    if (!src_url || !src_url[0]) {
        dst[0] = '\0';
        return;
    }
    safe_copy(clean, sizeof(clean), src_url);
    tok_pos = strstr(clean, "?token=");
    if (!tok_pos) tok_pos = strstr(clean, "&token=");
    if (tok_pos) {
        size_t prefix_len = (size_t)(tok_pos - clean);
        const char *amp = strchr(tok_pos + 1, '&');
        if (amp) {
            char head[1024];
            if (prefix_len >= sizeof(head)) prefix_len = sizeof(head) - 1;
            memcpy(head, clean, prefix_len);
            head[prefix_len] = '\0';
            if (*tok_pos == '?') {
                snprintf(clean, sizeof(clean), "%s?%s", head, amp + 1);
            } else {
                snprintf(clean, sizeof(clean), "%s%s", head, amp);
            }
        } else {
            clean[prefix_len] = '\0';
        }
    }
    if (token && token[0] != '\0') {
        snprintf(dst, dst_sz, "%s%stoken=%s",
                 clean, strchr(clean, '?') ? "&" : "?", token);
    } else {
        safe_copy(dst, dst_sz, clean);
    }
}

static int track_tree_clone(const TrackTree *src, TrackTree *dst)
{
    memset(dst, 0, sizeof(*dst));
    if (!src) return -1;
    dst->work_id = src->work_id;
    if (src->count <= 0 || !src->nodes) return 0;
    dst->nodes = (TrackNode *)calloc((size_t)src->count, sizeof(TrackNode));
    if (!dst->nodes) return -1;
    memcpy(dst->nodes, src->nodes, (size_t)src->count * sizeof(TrackNode));
    dst->count = src->count;
    dst->cap = src->count;
    return 0;
}

/* ---------------- meta.json Serialization ---------------- */

static void meta_doc_free(DlMetaDoc *doc)
{
    if (!doc) return;
    free(doc->nodes);
    memset(doc, 0, sizeof(*doc));
}

static int meta_doc_from_tree(const WorkItem *work, const TrackTree *tree, DlMetaDoc *doc)
{
    memset(doc, 0, sizeof(*doc));
    if (work) doc->work = *work;
    doc->updated_at = (int64_t)time(NULL);
    if (!tree || tree->count <= 0 || !tree->nodes) return 0;

    doc->nodes = (DlMetaNode *)calloc((size_t)tree->count, sizeof(DlMetaNode));
    if (!doc->nodes) return -1;
    doc->count = tree->count;
    for (int i = 0; i < tree->count; i++) {
        doc->nodes[i].tn = tree->nodes[i];
        if (tree->nodes[i].type == NODE_AUDIO) {
            doc->total_work_tracks++;
        }
    }
    return 0;
}

static int meta_doc_load(int work_id, DlMetaDoc *doc)
{
    char mpath[DL_MAX_PATH];
    size_t rlen = 0;
    uint8_t *raw;
    cJSON *root;
    cJSON *jw;
    cJSON *jnodes;

    memset(doc, 0, sizeof(*doc));
    meta_json_path(work_id, mpath, sizeof(mpath));
    raw = read_entire_file(mpath, &rlen);
    if (!raw) return -1;

    root = cJSON_Parse((const char *)raw);
    free(raw);
    if (!root) return -1;

    jw = cJSON_GetObjectItemCaseSensitive(root, "work");
    if (cJSON_IsObject(jw)) {
        cJSON *f;
        f = cJSON_GetObjectItemCaseSensitive(jw, "id");
        if (cJSON_IsNumber(f)) doc->work.id = (int)f->valuedouble;
        f = cJSON_GetObjectItemCaseSensitive(jw, "title");
        if (cJSON_IsString(f)) safe_copy(doc->work.title, sizeof(doc->work.title), f->valuestring);
        f = cJSON_GetObjectItemCaseSensitive(jw, "circle");
        if (cJSON_IsString(f)) safe_copy(doc->work.circle, sizeof(doc->work.circle), f->valuestring);
        f = cJSON_GetObjectItemCaseSensitive(jw, "vas");
        if (cJSON_IsString(f)) safe_copy(doc->work.vas, sizeof(doc->work.vas), f->valuestring);
        f = cJSON_GetObjectItemCaseSensitive(jw, "release");
        if (cJSON_IsString(f)) safe_copy(doc->work.release, sizeof(doc->work.release), f->valuestring);
        f = cJSON_GetObjectItemCaseSensitive(jw, "has_lyric");
        if (cJSON_IsNumber(f)) doc->work.has_lyric = (int)f->valuedouble;
        f = cJSON_GetObjectItemCaseSensitive(jw, "total_duration");
        if (cJSON_IsNumber(f)) doc->work.total_duration = f->valuedouble;
    }
    if (doc->work.id <= 0) doc->work.id = work_id;

    {
        cJSON *f = cJSON_GetObjectItemCaseSensitive(root, "total_work_tracks");
        if (cJSON_IsNumber(f)) doc->total_work_tracks = (int)f->valuedouble;
        f = cJSON_GetObjectItemCaseSensitive(root, "updated_at");
        if (cJSON_IsNumber(f)) doc->updated_at = (int64_t)f->valuedouble;
    }

    jnodes = cJSON_GetObjectItemCaseSensitive(root, "nodes");
    if (cJSON_IsArray(jnodes)) {
        int n = cJSON_GetArraySize(jnodes);
        if (n > 0) {
            doc->nodes = (DlMetaNode *)calloc((size_t)n, sizeof(DlMetaNode));
            if (!doc->nodes) {
                cJSON_Delete(root);
                meta_doc_free(doc);
                return -1;
            }
            doc->count = n;
            for (int i = 0; i < n; i++) {
                cJSON *jn = cJSON_GetArrayItem(jnodes, i);
                DlMetaNode *mn = &doc->nodes[i];
                cJSON *f;
                mn->tn.parent_idx = -1;
                mn->tn.first_child = -1;
                if (!cJSON_IsObject(jn)) continue;

                f = cJSON_GetObjectItemCaseSensitive(jn, "type");
                if (cJSON_IsNumber(f)) mn->tn.type = (TrackNodeType)(int)f->valuedouble;
                f = cJSON_GetObjectItemCaseSensitive(jn, "title");
                if (cJSON_IsString(f)) safe_copy(mn->tn.title, sizeof(mn->tn.title), f->valuestring);
                f = cJSON_GetObjectItemCaseSensitive(jn, "hash");
                if (cJSON_IsString(f)) safe_copy(mn->tn.hash, sizeof(mn->tn.hash), f->valuestring);
                f = cJSON_GetObjectItemCaseSensitive(jn, "track_index");
                if (cJSON_IsNumber(f)) mn->tn.track_index = (int)f->valuedouble;
                f = cJSON_GetObjectItemCaseSensitive(jn, "duration");
                if (cJSON_IsNumber(f)) mn->tn.duration = f->valuedouble;
                f = cJSON_GetObjectItemCaseSensitive(jn, "stream_url");
                if (cJSON_IsString(f)) safe_copy(mn->tn.stream_url, sizeof(mn->tn.stream_url), f->valuestring);
                f = cJSON_GetObjectItemCaseSensitive(jn, "parent_idx");
                if (cJSON_IsNumber(f)) mn->tn.parent_idx = (int)f->valuedouble;
                f = cJSON_GetObjectItemCaseSensitive(jn, "first_child");
                if (cJSON_IsNumber(f)) mn->tn.first_child = (int)f->valuedouble;
                f = cJSON_GetObjectItemCaseSensitive(jn, "child_count");
                if (cJSON_IsNumber(f)) mn->tn.child_count = (int)f->valuedouble;

                f = cJSON_GetObjectItemCaseSensitive(jn, "downloaded");
                if (cJSON_IsNumber(f)) mn->downloaded = (int)f->valuedouble;
                else if (cJSON_IsTrue(f)) mn->downloaded = 1;
                f = cJSON_GetObjectItemCaseSensitive(jn, "local_file");
                if (cJSON_IsString(f)) safe_copy(mn->local_file, sizeof(mn->local_file), f->valuestring);
                f = cJSON_GetObjectItemCaseSensitive(jn, "file_size");
                if (cJSON_IsNumber(f) && f->valuedouble > 0) mn->file_size = (uint64_t)f->valuedouble;
                f = cJSON_GetObjectItemCaseSensitive(jn, "has_lrc");
                if (cJSON_IsNumber(f)) mn->has_lrc = (int)f->valuedouble;
                else if (cJSON_IsTrue(f)) mn->has_lrc = 1;
            }
        }
    }

    if (doc->total_work_tracks <= 0) {
        int tot = 0;
        for (int i = 0; i < doc->count; i++) {
            if (doc->nodes[i].tn.type == NODE_AUDIO) tot++;
        }
        doc->total_work_tracks = tot;
    }

    cJSON_Delete(root);
    return 0;
}

static int meta_doc_save(int work_id, const DlMetaDoc *doc)
{
    char wdir[DL_MAX_PATH];
    char mpath[DL_MAX_PATH];
    cJSON *root;
    cJSON *jw;
    cJSON *jnodes;
    char *json_str;
    int rc;

    work_dir_path(work_id, wdir, sizeof(wdir));
    if (mkdir_p(wdir) != 0) return -1;
    meta_json_path(work_id, mpath, sizeof(mpath));

    root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON_AddNumberToObject(root, "version", 1);

    jw = cJSON_CreateObject();
    cJSON_AddNumberToObject(jw, "id", doc->work.id > 0 ? doc->work.id : work_id);
    cJSON_AddStringToObject(jw, "title", doc->work.title);
    cJSON_AddStringToObject(jw, "circle", doc->work.circle);
    cJSON_AddStringToObject(jw, "vas", doc->work.vas);
    cJSON_AddStringToObject(jw, "release", doc->work.release);
    cJSON_AddNumberToObject(jw, "has_lyric", doc->work.has_lyric);
    cJSON_AddNumberToObject(jw, "total_duration", doc->work.total_duration);
    cJSON_AddItemToObject(root, "work", jw);

    cJSON_AddNumberToObject(root, "total_work_tracks", doc->total_work_tracks);
    cJSON_AddNumberToObject(root, "updated_at", (double)(doc->updated_at > 0 ? doc->updated_at : (int64_t)time(NULL)));

    jnodes = cJSON_CreateArray();
    for (int i = 0; i < doc->count; i++) {
        const DlMetaNode *mn = &doc->nodes[i];
        cJSON *jn = cJSON_CreateObject();
        cJSON_AddNumberToObject(jn, "type", (int)mn->tn.type);
        cJSON_AddStringToObject(jn, "title", mn->tn.title);
        cJSON_AddStringToObject(jn, "hash", mn->tn.hash);
        cJSON_AddNumberToObject(jn, "track_index", mn->tn.track_index);
        cJSON_AddNumberToObject(jn, "duration", mn->tn.duration);
        cJSON_AddStringToObject(jn, "stream_url", mn->tn.stream_url);
        cJSON_AddNumberToObject(jn, "parent_idx", mn->tn.parent_idx);
        cJSON_AddNumberToObject(jn, "first_child", mn->tn.first_child);
        cJSON_AddNumberToObject(jn, "child_count", mn->tn.child_count);
        cJSON_AddNumberToObject(jn, "downloaded", mn->downloaded);
        cJSON_AddStringToObject(jn, "local_file", mn->local_file);
        cJSON_AddNumberToObject(jn, "file_size", (double)mn->file_size);
        cJSON_AddNumberToObject(jn, "has_lrc", mn->has_lrc);
        cJSON_AddItemToArray(jnodes, jn);
    }
    cJSON_AddItemToObject(root, "nodes", jnodes);

    json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) return -1;

    rc = write_bytes_atomic(mpath, json_str, strlen(json_str));
    free(json_str);
    return rc;
}

/* Merge already-downloaded files from old_doc into doc */
static void meta_doc_merge_downloaded(int work_id, DlMetaDoc *doc, const DlMetaDoc *old_doc)
{
    if (!doc || !old_doc) return;
    if (doc->work.title[0] == '\0') safe_copy(doc->work.title, sizeof(doc->work.title), old_doc->work.title);
    if (doc->work.circle[0] == '\0') safe_copy(doc->work.circle, sizeof(doc->work.circle), old_doc->work.circle);
    if (doc->work.vas[0] == '\0') safe_copy(doc->work.vas, sizeof(doc->work.vas), old_doc->work.vas);
    if (doc->work.release[0] == '\0') safe_copy(doc->work.release, sizeof(doc->work.release), old_doc->work.release);
    if (!doc->work.has_lyric) doc->work.has_lyric = old_doc->work.has_lyric;
    if (doc->work.total_duration <= 0.0) doc->work.total_duration = old_doc->work.total_duration;

    for (int i = 0; i < doc->count; i++) {
        DlMetaNode *cur = &doc->nodes[i];
        if (cur->tn.type != NODE_AUDIO) continue;
        for (int j = 0; j < old_doc->count; j++) {
            const DlMetaNode *old = &old_doc->nodes[j];
            if (old->tn.type != NODE_AUDIO || !old->downloaded || !old->local_file[0]) continue;
            if (old->tn.track_index == cur->tn.track_index) {
                char fpath[DL_MAX_PATH];
                struct stat st;
                snprintf(fpath, sizeof(fpath), "%s/RJ%d/%s", g_dl_root, work_id, old->local_file);
                if (stat(fpath, &st) == 0 && st.st_size > 0) {
                    cur->downloaded = 1;
                    safe_copy(cur->local_file, sizeof(cur->local_file), old->local_file);
                    cur->file_size = (uint64_t)st.st_size;
                    cur->has_lrc = old->has_lrc;
                }
                break;
            }
        }
    }
}

/* ---------------- Local Index Management ---------------- */

static int evaluate_work_entry_fs(int work_id, DlWorkEntry *entry)
{
    DlMetaDoc doc;
    if (meta_doc_load(work_id, &doc) != 0) return -1;

    memset(entry, 0, sizeof(*entry));
    entry->work = doc.work;
    entry->work.id = work_id;
    entry->total_work_tracks = doc.total_work_tracks;
    entry->updated_at = doc.updated_at;

    for (int i = 0; i < doc.count; i++) {
        const DlMetaNode *mn = &doc.nodes[i];
        if (mn->tn.type != NODE_AUDIO || !mn->downloaded || !mn->local_file[0]) continue;
        char fpath[DL_MAX_PATH];
        struct stat st;
        snprintf(fpath, sizeof(fpath), "%s/RJ%d/%s", g_dl_root, work_id, mn->local_file);
        if (stat(fpath, &st) == 0 && st.st_size > 0) {
            entry->downloaded_tracks++;
            entry->total_bytes += (uint64_t)st.st_size;
            char lpath[DL_MAX_PATH];
            lrc_json_path(work_id, mn->tn.track_index, lpath, sizeof(lpath));
            if (mn->has_lrc || access(lpath, F_OK) == 0) {
                entry->has_local_lrc = 1;
            }
        }
    }

    /* Include covers & meta size */
    for (int m = 0; m < 2; m++) {
        char cpath[DL_MAX_PATH];
        struct stat st;
        cover_file_path(work_id, m, cpath, sizeof(cpath));
        if (stat(cpath, &st) == 0 && st.st_size > 0) {
            entry->total_bytes += (uint64_t)st.st_size;
        }
    }

    if (entry->has_local_lrc) entry->work.has_lyric = 1;
    meta_doc_free(&doc);

    return (entry->downloaded_tracks > 0) ? 0 : -1;
}

static int cmp_work_entries(const void *a, const void *b)
{
    const DlWorkEntry *ea = (const DlWorkEntry *)a;
    const DlWorkEntry *eb = (const DlWorkEntry *)b;
    if (eb->updated_at > ea->updated_at) return 1;
    if (eb->updated_at < ea->updated_at) return -1;
    if (eb->work.id > ea->work.id) return 1;
    if (eb->work.id < ea->work.id) return -1;
    return 0;
}

static void upsert_work_cache(const DlWorkEntry *entry, int present)
{
    pthread_mutex_lock(&g_dl_mu);
    int idx = -1;
    for (int i = 0; i < g_work_count; i++) {
        if (g_works[i].work.id == entry->work.id) {
            idx = i;
            break;
        }
    }
    if (!present) {
        if (idx >= 0) {
            memmove(&g_works[idx], &g_works[idx + 1],
                    (size_t)(g_work_count - idx - 1) * sizeof(DlWorkEntry));
            g_work_count--;
            g_dl_gen++;
        }
        pthread_mutex_unlock(&g_dl_mu);
        return;
    }

    if (idx < 0) {
        if (g_work_count >= g_work_cap) {
            int ncap = g_work_cap > 0 ? g_work_cap * 2 : 32;
            DlWorkEntry *nw = (DlWorkEntry *)realloc(g_works, (size_t)ncap * sizeof(DlWorkEntry));
            if (!nw) {
                pthread_mutex_unlock(&g_dl_mu);
                return;
            }
            g_works = nw;
            g_work_cap = ncap;
        }
        idx = g_work_count++;
    }
    g_works[idx] = *entry;
    if (g_work_count > 1) {
        qsort(g_works, (size_t)g_work_count, sizeof(DlWorkEntry), cmp_work_entries);
    }
    g_dl_gen++;
    pthread_mutex_unlock(&g_dl_mu);
}

static void clean_stale_parts_in_work(int work_id)
{
    char dirp[DL_MAX_PATH];
    DIR *d;
    struct dirent *ent;

    snprintf(dirp, sizeof(dirp), "%s/RJ%d/tracks", g_dl_root, work_id);
    d = opendir(dirp);
    if (d) {
        while ((ent = readdir(d)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (len > 5 && strcmp(ent->d_name + len - 5, ".part") == 0) {
                char fpath[DL_MAX_PATH];
                if (snprintf(fpath, sizeof(fpath), "%s/%s", dirp, ent->d_name) < (int)sizeof(fpath)) {
                    unlink(fpath);
                }
            }
        }
        closedir(d);
    }

    work_dir_path(work_id, dirp, sizeof(dirp));
    d = opendir(dirp);
    if (d) {
        while ((ent = readdir(d)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (len > 4 && strcmp(ent->d_name + len - 4, ".tmp") == 0) {
                char fpath[DL_MAX_PATH];
                if (snprintf(fpath, sizeof(fpath), "%s/%s", dirp, ent->d_name) < (int)sizeof(fpath)) {
                    unlink(fpath);
                }
            }
        }
        closedir(d);
    }
}

static void scan_all_works_internal(int clean_parts)
{
    DlWorkEntry *list = NULL;
    int cnt = 0;
    int cap = 0;
    DIR *d;

    pthread_mutex_lock(&g_dl_fs_mu);
    mkdir_p(g_dl_root);
    d = opendir(g_dl_root);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            if (strncmp(ent->d_name, "RJ", 2) != 0) continue;
            const char *num_s = ent->d_name + 2;
            if (!isdigit((unsigned char)num_s[0])) continue;
            char *ep = NULL;
            long wid = strtol(num_s, &ep, 10);
            if (!ep || *ep != '\0' || wid <= 0) continue;

            if (clean_parts) {
                clean_stale_parts_in_work((int)wid);
            }

            DlWorkEntry e;
            if (evaluate_work_entry_fs((int)wid, &e) == 0) {
                if (cnt >= cap) {
                    int ncap = cap > 0 ? cap * 2 : 32;
                    DlWorkEntry *nl = (DlWorkEntry *)realloc(list, (size_t)ncap * sizeof(DlWorkEntry));
                    if (!nl) break;
                    list = nl;
                    cap = ncap;
                }
                list[cnt++] = e;
            }
        }
        closedir(d);
    }
    pthread_mutex_unlock(&g_dl_fs_mu);

    if (cnt > 1) {
        qsort(list, (size_t)cnt, sizeof(DlWorkEntry), cmp_work_entries);
    }

    pthread_mutex_lock(&g_dl_mu);
    free(g_works);
    g_works = list;
    g_work_count = cnt;
    g_work_cap = cap;
    g_dl_gen++;
    pthread_mutex_unlock(&g_dl_mu);
}

/* ---------------- Worker Helpers ---------------- */

typedef struct {
    int      job_idx;
    int      initialized;
    uint64_t last_lock_ms;
    uint64_t last_ms;
    uint64_t last_bytes;
    double   ewma_bps;
    uint64_t prev_reported;
} ProgressCtx;

static int download_progress_cb(uint64_t downloaded, uint64_t total, void *userdata)
{
    ProgressCtx *ctx = (ProgressCtx *)userdata;
    uint64_t now = now_mono_ms();
    int cancel = 0;

    if (ctx->initialized && downloaded > 0 && !(total > 0 && downloaded >= total) &&
        (now - ctx->last_lock_ms) < 100ULL) {
        return 0;
    }
    ctx->last_lock_ms = now;

    pthread_mutex_lock(&g_dl_mu);
    DlJob *j = &g_jobs[ctx->job_idx];
    if (g_dl_quit || j->cancel_req) {
        cancel = 1;
    } else {
        if (!ctx->initialized) {
            ctx->initialized = 1;
            ctx->prev_reported = downloaded;
            ctx->last_bytes = downloaded;
            ctx->last_ms = now;
        }
        uint64_t delta = (downloaded >= ctx->prev_reported) ? (downloaded - ctx->prev_reported) : 0;
        ctx->prev_reported = downloaded;
        j->cur_bytes = downloaded;
        j->cur_total_bytes = total;
        j->job_bytes_written += delta;

        if (now > ctx->last_ms + 250) {
            double dt = (double)(now - ctx->last_ms) / 1000.0;
            uint64_t db = (downloaded >= ctx->last_bytes) ? (downloaded - ctx->last_bytes) : 0;
            double inst = dt > 0.0 ? ((double)db / dt) : 0.0;
            ctx->ewma_bps = (ctx->ewma_bps <= 0.0) ? inst : (ctx->ewma_bps * 0.65 + inst * 0.35);
            j->speed_bps = ctx->ewma_bps;
            ctx->last_ms = now;
            ctx->last_bytes = downloaded;
        }
    }
    pthread_mutex_unlock(&g_dl_mu);
    return cancel ? 1 : 0;
}

static int save_lrc_to_disk(int work_id, int track_index, const LyricList *ll)
{
    char ldir[DL_MAX_PATH];
    char lpath[DL_MAX_PATH];
    cJSON *arr;
    char *s;
    int rc;

    if (!ll || ll->count <= 0) return -1;
    snprintf(ldir, sizeof(ldir), "%s/RJ%d/lrc", g_dl_root, work_id);
    if (mkdir_p(ldir) != 0) return -1;
    lrc_json_path(work_id, track_index, lpath, sizeof(lpath));

    arr = cJSON_CreateArray();
    if (!arr) return -1;
    for (int i = 0; i < ll->count; i++) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "time", ll->lines[i].time_ms);
        cJSON_AddStringToObject(obj, "text", ll->lines[i].text ? ll->lines[i].text : "");
        if (ll->lines[i].trans && ll->lines[i].trans[0]) {
            cJSON_AddStringToObject(obj, "trans", ll->lines[i].trans);
        }
        cJSON_AddItemToArray(arr, obj);
    }
    s = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!s) return -1;

    rc = write_bytes_atomic(lpath, s, strlen(s));
    free(s);
    return rc;
}

static void fetch_and_save_cover_if_missing(KikoeruClient *cli, int work_id, int is_main)
{
    char cpath[DL_MAX_PATH];
    struct stat st;
    uint8_t *data = NULL;
    size_t len = 0;

    cover_file_path(work_id, is_main, cpath, sizeof(cpath));
    if (stat(cpath, &st) == 0 && st.st_size > 0) return;

    if (kikoeru_fetch_cover(cli, work_id, is_main ? "main" : "240x240", &data, &len) == 0 &&
        data && len > 0) {
        pthread_mutex_lock(&g_dl_fs_mu);
        write_bytes_atomic(cpath, data, len);
        pthread_mutex_unlock(&g_dl_fs_mu);
    }
    free(data);
}

static void collect_subtree_audio_indices(const TrackTree *tree, int node_idx,
                                          int *indices, int *count, int max_count)
{
    if (!tree || node_idx < 0 || node_idx >= tree->count || *count >= max_count) return;
    const TrackNode *nd = &tree->nodes[node_idx];
    if (nd->type == NODE_AUDIO) {
        indices[(*count)++] = node_idx;
        return;
    }
    if (nd->type == NODE_FOLDER && nd->first_child >= 0 && nd->child_count > 0) {
        for (int i = 0; i < nd->child_count; i++) {
            int ci = nd->first_child + i;
            if (ci >= 0 && ci < tree->count) {
                collect_subtree_audio_indices(tree, ci, indices, count, max_count);
            }
        }
    }
}

static void run_single_job(int job_idx)
{
    DlJob local;
    KikoeruClient cli;

    pthread_mutex_lock(&g_dl_mu);
    g_jobs[job_idx].state = DL_ST_RUNNING;
    g_jobs[job_idx].error[0] = '\0';
    g_jobs[job_idx].done_tracks = 0;
    g_jobs[job_idx].skipped_tracks = 0;
    g_jobs[job_idx].failed_tracks = 0;
    g_jobs[job_idx].cur_bytes = 0;
    g_jobs[job_idx].cur_total_bytes = 0;
    g_jobs[job_idx].speed_bps = 0.0;
    g_jobs[job_idx].cur_track_title[0] = '\0';
    local.job_id = g_jobs[job_idx].job_id;
    local.scope = g_jobs[job_idx].scope;
    local.work = g_jobs[job_idx].work;
    local.has_tree = g_jobs[job_idx].has_tree;
    local.target_node_idx = g_jobs[job_idx].target_node_idx;
    memset(&local.tree, 0, sizeof(local.tree));
    if (local.has_tree) {
        track_tree_clone(&g_jobs[job_idx].tree, &local.tree);
    }
    cli = g_dl_cli;
    pthread_mutex_unlock(&g_dl_mu);

    if (!local.has_tree) {
        if (cli.token[0] == '\0') {
            kikoeru_login(&cli);
        }
        int trc = kikoeru_fetch_tracks(&cli, local.work.id, &local.tree);
        if (trc != 0 && kikoeru_login(&cli) == 0) {
            kikoeru_track_tree_free(&local.tree);
            trc = kikoeru_fetch_tracks(&cli, local.work.id, &local.tree);
        }
        if (trc != 0) {
            pthread_mutex_lock(&g_dl_mu);
            g_jobs[job_idx].state = DL_ST_FAILED;
            snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "%s",
                     cli.last_error[0] ? cli.last_error : "获取目录失败");
            pthread_mutex_unlock(&g_dl_mu);
            kikoeru_track_tree_free(&local.tree);
            return;
        }
        pthread_mutex_lock(&g_dl_mu);
        if (!g_jobs[job_idx].has_tree) {
            track_tree_clone(&local.tree, &g_jobs[job_idx].tree);
            g_jobs[job_idx].has_tree = 1;
        }
        if (cli.token[0] != '\0') safe_copy(g_dl_cli.token, sizeof(g_dl_cli.token), cli.token);
        pthread_mutex_unlock(&g_dl_mu);
    }

    int *targets = (int *)malloc((size_t)(local.tree.count > 0 ? local.tree.count : 1) * sizeof(int));
    int target_n = 0;
    if (!targets) {
        pthread_mutex_lock(&g_dl_mu);
        g_jobs[job_idx].state = DL_ST_FAILED;
        snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "内存不足");
        pthread_mutex_unlock(&g_dl_mu);
        kikoeru_track_tree_free(&local.tree);
        return;
    }

    if (local.scope == DL_SCOPE_WORK) {
        for (int i = 0; i < local.tree.count; i++) {
            if (local.tree.nodes[i].type == NODE_AUDIO) {
                targets[target_n++] = i;
            }
        }
    } else if (local.scope == DL_SCOPE_FOLDER) {
        collect_subtree_audio_indices(&local.tree, local.target_node_idx, targets, &target_n, local.tree.count);
    } else if (local.scope == DL_SCOPE_SINGLE_TRACK) {
        if (local.target_node_idx >= 0 && local.target_node_idx < local.tree.count &&
            local.tree.nodes[local.target_node_idx].type == NODE_AUDIO) {
            targets[target_n++] = local.target_node_idx;
        }
    }

    if (target_n <= 0) {
        pthread_mutex_lock(&g_dl_mu);
        g_jobs[job_idx].state = DL_ST_FAILED;
        snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "未找到可下载音频");
        pthread_mutex_unlock(&g_dl_mu);
        free(targets);
        kikoeru_track_tree_free(&local.tree);
        return;
    }

    pthread_mutex_lock(&g_dl_mu);
    g_jobs[job_idx].total_tracks = target_n;
    pthread_mutex_unlock(&g_dl_mu);

    char wdir[DL_MAX_PATH], tdir[DL_MAX_PATH], ldir[DL_MAX_PATH];
    work_dir_path(local.work.id, wdir, sizeof(wdir));
    snprintf(tdir, sizeof(tdir), "%s/tracks", wdir);
    snprintf(ldir, sizeof(ldir), "%s/lrc", wdir);
    if (mkdir_p(tdir) != 0 || mkdir_p(ldir) != 0) {
        pthread_mutex_lock(&g_dl_mu);
        g_jobs[job_idx].state = DL_ST_FAILED;
        snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "无法创建下载目录");
        pthread_mutex_unlock(&g_dl_mu);
        free(targets);
        kikoeru_track_tree_free(&local.tree);
        return;
    }

    fetch_and_save_cover_if_missing(&cli, local.work.id, 0);
    fetch_and_save_cover_if_missing(&cli, local.work.id, 1);

    DlMetaDoc doc;
    if (meta_doc_from_tree(&local.work, &local.tree, &doc) != 0) {
        pthread_mutex_lock(&g_dl_mu);
        g_jobs[job_idx].state = DL_ST_FAILED;
        snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "内存不足");
        pthread_mutex_unlock(&g_dl_mu);
        free(targets);
        kikoeru_track_tree_free(&local.tree);
        return;
    }

    pthread_mutex_lock(&g_dl_fs_mu);
    {
        DlMetaDoc old_doc;
        if (meta_doc_load(local.work.id, &old_doc) == 0) {
            meta_doc_merge_downloaded(local.work.id, &doc, &old_doc);
            meta_doc_free(&old_doc);
        }
        meta_doc_save(local.work.id, &doc);
    }
    pthread_mutex_unlock(&g_dl_fs_mu);

    int cancelled = 0;
    int disk_full = 0;
    char last_err[160] = "";

    for (int ti = 0; ti < target_n; ti++) {
        int ni = targets[ti];
        DlMetaNode *mn = &doc.nodes[ni];

        pthread_mutex_lock(&g_dl_mu);
        if (g_dl_quit || g_jobs[job_idx].cancel_req) cancelled = 1;
        safe_copy(g_jobs[job_idx].cur_track_title, sizeof(g_jobs[job_idx].cur_track_title), mn->tn.title);
        g_jobs[job_idx].cur_bytes = 0;
        g_jobs[job_idx].cur_total_bytes = 0;
        if (g_dl_cli.token[0] != '\0') safe_copy(cli.token, sizeof(cli.token), g_dl_cli.token);
        pthread_mutex_unlock(&g_dl_mu);

        if (cancelled) break;

        char ext[16];
        extract_safe_ext(mn->tn.title, ext, sizeof(ext));
        char rel_file[128];
        snprintf(rel_file, sizeof(rel_file), "tracks/t_%d.%s", mn->tn.track_index, ext);
        char final_path[DL_MAX_PATH];
        char part_path[DL_MAX_PATH];
        snprintf(final_path, sizeof(final_path), "%s/%s", wdir, rel_file);
        snprintf(part_path, sizeof(part_path), "%s.part", final_path);

        struct stat st;
        if (stat(final_path, &st) == 0 && st.st_size > 0) {
            mn->downloaded = 1;
            safe_copy(mn->local_file, sizeof(mn->local_file), rel_file);
            mn->file_size = (uint64_t)st.st_size;

            char lpath[DL_MAX_PATH];
            lrc_json_path(local.work.id, mn->tn.track_index, lpath, sizeof(lpath));
            if (access(lpath, F_OK) == 0) {
                mn->has_lrc = 1;
            } else {
                LyricList ll = {0};
                if (kikoeru_fetch_lrc(&cli, local.work.id, mn->tn.track_index, &ll) == 0 && ll.count > 0) {
                    if (save_lrc_to_disk(local.work.id, mn->tn.track_index, &ll) == 0) {
                        mn->has_lrc = 1;
                    }
                }
                kikoeru_lyric_list_free(&ll);
            }

            doc.updated_at = (int64_t)time(NULL);
            pthread_mutex_lock(&g_dl_fs_mu);
            meta_doc_save(local.work.id, &doc);
            DlWorkEntry entry;
            int has_ent = (evaluate_work_entry_fs(local.work.id, &entry) == 0);
            pthread_mutex_unlock(&g_dl_fs_mu);
            upsert_work_cache(&entry, has_ent);

            pthread_mutex_lock(&g_dl_mu);
            g_jobs[job_idx].skipped_tracks++;
            g_jobs[job_idx].done_tracks++;
            pthread_mutex_unlock(&g_dl_mu);
            continue;
        }

        char dl_url[1280];
        refresh_url_token(mn->tn.stream_url, cli.token, dl_url, sizeof(dl_url));

        ProgressCtx pctx;
        memset(&pctx, 0, sizeof(pctx));
        pctx.job_idx = job_idx;
        pctx.last_ms = now_mono_ms();

        int http_st = 0;
        char err_buf[160] = "";
        int drc = http_download_file(dl_url, cli.token, part_path,
                                     download_progress_cb, &pctx,
                                     &http_st, err_buf, sizeof(err_buf));
        if (drc != 0 && drc != -2 && http_st == 401 && kikoeru_login(&cli) == 0) {
            pthread_mutex_lock(&g_dl_mu);
            safe_copy(g_dl_cli.token, sizeof(g_dl_cli.token), cli.token);
            pthread_mutex_unlock(&g_dl_mu);

            refresh_url_token(mn->tn.stream_url, cli.token, dl_url, sizeof(dl_url));
            memset(&pctx, 0, sizeof(pctx));
            pctx.job_idx = job_idx;
            pctx.last_ms = now_mono_ms();
            drc = http_download_file(dl_url, cli.token, part_path,
                                     download_progress_cb, &pctx,
                                     &http_st, err_buf, sizeof(err_buf));
        }

        if (drc == -2) {
            unlink(part_path);
            cancelled = 1;
            break;
        }
        if (drc != 0) {
            /* Keep part_path on network error so retrying the job resumes via HTTP Range 206 */
            safe_copy(last_err, sizeof(last_err), err_buf[0] ? err_buf : "下载失败");
            pthread_mutex_lock(&g_dl_mu);
            g_jobs[job_idx].failed_tracks++;
            pthread_mutex_unlock(&g_dl_mu);
            if (strstr(last_err, "空间不足") != NULL) {
                unlink(part_path);
                disk_full = 1;
                break;
            }
            continue;
        }

        if (rename(part_path, final_path) != 0) {
            unlink(part_path);
            safe_copy(last_err, sizeof(last_err), strerror(errno));
            pthread_mutex_lock(&g_dl_mu);
            g_jobs[job_idx].failed_tracks++;
            pthread_mutex_unlock(&g_dl_mu);
            continue;
        }

        uint64_t fsz = 0;
        if (stat(final_path, &st) == 0 && st.st_size > 0) {
            fsz = (uint64_t)st.st_size;
        }
        mn->downloaded = 1;
        safe_copy(mn->local_file, sizeof(mn->local_file), rel_file);
        mn->file_size = fsz;

        {
            LyricList ll = {0};
            if (kikoeru_fetch_lrc(&cli, local.work.id, mn->tn.track_index, &ll) == 0 && ll.count > 0) {
                if (save_lrc_to_disk(local.work.id, mn->tn.track_index, &ll) == 0) {
                    mn->has_lrc = 1;
                    doc.work.has_lyric = 1;
                }
            }
            kikoeru_lyric_list_free(&ll);
        }

        doc.updated_at = (int64_t)time(NULL);
        pthread_mutex_lock(&g_dl_fs_mu);
        meta_doc_save(local.work.id, &doc);
        DlWorkEntry entry;
        int has_ent = (evaluate_work_entry_fs(local.work.id, &entry) == 0);
        pthread_mutex_unlock(&g_dl_fs_mu);
        upsert_work_cache(&entry, has_ent);

        pthread_mutex_lock(&g_dl_mu);
        g_jobs[job_idx].done_tracks++;
        pthread_mutex_unlock(&g_dl_mu);
    }

    pthread_mutex_lock(&g_dl_mu);
    g_jobs[job_idx].speed_bps = 0.0;
    if (cancelled) {
        g_jobs[job_idx].state = DL_ST_CANCELLED;
        snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "已取消");
    } else if (disk_full || g_jobs[job_idx].failed_tracks > 0) {
        g_jobs[job_idx].state = DL_ST_FAILED;
        snprintf(g_jobs[job_idx].error, sizeof(g_jobs[job_idx].error), "%s",
                 last_err[0] ? last_err : "部分音轨下载失败");
    } else {
        g_jobs[job_idx].state = DL_ST_DONE;
        g_jobs[job_idx].error[0] = '\0';
    }
    g_dl_gen++;
    pthread_mutex_unlock(&g_dl_mu);

    meta_doc_free(&doc);
    free(targets);
    kikoeru_track_tree_free(&local.tree);
}

static void *dl_worker_fn(void *arg)
{
    (void)arg;
    for (;;) {
        int next_idx = -1;
        pthread_mutex_lock(&g_dl_mu);
        while (!g_dl_quit) {
            for (int i = 0; i < g_job_count; i++) {
                if (g_jobs[i].state == DL_ST_QUEUED) {
                    next_idx = i;
                    break;
                }
            }
            if (next_idx >= 0) break;
            g_active_job_idx = -1;
            pthread_cond_wait(&g_dl_cv, &g_dl_mu);
        }
        if (g_dl_quit) {
            g_active_job_idx = -1;
            pthread_mutex_unlock(&g_dl_mu);
            break;
        }
        g_active_job_idx = next_idx;
        pthread_mutex_unlock(&g_dl_mu);

        run_single_job(next_idx);

        pthread_mutex_lock(&g_dl_mu);
        g_active_job_idx = -1;
        pthread_mutex_unlock(&g_dl_mu);
    }
    return NULL;
}

/* ---------------- Public API ---------------- */

int dl_init(const KikoeruConfig *cfg, const char *download_dir)
{
    const char *dir = (download_dir && download_dir[0]) ? download_dir
                    : (cfg && cfg->download_dir[0] ? cfg->download_dir : "./downloads");

    pthread_mutex_lock(&g_dl_mu);
    safe_copy(g_dl_root, sizeof(g_dl_root), dir);
    size_t rlen = strlen(g_dl_root);
    while (rlen > 1 && g_dl_root[rlen - 1] == '/') {
        g_dl_root[--rlen] = '\0';
    }
    kikoeru_init(&g_dl_cli, cfg);
    memset(g_jobs, 0, sizeof(g_jobs));
    g_job_count = 0;
    g_next_job_id = 1;
    g_active_job_idx = -1;
    g_dl_quit = 0;
    pthread_mutex_unlock(&g_dl_mu);

    scan_all_works_internal(1);

    if (pthread_create(&g_dl_thr, NULL, dl_worker_fn, NULL) != 0) {
        return -1;
    }
    g_dl_started = 1;
    return 0;
}

void dl_shutdown(void)
{
    pthread_mutex_lock(&g_dl_mu);
    g_dl_quit = 1;
    for (int i = 0; i < g_job_count; i++) {
        if (g_jobs[i].state == DL_ST_RUNNING || g_jobs[i].state == DL_ST_QUEUED) {
            g_jobs[i].cancel_req = 1;
        }
    }
    pthread_cond_broadcast(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mu);

    if (g_dl_started) {
        pthread_join(g_dl_thr, NULL);
        g_dl_started = 0;
    }

    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_job_count; i++) {
        if (g_jobs[i].has_tree) {
            kikoeru_track_tree_free(&g_jobs[i].tree);
        }
    }
    memset(g_jobs, 0, sizeof(g_jobs));
    g_job_count = 0;
    free(g_works);
    g_works = NULL;
    g_work_count = 0;
    g_work_cap = 0;
    pthread_mutex_unlock(&g_dl_mu);
}

void dl_set_token(const char *token)
{
    pthread_mutex_lock(&g_dl_mu);
    safe_copy(g_dl_cli.token, sizeof(g_dl_cli.token), token ? token : "");
    pthread_mutex_unlock(&g_dl_mu);
}

void dl_rescan(void)
{
    scan_all_works_internal(0);
}

uint32_t dl_index_generation(void)
{
    uint32_t g;
    pthread_mutex_lock(&g_dl_mu);
    g = g_dl_gen;
    pthread_mutex_unlock(&g_dl_mu);
    return g;
}

static void prune_finished_jobs_locked(void)
{
    int w = 0;
    for (int i = 0; i < g_job_count; i++) {
        DlJobState st = g_jobs[i].state;
        if (st == DL_ST_QUEUED || st == DL_ST_RUNNING) {
            if (w != i) {
                g_jobs[w] = g_jobs[i];
                if (g_active_job_idx == i) g_active_job_idx = w;
            }
            w++;
        } else {
            if (g_jobs[i].has_tree) kikoeru_track_tree_free(&g_jobs[i].tree);
        }
    }
    g_job_count = w;
}

static int count_subtree_total_audio(const TrackTree *tree, int node_idx)
{
    int tot = 0;
    if (!tree || node_idx < 0 || node_idx >= tree->count) return 0;
    const TrackNode *nd = &tree->nodes[node_idx];
    if (nd->type == NODE_AUDIO) return 1;
    if (nd->type == NODE_FOLDER && nd->first_child >= 0 && nd->child_count > 0) {
        for (int i = 0; i < nd->child_count; i++) {
            tot += count_subtree_total_audio(tree, nd->first_child + i);
        }
    }
    return tot;
}

static int enqueue_common(const WorkItem *work, const TrackTree *tree,
                          DlScope scope, int target_node_idx, const char *label)
{
    if (!work || work->id <= 0) return -1;

    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_job_count; i++) {
        const DlJob *e = &g_jobs[i];
        if (e->state != DL_ST_QUEUED && e->state != DL_ST_RUNNING) continue;
        if (e->work.id == work->id) {
            if (e->scope == DL_SCOPE_WORK ||
                (e->scope == scope && e->target_node_idx == target_node_idx)) {
                pthread_mutex_unlock(&g_dl_mu);
                return 0;
            }
        }
    }

    if (g_job_count >= DL_MAX_JOBS) {
        prune_finished_jobs_locked();
    }
    if (g_job_count >= DL_MAX_JOBS) {
        pthread_mutex_unlock(&g_dl_mu);
        return -1;
    }

    DlJob *j = &g_jobs[g_job_count];
    memset(j, 0, sizeof(*j));
    j->job_id = g_next_job_id++;
    j->scope = scope;
    j->state = DL_ST_QUEUED;
    j->work = *work;
    j->target_node_idx = target_node_idx;
    safe_copy(j->scope_label, sizeof(j->scope_label), label ? label : "整部作品");

    if (tree && tree->count > 0) {
        if (track_tree_clone(tree, &j->tree) == 0) {
            j->has_tree = 1;
            if (scope == DL_SCOPE_WORK) {
                for (int k = 0; k < tree->count; k++) {
                    if (tree->nodes[k].type == NODE_AUDIO) j->total_tracks++;
                }
            } else if (scope == DL_SCOPE_SINGLE_TRACK) {
                j->total_tracks = 1;
            } else if (scope == DL_SCOPE_FOLDER) {
                j->total_tracks = count_subtree_total_audio(tree, target_node_idx);
            }
        }
    }

    int jid = j->job_id;
    g_job_count++;
    g_dl_gen++;
    pthread_cond_signal(&g_dl_cv);
    pthread_mutex_unlock(&g_dl_mu);
    return jid;
}

int dl_enqueue_work(const WorkItem *work)
{
    return enqueue_common(work, NULL, DL_SCOPE_WORK, -1, "整部作品");
}

int dl_enqueue_work_with_tree(const WorkItem *work, const TrackTree *tree)
{
    return enqueue_common(work, tree, DL_SCOPE_WORK, -1, "整部作品");
}

int dl_enqueue_folder(const WorkItem *work, const TrackTree *tree, int folder_node_idx)
{
    if (!tree || folder_node_idx < 0 || folder_node_idx >= tree->count) return -1;
    if (tree->nodes[folder_node_idx].type != NODE_FOLDER) return -1;
    return enqueue_common(work, tree, DL_SCOPE_FOLDER, folder_node_idx,
                          tree->nodes[folder_node_idx].title);
}

int dl_enqueue_track(const WorkItem *work, const TrackTree *tree, int track_node_idx)
{
    if (!tree || track_node_idx < 0 || track_node_idx >= tree->count) return -1;
    if (tree->nodes[track_node_idx].type != NODE_AUDIO) return -1;
    return enqueue_common(work, tree, DL_SCOPE_SINGLE_TRACK, track_node_idx,
                          tree->nodes[track_node_idx].title);
}

int dl_cancel_job(int job_id)
{
    int found = -1;
    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_job_count; i++) {
        if (g_jobs[i].job_id == job_id) {
            if (g_jobs[i].state == DL_ST_QUEUED) {
                g_jobs[i].state = DL_ST_CANCELLED;
                snprintf(g_jobs[i].error, sizeof(g_jobs[i].error), "已取消");
                g_dl_gen++;
                found = 0;
            } else if (g_jobs[i].state == DL_ST_RUNNING) {
                g_jobs[i].cancel_req = 1;
                found = 0;
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_dl_mu);
    return found;
}

int dl_retry_job(int job_id)
{
    int rc = -1;
    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_job_count; i++) {
        if (g_jobs[i].job_id == job_id &&
            (g_jobs[i].state == DL_ST_FAILED || g_jobs[i].state == DL_ST_CANCELLED)) {
            g_jobs[i].state = DL_ST_QUEUED;
            g_jobs[i].cancel_req = 0;
            g_jobs[i].error[0] = '\0';
            g_jobs[i].cur_bytes = 0;
            g_jobs[i].cur_total_bytes = 0;
            g_jobs[i].speed_bps = 0.0;
            g_dl_gen++;
            pthread_cond_signal(&g_dl_cv);
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_dl_mu);
    return rc;
}

void dl_clear_finished_jobs(void)
{
    pthread_mutex_lock(&g_dl_mu);
    prune_finished_jobs_locked();
    g_dl_gen++;
    pthread_mutex_unlock(&g_dl_mu);
}

static void fill_job_snap(const DlJob *j, DlJobSnap *s)
{
    memset(s, 0, sizeof(*s));
    s->job_id = j->job_id;
    s->scope = j->scope;
    s->state = j->state;
    s->work_id = j->work.id;
    safe_copy(s->work_title, sizeof(s->work_title), j->work.title);
    safe_copy(s->scope_label, sizeof(s->scope_label), j->scope_label);
    s->total_tracks = j->total_tracks;
    s->done_tracks = j->done_tracks;
    s->skipped_tracks = j->skipped_tracks;
    s->failed_tracks = j->failed_tracks;
    safe_copy(s->cur_track_title, sizeof(s->cur_track_title), j->cur_track_title);
    s->cur_bytes = j->cur_bytes;
    s->cur_total_bytes = j->cur_total_bytes;
    s->job_bytes_written = j->job_bytes_written;
    s->speed_bps = j->speed_bps;
    safe_copy(s->error, sizeof(s->error), j->error);
}

int dl_get_jobs(DlJobSnap *out, int max_count)
{
    int cnt = 0;
    pthread_mutex_lock(&g_dl_mu);
    /* Return newest jobs first */
    for (int i = g_job_count - 1; i >= 0 && (!out || cnt < max_count); i--) {
        if (out) fill_job_snap(&g_jobs[i], &out[cnt]);
        cnt++;
    }
    pthread_mutex_unlock(&g_dl_mu);
    return cnt;
}

void dl_get_stats(DlStats *out)
{
    struct statvfs sv;
    char root_copy[256];

    if (!out) return;
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&g_dl_mu);
    safe_copy(root_copy, sizeof(root_copy), g_dl_root);
    out->work_count = g_work_count;
    for (int i = 0; i < g_work_count; i++) {
        out->used_bytes += g_works[i].total_bytes;
    }
    for (int i = 0; i < g_job_count; i++) {
        if (g_jobs[i].state == DL_ST_RUNNING) {
            out->active_jobs++;
            if (!out->has_active) {
                fill_job_snap(&g_jobs[i], &out->active_snap);
                out->has_active = 1;
            }
        } else if (g_jobs[i].state == DL_ST_QUEUED) {
            out->queued_jobs++;
        }
    }
    pthread_mutex_unlock(&g_dl_mu);

    if (statvfs(root_copy, &sv) == 0 || statvfs(".", &sv) == 0) {
        out->free_bytes = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    }
}

int dl_is_work_downloading(int work_id)
{
    int active = 0;
    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_job_count; i++) {
        if ((g_jobs[i].state == DL_ST_RUNNING || g_jobs[i].state == DL_ST_QUEUED) &&
            g_jobs[i].work.id == work_id) {
            active = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_dl_mu);
    return active;
}

int dl_list_works(DlWorkEntry *out, int max_count)
{
    int n = 0;
    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_work_count && (!out || n < max_count); i++) {
        if (out) {
            out[n] = g_works[i];
            out[n].is_downloading = 0;
            for (int j = 0; j < g_job_count; j++) {
                if ((g_jobs[j].state == DL_ST_RUNNING || g_jobs[j].state == DL_ST_QUEUED) &&
                    g_jobs[j].work.id == out[n].work.id) {
                    out[n].is_downloading = 1;
                    break;
                }
            }
        }
        n++;
    }
    pthread_mutex_unlock(&g_dl_mu);
    return n;
}

int dl_get_work_status(int work_id, int *out_dl_tracks, int *out_total_tracks)
{
    int found = 0;
    if (out_dl_tracks) *out_dl_tracks = 0;
    if (out_total_tracks) *out_total_tracks = 0;
    pthread_mutex_lock(&g_dl_mu);
    for (int i = 0; i < g_work_count; i++) {
        if (g_works[i].work.id == work_id) {
            if (out_dl_tracks) *out_dl_tracks = g_works[i].downloaded_tracks;
            if (out_total_tracks) *out_total_tracks = g_works[i].total_work_tracks;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_dl_mu);
    return found ? 0 : -1;
}

int dl_get_local_track_path(int work_id, int track_index, char *path_out, size_t path_sz)
{
    static const char *EXTS[] = {
        "mp3", "wav", "flac", "m4a", "aac", "ogg", "opus", "wma", "bin", NULL
    };
    char wdir[DL_MAX_PATH];
    struct stat st;

    if (path_out && path_sz > 0) path_out[0] = '\0';
    if (work_id <= 0 || track_index < 0) return -1;

    work_dir_path(work_id, wdir, sizeof(wdir));
    for (int i = 0; EXTS[i]; i++) {
        char cand[DL_MAX_PATH];
        snprintf(cand, sizeof(cand), "%s/tracks/t_%d.%s", wdir, track_index, EXTS[i]);
        if (stat(cand, &st) == 0 && st.st_size > 0) {
            if (path_out && path_sz > 0) safe_copy(path_out, path_sz, cand);
            return 0;
        }
    }

    /* Fallback: check meta.json in case an unusual extension was saved */
    pthread_mutex_lock(&g_dl_fs_mu);
    DlMetaDoc doc;
    if (meta_doc_load(work_id, &doc) == 0) {
        for (int i = 0; i < doc.count; i++) {
            const DlMetaNode *mn = &doc.nodes[i];
            if (mn->tn.type == NODE_AUDIO && mn->tn.track_index == track_index &&
                mn->downloaded && mn->local_file[0]) {
                char cand[DL_MAX_PATH];
                snprintf(cand, sizeof(cand), "%s/%s", wdir, mn->local_file);
                if (stat(cand, &st) == 0 && st.st_size > 0) {
                    if (path_out && path_sz > 0) safe_copy(path_out, path_sz, cand);
                    meta_doc_free(&doc);
                    pthread_mutex_unlock(&g_dl_fs_mu);
                    return 0;
                }
            }
        }
        meta_doc_free(&doc);
    }
    pthread_mutex_unlock(&g_dl_fs_mu);
    return -1;
}

static int ensure_out_cap(TrackTree *t, int needed)
{
    if (t->cap >= needed) return 0;
    int ncap = t->cap > 0 ? t->cap : 32;
    while (ncap < needed) ncap *= 2;
    TrackNode *nn = (TrackNode *)realloc(t->nodes, (size_t)ncap * sizeof(TrackNode));
    if (!nn) return -1;
    t->nodes = nn;
    t->cap = ncap;
    return 0;
}

static int build_pruned_level(const DlMetaDoc *doc, const uint8_t *keep, int work_id,
                              int old_parent, int new_parent, TrackTree *out)
{
    int sib_count = 0;
    for (int i = 0; i < doc->count; i++) {
        if (keep[i] && doc->nodes[i].tn.parent_idx == old_parent) {
            sib_count++;
        }
    }
    if (sib_count == 0) return 0;

    if (ensure_out_cap(out, out->count + sib_count) < 0) return -1;

    int start_idx = out->count;
    if (new_parent >= 0) {
        out->nodes[new_parent].first_child = start_idx;
        out->nodes[new_parent].child_count = sib_count;
    }

    int *old_indices = (int *)malloc((size_t)sib_count * sizeof(int));
    if (!old_indices) return -1;

    int pos = 0;
    for (int i = 0; i < doc->count; i++) {
        if (!keep[i] || doc->nodes[i].tn.parent_idx != old_parent) continue;
        const DlMetaNode *mn = &doc->nodes[i];
        TrackNode *dst = &out->nodes[start_idx + pos];
        *dst = mn->tn;
        dst->parent_idx = new_parent;
        dst->first_child = -1;
        dst->child_count = 0;
        dst->is_local = 1;
        dst->meta_idx = i;
        dst->has_lrc = mn->has_lrc;
        dst->local_track_count = (mn->tn.type == NODE_AUDIO) ? 1 : 0;
        dst->local_size = (mn->tn.type == NODE_AUDIO) ? mn->file_size : 0;

        if (mn->tn.type == NODE_AUDIO) {
            snprintf(dst->stream_url, sizeof(dst->stream_url), "%s/RJ%d/%s",
                     g_dl_root, work_id, mn->local_file);
        } else {
            dst->stream_url[0] = '\0';
        }
        old_indices[pos] = i;
        pos++;
    }
    out->count += sib_count;

    for (int k = 0; k < sib_count; k++) {
        int new_idx = start_idx + k;
        if (out->nodes[new_idx].type == NODE_FOLDER) {
            if (build_pruned_level(doc, keep, work_id, old_indices[k], new_idx, out) < 0) {
                free(old_indices);
                return -1;
            }
        }
    }

    free(old_indices);
    return 0;
}

int dl_load_local_tree(int work_id, TrackTree *out)
{
    DlMetaDoc doc;
    uint8_t *keep = NULL;
    int any = 0;

    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    out->work_id = work_id;

    pthread_mutex_lock(&g_dl_fs_mu);
    if (meta_doc_load(work_id, &doc) != 0) {
        pthread_mutex_unlock(&g_dl_fs_mu);
        return -1;
    }

    if (doc.count > 0) {
        keep = (uint8_t *)calloc((size_t)doc.count, 1);
        if (!keep) {
            meta_doc_free(&doc);
            pthread_mutex_unlock(&g_dl_fs_mu);
            return -1;
        }
        for (int i = 0; i < doc.count; i++) {
            DlMetaNode *mn = &doc.nodes[i];
            if (mn->tn.type != NODE_AUDIO || !mn->downloaded || !mn->local_file[0]) continue;
            char fpath[DL_MAX_PATH];
            struct stat st;
            snprintf(fpath, sizeof(fpath), "%s/RJ%d/%s", g_dl_root, work_id, mn->local_file);
            if (stat(fpath, &st) == 0 && st.st_size > 0) {
                mn->file_size = (uint64_t)st.st_size;
                char lpath[DL_MAX_PATH];
                lrc_json_path(work_id, mn->tn.track_index, lpath, sizeof(lpath));
                if (access(lpath, F_OK) == 0) mn->has_lrc = 1;
                keep[i] = 1;
                any = 1;

                int p = mn->tn.parent_idx;
                int guard = 0;
                while (p >= 0 && p < doc.count && guard++ < 64) {
                    keep[p] = 1;
                    p = doc.nodes[p].tn.parent_idx;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_dl_fs_mu);

    if (!any) {
        free(keep);
        meta_doc_free(&doc);
        return -1;
    }

    if (build_pruned_level(&doc, keep, work_id, -1, -1, out) < 0) {
        free(keep);
        meta_doc_free(&doc);
        kikoeru_track_tree_free(out);
        return -1;
    }

    /* Accumulate folder track counts and byte sizes from audio nodes up to root */
    for (int i = 0; i < out->count; i++) {
        if (out->nodes[i].type != NODE_AUDIO) continue;
        uint64_t sz = out->nodes[i].local_size;
        int p = out->nodes[i].parent_idx;
        int guard = 0;
        while (p >= 0 && p < out->count && guard++ < 64) {
            out->nodes[p].local_track_count += 1;
            out->nodes[p].local_size += sz;
            p = out->nodes[p].parent_idx;
        }
    }

    free(keep);
    meta_doc_free(&doc);
    return 0;
}

int dl_load_local_lrc(int work_id, int track_index, LyricList *out)
{
    char lpath[DL_MAX_PATH];
    size_t len = 0;
    uint8_t *raw;
    cJSON *arr;
    int n;

    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (work_id <= 0 || track_index < 0) return -1;

    lrc_json_path(work_id, track_index, lpath, sizeof(lpath));
    raw = read_entire_file(lpath, &len);
    if (!raw) return -1;

    arr = cJSON_Parse((const char *)raw);
    free(raw);
    if (!cJSON_IsArray(arr)) {
        cJSON_Delete(arr);
        return -1;
    }

    n = cJSON_GetArraySize(arr);
    if (n <= 0) {
        cJSON_Delete(arr);
        return -1;
    }

    out->lines = (LyricLine *)calloc((size_t)n, sizeof(LyricLine));
    if (!out->lines) {
        cJSON_Delete(arr);
        return -1;
    }

    for (int i = 0; i < n; i++) {
        cJSON *obj = cJSON_GetArrayItem(arr, i);
        cJSON *tm = cJSON_GetObjectItemCaseSensitive(obj, "time");
        cJSON *tx = cJSON_GetObjectItemCaseSensitive(obj, "text");
        cJSON *tr = cJSON_GetObjectItemCaseSensitive(obj, "trans");
        const char *s = (cJSON_IsString(tx) && tx->valuestring) ? tx->valuestring : "";
        size_t slen = strlen(s);
        char *cp = (char *)malloc(slen + 1);
        if (!cp) {
            kikoeru_lyric_list_free(out);
            cJSON_Delete(arr);
            return -1;
        }
        memcpy(cp, s, slen + 1);
        out->lines[out->count].time_ms = cJSON_IsNumber(tm) ? (int)tm->valuedouble : 0;
        out->lines[out->count].text = cp;
        if (cJSON_IsString(tr) && tr->valuestring && tr->valuestring[0]) {
            size_t tlen = strlen(tr->valuestring);
            char *tp = (char *)malloc(tlen + 1);
            if (tp) {
                memcpy(tp, tr->valuestring, tlen + 1);
                out->lines[out->count].trans = tp;
            }
        }
        out->count++;
    }
    cJSON_Delete(arr);

    for (int i = 1; i < out->count; i++) {
        LyricLine key = out->lines[i];
        int j = i - 1;
        while (j >= 0 && out->lines[j].time_ms > key.time_ms) {
            out->lines[j + 1] = out->lines[j];
            j--;
        }
        out->lines[j + 1] = key;
    }

    return 0;
}

int dl_read_local_cover(int work_id, int is_main, uint8_t **data, size_t *len)
{
    char cpath[DL_MAX_PATH];
    uint8_t *buf;
    size_t sz = 0;

    if (!data || !len) return -1;
    *data = NULL;
    *len = 0;
    if (work_id <= 0) return -1;

    cover_file_path(work_id, is_main, cpath, sizeof(cpath));
    buf = read_entire_file(cpath, &sz);
    if (!buf) {
        cover_file_path(work_id, !is_main, cpath, sizeof(cpath));
        buf = read_entire_file(cpath, &sz);
    }
    if (!buf || sz == 0) {
        free(buf);
        return -1;
    }
    *data = buf;
    *len = sz;
    return 0;
}

void dl_count_subtree_audio(const TrackTree *tree, int node_idx, int *out_total, int *out_local)
{
    int tot = 0, loc = 0;
    if (tree && node_idx >= 0 && node_idx < tree->count) {
        const TrackNode *nd = &tree->nodes[node_idx];
        if (nd->type == NODE_AUDIO) {
            tot = 1;
            if (dl_get_local_track_path(tree->work_id, nd->track_index, NULL, 0) == 0) loc = 1;
        } else if (nd->type == NODE_FOLDER && nd->first_child >= 0 && nd->child_count > 0) {
            for (int i = 0; i < nd->child_count; i++) {
                int ct = 0, cl = 0;
                dl_count_subtree_audio(tree, nd->first_child + i, &ct, &cl);
                tot += ct;
                loc += cl;
            }
        }
    }
    if (out_total) *out_total = tot;
    if (out_local) *out_local = loc;
}

void dl_annotate_tree_local_status(TrackTree *tree)
{
    if (!tree || !tree->nodes || tree->count <= 0) return;

    for (int i = 0; i < tree->count; i++) {
        tree->nodes[i].is_local = 0;
        tree->nodes[i].local_track_count = 0;
        tree->nodes[i].total_track_count = (tree->nodes[i].type == NODE_AUDIO) ? 1 : 0;
    }

    for (int i = 0; i < tree->count; i++) {
        if (tree->nodes[i].type != NODE_AUDIO) continue;
        int p = tree->nodes[i].parent_idx;
        int guard = 0;
        while (p >= 0 && p < tree->count && guard++ < 64) {
            tree->nodes[p].total_track_count += 1;
            p = tree->nodes[p].parent_idx;
        }
    }

    /* Fast O(1) prune: if the work is not in our in-memory local index, zero disk I/O! */
    int dl_n = 0, tot_n = 0;
    if (tree->work_id <= 0 || dl_get_work_status(tree->work_id, &dl_n, &tot_n) != 0 || dl_n <= 0) {
        return;
    }

    char wdir[DL_MAX_PATH];
    work_dir_path(tree->work_id, wdir, sizeof(wdir));

    DlMetaDoc doc;
    int has_doc = 0;
    pthread_mutex_lock(&g_dl_fs_mu);
    if (meta_doc_load(tree->work_id, &doc) == 0) {
        has_doc = 1;
    }
    pthread_mutex_unlock(&g_dl_fs_mu);

    if (has_doc) {
        for (int i = 0; i < tree->count; i++) {
            TrackNode *tn = &tree->nodes[i];
            if (tn->type != NODE_AUDIO) continue;
            for (int j = 0; j < doc.count; j++) {
                const DlMetaNode *mn = &doc.nodes[j];
                if (mn->tn.type == NODE_AUDIO && mn->tn.track_index == tn->track_index &&
                    mn->downloaded && mn->local_file[0]) {
                    char fpath[DL_MAX_PATH];
                    struct stat st;
                    snprintf(fpath, sizeof(fpath), "%s/%s", wdir, mn->local_file);
                    if (stat(fpath, &st) == 0 && st.st_size > 0) {
                        tn->is_local = 1;
                        tn->local_track_count = 1;
                        tn->local_size = (uint64_t)st.st_size;
                    }
                    break;
                }
            }
        }
        meta_doc_free(&doc);
    } else {
        for (int i = 0; i < tree->count; i++) {
            TrackNode *tn = &tree->nodes[i];
            if (tn->type != NODE_AUDIO) continue;
            if (dl_get_local_track_path(tree->work_id, tn->track_index, NULL, 0) == 0) {
                tn->is_local = 1;
                tn->local_track_count = 1;
            }
        }
    }

    for (int i = 0; i < tree->count; i++) {
        if (tree->nodes[i].type != NODE_AUDIO || !tree->nodes[i].is_local) continue;
        int p = tree->nodes[i].parent_idx;
        int guard = 0;
        while (p >= 0 && p < tree->count && guard++ < 64) {
            tree->nodes[p].local_track_count += 1;
            p = tree->nodes[p].parent_idx;
        }
    }
}

/* ---------------- Local Deletion ---------------- */

int dl_delete_work(int work_id)
{
    char wdir[DL_MAX_PATH];
    DlWorkEntry dummy;

    if (work_id <= 0) return -1;
    if (dl_is_work_downloading(work_id)) return -2;

    work_dir_path(work_id, wdir, sizeof(wdir));
    pthread_mutex_lock(&g_dl_fs_mu);
    remove_dir_recursive(wdir);
    pthread_mutex_unlock(&g_dl_fs_mu);

    memset(&dummy, 0, sizeof(dummy));
    dummy.work.id = work_id;
    upsert_work_cache(&dummy, 0);
    return 0;
}

static void delete_meta_node_files(int work_id, DlMetaNode *mn)
{
    char wdir[DL_MAX_PATH];
    work_dir_path(work_id, wdir, sizeof(wdir));
    if (mn->local_file[0]) {
        char apath[DL_MAX_PATH];
        snprintf(apath, sizeof(apath), "%s/%s", wdir, mn->local_file);
        unlink(apath);
    }
    {
        char lpath[DL_MAX_PATH];
        lrc_json_path(work_id, mn->tn.track_index, lpath, sizeof(lpath));
        unlink(lpath);
    }
    mn->downloaded = 0;
    mn->local_file[0] = '\0';
    mn->file_size = 0;
    mn->has_lrc = 0;
}

static int node_is_descendant_of(const DlMetaDoc *doc, int idx, int ancestor_idx)
{
    int cur = idx;
    int guard = 0;
    while (cur >= 0 && cur < doc->count && guard++ < 64) {
        if (cur == ancestor_idx) return 1;
        cur = doc->nodes[cur].tn.parent_idx;
    }
    return 0;
}

int dl_delete_folder(int work_id, int meta_folder_idx)
{
    DlMetaDoc doc;
    int deleted = 0;

    if (work_id <= 0) return -1;
    if (dl_is_work_downloading(work_id)) return -2;

    pthread_mutex_lock(&g_dl_fs_mu);
    if (meta_doc_load(work_id, &doc) != 0) {
        pthread_mutex_unlock(&g_dl_fs_mu);
        return -1;
    }
    if (meta_folder_idx < 0 || meta_folder_idx >= doc.count ||
        doc.nodes[meta_folder_idx].tn.type != NODE_FOLDER) {
        meta_doc_free(&doc);
        pthread_mutex_unlock(&g_dl_fs_mu);
        return -1;
    }

    for (int i = 0; i < doc.count; i++) {
        if (doc.nodes[i].tn.type == NODE_AUDIO &&
            node_is_descendant_of(&doc, i, meta_folder_idx)) {
            if (doc.nodes[i].downloaded) deleted++;
            delete_meta_node_files(work_id, &doc.nodes[i]);
        }
    }

    DlWorkEntry entry;
    int remaining = 0;
    for (int i = 0; i < doc.count; i++) {
        if (doc.nodes[i].tn.type == NODE_AUDIO && doc.nodes[i].downloaded && doc.nodes[i].local_file[0]) {
            char fpath[DL_MAX_PATH];
            snprintf(fpath, sizeof(fpath), "%s/RJ%d/%s", g_dl_root, work_id, doc.nodes[i].local_file);
            if (access(fpath, F_OK) == 0) remaining++;
        }
    }

    if (remaining == 0) {
        char wdir[DL_MAX_PATH];
        work_dir_path(work_id, wdir, sizeof(wdir));
        remove_dir_recursive(wdir);
        meta_doc_free(&doc);
        pthread_mutex_unlock(&g_dl_fs_mu);
        memset(&entry, 0, sizeof(entry));
        entry.work.id = work_id;
        upsert_work_cache(&entry, 0);
        return deleted > 0 ? 0 : -1;
    }

    doc.updated_at = (int64_t)time(NULL);
    meta_doc_save(work_id, &doc);
    int has_ent = (evaluate_work_entry_fs(work_id, &entry) == 0);
    meta_doc_free(&doc);
    pthread_mutex_unlock(&g_dl_fs_mu);

    upsert_work_cache(&entry, has_ent);
    return 0;
}

int dl_delete_track(int work_id, int track_index)
{
    DlMetaDoc doc;
    int matched = 0;

    if (work_id <= 0 || track_index < 0) return -1;
    if (dl_is_work_downloading(work_id)) return -2;

    pthread_mutex_lock(&g_dl_fs_mu);
    if (meta_doc_load(work_id, &doc) != 0) {
        pthread_mutex_unlock(&g_dl_fs_mu);
        return -1;
    }

    for (int i = 0; i < doc.count; i++) {
        if (doc.nodes[i].tn.type == NODE_AUDIO && doc.nodes[i].tn.track_index == track_index) {
            delete_meta_node_files(work_id, &doc.nodes[i]);
            matched = 1;
        }
    }

    if (!matched) {
        meta_doc_free(&doc);
        pthread_mutex_unlock(&g_dl_fs_mu);
        return -1;
    }

    int remaining = 0;
    for (int i = 0; i < doc.count; i++) {
        if (doc.nodes[i].tn.type == NODE_AUDIO && doc.nodes[i].downloaded && doc.nodes[i].local_file[0]) {
            char fpath[DL_MAX_PATH];
            snprintf(fpath, sizeof(fpath), "%s/RJ%d/%s", g_dl_root, work_id, doc.nodes[i].local_file);
            if (access(fpath, F_OK) == 0) remaining++;
        }
    }

    DlWorkEntry entry;
    if (remaining == 0) {
        char wdir[DL_MAX_PATH];
        work_dir_path(work_id, wdir, sizeof(wdir));
        remove_dir_recursive(wdir);
        meta_doc_free(&doc);
        pthread_mutex_unlock(&g_dl_fs_mu);
        memset(&entry, 0, sizeof(entry));
        entry.work.id = work_id;
        upsert_work_cache(&entry, 0);
        return 0;
    }

    doc.updated_at = (int64_t)time(NULL);
    meta_doc_save(work_id, &doc);
    int has_ent = (evaluate_work_entry_fs(work_id, &entry) == 0);
    meta_doc_free(&doc);
    pthread_mutex_unlock(&g_dl_fs_mu);

    upsert_work_cache(&entry, has_ent);
    return 0;
}

void dl_fmt_bytes(uint64_t bytes, char *buf, size_t sz)
{
    if (!buf || sz == 0) return;
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        snprintf(buf, sz, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        snprintf(buf, sz, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        snprintf(buf, sz, "%.1f KB", (double)bytes / 1024.0);
    } else {
        snprintf(buf, sz, "%llu B", (unsigned long long)bytes);
    }
}
