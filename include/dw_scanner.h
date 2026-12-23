#ifndef DW_SCANNER_H
#define DW_SCANNER_H

#include "dw_arena.h"
#include "dw_types.h"

#ifndef DW_ATOMIC_U64
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
#define DW_ATOMIC_U64 volatile uint64_t
#define DW_ATOMIC_U32 volatile uint32_t
#define DW_ATOMIC_I32 volatile int32_t
#else
#include <stdatomic.h>
#define DW_ATOMIC_U64 _Atomic uint64_t
#define DW_ATOMIC_U32 _Atomic uint32_t
#define DW_ATOMIC_I32 _Atomic int32_t
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Multi-Threaded Cross-Platform Filesystem Scanner
 * ============================================================================
 *
 * Platform backends:
 * - macOS (src/scanner_darwin.c):
 *     Single-pass getattrlistbulk(2) with 128-256 KB per-worker reusable stack/heap
 *     buffer, FSOPT_ATTR_CMN_EXTENDED with returned field masks (with non-APFS
 *     fallback when VOL_CAP_FMT_CLONE_MAPPING is absent).
 *     Enforces all APFS correctness rules:
 *       1. ATTR_CMN_RETURNED_ATTRS first, ATTR_CMN_ERROR IMMEDIATELY SECOND
 *          before ATTR_CMN_NAME; 4-byte unaligned memcpy reads for all fields.
 *       2. ATTR_DIR_MOUNTSTATUS (DIR_MNTSTATUS_MNTPOINT) + SF_FIRMLINK + dev_id
 *          mount boundary enforcement.
 *       3. Hardlink dedup via (dev_id, file_id) when ATTR_FILE_LINKCOUNT > 1.
 *       4. APFS full CoW clone dedup via (dev_id, clone_id) when
 *          EF_SHARES_ALL_BLOCKS is set; EF_MAY_SHARE_BLOCKS flagged as partial.
 *       5. ATTR_CMNEXT_PRIVATESIZE stored in private_size ONLY (never treemap area).
 *       6. Defensive IOPOL_MATERIALIZE_DATALESS_FILES_OFF + SF_DATALESS zeroing
 *          and never descending dataless bundles/dirs.
 *       7. Time Machine xattr checked on the root and candidate cache folders.
 * - Linux/BSD (src/scanner_posix.c):
 *     Multi-threaded opendir/readdir + fstatat(AT_SYMLINK_NOFOLLOW) with
 *     st_blocks * 512 physical sizing and hardlink dedup.
 * - Windows (src/scanner_win32.c):
 *     Multi-threaded FindFirstFileExW + GetFileInformationByHandleEx /
 *     GetCompressedFileSizeW physical sizing and reparse-point guard.
 */

typedef enum DwScanState {
    DW_SCAN_IDLE       = 0,
    DW_SCAN_RUNNING    = 1,
    DW_SCAN_ROLLING_UP = 2,
    DW_SCAN_DONE       = 3,
    DW_SCAN_CANCELLED  = 4,
    DW_SCAN_ERROR      = 5
} DwScanState;

typedef struct DwScanOptions {
    uint32_t thread_count;     /* 0 = auto (clamped to 8-16 workers) */
    uint32_t max_depth;        /* 0 = default safety limit (256) */
    bool stay_on_filesystem;   /* Default true: stop at mountpoints and firmlinks */
    bool follow_symlinks;      /* Default false: never follow symlinks */
    bool check_cachedir_tag;   /* Default true: detect CACHEDIR.TAG signature */
    bool check_tm_xattr;       /* Default true: detect Time Machine exclusion xattr */
    bool detect_git_markers;   /* Default true: tag DW_FLAG_GIT_REPO / DW_FLAG_GIT_WORKTREE */
    bool query_volume_stats;   /* Default true: populate tree->volume and snapshot count */
    bool use_cache;            /* Default true: reuse local macOS FSEvents scan cache */
    bool save_cache;           /* Default true: persist local scan cache after completion */
    const char *cache_dir;     /* NULL -> default app data cache directory */
} DwScanOptions;

