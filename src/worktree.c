#if defined(__APPLE__)
#  ifndef _DARWIN_C_SOURCE
#    define _DARWIN_C_SOURCE
#  endif
#elif !defined(_WIN32)
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

#include "dw_worktree.h"
#include "dw_classifier.h"

#include "dw_platform.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#  include <direct.h>
#  include <io.h>
#  include <sys/stat.h>
#  include <windows.h>
#else
#  include <dirent.h>
#  include <fcntl.h>
#  include <pthread.h>
#  include <stdatomic.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

/* ============================================================================
 * Internal Constants and Limits
 * ============================================================================
 */

#define DW_WT_EXEC_MAX_LIST     (1024u * 1024u)
#define DW_WT_EXEC_MAX_STATUS   (4u * 1024u * 1024u)
#define DW_WT_EXEC_MAX_CHERRY   (1024u * 1024u)
#define DW_WT_EXEC_MAX_SMALL    (64u * 1024u)

#define DW_WT_WALK_MAX_DEPTH    64u
#define DW_WT_WALK_MAX_ENTRIES  250000u
#define DW_WT_SECRET_MAX_DEPTH  8u
#define DW_WT_SECRET_MAX_FILES  4096u
#define DW_WT_AGENT_SCAN_DEPTH  3u
#define DW_WT_MAX_BASE_REFS     8u
#define DW_WT_MAX_WORKERS       12u
#define DW_WT_CHERRY_MIN_BYTES  (1024ULL * 1024ULL)

static bool dw_wt_is_cancelled(DW_ATOMIC_I32 *cancel_flag) {
    if (cancel_flag == NULL) {
        return false;
    }
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    return (*cancel_flag != 0);
#else
    return atomic_load_explicit(cancel_flag, memory_order_relaxed) != 0;
#endif
}

static void dw_wt_progress_set_u32(DW_ATOMIC_U32 *counter, uint32_t value) {
    if (counter == NULL) {
        return;
    }
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    *counter = value;
#else
    atomic_store_explicit(counter, value, memory_order_relaxed);
#endif
}

static void dw_wt_progress_inc_u32(DW_ATOMIC_U32 *counter) {
    if (counter == NULL) {
        return;
    }
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    (*counter)++;
#else
    (void)atomic_fetch_add_explicit(counter, 1u, memory_order_relaxed);
#endif
}

typedef enum DwFsKind {
    DW_FS_MISSING = 0,
    DW_FS_FILE    = 1,
    DW_FS_DIR     = 2,
    DW_FS_SYMLINK = 3,
    DW_FS_OTHER   = 4
} DwFsKind;

typedef enum DwDotGitKind {
    DW_DOTGIT_NONE             = 0,
    DW_DOTGIT_REPO_DIR         = 1,
    DW_DOTGIT_LINKED_WORKTREE  = 2,
    DW_DOTGIT_ORPHAN_WORKTREE  = 3,
    DW_DOTGIT_SUBMODULE        = 4,
    DW_DOTGIT_SEPARATE_GIT_DIR = 5
} DwDotGitKind;

typedef struct DwPathSet {
    char **items;
    uint32_t count;
    uint32_t capacity;
    /* Open-addressing hash index storing (item_idx + 1), 0 = empty. */
    uint32_t *slots;
    uint32_t slot_cap;
} DwPathSet;

typedef struct DwInoKey {
    uint64_t dev;
    uint64_t ino;
} DwInoKey;

typedef struct DwInoSet {
    DwInoKey *slots;
    uint8_t *used;
    uint32_t count;
    uint32_t cap;
} DwInoSet;

typedef struct DwPorcelainEntry {
    char path[DW_PATH_MAX];
    char head_sha[64];
    char branch_ref[256]; /* Full ref e.g. refs/heads/main, or empty */
    char branch_display[256];
    char lock_reason[128];
    char prunable_reason[128];
    bool is_main;
    bool is_bare;
    bool is_detached;
    bool is_locked;
    bool is_prunable;
} DwPorcelainEntry;

typedef struct DwPorcelainList {
    DwPorcelainEntry *entries;
    uint32_t count;
    uint32_t capacity;
} DwPorcelainList;

typedef struct DwBaseRefList {
    char refs[DW_WT_MAX_BASE_REFS][256];
    char shas[DW_WT_MAX_BASE_REFS][64];
    uint32_t count;
} DwBaseRefList;

typedef struct DwWorktreeMetrics {
    uint64_t total_bytes;
    uint64_t build_artifacts_bytes;
    int64_t last_modified_epoch;
} DwWorktreeMetrics;

typedef struct DwDirFrame {
    char *path;
    uint32_t depth;
    bool in_artifact;
} DwDirFrame;

/* ============================================================================
 * String and Path Helpers
 * ============================================================================
 */

static void dw_copy_str(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1u;
    }
    if (len > 0u) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static void dw_set_msg(char *out_buf, size_t out_cap, const char *fmt, ...) {
    if (out_buf == NULL || out_cap == 0u) {
        return;
    }
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(out_buf, out_cap, fmt, args);
    va_end(args);
    if (written < 0 || (size_t)written >= out_cap) {
        out_buf[0] = '\0';
    }
}

static void dw_append_reason(char *buf, size_t cap, const char *part) {
    if (buf == NULL || cap == 0u || part == NULL || part[0] == '\0') {
        return;
    }
    size_t cur = strlen(buf);
    if (cur >= cap - 1u) {
        return;
    }
    if (cur > 0u) {
        const char *sep = "; ";
        size_t sep_len = 2u;
        if (cur + sep_len >= cap) {
            return;
        }
        memcpy(buf + cur, sep, sep_len);
        cur += sep_len;
        buf[cur] = '\0';
    }
    size_t part_len = strlen(part);
    size_t avail = cap - 1u - cur;
    if (part_len > avail) {
        part_len = avail;
    }
    memcpy(buf + cur, part, part_len);
    buf[cur + part_len] = '\0';
}

static char dw_ascii_lower(char c) {
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

static bool dw_str_starts_with(const char *s, const char *prefix) {
    if (s == NULL || prefix == NULL) {
        return false;
    }
    size_t plen = strlen(prefix);
    return strncmp(s, prefix, plen) == 0;
}

static bool dw_str_contains_ci(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    size_t hlen = strlen(haystack);
    if (nlen > hlen) {
        return false;
    }
    for (size_t idx = 0u; idx + nlen <= hlen; idx++) {
        size_t k = 0u;
        while (k < nlen &&
               dw_ascii_lower(haystack[idx + k]) == dw_ascii_lower(needle[k])) {
            k++;
        }
        if (k == nlen) {
            return true;
        }
    }
    return false;
}

static bool dw_is_sep(char c) {
#if defined(_WIN32)
    return (c == '/' || c == '\\');
#else
    return (c == '/');
#endif
}

static bool dw_is_abs_path(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
#if defined(_WIN32)
    if ((isalpha((unsigned char)path[0]) && path[1] == ':' && dw_is_sep(path[2])) ||
        (dw_is_sep(path[0]) && dw_is_sep(path[1]))) {
        return true;
    }
    return false;
#else
    return path[0] == '/';
#endif
}

static bool dw_is_root_path(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
#if defined(_WIN32)
    if (isalpha((unsigned char)path[0]) && path[1] == ':' &&
        (path[2] == '\0' || (dw_is_sep(path[2]) && path[3] == '\0'))) {
        return true;
    }
    return (dw_is_sep(path[0]) && path[1] == '\0');
#else
    return (path[0] == '/' && path[1] == '\0');
#endif
}

static const char *dw_path_basename_ptr(const char *path) {
    if (path == NULL) {
        return "";
    }
    const char *last = path;
    for (const char *p = path; *p != '\0'; p++) {
        if (dw_is_sep(*p) && p[1] != '\0') {
            last = p + 1;
        }
    }
    return last;
}

static bool dw_path_dirname(const char *path, char *out, size_t cap) {
    if (path == NULL || out == NULL || cap == 0u || path[0] == '\0') {
        return false;
    }
    size_t len = strlen(path);
    while (len > 1u && dw_is_sep(path[len - 1u])) {
        len--;
    }
    size_t cut = len;
    while (cut > 0u && !dw_is_sep(path[cut - 1u])) {
        cut--;
    }
    if (cut == 0u) {
        return false;
    }
    while (cut > 1u && dw_is_sep(path[cut - 1u])) {
        cut--;
    }
    if (cut >= cap) {
        return false;
    }
    memcpy(out, path, cut);
    out[cut] = '\0';
    return true;
}

static bool dw_join_path(char *out, size_t cap, const char *base, const char *rel) {
    if (out == NULL || cap == 0u || base == NULL || rel == NULL) {
        return false;
    }
    size_t blen = strlen(base);
    while (blen > 1u && dw_is_sep(base[blen - 1u])) {
        blen--;
    }
    while (*rel != '\0' && dw_is_sep(*rel)) {
        rel++;
    }
    size_t rlen = strlen(rel);
    bool base_ends_sep = (blen > 0u && dw_is_sep(base[blen - 1u]));
    size_t need = blen + (base_ends_sep || blen == 0u || rlen == 0u ? 0u : 1u) + rlen + 1u;
    if (need > cap) {
        return false;
    }
    size_t pos = 0u;
    if (blen > 0u) {
        memcpy(out, base, blen);
        pos = blen;
    }
    if (pos > 0u && !base_ends_sep && rlen > 0u) {
        out[pos++] = '/';
    }
    if (rlen > 0u) {
        memcpy(out + pos, rel, rlen);
        pos += rlen;
    }
    out[pos] = '\0';
    return true;
}

/* Lexical normalization collapsing redundant separators, '.', and '..'. */
static bool dw_normalize_lexical(const char *path, char *out, size_t cap) {
    if (path == NULL || out == NULL || cap < 2u || path[0] == '\0') {
        return false;
    }
    char work[DW_PATH_MAX];
    dw_copy_str(work, sizeof(work), path);

#if defined(_WIN32)
    for (size_t idx = 0u; work[idx] != '\0'; idx++) {
        if (work[idx] == '\\') {
            work[idx] = '/';
        }
    }
#endif

    const char *segs[512];
    size_t seg_lens[512];
    size_t seg_count = 0u;

    bool is_abs = false;
    char drive_prefix[4] = {0};
    const char *cur = work;

#if defined(_WIN32)
    if (isalpha((unsigned char)cur[0]) && cur[1] == ':') {
        drive_prefix[0] = cur[0];
        drive_prefix[1] = ':';
        drive_prefix[2] = '\0';
        cur += 2;
        if (*cur == '/') {
            is_abs = true;
            cur++;
        }
    } else if (*cur == '/') {
        is_abs = true;
        cur++;
    }
#else
    if (*cur == '/') {
        is_abs = true;
        cur++;
    }
#endif

    while (*cur != '\0') {
        while (*cur == '/') {
            cur++;
        }
        if (*cur == '\0') {
            break;
        }
        const char *start = cur;
        while (*cur != '\0' && *cur != '/') {
            cur++;
        }
        size_t slen = (size_t)(cur - start);
        if (slen == 1u && start[0] == '.') {
            continue;
        }
        if (slen == 2u && start[0] == '.' && start[1] == '.') {
            if (seg_count > 0u &&
                !(seg_lens[seg_count - 1u] == 2u &&
                  segs[seg_count - 1u][0] == '.' &&
                  segs[seg_count - 1u][1] == '.')) {
                seg_count--;
            } else if (!is_abs && seg_count < 512u) {
                segs[seg_count] = start;
                seg_lens[seg_count] = slen;
                seg_count++;
            }
            continue;
        }
        if (seg_count >= 512u) {
            return false;
        }
        segs[seg_count] = start;
        seg_lens[seg_count] = slen;
        seg_count++;
    }

    size_t pos = 0u;
    if (drive_prefix[0] != '\0') {
        if (pos + 2u >= cap) {
            return false;
        }
        out[pos++] = drive_prefix[0];
        out[pos++] = drive_prefix[1];
    }
    if (is_abs) {
        if (pos + 1u >= cap) {
            return false;
        }
        out[pos++] = '/';
    }
    for (size_t idx = 0u; idx < seg_count; idx++) {
        if (idx > 0u) {
            if (pos + 1u >= cap) {
                return false;
            }
            out[pos++] = '/';
        }
        if (pos + seg_lens[idx] >= cap) {
            return false;
        }
        memcpy(out + pos, segs[idx], seg_lens[idx]);
        pos += seg_lens[idx];
    }
    if (pos == 0u) {
        out[pos++] = '.';
    }
    out[pos] = '\0';
    return true;
}

/*
 * Canonicalize path via realpath/_fullpath when existing; if the leaf does not
 * exist (e.g. a prunable worktree), canonicalize the deepest existing ancestor
 * and re-attach the remaining lexical suffix.
 */
static bool dw_normalize_path(const char *path, char *out, size_t cap) {
    if (path == NULL || out == NULL || cap < 2u || path[0] == '\0') {
        return false;
    }

    if (strlen(path) >= DW_PATH_MAX) {
        return false;
    }
    if (dw_platform_canonical_path(path, out, cap) == DW_OK) {
        return true;
    }
    char lex[DW_PATH_MAX];
    if (!dw_normalize_lexical(path, lex, sizeof(lex))) {
        dw_copy_str(out, cap, path);
        return false;
    }

#if defined(_WIN32)
    char resolved[DW_PATH_MAX];
    if (_fullpath(resolved, lex, sizeof(resolved)) != NULL) {
        return dw_normalize_lexical(resolved, out, cap);
    }
    dw_copy_str(out, cap, lex);
    return true;
#else
    char resolved[PATH_MAX];
    if (realpath(lex, resolved) != NULL) {
        dw_copy_str(out, cap, resolved);
        size_t rlen = strlen(out);
        while (rlen > 1u && out[rlen - 1u] == '/') {
            out[--rlen] = '\0';
        }
        return true;
    }

    /* Walk up until an existing ancestor can be canonicalized. */
    char prefix[DW_PATH_MAX];
    dw_copy_str(prefix, sizeof(prefix), lex);
    for (;;) {
        char parent[DW_PATH_MAX];
        if (!dw_path_dirname(prefix, parent, sizeof(parent))) {
            break;
        }
        if (strcmp(parent, prefix) == 0) {
            break;
        }
        if (realpath(parent, resolved) != NULL) {
            size_t plen = strlen(parent);
            const char *suffix = lex + plen;
            while (*suffix == '/') {
                suffix++;
            }
            if (suffix[0] == '\0') {
                dw_copy_str(out, cap, resolved);
                return true;
            }
            char joined[DW_PATH_MAX];
            if (dw_join_path(joined, sizeof(joined), resolved, suffix)) {
                return dw_normalize_lexical(joined, out, cap);
            }
            break;
        }
        dw_copy_str(prefix, sizeof(prefix), parent);
    }

    dw_copy_str(out, cap, lex);
    return true;
#endif
}

static size_t dw_trimmed_path_len(const char *path) {
    if (path == NULL) {
        return 0u;
    }
    size_t len = strlen(path);
    while (len > 1u && dw_is_sep(path[len - 1u])) {
        len--;
    }
    return len;
}

static const char *dw_rel_subpath_ptr(const char *base,
                                      size_t base_trimmed_len,
                                      const char *child) {
    if (base == NULL || child == NULL || base_trimmed_len == 0u) {
        return "";
    }
    size_t clen = strlen(child);
    if (clen <= base_trimmed_len || strncmp(child, base, base_trimmed_len) != 0) {
        return "";
    }
    const char *rel = child + base_trimmed_len;
    if (!dw_is_root_path(base)) {
        if (!dw_is_sep(*rel)) {
            return "";
        }
    }
    while (*rel != '\0' && dw_is_sep(*rel)) {
        rel++;
    }
    return rel;
}

static bool dw_path_is_strict_subpath(const char *parent, const char *child) {
    if (parent == NULL || child == NULL || parent[0] == '\0' || child[0] == '\0') {
        return false;
    }
    size_t plen = strlen(parent);
    size_t clen = strlen(child);
    if (dw_is_root_path(parent)) {
        return (clen > plen && strncmp(child, parent, plen) == 0);
    }
    if (clen <= plen) {
        return false;
    }
    if (strncmp(child, parent, plen) != 0) {
        return false;
    }
    return dw_is_sep(child[plen]);
}

static bool dw_get_home_dir(char *out, size_t cap) {
    if (out == NULL || cap == 0u) {
        return false;
    }
    const char *home = getenv("HOME");
#if defined(_WIN32)
    if (home == NULL || home[0] == '\0') {
        home = getenv("USERPROFILE");
    }
#endif
    if (home == NULL || home[0] == '\0') {
        out[0] = '\0';
        return false;
    }
    return dw_normalize_path(home, out, cap);
}

static bool dw_is_unsafe_target_path(const char *path) {
    if (path == NULL || path[0] == '\0' || !dw_is_abs_path(path)) {
        return true;
    }
    char norm[DW_PATH_MAX];
    if (!dw_normalize_path(path, norm, sizeof(norm))) {
        return true;
    }
    if (dw_is_root_path(norm) || strcmp(norm, "/System/Volumes/Data") == 0) {
        return true;
    }
    char home[DW_PATH_MAX];
    if (dw_get_home_dir(home, sizeof(home)) && strcmp(norm, home) == 0) {
        return true;
    }
    return false;
}

/* ============================================================================
 * Hash Sets (Path Deduplication and Hardlink Inode Deduplication)
 * ============================================================================
 */

static uint64_t dw_fnv1a_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s != '\0') {
        h ^= (uint64_t)(unsigned char)(*s);
        h *= 1099511628211ULL;
        s++;
    }
    return h;
}

static void dw_path_set_init(DwPathSet *set) {
    memset(set, 0, sizeof(*set));
}

static void dw_path_set_destroy(DwPathSet *set) {
    if (set == NULL) {
        return;
    }
    for (uint32_t idx = 0u; idx < set->count; idx++) {
        free(set->items[idx]);
    }
    free(set->items);
    free(set->slots);
    memset(set, 0, sizeof(*set));
}

static bool dw_path_set_rehash(DwPathSet *set, uint32_t new_slot_cap) {
    uint32_t *new_slots = (uint32_t *)calloc(new_slot_cap, sizeof(uint32_t));
    if (new_slots == NULL) {
        return false;
    }
    uint32_t mask = new_slot_cap - 1u;
    for (uint32_t idx = 0u; idx < set->count; idx++) {
        uint64_t h = dw_fnv1a_str(set->items[idx]);
        uint32_t pos = (uint32_t)h & mask;
        while (new_slots[pos] != 0u) {
            pos = (pos + 1u) & mask;
        }
        new_slots[pos] = idx + 1u;
    }
    free(set->slots);
    set->slots = new_slots;
    set->slot_cap = new_slot_cap;
    return true;
}

static bool dw_path_set_contains(const DwPathSet *set, const char *path) {
    if (set == NULL || path == NULL || set->slot_cap == 0u || set->count == 0u) {
        return false;
    }
    uint32_t mask = set->slot_cap - 1u;
    uint32_t pos = (uint32_t)dw_fnv1a_str(path) & mask;
    while (set->slots[pos] != 0u) {
        uint32_t item_idx = set->slots[pos] - 1u;
        if (strcmp(set->items[item_idx], path) == 0) {
            return true;
        }
        pos = (pos + 1u) & mask;
    }
    return false;
}

static DwError dw_path_set_add(DwPathSet *set, const char *path, bool *out_inserted) {
    if (out_inserted != NULL) {
        *out_inserted = false;
    }
    if (set == NULL || path == NULL || path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }
    if (dw_path_set_contains(set, path)) {
        return DW_OK;
    }
    if (set->slot_cap == 0u || (set->count + 1u) * 2u >= set->slot_cap) {
        uint32_t next_slots = (set->slot_cap == 0u) ? 64u : (set->slot_cap * 2u);
        if (!dw_path_set_rehash(set, next_slots)) {
            return DW_ERR_OOM;
        }
    }
    if (set->count >= set->capacity) {
        uint32_t next_cap = (set->capacity == 0u) ? 32u : (set->capacity * 2u);
        char **grown = (char **)realloc(set->items, (size_t)next_cap * sizeof(char *));
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        set->items = grown;
        set->capacity = next_cap;
    }
    size_t len = strlen(path);
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return DW_ERR_OOM;
    }
    memcpy(copy, path, len + 1u);

    uint32_t item_idx = set->count++;
    set->items[item_idx] = copy;

    uint32_t mask = set->slot_cap - 1u;
    uint32_t pos = (uint32_t)dw_fnv1a_str(copy) & mask;
    while (set->slots[pos] != 0u) {
        pos = (pos + 1u) & mask;
    }
    set->slots[pos] = item_idx + 1u;
    if (out_inserted != NULL) {
        *out_inserted = true;
    }
    return DW_OK;
}

