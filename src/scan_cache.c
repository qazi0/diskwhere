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

#include "scan_cache_internal.h"

#include <CoreServices/CoreServices.h>
#include <compression.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * File Format
 * ============================================================================
 *
 * A header, a table with one entry per segment, then the segments. A segment is one block
 * of the tree or the recorder, so threads can pack and unpack them independently, straight
 * from and into place.
 */

#define DW_CACHE_MAGIC           0x48435744u /* "DWCH" */
#define DW_CACHE_VERSION         4u
#define DW_CACHE_ENDIAN_TAG      0x01020304u
#define DW_CACHE_MAX_FILES       4u
#define DW_CACHE_MAX_TOTAL_BYTES ((uint64_t)1536u * 1024u * 1024u)
#define DW_SEGMENT_MAX_BYTES     (4u * 1024u * 1024u)

typedef struct DwCacheHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t endian_tag;
    uint32_t header_size;
    uint32_t opts_bits;
    uint32_t segment_count;

    uint64_t roots_hash;
    uint64_t root_dev;
    uint64_t root_file_id;
    uint64_t fsevents_id;
    uint8_t fsevents_uuid[16];
    uint64_t snapshot_fingerprint;
    uint32_t snapshot_count;

    uint32_t node_count;
    uint32_t dir_count;
    uint32_t name_block_count;
    uint32_t name_block_used;
    uint32_t side_counts[DW_SIDE_COUNT];
    uint32_t ref_count;
    uint32_t generation;      /* Rescans since the last full scan */
    uint64_t base_name_bytes; /* Name store right after the last full scan or cleanup */
    uint64_t uncertain_bytes; /* Private bytes that may be outdated, see rescan.c */
    uint64_t full_scan_ms;    /* How long the last full scan took */

    uint8_t fda_granted;
    uint8_t is_apfs;
    uint8_t is_volume_root_scan;
    uint8_t supports_clone_mapping;
    uint8_t snapshots_probed;
    uint8_t reserved[3];

    uint64_t table_hash;
    uint64_t header_hash; /* Always last */
} DwCacheHeader;

typedef struct DwSegmentEntry {
    uint64_t offset;
    uint64_t hash;   /* Of the stored bytes */
    uint32_t stored; /* Same as raw: not compressed */
    uint32_t raw;    /* 0: the block does not exist */
} DwSegmentEntry;

_Static_assert(sizeof(DwCacheHeader) % 8u == 0u, "DwCacheHeader must not end in padding");
_Static_assert(sizeof(DwSegmentEntry) == 24u, "DwSegmentEntry must stay 24 bytes");
_Static_assert(sizeof(DwCacheSharedRef) == 24u, "DwCacheSharedRef must stay 24 bytes");
_Static_assert(sizeof(DwNode) == 28u, "Bump DW_CACHE_VERSION when DwNode changes");

/* ============================================================================
 * Small Utilities
 * ============================================================================ */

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

/* Fast checksum over whole blocks: four lanes of 8 bytes each. */
static uint64_t dw_hash_block(const void *data, size_t len) {
    const uint64_t k1 = 0x9e3779b185ebca87ULL;
    const uint64_t k2 = 0xc2b2ae3d27d4eb4fULL;
    const uint8_t *p = (const uint8_t *)data;
    uint64_t lane[4] = { k1, k2, k1 ^ k2, (uint64_t)len * k1 };
    for (; len >= 32u; p += 32, len -= 32u) {
        for (int i = 0; i < 4; i++) {
            uint64_t w;
            memcpy(&w, p + 8 * i, sizeof(w));
            const uint64_t x = lane[i] + w * k2;
            lane[i] = ((x << 31) | (x >> 33)) * k1;
        }
    }
    uint8_t tail[32] = { 0u };
    memcpy(tail, p, len);
    uint64_t h = dw_fnv1a_update(dw_fnv1a_init(), tail, sizeof(tail));
    for (int i = 0; i < 4; i++) {
        h = (h ^ lane[i]) * k2;
        h ^= h >> 29;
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

static bool dw_pwrite_all(int fd, const void *buf, size_t len, uint64_t at) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0u) {
        ssize_t n = pwrite(fd, p, len, (off_t)at);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        p += n;
        at += (uint64_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool dw_pread_all(int fd, void *buf, size_t len, uint64_t at) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0u) {
        ssize_t n = pread(fd, p, len, (off_t)at);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return false;
        }
        p += n;
        at += (uint64_t)n;
        len -= (size_t)n;
    }
    return true;
}

static uint32_t dw_block_count(uint32_t items, uint32_t shift) {
    return (uint32_t)(((uint64_t)items + (1u << shift) - 1u) >> shift);
}

uint64_t dw_tree_name_bytes(const DwTree *tree) {
    return (uint64_t)(tree->name_block_count - 1u) * DW_NAME_BLOCK_LEN + tree->name_block_used;
}

/* Positive value of an environment variable that may only lower a limit, for tests. */
static uint64_t dw_env_cap(const char *name, uint64_t limit) {
    const char *env = getenv(name);
    char *end = NULL;
    errno = 0;
    const unsigned long long v = (env != NULL) ? strtoull(env, &end, 10) : 0u;
    return (env != NULL && errno == 0 && end != env && *end == '\0' && v < limit) ? (uint64_t)v : limit;
}

/* Keep no saved scan that takes more than half of the memory to use again. */
static bool dw_cache_fits_memory(uint64_t nodes, uint64_t dirs, uint64_t refs) {
    uint64_t memory = 0u;
    size_t len = sizeof(memory);
    if (sysctlbyname("hw.memsize", &memory, &len, NULL, 0) != 0 || memory == 0u) {
        memory = (uint64_t)8u << 30;
    }
    return nodes * sizeof(DwNode) + dirs * (sizeof(DwDirStats) + sizeof(uint64_t)) + refs * sizeof(DwCacheSharedRef) <=
           dw_env_cap("DW_CACHE_MEM_BUDGET_BYTES", memory / 2u);
}

/* ============================================================================
 * Recorder
 * ============================================================================ */

DwScanCacheRecorder *dw_cache_recorder_create(uint64_t root_file_id) {
    DwScanCacheRecorder *rec = (DwScanCacheRecorder *)calloc(1u, sizeof(*rec));
    if (rec == NULL || pthread_mutex_init(&rec->lock, NULL) != 0) {
        free(rec);
        return NULL;
    }
    rec->max_refs = (uint32_t)dw_env_cap("DW_CACHE_MAX_SHARED_REFS", UINT32_MAX - 1u);
    if (dw_rec_reserve(rec, 1u, 0u) != DW_OK) {
        dw_cache_recorder_destroy(rec);
        return NULL;
    }
    *dw_rec_ino(rec, 0u) = root_file_id;
    return rec;
}

static void dw_rec_free_blocks(DwScanCacheRecorder *rec) {
    for (uint32_t i = 0u; i < rec->ino_block_count; i++) {
        dw_platform_free_pages(rec->ino_blocks[i], DW_REC_INO_LEN * sizeof(uint64_t));
    }
    for (uint32_t i = 0u; i < rec->ref_block_count; i++) {
        dw_platform_free_pages(rec->ref_blocks[i], DW_REC_REF_LEN * sizeof(DwCacheSharedRef));
    }
    free(rec->ino_blocks);
    free(rec->ref_blocks);
    rec->ino_blocks = NULL;
    rec->ref_blocks = NULL;
    rec->ino_block_count = 0u;
    rec->ref_block_count = 0u;
    rec->ref_count = 0u;
}

void dw_cache_recorder_destroy(DwScanCacheRecorder *rec) {
    if (rec == NULL) {
        return;
    }
    dw_rec_free_blocks(rec);
    (void)pthread_mutex_destroy(&rec->lock);
    free(rec);
}

