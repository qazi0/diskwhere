#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif

#include "scan_cache_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <time.h>
#include <unistd.h>

/*
 * ============================================================================
 * Incremental Rescan
 * ============================================================================
 *
 * dw_rescan_begin() loads the saved tree and queues every folder that changed. The scanner
 * threads list those folders and append what they find, so for a moment the tree holds the
 * old and the new children of each. dw_rescan_finish() then decides what stays:
 *
 *   1. Old children that are not in the new listing go, with everything below them.
 *   2. A new file that is the same as the old one goes, and the old one stays. What is left
 *      over really changed.
 *   3. Files that share storage with a changed file are settled again: one copy counts, the
 *      others do not. Nothing in their own folders tells that this changed.
 *   4. The tree closes its gaps.
 *
 * Sharing can also change outside the scanned folder, where nothing is watched. Files with
 * such a partner are looked up every time.
 */

#define DW_SHARING_FLAGS (DW_FLAG_HARDLINK_DUP | DW_FLAG_CLONE_SHARED | DW_FLAG_CLONE_PARTIAL)
#define DW_LIVE_FLAGS    (DW_FLAG_HIDDEN | DW_FLAG_COMPRESSED | DW_FLAG_DATALESS | DW_FLAG_SPARSE | DW_FLAG_PURGEABLE)
#define DW_LISTING_FLAGS                                                                      \
    (DW_FLAG_GIT_REPO | DW_FLAG_GIT_WORKTREE | DW_FLAG_CACHEDIR_TAG | DW_FLAG_EPERM_SKIPPED | \
     DW_FLAG_TM_EXCLUDED)

/* A rescan gives up when the bytes it is unsure about exceed this part of all private bytes. */
#define DW_UNCERTAIN_PART 1000u

/* Write a new saved scan once more than this part of all folders had to be listed. */
#define DW_SAVE_PART 1000u

#define DW_MAX_SOURCE_CANDIDATES 200000u

typedef struct DwKnownDir {
    const char *name; /* In the tree's name store, which never moves */
    uint64_t file_id;
    DwNodeId node;
    uint16_t name_len;
    DW_ATOMIC_U32 seen;
} DwKnownDir;

struct DwRelist {
    DwNodeId dir;
    uint32_t attrs_before;
    DwKnownDir *known; /* Child folders by name */
    uint32_t known_count;
    bool whole;        /* Nothing below it is kept */
    DW_ATOMIC_U32 opened;
};

typedef struct DwVec32 {
    uint32_t *v;
    uint32_t n;
    uint32_t cap;
} DwVec32;

typedef struct DwVec64 {
    uint64_t *v;
    uint32_t n;
    uint32_t cap;
} DwVec64;

struct DwRescan {
    DwTree *tree;
    DwScanCacheRecorder *rec;
    DwRootMatch match;
    char physical_root[DW_PATH_MAX];
    fsid_t fsid;
    uint64_t root_dev;
    uint64_t root_file_id;
    bool is_apfs;
    bool is_volume_root;
    bool has_snapshots;

    DwNodeId old_count; /* Nodes and refs of the saved scan come first */
    uint32_t old_dirs;
    uint32_t old_refs;
    DwRelist *relists; /* By node */
    uint32_t relist_count;
    uint64_t *dead;

    DwRescanStamp stamp;
    int64_t saved_at;
};

