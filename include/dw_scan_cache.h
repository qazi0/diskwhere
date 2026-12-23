#ifndef DW_SCAN_CACHE_H
#define DW_SCAN_CACHE_H

#include "dw_arena.h"
#include "dw_scanner.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * DiskWhere Local Scan Cache And macOS FSEvents Incremental Rescan Engine
 * ============================================================================
 *
 * Persists a compact LZ4-compressed binary snapshot of the scanned DwTree
 * alongside each directory's inode, shared hardlink/clone/partial-clone ledger,
 * volume FSEvents UUID, APFS snapshot identity fingerprint, and pre-scan
 * FSEventStreamEventId.
 *
 * On Linux and Windows: clean no-op stubs (always runs normal full scan).
 */

#define DW_SHARED_KIND_HARDLINK 1u
#define DW_SHARED_KIND_CLONE    2u
#define DW_SHARED_KIND_PARTIAL  3u

/* Compact 56-byte shared-file ledger record (hardlinks, full clones, partial clones). */
typedef struct DwCacheSharedRef {
    uint64_t key_lo;        /* Inode (hardlink) or clone_id (full/partial APFS clone) */
    uint64_t file_id;       /* File inode (identifies pre-existing clone members across rescans) */
    uint64_t raw_alloc;     /* Pre-dedup physical allocated bytes */
    uint64_t logical_size;  /* Logical file size (detects hardlink growth via dirty twin) */
    DwNodeId node_id;       /* Node ID in DwTree */
    uint32_t dev_id;        /* Device ID */
    uint32_t link_count;    /* Live st_nlink for hardlinks (0 for clones) */
    uint32_t acquired_time; /* max(birthtime, mtime) clamped u32 */
    uint8_t kind;           /* DW_SHARED_KIND_HARDLINK / CLONE / PARTIAL */
    uint8_t clone_tag;      /* Sparse/purgeable tag from first clone */
    uint8_t from_worker;    /* 0 = copied from cache, 1 = scanned live in Step 3 */
    uint8_t pad[5];
} DwCacheSharedRef;

/* Transient side metadata recorded during a scan so DwNode stays 28 bytes. */
typedef struct DwScanCacheRecorder DwScanCacheRecorder;

/* Surviving child directory entry inside a SHALLOW dirty directory. */
typedef struct DwShallowSurvivedChild {
    const char *name;     /* Points into shallow pool owned by DwShallowDirTable */
    uint64_t file_id;     /* Expected inode on disk */
    DwNodeId new_node_id; /* Already-created DwNodeId in the target DwTree */
    uint16_t name_len;
    uint16_t pad;
    DW_ATOMIC_U32 observed; /* Set to 1 by worker when entry is re-observed live */
} DwShallowSurvivedChild;

typedef struct DwShallowDirInfo {
    DwShallowSurvivedChild *children;
    uint32_t child_count;
} DwShallowDirInfo;

typedef struct DwShallowDirTable DwShallowDirTable;

/* Surviving kept shared/partial ref that requires post-worker reconciliation. */
typedef struct DwPromotedRef {
    uint64_t key_lo;
    uint64_t expected_alloc;
    uint64_t expected_logical;
    uint64_t expected_clone_id; /* Expected APFS clone_id if node also belongs to a full clone group */
    DwNodeId new_node_id;
    uint32_t dev_id;
    uint32_t expected_acq_time;
    uint8_t kind;
    uint8_t shrink_validate;   /* Non-zero: shrinking/external hardlink group (verify live stat) */
    uint8_t expect_full_clone; /* Non-zero: node also has a full-clone ref with expected_clone_id */
    uint8_t pad;
} DwPromotedRef;

/* Pre-existing clone/partial member inside a dirty directory from the prior cache. */
typedef struct DwPrevCloneKey {
    uint64_t file_id;
    uint64_t clone_id;
    uint32_t dev_id;
    uint32_t pad;
} DwPrevCloneKey;

typedef struct DwIncrementalState {
    DwShallowDirTable *shallow_table;
    DwPromotedRef *promoted;
    uint32_t promoted_count;
    uint32_t promoted_cap;
    DwPrevCloneKey *prev_dirty_clones;
    uint32_t prev_dirty_clone_count;
    uint32_t prev_dirty_clone_cap;
    uint64_t new_event_id;
    uint64_t base_name_bytes;
    uint8_t fsevents_uuid[16];
    bool has_fsevents_uuid;
    bool used_incremental;
    bool skip_cache_save;
    bool partial_group_touched;
    bool root_identity_changed;
    uint16_t next_gen;
    uint64_t cached_dirs_reused;
    uint64_t dirty_dirs_rescanned;
    uint64_t cached_files_reused;
    uint64_t cached_bytes_reused;
    uint64_t cached_eperm_reused;
    uint64_t cached_dataless_reused;
    uint64_t cached_hardlinks_deduped;
    uint64_t cached_clones_deduped;
    uint64_t cached_hardlink_saved;
    uint64_t cached_clone_saved;
} DwIncrementalState;