bool dw_cache_recorder_has_failed(const DwScanCacheRecorder *rec) {
    return rec == NULL ||
           atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)&rec->failed, memory_order_acquire) != 0u;
}

void dw_cache_recorder_mark_failed(DwScanCacheRecorder *rec) {
    if (rec != NULL) {
        atomic_store_explicit(&rec->failed, 1u, memory_order_release);
    }
}

static DwError dw_rec_reserve_blocks(void ***list, uint32_t *count, uint32_t needed, size_t bytes) {
    if (needed <= *count) {
        return DW_OK;
    }
    void **grown = (void **)realloc(*list, (size_t)needed * sizeof(void *));
    if (grown == NULL) {
        return DW_ERR_OOM;
    }
    *list = grown;
    while (*count < needed) {
        void *block = dw_platform_alloc_pages(bytes);
        if (block == NULL) {
            return DW_ERR_OOM;
        }
        grown[(*count)++] = block;
    }
    return DW_OK;
}

DwError dw_rec_reserve(DwScanCacheRecorder *rec, uint32_t dirs, uint32_t refs) {
    if (refs > rec->max_refs) {
        return DW_ERR_FULL;
    }
    DwError err = dw_rec_reserve_blocks((void ***)&rec->ino_blocks, &rec->ino_block_count,
                                        dw_block_count(dirs, DW_REC_INO_SHIFT), DW_REC_INO_LEN * sizeof(uint64_t));
    return (err == DW_OK) ? dw_rec_reserve_blocks((void ***)&rec->ref_blocks, &rec->ref_block_count,
                                                  dw_block_count(refs, DW_REC_REF_SHIFT),
                                                  DW_REC_REF_LEN * sizeof(DwCacheSharedRef))
                          : err;
}

DwError dw_cache_recorder_add(DwScanCacheRecorder *rec,
                              const uint32_t *dir_indices,
                              const uint64_t *dir_file_ids,
                              uint32_t dir_count,
                              const DwCacheSharedRef *refs,
                              uint32_t ref_count) {
    if (dw_cache_recorder_has_failed(rec)) {
        return DW_ERR_FULL;
    }
    uint32_t dirs = 0u;
    for (uint32_t i = 0u; i < dir_count; i++) {
        dirs = (dir_indices[i] >= dirs) ? dir_indices[i] + 1u : dirs;
    }
    (void)pthread_mutex_lock(&rec->lock);
    DwError err = (ref_count <= rec->max_refs - rec->ref_count) ? dw_rec_reserve(rec, dirs, rec->ref_count + ref_count)
                                                                : DW_ERR_FULL;
    if (err == DW_OK) {
        for (uint32_t i = 0u; i < dir_count; i++) {
            *dw_rec_ino(rec, dir_indices[i]) = dir_file_ids[i];
        }
        for (uint32_t i = 0u; i < ref_count; i++) {
            *dw_rec_ref(rec, rec->ref_count++) = refs[i];
        }
    }
    (void)pthread_mutex_unlock(&rec->lock);
    if (err != DW_OK) {
        dw_cache_recorder_mark_failed(rec);
    }
    return err;
}

static int dw_u64_cmp(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a;
    const uint64_t y = *(const uint64_t *)b;
    return (x < y) ? -1 : (x > y);
}

void dw_cache_recorder_mark_external(DwScanCacheRecorder *rec, const DwTree *tree, uint64_t dev, DwDedupTable *clone_dedup) {
    uint32_t links = 0u;
    for (uint32_t i = 0u; i < rec->ref_count; i++) {
        links += (dw_rec_ref(rec, i)->kind == DW_SHARED_KIND_HARDLINK) ? 1u : 0u;
    }
    uint64_t *inodes = (uint64_t *)malloc(((size_t)links + 1u) * sizeof(*inodes));
    if (inodes == NULL) {
        dw_cache_recorder_mark_failed(rec);
        return;
    }
    links = 0u;
    for (uint32_t i = 0u; i < rec->ref_count; i++) {
        const DwCacheSharedRef *r = dw_rec_ref(rec, i);
        if (r->kind == DW_SHARED_KIND_HARDLINK) {
            inodes[links++] = r->key;
        }
    }
    qsort(inodes, links, sizeof(*inodes), dw_u64_cmp);
    for (uint32_t i = 0u; i < rec->ref_count; i++) {
        DwCacheSharedRef *r = dw_rec_ref(rec, i);
        if (r->kind == DW_SHARED_KIND_HARDLINK) {
            /* Enough links found: the last of them sits nlink - 1 places after the first */
            uint32_t lo = 0u;
            uint32_t hi = links;
            while (lo < hi) {
                const uint32_t mid = lo + (hi - lo) / 2u;
                if (inodes[mid] < r->key) {
                    lo = mid + 1u;
                } else {
                    hi = mid;
                }
            }
            r->external = (uint32_t)r->nlink > links - lo || inodes[lo + r->nlink - 1u] != r->key;
        } else if (r->kind == DW_SHARED_KIND_CLONE && !tree->volume.is_volume_root_scan &&
                   (dw_tree_flags(tree, r->node_id) & (DW_FLAG_CLONE_SHARED | DW_FLAG_HARDLINK_DUP)) == 0u) {
            uint8_t tag = 0u;
            r->external = !dw_dedup_find(clone_dedup, dev, r->key, &tag) || (tag & DW_DEDUP_AGAIN) == 0u;
        }
    }
    free(inodes);
}

/* ============================================================================
 * Segments
 * ============================================================================ */

typedef struct DwSegment {
    void *data;
    uint32_t count; /* Records, or bytes when words is 0 */
    uint8_t words;  /* 32-bit words per record */
    uint8_t skip;   /* Word that is left out, or 0xFF */
} DwSegment;

#define DW_SEGMENT_SKIP_NONE 0xFFu

typedef struct DwSegmentList {
    DwSegment *items;
    uint32_t count;
    uint32_t cap;
    uint32_t first_mtime;
    bool failed;
} DwSegmentList;

static uint32_t dw_segment_raw(const DwSegment *s) {
    if (s->data == NULL) {
        return 0u;
    }
    const uint32_t words = (uint32_t)s->words - ((s->skip != DW_SEGMENT_SKIP_NONE) ? 1u : 0u);
    return (s->words == 0u) ? s->count : s->count * words * 4u;
}

static void dw_segment_push(DwSegmentList *list, void *data, uint32_t count, uint8_t words, uint8_t skip) {
    if (list->count == list->cap) {
        const uint32_t cap = (list->cap == 0u) ? 256u : list->cap * 2u;
        DwSegment *grown = (DwSegment *)realloc(list->items, (size_t)cap * sizeof(*grown));
        if (grown == NULL) {
            list->failed = true;
            return;
        }
        list->items = grown;
        list->cap = cap;
    }
    const DwSegment s = { data, count, words, skip };
    list->items[list->count++] = s;
}

static uint32_t dw_block_fill(uint32_t total, uint32_t block, uint32_t shift) {
    const uint32_t left = total - (block << shift);
    return (left < (1u << shift)) ? left : (1u << shift);
}

/* A flat array in pieces of at most 4 MiB. */
static void dw_segment_push_array(DwSegmentList *list, void *data, uint32_t count, uint32_t item_bytes) {
    const uint32_t step = DW_SEGMENT_MAX_BYTES / item_bytes;
    for (uint32_t at = 0u; at < count; at += step) {
        const uint32_t n = (count - at < step) ? count - at : step;
        dw_segment_push(list, (uint8_t *)data + (size_t)at * item_bytes, n * item_bytes, 0u, DW_SEGMENT_SKIP_NONE);
    }
}