static void dw_ino_set_destroy(DwInoSet *set) {
    if (set == NULL) {
        return;
    }
    free(set->slots);
    free(set->used);
    memset(set, 0, sizeof(*set));
}

#if !defined(_WIN32)
static bool dw_ino_set_insert(DwInoSet *set, uint64_t dev, uint64_t ino) {
    if (set->cap == 0u || (set->count + 1u) * 2u >= set->cap) {
        uint32_t new_cap = (set->cap == 0u) ? 256u : (set->cap * 2u);
        DwInoKey *new_slots = (DwInoKey *)calloc(new_cap, sizeof(DwInoKey));
        uint8_t *new_used = (uint8_t *)calloc(new_cap, sizeof(uint8_t));
        if (new_slots == NULL || new_used == NULL) {
            free(new_slots);
            free(new_used);
            return true; /* Fail safe: count file rather than crash */
        }
        uint32_t mask = new_cap - 1u;
        for (uint32_t idx = 0u; idx < set->cap; idx++) {
            if (set->used[idx] != 0u) {
                uint64_t h = (set->slots[idx].dev * 11400714819323198485ULL) ^
                             (set->slots[idx].ino * 14029467366897019727ULL);
                uint32_t pos = (uint32_t)(h ^ (h >> 32)) & mask;
                while (new_used[pos] != 0u) {
                    pos = (pos + 1u) & mask;
                }
                new_slots[pos] = set->slots[idx];
                new_used[pos] = 1u;
            }
        }
        free(set->slots);
        free(set->used);
        set->slots = new_slots;
        set->used = new_used;
        set->cap = new_cap;
    }

    uint32_t mask = set->cap - 1u;
    uint64_t h = (dev * 11400714819323198485ULL) ^ (ino * 14029467366897019727ULL);
    uint32_t pos = (uint32_t)(h ^ (h >> 32)) & mask;
    while (set->used[pos] != 0u) {
        if (set->slots[pos].dev == dev && set->slots[pos].ino == ino) {
            return false;
        }
        pos = (pos + 1u) & mask;
    }
    set->slots[pos].dev = dev;
    set->slots[pos].ino = ino;
    set->used[pos] = 1u;
    set->count++;
    return true;
}

#endif

/* ============================================================================
 * Cross-Platform Filesystem Helpers
 * ============================================================================
 */

static DwFsKind dw_fs_lstat_detail(const char *path,
                                   uint64_t *out_bytes,
                                   int64_t *out_mtime,
                                   bool *out_dataless,
                                   bool *out_multi_link,
                                   uint64_t *out_dev,
                                   uint64_t *out_ino) {
    if (out_bytes != NULL) {
        *out_bytes = 0u;
    }
    if (out_mtime != NULL) {
        *out_mtime = 0;
    }
    if (out_dataless != NULL) {
        *out_dataless = false;
    }
    if (out_multi_link != NULL) {
        *out_multi_link = false;
    }
    if (out_dev != NULL) {
        *out_dev = 0u;
    }
    if (out_ino != NULL) {
        *out_ino = 0u;
    }
    if (path == NULL || path[0] == '\0') {
        return DW_FS_MISSING;
    }

#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fad)) {
        return DW_FS_MISSING;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        return DW_FS_SYMLINK;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_OFFLINE) != 0u) {
        if (out_dataless != NULL) {
            *out_dataless = true;
        }
    }
    if (out_mtime != NULL) {
        ULARGE_INTEGER ull;
        ull.LowPart = fad.ftLastWriteTime.dwLowDateTime;
        ull.HighPart = fad.ftLastWriteTime.dwHighDateTime;
        if (ull.QuadPart > 116444736000000000ULL) {
            *out_mtime = (int64_t)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL);
        }
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        return DW_FS_DIR;
    }
    if (out_bytes != NULL) {
        ULARGE_INTEGER fsz;
        fsz.LowPart = fad.nFileSizeLow;
        fsz.HighPart = fad.nFileSizeHigh;
        *out_bytes = ((fad.dwFileAttributes & FILE_ATTRIBUTE_OFFLINE) != 0u)
                         ? 0u
                         : (uint64_t)fsz.QuadPart;
    }
    return DW_FS_FILE;
#else
    struct stat sb;
    if (lstat(path, &sb) != 0) {
        return DW_FS_MISSING;
    }
    bool dataless = false;
#  if defined(SF_DATALESS)
    if ((sb.st_flags & SF_DATALESS) != 0u) {
        dataless = true;
    }
#  endif
    if (out_dataless != NULL) {
        *out_dataless = dataless;
    }
    if (out_mtime != NULL) {
        *out_mtime = (int64_t)sb.st_mtime;
    }
    if (out_multi_link != NULL) {
        *out_multi_link = (sb.st_nlink > 1u);
    }
    if (out_dev != NULL) {
        *out_dev = (uint64_t)sb.st_dev;
    }
    if (out_ino != NULL) {
        *out_ino = (uint64_t)sb.st_ino;
    }
    if (S_ISLNK(sb.st_mode)) {
        return DW_FS_SYMLINK;
    }
    if (S_ISDIR(sb.st_mode)) {
        return DW_FS_DIR;
    }
    if (S_ISREG(sb.st_mode)) {
        if (out_bytes != NULL) {
            if (dataless) {
                *out_bytes = 0u;
            } else if (sb.st_blocks > 0) {
                *out_bytes = (uint64_t)sb.st_blocks * 512ULL;
            } else {
                *out_bytes = 0u;
            }
        }
        return DW_FS_FILE;
    }
    return DW_FS_OTHER;
#endif
}

static bool dw_fs_exists_dir(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
#if defined(_WIN32)
    DWORD attrs = GetFileAttributesA(path);
    return (attrs != INVALID_FILE_ATTRIBUTES) &&
           ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u);
#else
    struct stat sb;
    return (stat(path, &sb) == 0 && S_ISDIR(sb.st_mode));
#endif
}

static bool dw_fs_exists_file(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
#if defined(_WIN32)
    DWORD attrs = GetFileAttributesA(path);
    return (attrs != INVALID_FILE_ATTRIBUTES) &&
           ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u);
#else
    struct stat sb;
    return (stat(path, &sb) == 0 && S_ISREG(sb.st_mode));
#endif
}

static bool dw_fs_dir_has_entries(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }
#if defined(_WIN32)
    char pattern[DW_PATH_MAX];
    if (!dw_join_path(pattern, sizeof(pattern), path, "*")) {
        return false;
    }
    WIN32_FIND_DATAA ffd;
    HANDLE hfind = FindFirstFileA(pattern, &ffd);
    if (hfind == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool found = false;
    do {
        if (strcmp(ffd.cFileName, ".") != 0 && strcmp(ffd.cFileName, "..") != 0) {
            found = true;
            break;
        }
    } while (FindNextFileA(hfind, &ffd));
    FindClose(hfind);
    return found;
#else
    DIR *dp = opendir(path);
    if (dp == NULL) {
        return false;
    }
    bool found = false;
    struct dirent *de = NULL;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
            found = true;
            break;
        }
    }
    closedir(dp);
    return found;
#endif
}

/* Fast O(1) check whether a repository has any entries in its worktrees admin dir. */
static bool dw_repo_may_have_worktrees(const char *repo_path) {
    if (repo_path == NULL || repo_path[0] == '\0') {
        return false;
    }
    char dot_git[DW_PATH_MAX];
    if (!dw_join_path(dot_git, sizeof(dot_git), repo_path, ".git")) {
        return true;
    }
    DwFsKind kind = dw_fs_lstat_detail(dot_git, NULL, NULL, NULL, NULL, NULL, NULL);
    if (kind == DW_FS_DIR) {
        char wt_admin[DW_PATH_MAX];
        if (!dw_join_path(wt_admin, sizeof(wt_admin), dot_git, "worktrees")) {
            return true;
        }
        return dw_fs_dir_has_entries(wt_admin);
    }
    if (kind == DW_FS_FILE) {
        /* Separate-git-dir repo: let git worktree list inspect it. */
        return true;
    }
    char bare_wt[DW_PATH_MAX];
    if (dw_join_path(bare_wt, sizeof(bare_wt), repo_path, "worktrees")) {
        return dw_fs_dir_has_entries(bare_wt);
    }
    return false;
}

static bool dw_read_small_file(const char *path, char *out_buf, size_t out_cap) {
    if (path == NULL || out_buf == NULL || out_cap < 2u) {
        return false;
    }
    bool dataless = false;
    DwFsKind kind = dw_fs_lstat_detail(path, NULL, NULL, &dataless, NULL, NULL, NULL);
    if (kind != DW_FS_FILE || dataless) {
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return false;
    }
    size_t nread = fread(out_buf, 1u, out_cap - 1u, fp);
    fclose(fp);
    out_buf[nread] = '\0';
    return true;
}

static void dw_trim_line_end(char *s) {
    if (s == NULL) {
        return;
    }
    size_t len = strlen(s);
    while (len > 0u && (s[len - 1u] == '\n' || s[len - 1u] == '\r')) {
        s[--len] = '\0';
    }
}

/* ============================================================================
 * Artifact, Secret, and Agent Origin Classification Rules
 * ============================================================================
 */

