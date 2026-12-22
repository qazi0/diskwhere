#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_WIN32)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "dw_scanner.h"
#include "dw_platform.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#include <sys/stat.h>
#endif

/* ============================================================================
 * Atomic Helpers (C17 stdatomic with MSVC fallback)
 * ============================================================================ */

#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)

static inline uint64_t dw_atomic_load_u64(const DW_ATOMIC_U64 *p, int order) {
    (void)order;
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0);
}

static inline void dw_atomic_store_u64(DW_ATOMIC_U64 *p, uint64_t v, int order) {
    (void)order;
    (void)InterlockedExchange64((volatile LONG64 *)p, (LONG64)v);
}

static inline uint32_t dw_atomic_load_u32(const DW_ATOMIC_U32 *p, int order) {
    (void)order;
    return (uint32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
}

static inline void dw_atomic_store_u32(DW_ATOMIC_U32 *p, uint32_t v, int order) {
    (void)order;
    (void)InterlockedExchange((volatile LONG *)p, (LONG)v);
}

static inline void dw_atomic_sub_u32(DW_ATOMIC_U32 *p, uint32_t delta, int order) {
    (void)order;
    (void)InterlockedExchangeAdd((volatile LONG *)p, -(LONG)delta);
}

static inline int32_t dw_atomic_load_i32(const DW_ATOMIC_I32 *p, int order) {
    (void)order;
    return (int32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
}

static inline void dw_atomic_store_i32(DW_ATOMIC_I32 *p, int32_t v, int order) {
    (void)order;
    (void)InterlockedExchange((volatile LONG *)p, (LONG)v);
}

#define DW_MO_RELAXED 0
#define DW_MO_ACQUIRE 1
#define DW_MO_RELEASE 2

#else

static inline uint64_t dw_atomic_load_u64(const DW_ATOMIC_U64 *p, memory_order order) {
    return atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)p, order);
}

static inline void dw_atomic_store_u64(DW_ATOMIC_U64 *p, uint64_t v, memory_order order) {
    atomic_store_explicit(p, v, order);
}

static inline uint32_t dw_atomic_load_u32(const DW_ATOMIC_U32 *p, memory_order order) {
    return atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)p, order);
}

static inline void dw_atomic_store_u32(DW_ATOMIC_U32 *p, uint32_t v, memory_order order) {
    atomic_store_explicit(p, v, order);
}

static inline void dw_atomic_sub_u32(DW_ATOMIC_U32 *p, uint32_t delta, memory_order order) {
    (void)atomic_fetch_sub_explicit(p, delta, order);
}

static inline int32_t dw_atomic_load_i32(const DW_ATOMIC_I32 *p, memory_order order) {
    return atomic_load_explicit((DW_ATOMIC_I32 *)(uintptr_t)p, order);
}

static inline void dw_atomic_store_i32(DW_ATOMIC_I32 *p, int32_t v, memory_order order) {
    atomic_store_explicit(p, v, order);
}

#define DW_MO_RELAXED memory_order_relaxed
#define DW_MO_ACQUIRE memory_order_acquire
#define DW_MO_RELEASE memory_order_release

#endif

/* ============================================================================
 * Platform Thread & Mutex Wrappers
 * ============================================================================ */

#if defined(_WIN32)

typedef HANDLE dw_os_thread_t;
typedef CRITICAL_SECTION dw_os_mutex_t;

typedef struct DwWinThreadStart {
    void (*fn)(void *);
    void *arg;
} DwWinThreadStart;

static unsigned __stdcall dw_win_thread_trampoline(void *raw) {
    DwWinThreadStart *start = (DwWinThreadStart *)raw;
    void (*fn)(void *) = start->fn;
    void *arg = start->arg;
    free(start);
    fn(arg);
    return 0u;
}

static bool dw_os_thread_create(dw_os_thread_t *out_th, void (*fn)(void *), void *arg) {
    DwWinThreadStart *start = (DwWinThreadStart *)malloc(sizeof(*start));
    if (start == NULL) {
        return false;
    }
    start->fn = fn;
    start->arg = arg;
    uintptr_t h = _beginthreadex(NULL, 0u, dw_win_thread_trampoline, start, 0u, NULL);
    if (h == 0u) {
        free(start);
        return false;
    }
    *out_th = (HANDLE)h;
    return true;
}

static void dw_os_thread_join(dw_os_thread_t th) {
    (void)WaitForSingleObject(th, INFINITE);
    (void)CloseHandle(th);
}

static bool dw_os_mutex_init(dw_os_mutex_t *m) {
    InitializeCriticalSection(m);
    return true;
}

static void dw_os_mutex_destroy(dw_os_mutex_t *m) {
    DeleteCriticalSection(m);
}

static void dw_os_mutex_lock(dw_os_mutex_t *m) {
    EnterCriticalSection(m);
}

static void dw_os_mutex_unlock(dw_os_mutex_t *m) {
    LeaveCriticalSection(m);
}

#else

typedef pthread_t dw_os_thread_t;
typedef pthread_mutex_t dw_os_mutex_t;

typedef struct DwPosixThreadStart {
    void (*fn)(void *);
    void *arg;
} DwPosixThreadStart;

static void *dw_posix_thread_trampoline(void *raw) {
    DwPosixThreadStart *start = (DwPosixThreadStart *)raw;
    void (*fn)(void *) = start->fn;
    void *arg = start->arg;
    free(start);
    fn(arg);
    return NULL;
}