/* Saving and loading walk the same list, so the order here is the file format. */
static DwSegmentList dw_segments(const DwTree *tree, const DwScanCacheRecorder *rec) {
    DwSegmentList list;
    memset(&list, 0, sizeof(list));
    const uint32_t node_blocks = dw_block_count(tree->count, DW_NODE_BLOCK_SHIFT);
    for (uint32_t i = 0u; i < node_blocks; i++) {
        /* next_sibling is rebuilt from the parents, and its values hardly compress */
        dw_segment_push(&list, tree->node_blocks[i], dw_block_fill(tree->count, i, DW_NODE_BLOCK_SHIFT),
                        (uint8_t)(sizeof(DwNode) / 4u), (uint8_t)(offsetof(DwNode, next_sibling) / 4u));
    }
    list.first_mtime = list.count;
    for (uint32_t i = 0u; i < node_blocks; i++) {
        dw_segment_push(&list, tree->mtime_blocks[i], dw_block_fill(tree->count, i, DW_NODE_BLOCK_SHIFT) * 4u, 0u,
                        DW_SEGMENT_SKIP_NONE);
    }
    for (uint32_t i = 0u; i < dw_block_count(tree->dir_count, DW_REC_INO_SHIFT); i++) {
        dw_segment_push(&list, rec->ino_blocks[i], dw_block_fill(tree->dir_count, i, DW_REC_INO_SHIFT) * 8u, 0u,
                        DW_SEGMENT_SKIP_NONE);
    }
    for (uint32_t i = 0u; i < tree->name_block_count; i++) {
        dw_segment_push(&list, tree->name_blocks[i],
                        (i + 1u < tree->name_block_count) ? DW_NAME_BLOCK_LEN : tree->name_block_used, 0u,
                        DW_SEGMENT_SKIP_NONE);
    }
    for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
        dw_segment_push_array(&list, tree->side[k].ids, tree->side[k].count, (uint32_t)sizeof(DwNodeId));
        dw_segment_push_array(&list, tree->side[k].values, tree->side[k].count, (uint32_t)sizeof(uint64_t));
    }
    for (uint32_t i = 0u; i < dw_block_count(rec->ref_count, DW_REC_REF_SHIFT); i++) {
        dw_segment_push(&list, rec->ref_blocks[i], dw_block_fill(rec->ref_count, i, DW_REC_REF_SHIFT),
                        (uint8_t)(sizeof(DwCacheSharedRef) / 4u), DW_SEGMENT_SKIP_NONE);
    }
    return list;
}

/* Group equal fields of all records: the values of one field repeat far more than records do. */
static void dw_split_words(const DwSegment *s, uint32_t *out) {
    const uint32_t *in = (const uint32_t *)s->data;
    for (uint32_t w = 0u; w < s->words; w++) {
        if (w == s->skip) {
            continue;
        }
        for (uint32_t i = 0u; i < s->count; i++) {
            out[i] = in[(size_t)i * s->words + w];
        }
        out += s->count;
    }
}

static void dw_join_words(const DwSegment *s, const uint32_t *in) {
    uint32_t *out = (uint32_t *)s->data;
    for (uint32_t w = 0u; w < s->words; w++) {
        if (w == s->skip) {
            continue;
        }
        for (uint32_t i = 0u; i < s->count; i++) {
            out[(size_t)i * s->words + w] = in[i];
        }
        in += s->count;
    }
}

typedef struct DwSegmentJob {
    const DwSegment *segments;
    DwSegmentEntry *entries;
    int fd;
    const DW_ATOMIC_U32 *cancel_requested;
    DW_ATOMIC_U32 failed;
    _Atomic uint64_t next_offset;
    uint8_t *raw[DW_PARALLEL_MAX];
    uint8_t *packed[DW_PARALLEL_MAX];
} DwSegmentJob;

#define DW_SEGMENT_PACKED_BYTES (DW_SEGMENT_MAX_BYTES + 65536u)

static bool dw_segment_buffers(DwSegmentJob *job, uint32_t worker) {
    if (job->raw[worker] == NULL) {
        job->raw[worker] = (uint8_t *)dw_platform_alloc_pages(DW_SEGMENT_MAX_BYTES);
        job->packed[worker] = (uint8_t *)dw_platform_alloc_pages(DW_SEGMENT_PACKED_BYTES);
    }
    return job->raw[worker] != NULL && job->packed[worker] != NULL &&
           atomic_load_explicit(&job->failed, memory_order_relaxed) == 0u && !dw_is_cancelled(job->cancel_requested);
}

static bool dw_segments_run(DwSegmentJob *job, uint32_t count, void (*fn)(void *, uint32_t, uint32_t)) {
    dw_platform_parallel_for(count, fn, job);
    for (uint32_t i = 0u; i < DW_PARALLEL_MAX; i++) {
        dw_platform_free_pages(job->raw[i], DW_SEGMENT_MAX_BYTES);
        dw_platform_free_pages(job->packed[i], DW_SEGMENT_PACKED_BYTES);
    }
    return atomic_load_explicit(&job->failed, memory_order_relaxed) == 0u && !dw_is_cancelled(job->cancel_requested);
}

static void dw_segment_write(void *ctx, uint32_t i, uint32_t worker) {
    DwSegmentJob *job = (DwSegmentJob *)ctx;
    const DwSegment *s = &job->segments[i];
    DwSegmentEntry *e = &job->entries[i];
    memset(e, 0, sizeof(*e));
    e->raw = dw_segment_raw(s);
    if (e->raw == 0u || !dw_segment_buffers(job, worker)) {
        return;
    }
    const uint8_t *src = (const uint8_t *)s->data;
    if (s->words != 0u) {
        dw_split_words(s, (uint32_t *)(void *)job->raw[worker]);
        src = job->raw[worker];
    }
    size_t n = compression_encode_buffer(job->packed[worker], e->raw - 1u, src, e->raw, NULL, COMPRESSION_LZ4_RAW);
    if (n > 0u) {
        src = job->packed[worker];
    } else {
        n = e->raw;
    }
    e->stored = (uint32_t)n;
    e->hash = dw_hash_block(src, n);
    e->offset = atomic_fetch_add_explicit(&job->next_offset, (uint64_t)n, memory_order_relaxed);
    if (!dw_pwrite_all(job->fd, src, n, e->offset)) {
        atomic_store_explicit(&job->failed, 1u, memory_order_relaxed);
    }
}

static void dw_segment_read(void *ctx, uint32_t i, uint32_t worker) {
    DwSegmentJob *job = (DwSegmentJob *)ctx;
    const DwSegment *s = &job->segments[i];
    const DwSegmentEntry *e = &job->entries[i];
    if (e->raw == 0u || !dw_segment_buffers(job, worker)) {
        return;
    }
    uint8_t *dst = (s->words != 0u) ? job->raw[worker] : (uint8_t *)s->data;
    uint8_t *src = (e->stored == e->raw) ? dst : job->packed[worker];
    bool ok = dw_pread_all(job->fd, src, e->stored, e->offset) && dw_hash_block(src, e->stored) == e->hash;
    if (ok && src != dst) {
        ok = compression_decode_buffer(dst, e->raw, src, e->stored, NULL, COMPRESSION_LZ4_RAW) == e->raw;
    }
    if (!ok) {
        atomic_store_explicit(&job->failed, 1u, memory_order_relaxed);
    } else if (s->words != 0u) {
        dw_join_words(s, (const uint32_t *)(const void *)dst);
    }
}

/* ============================================================================
 * Checking A Loaded Tree
 * ============================================================================
 *
 * The rest of the program trusts IDs and name references, so a file that passes its
 * checksums but makes no sense must still be refused.
 */

typedef struct DwCheckJob {
    const DwTree *tree;
    const DwScanCacheRecorder *rec;
    uint32_t *dirs;      /* Folders per node block */
    uint32_t *first_dir; /* Index of the first one */
    _Atomic uint32_t side_needed[DW_SIDE_COUNT];
    DW_ATOMIC_U32 bad;
} DwCheckJob;