/* Artifact directories counted in build_artifacts_bytes. */
static bool dw_is_measured_artifact_dir(const char *name) {
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    static const char *const k_dirs[] = {
        "node_modules",
        "target",
        ".venv",
        ".next",
        ".gradle",
        "Pods",
        ".build",
        "dist",
        "__pycache__",
        ".pytest_cache",
        ".mypy_cache",
        ".ruff_cache",
        ".nuxt",
        ".turbo"
    };
    for (size_t idx = 0u; idx < sizeof(k_dirs) / sizeof(k_dirs[0]); idx++) {
        if (strcmp(name, k_dirs[idx]) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * Check if a directory name is eligible for dw_worktree_prune_artifacts().
 * Intentionally excludes 'dist' (which can hold release exports).
 * Sets *out_needs_manifest when a generic name should be manifest-corroborated
 * (especially inside orphaned worktrees where git ls-files is unavailable).
 */
static bool dw_is_prunable_artifact_dir(const char *name, bool *out_needs_manifest) {
    if (out_needs_manifest != NULL) {
        *out_needs_manifest = false;
    }
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    /* Unambiguous regenerable caches/deps. */
    static const char *const k_direct[] = {
        "node_modules",
        ".next",
        "__pycache__",
        ".pytest_cache",
        ".mypy_cache",
        ".ruff_cache",
        ".nuxt",
        ".turbo"
    };
    for (size_t idx = 0u; idx < sizeof(k_direct) / sizeof(k_direct[0]); idx++) {
        if (strcmp(name, k_direct[idx]) == 0) {
            return true;
        }
    }
    /* Ecosystem build directories. */
    if (strcmp(name, "target") == 0 ||
        strcmp(name, ".build") == 0 ||
        strcmp(name, ".gradle") == 0 ||
        strcmp(name, "Pods") == 0 ||
        strcmp(name, ".venv") == 0) {
        if (out_needs_manifest != NULL) {
            *out_needs_manifest = true;
        }
        return true;
    }
    return false;
}

static bool dw_dir_has_any_file(const char *dir, const char *const *files, size_t count) {
    char cand[DW_PATH_MAX];
    for (size_t idx = 0u; idx < count; idx++) {
        if (dw_join_path(cand, sizeof(cand), dir, files[idx]) &&
            dw_fs_exists_file(cand)) {
            return true;
        }
    }
    return false;
}

static bool dw_artifact_has_manifest(const char *parent_dir,
                                     const char *wt_root,
                                     const char *artifact_name) {
    static const char *const k_target_manifests[] = {
        "Cargo.toml", "pom.xml", "build.sbt"
    };
    static const char *const k_swift_manifests[] = {
        "Package.swift"
    };
    static const char *const k_gradle_manifests[] = {
        "build.gradle", "build.gradle.kts", "settings.gradle",
        "settings.gradle.kts", "gradlew"
    };
    static const char *const k_pods_manifests[] = {
        "Podfile", "Podfile.lock"
    };
    static const char *const k_venv_manifests[] = {
        "uv.lock", "poetry.lock", "pdm.lock", "Pipfile.lock",
        "pyproject.toml", "requirements.txt"
    };

    const char *const *list = NULL;
    size_t list_len = 0u;

    if (strcmp(artifact_name, "target") == 0) {
        list = k_target_manifests;
        list_len = sizeof(k_target_manifests) / sizeof(k_target_manifests[0]);
    } else if (strcmp(artifact_name, ".build") == 0) {
        list = k_swift_manifests;
        list_len = sizeof(k_swift_manifests) / sizeof(k_swift_manifests[0]);
    } else if (strcmp(artifact_name, ".gradle") == 0) {
        list = k_gradle_manifests;
        list_len = sizeof(k_gradle_manifests) / sizeof(k_gradle_manifests[0]);
    } else if (strcmp(artifact_name, "Pods") == 0) {
        list = k_pods_manifests;
        list_len = sizeof(k_pods_manifests) / sizeof(k_pods_manifests[0]);
    } else if (strcmp(artifact_name, ".venv") == 0) {
        list = k_venv_manifests;
        list_len = sizeof(k_venv_manifests) / sizeof(k_venv_manifests[0]);
    } else {
        return true;
    }

    if (dw_dir_has_any_file(parent_dir, list, list_len)) {
        return true;
    }
    if (wt_root != NULL && strcmp(parent_dir, wt_root) != 0 &&
        dw_dir_has_any_file(wt_root, list, list_len)) {
        return true;
    }
    return false;
}

/*
 * Check whether a file path/name represents an ignored secret or local DB
 * that must never be silently lost when removing a worktree.
 */
static bool dw_is_secret_filename(const char *path) {
    const char *base = dw_path_basename_ptr(path);
    return dw_is_protected_secret_name(base, strlen(base), false);
}

static void dw_detect_agent_origin(const char *worktree_path,
                                   bool is_main,
                                   const char *codex_home_norm,
                                   char *out_origin,
                                   size_t out_cap) {
    if (out_origin == NULL || out_cap == 0u) {
        return;
    }
    if (worktree_path == NULL || worktree_path[0] == '\0') {
        dw_copy_str(out_origin, out_cap, is_main ? "Main" : "Manual");
        return;
    }

    /* Check pre-resolved CODEX_HOME override if configured. */
    if (codex_home_norm != NULL && codex_home_norm[0] != '\0' &&
        dw_path_is_strict_subpath(codex_home_norm, worktree_path)) {
        dw_copy_str(out_origin, out_cap, "Codex");
        return;
    }

    if (dw_str_contains_ci(worktree_path, "/.codex/worktrees/") ||
        dw_str_contains_ci(worktree_path, "/.codex/")) {
        dw_copy_str(out_origin, out_cap, "Codex");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.claude/worktrees/") ||
        dw_str_contains_ci(worktree_path, "/.claude/") ||
        dw_str_contains_ci(worktree_path, "/claude-worktree")) {
        dw_copy_str(out_origin, out_cap, "Claude Code");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.cursor/worktrees/") ||
        dw_str_contains_ci(worktree_path, "/.cursor/")) {
        dw_copy_str(out_origin, out_cap, "Cursor");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.gemini/antigravity/") ||
        dw_str_contains_ci(worktree_path, "/.antigravity/") ||
        dw_str_contains_ci(worktree_path, "/antigravity/worktrees/")) {
        dw_copy_str(out_origin, out_cap, "Antigravity");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.windsurf/worktrees/") ||
        dw_str_contains_ci(worktree_path, "/.windsurf/")) {
        dw_copy_str(out_origin, out_cap, "Windsurf");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.gemini/worktrees/") ||
        dw_str_contains_ci(worktree_path, "/.gemini-cli/")) {
        dw_copy_str(out_origin, out_cap, "Gemini CLI");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/vibe-kanban/")) {
        dw_copy_str(out_origin, out_cap, "Vibe Kanban");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.orca/worktrees/") ||
        dw_str_contains_ci(worktree_path, "/.orca/")) {
        dw_copy_str(out_origin, out_cap, "Orca");
        return;
    }
    if (dw_str_contains_ci(worktree_path, "/.conductor/")) {
        dw_copy_str(out_origin, out_cap, "Conductor");
        return;
    }

    dw_copy_str(out_origin, out_cap, is_main ? "Main" : "Manual");
}

/* ============================================================================
 * .git File Inspection (Linked Worktree vs Orphan vs Submodule)
 * ============================================================================
 */

static void dw_infer_repo_from_gitdir(const char *gitdir, char *out_repo, size_t cap) {
    if (out_repo == NULL || cap == 0u) {
        return;
    }
    out_repo[0] = '\0';
    if (gitdir == NULL || gitdir[0] == '\0') {
        return;
    }
    const char *marker = strstr(gitdir, "/.git/worktrees/");
    if (marker != NULL && marker > gitdir) {
        size_t len = (size_t)(marker - gitdir);
        if (len >= cap) {
            len = cap - 1u;
        }
        memcpy(out_repo, gitdir, len);
        out_repo[len] = '\0';
        return;
    }
    const char *wt_marker = strstr(gitdir, "/worktrees/");
    if (wt_marker != NULL && wt_marker > gitdir) {
        size_t len = (size_t)(wt_marker - gitdir);
        if (len >= cap) {
            len = cap - 1u;
        }
        memcpy(out_repo, gitdir, len);
        out_repo[len] = '\0';
    }
}

static DwDotGitKind dw_inspect_dot_git(const char *dir_path,
                                       char *out_repo_root,
                                       size_t out_repo_cap,
                                       char *out_gitdir,
                                       size_t out_gitdir_cap) {
    if (out_repo_root != NULL && out_repo_cap > 0u) {
        out_repo_root[0] = '\0';
    }
    if (out_gitdir != NULL && out_gitdir_cap > 0u) {
        out_gitdir[0] = '\0';
    }
    if (dir_path == NULL || dir_path[0] == '\0') {
        return DW_DOTGIT_NONE;
    }

    char dot_git[DW_PATH_MAX];
    if (!dw_join_path(dot_git, sizeof(dot_git), dir_path, ".git")) {
        return DW_DOTGIT_NONE;
    }

    DwFsKind kind = dw_fs_lstat_detail(dot_git, NULL, NULL, NULL, NULL, NULL, NULL);
    if (kind == DW_FS_DIR) {
        if (out_repo_root != NULL) {
            dw_normalize_path(dir_path, out_repo_root, out_repo_cap);
        }
        if (out_gitdir != NULL) {
            dw_normalize_path(dot_git, out_gitdir, out_gitdir_cap);
        }
        return DW_DOTGIT_REPO_DIR;
    }
    if (kind != DW_FS_FILE) {
        return DW_DOTGIT_NONE;
    }

    char content[DW_PATH_MAX + 64u];
    if (!dw_read_small_file(dot_git, content, sizeof(content))) {
        return DW_DOTGIT_NONE;
    }

    /* Take only the first line of .git file. */
    char *nl = strpbrk(content, "\r\n");
    if (nl != NULL) {
        *nl = '\0';
    }
    if (!dw_str_starts_with(content, "gitdir:")) {
        return DW_DOTGIT_NONE;
    }
    const char *raw_target = content + 7;
    while (*raw_target == ' ' || *raw_target == '\t') {
        raw_target++;
    }
    if (*raw_target == '\0') {
        return DW_DOTGIT_ORPHAN_WORKTREE;
    }

    char resolved_gitdir[DW_PATH_MAX];
    if (dw_is_abs_path(raw_target)) {
        dw_normalize_path(raw_target, resolved_gitdir, sizeof(resolved_gitdir));
    } else {
        char joined[DW_PATH_MAX];
        if (!dw_join_path(joined, sizeof(joined), dir_path, raw_target)) {
            return DW_DOTGIT_ORPHAN_WORKTREE;
        }
        dw_normalize_path(joined, resolved_gitdir, sizeof(resolved_gitdir));
    }

    if (out_gitdir != NULL) {
        dw_copy_str(out_gitdir, out_gitdir_cap, resolved_gitdir);
    }

    bool looks_submodule =
        (strstr(resolved_gitdir, "/modules/") != NULL &&
         strstr(resolved_gitdir, "/worktrees/") == NULL);

    if (!dw_fs_exists_dir(resolved_gitdir)) {
        if (looks_submodule) {
            return DW_DOTGIT_SUBMODULE;
        }
        if (out_repo_root != NULL) {
            dw_infer_repo_from_gitdir(resolved_gitdir, out_repo_root, out_repo_cap);
        }
        return DW_DOTGIT_ORPHAN_WORKTREE;
    }

    /* Linked worktrees always carry a commondir file pointing to the repo's common git dir. */
    char commondir_file[DW_PATH_MAX];
    if (dw_join_path(commondir_file, sizeof(commondir_file), resolved_gitdir, "commondir") &&
        dw_fs_exists_file(commondir_file)) {
        char common_raw[DW_PATH_MAX];
        if (dw_read_small_file(commondir_file, common_raw, sizeof(common_raw))) {
            char *cnl = strpbrk(common_raw, "\r\n");
            if (cnl != NULL) {
                *cnl = '\0';
            }
            char common_dir[DW_PATH_MAX];
            if (dw_is_abs_path(common_raw)) {
                dw_normalize_path(common_raw, common_dir, sizeof(common_dir));
            } else {
                char joined[DW_PATH_MAX];
                if (!dw_join_path(joined, sizeof(joined), resolved_gitdir, common_raw)) {
                    return DW_DOTGIT_ORPHAN_WORKTREE;
                }
                dw_normalize_path(joined, common_dir, sizeof(common_dir));
            }

            if (!dw_fs_exists_dir(common_dir)) {
                if (out_repo_root != NULL) {
                    dw_infer_repo_from_gitdir(resolved_gitdir, out_repo_root, out_repo_cap);
                }
                return DW_DOTGIT_ORPHAN_WORKTREE;
            }

            if (out_repo_root != NULL) {
                const char *base = dw_path_basename_ptr(common_dir);
                if (strcmp(base, ".git") == 0) {
                    if (!dw_path_dirname(common_dir, out_repo_root, out_repo_cap)) {
                        dw_copy_str(out_repo_root, out_repo_cap, common_dir);
                    }
                } else {
                    /* Bare repository common git dir. */
                    dw_copy_str(out_repo_root, out_repo_cap, common_dir);
                }
            }
            return DW_DOTGIT_LINKED_WORKTREE;
        }
    }

    if (looks_submodule) {
        return DW_DOTGIT_SUBMODULE;
    }
    if (strstr(resolved_gitdir, "/worktrees/") != NULL) {
        if (out_repo_root != NULL) {
            dw_infer_repo_from_gitdir(resolved_gitdir, out_repo_root, out_repo_cap);
        }
        return DW_DOTGIT_ORPHAN_WORKTREE;
    }

    /* Separate-git-dir repository (git init --separate-git-dir). */
    if (out_repo_root != NULL) {
        dw_normalize_path(dir_path, out_repo_root, out_repo_cap);
    }
    return DW_DOTGIT_SEPARATE_GIT_DIR;
}

/* ============================================================================
 * Safe Git Subprocess Invocations (ZERO Shell, ZERO system())
 * ============================================================================
 */

static void dw_resolve_git_bin(char *out_buf, size_t out_cap) {
#if defined(_WIN32)
    dw_copy_str(out_buf, out_cap, "git.exe");
#else
    const char *env_path = getenv("PATH");
    if (env_path != NULL && env_path[0] != '\0') {
        const char *cur = env_path;
        while (*cur != '\0') {
            const char *colon = strchr(cur, ':');
            size_t dlen = (colon != NULL) ? (size_t)(colon - cur) : strlen(cur);
            if (dlen > 0u && dlen + 5u < DW_PATH_MAX) {
                char dir_part[DW_PATH_MAX];
                memcpy(dir_part, cur, dlen);
                dir_part[dlen] = '\0';
                char cand[DW_PATH_MAX];
                if (dw_join_path(cand, sizeof(cand), dir_part, "git") &&
                    access(cand, X_OK) == 0 &&
                    dw_fs_exists_file(cand)) {
                    dw_copy_str(out_buf, out_cap, cand);
                    return;
                }
            }
            if (colon == NULL) {
                break;
            }
            cur = colon + 1;
        }
    }

    static const char *const k_fallbacks[] = {
        "/opt/homebrew/bin/git",
        "/usr/local/bin/git",
        "/usr/bin/git"
    };
    for (size_t idx = 0u; idx < sizeof(k_fallbacks) / sizeof(k_fallbacks[0]); idx++) {
        if (access(k_fallbacks[idx], X_OK) == 0 && dw_fs_exists_file(k_fallbacks[idx])) {
            dw_copy_str(out_buf, out_cap, k_fallbacks[idx]);
            return;
        }
    }
    dw_copy_str(out_buf, out_cap, "git");
#endif
}

static bool dw_sha_is_valid_non_zero(const char *sha) {
    if (sha == NULL || sha[0] == '\0') {
        return false;
    }
    bool has_nonzero = false;
    size_t len = 0u;
    for (const char *p = sha; *p != '\0'; p++) {
        if (!isxdigit((unsigned char)*p)) {
            return false;
        }
        if (*p != '0') {
            has_nonzero = true;
        }
        len++;
    }
    return (len >= 7u && has_nonzero);
}

static void dw_porcelain_list_destroy(DwPorcelainList *pl) {
    if (pl == NULL) {
        return;
    }
    free(pl->entries);
    memset(pl, 0, sizeof(*pl));
}

static DwError dw_porcelain_list_push(DwPorcelainList *pl, const DwPorcelainEntry *entry) {
    if (pl->count >= pl->capacity) {
        uint32_t next_cap = (pl->capacity == 0u) ? 8u : (pl->capacity * 2u);
        DwPorcelainEntry *grown =
            (DwPorcelainEntry *)realloc(pl->entries, (size_t)next_cap * sizeof(DwPorcelainEntry));
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        pl->entries = grown;
        pl->capacity = next_cap;
    }
    pl->entries[pl->count++] = *entry;
    return DW_OK;
}

static DwError dw_git_worktree_list(const char *git_bin,
                                    const char *repo_path,
                                    DwPorcelainList *out_pl) {
    memset(out_pl, 0, sizeof(*out_pl));
    if (repo_path == NULL || repo_path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }

    const char *argv[] = {
        git_bin,
        "--no-optional-locks",
        "-c", "core.useBuiltinFSMonitor=false",
        "-c", "core.fsmonitor=false",
        "-c", "gc.auto=0",
        "-C", repo_path,
        "worktree", "list", "--porcelain", "-z",
        NULL
    };

    char *stdout_buf = NULL;
    size_t stdout_len = 0u;
    int exit_code = -1;
    DwError err = dw_platform_exec_capture(
        argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_LIST);
    if (err != DW_OK) {
        free(stdout_buf);
        return err;
    }
    if (exit_code != 0 || stdout_buf == NULL || stdout_len >= DW_WT_EXEC_MAX_LIST) {
        free(stdout_buf);
        return DW_ERR_PROCESS;
    }

    DwPorcelainEntry cur;
    memset(&cur, 0, sizeof(cur));
    bool has_cur = false;

    char *p = stdout_buf;
    char *end = stdout_buf + stdout_len;
    while (p <= end) {
        char *nl = (p < end) ? (char *)memchr(p, '\0', (size_t)(end - p)) : NULL;
        size_t line_len = (nl != NULL) ? (size_t)(nl - p) : (size_t)(end - p);

        if (line_len == 0u) {
            if (has_cur) {
                cur.is_main = (out_pl->count == 0u);
                if (cur.branch_display[0] == '\0') {
                    if (cur.is_bare) {
                        dw_copy_str(cur.branch_display, sizeof(cur.branch_display), "(bare)");
                    } else if (cur.is_detached) {
                        dw_copy_str(cur.branch_display, sizeof(cur.branch_display), "(detached)");
                    }
                }
                DwError perr = dw_porcelain_list_push(out_pl, &cur);
                if (perr != DW_OK) {
                    free(stdout_buf);
                    dw_porcelain_list_destroy(out_pl);
                    return perr;
                }
                memset(&cur, 0, sizeof(cur));
                has_cur = false;
            }
        } else {
            char line[DW_PATH_MAX + 64u];
            size_t copy_len = (line_len < sizeof(line) - 1u) ? line_len : (sizeof(line) - 1u);
            memcpy(line, p, copy_len);
            line[copy_len] = '\0';

            if (dw_str_starts_with(line, "worktree ")) {
                if (has_cur) {
                    cur.is_main = (out_pl->count == 0u);
                    DwError perr = dw_porcelain_list_push(out_pl, &cur);
                    if (perr != DW_OK) {
                        free(stdout_buf);
                        dw_porcelain_list_destroy(out_pl);
                        return perr;
                    }
                    memset(&cur, 0, sizeof(cur));
                }
                has_cur = true;
                if (line_len >= sizeof(line) || !dw_normalize_path(line + 9, cur.path, sizeof(cur.path))) {
                    free(stdout_buf);
                    dw_porcelain_list_destroy(out_pl);
                    return DW_ERR_PARSE;
                }
            } else if (has_cur && dw_str_starts_with(line, "HEAD ")) {
                dw_copy_str(cur.head_sha, sizeof(cur.head_sha), line + 5);
            } else if (has_cur && dw_str_starts_with(line, "branch ")) {
                const char *ref = line + 7;
                dw_copy_str(cur.branch_ref, sizeof(cur.branch_ref), ref);
                if (dw_str_starts_with(ref, "refs/heads/")) {
                    dw_copy_str(cur.branch_display, sizeof(cur.branch_display), ref + 11);
                } else {
                    dw_copy_str(cur.branch_display, sizeof(cur.branch_display), ref);
                }
            } else if (has_cur && strcmp(line, "detached") == 0) {
                cur.is_detached = true;
                dw_copy_str(cur.branch_display, sizeof(cur.branch_display), "(detached)");
            } else if (has_cur && strcmp(line, "bare") == 0) {
                cur.is_bare = true;
                dw_copy_str(cur.branch_display, sizeof(cur.branch_display), "(bare)");
            } else if (has_cur &&
                       (strcmp(line, "locked") == 0 || dw_str_starts_with(line, "locked "))) {
                cur.is_locked = true;
                if (line[6] == ' ') {
                    dw_copy_str(cur.lock_reason, sizeof(cur.lock_reason), line + 7);
                }
            } else if (has_cur &&
                       (strcmp(line, "prunable") == 0 || dw_str_starts_with(line, "prunable "))) {
                cur.is_prunable = true;
                if (line[8] == ' ') {
                    dw_copy_str(cur.prunable_reason, sizeof(cur.prunable_reason), line + 9);
                }
            }
        }

        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }

    if (has_cur) {
        cur.is_main = (out_pl->count == 0u);
        if (cur.branch_display[0] == '\0') {
            if (cur.is_bare) {
                dw_copy_str(cur.branch_display, sizeof(cur.branch_display), "(bare)");
            } else if (cur.is_detached) {
                dw_copy_str(cur.branch_display, sizeof(cur.branch_display), "(detached)");
            }
        }
        DwError perr = dw_porcelain_list_push(out_pl, &cur);
        if (perr != DW_OK) {
            free(stdout_buf);
            dw_porcelain_list_destroy(out_pl);
            return perr;
        }
    }

    free(stdout_buf);
    return DW_OK;
}

/* The traversal budget includes every artifact directory. Only a completed
 * walk can certify a candidate. Never follow a link to inspect its contents. */
static DwError dw_check_secret_dir(const char *dir, uint32_t depth_left,
                                   uint32_t *remaining, DW_ATOMIC_I32 *cancel,
                                   bool *found) {
    DwError err = DW_OK;
#if defined(_WIN32)
    wchar_t pattern[DW_PATH_MAX + 3u];
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, dir, -1, pattern, DW_PATH_MAX);
    if (n <= 0) {
        return DW_ERR_FULL;
    }
    DWORD root_attrs = GetFileAttributesW(pattern);
    if (root_attrs == INVALID_FILE_ATTRIBUTES ||
        (root_attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    wcscat(pattern, L"\\*");
    WIN32_FIND_DATAW entry;
    HANDLE handle = FindFirstFileW(pattern, &entry);
    if (handle == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_FILE_NOT_FOUND ? DW_OK : DW_ERR_IO;
    }
    bool first = true;
#else
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return DW_ERR_IO;
    }
    DIR *dp = fdopendir(fd);
    if (!dp) {
        (void)close(fd);
        return DW_ERR_IO;
    }
#endif
    while (!*found && err == DW_OK) {
        if (dw_wt_is_cancelled(cancel)) {
            err = DW_ERR_CANCELLED;
            break;
        }
#if defined(_WIN32)
        if (!first && !FindNextFileW(handle, &entry)) {
            if (GetLastError() != ERROR_NO_MORE_FILES) {
                err = DW_ERR_IO;
            }
            break;
        }
        first = false;
        char name[DW_NAME_MAX];
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.cFileName, -1,
                                 name, (int)sizeof(name), NULL, NULL)) {
            err = DW_ERR_IO;
            break;
        }
#else
        errno = 0;
        struct dirent *entry = readdir(dp);
        if (!entry) {
            if (errno != 0) {
                err = DW_ERR_IO;
            }
            break;
        }
        const char *name = entry->d_name;
#endif
        if (!strcmp(name, ".") || !strcmp(name, "..")) {
            continue;
        }
        if (*remaining == 0u) {
            err = DW_ERR_FULL;
            break;
        }
        --*remaining;
        if (!strcmp(name, ".git")) {
            err = DW_ERR_SAFETY_BLOCKED;
            break;
        }
#if defined(_WIN32)
        DWORD attrs = entry.dwFileAttributes;
        bool is_link = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
        if ((attrs & FILE_ATTRIBUTE_OFFLINE) ||
            (is_link && entry.dwReserved0 != IO_REPARSE_TAG_SYMLINK &&
             entry.dwReserved0 != IO_REPARSE_TAG_MOUNT_POINT)) {
            err = DW_ERR_SAFETY_BLOCKED;
            break;
        }
        bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
#else
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            err = DW_ERR_IO;
            break;
        }
#if defined(SF_DATALESS)
        if ((st.st_flags & SF_DATALESS) != 0u) {
            err = DW_ERR_SAFETY_BLOCKED;
            break;
        }
#endif
        bool is_link = S_ISLNK(st.st_mode);
        bool is_dir = S_ISDIR(st.st_mode);
#endif
        if (is_link) {
            /* A directory junction is also a leaf. Inspect the name, not its destination. */
            char child[DW_PATH_MAX];
            if (!dw_join_path(child, sizeof(child), dir, name)) {
                err = DW_ERR_FULL;
                break;
            }
            *found = dw_classifier_is_protected_link_path(child);
        } else if (!is_dir) {
            *found = dw_is_secret_filename(name);
        } else {
            char child[DW_PATH_MAX];
            if (!depth_left || !dw_join_path(child, sizeof(child), dir, name)) {
                err = DW_ERR_FULL;
                break;
            }
            err = dw_check_secret_dir(child, depth_left - 1u, remaining, cancel, found);
        }
    }
#if defined(_WIN32)
    if (!FindClose(handle)) {
        err = DW_ERR_IO;
    }
#else
    if (closedir(dp) != 0) {
        err = DW_ERR_IO;
    }
#endif
    return err;
}

static bool dw_is_unambiguous_cache_dir(const char *name) {
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    static const char *const k_unambiguous[] = {
        "node_modules",
        ".next",
        "__pycache__",
        ".pytest_cache",
        ".mypy_cache",
        ".ruff_cache",
        ".nuxt",
        ".turbo"
    };
    for (size_t idx = 0u; idx < sizeof(k_unambiguous) / sizeof(k_unambiguous[0]); idx++) {
        if (strcmp(name, k_unambiguous[idx]) == 0) {
            return true;
        }
    }
    return false;
}

static void dw_record_unambiguous_cache_ancestors(const char *rel_file,
                                                  DwPathSet *out_untracked_dirs) {
    if (rel_file == NULL || out_untracked_dirs == NULL) {
        return;
    }
    const char *seg = rel_file;
    while (*seg != '\0') {
        const char *slash = strchr(seg, '/');
        if (slash == NULL) {
            break;
        }
        size_t slen = (size_t)(slash - seg);
        if (slen > 0u && slen < 128u) {
            char seg_name[128];
            memcpy(seg_name, seg, slen);
            seg_name[slen] = '\0';
            if (dw_is_unambiguous_cache_dir(seg_name)) {
                size_t prefix_len = (size_t)(slash - rel_file);
                if (prefix_len > 0u && prefix_len < DW_PATH_MAX) {
                    char prefix[DW_PATH_MAX];
                    memcpy(prefix, rel_file, prefix_len);
                    prefix[prefix_len] = '\0';
                    (void)dw_path_set_add(out_untracked_dirs, prefix, NULL);
                }
                break;
            }
        }
        seg = slash + 1;
    }
}

/*
 * Query git status for tracked/untracked dirtiness, ignored secret files, and
 * optionally collect untracked/ignored directory prefixes (zero extra spawns).
 * Runs git with core.useBuiltinFSMonitor=false and core.quotePath=false.
 */
static DwError dw_git_check_status_and_secrets(const char *git_bin,
                                               const char *wt_path,
                                               bool *out_dirty,
                                               bool *out_secrets,
                                               DwPathSet *out_untracked_dirs,
                                               DW_ATOMIC_I32 *cancel_flag) {
    *out_dirty = false;
    *out_secrets = false;
    if (dw_wt_is_cancelled(cancel_flag)) {
        return DW_ERR_CANCELLED;
    }

    const char *argv_matching[] = {
        git_bin,
        "--no-optional-locks",
        "-c", "core.useBuiltinFSMonitor=false",
        "-c", "core.fsmonitor=false",
        "-c", "core.quotePath=false",
        "-c", "gc.auto=0",
        "-C", wt_path,
        "status", "--porcelain=v1", "-z", "--ignored=matching", "--untracked-files=normal",
        NULL
    };

    char *stdout_buf = NULL;
    size_t stdout_len = 0u;
    int exit_code = -1;
    DwError err = dw_platform_exec_capture(
        argv_matching, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_STATUS);

    /* Fallback for older git versions without --ignored=matching. */
    if (err == DW_OK && exit_code != 0) {
        free(stdout_buf);
        stdout_buf = NULL;
        stdout_len = 0u;
        const char *argv_trad[] = {
            git_bin,
            "--no-optional-locks",
            "-c", "core.useBuiltinFSMonitor=false",
            "-c", "core.fsmonitor=false",
            "-c", "core.quotePath=false",
            "-c", "gc.auto=0",
            "-C", wt_path,
            "status", "--porcelain=v1", "-z", "--ignored", "--untracked-files=normal",
            NULL
        };
        err = dw_platform_exec_capture(
            argv_trad, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_STATUS);
    }

    if (err != DW_OK) {
        free(stdout_buf);
        return err;
    }
    if (exit_code != 0 || stdout_buf == NULL) {
        free(stdout_buf);
        return DW_ERR_PROCESS;
    }

    /* Fail closed if status output saturated the capture limit. */
    if (stdout_len >= DW_WT_EXEC_MAX_STATUS) {
        free(stdout_buf);
        return DW_ERR_FULL;
    }

    uint32_t remaining = DW_WT_SECRET_MAX_FILES;
    char *p = stdout_buf;
    char *end = stdout_buf + stdout_len;
    while (p < end) {
        char *nl = (char *)memchr(p, '\0', (size_t)(end - p));
        size_t line_len = (nl != NULL) ? (size_t)(nl - p) : (size_t)(end - p);
        if (!nl || line_len < 3u) {
            free(stdout_buf);
            return DW_ERR_PARSE;
        }

        {
            bool is_ignored_line = (p[0] == '!' && p[1] == '!' && p[2] == ' ');
            bool is_untracked_line = (p[0] == '?' && p[1] == '?' && p[2] == ' ');

            if (is_ignored_line || (is_untracked_line && out_untracked_dirs != NULL)) {
                if (is_untracked_line) {
                    *out_dirty = true;
                }
                char rel[DW_PATH_MAX];
                size_t ulen = line_len - 3u;
                if (!ulen || ulen >= sizeof(rel)) {
                    free(stdout_buf);
                    return DW_ERR_FULL;
                }
                memcpy(rel, p + 3, ulen);
                rel[ulen] = '\0';
                bool is_dir_entry = (ulen > 0u && rel[ulen - 1u] == '/');
                if (is_dir_entry) {
                    while (ulen > 0u && rel[ulen - 1u] == '/') {
                        rel[--ulen] = '\0';
                    }
                    if (out_untracked_dirs != NULL && ulen > 0u) {
                        (void)dw_path_set_add(out_untracked_dirs, rel, NULL);
                    }
                    if (is_ignored_line && !(*out_secrets)) {
                        if (dw_wt_is_cancelled(cancel_flag)) {
                            free(stdout_buf);
                            return DW_ERR_CANCELLED;
                        }
                        char full_dir[DW_PATH_MAX];
                        if (!dw_join_path(full_dir, sizeof(full_dir), wt_path, rel)) {
                            free(stdout_buf);
                            return DW_ERR_FULL;
                        }
                        err = dw_check_secret_dir(full_dir, DW_WT_SECRET_MAX_DEPTH, &remaining,
                                                  cancel_flag, out_secrets);
                        if (err != DW_OK) {
                            free(stdout_buf);
                            return err;
                        }
                    }
                } else {
                    if (out_untracked_dirs != NULL) {
                        dw_record_unambiguous_cache_ancestors(rel, out_untracked_dirs);
                    }
                    if (is_ignored_line && dw_classifier_is_protected_link_path(rel)) {
                        *out_secrets = true;
                    }
                }
            } else {
                /* Any tracked modification, staged change, conflict, or untracked file. */
                *out_dirty = true;
            }
        }
        p = nl + 1;
    }

    free(stdout_buf);
    return DW_OK;
}

