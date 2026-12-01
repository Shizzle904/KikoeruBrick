#ifndef DOWNLOAD_H
#define DOWNLOAD_H

#include "kikoeru.h"
#include <stddef.h>
#include <stdint.h>

typedef enum {
    DL_SCOPE_WORK = 0,
    DL_SCOPE_FOLDER,
    DL_SCOPE_SINGLE_TRACK
} DlScope;

typedef enum {
    DL_ST_QUEUED = 0,
    DL_ST_RUNNING,
    DL_ST_DONE,
    DL_ST_FAILED,
    DL_ST_CANCELLED
} DlJobState;

typedef struct {
    WorkItem work;
    int      downloaded_tracks;
    int      total_work_tracks;
    int      has_local_lrc;
    uint64_t total_bytes;
    int64_t  updated_at;
    int      is_downloading;
} DlWorkEntry;

typedef struct {
    int        job_id;
    DlScope    scope;
    DlJobState state;
    int        work_id;
    char       work_title[256];
    char       scope_label[256];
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
} DlJobSnap;

typedef struct {
    int       work_count;
    uint64_t  used_bytes;
    uint64_t  free_bytes;
    int       active_jobs;
    int       queued_jobs;
    DlJobSnap active_snap;
    int       has_active;
} DlStats;

int      dl_init(const KikoeruConfig *cfg, const char *download_dir);
void     dl_shutdown(void);
void     dl_set_token(const char *token);
void     dl_rescan(void);
uint32_t dl_index_generation(void);

/* Enqueue download jobs. Returns >0 job_id, 0 if duplicate active/queued, -1 on error. */
int  dl_enqueue_work(const WorkItem *work);
int  dl_enqueue_work_with_tree(const WorkItem *work, const TrackTree *tree);
int  dl_enqueue_folder(const WorkItem *work, const TrackTree *tree, int folder_node_idx);
int  dl_enqueue_track(const WorkItem *work, const TrackTree *tree, int track_node_idx);

int  dl_cancel_job(int job_id);
int  dl_retry_job(int job_id);
void dl_clear_finished_jobs(void);
int  dl_get_jobs(DlJobSnap *out, int max_count);
void dl_get_stats(DlStats *out);

/* Local library queries & offline playback helpers */
int  dl_list_works(DlWorkEntry *out, int max_count);
int  dl_get_work_status(int work_id, int *out_dl_tracks, int *out_total_tracks);
int  dl_get_local_track_path(int work_id, int track_index, char *path_out, size_t path_sz);
int  dl_load_local_tree(int work_id, TrackTree *out);
int  dl_load_local_lrc(int work_id, int track_index, LyricList *out);
int  dl_read_local_cover(int work_id, int is_main, uint8_t **data, size_t *len);
void dl_count_subtree_audio(const TrackTree *tree, int node_idx, int *out_total, int *out_local);
void dl_annotate_tree_local_status(TrackTree *tree);
int  dl_is_work_downloading(int work_id);

/* Local deletion: returns 0 on success, -2 if work is downloading, -1 on error. */
int  dl_delete_work(int work_id);
int  dl_delete_folder(int work_id, int meta_folder_idx);
int  dl_delete_track(int work_id, int track_index);

void dl_fmt_bytes(uint64_t bytes, char *buf, size_t sz);

#endif
