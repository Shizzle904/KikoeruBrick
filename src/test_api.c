#include "http.h"
#include "kikoeru.h"
#include "download.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

static const char *tab_name(KikoeruTab tab)
{
    switch (tab) {
    case TAB_LATEST:  return "TAB_LATEST";
    case TAB_RELEASE: return "TAB_RELEASE";
    case TAB_RANDOM:  return "TAB_RANDOM";
    case TAB_HISTORY: return "TAB_HISTORY";
    case TAB_REVIEW:  return "TAB_REVIEW";
    default:          return "TAB_UNKNOWN";
    }
}

static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  KIKOERU_SERVER=http://host:port KIKOERU_USER=user KIKOERU_PASS=pass %s\n"
            "  %s <path/to/config.ini>\n",
            prog, prog);
}

static int load_test_config(int argc, char **argv, KikoeruConfig *cfg)
{
    const char *env_server = getenv("KIKOERU_SERVER");
    const char *env_user = getenv("KIKOERU_USER");
    const char *env_pass = getenv("KIKOERU_PASS");

    if (argc > 1 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        print_usage(argv[0]);
        return 1;
    }

    if (env_server && env_server[0] && env_user && env_user[0] && env_pass && env_pass[0]) {
        memset(cfg, 0, sizeof(*cfg));
        snprintf(cfg->server, sizeof(cfg->server), "%s", env_server);
        snprintf(cfg->username, sizeof(cfg->username), "%s", env_user);
        snprintf(cfg->password, sizeof(cfg->password), "%s", env_pass);
        snprintf(cfg->download_dir, sizeof(cfg->download_dir), "./downloads");
        printf("[CFG] Loaded from environment (server=%s, user=%s)\n",
               cfg->server, cfg->username);
        return 0;
    }

    if (argc > 1) {
        if (kikoeru_load_config(argv[1], cfg) == 0 && cfg->server[0] && cfg->username[0]) {
            printf("[CFG] Loaded %s (server=%s, user=%s)\n",
                   argv[1], cfg->server, cfg->username);
            return 0;
        }
        fprintf(stderr, "[CFG] Failed to load config file: %s\n", argv[1]);
        print_usage(argv[0]);
        return 1;
    }

    if (kikoeru_load_config("pkg/config.ini", cfg) == 0 && cfg->server[0] && cfg->username[0]) {
        printf("[CFG] Loaded pkg/config.ini (server=%s, user=%s)\n",
               cfg->server, cfg->username);
        return 0;
    }
    if (kikoeru_load_config("../pkg/config.ini", cfg) == 0 && cfg->server[0] && cfg->username[0]) {
        printf("[CFG] Loaded ../pkg/config.ini (server=%s, user=%s)\n",
               cfg->server, cfg->username);
        return 0;
    }

    fprintf(stderr, "[CFG] No credentials provided via environment variables or config file.\n");
    print_usage(argv[0]);
    return 1;
}