static bool dw_vec32_push(DwVec32 *a, uint32_t x) {
    if (a->n == a->cap) {
        const uint32_t cap = (a->cap == 0u) ? 256u : a->cap * 2u;
        uint32_t *v = (uint32_t *)realloc(a->v, (size_t)cap * sizeof(*v));
        if (v == NULL) {
            return false;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n++] = x;
    return true;
}

static bool dw_vec64_push(DwVec64 *a, uint64_t x) {
    if (a->n == a->cap) {
        const uint32_t cap = (a->cap == 0u) ? 256u : a->cap * 2u;
        uint64_t *v = (uint64_t *)realloc(a->v, (size_t)cap * sizeof(*v));
        if (v == NULL) {
            return false;
        }
        a->v = v;
        a->cap = cap;
    }
    a->v[a->n++] = x;
    return true;
}

static int dw_u32_order(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a;
    const uint32_t y = *(const uint32_t *)b;
    return (x < y) ? -1 : (x > y);
}

static int dw_u64_order(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a;
    const uint64_t y = *(const uint64_t *)b;
    return (x < y) ? -1 : (x > y);
}

static uint64_t dw_mix(uint64_t x) {
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* A folder the scanner does not enter. Its parent's listing decides what it is. */
static bool dw_is_stub(const DwRescan *r, DwNodeId id) {
    uint32_t mask = DW_FLAG_MOUNTPOINT | DW_FLAG_DATALESS;
    if (!r->is_volume_root) {
        mask |= DW_FLAG_FIRMLINK;
    }
    return (dw_tree_flags(r->tree, id) & mask) != 0u;
}

static uint64_t dw_dir_file_id(const DwRescan *r, DwNodeId id) {
    return *dw_rec_ino(r->rec, dw_tree_dir_index(r->tree, id));
}

/* Path to open. The saved root is "/" when the Data volume is scanned. */
static bool dw_live_path(const DwRescan *r, DwNodeId id, char out[DW_PATH_MAX]) {
    const size_t used = strlen(r->physical_root);
    if (id == 0u || strcmp(r->physical_root, r->tree->root_path) != 0) {
        memcpy(out, r->physical_root, used + 1u);
        return id == 0u || dw_tree_build_path(r->tree, id, out + used, DW_PATH_MAX - used, NULL) == DW_OK;
    }
    return dw_tree_build_path(r->tree, id, out, DW_PATH_MAX, NULL) == DW_OK;
}

/* ============================================================================
 * Listing A Known Folder Again (Called By Scanner Threads)
 * ============================================================================ */

DwRelist *dw_rescan_relist(DwRescan *rescan, uint32_t idx) {
    return (rescan != NULL && idx < rescan->relist_count) ? &rescan->relists[idx] : NULL;
}

void dw_relist_mark_opened(DwRelist *relist) {
    atomic_store_explicit(&relist->opened, 1u, memory_order_release);
}

static int dw_name_order(const char *a, size_t a_len, const char *b, size_t b_len) {
    const int c = memcmp(a, b, (a_len < b_len) ? a_len : b_len);
    return (c != 0) ? c : (a_len > b_len) - (a_len < b_len);
}

static int dw_known_dir_order(const void *a, const void *b) {
    const DwKnownDir *x = (const DwKnownDir *)a;
    const DwKnownDir *y = (const DwKnownDir *)b;
    return dw_name_order(x->name, x->name_len, y->name, y->name_len);
}

bool dw_relist_match(DwRelist *relist, const char *name, size_t name_len, uint64_t file_id, DwNodeId *out_node) {
    uint32_t lo = 0u;
    uint32_t hi = relist->known_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        DwKnownDir *k = &relist->known[mid];
        const int c = dw_name_order(k->name, k->name_len, name, name_len);
        if (c == 0) {
            /* Same name, another folder: everything below is new */
            if (file_id == 0u || k->file_id != file_id) {
                return false;
            }
            atomic_store_explicit(&k->seen, 1u, memory_order_release);
            *out_node = k->node;
            return true;
        }
        if (c < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return false;
}

/* ============================================================================
 * Planning: From Changed Paths To Folders
 * ============================================================================ */

enum { DW_PLAN_KEEP = 0, DW_PLAN_LIST = 1, DW_PLAN_WHOLE = 2 };

typedef struct DwPlan {
    DwRescan *r;
    uint8_t *state; /* DW_PLAN_* per folder index */
    DwVec32 marked;
    bool failed;
} DwPlan;

static void dw_plan_mark(DwPlan *p, DwNodeId dir, uint8_t state) {
    /* Whether something is mounted or only in the cloud shows in its parent */
    if (dir != 0u && dw_is_stub(p->r, dir)) {
        dir = dw_tree_parent(p->r->tree, dir);
        state = DW_PLAN_LIST;
    }
    uint8_t *cur = &p->state[dw_tree_dir_index(p->r->tree, dir)];
    if (*cur == DW_PLAN_KEEP) {
        p->failed = !dw_vec32_push(&p->marked, dir) || p->failed;
    }
    *cur = (state > *cur) ? state : *cur;
}

/* The volume ignores case, so an event can spell a known folder differently. */
static DwNodeId dw_plan_find_alias(const DwPlan *p, DwNodeId dir, const char *rel, size_t rel_len) {
    const DwRescan *r = p->r;
    char path[DW_PATH_MAX];
    struct stat st;
    const int n = snprintf(path, sizeof(path), "%s/%.*s", r->physical_root, (int)rel_len, rel);
    if (n <= 0 || (size_t)n >= sizeof(path) || lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) ||
        (uint64_t)(uint32_t)st.st_dev != r->root_dev) {
        return DW_NODE_NONE;
    }
    DwNodeId c = dw_tree_first_child(r->tree, dir);
    while (c != DW_NODE_NONE && (!dw_tree_is_dir(r->tree, c) || dw_dir_file_id(r, c) != (uint64_t)st.st_ino)) {
        c = dw_tree_next_sibling(r->tree, c);
    }
    return c;
}

/* "a/b" before "a-b", so that a folder comes right before everything in it. */
static int dw_path_order(const char *a, const char *b) {
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    const unsigned char x = (*a == '/') ? 1u : (unsigned char)*a;
    const unsigned char y = (*b == '/') ? 1u : (unsigned char)*b;
    return (int)x - (int)y;
}

static int dw_dirty_order(void *text, const void *a, const void *b) {
    return dw_path_order((const char *)text + ((const DwDirtyPath *)a)->text,
                         (const char *)text + ((const DwDirtyPath *)b)->text);
}

#define DW_PLAN_DEPTH 512u

/* Find the folder of every changed path. Neighbours in the sorted list share most of the way. */
static void dw_plan_paths(DwPlan *p, DwDirtySet *dirty) {
    const DwTree *tree = p->r->tree;
    qsort_r(dirty->items, dirty->count, sizeof(*dirty->items), dirty->text, dw_dirty_order);

    DwNodeId nodes[DW_PLAN_DEPTH];
    size_t ends[DW_PLAN_DEPTH];
    uint32_t depth = 0u;       /* Path components of prev that were found */
    size_t unknown_len = 0u;   /* Length up to the first component of prev that was not */
    const char *prev = "";
    for (uint32_t i = 0u; i < dirty->count && !p->failed; i++) {
        const char *path = dirty->text + dirty->items[i].text;
        size_t common = 0u;
        while (path[common] != '\0' && path[common] == prev[common]) {
            common++;
        }
        if (unknown_len > 0u && common >= unknown_len && (path[unknown_len] == '/' || path[unknown_len] == '\0')) {
            continue; /* Below the same unknown folder, which is scanned anyway */
        }
        while (depth > 0u && (ends[depth - 1u] > common || (path[ends[depth - 1u]] != '/' && path[ends[depth - 1u]] != '\0'))) {
            depth--;
        }
        DwNodeId cur = (depth > 0u) ? nodes[depth - 1u] : 0u;
        size_t at = (depth > 0u) ? ends[depth - 1u] : 0u;
        unknown_len = 0u;
        prev = path;
        bool found = true;
        while (path[at] != '\0') {
            at += (path[at] == '/') ? 1u : 0u;
            const size_t len = strcspn(path + at, "/");
            DwNodeId child = dw_tree_find_child(tree, cur, path + at, len, NULL);
            if (child == DW_NODE_NONE) {
                dw_plan_mark(p, cur, DW_PLAN_LIST);
                child = dw_plan_find_alias(p, cur, path, at + len);
            } else if (!dw_tree_is_dir(tree, child)) {
                dw_plan_mark(p, cur, DW_PLAN_LIST);
                child = DW_NODE_NONE;
            }
            at += len;
            if (child == DW_NODE_NONE || depth == DW_PLAN_DEPTH) {
                unknown_len = at;
                found = false;
                break;
            }
            cur = child;
            nodes[depth] = child;
            ends[depth++] = at;
        }
        if (found) {
            dw_plan_mark(p, cur, dirty->items[i].recursive ? DW_PLAN_WHOLE : DW_PLAN_LIST);
        } else if (depth == DW_PLAN_DEPTH) {
            dw_plan_mark(p, cur, DW_PLAN_WHOLE);
        }
    }
}

typedef struct DwDeniedJob {
    const DwTree *tree;
    DwVec32 found[DW_PARALLEL_MAX];
    DW_ATOMIC_U32 failed;
} DwDeniedJob;

static uint32_t dw_node_blocks(uint32_t count) {
    return (uint32_t)(((uint64_t)count + DW_NODE_BLOCK_LEN - 1u) >> DW_NODE_BLOCK_SHIFT);
}

static uint32_t dw_node_block_fill(uint32_t count, uint32_t block) {
    const uint32_t left = count - (block << DW_NODE_BLOCK_SHIFT);
    return (left < DW_NODE_BLOCK_LEN) ? left : DW_NODE_BLOCK_LEN;
}

static void dw_find_denied(void *ctx, uint32_t block, uint32_t worker) {
    DwDeniedJob *job = (DwDeniedJob *)ctx;
    const DwNode *nodes = job->tree->node_blocks[block];
    const uint32_t end = dw_node_block_fill(job->tree->count, block);
    for (uint32_t i = 0u; i < end; i++) {
        if ((nodes[i].attrs & (DW_FLAG_DIR | DW_FLAG_EPERM_SKIPPED)) == (DW_FLAG_DIR | DW_FLAG_EPERM_SKIPPED) &&
            !dw_vec32_push(&job->found[worker], (block << DW_NODE_BLOCK_SHIFT) + i)) {
            atomic_store_explicit(&job->failed, 1u, memory_order_relaxed);
        }
    }
}

/* Access to a refused folder can be granted without any event for it, so try each one again. */
static void dw_plan_denied(DwPlan *p) {
    DwDeniedJob job;
    memset(&job, 0, sizeof(job));
    job.tree = p->r->tree;
    dw_platform_parallel_for(dw_node_blocks(job.tree->count), dw_find_denied, &job);
    p->failed = p->failed || atomic_load_explicit(&job.failed, memory_order_relaxed) != 0u;
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
        for (uint32_t i = 0u; i < job.found[w].n; i++) {
            p->failed = p->failed || job.found[w].v[i] == 0u;
            dw_plan_mark(p, job.found[w].v[i], DW_PLAN_WHOLE);
        }
        free(job.found[w].v);
    }
}

static bool dw_plan_is_covered(const DwPlan *p, DwNodeId dir) {
    for (DwNodeId up = dw_tree_parent(p->r->tree, dir); up != DW_NODE_NONE; up = dw_tree_parent(p->r->tree, up)) {
        if (p->state[dw_tree_dir_index(p->r->tree, up)] == DW_PLAN_WHOLE) {
            return true;
        }
    }
    return false;
}

static bool dw_relist_init(DwRescan *r, DwRelist *l, DwNodeId dir, bool whole) {
    DwTree *tree = r->tree;
    l->dir = dir;
    l->whole = whole;
    l->attrs_before = dw_tree_node(tree, dir)->attrs;
    /* These describe the contents and are set again by the listing */
    dw_tree_clear_flags(tree, dir, DW_LISTING_FLAGS);
    if (whole) {
        return true;
    }
    uint32_t n = 0u;
    for (DwNodeId c = dw_tree_first_child(tree, dir); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        n += dw_tree_is_dir(tree, c) ? 1u : 0u;
    }
    l->known = (n > 0u) ? (DwKnownDir *)calloc(n, sizeof(*l->known)) : NULL;
    if (n > 0u && l->known == NULL) {
        return false;
    }
    for (DwNodeId c = dw_tree_first_child(tree, dir); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        if (!dw_tree_is_dir(tree, c) || dw_is_stub(r, c) || dw_dir_file_id(r, c) == 0u) {
            continue;
        }
        DwKnownDir *k = &l->known[l->known_count++];
        k->name = dw_tree_node_name(tree, c);
        k->name_len = (uint16_t)strlen(k->name);
        k->file_id = dw_dir_file_id(r, c);
        k->node = c;
    }
    qsort(l->known, l->known_count, sizeof(*l->known), dw_known_dir_order);
    return true;
}

/* Turn the marked folders into work. False when a full scan is the better choice. */
static bool dw_plan_queue(DwPlan *p, DwWorkQueue *wq, DW_ATOMIC_U32 *queued_dirs, DwError *err) {
    DwRescan *r = p->r;
    if (p->failed || p->state[0] == DW_PLAN_WHOLE ||
        (r->tree->dir_count > 1024u && p->marked.n > r->tree->dir_count / 3u)) {
        return false;
    }
    qsort(p->marked.v, p->marked.n, sizeof(*p->marked.v), dw_u32_order);
    r->relists = (DwRelist *)calloc((size_t)p->marked.n + 1u, sizeof(*r->relists));
    if (r->relists == NULL) {
        return false;
    }
    for (uint32_t i = 0u; i < p->marked.n; i++) {
        const DwNodeId dir = p->marked.v[i];
        const bool whole = p->state[dw_tree_dir_index(r->tree, dir)] == DW_PLAN_WHOLE;
        if (!dw_plan_is_covered(p, dir) && !dw_relist_init(r, &r->relists[r->relist_count++], dir, whole)) {
            return false;
        }
    }
    for (uint32_t i = 0u; i < r->relist_count; i++) {
        const DwRelist *l = &r->relists[i];
        char path[DW_PATH_MAX];
        if (!dw_live_path(r, l->dir, path)) {
            return false;
        }
        (void)atomic_fetch_add_explicit(queued_dirs, 1u, memory_order_relaxed);
        *err = dw_wq_push_shallow(wq, l->dir, (uint16_t)dw_tree_depth(r->tree, l->dir), l->whole ? DW_SHALLOW_NONE : i,
                                  dw_dir_file_id(r, l->dir), path);
        if (*err != DW_OK) {
            return false; /* The queue is not empty any more, so there is no way back to a full scan */
        }
    }
    return true;
}

/* ============================================================================
 * Begin
 * ============================================================================ */

static bool dw_rescan_load(DwRescan *r, const DwSavedScan *saved, const DwNodeInput *root, DwError *err,
                           const DW_ATOMIC_U32 *cancel_requested) {
    dw_tree_lock(r->tree);
    *err = dw_saved_load(saved, r->tree, r->rec, cancel_requested);
    if (*err == DW_OK) {
        dw_tree_link_children(r->tree);
        *err = dw_tree_index_names(r->tree);
    }
    dw_tree_unlock(r->tree);
    if (*err != DW_OK) {
        return false;
    }
    r->old_count = r->tree->count;
    r->old_dirs = r->tree->dir_count;
    r->old_refs = r->rec->ref_count;
    /* The scanned folder has no parent in the tree that would bring its new times and flags */
    bool changed = false;
    *err = dw_tree_update_dir_meta(r->tree, 0u, root->birthtime, root->mtime, root->flags,
                                   DW_FLAG_MASK & ~(root->flags | (DW_LISTING_FLAGS & ~DW_FLAG_TM_EXCLUDED)), &changed);
    r->stamp.unchanged = !changed;
    return *err == DW_OK;
}

DwError dw_rescan_begin(const DwScanCacheIdentity *id,
                        const DwNodeInput *root,
                        DwTree *tree,
                        DwWorkQueue *wq,
                        DW_ATOMIC_U32 *queued_dirs,
                        DwScanCacheRecorder *rec,
                        const DW_ATOMIC_U32 *cancel_requested,
                        DwRescan **out_rescan) {
    *out_rescan = NULL;
    DwSavedScan saved;
    if (!id->opts->use_cache || dw_cache_recorder_has_failed(rec) || !dw_saved_open(id, &saved)) {
        return DW_OK;
    }
    DwError err = DW_OK;
    DwError queue_err = DW_OK;
    bool ok = false;
    DwDirtySet dirty;
    DwPlan plan;
    memset(&dirty, 0, sizeof(dirty));
    memset(&plan, 0, sizeof(plan));
    DwRescan *r = (DwRescan *)calloc(1u, sizeof(*r));
    struct statfs fs;
    if (r != NULL && strlen(id->physical_root) < sizeof(r->physical_root) && statfs(id->physical_root, &fs) == 0 &&
        dw_root_match_init(&r->match, id)) {
        r->tree = tree;
        r->rec = rec;
        r->fsid = fs.f_fsid;
        r->root_dev = id->root_dev;
        r->root_file_id = id->root_file_id;
        r->is_apfs = id->volume->is_apfs;
        r->is_volume_root = id->volume->is_volume_root_scan;
        r->has_snapshots = id->snapshot_count > 0u;
        memcpy(r->physical_root, id->physical_root, strlen(id->physical_root) + 1u);
        r->stamp.full_scan_ms = saved.full_scan_ms;
        r->stamp.base_name_bytes = saved.base_name_bytes;
        r->stamp.uncertain_bytes = saved.uncertain_bytes;
        r->stamp.generation = saved.generation;
        r->saved_at = saved.saved_at;

        /* Ask FSEvents first: when it cannot help, loading the tree would be wasted */
        plan.r = r;
        ok = dw_fsevents_changes(id, &saved, &r->match, &dirty, &r->stamp.event_id, cancel_requested) &&
             dw_rescan_load(r, &saved, root, &err, cancel_requested);
        if (ok) {
            plan.state = (uint8_t *)calloc(tree->dir_count, 1u);
            plan.failed = plan.state == NULL;
            if (!plan.failed) {
                dw_plan_paths(&plan, &dirty);
                dw_plan_denied(&plan);
            }
            ok = dw_plan_queue(&plan, wq, queued_dirs, &queue_err);
        }
    }
    (void)close(saved.fd);
    dw_dirty_free(&dirty);
    free(plan.state);
    free(plan.marked.v);
    if (dw_is_cancelled(cancel_requested)) {
        dw_rescan_destroy(r);
        return DW_ERR_CANCELLED;
    }
    if (!ok) {
        dw_rescan_destroy(r);
        return queue_err;
    }
    *out_rescan = r;
    return DW_OK;
}

void dw_rescan_destroy(DwRescan *rescan) {
    if (rescan == NULL) {
        return;
    }
    for (uint32_t i = 0u; rescan->relists != NULL && i < rescan->relist_count; i++) {
        free(rescan->relists[i].known);
    }
    free(rescan->relists);
    free(rescan->dead);
    free(rescan);
}

uint64_t dw_rescan_reused_dirs(const DwRescan *rescan) {
    return (rescan->old_dirs > rescan->relist_count) ? rescan->old_dirs - rescan->relist_count : 0u;
}

uint64_t dw_rescan_relisted_dirs(const DwRescan *rescan) {
    return rescan->relist_count;
}

DwRescanStamp dw_rescan_stamp(const DwRescan *rescan) {
    return rescan->stamp;
}

/* ============================================================================
 * Step 1: What Is Gone
 * ============================================================================ */

static bool dw_kill_below(DwRescan *r, DwNodeId root, DwVec32 *stack) {
    stack->n = 0u;
    bool ok = dw_vec32_push(stack, root);
    dw_bit_set(r->dead, root);
    while (ok && stack->n > 0u) {
        const DwNodeId dir = stack->v[--stack->n];
        for (DwNodeId c = dw_tree_first_child(r->tree, dir); c != DW_NODE_NONE && ok; c = dw_tree_next_sibling(r->tree, c)) {
            dw_bit_set(r->dead, c);
            ok = !dw_tree_is_dir(r->tree, c) || dw_vec32_push(stack, c);
        }
    }
    return ok;
}

static bool dw_apply_listing(DwRescan *r, const DwRelist *l, DwVec32 *stack) {
    const DwTree *tree = r->tree;
    if (dw_bit_get(r->dead, l->dir)) {
        return true; /* Gone with a folder above it */
    }
    for (DwNodeId c = dw_tree_first_child(tree, l->dir); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        if (c < r->old_count) {
            dw_bit_set(r->dead, c);
        }
    }
    if (atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)&l->opened, memory_order_acquire) != 0u) {
        for (uint32_t i = 0u; i < l->known_count; i++) {
            if (atomic_load_explicit(&l->known[i].seen, memory_order_acquire) != 0u) {
                dw_bit_clear(r->dead, l->known[i].node);
            }
        }
    }
    for (DwNodeId c = dw_tree_first_child(tree, l->dir); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        if (dw_bit_get(r->dead, c) && dw_tree_is_dir(tree, c) && !dw_kill_below(r, c, stack)) {
            return false;
        }
    }
    return true;
}

