#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#include "dw_scan_cache.h"
#include "dw_platform.h"

#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)

#include <CoreServices/CoreServices.h>
#include <compression.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/vnode.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * Constants And On-Disk Format (DWCH v2)
 * ============================================================================ */

#define DW_CACHE_MAGIC           0x48435744u /* "DWCH" */
#define DW_CACHE_VERSION         3u
#define DW_CACHE_ENDIAN_TAG      0x01020304u
#define DW_CACHE_CHUNK_RAW_CAP   (4u * 1024u * 1024u)
#define DW_CACHE_MAX_FILES       4u
#define DW_CACHE_MAX_TOTAL_BYTES ((uint64_t)1536u * 1024u * 1024u) /* 1.5 GiB */
#define DW_CACHE_MAX_DIRTY_DIRS  50000u
#define DW_CACHE_COMPACT_GEN     16u
#define DW_CACHE_MIN_EVENT_DRIFT 10000u
#define DW_CACHE_MAX_PARTIAL_REFRESH 4096u
#define DW_CACHE_SCMAP_MAX_CAP   ((uint64_t)1u << 27)

#define DW_CLONE_TAG_SPARSE    1u
#define DW_CLONE_TAG_PURGEABLE 2u

#define DW_CACHE_DIR_INO_BLOCK_BYTES ((size_t)DW_DIR_BLOCK_LEN * sizeof(uint64_t))

#define DW_DIR_REFRESH_CLEAR_FLAGS \
    (DW_FLAG_GIT_REPO | DW_FLAG_GIT_WORKTREE | DW_FLAG_CACHEDIR_TAG | \
     DW_FLAG_EPERM_SKIPPED | DW_FLAG_TM_EXCLUDED)

typedef enum DwCacheDirState {
    DW_CDIR_CLEAN     = 0,
    DW_CDIR_ANCESTOR  = 1,
    DW_CDIR_SHALLOW   = 2,
    DW_CDIR_RECURSIVE = 3
} DwCacheDirState;

typedef struct DwCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t endian_tag;
    uint32_t header_size;
    uint32_t node_sizeof;
    uint32_t shared_sizeof;
    uint32_t opts_bits;
    uint32_t max_depth;

    uint64_t root_dev;
    uint64_t root_file_id;
    uint64_t fsevents_id;
    uint8_t  fsevents_uuid[16];
    int64_t  scan_epoch;
    uint64_t snapshot_fingerprint;

    uint32_t node_count;
    uint32_t dir_count;
    uint32_t name_block_count;
    uint32_t name_block_used;
    uint32_t side_counts[DW_SIDE_COUNT];
    uint32_t mtime_pair_count;
    uint32_t shared_ref_count;
    uint32_t snapshot_count;

    uint64_t files_scanned;
    uint64_t dirs_scanned;
    uint64_t bytes_scanned;
    uint64_t errors_eperm;
    uint64_t errors_other;
    uint64_t dataless_skipped;
    uint64_t hardlinks_deduped;
    uint64_t clones_deduped;
    uint64_t hardlink_dedup_saved;
    uint64_t clone_dedup_saved;

    uint16_t incremental_gen;
    uint16_t logical_root_len;
    uint16_t physical_root_len;
    uint8_t  fda_granted;
    uint8_t  is_apfs;
    uint8_t  is_volume_root_scan;
    uint8_t  supports_clone_mapping;
    uint8_t  snapshots_probed;
    uint8_t  reserved;

    uint64_t base_name_bytes;
    uint64_t payload_uncompressed_bytes;
    uint64_t payload_fnv64;
    uint64_t header_fnv64; /* Always last field */
} DwCacheHeader;

typedef struct DwChunkFrame {
    uint32_t raw_len;
    uint32_t comp_len;
    uint32_t flags; /* 0 = raw, 1 = COMPRESSION_LZ4 */
    uint32_t reserved;
} DwChunkFrame;

typedef struct DwCacheMtimePair {
    DwNodeId id;
    uint32_t mtime;
} DwCacheMtimePair;

_Static_assert(sizeof(DwCacheHeader) == 256u, "DwCacheHeader must remain 256 bytes");
_Static_assert(sizeof(DwCacheSharedRef) == 56u, "DwCacheSharedRef must remain 56 bytes");
_Static_assert(sizeof(DwChunkFrame) == 16u, "DwChunkFrame must remain 16 bytes");
_Static_assert(sizeof(DwCacheMtimePair) == 8u, "DwCacheMtimePair must remain 8 bytes");

/* ============================================================================
 * Hashing, Cancellation, And Small Utilities
 * ============================================================================ */

static inline bool dw_is_cancelled(const DW_ATOMIC_U32 *cancel_requested) {
    return cancel_requested != NULL &&
           atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)cancel_requested,
                                memory_order_acquire) != 0u;
}

static inline bool dw_dir_is_stub(uint32_t attrs, bool is_volume_root_scan) {
    uint32_t mask = DW_FLAG_MOUNTPOINT | DW_FLAG_DATALESS | DW_FLAG_EPERM_SKIPPED;
    if (!is_volume_root_scan) {
        mask |= DW_FLAG_FIRMLINK;
    }
    return (attrs & mask) != 0u;
}

static uint64_t dw_fnv1a_init(void) {
    return 14695981039346656037ULL;
}

static uint64_t dw_fnv1a_update(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint32_t dw_pack_opts_bits(const DwScanOptions *opts) {
    uint32_t bits = 0u;
    if (opts->stay_on_filesystem) bits |= (1u << 0);
    if (opts->follow_symlinks)    bits |= (1u << 1);
    if (opts->check_cachedir_tag) bits |= (1u << 2);
    if (opts->check_tm_xattr)     bits |= (1u << 3);
    if (opts->detect_git_markers) bits |= (1u << 4);
    if (opts->query_volume_stats) bits |= (1u << 5);
    return bits;
}

static bool dw_mkdir_p_0700(const char *path) {
    char tmp[DW_PATH_MAX];
    size_t len = strlen(path);
    if (len == 0u || len >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, path, len + 1u);
    for (size_t i = 1u; i < len; i++) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
                return false;
            }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
        return false;
    }
    struct stat st;
    return lstat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool dw_is_lower_hex_32(const char *s) {
    for (size_t i = 0u; i < 32u; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* Exact grammar: "scan-" + 32 lowercase hex + ".dwcache" (45 chars). */
static bool dw_is_scan_cache_filename(const char *name, size_t len) {
    return name != NULL && len == 45u &&
           memcmp(name, "scan-", 5u) == 0 &&
           dw_is_lower_hex_32(name + 5u) &&
           memcmp(name + 37u, ".dwcache", 8u) == 0;
}

/* Exact grammar: "scan-" + 32 lowercase hex + ".dwcache.tmp." + <digits> + "." + <digits>. */
static bool dw_is_scan_cache_tmp_filename(const char *name, size_t len) {
    if (name == NULL || len < 53u ||
        memcmp(name, "scan-", 5u) != 0 ||
        !dw_is_lower_hex_32(name + 5u) ||
        memcmp(name + 37u, ".dwcache.tmp.", 13u) != 0) {
        return false;
    }
    size_t i = 50u;
    size_t pid_digits = 0u;
    while (i < len && name[i] >= '0' && name[i] <= '9') {
        pid_digits++;
        i++;
    }
    if (pid_digits == 0u || i >= len || name[i] != '.') {
        return false;
    }
    i++;
    size_t seq_digits = 0u;
    while (i < len && name[i] >= '0' && name[i] <= '9') {
        seq_digits++;
        i++;
    }
    return seq_digits > 0u && i == len;
}

/* Exact grammar: ".dw-fse-barrier-" + 6 mkdtemp chars (22 chars). */
static bool dw_is_barrier_dirname(const char *name, size_t len) {
    return name != NULL && len == 22u &&
           memcmp(name, ".dw-fse-barrier-", 16u) == 0;
}

bool dw_scan_cache_resolve_dir_path(const DwScanOptions *opts, char *out_dir, size_t out_cap) {
    if (out_dir == NULL || out_cap == 0u) {
        return false;
    }
    if (opts != NULL && opts->cache_dir != NULL && opts->cache_dir[0] != '\0') {
        size_t len = strlen(opts->cache_dir);
        if (len >= out_cap) {
            return false;
        }
        memcpy(out_dir, opts->cache_dir, len + 1u);
        return true;
    }

    char app_dir[DW_PATH_MAX];
    if (dw_platform_app_data_dir_path(app_dir, sizeof(app_dir)) != DW_OK) {
        return false;
    }
    int n = snprintf(out_dir, out_cap, "%s/cache", app_dir);
    return n > 0 && (size_t)n < out_cap;
}

bool dw_scan_cache_is_internal_artifact(const char *name, size_t name_len) {
    if (name == NULL || name_len == 0u) {
        return false;
    }
    if (name_len == 11u && memcmp(name, ".cache.lock", 11u) == 0) {
        return true;
    }
    return dw_is_scan_cache_filename(name, name_len) ||
           dw_is_scan_cache_tmp_filename(name, name_len) ||
           dw_is_barrier_dirname(name, name_len);
}

static bool dw_resolve_cache_dir(const DwScanOptions *opts, char out_dir[DW_PATH_MAX]) {
    if (!dw_scan_cache_resolve_dir_path(opts, out_dir, DW_PATH_MAX)) {
        return false;
    }
    return dw_mkdir_p_0700(out_dir);
}

static bool dw_build_cache_file_path(const char *cache_dir,
                                     const char *logical_root,
                                     const char *physical_root,
                                     const DwScanOptions *opts,
                                     char out_path[DW_PATH_MAX]) {
    uint64_t h1 = dw_fnv1a_init();
    h1 = dw_fnv1a_update(h1, logical_root, strlen(logical_root) + 1u);
    h1 = dw_fnv1a_update(h1, physical_root, strlen(physical_root) + 1u);
    uint32_t ob = dw_pack_opts_bits(opts);
    uint32_t md = opts->max_depth;
    h1 = dw_fnv1a_update(h1, &ob, sizeof(ob));
    h1 = dw_fnv1a_update(h1, &md, sizeof(md));

    uint64_t h2 = 0xcbf29ce484222325ULL ^ h1;
    h2 = dw_fnv1a_update(h2, physical_root, strlen(physical_root));
    h2 = dw_fnv1a_update(h2, logical_root, strlen(logical_root));

    int n = snprintf(out_path,
                     DW_PATH_MAX,
                     "%s/scan-%016llx%016llx.dwcache",
                     cache_dir,
                     (unsigned long long)h1,
                     (unsigned long long)h2);
    return n > 0 && (size_t)n < DW_PATH_MAX;
}

static bool dw_write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, p + done, len - done);
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (w == 0) {
            return false;
        }
        done += (size_t)w;
    }
    return true;
}

static bool dw_read_all_fd(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t done = 0u;
    while (done < len) {
        ssize_t r = read(fd, p + done, len - done);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (r == 0) {
            return false;
        }
        done += (size_t)r;
    }
    return true;
}

static bool dw_join_phys_path(const char *base,
                              size_t base_len,
                              const char *seg,
                              size_t seg_len,
                              char *out,
                              size_t cap) {
    bool is_slash = (base_len == 1u && base[0] == '/');
    size_t need = base_len + (is_slash ? 0u : 1u) + seg_len + 1u;
    if (need > cap) {
        return false;
    }
    if (out != base) {
        memmove(out, base, base_len);
    }
    size_t pos = base_len;
    if (!is_slash) {
        out[pos++] = '/';
    }
    memmove(out + pos, seg, seg_len);
    out[pos + seg_len] = '\0';
    return true;
}

/* ============================================================================
 * Transient Scan Cache Recorder (Dir Inodes + Shared/Partial Refs)
 * ============================================================================ */

static uint64_t dw_scan_cache_mem_budget(void);
static bool dw_shared_ledger_within_budget(uint32_t count, uint32_t cap, uint64_t limit);

typedef struct DwLiveFileSharing {
    uint64_t private_size;
    uint64_t clone_id;
    uint64_t ext_flags;
    uint32_t link_count;
    uint32_t set_flags;
    uint32_t clear_flags;
    bool has_clone_id;
    bool has_ext_flags;
} DwLiveFileSharing;

static bool dw_query_live_file_private(const char *path,
                                       bool is_apfs,
                                       uint64_t fallback_alloc,
                                       DwLiveFileSharing *out);

struct DwScanCacheRecorder {
    pthread_mutex_t mu;
    bool mu_inited;
    DW_ATOMIC_U32 failed;

    uint64_t **dir_ino_blocks;
    uint32_t dir_ino_block_count;
    uint32_t dir_ino_block_cap;

    DwCacheSharedRef *shared_refs;
    uint32_t shared_count;
    uint32_t shared_cap;
    uint32_t max_shared_cap;
};

static uint32_t dw_compute_max_shared_cap(uint64_t limit) {
    uint32_t lo = 0u;
    uint32_t hi = (uint32_t)(DW_CACHE_SCMAP_MAX_CAP / 4u);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1u) / 2u;
        if (dw_shared_ledger_within_budget(mid, mid, limit)) {
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    return lo;
}

static void dw_rec_release_buffers_locked(DwScanCacheRecorder *rec) {
    for (uint32_t i = 0u; i < rec->dir_ino_block_count; i++) {
        dw_platform_free_pages(rec->dir_ino_blocks[i], DW_CACHE_DIR_INO_BLOCK_BYTES);
    }
    free(rec->dir_ino_blocks);
    rec->dir_ino_blocks = NULL;
    rec->dir_ino_block_count = 0u;
    rec->dir_ino_block_cap = 0u;
    if (rec->shared_refs != NULL && rec->shared_cap > 0u) {
        dw_platform_free_pages(rec->shared_refs, (size_t)rec->shared_cap * sizeof(DwCacheSharedRef));
    }
    rec->shared_refs = NULL;
    rec->shared_count = 0u;
    rec->shared_cap = 0u;
}

DwScanCacheRecorder *dw_cache_recorder_create(void) {
    DwScanCacheRecorder *rec = (DwScanCacheRecorder *)calloc(1u, sizeof(*rec));
    if (rec == NULL) {
        return NULL;
    }
    if (pthread_mutex_init(&rec->mu, NULL) != 0) {
        free(rec);
        return NULL;
    }
    rec->mu_inited = true;
    atomic_store_explicit(&rec->failed, 0u, memory_order_relaxed);
    rec->max_shared_cap = dw_compute_max_shared_cap(dw_scan_cache_mem_budget() / 2u);
    /* Optional downward-only shared-ref cap for testing mid-scan recorder exhaustion. */
    const char *env = getenv("DW_CACHE_MAX_SHARED_REFS");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        errno = 0;
        unsigned long long parsed = strtoull(env, &end, 10);
        if (errno == 0 && end != env && end != NULL && *end == '\0' &&
            parsed < (unsigned long long)rec->max_shared_cap) {
            rec->max_shared_cap = (uint32_t)parsed;
        }
    }
    return rec;
}

void dw_cache_recorder_destroy(DwScanCacheRecorder *rec) {
    if (rec == NULL) {
        return;
    }
    dw_rec_release_buffers_locked(rec);
    if (rec->mu_inited) {
        (void)pthread_mutex_destroy(&rec->mu);
    }
    free(rec);
}

bool dw_cache_recorder_has_failed(const DwScanCacheRecorder *rec) {
    if (rec == NULL) {
        return true;
    }
    return atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)&rec->failed,
                                memory_order_acquire) != 0u;
}

void dw_cache_recorder_mark_failed(DwScanCacheRecorder *rec) {
    if (rec == NULL || dw_cache_recorder_has_failed(rec)) {
        return;
    }
    (void)pthread_mutex_lock(&rec->mu);
    if (atomic_load_explicit(&rec->failed, memory_order_relaxed) == 0u) {
        atomic_store_explicit(&rec->failed, 1u, memory_order_release);
        dw_rec_release_buffers_locked(rec);
    }
    (void)pthread_mutex_unlock(&rec->mu);
}

static DwError dw_rec_reserve_dir_block_locked(DwScanCacheRecorder *rec, uint32_t block_idx) {
    uint32_t need = block_idx + 1u;
    if (need <= rec->dir_ino_block_count) {
        return DW_OK;
    }
    if (need > rec->dir_ino_block_cap) {
        uint32_t new_cap = (rec->dir_ino_block_cap == 0u) ? 16u : rec->dir_ino_block_cap;
        while (new_cap < need) {
            if (new_cap > UINT32_MAX / 2u) {
                return DW_ERR_FULL;
            }
            new_cap *= 2u;
        }
        uint64_t **grown = (uint64_t **)realloc(rec->dir_ino_blocks, (size_t)new_cap * sizeof(*grown));
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        rec->dir_ino_blocks = grown;
        rec->dir_ino_block_cap = new_cap;
    }
    while (rec->dir_ino_block_count < need) {
        uint64_t *blk = (uint64_t *)dw_platform_alloc_pages(DW_CACHE_DIR_INO_BLOCK_BYTES);
        if (blk == NULL) {
            return DW_ERR_OOM;
        }
        rec->dir_ino_blocks[rec->dir_ino_block_count++] = blk;
    }
    return DW_OK;
}

static DwError dw_rec_reserve_shared_locked(DwScanCacheRecorder *rec, uint32_t extra) {
    if (atomic_load_explicit(&rec->failed, memory_order_relaxed) != 0u) {
        return DW_ERR_FULL;
    }
    if (extra > UINT32_MAX - rec->shared_count) {
        return DW_ERR_FULL;
    }
    uint32_t need = rec->shared_count + extra;
    if (need > rec->max_shared_cap) {
        return DW_ERR_FULL;
    }
    if (need <= rec->shared_cap) {
        return DW_OK;
    }
    /* Pure geometric growth capped once at max_shared_cap (zero quadratic copying, P1-2). */
    uint32_t new_cap = (rec->shared_cap == 0u) ? 4096u : rec->shared_cap;
    if (new_cap > rec->max_shared_cap) {
        new_cap = rec->max_shared_cap;
    }
    while (new_cap < need) {
        if (new_cap >= rec->max_shared_cap / 2u) {
            new_cap = rec->max_shared_cap;
            break;
        }
        new_cap *= 2u;
    }
    if ((size_t)new_cap > SIZE_MAX / sizeof(DwCacheSharedRef)) {
        return DW_ERR_FULL;
    }
    DwCacheSharedRef *grown =
        (DwCacheSharedRef *)dw_platform_alloc_pages((size_t)new_cap * sizeof(DwCacheSharedRef));
    if (grown == NULL) {
        return DW_ERR_OOM;
    }
    if (rec->shared_count > 0u) {
        memcpy(grown, rec->shared_refs, (size_t)rec->shared_count * sizeof(DwCacheSharedRef));
    }
    if (rec->shared_refs != NULL && rec->shared_cap > 0u) {
        dw_platform_free_pages(rec->shared_refs, (size_t)rec->shared_cap * sizeof(DwCacheSharedRef));
    }
    rec->shared_refs = grown;
    rec->shared_cap = new_cap;
    return DW_OK;
}

static uint64_t dw_rec_get_dir_ino(const DwScanCacheRecorder *rec, uint32_t dir_idx) {
    uint32_t blk = dir_idx >> DW_DIR_BLOCK_SHIFT;
    if (rec == NULL || blk >= rec->dir_ino_block_count) {
        return 0u;
    }
    return rec->dir_ino_blocks[blk][dir_idx & (DW_DIR_BLOCK_LEN - 1u)];
}

DwError dw_cache_recorder_set_dir_ino(DwScanCacheRecorder *rec,
                                      uint32_t dir_idx,
                                      uint64_t file_id) {
    if (rec == NULL) {
        return DW_OK;
    }
    if (dw_cache_recorder_has_failed(rec)) {
        return DW_ERR_FULL;
    }
    (void)pthread_mutex_lock(&rec->mu);
    if (atomic_load_explicit(&rec->failed, memory_order_relaxed) != 0u) {
        (void)pthread_mutex_unlock(&rec->mu);
        return DW_ERR_FULL;
    }
    DwError err = dw_rec_reserve_dir_block_locked(rec, dir_idx >> DW_DIR_BLOCK_SHIFT);
    if (err == DW_OK) {
        rec->dir_ino_blocks[dir_idx >> DW_DIR_BLOCK_SHIFT][dir_idx & (DW_DIR_BLOCK_LEN - 1u)] = file_id;
    } else {
        atomic_store_explicit(&rec->failed, 1u, memory_order_release);
        dw_rec_release_buffers_locked(rec);
    }
    (void)pthread_mutex_unlock(&rec->mu);
    return err;
}

DwError dw_cache_recorder_add_batch_meta(DwScanCacheRecorder *rec,
                                         const uint32_t *dir_indices,
                                         const uint64_t *dir_file_ids,
                                         uint32_t dir_count,
                                         const DwCacheSharedRef *shared_refs,
                                         uint32_t shared_count) {
    if (rec == NULL || (dir_count == 0u && shared_count == 0u)) {
        return DW_OK;
    }
    if (dw_cache_recorder_has_failed(rec)) {
        return DW_ERR_FULL;
    }
    (void)pthread_mutex_lock(&rec->mu);
    if (atomic_load_explicit(&rec->failed, memory_order_relaxed) != 0u) {
        (void)pthread_mutex_unlock(&rec->mu);
        return DW_ERR_FULL;
    }
    DwError err = DW_OK;
    for (uint32_t i = 0u; i < dir_count; i++) {
        uint32_t didx = dir_indices[i];
        err = dw_rec_reserve_dir_block_locked(rec, didx >> DW_DIR_BLOCK_SHIFT);
        if (err != DW_OK) {
            break;
        }
        rec->dir_ino_blocks[didx >> DW_DIR_BLOCK_SHIFT][didx & (DW_DIR_BLOCK_LEN - 1u)] =
            dir_file_ids[i];
    }
    if (err == DW_OK && shared_count > 0u) {
        err = dw_rec_reserve_shared_locked(rec, shared_count);
        if (err == DW_OK) {
            memcpy(rec->shared_refs + rec->shared_count,
                   shared_refs,
                   (size_t)shared_count * sizeof(DwCacheSharedRef));
            rec->shared_count += shared_count;
        }
    }
    if (err != DW_OK) {
        atomic_store_explicit(&rec->failed, 1u, memory_order_release);
        dw_rec_release_buffers_locked(rec);
    }
    (void)pthread_mutex_unlock(&rec->mu);
    return err;
}

/* ============================================================================
 * Shallow Surviving-Child Lookup Table (With Live-Observation Tracking)
 * ============================================================================ */

struct DwShallowDirTable {
    DwShallowDirInfo *dirs;
    uint32_t dir_count;
    uint32_t dir_cap;

    char *name_pool;
    size_t name_pool_len;
    size_t name_pool_cap;
};

static DwShallowDirTable *dw_shallow_table_create(void) {
    return (DwShallowDirTable *)calloc(1u, sizeof(DwShallowDirTable));
}

void dw_shallow_table_destroy(DwShallowDirTable *table) {
    if (table == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < table->dir_count; i++) {
        free(table->dirs[i].children);
    }
    free(table->dirs);
    free(table->name_pool);
    free(table);
}

static bool dw_shallow_pool_append(DwShallowDirTable *table,
                                   const char *name,
                                   size_t name_len,
                                   size_t *out_off) {
    size_t need = table->name_pool_len + name_len + 1u;
    if (need > table->name_pool_cap) {
        size_t new_cap = (table->name_pool_cap == 0u) ? 4096u : table->name_pool_cap;
        while (new_cap < need) {
            if (new_cap > SIZE_MAX / 2u) {
                return false;
            }
            new_cap *= 2u;
        }
        char *grown = (char *)realloc(table->name_pool, new_cap);
        if (grown == NULL) {
            return false;
        }
        table->name_pool = grown;
        table->name_pool_cap = new_cap;
    }
    size_t off = table->name_pool_len;
    memcpy(table->name_pool + off, name, name_len);
    table->name_pool[off + name_len] = '\0';
    table->name_pool_len = off + name_len + 1u;
    *out_off = off;
    return true;
}

static int dw_shallow_child_cmp(const void *a, const void *b) {
    const DwShallowSurvivedChild *ca = (const DwShallowSurvivedChild *)a;
    const DwShallowSurvivedChild *cb = (const DwShallowSurvivedChild *)b;
    return strcmp(ca->name, cb->name);
}

static void dw_shallow_table_finalize(DwShallowDirTable *table) {
    if (table == NULL) {
        return;
    }
    for (uint32_t i = 0u; i < table->dir_count; i++) {
        DwShallowDirInfo *info = &table->dirs[i];
        for (uint32_t j = 0u; j < info->child_count; j++) {
            size_t off = (size_t)(uintptr_t)info->children[j].name;
            info->children[j].name = table->name_pool + off;
            atomic_store_explicit(&info->children[j].observed, 0u, memory_order_relaxed);
        }
        if (info->child_count > 1u) {
            qsort(info->children, info->child_count, sizeof(DwShallowSurvivedChild), dw_shallow_child_cmp);
        }
    }
}

DwShallowDirInfo *dw_shallow_table_get_mut(DwShallowDirTable *table, uint32_t idx) {
    if (table == NULL || idx >= table->dir_count) {
        return NULL;
    }
    return &table->dirs[idx];
}

bool dw_shallow_match_and_mark_observed(DwShallowDirInfo *info,
                                        const char *name,
                                        size_t name_len,
                                        uint64_t file_id,
                                        DwNodeId *out_new_id) {
    if (info == NULL || info->child_count == 0u || name == NULL || name_len == 0u) {
        return false;
    }
    uint32_t lo = 0u;
    uint32_t hi = info->child_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        const DwShallowSurvivedChild *c = &info->children[mid];
        size_t min_len = (name_len < (size_t)c->name_len) ? name_len : (size_t)c->name_len;
        int cmp = memcmp(c->name, name, min_len);
        if (cmp == 0) {
            if ((size_t)c->name_len < name_len) {
                cmp = -1;
            } else if ((size_t)c->name_len > name_len) {
                cmp = 1;
            }
        }
        if (cmp < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo >= info->child_count) {
        return false;
    }
    DwShallowSurvivedChild *hit = &info->children[lo];
    if ((size_t)hit->name_len != name_len || memcmp(hit->name, name, name_len) != 0) {
        return false;
    }
    if (file_id == 0u || hit->file_id == 0u || hit->file_id != file_id) {
        return false;
    }
    atomic_store_explicit(&hit->observed, 1u, memory_order_release);
    if (out_new_id != NULL) {
        *out_new_id = hit->new_node_id;
    }
    return true;
}

static bool dw_shallow_table_all_observed(const DwShallowDirTable *table) {
    if (table == NULL) {
        return true;
    }
    for (uint32_t i = 0u; i < table->dir_count; i++) {
        const DwShallowDirInfo *info = &table->dirs[i];
        for (uint32_t j = 0u; j < info->child_count; j++) {
            if (atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)&info->children[j].observed,
                                     memory_order_acquire) == 0u) {
                return false;
            }
        }
    }
    return true;
}

void dw_incremental_state_destroy(DwIncrementalState *st) {
    if (st == NULL) {
        return;
    }
    dw_shallow_table_destroy(st->shallow_table);
    free(st->promoted);
    free(st->prev_dirty_clones);
    memset(st, 0, sizeof(*st));
}

/* ============================================================================
 * LZ4 Chunked Stream Writer & Reader (Exact Decode + Physical EOF Check)
 * ============================================================================ */

typedef struct DwChunkWriter {
    int fd;
    uint8_t *raw_buf;
    uint8_t *comp_buf;
    size_t raw_used;
    uint64_t total_raw;
    uint64_t fnv64;
    const DW_ATOMIC_U32 *cancel_requested;
    bool cancelled;
    bool failed;
} DwChunkWriter;

static bool dw_cw_init(DwChunkWriter *cw, int fd, const DW_ATOMIC_U32 *cancel_requested) {
    memset(cw, 0, sizeof(*cw));
    cw->fd = fd;
    cw->fnv64 = dw_fnv1a_init();
    cw->cancel_requested = cancel_requested;
    cw->raw_buf = (uint8_t *)dw_platform_alloc_pages(DW_CACHE_CHUNK_RAW_CAP);
    cw->comp_buf = (uint8_t *)dw_platform_alloc_pages(DW_CACHE_CHUNK_RAW_CAP);
    if (cw->raw_buf == NULL || cw->comp_buf == NULL) {
        dw_platform_free_pages(cw->raw_buf, DW_CACHE_CHUNK_RAW_CAP);
        dw_platform_free_pages(cw->comp_buf, DW_CACHE_CHUNK_RAW_CAP);
        cw->raw_buf = NULL;
        cw->comp_buf = NULL;
        return false;
    }
    return true;
}