static bool dw_git_resolve_ref_sha(const char *git_bin,
                                   const char *repo_path,
                                   const char *ref,
                                   char *out_sha,
                                   size_t out_cap) {
    if (out_sha != NULL && out_cap > 0u) {
        out_sha[0] = '\0';
    }
    if (ref == NULL || ref[0] == '\0') {
        return false;
    }
    char target[300];
    int n = snprintf(target, sizeof(target), "%s^{commit}", ref);
    if (n <= 0 || (size_t)n >= sizeof(target)) {
        return false;
    }
    const char *argv[] = {
        git_bin,
        "--no-optional-locks",
        "-c", "core.useBuiltinFSMonitor=false",
        "-c", "core.fsmonitor=false",
        "-c", "gc.auto=0",
        "-C", repo_path,
        "rev-parse", "--verify", "--quiet", target,
        NULL
    };
    char *stdout_buf = NULL;
    size_t stdout_len = 0u;
    int exit_code = -1;
    DwError err = dw_platform_exec_capture(
        argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_SMALL);
    bool ok = (err == DW_OK && exit_code == 0 && stdout_buf != NULL && stdout_len > 0u);
    if (ok && out_sha != NULL && out_cap > 0u) {
        dw_trim_line_end(stdout_buf);
        dw_copy_str(out_sha, out_cap, stdout_buf);
    }
    free(stdout_buf);
    return ok;
}

static void dw_base_refs_add_unique(const char *ref, const char *sha, DwBaseRefList *list) {
    if (ref == NULL || ref[0] == '\0' || list->count >= DW_WT_MAX_BASE_REFS) {
        return;
    }
    for (uint32_t idx = 0u; idx < list->count; idx++) {
        if (strcmp(list->refs[idx], ref) == 0) {
            return;
        }
        /* Deduplicate identical commit tips so git cherry never runs twice on same SHA. */
        if (sha != NULL && sha[0] != '\0' && list->shas[idx][0] != '\0' &&
            strcmp(list->shas[idx], sha) == 0) {
            return;
        }
    }
    dw_copy_str(list->refs[list->count], sizeof(list->refs[0]), ref);
    dw_copy_str(list->shas[list->count], sizeof(list->shas[0]), (sha != NULL) ? sha : "");
    list->count++;
}

static void dw_base_refs_add_if_valid(const char *git_bin,
                                      const char *repo_path,
                                      const char *ref,
                                      DwBaseRefList *list) {
    if (ref == NULL || ref[0] == '\0' || list->count >= DW_WT_MAX_BASE_REFS) {
        return;
    }
    for (uint32_t idx = 0u; idx < list->count; idx++) {
        if (strcmp(list->refs[idx], ref) == 0) {
            return;
        }
    }
    char sha[64];
    if (dw_git_resolve_ref_sha(git_bin, repo_path, ref, sha, sizeof(sha))) {
        dw_base_refs_add_unique(ref, sha, list);
    }
}

static void dw_git_collect_default_base_refs(const char *git_bin,
                                             const char *repo_path,
                                             const DwPorcelainEntry *main_entry,
                                             DwBaseRefList *out_refs) {
    memset(out_refs, 0, sizeof(*out_refs));

    /* 1. origin/HEAD symbolic ref and its local branch counterpart. */
    {
        const char *argv[] = {
            git_bin,
            "--no-optional-locks",
            "-c", "core.useBuiltinFSMonitor=false",
            "-c", "core.fsmonitor=false",
            "-c", "gc.auto=0",
            "-C", repo_path,
            "symbolic-ref", "--quiet", "refs/remotes/origin/HEAD",
            NULL
        };
        char *stdout_buf = NULL;
        size_t stdout_len = 0u;
        int exit_code = -1;
        DwError err = dw_platform_exec_capture(
            argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_SMALL);
        if (err == DW_OK && exit_code == 0 && stdout_buf != NULL && stdout_len > 0u) {
            dw_trim_line_end(stdout_buf);
            if (dw_str_starts_with(stdout_buf, "refs/remotes/origin/")) {
                char local_ref[256];
                int n = snprintf(local_ref, sizeof(local_ref), "refs/heads/%s", stdout_buf + 20);
                if (n > 0 && (size_t)n < sizeof(local_ref)) {
                    dw_base_refs_add_if_valid(git_bin, repo_path, local_ref, out_refs);
                }
            }
            dw_base_refs_add_if_valid(git_bin, repo_path, stdout_buf, out_refs);
        }
        free(stdout_buf);
    }

    /* 2. Common default branches + SHAs in a single git for-each-ref invocation. */
    {
        const char *argv[] = {
            git_bin,
            "--no-optional-locks",
            "-c", "core.useBuiltinFSMonitor=false",
            "-c", "core.fsmonitor=false",
            "-c", "gc.auto=0",
            "-C", repo_path,
            "for-each-ref", "--format=%(refname) %(objectname)",
            "refs/heads/main",
            "refs/remotes/origin/main",
            "refs/heads/master",
            "refs/remotes/origin/master",
            NULL
        };
        char *stdout_buf = NULL;
        size_t stdout_len = 0u;
        int exit_code = -1;
        DwError err = dw_platform_exec_capture(
            argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_SMALL);
        if (err == DW_OK && exit_code == 0 && stdout_buf != NULL && stdout_len > 0u) {
            char sha_main[64] = {0};
            char sha_origin_main[64] = {0};
            char sha_master[64] = {0};
            char sha_origin_master[64] = {0};
            char *p = stdout_buf;
            char *end = stdout_buf + stdout_len;
            while (p < end) {
                char *nl = (char *)memchr(p, '\n', (size_t)(end - p));
                size_t llen = (nl != NULL) ? (size_t)(nl - p) : (size_t)(end - p);
                while (llen > 0u && p[llen - 1u] == '\r') {
                    llen--;
                }
                char *sp = (llen > 0u) ? (char *)memchr(p, ' ', llen) : NULL;
                if (sp != NULL) {
                    size_t rlen = (size_t)(sp - p);
                    size_t slen = llen - rlen - 1u;
                    char sha_tmp[64];
                    size_t copy_s = (slen < sizeof(sha_tmp) - 1u) ? slen : (sizeof(sha_tmp) - 1u);
                    memcpy(sha_tmp, sp + 1, copy_s);
                    sha_tmp[copy_s] = '\0';

                    if (rlen == 15u && memcmp(p, "refs/heads/main", 15u) == 0) {
                        dw_copy_str(sha_main, sizeof(sha_main), sha_tmp);
                    } else if (rlen == 24u && memcmp(p, "refs/remotes/origin/main", 24u) == 0) {
                        dw_copy_str(sha_origin_main, sizeof(sha_origin_main), sha_tmp);
                    } else if (rlen == 17u && memcmp(p, "refs/heads/master", 17u) == 0) {
                        dw_copy_str(sha_master, sizeof(sha_master), sha_tmp);
                    } else if (rlen == 26u && memcmp(p, "refs/remotes/origin/master", 26u) == 0) {
                        dw_copy_str(sha_origin_master, sizeof(sha_origin_master), sha_tmp);
                    }
                }
                p = nl ? nl + 1 : end;
            }
            if (sha_main[0] != '\0') {
                dw_base_refs_add_unique("refs/heads/main", sha_main, out_refs);
            }
            if (sha_origin_main[0] != '\0') {
                dw_base_refs_add_unique("refs/remotes/origin/main", sha_origin_main, out_refs);
            }
            if (sha_master[0] != '\0') {
                dw_base_refs_add_unique("refs/heads/master", sha_master, out_refs);
            }
            if (sha_origin_master[0] != '\0') {
                dw_base_refs_add_unique("refs/remotes/origin/master", sha_origin_master, out_refs);
            }
        }
        free(stdout_buf);
    }

    /* 3. Main worktree's current branch or HEAD SHA as fallback (e.g. develop/trunk). */
    if (main_entry != NULL) {
        if (main_entry->branch_ref[0] != '\0') {
            if (dw_sha_is_valid_non_zero(main_entry->head_sha)) {
                dw_base_refs_add_unique(main_entry->branch_ref, main_entry->head_sha, out_refs);
            } else {
                dw_base_refs_add_if_valid(git_bin, repo_path, main_entry->branch_ref, out_refs);
            }
        } else if (dw_sha_is_valid_non_zero(main_entry->head_sha)) {
            dw_base_refs_add_unique(main_entry->head_sha, main_entry->head_sha, out_refs);
        }
    }
}

static bool dw_git_is_ancestor(const char *git_bin,
                               const char *repo_path,
                               const char *commit_sha,
                               const char *base_ref) {
    const char *argv[] = {
        git_bin,
        "--no-optional-locks",
        "-c", "core.useBuiltinFSMonitor=false",
        "-c", "core.fsmonitor=false",
        "-c", "gc.auto=0",
        "-C", repo_path,
        "merge-base", "--is-ancestor", commit_sha, base_ref,
        NULL
    };
    char *stdout_buf = NULL;
    size_t stdout_len = 0u;
    int exit_code = -1;
    DwError err = dw_platform_exec_capture(
        argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_SMALL);
    free(stdout_buf);
    return (err == DW_OK && exit_code == 0);
}

static bool dw_git_is_cherry_merged(const char *git_bin,
                                    const char *repo_path,
                                    const char *base_ref,
                                    const char *commit_sha) {
    const char *argv[] = {
        git_bin,
        "--no-optional-locks",
        "-c", "core.useBuiltinFSMonitor=false",
        "-c", "core.fsmonitor=false",
        "-c", "gc.auto=0",
        "-C", repo_path,
        "cherry", base_ref, commit_sha,
        NULL
    };
    char *stdout_buf = NULL;
    size_t stdout_len = 0u;
    int exit_code = -1;
    DwError err = dw_platform_exec_capture(
        argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_CHERRY);
    if (err != DW_OK || exit_code != 0 || stdout_buf == NULL) {
        free(stdout_buf);
        return false;
    }
    /* Fail closed on truncated output. */
    if (stdout_len >= DW_WT_EXEC_MAX_CHERRY) {
        free(stdout_buf);
        return false;
    }

    uint32_t minus_count = 0u;
    bool has_plus_or_unknown = false;

    char *p = stdout_buf;
    char *end = stdout_buf + stdout_len;
    while (p < end) {
        char *nl = (char *)memchr(p, '\n', (size_t)(end - p));
        size_t line_len = (nl != NULL) ? (size_t)(nl - p) : (size_t)(end - p);
        while (line_len > 0u && p[line_len - 1u] == '\r') {
            line_len--;
        }
        if (line_len > 0u) {
            if (line_len >= 2u && p[0] == '-' && p[1] == ' ') {
                minus_count++;
            } else {
                has_plus_or_unknown = true;
                break;
            }
        }
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }

    free(stdout_buf);
    return (!has_plus_or_unknown && minus_count > 0u);
}

static bool dw_git_check_merged(const char *git_bin,
                                const char *repo_path,
                                const DwPorcelainEntry *entry,
                                const DwBaseRefList *base_refs,
                                bool check_cherry_merge,
                                DW_ATOMIC_I32 *cancel_flag) {
    if (entry == NULL || base_refs == NULL || base_refs->count == 0u) {
        return false;
    }
    if (!dw_sha_is_valid_non_zero(entry->head_sha)) {
        return false;
    }

    for (uint32_t idx = 0u; idx < base_refs->count; idx++) {
        if (dw_wt_is_cancelled(cancel_flag)) {
            return false;
        }
        const char *base_ref = base_refs->refs[idx];
        /* Never compare a branch trivially against itself. */
        if (entry->branch_ref[0] != '\0' && strcmp(entry->branch_ref, base_ref) == 0) {
            continue;
        }
        /* O(1) exact SHA match against base branch tip (0 subprocesses). */
        if (base_refs->shas[idx][0] != '\0' &&
            strcmp(entry->head_sha, base_refs->shas[idx]) == 0) {
            return true;
        }
        if (dw_git_is_ancestor(git_bin, repo_path, entry->head_sha, base_ref)) {
            return true;
        }
        if (dw_wt_is_cancelled(cancel_flag)) {
            return false;
        }
        if (check_cherry_merge &&
            dw_git_is_cherry_merged(git_bin, repo_path, base_ref, entry->head_sha)) {
            return true;
        }
    }
    return false;
}

typedef struct DwPruneCandidate {
    char norm_path[DW_PATH_MAX];
    char parent_dir[DW_PATH_MAX];
    char rel_path[DW_PATH_MAX];
    char name[128];
    bool needs_manifest;
    bool has_tracked;
    bool verified_ok;
    bool approved;
} DwPruneCandidate;

/*
 * Batch-verify up to 64 candidate artifact directories per git ls-files call
 * so pruning never spawns a subprocess per nested cache directory.
 */
static void dw_git_verify_prune_candidates_batch(const char *git_bin,
                                                 const char *wt_path,
                                                 DwPruneCandidate *cands,
                                                 size_t cand_count) {
    enum { DW_LS_BATCH = 64 };
    size_t offset = 0u;
    while (offset < cand_count) {
        size_t chunk = cand_count - offset;
        if (chunk > (size_t)DW_LS_BATCH) {
            chunk = (size_t)DW_LS_BATCH;
        }

        const char *argv[16u + (size_t)DW_LS_BATCH];
        size_t ac = 0u;
        argv[ac++] = git_bin;
        argv[ac++] = "-c";
        argv[ac++] = "core.useBuiltinFSMonitor=false";
        argv[ac++] = "-c";
        argv[ac++] = "core.fsmonitor=false";
        argv[ac++] = "-c";
        argv[ac++] = "core.quotePath=false";
        argv[ac++] = "-c";
        argv[ac++] = "gc.auto=0";
        argv[ac++] = "-C";
        argv[ac++] = wt_path;
        argv[ac++] = "--literal-pathspecs";
        argv[ac++] = "ls-files";
        argv[ac++] = "-z";
        argv[ac++] = "--";
        for (size_t idx = 0u; idx < chunk; idx++) {
            argv[ac++] = cands[offset + idx].rel_path;
        }
        argv[ac] = NULL;

        char *stdout_buf = NULL;
        size_t stdout_len = 0u;
        int exit_code = -1;
        DwError err = dw_platform_exec_capture(
            argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_STATUS);

        if (err != DW_OK || exit_code != 0 || stdout_buf == NULL) {
            /* Fail closed on git error: mark chunk unverified. */
            free(stdout_buf);
            for (size_t idx = 0u; idx < chunk; idx++) {
                cands[offset + idx].verified_ok = false;
                cands[offset + idx].has_tracked = true;
            }
            offset += chunk;
            continue;
        }

        /* Fail closed if output hit capture ceiling. */
        if (stdout_len >= DW_WT_EXEC_MAX_STATUS) {
            free(stdout_buf);
            for (size_t idx = 0u; idx < chunk; idx++) {
                cands[offset + idx].verified_ok = false;
                cands[offset + idx].has_tracked = true;
            }
            offset += chunk;
            continue;
        }

        for (size_t idx = 0u; idx < chunk; idx++) {
            cands[offset + idx].verified_ok = true;
            cands[offset + idx].has_tracked = false;
        }

        if (stdout_len > 0u) {
            char *p = stdout_buf;
            char *end = stdout_buf + stdout_len;
            while (p < end) {
                char *nl = (char *)memchr(p, '\0', (size_t)(end - p));
                if (!nl) {
                    for (size_t idx = 0u; idx < chunk; idx++) {
                        cands[offset + idx].verified_ok = false;
                    }
                    break;
                }
                size_t ulen = (size_t)(nl - p);
                const char *unq = p;
                if (ulen > 0u) {
                    for (size_t idx = 0u; idx < chunk; idx++) {
                        if (cands[offset + idx].has_tracked) {
                            continue;
                        }
                        const char *rel = cands[offset + idx].rel_path;
                        size_t rlen = strlen(rel);
                        if (ulen >= rlen && memcmp(unq, rel, rlen) == 0 &&
                            (ulen == rlen || unq[rlen] == '/')) {
                            cands[offset + idx].has_tracked = true;
                        }
                    }
                }
                p = nl + 1;
            }
        }

        free(stdout_buf);
        offset += chunk;
    }
}

/* ============================================================================
 * Worktree Size, Build Artifact, and Recency Measurement
 * ============================================================================
 */

static DwNodeId dw_find_node_in_tree(const DwTree *tree,
                                     const char *norm_tree_root,
                                     const char *norm_path) {
    if (tree == NULL || tree->count == 0u || norm_path == NULL || norm_path[0] == '\0') {
        return DW_NODE_NONE;
    }
    DwNodeId found = DW_NODE_NONE;
    if (dw_tree_find_by_path(tree, norm_path, &found) == DW_OK && found != DW_NODE_NONE) {
        return found;
    }
    /* Remap canonicalized root prefix (e.g. /private/tmp -> /tmp) to tree->root_path. */
    if (norm_tree_root != NULL && norm_tree_root[0] != '\0' &&
        strcmp(norm_tree_root, tree->root_path) != 0) {
        if (strcmp(norm_path, norm_tree_root) == 0) {
            return 0u;
        }
        if (dw_path_is_strict_subpath(norm_tree_root, norm_path)) {
            size_t nlen = strlen(norm_tree_root);
            const char *suffix = norm_path + nlen;
            while (*suffix == '/') {
                suffix++;
            }
            char remapped[DW_PATH_MAX];
            if (dw_join_path(remapped, sizeof(remapped), tree->root_path, suffix) &&
                dw_tree_find_by_path(tree, remapped, &found) == DW_OK &&
                found != DW_NODE_NONE) {
                return found;
            }
        }
    }
    return DW_NODE_NONE;
}

static bool dw_tree_build_rel_path(const DwTree *tree,
                                   DwNodeId root_id,
                                   DwNodeId target_id,
                                   char *out_buf,
                                   size_t out_cap) {
    if (tree == NULL || out_buf == NULL || out_cap == 0u ||
        target_id == DW_NODE_NONE || target_id == root_id || target_id >= tree->count) {
        return false;
    }
    DwNodeId chain[128];
    size_t depth = 0u;
    DwNodeId cur = target_id;
    while (cur != DW_NODE_NONE && cur != root_id && cur < tree->count) {
        if (depth >= 128u) {
            return false;
        }
        chain[depth++] = cur;
        cur = dw_tree_parent(tree, cur);
    }
    if (cur != root_id || depth == 0u) {
        return false;
    }
    size_t pos = 0u;
    for (size_t idx = depth; idx > 0u; idx--) {
        const char *seg = dw_tree_node_name(tree, chain[idx - 1u]);
        if (seg == NULL) {
            return false;
        }
        size_t slen = strlen(seg);
        if (pos > 0u) {
            if (pos + 1u >= out_cap) {
                return false;
            }
            out_buf[pos++] = '/';
        }
        if (pos + slen >= out_cap) {
            return false;
        }
        memcpy(out_buf + pos, seg, slen);
        pos += slen;
    }
    out_buf[pos] = '\0';
    return true;
}