/* ============================================================================
 * Passes Over All Refs
 * ============================================================================ */

static uint32_t dw_ref_run(const DwScanCacheRecorder *rec, uint32_t i) {
    return (i + 1u < rec->ref_count && dw_rec_ref(rec, i + 1u)->node_id == dw_rec_ref(rec, i)->node_id) ? 2u : 1u;
}

/*
 * Call fn for the first ref of every file, from several threads. A file has one or two
 * refs, next to each other.
 */
typedef struct DwRefPass {
    DwRescan *r;
    void (*fn)(struct DwRefPass *pass, uint32_t i, uint32_t run, uint32_t worker);
    const uint64_t *bits;
    const struct DwKeySet *keys;
    DwVec64 found[DW_PARALLEL_MAX];
    DwVec32 runs[DW_PARALLEL_MAX];
    DwVec64 partial[DW_PARALLEL_MAX];
    DW_ATOMIC_U32 clones_changed;
    DW_ATOMIC_U32 failed;
} DwRefPass;

static void dw_ref_pass_block(void *ctx, uint32_t block, uint32_t worker) {
    DwRefPass *pass = (DwRefPass *)ctx;
    const DwScanCacheRecorder *rec = pass->r->rec;
    const uint32_t base = block << DW_REC_REF_SHIFT;
    const uint32_t end = (rec->ref_count - base < DW_REC_REF_LEN) ? rec->ref_count : base + DW_REC_REF_LEN;
    uint32_t i = base;
    if (i > 0u && dw_rec_ref(rec, i - 1u)->node_id == dw_rec_ref(rec, i)->node_id) {
        i++;
    }
    while (i < end) {
        const uint32_t run = dw_ref_run(rec, i);
        pass->fn(pass, i, run, worker);
        i += run;
    }
}

static bool dw_ref_pass_run(DwRefPass *pass) {
    dw_platform_parallel_for((uint32_t)(((uint64_t)pass->r->rec->ref_count + DW_REC_REF_LEN - 1u) >> DW_REC_REF_SHIFT),
                             dw_ref_pass_block, pass);
    return atomic_load_explicit(&pass->failed, memory_order_relaxed) == 0u;
}

static void dw_ref_pass_free(DwRefPass *pass) {
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
        free(pass->found[w].v);
        free(pass->runs[w].v);
        free(pass->partial[w].v);
    }
}

static void dw_pass_push(DwRefPass *pass, DwVec64 *to, uint64_t x) {
    if (!dw_vec64_push(to, x)) {
        atomic_store_explicit(&pass->failed, 1u, memory_order_relaxed);
    }
}

/* ============================================================================
 * Step 2: Files That Did Not Change
 * ============================================================================ */

/* Refs by node: node in the high half, ref in the low one. */
static void dw_collect_listed_refs(DwRefPass *pass, uint32_t i, uint32_t run, uint32_t worker) {
    const DwRescan *r = pass->r;
    const DwNodeId node = dw_rec_ref(r->rec, i)->node_id;
    (void)run;
    const bool wanted = (i < r->old_refs) ? dw_bit_get(r->dead, node) && dw_bit_get(pass->bits, dw_tree_parent(r->tree, node))
                                          : !dw_bit_get(r->dead, node);
    if (wanted) {
        dw_pass_push(pass, &pass->found[worker], ((uint64_t)node << 32) | i);
    }
}

typedef struct DwReviveJob {
    DwRescan *r;
    DwVec64 refs; /* Sorted */
    DwVec64 names[DW_PARALLEL_MAX]; /* Name in the high half, node in the low one */
    DwVec64 pairs[DW_PARALLEL_MAX]; /* Old node in the high half, new one in the low one */
    DW_ATOMIC_U32 failed;
} DwReviveJob;

static uint32_t dw_first_ref(const DwVec64 *refs, DwNodeId node) {
    uint32_t lo = 0u;
    uint32_t hi = refs->n;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        if ((refs->v[mid] >> 32) < node) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return (lo < refs->n && (refs->v[lo] >> 32) == node) ? (uint32_t)refs->v[lo] : UINT32_MAX;
}

static bool dw_same_file(const DwReviveJob *job, DwNodeId a, DwNodeId b) {
    const DwTree *tree = job->r->tree;
    const DwScanCacheRecorder *rec = job->r->rec;
    const uint32_t flags = DW_FLAG_MASK & ~DW_SHARING_FLAGS;
    if (((dw_tree_node(tree, a)->attrs ^ dw_tree_node(tree, b)->attrs) & flags) != 0u ||
        dw_tree_acquired_time(tree, a) != dw_tree_acquired_time(tree, b) || dw_tree_mtime(tree, a) != dw_tree_mtime(tree, b) ||
        dw_tree_own_logical(tree, a) != dw_tree_own_logical(tree, b)) {
        return false;
    }
    const uint32_t ra = dw_first_ref(&job->refs, a);
    const uint32_t rb = dw_first_ref(&job->refs, b);
    if (ra == UINT32_MAX || rb == UINT32_MAX) {
        return ra == rb && dw_tree_subtree_alloc(tree, a) == dw_tree_subtree_alloc(tree, b) &&
               dw_tree_subtree_private(tree, a) == dw_tree_subtree_private(tree, b);
    }
    const uint32_t run = dw_ref_run(rec, ra);
    if (run != dw_ref_run(rec, rb)) {
        return false;
    }
    for (uint32_t i = 0u; i < run; i++) {
        const DwCacheSharedRef *x = dw_rec_ref(rec, ra + i);
        const DwCacheSharedRef *y = dw_rec_ref(rec, rb + i);
        if (x->kind != y->kind || x->key != y->key || x->alloc != y->alloc || x->nlink != y->nlink ||
            (x->kind == DW_SHARED_KIND_PARTIAL && run == 1u &&
             dw_tree_subtree_private(tree, a) != dw_tree_subtree_private(tree, b))) {
            return false;
        }
    }
    return true;
}

static void dw_revive_folder(void *ctx, uint32_t i, uint32_t worker) {
    DwReviveJob *job = (DwReviveJob *)ctx;
    const DwRescan *r = job->r;
    const DwRelist *l = &r->relists[i];
    DwVec64 *names = &job->names[worker];
    if (l->whole || dw_bit_get(r->dead, l->dir)) {
        return;
    }
    names->n = 0u;
    uint32_t old = 0u;
    bool ok = true;
    for (DwNodeId c = dw_tree_first_child(r->tree, l->dir); c != DW_NODE_NONE && ok; c = dw_tree_next_sibling(r->tree, c)) {
        if (!dw_tree_is_dir(r->tree, c)) {
            old += (c < r->old_count) ? 1u : 0u;
            ok = dw_vec64_push(names, ((uint64_t)dw_tree_node(r->tree, c)->name_ref << 32) | c);
        }
    }
    if (ok && old > 0u && old < names->n) {
        /* Equal names end up next to each other, the old node first because its ID is lower */
        qsort(names->v, names->n, sizeof(*names->v), dw_u64_order);
        for (uint32_t k = 1u; k < names->n && ok; k++) {
            const DwNodeId a = (DwNodeId)names->v[k - 1u];
            const DwNodeId b = (DwNodeId)names->v[k];
            if ((names->v[k - 1u] >> 32) == (names->v[k] >> 32) && a < r->old_count && b >= r->old_count &&
                dw_same_file(job, a, b)) {
                ok = dw_vec64_push(&job->pairs[worker], ((uint64_t)a << 32) | b);
            }
        }
    }
    if (!ok) {
        atomic_store_explicit(&job->failed, 1u, memory_order_relaxed);
    }
}

