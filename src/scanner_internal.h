#ifndef DW_SCANNER_INTERNAL_H
#define DW_SCANNER_INTERNAL_H

#include "dw_scan_cache.h"
#include "dw_scanner.h"

typedef struct DwScannerBackendState {
    uint64_t root_dev;
    uint64_t root_file_id;
    uint64_t snapshot_fingerprint;
    uint64_t cache_dir_dev;
    uint64_t cache_dir_ino;
    DW_ATOMIC_U32 use_cmnext;
    DW_ATOMIC_U32 queued_dirs;
    DW_ATOMIC_U32 meta_changed; /* A known folder got new times or flags */
    DW_ATOMIC_U32 incomplete_read;
    uint32_t worker_count;
    uint32_t nofile_cur;
    bool supports_clone_mapping;
    bool is_apfs;
    bool is_volume_root_scan;
    bool is_local_fixed_vol;
    bool has_snapshots;
    bool snapshots_probed;
    bool has_cache_dir_id;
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
    DwScanCacheRecorder *cache_recorder;
    DwRescan *rescan; /* NULL during a full scan */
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

#endif /* DW_SCANNER_INTERNAL_H */
