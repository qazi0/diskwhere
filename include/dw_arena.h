#ifndef DW_ARENA_H
#define DW_ARENA_H

#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * DiskWhere Compact Tree Store, Concurrent Work Queue, and Sharded Dedup Table
 * ============================================================================
 *
 * MEMORY LAYOUT (about 40 bytes per node on a real disk, names included):
 * - Every node is one 28-byte DwNode. Nodes live in blocks of 65,536 that are
 *   never moved, so growing the tree copies nothing and leaves no slack behind.
 * - Only directories (about 10% of nodes) have rolled-up totals. Those sit in a
 *   DwDirStats record, and the directory's DwNode holds its index.
 * - Each distinct basename is stored once. Nodes with the same name share it.
 * - Values that almost never occur (sizes of 4 GiB and more, partly private
 *   files) go to small sorted side columns. A block gets an mtime column only
 *   once one of its files is older than its birthtime.
 * - The classification and growth columns exist only after those passes ran.
 * Read nodes through the dw_tree_* accessors below. They work for files and
 * directories alike and never follow DW_DIR_NONE.
 *
 * MEMORY OWNERSHIP CONTRACT:
 * - DwTree owns all blocks, side columns, node_class, growth, and its lock.
 * - Callers MUST call dw_tree_init() before use and dw_tree_destroy() when done.
 * - Pointers returned by dw_tree_node_name() stay valid until dw_tree_reset() or
 *   dw_tree_destroy(), also while nodes are being added.
 * - DwWorkQueue copies pushed path strings into heap storage; dw_wq_pop()
 *   transfers ownership of out_item->path to the caller, who MUST release it
 *   with dw_wq_item_free().
 * - DwDedupTable owns all shard buckets and mutexes; release with dw_dedup_destroy().
 *
 * CONCURRENCY CONTRACT:
 * - During an active multi-threaded scan:
 *   1. Scanner workers append nodes exclusively through dw_tree_add_node() or
 *      dw_tree_add_batch(), and set late flags through dw_tree_add_flags(). All
 *      three acquire tree->lock internally.
 *   2. Any reader (such as the UI rendering progressive scan frames) MUST call
 *      dw_tree_lock() before using an accessor and dw_tree_unlock() after it.
 *   3. After dw_scan_wait() completes (all workers joined and dw_tree_rollup()
 *      finished), DwTree may be read concurrently from any thread without locking,
 *      provided no writer mutates it.
 * - DwWorkQueue and DwDedupTable are fully thread-safe for concurrent MPMC access.
 *
 * APFS SIZING INVARIANT:
 * - dw_tree_subtree_alloc() is deduplicated physical allocated bytes and the
 *   PRIMARY metric for treemap tile areas.
 * - dw_tree_subtree_private() is immediately reclaimable bytes
 *   (ATTR_CMNEXT_PRIVATESIZE: bytes not pinned in a clone or local snapshot).
 *   It MUST NEVER be used as treemap tile area, because macOS APFS local Time
 *   Machine snapshots cause older files to report 0 private bytes.
 */

/* Input record for inserting a node into DwTree. */
typedef struct DwNodeInput {
    const char *name;        /* UTF-8 basename (need not be NUL-terminated if name_len given) */
    uint16_t name_len;       /* Byte length of name (0 triggers strlen) */
    uint32_t flags;          /* DW_FLAG_* bitmask */
    uint64_t alloc_size;     /* Deduplicated physical bytes (0 for dup/clone/dataless/dir) */
    uint64_t logical_size;   /* Logical file byte length */
    uint64_t private_size;   /* Immediately reclaimable bytes (NEVER treemap area) */
    int64_t birthtime;       /* Creation epoch seconds (fallback to mtime if unavailable) */
    int64_t mtime;           /* Last modification epoch seconds */
    uint8_t file_type;       /* DwFileTypeGroup, or DW_FTYPE_AUTO to infer it from the name (files only) */
} DwNodeInput;

#define DW_FTYPE_AUTO 0xFFu

/*
 * Direct-mapped cache of extension lookups. Zero-initialize it. Not thread-safe:
 * every thread owns its own.
 */