static bool dw_gather(DwVec64 parts[DW_PARALLEL_MAX], DwVec64 *out) {
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
        for (uint32_t i = 0u; i < parts[w].n; i++) {
            if (!dw_vec64_push(out, parts[w].v[i])) {
                return false;
            }
        }
    }
    qsort(out->v, out->n, sizeof(*out->v), dw_u64_order);
    return true;
}

static bool dw_keep_unchanged(DwRescan *r) {
    DwRefPass pass;
    DwReviveJob job;
    memset(&pass, 0, sizeof(pass));
    memset(&job, 0, sizeof(job));
    uint64_t *listed = (uint64_t *)calloc(dw_bit_words(r->tree->count), sizeof(*listed));
    bool ok = listed != NULL;
    for (uint32_t i = 0u; i < r->relist_count && ok; i++) {
        if (!r->relists[i].whole) {
            dw_bit_set(listed, r->relists[i].dir);
        }
    }
    pass.r = r;
    pass.fn = dw_collect_listed_refs;
    pass.bits = listed;
    job.r = r;
    ok = ok && dw_ref_pass_run(&pass) && dw_gather(pass.found, &job.refs);
    if (ok) {
        dw_platform_parallel_for(r->relist_count, dw_revive_folder, &job);
        ok = atomic_load_explicit(&job.failed, memory_order_relaxed) == 0u;
    }
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
        for (uint32_t i = 0u; i < job.pairs[w].n; i++) {
            dw_bit_clear(r->dead, (DwNodeId)(job.pairs[w].v[i] >> 32));
            dw_bit_set(r->dead, (DwNodeId)job.pairs[w].v[i]);
        }
        free(job.names[w].v);
        free(job.pairs[w].v);
    }
    free(job.refs.v);
    free(listed);
    dw_ref_pass_free(&pass);
    return ok;
}

/* ============================================================================
 * Step 3: Shared Storage
 * ============================================================================ */

/* Hard links and clones have separate ID spaces. */
static uint64_t dw_inode_key(uint64_t inode) {
    return inode << 1;
}

static uint64_t dw_clone_key(uint64_t clone_id) {
    return (clone_id << 1) | 1u;
}

static uint64_t dw_ref_key(const DwCacheSharedRef *ref) {
    return (ref->kind == DW_SHARED_KIND_HARDLINK) ? dw_inode_key(ref->key) : dw_clone_key(ref->key);
}

typedef struct DwKeySet {
    uint64_t *keys; /* 0: free */
    uint8_t *saved; /* The saved scan already knew this key */
    uint32_t cap;
    uint32_t used;
} DwKeySet;

static uint32_t dw_keys_slot(const DwKeySet *s, uint64_t key) {
    uint32_t at = (uint32_t)dw_mix(key) & (s->cap - 1u);
    while (s->keys[at] != 0u && s->keys[at] != key) {
        at = (at + 1u) & (s->cap - 1u);
    }
    return at;
}

static bool dw_keys_has(const DwKeySet *s, uint64_t key) {
    return s->keys[dw_keys_slot(s, key)] == key;
}

static bool dw_keys_init(DwKeySet *s, uint32_t cap) {
    memset(s, 0, sizeof(*s));
    s->keys = (uint64_t *)calloc(cap, sizeof(*s->keys));
    s->saved = (uint8_t *)calloc(cap, 1u);
    s->cap = cap;
    return s->keys != NULL && s->saved != NULL;
}

static void dw_keys_free(DwKeySet *s) {
    free(s->keys);
    free(s->saved);
    memset(s, 0, sizeof(*s));
}

static bool dw_keys_add(DwKeySet *s, uint64_t key, bool *added) {
    if ((uint64_t)(s->used + 1u) * 2u > s->cap) {
        DwKeySet bigger;
        if (s->cap > UINT32_MAX / 2u || !dw_keys_init(&bigger, s->cap * 2u)) {
            return false;
        }
        for (uint32_t i = 0u; i < s->cap; i++) {
            if (s->keys[i] != 0u) {
                const uint32_t to = dw_keys_slot(&bigger, s->keys[i]);
                bigger.keys[to] = s->keys[i];
                bigger.saved[to] = s->saved[i];
            }
        }
        bigger.used = s->used;
        dw_keys_free(s);
        *s = bigger;
    }
    const uint32_t at = dw_keys_slot(s, key);
    *added = s->keys[at] == 0u;
    if (*added) {
        s->keys[at] = key;
        s->used++;
    }
    return true;
}

/*
 * Keys whose files need a new look: a member went or came, or has a partner outside. Files
 * that share only some blocks have no common key, so a change to any clone concerns them all.
 */
static void dw_collect_touched(DwRefPass *pass, uint32_t i, uint32_t run, uint32_t worker) {
    const DwRescan *r = pass->r;
    const bool saved = i < r->old_refs;
    const bool dead = dw_bit_get(r->dead, dw_rec_ref(r->rec, i)->node_id);
    if (!saved && dead) {
        return;
    }
    bool touched = !saved || dead;
    for (uint32_t k = i; k < i + run; k++) {
        const DwCacheSharedRef *ref = dw_rec_ref(r->rec, k);
        touched = touched || ref->external != 0u;
    }
    for (uint32_t k = i; k < i + run; k++) {
        const DwCacheSharedRef *ref = dw_rec_ref(r->rec, k);
        if (touched) {
            dw_pass_push(pass, &pass->found[worker], dw_ref_key(ref));
            if (!saved && ref->kind != DW_SHARED_KIND_HARDLINK) {
                /* The original has its inode as clone ID, and may have hard links */
                dw_pass_push(pass, &pass->found[worker], dw_inode_key(ref->key));
            }
            if ((!saved || dead) && ref->kind != DW_SHARED_KIND_HARDLINK &&
                atomic_load_explicit(&pass->clones_changed, memory_order_relaxed) == 0u) {
                atomic_store_explicit(&pass->clones_changed, 1u, memory_order_relaxed);
            }
        } else if (ref->kind == DW_SHARED_KIND_PARTIAL) {
            dw_pass_push(pass, &pass->partial[worker], dw_ref_key(ref));
        }
    }
}

/* Files with a touched key, and their other key if it is not touched yet. */
static void dw_collect_members(DwRefPass *pass, uint32_t i, uint32_t run, uint32_t worker) {
    const DwRescan *r = pass->r;
    const DwKeySet *keys = pass->keys;
    const bool saved = i < r->old_refs;
    const bool dead = dw_bit_get(r->dead, dw_rec_ref(r->rec, i)->node_id);
    bool member = false;
    for (uint32_t k = i; k < i + run; k++) {
        const uint32_t at = dw_keys_slot(keys, dw_ref_key(dw_rec_ref(r->rec, k)));
        if (keys->keys[at] != 0u) {
            member = true;
            if (saved && __atomic_load_n(&keys->saved[at], __ATOMIC_RELAXED) == 0u) {
                __atomic_store_n(&keys->saved[at], 1u, __ATOMIC_RELAXED);
            }
        }
    }
    if (!member || dead) {
        return;
    }
    if (!dw_vec32_push(&pass->runs[worker], i)) {
        atomic_store_explicit(&pass->failed, 1u, memory_order_relaxed);
    }
    for (uint32_t k = i; k < i + run; k++) {
        const uint64_t key = dw_ref_key(dw_rec_ref(r->rec, k));
        if (!dw_keys_has(keys, key)) {
            dw_pass_push(pass, &pass->found[worker], key);
        }
    }
}

/* A file whose sharing is settled again. */
typedef struct DwShare {
    DwNodeId node;
    uint32_t ref;       /* First ref, or UINT32_MAX when it had none */
    uint32_t flags;     /* DW_LIVE_FLAGS, when live. A name can add DW_FLAG_HIDDEN */
    uint16_t nlink;
    uint8_t kind;       /* CLONE, PARTIAL or 0 */
    bool live;          /* Read from the disk just now */
    bool failed;        /* The disk would not tell */
    bool second_link;
    bool second_clone;
    bool link_external;
    bool clone_external;
    uint64_t inode;     /* Of a hard-linked file, otherwise 0 until live */
    uint64_t clone_id;
    uint64_t alloc;
    uint64_t logical;
    uint64_t private_bytes;
    int64_t birthtime;
    int64_t mtime;
} DwShare;

typedef struct DwShareSet {
    DwRescan *r;
    DwShare *v;
    uint32_t n;
    uint32_t cap;
    uint32_t *order; /* Files in groups, see the callers */
    uint32_t order_n;
    const uint32_t *ask; /* What dw_ask_disk() looks up */
} DwShareSet;

static bool dw_shares_reserve(DwShareSet *s, uint32_t extra) {
    if (extra > UINT32_MAX / 2u - s->n) {
        return false;
    }
    if (s->n + extra > s->cap) {
        uint32_t cap = (s->cap == 0u) ? 1024u : s->cap;
        while (cap < s->n + extra) {
            cap *= 2u;
        }
        DwShare *v = (DwShare *)realloc(s->v, (size_t)cap * sizeof(*v));
        if (v == NULL) {
            return false;
        }
        s->v = v;
        uint32_t *order = (uint32_t *)realloc(s->order, (size_t)cap * sizeof(*order));
        if (order == NULL) {
            return false;
        }
        s->order = order;
        s->cap = cap;
    }
    return true;
}

/* Start from what the tree and the refs say. */
static DwShare dw_share_from_tree(const DwRescan *r, DwNodeId node, uint32_t ref) {
    DwShare m;
    memset(&m, 0, sizeof(m));
    m.node = node;
    m.ref = ref;
    m.nlink = 1u;
    m.alloc = dw_tree_subtree_alloc(r->tree, node);
    m.logical = dw_tree_own_logical(r->tree, node);
    m.private_bytes = dw_tree_subtree_private(r->tree, node);
    m.birthtime = dw_tree_acquired_time(r->tree, node);
    m.mtime = dw_tree_mtime(r->tree, node);
    for (uint32_t i = ref; ref != UINT32_MAX && i < ref + dw_ref_run(r->rec, ref); i++) {
        const DwCacheSharedRef *x = dw_rec_ref(r->rec, i);
        m.alloc = x->alloc;
        if (x->kind == DW_SHARED_KIND_HARDLINK) {
            m.inode = x->key;
            m.nlink = x->nlink;
        } else {
            m.kind = x->kind;
            m.clone_id = x->key;
        }
    }
    return m;
}

static bool dw_take(const uint8_t *buf, size_t *at, size_t end, void *out, size_t len) {
    if (*at > end || end - *at < len) {
        return false;
    }
    memcpy(out, buf + *at, len);
    *at += len;
    return true;
}

