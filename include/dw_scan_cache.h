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
 * Saved Scans And Incremental Rescans (macOS)
 * ============================================================================
 *
 * A finished scan is saved as compressed tree blocks together with the inode of every
 * folder, a list of the files that share storage, and the FSEvents position before the
 * scan. The next scan of the same folder loads it, lists only the folders that FSEvents
 * reports as changed, and replaces their part of the tree.
 *
 * On Linux and Windows these are stubs and every scan is a full one.
 */

#define DW_SHARED_KIND_HARDLINK 1u
#define DW_SHARED_KIND_CLONE    2u /* Shares all of its blocks */
#define DW_SHARED_KIND_PARTIAL  3u /* A clone that was changed since */

/*
 * A file that shares storage with others. A hard-linked clone has two of these, one right
 * after the other.
 */
typedef struct DwCacheSharedRef {
    uint64_t key;     /* Inode of a hard link, clone ID of the others */
    uint64_t alloc;   /* Physical bytes before deduplication */
    DwNodeId node_id;
    uint16_t nlink;   /* Links of a hard-linked file, in and outside the scanned folder */
    uint8_t kind;     /* DW_SHARED_KIND_*, or 0 once the entry is obsolete */
    uint8_t external; /* Something outside the scanned folder shares it, so it can change unnoticed */
} DwCacheSharedRef;

/* What a scan collects for the saved copy next to the tree. */
typedef struct DwScanCacheRecorder DwScanCacheRecorder;

/* An incremental rescan in progress. */
typedef struct DwRescan DwRescan;

/* A changed folder whose known child folders stay unless they are missing in its new listing. */
typedef struct DwRelist DwRelist;

/* A saved scan only replaces a new one when all of this is the same. */
typedef struct DwScanCacheIdentity {
    const char *logical_root;
    const char *physical_root;
    const DwScanOptions *opts;
    const DwVolumeStats *volume;
    uint64_t root_dev;
    uint64_t root_file_id;
    uint64_t snapshot_fingerprint;
    uint32_t snapshot_count;
    uint8_t fsevents_uuid[16];
    bool has_fsevents_uuid;
    bool fda_granted;
    bool snapshots_probed;
} DwScanCacheIdentity;

/* Totals that are not part of the tree. */
typedef struct DwSharingTotals {
    uint64_t files;
    uint64_t dirs;
    uint64_t hardlinks_deduped;
    uint64_t clones_deduped;
    uint64_t hardlink_saved_bytes;
    uint64_t clone_saved_bytes;
    uint64_t dataless;
    uint64_t denied_dirs;
} DwSharingTotals;

DwScanCacheRecorder *dw_cache_recorder_create(uint64_t root_file_id);
void dw_cache_recorder_destroy(DwScanCacheRecorder *rec);
bool dw_cache_recorder_has_failed(const DwScanCacheRecorder *rec);
void dw_cache_recorder_mark_failed(DwScanCacheRecorder *rec);

/* Thread-safe. The refs of one file must be next to each other. Any error makes the recorder fail. */
DwError dw_cache_recorder_add(DwScanCacheRecorder *rec,
                              const uint32_t *dir_indices,
                              const uint64_t *dir_file_ids,
                              uint32_t dir_count,
                              const DwCacheSharedRef *refs,
                              uint32_t ref_count);

/*
 * After a full scan, mark the files whose partner was not found. clone_dedup must still
 * hold the keys of that scan.
 */
void dw_cache_recorder_mark_external(DwScanCacheRecorder *rec, const DwTree *tree, uint64_t dev, DwDedupTable *clone_dedup);

DwRelist *dw_rescan_relist(DwRescan *rescan, uint32_t idx);

/* The folder could be opened and is still the same one. Without this its old contents go. */
void dw_relist_mark_opened(DwRelist *relist);

/* A child folder in the new listing. Returns true and its node when it is known already. */
bool dw_relist_match(DwRelist *relist, const char *name, size_t name_len, uint64_t file_id, DwNodeId *out_node);

/* FSEvents position from which the next rescan must read, and the ID of that history. */
uint64_t dw_scan_cache_start_event_id(uint64_t root_dev);
bool dw_scan_cache_volume_uuid(uint64_t root_dev, uint8_t out_uuid[16]);
bool dw_scan_cache_root_matches(const char *physical_root, uint64_t root_dev, uint64_t root_file_id);

/*
 * Resolve the cache directory without creating it, and recognize DiskWhere's own files in
 * it, which every scan leaves out.
 */
bool dw_scan_cache_resolve_dir_path(const DwScanOptions *opts, char *out_dir, size_t out_cap);
bool dw_scan_cache_is_internal_artifact(const char *name, size_t name_len);

/*
 * Load the saved scan into tree and queue its changed folders. *out_rescan stays NULL when
 * there is nothing usable; tree and rec then need a reset before a full scan.
 */
DwError dw_rescan_begin(const DwScanCacheIdentity *id,
                        const DwNodeInput *root,
                        DwTree *tree,
                        DwWorkQueue *wq,
                        DW_ATOMIC_U32 *queued_dirs,
                        DwScanCacheRecorder *rec,
                        const DW_ATOMIC_U32 *cancel_requested,
                        DwRescan **out_rescan);

/*
 * After the workers are done, remove what is gone and settle which copy of a shared file
 * counts. meta_changed tells that a folder got new times or flags. Returns DW_ERR_BUSY when
 * only a full scan gives the right totals.
 */
DwError dw_rescan_finish(DwRescan *rescan, bool meta_changed, const DW_ATOMIC_U32 *cancel_requested);

void dw_rescan_totals(const DwTree *tree, DwScanCacheRecorder *rec, DwSharingTotals *out);
uint64_t dw_rescan_reused_dirs(const DwRescan *rescan);
uint64_t dw_rescan_relisted_dirs(const DwRescan *rescan);
void dw_rescan_destroy(DwRescan *rescan);

/*
 * Save a finished scan, replacing the file atomically. rescan is NULL after a full scan,
 * which started at event_id and took full_seconds.
 */
DwError dw_scan_cache_save(const DwScanCacheIdentity *id,
                           uint64_t event_id,
                           double full_seconds,
                           const DwTree *tree,
                           DwScanCacheRecorder *rec,
                           const DwRescan *rescan,
                           const DW_ATOMIC_U32 *cancel_requested);

#ifdef __cplusplus
}
#endif

#endif /* DW_SCAN_CACHE_H */