static bool dw_node_needs_side(const DwNode *n, DwSideKind kind) {
    const bool dir = (n->attrs & DW_FLAG_DIR) != 0u;
    switch (kind) {
    case DW_SIDE_ALLOC:
        return !dir && n->alloc_or_dir == DW_WIDE_U32;
    case DW_SIDE_LOGICAL:
        return n->logical_size == DW_WIDE_U32;
    default:
        return !dir && (n->attrs & DW_ATTR_PRIVATE_SIDE) != 0u;
    }
}

static bool dw_node_is_sound(const DwTree *tree, DwNodeId id, const DwNode *n) {
    if (id == 0u) {
        if (n->parent != DW_NODE_NONE || (n->attrs & DW_FLAG_DIR) == 0u) {
            return false;
        }
    } else if (n->parent >= id || (dw_tree_node(tree, n->parent)->attrs & DW_FLAG_DIR) == 0u) {
        return false;
    }
    const uint32_t block = n->name_ref >> DW_NAME_BLOCK_SHIFT;
    const uint32_t at = n->name_ref & (DW_NAME_BLOCK_LEN - 1u);
    if (block >= tree->name_block_count || (block + 1u == tree->name_block_count && at >= tree->name_block_used)) {
        return false;
    }
    const char *name = tree->name_blocks[block] + at;
    return (at == 0u || name[-1] == '\0') && (id == 0u || name[0] != '\0') && (n->attrs & DW_FLAG_DELETED) == 0u &&
           ((n->attrs & DW_ATTR_MTIME) == 0u || tree->mtime_blocks[id >> DW_NODE_BLOCK_SHIFT] != NULL);
}

static void dw_check_node_block(void *ctx, uint32_t block, uint32_t worker) {
    DwCheckJob *job = (DwCheckJob *)ctx;
    const DwTree *tree = job->tree;
    (void)worker;
    const uint32_t base = block << DW_NODE_BLOCK_SHIFT;
    const uint32_t end = dw_block_fill(tree->count, block, DW_NODE_BLOCK_SHIFT);
    uint32_t needed[DW_SIDE_COUNT] = { 0u };
    uint32_t dirs = 0u;
    bool ok = true;
    for (uint32_t i = 0u; i < end && ok; i++) {
        const DwNode *n = &tree->node_blocks[block][i];
        ok = dw_node_is_sound(tree, base + i, n);
        if ((n->attrs & DW_FLAG_DIR) != 0u) {
            /* Folder indexes follow the order of the nodes */
            if (dirs == 0u) {
                job->first_dir[block] = n->alloc_or_dir;
            }
            ok = ok && n->alloc_or_dir == job->first_dir[block] + dirs;
            dirs++;
        }
        for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
            needed[k] += dw_node_needs_side(n, (DwSideKind)k) ? 1u : 0u;
        }
    }
    job->dirs[block] = dirs;
    for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
        atomic_fetch_add_explicit(&job->side_needed[k], needed[k], memory_order_relaxed);
    }
    if (!ok) {
        atomic_store_explicit(&job->bad, 1u, memory_order_relaxed);
    }
}

static void dw_check_ref_block(void *ctx, uint32_t block, uint32_t worker) {
    DwCheckJob *job = (DwCheckJob *)ctx;
    (void)worker;
    const uint32_t end = dw_block_fill(job->rec->ref_count, block, DW_REC_REF_SHIFT);
    for (uint32_t i = 0u; i < end; i++) {
        const DwCacheSharedRef *r = &job->rec->ref_blocks[block][i];
        if (r->node_id >= job->tree->count || dw_tree_is_dir(job->tree, r->node_id) ||
            r->kind < DW_SHARED_KIND_HARDLINK || r->kind > DW_SHARED_KIND_PARTIAL) {
            atomic_store_explicit(&job->bad, 1u, memory_order_relaxed);
            return;
        }
    }
}

static bool dw_tree_is_sound(const DwTree *tree, const DwScanCacheRecorder *rec) {
    for (uint32_t b = 0u; b < tree->name_block_count; b++) {
        const uint32_t used = (b + 1u < tree->name_block_count) ? DW_NAME_BLOCK_LEN : tree->name_block_used;
        if (tree->name_blocks[b][used - 1u] != '\0') {
            return false;
        }
    }
    if (tree->name_blocks[0][0] != '\0') {
        return false;
    }
    const uint32_t blocks = dw_block_count(tree->count, DW_NODE_BLOCK_SHIFT);
    DwCheckJob job;
    memset(&job, 0, sizeof(job));
    job.tree = tree;
    job.rec = rec;
    job.dirs = (uint32_t *)calloc(blocks, sizeof(uint32_t));
    job.first_dir = (uint32_t *)calloc(blocks, sizeof(uint32_t));
    bool ok = job.dirs != NULL && job.first_dir != NULL;
    if (ok) {
        dw_platform_parallel_for(blocks, dw_check_node_block, &job);
        dw_platform_parallel_for(dw_block_count(rec->ref_count, DW_REC_REF_SHIFT), dw_check_ref_block, &job);
        ok = atomic_load_explicit(&job.bad, memory_order_relaxed) == 0u;
    }
    uint32_t dirs = 0u;
    for (uint32_t b = 0u; b < blocks && ok; b++) {
        ok = job.dirs[b] == 0u || job.first_dir[b] == dirs;
        dirs += job.dirs[b];
    }
    ok = ok && dirs == tree->dir_count;
    for (int k = 0; k < (int)DW_SIDE_COUNT && ok; k++) {
        const DwSideColumn *col = &tree->side[k];
        ok = atomic_load_explicit(&job.side_needed[k], memory_order_relaxed) == col->count;
        for (uint32_t i = 0u; i < col->count && ok; i++) {
            ok = col->ids[i] < tree->count && (i == 0u || col->ids[i] > col->ids[i - 1u]) &&
                 dw_node_needs_side(dw_tree_node(tree, col->ids[i]), (DwSideKind)k);
        }
    }
    free(job.dirs);
    free(job.first_dir);
    return ok;
}

/* ============================================================================
 * Opening And Loading
 * ============================================================================ */

static bool dw_identity_is_cacheable(const DwScanCacheIdentity *id) {
    return id->opts->stay_on_filesystem && !id->opts->follow_symlinks && id->opts->max_depth == 0u &&
           id->has_fsevents_uuid && id->root_file_id != 0u && (!id->volume->is_apfs || id->snapshots_probed);
}

static void dw_header_set_identity(DwCacheHeader *h, const DwScanCacheIdentity *id) {
    h->magic = DW_CACHE_MAGIC;
    h->version = DW_CACHE_VERSION;
    h->endian_tag = DW_CACHE_ENDIAN_TAG;
    h->header_size = (uint32_t)sizeof(*h);
    h->opts_bits = dw_pack_opts_bits(id->opts);
    h->root_dev = id->root_dev;
    h->root_file_id = id->root_file_id;
    memcpy(h->fsevents_uuid, id->fsevents_uuid, sizeof(h->fsevents_uuid));
    h->snapshot_fingerprint = id->snapshot_fingerprint;
    h->snapshot_count = id->snapshot_count;
    h->roots_hash = dw_fnv1a_update(dw_fnv1a_init(), id->logical_root, strlen(id->logical_root) + 1u);
    h->roots_hash = dw_fnv1a_update(h->roots_hash, id->physical_root, strlen(id->physical_root) + 1u);
    h->fda_granted = id->fda_granted ? 1u : 0u;
    h->is_apfs = id->volume->is_apfs ? 1u : 0u;
    h->is_volume_root_scan = id->volume->is_volume_root_scan ? 1u : 0u;
    h->supports_clone_mapping = id->volume->supports_clone_mapping ? 1u : 0u;
    h->snapshots_probed = id->snapshots_probed ? 1u : 0u;
}