/* Live atomic progress counters updated lock-free by worker threads. */
typedef struct DwScanProgress {
    DW_ATOMIC_U64 files_scanned;
    DW_ATOMIC_U64 dirs_scanned;
    DW_ATOMIC_U64 bytes_scanned;
    DW_ATOMIC_U64 errors_eperm;
    DW_ATOMIC_U64 errors_other;
    DW_ATOMIC_U64 hardlinks_deduped;
    DW_ATOMIC_U64 clones_deduped;
    DW_ATOMIC_U64 dataless_skipped;
    DW_ATOMIC_U64 cached_dirs_reused;
    DW_ATOMIC_U64 dirty_dirs_rescanned;
    DW_ATOMIC_U32 was_incremental;
    DW_ATOMIC_U32 attempt_gen;
    DW_ATOMIC_U32 state;
    DW_ATOMIC_I32 last_error;
} DwScanProgress;

/* Plain non-atomic progress snapshot returned by dw_scan_poll_progress(). */
typedef struct DwScanProgressSnapshot {
    uint64_t files_scanned;
    uint64_t dirs_scanned;
    uint64_t bytes_scanned;
    uint64_t errors_eperm;
    uint64_t errors_other;
    uint64_t hardlinks_deduped;
    uint64_t clones_deduped;
    uint64_t dataless_skipped;
    uint64_t cached_dirs_reused;
    uint64_t dirty_dirs_rescanned;
    double elapsed_seconds;
    uint32_t attempt_gen;
    DwScanState state;
    DwError last_error;
    bool was_incremental;
} DwScanProgressSnapshot;

/* Opaque asynchronous scan session handle. */
typedef struct DwScanner DwScanner;

DwScanOptions dw_scan_options_default(void);

/*
 * Start an asynchronous multi-threaded scan of root_path into tree.
 * Ownership: caller retains ownership of tree and MUST keep it alive until
 * dw_scan_wait() or dw_scan_destroy() completes.
 * Passing opts == NULL uses dw_scan_options_default().
 */
DwError dw_scan_start(const char *root_path,
                      DwTree *tree,
                      const DwScanOptions *opts,
                      DwScanner **out_scanner);

/* Lock-free snapshot of live progress counters for UI or CLI reporting. */
void dw_scan_poll_progress(const DwScanner *scanner,
                           DwScanProgressSnapshot *out_progress);

/*
 * Copy a recently visited folder for display and ask workers for a new sample.
 * Yields "" until the first sample arrives or if the path does not fit in cap.
 */
void dw_scan_current_dir(DwScanner *scanner, char *out_path, size_t cap);

/* Direct read-only pointer to the underlying atomic progress struct. */
const DwScanProgress *dw_scan_progress_raw(const DwScanner *scanner);

/* Request prompt cooperative cancellation of an in-flight scan. */
void dw_scan_cancel(DwScanner *scanner);

/*
 * Block until all scanner worker threads finish and (unless cancelled/failed)
 * dw_tree_rollup() completes on the target DwTree.
 * Safe to call multiple times; caller still calls dw_scan_destroy() to free handle.
 */
DwError dw_scan_wait(DwScanner *scanner);

/* Waits if still running and frees all resources owned by scanner. */
void dw_scan_destroy(DwScanner *scanner);

/* Convenience synchronous scan: start -> wait -> optional progress copy -> destroy. */
DwError dw_scan_sync(const char *root_path,
                     DwTree *tree,
                     const DwScanOptions *opts,
                     DwScanProgressSnapshot *out_progress);

/*
 * Iterative (non-recursive) post-order rollup pass over tree.
 * Fills in every DwDirStats (bytes, age windows, counts, dominant file kind),
 * updates tree->volume.scanned_alloc_bytes / scanned_private_bytes /
 * hidden_unaccounted_bytes, and sorts each directory's child list by physical
 * bytes, largest first. Scratch space scales with depth and the widest child list.
 *
 * Also usable standalone after importing an ncdu JSON tree.
 */
DwError dw_tree_rollup(DwTree *tree);

#ifdef __cplusplus
}
#endif

#endif /* DW_SCANNER_H */