static bool dw_os_thread_create(dw_os_thread_t *out_th, void (*fn)(void *), void *arg) {
    DwPosixThreadStart *start = (DwPosixThreadStart *)malloc(sizeof(*start));
    if (start == NULL) {
        return false;
    }
    start->fn = fn;
    start->arg = arg;
    if (pthread_create(out_th, NULL, dw_posix_thread_trampoline, start) != 0) {
        free(start);
        return false;
    }
    return true;
}

static void dw_os_thread_join(dw_os_thread_t th) {
    (void)pthread_join(th, NULL);
}

static bool dw_os_mutex_init(dw_os_mutex_t *m) {
    return pthread_mutex_init(m, NULL) == 0;
}

static void dw_os_mutex_destroy(dw_os_mutex_t *m) {
    (void)pthread_mutex_destroy(m);
}

static void dw_os_mutex_lock(dw_os_mutex_t *m) {
    (void)pthread_mutex_lock(m);
}

static void dw_os_mutex_unlock(dw_os_mutex_t *m) {
    (void)pthread_mutex_unlock(m);
}

#endif

/* ============================================================================
 * Package-Internal Scanner Backend Contract (matches scanner_*.c)
 * ============================================================================ */

typedef struct DwScannerBackendState {
    uint64_t root_dev;
    DW_ATOMIC_U32 use_cmnext;
    DW_ATOMIC_U32 queued_dirs;
    uint32_t worker_count;
    uint32_t nofile_cur;
    bool supports_clone_mapping;
    bool is_apfs;
    bool is_volume_root_scan;
    bool has_snapshots;
    bool snapshots_probed;
} DwScannerBackendState;

typedef struct DwScannerWorkerCtx {
    DwTree *tree;
    DwWorkQueue *wq;
    DwDedupTable *hardlink_dedup;
    DwDedupTable *clone_dedup;
    DwScanProgress *progress;
    const DwScanOptions *opts;
    DwScannerBackendState *backend;
    DW_ATOMIC_U64 *clone_dedup_saved_bytes;
    DW_ATOMIC_U64 *hardlink_dedup_saved_bytes;
    DW_ATOMIC_U32 *fatal_error;
    uint32_t effective_max_depth;
} DwScannerWorkerCtx;

typedef struct DwScannerWorkerScratch DwScannerWorkerScratch;

DwError dw_scanner_backend_init(const char *root_path,
                                const DwScanOptions *opts,
                                DwScannerBackendState *out_backend,
                                DwVolumeStats *out_volume,
                                int64_t *out_root_birthtime,
                                int64_t *out_root_mtime,
                                uint32_t *out_root_flags);

DwScannerWorkerScratch *dw_scanner_backend_scratch_create(void);
void dw_scanner_backend_scratch_destroy(DwScannerWorkerScratch *scratch);

DwError dw_scanner_backend_scan_dir(DwScannerWorkerCtx *ctx,
                                    DwScannerWorkerScratch *scratch,
                                    const DwWorkItem *item);

/* ============================================================================
 * DwScanner Session State
 * ============================================================================ */

struct DwScanner {
    DwTree *tree;
    DwScanOptions opts;
    DwWorkQueue *wq;
    DwDedupTable *hardlink_dedup;
    DwDedupTable *clone_dedup;

    DwScanProgress progress;
    DW_ATOMIC_U64 clone_dedup_saved_bytes;
    DW_ATOMIC_U64 hardlink_dedup_saved_bytes;
    DW_ATOMIC_U32 fatal_error;
    DW_ATOMIC_U32 cancel_requested;

    DwScannerBackendState backend;
    DwVolumeStats initial_volume;
    DwScannerWorkerCtx worker_ctx;

    uint32_t worker_count;
    double start_time;
    double end_time;

    dw_os_thread_t coordinator_thread;
    bool coordinator_started;

    dw_os_mutex_t wait_lock;
    bool wait_lock_inited;
    bool joined;

    /* Current folder sample: a worker fills it only after a reader asks. */
    dw_os_mutex_t path_lock;
    bool path_lock_inited;
    DW_ATOMIC_U32 path_wanted;
    size_t path_strip_len; /* Physical prefix hidden from displayed paths */
    char current_dir[DW_PATH_MAX];
};

/* ============================================================================
 * Default Options & Thread Count Sizing
 * ============================================================================ */

DwScanOptions dw_scan_options_default(void) {
    DwScanOptions opts;
    opts.thread_count = 0u;
    opts.max_depth = 0u;
    opts.stay_on_filesystem = true;
    opts.follow_symlinks = false;
    opts.check_cachedir_tag = true;
    opts.check_tm_xattr = true;
    opts.detect_git_markers = true;
    opts.query_volume_stats = true;
    return opts;
}

static uint32_t dw_choose_worker_count(uint32_t requested) {
    if (requested > 0u) {
        return (requested > 64u) ? 64u : requested;
    }

    /*
     * Auto-thread sizing: clamp(hw.ncpu, 8, 16) so hybrid Apple Silicon
     * (e.g. 6P + 12E M5 Pro = 18 CPUs -> 16 workers) overlaps cold NVMe
     * metadata I/O across P+E cores without runaway XNU VFS lock thrashing.
     */
    uint32_t cpus = dw_platform_cpu_count();
    if (cpus < 8u) {
        return 8u;
    }
    if (cpus > 16u) {
        return 16u;
    }
    return cpus;
}