#define DW_EXT_CACHE_SLOTS 512u
typedef struct DwExtCacheSlot {
    uint64_t key; /* Lowercase extension packed into 8 bytes */
    uint8_t type;
    bool used;
} DwExtCacheSlot;
typedef struct DwExtCache {
    DwExtCacheSlot slots[DW_EXT_CACHE_SLOTS];
} DwExtCache;

/* ============================================================================
 * Tree Storage
 * ============================================================================ */

/* One file or directory. Fields are packed, so read them through the accessors. */
typedef struct DwNode {
    DwNodeId parent;
    DwNodeId next_sibling;
    uint32_t name_ref;      /* Place of the basename in the name store (0 = empty) */
    uint32_t acquired_time; /* max(birthtime, mtime) in Unix seconds, clamped to 0..UINT32_MAX (year 2106) */
    uint32_t alloc_or_dir;  /* File: physical bytes, or DW_WIDE_U32. Directory: index of its DwDirStats */
    uint32_t logical_size;  /* Own logical bytes, or DW_WIDE_U32 */
    uint32_t attrs;         /* DW_FLAG_* in the low 18 bits, DW_ATTR_* above */
} DwNode;

/* The value does not fit the node and is stored in a side column. */
#define DW_WIDE_U32 UINT32_MAX

/* No DwDirStats: the node is not a directory. */
#define DW_DIR_NONE UINT32_MAX

/* Bits of DwNode.attrs above the public DW_FLAG_* mask */
#define DW_FLAG_MASK          ((1u << 18) - 1u)
#define DW_ATTR_PRIVATE_ALL   (1u << 18) /* All physical bytes are private. Neither private bit: none are */
#define DW_ATTR_PRIVATE_SIDE  (1u << 19) /* Some are, see DW_SIDE_PRIVATE */
#define DW_ATTR_MTIME         (1u << 20) /* mtime differs from acquired_time, see DwTree.mtime_blocks */
#define DW_ATTR_FTYPE_SHIFT   21u        /* DwFileTypeGroup of a file, 3 bits */
#define DW_ATTR_FTYPE_MASK    (7u << DW_ATTR_FTYPE_SHIFT)

/* Rolled-up totals of one directory, filled in by dw_tree_rollup(). */
typedef struct DwDirStats {
    uint64_t alloc;               /* Deduplicated physical bytes in the subtree */
    uint64_t logical;
    uint64_t private_bytes;       /* Immediately reclaimable bytes (NEVER treemap area) */
    uint64_t recent[4];           /* Physical bytes acquired within 24h, 7d, 30d, 90d */
    DwNodeId first_child;         /* Largest child after the rollup */
    uint32_t file_count;
    uint32_t dir_count;           /* Descendant directories */
    uint32_t newest;              /* Latest acquired_time in the subtree */
    uint32_t weighted_age;        /* Byte-weighted mean age in seconds relative to scan_epoch */
    uint8_t dominant_file_type;   /* DwFileTypeGroup that holds the most bytes */
    uint8_t pad[3];
} DwDirStats;

#define DW_NODE_BLOCK_SHIFT 16u
#define DW_NODE_BLOCK_LEN   (1u << DW_NODE_BLOCK_SHIFT)
#define DW_DIR_BLOCK_SHIFT  13u
#define DW_DIR_BLOCK_LEN    (1u << DW_DIR_BLOCK_SHIFT)
#define DW_NAME_BLOCK_SHIFT 20u
#define DW_NAME_BLOCK_LEN   (1u << DW_NAME_BLOCK_SHIFT)

/* Sorted (node, value) pairs for the few nodes whose value does not fit DwNode. */
typedef struct DwSideColumn {
    DwNodeId *ids;
    uint64_t *values;
    uint32_t count;
    uint32_t cap;
} DwSideColumn;

typedef enum DwSideKind {
    DW_SIDE_ALLOC = 0,
    DW_SIDE_LOGICAL = 1,
    DW_SIDE_PRIVATE = 2,
    DW_SIDE_COUNT = 3
} DwSideKind;

/* Snapshot growth per node. Almost every file either did not change or is new. */
typedef struct DwGrowthMap DwGrowthMap;

/* Finds an existing copy of a basename. Exists only while nodes are being added. */
typedef struct DwNameIndex DwNameIndex;

/*
 * Filesystem tree. Valid node IDs are [0, count).
 * Node 0 is always the scan root (its parent is DW_NODE_NONE).
 */