/* Thread-safe recorder lifecycle (allocated only when saving/using cache on macOS). */
DwScanCacheRecorder *dw_cache_recorder_create(void);
void dw_cache_recorder_destroy(DwScanCacheRecorder *rec);
bool dw_cache_recorder_has_failed(const DwScanCacheRecorder *rec);
void dw_cache_recorder_mark_failed(DwScanCacheRecorder *rec);
DwError dw_cache_recorder_set_dir_ino(DwScanCacheRecorder *rec,
                                      uint32_t dir_idx,
                                      uint64_t file_id);
DwError dw_cache_recorder_add_batch_meta(DwScanCacheRecorder *rec,
                                         const uint32_t *dir_indices,
                                         const uint64_t *dir_file_ids,
                                         uint32_t dir_count,
                                         const DwCacheSharedRef *shared_refs,
                                         uint32_t shared_count);

/* Shallow skip table lookup (read-only structure, atomic observed mark during workers). */
DwShallowDirInfo *dw_shallow_table_get_mut(DwShallowDirTable *table, uint32_t idx);
bool dw_shallow_match_and_mark_observed(DwShallowDirInfo *info,
                                        const char *name,
                                        size_t name_len,
                                        uint64_t file_id,
                                        DwNodeId *out_new_id);
void dw_shallow_table_destroy(DwShallowDirTable *table);

void dw_incremental_state_destroy(DwIncrementalState *st);

/* Query current macOS FSEvents event ID and volume UUID before scanning starts. */
uint64_t dw_scan_cache_current_event_id(void);
bool dw_scan_cache_volume_uuid(uint64_t root_dev, uint8_t out_uuid[16]);
bool dw_scan_cache_root_matches(const char *physical_root, uint64_t root_dev, uint64_t root_file_id);

/*
 * Resolve the active cache directory path without creating it on disk, and
 * identify DiskWhere's own internal cache artifacts inside that directory so
 * cold and incremental scans exclude them identically (P1-28).
 */
bool dw_scan_cache_resolve_dir_path(const DwScanOptions *opts, char *out_dir, size_t out_cap);
bool dw_scan_cache_is_internal_artifact(const char *name, size_t name_len);

/*
 * Attempt an FSEvents-driven incremental rescan into a freshly reset DwTree.
 * Returns DW_OK with out_state->used_incremental == true on incremental plan,
 * DW_OK with used_incremental == false on fallback/cache miss, or DW_ERR_CANCELLED.
 */
DwError dw_scan_cache_prepare_incremental(const char *logical_root,
                                          const char *physical_root,
                                          const DwScanOptions *opts,
                                          uint64_t root_dev,
                                          uint64_t root_file_id,
                                          const DwVolumeStats *live_volume,
                                          bool live_fda,
                                          bool live_snapshots_probed,
                                          uint32_t live_snapshot_count,
                                          uint64_t live_snapshot_fingerprint,
                                          uint32_t effective_max_depth,
                                          DwTree *tree,
                                          DwWorkQueue *wq,
                                          DW_ATOMIC_U32 *queued_dirs,
                                          DwDedupTable *hardlink_dedup,
                                          DwDedupTable *clone_dedup,
                                          DwScanCacheRecorder *recorder,
                                          const DW_ATOMIC_U32 *cancel_requested,
                                          DwIncrementalState *out_state);

/*
 * Post-worker verification & reconciliation pass for incremental rescans:
 * - Verifies every survived child in shallow_table was re-observed live (no ghosts).
 * - Verifies root (dev, ino) still matches (no root replacement mid-scan).
 * - Detects unreconcilable cross-directory new hardlinks/clones or hardlink size edits.
 * - Refreshes private_size on sole-survivor clones/hardlinks and touched partial clones
 *   using a single O(N + M) sorted merge into DW_SIDE_PRIVATE.
 * Returns DW_OK if reconciled, DW_ERR_CANCELLED if cancelled, or DW_ERR_BUSY when
 * the caller must discard the incremental result and restart with a clean full scan.
 */
DwError dw_scan_cache_reconcile_post_scan(DwTree *tree,
                                          const char *physical_root,
                                          uint64_t root_dev,
                                          uint64_t root_file_id,
                                          bool worker_invalidated,
                                          DwScanCacheRecorder *recorder,
                                          const DwIncrementalState *inc_state,
                                          const DW_ATOMIC_U32 *cancel_requested);

/*
 * Atomically persist the finished DwTree + recorder metadata to the local cache
 * directory as an LZ4-chunked checksummed binary file with flock-serialized LRU
 * eviction. Sorts recorder->shared_refs in place to avoid duplicate peak RAM.
 */
DwError dw_scan_cache_save(const char *logical_root,
                           const char *physical_root,
                           const DwScanOptions *opts,
                           uint64_t root_dev,
                           uint64_t root_file_id,
                           uint64_t fsevents_id,
                           const uint8_t fsevents_uuid[16],
                           bool has_fsevents_uuid,
                           bool snapshots_probed,
                           uint64_t snapshot_fingerprint,
                           uint16_t incremental_gen,
                           uint64_t base_name_bytes,
                           const DwTree *tree,
                           DwScanCacheRecorder *recorder,
                           const DwScanProgress *progress,
                           const DW_ATOMIC_U32 *cancel_requested);

#ifdef __cplusplus
}
#endif

#endif /* DW_SCAN_CACHE_H */