/*
 * Read everything the scanner would from one file, by the same rules. Returns false when
 * it is no longer a regular file.
 */
static bool dw_ask_file(const DwRescan *r, const char *path, bool want_private, DwShare *m, bool *out_partial) {
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_OBJTYPE | ATTR_CMN_CRTIME | ATTR_CMN_MODTIME | ATTR_CMN_FLAGS |
                    ATTR_CMN_FILEID;
    al.fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_TOTALSIZE | ATTR_FILE_ALLOCSIZE;
    if (r->is_apfs) {
        al.forkattr = ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_EXT_FLAGS | (want_private ? ATTR_CMNEXT_PRIVATESIZE : 0u);
    }
    uint8_t buf[256];
    int rc = -1;
    do {
        rc = getattrlist(path, &al, buf, sizeof(buf), FSOPT_NOFOLLOW | (r->is_apfs ? FSOPT_ATTR_CMN_EXTENDED : 0u));
    } while (rc != 0 && errno == EINTR);
    uint32_t end = 0u;
    attribute_set_t got;
    size_t at = sizeof(end);
    memcpy(&end, buf, sizeof(end));
    if (rc != 0 || end > sizeof(buf) || !dw_take(buf, &at, end, &got, sizeof(got)) || got.commonattr != al.commonattr ||
        got.fileattr != al.fileattr || got.forkattr != al.forkattr) {
        return false;
    }
    fsobj_type_t type = VNON;
    struct timespec birth = { 0, 0 };
    struct timespec modified = { 0, 0 };
    uint32_t bsd_flags = 0u;
    uint32_t nlink = 0u;
    uint64_t ext = 0u;
    off_t total = 0;
    off_t alloc = 0;
    off_t private_raw = 0;
    bool ok = dw_take(buf, &at, end, &type, sizeof(type)) && dw_take(buf, &at, end, &birth, sizeof(birth)) &&
              dw_take(buf, &at, end, &modified, sizeof(modified)) && dw_take(buf, &at, end, &bsd_flags, sizeof(bsd_flags)) &&
              dw_take(buf, &at, end, &m->inode, sizeof(m->inode)) && dw_take(buf, &at, end, &nlink, sizeof(nlink)) &&
              dw_take(buf, &at, end, &total, sizeof(total)) && dw_take(buf, &at, end, &alloc, sizeof(alloc));
    if (ok && r->is_apfs) {
        ok = (!want_private || dw_take(buf, &at, end, &private_raw, sizeof(private_raw))) &&
             dw_take(buf, &at, end, &m->clone_id, sizeof(m->clone_id)) && dw_take(buf, &at, end, &ext, sizeof(ext));
    }
    if (!ok || type != VREG) {
        return false;
    }
    m->nlink = (uint16_t)((nlink < UINT16_MAX) ? nlink : UINT16_MAX);
    m->logical = (total > 0) ? (uint64_t)total : 0u;
    m->alloc = (alloc > 0) ? (uint64_t)alloc : 0u;
    m->birthtime = (birth.tv_sec > 0) ? (int64_t)birth.tv_sec : (int64_t)modified.tv_sec;
    m->mtime = (int64_t)modified.tv_sec;
    m->kind = ((ext & EF_SHARES_ALL_BLOCKS) != 0u && m->clone_id != 0u) ? DW_SHARED_KIND_CLONE
              : ((ext & EF_SHARES_ALL_BLOCKS) == 0u && (ext & EF_MAY_SHARE_BLOCKS) != 0u) ? DW_SHARED_KIND_PARTIAL
                                                                                           : 0u;
    m->flags = ((bsd_flags & UF_HIDDEN) != 0u ? DW_FLAG_HIDDEN : 0u) |
               ((bsd_flags & UF_COMPRESSED) != 0u ? DW_FLAG_COMPRESSED : 0u) |
               ((ext & EF_IS_SPARSE) != 0u ? DW_FLAG_SPARSE : 0u) | ((ext & EF_IS_PURGEABLE) != 0u ? DW_FLAG_PURGEABLE : 0u);
    if (!r->is_apfs && (m->flags & DW_FLAG_COMPRESSED) == 0u && m->alloc < m->logical) {
        m->flags |= DW_FLAG_SPARSE;
    }
    if ((bsd_flags & SF_DATALESS) != 0u) {
        m->flags |= DW_FLAG_DATALESS;
        m->alloc = 0u;
        m->kind = 0u;
    }
    *out_partial = m->kind == DW_SHARED_KIND_PARTIAL && m->nlink <= 1u;
    if (m->nlink > 1u || (m->kind == DW_SHARED_KIND_CLONE && !r->has_snapshots) || m->alloc == 0u) {
        m->private_bytes = 0u;
    } else if (want_private) {
        m->private_bytes = (private_raw > 0) ? (uint64_t)private_raw : 0u;
    } else {
        m->private_bytes = m->alloc;
    }
    return true;
}

static void dw_ask_share(void *ctx, uint32_t i, uint32_t worker) {
    DwShareSet *s = (DwShareSet *)ctx;
    DwShare *m = &s->v[s->ask[i]];
    (void)worker;
    char path[DW_PATH_MAX];
    const uint64_t inode = m->inode;
    DwShare now = *m;
    bool partial = false;
    /* Counting private blocks is slow, so ask for them only where the answer matters */
    const bool want_private = s->r->is_apfs && (s->r->has_snapshots || m->kind == DW_SHARED_KIND_PARTIAL);
    bool ok = dw_live_path(s->r, m->node, path) && dw_ask_file(s->r, path, want_private, &now, &partial) &&
              (inode == 0u || now.inode == inode);
    if (ok && partial && !want_private) {
        ok = dw_ask_file(s->r, path, true, &now, &partial);
    }
    if (ok) {
        now.live = true;
        *m = now;
    } else {
        m->failed = true;
    }
}

static void dw_ask_disk(DwShareSet *s, const uint32_t *ask, uint32_t n) {
    s->ask = ask;
    dw_platform_parallel_for(n, dw_ask_share, s);
}

/* ---- Partners Of New Files That No Ref Mentions ---- */

static DwNodeId dw_find_path(const DwRescan *r, const char *path) {
    size_t len = strlen(path);
    const char *rel = dw_root_relative(&r->match, path, &len);
    DwNodeId cur = (rel != NULL) ? 0u : DW_NODE_NONE;
    for (size_t at = 0u; cur != DW_NODE_NONE && at < len;) {
        const size_t n = strcspn(rel + at, "/");
        cur = dw_tree_find_child(r->tree, cur, rel + at, n, r->dead);
        at += n + 1u;
    }
    return cur;
}

typedef struct DwInodeJob {
    const DwRescan *r;
    const uint64_t *inodes;
    DwNodeId *nodes;
} DwInodeJob;

static void dw_find_inode(void *ctx, uint32_t i, uint32_t worker) {
    DwInodeJob *job = (DwInodeJob *)ctx;
    char path[DW_PATH_MAX];
    (void)worker;
    fsid_t fsid = job->r->fsid;
    const ssize_t n = fsgetpath(path, sizeof(path), &fsid, job->inodes[i]);
    job->nodes[i] = (n > 0) ? dw_find_path(job->r, path) : DW_NODE_NONE;
}

/* A new file for which a partner with these properties should exist. */
typedef struct DwWanted {
    uint32_t time;    /* When the partner was created or changed last */
    uint64_t logical; /* Its size, or UINT64_MAX when that may differ */
    uint64_t inode;   /* Of a hard link, 0 for a clone */
    uint32_t share;
} DwWanted;

static int dw_wanted_order(const void *a, const void *b) {
    const DwWanted *x = (const DwWanted *)a;
    const DwWanted *y = (const DwWanted *)b;
    if (x->time != y->time) {
        return (x->time < y->time) ? -1 : 1;
    }
    return (x->logical < y->logical) ? -1 : (x->logical > y->logical);
}

typedef struct DwSourceJob {
    DwRescan *r;
    const DwWanted *wanted;
    uint32_t count;
    uint8_t filter[8192]; /* One bit per 16-bit hash of a wanted time */
    DwVec32 found[DW_PARALLEL_MAX];
    DW_ATOMIC_U32 total;
    DW_ATOMIC_U32 failed;
} DwSourceJob;

static uint32_t dw_time_bucket(uint32_t time) {
    return (time * 2654435761u) >> 16;
}

static void dw_find_sources_block(void *ctx, uint32_t block, uint32_t worker) {
    DwSourceJob *job = (DwSourceJob *)ctx;
    const DwTree *tree = job->r->tree;
    const DwNode *nodes = tree->node_blocks[block];
    const uint32_t base = block << DW_NODE_BLOCK_SHIFT;
    const uint32_t end = dw_node_block_fill(job->r->old_count, block);
    for (uint32_t i = 0u; i < end; i++) {
        const uint32_t time = nodes[i].acquired_time;
        const uint32_t bucket = dw_time_bucket(time);
        if ((job->filter[bucket >> 3] & (1u << (bucket & 7u))) == 0u ||
            (nodes[i].attrs & (DW_FLAG_DIR | DW_FLAG_SYMLINK | DW_FLAG_DATALESS | DW_SHARING_FLAGS)) != 0u ||
            dw_bit_get(job->r->dead, base + i)) {
            continue;
        }
        const DwWanted same_size = { time, dw_tree_own_logical(tree, base + i), 0u, 0u };
        const DwWanted any_size = { time, UINT64_MAX, 0u, 0u };
        if (bsearch(&same_size, job->wanted, job->count, sizeof(*job->wanted), dw_wanted_order) == NULL &&
            bsearch(&any_size, job->wanted, job->count, sizeof(*job->wanted), dw_wanted_order) == NULL) {
            continue;
        }
        if (atomic_fetch_add_explicit(&job->total, 1u, memory_order_relaxed) < DW_MAX_SOURCE_CANDIDATES &&
            !dw_vec32_push(&job->found[worker], base + i)) {
            atomic_store_explicit(&job->failed, 1u, memory_order_relaxed);
        }
    }
}

/* Nodes in bits that have a ref: node in the high half, ref in the low one. */
static void dw_collect_known_nodes(DwRefPass *pass, uint32_t i, uint32_t run, uint32_t worker) {
    const DwNodeId node = dw_rec_ref(pass->r->rec, i)->node_id;
    (void)run;
    if (dw_bit_get(pass->bits, node)) {
        dw_pass_push(pass, &pass->found[worker], ((uint64_t)node << 32) | i);
    }
}