static bool dw_path_set_matches_or_ancestor(const DwPathSet *set, const char *rel_dir) {
    if (set == NULL || set->count == 0u || rel_dir == NULL || rel_dir[0] == '\0') {
        return false;
    }
    if (dw_path_set_contains(set, rel_dir)) {
        return true;
    }
    char prefix[DW_PATH_MAX];
    dw_copy_str(prefix, sizeof(prefix), rel_dir);
    for (;;) {
        char *slash = strrchr(prefix, '/');
        if (slash == NULL) {
            break;
        }
        *slash = '\0';
        if (prefix[0] == '\0') {
            break;
        }
        if (dw_path_set_contains(set, prefix)) {
            return true;
        }
    }
    return false;
}

/*
 * Zero-subprocess artifact verification during dw_worktree_scan():
 * - When git status was collected (has_status_set == true), checks the
 *   already-captured untracked/ignored directory set in O(depth) memory lookups.
 * - Otherwise (main checkout / orphaned worktree), allows unambiguous caches
 *   and manifest-corroborated ecosystem build directories.
 */
static bool dw_is_untracked_artifact_fast(const DwPathSet *untracked_dirs,
                                          bool has_status_set,
                                          const char *wt_path,
                                          const char *parent_dir,
                                          const char *rel_dir,
                                          const char *dir_name) {
    if (dir_name == NULL || dir_name[0] == '\0') {
        return false;
    }
    if (has_status_set) {
        return dw_path_set_matches_or_ancestor(untracked_dirs, rel_dir);
    }
    if (dw_is_unambiguous_cache_dir(dir_name)) {
        return true;
    }
    if (strcmp(dir_name, "target") == 0 ||
        strcmp(dir_name, ".build") == 0 ||
        strcmp(dir_name, ".gradle") == 0 ||
        strcmp(dir_name, "Pods") == 0 ||
        strcmp(dir_name, ".venv") == 0) {
        return dw_artifact_has_manifest(
            parent_dir != NULL ? parent_dir : wt_path, wt_path, dir_name);
    }
    if (strcmp(dir_name, "dist") == 0) {
        static const char *const k_dist_manifests[] = {
            "package.json", "pyproject.toml", "Cargo.toml", "tsconfig.json"
        };
        const char *pdir = (parent_dir != NULL) ? parent_dir : wt_path;
        return dw_dir_has_any_file(pdir, k_dist_manifests,
                                   sizeof(k_dist_manifests) / sizeof(k_dist_manifests[0])) ||
               (wt_path != NULL &&
                dw_dir_has_any_file(wt_path, k_dist_manifests,
                                    sizeof(k_dist_manifests) / sizeof(k_dist_manifests[0])));
    }
    return false;
}

/* Iterative DwTree subtree walk for build_artifacts_bytes and non-artifact max mtime. */
static void dw_measure_worktree_from_tree(const DwTree *tree,
                                          DwNodeId root_id,
                                          const char *wt_path,
                                          const DwPathSet *untracked_dirs,
                                          bool has_status_set,
                                          DwWorktreeMetrics *out_metrics) {
    memset(out_metrics, 0, sizeof(*out_metrics));
    if (tree == NULL || root_id == DW_NODE_NONE || root_id >= tree->count) {
        return;
    }

    out_metrics->total_bytes = dw_tree_subtree_alloc(tree, root_id);
    int64_t max_non_artifact_mtime = 0;

    size_t stack_cap = 128u;
    size_t stack_len = 0u;
    DwNodeId *stack = (DwNodeId *)malloc(stack_cap * sizeof(DwNodeId));
    if (stack == NULL) {
        out_metrics->last_modified_epoch = dw_tree_mtime(tree, root_id);
        return;
    }

    for (DwNodeId ch = dw_tree_first_child(tree, root_id);
         ch != DW_NODE_NONE;
         ch = dw_tree_next_sibling(tree, ch)) {
        if (stack_len >= stack_cap) {
            size_t next_cap = stack_cap * 2u;
            DwNodeId *grown = (DwNodeId *)realloc(stack, next_cap * sizeof(DwNodeId));
            if (grown == NULL) {
                break;
            }
            stack = grown;
            stack_cap = next_cap;
        }
        stack[stack_len++] = ch;
    }

    while (stack_len > 0u) {
        DwNodeId nid = stack[--stack_len];
        if (nid >= tree->count || (dw_tree_flags(tree, nid) & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        const char *name = dw_tree_node_name(tree, nid);
        if (name == NULL) {
            continue;
        }
        if (strcmp(name, ".git") == 0) {
            continue;
        }
        if ((dw_tree_flags(tree, nid) & DW_FLAG_DIR) != 0u) {
            if (dw_is_measured_artifact_dir(name)) {
                char rel_dir[DW_PATH_MAX];
                char parent_full[DW_PATH_MAX];
                const char *parent_ptr = wt_path;
                bool has_rel = dw_tree_build_rel_path(tree, root_id, nid, rel_dir, sizeof(rel_dir));
                if (dw_tree_parent(tree, nid) != DW_NODE_NONE &&
                    dw_tree_build_path(tree, dw_tree_parent(tree, nid),
                                       parent_full, sizeof(parent_full), NULL) == DW_OK) {
                    parent_ptr = parent_full;
                }
                if (has_rel &&
                    dw_is_untracked_artifact_fast(
                        untracked_dirs, has_status_set, wt_path, parent_ptr, rel_dir, name)) {
                    out_metrics->build_artifacts_bytes += dw_tree_subtree_alloc(tree, nid);
                    continue; /* Do not descend inside verified artifact dir */
                }
            }
            for (DwNodeId ch = dw_tree_first_child(tree, nid);
                 ch != DW_NODE_NONE;
                 ch = dw_tree_next_sibling(tree, ch)) {
                if (stack_len >= stack_cap) {
                    size_t next_cap = stack_cap * 2u;
                    DwNodeId *grown = (DwNodeId *)realloc(stack, next_cap * sizeof(DwNodeId));
                    if (grown == NULL) {
                        break;
                    }
                    stack = grown;
                    stack_cap = next_cap;
                }
                stack[stack_len++] = ch;
            }
        } else if ((dw_tree_flags(tree, nid) & DW_FLAG_SYMLINK) == 0u) {
            if (dw_tree_mtime(tree, nid) > max_non_artifact_mtime) {
                max_non_artifact_mtime = dw_tree_mtime(tree, nid);
            }
        }
    }

    free(stack);
    if (max_non_artifact_mtime > 0) {
        out_metrics->last_modified_epoch = max_non_artifact_mtime;
    } else {
        out_metrics->last_modified_epoch = dw_tree_mtime(tree, root_id);
    }
}

/* Bounded iterative filesystem walk when worktree is outside DwTree. */
static void dw_measure_worktree_from_fs(const char *wt_path,
                                        const DwPathSet *untracked_dirs,
                                        bool has_status_set,
                                        bool check_artifacts,
                                        DW_ATOMIC_I32 *cancel_flag,
                                        DwWorktreeMetrics *out_metrics) {
    memset(out_metrics, 0, sizeof(*out_metrics));
    if (wt_path == NULL || wt_path[0] == '\0' || dw_wt_is_cancelled(cancel_flag)) {
        return;
    }

    int64_t root_mtime = 0;
    bool root_dataless = false;
    DwFsKind root_kind = dw_fs_lstat_detail(
        wt_path, NULL, &root_mtime, &root_dataless, NULL, NULL, NULL);
    if (root_kind != DW_FS_DIR || root_dataless) {
        return;
    }

    size_t stack_cap = 128u;
    size_t stack_len = 0u;
    DwDirFrame *stack = (DwDirFrame *)calloc(stack_cap, sizeof(DwDirFrame));
    if (stack == NULL) {
        out_metrics->last_modified_epoch = root_mtime;
        return;
    }

    size_t wlen_trimmed = dw_trimmed_path_len(wt_path);
    size_t wlen = strlen(wt_path);
    char *wcopy = (char *)malloc(wlen + 1u);
    if (wcopy == NULL) {
        free(stack);
        out_metrics->last_modified_epoch = root_mtime;
        return;
    }
    memcpy(wcopy, wt_path, wlen + 1u);
    stack[stack_len].path = wcopy;
    stack[stack_len].depth = 0u;
    stack[stack_len].in_artifact = false;
    stack_len++;

    DwInoSet hardlinks;
    memset(&hardlinks, 0, sizeof(hardlinks));

    uint32_t visited = 0u;
    int64_t max_non_artifact_mtime = 0;

    while (stack_len > 0u && visited < DW_WT_WALK_MAX_ENTRIES &&
           !dw_wt_is_cancelled(cancel_flag)) {
        DwDirFrame cur = stack[--stack_len];

#if defined(_WIN32)
        char pattern[DW_PATH_MAX];
        if (dw_join_path(pattern, sizeof(pattern), cur.path, "*")) {
            WIN32_FIND_DATAA ffd;
            HANDLE hfind = FindFirstFileA(pattern, &ffd);
            if (hfind != INVALID_HANDLE_VALUE) {
                do {
                    const char *name = ffd.cFileName;
                    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                        continue;
                    }
                    visited++;
                    if (visited >= DW_WT_WALK_MAX_ENTRIES) {
                        break;
                    }
                    if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                        continue;
                    }
                    bool is_offline = (ffd.dwFileAttributes & FILE_ATTRIBUTE_OFFLINE) != 0u;
                    bool is_dir = (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
                    if (is_offline) {
                        continue;
                    }
                    if (is_dir) {
                        if (strcmp(name, ".git") == 0) {
                            continue;
                        }
                        if (cur.depth < DW_WT_WALK_MAX_DEPTH) {
                            char child[DW_PATH_MAX];
                            if (dw_join_path(child, sizeof(child), cur.path, name)) {
                                bool child_in_art = cur.in_artifact;
                                if (check_artifacts && !child_in_art &&
                                    dw_is_measured_artifact_dir(name)) {
                                    const char *rel =
                                        dw_rel_subpath_ptr(wt_path, wlen_trimmed, child);
                                    child_in_art = dw_is_untracked_artifact_fast(
                                        untracked_dirs, has_status_set, wt_path, cur.path, rel,
                                        name);
                                }
                                if (stack_len >= stack_cap) {
                                    size_t next_cap = stack_cap * 2u;
                                    DwDirFrame *grown = (DwDirFrame *)realloc(
                                        stack, next_cap * sizeof(DwDirFrame));
                                    if (grown == NULL) {
                                        break;
                                    }
                                    stack = grown;
                                    stack_cap = next_cap;
                                }
                                size_t clen = strlen(child);
                                char *ccopy = (char *)malloc(clen + 1u);
                                if (ccopy != NULL) {
                                    memcpy(ccopy, child, clen + 1u);
                                    stack[stack_len].path = ccopy;
                                    stack[stack_len].depth = cur.depth + 1u;
                                    stack[stack_len].in_artifact = child_in_art;
                                    stack_len++;
                                }
                            }
                        }
                    } else {
                        ULARGE_INTEGER fsz;
                        fsz.LowPart = ffd.nFileSizeLow;
                        fsz.HighPart = ffd.nFileSizeHigh;
                        uint64_t bytes = (uint64_t)fsz.QuadPart;
                        out_metrics->total_bytes += bytes;
                        if (cur.in_artifact) {
                            out_metrics->build_artifacts_bytes += bytes;
                        } else if (strcmp(name, ".git") != 0) {
                            ULARGE_INTEGER ull;
                            ull.LowPart = ffd.ftLastWriteTime.dwLowDateTime;
                            ull.HighPart = ffd.ftLastWriteTime.dwHighDateTime;
                            if (ull.QuadPart > 116444736000000000ULL) {
                                int64_t mt =
                                    (int64_t)((ull.QuadPart - 116444736000000000ULL) / 10000000ULL);
                                if (mt > max_non_artifact_mtime) {
                                    max_non_artifact_mtime = mt;
                                }
                            }
                        }
                    }
                } while (FindNextFileA(hfind, &ffd));
                FindClose(hfind);
            }
        }
#else
        DIR *dp = opendir(cur.path);
        if (dp != NULL) {
            int dfd = dirfd(dp);
            struct dirent *de = NULL;
            while ((de = readdir(dp)) != NULL) {
                const char *name = de->d_name;
                if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
                    continue;
                }
                visited++;
                if (visited >= DW_WT_WALK_MAX_ENTRIES) {
                    break;
                }
                struct stat sb;
                int dw_rc = -1;
                if (dfd >= 0) {
                    dw_rc = fstatat(dfd, name, &sb, AT_SYMLINK_NOFOLLOW);
                } else {
                    char fallback_child[DW_PATH_MAX];
                    if (dw_join_path(fallback_child, sizeof(fallback_child), cur.path, name)) {
                        dw_rc = lstat(fallback_child, &sb);
                    }
                }
                if (dw_rc != 0) {
                    continue;
                }
                bool dataless = false;
#  if defined(SF_DATALESS)
                if ((sb.st_flags & SF_DATALESS) != 0u) {
                    dataless = true;
                }
#  endif
                if (S_ISLNK(sb.st_mode) || dataless) {
                    continue;
                }
                if (S_ISDIR(sb.st_mode)) {
                    if (strcmp(name, ".git") == 0) {
                        continue;
                    }
                    if (cur.depth < DW_WT_WALK_MAX_DEPTH) {
                        char child[DW_PATH_MAX];
                        if (!dw_join_path(child, sizeof(child), cur.path, name)) {
                            continue;
                        }
                        bool child_in_art = cur.in_artifact;
                        if (check_artifacts && !child_in_art &&
                            dw_is_measured_artifact_dir(name)) {
                            const char *rel = dw_rel_subpath_ptr(wt_path, wlen_trimmed, child);
                            child_in_art = dw_is_untracked_artifact_fast(
                                untracked_dirs, has_status_set, wt_path, cur.path, rel, name);
                        }
                        if (stack_len >= stack_cap) {
                            size_t next_cap = stack_cap * 2u;
                            DwDirFrame *grown = (DwDirFrame *)realloc(
                                stack, next_cap * sizeof(DwDirFrame));
                            if (grown == NULL) {
                                break;
                            }
                            stack = grown;
                            stack_cap = next_cap;
                        }
                        size_t clen = strlen(child);
                        char *ccopy = (char *)malloc(clen + 1u);
                        if (ccopy != NULL) {
                            memcpy(ccopy, child, clen + 1u);
                            stack[stack_len].path = ccopy;
                            stack[stack_len].depth = cur.depth + 1u;
                            stack[stack_len].in_artifact = child_in_art;
                            stack_len++;
                        }
                    }
                } else if (S_ISREG(sb.st_mode)) {
                    uint64_t fbytes = (sb.st_blocks > 0) ? ((uint64_t)sb.st_blocks * 512ULL) : 0u;
                    bool count_bytes = true;
                    if (sb.st_nlink > 1u &&
                        !dw_ino_set_insert(&hardlinks, (uint64_t)sb.st_dev, (uint64_t)sb.st_ino)) {
                        count_bytes = false;
                    }
                    if (count_bytes) {
                        out_metrics->total_bytes += fbytes;
                        if (cur.in_artifact) {
                            out_metrics->build_artifacts_bytes += fbytes;
                        }
                    }
                    int64_t fmtime = (int64_t)sb.st_mtime;
                    if (!cur.in_artifact && strcmp(name, ".git") != 0 &&
                        fmtime > max_non_artifact_mtime) {
                        max_non_artifact_mtime = fmtime;
                    }
                }
            }
            closedir(dp);
        }
#endif
        free(cur.path);
    }

    while (stack_len > 0u) {
        free(stack[--stack_len].path);
    }
    free(stack);
    dw_ino_set_destroy(&hardlinks);

    if (max_non_artifact_mtime > 0) {
        out_metrics->last_modified_epoch = max_non_artifact_mtime;
    } else {
        out_metrics->last_modified_epoch = root_mtime;
    }
}

static uint64_t dw_fs_measure_dir_bytes(const char *dir_path) {
    DwWorktreeMetrics metrics;
    dw_measure_worktree_from_fs(dir_path, NULL, false, false, NULL, &metrics);
    return metrics.total_bytes;
}

/* ============================================================================
 * Discovery Walkers (DwTree + Known Agent Roots + Repo Local Worktree Dirs)
 * ============================================================================
 */

static void dw_scan_dir_for_git_roots(const char *root_dir,
                                      uint32_t max_depth,
                                      DwPathSet *repo_set,
                                      DwPathSet *wt_candidate_set,
                                      DW_ATOMIC_I32 *cancel_flag) {
    if (root_dir == NULL || root_dir[0] == '\0' || dw_wt_is_cancelled(cancel_flag) ||
        !dw_fs_exists_dir(root_dir)) {
        return;
    }

    size_t stack_cap = 64u;
    size_t stack_len = 0u;
    DwDirFrame *stack = (DwDirFrame *)calloc(stack_cap, sizeof(DwDirFrame));
    if (stack == NULL) {
        return;
    }

    char norm_root[DW_PATH_MAX];
    if (!dw_normalize_path(root_dir, norm_root, sizeof(norm_root))) {
        free(stack);
        return;
    }

    size_t rlen = strlen(norm_root);
    char *rcopy = (char *)malloc(rlen + 1u);
    if (rcopy == NULL) {
        free(stack);
        return;
    }
    memcpy(rcopy, norm_root, rlen + 1u);
    stack[stack_len].path = rcopy;
    stack[stack_len].depth = 0u;
    stack[stack_len].in_artifact = false;
    stack_len++;

    uint32_t visited = 0u;
    while (stack_len > 0u && visited < 8192u && !dw_wt_is_cancelled(cancel_flag)) {
        DwDirFrame cur = stack[--stack_len];

        /* Check if this directory itself is a git repo or linked worktree. */
        if (cur.depth > 0u) {
            char dot_git[DW_PATH_MAX];
            if (dw_join_path(dot_git, sizeof(dot_git), cur.path, ".git")) {
                DwFsKind gkind = dw_fs_lstat_detail(
                    dot_git, NULL, NULL, NULL, NULL, NULL, NULL);
                if (gkind == DW_FS_DIR) {
                    (void)dw_path_set_add(repo_set, cur.path, NULL);
                    free(cur.path);
                    continue;
                }
                if (gkind == DW_FS_FILE) {
                    (void)dw_path_set_add(wt_candidate_set, cur.path, NULL);
                    free(cur.path);
                    continue;
                }
            }
        }

        if (cur.depth >= max_depth) {
            free(cur.path);
            continue;
        }

#if defined(_WIN32)
        char pattern[DW_PATH_MAX];
        if (dw_join_path(pattern, sizeof(pattern), cur.path, "*")) {
            WIN32_FIND_DATAA ffd;
            HANDLE hfind = FindFirstFileA(pattern, &ffd);
            if (hfind != INVALID_HANDLE_VALUE) {
                do {
                    const char *name = ffd.cFileName;
                    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                        strcmp(name, ".git") == 0 || dw_is_measured_artifact_dir(name)) {
                        continue;
                    }
                    if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
                        (ffd.dwFileAttributes & FILE_ATTRIBUTE_OFFLINE) != 0u ||
                        (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                        continue;
                    }
                    visited++;
                    char child[DW_PATH_MAX];
                    if (dw_join_path(child, sizeof(child), cur.path, name)) {
                        if (stack_len >= stack_cap) {
                            size_t next_cap = stack_cap * 2u;
                            DwDirFrame *grown = (DwDirFrame *)realloc(
                                stack, next_cap * sizeof(DwDirFrame));
                            if (grown == NULL) {
                                break;
                            }
                            stack = grown;
                            stack_cap = next_cap;
                        }
                        size_t clen = strlen(child);
                        char *ccopy = (char *)malloc(clen + 1u);
                        if (ccopy != NULL) {
                            memcpy(ccopy, child, clen + 1u);
                            stack[stack_len].path = ccopy;
                            stack[stack_len].depth = cur.depth + 1u;
                            stack[stack_len].in_artifact = false;
                            stack_len++;
                        }
                    }
                } while (FindNextFileA(hfind, &ffd));
                FindClose(hfind);
            }
        }
#else
        DIR *dp = opendir(cur.path);
        if (dp != NULL) {
            struct dirent *de = NULL;
            while ((de = readdir(dp)) != NULL) {
                const char *name = de->d_name;
                if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                    strcmp(name, ".git") == 0 || dw_is_measured_artifact_dir(name)) {
                    continue;
                }
                char child[DW_PATH_MAX];
                if (!dw_join_path(child, sizeof(child), cur.path, name)) {
                    continue;
                }
                bool dataless = false;
                DwFsKind ckind = dw_fs_lstat_detail(
                    child, NULL, NULL, &dataless, NULL, NULL, NULL);
                if (ckind != DW_FS_DIR || dataless) {
                    continue;
                }
                visited++;
                if (stack_len >= stack_cap) {
                    size_t next_cap = stack_cap * 2u;
                    DwDirFrame *grown = (DwDirFrame *)realloc(
                        stack, next_cap * sizeof(DwDirFrame));
                    if (grown == NULL) {
                        break;
                    }
                    stack = grown;
                    stack_cap = next_cap;
                }
                size_t clen = strlen(child);
                char *ccopy = (char *)malloc(clen + 1u);
                if (ccopy != NULL) {
                    memcpy(ccopy, child, clen + 1u);
                    stack[stack_len].path = ccopy;
                    stack[stack_len].depth = cur.depth + 1u;
                    stack[stack_len].in_artifact = false;
                    stack_len++;
                }
            }
            closedir(dp);
        }