typedef struct DwTree {
    DwNode **node_blocks;
    uint32_t **mtime_blocks; /* Per node block: mtimes of nodes with DW_ATTR_MTIME, or NULL if it has none */
    DwDirStats **dir_blocks;
    char **name_blocks;      /* NUL-terminated names, none of which crosses a block */
    uint32_t node_block_count;
    uint32_t node_block_cap;
    uint32_t dir_block_count;
    uint32_t dir_block_cap;
    uint32_t name_block_count;
    uint32_t name_block_cap;
    uint32_t name_block_used; /* Bytes used in the last name block */

    uint32_t count;           /* Nodes */
    uint32_t dir_count;       /* Directories, the root included */

    DwSideColumn side[DW_SIDE_COUNT];
    DwNameIndex *name_index;

    /* Tier, category and rule of each node, see dw_class_pack(). NULL until classified. */
    uint16_t *node_class;
    uint32_t node_class_len;
    DwGrowthMap *growth;     /* NULL until a snapshot diff ran */

    /* Scan metadata */
    char root_path[DW_PATH_MAX];
    int64_t scan_epoch;
    bool is_imported; /* External data, never a live cleanup target */
    bool has_growth_diff;
    int64_t growth_baseline_epoch;
    bool last_scan_incremental;
    uint64_t last_scan_cached_dirs;
    uint64_t last_scan_dirty_dirs;
    DwVolumeStats volume;

    /* Opaque internal mutex protecting concurrent scan inserts and live UI reads */
    void *lock;
} DwTree;

/* Lifecycle and synchronization */
DwError dw_tree_init(DwTree *tree, const char *root_path);
void dw_tree_destroy(DwTree *tree);

/* Free every node of the old tree, then start over with a new root. */
DwError dw_tree_reset(DwTree *tree, const char *root_path);

/*
 * Release everything only needed while adding nodes: the name index, spare
 * blocks and the slack of the side columns. Nodes may still be added later.
 * The caller holds the lock, or no other thread uses the tree.
 */
void dw_tree_shrink_to_fit(DwTree *tree);

/* Heap bytes owned by the tree. */
size_t dw_tree_memory_bytes(const DwTree *tree);

void dw_tree_lock(DwTree *tree);
void dw_tree_unlock(DwTree *tree);

/*
 * Thread-safe node append operations. The parent must be a directory.
 * dw_tree_add_batch() acquires tree->lock ONCE for the entire batch and returns
 * the first assigned DwNodeId in *out_first_id (batch nodes receive contiguous
 * IDs [*out_first_id, *out_first_id + batch_count)).
 */
DwError dw_tree_add_node(DwTree *tree,
                         DwNodeId parent_id,
                         const DwNodeInput *input,
                         DwNodeId *out_id);

DwError dw_tree_add_batch(DwTree *tree,
                          DwNodeId parent_id,
                          const DwNodeInput *inputs,
                          uint32_t batch_count,
                          DwNodeId *out_first_id);

/* Replace flags, sizes and times of the root before any child exists. The name is ignored. */
DwError dw_tree_set_root(DwTree *tree, const DwNodeInput *root);

/* Thread-safe. Adds DW_FLAG_* bits found after the node was inserted (never DW_FLAG_DIR). */
void dw_tree_add_flags(DwTree *tree, DwNodeId node_id, uint32_t extra_flags);

/* Thread-safe. Clears DW_FLAG_* bits on node_id (never DW_FLAG_DIR or DW_FLAG_DELETED). */
void dw_tree_clear_flags(DwTree *tree, DwNodeId node_id, uint32_t clear_flags);

/*
 * Thread-safe. Refresh timestamps and non-structural flags on an existing
 * surviving directory node during an incremental shallow directory rescan.
 * out_changed, which may be NULL, tells whether anything was different.
 */
DwError dw_tree_update_dir_meta(DwTree *tree,
                                DwNodeId node_id,
                                int64_t birthtime,
                                int64_t mtime,
                                uint32_t set_flags,
                                uint32_t clear_flags,
                                bool *out_changed);

/* ============================================================================
 * Patching A Saved Tree
 * ============================================================================
 *
 * The incremental rescan (scan_cache.c) loads a saved tree, adds what changed and
 * removes what is gone. It owns the tree exclusively while it calls these.
 */