/* Nodes that could be a partner and had no ref in the saved scan. */
static bool dw_source_candidates(DwRescan *r, const DwWanted *wanted, uint32_t count, DwVec32 *out) {
    DwSourceJob *job = (DwSourceJob *)calloc(1u, sizeof(*job));
    uint64_t *bits = (uint64_t *)calloc(dw_bit_words(r->tree->count), sizeof(*bits));
    DwVec32 all = { NULL, 0u, 0u };
    DwRefPass pass;
    memset(&pass, 0, sizeof(pass));
    bool ok = job != NULL && bits != NULL;
    if (ok) {
        job->r = r;
        job->wanted = wanted;
        job->count = count;
        for (uint32_t i = 0u; i < count; i++) {
            const uint32_t bucket = dw_time_bucket(wanted[i].time);
            job->filter[bucket >> 3] = (uint8_t)(job->filter[bucket >> 3] | (1u << (bucket & 7u)));
        }
        dw_platform_parallel_for(dw_node_blocks(r->old_count), dw_find_sources_block, job);
        ok = atomic_load_explicit(&job->failed, memory_order_relaxed) == 0u;
        for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
            for (uint32_t i = 0u; i < job->found[w].n && ok; i++) {
                dw_bit_set(bits, job->found[w].v[i]);
                ok = dw_vec32_push(&all, job->found[w].v[i]);
            }
            free(job->found[w].v);
        }
        pass.r = r;
        pass.fn = dw_collect_known_nodes;
        pass.bits = bits;
        ok = ok && (all.n == 0u || dw_ref_pass_run(&pass));
        for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
            for (uint32_t i = 0u; i < pass.found[w].n; i++) {
                dw_bit_clear(bits, (DwNodeId)(pass.found[w].v[i] >> 32));
            }
        }
        for (uint32_t i = 0u; i < all.n && ok; i++) {
            ok = !dw_bit_get(bits, all.v[i]) || dw_vec32_push(out, all.v[i]);
        }
    }
    dw_ref_pass_free(&pass);
    free(all.v);
    free(bits);
    free(job);
    return ok;
}

/*
 * A new hard link or clone of a file that had none so far. The other file did not change,
 * so look for one with the same times, then ask the disk whether it really is a partner.
 * Partners that still cannot be found add to *uncertain.
 */
static bool dw_add_sources(DwShareSet *s, DwWanted *wanted, uint32_t count, uint64_t *uncertain) {
    qsort(wanted, count, sizeof(*wanted), dw_wanted_order);
    DwVec32 candidates = { NULL, 0u, 0u };
    DwVec64 clone_times = { NULL, 0u, 0u };
    DwKeySet links;
    bool ok = dw_keys_init(&links, 1024u) && dw_source_candidates(s->r, wanted, count, &candidates) &&
              dw_shares_reserve(s, candidates.n);
    bool added = false;
    for (uint32_t i = 0u; i < count && ok; i++) {
        ok = wanted[i].inode == 0u || dw_keys_add(&links, wanted[i].inode, &added);
    }
    /* Ask about them at the end of the list, then close the gaps */
    const uint32_t first = s->n;
    for (uint32_t i = 0u; i < candidates.n && ok; i++) {
        s->order[i] = first + i;
        s->v[first + i] = dw_share_from_tree(s->r, candidates.v[i], UINT32_MAX);
    }
    if (ok) {
        dw_ask_disk(s, s->order, candidates.n);
    }
    for (uint32_t i = 0u; i < candidates.n && ok; i++) {
        const DwShare m = s->v[first + i];
        const uint32_t slot = dw_keys_slot(&links, m.inode);
        const bool link = m.live && links.keys[slot] != 0u;
        if (link) {
            links.saved[slot] = 1u;
        }
        if (m.live && m.kind != 0u) {
            ok = dw_vec64_push(&clone_times, (uint64_t)m.birthtime);
        }
        if (link || (m.live && m.kind != 0u)) {
            s->v[s->n++] = m;
        }
    }
    if (ok) {
        qsort(clone_times.v, clone_times.n, sizeof(*clone_times.v), dw_u64_order);
        uint32_t next = 0u;
        for (uint32_t i = 0u; i < count; i++) {
            const DwWanted *w = &wanted[i];
            bool found = false;
            if (w->inode != 0u) {
                found = links.saved[dw_keys_slot(&links, w->inode)] != 0u;
            } else {
                while (next < clone_times.n && clone_times.v[next] < w->time) {
                    next++;
                }
                found = next < clone_times.n && clone_times.v[next] == w->time;
                next += found ? 1u : 0u;
            }
            const DwShare *m = &s->v[w->share];
            *uncertain += found ? 0u : m->alloc - ((m->private_bytes < m->alloc) ? m->private_bytes : 0u);
        }
    }
    dw_keys_free(&links);
    free(candidates.v);
    free(clone_times.v);
    return ok;
}

/* ---- Deciding Which Copy Counts ---- */

/* Shares in groups: hard links by inode, then clones by clone ID. The oldest node comes first. */
static int dw_link_order(void *shares, const void *a, const void *b) {
    const DwShare *x = &((const DwShare *)shares)[*(const uint32_t *)a];
    const DwShare *y = &((const DwShare *)shares)[*(const uint32_t *)b];
    if (x->inode != y->inode) {
        return (x->inode < y->inode) ? -1 : 1;
    }
    return (x->node < y->node) ? -1 : (x->node > y->node);
}

static int dw_clone_order(void *shares, const void *a, const void *b) {
    const DwShare *x = &((const DwShare *)shares)[*(const uint32_t *)a];
    const DwShare *y = &((const DwShare *)shares)[*(const uint32_t *)b];
    if (x->clone_id != y->clone_id) {
        return (x->clone_id < y->clone_id) ? -1 : 1;
    }
    return (x->node < y->node) ? -1 : (x->node > y->node);
}

/* Put the hard-linked shares in order. */
static void dw_order_links(DwShareSet *s) {
    s->order_n = 0u;
    for (uint32_t i = 0u; i < s->n; i++) {
        if (s->v[i].nlink > 1u) {
            s->order[s->order_n++] = i;
        }
    }
    qsort_r(s->order, s->order_n, sizeof(*s->order), s->v, dw_link_order);
}

static uint32_t dw_link_group(const DwShareSet *s, uint32_t from) {
    uint32_t n = 1u;
    while (from + n < s->order_n && s->v[s->order[from + n]].inode == s->v[s->order[from]].inode) {
        n++;
    }
    return n;
}

/* Put the clones that share all their blocks in order. Further links of a file do not count. */
static void dw_order_clones(DwShareSet *s) {
    s->order_n = 0u;
    for (uint32_t i = 0u; i < s->n; i++) {
        if (s->v[i].kind == DW_SHARED_KIND_CLONE && !s->v[i].second_link) {
            s->order[s->order_n++] = i;
        }
    }
    qsort_r(s->order, s->order_n, sizeof(*s->order), s->v, dw_clone_order);
}

static uint32_t dw_clone_group(const DwShareSet *s, uint32_t from) {
    uint32_t n = 1u;
    while (from + n < s->order_n && s->v[s->order[from + n]].clone_id == s->v[s->order[from]].clone_id) {
        n++;
    }
    return n;
}

/* All links of a file have its size, times and sharing, whichever link changed them. */
static bool dw_settle_links(DwShareSet *s) {
    DwVec32 ask = { NULL, 0u, 0u };
    bool ok = true;
    dw_order_links(s);
    for (uint32_t i = 0u; i < s->order_n && ok; i += dw_link_group(s, i)) {
        ok = dw_vec32_push(&ask, s->order[i]);
    }
    if (ok) {
        dw_ask_disk(s, ask.v, ask.n);
    }
    free(ask.v);
    for (uint32_t i = 0u, n = 0u; i < s->order_n && ok; i += n) {
        n = dw_link_group(s, i);
        const DwShare first = s->v[s->order[i]];
        for (uint32_t k = 0u; k < n; k++) {
            DwShare *m = &s->v[s->order[i + k]];
            if (first.live) {
                DwShare copy = first;
                copy.node = m->node;
                copy.ref = m->ref;
                *m = copy;
            }
            m->second_link = k > 0u;
            m->link_external = m->nlink > n;
        }
    }
    return ok;
}

/* A clone that lost its partners may own its blocks now, and a changed one may share less. */
static bool dw_settle_clones(DwShareSet *s) {
    DwVec32 ask = { NULL, 0u, 0u };
    bool ok = true;
    dw_order_clones(s);
    for (uint32_t i = 0u, n = 0u; i < s->order_n && ok; i += n) {
        n = dw_clone_group(s, i);
        const DwShare *m = &s->v[s->order[i]];
        ok = n > 1u || m->live || (m->ref != UINT32_MAX && m->ref >= s->r->old_refs) || dw_vec32_push(&ask, s->order[i]);
    }
    for (uint32_t i = 0u; i < s->n && ok; i++) {
        const DwShare *m = &s->v[i];
        ok = m->kind != DW_SHARED_KIND_PARTIAL || m->live || m->second_link || m->ref >= s->r->old_refs || dw_vec32_push(&ask, i);
    }
    if (ok) {
        dw_ask_disk(s, ask.v, ask.n);
    }
    free(ask.v);
    dw_order_clones(s);
    for (uint32_t i = 0u, n = 0u; i < s->order_n && ok; i += n) {
        n = dw_clone_group(s, i);
        for (uint32_t k = 0u; k < n; k++) {
            s->v[s->order[i + k]].second_clone = k > 0u;
            s->v[s->order[i + k]].clone_external = n == 1u && !s->r->is_volume_root;
        }
    }
    return ok;
}

static DwFileUpdate dw_share_update(const DwTree *tree, const DwShare *m) {
    DwFileUpdate u;
    memset(&u, 0, sizeof(u));
    u.node_id = m->node;
    u.flags_clear = DW_SHARING_FLAGS | (m->live ? DW_LIVE_FLAGS : 0u);
    u.flags_set = m->live ? m->flags | ((dw_tree_node_name(tree, m->node)[0] == '.') ? DW_FLAG_HIDDEN : 0u) : 0u;
    u.logical_size = m->logical;
    u.birthtime = m->birthtime;
    u.mtime = m->mtime;
    if (m->second_link) {
        u.flags_set |= DW_FLAG_HARDLINK_DUP;
    } else if (m->second_clone) {
        u.flags_set |= DW_FLAG_CLONE_SHARED;
    } else {
        u.flags_set |= (m->kind == DW_SHARED_KIND_PARTIAL) ? DW_FLAG_CLONE_PARTIAL : 0u;
        u.alloc_size = m->alloc;
        u.private_size = (m->nlink > 1u || m->kind == DW_SHARED_KIND_CLONE) ? 0u : m->private_bytes;
    }
    return u;
}