#endif
        free(cur.path);
    }

    while (stack_len > 0u) {
        free(stack[--stack_len].path);
    }
    free(stack);
}

static void dw_discover_from_tree(const DwTree *tree,
                                  DwPathSet *repo_set,
                                  DwPathSet *wt_candidate_set,
                                  DW_ATOMIC_I32 *cancel_flag) {
    if (tree == NULL || tree->count == 0u || dw_wt_is_cancelled(cancel_flag)) {
        return;
    }

    char path_buf[DW_PATH_MAX];
    char norm_buf[DW_PATH_MAX];

    /* Check scan root itself directly on disk in case flags were not set. */
    if (tree->root_path[0] != '\0') {
        char root_dot_git[DW_PATH_MAX];
        if (dw_join_path(root_dot_git, sizeof(root_dot_git), tree->root_path, ".git")) {
            DwFsKind rkind = dw_fs_lstat_detail(
                root_dot_git, NULL, NULL, NULL, NULL, NULL, NULL);
            if (dw_normalize_path(tree->root_path, norm_buf, sizeof(norm_buf))) {
                if (rkind == DW_FS_DIR) {
                    (void)dw_path_set_add(repo_set, norm_buf, NULL);
                } else if (rkind == DW_FS_FILE) {
                    (void)dw_path_set_add(wt_candidate_set, norm_buf, NULL);
                }
            }
        }
    }

    for (uint32_t nid = 0u; nid < tree->count; nid++) {
        if ((nid & 4095u) == 0u && dw_wt_is_cancelled(cancel_flag)) {
            return;
        }
        uint32_t fl = dw_tree_flags(tree, nid);
        if ((fl & (DW_FLAG_DELETED | DW_FLAG_SYMLINK)) != 0u) {
            continue;
        }
        if ((fl & DW_FLAG_DIR) != 0u) {
            if ((fl & DW_FLAG_GIT_REPO) != 0u) {
                if (dw_tree_build_path(tree, nid, path_buf, sizeof(path_buf), NULL) == DW_OK &&
                    dw_normalize_path(path_buf, norm_buf, sizeof(norm_buf))) {
                    (void)dw_path_set_add(repo_set, norm_buf, NULL);
                }
            }
            if ((fl & DW_FLAG_GIT_WORKTREE) != 0u) {
                if (dw_tree_build_path(tree, nid, path_buf, sizeof(path_buf), NULL) == DW_OK &&
                    dw_normalize_path(path_buf, norm_buf, sizeof(norm_buf))) {
                    (void)dw_path_set_add(wt_candidate_set, norm_buf, NULL);
                }
            }
            /* Fallback when scanner backend did not populate DW_FLAG_GIT_*. */
            const char *name = dw_tree_node_name(tree, nid);
            if (name != NULL && strcmp(name, ".git") == 0 && dw_tree_parent(tree, nid) != DW_NODE_NONE) {
                if (dw_tree_build_path(
                        tree, dw_tree_parent(tree, nid), path_buf, sizeof(path_buf), NULL) == DW_OK &&
                    dw_normalize_path(path_buf, norm_buf, sizeof(norm_buf))) {
                    (void)dw_path_set_add(repo_set, norm_buf, NULL);
                }
            }
        } else if ((fl & DW_FLAG_SYMLINK) == 0u) {
            const char *name = dw_tree_node_name(tree, nid);
            if (name != NULL && strcmp(name, ".git") == 0 && dw_tree_parent(tree, nid) != DW_NODE_NONE) {
                if (dw_tree_build_path(
                        tree, dw_tree_parent(tree, nid), path_buf, sizeof(path_buf), NULL) == DW_OK &&
                    dw_normalize_path(path_buf, norm_buf, sizeof(norm_buf))) {
                    (void)dw_path_set_add(wt_candidate_set, norm_buf, NULL);
                }
            }
        }
    }
}

/*
 * Only probe a known global agent root when tree == NULL or when the scanned
 * root is equal to or an ancestor of that agent root (e.g. "/", "~", "~/.codex").
 * When the scanned root is strictly inside an agent root, dw_discover_from_tree
 * already covers it without leaking sibling worktrees.
 */
static bool dw_should_probe_agent_root(const char *norm_tree_root, const char *agent_root) {
    if (agent_root == NULL || agent_root[0] == '\0') {
        return false;
    }
    if (norm_tree_root == NULL || norm_tree_root[0] == '\0') {
        return true;
    }
    char norm_agent[DW_PATH_MAX];
    if (!dw_normalize_path(agent_root, norm_agent, sizeof(norm_agent))) {
        return false;
    }
    if (strcmp(norm_tree_root, norm_agent) == 0) {
        return true;
    }
    return dw_path_is_strict_subpath(norm_tree_root, norm_agent);
}

static void dw_discover_known_agent_roots(const char *norm_tree_root,
                                          DwPathSet *repo_set,
                                          DwPathSet *wt_candidate_set,
                                          DW_ATOMIC_I32 *cancel_flag) {
    if (dw_wt_is_cancelled(cancel_flag)) {
        return;
    }
    const char *codex_home = getenv("CODEX_HOME");
    if (codex_home != NULL && codex_home[0] != '\0') {
        char codex_wt[DW_PATH_MAX];
        if (dw_join_path(codex_wt, sizeof(codex_wt), codex_home, "worktrees") &&
            dw_should_probe_agent_root(norm_tree_root, codex_wt)) {
            dw_scan_dir_for_git_roots(
                codex_wt, DW_WT_AGENT_SCAN_DEPTH, repo_set, wt_candidate_set, cancel_flag);
        }
    }

    char home[DW_PATH_MAX];
    if (!dw_get_home_dir(home, sizeof(home))) {
        return;
    }

    static const char *const k_rel_roots[] = {
        ".codex/worktrees",
        ".cursor/worktrees",
        ".claude/worktrees",
        ".gemini/antigravity/worktrees",
        ".worktrees"
    };

    char root_cand[DW_PATH_MAX];
    for (size_t idx = 0u; idx < sizeof(k_rel_roots) / sizeof(k_rel_roots[0]); idx++) {
        if (dw_wt_is_cancelled(cancel_flag)) {
            return;
        }
        if (dw_join_path(root_cand, sizeof(root_cand), home, k_rel_roots[idx]) &&
            dw_should_probe_agent_root(norm_tree_root, root_cand)) {
            dw_scan_dir_for_git_roots(
                root_cand, DW_WT_AGENT_SCAN_DEPTH, repo_set, wt_candidate_set, cancel_flag);
        }
    }
}

static void dw_discover_repo_local_worktree_dirs(const char *base_dir,
                                                 DwPathSet *repo_set,
                                                 DwPathSet *wt_candidate_set,
                                                 DW_ATOMIC_I32 *cancel_flag) {
    if (base_dir == NULL || base_dir[0] == '\0' || dw_wt_is_cancelled(cancel_flag)) {
        return;
    }
    char sub[DW_PATH_MAX];
    if (dw_join_path(sub, sizeof(sub), base_dir, ".claude/worktrees")) {
        dw_scan_dir_for_git_roots(sub, 2u, repo_set, wt_candidate_set, cancel_flag);
    }
    if (!dw_wt_is_cancelled(cancel_flag) &&
        dw_join_path(sub, sizeof(sub), base_dir, ".worktrees")) {
        dw_scan_dir_for_git_roots(sub, 2u, repo_set, wt_candidate_set, cancel_flag);
    }
}

/* ============================================================================
 * 3-State Safety FSM Classification and List Management
 * ============================================================================
 */

static DwError dw_worktree_list_reserve(DwWorktreeList *list, uint32_t needed) {
    if (needed <= list->capacity) {
        return DW_OK;
    }
    DwWorktreeItem *grown =
        (DwWorktreeItem *)realloc(list->items, (size_t)needed * sizeof(DwWorktreeItem));
    if (grown == NULL) {
        return DW_ERR_OOM;
    }
    list->items = grown;
    list->capacity = needed;
    return DW_OK;
}

static int dw_status_sort_rank(const DwWorktreeItem *item) {
    if (item->status == DW_WT_SAFE_REMOVE) {
        return 0;
    }
    if (item->status == DW_WT_NEEDS_DECISION) {
        return 1;
    }
    return item->is_main ? 3 : 2;
}

static int dw_worktree_item_cmp(const void *lhs, const void *rhs) {
    const DwWorktreeItem *a = (const DwWorktreeItem *)lhs;
    const DwWorktreeItem *b = (const DwWorktreeItem *)rhs;
    int ra = dw_status_sort_rank(a);
    int rb = dw_status_sort_rank(b);
    if (ra != rb) {
        return (ra < rb) ? -1 : 1;
    }
    if (a->total_bytes != b->total_bytes) {
        return (a->total_bytes > b->total_bytes) ? -1 : 1;
    }
    return strcmp(a->worktree_path, b->worktree_path);
}

static void dw_classify_worktree_fsm(DwWorktreeItem *item,
                                     const DwPorcelainEntry *porcelain,
                                     int64_t now_epoch,
                                     int64_t active_recency_seconds) {
    item->reason[0] = '\0';
    if (!item->is_main && (item->scan_root[0] == '\0' ||
        !dw_path_is_strict_subpath(item->scan_root, item->worktree_path) ||
        dw_platform_is_protected_path(item->worktree_path))) {
        item->status = DW_WT_NEEDS_DECISION;
        dw_copy_str(item->reason, sizeof(item->reason), "Protected Or Outside Cleanup Scope");
        return;
    }
    if (item->verification_incomplete || item->is_prunable) {
        item->status = DW_WT_NEEDS_DECISION;
        dw_copy_str(item->reason, sizeof(item->reason),
                    item->is_prunable ? "Stale Metadata Requires Manual Review" : "Incomplete Safety Check");
        return;
    }

    /* 1. Main checkout is always KEEP_ACTIVE. */
    if (item->is_main) {
        item->status = DW_WT_KEEP_ACTIVE;
        if (porcelain != NULL && porcelain->is_bare) {
            dw_copy_str(item->reason, sizeof(item->reason), "Bare Repository Root");
        } else {
            dw_copy_str(item->reason, sizeof(item->reason), "Main Repository Checkout");
        }
        return;
    }

    /* 2. Locked worktrees are always KEEP_ACTIVE (even if directory is missing). */
    if (item->is_locked) {
        item->status = DW_WT_KEEP_ACTIVE;
        if (porcelain != NULL && porcelain->lock_reason[0] != '\0') {
            dw_set_msg(item->reason, sizeof(item->reason),
                       "Worktree Locked (%s)", porcelain->lock_reason);
        } else {
            dw_copy_str(item->reason, sizeof(item->reason), "Worktree Locked");
        }
        return;
    }

    /* Active processes block cleanup. */
    if (item->has_active_process) {
        item->status = DW_WT_KEEP_ACTIVE;
        dw_copy_str(item->reason, sizeof(item->reason),
                    "Active Process Inside Worktree");
        return;
    }

    /* 5. Orphaned .git pointer always needs human decision. */
    if (item->is_orphaned) {
        item->status = DW_WT_NEEDS_DECISION;
        dw_append_reason(item->reason, sizeof(item->reason),
                         "Orphaned Worktree (Missing Gitdir)");
        if (item->has_ignored_secrets) {
            dw_append_reason(item->reason, sizeof(item->reason),
                             "Ignored Secrets Present");
        }
        return;
    }

    /* 6. Non-artifact file modified within recency window is KEEP_ACTIVE. */
    bool is_recent = false;
    if (active_recency_seconds > 0 && item->last_modified_epoch > 0) {
        int64_t age = now_epoch - item->last_modified_epoch;
        if (age < active_recency_seconds) {
            is_recent = true;
        }
    }
    if (is_recent) {
        item->status = DW_WT_KEEP_ACTIVE;
        int64_t hours = active_recency_seconds / 3600;
        if (hours > 0) {
            dw_set_msg(item->reason, sizeof(item->reason),
                       "Recently Modified (Within %" PRId64 "h)", hours);
        } else {
            dw_set_msg(item->reason, sizeof(item->reason),
                       "Recently Modified (Within %" PRId64 "s)",
                       active_recency_seconds);
        }
        return;
    }

    /* 7. Dirty tree, ignored secrets, or unmerged/detached unique commits -> NEEDS_DECISION. */
    if (item->is_dirty || item->has_ignored_secrets || !item->is_merged) {
        item->status = DW_WT_NEEDS_DECISION;
        if (item->is_dirty) {
            dw_append_reason(item->reason, sizeof(item->reason), "Dirty Working Tree");
        }
        if (item->has_ignored_secrets) {
            dw_append_reason(item->reason, sizeof(item->reason),
                             "Ignored Secrets Present");
        }
        if (!item->is_merged) {
            if (strcmp(item->branch, "(detached)") == 0) {
                dw_append_reason(item->reason, sizeof(item->reason),
                                 "Detached HEAD With Unmerged Commits");
            } else {
                dw_append_reason(item->reason, sizeof(item->reason),
                                 "Unmerged Commits");
            }
        }
        return;
    }

    /* 8. Verified clean, unlocked, non-main, non-orphan, no secrets, merged, inactive -> SAFE_REMOVE. */
    item->status = DW_WT_SAFE_REMOVE;
    dw_copy_str(item->reason, sizeof(item->reason),
                "Clean Merged Worktree, No Ignored Secrets");
}

/* ============================================================================
 * Parallel Per-Worktree Inspection Pool
 * ============================================================================
 */

typedef struct DwWorktreeInspectJob {
    bool is_orphaned;
    DwNodeId node_id;
    uint64_t tree_subtree_alloc;
    DwPorcelainEntry porcelain;
    char canonical_repo[DW_PATH_MAX];
    char orphan_wt_path[DW_PATH_MAX];
    uint32_t base_refs_idx;
} DwWorktreeInspectJob;

static int dw_inspect_job_cmp(const void *lhs, const void *rhs) {
    const DwWorktreeInspectJob *a = (const DwWorktreeInspectJob *)lhs;
    const DwWorktreeInspectJob *b = (const DwWorktreeInspectJob *)rhs;
    if (a->tree_subtree_alloc != b->tree_subtree_alloc) {
        return (a->tree_subtree_alloc > b->tree_subtree_alloc) ? -1 : 1;
    }
    const char *pa = a->is_orphaned ? a->orphan_wt_path : a->porcelain.path;
    const char *pb = b->is_orphaned ? b->orphan_wt_path : b->porcelain.path;
    return strcmp(pa, pb);
}

typedef struct DwWorktreePoolCtx {
    const DwTree *tree;
    const char *norm_tree_root;
    const char *git_bin;
    const char *codex_home_norm;
    const DwWorktreeInspectJob *jobs;
    const DwBaseRefList *repo_base_refs;
    size_t job_count;
    DwWorktreeItem *items; /* Disjoint write slot items[idx] per claimed idx */
    DwWorktreeScanOptions cfg;
    int64_t now_epoch;
#if !defined(_WIN32)
    _Atomic size_t next_idx;
#endif
} DwWorktreePoolCtx;

static void dw_worktree_inspect_job(const DwWorktreePoolCtx *ctx, size_t idx) {
    DW_ATOMIC_I32 *cancel = ctx->cfg.cancel_flag;
    if (dw_wt_is_cancelled(cancel)) {
        return;
    }

    const DwWorktreeInspectJob *job = &ctx->jobs[idx];
    DwWorktreeItem *item = &ctx->items[idx];
    memset(item, 0, sizeof(*item));
    dw_copy_str(item->scan_root, sizeof(item->scan_root), ctx->norm_tree_root);

    if (!job->is_orphaned) {
        const DwPorcelainEntry *ent = &job->porcelain;
        const DwBaseRefList *base_refs = &ctx->repo_base_refs[job->base_refs_idx];

        item->node_id = job->node_id;
        dw_copy_str(item->repo_root, sizeof(item->repo_root), job->canonical_repo);
        dw_copy_str(item->worktree_path, sizeof(item->worktree_path), ent->path);
        dw_copy_str(item->branch, sizeof(item->branch),
                    ent->branch_display[0] != '\0' ? ent->branch_display : "(detached)");
        dw_copy_str(item->head_sha, sizeof(item->head_sha), ent->head_sha);
        item->is_main = ent->is_main;
        item->is_locked = ent->is_locked;
        item->is_prunable = ent->is_prunable;
        item->is_orphaned = false;

        bool dir_exists = dw_fs_exists_dir(ent->path);
        if (!item->is_main && !item->is_locked && !dir_exists) {
            item->is_prunable = true;
        }

        dw_detect_agent_origin(item->worktree_path, item->is_main, ctx->codex_home_norm,
                               item->agent_origin, sizeof(item->agent_origin));

        if (dir_exists && !item->is_prunable) {
            DwPathSet untracked_dirs;
            dw_path_set_init(&untracked_dirs);
            bool has_status_set = false;

            if (ctx->cfg.check_active_processes && !item->is_main && !dw_wt_is_cancelled(cancel)) {
                item->has_active_process =
                    dw_platform_path_has_active_process(item->worktree_path);
            }

            if (!item->is_main && !ent->is_bare && !dw_wt_is_cancelled(cancel)) {
                bool dirty = false;
                bool secrets = false;
                DwError st_err = dw_git_check_status_and_secrets(
                    ctx->git_bin, item->worktree_path, &dirty, &secrets,
                    &untracked_dirs, cancel);
                if (st_err == DW_OK) {
                    item->is_dirty = dirty;
                    item->has_ignored_secrets = secrets;
                    has_status_set = true;
                } else if (st_err != DW_ERR_CANCELLED) {
                    /* Fail closed when git status cannot be queried. */
                    item->is_dirty = true;
                    item->verification_incomplete = true;
                }

                if (!dw_wt_is_cancelled(cancel)) {
                    /*
                     * Skip slow patch-ID git cherry on tiny worktrees (< 1 MiB)
                     * while still performing O(1) SHA match and merge-base checks.
                     */
                    bool run_cherry = ctx->cfg.check_cherry_merge;
                    if (run_cherry && item->node_id != DW_NODE_NONE &&
                        (dw_tree_subtree_alloc(ctx->tree, item->node_id) > 0u ||
                         dw_tree_subtree_file_count(ctx->tree, item->node_id) > 0u) &&
                        dw_tree_subtree_alloc(ctx->tree, item->node_id) < DW_WT_CHERRY_MIN_BYTES) {
                        run_cherry = false;
                    }
                    item->is_merged = dw_git_check_merged(
                        ctx->git_bin, job->canonical_repo, ent, base_refs, run_cherry, cancel);
                }
            }

            if (!dw_wt_is_cancelled(cancel)) {
                DwWorktreeMetrics metrics;
                if (item->node_id != DW_NODE_NONE &&
                    (dw_tree_subtree_alloc(ctx->tree, item->node_id) > 0u ||
                     dw_tree_subtree_file_count(ctx->tree, item->node_id) > 0u)) {
                    dw_measure_worktree_from_tree(
                        ctx->tree, item->node_id, item->worktree_path,
                        &untracked_dirs, has_status_set, &metrics);
                } else {
                    dw_measure_worktree_from_fs(
                        item->worktree_path, &untracked_dirs, has_status_set, true,
                        cancel, &metrics);
                }
                item->total_bytes = metrics.total_bytes;
                item->build_artifacts_bytes = metrics.build_artifacts_bytes;
                item->last_modified_epoch = metrics.last_modified_epoch;
            }

            dw_path_set_destroy(&untracked_dirs);
        }

        if (!dw_wt_is_cancelled(cancel)) {
            dw_classify_worktree_fsm(item, ent, ctx->now_epoch, ctx->cfg.active_recency_seconds);
        }
    } else {
        const char *wt_path = job->orphan_wt_path;

        item->node_id = job->node_id;
        dw_copy_str(item->repo_root, sizeof(item->repo_root), job->canonical_repo);
        dw_copy_str(item->worktree_path, sizeof(item->worktree_path), wt_path);
        dw_copy_str(item->branch, sizeof(item->branch), "(orphaned)");
        item->is_orphaned = true;

        dw_detect_agent_origin(item->worktree_path, false, ctx->codex_home_norm,
                               item->agent_origin, sizeof(item->agent_origin));

        if (dw_fs_exists_dir(wt_path) && !dw_wt_is_cancelled(cancel)) {
            DwWorktreeMetrics metrics;
            if (item->node_id != DW_NODE_NONE &&
                (dw_tree_subtree_alloc(ctx->tree, item->node_id) > 0u ||
                 dw_tree_subtree_file_count(ctx->tree, item->node_id) > 0u)) {
                dw_measure_worktree_from_tree(
                    ctx->tree, item->node_id, wt_path, NULL, false, &metrics);
            } else {
                dw_measure_worktree_from_fs(wt_path, NULL, false, true, cancel, &metrics);
            }
            item->total_bytes = metrics.total_bytes;
            item->build_artifacts_bytes = metrics.build_artifacts_bytes;
            item->last_modified_epoch = metrics.last_modified_epoch;

            if (ctx->cfg.check_active_processes && !dw_wt_is_cancelled(cancel)) {
                item->has_active_process = dw_platform_path_has_active_process(wt_path);
            }
            if (!dw_wt_is_cancelled(cancel)) {
                uint32_t remaining = DW_WT_SECRET_MAX_FILES;
                item->verification_incomplete = dw_check_secret_dir(
                    wt_path, DW_WT_SECRET_MAX_DEPTH, &remaining, cancel, &item->has_ignored_secrets) != DW_OK;
            }
        }

        if (!dw_wt_is_cancelled(cancel)) {
            dw_classify_worktree_fsm(item, NULL, ctx->now_epoch, ctx->cfg.active_recency_seconds);
        }
    }

    if (!dw_wt_is_cancelled(cancel)) {
        dw_wt_progress_inc_u32(ctx->cfg.progress_done);
    }
}