/* Retain the logical root for Data volume scans. */
static const char *dw_resolve_physical_root(char *logical_root) {
#if defined(__APPLE__)
    static const char k_data[] = "/System/Volumes/Data";
    if (strcmp(logical_root, "/") == 0 || strcmp(logical_root, k_data) == 0) {
        struct stat root_st;
        struct stat data_st;
        if (stat("/", &root_st) == 0 && stat(k_data, &data_st) == 0 &&
            S_ISDIR(data_st.st_mode) &&
            (root_st.st_dev != data_st.st_dev || root_st.st_ino != data_st.st_ino)) {
            logical_root[0] = '/';
            logical_root[1] = '\0';
            return k_data;
        }
    }
#endif
    return logical_root;
}

/* ============================================================================
 * Worker & Coordinator Thread Entry Points
 * ============================================================================ */

static void dw_publish_current_dir(DwScanner *scanner, const char *path) {
    if (path == NULL ||
        dw_atomic_load_u32(&scanner->path_wanted, DW_MO_RELAXED) == 0u) {
        return;
    }
    size_t len = strlen(path);
    const char *shown = path;
    if (scanner->path_strip_len > 0u && len >= scanner->path_strip_len) {
        shown = path + scanner->path_strip_len;
        len -= scanner->path_strip_len;
    }
    if (len == 0u) {
        shown = "/";
        len = 1u;
    }
    if (len >= sizeof(scanner->current_dir)) {
        return;
    }
    dw_os_mutex_lock(&scanner->path_lock);
    memcpy(scanner->current_dir, shown, len);
    scanner->current_dir[len] = '\0';
    dw_os_mutex_unlock(&scanner->path_lock);
    dw_atomic_store_u32(&scanner->path_wanted, 0u, DW_MO_RELAXED);
}

static void dw_worker_thread_main(void *raw) {
    DwScanner *scanner = (DwScanner *)raw;
    DwScannerWorkerScratch *scratch = dw_scanner_backend_scratch_create();
    if (scratch == NULL) {
        dw_atomic_store_u32(&scanner->fatal_error, (uint32_t)DW_ERR_OOM, DW_MO_RELEASE);
        dw_wq_cancel(scanner->wq);
        return;
    }

    DwWorkItem item;
    while (dw_wq_pop(scanner->wq, &item)) {
        dw_atomic_sub_u32(&scanner->backend.queued_dirs, 1u, DW_MO_RELAXED);
        if (!dw_wq_is_cancelled(scanner->wq)) {
            dw_publish_current_dir(scanner, item.path);
            DwError err = dw_scanner_backend_scan_dir(&scanner->worker_ctx, scratch, &item);
            if (err != DW_OK && err != DW_ERR_CANCELLED) {
                uint32_t prev = dw_atomic_load_u32(&scanner->fatal_error, DW_MO_RELAXED);
                if (prev == (uint32_t)DW_OK) {
                    dw_atomic_store_u32(&scanner->fatal_error, (uint32_t)err, DW_MO_RELEASE);
                }
                dw_wq_cancel(scanner->wq);
            }
        }
        dw_wq_item_free(&item);
        dw_wq_task_done(scanner->wq);
    }

    dw_scanner_backend_scratch_destroy(scratch);
}

static void dw_coordinator_thread_main(void *raw) {
    DwScanner *scanner = (DwScanner *)raw;
    uint32_t nworkers = scanner->worker_count;

    dw_os_thread_t *workers = (dw_os_thread_t *)calloc((size_t)nworkers, sizeof(*workers));
    uint32_t spawned = 0u;
    if (workers != NULL) {
        for (uint32_t i = 0u; i < nworkers; i++) {
            if (dw_os_thread_create(&workers[spawned], dw_worker_thread_main, scanner)) {
                spawned++;
            }
        }
    }

    /* Fallback: if thread creation failed for all workers, execute inline. */
    if (spawned == 0u) {
        dw_worker_thread_main(scanner);
    }

    /*
     * Query slower volume telemetry (FDA probe, plus APFS snapshots via diskutil
     * only if the backend did not already probe snapshots fast via syscall)
     * concurrently while workers are traversing the filesystem.
     */
    bool fda_ok = true;
    uint32_t snap_count = scanner->initial_volume.snapshot_count;
    if (scanner->opts.query_volume_stats &&
        dw_atomic_load_u32(&scanner->cancel_requested, DW_MO_ACQUIRE) == 0u) {
        fda_ok = dw_platform_check_fda();
        if (!scanner->backend.snapshots_probed &&
            scanner->initial_volume.is_apfs &&
            scanner->initial_volume.mount_point[0] != '\0') {
            DwApfsSnapshotInfo *snaps = NULL;
            uint32_t count = 0u;
            if (dw_platform_list_apfs_snapshots(scanner->initial_volume.mount_point,
                                                &snaps,
                                                &count) == DW_OK) {
                snap_count = count;
                free(snaps);
            }
        }
    }

    for (uint32_t i = 0u; i < spawned; i++) {
        dw_os_thread_join(workers[i]);
    }
    free(workers);

    /*
     * No worker is left. Drop everything only the scan needed before the rollup and
     * the analysis allocate anything, so none of it adds to the peak.
     */
    scanner->worker_ctx.hardlink_dedup = NULL;
    scanner->worker_ctx.clone_dedup = NULL;
    dw_dedup_destroy(scanner->hardlink_dedup);
    dw_dedup_destroy(scanner->clone_dedup);
    scanner->hardlink_dedup = NULL;
    scanner->clone_dedup = NULL;
    dw_tree_lock(scanner->tree);
    dw_tree_shrink_to_fit(scanner->tree);
    dw_tree_unlock(scanner->tree);
    dw_platform_release_free_memory();

    /* Determine the final outcome. */
    DwError fatal = (DwError)dw_atomic_load_u32(&scanner->fatal_error, DW_MO_ACQUIRE);
    bool cancelled = (dw_atomic_load_u32(&scanner->cancel_requested, DW_MO_ACQUIRE) != 0u) ||
                     (fatal == DW_OK && dw_wq_is_cancelled(scanner->wq));

    /* Populate volume telemetry gathered during scan before rollup. */
    uint64_t eperm_cnt = dw_atomic_load_u64(&scanner->progress.errors_eperm, DW_MO_RELAXED);
    uint64_t clone_saved = dw_atomic_load_u64(&scanner->clone_dedup_saved_bytes, DW_MO_RELAXED);
    uint64_t hardlink_saved = dw_atomic_load_u64(&scanner->hardlink_dedup_saved_bytes, DW_MO_RELAXED);

    dw_tree_lock(scanner->tree);
    scanner->tree->volume = scanner->initial_volume;
    scanner->tree->volume.fda_granted = fda_ok;
    scanner->tree->volume.snapshot_count = snap_count;
    scanner->tree->volume.eperm_dir_count =
        (eperm_cnt > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)eperm_cnt;
    scanner->tree->volume.clone_dedup_saved_bytes = clone_saved;
    scanner->tree->volume.hardlink_dedup_saved_bytes = hardlink_saved;
    dw_tree_unlock(scanner->tree);

    DwScanState final_state = DW_SCAN_DONE;
    DwError final_err = DW_OK;

    if (fatal != DW_OK) {
        final_state = DW_SCAN_ERROR;
        final_err = fatal;
    } else if (cancelled) {
        final_state = DW_SCAN_CANCELLED;
        final_err = DW_ERR_CANCELLED;
    } else {
        dw_atomic_store_u32(&scanner->progress.state, (uint32_t)DW_SCAN_ROLLING_UP, DW_MO_RELEASE);

        /* Hold tree lock across rollup so concurrent UI polling stays TSan-clean. */
        dw_tree_lock(scanner->tree);
        DwError rollup_err = dw_tree_rollup(scanner->tree);
        dw_tree_unlock(scanner->tree);

        if (rollup_err != DW_OK) {
            final_state = DW_SCAN_ERROR;
            final_err = rollup_err;
        }
    }

    scanner->end_time = dw_platform_monotonic_seconds();
    dw_atomic_store_i32(&scanner->progress.last_error, (int32_t)final_err, DW_MO_RELAXED);
    dw_atomic_store_u32(&scanner->progress.state, (uint32_t)final_state, DW_MO_RELEASE);
}