static bool dw_update_is_needed(const DwTree *tree, const DwFileUpdate *u) {
    const uint32_t attrs = dw_tree_node(tree, u->node_id)->attrs;
    const int64_t acquired = (u->birthtime > u->mtime) ? u->birthtime : u->mtime;
    return ((attrs & ~u->flags_clear) | u->flags_set) != attrs || u->alloc_size != dw_tree_subtree_alloc(tree, u->node_id) ||
           u->logical_size != dw_tree_own_logical(tree, u->node_id) ||
           u->private_size != dw_tree_subtree_private(tree, u->node_id) || acquired != dw_tree_acquired_time(tree, u->node_id) ||
           u->mtime != dw_tree_mtime(tree, u->node_id);
}

/* Replace the refs of a share unless they already say the same. */
static bool dw_share_write_refs(DwRescan *r, const DwShare *m, bool *changed) {
    DwCacheSharedRef want[2];
    uint32_t n = 0u;
    memset(want, 0, sizeof(want));
    if (m->nlink > 1u) {
        want[n].key = m->inode;
        want[n].nlink = m->nlink;
        want[n].kind = DW_SHARED_KIND_HARDLINK;
        want[n++].external = m->link_external ? 1u : 0u;
    }
    if (m->kind != 0u) {
        want[n].key = m->clone_id;
        want[n].kind = m->kind;
        want[n++].external = m->clone_external ? 1u : 0u;
    }
    const uint32_t run = (m->ref != UINT32_MAX) ? dw_ref_run(r->rec, m->ref) : 0u;
    bool same = run == n;
    for (uint32_t i = 0u; i < n; i++) {
        want[i].alloc = m->alloc;
        want[i].node_id = m->node;
        same = same && memcmp(&want[i], dw_rec_ref(r->rec, m->ref + i), sizeof(want[i])) == 0;
    }
    if (same) {
        return true;
    }
    *changed = true;
    for (uint32_t i = 0u; i < run; i++) {
        dw_rec_ref(r->rec, m->ref + i)->kind = 0u;
    }
    return n == 0u || dw_cache_recorder_add(r->rec, NULL, NULL, 0u, want, n) == DW_OK;
}

/* ---- All Of Step 3 ---- */

/* Every file with a touched key, in share order. Keys of those files become touched as well. */
static bool dw_find_members(DwRescan *r, DwKeySet *keys, DwShareSet *shares) {
    bool ok = true;
    bool grew = true;
    while (ok && grew) {
        DwRefPass pass;
        memset(&pass, 0, sizeof(pass));
        pass.r = r;
        pass.fn = dw_collect_members;
        pass.keys = keys;
        ok = dw_ref_pass_run(&pass);
        grew = false;
        for (uint32_t w = 0u; w < DW_PARALLEL_MAX && ok; w++) {
            for (uint32_t i = 0u; i < pass.found[w].n && ok; i++) {
                bool added = false;
                ok = dw_keys_add(keys, pass.found[w].v[i], &added);
                grew = grew || added;
            }
        }
        for (uint32_t w = 0u; w < DW_PARALLEL_MAX && ok && !grew; w++) {
            ok = dw_shares_reserve(shares, pass.runs[w].n);
            for (uint32_t i = 0u; i < pass.runs[w].n && ok; i++) {
                const uint32_t ref = pass.runs[w].v[i];
                shares->v[shares->n++] = dw_share_from_tree(r, dw_rec_ref(r->rec, ref)->node_id, ref);
            }
        }
        dw_ref_pass_free(&pass);
    }
    return ok;
}

static bool dw_find_touched(DwRescan *r, DwKeySet *keys) {
    DwRefPass pass;
    memset(&pass, 0, sizeof(pass));
    pass.r = r;
    pass.fn = dw_collect_touched;
    bool ok = dw_ref_pass_run(&pass);
    const bool partial = !r->is_volume_root || atomic_load_explicit(&pass.clones_changed, memory_order_relaxed) != 0u;
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX && ok; w++) {
        bool added = false;
        for (uint32_t i = 0u; i < pass.found[w].n && ok; i++) {
            ok = dw_keys_add(keys, pass.found[w].v[i], &added);
        }
        for (uint32_t i = 0u; i < pass.partial[w].n && ok && partial; i++) {
            ok = dw_keys_add(keys, pass.partial[w].v[i], &added);
        }
    }
    dw_ref_pass_free(&pass);
    return ok;
}

/*
 * A file found on the disk can have refs that no touched key led to, because its sharing
 * changed since. Touch their keys as well. *again tells that the members must be found anew.
 */
static bool dw_touch_known_keys(DwRescan *r, const DwShare *found, uint32_t n, DwKeySet *keys, bool *again) {
    if (n == 0u) {
        return true;
    }
    DwRefPass pass;
    memset(&pass, 0, sizeof(pass));
    uint64_t *bits = (uint64_t *)calloc(dw_bit_words(r->tree->count), sizeof(*bits));
    bool ok = bits != NULL;
    for (uint32_t i = 0u; i < n && ok; i++) {
        dw_bit_set(bits, found[i].node);
    }
    pass.r = r;
    pass.fn = dw_collect_known_nodes;
    pass.bits = bits;
    ok = ok && dw_ref_pass_run(&pass);
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX && ok; w++) {
        for (uint32_t i = 0u; i < pass.found[w].n && ok; i++) {
            const uint32_t ref = (uint32_t)pass.found[w].v[i];
            for (uint32_t k = ref; k < ref + dw_ref_run(r->rec, ref) && ok; k++) {
                bool added = false;
                ok = dw_keys_add(keys, dw_ref_key(dw_rec_ref(r->rec, k)), &added);
                *again = true;
            }
        }
    }
    dw_ref_pass_free(&pass);
    free(bits);
    return ok;
}

/*
 * New clones of a file without clones so far. Its inode is their clone ID, which leads
 * straight to it. The same works for a hard link unless the disk names the new link.
 */
static bool dw_add_originals(DwShareSet *s, DwKeySet *keys, bool *again) {
    DwRescan *r = s->r;
    DwVec64 inodes = { NULL, 0u, 0u };
    DwKeySet seen;
    bool ok = dw_keys_init(&seen, 1024u);
    for (uint32_t i = 0u; i < s->n && ok; i++) {
        const DwShare *m = &s->v[i];
        const bool clone = m->kind == DW_SHARED_KIND_CLONE && keys->saved[dw_keys_slot(keys, dw_clone_key(m->clone_id))] == 0u;
        const bool link = m->nlink > 1u && keys->saved[dw_keys_slot(keys, dw_inode_key(m->inode))] == 0u;
        bool added = false;
        ok = (!clone || dw_keys_add(&seen, m->clone_id, &added)) && (!added || dw_vec64_push(&inodes, m->clone_id));
        added = false;
        ok = ok && (!link || dw_keys_add(&seen, m->inode, &added)) && (!added || dw_vec64_push(&inodes, m->inode));
    }
    dw_keys_free(&seen);
    DwNodeId *nodes = (DwNodeId *)malloc(((size_t)inodes.n + 1u) * sizeof(*nodes));
    DwVec32 members = { NULL, 0u, 0u };
    ok = ok && nodes != NULL;
    for (uint32_t i = 0u; i < s->n && ok && inodes.n > 0u; i++) {
        ok = dw_vec32_push(&members, s->v[i].node);
    }
    if (ok && inodes.n > 0u) {
        DwInodeJob job = { r, inodes.v, nodes };
        dw_platform_parallel_for(inodes.n, dw_find_inode, &job);
        qsort(members.v, members.n, sizeof(*members.v), dw_u32_order);
        ok = dw_shares_reserve(s, inodes.n);
    }
    const uint32_t first = s->n;
    uint32_t asked = 0u;
    for (uint32_t i = 0u; i < inodes.n && ok; i++) {
        if (nodes[i] != DW_NODE_NONE && nodes[i] != 0u && !dw_tree_is_dir(r->tree, nodes[i]) &&
            bsearch(&nodes[i], members.v, members.n, sizeof(*members.v), dw_u32_order) == NULL) {
            s->order[asked] = first + asked;
            s->v[first + asked++] = dw_share_from_tree(r, nodes[i], UINT32_MAX);
        }
    }
    if (ok) {
        dw_ask_disk(s, s->order, asked);
        for (uint32_t i = 0u; i < asked; i++) {
            const DwShare m = s->v[first + i];
            /* An original that was changed since has another clone ID and is no partner any more */
            if (m.live && ((m.kind != 0u && m.clone_id == m.inode) || m.nlink > 1u)) {
                s->v[s->n++] = m;
            }
        }
        ok = dw_touch_known_keys(r, &s->v[first], s->n - first, keys, again);
    }
    free(inodes.v);
    free(nodes);
    free(members.v);
    return ok;
}

/* New files whose partner is still missing. */
static bool dw_add_missing_partners(DwShareSet *s, const DwKeySet *keys, uint64_t *uncertain) {
    DwVec32 partial = { NULL, 0u, 0u };
    bool ok = true;
    for (uint32_t i = 0u; i < s->n && ok; i++) {
        const DwShare *m = &s->v[i];
        if (m->kind == DW_SHARED_KIND_PARTIAL && m->nlink <= 1u && !m->live &&
            keys->saved[dw_keys_slot(keys, dw_clone_key(m->clone_id))] == 0u) {
            ok = dw_vec32_push(&partial, i);
        }
    }
    /* A clone keeps the creation time of its original, which the tree does not have */
    if (ok) {
        dw_ask_disk(s, partial.v, partial.n);
    }
    dw_order_links(s);
    DwWanted *wanted = (DwWanted *)calloc((size_t)partial.n + s->order_n + 1u, sizeof(*wanted));
    uint32_t n = 0u;
    ok = ok && wanted != NULL;
    for (uint32_t i = 0u; i < partial.n && ok; i++) {
        const DwShare *m = &s->v[partial.v[i]];
        if (m->live && m->kind == DW_SHARED_KIND_PARTIAL && m->private_bytes < m->alloc) {
            const DwWanted w = { (uint32_t)m->birthtime, UINT64_MAX, 0u, partial.v[i] };
            wanted[n++] = w;
        }
    }
    for (uint32_t i = 0u, group = 0u; i < s->order_n && ok; i += group) {
        group = dw_link_group(s, i);
        const DwShare *m = &s->v[s->order[i]];
        if (m->nlink > group && keys->saved[dw_keys_slot(keys, dw_inode_key(m->inode))] == 0u) {
            const int64_t time = (m->birthtime > m->mtime) ? m->birthtime : m->mtime;
            const DwWanted w = { (uint32_t)time, m->logical, m->inode, s->order[i] };
            wanted[n++] = w;
        }
    }
    ok = ok && (n == 0u || dw_add_sources(s, wanted, n, uncertain));
    free(wanted);
    free(partial.v);
    return ok;
}