static void dw_cw_destroy(DwChunkWriter *cw) {
    dw_platform_free_pages(cw->raw_buf, DW_CACHE_CHUNK_RAW_CAP);
    dw_platform_free_pages(cw->comp_buf, DW_CACHE_CHUNK_RAW_CAP);
    cw->raw_buf = NULL;
    cw->comp_buf = NULL;
}

static bool dw_cw_flush(DwChunkWriter *cw) {
    if (cw->failed || cw->cancelled) {
        return false;
    }
    if (dw_is_cancelled(cw->cancel_requested)) {
        cw->cancelled = true;
        return false;
    }
    if (cw->raw_used == 0u) {
        return true;
    }
    cw->fnv64 = dw_fnv1a_update(cw->fnv64, cw->raw_buf, cw->raw_used);
    cw->total_raw += (uint64_t)cw->raw_used;

    size_t comp_sz = compression_encode_buffer(cw->comp_buf,
                                               DW_CACHE_CHUNK_RAW_CAP,
                                               cw->raw_buf,
                                               cw->raw_used,
                                               NULL,
                                               COMPRESSION_LZ4);
    DwChunkFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.raw_len = (uint32_t)cw->raw_used;
    const void *out_ptr = NULL;
    if (comp_sz > 0u && comp_sz < cw->raw_used) {
        frame.comp_len = (uint32_t)comp_sz;
        frame.flags = 1u;
        out_ptr = cw->comp_buf;
    } else {
        frame.comp_len = (uint32_t)cw->raw_used;
        frame.flags = 0u;
        out_ptr = cw->raw_buf;
    }
    if (!dw_write_all_fd(cw->fd, &frame, sizeof(frame)) ||
        !dw_write_all_fd(cw->fd, out_ptr, (size_t)frame.comp_len)) {
        cw->failed = true;
        return false;
    }
    cw->raw_used = 0u;
    return true;
}

static bool dw_cw_write(DwChunkWriter *cw, const void *src, size_t len) {
    const uint8_t *p = (const uint8_t *)src;
    while (len > 0u) {
        size_t avail = DW_CACHE_CHUNK_RAW_CAP - cw->raw_used;
        size_t take = (len < avail) ? len : avail;
        memcpy(cw->raw_buf + cw->raw_used, p, take);
        cw->raw_used += take;
        p += take;
        len -= take;
        if (cw->raw_used == DW_CACHE_CHUNK_RAW_CAP) {
            if (!dw_cw_flush(cw)) {
                return false;
            }
        }
    }
    return true;
}

#define DW_CR_RAW_ALLOC_BYTES (DW_CACHE_CHUNK_RAW_CAP + 4096u)

typedef struct DwChunkReader {
    int fd;
    uint8_t *raw_buf; /* +1 extra byte beyond DW_CACHE_CHUNK_RAW_CAP detects LZ4 truncation */
    uint8_t *comp_buf;
    size_t raw_len;
    size_t raw_pos;
    uint64_t total_raw;
    uint64_t fnv64;
    const DW_ATOMIC_U32 *cancel_requested;
    bool cancelled;
} DwChunkReader;

static bool dw_cr_init(DwChunkReader *cr, int fd, const DW_ATOMIC_U32 *cancel_requested) {
    memset(cr, 0, sizeof(*cr));
    cr->fd = fd;
    cr->fnv64 = dw_fnv1a_init();
    cr->cancel_requested = cancel_requested;
    cr->raw_buf = (uint8_t *)dw_platform_alloc_pages(DW_CR_RAW_ALLOC_BYTES);
    cr->comp_buf = (uint8_t *)dw_platform_alloc_pages(DW_CACHE_CHUNK_RAW_CAP);
    if (cr->raw_buf == NULL || cr->comp_buf == NULL) {
        dw_platform_free_pages(cr->raw_buf, DW_CR_RAW_ALLOC_BYTES);
        dw_platform_free_pages(cr->comp_buf, DW_CACHE_CHUNK_RAW_CAP);
        cr->raw_buf = NULL;
        cr->comp_buf = NULL;
        return false;
    }
    return true;
}

static void dw_cr_destroy(DwChunkReader *cr) {
    dw_platform_free_pages(cr->raw_buf, DW_CR_RAW_ALLOC_BYTES);
    dw_platform_free_pages(cr->comp_buf, DW_CACHE_CHUNK_RAW_CAP);
    cr->raw_buf = NULL;
    cr->comp_buf = NULL;
}

static bool dw_cr_refill(DwChunkReader *cr) {
    if (dw_is_cancelled(cr->cancel_requested)) {
        cr->cancelled = true;
        return false;
    }
    DwChunkFrame frame;
    if (!dw_read_all_fd(cr->fd, &frame, sizeof(frame))) {
        return false;
    }
    if (frame.raw_len == 0u || frame.raw_len > DW_CACHE_CHUNK_RAW_CAP ||
        frame.comp_len == 0u || frame.comp_len > frame.raw_len ||
        frame.flags > 1u || frame.reserved != 0u) {
        return false;
    }
    if (frame.flags == 0u) {
        if (frame.comp_len != frame.raw_len ||
            !dw_read_all_fd(cr->fd, cr->raw_buf, (size_t)frame.raw_len)) {
            return false;
        }
    } else {
        if (!dw_read_all_fd(cr->fd, cr->comp_buf, (size_t)frame.comp_len)) {
            return false;
        }
        /* Pass raw_len + 1 capacity so an oversized decompressed stream cannot silently truncate. */
        size_t decoded = compression_decode_buffer(cr->raw_buf,
                                                   (size_t)frame.raw_len + 1u,
                                                   cr->comp_buf,
                                                   (size_t)frame.comp_len,
                                                   NULL,
                                                   COMPRESSION_LZ4);
        if (decoded != (size_t)frame.raw_len) {
            return false;
        }
    }
    cr->raw_len = (size_t)frame.raw_len;
    cr->raw_pos = 0u;
    cr->total_raw += (uint64_t)frame.raw_len;
    cr->fnv64 = dw_fnv1a_update(cr->fnv64, cr->raw_buf, cr->raw_len);
    return true;
}

static bool dw_cr_read(DwChunkReader *cr, void *dst, size_t len) {
    uint8_t *p = (uint8_t *)dst;
    while (len > 0u) {
        if (cr->raw_pos == cr->raw_len) {
            if (!dw_cr_refill(cr)) {
                return false;
            }
        }
        size_t avail = cr->raw_len - cr->raw_pos;
        size_t take = (len < avail) ? len : avail;
        memcpy(p, cr->raw_buf + cr->raw_pos, take);
        cr->raw_pos += take;
        p += take;
        len -= take;
    }
    return true;
}

/* ============================================================================
 * Public FSEvents Metadata Helpers
 * ============================================================================ */

uint64_t dw_scan_cache_current_event_id(void) {
    return (uint64_t)FSEventsGetCurrentEventId();
}

bool dw_scan_cache_volume_uuid(uint64_t root_dev, uint8_t out_uuid[16]) {
    if (out_uuid == NULL) {
        return false;
    }
    memset(out_uuid, 0, 16u);
    CFUUIDRef uuid = FSEventsCopyUUIDForDevice((dev_t)(int32_t)(uint32_t)root_dev);
    if (uuid == NULL) {
        return false;
    }
    CFUUIDBytes b = CFUUIDGetUUIDBytes(uuid);
    CFRelease(uuid);
    out_uuid[0] = b.byte0;   out_uuid[1] = b.byte1;
    out_uuid[2] = b.byte2;   out_uuid[3] = b.byte3;
    out_uuid[4] = b.byte4;   out_uuid[5] = b.byte5;
    out_uuid[6] = b.byte6;   out_uuid[7] = b.byte7;
    out_uuid[8] = b.byte8;   out_uuid[9] = b.byte9;
    out_uuid[10] = b.byte10; out_uuid[11] = b.byte11;
    out_uuid[12] = b.byte12; out_uuid[13] = b.byte13;
    out_uuid[14] = b.byte14; out_uuid[15] = b.byte15;
    return true;
}

/* ============================================================================
 * Loaded Cache Representation & Strict Single-Tree Validation
 * ============================================================================ */

typedef struct DwLoadedCache {
    DwCacheHeader hdr;
    char logical_root[DW_PATH_MAX];
    char physical_root[DW_PATH_MAX];

    DwNode *nodes;
    size_t nodes_bytes;

    DwNodeId *dir_first_child;
    size_t dir_fc_bytes;

    uint64_t *dir_file_ids;
    size_t dir_ino_bytes;

    uint8_t *name_bytes;
    size_t name_total_bytes;

    DwSideColumn side[DW_SIDE_COUNT];

    DwCacheMtimePair *mtime_pairs;
    size_t mtime_bytes;

    DwCacheSharedRef *shared_refs;
    size_t shared_bytes;
} DwLoadedCache;

static void dw_loaded_cache_destroy(DwLoadedCache *c) {
    if (c == NULL) {
        return;
    }
    dw_platform_free_pages(c->nodes, c->nodes_bytes);
    dw_platform_free_pages(c->dir_first_child, c->dir_fc_bytes);
    dw_platform_free_pages(c->dir_file_ids, c->dir_ino_bytes);
    dw_platform_free_pages(c->name_bytes, c->name_total_bytes);
    for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
        free(c->side[k].ids);
        free(c->side[k].values);
    }
    dw_platform_free_pages(c->mtime_pairs, c->mtime_bytes);
    dw_platform_free_pages(c->shared_refs, c->shared_bytes);
    memset(c, 0, sizeof(*c));
}

static const char *dw_lc_name(const DwLoadedCache *c, uint32_t name_ref) {
    uint32_t blk = name_ref >> DW_NAME_BLOCK_SHIFT;
    uint32_t off = name_ref & (DW_NAME_BLOCK_LEN - 1u);
    return (const char *)(c->name_bytes + (size_t)blk * DW_NAME_BLOCK_LEN + (size_t)off);
}

static bool dw_lc_side_has(const DwSideColumn *col, DwNodeId id, uint64_t *out_val) {
    uint32_t lo = 0u;
    uint32_t hi = col->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (col->ids[mid] < id) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < col->count && col->ids[lo] == id) {
        if (out_val != NULL) {
            *out_val = col->values[lo];
        }
        return true;
    }
    return false;
}

static uint64_t dw_lc_side_find(const DwSideColumn *col, DwNodeId id) {
    uint64_t v = 0u;
    (void)dw_lc_side_has(col, id, &v);
    return v;
}

static bool dw_lc_mtime_has(const DwLoadedCache *c, DwNodeId id, uint32_t *out_mt) {
    uint32_t lo = 0u;
    uint32_t hi = c->hdr.mtime_pair_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (c->mtime_pairs[mid].id < id) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo < c->hdr.mtime_pair_count && c->mtime_pairs[lo].id == id) {
        if (out_mt != NULL) {
            *out_mt = c->mtime_pairs[lo].mtime;
        }
        return true;
    }
    return false;
}

static uint32_t dw_lc_mtime_find(const DwLoadedCache *c, DwNodeId id, uint32_t fallback) {
    uint32_t mt = fallback;
    (void)dw_lc_mtime_has(c, id, &mt);
    return mt;
}

static bool dw_compute_expected_payload_bytes(const DwCacheHeader *hdr, uint64_t *out_bytes) {
    if (hdr->node_count == 0u || hdr->dir_count == 0u || hdr->dir_count > hdr->node_count ||
        hdr->name_block_count == 0u || hdr->name_block_used == 0u ||
        hdr->name_block_used > DW_NAME_BLOCK_LEN ||
        hdr->mtime_pair_count > hdr->node_count ||
        hdr->logical_root_len == 0u || hdr->logical_root_len >= DW_PATH_MAX ||
        hdr->physical_root_len == 0u || hdr->physical_root_len >= DW_PATH_MAX) {
        return false;
    }
    uint64_t total = (uint64_t)hdr->logical_root_len + (uint64_t)hdr->physical_root_len;
    uint64_t add = 0u;

    if ((uint64_t)hdr->node_count > UINT64_MAX / sizeof(DwNode)) return false;
    add = (uint64_t)hdr->node_count * sizeof(DwNode);
    if (add > UINT64_MAX - total) return false;
    total += add;

    if ((uint64_t)hdr->dir_count > UINT64_MAX / (sizeof(DwNodeId) + sizeof(uint64_t))) return false;
    add = (uint64_t)hdr->dir_count * (sizeof(DwNodeId) + sizeof(uint64_t));
    if (add > UINT64_MAX - total) return false;
    total += add;

    if ((uint64_t)(hdr->name_block_count - 1u) > (UINT64_MAX - hdr->name_block_used) / DW_NAME_BLOCK_LEN) {
        return false;
    }
    add = (uint64_t)(hdr->name_block_count - 1u) * DW_NAME_BLOCK_LEN + (uint64_t)hdr->name_block_used;
    if (add > UINT64_MAX - total) return false;
    total += add;

    for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
        if (hdr->side_counts[k] > hdr->node_count) return false;
        add = (uint64_t)hdr->side_counts[k] * (sizeof(DwNodeId) + sizeof(uint64_t));
        if (add > UINT64_MAX - total) return false;
        total += add;
    }

    add = (uint64_t)hdr->mtime_pair_count * sizeof(DwCacheMtimePair);
    if (add > UINT64_MAX - total) return false;
    total += add;

    if ((uint64_t)hdr->shared_ref_count > UINT64_MAX / sizeof(DwCacheSharedRef)) return false;
    add = (uint64_t)hdr->shared_ref_count * sizeof(DwCacheSharedRef);
    if (add > UINT64_MAX - total) return false;
    total += add;

    *out_bytes = total;
    return true;
}

typedef enum DwPayloadLoadStatus {
    DW_PL_OK        = 0,
    DW_PL_CORRUPT   = 1,
    DW_PL_OOM       = 2,
    DW_PL_MISMATCH  = 3,
    DW_PL_CANCELLED = 4
} DwPayloadLoadStatus;