static inline size_t dw_bit_words(uint32_t count) {
    return ((size_t)count + 63u) / 64u;
}

static inline bool dw_bit_get(const uint64_t *bits, uint32_t i) {
    return ((bits[i >> 6] >> (i & 63u)) & 1u) != 0u;
}

static inline void dw_bit_set(uint64_t *bits, uint32_t i) {
    bits[i >> 6] |= (uint64_t)1u << (i & 63u);
}

static inline void dw_bit_clear(uint64_t *bits, uint32_t i) {
    bits[i >> 6] &= ~((uint64_t)1u << (i & 63u));
}

/*
 * Drop every node and allocate zeroed storage for exactly this many, for a loader that
 * fills the blocks itself.
 */
DwError dw_tree_alloc_shape(DwTree *tree, uint32_t nodes, uint32_t dirs, uint32_t name_blocks, uint32_t name_used);

/* Allocate the mtime column of one node block for a loader. */
uint32_t *dw_tree_alloc_mtime_block(DwTree *tree, uint32_t block);

/* Index the loaded names, so that new nodes reuse them and dw_tree_find_child() works. */
DwError dw_tree_index_names(DwTree *tree);

/* Drop names that no node uses any more. Invalidates the index. */
DwError dw_tree_compact_names(DwTree *tree);

/*
 * Child of dir with exactly this name, or DW_NODE_NONE. Skips nodes in dead, which may be
 * NULL. Needs dw_tree_index_names() and dw_tree_link_children().
 */
DwNodeId dw_tree_find_child(const DwTree *tree, DwNodeId dir, const char *name, size_t len, const uint64_t *dead);

/*
 * Rebuild every child list from the parent IDs. Lists are in no particular order until
 * dw_tree_rollup() sorts them.
 */
void dw_tree_link_children(DwTree *tree);

/* New sizes, times and flags of one file. */
typedef struct DwFileUpdate {
    DwNodeId node_id;
    uint32_t flags_clear;
    uint32_t flags_set;
    uint64_t alloc_size;
    uint64_t logical_size;
    uint64_t private_size;
    int64_t birthtime;
    int64_t mtime;
} DwFileUpdate;

/* Apply at most one update per file. Sorts the array by node. */
DwError dw_tree_update_files(DwTree *tree, DwFileUpdate *updates, uint32_t count);

/*
 * Nodes that stay before each word of dead, which has one bit per node. rank holds
 * dw_bit_words(count) entries. Returns how many nodes stay in total.
 */
uint32_t dw_live_rank_build(const uint64_t *dead, uint32_t count, uint32_t *rank);

/* ID of a node that stays, once the dead ones before it are gone. */
static inline DwNodeId dw_live_rank(const uint64_t *dead, const uint32_t *rank, DwNodeId id) {
#if defined(__GNUC__) || defined(__clang__)
    const uint64_t before = ~dead[id >> 6] & (((uint64_t)1u << (id & 63u)) - 1u);
    return rank[id >> 6] + (uint32_t)__builtin_popcountll(before);
#else
    uint32_t n = rank[id >> 6];
    for (uint32_t i = id & ~63u; i < id; ++i) {
        n += dw_bit_get(dead, i) ? 0u : 1u;
    }
    return n;
#endif
}

/*
 * Remove the dead nodes and renumber the others without changing their order. Everything
 * below a dead folder must be dead too. dir_moved is called for each remaining folder in
 * order with its old and new index. dw_tree_link_children() and dw_tree_rollup() must follow.
 */
DwError dw_tree_compact(DwTree *tree, const uint64_t *dead, const uint32_t *rank,
                        void (*dir_moved)(void *ctx, uint32_t from, uint32_t to), void *ctx);

/* ============================================================================
 * Node Accessors
 * ============================================================================
 *
 * node_id must be below tree->count. Caller must hold tree->lock if a background
 * scan is active. For a file the subtree_* accessors return the file's own value.
 */

uint64_t dw_tree_side_value(const DwTree *tree, DwSideKind kind, DwNodeId node_id);
int64_t dw_growth_delta(const DwTree *tree, const DwGrowthMap *map, DwNodeId node_id);

static inline const DwNode *dw_tree_node(const DwTree *tree, DwNodeId node_id) {
    return &tree->node_blocks[node_id >> DW_NODE_BLOCK_SHIFT][node_id & (DW_NODE_BLOCK_LEN - 1u)];
}