/* ============================================================================
 * Public Scanner Orchestration API
 * ============================================================================ */

DwError dw_scan_start(const char *root_path,
                      DwTree *tree,
                      const DwScanOptions *opts,
                      DwScanner **out_scanner) {
    if (root_path == NULL || root_path[0] == '\0' || tree == NULL || out_scanner == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    *out_scanner = NULL;

    char clean_root[DW_PATH_MAX];
    DwError resolve_err = dw_platform_canonical_path(root_path, clean_root, sizeof(clean_root));
    if (resolve_err != DW_OK) {
        return resolve_err;
    }
    const char *physical_root = dw_resolve_physical_root(clean_root);

    DwScanOptions eff_opts = (opts != NULL) ? *opts : dw_scan_options_default();

    DwScanner *scanner = (DwScanner *)calloc(1u, sizeof(*scanner));
    if (scanner == NULL) {
        return DW_ERR_OOM;
    }
    scanner->tree = tree;
    scanner->opts = eff_opts;
    scanner->worker_count = dw_choose_worker_count(eff_opts.thread_count);

    int64_t root_bt = 0;
    int64_t root_mt = 0;
    uint32_t root_flags = DW_FLAG_DIR;

    DwError err = dw_scanner_backend_init(physical_root,
                                          &scanner->opts,
                                          &scanner->backend,
                                          &scanner->initial_volume,
                                          &root_bt,
                                          &root_mt,
                                          &root_flags);
    if (err != DW_OK) {
        free(scanner);
        return err;
    }

    err = dw_tree_reset(tree, clean_root);
    if (err != DW_OK) {
        free(scanner);
        return err;
    }

    DwNodeInput root;
    memset(&root, 0, sizeof(root));
    root.flags = root_flags | DW_FLAG_DIR;
    root.birthtime = root_bt;
    root.mtime = root_mt;
    err = dw_tree_set_root(tree, &root);
    if (err != DW_OK) {
        free(scanner);
        return err;
    }
    dw_tree_lock(tree);
    tree->volume = scanner->initial_volume;
    dw_tree_unlock(tree);

    scanner->wq = dw_wq_create(1024u);
    scanner->hardlink_dedup = dw_dedup_create(64u, 32u);
    scanner->clone_dedup = dw_dedup_create(64u, 32u);
    if (scanner->wq == NULL || scanner->hardlink_dedup == NULL || scanner->clone_dedup == NULL) {
        dw_wq_destroy(scanner->wq);
        dw_dedup_destroy(scanner->hardlink_dedup);
        dw_dedup_destroy(scanner->clone_dedup);
        free(scanner);
        return DW_ERR_OOM;
    }

    if (!dw_os_mutex_init(&scanner->wait_lock)) {
        dw_wq_destroy(scanner->wq);
        dw_dedup_destroy(scanner->hardlink_dedup);
        dw_dedup_destroy(scanner->clone_dedup);
        free(scanner);
        return DW_ERR_IO;
    }
    scanner->wait_lock_inited = true;

    if (!dw_os_mutex_init(&scanner->path_lock)) {
        dw_os_mutex_destroy(&scanner->wait_lock);
        dw_wq_destroy(scanner->wq);
        dw_dedup_destroy(scanner->hardlink_dedup);
        dw_dedup_destroy(scanner->clone_dedup);
        free(scanner);
        return DW_ERR_IO;
    }
    scanner->path_lock_inited = true;
    scanner->path_strip_len = (physical_root != clean_root) ? strlen(physical_root) : 0u;
    dw_atomic_store_u32(&scanner->path_wanted, 1u, DW_MO_RELAXED);

    /* Initialize atomic progress and counters before spawning threads. */
    dw_atomic_store_u64(&scanner->progress.files_scanned, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.dirs_scanned, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.bytes_scanned, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.errors_eperm, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.errors_other, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.hardlinks_deduped, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.clones_deduped, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->progress.dataless_skipped, 0u, DW_MO_RELAXED);
    dw_atomic_store_i32(&scanner->progress.last_error, (int32_t)DW_OK, DW_MO_RELAXED);
    dw_atomic_store_u32(&scanner->progress.state, (uint32_t)DW_SCAN_RUNNING, DW_MO_RELEASE);

    dw_atomic_store_u64(&scanner->clone_dedup_saved_bytes, 0u, DW_MO_RELAXED);
    dw_atomic_store_u64(&scanner->hardlink_dedup_saved_bytes, 0u, DW_MO_RELAXED);
    dw_atomic_store_u32(&scanner->fatal_error, (uint32_t)DW_OK, DW_MO_RELAXED);
    dw_atomic_store_u32(&scanner->cancel_requested, 0u, DW_MO_RELAXED);

    uint32_t eff_depth = (eff_opts.max_depth == 0u) ? 256u : eff_opts.max_depth;
    if (eff_depth > (uint32_t)UINT16_MAX - 1u) {
        eff_depth = (uint32_t)UINT16_MAX - 1u;
    }

    scanner->worker_ctx.tree = tree;
    scanner->worker_ctx.wq = scanner->wq;
    scanner->worker_ctx.hardlink_dedup = scanner->hardlink_dedup;
    scanner->worker_ctx.clone_dedup = scanner->clone_dedup;
    scanner->worker_ctx.progress = &scanner->progress;
    scanner->worker_ctx.opts = &scanner->opts;
    scanner->worker_ctx.backend = &scanner->backend;
    scanner->worker_ctx.clone_dedup_saved_bytes = &scanner->clone_dedup_saved_bytes;
    scanner->worker_ctx.hardlink_dedup_saved_bytes = &scanner->hardlink_dedup_saved_bytes;
    scanner->worker_ctx.fatal_error = &scanner->fatal_error;
    scanner->worker_ctx.effective_max_depth = eff_depth;

    scanner->backend.worker_count = scanner->worker_count;
    dw_atomic_store_u32(&scanner->backend.queued_dirs, 1u, DW_MO_RELAXED);

    err = dw_wq_push(scanner->wq, 0u, 0u, physical_root);
    if (err != DW_OK) {
        dw_atomic_store_u32(&scanner->backend.queued_dirs, 0u, DW_MO_RELAXED);
        dw_os_mutex_destroy(&scanner->path_lock);
        dw_os_mutex_destroy(&scanner->wait_lock);
        dw_wq_destroy(scanner->wq);
        dw_dedup_destroy(scanner->hardlink_dedup);
        dw_dedup_destroy(scanner->clone_dedup);
        free(scanner);
        return err;
    }

    scanner->start_time = dw_platform_monotonic_seconds();
    scanner->end_time = scanner->start_time;

    if (!dw_os_thread_create(&scanner->coordinator_thread, dw_coordinator_thread_main, scanner)) {
        dw_os_mutex_destroy(&scanner->path_lock);
        dw_os_mutex_destroy(&scanner->wait_lock);
        dw_wq_destroy(scanner->wq);
        dw_dedup_destroy(scanner->hardlink_dedup);
        dw_dedup_destroy(scanner->clone_dedup);
        free(scanner);
        return DW_ERR_IO;
    }
    scanner->coordinator_started = true;

    *out_scanner = scanner;
    return DW_OK;
}

void dw_scan_poll_progress(const DwScanner *scanner,
                           DwScanProgressSnapshot *out_progress) {
    if (out_progress == NULL) {
        return;
    }
    memset(out_progress, 0, sizeof(*out_progress));
    if (scanner == NULL) {
        out_progress->state = DW_SCAN_IDLE;
        out_progress->last_error = DW_OK;
        return;
    }

    /* Acquire state first to synchronize with coordinator end_time and last_error. */
    DwScanState st = (DwScanState)dw_atomic_load_u32(&scanner->progress.state, DW_MO_ACQUIRE);
    out_progress->state = st;
    out_progress->last_error =
        (DwError)dw_atomic_load_i32(&scanner->progress.last_error, DW_MO_RELAXED);
    out_progress->files_scanned =
        dw_atomic_load_u64(&scanner->progress.files_scanned, DW_MO_RELAXED);
    out_progress->dirs_scanned =
        dw_atomic_load_u64(&scanner->progress.dirs_scanned, DW_MO_RELAXED);
    out_progress->bytes_scanned =
        dw_atomic_load_u64(&scanner->progress.bytes_scanned, DW_MO_RELAXED);
    out_progress->errors_eperm =
        dw_atomic_load_u64(&scanner->progress.errors_eperm, DW_MO_RELAXED);
    out_progress->errors_other =
        dw_atomic_load_u64(&scanner->progress.errors_other, DW_MO_RELAXED);
    out_progress->hardlinks_deduped =
        dw_atomic_load_u64(&scanner->progress.hardlinks_deduped, DW_MO_RELAXED);
    out_progress->clones_deduped =
        dw_atomic_load_u64(&scanner->progress.clones_deduped, DW_MO_RELAXED);
    out_progress->dataless_skipped =
        dw_atomic_load_u64(&scanner->progress.dataless_skipped, DW_MO_RELAXED);

    double now_sec = (st == DW_SCAN_DONE || st == DW_SCAN_CANCELLED || st == DW_SCAN_ERROR)
                         ? scanner->end_time
                         : dw_platform_monotonic_seconds();
    double elapsed = now_sec - scanner->start_time;
    out_progress->elapsed_seconds = (elapsed > 0.0) ? elapsed : 0.0;
}

void dw_scan_current_dir(DwScanner *scanner, char *out_path, size_t cap) {
    if (out_path == NULL || cap == 0u) {
        return;
    }
    out_path[0] = '\0';
    if (scanner == NULL || !scanner->path_lock_inited) {
        return;
    }
    dw_os_mutex_lock(&scanner->path_lock);
    size_t len = strlen(scanner->current_dir);
    if (len < cap) {
        memcpy(out_path, scanner->current_dir, len + 1u);
    }
    dw_os_mutex_unlock(&scanner->path_lock);
    dw_atomic_store_u32(&scanner->path_wanted, 1u, DW_MO_RELAXED);
}

const DwScanProgress *dw_scan_progress_raw(const DwScanner *scanner) {
    if (scanner == NULL) {
        return NULL;
    }
    return &scanner->progress;
}

void dw_scan_cancel(DwScanner *scanner) {
    if (scanner == NULL) {
        return;
    }
    dw_atomic_store_u32(&scanner->cancel_requested, 1u, DW_MO_RELEASE);
    if (scanner->wq != NULL) {
        dw_wq_cancel(scanner->wq);
    }
}

DwError dw_scan_wait(DwScanner *scanner) {
    if (scanner == NULL) {
        return DW_ERR_INVALID_ARG;
    }

    dw_os_mutex_lock(&scanner->wait_lock);
    if (scanner->coordinator_started && !scanner->joined) {
        dw_os_thread_join(scanner->coordinator_thread);
        scanner->joined = true;
    }
    dw_os_mutex_unlock(&scanner->wait_lock);

    DwScanState st = (DwScanState)dw_atomic_load_u32(&scanner->progress.state, DW_MO_ACQUIRE);
    if (st == DW_SCAN_DONE) {
        return DW_OK;
    }
    if (st == DW_SCAN_CANCELLED) {
        return DW_ERR_CANCELLED;
    }
    DwError err = (DwError)dw_atomic_load_i32(&scanner->progress.last_error, DW_MO_RELAXED);
    return (err != DW_OK) ? err : DW_ERR_IO;
}

void dw_scan_destroy(DwScanner *scanner) {
    if (scanner == NULL) {
        return;
    }
    (void)dw_scan_wait(scanner);
    dw_wq_destroy(scanner->wq);
    dw_dedup_destroy(scanner->hardlink_dedup);
    dw_dedup_destroy(scanner->clone_dedup);
    if (scanner->path_lock_inited) {
        dw_os_mutex_destroy(&scanner->path_lock);
    }
    if (scanner->wait_lock_inited) {
        dw_os_mutex_destroy(&scanner->wait_lock);
    }
    free(scanner);
}

DwError dw_scan_sync(const char *root_path,
                     DwTree *tree,
                     const DwScanOptions *opts,
                     DwScanProgressSnapshot *out_progress) {
    DwScanner *scanner = NULL;
    DwError err = dw_scan_start(root_path, tree, opts, &scanner);
    if (err != DW_OK) {
        if (out_progress != NULL) {
            memset(out_progress, 0, sizeof(*out_progress));
            out_progress->state = DW_SCAN_ERROR;
            out_progress->last_error = err;
        }
        return err;
    }
    DwError wait_err = dw_scan_wait(scanner);
    if (out_progress != NULL) {
        dw_scan_poll_progress(scanner, out_progress);
    }
    dw_scan_destroy(scanner);
    return wait_err;
}

/* ============================================================================
 * Rollup: Subtree Totals, Dominant File Kinds, And Child Order
 * ============================================================================
 *
 * A post-order walk with one frame per open folder. Working memory depends on the
 * depth of the tree and its largest folder, never on the number of nodes.
 */

typedef struct DwRollupFrame {
    DwDirStats sum;  /* Totals of the children visited so far */
    uint64_t type_alloc[DW_FTYPE_COUNT];
    uint64_t type_logical[DW_FTYPE_COUNT];
    double age_bytes;     /* Sum of bytes * age over all files */
    double aged_bytes;    /* Sum of bytes behind age_bytes */
    DwNodeId dir;
    DwNodeId next;        /* Next child to visit */
    uint32_t child_count;
    uint8_t bundle_type;  /* Kind of the closest enclosing bundle (.app and others) */
} DwRollupFrame;

typedef struct DwSortChild {
    uint64_t alloc;
    DwNodeId id;
} DwSortChild;

/* True if a belongs before b: larger physical size first, then logical size, then lower ID. */
static bool dw_child_comes_before(const DwTree *tree, const DwSortChild *a, const DwSortChild *b) {
    if (a->alloc != b->alloc) {
        return a->alloc > b->alloc;
    }
    uint64_t la = dw_tree_subtree_logical(tree, a->id);
    uint64_t lb = dw_tree_subtree_logical(tree, b->id);
    return (la != lb) ? la > lb : a->id < b->id;
}

/* Move arr[root] down until no child in arr[0..n) should come after it. */
static void dw_sort_sift(const DwTree *tree, DwSortChild *arr, size_t root, size_t n) {
    const DwSortChild item = arr[root];
    for (size_t child = root * 2u + 1u; child < n; child = root * 2u + 1u) {
        if (child + 1u < n && dw_child_comes_before(tree, &arr[child], &arr[child + 1u])) {
            child++;
        }
        if (!dw_child_comes_before(tree, &item, &arr[child])) {
            break;
        }
        arr[root] = arr[child];
        root = child;
    }
    arr[root] = item;
}

/* In-place sort: insertion sort for small folders, heapsort otherwise. */
static void dw_sort_children(const DwTree *tree, DwSortChild *arr, size_t n) {
    if (n <= 32u) {
        for (size_t i = 1u; i < n; i++) {
            const DwSortChild key = arr[i];
            size_t j = i;
            while (j > 0u && dw_child_comes_before(tree, &key, &arr[j - 1u])) {
                arr[j] = arr[j - 1u];
                j--;
            }
            arr[j] = key;
        }
        return;
    }
    for (size_t start = n / 2u; start-- > 0u;) {
        dw_sort_sift(tree, arr, start, n);
    }
    for (size_t end = n - 1u; end > 0u; end--) {
        const DwSortChild last = arr[end];
        arr[end] = arr[0];
        arr[0] = last;
        dw_sort_sift(tree, arr, 0u, end);
    }
}

static DwNode *dw_rollup_node(DwTree *tree, DwNodeId id) {
    return &tree->node_blocks[id >> DW_NODE_BLOCK_SHIFT][id & (DW_NODE_BLOCK_LEN - 1u)];
}

static DwDirStats *dw_rollup_dir(DwTree *tree, DwNodeId id) {
    uint32_t idx = dw_tree_dir_index(tree, id);
    return &tree->dir_blocks[idx >> DW_DIR_BLOCK_SHIFT][idx & (DW_DIR_BLOCK_LEN - 1u)];
}

/* Order the children of a finished folder by size. */
static DwError dw_rollup_sort(DwTree *tree, DwDirStats *dir, uint32_t n, DwSortChild **buf, size_t *cap) {
    if (n < 2u) {
        return DW_OK;
    }
    if (n > *cap) {
        size_t new_cap = (*cap == 0u) ? 1024u : *cap;
        while (new_cap < n) {
            new_cap *= 2u;
        }
        DwSortChild *grown = (DwSortChild *)realloc(*buf, new_cap * sizeof(*grown));
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        *buf = grown;
        *cap = new_cap;
    }
    DwSortChild *arr = *buf;
    DwNodeId child = dir->first_child;
    for (uint32_t i = 0u; i < n; i++) {
        arr[i].id = child;
        arr[i].alloc = dw_tree_subtree_alloc(tree, child);
        child = dw_tree_next_sibling(tree, child);
    }
    dw_sort_children(tree, arr, n);
    dir->first_child = arr[0].id;
    for (uint32_t i = 0u; i < n; i++) {
        dw_rollup_node(tree, arr[i].id)->next_sibling = (i + 1u < n) ? arr[i + 1u].id : DW_NODE_NONE;
    }
    return DW_OK;
}

static bool dw_rollup_add_file(DwTree *tree, DwRollupFrame *f, DwNodeId id) {
    DwNode *n = dw_rollup_node(tree, id);
    uint32_t type = (n->attrs & DW_ATTR_FTYPE_MASK) >> DW_ATTR_FTYPE_SHIFT;
    if (type == (uint32_t)DW_FTYPE_OTHER && f->bundle_type != (uint8_t)DW_FTYPE_OTHER) {
        /* An app's executable has no extension. Inside a bundle, unknown files take its kind */
        type = f->bundle_type;
        n->attrs |= type << DW_ATTR_FTYPE_SHIFT;
    }
    const uint64_t alloc = dw_tree_subtree_alloc(tree, id);
    const uint64_t logical = dw_tree_own_logical(tree, id);
    /* Type and recent buckets are subsets of the corresponding totals. */
    uint64_t private_bytes = dw_tree_subtree_private(tree, id);
    if (alloc > UINT64_MAX - f->sum.alloc || logical > UINT64_MAX - f->sum.logical ||
        private_bytes > UINT64_MAX - f->sum.private_bytes) {
        return false;
    }
    f->sum.alloc += alloc;
    f->sum.logical += logical;
    f->sum.private_bytes += private_bytes;
    f->sum.file_count += 1u;
    f->type_alloc[type] += alloc;
    f->type_logical[type] += logical;
    if (n->acquired_time > f->sum.newest) {
        f->sum.newest = n->acquired_time;
    }
    if (alloc > 0u && n->acquired_time > 0u) {
        const int64_t age = dw_tree_own_age(tree, id);
        static const int64_t k_windows[4] = { 86400, 7 * 86400, 30 * 86400, 90 * 86400 };
        for (int w = 3; w >= 0 && age <= k_windows[w]; w--) {
            f->sum.recent[w] += alloc;
        }
        f->age_bytes += (double)alloc * (double)age;
        f->aged_bytes += (double)alloc;
    }
    return true;
}

static bool dw_rollup_add_dir(DwRollupFrame *f, const DwRollupFrame *child) {
    if (child->sum.alloc > UINT64_MAX - f->sum.alloc ||
        child->sum.logical > UINT64_MAX - f->sum.logical ||
        child->sum.private_bytes > UINT64_MAX - f->sum.private_bytes) {
        return false;
    }
    f->sum.alloc += child->sum.alloc;
    f->sum.logical += child->sum.logical;
    f->sum.private_bytes += child->sum.private_bytes;
    for (int w = 0; w < 4; w++) {
        f->sum.recent[w] += child->sum.recent[w];
    }
    f->sum.file_count += child->sum.file_count;
    f->sum.dir_count += child->sum.dir_count + 1u;
    if (child->sum.newest > f->sum.newest) {
        f->sum.newest = child->sum.newest;
    }
    for (int t = 0; t < (int)DW_FTYPE_COUNT; t++) {
        f->type_alloc[t] += child->type_alloc[t];
        f->type_logical[t] += child->type_logical[t];
    }
    f->age_bytes += child->age_bytes;
    f->aged_bytes += child->aged_bytes;
    return true;
}

/* Start with the folder's own values. Its children are added one by one. */
static void dw_rollup_open(const DwTree *tree, DwRollupFrame *f, DwNodeId dir, uint8_t outer_bundle) {
    memset(f, 0, sizeof(*f));
    f->dir = dir;
    f->next = dw_tree_first_child(tree, dir);
    f->sum.logical = dw_tree_own_logical(tree, dir);
    f->sum.newest = dw_tree_node(tree, dir)->acquired_time;
    const char *name = dw_tree_node_name(tree, dir);
    uint8_t own = (uint8_t)dw_infer_node_type(NULL, name, strlen(name), true);
    f->bundle_type = (own != (uint8_t)DW_FTYPE_OTHER) ? own : outer_bundle;
}

/* Write the totals of a folder whose children are all done. */
static DwError dw_rollup_close(DwTree *tree, const DwRollupFrame *f, DwSortChild **buf, size_t *cap) {
    DwDirStats *d = dw_rollup_dir(tree, f->dir);
    const DwNodeId first_child = d->first_child;
    *d = f->sum;
    d->first_child = first_child;
    d->dominant_file_type = dw_dominant_kind((f->sum.alloc > 0u) ? f->type_alloc : f->type_logical);
    double age = (f->aged_bytes > 0.0) ? f->age_bytes / f->aged_bytes + 0.5 : (double)dw_tree_own_age(tree, f->dir);
    d->weighted_age = (age < (double)UINT32_MAX) ? (uint32_t)age : UINT32_MAX;
    return dw_rollup_sort(tree, d, f->child_count, buf, cap);
}

DwError dw_tree_rollup(DwTree *tree) {
    if (tree == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    if (tree->count == 0u) {
        return DW_OK;
    }
    if (tree->scan_epoch <= 0) {
        tree->scan_epoch = (int64_t)time(NULL);
    }

    DwError err = DW_OK;
    DwSortChild *sort_buf = NULL;
    size_t sort_cap = 0u;
    size_t cap = 64u;
    size_t depth = 0u;
    DwRollupFrame *stack = (DwRollupFrame *)malloc(cap * sizeof(*stack));
    if (stack == NULL) {
        return DW_ERR_OOM;
    }
    if (dw_tree_is_dir(tree, 0u) && !dw_tree_is_deleted(tree, 0u)) {
        dw_rollup_open(tree, &stack[depth++], 0u, (uint8_t)DW_FTYPE_OTHER);
    }

    while (depth > 0u) {
        DwRollupFrame *top = &stack[depth - 1u];
        const DwNodeId id = top->next;
        if (id == DW_NODE_NONE) {
            err = dw_rollup_close(tree, top, &sort_buf, &sort_cap);
            if (err != DW_OK) {
                break;
            }
            if (--depth > 0u && !dw_rollup_add_dir(&stack[depth - 1u], &stack[depth])) {
                err = DW_ERR_FULL;
                break;
            }
            continue;
        }
        top->next = dw_tree_next_sibling(tree, id);
        top->child_count++;
        if (dw_tree_is_deleted(tree, id)) {
            continue; /* dw_tree_mark_deleted() already cleared its totals */
        }
        if (!dw_tree_is_dir(tree, id)) {
            if (!dw_rollup_add_file(tree, top, id)) {
                err = DW_ERR_FULL;
                break;
            }
            continue;
        }
        if (depth == cap) {
            DwRollupFrame *grown = (DwRollupFrame *)realloc(stack, cap * 2u * sizeof(*grown));
            if (grown == NULL) {
                err = DW_ERR_OOM;
                break;
            }
            stack = grown;
            cap *= 2u;
            top = &stack[depth - 1u];
        }
        dw_rollup_open(tree, &stack[depth], id, top->bundle_type);
        depth++;
    }
    free(sort_buf);
    free(stack);
    if (err != DW_OK) {
        return err;
    }

    /* Update volume reconciliation stats from rolled-up root totals. */
    tree->volume.scanned_alloc_bytes = dw_tree_subtree_alloc(tree, 0u);
    tree->volume.scanned_private_bytes = dw_tree_subtree_private(tree, 0u);
    if (tree->volume.is_volume_root_scan &&
        tree->volume.used_bytes > tree->volume.scanned_alloc_bytes) {
        tree->volume.hidden_unaccounted_bytes =
            tree->volume.used_bytes - tree->volume.scanned_alloc_bytes;
    } else {
        tree->volume.hidden_unaccounted_bytes = 0u;
    }
    return DW_OK;
}