static DwPayloadLoadStatus dw_validate_loaded_cache(const DwLoadedCache *c,
                                                    const DW_ATOMIC_U32 *cancel_requested) {
    const uint32_t N = c->hdr.node_count;
    const uint32_t D = c->hdr.dir_count;
    if (N == 0u || D == 0u || D > N) {
        return DW_PL_CORRUPT;
    }
    if (c->name_bytes[0] != '\0') {
        return DW_PL_CORRUPT;
    }
    for (uint32_t b = 0u; b < c->hdr.name_block_count; b++) {
        size_t blen = (b + 1u < c->hdr.name_block_count)
                          ? DW_NAME_BLOCK_LEN
                          : (size_t)c->hdr.name_block_used;
        if (c->name_bytes[(size_t)b * DW_NAME_BLOCK_LEN + blen - 1u] != '\0') {
            return DW_PL_CORRUPT;
        }
    }

    if ((c->nodes[0].attrs & DW_FLAG_DIR) == 0u ||
        c->nodes[0].parent != DW_NODE_NONE ||
        c->nodes[0].next_sibling != DW_NODE_NONE ||
        c->nodes[0].alloc_or_dir != 0u) {
        return DW_PL_CORRUPT;
    }

    for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
        const DwSideColumn *col = &c->side[k];
        for (uint32_t i = 0u; i < col->count; i++) {
            if (col->ids[i] >= N || (i > 0u && col->ids[i] <= col->ids[i - 1u])) {
                return DW_PL_CORRUPT;
            }
        }
    }
    for (uint32_t i = 0u; i < c->hdr.mtime_pair_count; i++) {
        if (c->mtime_pairs[i].id >= N ||
            (i > 0u && c->mtime_pairs[i].id <= c->mtime_pairs[i - 1u].id)) {
            return DW_PL_CORRUPT;
        }
    }

    uint8_t *dir_seen = (uint8_t *)calloc((size_t)(D / 8u) + 1u, 1u);
    if (dir_seen == NULL) {
        return DW_PL_OOM;
    }
    uint32_t dir_found = 0u;
    uint32_t side_alloc_needed = 0u;
    uint32_t side_logical_needed = 0u;
    uint32_t side_private_needed = 0u;
    uint32_t mtime_needed = 0u;
    DwPayloadLoadStatus st = DW_PL_OK;

    for (uint32_t i = 0u; i < N; i++) {
        if ((i & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            st = DW_PL_CANCELLED;
            break;
        }
        const DwNode *n = &c->nodes[i];
        if (i == 0u) {
            if (n->parent != DW_NODE_NONE) { st = DW_PL_CORRUPT; break; }
        } else {
            if (n->parent >= N || n->parent == i || (c->nodes[n->parent].attrs & DW_FLAG_DIR) == 0u) {
                st = DW_PL_CORRUPT;
                break;
            }
        }
        if (n->next_sibling != DW_NODE_NONE && (n->next_sibling >= N || n->next_sibling == i)) {
            st = DW_PL_CORRUPT;
            break;
        }
        uint32_t blk = n->name_ref >> DW_NAME_BLOCK_SHIFT;
        uint32_t off = n->name_ref & (DW_NAME_BLOCK_LEN - 1u);
        if (blk >= c->hdr.name_block_count ||
            (blk + 1u == c->hdr.name_block_count && off >= c->hdr.name_block_used)) {
            st = DW_PL_CORRUPT;
            break;
        }
        if (off > 0u && c->name_bytes[(size_t)blk * DW_NAME_BLOCK_LEN + (size_t)off - 1u] != '\0') {
            st = DW_PL_CORRUPT;
            break;
        }
        if (n->logical_size == DW_WIDE_U32) {
            if (!dw_lc_side_has(&c->side[DW_SIDE_LOGICAL], i, NULL)) { st = DW_PL_CORRUPT; break; }
            side_logical_needed++;
        }
        if ((n->attrs & DW_ATTR_MTIME) != 0u) {
            if (!dw_lc_mtime_has(c, i, NULL)) { st = DW_PL_CORRUPT; break; }
            mtime_needed++;
        }
        if ((n->attrs & DW_FLAG_DIR) != 0u) {
            uint32_t didx = n->alloc_or_dir;
            if (didx >= D || (dir_seen[didx >> 3] & (uint8_t)(1u << (didx & 7u))) != 0u) {
                st = DW_PL_CORRUPT;
                break;
            }
            dir_seen[didx >> 3] |= (uint8_t)(1u << (didx & 7u));
            dir_found++;
        } else {
            if (n->alloc_or_dir == DW_WIDE_U32) {
                if (!dw_lc_side_has(&c->side[DW_SIDE_ALLOC], i, NULL)) { st = DW_PL_CORRUPT; break; }
                side_alloc_needed++;
            }
            if ((n->attrs & DW_ATTR_PRIVATE_SIDE) != 0u) {
                if (!dw_lc_side_has(&c->side[DW_SIDE_PRIVATE], i, NULL)) { st = DW_PL_CORRUPT; break; }
                side_private_needed++;
            }
        }
    }
    free(dir_seen);
    if (st != DW_PL_OK) {
        return st;
    }
    if (dir_found != D ||
        side_alloc_needed != c->side[DW_SIDE_ALLOC].count ||
        side_logical_needed != c->side[DW_SIDE_LOGICAL].count ||
        side_private_needed != c->side[DW_SIDE_PRIVATE].count ||
        mtime_needed != c->hdr.mtime_pair_count) {
        return DW_PL_CORRUPT;
    }

    for (uint32_t d = 0u; d < D; d++) {
        DwNodeId fc = c->dir_first_child[d];
        if (fc != DW_NODE_NONE && fc >= N) {
            return DW_PL_CORRUPT;
        }
    }

    for (uint32_t i = 0u; i < c->hdr.shared_ref_count; i++) {
        const DwCacheSharedRef *r = &c->shared_refs[i];
        if (r->node_id >= N ||
            (r->kind != DW_SHARED_KIND_HARDLINK &&
             r->kind != DW_SHARED_KIND_CLONE &&
             r->kind != DW_SHARED_KIND_PARTIAL) ||
            (c->nodes[r->node_id].attrs & DW_FLAG_DIR) != 0u) {
            return DW_PL_CORRUPT;
        }
        if (i > 0u) {
            const DwCacheSharedRef *prev = &c->shared_refs[i - 1u];
            if (r->node_id < prev->node_id ||
                (r->node_id == prev->node_id && r->kind <= prev->kind)) {
                return DW_PL_CORRUPT;
            }
        }
    }

    size_t vis_bytes = (size_t)(N / 8u) + 1u;
    uint8_t *visited = (uint8_t *)dw_platform_alloc_pages(vis_bytes);
    size_t st_cap = 256u;
    size_t st_sp = 0u;
    DwNodeId *stack = (DwNodeId *)malloc(st_cap * sizeof(*stack));
    if (!visited || !stack) {
        dw_platform_free_pages(visited, vis_bytes);
        free(stack);
        return DW_PL_OOM;
    }

    visited[0] |= 1u;
    stack[st_sp++] = 0u;
    uint32_t vis_count = 1u;
    while (st_sp > 0u && st == DW_PL_OK) {
        if ((vis_count & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            st = DW_PL_CANCELLED;
            break;
        }
        DwNodeId cur = stack[--st_sp];
        uint32_t didx = c->nodes[cur].alloc_or_dir;
        for (DwNodeId ch = c->dir_first_child[didx];
             ch != DW_NODE_NONE;
             ch = c->nodes[ch].next_sibling) {
            if (c->nodes[ch].parent != cur ||
                (visited[ch >> 3] & (uint8_t)(1u << (ch & 7u))) != 0u) {
                st = DW_PL_CORRUPT;
                break;
            }
            visited[ch >> 3] |= (uint8_t)(1u << (ch & 7u));
            vis_count++;
            if ((c->nodes[ch].attrs & DW_FLAG_DIR) != 0u) {
                if (st_sp == st_cap) {
                    if (st_cap > SIZE_MAX / 2u / sizeof(*stack)) {
                        st = DW_PL_OOM;
                        break;
                    }
                    size_t ncap = st_cap * 2u;
                    DwNodeId *grown = (DwNodeId *)realloc(stack, ncap * sizeof(*grown));
                    if (!grown) {
                        st = DW_PL_OOM;
                        break;
                    }
                    stack = grown;
                    st_cap = ncap;
                }
                stack[st_sp++] = ch;
            }
        }
    }
    dw_platform_free_pages(visited, vis_bytes);
    free(stack);
    if (st != DW_PL_OK) {
        return st;
    }
    return (vis_count == N) ? DW_PL_OK : DW_PL_CORRUPT;
}

typedef enum DwHeaderCheckResult {
    DW_HDR_OK       = 0,
    DW_HDR_MISMATCH = 1,
    DW_HDR_CORRUPT  = 2
} DwHeaderCheckResult;

static DwHeaderCheckResult dw_open_and_check_header(const char *cache_path,
                                                    const DwScanOptions *opts,
                                                    uint64_t root_dev,
                                                    uint64_t root_file_id,
                                                    const uint8_t live_uuid[16],
                                                    const DwVolumeStats *live_volume,
                                                    bool live_fda,
                                                    bool live_snapshots_probed,
                                                    uint32_t live_snapshot_count,
                                                    uint64_t live_snapshot_fingerprint,
                                                    int *out_fd,
                                                    DwCacheHeader *out_hdr) {
    *out_fd = -1;
    memset(out_hdr, 0, sizeof(*out_hdr));

    int fd = open(cache_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return DW_HDR_MISMATCH;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        (void)close(fd);
        return DW_HDR_MISMATCH;
    }

    DwCacheHeader hdr;
    if (!dw_read_all_fd(fd, &hdr, sizeof(hdr))) {
        (void)close(fd);
        return DW_HDR_CORRUPT;
    }
    uint64_t expect_hdr_fnv =
        dw_fnv1a_update(dw_fnv1a_init(), &hdr, offsetof(DwCacheHeader, header_fnv64));
    if (hdr.magic != DW_CACHE_MAGIC ||
        hdr.version != DW_CACHE_VERSION ||
        hdr.endian_tag != DW_CACHE_ENDIAN_TAG ||
        hdr.header_size != sizeof(DwCacheHeader) ||
        hdr.node_sizeof != sizeof(DwNode) ||
        hdr.shared_sizeof != sizeof(DwCacheSharedRef) ||
        hdr.header_fnv64 != expect_hdr_fnv) {
        (void)close(fd);
        return DW_HDR_CORRUPT;
    }

    uint64_t expected_payload = 0u;
    if (!dw_compute_expected_payload_bytes(&hdr, &expected_payload) ||
        expected_payload != hdr.payload_uncompressed_bytes) {
        (void)close(fd);
        return DW_HDR_CORRUPT;
    }

    /* Require exact snapshot identity and exact root_dev match (P0-5, P0-6). */
    if (live_volume->is_apfs && !live_snapshots_probed) {
        (void)close(fd);
        return DW_HDR_MISMATCH;
    }
    if (hdr.opts_bits != dw_pack_opts_bits(opts) ||
        hdr.max_depth != opts->max_depth ||
        hdr.root_dev != root_dev ||
        hdr.root_file_id != root_file_id ||
        hdr.root_file_id == 0u ||
        memcmp(hdr.fsevents_uuid, live_uuid, 16u) != 0 ||
        (hdr.fda_granted != 0u) != live_fda ||
        (hdr.snapshots_probed != 0u) != live_snapshots_probed ||
        hdr.snapshot_count != live_snapshot_count ||
        hdr.snapshot_fingerprint != live_snapshot_fingerprint ||
        (hdr.is_apfs != 0u) != live_volume->is_apfs ||
        (hdr.is_volume_root_scan != 0u) != live_volume->is_volume_root_scan ||
        (hdr.supports_clone_mapping != 0u) != live_volume->supports_clone_mapping) {
        (void)close(fd);
        return DW_HDR_MISMATCH;
    }

    *out_fd = fd;
    *out_hdr = hdr;
    return DW_HDR_OK;
}

static DwPayloadLoadStatus dw_load_cache_payload(int fd,
                                                 const DwCacheHeader *hdr,
                                                 const char *logical_root,
                                                 const char *physical_root,
                                                 const DW_ATOMIC_U32 *cancel_requested,
                                                 DwLoadedCache *out) {
    memset(out, 0, sizeof(*out));
    if ((uint64_t)hdr->node_count > SIZE_MAX / sizeof(DwNode) ||
        (uint64_t)hdr->dir_count > SIZE_MAX / sizeof(uint64_t) ||
        (uint64_t)(hdr->name_block_count - 1u) > (SIZE_MAX - hdr->name_block_used) / DW_NAME_BLOCK_LEN ||
        (uint64_t)hdr->mtime_pair_count > SIZE_MAX / sizeof(DwCacheMtimePair) ||
        (uint64_t)hdr->shared_ref_count > SIZE_MAX / sizeof(DwCacheSharedRef)) {
        return DW_PL_CORRUPT;
    }

    out->hdr = *hdr;
    out->nodes_bytes = (size_t)hdr->node_count * sizeof(DwNode);
    out->dir_fc_bytes = (size_t)hdr->dir_count * sizeof(DwNodeId);
    out->dir_ino_bytes = (size_t)hdr->dir_count * sizeof(uint64_t);
    out->name_total_bytes =
        (size_t)(hdr->name_block_count - 1u) * DW_NAME_BLOCK_LEN + (size_t)hdr->name_block_used;
    out->mtime_bytes = (size_t)hdr->mtime_pair_count * sizeof(DwCacheMtimePair);
    out->shared_bytes = (size_t)hdr->shared_ref_count * sizeof(DwCacheSharedRef);

    DwChunkReader cr;
    if (!dw_cr_init(&cr, fd, cancel_requested)) {
        return DW_PL_OOM;
    }

    DwPayloadLoadStatus st = DW_PL_OK;
    if (!dw_cr_read(&cr, out->logical_root, hdr->logical_root_len) ||
        !dw_cr_read(&cr, out->physical_root, hdr->physical_root_len)) {
        st = cr.cancelled ? DW_PL_CANCELLED : DW_PL_CORRUPT;
    }
    if (st == DW_PL_OK) {
        out->logical_root[hdr->logical_root_len] = '\0';
        out->physical_root[hdr->physical_root_len] = '\0';
        if (strcmp(out->logical_root, logical_root) != 0 ||
            strcmp(out->physical_root, physical_root) != 0) {
            st = DW_PL_MISMATCH;
        }
    }

    if (st == DW_PL_OK) {
        out->nodes = (DwNode *)dw_platform_alloc_pages(out->nodes_bytes);
        out->dir_first_child = (DwNodeId *)dw_platform_alloc_pages(out->dir_fc_bytes);
        out->dir_file_ids = (uint64_t *)dw_platform_alloc_pages(out->dir_ino_bytes);
        out->name_bytes = (uint8_t *)dw_platform_alloc_pages(out->name_total_bytes);
        if (!out->nodes || !out->dir_first_child || !out->dir_file_ids || !out->name_bytes) {
            st = DW_PL_OOM;
        }
    }
    if (st == DW_PL_OK) {
        if (!dw_cr_read(&cr, out->nodes, out->nodes_bytes) ||
            !dw_cr_read(&cr, out->dir_first_child, out->dir_fc_bytes) ||
            !dw_cr_read(&cr, out->dir_file_ids, out->dir_ino_bytes) ||
            !dw_cr_read(&cr, out->name_bytes, out->name_total_bytes)) {
            st = cr.cancelled ? DW_PL_CANCELLED : DW_PL_CORRUPT;
        }
    }
    for (int k = 0; st == DW_PL_OK && k < (int)DW_SIDE_COUNT; k++) {
        uint32_t sc = hdr->side_counts[k];
        if (sc > 0u) {
            out->side[k].ids = (DwNodeId *)malloc((size_t)sc * sizeof(DwNodeId));
            out->side[k].values = (uint64_t *)malloc((size_t)sc * sizeof(uint64_t));
            if (!out->side[k].ids || !out->side[k].values) {
                st = DW_PL_OOM;
                break;
            }
            out->side[k].count = sc;
            out->side[k].cap = sc;
            if (!dw_cr_read(&cr, out->side[k].ids, (size_t)sc * sizeof(DwNodeId)) ||
                !dw_cr_read(&cr, out->side[k].values, (size_t)sc * sizeof(uint64_t))) {
                st = cr.cancelled ? DW_PL_CANCELLED : DW_PL_CORRUPT;
                break;
            }
        }
    }
    if (st == DW_PL_OK && out->mtime_bytes > 0u) {
        out->mtime_pairs = (DwCacheMtimePair *)dw_platform_alloc_pages(out->mtime_bytes);
        if (out->mtime_pairs == NULL) {
            st = DW_PL_OOM;
        } else if (!dw_cr_read(&cr, out->mtime_pairs, out->mtime_bytes)) {
            st = cr.cancelled ? DW_PL_CANCELLED : DW_PL_CORRUPT;
        }
    }
    if (st == DW_PL_OK && out->shared_bytes > 0u) {
        out->shared_refs = (DwCacheSharedRef *)dw_platform_alloc_pages(out->shared_bytes);
        if (out->shared_refs == NULL) {
            st = DW_PL_OOM;
        } else if (!dw_cr_read(&cr, out->shared_refs, out->shared_bytes)) {
            st = cr.cancelled ? DW_PL_CANCELLED : DW_PL_CORRUPT;
        }
    }

    if (st == DW_PL_OK) {
        /* Require exact frame exhaustion, exact hash, and physical EOF (P1-19). */
        uint8_t trailing = 0u;
        ssize_t extra_rc = read(fd, &trailing, 1u);
        if (cr.raw_pos != cr.raw_len ||
            cr.total_raw != hdr->payload_uncompressed_bytes ||
            cr.fnv64 != hdr->payload_fnv64 ||
            extra_rc != 0) {
            st = DW_PL_CORRUPT;
        }
    }
    dw_cr_destroy(&cr);

    if (st == DW_PL_OK) {
        st = dw_validate_loaded_cache(out, cancel_requested);
    }
    if (st != DW_PL_OK) {
        dw_loaded_cache_destroy(out);
    }
    return st;
}

/* ============================================================================
 * macOS FSEvents Query (WatchRoot + Unique Per-Query FIFO Barrier)
 * ============================================================================ */

typedef struct DwDirtyPath {
    char *rel_path; /* Relative to watch_root ("" means root itself) */
    bool recursive;
} DwDirtyPath;

typedef struct DwFseQueryCtx {
    dispatch_semaphore_t hist_sem;
    dispatch_semaphore_t barrier_sem;
    const char *watch_root;
    size_t watch_root_len;
    const char *barrier_dir;
    size_t barrier_dir_len;
    bool root_is_slash;
    bool fold_data_prefix;
    bool use_barrier;

    bool hist_done;
    DW_ATOMIC_U32 barrier_armed;
    bool barrier_signaled;
    bool force_full;
    bool root_changed;

    DwDirtyPath *items;
    uint32_t count;
    uint32_t cap;
} DwFseQueryCtx;

static bool dw_fse_add_dirty(DwFseQueryCtx *q, const char *rel, size_t rel_len, bool recursive) {
    if (q->force_full) {
        return true;
    }
    if (q->count >= DW_CACHE_MAX_DIRTY_DIRS) {
        q->force_full = true;
        return false;
    }
    if (q->count == q->cap) {
        uint32_t next_cap = (q->cap == 0u) ? 128u : q->cap * 2u;
        DwDirtyPath *grown = (DwDirtyPath *)realloc(q->items, (size_t)next_cap * sizeof(*grown));
        if (grown == NULL) {
            q->force_full = true;
            return false;
        }
        q->items = grown;
        q->cap = next_cap;
    }
    char *dup = (char *)malloc(rel_len + 1u);
    if (dup == NULL) {
        q->force_full = true;
        return false;
    }
    if (rel_len > 0u) {
        memcpy(dup, rel, rel_len);
    }
    dup[rel_len] = '\0';
    q->items[q->count].rel_path = dup;
    q->items[q->count].recursive = recursive;
    q->count++;
    return true;
}

static bool dw_path_is_same_or_descendant(const char *path,
                                          size_t path_len,
                                          const char *prefix,
                                          size_t prefix_len) {
    if (prefix_len == 1u && prefix[0] == '/') {
        return path_len >= 1u && path[0] == '/';
    }
    if (path_len < prefix_len) {
        return false;
    }
    if (memcmp(path, prefix, prefix_len) != 0) {
        return false;
    }
    return path_len == prefix_len || path[prefix_len] == '/';
}

static bool dw_path_is_proper_ancestor(const char *path,
                                       size_t path_len,
                                       const char *target,
                                       size_t target_len) {
    if (path_len == 1u && path[0] == '/') {
        return target_len > 1u && target[0] == '/';
    }
    return path_len < target_len &&
           memcmp(path, target, path_len) == 0 &&
           target[path_len] == '/';
}

static void dw_fse_callback(ConstFSEventStreamRef stream_ref,
                            void *client_info,
                            size_t num_events,
                            void *event_paths_raw,
                            const FSEventStreamEventFlags event_flags[],
                            const FSEventStreamEventId event_ids[]) {
    (void)stream_ref;
    (void)event_ids;
    DwFseQueryCtx *q = (DwFseQueryCtx *)client_info;
    char **paths = (char **)event_paths_raw;

    for (size_t i = 0u; i < num_events; i++) {
        const FSEventStreamEventFlags fl = event_flags[i];
        if ((fl & kFSEventStreamEventFlagHistoryDone) != 0u) {
            if (!q->hist_done) {
                q->hist_done = true;
                dispatch_semaphore_signal(q->hist_sem);
            }
            continue;
        }

        /* Check global invalidation flags BEFORE any barrier filtering (P0-12). */
        if ((fl & (kFSEventStreamEventFlagEventIdsWrapped |
                   kFSEventStreamEventFlagRootChanged |
                   kFSEventStreamEventFlagUserDropped |
                   kFSEventStreamEventFlagKernelDropped)) != 0u) {
            if ((fl & kFSEventStreamEventFlagRootChanged) != 0u) {
                q->root_changed = true;
            }
            q->force_full = true;
            continue;
        }

        const char *p = (paths[i] != NULL) ? paths[i] : "";
        size_t plen = strlen(p);
        while (plen > 1u && p[plen - 1u] == '/') {
            plen--;
        }

        /* Fold /System/Volumes/Data prefix only when watch_root uses the folded namespace (P0-11). */
        if (q->fold_data_prefix) {
            static const char k_data_pfx[] = "/System/Volumes/Data";
            const size_t k_data_len = sizeof(k_data_pfx) - 1u;
            if (plen >= k_data_len && memcmp(p, k_data_pfx, k_data_len) == 0 &&
                (plen == k_data_len || p[k_data_len] == '/')) {
                if (plen == k_data_len) {
                    p = "/";
                    plen = 1u;
                } else {
                    p += k_data_len;
                    plen -= k_data_len;
                }
            }
        }

        /* Detect our unique per-query barrier directory ONLY after barrier_armed == 1 (P0-12). */
        if (q->use_barrier && q->barrier_dir_len > 0u &&
            dw_path_is_same_or_descendant(p, plen, q->barrier_dir, q->barrier_dir_len)) {
            if (atomic_load_explicit(&q->barrier_armed, memory_order_acquire) != 0u &&
                !q->barrier_signaled) {
                q->barrier_signaled = true;
                dispatch_semaphore_signal(q->barrier_sem);
            }
            /* Our own temporary barrier dir is removed right after query; never record it as dirty. */
            continue;
        }

        const bool is_mount_ev =
            (fl & (kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount)) != 0u;
        const bool is_recursive = ((fl & kFSEventStreamEventFlagMustScanSubDirs) != 0u);

        if (dw_path_is_proper_ancestor(p, plen, q->watch_root, q->watch_root_len)) {
            if (is_recursive || is_mount_ev) {
                q->force_full = true;
            }
            continue;
        }

        if (!dw_path_is_same_or_descendant(p, plen, q->watch_root, q->watch_root_len)) {
            continue;
        }

        const char *rel = "";
        size_t rel_len = 0u;
        if (q->root_is_slash) {
            if (plen > 1u) {
                rel = p + 1u;
                rel_len = plen - 1u;
            }
        } else if (plen > q->watch_root_len) {
            rel = p + q->watch_root_len + 1u;
            rel_len = plen - q->watch_root_len - 1u;
        }

        /* Mount/unmount events must refresh the containing parent so boundaries are re-checked (P0-10). */
        if (is_mount_ev) {
            if (rel_len == 0u) {
                q->force_full = true;
                continue;
            }
            size_t parent_len = rel_len;
            while (parent_len > 0u && rel[parent_len - 1u] != '/') {
                parent_len--;
            }
            if (parent_len > 0u) {
                parent_len--; /* strip trailing '/' */
            }
            (void)dw_fse_add_dirty(q, rel, parent_len, false);
            continue;
        }

        if (rel_len == 0u && is_recursive) {
            q->force_full = true;
            continue;
        }
        (void)dw_fse_add_dirty(q, rel, rel_len, is_recursive);
    }
}

static int dw_dirty_path_cmp(const void *a, const void *b) {
    const DwDirtyPath *da = (const DwDirtyPath *)a;
    const DwDirtyPath *db = (const DwDirtyPath *)b;
    int cmp = strcmp(da->rel_path, db->rel_path);
    if (cmp != 0) {
        return cmp;
    }
    return (db->recursive ? 1 : 0) - (da->recursive ? 1 : 0);
}

static void dw_dirty_paths_dedup(DwDirtyPath *items, uint32_t *io_count) {
    uint32_t n = *io_count;
    if (n <= 1u) {
        return;
    }
    qsort(items, n, sizeof(DwDirtyPath), dw_dirty_path_cmp);

    uint32_t out = 0u;
    const char *rec_prefix = NULL;
    size_t rec_len = 0u;

    for (uint32_t i = 0u; i < n; i++) {
        const char *cur = items[i].rel_path;
        size_t clen = strlen(cur);

        if (out > 0u && strcmp(items[out - 1u].rel_path, cur) == 0) {
            if (items[i].recursive) {
                items[out - 1u].recursive = true;
            }
            free(items[i].rel_path);
            continue;
        }

        if (rec_prefix != NULL && clen > rec_len &&
            memcmp(cur, rec_prefix, rec_len) == 0 && cur[rec_len] == '/') {
            free(items[i].rel_path);
            continue;
        }

        items[out++] = items[i];
        if (items[out - 1u].recursive) {
            rec_prefix = items[out - 1u].rel_path;
            rec_len = clen;
        } else {
            rec_prefix = NULL;
            rec_len = 0u;
        }
    }
    *io_count = out;
}

static void dw_dirty_paths_free(DwDirtyPath *items, uint32_t count) {
    for (uint32_t i = 0u; i < count; i++) {
        free(items[i].rel_path);
    }
    free(items);
}

/* Normalize watch_root into a consistent namespace verified by (dev, ino) (P0-11). */
static bool dw_compute_watch_root(const char *logical_root,
                                  uint64_t root_dev,
                                  uint64_t root_file_id,
                                  char out_watch[DW_PATH_MAX],
                                  bool *out_fold_data) {
    size_t len = strlen(logical_root);
    if (len == 0u || len >= DW_PATH_MAX) {
        return false;
    }
    if (len == 1u && logical_root[0] == '/') {
        out_watch[0] = '/';
        out_watch[1] = '\0';
        *out_fold_data = true;
        return true;
    }

    static const char k_data_pfx[] = "/System/Volumes/Data";
    const size_t k_data_len = sizeof(k_data_pfx) - 1u;
    if (len > k_data_len && memcmp(logical_root, k_data_pfx, k_data_len) == 0 &&
        logical_root[k_data_len] == '/') {
        const char *folded = logical_root + k_data_len;
        struct stat st;
        if (stat(folded, &st) == 0 &&
            (uint64_t)(uint32_t)st.st_dev == root_dev &&
            (uint64_t)st.st_ino == root_file_id) {
            size_t flen = strlen(folded);
            if (flen < DW_PATH_MAX) {
                memcpy(out_watch, folded, flen + 1u);
                *out_fold_data = true;
                return true;
            }
        }
        /* Non-firmlinked path inside /System/Volumes/Data: keep explicit prefix, do NOT fold. */
        memcpy(out_watch, logical_root, len + 1u);
        *out_fold_data = false;
        return true;
    }

    memcpy(out_watch, logical_root, len + 1u);
    *out_fold_data = true;
    return true;
}

static bool dw_fsevents_query_changes(const char *logical_root,
                                      const char *cache_dir,
                                      uint64_t root_dev,
                                      uint64_t root_file_id,
                                      uint64_t since_event_id,
                                      const DW_ATOMIC_U32 *cancel_requested,
                                      DwDirtyPath **out_items,
                                      uint32_t *out_count,
                                      uint64_t *out_new_event_id,
                                      bool *out_root_changed) {
    *out_items = NULL;
    *out_count = 0u;
    *out_new_event_id = 0u;
    if (out_root_changed != NULL) {
        *out_root_changed = false;
    }

    if (since_event_id == 0u || since_event_id == (uint64_t)kFSEventStreamEventIdSinceNow ||
        dw_is_cancelled(cancel_requested)) {
        return false;
    }

    char watch_root[DW_PATH_MAX];
    bool fold_data = true;
    if (!dw_compute_watch_root(logical_root, root_dev, root_file_id, watch_root, &fold_data)) {
        return false;
    }
    const size_t watch_root_len = strlen(watch_root);

    /*
     * Create a unique per-query barrier directory so concurrent DiskWhere
     * processes can never satisfy each other's barrier (P0-12). Prefer /tmp
     * when it is on root_dev and outside watch_root so home-folder scans do
     * not self-dirty their own cache parent (P1-28).
     */
    char barrier_tmpl[DW_PATH_MAX];
    char unique_barrier[DW_PATH_MAX];
    char real_barrier[DW_PATH_MAX];
    unique_barrier[0] = '\0';
    real_barrier[0] = '\0';
    bool use_barrier = false;
    bool barrier_inside_root = false;

    const char *barrier_parents[2] = { "/tmp", cache_dir };
    for (int bp = 0; bp < 2 && !use_barrier; bp++) {
        const char *parent = barrier_parents[bp];
        if (parent == NULL || parent[0] == '\0') {
            continue;
        }
        char real_parent[DW_PATH_MAX];
        if (realpath(parent, real_parent) == NULL) {
            continue;
        }
        struct stat pst;
        if (stat(real_parent, &pst) != 0 || (uint64_t)(uint32_t)pst.st_dev != root_dev) {
            continue;
        }
        /* For bp == 0 (/tmp), prefer it only if outside watch_root (else fall back to cache_dir). */
        if (bp == 0 && dw_path_is_same_or_descendant(real_parent, strlen(real_parent),
                                                     watch_root, watch_root_len)) {
            continue;
        }
        int bn = snprintf(barrier_tmpl, sizeof(barrier_tmpl), "%s/.dw-fse-barrier-XXXXXX", real_parent);
        if (bn <= 0 || (size_t)bn >= sizeof(barrier_tmpl)) {
            continue;
        }
        if (mkdtemp(barrier_tmpl) != NULL) {
            memcpy(unique_barrier, barrier_tmpl, strlen(barrier_tmpl) + 1u);
            if (realpath(unique_barrier, real_barrier) != NULL) {
                /* Match fold_data namespace for barrier_dir comparison in callback. */
                if (fold_data) {
                    static const char k_dp[] = "/System/Volumes/Data";
                    const size_t k_dl = sizeof(k_dp) - 1u;
                    if (strncmp(real_barrier, k_dp, k_dl) == 0 && real_barrier[k_dl] == '/') {
                        memmove(real_barrier, real_barrier + k_dl, strlen(real_barrier + k_dl) + 1u);
                    }
                }
                use_barrier = true;
                barrier_inside_root = dw_path_is_same_or_descendant(
                    real_barrier, strlen(real_barrier), watch_root, watch_root_len);
            } else {
                (void)rmdir(unique_barrier);
                unique_barrier[0] = '\0';
            }
        }
    }

    DwFseQueryCtx q;
    memset(&q, 0, sizeof(q));
    q.hist_sem = dispatch_semaphore_create(0);
    q.barrier_sem = dispatch_semaphore_create(0);
    q.watch_root = watch_root;
    q.watch_root_len = watch_root_len;
    q.barrier_dir = real_barrier;
    q.barrier_dir_len = use_barrier ? strlen(real_barrier) : 0u;
    q.root_is_slash = (watch_root_len == 1u && watch_root[0] == '/');
    q.fold_data_prefix = fold_data;
    q.use_barrier = use_barrier;
    atomic_store_explicit(&q.barrier_armed, 0u, memory_order_relaxed);

    CFStringRef watch_strs[2] = { NULL, NULL };
    CFIndex watch_count = 1;
    watch_strs[0] = CFStringCreateWithCString(kCFAllocatorDefault, watch_root, kCFStringEncodingUTF8);
    if (use_barrier && !barrier_inside_root) {
        watch_strs[1] = CFStringCreateWithCString(kCFAllocatorDefault, real_barrier, kCFStringEncodingUTF8);
        watch_count = 2;
    }
    if (watch_strs[0] == NULL || (watch_count == 2 && watch_strs[1] == NULL)) {
        if (watch_strs[0]) CFRelease(watch_strs[0]);
        if (watch_strs[1]) CFRelease(watch_strs[1]);
        dispatch_release(q.hist_sem);
        dispatch_release(q.barrier_sem);
        if (unique_barrier[0] != '\0') (void)rmdir(unique_barrier);
        return false;
    }

    CFArrayRef watch_arr = CFArrayCreate(kCFAllocatorDefault,
                                         (const void **)watch_strs,
                                         watch_count,
                                         &kCFTypeArrayCallBacks);
    FSEventStreamContext sctx = { 0, &q, NULL, NULL, NULL };

    uint64_t pre_stream_id = (uint64_t)FSEventsGetCurrentEventId();
    FSEventStreamCreateFlags create_flags =
        kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot;
#if defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 101500
    create_flags |= kFSEventStreamCreateFlagFullHistory;
#endif
    FSEventStreamRef stream = FSEventStreamCreate(
        kCFAllocatorDefault,
        dw_fse_callback,
        &sctx,
        watch_arr,
        (FSEventStreamEventId)since_event_id,
        0.0,
        create_flags);

    bool ok = false;
    uint64_t new_event_id = pre_stream_id;

    if (stream != NULL) {
        dispatch_queue_t dq = dispatch_queue_create("com.diskwhere.fsevents", DISPATCH_QUEUE_SERIAL);
        FSEventStreamSetDispatchQueue(stream, dq);
        if (FSEventStreamStart(stream)) {
            /* Poll semaphore in short slices so cancellation responds quickly (P1-24). */
            long hrc = 1;
            for (int w = 0; w < 60 && !dw_is_cancelled(cancel_requested); w++) {
                hrc = dispatch_semaphore_wait(
                    q.hist_sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)50 * NSEC_PER_MSEC));
                if (hrc == 0) {
                    break;
                }
            }
            if (hrc == 0 && !dw_is_cancelled(cancel_requested)) {
                if (use_barrier) {
                    /* Arm barrier strictly after HistoryDone, then require probe open success (P0-12). */
                    atomic_store_explicit(&q.barrier_armed, 1u, memory_order_release);
                    new_event_id = (uint64_t)FSEventsGetCurrentEventId();
                    char probe_file[DW_PATH_MAX];
                    int pn = snprintf(probe_file, sizeof(probe_file), "%s/.probe", unique_barrier);
                    bool probe_created = false;
                    if (pn > 0 && (size_t)pn < sizeof(probe_file)) {
                        int pfd = open(probe_file,
                                       O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC,
                                       0600);
                        if (pfd >= 0) {
                            (void)close(pfd);
                            (void)unlink(probe_file);
                            probe_created = true;
                        }
                    }
                    if (probe_created) {
                        long brc = 1;
                        for (int w = 0; w < 20 && !dw_is_cancelled(cancel_requested); w++) {
                            brc = dispatch_semaphore_wait(
                                q.barrier_sem,
                                dispatch_time(DISPATCH_TIME_NOW, (int64_t)50 * NSEC_PER_MSEC));
                            if (brc == 0) {
                                break;
                            }
                        }
                        ok = (brc == 0);
                    }
                } else {
                    FSEventStreamFlushSync(stream);
                    ok = true;
                }
            }
            FSEventStreamStop(stream);
        }
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_sync(dq, ^{});
        dispatch_release(dq);
    }

    CFRelease(watch_arr);
    if (watch_strs[0]) CFRelease(watch_strs[0]);
    if (watch_strs[1]) CFRelease(watch_strs[1]);
    dispatch_release(q.hist_sem);
    dispatch_release(q.barrier_sem);
    if (unique_barrier[0] != '\0') {
        (void)rmdir(unique_barrier);
    }

    if (out_root_changed != NULL && q.root_changed) {
        *out_root_changed = true;
    }

    /* Reject regressed checkpoints instead of silently reusing since_event_id (P0-13). */
    if (!ok || q.force_full || new_event_id < since_event_id || dw_is_cancelled(cancel_requested)) {
        dw_dirty_paths_free(q.items, q.count);
        return false;
    }

    dw_dirty_paths_dedup(q.items, &q.count);
    *out_items = q.items;
    *out_count = q.count;
    *out_new_event_id = new_event_id;
    return true;
}

/* ============================================================================
 * O(1) Lazy Directory Child Index (Eliminates Quadratic Step 0 / Step 1)
 * ============================================================================ */

typedef struct DwChildHashEntry {
    uint64_t hash;
    DwNodeId node_id;
    uint32_t pad;
} DwChildHashEntry;

typedef struct DwInoHashEntry {
    uint64_t ino;
    DwNodeId node_id;
    uint32_t pad;
} DwInoHashEntry;

typedef struct DwDirChildIndex {
    DwNodeId dir_id;
    uint32_t name_cap;
    DwChildHashEntry *name_slots;
    uint32_t ino_cap;
    DwInoHashEntry *ino_slots;
    uint8_t occupied;
    uint8_t is_small;
    uint8_t pad[6];
} DwDirChildIndex;

typedef struct DwStep0IndexCache {
    DwDirChildIndex *slots; /* Open-addressed hash table keyed by dir_id (P1-12) */
    uint32_t count;
    uint32_t cap;
} DwStep0IndexCache;

static uint32_t dw_hash_node_id(DwNodeId id) {
    uint32_t x = id;
    x = ((x >> 16) ^ x) * 0x45d9f3bu;
    x = ((x >> 16) ^ x) * 0x45d9f3bu;
    return (x >> 16) ^ x;
}

static uint64_t dw_hash_u64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static void dw_s0_cache_destroy(DwStep0IndexCache *ic) {
    if (ic->slots != NULL) {
        for (uint32_t i = 0u; i < ic->cap; i++) {
            if (ic->slots[i].occupied) {
                free(ic->slots[i].name_slots);
                free(ic->slots[i].ino_slots);
            }
        }
        free(ic->slots);
    }
    memset(ic, 0, sizeof(*ic));
}

static bool dw_s0_cache_rehash(DwStep0IndexCache *ic, uint32_t new_cap) {
    DwDirChildIndex *ns = (DwDirChildIndex *)calloc(new_cap, sizeof(*ns));
    if (ns == NULL) {
        return false;
    }
    const uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0u; i < ic->cap; i++) {
        if (!ic->slots[i].occupied) {
            continue;
        }
        uint32_t at = dw_hash_node_id(ic->slots[i].dir_id) & mask;
        while (ns[at].occupied) {
            at = (at + 1u) & mask;
        }
        ns[at] = ic->slots[i];
    }
    free(ic->slots);
    ic->slots = ns;
    ic->cap = new_cap;
    return true;
}