static uint64_t dw_header_hash(const DwCacheHeader *h) {
    return dw_fnv1a_update(dw_fnv1a_init(), h, offsetof(DwCacheHeader, header_hash));
}

/* Read a header and compare everything that decides whether its tree can be used. */
static bool dw_header_read(int fd, const DwScanCacheIdentity *id, DwCacheHeader *h) {
    if (!dw_pread_all(fd, h, sizeof(*h), 0u) || h->header_hash != dw_header_hash(h)) {
        return false;
    }
    DwCacheHeader want = *h;
    dw_header_set_identity(&want, id);
    return memcmp(&want, h, sizeof(want)) == 0 && h->node_count > 0u && h->node_count != UINT32_MAX &&
           h->dir_count > 0u && h->dir_count <= h->node_count && h->name_block_count > 0u &&
           h->name_block_count <= (1u << (32u - DW_NAME_BLOCK_SHIFT)) && h->name_block_used > 0u &&
           h->name_block_used <= DW_NAME_BLOCK_LEN &&
           dw_cache_fits_memory(h->node_count, h->dir_count, h->ref_count);
}

bool dw_saved_open(const DwScanCacheIdentity *id, DwSavedScan *out) {
    memset(out, 0, sizeof(*out));
    out->fd = -1;
    if (!dw_identity_is_cacheable(id) || !dw_resolve_cache_dir(id->opts, out->cache_dir) ||
        !dw_build_cache_file_path(out->cache_dir, id->logical_root, id->physical_root, id->opts, out->path)) {
        return false;
    }
    int fd = open(out->path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    DwCacheHeader h;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !dw_header_read(fd, id, &h)) {
        if (fd >= 0) {
            (void)close(fd);
        }
        return false;
    }
    out->fd = fd;
    out->dir_count = h.dir_count;
    out->saved_at = (int64_t)st.st_mtime;
    out->full_scan_ms = h.full_scan_ms;
    out->event_id = h.fsevents_id;
    out->base_name_bytes = h.base_name_bytes;
    out->uncertain_bytes = h.uncertain_bytes;
    out->generation = h.generation;
    return true;
}

DwError dw_saved_load(const DwSavedScan *saved, DwTree *tree, DwScanCacheRecorder *rec,
                      const DW_ATOMIC_U32 *cancel_requested) {
    DwCacheHeader h;
    struct stat st;
    if (!dw_pread_all(saved->fd, &h, sizeof(h), 0u) || h.header_hash != dw_header_hash(&h) || fstat(saved->fd, &st) != 0) {
        return DW_ERR_IO;
    }
    DwError err = dw_tree_alloc_shape(tree, h.node_count, h.dir_count, h.name_block_count, h.name_block_used);
    if (err == DW_OK) {
        err = dw_rec_reserve(rec, h.dir_count, h.ref_count);
    }
    for (int k = 0; k < (int)DW_SIDE_COUNT && err == DW_OK; k++) {
        DwSideColumn *col = &tree->side[k];
        if (h.side_counts[k] > 0u) {
            col->ids = (DwNodeId *)malloc((size_t)h.side_counts[k] * sizeof(*col->ids));
            col->values = (uint64_t *)malloc((size_t)h.side_counts[k] * sizeof(*col->values));
            col->count = h.side_counts[k];
            col->cap = h.side_counts[k];
            err = (col->ids != NULL && col->values != NULL) ? DW_OK : DW_ERR_OOM;
        }
    }
    if (err != DW_OK) {
        return err;
    }
    rec->ref_count = h.ref_count;

    DwSegmentList list = dw_segments(tree, rec);
    const size_t table_len = (size_t)list.count * sizeof(DwSegmentEntry);
    DwSegmentEntry *entries = (DwSegmentEntry *)malloc(table_len);
    err = (list.failed || entries == NULL) ? DW_ERR_OOM : DW_OK;
    if (err == DW_OK && (list.count != h.segment_count || !dw_pread_all(saved->fd, entries, table_len, sizeof(h)) ||
                         dw_hash_block(entries, table_len) != h.table_hash)) {
        err = DW_ERR_IO;
    }
    for (uint32_t i = 0u; i < list.count && err == DW_OK; i++) {
        DwSegment *s = &list.items[i];
        const DwSegmentEntry *e = &entries[i];
        if (i >= list.first_mtime && i - list.first_mtime < tree->node_block_count && e->raw != 0u) {
            s->data = dw_tree_alloc_mtime_block(tree, i - list.first_mtime);
        }
        if (e->raw != dw_segment_raw(s) || e->stored > e->raw || e->offset > (uint64_t)st.st_size ||
            e->stored > (uint64_t)st.st_size - e->offset) {
            err = DW_ERR_IO;
        }
    }
    if (err == DW_OK) {
        DwSegmentJob job;
        memset(&job, 0, sizeof(job));
        job.segments = list.items;
        job.entries = entries;
        job.fd = saved->fd;
        job.cancel_requested = cancel_requested;
        if (!dw_segments_run(&job, list.count, dw_segment_read)) {
            err = dw_is_cancelled(cancel_requested) ? DW_ERR_CANCELLED : DW_ERR_IO;
        }
    }
    free(list.items);
    free(entries);
    return (err == DW_OK && !dw_tree_is_sound(tree, rec)) ? DW_ERR_IO : err;
}

/* ============================================================================
 * FSEvents: What Changed Since A Scan
 * ============================================================================ */

/*
 * Where the next rescan starts to read changes: a minute before now. FSEvents merges a change
 * into an event from seconds ago for the same folder, and then it has that event's ID. A
 * rescan that starts right after the last scan would miss it. Listing those few folders twice
 * costs nothing.
 */