static inline uint32_t dw_tree_flags(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_node(tree, node_id)->attrs & DW_FLAG_MASK;
}

static inline bool dw_tree_is_dir(const DwTree *tree, DwNodeId node_id) {
    return (dw_tree_node(tree, node_id)->attrs & DW_FLAG_DIR) != 0u;
}

static inline bool dw_tree_is_deleted(const DwTree *tree, DwNodeId node_id) {
    return (dw_tree_node(tree, node_id)->attrs & DW_FLAG_DELETED) != 0u;
}

/* Index of the node's DwDirStats, or DW_DIR_NONE for anything but a directory. */
static inline uint32_t dw_tree_dir_index(const DwTree *tree, DwNodeId node_id) {
    const DwNode *n = dw_tree_node(tree, node_id);
    return ((n->attrs & DW_FLAG_DIR) != 0u) ? n->alloc_or_dir : DW_DIR_NONE;
}

/* The node's directory totals, or NULL for anything but a directory. */
static inline const DwDirStats *dw_tree_dir(const DwTree *tree, DwNodeId node_id) {
    uint32_t idx = dw_tree_dir_index(tree, node_id);
    return (idx != DW_DIR_NONE)
               ? &tree->dir_blocks[idx >> DW_DIR_BLOCK_SHIFT][idx & (DW_DIR_BLOCK_LEN - 1u)]
               : NULL;
}

static inline DwNodeId dw_tree_parent(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_node(tree, node_id)->parent;
}

static inline DwNodeId dw_tree_next_sibling(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_node(tree, node_id)->next_sibling;
}

static inline DwNodeId dw_tree_first_child(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL) ? d->first_child : DW_NODE_NONE;
}

/* Deduplicated physical bytes: the PRIMARY treemap tile area metric. */
static inline uint64_t dw_tree_subtree_alloc(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    if (d != NULL) {
        return d->alloc;
    }
    uint32_t v = dw_tree_node(tree, node_id)->alloc_or_dir;
    return (v != DW_WIDE_U32) ? v : dw_tree_side_value(tree, DW_SIDE_ALLOC, node_id);
}

/* Logical bytes of the node alone. A directory has none, except in an ncdu import. */
static inline uint64_t dw_tree_own_logical(const DwTree *tree, DwNodeId node_id) {
    uint32_t v = dw_tree_node(tree, node_id)->logical_size;
    return (v != DW_WIDE_U32) ? v : dw_tree_side_value(tree, DW_SIDE_LOGICAL, node_id);
}

static inline uint64_t dw_tree_subtree_logical(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL) ? d->logical : dw_tree_own_logical(tree, node_id);
}

/* Immediately reclaimable bytes (NEVER treemap area). */
static inline uint64_t dw_tree_subtree_private(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    if (d != NULL) {
        return d->private_bytes;
    }
    uint32_t attrs = dw_tree_node(tree, node_id)->attrs;
    if ((attrs & DW_ATTR_PRIVATE_SIDE) != 0u) {
        return dw_tree_side_value(tree, DW_SIDE_PRIVATE, node_id);
    }
    return ((attrs & DW_ATTR_PRIVATE_ALL) != 0u) ? dw_tree_subtree_alloc(tree, node_id) : 0u;
}

/* max(birthtime, mtime) of the node alone, 0 when unknown. */
static inline int64_t dw_tree_acquired_time(const DwTree *tree, DwNodeId node_id) {
    return (int64_t)dw_tree_node(tree, node_id)->acquired_time;
}

/* Last modification alone, clamped like acquired_time. */
static inline int64_t dw_tree_mtime(const DwTree *tree, DwNodeId node_id) {
    const DwNode *n = dw_tree_node(tree, node_id);
    if ((n->attrs & DW_ATTR_MTIME) != 0u) {
        return (int64_t)tree->mtime_blocks[node_id >> DW_NODE_BLOCK_SHIFT][node_id & (DW_NODE_BLOCK_LEN - 1u)];
    }
    return (int64_t)n->acquired_time;
}

/* Seconds between the node's own acquired time and the scan, 0 when unknown. */
static inline int64_t dw_tree_own_age(const DwTree *tree, DwNodeId node_id) {
    int64_t acq = dw_tree_acquired_time(tree, node_id);
    return (acq > 0 && tree->scan_epoch > acq) ? tree->scan_epoch - acq : 0;
}