#if !defined(_WIN32)
static void *dw_worktree_worker_fn(void *arg) {
    DwWorktreePoolCtx *ctx = (DwWorktreePoolCtx *)arg;
    for (;;) {
        if (dw_wt_is_cancelled(ctx->cfg.cancel_flag)) {
            break;
        }
        size_t idx = atomic_fetch_add_explicit(&ctx->next_idx, 1u, memory_order_relaxed);
        if (idx >= ctx->job_count) {
            break;
        }
        dw_worktree_inspect_job(ctx, idx);
    }
    return NULL;
}
#endif

static bool dw_path_within_root(const char *norm_root, const char *norm_path) {
    if (norm_root == NULL || norm_root[0] == '\0') {
        return true;
    }
    if (norm_path == NULL || norm_path[0] == '\0') {
        return false;
    }
    return (strcmp(norm_root, norm_path) == 0 ||
            dw_path_is_strict_subpath(norm_root, norm_path));
}

static DwError dw_inspect_jobs_push(DwWorktreeInspectJob **jobs,
                                    size_t *count,
                                    size_t *cap,
                                    const DwWorktreeInspectJob *job) {
    if (*count >= *cap) {
        size_t next_cap = (*cap == 0u) ? 16u : (*cap * 2u);
        DwWorktreeInspectJob *grown = (DwWorktreeInspectJob *)realloc(
            *jobs, next_cap * sizeof(DwWorktreeInspectJob));
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        *jobs = grown;
        *cap = next_cap;
    }
    (*jobs)[(*count)++] = *job;
    return DW_OK;
}

static DwError dw_base_ref_array_push(DwBaseRefList **arr,
                                      uint32_t *count,
                                      uint32_t *cap,
                                      const DwBaseRefList *refs,
                                      uint32_t *out_idx) {
    if (*count >= *cap) {
        uint32_t next_cap = (*cap == 0u) ? 8u : (*cap * 2u);
        DwBaseRefList *grown = (DwBaseRefList *)realloc(
            *arr, (size_t)next_cap * sizeof(DwBaseRefList));
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        *arr = grown;
        *cap = next_cap;
    }
    uint32_t idx = (*count)++;
    (*arr)[idx] = *refs;
    *out_idx = idx;
    return DW_OK;
}

/* ============================================================================
 * Public API Implementation
 * ============================================================================
 */

DwWorktreeScanOptions dw_worktree_scan_options_default(void) {
    DwWorktreeScanOptions opts;
    opts.active_recency_seconds = 86400;
    opts.scan_known_agent_roots = true;
    opts.check_active_processes = true;
    opts.check_cherry_merge = true;
    opts.cancel_flag = NULL;
    opts.progress_done = NULL;
    opts.progress_total = NULL;
    return opts;
}

void dw_worktree_list_init(DwWorktreeList *list) {
    if (list == NULL) {
        return;
    }
    memset(list, 0, sizeof(*list));
}

void dw_worktree_list_destroy(DwWorktreeList *list) {
    if (list == NULL) {
        return;
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

DwError dw_worktree_scan(const DwTree *tree,
                         const DwWorktreeScanOptions *opts,
                         DwWorktreeList *out_list) {
    if (out_list == NULL) {
        return DW_ERR_INVALID_ARG;
    }

    if (out_list->items == NULL) {
        out_list->capacity = 0u;
    }
    out_list->count = 0u;
    out_list->total_reclaimable_bytes = 0u;

    DwWorktreeScanOptions cfg = (opts != NULL) ? *opts : dw_worktree_scan_options_default();
    if (cfg.active_recency_seconds < 0) {
        cfg.active_recency_seconds = 0;
    }
    dw_wt_progress_set_u32(cfg.progress_done, 0u);
    dw_wt_progress_set_u32(cfg.progress_total, 0u);

    if (dw_wt_is_cancelled(cfg.cancel_flag)) {
        return DW_ERR_CANCELLED;
    }

    char git_bin[DW_PATH_MAX];
    dw_resolve_git_bin(git_bin, sizeof(git_bin));

    char norm_tree_root[DW_PATH_MAX];
    norm_tree_root[0] = '\0';
    if (tree != NULL) {
        if (tree->is_imported ||
            dw_platform_canonical_path(tree->root_path, norm_tree_root, sizeof(norm_tree_root)) != DW_OK) {
            return DW_ERR_SAFETY_BLOCKED;
        }
    }

    /* Pre-resolve CODEX_HOME once on calling thread so worker threads avoid getenv(). */
    char codex_home_norm[DW_PATH_MAX];
    codex_home_norm[0] = '\0';
    {
        const char *codex_home = getenv("CODEX_HOME");
        if (codex_home != NULL && codex_home[0] != '\0') {
            if (!dw_normalize_path(codex_home, codex_home_norm, sizeof(codex_home_norm))) {
                codex_home_norm[0] = '\0';
            }
        }
    }

    DwPathSet repo_set;
    DwPathSet wt_candidate_set;
    DwPathSet emitted_wt_set;
    dw_path_set_init(&repo_set);
    dw_path_set_init(&wt_candidate_set);
    dw_path_set_init(&emitted_wt_set);

    DwWorktreeInspectJob *jobs = NULL;
    size_t job_count = 0u;
    size_t job_cap = 0u;

    DwBaseRefList *repo_base_refs = NULL;
    uint32_t base_ref_count = 0u;
    uint32_t base_ref_cap = 0u;

    DwError final_err = DW_OK;

    /* Phase 1: Discover candidate repos and linked/orphaned worktrees. */
    if (tree != NULL && !dw_wt_is_cancelled(cfg.cancel_flag)) {
        dw_discover_from_tree(tree, &repo_set, &wt_candidate_set, cfg.cancel_flag);
        if (norm_tree_root[0] != '\0' && !dw_wt_is_cancelled(cfg.cancel_flag)) {
            dw_discover_repo_local_worktree_dirs(
                norm_tree_root, &repo_set, &wt_candidate_set, cfg.cancel_flag);
        }
    }
    if (cfg.scan_known_agent_roots && !dw_wt_is_cancelled(cfg.cancel_flag)) {
        dw_discover_known_agent_roots(
            norm_tree_root, &repo_set, &wt_candidate_set, cfg.cancel_flag);
    }

    /* Check repo-local .claude/worktrees and .worktrees inside discovered repos. */
    uint32_t initial_repos = repo_set.count;
    for (uint32_t ridx = 0u; ridx < initial_repos; ridx++) {
        if (dw_wt_is_cancelled(cfg.cancel_flag)) {
            final_err = DW_ERR_CANCELLED;
            break;
        }
        dw_discover_repo_local_worktree_dirs(
            repo_set.items[ridx], &repo_set, &wt_candidate_set, cfg.cancel_flag);
    }

    if (final_err == DW_OK && dw_wt_is_cancelled(cfg.cancel_flag)) {
        final_err = DW_ERR_CANCELLED;
    }

    /* Phase 2: Resolve .git files on all worktree candidates to discover parent repos. */
    if (final_err == DW_OK) {
        for (uint32_t widx = 0u; widx < wt_candidate_set.count; widx++) {
            if (dw_wt_is_cancelled(cfg.cancel_flag)) {
                final_err = DW_ERR_CANCELLED;
                break;
            }
            char parent_repo[DW_PATH_MAX];
            char gitdir[DW_PATH_MAX];
            DwDotGitKind dg = dw_inspect_dot_git(
                wt_candidate_set.items[widx], parent_repo, sizeof(parent_repo),
                gitdir, sizeof(gitdir));
            if ((dg == DW_DOTGIT_LINKED_WORKTREE || dg == DW_DOTGIT_SEPARATE_GIT_DIR) &&
                parent_repo[0] != '\0') {
                (void)dw_path_set_add(&repo_set, parent_repo, NULL);
            }
        }
    }

    /* Phase 3: Enumerate registered worktrees per repo into flat read-only job descriptors. */
    if (final_err == DW_OK) {
        for (uint32_t ridx = 0u; ridx < repo_set.count; ridx++) {
            if (dw_wt_is_cancelled(cfg.cancel_flag)) {
                final_err = DW_ERR_CANCELLED;
                break;
            }
            const char *repo_path = repo_set.items[ridx];
            /* Fast skip normal single-checkout repos without spawning git. */
            if (!dw_repo_may_have_worktrees(repo_path)) {
                continue;
            }
            DwPorcelainList pl;
            if (dw_git_worktree_list(git_bin, repo_path, &pl) != DW_OK) {
                continue;
            }
            if (dw_wt_is_cancelled(cfg.cancel_flag)) {
                dw_porcelain_list_destroy(&pl);
                final_err = DW_ERR_CANCELLED;
                break;
            }
            /* Skip normal single-checkout repos that have no linked or prunable worktrees. */
            if (pl.count == 0u || (pl.count == 1u && !pl.entries[0].is_prunable)) {
                dw_porcelain_list_destroy(&pl);
                continue;
            }

            const char *canonical_repo = pl.entries[0].path;
            DwBaseRefList base_refs;
            dw_git_collect_default_base_refs(git_bin, canonical_repo, &pl.entries[0], &base_refs);

            uint32_t base_refs_idx = 0u;
            DwError berr = dw_base_ref_array_push(
                &repo_base_refs, &base_ref_count, &base_ref_cap, &base_refs, &base_refs_idx);
            if (berr != DW_OK) {
                final_err = berr;
                dw_porcelain_list_destroy(&pl);
                break;
            }

            for (uint32_t eidx = 0u; eidx < pl.count; eidx++) {
                if (dw_wt_is_cancelled(cfg.cancel_flag)) {
                    final_err = DW_ERR_CANCELLED;
                    break;
                }
                const DwPorcelainEntry *ent = &pl.entries[eidx];
                if (ent->path[0] == '\0') {
                    continue;
                }
                /* Repository ownership never expands the requested scan scope. */
                if (!dw_path_within_root(norm_tree_root, ent->path)) {
                    continue;
                }
                bool inserted = false;
                DwError set_err = dw_path_set_add(&emitted_wt_set, ent->path, &inserted);
                if (set_err != DW_OK) {
                    final_err = set_err;
                    break;
                }
                if (!inserted) {
                    continue;
                }

                DwWorktreeInspectJob job;
                memset(&job, 0, sizeof(job));
                job.is_orphaned = false;
                job.node_id = dw_find_node_in_tree(tree, norm_tree_root, ent->path);
                if (job.node_id != DW_NODE_NONE && tree != NULL) {
                    job.tree_subtree_alloc = dw_tree_subtree_alloc(tree, job.node_id);
                }
                job.porcelain = *ent;
                dw_copy_str(job.canonical_repo, sizeof(job.canonical_repo), canonical_repo);
                job.base_refs_idx = base_refs_idx;

                DwError jerr = dw_inspect_jobs_push(&jobs, &job_count, &job_cap, &job);
                if (jerr != DW_OK) {
                    final_err = jerr;
                    break;
                }
            }

            dw_porcelain_list_destroy(&pl);
            if (final_err != DW_OK) {
                break;
            }
        }
    }

    /* Phase 4: Queue orphaned worktrees (missing gitdir or unregistered in parent repo). */
    if (final_err == DW_OK) {
        for (uint32_t widx = 0u; widx < wt_candidate_set.count; widx++) {
            if (dw_wt_is_cancelled(cfg.cancel_flag)) {
                final_err = DW_ERR_CANCELLED;
                break;
            }
            const char *wt_path = wt_candidate_set.items[widx];
            if (!dw_path_within_root(norm_tree_root, wt_path) ||
                dw_path_set_contains(&emitted_wt_set, wt_path)) {
                continue;
            }

            char inferred_repo[DW_PATH_MAX];
            char gitdir[DW_PATH_MAX];
            DwDotGitKind dg = dw_inspect_dot_git(
                wt_path, inferred_repo, sizeof(inferred_repo), gitdir, sizeof(gitdir));

            if (dg == DW_DOTGIT_SUBMODULE || dg == DW_DOTGIT_NONE ||
                dg == DW_DOTGIT_REPO_DIR || dg == DW_DOTGIT_SEPARATE_GIT_DIR) {
                continue;
            }

            bool inserted = false;
            DwError set_err = dw_path_set_add(&emitted_wt_set, wt_path, &inserted);
            if (set_err != DW_OK) {
                final_err = set_err;
                break;
            }
            if (!inserted) {
                continue;
            }

            DwWorktreeInspectJob job;
            memset(&job, 0, sizeof(job));
            job.is_orphaned = true;
            job.node_id = dw_find_node_in_tree(tree, norm_tree_root, wt_path);
            if (job.node_id != DW_NODE_NONE && tree != NULL) {
                job.tree_subtree_alloc = dw_tree_subtree_alloc(tree, job.node_id);
            }
            dw_copy_str(job.canonical_repo, sizeof(job.canonical_repo), inferred_repo);
            dw_copy_str(job.orphan_wt_path, sizeof(job.orphan_wt_path), wt_path);

            DwError jerr = dw_inspect_jobs_push(&jobs, &job_count, &job_cap, &job);
            if (jerr != DW_OK) {
                final_err = jerr;
                break;
            }
        }
    }

    dw_path_set_destroy(&repo_set);
    dw_path_set_destroy(&wt_candidate_set);
    dw_path_set_destroy(&emitted_wt_set);

    if (final_err != DW_OK || job_count == 0u) {
        free(jobs);
        free(repo_base_refs);
        return final_err;
    }

    if (job_count > (size_t)UINT32_MAX) {
        free(jobs);
        free(repo_base_refs);
        return DW_ERR_OOM;
    }

    /* Sort candidates largest-first (LPT) so large worktrees start immediately. */
    if (job_count > 1u) {
        qsort(jobs, job_count, sizeof(DwWorktreeInspectJob), dw_inspect_job_cmp);
    }

    /* Publish discovered worktree total once candidates are ready. */
    dw_wt_progress_set_u32(cfg.progress_total, (uint32_t)job_count);

    /* Phase 4b: Pre-allocate disjoint output slots and inspect worktrees in parallel. */
    DwError res_err = dw_worktree_list_reserve(out_list, (uint32_t)job_count);
    if (res_err != DW_OK) {
        free(jobs);
        free(repo_base_refs);
        return res_err;
    }
    out_list->count = (uint32_t)job_count;

    DwWorktreePoolCtx pool;
    memset(&pool, 0, sizeof(pool));
    pool.tree = tree;
    pool.norm_tree_root = norm_tree_root;
    pool.git_bin = git_bin;
    pool.codex_home_norm = codex_home_norm;
    pool.jobs = jobs;
    pool.repo_base_refs = repo_base_refs;
    pool.job_count = job_count;
    pool.items = out_list->items;
    pool.cfg = cfg;
    pool.now_epoch = (int64_t)time(NULL);

#if !defined(_WIN32)
    if (job_count > 2u) {
        atomic_init(&pool.next_idx, 0u);
        uint32_t cpu_cnt = dw_platform_cpu_count();
        size_t target_workers = (cpu_cnt > 0u) ? (size_t)cpu_cnt : 4u;
        if (target_workers > (size_t)DW_WT_MAX_WORKERS) {
            target_workers = (size_t)DW_WT_MAX_WORKERS;
        }
        if (target_workers > job_count) {
            target_workers = job_count;
        }

        pthread_t helpers[DW_WT_MAX_WORKERS];
        size_t spawned = 0u;
        for (size_t tidx = 1u; tidx < target_workers; tidx++) {
            if (pthread_create(&helpers[spawned], NULL, dw_worktree_worker_fn, &pool) == 0) {
                spawned++;
            }
        }
        /* Calling thread also executes jobs from the shared atomic index. */
        (void)dw_worktree_worker_fn(&pool);
        for (size_t tidx = 0u; tidx < spawned; tidx++) {
            (void)pthread_join(helpers[tidx], NULL);
        }
    } else {
        for (size_t idx = 0u; idx < job_count; idx++) {
            if (dw_wt_is_cancelled(cfg.cancel_flag)) {
                break;
            }
            dw_worktree_inspect_job(&pool, idx);
        }
    }
#else
    for (size_t idx = 0u; idx < job_count; idx++) {
        if (dw_wt_is_cancelled(cfg.cancel_flag)) {
            break;
        }
        dw_worktree_inspect_job(&pool, idx);
    }
#endif

    free(jobs);
    free(repo_base_refs);

    if (dw_wt_is_cancelled(cfg.cancel_flag)) {
        out_list->count = 0u;
        out_list->total_reclaimable_bytes = 0u;
        return DW_ERR_CANCELLED;
    }

    /* Phase 5: Sort deterministically and sum safely reclaimable bytes. */
    if (out_list->count > 1u) {
        qsort(out_list->items, out_list->count, sizeof(DwWorktreeItem), dw_worktree_item_cmp);
    }

    uint64_t reclaimable = 0u;
    for (uint32_t idx = 0u; idx < out_list->count; idx++) {
        const DwWorktreeItem *it = &out_list->items[idx];
        if (it->status == DW_WT_SAFE_REMOVE) {
            reclaimable += it->total_bytes;
        } else if (it->status == DW_WT_NEEDS_DECISION) {
            reclaimable += it->build_artifacts_bytes;
        }
    }
    out_list->total_reclaimable_bytes = reclaimable;

    return DW_OK;
}

static bool dw_worktree_in_scope(const DwWorktreeItem *item, const char *path) {
    char live[DW_PATH_MAX];
    char root[DW_PATH_MAX];
    return !item->verification_incomplete && !item->is_prunable &&
           !dw_is_unsafe_target_path(path) && !dw_platform_is_protected_path(path) &&
           dw_platform_canonical_path(item->scan_root, root, sizeof(root)) == DW_OK &&
           dw_platform_canonical_path(item->worktree_path, live, sizeof(live)) == DW_OK &&
           strcmp(live, path) == 0 && strcmp(live, item->worktree_path) == 0 &&
           strcmp(root, item->scan_root) == 0 && dw_path_is_strict_subpath(root, live);
}

DwError dw_worktree_remove_safe(const DwWorktreeItem *item,
                                bool dry_run,
                                char *out_message,
                                size_t out_cap) {
    if (item == NULL || item->repo_root[0] == '\0' || item->worktree_path[0] == '\0') {
        dw_set_msg(out_message, out_cap, "Invalid worktree item or missing paths");
        return DW_ERR_INVALID_ARG;
    }

    if (item->is_main) {
        dw_set_msg(out_message, out_cap, "Blocked: refusing to remove main repository checkout");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (item->is_locked) {
        dw_set_msg(out_message, out_cap, "Blocked: worktree is locked");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (item->is_orphaned) {
        dw_set_msg(out_message, out_cap, "Blocked: orphaned worktree requires manual review");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (item->has_active_process) {
        dw_set_msg(out_message, out_cap, "Blocked: active process inside worktree");
        return DW_ERR_SAFETY_BLOCKED;
    }

    char norm_repo[DW_PATH_MAX];
    char norm_wt[DW_PATH_MAX];
    if (!dw_normalize_path(item->repo_root, norm_repo, sizeof(norm_repo)) ||
        !dw_normalize_path(item->worktree_path, norm_wt, sizeof(norm_wt))) {
        dw_set_msg(out_message, out_cap, "Blocked: invalid worktree or repository path");
        return DW_ERR_INVALID_ARG;
    }

    if (!dw_worktree_in_scope(item, norm_wt)) {
        dw_set_msg(out_message, out_cap, "Blocked: unsafe target path");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (!dw_fs_exists_dir(norm_repo)) {
        dw_set_msg(out_message, out_cap, "Repository root does not exist: %s", norm_repo);
        return DW_ERR_NOT_FOUND;
    }

    char git_bin[DW_PATH_MAX];
    dw_resolve_git_bin(git_bin, sizeof(git_bin));

    /* Live pre-flight re-verification via git worktree list --porcelain. */
    DwPorcelainList pl;
    DwError err = dw_git_worktree_list(git_bin, norm_repo, &pl);
    if (err != DW_OK) {
        dw_set_msg(out_message, out_cap, "Blocked: failed to query live git worktree list");
        return DW_ERR_PROCESS;
    }

    const DwPorcelainEntry *live = NULL;
    for (uint32_t idx = 0u; idx < pl.count; idx++) {
        if (strcmp(pl.entries[idx].path, norm_wt) == 0) {
            live = &pl.entries[idx];
            break;
        }
    }

    if (live == NULL) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap, "Worktree is not registered in repository: %s", norm_wt);
        return DW_ERR_NOT_FOUND;
    }

    if (live->is_main || live->is_bare) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap,
                   "Blocked: live check confirmed main repository checkout");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (live->is_locked) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap, "Blocked: live check confirmed worktree is locked");
        return DW_ERR_SAFETY_BLOCKED;
    }

    const char *canonical_repo = pl.entries[0].path;
    bool dir_exists = dw_fs_exists_dir(live->path);
    bool is_live_prunable = live->is_prunable || !dir_exists;
    if (item->head_sha[0] && strcmp(item->head_sha, live->head_sha) != 0) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap, "Blocked: worktree HEAD changed since the scan");
        return DW_ERR_SAFETY_BLOCKED;
    }

    /* A repository-wide prune would affect other worktrees. */
    if (is_live_prunable || !dw_worktree_in_scope(item, live->path)) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap, "Blocked: stale metadata or target outside scan scope");
        return DW_ERR_SAFETY_BLOCKED;
    }

    if (dw_platform_path_has_active_process(live->path)) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap, "Blocked: active process detected inside worktree");
        return DW_ERR_SAFETY_BLOCKED;
    }

    bool live_dirty = true;
    bool live_secrets = true;
    if (dw_git_check_status_and_secrets(
            git_bin, live->path, &live_dirty, &live_secrets, NULL, NULL) != DW_OK) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap, "Blocked: failed to verify live git status");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (live_dirty) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap,
                   "Blocked: live check found uncommitted or untracked changes");
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (live_secrets) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap,
                   "Blocked: live check found ignored secret or database files");
        return DW_ERR_SAFETY_BLOCKED;
    }

    DwBaseRefList base_refs;
    dw_git_collect_default_base_refs(git_bin, canonical_repo, &pl.entries[0], &base_refs);
    bool live_merged = dw_git_check_merged(git_bin, canonical_repo, live, &base_refs, true, NULL);
    if (!live_merged) {
        dw_porcelain_list_destroy(&pl);
        dw_set_msg(out_message, out_cap,
                   "Blocked: commits are not confirmed merged into default branch");
        return DW_ERR_SAFETY_BLOCKED;
    }

    if (dry_run) {
        dw_set_msg(out_message, out_cap,
                   "Dry run: would run git -C %s worktree remove %s",
                   canonical_repo, live->path);
        dw_porcelain_list_destroy(&pl);
        return DW_OK;
    }

    /* NEVER pass --force automatically. */
    const char *remove_argv[] = {
        git_bin,
        "-c", "core.useBuiltinFSMonitor=false",
        "-c", "core.fsmonitor=false",
        "-c", "gc.auto=0",
        "-C", canonical_repo,
        "worktree", "remove", "--", live->path,
        NULL
    };
    char *stdout_buf = NULL;
    size_t stdout_len = 0u;
    int exit_code = -1;
    DwError exec_err = dw_platform_exec_capture(
        remove_argv, NULL, &stdout_buf, &stdout_len, &exit_code, DW_WT_EXEC_MAX_SMALL);
    free(stdout_buf);
    if (exec_err != DW_OK || exit_code != 0) {
        dw_set_msg(out_message, out_cap, "git worktree remove failed for %s", live->path);
        dw_porcelain_list_destroy(&pl);
        return DW_ERR_PROCESS;
    }

    dw_set_msg(out_message, out_cap, "Removed clean merged worktree %s", live->path);
    dw_porcelain_list_destroy(&pl);
    return DW_OK;
}