uint64_t dw_scan_cache_start_event_id(uint64_t root_dev) {
    const uint64_t now = (uint64_t)FSEventsGetCurrentEventId();
    const CFAbsoluteTime before = CFAbsoluteTimeGetCurrent() + kCFAbsoluteTimeIntervalSince1970 - 60.0;
    const uint64_t id = (uint64_t)FSEventsGetLastEventIdForDeviceBeforeTime((dev_t)(int32_t)(uint32_t)root_dev, before);
    return (id == 0u || id > now) ? now : id;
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

bool dw_scan_cache_root_matches(const char *physical_root, uint64_t root_dev, uint64_t root_file_id) {
    if (physical_root == NULL || physical_root[0] == '\0' || root_file_id == 0u) {
        return false;
    }
    struct stat st;
    return stat(physical_root, &st) == 0 && S_ISDIR(st.st_mode) &&
           (uint64_t)(uint32_t)st.st_dev == root_dev &&
           (uint64_t)st.st_ino == root_file_id;
}

static bool dw_path_is_below(const char *path, size_t path_len, const char *prefix, size_t prefix_len) {
    if (prefix_len == 1u && prefix[0] == '/') {
        return path_len >= 1u && path[0] == '/';
    }
    return path_len >= prefix_len && memcmp(path, prefix, prefix_len) == 0 &&
           (path_len == prefix_len || path[prefix_len] == '/');
}

static const char k_data_volume[] = "/System/Volumes/Data";
#define DW_DATA_VOLUME_LEN (sizeof(k_data_volume) - 1u)

/*
 * FSEvents reports /Users/me for /System/Volumes/Data/Users/me, because a firmlink makes
 * both the same folder. Paths of the Data volume without a firmlink keep the prefix.
 */
bool dw_root_match_init(DwRootMatch *m, const DwScanCacheIdentity *id) {
    const char *root = id->logical_root;
    size_t len = strlen(root);
    if (len == 0u || len >= sizeof(m->root)) {
        return false;
    }
    m->fold = true;
    if (len > DW_DATA_VOLUME_LEN && dw_path_is_below(root, len, k_data_volume, DW_DATA_VOLUME_LEN)) {
        struct stat st;
        const char *folded = root + DW_DATA_VOLUME_LEN;
        m->fold = stat(folded, &st) == 0 && (uint64_t)(uint32_t)st.st_dev == id->root_dev &&
                  (uint64_t)st.st_ino == id->root_file_id;
        if (m->fold) {
            root = folded;
            len -= DW_DATA_VOLUME_LEN;
        }
    }
    memcpy(m->root, root, len + 1u);
    m->len = len;
    return true;
}

static const char *dw_root_fold(const DwRootMatch *m, const char *path, size_t *len) {
    if (!m->fold || !dw_path_is_below(path, *len, k_data_volume, DW_DATA_VOLUME_LEN)) {
        return path;
    }
    if (*len == DW_DATA_VOLUME_LEN) {
        *len = 1u;
        return "/";
    }
    *len -= DW_DATA_VOLUME_LEN;
    return path + DW_DATA_VOLUME_LEN;
}

const char *dw_root_relative(const DwRootMatch *m, const char *path, size_t *len) {
    path = dw_root_fold(m, path, len);
    if (!dw_path_is_below(path, *len, m->root, m->len)) {
        return NULL;
    }
    const size_t skip = (m->len == 1u) ? 1u : m->len + 1u;
    if (*len < skip) {
        *len = 0u;
        return "";
    }
    *len -= skip;
    return path + skip;
}

static uint32_t dw_dirty_hash(const char *path, size_t len) {
    const uint64_t h = dw_fnv1a_update(dw_fnv1a_init(), path, len);
    return (uint32_t)(h ^ (h >> 32));
}

static bool dw_dirty_grow(DwDirtySet *set) {
    if (set->count < set->cap) {
        return true;
    }
    const uint32_t cap = (set->cap == 0u) ? 1024u : set->cap * 2u;
    DwDirtyPath *items = (DwDirtyPath *)realloc(set->items, (size_t)cap * sizeof(*items));
    if (items == NULL) {
        return false;
    }
    set->items = items;
    set->cap = cap;
    uint32_t *slots = (uint32_t *)calloc((size_t)cap * 2u, sizeof(*slots));
    if (slots == NULL) {
        return false;
    }
    free(set->slots);
    set->slots = slots;
    set->slot_cap = cap * 2u;
    for (uint32_t i = 0u; i < set->count; i++) {
        uint32_t at = dw_dirty_hash(set->text + items[i].text, items[i].len) & (set->slot_cap - 1u);
        while (slots[at] != 0u) {
            at = (at + 1u) & (set->slot_cap - 1u);
        }
        slots[at] = i + 1u;
    }
    return true;
}

bool dw_dirty_add(DwDirtySet *set, const char *path, size_t len, bool recursive) {
    if (!dw_dirty_grow(set)) {
        return false;
    }
    uint32_t at = dw_dirty_hash(path, len) & (set->slot_cap - 1u);
    for (; set->slots[at] != 0u; at = (at + 1u) & (set->slot_cap - 1u)) {
        DwDirtyPath *known = &set->items[set->slots[at] - 1u];
        if (known->len == len && memcmp(set->text + known->text, path, len) == 0) {
            known->recursive = known->recursive || recursive;
            return true;
        }
    }
    if (set->count >= set->limit || set->text_len + len + 1u > UINT32_MAX) {
        return false;
    }
    if (set->text_len + len + 1u > set->text_cap) {
        const size_t cap = (set->text_cap == 0u) ? 65536u + len : set->text_cap * 2u + len;
        char *text = (char *)realloc(set->text, cap);
        if (text == NULL) {
            return false;
        }
        set->text = text;
        set->text_cap = cap;
    }
    DwDirtyPath *item = &set->items[set->count];
    item->text = (uint32_t)set->text_len;
    item->len = (uint32_t)len;
    item->recursive = recursive;
    memcpy(set->text + set->text_len, path, len);
    set->text[set->text_len + len] = '\0';
    set->text_len += len + 1u;
    set->slots[at] = ++set->count;
    return true;
}

void dw_dirty_free(DwDirtySet *set) {
    free(set->text);
    free(set->items);
    free(set->slots);
    memset(set, 0, sizeof(*set));
}

typedef struct DwEventQuery {
    const DwRootMatch *match;
    DwDirtySet *dirty;
    dispatch_semaphore_t history_done;
    dispatch_semaphore_t barrier_seen;
    char barrier[DW_PATH_MAX];
    size_t barrier_len;
    DW_ATOMIC_U32 barrier_armed;
    bool has_history;
    bool has_barrier;
    bool need_full;
} DwEventQuery;

static void dw_event_callback(ConstFSEventStreamRef stream,
                              void *info,
                              size_t count,
                              void *paths_raw,
                              const FSEventStreamEventFlags flags[],
                              const FSEventStreamEventId ids[]) {
    (void)stream;
    (void)ids;
    DwEventQuery *q = (DwEventQuery *)info;
    char **paths = (char **)paths_raw;
    for (size_t i = 0u; i < count; i++) {
        const FSEventStreamEventFlags f = flags[i];
        if ((f & kFSEventStreamEventFlagHistoryDone) != 0u) {
            if (!q->has_history) {
                q->has_history = true;
                dispatch_semaphore_signal(q->history_done);
            }
            continue;
        }
        if ((f & (kFSEventStreamEventFlagEventIdsWrapped | kFSEventStreamEventFlagRootChanged |
                  kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped)) != 0u) {
            q->need_full = true;
            continue;
        }
        const char *path = (paths[i] != NULL) ? paths[i] : "";
        size_t len = strlen(path);
        while (len > 1u && path[len - 1u] == '/') {
            len--;
        }
        path = dw_root_fold(q->match, path, &len);

        /* Our own marker folder is gone right after the query, so it never counts as a change */
        if (q->barrier_len > 0u && dw_path_is_below(path, len, q->barrier, q->barrier_len)) {
            if (!q->has_barrier && atomic_load_explicit(&q->barrier_armed, memory_order_acquire) != 0u) {
                q->has_barrier = true;
                dispatch_semaphore_signal(q->barrier_seen);
            }
            continue;
        }

        const bool mount = (f & (kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount)) != 0u;
        const bool recursive = (f & kFSEventStreamEventFlagMustScanSubDirs) != 0u;
        size_t rel_len = len;
        const char *rel = dw_root_relative(q->match, path, &rel_len);
        if (rel == NULL) {
            /* Something above the scanned folder */
            q->need_full = q->need_full ||
                           ((mount || recursive) && dw_path_is_below(q->match->root, q->match->len, path, len));
            continue;
        }
        if (rel_len == 0u && (mount || recursive)) {
            q->need_full = true;
            continue;
        }
        if (mount) {
            /* The parent's listing tells whether the folder is a mount point now */
            while (rel_len > 0u && rel[rel_len - 1u] != '/') {
                rel_len--;
            }
            rel_len -= (rel_len > 0u) ? 1u : 0u;
        }
        q->need_full = q->need_full || !dw_dirty_add(q->dirty, rel, rel_len, recursive && !mount);
    }
}

/*
 * A new folder next to, not inside, the scanned one when possible. An event for it proves
 * that FSEvents has delivered everything before it.
 */
static bool dw_make_barrier(const DwScanCacheIdentity *id, const char *cache_dir, DwEventQuery *q, char out[DW_PATH_MAX]) {
    const char *parents[2] = { "/tmp", cache_dir };
    for (int i = 0; i < 2; i++) {
        char parent[DW_PATH_MAX];
        struct stat st;
        if (realpath(parents[i], parent) == NULL || stat(parent, &st) != 0 ||
            (uint64_t)(uint32_t)st.st_dev != id->root_dev ||
            (i == 0 && dw_path_is_below(parent, strlen(parent), q->match->root, q->match->len))) {
            continue;
        }
        const int n = snprintf(out, DW_PATH_MAX, "%s/.dw-fse-barrier-XXXXXX", parent);
        if (n <= 0 || (size_t)n >= DW_PATH_MAX || mkdtemp(out) == NULL) {
            continue;
        }
        size_t len = strlen(out);
        const char *folded = dw_root_fold(q->match, out, &len);
        memcpy(q->barrier, folded, len);
        q->barrier[len] = '\0';
        q->barrier_len = len;
        return true;
    }
    out[0] = '\0';
    return false;
}

static bool dw_wait_for(dispatch_semaphore_t sem, int slices, const DW_ATOMIC_U32 *cancel_requested) {
    for (int i = 0; i < slices && !dw_is_cancelled(cancel_requested); i++) {
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(50 * NSEC_PER_MSEC))) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * Wait until FSEvents has replayed everything since the saved scan. It reads its logs at a
 * few seconds per busy hour, so after a long time a full scan is faster. How far along it
 * is cannot be told from the event IDs, so allow it half the time of a full scan.
 */
static bool dw_wait_for_history(DwEventQuery *q, uint64_t full_scan_ms, const DW_ATOMIC_U32 *cancel_requested) {
    double budget = (full_scan_ms > 1000u) ? (double)full_scan_ms / 2000.0 : 0.5;
    const char *env = getenv("DW_CACHE_HISTORY_SECONDS"); /* For tests on slow machines */
    budget = (env != NULL && atof(env) > budget) ? atof(env) : budget;
    return dw_wait_for(q->history_done, (int)(budget * 20.0) + 1, cancel_requested);
}

/* Cause an event in the marker folder once the history is complete, and wait for it. */
static bool dw_pass_barrier(DwEventQuery *q, const char *barrier, const DW_ATOMIC_U32 *cancel_requested) {
    char probe[DW_PATH_MAX];
    const int n = snprintf(probe, sizeof(probe), "%s/.probe", barrier);
    atomic_store_explicit(&q->barrier_armed, 1u, memory_order_release);
    const int fd = (n > 0 && (size_t)n < sizeof(probe))
                       ? open(probe, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600)
                       : -1;
    if (fd < 0) {
        return false;
    }
    (void)close(fd);
    (void)unlink(probe);
    return dw_wait_for(q->barrier_seen, 20, cancel_requested);
}

bool dw_fsevents_changes(const DwScanCacheIdentity *id, const DwSavedScan *saved, const DwRootMatch *match,
                         DwDirtySet *out, uint64_t *out_event_id, const DW_ATOMIC_U32 *cancel_requested) {
    if (saved->event_id == 0u || saved->event_id == (uint64_t)kFSEventStreamEventIdSinceNow) {
        return false;
    }
    /* Listing a third of all folders again costs about as much as starting over */
    out->limit = (saved->dir_count / 3u > 50000u) ? saved->dir_count / 3u : 50000u;

    DwEventQuery q;
    memset(&q, 0, sizeof(q));
    q.match = match;
    q.dirty = out;
    q.history_done = dispatch_semaphore_create(0);
    q.barrier_seen = dispatch_semaphore_create(0);
    char barrier[DW_PATH_MAX];
    const bool use_barrier = dw_make_barrier(id, saved->cache_dir, &q, barrier);

    CFStringRef watched[2] = {
        CFStringCreateWithCString(kCFAllocatorDefault, match->root, kCFStringEncodingUTF8),
        use_barrier ? CFStringCreateWithCString(kCFAllocatorDefault, q.barrier, kCFStringEncodingUTF8) : NULL
    };
    const bool inside = use_barrier && dw_path_is_below(q.barrier, q.barrier_len, match->root, match->len);
    const CFIndex watched_count = (use_barrier && !inside) ? 2 : 1;
    CFArrayRef paths = (watched[0] != NULL && (!use_barrier || watched[1] != NULL))
                           ? CFArrayCreate(kCFAllocatorDefault, (const void **)watched, watched_count, &kCFTypeArrayCallBacks)
                           : NULL;
    const uint64_t start_id = dw_scan_cache_start_event_id(id->root_dev);
    *out_event_id = (start_id > saved->event_id) ? start_id : saved->event_id;
    FSEventStreamContext context = { 0, &q, NULL, NULL, NULL };
    FSEventStreamRef stream =
        (paths != NULL)
            ? FSEventStreamCreate(kCFAllocatorDefault, dw_event_callback, &context, paths,
                                  (FSEventStreamEventId)saved->event_id, 0.0,
                                  kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot |
                                      kFSEventStreamCreateFlagFullHistory)
            : NULL;
    bool ok = false;
    if (stream != NULL) {
        dispatch_queue_t queue = dispatch_queue_create("com.diskwhere.fsevents", DISPATCH_QUEUE_SERIAL);
        FSEventStreamSetDispatchQueue(stream, queue);
        if (FSEventStreamStart(stream)) {
            ok = dw_wait_for_history(&q, saved->full_scan_ms, cancel_requested);
            if (ok && use_barrier) {
                ok = dw_pass_barrier(&q, barrier, cancel_requested);
            }
            if (ok) {
                FSEventStreamFlushSync(stream);
            }
            FSEventStreamStop(stream);
        }
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_sync(queue, ^{});
        dispatch_release(queue);
    }
    for (int i = 0; i < 2; i++) {
        if (watched[i] != NULL) {
            CFRelease(watched[i]);
        }
    }
    if (paths != NULL) {
        CFRelease(paths);
    }
    dispatch_release(q.history_done);
    dispatch_release(q.barrier_seen);
    if (use_barrier) {
        (void)rmdir(barrier);
    }
    return ok && !q.need_full && (uint64_t)FSEventsGetCurrentEventId() >= saved->event_id && !dw_is_cancelled(cancel_requested);
}

/* ============================================================================
 * Saving
 * ============================================================================ */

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
        /* Clean up abandoned DiskWhere temp files older than 10 minutes. */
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
                /* Verify exact identity + DWCH magic before unlinking. */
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

/* Never wait long: another DiskWhere holds the lock only while it renames a file. */
static int dw_cache_lock(const char *cache_dir, const DW_ATOMIC_U32 *cancel_requested) {
    char path[DW_PATH_MAX];
    const int n = snprintf(path, sizeof(path), "%s/.cache.lock", cache_dir);
    const int fd = (n > 0 && (size_t)n < sizeof(path)) ? open(path, O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    for (int attempt = 0; fd >= 0 && attempt < 40 && !dw_is_cancelled(cancel_requested); attempt++) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            return fd;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
        const struct timespec pause = { 0, 5000000L };
        (void)nanosleep(&pause, NULL);
    }
    if (fd >= 0) {
        (void)close(fd);
    }
    return -1;
}

static void dw_cache_unlock(int fd) {
    (void)flock(fd, LOCK_UN);
    (void)close(fd);
}

void dw_saved_advance(const DwScanCacheIdentity *id, uint64_t event_id) {
    DwSavedScan saved;
    if (!dw_saved_open(id, &saved)) {
        return;
    }
    (void)close(saved.fd);
    const int lock = dw_cache_lock(saved.cache_dir, NULL);
    const int fd = (lock >= 0) ? open(saved.path, O_RDWR | O_NOFOLLOW | O_CLOEXEC) : -1;
    DwCacheHeader h;
    if (fd >= 0 && dw_header_read(fd, id, &h) && h.fsevents_id < event_id) {
        h.fsevents_id = event_id;
        h.header_hash = dw_header_hash(&h);
        (void)dw_pwrite_all(fd, &h, sizeof(h), 0u);
    }
    if (fd >= 0) {
        (void)close(fd);
    }
    if (lock >= 0) {
        dw_cache_unlock(lock);
    }
}

static DwError dw_save_to(int fd, const DwScanCacheIdentity *id, const DwRescanStamp *stamp, const DwTree *tree,
                          const DwScanCacheRecorder *rec, const DW_ATOMIC_U32 *cancel_requested) {
    DwSegmentList list = dw_segments(tree, rec);
    const size_t table_len = (size_t)list.count * sizeof(DwSegmentEntry);
    DwSegmentEntry *entries = (DwSegmentEntry *)calloc(list.count, sizeof(*entries));
    DwError err = (list.failed || entries == NULL) ? DW_ERR_OOM : DW_OK;
    if (err == DW_OK) {
        DwSegmentJob job;
        memset(&job, 0, sizeof(job));
        job.segments = list.items;
        job.entries = entries;
        job.fd = fd;
        job.cancel_requested = cancel_requested;
        atomic_init(&job.next_offset, sizeof(DwCacheHeader) + table_len);
        if (!dw_segments_run(&job, list.count, dw_segment_write)) {
            err = dw_is_cancelled(cancel_requested) ? DW_ERR_CANCELLED : DW_ERR_IO;
        }
    }
    if (err == DW_OK) {
        DwCacheHeader h;
        memset(&h, 0, sizeof(h));
        dw_header_set_identity(&h, id);
        h.segment_count = list.count;
        h.fsevents_id = stamp->event_id;
        h.node_count = tree->count;
        h.dir_count = tree->dir_count;
        h.name_block_count = tree->name_block_count;
        h.name_block_used = tree->name_block_used;
        for (int k = 0; k < (int)DW_SIDE_COUNT; k++) {
            h.side_counts[k] = tree->side[k].count;
        }
        h.ref_count = rec->ref_count;
        h.generation = stamp->generation;
        h.base_name_bytes = stamp->base_name_bytes;
        h.uncertain_bytes = stamp->uncertain_bytes;
        h.full_scan_ms = stamp->full_scan_ms;
        h.table_hash = dw_hash_block(entries, table_len);
        h.header_hash = dw_header_hash(&h);
        if (!dw_pwrite_all(fd, entries, table_len, sizeof(h)) || !dw_pwrite_all(fd, &h, sizeof(h), 0u)) {
            err = DW_ERR_IO;
        }
    }
    free(list.items);
    free(entries);
    return err;
}

DwError dw_scan_cache_save(const DwScanCacheIdentity *id,
                           uint64_t event_id,
                           double full_seconds,
                           const DwTree *tree,
                           DwScanCacheRecorder *rec,
                           const DwRescan *rescan,
                           const DW_ATOMIC_U32 *cancel_requested) {
    if (!dw_identity_is_cacheable(id) || dw_cache_recorder_has_failed(rec) || tree->count == 0u || tree->is_imported ||
        !dw_cache_fits_memory(tree->count, tree->dir_count, rec->ref_count) ||
        !dw_scan_cache_root_matches(id->physical_root, id->root_dev, id->root_file_id)) {
        return DW_OK;
    }
    DwRescanStamp stamp = { event_id, (uint64_t)(full_seconds * 1000.0), dw_tree_name_bytes(tree), 0u, 0u, false, false };
    if (rescan != NULL) {
        stamp = dw_rescan_stamp(rescan);
        if (stamp.unchanged) {
            dw_saved_advance(id, stamp.event_id);
            return DW_OK;
        }
        if (stamp.keep_saved) {
            return DW_OK;
        }
    }
    if (stamp.event_id == 0u) {
        return DW_OK;
    }

    char cache_dir[DW_PATH_MAX];
    char path[DW_PATH_MAX];
    char tmp[DW_PATH_MAX];
    static _Atomic uint32_t s_sequence = 0u;
    if (!dw_resolve_cache_dir(id->opts, cache_dir) ||
        !dw_build_cache_file_path(cache_dir, id->logical_root, id->physical_root, id->opts, path)) {
        return DW_ERR_IO;
    }
    const int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d.%u", path, (int)getpid(),
                           atomic_fetch_add_explicit(&s_sequence, 1u, memory_order_relaxed));
    const int fd = (n > 0 && (size_t)n < sizeof(tmp))
                       ? open(tmp, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600)
                       : -1;
    if (fd < 0) {
        return DW_ERR_IO;
    }
    DwError err = dw_save_to(fd, id, &stamp, tree, rec, cancel_requested);
    if (close(fd) != 0 && err == DW_OK) {
        err = DW_ERR_IO;
    }
    if (err == DW_OK) {
        const int lock = dw_cache_lock(cache_dir, cancel_requested);
        if (lock < 0) {
            err = dw_is_cancelled(cancel_requested) ? DW_ERR_CANCELLED : DW_ERR_BUSY;
        } else {
            err = (rename(tmp, path) == 0) ? DW_OK : DW_ERR_IO;
            if (err == DW_OK) {
                dw_evict_old_caches_locked(cache_dir, strrchr(path, '/') + 1);
            }
            dw_cache_unlock(lock);
        }
    }
    if (err != DW_OK) {
        (void)unlink(tmp);
    }
    return err;
}