static const DwDirChildIndex *dw_s0_get_or_build(DwStep0IndexCache *ic,
                                                 const DwLoadedCache *c,
                                                 DwNodeId dir_id,
                                                 const DW_ATOMIC_U32 *cancel_requested,
                                                 bool *out_cancelled) {
    if (ic->cap > 0u) {
        const uint32_t mask = ic->cap - 1u;
        uint32_t at = dw_hash_node_id(dir_id) & mask;
        for (uint32_t step = 0u; step < ic->cap; step++) {
            if (!ic->slots[at].occupied) {
                break;
            }
            if (ic->slots[at].dir_id == dir_id) {
                return ic->slots[at].is_small ? NULL : &ic->slots[at];
            }
            at = (at + 1u) & mask;
        }
    }

    if (ic->cap == 0u || (ic->count + 1u) * 2u >= ic->cap) {
        uint32_t ncap = (ic->cap == 0u) ? 64u : ic->cap * 2u;
        if (ncap <= ic->cap || !dw_s0_cache_rehash(ic, ncap)) {
            return NULL;
        }
    }

    uint32_t didx = c->nodes[dir_id].alloc_or_dir;
    uint32_t n = 0u;
    uint32_t n_dirs = 0u;
    for (DwNodeId ch = c->dir_first_child[didx]; ch != DW_NODE_NONE; ch = c->nodes[ch].next_sibling) {
        if ((++n & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
            if (out_cancelled) *out_cancelled = true;
            return NULL;
        }
        if ((c->nodes[ch].attrs & DW_FLAG_DIR) != 0u &&
            c->dir_file_ids[c->nodes[ch].alloc_or_dir] != 0u) {
            n_dirs++;
        }
    }

    const uint32_t tmask = ic->cap - 1u;
    uint32_t ins = dw_hash_node_id(dir_id) & tmask;
    while (ic->slots[ins].occupied) {
        ins = (ins + 1u) & tmask;
    }

    if (n <= 32u) {
        ic->slots[ins].dir_id = dir_id;
        ic->slots[ins].occupied = 1u;
        ic->slots[ins].is_small = 1u;
        ic->count++;
        return NULL;
    }

    uint64_t cap64 = 64u;
    while (cap64 < (uint64_t)n * 2u && cap64 < ((uint64_t)1u << 26)) {
        cap64 *= 2u;
    }
    if (cap64 > (uint64_t)UINT32_MAX || cap64 < (uint64_t)n + 1u) {
        return NULL;
    }
    uint32_t name_cap = (uint32_t)cap64;
    DwChildHashEntry *name_slots = (DwChildHashEntry *)calloc(name_cap, sizeof(*name_slots));
    if (name_slots == NULL) {
        return NULL;
    }
    for (uint32_t i = 0u; i < name_cap; i++) {
        if ((i & 16383u) == 0u && dw_is_cancelled(cancel_requested)) {
            free(name_slots);
            if (out_cancelled) *out_cancelled = true;
            return NULL;
        }
        name_slots[i].node_id = DW_NODE_NONE;
    }

    uint32_t ino_cap = 0u;
    DwInoHashEntry *ino_slots = NULL;
    if (n_dirs > 0u) {
        uint64_t icap64 = 16u;
        while (icap64 < (uint64_t)n_dirs * 2u && icap64 < ((uint64_t)1u << 26)) {
            icap64 *= 2u;
        }
        if (icap64 <= (uint64_t)UINT32_MAX && icap64 >= (uint64_t)n_dirs + 1u) {
            ino_cap = (uint32_t)icap64;
            ino_slots = (DwInoHashEntry *)calloc(ino_cap, sizeof(*ino_slots));
            if (ino_slots == NULL) {
                free(name_slots);
                return NULL;
            }
            for (uint32_t i = 0u; i < ino_cap; i++) {
                if ((i & 16383u) == 0u && dw_is_cancelled(cancel_requested)) {
                    free(ino_slots);
                    free(name_slots);
                    if (out_cancelled) *out_cancelled = true;
                    return NULL;
                }
                ino_slots[i].node_id = DW_NODE_NONE;
            }
        }
    }

    const uint32_t nmask = name_cap - 1u;
    const uint32_t imask = (ino_cap > 0u) ? (ino_cap - 1u) : 0u;
    uint32_t ins_steps = 0u;
    for (DwNodeId ch = c->dir_first_child[didx]; ch != DW_NODE_NONE; ch = c->nodes[ch].next_sibling) {
        if ((++ins_steps & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
            free(ino_slots);
            free(name_slots);
            if (out_cancelled) *out_cancelled = true;
            return NULL;
        }
        const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
        uint64_t h = dw_fnv1a_update(dw_fnv1a_init(), cname, strlen(cname));
        uint32_t at = (uint32_t)h & nmask;
        for (uint32_t step = 0u; step < name_cap; step++) {
            if (name_slots[at].node_id == DW_NODE_NONE) {
                name_slots[at].hash = h;
                name_slots[at].node_id = ch;
                break;
            }
            at = (at + 1u) & nmask;
        }
        if (ino_slots != NULL && (c->nodes[ch].attrs & DW_FLAG_DIR) != 0u) {
            uint64_t cino = c->dir_file_ids[c->nodes[ch].alloc_or_dir];
            if (cino != 0u) {
                uint32_t iat = (uint32_t)dw_hash_u64(cino) & imask;
                for (uint32_t step = 0u; step < ino_cap; step++) {
                    if (ino_slots[iat].node_id == DW_NODE_NONE) {
                        ino_slots[iat].ino = cino;
                        ino_slots[iat].node_id = ch;
                        break;
                    }
                    iat = (iat + 1u) & imask;
                }
            }
        }
    }

    DwDirChildIndex *entry = &ic->slots[ins];
    entry->dir_id = dir_id;
    entry->name_cap = name_cap;
    entry->name_slots = name_slots;
    entry->ino_cap = ino_cap;
    entry->ino_slots = ino_slots;
    entry->occupied = 1u;
    entry->is_small = 0u;
    ic->count++;
    return entry;
}

static DwNodeId dw_lc_find_child_exact(DwStep0IndexCache *ic,
                                       const DwLoadedCache *c,
                                       DwNodeId dir_id,
                                       const char *seg,
                                       size_t seg_len,
                                       const DW_ATOMIC_U32 *cancel_requested,
                                       bool *out_cancelled) {
    bool cancelled = false;
    const DwDirChildIndex *idx =
        (ic != NULL) ? dw_s0_get_or_build(ic, c, dir_id, cancel_requested, &cancelled) : NULL;
    if (cancelled) {
        if (out_cancelled) *out_cancelled = true;
        return DW_NODE_NONE;
    }
    if (idx != NULL) {
        uint64_t h = dw_fnv1a_update(dw_fnv1a_init(), seg, seg_len);
        const uint32_t mask = idx->name_cap - 1u;
        uint32_t at = (uint32_t)h & mask;
        for (uint32_t step = 0u; step < idx->name_cap; step++) {
            DwNodeId ch = idx->name_slots[at].node_id;
            if (ch == DW_NODE_NONE) {
                return DW_NODE_NONE;
            }
            if (idx->name_slots[at].hash == h) {
                const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
                if (strncmp(cname, seg, seg_len) == 0 && cname[seg_len] == '\0') {
                    return ch;
                }
            }
            at = (at + 1u) & mask;
        }
        return DW_NODE_NONE;
    }
    uint32_t didx = c->nodes[dir_id].alloc_or_dir;
    uint32_t steps = 0u;
    for (DwNodeId ch = c->dir_first_child[didx];
         ch != DW_NODE_NONE;
         ch = c->nodes[ch].next_sibling) {
        if ((++steps & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
            if (out_cancelled) *out_cancelled = true;
            return DW_NODE_NONE;
        }
        const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
        if (strncmp(cname, seg, seg_len) == 0 && cname[seg_len] == '\0') {
            return ch;
        }
    }
    return DW_NODE_NONE;
}

static DwNodeId dw_lc_find_child_dir_by_ino(DwStep0IndexCache *ic,
                                            const DwLoadedCache *c,
                                            DwNodeId dir_id,
                                            uint64_t target_ino,
                                            const DW_ATOMIC_U32 *cancel_requested,
                                            bool *out_cancelled) {
    if (target_ino == 0u) {
        return DW_NODE_NONE;
    }
    bool cancelled = false;
    const DwDirChildIndex *idx =
        (ic != NULL) ? dw_s0_get_or_build(ic, c, dir_id, cancel_requested, &cancelled) : NULL;
    if (cancelled) {
        if (out_cancelled) *out_cancelled = true;
        return DW_NODE_NONE;
    }
    if (idx != NULL) {
        if (idx->ino_slots == NULL || idx->ino_cap == 0u) {
            return DW_NODE_NONE;
        }
        const uint32_t imask = idx->ino_cap - 1u;
        uint32_t at = (uint32_t)dw_hash_u64(target_ino) & imask;
        for (uint32_t step = 0u; step < idx->ino_cap; step++) {
            DwNodeId ch = idx->ino_slots[at].node_id;
            if (ch == DW_NODE_NONE) {
                return DW_NODE_NONE;
            }
            if (idx->ino_slots[at].ino == target_ino) {
                return ch;
            }
            at = (at + 1u) & imask;
        }
        return DW_NODE_NONE;
    }
    uint32_t didx = c->nodes[dir_id].alloc_or_dir;
    uint32_t steps = 0u;
    for (DwNodeId ch = c->dir_first_child[didx];
         ch != DW_NODE_NONE;
         ch = c->nodes[ch].next_sibling) {
        if ((++steps & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
            if (out_cancelled) *out_cancelled = true;
            return DW_NODE_NONE;
        }
        if ((c->nodes[ch].attrs & DW_FLAG_DIR) != 0u &&
            c->dir_file_ids[c->nodes[ch].alloc_or_dir] == target_ino) {
            return ch;
        }
    }
    return DW_NODE_NONE;
}

static void dw_upgrade_dir_state(uint8_t *dir_state, uint32_t dir_idx, uint8_t target) {
    if (target > dir_state[dir_idx]) {
        dir_state[dir_idx] = target;
    }
}

static void dw_mark_ancestors(const DwLoadedCache *c, uint8_t *dir_state, DwNodeId node_id) {
    DwNodeId cur = c->nodes[node_id].parent;
    uint32_t guard = 0u;
    while (cur != DW_NODE_NONE && guard < c->hdr.dir_count) {
        uint32_t didx = c->nodes[cur].alloc_or_dir;
        if (dir_state[didx] >= (uint8_t)DW_CDIR_ANCESTOR) {
            break;
        }
        dir_state[didx] = (uint8_t)DW_CDIR_ANCESTOR;
        cur = c->nodes[cur].parent;
        guard++;
    }
}

/* Step 0: Map FSEvents dirty paths onto cached directory states with O(1) lookup + inode fallback. */
/*
 * Verify whether non-internal entries inside cache_dir match their cached state
 * (P1-18): avoids self-induced rescan loops even when user files share cache_dir.
 */
static bool dw_cache_dir_non_artifacts_unchanged(DwStep0IndexCache *ic,
                                                 const DwLoadedCache *c,
                                                 DwNodeId dir_nid,
                                                 const char *dir_phys,
                                                 bool is_apfs,
                                                 bool check_cachedir_tag,
                                                 bool has_cache_dir_id,
                                                 uint64_t cache_dir_dev,
                                                 uint64_t cache_dir_ino,
                                                 const DW_ATOMIC_U32 *cancel_requested,
                                                 bool *out_cancelled) {
    if (!has_cache_dir_id || dir_nid == 0u) {
        return false;
    }
    uint32_t didx = c->nodes[dir_nid].alloc_or_dir;
    if (c->dir_file_ids[didx] != cache_dir_ino) {
        return false;
    }
    if (check_cachedir_tag && (c->nodes[dir_nid].attrs & DW_FLAG_CACHEDIR_TAG) != 0u) {
        /* CACHEDIR.TAG is content-dependent: force shallow rescan to re-read its signature (P1-3). */
        return false;
    }
    uint32_t cached_count = 0u;
    for (DwNodeId ch = c->dir_first_child[didx];
         ch != DW_NODE_NONE;
         ch = c->nodes[ch].next_sibling) {
        if ((++cached_count & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
            if (out_cancelled) *out_cancelled = true;
            return false;
        }
        uint32_t cfl = c->nodes[ch].attrs & DW_FLAG_MASK;
        if ((cfl & (DW_FLAG_SYMLINK | DW_FLAG_HARDLINK_DUP | DW_FLAG_CLONE_SHARED |
                    DW_FLAG_CLONE_PARTIAL | DW_FLAG_DATALESS | DW_FLAG_SPARSE)) != 0u) {
            /* Conservatively rescan cache_dir when symlinks or shared/dataless entries exist (P0-4). */
            return false;
        }
        if (check_cachedir_tag && strcmp(dw_lc_name(c, c->nodes[ch].name_ref), "CACHEDIR.TAG") == 0) {
            return false;
        }
    }

    int fd = open(dir_phys, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) ||
        (uint64_t)(uint32_t)st.st_dev != cache_dir_dev ||
        (uint64_t)st.st_ino != cache_dir_ino) {
        (void)close(fd);
        return false;
    }
    const char *cname = dw_lc_name(c, c->nodes[dir_nid].name_ref);
    bool live_hidden = (cname[0] == '.' || (st.st_flags & UF_HIDDEN) != 0u);
    bool cached_hidden = ((c->nodes[dir_nid].attrs & DW_FLAG_HIDDEN) != 0u);
    if (live_hidden != cached_hidden) {
        (void)close(fd);
        return false;
    }
    DIR *dp = fdopendir(fd);
    if (dp == NULL) {
        (void)close(fd);
        return false;
    }
    const size_t dir_phys_len = strlen(dir_phys);
    bool clean = true;
    uint32_t live_count = 0u;
    uint32_t seen_entries = 0u;
    struct dirent *de = NULL;
    for (;;) {
        if ((++seen_entries & 255u) == 0u && dw_is_cancelled(cancel_requested)) {
            if (out_cancelled) *out_cancelled = true;
            clean = false;
            break;
        }
        errno = 0;
        de = readdir(dp);
        if (de == NULL) {
            if (errno != 0) {
                clean = false;
            }
            break;
        }
        const char *dn = de->d_name;
        if (dn[0] == '.' && (dn[1] == '\0' || (dn[1] == '.' && dn[2] == '\0'))) {
            continue;
        }
        size_t dlen = strlen(dn);
        if (dw_scan_cache_is_internal_artifact(dn, dlen)) {
            continue;
        }
        if (check_cachedir_tag && dlen == 12u && memcmp(dn, "CACHEDIR.TAG", 12u) == 0) {
            clean = false;
            break;
        }
        live_count++;
        if (live_count > cached_count) {
            clean = false;
            break;
        }
        bool find_cancelled = false;
        DwNodeId ch = dw_lc_find_child_exact(ic, c, dir_nid, dn, dlen, cancel_requested, &find_cancelled);
        if (find_cancelled) {
            if (out_cancelled) *out_cancelled = true;
            clean = false;
            break;
        }
        if (ch == DW_NODE_NONE) {
            clean = false;
            break;
        }
        struct stat est;
        if (fstatat(dirfd(dp), dn, &est, AT_SYMLINK_NOFOLLOW) != 0) {
            clean = false;
            break;
        }
        const DwNode *cn = &c->nodes[ch];
        const uint32_t cfl = cn->attrs & DW_FLAG_MASK;
        const bool is_dir = (cfl & DW_FLAG_DIR) != 0u;
        const bool ehid = (dn[0] == '.' || (est.st_flags & UF_HIDDEN) != 0u);
        if (ehid != ((cfl & DW_FLAG_HIDDEN) != 0u)) {
            clean = false;
            break;
        }
        if (is_dir) {
            if (!S_ISDIR(est.st_mode) ||
                (uint64_t)(uint32_t)est.st_dev != cache_dir_dev ||
                (uint64_t)est.st_ino != c->dir_file_ids[cn->alloc_or_dir]) {
                clean = false;
                break;
            }
        } else {
            if (!S_ISREG(est.st_mode) || est.st_nlink != 1u ||
                (uint64_t)(uint32_t)est.st_dev != cache_dir_dev) {
                clean = false;
                break;
            }
            uint64_t c_logical = (cn->logical_size != DW_WIDE_U32)
                                     ? (uint64_t)cn->logical_size
                                     : dw_lc_side_find(&c->side[DW_SIDE_LOGICAL], ch);
            uint64_t c_alloc = (cn->alloc_or_dir != DW_WIDE_U32)
                                   ? (uint64_t)cn->alloc_or_dir
                                   : dw_lc_side_find(&c->side[DW_SIDE_ALLOC], ch);
            uint64_t c_priv = 0u;
            if ((cn->attrs & DW_ATTR_PRIVATE_SIDE) != 0u) {
                c_priv = dw_lc_side_find(&c->side[DW_SIDE_PRIVATE], ch);
            } else if ((cn->attrs & DW_ATTR_PRIVATE_ALL) != 0u) {
                c_priv = c_alloc;
            }
            uint32_t c_mt = ((cn->attrs & DW_ATTR_MTIME) != 0u)
                                ? dw_lc_mtime_find(c, ch, cn->acquired_time)
                                : cn->acquired_time;
            int64_t l_bt = (int64_t)est.st_birthtimespec.tv_sec;
            int64_t l_mt = (int64_t)est.st_mtimespec.tv_sec;
            if (l_bt <= 0) l_bt = l_mt;
            int64_t l_acq = (l_bt > l_mt) ? l_bt : l_mt;
            uint32_t l_acq32 = (l_acq <= 0) ? 0u : ((l_acq < (int64_t)UINT32_MAX) ? (uint32_t)l_acq : UINT32_MAX);
            uint32_t l_mt32 = (l_mt <= 0) ? 0u : ((l_mt < (int64_t)UINT32_MAX) ? (uint32_t)l_mt : UINT32_MAX);
            uint64_t l_logical = (est.st_size > 0) ? (uint64_t)est.st_size : 0u;
            uint64_t l_alloc = (est.st_blocks > 0) ? (uint64_t)est.st_blocks * 512u : 0u;
            if (l_logical != c_logical || l_alloc != c_alloc || c_priv != l_alloc ||
                l_mt32 != c_mt || l_acq32 != cn->acquired_time) {
                clean = false;
                break;
            }
            if (is_apfs) {
                char entry_phys[DW_PATH_MAX];
                DwLiveFileSharing live;
                if (!dw_join_phys_path(dir_phys, dir_phys_len, dn, dlen, entry_phys, sizeof(entry_phys)) ||
                    !dw_query_live_file_private(entry_phys, true, l_alloc, &live) ||
                    live.link_count != 1u ||
                    !live.has_ext_flags ||
                    (live.ext_flags & (EF_SHARES_ALL_BLOCKS | EF_MAY_SHARE_BLOCKS)) != 0u ||
                    live.private_size != l_alloc) {
                    clean = false;
                    break;
                }
            }
        }
    }
    (void)closedir(dp);
    return clean && (live_count == cached_count);
}

static bool dw_cache_dir_unchanged_memoized(DwStep0IndexCache *ic,
                                            const DwLoadedCache *c,
                                            const uint8_t *dir_state,
                                            DwNodeId dir_nid,
                                            const char *dir_phys,
                                            bool is_apfs,
                                            bool check_cachedir_tag,
                                            bool has_cache_dir_id,
                                            uint64_t cache_dir_dev,
                                            uint64_t cache_dir_ino,
                                            const DW_ATOMIC_U32 *cancel_requested,
                                            int8_t *memo,
                                            bool *out_cancelled) {
    if (!has_cache_dir_id || dir_nid == 0u) {
        return false;
    }
    uint32_t didx = c->nodes[dir_nid].alloc_or_dir;
    if (c->dir_file_ids[didx] != cache_dir_ino) {
        return false;
    }
    if (dir_state[didx] >= (uint8_t)DW_CDIR_SHALLOW) {
        *memo = 0;
        return false;
    }
    if (*memo >= 0) {
        return (*memo == 1);
    }
    bool unchanged = dw_cache_dir_non_artifacts_unchanged(ic, c, dir_nid, dir_phys, is_apfs,
                                                          check_cachedir_tag,
                                                          has_cache_dir_id, cache_dir_dev,
                                                          cache_dir_ino, cancel_requested,
                                                          out_cancelled);
    *memo = unchanged ? 1 : 0;
    return unchanged;
}

static bool dw_step0_map_dirty_paths(const DwLoadedCache *c,
                                     const char *physical_root,
                                     uint64_t root_dev,
                                     bool is_apfs,
                                     bool check_cachedir_tag,
                                     bool is_volume_root_scan,
                                     bool has_cache_dir_id,
                                     uint64_t cache_dir_dev,
                                     uint64_t cache_dir_ino,
                                     const DwDirtyPath *dirty,
                                     uint32_t dirty_count,
                                     const DW_ATOMIC_U32 *cancel_requested,
                                     uint8_t *dir_state) {
    const size_t phys_len = strlen(physical_root);
    char cur_phys[DW_PATH_MAX];
    DwStep0IndexCache ic;
    memset(&ic, 0, sizeof(ic));
    bool ok = true;
    int8_t cache_dir_memo = -1;

    for (uint32_t i = 0u; i < dirty_count && ok; i++) {
        if ((i & 255u) == 0u && dw_is_cancelled(cancel_requested)) {
            ok = false;
            break;
        }
        const char *rel = dirty[i].rel_path;
        const bool rec = dirty[i].recursive;

        if (rel[0] == '\0') {
            if (rec) {
                ok = false;
                break;
            }
            dw_upgrade_dir_state(dir_state, 0u, (uint8_t)DW_CDIR_SHALLOW);
            continue;
        }

        if (phys_len >= sizeof(cur_phys)) {
            ok = false;
            break;
        }
        memcpy(cur_phys, physical_root, phys_len + 1u);
        size_t cur_phys_len = phys_len;

        DwNodeId cur = 0u;
        const char *p = rel;
        bool stopped_early = false;

        while (*p != '\0') {
            while (*p == '/') {
                p++;
            }
            if (*p == '\0') {
                break;
            }
            const char *seg = p;
            while (*p != '\0' && *p != '/') {
                p++;
            }
            size_t seg_len = (size_t)(p - seg);

            if (cur != 0u && dw_dir_is_stub(c->nodes[cur].attrs, is_volume_root_scan)) {
                DwNodeId par = c->nodes[cur].parent;
                if (par != DW_NODE_NONE) {
                    dw_upgrade_dir_state(dir_state, c->nodes[par].alloc_or_dir, (uint8_t)DW_CDIR_SHALLOW);
                    dw_mark_ancestors(c, dir_state, par);
                }
                stopped_early = true;
                break;
            }

            bool find_cancelled = false;
            DwNodeId child = dw_lc_find_child_exact(&ic, c, cur, seg, seg_len,
                                                    cancel_requested, &find_cancelled);
            if (find_cancelled) {
                ok = false;
                break;
            }
            if (child != DW_NODE_NONE) {
                if ((c->nodes[child].attrs & DW_FLAG_DIR) == 0u) {
                    dw_upgrade_dir_state(dir_state, c->nodes[cur].alloc_or_dir, (uint8_t)DW_CDIR_SHALLOW);
                    dw_mark_ancestors(c, dir_state, cur);
                    stopped_early = true;
                    break;
                }
                const char *cname = dw_lc_name(c, c->nodes[child].name_ref);
                if (!dw_join_phys_path(cur_phys, cur_phys_len, cname, strlen(cname), cur_phys, sizeof(cur_phys))) {
                    ok = false;
                    break;
                }
                cur_phys_len = strlen(cur_phys);
                cur = child;
                continue;
            }

            char probe_phys[DW_PATH_MAX];
            if (!dw_join_phys_path(cur_phys, cur_phys_len, seg, seg_len, probe_phys, sizeof(probe_phys))) {
                dw_upgrade_dir_state(dir_state, c->nodes[cur].alloc_or_dir, (uint8_t)DW_CDIR_RECURSIVE);
                dw_mark_ancestors(c, dir_state, cur);
                stopped_early = true;
                break;
            }

            struct stat st;
            if (lstat(probe_phys, &st) == 0) {
                if (S_ISDIR(st.st_mode) && (uint64_t)(uint32_t)st.st_dev == root_dev) {
                    bool ino_cancelled = false;
                    DwNodeId by_ino = dw_lc_find_child_dir_by_ino(&ic, c, cur, (uint64_t)st.st_ino,
                                                                  cancel_requested, &ino_cancelled);
                    if (ino_cancelled) {
                        ok = false;
                        break;
                    }
                    if (by_ino != DW_NODE_NONE) {
                        /*
                         * Matched a cached dir via case-insensitive/Unicode spelling:
                         * also refresh parent shallowly so if it was case-renamed on disk,
                         * Step 1 exact-spelling enumeration drops the stale spelling (P0-7).
                         */
                        dw_upgrade_dir_state(dir_state, c->nodes[cur].alloc_or_dir, (uint8_t)DW_CDIR_SHALLOW);
                        dw_mark_ancestors(c, dir_state, cur);
                        const char *cname = dw_lc_name(c, c->nodes[by_ino].name_ref);
                        if (!dw_join_phys_path(cur_phys, cur_phys_len, cname, strlen(cname), cur_phys, sizeof(cur_phys))) {
                            ok = false;
                            break;
                        }
                        cur_phys_len = strlen(cur_phys);
                        cur = by_ino;
                        continue;
                    }
                }
                dw_upgrade_dir_state(dir_state, c->nodes[cur].alloc_or_dir, (uint8_t)DW_CDIR_SHALLOW);
                dw_mark_ancestors(c, dir_state, cur);
            } else if (errno == ENOENT || errno == ENOTDIR) {
                bool cd_cancelled = false;
                if (!dw_cache_dir_unchanged_memoized(&ic, c, dir_state, cur, cur_phys, is_apfs,
                                                     check_cachedir_tag,
                                                     has_cache_dir_id, cache_dir_dev, cache_dir_ino,
                                                     cancel_requested, &cache_dir_memo, &cd_cancelled)) {
                    if (cd_cancelled) {
                        ok = false;
                        break;
                    }
                    dw_upgrade_dir_state(dir_state, c->nodes[cur].alloc_or_dir, (uint8_t)DW_CDIR_SHALLOW);
                    dw_mark_ancestors(c, dir_state, cur);
                }
            } else {
                dw_upgrade_dir_state(dir_state, c->nodes[cur].alloc_or_dir, (uint8_t)DW_CDIR_RECURSIVE);
                dw_mark_ancestors(c, dir_state, cur);
            }
            stopped_early = true;
            break;
        }

        if (ok && !stopped_early) {
            uint32_t didx = c->nodes[cur].alloc_or_dir;
            if (dw_dir_is_stub(c->nodes[cur].attrs, is_volume_root_scan)) {
                DwNodeId par = c->nodes[cur].parent;
                if (par != DW_NODE_NONE) {
                    dw_upgrade_dir_state(dir_state, c->nodes[par].alloc_or_dir, (uint8_t)DW_CDIR_SHALLOW);
                    dw_mark_ancestors(c, dir_state, par);
                } else {
                    ok = false;
                    break;
                }
            } else if (!rec) {
                bool cd_cancelled = false;
                bool unchanged = dw_cache_dir_unchanged_memoized(&ic, c, dir_state, cur, cur_phys, is_apfs,
                                                                 check_cachedir_tag,
                                                                 has_cache_dir_id, cache_dir_dev, cache_dir_ino,
                                                                 cancel_requested, &cache_dir_memo, &cd_cancelled);
                if (cd_cancelled) {
                    ok = false;
                    break;
                }
                if (!unchanged) {
                    dw_upgrade_dir_state(dir_state, didx, (uint8_t)DW_CDIR_SHALLOW);
                    dw_mark_ancestors(c, dir_state, cur);
                }
            } else {
                dw_upgrade_dir_state(dir_state, didx, (uint8_t)DW_CDIR_RECURSIVE);
                dw_mark_ancestors(c, dir_state, cur);
            }
        }
    }
    dw_s0_cache_destroy(&ic);

    if (!ok || dir_state[0] == (uint8_t)DW_CDIR_RECURSIVE) {
        return false;
    }

    uint32_t dirty_dirs = 0u;
    for (uint32_t d = 0u; d < c->hdr.dir_count; d++) {
        if (dir_state[d] >= (uint8_t)DW_CDIR_SHALLOW) {
            dirty_dirs++;
        }
    }
    if (c->hdr.dir_count > 1024u && dirty_dirs > c->hdr.dir_count / 3u) {
        return false;
    }
    return true;
}

/* Validate live directory identity, device, non-dataless, non-mountpoint, non-foreign-firmlink. */
static bool dw_validate_live_dir_entry(int dirfd,
                                       const char *name,
                                       uint64_t root_dev,
                                       uint64_t expect_ino,
                                       bool is_volume_root_scan) {
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS |
                    ATTR_CMN_DEVID |
                    ATTR_CMN_OBJTYPE |
                    ATTR_CMN_FLAGS |
                    ATTR_CMN_FILEID;
    al.dirattr = ATTR_DIR_MOUNTSTATUS;

    uint8_t buf[128];
    if (getattrlistat(dirfd, name, &al, buf, sizeof(buf), FSOPT_NOFOLLOW) != 0) {
        return false;
    }
    uint32_t len = 0u;
    memcpy(&len, buf, sizeof(len));
    if (len < sizeof(uint32_t) + sizeof(attribute_set_t) || len > sizeof(buf)) {
        return false;
    }
    size_t cur = sizeof(uint32_t);
    attribute_set_t ret;
    memcpy(&ret, buf + cur, sizeof(ret));
    cur += sizeof(ret);

    dev_t dev_id = 0;
    if ((ret.commonattr & ATTR_CMN_DEVID) == 0u || cur + sizeof(dev_id) > len) return false;
    memcpy(&dev_id, buf + cur, sizeof(dev_id));
    cur += sizeof(dev_id);

    fsobj_type_t obj_type = VNON;
    if ((ret.commonattr & ATTR_CMN_OBJTYPE) == 0u || cur + sizeof(obj_type) > len) return false;
    memcpy(&obj_type, buf + cur, sizeof(obj_type));
    cur += sizeof(obj_type);

    uint32_t bsd_flags = 0u;
    if ((ret.commonattr & ATTR_CMN_FLAGS) != 0u) {
        if (cur + sizeof(bsd_flags) > len) return false;
        memcpy(&bsd_flags, buf + cur, sizeof(bsd_flags));
        cur += sizeof(bsd_flags);
    }

    uint64_t file_id = 0u;
    if ((ret.commonattr & ATTR_CMN_FILEID) == 0u || cur + sizeof(file_id) > len) return false;
    memcpy(&file_id, buf + cur, sizeof(file_id));
    cur += sizeof(file_id);

    uint32_t mnt_status = 0u;
    if ((ret.dirattr & ATTR_DIR_MOUNTSTATUS) != 0u) {
        if (cur + sizeof(mnt_status) > len) return false;
        memcpy(&mnt_status, buf + cur, sizeof(mnt_status));
    }

    if (obj_type != VDIR ||
        (uint64_t)(uint32_t)dev_id != root_dev ||
        file_id == 0u || file_id != expect_ino) {
        return false;
    }
    uint32_t mnt_mask = DIR_MNTSTATUS_MNTPOINT;
#ifdef DIR_MNTSTATUS_TRIGGER
    mnt_mask |= DIR_MNTSTATUS_TRIGGER;
#endif
    if ((mnt_status & mnt_mask) != 0u) {
        return false;
    }
#ifdef SF_DATALESS
    if ((bsd_flags & SF_DATALESS) != 0u) {
        return false;
    }
#endif
#ifdef SF_FIRMLINK
    if ((bsd_flags & SF_FIRMLINK) != 0u && !is_volume_root_scan) {
        return false;
    }
#endif
    return true;
}

typedef struct DwSurviveTask {
    DwNodeId old_dir;
    char *path;
} DwSurviveTask;

static bool dw_survive_push(DwSurviveTask **queue,
                            size_t *qtail,
                            size_t *qcap,
                            DwNodeId old_dir,
                            const char *path) {
    if (*qtail == *qcap) {
        size_t ncap = (*qcap == 0u) ? 256u : (*qcap * 2u);
        DwSurviveTask *grown = (DwSurviveTask *)realloc(*queue, ncap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        *queue = grown;
        *qcap = ncap;
    }
    size_t len = strlen(path);
    char *dup = (char *)malloc(len + 1u);
    if (dup == NULL) {
        return false;
    }
    memcpy(dup, path, len + 1u);
    (*queue)[*qtail].old_dir = old_dir;
    (*queue)[*qtail].path = dup;
    (*qtail)++;
    return true;
}

/*
 * Step 1: Enumeration-based top-down survival check (P0-7, P0-9, P0-10, P2-37).
 * - For ANCESTOR dirs: validates every non-CLEAN child dir live (promoting the
 *   ancestor to SHALLOW if any child dir changed identity/type/mount boundary).
 * - For SHALLOW dirs: enumerates live directory entries via readdir(3) so
 *   exact byte-for-byte spelling matches are required (preventing case-only
 *   rename subtree duplication on case-insensitive APFS!).
 */
static bool dw_step1_check_survival(const DwLoadedCache *c,
                                    const char *physical_root,
                                    uint64_t root_dev,
                                    bool is_volume_root_scan,
                                    const DW_ATOMIC_U32 *cancel_requested,
                                    uint8_t *dir_state,
                                    uint8_t *survived_dir) {
    size_t root_len = strlen(physical_root);
    if (root_len == 0u || root_len >= DW_PATH_MAX) {
        return false;
    }
    survived_dir[0] = 1u;

    size_t qcap = 256u;
    size_t qhead = 0u;
    size_t qtail = 0u;
    DwSurviveTask *queue = (DwSurviveTask *)malloc(qcap * sizeof(*queue));
    if (queue == NULL) {
        return false;
    }

    bool ok = true;
    if (dir_state[0] == (uint8_t)DW_CDIR_ANCESTOR || dir_state[0] == (uint8_t)DW_CDIR_SHALLOW) {
        ok = dw_survive_push(&queue, &qtail, &qcap, 0u, physical_root);
    }

    while (qhead < qtail && ok) {
        if ((qhead & 63u) == 0u && dw_is_cancelled(cancel_requested)) {
            ok = false;
            break;
        }
        DwSurviveTask task = queue[qhead++];
        const uint32_t didx = c->nodes[task.old_dir].alloc_or_dir;
        uint8_t st_dir = dir_state[didx];
        const size_t plen = strlen(task.path);

        int open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        if (task.old_dir != 0u) {
            open_flags |= O_NOFOLLOW;
        }

        if (st_dir == (uint8_t)DW_CDIR_ANCESTOR) {
            /* Validate every non-CLEAN child dir live (P0-9, P0-10). */
            int dirfd = open(task.path, open_flags);
            if (dirfd < 0) {
                /* Ancestor vanished or lost permission -> promote to SHALLOW so Step 3 handles it. */
                dir_state[didx] = (uint8_t)DW_CDIR_SHALLOW;
                free(task.path);
                continue;
            }
            bool ancestor_broken = false;
            uint32_t anc_steps = 0u;
            for (DwNodeId ch = c->dir_first_child[didx];
                 ch != DW_NODE_NONE;
                 ch = c->nodes[ch].next_sibling) {
                if ((++anc_steps & 1023u) == 0u && dw_is_cancelled(cancel_requested)) {
                    ok = false;
                    break;
                }
                if ((c->nodes[ch].attrs & DW_FLAG_DIR) == 0u) {
                    continue;
                }
                uint32_t cdidx = c->nodes[ch].alloc_or_dir;
                if (dir_state[cdidx] == (uint8_t)DW_CDIR_CLEAN) {
                    continue;
                }
                const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
                if (dw_dir_is_stub(c->nodes[ch].attrs, is_volume_root_scan) ||
                    c->dir_file_ids[cdidx] == 0u ||
                    !dw_validate_live_dir_entry(dirfd, cname, root_dev, c->dir_file_ids[cdidx],
                                                is_volume_root_scan)) {
                    ancestor_broken = true;
                    break;
                }
            }
            if (!ok) {
                (void)close(dirfd);
                free(task.path);
                break;
            }
            if (ancestor_broken) {
                /* Promote ancestor to SHALLOW and evaluate all its child dirs via live readdir. */
                dir_state[didx] = (uint8_t)DW_CDIR_SHALLOW;
                st_dir = (uint8_t)DW_CDIR_SHALLOW;
            } else {
                uint32_t surv_steps = 0u;
                for (DwNodeId ch = c->dir_first_child[didx];
                     ch != DW_NODE_NONE && ok;
                     ch = c->nodes[ch].next_sibling) {
                    if ((++surv_steps & 1023u) == 0u && dw_is_cancelled(cancel_requested)) {
                        ok = false;
                        break;
                    }
                    if ((c->nodes[ch].attrs & DW_FLAG_DIR) == 0u) {
                        continue;
                    }
                    uint32_t cdidx = c->nodes[ch].alloc_or_dir;
                    survived_dir[cdidx] = 1u;
                    if (dir_state[cdidx] == (uint8_t)DW_CDIR_ANCESTOR ||
                        dir_state[cdidx] == (uint8_t)DW_CDIR_SHALLOW) {
                        const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
                        char child_path[DW_PATH_MAX];
                        if (!dw_join_phys_path(task.path, plen, cname, strlen(cname),
                                               child_path, sizeof(child_path)) ||
                            !dw_survive_push(&queue, &qtail, &qcap, ch, child_path)) {
                            ok = false;
                            break;
                        }
                    }
                }
                (void)close(dirfd);
                free(task.path);
                continue;
            }
            (void)close(dirfd);
        }

        if (st_dir == (uint8_t)DW_CDIR_SHALLOW) {
            /*
             * Build a small lookup table of eligible cached child directories of
             * task.old_dir, then enumerate live names via readdir(3) so survival
             * requires an EXACT byte-for-byte spelling match + live identity (P0-7).
             */
            uint32_t cand_count = 0u;
            uint32_t scan_steps = 0u;
            for (DwNodeId ch = c->dir_first_child[didx];
                 ch != DW_NODE_NONE;
                 ch = c->nodes[ch].next_sibling) {
                if ((++scan_steps & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
                    ok = false;
                    break;
                }
                if ((c->nodes[ch].attrs & DW_FLAG_DIR) == 0u) {
                    continue;
                }
                uint32_t cdidx = c->nodes[ch].alloc_or_dir;
                if (dir_state[cdidx] != (uint8_t)DW_CDIR_RECURSIVE &&
                    !dw_dir_is_stub(c->nodes[ch].attrs, is_volume_root_scan) &&
                    c->dir_file_ids[cdidx] != 0u) {
                    cand_count++;
                }
            }
            if (!ok) {
                free(task.path);
                break;
            }

            if (cand_count > 0u) {
                uint64_t hcap64 = 16u;
                while (hcap64 < (uint64_t)cand_count * 2u && hcap64 < ((uint64_t)1u << 26)) {
                    hcap64 *= 2u;
                }
                if (hcap64 > (uint64_t)UINT32_MAX || hcap64 < (uint64_t)cand_count + 1u) {
                    ok = false;
                    free(task.path);
                    break;
                }
                uint32_t hcap = (uint32_t)hcap64;
                DwChildHashEntry *hslots = (DwChildHashEntry *)calloc(hcap, sizeof(*hslots));
                if (hslots == NULL) {
                    ok = false;
                    free(task.path);
                    break;
                }
                for (uint32_t hi = 0u; hi < hcap; hi++) {
                    if ((hi & 16383u) == 0u && dw_is_cancelled(cancel_requested)) {
                        ok = false;
                        break;
                    }
                    hslots[hi].node_id = DW_NODE_NONE;
                }
                const uint32_t hmask = hcap - 1u;
                uint32_t h_steps = 0u;
                for (DwNodeId ch = c->dir_first_child[didx];
                     ch != DW_NODE_NONE && ok;
                     ch = c->nodes[ch].next_sibling) {
                    if ((++h_steps & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
                        ok = false;
                        break;
                    }
                    if ((c->nodes[ch].attrs & DW_FLAG_DIR) == 0u) {
                        continue;
                    }
                    uint32_t cdidx = c->nodes[ch].alloc_or_dir;
                    if (dir_state[cdidx] == (uint8_t)DW_CDIR_RECURSIVE ||
                        dw_dir_is_stub(c->nodes[ch].attrs, is_volume_root_scan) ||
                        c->dir_file_ids[cdidx] == 0u) {
                        continue;
                    }
                    const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
                    uint64_t h = dw_fnv1a_update(dw_fnv1a_init(), cname, strlen(cname));
                    uint32_t at = (uint32_t)h & hmask;
                    for (uint32_t step = 0u; step < hcap; step++) {
                        if (hslots[at].node_id == DW_NODE_NONE) {
                            hslots[at].hash = h;
                            hslots[at].node_id = ch;
                            break;
                        }
                        at = (at + 1u) & hmask;
                    }
                }

                if (ok) {
                    int dirfd = open(task.path, open_flags);
                    if (dirfd >= 0) {
                        DIR *dp = fdopendir(dirfd);
                        if (dp == NULL) {
                            (void)close(dirfd);
                        } else {
                            struct dirent *de = NULL;
                            uint32_t rd_steps = 0u;
                            while ((de = readdir(dp)) != NULL && ok) {
                                if ((++rd_steps & 255u) == 0u && dw_is_cancelled(cancel_requested)) {
                                    ok = false;
                                    break;
                                }
                                const char *dname = de->d_name;
                                if (dname[0] == '.' &&
                                    (dname[1] == '\0' || (dname[1] == '.' && dname[2] == '\0'))) {
                                    continue;
                                }
                                if (de->d_type != DT_DIR && de->d_type != DT_UNKNOWN) {
                                    continue;
                                }
                                size_t dlen = strlen(dname);
                                uint64_t h = dw_fnv1a_update(dw_fnv1a_init(), dname, dlen);
                                uint32_t at = (uint32_t)h & hmask;
                                DwNodeId matched = DW_NODE_NONE;
                                for (uint32_t step = 0u; step < hcap; step++) {
                                    DwNodeId ch = hslots[at].node_id;
                                    if (ch == DW_NODE_NONE) {
                                        break;
                                    }
                                    if (hslots[at].hash == h) {
                                        const char *cname = dw_lc_name(c, c->nodes[ch].name_ref);
                                        if (strcmp(cname, dname) == 0) {
                                            matched = ch;
                                            break;
                                        }
                                    }
                                    at = (at + 1u) & hmask;
                                }
                                if (matched == DW_NODE_NONE) {
                                    continue;
                                }
                                uint32_t cdidx = c->nodes[matched].alloc_or_dir;
                                if (!dw_validate_live_dir_entry(dirfd, dname, root_dev,
                                                                c->dir_file_ids[cdidx],
                                                                is_volume_root_scan)) {
                                    continue;
                                }
                                survived_dir[cdidx] = 1u;
                                if (dir_state[cdidx] == (uint8_t)DW_CDIR_ANCESTOR ||
                                    dir_state[cdidx] == (uint8_t)DW_CDIR_SHALLOW) {
                                    char child_path[DW_PATH_MAX];
                                    if (!dw_join_phys_path(task.path, plen, dname, dlen,
                                                           child_path, sizeof(child_path)) ||
                                        !dw_survive_push(&queue, &qtail, &qcap, matched, child_path)) {
                                        ok = false;
                                        break;
                                    }
                                }
                            }
                            (void)closedir(dp);
                        }
                    }
                }
                free(hslots);
            }
        }
        free(task.path);
    }

    while (qhead < qtail) {
        free(queue[qhead++].path);
    }
    free(queue);
    return ok;
}

static bool dw_mark_kept_nodes(const DwLoadedCache *c,
                               const uint8_t *dir_state,
                               const uint8_t *survived_dir,
                               const DW_ATOMIC_U32 *cancel_requested,
                               uint8_t *kept_bitmap) {
    typedef struct DwKeepFrame {
        DwNodeId old_dir;
        bool in_clean;
    } DwKeepFrame;

    size_t cap = 256u;
    size_t sp = 0u;
    DwKeepFrame *stack = (DwKeepFrame *)malloc(cap * sizeof(*stack));
    if (stack == NULL) {
        return false;
    }
    kept_bitmap[0] |= 1u;
    stack[sp].old_dir = 0u;
    stack[sp].in_clean = (dir_state[0] == (uint8_t)DW_CDIR_CLEAN);
    sp++;

    uint32_t visited = 1u;
    bool ok = true;

    while (sp > 0u) {
        if ((visited & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            ok = false;
            break;
        }
        DwKeepFrame f = stack[--sp];
        uint32_t didx = c->nodes[f.old_dir].alloc_or_dir;
        uint8_t ds = f.in_clean ? (uint8_t)DW_CDIR_CLEAN : dir_state[didx];
        if (ds == (uint8_t)DW_CDIR_RECURSIVE) {
            continue;
        }
        const bool keep_files = (ds == (uint8_t)DW_CDIR_CLEAN || ds == (uint8_t)DW_CDIR_ANCESTOR);

        for (DwNodeId ch = c->dir_first_child[didx];
             ch != DW_NODE_NONE;
             ch = c->nodes[ch].next_sibling) {
            if (++visited > c->hdr.node_count + 1u) {
                ok = false;
                break;
            }
            if ((visited & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
                ok = false;
                break;
            }
            if ((c->nodes[ch].attrs & DW_FLAG_DIR) == 0u) {
                if (keep_files) {
                    kept_bitmap[ch >> 3] |= (uint8_t)(1u << (ch & 7u));
                }
                continue;
            }
            uint32_t cdidx = c->nodes[ch].alloc_or_dir;
            if (!f.in_clean && !survived_dir[cdidx]) {
                continue;
            }
            kept_bitmap[ch >> 3] |= (uint8_t)(1u << (ch & 7u));
            if (f.in_clean || dir_state[cdidx] != (uint8_t)DW_CDIR_RECURSIVE) {
                if (sp == cap) {
                    size_t ncap = cap * 2u;
                    DwKeepFrame *grown = (DwKeepFrame *)realloc(stack, ncap * sizeof(*grown));
                    if (grown == NULL) {
                        ok = false;
                        break;
                    }
                    stack = grown;
                    cap = ncap;
                }
                stack[sp].old_dir = ch;
                stack[sp].in_clean = f.in_clean || (dir_state[cdidx] == (uint8_t)DW_CDIR_CLEAN);
                sp++;
            }
        }
        if (!ok) {
            break;
        }
    }
    free(stack);
    return ok;
}

/* ============================================================================
 * Bounded O(1) Shared-File Counter Map (P1-22)
 * ============================================================================ */

typedef struct DwSharedCountSlot {
    uint64_t key_lo;
    uint64_t cached_alloc;
    uint64_t cached_logical;
    uint32_t dev_id;
    uint32_t count;
    uint32_t kept_count;
    uint32_t worker_count;
    uint32_t max_nlink;
    uint32_t cached_acq_time;
    uint8_t kind;
    uint8_t used;
    uint8_t cached_meta_set;
    uint8_t hardlink_mismatch;
    uint8_t worker_has_new_member;
} DwSharedCountSlot;

typedef struct DwSharedCountMap {
    DwSharedCountSlot *slots;
    uint32_t cap;
    uint32_t used;
} DwSharedCountMap;

static uint64_t dw_shared_key_hash(uint8_t kind, uint32_t dev_id, uint64_t key_lo) {
    uint64_t x = key_lo ^ ((uint64_t)dev_id << 32) ^ ((uint64_t)kind * 0x9e3779b97f4a7c15ULL);
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static bool dw_scmap_calc_cap(uint32_t expected_entries, uint32_t *out_cap) {
    uint64_t want = (uint64_t)expected_entries * 2u + 64u;
    if (want > DW_CACHE_SCMAP_MAX_CAP) {
        return false; /* Refuse overloaded table instead of risking non-termination (P1-22) */
    }
    uint64_t cap = 256u;
    while (cap < want) {
        cap *= 2u;
    }
    if (cap > (uint64_t)UINT32_MAX || (size_t)cap > SIZE_MAX / sizeof(DwSharedCountSlot)) {
        return false;
    }
    *out_cap = (uint32_t)cap;
    return true;
}

static bool dw_scmap_init(DwSharedCountMap *m, uint32_t expected_entries) {
    memset(m, 0, sizeof(*m));
    uint32_t cap = 0u;
    if (!dw_scmap_calc_cap(expected_entries, &cap)) {
        return false;
    }
    m->slots = (DwSharedCountSlot *)dw_platform_alloc_pages((size_t)cap * sizeof(DwSharedCountSlot));
    if (m->slots == NULL) {
        return false;
    }
    m->cap = cap;
    return true;
}

static void dw_scmap_destroy(DwSharedCountMap *m) {
    if (m->slots != NULL && m->cap > 0u) {
        dw_platform_free_pages(m->slots, (size_t)m->cap * sizeof(DwSharedCountSlot));
    }
    m->slots = NULL;
    m->cap = 0u;
    m->used = 0u;
}

static DwSharedCountSlot *dw_scmap_get_or_add(DwSharedCountMap *m,
                                              uint8_t kind,
                                              uint32_t dev_id,
                                              uint64_t key_lo) {
    if (m->slots == NULL || m->cap == 0u) {
        return NULL;
    }
    const uint32_t mask = m->cap - 1u;
    uint32_t at = (uint32_t)dw_shared_key_hash(kind, dev_id, key_lo) & mask;
    for (uint32_t step = 0u; step < m->cap; step++) {
        DwSharedCountSlot *s = &m->slots[at];
        if (!s->used) {
            if (m->used + 1u >= m->cap) {
                return NULL;
            }
            memset(s, 0, sizeof(*s));
            s->used = 1u;
            s->kind = kind;
            s->dev_id = dev_id;
            s->key_lo = key_lo;
            m->used++;
            return s;
        }
        if (s->kind == kind && s->dev_id == dev_id && s->key_lo == key_lo) {
            return s;
        }
        at = (at + 1u) & mask;
    }
    return NULL;
}

static const DwSharedCountSlot *dw_scmap_find(const DwSharedCountMap *m,
                                              uint8_t kind,
                                              uint32_t dev_id,
                                              uint64_t key_lo) {
    if (m->slots == NULL || m->cap == 0u) {
        return NULL;
    }
    const uint32_t mask = m->cap - 1u;
    uint32_t at = (uint32_t)dw_shared_key_hash(kind, dev_id, key_lo) & mask;
    for (uint32_t step = 0u; step < m->cap; step++) {
        const DwSharedCountSlot *s = &m->slots[at];
        if (!s->used) {
            return NULL;
        }
        if (s->kind == kind && s->dev_id == dev_id && s->key_lo == key_lo) {
            return s;
        }
        at = (at + 1u) & mask;
    }
    return NULL;
}

/* ============================================================================
 * Step 2: Kept-Subtree Copy, Dedup Pre-Seed, And Shallow Skip Plan
 * ============================================================================ */

typedef enum DwSharedAction {
    DW_SACT_NONE            = 0,
    DW_SACT_PROMOTE_PRIMARY = 1,
    DW_SACT_DEMOTE_HL_DUP   = 2,
    DW_SACT_DEMOTE_CL_DUP   = 3
} DwSharedAction;

static bool dw_find_shared_range(const DwLoadedCache *c,
                                 DwNodeId old_id,
                                 uint32_t *out_start,
                                 uint32_t *out_end) {
    uint32_t n = c->hdr.shared_ref_count;
    uint32_t lo = 0u;
    uint32_t hi = n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (c->shared_refs[mid].node_id < old_id) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    if (lo >= n || c->shared_refs[lo].node_id != old_id) {
        return false;
    }
    uint32_t end = lo + 1u;
    while (end < n && c->shared_refs[end].node_id == old_id) {
        end++;
    }
    *out_start = lo;
    *out_end = end;
    return true;
}

static bool dw_push_promoted_ref(DwIncrementalState *st,
                                 const DwCacheSharedRef *sr,
                                 DwNodeId new_node_id,
                                 bool shrink_validate,
                                 bool expect_full_clone,
                                 uint64_t expected_clone_id) {
    if (st->promoted_count == st->promoted_cap) {
        if (st->promoted_cap > UINT32_MAX / 2u) {
            return false;
        }
        uint32_t ncap = (st->promoted_cap == 0u) ? 64u : st->promoted_cap * 2u;
        if ((size_t)ncap > SIZE_MAX / sizeof(DwPromotedRef)) {
            return false;
        }
        DwPromotedRef *grown = (DwPromotedRef *)realloc(st->promoted, (size_t)ncap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        st->promoted = grown;
        st->promoted_cap = ncap;
    }
    DwPromotedRef *p = &st->promoted[st->promoted_count++];
    p->key_lo = sr->key_lo;
    p->expected_alloc = sr->raw_alloc;
    p->expected_logical = sr->logical_size;
    p->expected_clone_id = expect_full_clone ? expected_clone_id : 0u;
    p->new_node_id = new_node_id;
    p->dev_id = sr->dev_id;
    p->expected_acq_time = sr->acquired_time;
    p->kind = sr->kind;
    p->shrink_validate = shrink_validate ? 1u : 0u;
    p->expect_full_clone = expect_full_clone ? 1u : 0u;
    p->pad = 0u;
    return true;
}

static int dw_prev_clone_cmp(const void *a, const void *b) {
    const DwPrevCloneKey *ka = (const DwPrevCloneKey *)a;
    const DwPrevCloneKey *kb = (const DwPrevCloneKey *)b;
    if (ka->dev_id != kb->dev_id) {
        return (ka->dev_id < kb->dev_id) ? -1 : 1;
    }
    if (ka->file_id != kb->file_id) {
        return (ka->file_id < kb->file_id) ? -1 : 1;
    }
    if (ka->clone_id != kb->clone_id) {
        return (ka->clone_id < kb->clone_id) ? -1 : 1;
    }
    return 0;
}

static bool dw_push_prev_dirty_clone(DwIncrementalState *st,
                                     uint32_t dev_id,
                                     uint64_t file_id,
                                     uint64_t clone_id) {
    if (st->prev_dirty_clone_count == st->prev_dirty_clone_cap) {
        if (st->prev_dirty_clone_cap > UINT32_MAX / 2u) {
            return false;
        }
        uint32_t ncap = (st->prev_dirty_clone_cap == 0u) ? 64u : st->prev_dirty_clone_cap * 2u;
        if ((size_t)ncap > SIZE_MAX / sizeof(DwPrevCloneKey)) {
            return false;
        }
        DwPrevCloneKey *grown =
            (DwPrevCloneKey *)realloc(st->prev_dirty_clones, (size_t)ncap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        st->prev_dirty_clones = grown;
        st->prev_dirty_clone_cap = ncap;
    }
    DwPrevCloneKey *k = &st->prev_dirty_clones[st->prev_dirty_clone_count++];
    k->file_id = file_id;
    k->clone_id = clone_id;
    k->dev_id = dev_id;
    k->pad = 0u;
    return true;
}

static bool dw_prev_dirty_clones_contains(const DwIncrementalState *st,
                                          uint32_t dev_id,
                                          uint64_t file_id,
                                          uint64_t clone_id) {
    if (st == NULL || st->prev_dirty_clones == NULL || st->prev_dirty_clone_count == 0u ||
        file_id == 0u) {
        return false;
    }
    DwPrevCloneKey needle;
    needle.file_id = file_id;
    needle.clone_id = clone_id;
    needle.dev_id = dev_id;
    needle.pad = 0u;
    return bsearch(&needle,
                   st->prev_dirty_clones,
                   st->prev_dirty_clone_count,
                   sizeof(DwPrevCloneKey),
                   dw_prev_clone_cmp) != NULL;
}

typedef struct DwCopyFrame {
    DwNodeId old_dir;
    DwNodeId new_dir;
    uint16_t depth;
    bool in_clean;
    char *phys_path;
} DwCopyFrame;

static void dw_copy_node_input_from_cache(const DwLoadedCache *c,
                                          DwNodeId old_id,
                                          uint8_t shared_action,
                                          uint64_t shared_raw_alloc,
                                          bool use_name_ptr,
                                          DwNodeInput *out_in) {
    const DwNode *n = &c->nodes[old_id];
    memset(out_in, 0, sizeof(*out_in));
    if (use_name_ptr) {
        out_in->name = dw_lc_name(c, n->name_ref);
    }
    uint32_t flags = n->attrs & DW_FLAG_MASK;
    bool is_dir = (flags & DW_FLAG_DIR) != 0u;

    uint64_t logical = (n->logical_size != DW_WIDE_U32)
                           ? (uint64_t)n->logical_size
                           : dw_lc_side_find(&c->side[DW_SIDE_LOGICAL], old_id);
    uint64_t alloc = 0u;
    uint64_t priv = 0u;
    if (!is_dir) {
        alloc = (n->alloc_or_dir != DW_WIDE_U32)
                    ? (uint64_t)n->alloc_or_dir
                    : dw_lc_side_find(&c->side[DW_SIDE_ALLOC], old_id);
        if ((n->attrs & DW_ATTR_PRIVATE_SIDE) != 0u) {
            priv = dw_lc_side_find(&c->side[DW_SIDE_PRIVATE], old_id);
        } else if ((n->attrs & DW_ATTR_PRIVATE_ALL) != 0u) {
            priv = alloc;
        }

        if (shared_action == (uint8_t)DW_SACT_PROMOTE_PRIMARY) {
            flags &= ~(DW_FLAG_HARDLINK_DUP | DW_FLAG_CLONE_SHARED);
            alloc = shared_raw_alloc;
            priv = 0u;
        } else if (shared_action == (uint8_t)DW_SACT_DEMOTE_HL_DUP) {
            flags = (flags & ~DW_FLAG_CLONE_SHARED) | DW_FLAG_HARDLINK_DUP;
            alloc = 0u;
            priv = 0u;
        } else if (shared_action == (uint8_t)DW_SACT_DEMOTE_CL_DUP) {
            flags = (flags & ~DW_FLAG_HARDLINK_DUP) | DW_FLAG_CLONE_SHARED;
            alloc = 0u;
            priv = 0u;
        }
    }

    uint32_t acq = n->acquired_time;
    uint32_t mt = ((n->attrs & DW_ATTR_MTIME) != 0u) ? dw_lc_mtime_find(c, old_id, acq) : acq;

    out_in->flags = flags;
    out_in->alloc_size = alloc;
    out_in->logical_size = logical;
    out_in->private_size = priv;
    out_in->birthtime = (int64_t)acq;
    out_in->mtime = (int64_t)mt;
    out_in->file_type = (uint8_t)((n->attrs & DW_ATTR_FTYPE_MASK) >> DW_ATTR_FTYPE_SHIFT);
}

static bool dw_add_u64_checked(uint64_t *acc, uint64_t delta) {
    if (delta > UINT64_MAX - *acc) {
        return false;
    }
    *acc += delta;
    return true;
}

static uint64_t dw_scan_cache_mem_budget(void) {
    uint64_t memsize = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    size_t msz = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &msz, NULL, 0) != 0 || memsize == 0u) {
        memsize = 8ULL * 1024ULL * 1024ULL * 1024ULL;
    }
    uint64_t budget = memsize / 4u;
    const uint64_t min_budget = 256ULL * 1024ULL * 1024ULL;
    const uint64_t max_budget = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    if (budget < min_budget) {
        budget = min_budget;
    } else if (budget > max_budget) {
        budget = max_budget;
    }
    /* Optional downward-only cap for testing/low-RAM environments; never raises above budget. */
    const char *env = getenv("DW_CACHE_MEM_BUDGET_BYTES");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        errno = 0;
        unsigned long long parsed = strtoull(env, &end, 10);
        if (errno == 0 && end != env && end != NULL && *end == '\0' && (uint64_t)parsed < budget) {
            budget = (uint64_t)parsed;
        }
    }
    return budget;
}

static bool dw_shared_ledger_within_budget(uint32_t count, uint32_t cap, uint64_t limit) {
    uint32_t sc_cap = 0u;
    if (!dw_scmap_calc_cap(count, &sc_cap)) {
        return false;
    }
    uint64_t est = 0u;
    uint64_t rec_bytes = (uint64_t)cap * (uint64_t)sizeof(DwCacheSharedRef);
    uint64_t sc_bytes = (uint64_t)sc_cap * (uint64_t)sizeof(DwSharedCountSlot);
    if (!dw_add_u64_checked(&est, rec_bytes) ||
        !dw_add_u64_checked(&est, sc_bytes)) {
        return false;
    }
    return est <= limit;
}

static bool dw_reconcile_within_mem_budget(const DwTree *tree, uint32_t shared_count) {
    uint64_t budget = dw_scan_cache_mem_budget();
    uint32_t sc_cap = 0u;
    if (!dw_scmap_calc_cap(shared_count, &sc_cap)) {
        return false;
    }
    uint64_t est = (uint64_t)tree->count * (uint64_t)sizeof(DwNode) +
                   (uint64_t)tree->dir_count * ((uint64_t)sizeof(DwDirStats) + sizeof(uint64_t));
    uint64_t sc_bytes = (uint64_t)sc_cap * (uint64_t)sizeof(DwSharedCountSlot);
    uint64_t rec_bytes = (uint64_t)shared_count * (uint64_t)sizeof(DwCacheSharedRef);
    if (!dw_add_u64_checked(&est, sc_bytes) ||
        !dw_add_u64_checked(&est, rec_bytes)) {
        return false;
    }
    return est <= budget;
}

bool dw_scan_cache_root_matches(const char *physical_root, uint64_t root_dev, uint64_t root_file_id) {
    if (physical_root == NULL || physical_root[0] == '\0' || root_file_id == 0u) {
        return false;
    }
    struct stat st;
    return stat(physical_root, &st) == 0 && S_ISDIR(st.st_mode) &&
           (uint64_t)(uint32_t)st.st_dev == root_dev &&
           (uint64_t)st.st_ino == root_file_id;
}

static bool dw_incremental_within_mem_budget(const DwCacheHeader *hdr) {
    uint64_t budget = dw_scan_cache_mem_budget();

    /*
     * Shared exact capacity calculation & simultaneous phase peak estimate (P1-13):
     * loaded cache payload + destination tree & names + transient bitmaps +
     * dedup tables + shared-count map (using dw_scmap_calc_cap) + recorder headroom.
     */
    uint64_t est = hdr->payload_uncompressed_bytes;
    uint64_t name_bytes =
        (uint64_t)(hdr->name_block_count - 1u) * (uint64_t)DW_NAME_BLOCK_LEN +
        (uint64_t)hdr->name_block_used;
    uint64_t dst_tree = (uint64_t)hdr->node_count * (uint64_t)sizeof(DwNode) +
                        (uint64_t)hdr->dir_count * ((uint64_t)sizeof(DwDirStats) + sizeof(uint64_t));
    uint64_t transient = ((uint64_t)hdr->node_count / 4u) + ((uint64_t)hdr->dir_count * 4u) +
                         (16ULL * 1024ULL * 1024ULL);
    if (!dw_add_u64_checked(&est, dst_tree) ||
        !dw_add_u64_checked(&est, name_bytes) ||
        !dw_add_u64_checked(&est, transient)) {
        return false;
    }

    if (hdr->shared_ref_count > 0u) {
        uint32_t sc_cap = 0u;
        if (!dw_scmap_calc_cap(hdr->shared_ref_count, &sc_cap)) {
            return false;
        }
        uint64_t sc_bytes = (uint64_t)sc_cap * (uint64_t)sizeof(DwSharedCountSlot);
        uint64_t rec_bytes = (uint64_t)hdr->shared_ref_count * (uint64_t)sizeof(DwCacheSharedRef) * 2u;
        uint64_t dedup_bytes = (uint64_t)hdr->shared_ref_count * (24u + (uint64_t)sizeof(DwPrevCloneKey));
        if (!dw_add_u64_checked(&est, sc_bytes) ||
            !dw_add_u64_checked(&est, rec_bytes) ||
            !dw_add_u64_checked(&est, dedup_bytes)) {
            return false;
        }
    }
    return est <= budget;
}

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
                                          DwIncrementalState *out_state) {
    memset(out_state, 0, sizeof(*out_state));

    if (!opts->use_cache || !opts->stay_on_filesystem || opts->follow_symlinks ||
        opts->max_depth != 0u || root_file_id == 0u || recorder == NULL) {
        return DW_OK;
    }
    if (dw_is_cancelled(cancel_requested)) {
        return DW_ERR_CANCELLED;
    }

    out_state->has_fsevents_uuid = dw_scan_cache_volume_uuid(root_dev, out_state->fsevents_uuid);
    if (!out_state->has_fsevents_uuid) {
        return DW_OK;
    }

    char cache_dir[DW_PATH_MAX];
    char cache_path[DW_PATH_MAX];
    if (!dw_resolve_cache_dir(opts, cache_dir) ||
        !dw_build_cache_file_path(cache_dir, logical_root, physical_root, opts, cache_path)) {
        return DW_OK;
    }

    /* Phase 1: Header-only compatibility check (0 MiB payload RAM before FSEvents!). */
    int cache_fd = -1;
    DwCacheHeader hdr;
    DwHeaderCheckResult hres = dw_open_and_check_header(cache_path,
                                                        opts,
                                                        root_dev,
                                                        root_file_id,
                                                        out_state->fsevents_uuid,
                                                        live_volume,
                                                        live_fda,
                                                        live_snapshots_probed,
                                                        live_snapshot_count,
                                                        live_snapshot_fingerprint,
                                                        &cache_fd,
                                                        &hdr);
    /* Do not unlink from the reader path (P1-11): full fallback replaces atomically under lock. */
    if (hres != DW_HDR_OK) {
        return DW_OK;
    }
    if (!dw_incremental_within_mem_budget(&hdr)) {
        (void)close(cache_fd);
        return DW_OK;
    }

    /* Phase 2: Query FSEvents BEFORE reading payload (zero wasted I/O on rollover). */
    DwDirtyPath *dirty_paths = NULL;
    uint32_t dirty_count = 0u;
    uint64_t new_event_id = 0u;
    bool root_changed = false;
    if (!dw_fsevents_query_changes(logical_root,
                                   cache_dir,
                                   root_dev,
                                   root_file_id,
                                   hdr.fsevents_id,
                                   cancel_requested,
                                   &dirty_paths,
                                   &dirty_count,
                                   &new_event_id,
                                   &root_changed)) {
        (void)close(cache_fd);
        out_state->root_identity_changed =
            root_changed || !dw_scan_cache_root_matches(physical_root, root_dev, root_file_id);
        return dw_is_cancelled(cancel_requested) ? DW_ERR_CANCELLED : DW_OK;
    }

    /* Phase 3: Stream, decompress, hash-check, and tree-validate the payload. */
    DwLoadedCache cache;
    DwPayloadLoadStatus pl_st =
        dw_load_cache_payload(cache_fd, &hdr, logical_root, physical_root, cancel_requested, &cache);
    (void)close(cache_fd);

    if (pl_st != DW_PL_OK) {
        dw_dirty_paths_free(dirty_paths, dirty_count);
        return (pl_st == DW_PL_CANCELLED) ? DW_ERR_CANCELLED : DW_OK;
    }

    uint8_t *dir_state = (uint8_t *)calloc(cache.hdr.dir_count, 1u);
    uint8_t *survived_dir = (uint8_t *)calloc(cache.hdr.dir_count, 1u);
    const size_t kept_bitmap_bytes = (size_t)(cache.hdr.node_count / 8u) + 1u;
    uint8_t *kept_bitmap = (uint8_t *)dw_platform_alloc_pages(kept_bitmap_bytes);
    uint8_t *shared_node_bits = NULL;
    uint8_t *shared_action = NULL;
    uint8_t *shared_promoted_flag = NULL;
    DwShallowDirTable *shallow_table = NULL;

    bool fallback = (!dir_state || !survived_dir || !kept_bitmap ||
                     (cache.nodes[0].attrs & DW_FLAG_EPERM_SKIPPED) != 0u);
    bool cancelled = false;

    /* Step 0: Map FSEvents dirty paths onto cached directories. */
    if (!fallback && dirty_count > 0u) {
        bool has_cdir_id = false;
        uint64_t cdir_dev = 0u;
        uint64_t cdir_ino = 0u;
        struct stat cst;
        if (stat(cache_dir, &cst) == 0 && S_ISDIR(cst.st_mode)) {
            has_cdir_id = true;
            cdir_dev = (uint64_t)(uint32_t)cst.st_dev;
            cdir_ino = (uint64_t)cst.st_ino;
        }
        if (!dw_step0_map_dirty_paths(&cache,
                                      physical_root,
                                      root_dev,
                                      live_volume->is_apfs,
                                      opts->check_cachedir_tag,
                                      live_volume->is_volume_root_scan,
                                      has_cdir_id,
                                      cdir_dev,
                                      cdir_ino,
                                      dirty_paths,
                                      dirty_count,
                                      cancel_requested,
                                      dir_state)) {
            if (dw_is_cancelled(cancel_requested)) {
                cancelled = true;
            } else {
                fallback = true;
            }
        }
    }
    dw_dirty_paths_free(dirty_paths, dirty_count);
    dirty_paths = NULL;

    /*
     * P1-6: Always retry previously permission-denied directory stubs so newly
     * granted folder permissions (chmod/TCC) take effect without waiting for FSEvents.
     */
    if (!fallback && !cancelled && cache.hdr.errors_eperm > 0u) {
        uint32_t eperm_retried = 0u;
        for (DwNodeId nid = 1u; nid < cache.hdr.node_count; nid++) {
            if ((nid & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
                cancelled = true;
                break;
            }
            if ((cache.nodes[nid].attrs & (DW_FLAG_DIR | DW_FLAG_EPERM_SKIPPED)) ==
                (DW_FLAG_DIR | DW_FLAG_EPERM_SKIPPED)) {
                uint32_t didx = cache.nodes[nid].alloc_or_dir;
                dw_upgrade_dir_state(dir_state, didx, (uint8_t)DW_CDIR_RECURSIVE);
                dw_mark_ancestors(&cache, dir_state, nid);
                if (++eperm_retried > DW_CACHE_MAX_DIRTY_DIRS) {
                    fallback = true;
                    break;
                }
            }
        }
        if (!fallback && !cancelled && eperm_retried > 0u) {
            uint32_t total_dirty = 0u;
            for (uint32_t d = 0u; d < cache.hdr.dir_count; d++) {
                if (dir_state[d] >= (uint8_t)DW_CDIR_SHALLOW) {
                    total_dirty++;
                }
            }
            if (dir_state[0] == (uint8_t)DW_CDIR_RECURSIVE ||
                total_dirty > DW_CACHE_MAX_DIRTY_DIRS ||
                (cache.hdr.dir_count > 1024u && total_dirty > cache.hdr.dir_count / 3u)) {
                fallback = true;
            }
        }
    }

    /* Step 1: Enumeration-based survival check on ANCESTOR and SHALLOW directories. */
    if (!fallback && !cancelled) {
        if (!dw_step1_check_survival(&cache,
                                     physical_root,
                                     root_dev,
                                     live_volume->is_volume_root_scan,
                                     cancel_requested,
                                     dir_state,
                                     survived_dir)) {
            if (dw_is_cancelled(cancel_requested)) {
                cancelled = true;
            } else {
                fallback = true;
            }
        }
    }

    /* Step 2a: Mark every surviving cached node. */
    if (!fallback && !cancelled) {
        if (!dw_mark_kept_nodes(&cache, dir_state, survived_dir, cancel_requested, kept_bitmap)) {
            if (dw_is_cancelled(cancel_requested)) {
                cancelled = true;
            } else {
                fallback = true;
            }
        }
    }

    /* Step 2b: Pre-seed dedup tables from kept shared refs and detect shrinking/partial groups. */
    if (!fallback && cache.hdr.shared_ref_count > 0u) {
        shared_node_bits = (uint8_t *)dw_platform_alloc_pages(kept_bitmap_bytes);
        shared_action = (uint8_t *)calloc(cache.hdr.shared_ref_count, 1u);
        shared_promoted_flag = (uint8_t *)calloc(cache.hdr.shared_ref_count, 1u);
        if (!shared_node_bits || !shared_action || !shared_promoted_flag) {
            fallback = true;
        }
    }

    if (!fallback && cache.hdr.shared_ref_count > 0u) {
        DwSharedCountMap old_counts;
        if (!dw_scmap_init(&old_counts, cache.hdr.shared_ref_count)) {
            fallback = true;
        } else {
            for (uint32_t si = 0u; si < cache.hdr.shared_ref_count; si++) {
                if ((si & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
                    cancelled = true;
                    break;
                }
                const DwCacheSharedRef *sr = &cache.shared_refs[si];
                const bool is_kept =
                    (kept_bitmap[sr->node_id >> 3] & (uint8_t)(1u << (sr->node_id & 7u))) != 0u;
                if (!is_kept &&
                    (sr->kind == DW_SHARED_KIND_CLONE || sr->kind == DW_SHARED_KIND_PARTIAL)) {
                    /* P0-1: Discarding ANY full or partial clone can change a surviving partial clone's private_bytes. */
                    out_state->partial_group_touched = true;
                    if (sr->file_id != 0u &&
                        !dw_push_prev_dirty_clone(out_state, sr->dev_id, sr->file_id, sr->key_lo)) {
                        fallback = true;
                        break;
                    }
                }
                if (sr->kind == DW_SHARED_KIND_PARTIAL) {
                    /* P0-3: On non-volume-root scans, an external partner outside the root can disappear unseen. */
                    if (!is_kept || !live_volume->is_volume_root_scan) {
                        out_state->partial_group_touched = true;
                    }
                    continue;
                }
                DwSharedCountSlot *slot = dw_scmap_get_or_add(&old_counts, sr->kind, sr->dev_id, sr->key_lo);
                if (slot == NULL) {
                    fallback = true;
                    break;
                }
                slot->count++;
                if (sr->kind == DW_SHARED_KIND_HARDLINK && sr->link_count > slot->max_nlink) {
                    slot->max_nlink = sr->link_count;
                }
                if (is_kept) {
                    slot->kept_count++;
                }
            }
            if (!fallback && !cancelled && out_state->prev_dirty_clone_count > 1u) {
                qsort(out_state->prev_dirty_clones,
                      out_state->prev_dirty_clone_count,
                      sizeof(DwPrevCloneKey),
                      dw_prev_clone_cmp);
            }

            uint32_t external_reval_count = 0u;
            uint32_t i = 0u;
            while (!fallback && !cancelled && i < cache.hdr.shared_ref_count) {
                if ((i & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
                    cancelled = true;
                    break;
                }
                DwNodeId oid = cache.shared_refs[i].node_id;
                uint32_t j = i + 1u;
                while (j < cache.hdr.shared_ref_count && cache.shared_refs[j].node_id == oid) {
                    j++;
                }
                if ((kept_bitmap[oid >> 3] & (uint8_t)(1u << (oid & 7u))) == 0u) {
                    i = j;
                    continue;
                }
                shared_node_bits[oid >> 3] |= (uint8_t)(1u << (oid & 7u));

                int32_t hl_idx = -1;
                int32_t cl_idx = -1;
                bool has_partial = false;
                bool hl_shrank = false;
                bool cl_shrank = false;
                bool is_external = false;
                for (uint32_t k = i; k < j; k++) {
                    const DwCacheSharedRef *sr = &cache.shared_refs[k];
                    if (sr->kind == DW_SHARED_KIND_PARTIAL) {
                        has_partial = true;
                        continue;
                    }
                    const DwSharedCountSlot *slot =
                        dw_scmap_find(&old_counts, sr->kind, sr->dev_id, sr->key_lo);
                    bool shrank = (slot != NULL && slot->kept_count < slot->count);
                    if (sr->kind == DW_SHARED_KIND_HARDLINK) {
                        hl_idx = (int32_t)k;
                        /* P0-3: Incomplete hardlink group proves an alias outside the watched root. */
                        bool ext_hl = (slot != NULL && slot->max_nlink > slot->count);
                        hl_shrank = hl_shrank || shrank || ext_hl;
                        is_external = is_external || ext_hl;
                    } else if (sr->kind == DW_SHARED_KIND_CLONE) {
                        cl_idx = (int32_t)k;
                        /* P0-3: Singleton full clone inside non-volume-root scan has its partner outside root. */
                        bool ext_cl = (!live_volume->is_volume_root_scan &&
                                       slot != NULL && slot->count == 1u);
                        cl_shrank = cl_shrank || shrank || ext_cl;
                        is_external = is_external || ext_cl;
                    }
                }
                if (hl_shrank && has_partial) {
                    out_state->partial_group_touched = true;
                }
                if (is_external && ++external_reval_count > DW_CACHE_MAX_PARTIAL_REFRESH) {
                    fallback = true;
                    break;
                }

                const uint32_t old_flags = cache.nodes[oid].attrs & DW_FLAG_MASK;
                const bool was_dup = (old_flags & (DW_FLAG_HARDLINK_DUP | DW_FLAG_CLONE_SHARED)) != 0u;
                bool became_dup = false;
                bool hl_is_first = false;

                if (hl_idx >= 0) {
                    const DwCacheSharedRef *hr = &cache.shared_refs[hl_idx];
                    DwError derr = DW_OK;
                    bool is_first = dw_dedup_insert_if_absent(hardlink_dedup,
                                                              (uint64_t)hr->dev_id,
                                                              hr->key_lo,
                                                              &derr);
                    if (derr != DW_OK) {
                        fallback = true;
                        break;
                    }
                    hl_is_first = is_first;
                    if (!is_first) {
                        became_dup = true;
                        shared_action[i] = (uint8_t)DW_SACT_DEMOTE_HL_DUP;
                        out_state->cached_hardlinks_deduped++;
                        out_state->cached_hardlink_saved += hr->raw_alloc;
                    }
                }

                /*
                 * Always check clone dedup when this node has a clone ref and is
                 * the surviving representative of its hardlink group (fixes P0-3!).
                 */
                if (!became_dup && cl_idx >= 0) {
                    const DwCacheSharedRef *cr = &cache.shared_refs[cl_idx];
                    DwError derr = DW_OK;
                    bool is_first = dw_dedup_insert_tagged(clone_dedup,
                                                           (uint64_t)cr->dev_id,
                                                           cr->key_lo,
                                                           cr->clone_tag,
                                                           &derr);
                    if (derr != DW_OK) {
                        fallback = true;
                        break;
                    }
                    if (!is_first) {
                        became_dup = true;
                        shared_action[i] = (uint8_t)DW_SACT_DEMOTE_CL_DUP;
                        out_state->cached_clones_deduped++;
                        out_state->cached_clone_saved += cr->raw_alloc;
                    }
                }

                if (!became_dup && (hl_idx >= 0 || cl_idx >= 0)) {
                    if (was_dup) {
                        shared_action[i] = (uint8_t)DW_SACT_PROMOTE_PRIMARY;
                        shared_promoted_flag[i] |= 1u;
                    } else if (hl_shrank || cl_shrank) {
                        shared_promoted_flag[i] |= 1u;
                    }
                }
                /* Bit 1: surviving representative of shrinking hardlink group (even if clone-deduped, P0-2). */
                if (hl_idx >= 0 && hl_shrank && hl_is_first) {
                    shared_promoted_flag[i] |= 2u;
                }
                i = j;
            }
            dw_scmap_destroy(&old_counts);
        }
    }

    /*
     * Step 2c: Copy kept subtrees into target DwTree and build shallow skip tables.
     * Adopt freshly compacted gen-0 caches regardless of average filename length;
     * compact only on gen-16 rollover or >25% + 4 MiB dead-name growth (P1-14).
     */
    const uint64_t base_names = (cache.hdr.base_name_bytes > 0u)
                                    ? cache.hdr.base_name_bytes
                                    : (uint64_t)cache.name_total_bytes;
    const bool name_bloated =
        (cache.hdr.incremental_gen > 0u) &&
        ((uint64_t)cache.name_total_bytes > base_names + base_names / 4u + (4u * 1024u * 1024u));
    const bool adopt_names =
        !fallback && !cancelled &&
        cache.hdr.incremental_gen < DW_CACHE_COMPACT_GEN &&
        !name_bloated;

    if (!fallback && !cancelled) {
        shallow_table = dw_shallow_table_create();
        if (shallow_table == NULL) {
            fallback = true;
        }
    }

    typedef struct DwQueuedWork {
        DwNodeId new_dir;
        uint32_t shallow_idx;
        uint16_t depth;
        uint64_t expected_ino;
        char *path;
    } DwQueuedWork;

    DwQueuedWork *work_list = NULL;
    uint32_t work_count = 0u;
    uint32_t work_cap = 0u;

    if (!fallback && !cancelled) {
        dw_tree_lock(tree);
        if (adopt_names) {
            if (dw_tree_adopt_name_blocks(tree,
                                          cache.hdr.name_block_count,
                                          cache.hdr.name_block_used,
                                          cache.name_bytes,
                                          cache.name_total_bytes) != DW_OK) {
                fallback = true;
            } else {
                /* Release duplicate source name buffer immediately (P1-23). */
                dw_platform_free_pages(cache.name_bytes, cache.name_total_bytes);
                cache.name_bytes = NULL;
                cache.name_total_bytes = 0u;
            }
        }
        /*
         * Preserve cached root markers derived from root's direct children (.git,
         * CACHEDIR.TAG, EPERM) when root is not SHALLOW. Never OR cached TM_EXCLUDED
         * because dw_scanner_backend_init() already probed live root TM_EXCLUDED (P1-26).
         */
        if (!fallback && dir_state[0] != (uint8_t)DW_CDIR_SHALLOW) {
            uint32_t cached_root_flags =
                (cache.nodes[0].attrs & DW_FLAG_MASK) &
                (DW_FLAG_GIT_REPO | DW_FLAG_GIT_WORKTREE | DW_FLAG_CACHEDIR_TAG | DW_FLAG_EPERM_SKIPPED);
            if (cached_root_flags != 0u) {
                tree->node_blocks[0][0].attrs |= cached_root_flags;
            }
        }
        dw_tree_unlock(tree);
    }

    if (!fallback && !cancelled) {
        size_t sc_cap = 256u;
        size_t sc_sp = 0u;
        DwCopyFrame *stack = (DwCopyFrame *)malloc(sc_cap * sizeof(*stack));
        if (stack == NULL) {
            fallback = true;
        } else {
            char *root_dup = NULL;
            if (dir_state[0] != (uint8_t)DW_CDIR_CLEAN) {
                size_t rl = strlen(physical_root);
                root_dup = (char *)malloc(rl + 1u);
                if (root_dup == NULL) {
                    fallback = true;
                } else {
                    memcpy(root_dup, physical_root, rl + 1u);
                }
            }
            if (!fallback) {
                stack[sc_sp].old_dir = 0u;
                stack[sc_sp].new_dir = 0u;
                stack[sc_sp].depth = 0u;
                stack[sc_sp].in_clean = (dir_state[0] == (uint8_t)DW_CDIR_CLEAN);
                stack[sc_sp].phys_path = root_dup;
                sc_sp++;
            }

            uint32_t copied_nodes = 0u;
            dw_tree_lock(tree);

            while (sc_sp > 0u && !fallback && !cancelled) {
                if (dw_is_cancelled(cancel_requested)) {
                    cancelled = true;
                    break;
                }

                DwCopyFrame f = stack[--sc_sp];
                const uint32_t odidx = cache.nodes[f.old_dir].alloc_or_dir;
                const uint8_t ds = f.in_clean ? (uint8_t)DW_CDIR_CLEAN : dir_state[odidx];

                if (ds == (uint8_t)DW_CDIR_RECURSIVE) {
                    DwNode *nd = &tree->node_blocks[f.new_dir >> DW_NODE_BLOCK_SHIFT]
                                                   [f.new_dir & (DW_NODE_BLOCK_LEN - 1u)];
                    nd->attrs &= ~(DW_DIR_REFRESH_CLEAR_FLAGS);

                    if (work_count == work_cap) {
                        uint32_t ncap = (work_cap == 0u) ? 64u : work_cap * 2u;
                        DwQueuedWork *grown = (DwQueuedWork *)realloc(work_list, (size_t)ncap * sizeof(*grown));
                        if (grown == NULL) {
                            free(f.phys_path);
                            fallback = true;
                            break;
                        }
                        work_list = grown;
                        work_cap = ncap;
                    }
                    work_list[work_count].new_dir = f.new_dir;
                    work_list[work_count].shallow_idx = DW_SHALLOW_NONE;
                    work_list[work_count].depth = f.depth;
                    work_list[work_count].expected_ino = cache.dir_file_ids[odidx];
                    work_list[work_count].path = f.phys_path;
                    work_count++;
                    out_state->dirty_dirs_rescanned++;
                    continue;
                }

                const bool is_shallow = (ds == (uint8_t)DW_CDIR_SHALLOW);
                if (!is_shallow) {
                    /* Match cold dirs_scanned semantics: enumerated non-stub dirs within depth (P2-20). */
                    if ((uint32_t)f.depth <= effective_max_depth &&
                        !dw_dir_is_stub(cache.nodes[f.old_dir].attrs, live_volume->is_volume_root_scan)) {
                        out_state->cached_dirs_reused++;
                    }
                    if ((cache.nodes[f.old_dir].attrs & DW_FLAG_EPERM_SKIPPED) != 0u) {
                        out_state->cached_eperm_reused++;
                    }
                    if ((cache.nodes[f.old_dir].attrs & DW_FLAG_DATALESS) != 0u) {
                        out_state->cached_dataless_reused++;
                    }
                }

                DwShallowSurvivedChild *surv_children = NULL;
                uint32_t surv_child_count = 0u;
                uint32_t surv_child_cap = 0u;

                for (DwNodeId ch = cache.dir_first_child[odidx];
                     ch != DW_NODE_NONE;
                     ch = cache.nodes[ch].next_sibling) {
                    if ((++copied_nodes & 4095u) == 0u && dw_is_cancelled(cancel_requested)) {
                        cancelled = true;
                        break;
                    }
                    const bool ch_is_dir = (cache.nodes[ch].attrs & DW_FLAG_DIR) != 0u;
                    if (!ch_is_dir) {
                        if (is_shallow) {
                            continue;
                        }
                        uint8_t act = (uint8_t)DW_SACT_NONE;
                        uint64_t raw_alloc = 0u;
                        uint32_t s_start = 0u;
                        uint32_t s_end = 0u;
                        bool has_shared = false;
                        if (shared_node_bits != NULL &&
                            (shared_node_bits[ch >> 3] & (uint8_t)(1u << (ch & 7u))) != 0u) {
                            has_shared = dw_find_shared_range(&cache, ch, &s_start, &s_end);
                            if (has_shared) {
                                act = shared_action[s_start];
                                raw_alloc = cache.shared_refs[s_start].raw_alloc;
                            }
                        }

                        DwNodeInput inp;
                        dw_copy_node_input_from_cache(&cache, ch, act, raw_alloc, !adopt_names, &inp);

                        DwNodeId new_id = DW_NODE_NONE;
                        DwError aerr = DW_OK;
                        if (adopt_names) {
                            aerr = dw_tree_append_preinterned(tree, f.new_dir, cache.nodes[ch].name_ref, &inp, &new_id);
                        } else {
                            dw_tree_unlock(tree);
                            aerr = dw_tree_add_node(tree, f.new_dir, &inp, &new_id);
                            dw_tree_lock(tree);
                        }
                        if (aerr != DW_OK) {
                            fallback = true;
                            break;
                        }

                        out_state->cached_files_reused++;
                        out_state->cached_bytes_reused += inp.alloc_size;
                        if ((inp.flags & DW_FLAG_DATALESS) != 0u) {
                            out_state->cached_dataless_reused++;
                        }

                        if (has_shared) {
                            DwCacheSharedRef updated[4];
                            uint32_t ucnt = 0u;
                            for (uint32_t si = s_start; si < s_end && ucnt < 4u; si++) {
                                updated[ucnt] = cache.shared_refs[si];
                                updated[ucnt].node_id = new_id;
                                updated[ucnt].from_worker = 0u;
                                ucnt++;
                            }
                            if (ucnt > 0u &&
                                dw_cache_recorder_add_batch_meta(recorder, NULL, NULL, 0u, updated, ucnt) != DW_OK) {
                                fallback = true;
                                break;
                            }
                            if (shared_promoted_flag[s_start] != 0u) {
                                const bool full_promote = ((shared_promoted_flag[s_start] & 1u) != 0u);
                                const bool shrink_hl = ((shared_promoted_flag[s_start] & 2u) != 0u);
                                bool node_has_full_clone = false;
                                uint64_t node_clone_id = 0u;
                                for (uint32_t cidx = s_start; cidx < s_end; cidx++) {
                                    if (cache.shared_refs[cidx].kind == DW_SHARED_KIND_CLONE) {
                                        node_has_full_clone = true;
                                        node_clone_id = cache.shared_refs[cidx].key_lo;
                                        break;
                                    }
                                }
                                for (uint32_t pidx = s_start; pidx < s_end; pidx++) {
                                    if (cache.shared_refs[pidx].kind == DW_SHARED_KIND_PARTIAL) {
                                        continue;
                                    }
                                    if (!full_promote &&
                                        cache.shared_refs[pidx].kind != DW_SHARED_KIND_HARDLINK) {
                                        continue;
                                    }
                                    bool do_shrink_val =
                                        shrink_hl && (cache.shared_refs[pidx].kind == DW_SHARED_KIND_HARDLINK);
                                    bool expect_cl = do_shrink_val && node_has_full_clone;
                                    if (!dw_push_promoted_ref(out_state,
                                                              &cache.shared_refs[pidx],
                                                              new_id,
                                                              do_shrink_val,
                                                              expect_cl,
                                                              node_clone_id)) {
                                        fallback = true;
                                        break;
                                    }
                                }
                                if (fallback) {
                                    break;
                                }
                            }
                        }
                        continue;
                    }

                    const uint32_t cdidx = cache.nodes[ch].alloc_or_dir;
                    if (!f.in_clean && !survived_dir[cdidx]) {
                        continue;
                    }

                    DwNodeInput inp;
                    dw_copy_node_input_from_cache(&cache, ch, (uint8_t)DW_SACT_NONE, 0u, !adopt_names, &inp);
                    DwNodeId new_child_id = DW_NODE_NONE;
                    DwError aerr = DW_OK;
                    if (adopt_names) {
                        aerr = dw_tree_append_preinterned(tree, f.new_dir, cache.nodes[ch].name_ref, &inp, &new_child_id);
                    } else {
                        dw_tree_unlock(tree);
                        aerr = dw_tree_add_node(tree, f.new_dir, &inp, &new_child_id);
                        dw_tree_lock(tree);
                    }
                    if (aerr != DW_OK) {
                        fallback = true;
                        break;
                    }

                    const uint32_t new_cdidx = dw_tree_dir_index(tree, new_child_id);
                    if (new_cdidx != DW_DIR_NONE &&
                        dw_cache_recorder_set_dir_ino(recorder, new_cdidx, cache.dir_file_ids[cdidx]) != DW_OK) {
                        fallback = true;
                        break;
                    }

                    const char *cname = dw_tree_node_name(tree, new_child_id);
                    size_t clen = strlen(cname);

                    if (is_shallow) {
                        if (surv_child_count == surv_child_cap) {
                            uint32_t ncap = (surv_child_cap == 0u) ? 16u : surv_child_cap * 2u;
                            DwShallowSurvivedChild *grown =
                                (DwShallowSurvivedChild *)realloc(surv_children, (size_t)ncap * sizeof(*grown));
                            if (grown == NULL) {
                                fallback = true;
                                break;
                            }
                            surv_children = grown;
                            surv_child_cap = ncap;
                        }
                        size_t name_off = 0u;
                        if (!dw_shallow_pool_append(shallow_table, cname, clen, &name_off)) {
                            fallback = true;
                            break;
                        }
                        surv_children[surv_child_count].name = (const char *)(uintptr_t)name_off;
                        surv_children[surv_child_count].file_id = cache.dir_file_ids[cdidx];
                        surv_children[surv_child_count].new_node_id = new_child_id;
                        surv_children[surv_child_count].name_len = (uint16_t)clen;
                        surv_children[surv_child_count].pad = 0u;
                        atomic_store_explicit(&surv_children[surv_child_count].observed, 0u, memory_order_relaxed);
                        surv_child_count++;
                    }

                    bool child_clean = f.in_clean || (dir_state[cdidx] == (uint8_t)DW_CDIR_CLEAN);
                    char *child_phys = NULL;
                    if (!child_clean) {
                        char joined[DW_PATH_MAX];
                        if (f.phys_path == NULL ||
                            !dw_join_phys_path(f.phys_path, strlen(f.phys_path), cname, clen, joined, sizeof(joined))) {
                            fallback = true;
                            break;
                        }
                        size_t jlen = strlen(joined);
                        child_phys = (char *)malloc(jlen + 1u);
                        if (child_phys == NULL) {
                            fallback = true;
                            break;
                        }
                        memcpy(child_phys, joined, jlen + 1u);
                    }

                    if (sc_sp == sc_cap) {
                        size_t ncap = sc_cap * 2u;
                        DwCopyFrame *grown = (DwCopyFrame *)realloc(stack, ncap * sizeof(*grown));
                        if (grown == NULL) {
                            free(child_phys);
                            fallback = true;
                            break;
                        }
                        stack = grown;
                        sc_cap = ncap;
                    }
                    stack[sc_sp].old_dir = ch;
                    stack[sc_sp].new_dir = new_child_id;
                    stack[sc_sp].depth = (uint16_t)(f.depth + 1u);
                    stack[sc_sp].in_clean = child_clean;
                    stack[sc_sp].phys_path = child_phys;
                    sc_sp++;
                }

                if (fallback || cancelled) {
                    free(surv_children);
                    free(f.phys_path);
                    break;
                }

                if (is_shallow) {
                    DwNode *nd = &tree->node_blocks[f.new_dir >> DW_NODE_BLOCK_SHIFT]
                                                   [f.new_dir & (DW_NODE_BLOCK_LEN - 1u)];
                    nd->attrs &= ~(DW_DIR_REFRESH_CLEAR_FLAGS);

                    if (shallow_table->dir_count == shallow_table->dir_cap) {
                        uint32_t ncap = (shallow_table->dir_cap == 0u) ? 64u : shallow_table->dir_cap * 2u;
                        DwShallowDirInfo *grown =
                            (DwShallowDirInfo *)realloc(shallow_table->dirs, (size_t)ncap * sizeof(*grown));
                        if (grown == NULL) {
                            free(surv_children);
                            free(f.phys_path);
                            fallback = true;
                            break;
                        }
                        shallow_table->dirs = grown;
                        shallow_table->dir_cap = ncap;
                    }
                    uint32_t sidx = shallow_table->dir_count++;
                    shallow_table->dirs[sidx].children = surv_children;
                    shallow_table->dirs[sidx].child_count = surv_child_count;

                    if (work_count == work_cap) {
                        uint32_t ncap = (work_cap == 0u) ? 64u : work_cap * 2u;
                        DwQueuedWork *grown = (DwQueuedWork *)realloc(work_list, (size_t)ncap * sizeof(*grown));
                        if (grown == NULL) {
                            free(f.phys_path);
                            fallback = true;
                            break;
                        }
                        work_list = grown;
                        work_cap = ncap;
                    }
                    work_list[work_count].new_dir = f.new_dir;
                    work_list[work_count].shallow_idx = sidx;
                    work_list[work_count].depth = f.depth;
                    work_list[work_count].expected_ino = cache.dir_file_ids[odidx];
                    work_list[work_count].path = f.phys_path;
                    work_count++;
                    out_state->dirty_dirs_rescanned++;
                } else {
                    free(surv_children);
                    free(f.phys_path);
                }
            }

            dw_tree_unlock(tree);
            while (sc_sp > 0u) {
                free(stack[--sc_sp].phys_path);
            }
            free(stack);
        }
    }

    const uint64_t old_event_id = cache.hdr.fsevents_id;
    const uint16_t old_gen = cache.hdr.incremental_gen;
    dw_loaded_cache_destroy(&cache);
    free(dir_state);
    free(survived_dir);
    dw_platform_free_pages(kept_bitmap, kept_bitmap_bytes);
    if (shared_node_bits != NULL) {
        dw_platform_free_pages(shared_node_bits, kept_bitmap_bytes);
    }
    free(shared_action);
    free(shared_promoted_flag);

    if (cancelled || fallback) {
        for (uint32_t wi = 0u; wi < work_count; wi++) {
            free(work_list[wi].path);
        }
        free(work_list);
        dw_shallow_table_destroy(shallow_table);
        free(out_state->promoted);
        out_state->promoted = NULL;
        out_state->promoted_count = 0u;
        out_state->promoted_cap = 0u;
        free(out_state->prev_dirty_clones);
        out_state->prev_dirty_clones = NULL;
        out_state->prev_dirty_clone_count = 0u;
        out_state->prev_dirty_clone_cap = 0u;
        dw_dedup_clear(hardlink_dedup);
        dw_dedup_clear(clone_dedup);
        out_state->used_incremental = false;
        return cancelled ? DW_ERR_CANCELLED : DW_OK;
    }

    dw_shallow_table_finalize(shallow_table);

    for (uint32_t wi = 0u; wi < work_count; wi++) {
        if ((uint32_t)work_list[wi].depth <= effective_max_depth) {
            (void)atomic_fetch_add_explicit(queued_dirs, 1u, memory_order_relaxed);
            DwError perr = dw_wq_push_shallow(wq,
                                              work_list[wi].new_dir,
                                              work_list[wi].depth,
                                              work_list[wi].shallow_idx,
                                              work_list[wi].expected_ino,
                                              work_list[wi].path);
            if (perr != DW_OK) {
                (void)atomic_fetch_sub_explicit(queued_dirs, 1u, memory_order_relaxed);
                for (uint32_t rj = wi; rj < work_count; rj++) {
                    free(work_list[rj].path);
                }
                free(work_list);
                dw_shallow_table_destroy(shallow_table);
                free(out_state->promoted);
                out_state->promoted = NULL;
                out_state->promoted_count = 0u;
                out_state->promoted_cap = 0u;
                free(out_state->prev_dirty_clones);
                out_state->prev_dirty_clones = NULL;
                out_state->prev_dirty_clone_count = 0u;
                out_state->prev_dirty_clone_cap = 0u;
                out_state->used_incremental = false;
                return perr;
            }
        }
        free(work_list[wi].path);
    }
    free(work_list);

    out_state->shallow_table = shallow_table;
    out_state->new_event_id = new_event_id;
    out_state->base_name_bytes = adopt_names ? base_names : 0u;
    out_state->used_incremental = true;
    out_state->next_gen = adopt_names ? (uint16_t)(old_gen + 1u) : 0u;
    /* Persist compacted generation immediately when adopt_names == false (P1-30). */
    out_state->skip_cache_save =
        adopt_names && (work_count == 0u) && (new_event_id <= old_event_id + DW_CACHE_MIN_EVENT_DRIFT);
    return DW_OK;
}

/* ============================================================================
 * Step 4: Post-Worker Verification & Shared/Partial Reconciliation
 * ============================================================================ */

/*
 * Authoritative live private_size & sharing state query (P0-8).
 * Never substitutes fallback_alloc when required APFS attributes are missing.
 */
static bool dw_query_live_file_private(const char *path,
                                       bool is_apfs,
                                       uint64_t fallback_alloc,
                                       DwLiveFileSharing *out) {
    memset(out, 0, sizeof(*out));
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS;
    al.fileattr = ATTR_FILE_LINKCOUNT;
    if (is_apfs) {
        al.forkattr = ATTR_CMNEXT_PRIVATESIZE | ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_EXT_FLAGS;
    }

    uint8_t buf[160];
    unsigned int qopts = (unsigned int)FSOPT_NOFOLLOW |
                         (is_apfs ? (unsigned int)FSOPT_ATTR_CMN_EXTENDED : 0u);
    if (getattrlist(path, &al, buf, sizeof(buf), qopts) != 0) {
        return false;
    }
    uint32_t len = 0u;
    memcpy(&len, buf, sizeof(len));
    if (len < sizeof(uint32_t) + sizeof(attribute_set_t) || len > sizeof(buf)) {
        return false;
    }
    size_t cur = sizeof(uint32_t);
    attribute_set_t ret;
    memcpy(&ret, buf + cur, sizeof(ret));
    cur += sizeof(ret);

    uint32_t link_count = 1u;
    bool has_nlink = false;
    if ((ret.fileattr & ATTR_FILE_LINKCOUNT) != 0u && cur + sizeof(link_count) <= len) {
        memcpy(&link_count, buf + cur, sizeof(link_count));
        cur += sizeof(link_count);
        has_nlink = true;
    }
    off_t priv_raw = 0;
    bool has_priv = false;
    if ((ret.forkattr & ATTR_CMNEXT_PRIVATESIZE) != 0u && cur + sizeof(priv_raw) <= len) {
        memcpy(&priv_raw, buf + cur, sizeof(priv_raw));
        cur += sizeof(priv_raw);
        has_priv = true;
    }
    uint64_t clone_id = 0u;
    bool has_clone = false;
    if ((ret.forkattr & ATTR_CMNEXT_CLONEID) != 0u && cur + sizeof(clone_id) <= len) {
        memcpy(&clone_id, buf + cur, sizeof(clone_id));
        cur += sizeof(clone_id);
        has_clone = true;
    }
    uint64_t ext_flags = 0u;
    bool has_ext = false;
    if ((ret.forkattr & ATTR_CMNEXT_EXT_FLAGS) != 0u && cur + sizeof(ext_flags) <= len) {
        memcpy(&ext_flags, buf + cur, sizeof(ext_flags));
        has_ext = true;
    }

    if (!has_nlink) {
        return false;
    }
    if (is_apfs && (!has_priv || !has_ext)) {
        return false;
    }

    uint64_t priv = has_priv ? ((priv_raw > 0) ? (uint64_t)priv_raw : 0u) : fallback_alloc;
    if (link_count > 1u) {
        priv = 0u;
    }
    uint32_t set_fl = 0u;
    uint32_t clr_fl = DW_FLAG_CLONE_PARTIAL;
    if (has_ext && (ext_flags & EF_SHARES_ALL_BLOCKS) == 0u &&
        (ext_flags & EF_MAY_SHARE_BLOCKS) != 0u) {
        set_fl |= DW_FLAG_CLONE_PARTIAL;
        clr_fl &= ~DW_FLAG_CLONE_PARTIAL;
    }

    out->private_size = priv;
    out->clone_id = clone_id;
    out->ext_flags = ext_flags;
    out->link_count = link_count;
    out->set_flags = set_fl;
    out->clear_flags = clr_fl;
    out->has_clone_id = has_clone;
    out->has_ext_flags = has_ext;
    return true;
}

typedef struct DwRefreshedLedger {
    DwNodeId node_id;
    uint32_t link_count;
    uint64_t ext_flags;
    bool has_ext_flags;
} DwRefreshedLedger;

static int dw_refreshed_ledger_cmp(const void *a, const void *b) {
    const DwRefreshedLedger *ra = (const DwRefreshedLedger *)a;
    const DwRefreshedLedger *rb = (const DwRefreshedLedger *)b;
    if (ra->node_id != rb->node_id) {
        return (ra->node_id < rb->node_id) ? -1 : 1;
    }
    return 0;
}

static bool dw_push_refreshed_ledger(DwRefreshedLedger **arr,
                                     uint32_t *count,
                                     uint32_t *cap,
                                     DwNodeId node_id,
                                     const DwLiveFileSharing *live) {
    if (*count == *cap) {
        uint32_t ncap = (*cap == 0u) ? 64u : (*cap * 2u);
        DwRefreshedLedger *grown = (DwRefreshedLedger *)realloc(*arr, (size_t)ncap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        *arr = grown;
        *cap = ncap;
    }
    DwRefreshedLedger *e = &(*arr)[(*count)++];
    e->node_id = node_id;
    e->link_count = live->link_count;
    e->ext_flags = live->ext_flags;
    e->has_ext_flags = live->has_ext_flags;
    return true;
}

static const DwRefreshedLedger *dw_find_refreshed_ledger(const DwRefreshedLedger *arr,
                                                         uint32_t count,
                                                         DwNodeId node_id) {
    uint32_t lo = 0u;
    uint32_t hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (arr[mid].node_id < node_id) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return (lo < count && arr[lo].node_id == node_id) ? &arr[lo] : NULL;
}

static bool dw_push_priv_update(DwFilePrivateUpdate **arr,
                                uint32_t *count,
                                uint32_t *cap,
                                DwNodeId node_id,
                                uint64_t private_size,
                                uint32_t set_flags,
                                uint32_t clear_flags) {
    if (*count == *cap) {
        uint32_t ncap = (*cap == 0u) ? 64u : (*cap * 2u);
        DwFilePrivateUpdate *grown = (DwFilePrivateUpdate *)realloc(*arr, (size_t)ncap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        *arr = grown;
        *cap = ncap;
    }
    DwFilePrivateUpdate *u = &(*arr)[(*count)++];
    u->node_id = node_id;
    u->ordinal = 0u;
    u->private_size = private_size;
    u->set_flags = set_flags;
    u->clear_flags = clear_flags;
    return true;
}

static bool dw_build_live_query_path(const DwTree *tree,
                                     const char *physical_root,
                                     bool root_needs_phys_prefix,
                                     DwNodeId node_id,
                                     char out_path[DW_PATH_MAX]) {
    char logical_path[DW_PATH_MAX];
    if (dw_tree_build_path(tree, node_id, logical_path, sizeof(logical_path), NULL) != DW_OK) {
        return false;
    }
    if (!root_needs_phys_prefix) {
        size_t len = strlen(logical_path);
        if (len >= DW_PATH_MAX) {
            return false;
        }
        memcpy(out_path, logical_path, len + 1u);
        return true;
    }
    int n = snprintf(out_path, DW_PATH_MAX, "%s%s", physical_root, logical_path);
    return n > 0 && (size_t)n < DW_PATH_MAX;
}

static bool dw_validate_live_hardlink_stat(const char *path, const DwPromotedRef *pr) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    if ((uint64_t)(uint32_t)st.st_dev != (uint64_t)pr->dev_id ||
        (uint64_t)st.st_ino != pr->key_lo) {
        return false;
    }
    uint64_t live_logical = (st.st_size > 0) ? (uint64_t)st.st_size : 0u;
    uint64_t live_alloc = (st.st_blocks > 0) ? (uint64_t)st.st_blocks * 512u : 0u;
    int64_t bt = (int64_t)st.st_birthtimespec.tv_sec;
    int64_t mt = (int64_t)st.st_mtimespec.tv_sec;
    if (bt <= 0) bt = mt;
    int64_t acq = (bt > mt) ? bt : mt;
    uint32_t live_acq =
        (acq <= 0) ? 0u : ((acq < (int64_t)UINT32_MAX) ? (uint32_t)acq : UINT32_MAX);
    return live_alloc == pr->expected_alloc &&
           live_logical == pr->expected_logical &&
           live_acq == pr->expected_acq_time;
}

DwError dw_scan_cache_reconcile_post_scan(DwTree *tree,
                                          const char *physical_root,
                                          uint64_t root_dev,
                                          uint64_t root_file_id,
                                          bool worker_invalidated,
                                          DwScanCacheRecorder *recorder,
                                          const DwIncrementalState *inc_state,
                                          const DW_ATOMIC_U32 *cancel_requested) {
    if (dw_is_cancelled(cancel_requested)) {
        return DW_ERR_CANCELLED;
    }
    if (worker_invalidated || tree == NULL || recorder == NULL ||
        inc_state == NULL || dw_cache_recorder_has_failed(recorder)) {
        return DW_ERR_BUSY;
    }

    /* P0-13: Revalidate root identity before publishing incremental result. */
    struct stat rst;
    if (stat(physical_root, &rst) != 0 || !S_ISDIR(rst.st_mode) ||
        (uint64_t)(uint32_t)rst.st_dev != root_dev ||
        (uint64_t)rst.st_ino != root_file_id) {
        return DW_ERR_BUSY;
    }

    /* P0-8: Verify every survived child directory in shallow_table was re-observed live. */
    if (!dw_shallow_table_all_observed(inc_state->shallow_table)) {
        return DW_ERR_BUSY;
    }

    if (recorder->shared_count == 0u) {
        return DW_OK;
    }

    /* P1-8: Re-check live memory budget using accumulated recorder->shared_count before allocating live_counts. */
    if (!dw_reconcile_within_mem_budget(tree, recorder->shared_count)) {
        atomic_store_explicit(&recorder->failed, 1u, memory_order_release);
        return DW_ERR_BUSY;
    }

    DwSharedCountMap live_counts;
    if (!dw_scmap_init(&live_counts, recorder->shared_count)) {
        return DW_ERR_BUSY;
    }

    bool partial_changed = inc_state->partial_group_touched;
    uint32_t kept_partial_count = 0u;

    for (uint32_t j = 0u; j < recorder->shared_count; j++) {
        if ((j & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            dw_scmap_destroy(&live_counts);
            return DW_ERR_CANCELLED;
        }
        const DwCacheSharedRef *sr = &recorder->shared_refs[j];
        if (sr->kind == DW_SHARED_KIND_PARTIAL) {
            if (sr->from_worker != 0u) {
                partial_changed = true;
            } else {
                kept_partial_count++;
            }
        } else if (sr->kind == DW_SHARED_KIND_CLONE && sr->from_worker != 0u) {
            partial_changed = true;
        }
        DwSharedCountSlot *slot = dw_scmap_get_or_add(&live_counts, sr->kind, sr->dev_id, sr->key_lo);
        if (slot == NULL) {
            dw_scmap_destroy(&live_counts);
            return DW_ERR_BUSY;
        }
        slot->count++;
        if (sr->from_worker == 0u) {
            slot->kept_count++;
            if (!slot->cached_meta_set) {
                slot->cached_meta_set = 1u;
                slot->cached_alloc = sr->raw_alloc;
                slot->cached_logical = sr->logical_size;
                slot->cached_acq_time = sr->acquired_time;
            }
        } else {
            slot->worker_count++;
            if (sr->link_count > slot->max_nlink) {
                slot->max_nlink = sr->link_count;
            }
            if ((sr->kind == DW_SHARED_KIND_CLONE || sr->kind == DW_SHARED_KIND_PARTIAL) &&
                (sr->file_id == 0u ||
                 !dw_prev_dirty_clones_contains(inc_state, sr->dev_id, sr->file_id, sr->key_lo))) {
                slot->worker_has_new_member = 1u;
            }
            if (slot->cached_meta_set && sr->kind == DW_SHARED_KIND_HARDLINK) {
                if (sr->raw_alloc != slot->cached_alloc ||
                    sr->logical_size != slot->cached_logical ||
                    sr->acquired_time != slot->cached_acq_time) {
                    slot->hardlink_mismatch = 1u;
                }
            }
        }
    }

    /* Check P0-1 (new cross-dir hardlinks/clones), P0-2 (hardlink edits), and P0-3 (new partial clones). */
    for (uint32_t si = 0u; si < live_counts.cap; si++) {
        if ((si & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            dw_scmap_destroy(&live_counts);
            return DW_ERR_CANCELLED;
        }
        const DwSharedCountSlot *s = &live_counts.slots[si];
        if (!s->used) {
            continue;
        }
        if (s->hardlink_mismatch != 0u) {
            dw_scmap_destroy(&live_counts);
            return DW_ERR_BUSY;
        }
        if (s->kind == DW_SHARED_KIND_HARDLINK && s->kept_count == 0u && s->worker_count > 0u &&
            s->max_nlink > 1u && s->count < s->max_nlink) {
            /* P0-1: Brand-new hardlink whose other link may live in an untouched CLEAN dir. */
            dw_scmap_destroy(&live_counts);
            return DW_ERR_BUSY;
        }
        if (s->kind == DW_SHARED_KIND_CLONE && s->kept_count == 0u && s->worker_count > 0u &&
            inc_state->cached_files_reused > 0u && s->worker_has_new_member != 0u) {
            /* P0-1: New worker-only full-clone member could share blocks with an ordinary cached source. */
            dw_scmap_destroy(&live_counts);
            return DW_ERR_BUSY;
        }
        if (s->kind == DW_SHARED_KIND_PARTIAL && s->kept_count == 0u && s->worker_count > 0u &&
            inc_state->cached_files_reused > 0u && s->worker_has_new_member != 0u) {
            /* P0-3: New partial clone unless its clone_id already existed in cached full clones. */
            const DwSharedCountSlot *cl_slot =
                dw_scmap_find(&live_counts, DW_SHARED_KIND_CLONE, s->dev_id, s->key_lo);
            if (cl_slot == NULL || cl_slot->kept_count == 0u) {
                dw_scmap_destroy(&live_counts);
                return DW_ERR_BUSY;
            }
        }
    }

    /* Secondary P0-2 check in case a worker ref arrived before a cached ref. */
    for (uint32_t j = 0u; j < recorder->shared_count; j++) {
        if ((j & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            dw_scmap_destroy(&live_counts);
            return DW_ERR_CANCELLED;
        }
        const DwCacheSharedRef *sr = &recorder->shared_refs[j];
        if (sr->kind != DW_SHARED_KIND_HARDLINK || sr->from_worker == 0u) {
            continue;
        }
        const DwSharedCountSlot *slot = dw_scmap_find(&live_counts, sr->kind, sr->dev_id, sr->key_lo);
        if (slot != NULL && slot->cached_meta_set &&
            (sr->raw_alloc != slot->cached_alloc ||
             sr->logical_size != slot->cached_logical ||
             sr->acquired_time != slot->cached_acq_time)) {
            dw_scmap_destroy(&live_counts);
            return DW_ERR_BUSY;
        }
    }

    /* P0-3/P0-4: If partial clone sharing changed and too many kept partial clones exist, full fallback. */
    if (partial_changed && kept_partial_count > DW_CACHE_MAX_PARTIAL_REFRESH) {
        dw_scmap_destroy(&live_counts);
        return DW_ERR_BUSY;
    }

    DwFilePrivateUpdate *updates = NULL;
    uint32_t update_count = 0u;
    uint32_t update_cap = 0u;
    DwRefreshedLedger *ledger_updates = NULL;
    uint32_t ledger_count = 0u;
    uint32_t ledger_cap = 0u;
    DwError result = DW_OK;

    const bool root_needs_phys_prefix =
        (strcmp(tree->root_path, "/") == 0 && strcmp(physical_root, "/System/Volumes/Data") == 0);
    const bool is_apfs = tree->volume.is_apfs;

    /* Any kept sole-survivor shared file that gained a new twin in Step 3 drops private_size to 0. */
    for (uint32_t j = 0u; j < recorder->shared_count && result == DW_OK; j++) {
        if ((j & 65535u) == 0u && dw_is_cancelled(cancel_requested)) {
            result = DW_ERR_CANCELLED;
            break;
        }
        const DwCacheSharedRef *sr = &recorder->shared_refs[j];
        if (sr->from_worker != 0u) {
            continue;
        }
        if (sr->kind == DW_SHARED_KIND_PARTIAL) {
            if (!partial_changed) {
                continue;
            }
            char query_path[DW_PATH_MAX];
            if (!dw_build_live_query_path(tree, physical_root, root_needs_phys_prefix,
                                          sr->node_id, query_path)) {
                result = DW_ERR_BUSY;
                break;
            }
            uint64_t alloc = dw_tree_subtree_alloc(tree, sr->node_id);
            DwLiveFileSharing live;
            if (!dw_query_live_file_private(query_path, is_apfs, alloc, &live) ||
                !dw_push_priv_update(&updates, &update_count, &update_cap,
                                     sr->node_id, live.private_size, live.set_flags, live.clear_flags) ||
                !dw_push_refreshed_ledger(&ledger_updates, &ledger_count, &ledger_cap,
                                          sr->node_id, &live)) {
                result = DW_ERR_BUSY;
                break;
            }
            continue;
        }
        const DwSharedCountSlot *slot = dw_scmap_find(&live_counts, sr->kind, sr->dev_id, sr->key_lo);
        if (slot != NULL && slot->count > 1u &&
            sr->node_id < tree->count &&
            dw_tree_subtree_private(tree, sr->node_id) > 0u) {
            if (!dw_push_priv_update(&updates, &update_count, &update_cap,
                                     sr->node_id, 0u, 0u, 0u)) {
                result = DW_ERR_BUSY;
                break;
            }
        }
    }

    /* Validate shrinking hardlink groups (P0-2) and refresh sole-survivor primaries (P0-15). */
    for (uint32_t i = 0u; i < inc_state->promoted_count && result == DW_OK; i++) {
        if ((i & 255u) == 0u && dw_is_cancelled(cancel_requested)) {
            result = DW_ERR_CANCELLED;
            break;
        }
        const DwPromotedRef *pr = &inc_state->promoted[i];
        const DwSharedCountSlot *slot = dw_scmap_find(&live_counts, pr->kind, pr->dev_id, pr->key_lo);
        const bool still_multi = (slot != NULL && slot->count > 1u);
        const bool need_hl_check = (pr->kind == DW_SHARED_KIND_HARDLINK && pr->shrink_validate != 0u);

        if (still_multi && !need_hl_check) {
            continue;
        }
        char query_path[DW_PATH_MAX];
        if (!dw_build_live_query_path(tree, physical_root, root_needs_phys_prefix,
                                      pr->new_node_id, query_path)) {
            result = DW_ERR_BUSY;
            break;
        }
        if (need_hl_check && !dw_validate_live_hardlink_stat(query_path, pr)) {
            /* P0-2: Hardlink was resized/modified before the dirty/external alias changed. */
            result = DW_ERR_BUSY;
            break;
        }
        const bool is_clone_dup = ((dw_tree_flags(tree, pr->new_node_id) & DW_FLAG_CLONE_SHARED) != 0u);
        const bool need_clone_check = (need_hl_check && pr->expect_full_clone != 0u);
        const DwSharedCountSlot *cl_slot =
            need_clone_check
                ? dw_scmap_find(&live_counts, DW_SHARED_KIND_CLONE, pr->dev_id, pr->expected_clone_id)
                : NULL;
        /* P0-2: Verify continued full-clone sharing on BOTH allocation-bearing primaries and clone dups! */
        const bool must_verify_clone =
            need_clone_check && (is_clone_dup || (cl_slot != NULL && cl_slot->count > 1u));
        if (still_multi && !must_verify_clone) {
            continue;
        }
        uint64_t alloc = dw_tree_subtree_alloc(tree, pr->new_node_id);
        DwLiveFileSharing live;
        if (!dw_query_live_file_private(query_path, is_apfs, alloc, &live)) {
            result = DW_ERR_BUSY;
            break;
        }
        if (must_verify_clone &&
            (!live.has_ext_flags || (live.ext_flags & EF_SHARES_ALL_BLOCKS) == 0u ||
             !live.has_clone_id || live.clone_id != pr->expected_clone_id)) {
            /* Hardlinked clone (primary or dup) broke CoW sharing via a dirty/external alias. */
            result = DW_ERR_BUSY;
            break;
        }
        if (still_multi) {
            if (!dw_push_refreshed_ledger(&ledger_updates, &ledger_count, &ledger_cap,
                                          pr->new_node_id, &live)) {
                result = DW_ERR_BUSY;
                break;
            }
            continue;
        }
        if (!dw_push_priv_update(&updates, &update_count, &update_cap,
                                 pr->new_node_id, live.private_size, live.set_flags, live.clear_flags) ||
            !dw_push_refreshed_ledger(&ledger_updates, &ledger_count, &ledger_cap,
                                      pr->new_node_id, &live)) {
            result = DW_ERR_BUSY;
            break;
        }
    }

    dw_scmap_destroy(&live_counts);

    if (result == DW_OK && update_count > 0u) {
        /* Apply all private_size updates in ONE linear sorted merge (P1-21). */
        if (dw_tree_apply_file_private_batch(tree, updates, update_count) != DW_OK) {
            result = DW_ERR_BUSY;
        }
    }

    /* P0-3: Sync recorder->shared_refs for refreshed files so persisted ledger stays exact. */
    if (result == DW_OK && ledger_count > 0u) {
        if (ledger_count > 1u) {
            qsort(ledger_updates, ledger_count, sizeof(*ledger_updates), dw_refreshed_ledger_cmp);
        }
        uint32_t out_n = 0u;
        for (uint32_t j = 0u; j < recorder->shared_count; j++) {
            DwCacheSharedRef sr = recorder->shared_refs[j];
            const DwRefreshedLedger *lu = dw_find_refreshed_ledger(ledger_updates, ledger_count, sr.node_id);
            if (lu == NULL) {
                recorder->shared_refs[out_n++] = sr;
                continue;
            }
            if (sr.kind == DW_SHARED_KIND_HARDLINK) {
                if (lu->link_count > 1u) {
                    sr.link_count = lu->link_count;
                    recorder->shared_refs[out_n++] = sr;
                }
            } else if (sr.kind == DW_SHARED_KIND_CLONE || sr.kind == DW_SHARED_KIND_PARTIAL) {
                if (lu->has_ext_flags) {
                    if ((lu->ext_flags & EF_SHARES_ALL_BLOCKS) != 0u) {
                        sr.kind = DW_SHARED_KIND_CLONE;
                        recorder->shared_refs[out_n++] = sr;
                    } else if ((lu->ext_flags & EF_MAY_SHARE_BLOCKS) != 0u) {
                        sr.kind = DW_SHARED_KIND_PARTIAL;
                        recorder->shared_refs[out_n++] = sr;
                    }
                    /* Else sole owner: drop obsolete clone/partial ledger entry. */
                }
            }
        }
        recorder->shared_count = out_n;
    }

    free(ledger_updates);
    free(updates);
    return result;
}

/* ============================================================================
 * Atomic Cache Save & flock-Serialized LRU Eviction
 * ============================================================================ */

static int dw_shared_ref_cmp(const void *a, const void *b) {
    const DwCacheSharedRef *sa = (const DwCacheSharedRef *)a;
    const DwCacheSharedRef *sb = (const DwCacheSharedRef *)b;
    if (sa->node_id != sb->node_id) {
        return (sa->node_id < sb->node_id) ? -1 : 1;
    }
    if (sa->kind != sb->kind) {
        return (sa->kind < sb->kind) ? -1 : 1;
    }
    return 0;
}

typedef struct DwCacheFileEntry {
    char name[256];
    time_t mtime;
    uint64_t size;
    dev_t dev;
    ino_t ino;
} DwCacheFileEntry;

static int dw_cache_file_cmp_oldest(const void *a, const void *b) {
    const DwCacheFileEntry *ea = (const DwCacheFileEntry *)a;
    const DwCacheFileEntry *eb = (const DwCacheFileEntry *)b;
    if (ea->mtime != eb->mtime) {
        return (ea->mtime < eb->mtime) ? -1 : 1;
    }
    return strcmp(ea->name, eb->name);
}

static bool dw_file_has_dwch_magic(const char *path, dev_t expect_dev, ino_t expect_ino) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    struct stat st;
    uint32_t magic = 0u;
    bool ok = (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
               st.st_dev == expect_dev && st.st_ino == expect_ino &&
               read(fd, &magic, sizeof(magic)) == (ssize_t)sizeof(magic) &&
               magic == DW_CACHE_MAGIC);
    (void)close(fd);
    return ok;
}

static void dw_evict_old_caches_locked(const char *cache_dir, const char *keep_basename) {
    DIR *dp = opendir(cache_dir);
    if (dp == NULL) {
        return;
    }
    DwCacheFileEntry *entries = NULL;
    uint32_t count = 0u;
    uint32_t cap = 0u;
    uint64_t total_bytes = 0u;
    time_t now_t = time(NULL);

    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        size_t len = strlen(name);
        if (len < 45u || len >= sizeof(entries[0].name)) {
            continue;
        }
        bool is_tmp = dw_is_scan_cache_tmp_filename(name, len);
        bool is_cache = !is_tmp && dw_is_scan_cache_filename(name, len);
        if (!is_tmp && !is_cache) {
            continue;
        }
        char full[DW_PATH_MAX];
        int n = snprintf(full, sizeof(full), "%s/%s", cache_dir, name);
        if (n <= 0 || (size_t)n >= sizeof(full)) {
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        /* Clean up abandoned DiskWhere temp files older than 10 minutes (strict grammar, P0-5). */
        if (is_tmp) {
            if (now_t > st.st_mtime && (now_t - st.st_mtime) > 600) {
                (void)unlink(full);
            }
            continue;
        }
        uint64_t fsz = (st.st_size > 0) ? (uint64_t)st.st_size : 0u;
        total_bytes += fsz;
        if (count == cap) {
            uint32_t ncap = (cap == 0u) ? 16u : cap * 2u;
            DwCacheFileEntry *grown = (DwCacheFileEntry *)realloc(entries, (size_t)ncap * sizeof(*grown));
            if (grown == NULL) {
                continue;
            }
            entries = grown;
            cap = ncap;
        }
        memcpy(entries[count].name, name, len + 1u);
        entries[count].mtime = st.st_mtime;
        entries[count].size = fsz;
        entries[count].dev = st.st_dev;
        entries[count].ino = st.st_ino;
        count++;
    }
    (void)closedir(dp);

    if (count > DW_CACHE_MAX_FILES || total_bytes > DW_CACHE_MAX_TOTAL_BYTES) {
        qsort(entries, count, sizeof(DwCacheFileEntry), dw_cache_file_cmp_oldest);
        uint32_t remaining = count;
        for (uint32_t i = 0u;
             i < count && (remaining > DW_CACHE_MAX_FILES || total_bytes > DW_CACHE_MAX_TOTAL_BYTES);
             i++) {
            if (keep_basename != NULL && strcmp(entries[i].name, keep_basename) == 0) {
                continue;
            }
            char full[DW_PATH_MAX];
            int n = snprintf(full, sizeof(full), "%s/%s", cache_dir, entries[i].name);
            if (n > 0 && (size_t)n < sizeof(full)) {
                /* Verify exact identity + DWCH magic before unlinking (P0-5, P1-29). */
                if (dw_file_has_dwch_magic(full, entries[i].dev, entries[i].ino) &&
                    unlink(full) == 0) {
                    remaining--;
                    total_bytes = (total_bytes >= entries[i].size) ? (total_bytes - entries[i].size) : 0u;
                }
            }
        }
    }
    free(entries);
}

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
                           const DW_ATOMIC_U32 *cancel_requested) {
    if (!opts->save_cache || !opts->stay_on_filesystem || opts->follow_symlinks ||
        opts->max_depth != 0u || !has_fsevents_uuid || root_file_id == 0u ||
        fsevents_id == 0u || tree == NULL || tree->is_imported ||
        recorder == NULL || dw_cache_recorder_has_failed(recorder) ||
        tree->count == 0u || tree->dir_count == 0u || tree->name_block_count == 0u) {
        return DW_OK;
    }
    if (tree->volume.is_apfs && !snapshots_probed) {
        return DW_OK;
    }
    if (dw_is_cancelled(cancel_requested)) {
        return DW_ERR_CANCELLED;
    }

    /* P0-14: Never persist a cache from a scan that encountered transient errors_other. */
    if (progress != NULL &&
        atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->errors_other,
                             memory_order_relaxed) > 0u) {
        return DW_OK;
    }

    /* P0-13: Revalidate root identity before publishing cache. */
    struct stat rst;
    if (stat(physical_root, &rst) != 0 || !S_ISDIR(rst.st_mode) ||
        (uint64_t)(uint32_t)rst.st_dev != root_dev ||
        (uint64_t)rst.st_ino != root_file_id) {
        return DW_OK;
    }

    char cache_dir[DW_PATH_MAX];
    char final_path[DW_PATH_MAX];
    if (!dw_resolve_cache_dir(opts, cache_dir) ||
        !dw_build_cache_file_path(cache_dir, logical_root, physical_root, opts, final_path)) {
        return DW_ERR_IO;
    }

    static _Atomic uint32_t s_tmp_seq = 0u;
    uint32_t seq = atomic_fetch_add_explicit(&s_tmp_seq, 1u, memory_order_relaxed);
    char tmp_path[DW_PATH_MAX];
    int tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%u", final_path, (int)getpid(), seq);
    if (tn <= 0 || (size_t)tn >= sizeof(tmp_path)) {
        return DW_ERR_IO;
    }

    int fd = open(tmp_path, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return DW_ERR_IO;
    }

    uint32_t mtime_count = 0u;
    for (uint32_t b = 0u; b < tree->node_block_count; b++) {
        if (tree->mtime_blocks[b] == NULL) {
            continue;
        }
        uint32_t base = b << DW_NODE_BLOCK_SHIFT;
        uint32_t lim = (tree->count - base < DW_NODE_BLOCK_LEN) ? (tree->count - base) : DW_NODE_BLOCK_LEN;
        const DwNode *nb = tree->node_blocks[b];
        for (uint32_t j = 0u; j < lim; j++) {
            if ((nb[j].attrs & DW_ATTR_MTIME) != 0u) {
                mtime_count++;
            }
        }
    }

    /* Sort & deduplicate recorder->shared_refs IN PLACE (zero duplicate RAM, P1-23). */
    uint32_t shared_count = recorder->shared_count;
    if (dw_is_cancelled(cancel_requested)) {
        (void)close(fd);
        (void)unlink(tmp_path);
        return DW_ERR_CANCELLED;
    }
    if (shared_count > 1u) {
        qsort(recorder->shared_refs, shared_count, sizeof(DwCacheSharedRef), dw_shared_ref_cmp);
        if (dw_is_cancelled(cancel_requested)) {
            (void)close(fd);
            (void)unlink(tmp_path);
            return DW_ERR_CANCELLED;
        }
        uint32_t dedup_n = 0u;
        for (uint32_t i = 0u; i < shared_count; i++) {
            if (dedup_n > 0u &&
                recorder->shared_refs[dedup_n - 1u].node_id == recorder->shared_refs[i].node_id &&
                recorder->shared_refs[dedup_n - 1u].kind == recorder->shared_refs[i].kind) {
                recorder->shared_refs[dedup_n - 1u] = recorder->shared_refs[i];
            } else {
                recorder->shared_refs[dedup_n++] = recorder->shared_refs[i];
            }
        }
        shared_count = dedup_n;
        recorder->shared_count = dedup_n;
    }
    for (uint32_t i = 0u; i < shared_count; i++) {
        recorder->shared_refs[i].from_worker = 0u;
    }

    DwCacheHeader hdr;
    memset(&hdr, 0, sizeof(hdr));
    if (!dw_write_all_fd(fd, &hdr, sizeof(hdr))) {
        (void)close(fd);
        (void)unlink(tmp_path);
        return DW_ERR_IO;
    }

    DwChunkWriter cw;
    if (!dw_cw_init(&cw, fd, cancel_requested)) {
        (void)close(fd);
        (void)unlink(tmp_path);
        return DW_ERR_OOM;
    }

    size_t lroot_len = strlen(logical_root);
    size_t proot_len = strlen(physical_root);
    bool ok = (lroot_len > 0u && lroot_len < DW_PATH_MAX && proot_len > 0u && proot_len < DW_PATH_MAX);

    ok = ok && dw_cw_write(&cw, logical_root, lroot_len);
    ok = ok && dw_cw_write(&cw, physical_root, proot_len);

    for (uint32_t b = 0u; ok && b < tree->node_block_count; b++) {
        uint32_t base = b << DW_NODE_BLOCK_SHIFT;
        if (base >= tree->count) {
            break;
        }
        uint32_t cnt = (tree->count - base < DW_NODE_BLOCK_LEN) ? (tree->count - base) : DW_NODE_BLOCK_LEN;
        ok = dw_cw_write(&cw, tree->node_blocks[b], (size_t)cnt * sizeof(DwNode));
    }

    DwNodeId fc_buf[1024];
    uint32_t fc_used = 0u;
    for (uint32_t d = 0u; ok && d < tree->dir_count; d++) {
        const DwDirStats *ds = &tree->dir_blocks[d >> DW_DIR_BLOCK_SHIFT][d & (DW_DIR_BLOCK_LEN - 1u)];
        fc_buf[fc_used++] = ds->first_child;
        if (fc_used == 1024u) {
            ok = dw_cw_write(&cw, fc_buf, sizeof(fc_buf));
            fc_used = 0u;
        }
    }
    if (ok && fc_used > 0u) {
        ok = dw_cw_write(&cw, fc_buf, (size_t)fc_used * sizeof(DwNodeId));
    }

    uint64_t ino_buf[1024];
    uint32_t ino_used = 0u;
    for (uint32_t d = 0u; ok && d < tree->dir_count; d++) {
        ino_buf[ino_used++] = dw_rec_get_dir_ino(recorder, d);
        if (ino_used == 1024u) {
            ok = dw_cw_write(&cw, ino_buf, sizeof(ino_buf));
            ino_used = 0u;
        }
    }
    if (ok && ino_used > 0u) {
        ok = dw_cw_write(&cw, ino_buf, (size_t)ino_used * sizeof(uint64_t));
    }

    for (uint32_t b = 0u; ok && b < tree->name_block_count; b++) {
        size_t blen = (b + 1u < tree->name_block_count)
                          ? DW_NAME_BLOCK_LEN
                          : (size_t)tree->name_block_used;
        ok = dw_cw_write(&cw, tree->name_blocks[b], blen);
    }

    for (int k = 0; ok && k < (int)DW_SIDE_COUNT; k++) {
        uint32_t sc = tree->side[k].count;
        if (sc > 0u) {
            ok = dw_cw_write(&cw, tree->side[k].ids, (size_t)sc * sizeof(DwNodeId)) &&
                 dw_cw_write(&cw, tree->side[k].values, (size_t)sc * sizeof(uint64_t));
        }
    }

    DwCacheMtimePair mt_buf[1024];
    uint32_t mt_used = 0u;
    for (uint32_t b = 0u; ok && b < tree->node_block_count; b++) {
        if (tree->mtime_blocks[b] == NULL) {
            continue;
        }
        uint32_t base = b << DW_NODE_BLOCK_SHIFT;
        uint32_t lim = (tree->count - base < DW_NODE_BLOCK_LEN) ? (tree->count - base) : DW_NODE_BLOCK_LEN;
        const DwNode *nb = tree->node_blocks[b];
        const uint32_t *mb = tree->mtime_blocks[b];
        for (uint32_t j = 0u; j < lim; j++) {
            if ((nb[j].attrs & DW_ATTR_MTIME) != 0u) {
                mt_buf[mt_used].id = base + j;
                mt_buf[mt_used].mtime = mb[j];
                mt_used++;
                if (mt_used == 1024u) {
                    ok = dw_cw_write(&cw, mt_buf, sizeof(mt_buf));
                    mt_used = 0u;
                    if (!ok) {
                        break;
                    }
                }
            }
        }
    }
    if (ok && mt_used > 0u) {
        ok = dw_cw_write(&cw, mt_buf, (size_t)mt_used * sizeof(DwCacheMtimePair));
    }

    if (ok && shared_count > 0u) {
        ok = dw_cw_write(&cw, recorder->shared_refs, (size_t)shared_count * sizeof(DwCacheSharedRef));
    }

    ok = ok && dw_cw_flush(&cw);

    if (ok && !dw_is_cancelled(cancel_requested)) {
        hdr.magic = DW_CACHE_MAGIC;
        hdr.version = DW_CACHE_VERSION;
        hdr.endian_tag = DW_CACHE_ENDIAN_TAG;
        hdr.header_size = (uint32_t)sizeof(DwCacheHeader);
        hdr.node_sizeof = (uint32_t)sizeof(DwNode);
        hdr.shared_sizeof = (uint32_t)sizeof(DwCacheSharedRef);
        hdr.opts_bits = dw_pack_opts_bits(opts);
        hdr.max_depth = opts->max_depth;
        hdr.root_dev = root_dev;
        hdr.root_file_id = root_file_id;
        hdr.fsevents_id = fsevents_id;
        memcpy(hdr.fsevents_uuid, fsevents_uuid, 16u);
        hdr.scan_epoch = tree->scan_epoch;
        hdr.snapshot_fingerprint = snapshot_fingerprint;
        hdr.node_count = tree->count;
        hdr.dir_count = tree->dir_count;
        hdr.name_block_count = tree->name_block_count;
        hdr.name_block_used = tree->name_block_used;
        for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
            hdr.side_counts[k] = tree->side[k].count;
        }
        hdr.mtime_pair_count = mtime_count;
        hdr.shared_ref_count = shared_count;
        hdr.snapshot_count = tree->volume.snapshot_count;

        if (progress != NULL) {
            hdr.files_scanned = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->files_scanned, memory_order_relaxed);
            hdr.dirs_scanned = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->dirs_scanned, memory_order_relaxed);
            hdr.bytes_scanned = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->bytes_scanned, memory_order_relaxed);
            hdr.errors_eperm = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->errors_eperm, memory_order_relaxed);
            hdr.errors_other = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->errors_other, memory_order_relaxed);
            hdr.dataless_skipped = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->dataless_skipped, memory_order_relaxed);
            hdr.hardlinks_deduped = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->hardlinks_deduped, memory_order_relaxed);
            hdr.clones_deduped = atomic_load_explicit((DW_ATOMIC_U64 *)(uintptr_t)&progress->clones_deduped, memory_order_relaxed);
        }
        hdr.hardlink_dedup_saved = tree->volume.hardlink_dedup_saved_bytes;
        hdr.clone_dedup_saved = tree->volume.clone_dedup_saved_bytes;

        hdr.incremental_gen = incremental_gen;
        hdr.logical_root_len = (uint16_t)lroot_len;
        hdr.physical_root_len = (uint16_t)proot_len;
        hdr.fda_granted = tree->volume.fda_granted ? 1u : 0u;
        hdr.is_apfs = tree->volume.is_apfs ? 1u : 0u;
        hdr.is_volume_root_scan = tree->volume.is_volume_root_scan ? 1u : 0u;
        hdr.supports_clone_mapping = tree->volume.supports_clone_mapping ? 1u : 0u;
        hdr.snapshots_probed = snapshots_probed ? 1u : 0u;
        const uint64_t cur_name_bytes =
            (uint64_t)(tree->name_block_count - 1u) * (uint64_t)DW_NAME_BLOCK_LEN +
            (uint64_t)tree->name_block_used;
        hdr.base_name_bytes =
            (incremental_gen == 0u || base_name_bytes == 0u) ? cur_name_bytes : base_name_bytes;
        hdr.payload_uncompressed_bytes = cw.total_raw;
        hdr.payload_fnv64 = cw.fnv64;
        hdr.header_fnv64 =
            dw_fnv1a_update(dw_fnv1a_init(), &hdr, offsetof(DwCacheHeader, header_fnv64));

        ok = (lseek(fd, 0, SEEK_SET) == 0) && dw_write_all_fd(fd, &hdr, sizeof(hdr));
    }

    bool was_cancelled = cw.cancelled || dw_is_cancelled(cancel_requested);
    dw_cw_destroy(&cw);

    if (close(fd) != 0) {
        ok = false;
    }
    if (!ok || was_cancelled) {
        (void)unlink(tmp_path);
        return was_cancelled ? DW_ERR_CANCELLED : DW_ERR_IO;
    }

    /*
     * Serialize publication and LRU eviction across processes via non-blocking,
     * cancellation-aware flock retries. Abort cleanly on lock failure or cancel (P1-10).
     */
    char lock_path[DW_PATH_MAX];
    int ln = snprintf(lock_path, sizeof(lock_path), "%s/.cache.lock", cache_dir);
    if (ln <= 0 || (size_t)ln >= sizeof(lock_path)) {
        (void)unlink(tmp_path);
        return DW_ERR_IO;
    }
    int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock_fd < 0) {
        (void)unlink(tmp_path);
        return DW_ERR_IO;
    }

    bool locked = false;
    for (int attempt = 0; attempt < 40; attempt++) {
        if (dw_is_cancelled(cancel_requested)) {
            (void)close(lock_fd);
            (void)unlink(tmp_path);
            return DW_ERR_CANCELLED;
        }
        if (flock(lock_fd, LOCK_EX | LOCK_NB) == 0) {
            locked = true;
            break;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
        struct timespec ts = { 0, 5000000L }; /* 5 ms slice */
        (void)nanosleep(&ts, NULL);
    }
    if (!locked) {
        (void)close(lock_fd);
        (void)unlink(tmp_path);
        return dw_is_cancelled(cancel_requested) ? DW_ERR_CANCELLED : DW_ERR_BUSY;
    }

    /* Recheck cancellation under the held lock immediately before rename (P1-10). */
    if (dw_is_cancelled(cancel_requested)) {
        (void)flock(lock_fd, LOCK_UN);
        (void)close(lock_fd);
        (void)unlink(tmp_path);
        return DW_ERR_CANCELLED;
    }

    DwError ret = DW_OK;
    if (rename(tmp_path, final_path) != 0) {
        (void)unlink(tmp_path);
        ret = DW_ERR_IO;
    } else {
        const char *slash = strrchr(final_path, '/');
        dw_evict_old_caches_locked(cache_dir, (slash != NULL) ? (slash + 1) : final_path);
    }

    (void)flock(lock_fd, LOCK_UN);
    (void)close(lock_fd);
    return ret;
}

#else

/* ============================================================================
 * Non-macOS Stubs (Linux & Windows compile cleanly and run normal full scans)
 * ============================================================================ */

DwScanCacheRecorder *dw_cache_recorder_create(void) { return NULL; }
void dw_cache_recorder_destroy(DwScanCacheRecorder *rec) { (void)rec; }
bool dw_cache_recorder_has_failed(const DwScanCacheRecorder *rec) { (void)rec; return false; }
void dw_cache_recorder_mark_failed(DwScanCacheRecorder *rec) { (void)rec; }
DwError dw_cache_recorder_set_dir_ino(DwScanCacheRecorder *rec, uint32_t dir_idx, uint64_t file_id) {
    (void)rec; (void)dir_idx; (void)file_id;
    return DW_OK;
}
DwError dw_cache_recorder_add_batch_meta(DwScanCacheRecorder *rec,
                                         const uint32_t *dir_indices,
                                         const uint64_t *dir_file_ids,
                                         uint32_t dir_count,
                                         const DwCacheSharedRef *shared_refs,
                                         uint32_t shared_count) {
    (void)rec; (void)dir_indices; (void)dir_file_ids;
    (void)dir_count; (void)shared_refs; (void)shared_count;
    return DW_OK;
}
DwShallowDirInfo *dw_shallow_table_get_mut(DwShallowDirTable *table, uint32_t idx) {
    (void)table; (void)idx;
    return NULL;
}
bool dw_shallow_match_and_mark_observed(DwShallowDirInfo *info,
                                        const char *name,
                                        size_t name_len,
                                        uint64_t file_id,
                                        DwNodeId *out_new_id) {
    (void)info; (void)name; (void)name_len; (void)file_id; (void)out_new_id;
    return false;
}
void dw_shallow_table_destroy(DwShallowDirTable *table) { (void)table; }
void dw_incremental_state_destroy(DwIncrementalState *st) {
    if (st != NULL) {
        memset(st, 0, sizeof(*st));
    }
}
uint64_t dw_scan_cache_current_event_id(void) { return 0u; }
bool dw_scan_cache_volume_uuid(uint64_t root_dev, uint8_t out_uuid[16]) {
    (void)root_dev;
    if (out_uuid != NULL) {
        memset(out_uuid, 0, 16u);
    }
    return false;
}
bool dw_scan_cache_root_matches(const char *physical_root, uint64_t root_dev, uint64_t root_file_id) {
    (void)physical_root;
    (void)root_dev;
    (void)root_file_id;
    return true;
}
bool dw_scan_cache_resolve_dir_path(const DwScanOptions *opts, char *out_dir, size_t out_cap) {
    (void)opts;
    if (out_dir != NULL && out_cap > 0u) {
        out_dir[0] = '\0';
    }
    return false;
}
bool dw_scan_cache_is_internal_artifact(const char *name, size_t name_len) {
    (void)name;
    (void)name_len;
    return false;
}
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
                                          DwIncrementalState *out_state) {
    (void)logical_root; (void)physical_root; (void)opts; (void)root_dev;
    (void)root_file_id; (void)live_volume; (void)live_fda; (void)live_snapshots_probed;
    (void)live_snapshot_count; (void)live_snapshot_fingerprint;
    (void)effective_max_depth; (void)tree; (void)wq; (void)queued_dirs;
    (void)hardlink_dedup; (void)clone_dedup; (void)recorder; (void)cancel_requested;
    if (out_state != NULL) {
        memset(out_state, 0, sizeof(*out_state));
    }
    return DW_OK;
}
DwError dw_scan_cache_reconcile_post_scan(DwTree *tree,
                                          const char *physical_root,
                                          uint64_t root_dev,
                                          uint64_t root_file_id,
                                          bool worker_invalidated,
                                          DwScanCacheRecorder *recorder,
                                          const DwIncrementalState *inc_state,
                                          const DW_ATOMIC_U32 *cancel_requested) {
    (void)tree; (void)physical_root; (void)root_dev; (void)root_file_id;
    (void)worker_invalidated; (void)recorder; (void)inc_state; (void)cancel_requested;
    return DW_OK;
}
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
                           const DW_ATOMIC_U32 *cancel_requested) {
    (void)logical_root; (void)physical_root; (void)opts; (void)root_dev;
    (void)root_file_id; (void)fsevents_id; (void)fsevents_uuid; (void)has_fsevents_uuid;
    (void)snapshots_probed; (void)snapshot_fingerprint; (void)incremental_gen;
    (void)base_name_bytes; (void)tree; (void)recorder; (void)progress; (void)cancel_requested;
    return DW_OK;
}

#endif /* defined(__APPLE__) */