/* Physical bytes acquired within one of the four windows (DW_AGE_ALL returns all bytes). */
static inline uint64_t dw_tree_subtree_recent(const DwTree *tree, DwNodeId node_id, DwAgeWindow window) {
    if (window < DW_AGE_24H || window > DW_AGE_90D) {
        return dw_tree_subtree_alloc(tree, node_id);
    }
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    if (d != NULL) {
        return d->recent[(uint32_t)window - 1u];
    }
    static const int32_t k_seconds[4] = { 86400, 7 * 86400, 30 * 86400, 90 * 86400 };
    return (dw_tree_acquired_time(tree, node_id) > 0 &&
            dw_tree_own_age(tree, node_id) <= (int64_t)k_seconds[(uint32_t)window - 1u])
               ? dw_tree_subtree_alloc(tree, node_id)
               : 0u;
}

static inline uint64_t dw_tree_subtree_recent_24h(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_subtree_recent(tree, node_id, DW_AGE_24H);
}

static inline uint64_t dw_tree_subtree_recent_7d(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_subtree_recent(tree, node_id, DW_AGE_7D);
}

static inline uint64_t dw_tree_subtree_recent_30d(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_subtree_recent(tree, node_id, DW_AGE_30D);
}

static inline uint64_t dw_tree_subtree_recent_90d(const DwTree *tree, DwNodeId node_id) {
    return dw_tree_subtree_recent(tree, node_id, DW_AGE_90D);
}

/* True if anything in the subtree was acquired within the window. */
static inline bool dw_tree_in_window(const DwTree *tree, DwNodeId node_id, DwAgeWindow window) {
    if (window < DW_AGE_24H || window > DW_AGE_90D) {
        return true;
    }
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    if (d != NULL && d->file_count > 0u) {
        return d->recent[(uint32_t)window - 1u] > 0u;
    }
    return dw_tree_acquired_time(tree, node_id) > 0 &&
           dw_tree_own_age(tree, node_id) <= dw_age_window_seconds(window);
}

/* Latest acquired time in the subtree, Unix epoch seconds. */
static inline uint32_t dw_tree_subtree_newest(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL) ? d->newest : dw_tree_node(tree, node_id)->acquired_time;
}

/* Byte-weighted mean age in seconds. */
static inline int64_t dw_tree_subtree_weighted_age(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL) ? (int64_t)d->weighted_age : dw_tree_own_age(tree, node_id);
}

/* Files in the subtree: 1 for a file. */
static inline uint32_t dw_tree_subtree_file_count(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL) ? d->file_count : (dw_tree_is_deleted(tree, node_id) ? 0u : 1u);
}

/* Directories below the node: 0 for a file. */
static inline uint32_t dw_tree_subtree_dir_count(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL) ? d->dir_count : 0u;
}

/* Signed byte change since the baseline snapshot (0 without a diff). */
static inline int64_t dw_tree_subtree_growth_delta(const DwTree *tree, DwNodeId node_id) {
    return (tree->growth != NULL) ? dw_growth_delta(tree, tree->growth, node_id) : 0;
}

/* DwFileTypeGroup of a file, or the kind that holds the most bytes in a directory. */
static inline uint8_t dw_tree_dominant_type(const DwTree *tree, DwNodeId node_id) {
    const DwDirStats *d = dw_tree_dir(tree, node_id);
    return (d != NULL)
               ? d->dominant_file_type
               : (uint8_t)((dw_tree_node(tree, node_id)->attrs & DW_ATTR_FTYPE_MASK) >> DW_ATTR_FTYPE_SHIFT);
}

/* Classification: 2 bits of tier, 4 bits of category, 10 bits of rule ID. */
#define DW_CLASS_RULE_MAX 1023u

static inline uint16_t dw_class_pack(uint8_t tier, uint8_t category, uint16_t rule_id) {
    return (uint16_t)((tier & 3u) | ((category & 15u) << 2) | ((uint32_t)(rule_id & DW_CLASS_RULE_MAX) << 6));
}

