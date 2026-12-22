#ifndef DW_SNAPSHOT_H
#define DW_SNAPSHOT_H

#include "dw_arena.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * SQLite WAL Snapshot Persistence and O(N) Growth Diff Engine
 * ============================================================================
 *
 * Stores each directory and large file as a separate row. Smaller nonempty
 * files share the parent row, with exact basename and allocation size.
 * Comparisons cover only the depth configured for the selected baseline.
 */

typedef struct DwSnapshotDb DwSnapshotDb;

typedef struct DwSnapshotMeta {
    int64_t id;
    char root_path[DW_PATH_MAX];
    int64_t created_epoch;
    uint64_t total_alloc_bytes;
    uint64_t total_logical_bytes;
    uint64_t total_private_bytes;
    uint32_t entry_count;
    uint32_t file_count;
    bool complete; /* False for legacy snapshots without full size coverage */
} DwSnapshotMeta;

typedef struct DwSnapshotList {
    DwSnapshotMeta *items;
    uint32_t count;
    uint32_t capacity;
} DwSnapshotList;

typedef struct DwSnapshotDiffSummary {
    int64_t baseline_snapshot_id;
    int64_t baseline_epoch;
    int64_t current_epoch;
    int64_t net_delta_bytes;
    uint64_t gross_added_bytes;
    uint64_t gross_removed_bytes;
    uint32_t matched_nodes;
    uint32_t new_nodes;
} DwSnapshotDiffSummary;

typedef struct DwSnapshotSaveOptions {
    uint64_t min_file_bytes; /* Default 1 MiB, threshold for standalone file rows */
    uint32_t max_depth;      /* 0 = unlimited (default), root depth is zero */
} DwSnapshotSaveOptions;

DwSnapshotSaveOptions dw_snapshot_save_options_default(void);

void dw_snapshot_list_init(DwSnapshotList *list);
void dw_snapshot_list_destroy(DwSnapshotList *list);

/*
 * Open or create the SQLite snapshot database in WAL mode.
 * If db_path is NULL, opens "<app_data_dir>/snapshots.sqlite3".
 */
DwError dw_snapshot_open(const char *db_path, DwSnapshotDb **out_db);
void dw_snapshot_close(DwSnapshotDb *db);

/* Persist a compact snapshot of tree (directories + large files) in one transaction. */
DwError dw_snapshot_save(DwSnapshotDb *db,
                         const DwTree *tree,
                         const DwSnapshotSaveOptions *opts,
                         int64_t *out_snapshot_id);

/*
 * List saved snapshots ordered newest-first.
 * Pass root_path == NULL to list snapshots across all roots.
 */
DwError dw_snapshot_list(DwSnapshotDb *db,
                         const char *root_path,
                         DwSnapshotList *out_list);

/*
 * Totals of the newest snapshot for root_path, used to estimate scan progress.
 * out_nodes counts every file and directory in that scan (not just stored rows).
 * Returns DW_ERR_NOT_FOUND, with both outputs 0, if root_path has no snapshot.
 */
DwError dw_snapshot_get_latest_totals(DwSnapshotDb *db,
                                      const char *root_path,
                                      uint64_t *out_nodes,
                                      uint64_t *out_bytes);

/*
 * Compute O(N) path hash-join growth deltas, read back with dw_tree_subtree_growth_delta().
 * Baseline selection:
 *   - If explicit_snapshot_id > 0, use that complete snapshot for the same root.
 *   - Otherwise, select the snapshot for tree->root_path closest to
 *     (tree->scan_epoch - dw_age_window_seconds(target_window)), or the most
 *     recent prior snapshot when target_window == DW_AGE_ALL.
 * Returns DW_ERR_NOT_FOUND if no suitable baseline snapshot exists.
 */
DwError dw_snapshot_diff_tree(DwSnapshotDb *db,
                              DwTree *tree,
                              DwAgeWindow target_window,
                              int64_t explicit_snapshot_id,
                              DwSnapshotDiffSummary *out_summary);

/* Retain at most keep_per_root most recent snapshots per root_path. */
DwError dw_snapshot_prune(DwSnapshotDb *db, uint32_t keep_per_root);

#ifdef __cplusplus
}
#endif

#endif /* DW_SNAPSHOT_H */