#else /* !defined(__APPLE__) */

DwScanCacheRecorder *dw_cache_recorder_create(uint64_t root_file_id) {
    (void)root_file_id;
    return NULL;
}
void dw_cache_recorder_destroy(DwScanCacheRecorder *rec) { (void)rec; }
bool dw_cache_recorder_has_failed(const DwScanCacheRecorder *rec) { (void)rec; return true; }
void dw_cache_recorder_mark_failed(DwScanCacheRecorder *rec) { (void)rec; }
void dw_cache_recorder_mark_external(DwScanCacheRecorder *rec, const DwTree *tree, uint64_t dev, DwDedupTable *clone_dedup) {
    (void)rec; (void)tree; (void)dev; (void)clone_dedup;
}
uint64_t dw_scan_cache_start_event_id(uint64_t root_dev) { (void)root_dev; return 0u; }
bool dw_scan_cache_volume_uuid(uint64_t root_dev, uint8_t out_uuid[16]) {
    (void)root_dev;
    memset(out_uuid, 0, 16u);
    return false;
}
bool dw_scan_cache_root_matches(const char *physical_root, uint64_t root_dev, uint64_t root_file_id) {
    (void)physical_root; (void)root_dev; (void)root_file_id;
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
    (void)name; (void)name_len;
    return false;
}
DwError dw_rescan_begin(const DwScanCacheIdentity *id, const DwNodeInput *root, DwTree *tree, DwWorkQueue *wq,
                        DW_ATOMIC_U32 *queued_dirs, DwScanCacheRecorder *rec, const DW_ATOMIC_U32 *cancel_requested,
                        DwRescan **out_rescan) {
    (void)id; (void)root; (void)tree; (void)wq; (void)queued_dirs; (void)rec; (void)cancel_requested;
    *out_rescan = NULL;
    return DW_OK;
}
DwError dw_rescan_finish(DwRescan *rescan, bool meta_changed, const DW_ATOMIC_U32 *cancel_requested) {
    (void)rescan; (void)meta_changed; (void)cancel_requested;
    return DW_OK;
}
void dw_rescan_totals(const DwTree *tree, DwScanCacheRecorder *rec, DwSharingTotals *out) {
    (void)tree; (void)rec;
    memset(out, 0, sizeof(*out));
}
uint64_t dw_rescan_reused_dirs(const DwRescan *rescan) { (void)rescan; return 0u; }
uint64_t dw_rescan_relisted_dirs(const DwRescan *rescan) { (void)rescan; return 0u; }
void dw_rescan_destroy(DwRescan *rescan) { (void)rescan; }
DwError dw_scan_cache_save(const DwScanCacheIdentity *id, uint64_t event_id, double full_seconds, const DwTree *tree,
                           DwScanCacheRecorder *rec, const DwRescan *rescan, const DW_ATOMIC_U32 *cancel_requested) {
    (void)id; (void)event_id; (void)full_seconds; (void)tree; (void)rec; (void)rescan; (void)cancel_requested;
    return DW_OK;
}

#endif /* defined(__APPLE__) */