/* Unclassified nodes are protected, in no category, and match no rule. */
static inline uint16_t dw_tree_class(const DwTree *tree, DwNodeId node_id) {
    return (node_id < tree->node_class_len)
               ? tree->node_class[node_id]
               : dw_class_pack((uint8_t)DW_SAFETY_PROTECTED_NOVEL, (uint8_t)DW_CAT_NONE, 0u);
}

static inline uint8_t dw_tree_safety_tier(const DwTree *tree, DwNodeId node_id) {
    return (uint8_t)(dw_tree_class(tree, node_id) & 3u);
}

static inline uint8_t dw_tree_culprit_cat(const DwTree *tree, DwNodeId node_id) {
    return (uint8_t)((dw_tree_class(tree, node_id) >> 2) & 15u);
}

static inline uint16_t dw_tree_rule_id(const DwTree *tree, DwNodeId node_id) {
    return (uint16_t)(dw_tree_class(tree, node_id) >> 6);
}

/* Create node_class for all current nodes if it does not exist yet. */
DwError dw_tree_ensure_class(DwTree *tree);

/* Free a node_class column that was taken out of its tree. count is its node_class_len. */
void dw_class_column_free(uint16_t *column, uint32_t count);

/*
 * Next node of a walk over the subtree of root, parents before children, or
 * DW_NODE_NONE at the end. Start with cur == root. With descend false the
 * children of cur are skipped. The walk follows parent links and needs no stack.
 */
static inline DwNodeId dw_tree_walk_next(const DwTree *tree, DwNodeId root, DwNodeId cur, bool descend) {
    if (descend) {
        DwNodeId child = dw_tree_first_child(tree, cur);
        if (child != DW_NODE_NONE) {
            return child;
        }
    }
    while (cur != root && cur != DW_NODE_NONE) {
        DwNodeId next = dw_tree_next_sibling(tree, cur);
        if (next != DW_NODE_NONE) {
            return next;
        }
        cur = dw_tree_parent(tree, cur);
    }
    return DW_NODE_NONE;
}

/* NUL-terminated basename, "" for an invalid node_id. */
const char *dw_tree_node_name(const DwTree *tree, DwNodeId node_id);

/* Number of folders between the node and the root. */
uint32_t dw_tree_depth(const DwTree *tree, DwNodeId node_id);

DwError dw_tree_build_path(const DwTree *tree,
                           DwNodeId node_id,
                           char *out_buf,
                           size_t out_cap,
                           size_t *out_len);

DwError dw_tree_find_by_path(const DwTree *tree,
                             const char *full_path,
                             DwNodeId *out_id);

/*
 * Kind that holds the most bytes. "Other" says little about a folder, so it wins
 * only with at least nine tenths of the bytes, or when nothing else is there.
 */
static inline uint8_t dw_dominant_kind(const uint64_t bytes[DW_FTYPE_COUNT]) {
    uint32_t best = 0u;
    uint64_t known = 0u;
    for (uint32_t t = 1u; t < (uint32_t)DW_FTYPE_COUNT; t++) {
        known += bytes[t];
        if (bytes[t] > 0u && (best == 0u || bytes[t] > bytes[best])) {
            best = t;
        }
    }
    return (bytes[DW_FTYPE_OTHER] / 9u >= known) ? (uint8_t)DW_FTYPE_OTHER : (uint8_t)best;
}

/* File type from the name. cache may be NULL. For a directory only bundles such as .app have one. */
DwFileTypeGroup dw_infer_node_type(DwExtCache *cache, const char *name, size_t name_len, bool is_dir);

/*
 * Soft-delete a node and its descendants after Trash/Prune and subtract its
 * rolled-up sizes up the ancestor chain so the UI updates immediately.
 */
void dw_tree_mark_deleted(DwTree *tree, DwNodeId node_id);

/* ============================================================================
 * Growth Map
 * ============================================================================
 *
 * dw_growth_set() may be called once per node in any order. Call dw_growth_seal()
 * before reading. The map belongs to the tree it was created for.
 */
DwGrowthMap *dw_growth_create(const DwTree *tree);
DwGrowthMap *dw_growth_clone(const DwGrowthMap *map);
void dw_growth_destroy(DwGrowthMap *map);
DwError dw_growth_set(const DwTree *tree, DwGrowthMap *map, DwNodeId node_id, int64_t delta);
void dw_growth_seal(DwGrowthMap *map);

