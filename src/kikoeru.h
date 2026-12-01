#ifndef KIKOERU_H
#define KIKOERU_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    TAB_LATEST = 0,
    TAB_RELEASE,
    TAB_RANDOM,
    TAB_HISTORY,
    TAB_REVIEW,
    TAB_COUNT
} KikoeruTab;

typedef struct {
    char server[256];
    char username[128];
    char password[128];
    char download_dir[256];
} KikoeruConfig;

typedef struct {
    KikoeruConfig cfg;
    char token[1024];
    char last_error[256];
    int  last_http_status;
} KikoeruClient;

typedef struct {
    int id;
    char title[512];
    int circle_id;
    char circle[160];
    char vas[256];
    char first_va_id[64];
    char first_va_name[96];
    char release[32];
    int has_lyric;
    double total_duration;
} WorkItem;

typedef struct {
    WorkItem *items;
    int count;
    int current_page;
    int page_size;
    int total_count;
} WorkPage;

typedef enum {
    NODE_FOLDER = 0,
    NODE_AUDIO = 1,
    NODE_OTHER = 2
} TrackNodeType;

typedef struct {
    TrackNodeType type;
    char title[512];
    char hash[128];
    int track_index;
    double duration;
    char stream_url[1024];
    int parent_idx;
    int first_child;
    int child_count;
    int is_local;
    int is_resume;
    int has_lrc;
    int local_track_count;
    int total_track_count;
    int meta_idx;
    uint64_t local_size;
} TrackNode;

typedef struct {
    int work_id;
    TrackNode *nodes;
    int count;
    int cap;
} TrackTree;

typedef struct {
    int time_ms;
    char *text;
    char *trans;
} LyricLine;

typedef struct {
    LyricLine *lines;
    int count;
} LyricList;

typedef enum {
    WORK_FILTER_NONE = 0,
    WORK_FILTER_CIRCLE,
    WORK_FILTER_VA
} WorkFilterKind;

int  kikoeru_load_config(const char *path, KikoeruConfig *cfg);
void kikoeru_init(KikoeruClient *cli, const KikoeruConfig *cfg);
int  kikoeru_login(KikoeruClient *cli);
int  kikoeru_fetch_works(KikoeruClient *cli, KikoeruTab tab, int page, WorkPage *out);
int  kikoeru_fetch_works_seed(KikoeruClient *cli, KikoeruTab tab, int page, int seed, WorkPage *out);
int  kikoeru_fetch_works_filtered(KikoeruClient *cli, WorkFilterKind fkind,
                                  const char *filter_id, int page, WorkPage *out);
void kikoeru_work_page_free(WorkPage *p);
int  kikoeru_fetch_tracks(KikoeruClient *cli, int work_id, TrackTree *out);
void kikoeru_track_tree_free(TrackTree *t);
int  kikoeru_fetch_lrc(KikoeruClient *cli, int work_id, int track_index, LyricList *out);
void kikoeru_lyric_list_free(LyricList *l);
typedef struct {
    int work_id;
    int track_index;
    int queue_index;
    double play_time;
    double total_time;
    char work_title[256];
    char file_name[256];
} HistorySyncPayload;

int  kikoeru_fetch_cover(KikoeruClient *cli, int work_id, const char *type, uint8_t **data, size_t *len);
int  kikoeru_update_history(KikoeruClient *cli, const HistorySyncPayload *p);

#endif
