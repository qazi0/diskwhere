#ifndef DW_SCAN_CACHE_INTERNAL_H
#define DW_SCAN_CACHE_INTERNAL_H

/* Shared by scan_cache.c (saved file, FSEvents) and rescan.c (planning and merging). macOS only. */

#include "dw_platform.h"
#include "dw_scan_cache.h"

#include <pthread.h>
#include <stdatomic.h>

#define DW_REC_INO_SHIFT 18u
#define DW_REC_INO_LEN   (1u << DW_REC_INO_SHIFT)
#define DW_REC_REF_SHIFT 17u
#define DW_REC_REF_LEN   (1u << DW_REC_REF_SHIFT)

/* Blocks never move, so a reader only needs the lock while scanner threads still add to it. */
struct DwScanCacheRecorder {
    pthread_mutex_t lock;
    DW_ATOMIC_U32 failed;
    uint64_t **ino_blocks; /* Inode per folder index */
    uint32_t ino_block_count;
    DwCacheSharedRef **ref_blocks;
    uint32_t ref_block_count;
    uint32_t ref_count;
    uint32_t max_refs;
};

static inline DwCacheSharedRef *dw_rec_ref(const DwScanCacheRecorder *rec, uint32_t i) {
    return &rec->ref_blocks[i >> DW_REC_REF_SHIFT][i & (DW_REC_REF_LEN - 1u)];
}

static inline uint64_t *dw_rec_ino(const DwScanCacheRecorder *rec, uint32_t dir_idx) {
    return &rec->ino_blocks[dir_idx >> DW_REC_INO_SHIFT][dir_idx & (DW_REC_INO_LEN - 1u)];
}

DwError dw_rec_reserve(DwScanCacheRecorder *rec, uint32_t dirs, uint32_t refs);

static inline bool dw_is_cancelled(const DW_ATOMIC_U32 *cancel_requested) {
    return cancel_requested != NULL &&
           atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)cancel_requested, memory_order_acquire) != 0u;
}

/* The scanned folder as FSEvents and fsgetpath() spell it. */
typedef struct DwRootMatch {
    char root[DW_PATH_MAX];
    size_t len;
    bool fold; /* They leave out /System/Volumes/Data */
} DwRootMatch;

bool dw_root_match_init(DwRootMatch *m, const DwScanCacheIdentity *id);

/* Part of an absolute path below the scanned folder, "" for the folder itself. NULL when outside. */
const char *dw_root_relative(const DwRootMatch *m, const char *path, size_t *len);

/* Folders that changed, without duplicates. Paths are relative to the scanned folder. */
typedef struct DwDirtyPath {
    uint32_t text;
    uint32_t len;
    bool recursive; /* Everything below may have changed too */
} DwDirtyPath;

typedef struct DwDirtySet {
    char *text;
    size_t text_len;
    size_t text_cap;
    DwDirtyPath *items;
    uint32_t count;
    uint32_t cap;
    uint32_t *slots;
    uint32_t slot_cap;
    uint32_t limit;
} DwDirtySet;

/* False when the set is full or out of memory. */
bool dw_dirty_add(DwDirtySet *set, const char *path, size_t len, bool recursive);
void dw_dirty_free(DwDirtySet *set);

/* What a saved scan knows about itself. */
typedef struct DwSavedScan {
    char path[DW_PATH_MAX];
    char cache_dir[DW_PATH_MAX];
    int fd;
    uint32_t dir_count;
    uint64_t full_scan_ms;
    int64_t saved_at;
    uint64_t event_id;
    uint64_t base_name_bytes;
    uint64_t uncertain_bytes;
    uint32_t generation;
} DwSavedScan;

/* Open the saved scan that matches id. False when there is none. Close fd when done. */
bool dw_saved_open(const DwScanCacheIdentity *id, DwSavedScan *out);

/* Load it into tree and rec. Anything but DW_OK leaves both unusable until they are reset. */
DwError dw_saved_load(const DwSavedScan *saved, DwTree *tree, DwScanCacheRecorder *rec,
                      const DW_ATOMIC_U32 *cancel_requested);

/* Move the FSEvents position of a saved scan that is still accurate. */
void dw_saved_advance(const DwScanCacheIdentity *id, uint64_t event_id);

/*
 * Everything that changed below the scanned folder since an event. False when FSEvents
 * cannot tell. out_event_id is where the rescan after this one must start.
 */
bool dw_fsevents_changes(const DwScanCacheIdentity *id, const DwSavedScan *saved, const DwRootMatch *match,
                         DwDirtySet *out, uint64_t *out_event_id, const DW_ATOMIC_U32 *cancel_requested);

/* Values of a rescan that go into the saved file. */
typedef struct DwRescanStamp {
    uint64_t event_id;
    uint64_t full_scan_ms; /* How long the last full scan took */
    uint64_t base_name_bytes;
    uint64_t uncertain_bytes;
    uint32_t generation;
    bool unchanged; /* The saved file is still right */
    bool keep_saved; /* Not worth a new file: the next rescan starts from the same one again */
} DwRescanStamp;

DwRescanStamp dw_rescan_stamp(const DwRescan *rescan);

uint64_t dw_tree_name_bytes(const DwTree *tree);

#endif /* DW_SCAN_CACHE_INTERNAL_H */