int main(int argc, char **argv)
{
    KikoeruConfig cfg;
    KikoeruClient cli;
    int failures = 0;
    int target_work_id = 0;
    int target_has_lyric = 0;
    int first_audio_track_idx = 0;

    if (load_test_config(argc, argv, &cfg) != 0) {
        return 0;
    }

    kikoeru_init(&cli, &cfg);

    /* 1) Login */
    printf("\n=== Test 1: kikoeru_login ===\n");
    if (kikoeru_login(&cli) != 0 || cli.token[0] == '\0') {
        fprintf(stderr, "[FAIL] kikoeru_login: %s\n", cli.last_error);
        return 1;
    }
    printf("[PASS] Login succeeded, token len=%zu\n", strlen(cli.token));

    /* 2) Fetch works for all 5 tabs */
    printf("\n=== Test 2: kikoeru_fetch_works (all 5 tabs) ===\n");
    for (int t = 0; t < TAB_COUNT; t++) {
        WorkPage page;
        KikoeruTab tab = (KikoeruTab)t;
        if (kikoeru_fetch_works(&cli, tab, 1, &page) != 0) {
            fprintf(stderr, "[FAIL] %s: %s\n", tab_name(tab), cli.last_error);
            failures++;
            continue;
        }
        printf("[PASS] %s: count=%d current_page=%d page_size=%d total=%d\n",
               tab_name(tab), page.count, page.current_page,
               page.page_size, page.total_count);
        if (page.count > 0) {
            const WorkItem *w = &page.items[0];
            printf("       first: RJ%d title=\"%s\" circle=\"%s\" vas=\"%s\" "
                   "release=\"%s\" lyric=%d dur=%.1fs\n",
                   w->id, w->title, w->circle, w->vas,
                   w->release, w->has_lyric, w->total_duration);
            if (target_work_id == 0) {
                target_work_id = w->id;
                target_has_lyric = w->has_lyric;
            }
        }
        kikoeru_work_page_free(&page);
    }

    if (target_work_id <= 0) {
        fprintf(stderr, "[FAIL] No works returned by /api/works; cannot run track/cover/lrc/download tests.\n");
        return 1;
    }

    /* 3) Fetch tracks on first work returned by /api/works */
    printf("\n=== Test 3: kikoeru_fetch_tracks ===\n");
    {
        TrackTree tree;
        int rc = kikoeru_fetch_tracks(&cli, target_work_id, &tree);
        if (rc != 0 || tree.count == 0) {
            fprintf(stderr, "[FAIL] kikoeru_fetch_tracks(%d): %s\n",
                    target_work_id, cli.last_error);
            failures++;
        } else {
            int n_folder = 0, n_audio = 0, n_other = 0;
            int bad_stream = 0, bad_tree = 0;
            int found_audio = 0;

            for (int i = 0; i < tree.count; i++) {
                const TrackNode *nd = &tree.nodes[i];
                if (nd->type == NODE_FOLDER) {
                    n_folder++;
                    if (nd->child_count > 0) {
                        if (nd->first_child < 0 ||
                            nd->first_child + nd->child_count > tree.count) {
                            bad_tree++;
                        } else {
                            for (int c = 0; c < nd->child_count; c++) {
                                if (tree.nodes[nd->first_child + c].parent_idx != i) {
                                    bad_tree++;
                                }
                            }
                        }
                    }
                } else if (nd->type == NODE_AUDIO) {
                    n_audio++;
                    if (nd->stream_url[0] == '\0') {
                        bad_stream++;
                    }
                    if (!found_audio) {
                        found_audio = 1;
                        first_audio_track_idx = nd->track_index;
                        printf("       sample audio: idx=%d dur=%.1fs title=\"%s\"\n"
                               "       stream_url=%s\n",
                               nd->track_index, nd->duration, nd->title, nd->stream_url);
                    }
                } else {
                    n_other++;
                }
            }

            if (n_audio == 0 || bad_stream > 0 || bad_tree > 0) {
                fprintf(stderr, "[FAIL] TrackTree(%d): total=%d folders=%d audio=%d "
                        "other=%d bad_stream=%d bad_tree=%d\n",
                        target_work_id, tree.count, n_folder, n_audio,
                        n_other, bad_stream, bad_tree);
                failures++;
            } else {
                printf("[PASS] TrackTree(%d): total=%d folders=%d audio=%d other=%d\n",
                       target_work_id, tree.count, n_folder, n_audio, n_other);
            }
        }
        kikoeru_track_tree_free(&tree);
    }

    /* 4) Fetch cover (240x240) and decode via stb_image */
    printf("\n=== Test 4: kikoeru_fetch_cover (240x240) ===\n");
    {
        uint8_t *cover_data = NULL;
        size_t cover_len = 0;
        if (kikoeru_fetch_cover(&cli, target_work_id, "240x240", &cover_data, &cover_len) != 0 ||
            !cover_data || cover_len == 0) {
            fprintf(stderr, "[FAIL] kikoeru_fetch_cover(%d): %s\n",
                    target_work_id, cli.last_error);
            failures++;
        } else {
            int w = 0, h = 0, comp = 0;
            stbi_uc *pixels = stbi_load_from_memory(cover_data, (int)cover_len,
                                                    &w, &h, &comp, 4);
            if (!pixels || w <= 0 || h <= 0) {
                fprintf(stderr, "[FAIL] stbi_load_from_memory failed (%s)\n",
                        stbi_failure_reason());
                failures++;
            } else {
                printf("[PASS] Cover(%d): bytes=%zu decoded=%dx%d comp=%d\n",
                       target_work_id, cover_len, w, h, comp);
                stbi_image_free(pixels);
            }
        }
        free(cover_data);
    }

    /* 5) Fetch LRC on target_work_id/first_audio_track_idx */
    printf("\n=== Test 5: kikoeru_fetch_lrc ===\n");
    {
        LyricList lrc;
        int lrc_track = first_audio_track_idx;
        if (kikoeru_fetch_lrc(&cli, target_work_id, lrc_track, &lrc) != 0) {
            fprintf(stderr, "[FAIL] kikoeru_fetch_lrc(%d, %d): %s\n",
                    target_work_id, lrc_track, cli.last_error);
            failures++;
        } else if (lrc.count <= 0) {
            if (target_has_lyric) {
                fprintf(stderr, "[FAIL] kikoeru_fetch_lrc(%d, %d): lrc.count=%d (expected > 0)\n",
                        target_work_id, lrc_track, lrc.count);
                failures++;
            } else {
                printf("[PASS] LRC(%d/%d): endpoint ok (work has no subtitle on track %d)\n",
                       target_work_id, lrc_track, lrc_track);
            }
        } else {
            printf("[PASS] LRC(%d/%d): count=%d first=[%dms] \"%s\"\n",
                   target_work_id, lrc_track, lrc.count,
                   lrc.lines[0].time_ms, lrc.lines[0].text ? lrc.lines[0].text : "");
        }
        kikoeru_lyric_list_free(&lrc);
    }

    /* 6) Local Download Engine & Manager */
    printf("\n=== Test 6: Local Download Engine & Manager ===\n");
    {
        const char *test_dir = "/tmp/kikoeru_dl_test";
        TrackTree dl_tree = {0};
        if (dl_init(&cfg, test_dir) != 0) {
            fprintf(stderr, "[FAIL] dl_init failed\n");
            failures++;
        } else if (kikoeru_fetch_tracks(&cli, target_work_id, &dl_tree) != 0 || dl_tree.count == 0) {
            fprintf(stderr, "[FAIL] kikoeru_fetch_tracks for Test 6 failed\n");
            failures++;
            dl_shutdown();
        } else {
            dl_set_token(cli.token);
            int pick_idx = -1;
            double best_dur = 1e18;
            for (int i = 0; i < dl_tree.count; i++) {
                if (dl_tree.nodes[i].type == NODE_AUDIO) {
                    double d = dl_tree.nodes[i].duration > 0.0 ? dl_tree.nodes[i].duration : 99999.0;
                    if (pick_idx < 0 || d < best_dur) {
                        best_dur = d;
                        pick_idx = i;
                    }
                }
            }
            if (pick_idx < 0) {
                fprintf(stderr, "[FAIL] No audio node found for Test 6\n");
                failures++;
            } else {
                WorkItem w = {0};
                w.id = target_work_id;
                snprintf(w.title, sizeof(w.title), "Test Work RJ%d", target_work_id);
                int pick_tidx = dl_tree.nodes[pick_idx].track_index;
                int jid = dl_enqueue_track(&w, &dl_tree, pick_idx);
                if (jid <= 0) {
                    fprintf(stderr, "[FAIL] dl_enqueue_track returned %d\n", jid);
                    failures++;
                } else {
                    DlJobSnap snap = {0};
                    int done = 0;
                    for (int wait_ms = 0; wait_ms < 45000; wait_ms += 100) {
                        DlJobSnap jobs[8];
                        int jn = dl_get_jobs(jobs, 8);
                        for (int k = 0; k < jn; k++) {
                            if (jobs[k].job_id == jid) {
                                snap = jobs[k];
                                break;
                            }
                        }
                        if (snap.state == DL_ST_DONE || snap.state == DL_ST_FAILED || snap.state == DL_ST_CANCELLED) {
                            done = 1;
                            break;
                        }
                        usleep(100000);
                    }
                    if (!done || snap.state != DL_ST_DONE) {
                        fprintf(stderr, "[FAIL] Download job %d state=%d err=%s\n",
                                jid, (int)snap.state, snap.error);
                        failures++;
                    } else {
                        DlWorkEntry ents[8];
                        int wc = dl_list_works(ents, 8);
                        char local_path[512] = "";
                        struct stat st;
                        TrackTree local_tree = {0};
                        uint8_t *cov = NULL;
                        size_t cov_len = 0;

                        if (wc != 1 || ents[0].work.id != target_work_id || ents[0].downloaded_tracks != 1 || ents[0].total_bytes == 0) {
                            fprintf(stderr, "[FAIL] dl_list_works mismatch: wc=%d id=%d tracks=%d bytes=%llu\n",
                                    wc, wc > 0 ? ents[0].work.id : -1,
                                    wc > 0 ? ents[0].downloaded_tracks : -1,
                                    wc > 0 ? (unsigned long long)ents[0].total_bytes : 0ULL);
                            failures++;
                        } else if (dl_get_local_track_path(target_work_id, pick_tidx, local_path, sizeof(local_path)) != 0 ||
                                   stat(local_path, &st) != 0 || st.st_size <= 0) {
                            fprintf(stderr, "[FAIL] Local track path invalid: %s\n", local_path);
                            failures++;
                        } else if (dl_load_local_tree(target_work_id, &local_tree) != 0 || local_tree.count == 0) {
                            fprintf(stderr, "[FAIL] dl_load_local_tree failed\n");
                            failures++;
                        } else if (dl_read_local_cover(target_work_id, 0, &cov, &cov_len) != 0 || !cov || cov_len == 0) {
                            fprintf(stderr, "[FAIL] dl_read_local_cover failed\n");
                            failures++;
                        } else {
                            int cw = 0, ch = 0, cc = 0;
                            stbi_uc *px = stbi_load_from_memory(cov, (int)cov_len, &cw, &ch, &cc, 4);
                            if (!px || cw <= 0 || ch <= 0) {
                                fprintf(stderr, "[FAIL] Local cover decode failed\n");
                                failures++;
                            } else {
                                stbi_image_free(px);
                                if (dl_delete_track(target_work_id, pick_tidx) != 0 || dl_list_works(ents, 8) != 0) {
                                    fprintf(stderr, "[FAIL] dl_delete_track cleanup failed\n");
                                    failures++;
                                } else {
                                    printf("[PASS] Download & Manager: path=%s (%lld B), local_nodes=%d, cover=%dx%d, deleted cleanly\n",
                                           local_path, (long long)st.st_size, local_tree.count, cw, ch);
                                }
                            }
                        }
                        free(cov);
                        kikoeru_track_tree_free(&local_tree);
                    }
                }
            }
            kikoeru_track_tree_free(&dl_tree);
            dl_shutdown();
        }
    }

    printf("\n=== Summary: %s (failures=%d) ===\n",
           failures == 0 ? "ALL PASSED" : "FAILED", failures);
    return failures == 0 ? 0 : 1;
}