static DwError dw_settle_sharing(DwRescan *r) {
    DwShareSet s;
    DwKeySet keys;
    memset(&s, 0, sizeof(s));
    s.r = r;
    bool ok = dw_keys_init(&keys, 4096u) && dw_find_touched(r, &keys);
    if (ok && keys.used == 0u) {
        dw_keys_free(&keys);
        return DW_OK;
    }
    for (bool again = true; ok && again;) {
        again = false;
        s.n = 0u;
        ok = dw_find_members(r, &keys, &s) && dw_add_originals(&s, &keys, &again);
    }
    ok = ok && dw_add_missing_partners(&s, &keys, &r->stamp.uncertain_bytes) && dw_settle_links(&s) && dw_settle_clones(&s);

    DwFileUpdate *updates = (DwFileUpdate *)malloc(((size_t)s.n + 1u) * sizeof(*updates));
    uint32_t n = 0u;
    bool changed = false;
    ok = ok && updates != NULL;
    for (uint32_t i = 0u; i < s.n && ok; i++) {
        updates[n] = dw_share_update(r->tree, &s.v[i]);
        n += dw_update_is_needed(r->tree, &updates[n]) ? 1u : 0u;
        ok = dw_share_write_refs(r, &s.v[i], &changed);
    }
    DwError err = ok ? dw_tree_update_files(r->tree, updates, n) : DW_ERR_OOM;
    r->stamp.unchanged = r->stamp.unchanged && n == 0u && !changed;
    free(updates);
    free(s.v);
    free(s.order);
    dw_keys_free(&keys);
    return err;
}

/* ============================================================================
 * Step 4: Closing The Gaps
 * ============================================================================ */

static void dw_move_dir_file_id(void *ctx, uint32_t from, uint32_t to) {
    DwScanCacheRecorder *rec = (DwScanCacheRecorder *)ctx;
    *dw_rec_ino(rec, to) = *dw_rec_ino(rec, from);
}

static DwError dw_close_gaps(DwRescan *r) {
    const uint32_t count = r->tree->count;
    uint32_t *rank = (uint32_t *)malloc(dw_bit_words(count) * sizeof(*rank));
    if (rank == NULL) {
        return DW_ERR_OOM;
    }
    DwError err = DW_OK;
    const bool gaps = dw_live_rank_build(r->dead, count, rank) < count;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < r->rec->ref_count; i++) {
        DwCacheSharedRef ref = *dw_rec_ref(r->rec, i);
        if (ref.kind == 0u || dw_bit_get(r->dead, ref.node_id)) {
            continue;
        }
        ref.node_id = gaps ? dw_live_rank(r->dead, rank, ref.node_id) : ref.node_id;
        *dw_rec_ref(r->rec, n++) = ref;
    }
    r->rec->ref_count = n;
    if (gaps) {
        err = dw_tree_compact(r->tree, r->dead, rank, dw_move_dir_file_id, r->rec);
    }
    free(rank);

    /* Names of removed files stay behind in the store */
    if (err == DW_OK && dw_tree_name_bytes(r->tree) >
                            r->stamp.base_name_bytes + r->stamp.base_name_bytes / 4u + (uint64_t)4u * DW_NAME_BLOCK_LEN) {
        err = dw_tree_compact_names(r->tree);
        r->stamp.base_name_bytes = dw_tree_name_bytes(r->tree);
    }
    if (err == DW_OK) {
        dw_tree_link_children(r->tree);
    }
    return err;
}

/* ============================================================================
 * Finish
 * ============================================================================ */

typedef struct DwTotalsJob {
    const DwTree *tree;
    const DwScanCacheRecorder *rec;
    DwSharingTotals part[DW_PARALLEL_MAX];
    uint64_t private_bytes[DW_PARALLEL_MAX];
} DwTotalsJob;

static void dw_total_nodes(void *ctx, uint32_t block, uint32_t worker) {
    DwTotalsJob *job = (DwTotalsJob *)ctx;
    const uint32_t end = dw_node_block_fill(job->tree->count, block);
    DwSharingTotals t = job->part[worker];
    uint64_t private_bytes = 0u;
    for (uint32_t i = 0u; i < end; i++) {
        const DwNode *n = &job->tree->node_blocks[block][i];
        const bool dir = (n->attrs & DW_FLAG_DIR) != 0u;
        t.files += dir ? 0u : 1u;
        t.dirs += dir ? 1u : 0u;
        t.hardlinks_deduped += ((n->attrs & DW_FLAG_HARDLINK_DUP) != 0u) ? 1u : 0u;
        t.clones_deduped += ((n->attrs & DW_FLAG_CLONE_SHARED) != 0u) ? 1u : 0u;
        t.dataless += ((n->attrs & DW_FLAG_DATALESS) != 0u) ? 1u : 0u;
        t.denied_dirs += ((n->attrs & DW_FLAG_EPERM_SKIPPED) != 0u) ? 1u : 0u;
        private_bytes += (!dir && (n->attrs & DW_ATTR_PRIVATE_ALL) != 0u && n->alloc_or_dir != DW_WIDE_U32) ? n->alloc_or_dir : 0u;
    }
    job->part[worker] = t;
    job->private_bytes[worker] += private_bytes;
}

static void dw_total_refs(void *ctx, uint32_t block, uint32_t worker) {
    DwTotalsJob *job = (DwTotalsJob *)ctx;
    const uint32_t left = job->rec->ref_count - (block << DW_REC_REF_SHIFT);
    for (uint32_t i = 0u; i < ((left < DW_REC_REF_LEN) ? left : DW_REC_REF_LEN); i++) {
        const DwCacheSharedRef *ref = &job->rec->ref_blocks[block][i];
        const uint32_t flags = dw_tree_flags(job->tree, ref->node_id);
        if (ref->kind == DW_SHARED_KIND_HARDLINK && (flags & DW_FLAG_HARDLINK_DUP) != 0u) {
            job->part[worker].hardlink_saved_bytes += ref->alloc;
        } else if (ref->kind == DW_SHARED_KIND_CLONE && (flags & DW_FLAG_CLONE_SHARED) != 0u) {
            job->part[worker].clone_saved_bytes += ref->alloc;
        }
    }
}

static uint64_t dw_sum_totals(const DwTree *tree, const DwScanCacheRecorder *rec, DwSharingTotals *out) {
    DwTotalsJob job;
    memset(&job, 0, sizeof(job));
    job.tree = tree;
    job.rec = rec;
    dw_platform_parallel_for(dw_node_blocks(tree->count), dw_total_nodes, &job);
    dw_platform_parallel_for((uint32_t)(((uint64_t)rec->ref_count + DW_REC_REF_LEN - 1u) >> DW_REC_REF_SHIFT), dw_total_refs, &job);
    memset(out, 0, sizeof(*out));
    uint64_t private_bytes = 0u;
    for (uint32_t w = 0u; w < DW_PARALLEL_MAX; w++) {
        const DwSharingTotals *t = &job.part[w];
        out->files += t->files;
        out->dirs += t->dirs;
        out->hardlinks_deduped += t->hardlinks_deduped;
        out->clones_deduped += t->clones_deduped;
        out->hardlink_saved_bytes += t->hardlink_saved_bytes;
        out->clone_saved_bytes += t->clone_saved_bytes;
        out->dataless += t->dataless;
        out->denied_dirs += t->denied_dirs;
        private_bytes += job.private_bytes[w];
    }
    for (uint32_t i = 0u; i < tree->side[DW_SIDE_PRIVATE].count; i++) {
        private_bytes += tree->side[DW_SIDE_PRIVATE].values[i];
    }
    return private_bytes;
}

void dw_rescan_totals(const DwTree *tree, DwScanCacheRecorder *rec, DwSharingTotals *out) {
    (void)dw_sum_totals(tree, rec, out);
}

static DwError dw_rescan_merge(DwRescan *r) {
    DwVec32 stack = { NULL, 0u, 0u };
    free(r->dead);
    r->dead = (uint64_t *)calloc(dw_bit_words(r->tree->count), sizeof(*r->dead));
    bool ok = r->dead != NULL;
    for (uint32_t i = 0u; i < r->relist_count && ok; i++) {
        ok = dw_apply_listing(r, &r->relists[i], &stack);
        r->stamp.unchanged = r->stamp.unchanged &&
                             dw_tree_node(r->tree, r->relists[i].dir)->attrs == r->relists[i].attrs_before;
    }
    free(stack.v);
    if (!ok || !dw_keep_unchanged(r)) {
        return DW_ERR_OOM;
    }
    /* Exactly the old nodes are left when nothing changed */
    for (uint32_t i = 0u; i < r->tree->count && r->stamp.unchanged; i++) {
        if ((i & 63u) == 0u && i + 64u <= r->old_count && r->dead[i >> 6] == 0u) {
            i += 63u;
            continue;
        }
        r->stamp.unchanged = dw_bit_get(r->dead, i) == (i >= r->old_count);
    }
    DwError err = dw_settle_sharing(r);
    return (err == DW_OK) ? dw_close_gaps(r) : err;
}

DwError dw_rescan_finish(DwRescan *rescan, bool meta_changed, const DW_ATOMIC_U32 *cancel_requested) {
    if (dw_cache_recorder_has_failed(rescan->rec) ||
        !dw_scan_cache_root_matches(rescan->physical_root, rescan->root_dev, rescan->root_file_id)) {
        return DW_ERR_BUSY;
    }
    rescan->stamp.unchanged = rescan->stamp.unchanged && !meta_changed;
    rescan->stamp.generation++;
    /*
     * Writing hundreds of megabytes takes longer than listing a few folders twice. Not for
     * long though: the older the saved scan, the more events the next rescan must read.
     */
    const int64_t age = (int64_t)time(NULL) - rescan->saved_at;
    rescan->stamp.keep_saved = rescan->relist_count < rescan->old_dirs / DW_SAVE_PART && age >= 0 && age < 900;
    dw_tree_lock(rescan->tree);
    DwError err = dw_rescan_merge(rescan);
    dw_tree_unlock(rescan->tree);
    if (err != DW_OK) {
        return dw_cache_recorder_has_failed(rescan->rec) ? DW_ERR_BUSY : err;
    }
    if (dw_is_cancelled(cancel_requested)) {
        return DW_ERR_CANCELLED;
    }
    if (rescan->stamp.uncertain_bytes > 0u) {
        DwSharingTotals totals;
        const uint64_t private_bytes = dw_sum_totals(rescan->tree, rescan->rec, &totals);
        if (rescan->stamp.uncertain_bytes > private_bytes / DW_UNCERTAIN_PART) {
            return DW_ERR_BUSY;
        }
    }
    return DW_OK;
}

#else

typedef int dw_rescan_unused_tu;

#endif /* defined(__APPLE__) */