/* ============================================================================
 * Thread-Safe MPMC Directory Work Queue (DwWorkQueue)
 * ============================================================================
 *
 * Termination protocol:
 * 1. Push initial root work item via dw_wq_push().
 * 2. Workers loop calling dw_wq_pop(&item). While the queue is empty and at
 *    least one worker is active, dw_wq_pop() sleeps on a condition variable.
 * 3. Every call to dw_wq_pop() that returns true increments active_workers; the
 *    worker MUST push any discovered child directories BEFORE calling
 *    dw_wq_task_done(), and MUST release item.path via dw_wq_item_free().
 * 4. When queue_len == 0 and active_workers drops to 0 (or dw_wq_cancel() is
 *    called), all blocked workers wake and dw_wq_pop() returns false.
 */
typedef struct DwWorkQueue DwWorkQueue;

#define DW_SHALLOW_NONE UINT32_MAX

typedef struct DwWorkItem {
    DwNodeId dir_node_id;
    uint32_t shallow_idx; /* DW_SHALLOW_NONE for normal recursive scan */
    uint16_t depth;
    uint16_t pad;
    uint64_t expected_ino; /* Non-zero for incremental queued dirs: must match fstat() st_ino */
    char *path; /* Heap-allocated UTF-8 directory path; free via dw_wq_item_free() */
} DwWorkItem;

DwWorkQueue *dw_wq_create(uint32_t initial_cap);
void dw_wq_destroy(DwWorkQueue *wq);
DwError dw_wq_push(DwWorkQueue *wq, DwNodeId dir_node_id, uint16_t depth, const char *path);
DwError dw_wq_push_shallow(DwWorkQueue *wq,
                           DwNodeId dir_node_id,
                           uint16_t depth,
                           uint32_t shallow_idx,
                           uint64_t expected_ino,
                           const char *path);
bool dw_wq_pop(DwWorkQueue *wq, DwWorkItem *out_item);
void dw_wq_task_done(DwWorkQueue *wq);
void dw_wq_cancel(DwWorkQueue *wq);
bool dw_wq_is_cancelled(const DwWorkQueue *wq);
void dw_wq_item_free(DwWorkItem *item);

/* ============================================================================
 * Sharded Concurrent Deduplication Table (DwDedupTable)
 * ============================================================================
 *
 * Used to deduplicate:
 *   - Hard links by (dev_id, file_id) when link_count > 1
 *   - APFS full CoW clones by (dev_id, clone_id) when EF_SHARES_ALL_BLOCKS is set
 *
 * Sharded across power-of-two lock stripes (default 64) to minimize contention
 * across 8-12 concurrent scanner worker threads.
 */
typedef struct DwDedupTable DwDedupTable;

DwDedupTable *dw_dedup_create(uint32_t shard_count, uint32_t initial_per_shard_cap);
void dw_dedup_destroy(DwDedupTable *table);
void dw_dedup_clear(DwDedupTable *table);

/*
 * Atomically checks and inserts (key_hi, key_lo).
 * Returns true if the key was absent and has now been inserted (caller counts
 * physical alloc_size). Returns false if the key was already present (caller
 * marks DW_FLAG_HARDLINK_DUP or DW_FLAG_CLONE_SHARED and zeroes alloc_size).
 * On allocation failure, sets *out_err = DW_ERR_OOM (if non-NULL) and returns true.
 * key_hi is a device: one table takes up to 4,095 different values, then DW_ERR_FULL.
 */
bool dw_dedup_insert_if_absent(DwDedupTable *table,
                               uint64_t key_hi,
                               uint64_t key_lo,
                               DwError *out_err);

/* Added to the stored tag once a key was inserted a second time. */
#define DW_DEDUP_AGAIN 8u

/* Same as dw_dedup_insert_if_absent, and stores tag (0..7) with a newly inserted key. */
bool dw_dedup_insert_tagged(DwDedupTable *table,
                            uint64_t key_hi,
                            uint64_t key_lo,
                            uint8_t tag,
                            DwError *out_err);

/* Thread-safe lookup without inserting. Reports the tag stored with the key. */
bool dw_dedup_find(DwDedupTable *table, uint64_t key_hi, uint64_t key_lo, uint8_t *out_tag);
uint64_t dw_dedup_count(const DwDedupTable *table);

#ifdef __cplusplus
}
#endif

#endif /* DW_ARENA_H */