static DwError dw_worktree_prune_artifacts_impl(const DwWorktreeItem *item,
                                                bool dry_run,
                                                bool permanent,
                                                uint64_t *out_freed_bytes) {
    if (out_freed_bytes != NULL) {
        *out_freed_bytes = 0u;
    }
    if (item == NULL || item->worktree_path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }
    if (item->is_main || item->is_locked || item->has_active_process) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    char norm_wt[DW_PATH_MAX];
    if (!dw_normalize_path(item->worktree_path, norm_wt, sizeof(norm_wt))) {
        return DW_ERR_INVALID_ARG;
    }
    if (!dw_worktree_in_scope(item, norm_wt)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (!dw_fs_exists_dir(norm_wt)) {
        return DW_ERR_NOT_FOUND;
    }

    /* Live active process guard. */
    if (dw_platform_path_has_active_process(norm_wt)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    char git_bin[DW_PATH_MAX];
    dw_resolve_git_bin(git_bin, sizeof(git_bin));

    /* Live check against parent repo if available (never prune main or locked). */
    char inferred_repo[DW_PATH_MAX];
    char gitdir[DW_PATH_MAX];
    DwDotGitKind dg = dw_inspect_dot_git(
        norm_wt, inferred_repo, sizeof(inferred_repo), gitdir, sizeof(gitdir));
    if (dg == DW_DOTGIT_REPO_DIR || dg == DW_DOTGIT_SUBMODULE) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (dg == DW_DOTGIT_NONE || item->is_orphaned != (dg == DW_DOTGIT_ORPHAN_WORKTREE)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    bool is_orphaned = item->is_orphaned;

    const char *repo_for_check = (item->repo_root[0] != '\0') ? item->repo_root : inferred_repo;
    if (!is_orphaned) {
        DwPorcelainList pl;
        if (dw_git_worktree_list(git_bin, repo_for_check, &pl) != DW_OK) {
            return DW_ERR_SAFETY_BLOCKED;
        }
        bool verified = false;
        for (uint32_t idx = 0u; idx < pl.count; idx++) {
            const DwPorcelainEntry *entry = &pl.entries[idx];
            if (strcmp(entry->path, norm_wt) == 0) {
                verified = !entry->is_main && !entry->is_locked && !entry->is_prunable;
                break;
            }
        }
        dw_porcelain_list_destroy(&pl);
        if (!verified) {
            return DW_ERR_SAFETY_BLOCKED;
        }
    }

    size_t stack_cap = 64u;
    size_t stack_len = 0u;
    DwDirFrame *stack = (DwDirFrame *)calloc(stack_cap, sizeof(DwDirFrame));
    if (stack == NULL) {
        return DW_ERR_OOM;
    }

    size_t wlen_trimmed = dw_trimmed_path_len(norm_wt);
    size_t wlen = strlen(norm_wt);
    char *wcopy = (char *)malloc(wlen + 1u);
    if (wcopy == NULL) {
        free(stack);
        return DW_ERR_OOM;
    }
    memcpy(wcopy, norm_wt, wlen + 1u);
    stack[stack_len].path = wcopy;
    stack[stack_len].depth = 0u;
    stack[stack_len].in_artifact = false;
    stack_len++;

    DwPruneCandidate *cands = NULL;
    size_t cand_count = 0u;
    size_t cand_cap = 0u;

    uint64_t total_freed = 0u;
    DwError first_err = DW_OK;
    uint32_t visited_dirs = 0u;

    while (stack_len > 0u && visited_dirs < 16384u && first_err == DW_OK) {
        DwDirFrame cur = stack[--stack_len];
        visited_dirs++;

#if defined(_WIN32)
        char pattern[DW_PATH_MAX];
        if (dw_join_path(pattern, sizeof(pattern), cur.path, "*")) {
            WIN32_FIND_DATAA ffd;
            HANDLE hfind = FindFirstFileA(pattern, &ffd);
            if (hfind != INVALID_HANDLE_VALUE) {
                do {
                    const char *name = ffd.cFileName;
                    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                        strcmp(name, ".git") == 0) {
                        continue;
                    }
                    if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u &&
                        dw_is_prunable_artifact_dir(name, NULL)) {
                        first_err = DW_ERR_SAFETY_BLOCKED;
                        break;
                    }
                    if ((ffd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u ||
                        (ffd.dwFileAttributes & FILE_ATTRIBUTE_OFFLINE) != 0u ||
                        (ffd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                        continue;
                    }
                    char child[DW_PATH_MAX];
                    if (!dw_join_path(child, sizeof(child), cur.path, name)) {
                        first_err = DW_ERR_FULL;
                        break;
                    }
                    bool needs_manifest = false;
                    if (dw_is_prunable_artifact_dir(name, &needs_manifest)) {
                        char norm_child[DW_PATH_MAX];
                        if (!dw_normalize_path(child, norm_child, sizeof(norm_child)) ||
                            !dw_path_is_strict_subpath(norm_wt, norm_child) || strcmp(child, norm_child) != 0) {
                            first_err = DW_ERR_SAFETY_BLOCKED;
                            break;
                        }
                        const char *rel =
                            dw_rel_subpath_ptr(norm_wt, wlen_trimmed, norm_child);
                        if (rel[0] == '\0') {
                            first_err = DW_ERR_SAFETY_BLOCKED;
                            break;
                        }
                        if (cand_count >= cand_cap) {
                            size_t next_cap = (cand_cap == 0u) ? 16u : (cand_cap * 2u);
                            DwPruneCandidate *grown = (DwPruneCandidate *)realloc(
                                cands, next_cap * sizeof(DwPruneCandidate));
                            if (grown == NULL) {
                                if (first_err == DW_OK) {
                                    first_err = DW_ERR_OOM;
                                }
                                continue;
                            }
                            cands = grown;
                            cand_cap = next_cap;
                        }
                        DwPruneCandidate *c = &cands[cand_count++];
                        memset(c, 0, sizeof(*c));
                        dw_copy_str(c->norm_path, sizeof(c->norm_path), norm_child);
                        dw_copy_str(c->parent_dir, sizeof(c->parent_dir), cur.path);
                        dw_copy_str(c->rel_path, sizeof(c->rel_path), rel);
                        dw_copy_str(c->name, sizeof(c->name), name);
                        c->needs_manifest = needs_manifest;
                        continue;
                    }
                    if (!dw_is_measured_artifact_dir(name)) {
                        if (cur.depth >= 32u) {
                            first_err = DW_ERR_FULL;
                            break;
                        }
                        if (stack_len >= stack_cap) {
                            size_t next_cap = stack_cap * 2u;
                            DwDirFrame *grown = (DwDirFrame *)realloc(
                                stack, next_cap * sizeof(DwDirFrame));
                            if (grown == NULL) {
                                if (first_err == DW_OK) {
                                    first_err = DW_ERR_OOM;
                                }
                                break;
                            }
                            stack = grown;
                            stack_cap = next_cap;
                        }
                        size_t clen = strlen(child);
                        char *ccopy = (char *)malloc(clen + 1u);
                        if (ccopy == NULL) {
                            first_err = DW_ERR_OOM;
                            break;
                        } else {
                            memcpy(ccopy, child, clen + 1u);
                            stack[stack_len].path = ccopy;
                            stack[stack_len].depth = cur.depth + 1u;
                            stack[stack_len].in_artifact = false;
                            stack_len++;
                        }
                    }
                } while (FindNextFileA(hfind, &ffd));
                if (GetLastError() != ERROR_NO_MORE_FILES && first_err == DW_OK) {
                    first_err = DW_ERR_IO;
                }
                if (!FindClose(hfind)) {
                    first_err = DW_ERR_IO;
                }
            } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
                first_err = DW_ERR_IO;
            }
        } else {
            first_err = DW_ERR_FULL;
        }
#else
        DIR *dp = opendir(cur.path);
        if (dp != NULL) {
            struct dirent *de = NULL;
            for (;;) {
                errno = 0;
                de = readdir(dp);
                if (!de) {
                    if (errno != 0) {
                        first_err = DW_ERR_IO;
                    }
                    break;
                }
                const char *name = de->d_name;
                if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                    strcmp(name, ".git") == 0) {
                    continue;
                }
                char child[DW_PATH_MAX];
                if (!dw_join_path(child, sizeof(child), cur.path, name)) {
                    first_err = DW_ERR_FULL;
                    break;
                }
                bool dataless = false;
                DwFsKind kind = dw_fs_lstat_detail(
                    child, NULL, NULL, &dataless, NULL, NULL, NULL);
                if (kind == DW_FS_MISSING || dataless ||
                    (kind == DW_FS_SYMLINK && dw_is_prunable_artifact_dir(name, NULL))) {
                    first_err = DW_ERR_SAFETY_BLOCKED;
                    break;
                }
                if (kind != DW_FS_DIR) {
                    continue;
                }

                bool needs_manifest = false;
                if (dw_is_prunable_artifact_dir(name, &needs_manifest)) {
                    char norm_child[DW_PATH_MAX];
                    if (!dw_normalize_path(child, norm_child, sizeof(norm_child)) ||
                        !dw_path_is_strict_subpath(norm_wt, norm_child) || strcmp(child, norm_child) != 0) {
                        first_err = DW_ERR_SAFETY_BLOCKED;
                        break;
                    }
                    const char *rel = dw_rel_subpath_ptr(norm_wt, wlen_trimmed, norm_child);
                    if (rel[0] == '\0') {
                        first_err = DW_ERR_SAFETY_BLOCKED;
                        break;
                    }
                    if (cand_count >= cand_cap) {
                        size_t next_cap = (cand_cap == 0u) ? 16u : (cand_cap * 2u);
                        DwPruneCandidate *grown = (DwPruneCandidate *)realloc(
                            cands, next_cap * sizeof(DwPruneCandidate));
                        if (grown == NULL) {
                            if (first_err == DW_OK) {
                                first_err = DW_ERR_OOM;
                            }
                            continue;
                        }
                        cands = grown;
                        cand_cap = next_cap;
                    }
                    DwPruneCandidate *c = &cands[cand_count++];
                    memset(c, 0, sizeof(*c));
                    dw_copy_str(c->norm_path, sizeof(c->norm_path), norm_child);
                    dw_copy_str(c->parent_dir, sizeof(c->parent_dir), cur.path);
                    dw_copy_str(c->rel_path, sizeof(c->rel_path), rel);
                    dw_copy_str(c->name, sizeof(c->name), name);
                    c->needs_manifest = needs_manifest;
                    continue; /* Never descend into a matched artifact directory. */
                }

                if (!dw_is_measured_artifact_dir(name)) {
                    if (cur.depth >= 32u) {
                        first_err = DW_ERR_FULL;
                        break;
                    }
                    if (stack_len >= stack_cap) {
                        size_t next_cap = stack_cap * 2u;
                        DwDirFrame *grown = (DwDirFrame *)realloc(
                            stack, next_cap * sizeof(DwDirFrame));
                        if (grown == NULL) {
                            if (first_err == DW_OK) {
                                first_err = DW_ERR_OOM;
                            }
                            break;
                        }
                        stack = grown;
                        stack_cap = next_cap;
                    }
                    size_t clen = strlen(child);
                    char *ccopy = (char *)malloc(clen + 1u);
                    if (ccopy == NULL) {
                        first_err = DW_ERR_OOM;
                        break;
                    } else {
                        memcpy(ccopy, child, clen + 1u);
                        stack[stack_len].path = ccopy;
                        stack[stack_len].depth = cur.depth + 1u;
                        stack[stack_len].in_artifact = false;
                        stack_len++;
                    }
                }
            }
            if (closedir(dp) != 0) {
                first_err = DW_ERR_IO;
            }
        } else {
            first_err = DW_ERR_IO;
        }
#endif
        free(cur.path);
    }

    if (stack_len && first_err == DW_OK) {
        first_err = DW_ERR_FULL;
    }
    while (stack_len > 0u) {
        free(stack[--stack_len].path);
    }
    free(stack);

    if (first_err != DW_OK) {
        free(cands);
        return first_err;
    }

    /* Phase 2: Batch-verify untracked status (1 git ls-files per 64 candidates). */
    if (!is_orphaned && cand_count > 0u) {
        dw_git_verify_prune_candidates_batch(git_bin, norm_wt, cands, cand_count);
    }

    /* Phase 3: Measure and remove verified untracked artifact directories. */
    for (size_t idx = 0u; idx < cand_count; idx++) {
        DwPruneCandidate *c = &cands[idx];
        bool safe_to_prune = false;
        if (is_orphaned) {
            safe_to_prune = !c->needs_manifest ||
                            dw_artifact_has_manifest(c->parent_dir, norm_wt, c->name);
        } else if (!c->verified_ok) {
            first_err = DW_ERR_SAFETY_BLOCKED;
            break;
        } else if (!c->has_tracked) {
            if (strcmp(c->name, ".venv") == 0) {
                safe_to_prune = dw_artifact_has_manifest(c->parent_dir, norm_wt, c->name);
            } else {
                safe_to_prune = true;
            }
        }
        if (safe_to_prune) {
            bool secret = false;
            uint32_t remaining = DW_WT_SECRET_MAX_FILES;
            char live[DW_PATH_MAX];
            if (dw_platform_is_protected_path(c->norm_path) ||
                dw_platform_canonical_path(c->norm_path, live, sizeof(live)) != DW_OK ||
                strcmp(live, c->norm_path) != 0 || !dw_path_is_strict_subpath(norm_wt, live) ||
                dw_check_secret_dir(live, DW_WT_SECRET_MAX_DEPTH, &remaining, NULL, &secret) != DW_OK ||
                secret) {
                first_err = DW_ERR_SAFETY_BLOCKED;
                break;
            }
            c->approved = true;
        }
    }

    /* Finish all verification before moving the first directory. */
    for (size_t idx = 0u; idx < cand_count && first_err == DW_OK; ++idx) {
        const DwPruneCandidate *c = &cands[idx];
        if (c->approved) {
            uint64_t dir_bytes = dw_fs_measure_dir_bytes(c->norm_path);
            if (dry_run) {
                total_freed += dir_bytes;
            } else {
                DwError terr = permanent
                                   ? dw_platform_delete_permanently(c->norm_path)
                                   : dw_platform_move_to_trash(c->norm_path);
                if (terr == DW_OK) {
                    total_freed += dir_bytes;
                } else if (first_err == DW_OK) {
                    first_err = terr;
                }
            }
        }
    }

    free(cands);

    if (out_freed_bytes != NULL) {
        *out_freed_bytes = total_freed;
    }
    return first_err;
}

DwError dw_worktree_prune_artifacts(const DwWorktreeItem *item,
                                    bool dry_run,
                                    uint64_t *out_freed_bytes) {
    return dw_worktree_prune_artifacts_impl(item, dry_run, false, out_freed_bytes);
}

DwError dw_worktree_prune_artifacts_ex(const DwWorktreeItem *item,
                                       bool permanent,
                                       uint64_t *out_freed_bytes) {
    return dw_worktree_prune_artifacts_impl(item, false, permanent, out_freed_bytes);
}
