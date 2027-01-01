#if defined(__APPLE__)

#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif

#include "dw_scanner.h"
#include "dw_platform.h"
#include "scanner_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/snapshot.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * Constants And Atomic Helpers
 * ============================================================================ */

#define DW_DARWIN_BULK_BUF_SIZE (256u * 1024u)

/* Flags of the first full clone, kept with its clone id and applied to later ones. */
#define DW_CLONE_TAG_SPARSE    1u
#define DW_CLONE_TAG_PURGEABLE 2u
#define DW_DARWIN_INITIAL_BATCH_CAP 256u
#define DW_DARWIN_INITIAL_DIRS_CAP 64u
#define DW_DARWIN_FALLBACK_NAME_CAP (16u * 1024u)
#define DW_LOCAL_FD_STACK_MAX 32u
#define DW_DARWIN_LOCAL_CHILDREN_CAP 256u
#define DW_DARWIN_LOCAL_NAMES_CAP (16u * 1024u)
#define DW_DARWIN_DFS_PATH_CAP (DW_PATH_MAX)

static const char DW_CACHEDIR_TAG_SIG[] =
    "Signature: 8a477f597d28d172789f06886806bc55";
#define DW_CACHEDIR_TAG_SIG_LEN 43u

static const char DW_TM_EXCLUDE_XATTR[] =
    "com.apple.metadata:com_apple_backup_excludeItem";

static inline void dw_atomic_add_u64(DW_ATOMIC_U64 *p, uint64_t delta) {
    (void)atomic_fetch_add_explicit(p, delta, memory_order_relaxed);
}

static inline uint32_t dw_atomic_load_u32_acq(const DW_ATOMIC_U32 *p) {
    return atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)p, memory_order_acquire);
}

static inline uint32_t dw_atomic_load_u32_rlx(const DW_ATOMIC_U32 *p) {
    return atomic_load_explicit((DW_ATOMIC_U32 *)(uintptr_t)p, memory_order_relaxed);
}

static inline void dw_atomic_add_u32_rlx(DW_ATOMIC_U32 *p, uint32_t delta) {
    (void)atomic_fetch_add_explicit(p, delta, memory_order_relaxed);
}

static inline void dw_atomic_sub_u32_rlx(DW_ATOMIC_U32 *p, uint32_t delta) {
    (void)atomic_fetch_sub_explicit(p, delta, memory_order_relaxed);
}

static inline void dw_atomic_store_u32_rel(DW_ATOMIC_U32 *p, uint32_t v) {
    atomic_store_explicit(p, v, memory_order_release);
}

static inline void dw_record_fatal_error(DW_ATOMIC_U32 *fatal_error, DwError err) {
    uint32_t expected = (uint32_t)DW_OK;
    (void)atomic_compare_exchange_strong_explicit(fatal_error,
                                                  &expected,
                                                  (uint32_t)err,
                                                  memory_order_release,
                                                  memory_order_relaxed);
}

typedef struct DwPendingChildDir {
    uint32_t batch_idx;
    const char *name;
    size_t name_off;
    uint16_t name_len;
    bool is_cache_dir;
} DwPendingChildDir;

typedef struct DwLocalChildDir {
    DwNodeId node_id;
    size_t name_off;
    uint16_t name_len;
    bool is_cache_dir;
} DwLocalChildDir;

typedef struct DwLocalDfsFrame {
    int dirfd;
    DwNodeId dir_node_id;
    uint16_t depth;
    bool is_cache_dir;
    size_t path_len;
    size_t child_start;
    size_t child_end;
    size_t child_next;
    size_t names_mark;
} DwLocalDfsFrame;

typedef struct DwScannerWorkerScratch {
    uint8_t *bulk_buf;
    size_t bulk_buf_cap;

    DwNodeInput *batch;
    uint32_t batch_cap;

    DwPendingChildDir *pending_dirs;
    uint32_t pending_dirs_cap;

    /* Iterative openat() local DFS stack and arena buffers (zero per-dir malloc). */
    DwLocalDfsFrame frames[DW_LOCAL_FD_STACK_MAX];
    DwLocalChildDir *local_children;
    size_t local_children_len;
    size_t local_children_cap;

    char *local_child_names;
    size_t local_child_names_len;
    size_t local_child_names_cap;

    char *dfs_path_buf;
    size_t dfs_path_cap;

    /* Name arena and offsets used only by the rare readdir/fstatat fallback path. */
    char *fallback_names;
    size_t fallback_names_len;
    size_t fallback_names_cap;
    size_t *fallback_name_offs;
    uint32_t fallback_name_offs_cap;

    /* Per-batch cache recorder buffers (populated only when cache_recorder != NULL). */
    uint32_t *batch_dir_bidx;
    uint32_t *batch_dir_didx;
    uint64_t *batch_dir_inos;
    uint32_t batch_dir_inos_cap;

    DwCacheSharedRef *batch_shared_refs;
    uint32_t batch_shared_cap;

    /* The last directory with files held mostly full clones that were already counted. */
    bool clone_heavy;

    struct DwOpenWatch *watch; /* NULL when opens cannot be watched */

    DwExtCache ext_cache;
} DwScannerWorkerScratch;

/* ============================================================================
 * Stalled Open Watchdog
 * ============================================================================
 *
 * The first open of a folder that belongs to another app waits for sandboxd. The
 * kernel sometimes misses its reply (macOS 26: a few times per 10,000 folders), and
 * then open() sleeps for 5 s and fails with EINTR although access was granted. A
 * signal ends that sleep early and the retry succeeds at once. Every retry of one
 * open waits twice as long, so a genuinely slow open still completes.
 */

#define DW_OPEN_WATCH_MAX 64u
#define DW_OPEN_PATIENCE_NS 40000000ULL
#define DW_OPEN_TICK_NS     10000000
#define DW_OPEN_MAX_TRIES 8u

typedef struct DwOpenWatch {
    DW_ATOMIC_U64 nudge_at; /* 0 while the worker is not opening anything */
    pthread_t thread;
    bool in_use;
} DwOpenWatch;

static struct {
    pthread_mutex_t lock;
    DwOpenWatch slots[DW_OPEN_WATCH_MAX];
    uint32_t used;
    bool dog_running;
} g_open_watch = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void dw_open_nudge_handler(int sig) {
    (void)sig;
}

static void *dw_open_watchdog_main(void *arg) {
    (void)arg;
    /*
     * An ordinary 10 ms wait may be put off for seconds to save power, until long after the
     * stalled open has given up. A critical timer is not.
     */
    const int kq = kqueue();
    struct kevent tick;
    EV_SET(&tick, 1u, EVFILT_TIMER, EV_ADD, NOTE_NSECONDS | NOTE_CRITICAL, DW_OPEN_TICK_NS, NULL);
    const bool critical = kq >= 0 && kevent(kq, &tick, 1, NULL, 0, NULL) == 0;
    (void)pthread_mutex_lock(&g_open_watch.lock);
    while (g_open_watch.used > 0u) {
        (void)pthread_mutex_unlock(&g_open_watch.lock);
        if (!critical || kevent(kq, NULL, 0, &tick, 1, NULL) < 0) {
            const struct timespec pause = { 0, DW_OPEN_TICK_NS };
            (void)nanosleep(&pause, NULL);
        }
        (void)pthread_mutex_lock(&g_open_watch.lock);
        const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (uint32_t i = 0u; i < DW_OPEN_WATCH_MAX; i++) {
            DwOpenWatch *w = &g_open_watch.slots[i];
            const uint64_t due = atomic_load_explicit(&w->nudge_at, memory_order_relaxed);
            if (w->in_use && due != 0u && now >= due) {
                (void)pthread_kill(w->thread, SIGURG);
            }
        }
    }
    g_open_watch.dog_running = false;
    (void)pthread_mutex_unlock(&g_open_watch.lock);
    if (kq >= 0) {
        (void)close(kq);
    }
    return NULL;
}

/* SIGURG is ignored by default, so a late nudge is harmless. Leave it alone if the app uses it. */
static bool dw_open_nudge_install(void) {
    struct sigaction cur;
    if (sigaction(SIGURG, NULL, &cur) != 0) {
        return false;
    }
    if ((cur.sa_flags & SA_SIGINFO) == 0 && cur.sa_handler == dw_open_nudge_handler) {
        return true;
    }
    if ((cur.sa_flags & SA_SIGINFO) != 0 || (cur.sa_handler != SIG_DFL && cur.sa_handler != SIG_IGN)) {
        return false;
    }
    struct sigaction own;
    memset(&own, 0, sizeof(own));
    own.sa_handler = dw_open_nudge_handler;
    (void)sigemptyset(&own.sa_mask);
    return sigaction(SIGURG, &own, NULL) == 0;
}

/* Called on the worker's own thread. */
static DwOpenWatch *dw_open_watch_register(void) {
    sigset_t urg;
    (void)sigemptyset(&urg);
    (void)sigaddset(&urg, SIGURG);
    DwOpenWatch *mine = NULL;
    (void)pthread_mutex_lock(&g_open_watch.lock);
    if (dw_open_nudge_install() && pthread_sigmask(SIG_UNBLOCK, &urg, NULL) == 0) {
        for (uint32_t i = 0u; i < DW_OPEN_WATCH_MAX && mine == NULL; i++) {
            if (!g_open_watch.slots[i].in_use) {
                mine = &g_open_watch.slots[i];
            }
        }
    }
    if (mine != NULL) {
        atomic_store_explicit(&mine->nudge_at, 0u, memory_order_relaxed);
        mine->thread = pthread_self();
        mine->in_use = true;
        g_open_watch.used++;
        pthread_t dog;
        if (!g_open_watch.dog_running && pthread_create(&dog, NULL, dw_open_watchdog_main, NULL) == 0) {
            g_open_watch.dog_running = true;
            (void)pthread_detach(dog);
        }
    }
    (void)pthread_mutex_unlock(&g_open_watch.lock);
    return mine;
}

static void dw_open_watch_unregister(DwOpenWatch *w) {
    if (w == NULL) {
        return;
    }
    (void)pthread_mutex_lock(&g_open_watch.lock);
    w->in_use = false;
    g_open_watch.used--;
    (void)pthread_mutex_unlock(&g_open_watch.lock);
}

/* openat() for folders. Returns -1 with *out_err set when it fails for good. */
static int dw_open_folder(DwScannerWorkerCtx *ctx,
                          DwOpenWatch *watch,
                          int dirfd,
                          const char *name,
                          int flags,
                          int *out_err) {
    uint64_t patience = ctx->backend->is_local_fixed_vol ? DW_OPEN_PATIENCE_NS : 0u;
    for (uint32_t tries = 1u;; tries++) {
        if (watch != NULL && patience != 0u) {
            atomic_store_explicit(&watch->nudge_at,
                                  clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + patience,
                                  memory_order_relaxed);
        }
        int fd = openat(dirfd, name, flags);
        *out_err = (fd < 0) ? errno : 0;
        if (watch != NULL) {
            atomic_store_explicit(&watch->nudge_at, 0u, memory_order_relaxed);
        }
        if (fd >= 0 || *out_err != EINTR || tries >= DW_OPEN_MAX_TRIES || dw_wq_is_cancelled(ctx->wq)) {
            return fd;
        }
        patience *= 2u;
    }
}

/* ============================================================================
 * Safe Unaligned Buffer Readers & Path Builders
 * ============================================================================ */

static inline bool dw_read_unaligned(const uint8_t *buf,
                                     size_t *cursor,
                                     size_t limit,
                                     void *dst,
                                     size_t n) {
    if (*cursor > limit || n > limit - *cursor) {
        return false;
    }
    memcpy(dst, buf + *cursor, n);
    *cursor += n;
    return true;
}

static bool dw_join_child_path(const char *parent_path,
                               size_t parent_len,
                               const char *name,
                               size_t name_len,
                               char *stack_buf,
                               size_t stack_cap,
                               char **out_path,
                               bool *out_heap_alloc) {
    bool parent_is_slash = (parent_len == 1u && parent_path[0] == '/');
    size_t sep_len = parent_is_slash ? 0u : 1u;
    size_t total = parent_len + sep_len + name_len + 1u;

    char *dst = stack_buf;
    bool heap = false;
    if (total > stack_cap) {
        dst = (char *)malloc(total);
        if (dst == NULL) {
            return false;
        }
        heap = true;
    }

    memcpy(dst, parent_path, parent_len);
    size_t pos = parent_len;
    if (sep_len > 0u) {
        dst[pos++] = '/';
    }
    memcpy(dst + pos, name, name_len);
    dst[pos + name_len] = '\0';

    *out_path = dst;
    *out_heap_alloc = heap;
    return true;
}

static bool dw_verify_cachedir_tag(int dirfd, const char *name) {
    int fd = -1;
    do {
        fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) {
        return false;
    }
    char sig[DW_CACHEDIR_TAG_SIG_LEN];
    size_t total = 0u;
    while (total < DW_CACHEDIR_TAG_SIG_LEN) {
        ssize_t got = read(fd, sig + total, DW_CACHEDIR_TAG_SIG_LEN - total);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            (void)close(fd);
            return false;
        }
        if (got == 0) {
            break;
        }
        total += (size_t)got;
    }
    (void)close(fd);
    if (total != DW_CACHEDIR_TAG_SIG_LEN) {
        return false;
    }
    return memcmp(sig, DW_CACHEDIR_TAG_SIG, DW_CACHEDIR_TAG_SIG_LEN) == 0;
}

static bool dw_ensure_batch_cap(DwScannerWorkerScratch *scratch, uint32_t needed) {
    if (needed <= scratch->batch_cap) {
        return true;
    }
    uint32_t next_cap = (scratch->batch_cap == 0u) ? DW_DARWIN_INITIAL_BATCH_CAP : scratch->batch_cap;
    while (next_cap < needed) {
        if (next_cap > UINT32_MAX / 2u) {
            return false;
        }
        next_cap *= 2u;
    }
    DwNodeInput *grown = (DwNodeInput *)realloc(scratch->batch, (size_t)next_cap * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    scratch->batch = grown;
    scratch->batch_cap = next_cap;
    return true;
}

static bool dw_ensure_pending_dirs_cap(DwScannerWorkerScratch *scratch, uint32_t needed) {
    if (needed <= scratch->pending_dirs_cap) {
        return true;
    }
    uint32_t next_cap =
        (scratch->pending_dirs_cap == 0u) ? DW_DARWIN_INITIAL_DIRS_CAP : scratch->pending_dirs_cap;
    while (next_cap < needed) {
        if (next_cap > UINT32_MAX / 2u) {
            return false;
        }
        next_cap *= 2u;
    }
    DwPendingChildDir *grown =
        (DwPendingChildDir *)realloc(scratch->pending_dirs, (size_t)next_cap * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    scratch->pending_dirs = grown;
    scratch->pending_dirs_cap = next_cap;
    return true;
}

static inline bool dw_is_tm_xattr_candidate(const char *name, size_t len) {
    switch (len) {
        case 3u:
            return memcmp(name, "pkg", 3u) == 0;
        case 4u:
            return memcmp(name, "venv", 4u) == 0 ||
                   memcmp(name, "dist", 4u) == 0 ||
                   memcmp(name, "Pods", 4u) == 0;
        case 5u:
            return memcmp(name, ".venv", 5u) == 0 ||
                   memcmp(name, "build", 5u) == 0 ||
                   memcmp(name, ".next", 5u) == 0;
        case 6u:
            return memcmp(name, "target", 6u) == 0 ||
                   memcmp(name, "Caches", 6u) == 0 ||
                   memcmp(name, ".build", 6u) == 0 ||
                   memcmp(name, "vendor", 6u) == 0;
        case 7u:
            return memcmp(name, ".gradle", 7u) == 0;
        case 11u:
            return memcmp(name, "DerivedData", 11u) == 0;
        case 12u:
            return memcmp(name, "node_modules", 12u) == 0;
        default:
            return false;
    }
}

static bool dw_ensure_fallback_name_offs_cap(DwScannerWorkerScratch *scratch, uint32_t needed) {
    if (needed <= scratch->fallback_name_offs_cap) {
        return true;
    }
    uint32_t next_cap = (scratch->fallback_name_offs_cap == 0u)
                            ? DW_DARWIN_INITIAL_BATCH_CAP
                            : scratch->fallback_name_offs_cap;
    while (next_cap < needed) {
        if (next_cap > UINT32_MAX / 2u) {
            return false;
        }
        next_cap *= 2u;
    }
    size_t *grown = (size_t *)realloc(scratch->fallback_name_offs, (size_t)next_cap * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    scratch->fallback_name_offs = grown;
    scratch->fallback_name_offs_cap = next_cap;
    return true;
}

static bool dw_fallback_append_name(DwScannerWorkerScratch *scratch,
                                    const char *name,
                                    size_t name_len,
                                    size_t *out_off) {
    size_t need = scratch->fallback_names_len + name_len + 1u;
    if (need > scratch->fallback_names_cap) {
        size_t next_cap = (scratch->fallback_names_cap == 0u)
                              ? DW_DARWIN_FALLBACK_NAME_CAP
                              : scratch->fallback_names_cap;
        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2u) {
                return false;
            }
            next_cap *= 2u;
        }
        char *grown = (char *)realloc(scratch->fallback_names, next_cap);
        if (grown == NULL) {
            return false;
        }
        scratch->fallback_names = grown;
        scratch->fallback_names_cap = next_cap;
    }
    size_t off = scratch->fallback_names_len;
    memcpy(scratch->fallback_names + off, name, name_len);
    scratch->fallback_names[off + name_len] = '\0';
    scratch->fallback_names_len = off + name_len + 1u;
    *out_off = off;
    return true;
}

static bool dw_local_push_child(DwScannerWorkerScratch *scratch,
                                DwNodeId node_id,
                                const char *name,
                                size_t name_len,
                                bool is_cache_dir) {
    if (scratch->local_children_len >= scratch->local_children_cap) {
        size_t next_cap = (scratch->local_children_cap == 0u)
                              ? DW_DARWIN_LOCAL_CHILDREN_CAP
                              : scratch->local_children_cap;
        while (next_cap <= scratch->local_children_len) {
            if (next_cap > SIZE_MAX / 2u) {
                return false;
            }
            next_cap *= 2u;
        }
        DwLocalChildDir *grown =
            (DwLocalChildDir *)realloc(scratch->local_children, next_cap * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        scratch->local_children = grown;
        scratch->local_children_cap = next_cap;
    }

    size_t need = scratch->local_child_names_len + name_len + 1u;
    if (need > scratch->local_child_names_cap) {
        size_t next_cap = (scratch->local_child_names_cap == 0u)
                              ? DW_DARWIN_LOCAL_NAMES_CAP
                              : scratch->local_child_names_cap;
        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2u) {
                return false;
            }
            next_cap *= 2u;
        }
        char *grown = (char *)realloc(scratch->local_child_names, next_cap);
        if (grown == NULL) {
            return false;
        }
        scratch->local_child_names = grown;
        scratch->local_child_names_cap = next_cap;
    }

    size_t name_off = scratch->local_child_names_len;
    memcpy(scratch->local_child_names + name_off, name, name_len);
    scratch->local_child_names[name_off + name_len] = '\0';
    scratch->local_child_names_len = name_off + name_len + 1u;

    DwLocalChildDir *dst = &scratch->local_children[scratch->local_children_len++];
    dst->node_id = node_id;
    dst->name_off = name_off;
    dst->name_len = (uint16_t)name_len;
    dst->is_cache_dir = is_cache_dir;
    return true;
}

static bool dw_dfs_path_ensure(DwScannerWorkerScratch *scratch, size_t needed_bytes) {
    if (needed_bytes <= scratch->dfs_path_cap) {
        return true;
    }
    size_t next_cap =
        (scratch->dfs_path_cap == 0u) ? DW_DARWIN_DFS_PATH_CAP : scratch->dfs_path_cap;
    while (next_cap < needed_bytes) {
        if (next_cap > SIZE_MAX / 2u) {
            return false;
        }
        next_cap *= 2u;
    }
    char *grown = (char *)realloc(scratch->dfs_path_buf, next_cap);
    if (grown == NULL) {
        return false;
    }
    scratch->dfs_path_buf = grown;
    scratch->dfs_path_cap = next_cap;
    return true;
}

static bool dw_dfs_path_push(DwScannerWorkerScratch *scratch,
                             size_t parent_len,
                             const char *name,
                             size_t name_len,
                             size_t *out_new_len) {
    bool parent_is_slash = (parent_len == 1u && scratch->dfs_path_buf[0] == '/');
    size_t sep_len = parent_is_slash ? 0u : 1u;
    size_t new_len = parent_len + sep_len + name_len;
    if (!dw_dfs_path_ensure(scratch, new_len + 1u)) {
        return false;
    }
    size_t pos = parent_len;
    if (sep_len > 0u) {
        scratch->dfs_path_buf[pos++] = '/';
    }
    memcpy(scratch->dfs_path_buf + pos, name, name_len);
    scratch->dfs_path_buf[new_len] = '\0';
    *out_new_len = new_len;
    return true;
}

static inline size_t dw_effective_local_fd_stack_max(const DwScannerBackendState *backend) {
    uint32_t workers = (backend->worker_count > 0u) ? backend->worker_count : 1u;
    uint32_t limit = backend->nofile_cur;
    if (limit == 0u) {
        return 1u;
    }
    const uint32_t reserve = 24u;
    if (limit <= reserve + workers) {
        return 1u;
    }
    uint32_t budget = (limit - reserve) / workers;
    if (budget < 1u) {
        budget = 1u;
    }
    if (budget > DW_LOCAL_FD_STACK_MAX) {
        budget = DW_LOCAL_FD_STACK_MAX;
    }
    return (size_t)budget;
}

static DwError dw_darwin_wq_push_dir(DwScannerWorkerCtx *ctx,
                                     const char *parent_path,
                                     size_t parent_len,
                                     DwNodeId child_id,
                                     uint16_t child_depth,
                                     const char *name,
                                     size_t name_len) {
    char stack_path[DW_PATH_MAX];
    char *child_path = NULL;
    bool heap_path = false;
    if (!dw_join_child_path(parent_path,
                            parent_len,
                            name,
                            name_len,
                            stack_path,
                            sizeof(stack_path),
                            &child_path,
                            &heap_path)) {
        return DW_ERR_OOM;
    }
    dw_atomic_add_u32_rlx(&ctx->backend->queued_dirs, 1u);
    DwError perr = dw_wq_push(ctx->wq, child_id, child_depth, child_path);
    if (perr != DW_OK) {
        dw_atomic_sub_u32_rlx(&ctx->backend->queued_dirs, 1u);
    }
    if (heap_path) {
        free(child_path);
    }
    return perr;
}

static int dw_darwin_str_cmp(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static uint64_t dw_darwin_hash_sorted_names(char **names, uint32_t count) {
    if (names == NULL || count == 0u) {
        return 0u;
    }
    if (count > 1u) {
        qsort(names, count, sizeof(*names), dw_darwin_str_cmp);
    }
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0u; i < count; i++) {
        const unsigned char *p = (const unsigned char *)names[i];
        while (*p != '\0') {
            h ^= (uint64_t)(*p++);
            h *= 1099511628211ULL;
        }
        h ^= 0xffULL;
        h *= 1099511628211ULL;
    }
    return h;
}

/*
 * Fast unprivileged APFS snapshot count + identity fingerprint via fs_snapshot_list(2)
 * (~0.05 ms), falling back to dw_platform_list_apfs_snapshots() (diskutil) if restricted.
 */
static bool dw_probe_apfs_snapshots(const char *mount_point,
                                    uint32_t *out_count,
                                    uint64_t *out_fingerprint) {
    *out_count = 0u;
    *out_fingerprint = 0u;
    if (mount_point == NULL || mount_point[0] == '\0') {
        return false;
    }

    int mfd = -1;
    do {
        mfd = open(mount_point, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    } while (mfd < 0 && errno == EINTR);
    if (mfd >= 0) {
        struct attrlist sal;
        memset(&sal, 0, sizeof(sal));
        sal.bitmapcount = ATTR_BIT_MAP_COUNT;
        sal.commonattr = ATTR_CMN_RETURNED_ATTRS |
                         ATTR_CMN_NAME |
                         ATTR_CMN_OBJID |
                         ATTR_CMN_FILEID;

        uint8_t sbuf[4096];
        char **keys = NULL;
        uint32_t ncount = 0u;
        uint32_t ncap = 0u;
        bool ok = true;
        bool saw_eof = false;
        for (uint32_t iter = 0u; iter < 1024u; iter++) {
            int rc = fs_snapshot_list(mfd, &sal, sbuf, sizeof(sbuf), 0u);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                ok = false;
                break;
            }
            if (rc == 0) {
                saw_eof = true;
                break;
            }
            size_t off = 0u;
            for (int si = 0; si < rc; si++) {
                if (off + sizeof(uint32_t) > sizeof(sbuf)) {
                    ok = false;
                    break;
                }
                uint32_t elen = 0u;
                memcpy(&elen, sbuf + off, sizeof(elen));
                if (elen < sizeof(uint32_t) + sizeof(attribute_set_t) ||
                    (size_t)elen > sizeof(sbuf) - off) {
                    ok = false;
                    break;
                }
                size_t end = off + (size_t)elen;
                size_t cur = off + sizeof(uint32_t);
                off = end;

                attribute_set_t ret;
                if (!dw_read_unaligned(sbuf, &cur, end, &ret, sizeof(ret))) {
                    ok = false;
                    break;
                }
                const char *np = "";
                size_t nlen = 0u;
                if ((ret.commonattr & ATTR_CMN_NAME) != 0u) {
                    size_t nref_off = cur;
                    attrreference_t nref;
                    if (!dw_read_unaligned(sbuf, &cur, end, &nref, sizeof(nref)) ||
                        nref.attr_dataoffset < 0 ||
                        (size_t)nref.attr_dataoffset >= end - nref_off) {
                        ok = false;
                        break;
                    }
                    size_t nabs = nref_off + (size_t)nref.attr_dataoffset;
                    if ((size_t)nref.attr_length > end - nabs) {
                        ok = false;
                        break;
                    }
                    np = (const char *)(sbuf + nabs);
                    nlen = strnlen(np, (size_t)nref.attr_length);
                }
                fsobj_id_t oid = { 0u, 0u };
                bool has_oid = false;
                if ((ret.commonattr & ATTR_CMN_OBJID) != 0u) {
                    if (!dw_read_unaligned(sbuf, &cur, end, &oid, sizeof(oid))) {
                        ok = false;
                        break;
                    }
                    has_oid = true;
                }
                uint64_t sfid = 0u;
                bool has_sfid = false;
                if ((ret.commonattr & ATTR_CMN_FILEID) != 0u) {
                    if (!dw_read_unaligned(sbuf, &cur, end, &sfid, sizeof(sfid))) {
                        ok = false;
                        break;
                    }
                    has_sfid = true;
                }
                /* P0-4: Require immutable snapshot ID (XID/objid or fileid), never name alone. */
                if (!has_oid && !has_sfid) {
                    ok = false;
                    break;
                }
                char key_buf[512];
                int kn = snprintf(key_buf, sizeof(key_buf), "%u:%u:%llu:%.*s",
                                  (unsigned)oid.fid_objno,
                                  (unsigned)oid.fid_generation,
                                  (unsigned long long)sfid,
                                  (int)((nlen > 384u) ? 384u : nlen),
                                  np);
                if (kn <= 0 || (size_t)kn >= sizeof(key_buf)) {
                    ok = false;
                    break;
                }
                if (ncount == ncap) {
                    uint32_t next_cap = (ncap == 0u) ? 16u : ncap * 2u;
                    char **grown = (char **)realloc(keys, (size_t)next_cap * sizeof(*grown));
                    if (grown == NULL) {
                        ok = false;
                        break;
                    }
                    keys = grown;
                    ncap = next_cap;
                }
                char *dup = (char *)malloc((size_t)kn + 1u);
                if (dup == NULL) {
                    ok = false;
                    break;
                }
                memcpy(dup, key_buf, (size_t)kn + 1u);
                keys[ncount++] = dup;
            }
            if (!ok) {
                break;
            }
        }
        (void)close(mfd);
        ok = ok && saw_eof;
        if (ok) {
            *out_count = ncount;
            *out_fingerprint = dw_darwin_hash_sorted_names(keys, ncount);
        }
        for (uint32_t i = 0u; i < ncount; i++) {
            free(keys[i]);
        }
        free(keys);
        if (ok) {
            return true;
        }
    }

    DwApfsSnapshotInfo *snaps = NULL;
    uint32_t count = 0u;
    if (dw_platform_list_apfs_snapshots(mount_point, &snaps, &count) == DW_OK) {
        char **keys = (count > 0u) ? (char **)calloc((size_t)count, sizeof(*keys)) : NULL;
        bool ok = (count == 0u || keys != NULL);
        for (uint32_t i = 0u; ok && i < count; i++) {
            if (snaps[i].uuid[0] == '\0' && snaps[i].xid == 0u) {
                ok = false;
                break;
            }
            char kbuf[128];
            int kn = snprintf(kbuf, sizeof(kbuf), "%s:%llu",
                              snaps[i].uuid,
                              (unsigned long long)snaps[i].xid);
            if (kn <= 0 || (size_t)kn >= sizeof(kbuf)) {
                ok = false;
                break;
            }
            keys[i] = (char *)malloc((size_t)kn + 1u);
            if (keys[i] == NULL) {
                ok = false;
                break;
            }
            memcpy(keys[i], kbuf, (size_t)kn + 1u);
        }
        if (ok) {
            *out_count = count;
            *out_fingerprint = dw_darwin_hash_sorted_names(keys, count);
        }
        if (keys != NULL) {
            for (uint32_t i = 0u; i < count; i++) {
                free(keys[i]);
            }
            free(keys);
        }
        free(snaps);
        return ok;
    }
    return false;
}

/* Read one 8-byte ATTR_CMNEXT_* attribute of a single directory entry. */
static bool dw_query_single_cmnext(int dirfd,
                                   const char *name,
                                   size_t name_len,
                                   attrgroup_t attr,
                                   uint64_t *out_value,
                                   int *out_errno) {
    if (out_errno != NULL) {
        *out_errno = 0;
    }
    if (name == NULL || name_len == 0u || name_len >= DW_NAME_MAX) {
        return false;
    }
    char name_cstr[DW_NAME_MAX];
    memcpy(name_cstr, name, name_len);
    name_cstr[name_len] = '\0';

    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS;
    al.forkattr = attr;

    uint8_t buf[64];
    int rc = -1;
    do {
        rc = getattrlistat(dirfd, name_cstr, &al, buf, sizeof(buf),
                           FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED);
    } while (rc != 0 && errno == EINTR);
    if (rc != 0) {
        if (out_errno != NULL) {
            *out_errno = errno;
        }
        return false;
    }
    uint32_t len = 0u;
    memcpy(&len, buf, sizeof(len));
    if (len < sizeof(uint32_t) + sizeof(attribute_set_t) || len > sizeof(buf)) {
        return false;
    }
    size_t cur = sizeof(uint32_t);
    attribute_set_t ret;
    return dw_read_unaligned(buf, &cur, (size_t)len, &ret, sizeof(ret)) &&
           (ret.forkattr & attr) != 0u &&
           dw_read_unaligned(buf, &cur, (size_t)len, out_value, sizeof(*out_value));
}

/*
 * Query exact ATTR_CMNEXT_PRIVATESIZE for a single partially diverged APFS
 * clone (EF_MAY_SHARE_BLOCKS without EF_SHARES_ALL_BLOCKS) on snapshot-free
 * volumes where bulk PRIVATESIZE is omitted to avoid 10x extent-tree walks.
 */
static uint64_t dw_query_single_private_size(int dirfd,
                                             const char *name,
                                             size_t name_len,
                                             uint64_t fallback_alloc,
                                             bool *out_ok,
                                             int *out_errno) {
    uint64_t raw = 0u;
    if (!dw_query_single_cmnext(dirfd, name, name_len, ATTR_CMNEXT_PRIVATESIZE, &raw, out_errno)) {
        if (out_ok != NULL) {
            *out_ok = false;
        }
        return fallback_alloc;
    }
    if (out_ok != NULL) {
        *out_ok = true;
    }
    return (raw <= (uint64_t)INT64_MAX) ? raw : 0u;
}

static bool dw_probe_child_tm_excluded(int parent_fd, const char *name, size_t name_len) {
    if (name == NULL || name_len == 0u || name_len >= DW_NAME_MAX) {
        return false;
    }
    char name_cstr[DW_NAME_MAX];
    memcpy(name_cstr, name, name_len);
    name_cstr[name_len] = '\0';
    int cfd = -1;
    do {
        cfd = openat(parent_fd, name_cstr, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    } while (cfd < 0 && errno == EINTR);
    if (cfd < 0) {
        return false;
    }
    ssize_t xrc = -1;
    do {
        xrc = fgetxattr(cfd, DW_TM_EXCLUDE_XATTR, NULL, 0u, 0u, 0);
    } while (xrc < 0 && errno == EINTR);
    bool excluded = (xrc >= 0);
    (void)close(cfd);
    return excluded;
}

/* ============================================================================
 * Backend Lifecycle: Volume Initialization & Per-Worker Scratch
 * ============================================================================ */

DwError dw_scanner_backend_init(const char *root_path,
                                const DwScanOptions *opts,
                                DwScannerBackendState *out_backend,
                                DwVolumeStats *out_volume,
                                int64_t *out_root_birthtime,
                                int64_t *out_root_mtime,
                                uint32_t *out_root_flags) {
    memset(out_backend, 0, sizeof(*out_backend));
    memset(out_volume, 0, sizeof(*out_volume));
    *out_root_birthtime = 0;
    *out_root_mtime = 0;
    *out_root_flags = DW_FLAG_DIR;

    /*
     * Trap #4: Defensively disable dataless file materialization for the
     * process so scanning never triggers iCloud / FileProvider downloads.
     */
#if defined(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES) && defined(IOPOL_MATERIALIZE_DATALESS_FILES_OFF)
    (void)setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES,
                         IOPOL_SCOPE_PROCESS,
                         IOPOL_MATERIALIZE_DATALESS_FILES_OFF);
#endif

    /*
     * Raise soft RLIMIT_NOFILE up to min(rlim_max, 8192) so 16 workers holding
     * up to DW_LOCAL_FD_STACK_MAX open directory FDs each have ample headroom,
     * then record the effective soft limit to bound per-worker FD stack depth.
     */
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rlim_t target = 8192u;
        if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < target) {
            target = rl.rlim_max;
        }
        if (rl.rlim_cur < target) {
            rl.rlim_cur = target;
            (void)setrlimit(RLIMIT_NOFILE, &rl);
        }
        if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
            if (rl.rlim_cur == RLIM_INFINITY || rl.rlim_cur > (rlim_t)UINT32_MAX) {
                out_backend->nofile_cur = UINT32_MAX;
            } else {
                out_backend->nofile_cur = (uint32_t)rl.rlim_cur;
            }
        }
    }

    struct stat root_st;
    if (stat(root_path, &root_st) != 0) {
        int e = errno;
        if (e == ENOENT || e == ENOTDIR) {
            return DW_ERR_NOT_FOUND;
        }
        if (e == EACCES || e == EPERM) {
            return DW_ERR_PERM;
        }
        return DW_ERR_IO;
    }
    if (!S_ISDIR(root_st.st_mode)) {
        return DW_ERR_INVALID_ARG;
    }

    out_backend->root_dev = (uint64_t)(uint32_t)root_st.st_dev;
    out_backend->root_file_id = (uint64_t)root_st.st_ino;
    *out_root_birthtime = (int64_t)root_st.st_birthtimespec.tv_sec;
    *out_root_mtime = (int64_t)root_st.st_mtimespec.tv_sec;
    if ((root_st.st_flags & UF_HIDDEN) != 0u) {
        *out_root_flags |= DW_FLAG_HIDDEN;
    }
#ifdef SF_DATALESS
    if ((root_st.st_flags & SF_DATALESS) != 0u) {
        *out_root_flags |= DW_FLAG_DATALESS;
    }
#endif
    if (opts->check_tm_xattr) {
        if (getxattr(root_path, DW_TM_EXCLUDE_XATTR, NULL, 0u, 0u, 0) >= 0) {
            *out_root_flags |= DW_FLAG_TM_EXCLUDED;
        }
    }

    struct statfs sfs;
    if (statfs(root_path, &sfs) == 0) {
        size_t mlen = strnlen(sfs.f_mntonname, sizeof(sfs.f_mntonname));
        if (mlen >= sizeof(out_volume->mount_point)) {
            mlen = sizeof(out_volume->mount_point) - 1u;
        }
        memcpy(out_volume->mount_point, sfs.f_mntonname, mlen);
        out_volume->mount_point[mlen] = '\0';

        size_t flen = strnlen(sfs.f_fstypename, sizeof(sfs.f_fstypename));
        if (flen >= sizeof(out_volume->fs_type)) {
            flen = sizeof(out_volume->fs_type) - 1u;
        }
        memcpy(out_volume->fs_type, sfs.f_fstypename, flen);
        out_volume->fs_type[flen] = '\0';

        uint64_t bsize = (uint64_t)sfs.f_bsize;
        out_volume->total_bytes = (uint64_t)sfs.f_blocks * bsize;
        out_volume->free_bytes = (uint64_t)sfs.f_bfree * bsize;
        out_volume->avail_bytes = (uint64_t)sfs.f_bavail * bsize;
        out_volume->used_bytes = (out_volume->total_bytes >= out_volume->free_bytes)
                                     ? (out_volume->total_bytes - out_volume->free_bytes)
                                     : 0u;
        out_volume->is_apfs = (strcmp(out_volume->fs_type, "apfs") == 0);
        out_backend->is_local_fixed_vol =
            ((sfs.f_flags & MNT_LOCAL) != 0u)
#ifdef MNT_REMOVABLE
            && ((sfs.f_flags & MNT_REMOVABLE) == 0u)
#endif
            ;

        char resolved_root[PATH_MAX];
        if (realpath(root_path, resolved_root) != NULL) {
            out_volume->is_volume_root_scan = (strcmp(resolved_root, out_volume->mount_point) == 0);
        } else {
            out_volume->is_volume_root_scan = (strcmp(root_path, out_volume->mount_point) == 0);
        }
    }

    /*
     * Trap #6: Query volume capabilities via getattrlist(ATTR_VOL_CAPABILITIES)
     * to detect VOL_CAP_FMT_CLONE_MAPPING / VOL_CAP_INT_CLONE before requesting
     * FSOPT_ATTR_CMN_EXTENDED. Non-APFS volumes cleanly omit CMNEXT attributes.
     */
    struct attrlist vol_al;
    memset(&vol_al, 0, sizeof(vol_al));
    vol_al.bitmapcount = ATTR_BIT_MAP_COUNT;
    vol_al.volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES;

    struct {
        uint32_t length;
        vol_capabilities_attr_t caps;
    } vol_buf;
    memset(&vol_buf, 0, sizeof(vol_buf));

    bool has_clone_mapping = false;
    bool has_int_clone = false;
    const char *cap_path =
        (out_volume->mount_point[0] != '\0') ? out_volume->mount_point : root_path;
    if (getattrlist(cap_path, &vol_al, &vol_buf, sizeof(vol_buf), 0u) == 0 &&
        vol_buf.length >= sizeof(vol_buf)) {
        uint32_t fmt_valid = vol_buf.caps.valid[VOL_CAPABILITIES_FORMAT];
        uint32_t fmt_cap = vol_buf.caps.capabilities[VOL_CAPABILITIES_FORMAT];
        uint32_t int_valid = vol_buf.caps.valid[VOL_CAPABILITIES_INTERFACES];
        uint32_t int_cap = vol_buf.caps.capabilities[VOL_CAPABILITIES_INTERFACES];

#ifdef VOL_CAP_FMT_CLONE_MAPPING
        if ((fmt_valid & VOL_CAP_FMT_CLONE_MAPPING) != 0u &&
            (fmt_cap & VOL_CAP_FMT_CLONE_MAPPING) != 0u) {
            has_clone_mapping = true;
        }
#endif
#ifdef VOL_CAP_INT_CLONE
        if ((int_valid & VOL_CAP_INT_CLONE) != 0u &&
            (int_cap & VOL_CAP_INT_CLONE) != 0u) {
            has_int_clone = true;
        }
#endif
    }

    bool supports_ext = has_clone_mapping || has_int_clone || out_volume->is_apfs;
    out_volume->supports_clone_mapping = has_clone_mapping || has_int_clone;
    out_backend->is_apfs = out_volume->is_apfs;
    out_backend->supports_clone_mapping = out_volume->supports_clone_mapping;
    out_backend->is_volume_root_scan = out_volume->is_volume_root_scan;
    dw_atomic_store_u32_rel(&out_backend->use_cmnext, supports_ext ? 1u : 0u);

    /*
     * Probe APFS snapshot count once upfront so bulk getattrlistbulk(2) can
     * omit ATTR_CMNEXT_PRIVATESIZE when snapshot_count == 0 (avoiding ~10x
     * XNU extent-tree walks while preserving bit-exact private_size).
     */
    if (out_volume->is_apfs && out_volume->mount_point[0] != '\0') {
        uint32_t snap_cnt = 0u;
        uint64_t snap_fp = 0u;
        if (dw_probe_apfs_snapshots(out_volume->mount_point, &snap_cnt, &snap_fp)) {
            out_volume->snapshot_count = snap_cnt;
            out_backend->has_snapshots = (snap_cnt > 0u);
            out_backend->snapshots_probed = true;
            out_backend->snapshot_fingerprint = snap_fp;
        } else {
            out_backend->has_snapshots = true;
            out_backend->snapshots_probed = false;
            out_backend->snapshot_fingerprint = 0u;
        }
    }

    char active_cache_dir[DW_PATH_MAX];
    if (dw_scan_cache_resolve_dir_path(opts, active_cache_dir, sizeof(active_cache_dir))) {
        struct stat cst;
        if (stat(active_cache_dir, &cst) == 0 && S_ISDIR(cst.st_mode)) {
            out_backend->has_cache_dir_id = true;
            out_backend->cache_dir_dev = (uint64_t)(uint32_t)cst.st_dev;
            out_backend->cache_dir_ino = (uint64_t)cst.st_ino;
        }
    }

    return DW_OK;
}

DwScannerWorkerScratch *dw_scanner_backend_scratch_create(void) {
    DwScannerWorkerScratch *scratch = (DwScannerWorkerScratch *)calloc(1u, sizeof(*scratch));
    if (scratch == NULL) {
        return NULL;
    }

    scratch->bulk_buf = (uint8_t *)malloc(DW_DARWIN_BULK_BUF_SIZE);
    scratch->batch =
        (DwNodeInput *)malloc(DW_DARWIN_INITIAL_BATCH_CAP * sizeof(*scratch->batch));
    scratch->pending_dirs =
        (DwPendingChildDir *)malloc(DW_DARWIN_INITIAL_DIRS_CAP * sizeof(*scratch->pending_dirs));
    scratch->local_children =
        (DwLocalChildDir *)malloc(DW_DARWIN_LOCAL_CHILDREN_CAP * sizeof(*scratch->local_children));
    scratch->local_child_names = (char *)malloc(DW_DARWIN_LOCAL_NAMES_CAP);
    scratch->dfs_path_buf = (char *)malloc(DW_DARWIN_DFS_PATH_CAP);
    if (scratch->bulk_buf == NULL || scratch->batch == NULL || scratch->pending_dirs == NULL ||
        scratch->local_children == NULL || scratch->local_child_names == NULL ||
        scratch->dfs_path_buf == NULL) {
        free(scratch->bulk_buf);
        free(scratch->batch);
        free(scratch->pending_dirs);
        free(scratch->local_children);
        free(scratch->local_child_names);
        free(scratch->dfs_path_buf);
        free(scratch);
        return NULL;
    }

    scratch->bulk_buf_cap = DW_DARWIN_BULK_BUF_SIZE;
    scratch->batch_cap = DW_DARWIN_INITIAL_BATCH_CAP;
    scratch->pending_dirs_cap = DW_DARWIN_INITIAL_DIRS_CAP;
    scratch->local_children_cap = DW_DARWIN_LOCAL_CHILDREN_CAP;
    scratch->local_child_names_cap = DW_DARWIN_LOCAL_NAMES_CAP;
    scratch->dfs_path_cap = DW_DARWIN_DFS_PATH_CAP;
    for (size_t i = 0u; i < DW_LOCAL_FD_STACK_MAX; i++) {
        scratch->frames[i].dirfd = -1;
    }
    scratch->watch = dw_open_watch_register();
    return scratch;
}

void dw_scanner_backend_scratch_destroy(DwScannerWorkerScratch *scratch) {
    if (scratch == NULL) {
        return;
    }
    dw_open_watch_unregister(scratch->watch);
    free(scratch->bulk_buf);
    free(scratch->batch);
    free(scratch->pending_dirs);
    free(scratch->local_children);
    free(scratch->local_child_names);
    free(scratch->dfs_path_buf);
    free(scratch->fallback_names);
    free(scratch->fallback_name_offs);
    free(scratch->batch_dir_bidx);
    free(scratch->batch_dir_didx);
    free(scratch->batch_dir_inos);
    free(scratch->batch_shared_refs);
    free(scratch);
}

static bool dw_ensure_batch_dir_inos_cap(DwScannerWorkerScratch *scratch, uint32_t needed) {
    if (needed <= scratch->batch_dir_inos_cap) {
        return true;
    }
    uint32_t ncap = (scratch->batch_dir_inos_cap == 0u) ? 64u : scratch->batch_dir_inos_cap;
    while (ncap < needed) {
        if (ncap > UINT32_MAX / 2u) {
            return false;
        }
        ncap *= 2u;
    }
    uint32_t *bidx = (uint32_t *)realloc(scratch->batch_dir_bidx, (size_t)ncap * sizeof(*bidx));
    if (bidx == NULL) {
        return false;
    }
    scratch->batch_dir_bidx = bidx;
    uint32_t *didx = (uint32_t *)realloc(scratch->batch_dir_didx, (size_t)ncap * sizeof(*didx));
    if (didx == NULL) {
        return false;
    }
    scratch->batch_dir_didx = didx;
    uint64_t *inos = (uint64_t *)realloc(scratch->batch_dir_inos, (size_t)ncap * sizeof(*inos));
    if (inos == NULL) {
        return false;
    }
    scratch->batch_dir_inos = inos;
    scratch->batch_dir_inos_cap = ncap;
    return true;
}

static bool dw_ensure_batch_shared_cap(DwScannerWorkerScratch *scratch, uint32_t needed) {
    if (needed <= scratch->batch_shared_cap) {
        return true;
    }
    uint32_t ncap = (scratch->batch_shared_cap == 0u) ? 64u : scratch->batch_shared_cap;
    while (ncap < needed) {
        if (ncap > UINT32_MAX / 2u) {
            return false;
        }
        ncap *= 2u;
    }
    DwCacheSharedRef *grown =
        (DwCacheSharedRef *)realloc(scratch->batch_shared_refs, (size_t)ncap * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    scratch->batch_shared_refs = grown;
    scratch->batch_shared_cap = ncap;
    return true;
}

static inline bool dw_darwin_recording_active(const DwScannerWorkerCtx *ctx) {
    return ctx->cache_recorder != NULL && !dw_cache_recorder_has_failed(ctx->cache_recorder);
}

static void dw_darwin_disable_recording(DwScannerWorkerCtx *ctx) {
    dw_cache_recorder_mark_failed(ctx->cache_recorder);
    if (ctx->shallow_table != NULL) {
        dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
    }
}

static DwError dw_darwin_flush_cache_meta(DwScannerWorkerCtx *ctx,
                                          DwScannerWorkerScratch *scratch,
                                          DwNodeId first_id,
                                          uint32_t dir_ino_count,
                                          uint32_t shared_count) {
    if (!dw_darwin_recording_active(ctx) || (dir_ino_count == 0u && shared_count == 0u)) {
        return DW_OK;
    }
    if (dir_ino_count > 0u) {
        dw_tree_lock(ctx->tree);
        for (uint32_t i = 0u; i < dir_ino_count; i++) {
            scratch->batch_dir_didx[i] =
                dw_tree_dir_index(ctx->tree, first_id + scratch->batch_dir_bidx[i]);
        }
        dw_tree_unlock(ctx->tree);
    }
    for (uint32_t i = 0u; i < shared_count; i++) {
        scratch->batch_shared_refs[i].node_id += first_id;
    }
    /*
     * Cache-recorder budget exhaustion is non-fatal (P1-1): on full scans it
     * disables cache recording/saving while letting the scan finish; on
     * incremental scans it invalidates the attempt so reconciliation restarts
     * cleanly as a full scan with recording disabled.
     */
    if (dw_cache_recorder_add_batch_meta(ctx->cache_recorder,
                                         scratch->batch_dir_didx,
                                         scratch->batch_dir_inos,
                                         dir_ino_count,
                                         scratch->batch_shared_refs,
                                         shared_count) != DW_OK) {
        dw_darwin_disable_recording(ctx);
    }
    return DW_OK;
}

/* ============================================================================
 * Large Folder Warm-Up
 * ============================================================================
 *
 * One listing call fetches the metadata of every file in turn. For a cache folder with
 * 50,000 files that are not in memory yet, that is seconds of single 4 KB reads on one
 * thread. Ask for the same attributes from several threads first, so the listing finds
 * them in memory.
 */

#define DW_WARM_MIN_ENTRIES 4096u
#define DW_WARM_THREADS 8u
#define DW_WARM_CHUNK 32u
#define DW_WARM_COLD_NS_PER_ENTRY 12000u

typedef struct DwFolderWarmer {
    int dirfd;
    char *names;
    uint32_t *name_offs;
    uint32_t count;
    bool use_cmnext;
    DW_ATOMIC_U32 next;
    DW_ATOMIC_U32 stop;
    pthread_t threads[DW_WARM_THREADS];
    uint32_t thread_count;
} DwFolderWarmer;

static void *dw_folder_warmer_main(void *arg) {
    DwFolderWarmer *w = (DwFolderWarmer *)arg;
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_FILEID;
    al.fileattr = ATTR_FILE_ALLOCSIZE;
    al.forkattr = w->use_cmnext ? (ATTR_CMNEXT_CLONEID | ATTR_CMNEXT_EXT_FLAGS) : 0u;
    const unsigned int opts = FSOPT_NOFOLLOW | (w->use_cmnext ? FSOPT_ATTR_CMN_EXTENDED : 0u);
    while (atomic_load_explicit(&w->stop, memory_order_relaxed) == 0u) {
        uint32_t first = atomic_fetch_add_explicit(&w->next, DW_WARM_CHUNK, memory_order_relaxed);
        if (first >= w->count) {
            break;
        }
        uint32_t end = (w->count - first > DW_WARM_CHUNK) ? first + DW_WARM_CHUNK : w->count;
        for (uint32_t i = first; i < end; i++) {
            uint8_t buf[64];
            (void)getattrlistat(w->dirfd, w->names + w->name_offs[i], &al, buf, sizeof(buf), opts);
        }
    }
    return NULL;
}

static void dw_folder_warmer_finish(DwFolderWarmer *w) {
    if (w == NULL) {
        return;
    }
    atomic_store_explicit(&w->stop, 1u, memory_order_relaxed);
    for (uint32_t i = 0u; i < w->thread_count; i++) {
        (void)pthread_join(w->threads[i], NULL);
    }
    free(w->names);
    free(w->name_offs);
    free(w);
}

static uint32_t dw_folder_entry_count(int dirfd) {
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.dirattr = ATTR_DIR_ENTRYCOUNT;
    uint32_t out[2] = { 0u, 0u };
    return (fgetattrlist(dirfd, &al, out, sizeof(out), 0u) == 0) ? out[1] : 0u;
}

/* Returns NULL when the folder is too small to gain anything. skip entries are listed already. */
static DwFolderWarmer *dw_folder_warmer_start(int dirfd, uint32_t skip, bool use_cmnext) {
    uint32_t total = dw_folder_entry_count(dirfd);
    if (total < skip || total - skip < DW_WARM_MIN_ENTRIES) {
        return NULL;
    }
    DwFolderWarmer *w = (DwFolderWarmer *)calloc(1u, sizeof(*w));
    int fd = (w != NULL) ? openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    DIR *dp = (fd >= 0) ? fdopendir(fd) : NULL;
    if (dp == NULL) {
        if (fd >= 0) {
            (void)close(fd);
        }
        free(w);
        return NULL;
    }
    size_t used = 0u;
    size_t cap = (size_t)total * 32u;
    w->dirfd = dirfd;
    w->use_cmnext = use_cmnext;
    w->names = (char *)malloc(cap);
    w->name_offs = (uint32_t *)malloc((size_t)total * sizeof(*w->name_offs));
    struct dirent *de = NULL;
    while (w->names != NULL && w->name_offs != NULL && w->count < total && (de = readdir(dp)) != NULL) {
        if (skip > 0u) {
            skip--;
            continue;
        }
        size_t len = strlen(de->d_name) + 1u;
        if (len > cap - used) {
            char *grown = (cap <= UINT32_MAX / 4u) ? (char *)realloc(w->names, cap * 2u) : NULL;
            if (grown == NULL) {
                break;
            }
            w->names = grown;
            cap *= 2u;
        }
        memcpy(w->names + used, de->d_name, len);
        w->name_offs[w->count++] = (uint32_t)used;
        used += len;
    }
    (void)closedir(dp);
    for (uint32_t i = 0u; i < DW_WARM_THREADS && w->count > 0u; i++) {
        if (pthread_create(&w->threads[w->thread_count], NULL, dw_folder_warmer_main, w) == 0) {
            w->thread_count++;
        }
    }
    return w;
}

/* ============================================================================
 * Fallback POSIX Enumeration (only if getattrlistbulk returns ENOTSUP)
 * ============================================================================ */

static DwError dw_darwin_fallback_flush(DwScannerWorkerCtx *ctx,
                                        DwScannerWorkerScratch *scratch,
                                        DwNodeId dir_node_id,
                                        uint16_t dir_depth,
                                        const char *dir_path,
                                        size_t parent_len,
                                        uint32_t batch_count,
                                        uint32_t pending_dir_count,
                                        uint32_t dir_ino_count,
                                        uint32_t shared_count) {
    if (batch_count == 0u) {
        return DW_OK;
    }

    for (uint32_t i = 0u; i < batch_count; i++) {
        scratch->batch[i].name = scratch->fallback_names + scratch->fallback_name_offs[i];
    }

    DwNodeId first_id = DW_NODE_NONE;
    DwError berr = dw_tree_add_batch(ctx->tree,
                                     dir_node_id,
                                     scratch->batch,
                                     batch_count,
                                     &first_id);
    if (berr != DW_OK) {
        return berr;
    }
    berr = dw_darwin_flush_cache_meta(ctx, scratch, first_id, dir_ino_count, shared_count);
    if (berr != DW_OK) {
        return berr;
    }

    uint16_t child_depth = (uint16_t)(dir_depth + 1u);
    for (uint32_t d = 0u; d < pending_dir_count; d++) {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }
        const DwPendingChildDir *pd = &scratch->pending_dirs[d];
        const char *child_name = scratch->fallback_names + pd->name_off;
        DwError perr = dw_darwin_wq_push_dir(ctx,
                                             dir_path,
                                             parent_len,
                                             first_id + pd->batch_idx,
                                             child_depth,
                                             child_name,
                                             (size_t)pd->name_len);
        if (perr != DW_OK) {
            return perr;
        }
    }
    return DW_OK;
}

static DwError dw_scan_dir_readdir_fallback(DwScannerWorkerCtx *ctx,
                                            DwScannerWorkerScratch *scratch,
                                            DwNodeId dir_node_id,
                                            uint16_t dir_depth,
                                            const char *dir_path,
                                            size_t parent_len,
                                            int dirfd,
                                            bool is_cache_dir,
                                            DwShallowDirInfo *shallow) {
    int dupfd = dup(dirfd);
    if (dupfd < 0) {
        dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
        return DW_OK;
    }
    DIR *dp = fdopendir(dupfd);
    if (dp == NULL) {
        (void)close(dupfd);
        dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
        return DW_OK;
    }

    uint32_t parent_extra_flags = 0u;
    uint32_t batch_count = 0u;
    uint32_t pending_dir_count = 0u;
    uint32_t batch_dir_ino_count = 0u;
    uint32_t batch_shared_count = 0u;
    uint64_t local_files = 0u;
    uint64_t local_bytes = 0u;
    scratch->fallback_names_len = 0u;

    DwError result = DW_OK;
    struct dirent *de = NULL;
    for (;;) {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }
        errno = 0;
        de = readdir(dp);
        if (de == NULL) {
            if (errno == EINTR) {
                continue;
            }
            if (errno != 0) {
                dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
                dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
            }
            break;
        }
        const char *name = de->d_name;
        if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'))) {
            continue;
        }
        size_t name_len = strlen(name);
        if (name_len == 0u || name_len > (size_t)UINT16_MAX) {
            continue;
        }
        if (is_cache_dir && dw_scan_cache_is_internal_artifact(name, name_len)) {
            continue;
        }

        struct stat st;
        int st_rc = -1;
        do {
            st_rc = fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW);
        } while (st_rc != 0 && errno == EINTR);
        if (st_rc != 0) {
            int e = errno;
            if (e == ENOENT) {
                continue;
            }
            dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
            if (e == EPERM || e == EACCES) {
                dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
            } else {
                dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
            }
            continue;
        }

        uint32_t flags = 0u;
        if (name[0] == '.' || (st.st_flags & UF_HIDDEN) != 0u) {
            flags |= DW_FLAG_HIDDEN;
        }
        if ((st.st_flags & UF_COMPRESSED) != 0u) {
            flags |= DW_FLAG_COMPRESSED;
        }
#ifdef SF_FIRMLINK
        if ((st.st_flags & SF_FIRMLINK) != 0u) {
            flags |= DW_FLAG_FIRMLINK;
        }
#endif
#ifdef SF_DATALESS
        if ((st.st_flags & SF_DATALESS) != 0u) {
            flags |= DW_FLAG_DATALESS;
        }
#endif

        bool is_dir = S_ISDIR(st.st_mode);
        bool is_reg = S_ISREG(st.st_mode);
        bool is_lnk = S_ISLNK(st.st_mode);

        if (is_dir) {
            flags |= DW_FLAG_DIR;
            if ((uint64_t)(uint32_t)st.st_dev != ctx->backend->root_dev) {
                flags |= DW_FLAG_MOUNTPOINT;
            }
        } else if (is_lnk) {
            flags |= DW_FLAG_SYMLINK;
        }

        if (ctx->opts->detect_git_markers && name_len == 4u && memcmp(name, ".git", 4u) == 0) {
            if (is_dir) {
                parent_extra_flags |= DW_FLAG_GIT_REPO;
            } else if (is_reg) {
                parent_extra_flags |= DW_FLAG_GIT_WORKTREE;
            }
        }
        if (ctx->opts->check_cachedir_tag && is_reg && (flags & DW_FLAG_DATALESS) == 0u &&
            name_len == 12u && memcmp(name, "CACHEDIR.TAG", 12u) == 0) {
            if (dw_verify_cachedir_tag(dirfd, "CACHEDIR.TAG")) {
                parent_extra_flags |= DW_FLAG_CACHEDIR_TAG;
            }
        }

        if (is_dir && shallow != NULL) {
            uint32_t boundary_mask = ctx->backend->is_volume_root_scan
                                         ? (uint32_t)DW_FLAG_MOUNTPOINT
                                         : (uint32_t)(DW_FLAG_MOUNTPOINT | DW_FLAG_FIRMLINK);
            bool blocked = (flags & DW_FLAG_DATALESS) != 0u ||
                           (ctx->opts->stay_on_filesystem && (flags & boundary_mask) != 0u);
            DwNodeId survived_id = DW_NODE_NONE;
            if (!blocked &&
                dw_shallow_match_and_mark_observed(shallow, name, name_len,
                                                   (uint64_t)st.st_ino, &survived_id)) {
                int64_t sbt = (int64_t)st.st_birthtimespec.tv_sec;
                int64_t smt = (int64_t)st.st_mtimespec.tv_sec;
                if (sbt <= 0) {
                    sbt = smt;
                }
                uint32_t set_fl = flags & DW_FLAG_HIDDEN;
                uint32_t clr_fl = (~flags) & DW_FLAG_HIDDEN;
                if (ctx->opts->check_tm_xattr && dw_is_tm_xattr_candidate(name, name_len)) {
                    if (dw_probe_child_tm_excluded(dirfd, name, name_len)) {
                        set_fl |= DW_FLAG_TM_EXCLUDED;
                    } else {
                        clr_fl |= DW_FLAG_TM_EXCLUDED;
                    }
                }
                if (dw_tree_update_dir_meta(ctx->tree, survived_id, sbt, smt, set_fl, clr_fl) != DW_OK) {
                    dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
                    dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
                }
                continue;
            }
        }

        uint64_t alloc_bytes = 0u;
        uint64_t logical_bytes = 0u;
        uint64_t private_bytes = 0u;

        if (!is_dir) {
            logical_bytes = (st.st_size > 0) ? (uint64_t)st.st_size : 0u;
            alloc_bytes = (st.st_blocks > 0) ? (uint64_t)st.st_blocks * 512u : 0u;
            private_bytes = (st.st_nlink > 1u) ? 0u : alloc_bytes;

            if ((flags & DW_FLAG_DATALESS) != 0u) {
                alloc_bytes = 0u;
                private_bytes = 0u;
                dw_atomic_add_u64(&ctx->progress->dataless_skipped, 1u);
            } else {
                if (is_reg && (flags & DW_FLAG_COMPRESSED) == 0u &&
                    logical_bytes > 0u && alloc_bytes < logical_bytes) {
                    flags |= DW_FLAG_SPARSE;
                }
                if (is_reg && st.st_nlink > 1u) {
                    const uint64_t raw_alloc = alloc_bytes;
                    if (dw_darwin_recording_active(ctx)) {
                        if (!dw_ensure_batch_shared_cap(scratch, batch_shared_count + 1u)) {
                            dw_darwin_disable_recording(ctx);
                        } else {
                            int64_t hbt = (int64_t)st.st_birthtimespec.tv_sec;
                            int64_t hmt = (int64_t)st.st_mtimespec.tv_sec;
                            int64_t hacq = (hbt > hmt) ? hbt : hmt;
                            uint32_t hacq_u32 = (hacq <= 0) ? 0u
                                                            : ((hacq < (int64_t)UINT32_MAX) ? (uint32_t)hacq : UINT32_MAX);
                            DwCacheSharedRef *sr = &scratch->batch_shared_refs[batch_shared_count++];
                            memset(sr, 0, sizeof(*sr));
                            sr->key_lo = (uint64_t)st.st_ino;
                            sr->file_id = (uint64_t)st.st_ino;
                            sr->raw_alloc = raw_alloc;
                            sr->logical_size = logical_bytes;
                            sr->node_id = batch_count;
                            sr->dev_id = (uint32_t)st.st_dev;
                            sr->link_count = (uint32_t)st.st_nlink;
                            sr->acquired_time = hacq_u32;
                            sr->kind = DW_SHARED_KIND_HARDLINK;
                            sr->from_worker = 1u;
                        }
                    }
                    DwError derr = DW_OK;
                    bool is_first = dw_dedup_insert_if_absent(ctx->hardlink_dedup,
                                                              (uint64_t)(uint32_t)st.st_dev,
                                                              (uint64_t)st.st_ino,
                                                              &derr);
                    if (derr != DW_OK) {
                        dw_record_fatal_error(ctx->fatal_error, derr);
                        result = derr;
                        break;
                    }
                    if (!is_first) {
                        flags |= DW_FLAG_HARDLINK_DUP;
                        if (alloc_bytes > 0u) {
                            dw_atomic_add_u64(ctx->hardlink_dedup_saved_bytes, alloc_bytes);
                        }
                        dw_atomic_add_u64(&ctx->progress->hardlinks_deduped, 1u);
                        alloc_bytes = 0u;
                        private_bytes = 0u;
                    }
                }
            }
            local_files++;
            local_bytes += alloc_bytes;
        } else {
            if (dw_darwin_recording_active(ctx)) {
                if (!dw_ensure_batch_dir_inos_cap(scratch, batch_dir_ino_count + 1u)) {
                    dw_darwin_disable_recording(ctx);
                } else {
                    scratch->batch_dir_bidx[batch_dir_ino_count] = batch_count;
                    scratch->batch_dir_inos[batch_dir_ino_count] = (uint64_t)st.st_ino;
                    batch_dir_ino_count++;
                }
            }
            if ((flags & DW_FLAG_DATALESS) != 0u) {
                dw_atomic_add_u64(&ctx->progress->dataless_skipped, 1u);
            }
        }

        int64_t bt = (int64_t)st.st_birthtimespec.tv_sec;
        int64_t mt = (int64_t)st.st_mtimespec.tv_sec;
        if (bt <= 0) {
            bt = mt;
        }

        size_t name_off = 0u;
        if (!dw_ensure_batch_cap(scratch, batch_count + 1u) ||
            !dw_ensure_fallback_name_offs_cap(scratch, batch_count + 1u) ||
            !dw_fallback_append_name(scratch, name, name_len, &name_off)) {
            result = DW_ERR_OOM;
            break;
        }

        /* On a volume root scan, MOUNTPOINT already covers firmlinks that leave the volume. */
        uint32_t boundary_mask = ctx->backend->is_volume_root_scan
                                     ? (uint32_t)DW_FLAG_MOUNTPOINT
                                     : (uint32_t)(DW_FLAG_MOUNTPOINT | DW_FLAG_FIRMLINK);
        if (is_dir && (flags & DW_FLAG_DATALESS) == 0u &&
            (!ctx->opts->stay_on_filesystem || (flags & boundary_mask) == 0u) &&
            (uint32_t)dir_depth + 1u <= ctx->effective_max_depth) {
            if (!dw_ensure_pending_dirs_cap(scratch, pending_dir_count + 1u)) {
                result = DW_ERR_OOM;
                break;
            }
            scratch->pending_dirs[pending_dir_count].batch_idx = batch_count;
            scratch->pending_dirs[pending_dir_count].name = NULL;
            scratch->pending_dirs[pending_dir_count].name_off = name_off;
            scratch->pending_dirs[pending_dir_count].name_len = (uint16_t)name_len;
            pending_dir_count++;
        }

        DwNodeInput *inp = &scratch->batch[batch_count];
        scratch->fallback_name_offs[batch_count] = name_off;
        batch_count++;

        inp->name = NULL;
        inp->name_len = (uint16_t)name_len;
        inp->flags = flags;
        inp->alloc_size = alloc_bytes;
        inp->logical_size = logical_bytes;
        inp->private_size = private_bytes;
        inp->birthtime = bt;
        inp->mtime = mt;
        inp->file_type = (uint8_t)dw_infer_node_type(&scratch->ext_cache, name, name_len, is_dir);

        if (batch_count >= DW_DARWIN_INITIAL_BATCH_CAP) {
            result = dw_darwin_fallback_flush(ctx,
                                              scratch,
                                              dir_node_id,
                                              dir_depth,
                                              dir_path,
                                              parent_len,
                                              batch_count,
                                              pending_dir_count,
                                              batch_dir_ino_count,
                                              batch_shared_count);
            batch_count = 0u;
            pending_dir_count = 0u;
            batch_dir_ino_count = 0u;
            batch_shared_count = 0u;
            scratch->fallback_names_len = 0u;
            if (result != DW_OK) {
                break;
            }
        }
    }

    if (result == DW_OK && batch_count > 0u) {
        result = dw_darwin_fallback_flush(ctx,
                                          scratch,
                                          dir_node_id,
                                          dir_depth,
                                          dir_path,
                                          parent_len,
                                          batch_count,
                                          pending_dir_count,
                                          batch_dir_ino_count,
                                          batch_shared_count);
    }

    (void)closedir(dp);

    if (local_files > 0u) {
        dw_atomic_add_u64(&ctx->progress->files_scanned, local_files);
    }
    if (local_bytes > 0u) {
        dw_atomic_add_u64(&ctx->progress->bytes_scanned, local_bytes);
    }
    dw_tree_add_flags(ctx->tree, dir_node_id, parent_extra_flags);
    return result;
}

/* ============================================================================
 * High-Speed macOS getattrlistbulk(2) + Hybrid openat(2) Iterative DFS
 * ============================================================================ */

static DwError dw_scan_open_dir_bulk(DwScannerWorkerCtx *ctx,
                                     DwScannerWorkerScratch *scratch,
                                     size_t frame_idx,
                                     size_t local_fd_stack_max,
                                     bool check_tm_candidate,
                                     DwShallowDirInfo *shallow) {
    DwLocalDfsFrame *frame = &scratch->frames[frame_idx];
    const int dirfd = frame->dirfd;
    const DwNodeId dir_node_id = frame->dir_node_id;
    const uint16_t dir_depth = frame->depth;
    const size_t parent_len = frame->path_len;

    dw_atomic_add_u64(&ctx->progress->dirs_scanned, 1u);

    bool use_cmnext = (dw_atomic_load_u32_acq(&ctx->backend->use_cmnext) != 0u);
    struct attrlist al;
    memset(&al, 0, sizeof(al));
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS |
                    ATTR_CMN_ERROR |
                    ATTR_CMN_NAME |
                    ATTR_CMN_DEVID |
                    ATTR_CMN_OBJTYPE |
                    ATTR_CMN_CRTIME |
                    ATTR_CMN_MODTIME |
                    ATTR_CMN_FLAGS |
                    ATTR_CMN_FILEID;
    al.dirattr = ATTR_DIR_MOUNTSTATUS;
    al.fileattr = ATTR_FILE_LINKCOUNT |
                  ATTR_FILE_TOTALSIZE |
                  ATTR_FILE_ALLOCSIZE;
    if (use_cmnext) {
        /*
         * Never request unused ATTR_CMNEXT_CLONE_REFCNT (~11.6x kernel cost).
         * Request ATTR_CMNEXT_PRIVATESIZE in bulk ONLY when APFS snapshots
         * exist on the volume; when snapshot_count == 0, private_size is exact
         * from link_count, EF_SHARES_ALL_BLOCKS, and single-file getattrlistat
         * for rare EF_MAY_SHARE_BLOCKS partial clones (~10x faster).
         */
        al.forkattr = ATTR_CMNEXT_CLONEID |
                      ATTR_CMNEXT_EXT_FLAGS;
        if (ctx->backend->has_snapshots) {
            al.forkattr |= ATTR_CMNEXT_PRIVATESIZE;
        }
    }

    /*
     * EXT_FLAGS makes the kernel inspect the extents of every cloned file and is
     * the most expensive attribute requested here, while CLONEID is nearly free.
     * Where most files are clones that were already counted (node_modules copied
     * into many worktrees), leave EXT_FLAGS out of the bulk call. getattrlist(2)
     * defines files with one clone id as pure clones of each other, so an id
     * already in clone_dedup proves EF_SHARES_ALL_BLOCKS. Any other file gets its
     * flags from a single lookup below.
     */
    const bool lazy_flags = use_cmnext && !ctx->backend->has_snapshots && scratch->clone_heavy;
    if (lazy_flags) {
        al.forkattr = ATTR_CMNEXT_CLONEID;
    }
    uint32_t dir_regular = 0u;
    uint32_t dir_clone_dups = 0u;

    /*
     * Intentionally omit FSOPT_PACK_INVAL_ATTRS so XNU packs an attribute into
     * the entry buffer if and only if its bit is set in returned.* bitmasks.
     * This prevents parser desync on non-APFS volumes that omit ATTR_CMN_CRTIME
     * or CMNEXT attributes.
     */
    uint64_t bulk_opts = use_cmnext ? (uint64_t)FSOPT_ATTR_CMN_EXTENDED : 0u;

    uint32_t parent_extra_flags = 0u;
    DwError result = DW_OK;

    /*
     * Check Time Machine exclusion xattr via fgetxattr(2) on the already-open
     * dirfd ONLY for known dev-cache candidate basenames, avoiding a hot-loop
     * getxattr(2) VFS lookup storm on macOS 14-26 where com.apple.provenance
     * clears EF_NO_XATTRS on nearly every directory.
     */
    if (check_tm_candidate) {
        if (fgetxattr(dirfd, DW_TM_EXCLUDE_XATTR, NULL, 0u, 0u, 0) >= 0) {
            parent_extra_flags |= DW_FLAG_TM_EXCLUDED;
        }
    }

    const uint32_t low_water =
        (ctx->backend->worker_count > 0u) ? (ctx->backend->worker_count * 4u) : 32u;
    DwFolderWarmer *warmer = NULL;
    bool first_list = true;

    for (;;) {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }

        const uint64_t list_start = first_list ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0u;
        int retcount = getattrlistbulk(dirfd,
                                       &al,
                                       scratch->bulk_buf,
                                       scratch->bulk_buf_cap,
                                       bulk_opts);
        if (first_list && retcount > 0) {
            first_list = false;
            if (retcount >= 512 && ctx->backend->is_local_fixed_vol &&
                clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - list_start >
                    (uint64_t)retcount * DW_WARM_COLD_NS_PER_ENTRY) {
                warmer = dw_folder_warmer_start(dirfd, (uint32_t)retcount, use_cmnext);
            }
        }
        if (retcount < 0) {
            int e = errno;
            if (e == EINTR) {
                continue;
            }
            if (use_cmnext && (e == EINVAL || e == ENOTSUP)) {
                /* Trap #6: Clean fallback on non-APFS volumes rejecting CMNEXT. */
                use_cmnext = false;
                dw_atomic_store_u32_rel(&ctx->backend->use_cmnext, 0u);
                al.forkattr = 0u;
                bulk_opts = 0u;
                (void)lseek(dirfd, 0, SEEK_SET);
                continue;
            }
            if (e == ENOTSUP) {
                (void)lseek(dirfd, 0, SEEK_SET);
                result = dw_scan_dir_readdir_fallback(ctx,
                                                      scratch,
                                                      dir_node_id,
                                                      dir_depth,
                                                      scratch->dfs_path_buf,
                                                      parent_len,
                                                      dirfd,
                                                      frame->is_cache_dir,
                                                      shallow);
                break;
            }
            if (e == EPERM || e == EACCES) {
                parent_extra_flags |= DW_FLAG_EPERM_SKIPPED;
                dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
            } else {
                dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
            }
            break;
        }
        if (retcount == 0) {
            break;
        }

        uint32_t batch_count = 0u;
        uint32_t pending_dir_count = 0u;
        uint32_t batch_dir_ino_count = 0u;
        uint32_t batch_shared_count = 0u;
        uint64_t batch_files = 0u;
        uint64_t batch_bytes = 0u;
        uint64_t batch_dataless = 0u;
        uint64_t batch_eperm = 0u;
        uint64_t batch_other_err = 0u;

        size_t entry_off = 0u;
        const size_t buf_cap = scratch->bulk_buf_cap;

        for (int idx = 0; idx < retcount; idx++) {
            if (entry_off >= buf_cap || buf_cap - entry_off < sizeof(uint32_t)) {
                batch_other_err++;
                break;
            }

            uint32_t entry_len = 0u;
            memcpy(&entry_len, scratch->bulk_buf + entry_off, sizeof(entry_len));

            if (entry_len < sizeof(uint32_t) + sizeof(attribute_set_t) ||
                (size_t)entry_len > buf_cap - entry_off) {
                batch_other_err++;
                break;
            }

            const size_t entry_end = entry_off + (size_t)entry_len;
            size_t cursor = entry_off + sizeof(uint32_t);
            entry_off = entry_end;

            /* 1. ATTR_CMN_RETURNED_ATTRS always packs FIRST. */
            attribute_set_t ret;
            if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &ret, sizeof(ret))) {
                batch_other_err++;
                continue;
            }

            /*
             * 2. Trap #2: ATTR_CMN_ERROR packs IMMEDIATELY SECOND (right after
             * ATTR_CMN_RETURNED_ATTRS and BEFORE ATTR_CMN_NAME), breaking numeric
             * bitmask order.
             */
            uint32_t entry_err = 0u;
            if ((ret.commonattr & ATTR_CMN_ERROR) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &entry_err,
                                       sizeof(entry_err))) {
                    batch_other_err++;
                    continue;
                }
            }

            /* 3. ATTR_CMN_NAME (attrreference_t relative to its own offset). */
            const char *name_ptr = NULL;
            size_t name_len = 0u;
            if ((ret.commonattr & ATTR_CMN_NAME) != 0u) {
                size_t name_ref_off = cursor;
                attrreference_t name_ref;
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &name_ref,
                                       sizeof(name_ref))) {
                    batch_other_err++;
                    continue;
                }
                if (name_ref.attr_dataoffset >= 0 &&
                    (size_t)name_ref.attr_dataoffset < entry_end - name_ref_off) {
                    size_t name_abs = name_ref_off + (size_t)name_ref.attr_dataoffset;
                    if ((size_t)name_ref.attr_length <= entry_end - name_abs) {
                        name_ptr = (const char *)(scratch->bulk_buf + name_abs);
                        name_len = strnlen(name_ptr, (size_t)name_ref.attr_length);
                    }
                }
            }

            if (entry_err != 0u) {
                if (entry_err == ENOENT) {
                    /* File vanished concurrently after pre-scan FSEvent watermark. */
                    continue;
                }
                dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
                if (entry_err == EPERM || entry_err == EACCES) {
                    batch_eperm++;
                } else {
                    batch_other_err++;
                }
                continue;
            }

            if (name_ptr == NULL || name_len == 0u || name_len > (size_t)UINT16_MAX) {
                continue;
            }
            if (name_ptr[0] == '.' &&
                (name_len == 1u || (name_len == 2u && name_ptr[1] == '.'))) {
                continue;
            }
            if (frame->is_cache_dir && dw_scan_cache_is_internal_artifact(name_ptr, name_len)) {
                continue;
            }

            /* Remaining commonattr in ascending bitmask order (all via memcpy). */
            dev_t dev_id = 0;
            bool has_dev_id = false;
            if ((ret.commonattr & ATTR_CMN_DEVID) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &dev_id, sizeof(dev_id))) {
                    batch_other_err++;
                    continue;
                }
                has_dev_id = true;
            }

            fsobj_type_t obj_type = VNON;
            if ((ret.commonattr & ATTR_CMN_OBJTYPE) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &obj_type, sizeof(obj_type))) {
                    batch_other_err++;
                    continue;
                }
            }

            struct timespec crtime = {0, 0};
            bool has_crtime = false;
            if ((ret.commonattr & ATTR_CMN_CRTIME) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &crtime, sizeof(crtime))) {
                    batch_other_err++;
                    continue;
                }
                has_crtime = true;
            }

            struct timespec modtime = {0, 0};
            bool has_modtime = false;
            if ((ret.commonattr & ATTR_CMN_MODTIME) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &modtime, sizeof(modtime))) {
                    batch_other_err++;
                    continue;
                }
                has_modtime = true;
            }

            uint32_t bsd_flags = 0u;
            if ((ret.commonattr & ATTR_CMN_FLAGS) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &bsd_flags, sizeof(bsd_flags))) {
                    batch_other_err++;
                    continue;
                }
            }

            uint64_t file_id = 0u;
            bool has_file_id = false;
            if ((ret.commonattr & ATTR_CMN_FILEID) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf, &cursor, entry_end, &file_id, sizeof(file_id))) {
                    batch_other_err++;
                    continue;
                }
                has_file_id = true;
            }

            /* dirattr in ascending bitmask order. */
            uint32_t mount_status = 0u;
            bool has_mount_status = false;
            if ((ret.dirattr & ATTR_DIR_MOUNTSTATUS) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &mount_status,
                                       sizeof(mount_status))) {
                    batch_other_err++;
                    continue;
                }
                has_mount_status = true;
            }

            /* fileattr in ascending bitmask order. */
            uint32_t link_count = 1u;
            bool has_link_count = false;
            if ((ret.fileattr & ATTR_FILE_LINKCOUNT) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &link_count,
                                       sizeof(link_count))) {
                    batch_other_err++;
                    continue;
                }
                has_link_count = true;
            }

            off_t total_size = 0;
            bool has_total_size = false;
            if ((ret.fileattr & ATTR_FILE_TOTALSIZE) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &total_size,
                                       sizeof(total_size))) {
                    batch_other_err++;
                    continue;
                }
                has_total_size = true;
            }

            off_t alloc_size_raw = 0;
            bool has_alloc_size = false;
            if ((ret.fileattr & ATTR_FILE_ALLOCSIZE) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &alloc_size_raw,
                                       sizeof(alloc_size_raw))) {
                    batch_other_err++;
                    continue;
                }
                has_alloc_size = true;
            }

            /* forkattr (CMNEXT) in ascending bitmask order when FSOPT_ATTR_CMN_EXTENDED is set. */
            off_t private_size_raw = 0;
            bool has_private_size = false;
            if ((ret.forkattr & ATTR_CMNEXT_PRIVATESIZE) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &private_size_raw,
                                       sizeof(private_size_raw))) {
                    batch_other_err++;
                    continue;
                }
                has_private_size = true;
            }

            uint64_t clone_id = 0u;
            bool has_clone_id = false;
            if ((ret.forkattr & ATTR_CMNEXT_CLONEID) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &clone_id,
                                       sizeof(clone_id))) {
                    batch_other_err++;
                    continue;
                }
                has_clone_id = true;
            }

            uint64_t ext_flags = 0u;
            bool has_ext_flags = false;
            if ((ret.forkattr & ATTR_CMNEXT_EXT_FLAGS) != 0u) {
                if (!dw_read_unaligned(scratch->bulk_buf,
                                       &cursor,
                                       entry_end,
                                       &ext_flags,
                                       sizeof(ext_flags))) {
                    batch_other_err++;
                    continue;
                }
                has_ext_flags = true;
            } else if (lazy_flags && has_clone_id && obj_type == VREG) {
                /* Hard links are settled by inode first, so they always get the real flags */
                uint64_t dev_key = has_dev_id ? (uint64_t)(uint32_t)dev_id : ctx->backend->root_dev;
                uint8_t tag = 0u;
                if (clone_id != 0u && link_count <= 1u &&
                    dw_dedup_find(ctx->clone_dedup, dev_key, clone_id, &tag)) {
                    ext_flags = EF_SHARES_ALL_BLOCKS | EF_MAY_SHARE_BLOCKS |
                                ((tag & DW_CLONE_TAG_SPARSE) != 0u ? EF_IS_SPARSE : 0) |
                                ((tag & DW_CLONE_TAG_PURGEABLE) != 0u ? EF_IS_PURGEABLE : 0);
                    has_ext_flags = true;
                } else {
                    int cm_err = 0;
                    has_ext_flags = dw_query_single_cmnext(dirfd, name_ptr, name_len,
                                                           ATTR_CMNEXT_EXT_FLAGS, &ext_flags, &cm_err);
                    if (!has_ext_flags) {
                        if (cm_err == ENOENT) {
                            /* Entry vanished concurrently after pre-scan FSEvent watermark. */
                            continue;
                        }
                        dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
                    }
                }
            }

            /* Translate Darwin attributes to DiskWhere node flags. */
            uint32_t node_flags = 0u;
            if (name_ptr[0] == '.' || (bsd_flags & UF_HIDDEN) != 0u) {
                node_flags |= DW_FLAG_HIDDEN;
            }
            if ((bsd_flags & UF_COMPRESSED) != 0u) {
                node_flags |= DW_FLAG_COMPRESSED;
            }
#ifdef SF_FIRMLINK
            if ((bsd_flags & SF_FIRMLINK) != 0u) {
                node_flags |= DW_FLAG_FIRMLINK;
            }
#endif
#ifdef SF_DATALESS
            if ((bsd_flags & SF_DATALESS) != 0u) {
                node_flags |= DW_FLAG_DATALESS;
            }
#endif
            if (has_ext_flags) {
                if ((ext_flags & EF_IS_SPARSE) != 0u) {
                    node_flags |= DW_FLAG_SPARSE;
                }
                if ((ext_flags & EF_IS_PURGEABLE) != 0u) {
                    node_flags |= DW_FLAG_PURGEABLE;
                }
            }

            const bool is_dir = (obj_type == VDIR);
            const bool is_reg = (obj_type == VREG);
            const bool is_lnk = (obj_type == VLNK);

            if (is_dir) {
                node_flags |= DW_FLAG_DIR;

                /*
                 * Trap #3: Never rely on dev_id alone for mount boundaries.
                 * Check DIR_MNTSTATUS_MNTPOINT (+ trigger), SF_FIRMLINK, and dev_id.
                 */
                bool is_mnt = false;
                if (has_mount_status) {
                    uint32_t mnt_mask = DIR_MNTSTATUS_MNTPOINT;
#ifdef DIR_MNTSTATUS_TRIGGER
                    mnt_mask |= DIR_MNTSTATUS_TRIGGER;
#endif
                    if ((mount_status & mnt_mask) != 0u) {
                        is_mnt = true;
                    }
                }
                if (has_dev_id && (uint64_t)(uint32_t)dev_id != ctx->backend->root_dev) {
                    is_mnt = true;
                }
                if (is_mnt) {
                    node_flags |= DW_FLAG_MOUNTPOINT;
                }
            } else if (is_lnk) {
                node_flags |= DW_FLAG_SYMLINK;
            }

            /* One-pass parent directory marker detection (.git and CACHEDIR.TAG). */
            if (ctx->opts->detect_git_markers && name_len == 4u &&
                memcmp(name_ptr, ".git", 4u) == 0) {
                if (is_dir) {
                    parent_extra_flags |= DW_FLAG_GIT_REPO;
                } else if (is_reg) {
                    parent_extra_flags |= DW_FLAG_GIT_WORKTREE;
                }
            }
            if (ctx->opts->check_cachedir_tag && is_reg &&
                (node_flags & DW_FLAG_DATALESS) == 0u &&
                name_len == 12u && memcmp(name_ptr, "CACHEDIR.TAG", 12u) == 0) {
                if (dw_verify_cachedir_tag(dirfd, "CACHEDIR.TAG")) {
                    parent_extra_flags |= DW_FLAG_CACHEDIR_TAG;
                }
            }

            uint64_t alloc_bytes = 0u;
            uint64_t logical_bytes = 0u;
            uint64_t private_bytes = 0u;

            if (is_dir) {
                bool foreign_firmlink_chk =
                    (node_flags & DW_FLAG_FIRMLINK) != 0u &&
                    !(ctx->backend->is_volume_root_scan && has_dev_id &&
                      (uint64_t)(uint32_t)dev_id == ctx->backend->root_dev);
                bool blocked_chk =
                    (node_flags & DW_FLAG_DATALESS) != 0u ||
                    (ctx->opts->stay_on_filesystem &&
                     ((node_flags & DW_FLAG_MOUNTPOINT) != 0u || foreign_firmlink_chk));
                if (shallow != NULL && !blocked_chk) {
                    DwNodeId survived_id = DW_NODE_NONE;
                    if (dw_shallow_match_and_mark_observed(shallow,
                                                           name_ptr,
                                                           name_len,
                                                           has_file_id ? file_id : 0u,
                                                           &survived_id)) {
                        int64_t sbt = has_crtime ? (int64_t)crtime.tv_sec : 0;
                        int64_t smt = has_modtime ? (int64_t)modtime.tv_sec : 0;
                        if (sbt <= 0) {
                            sbt = smt;
                        }
                        uint32_t set_fl = node_flags & DW_FLAG_HIDDEN;
                        uint32_t clr_fl = (~node_flags) & DW_FLAG_HIDDEN;
                        if (ctx->opts->check_tm_xattr &&
                            dw_is_tm_xattr_candidate(name_ptr, name_len)) {
                            if (dw_probe_child_tm_excluded(dirfd, name_ptr, name_len)) {
                                set_fl |= DW_FLAG_TM_EXCLUDED;
                            } else {
                                clr_fl |= DW_FLAG_TM_EXCLUDED;
                            }
                        }
                        if (dw_tree_update_dir_meta(ctx->tree,
                                                    survived_id,
                                                    sbt,
                                                    smt,
                                                    set_fl,
                                                    clr_fl) != DW_OK) {
                            dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
                            dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
                        }
                        continue;
                    }
                }
                if (dw_darwin_recording_active(ctx)) {
                    if (!dw_ensure_batch_dir_inos_cap(scratch, batch_dir_ino_count + 1u)) {
                        dw_darwin_disable_recording(ctx);
                    } else {
                        scratch->batch_dir_bidx[batch_dir_ino_count] = batch_count;
                        scratch->batch_dir_inos[batch_dir_ino_count] = has_file_id ? file_id : 0u;
                        batch_dir_ino_count++;
                    }
                }
                if ((node_flags & DW_FLAG_DATALESS) != 0u) {
                    /* Trap #4: Never descend dataless bundles or directories. */
                    batch_dataless++;
                } else {
                    /*
                     * A firmlink that stays on the scanned volume is the real
                     * directory (Data volume root scan), so only firmlinks
                     * leading elsewhere count as a boundary there.
                     */
                    bool foreign_firmlink =
                        (node_flags & DW_FLAG_FIRMLINK) != 0u &&
                        !(ctx->backend->is_volume_root_scan && has_dev_id &&
                          (uint64_t)(uint32_t)dev_id == ctx->backend->root_dev);
                    bool blocked_boundary =
                        ctx->opts->stay_on_filesystem &&
                        ((node_flags & DW_FLAG_MOUNTPOINT) != 0u || foreign_firmlink);

                    if (!blocked_boundary &&
                        (uint32_t)dir_depth + 1u <= ctx->effective_max_depth) {
                        if (!dw_ensure_pending_dirs_cap(scratch, pending_dir_count + 1u)) {
                            result = DW_ERR_OOM;
                            break;
                        }
                        scratch->pending_dirs[pending_dir_count].batch_idx = batch_count;
                        scratch->pending_dirs[pending_dir_count].name = name_ptr;
                        scratch->pending_dirs[pending_dir_count].name_off = 0u;
                        scratch->pending_dirs[pending_dir_count].name_len = (uint16_t)name_len;
                        scratch->pending_dirs[pending_dir_count].is_cache_dir =
                            ctx->backend->has_cache_dir_id && has_dev_id && has_file_id &&
                            (uint64_t)(uint32_t)dev_id == ctx->backend->cache_dir_dev &&
                            file_id == ctx->backend->cache_dir_ino;
                        pending_dir_count++;
                    }
                }
            } else {
                if (has_total_size && total_size > 0) {
                    logical_bytes = (uint64_t)total_size;
                }

                if (has_alloc_size && alloc_size_raw > 0) {
                    alloc_bytes = (uint64_t)alloc_size_raw;
                }

                /*
                 * Trap #1: Store ATTR_CMNEXT_PRIVATESIZE separately into private_size
                 * ("Immediately Reclaimable"), NEVER using it as alloc_size / treemap area.
                 * When snapshot_count == 0, derive exact private_size without bulk
                 * PRIVATESIZE extent walks, querying getattrlistat only for rare
                 * partially diverged clones (EF_MAY_SHARE_BLOCKS only).
                 */
                if ((node_flags & DW_FLAG_DATALESS) != 0u) {
                    private_bytes = 0u;
                } else if (has_private_size) {
                    private_bytes = (private_size_raw > 0) ? (uint64_t)private_size_raw : 0u;
                    if (is_reg && has_link_count && link_count > 1u) {
                        private_bytes = 0u;
                    }
                } else if (is_reg && has_link_count && link_count > 1u) {
                    private_bytes = 0u;
                } else if (is_reg && has_ext_flags && (ext_flags & EF_SHARES_ALL_BLOCKS) != 0u) {
                    private_bytes = 0u;
                } else if (is_reg && has_ext_flags && (ext_flags & EF_MAY_SHARE_BLOCKS) != 0u) {
                    bool priv_ok = true;
                    int priv_err = 0;
                    private_bytes =
                        dw_query_single_private_size(dirfd, name_ptr, name_len, alloc_bytes, &priv_ok, &priv_err);
                    if (!priv_ok) {
                        if (priv_err == ENOENT) {
                            /* Entry vanished concurrently after pre-scan FSEvent watermark. */
                            continue;
                        }
                        dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
                    }
                } else {
                    private_bytes = alloc_bytes;
                }

                if ((node_flags & DW_FLAG_DATALESS) != 0u) {
                    /* Trap #4: Dataless cloud placeholders have 0 local physical footprint. */
                    alloc_bytes = 0u;
                    private_bytes = 0u;
                    batch_dataless++;
                } else {
                    if (!has_ext_flags && is_reg && (node_flags & DW_FLAG_COMPRESSED) == 0u &&
                        logical_bytes > 0u && alloc_bytes < logical_bytes) {
                        node_flags |= DW_FLAG_SPARSE;
                    }

                    uint64_t dev_key = has_dev_id ? (uint64_t)(uint32_t)dev_id : ctx->backend->root_dev;
                    const uint64_t raw_alloc_for_cache = alloc_bytes;
                    int64_t rec_bt = has_crtime ? (int64_t)crtime.tv_sec : 0;
                    int64_t rec_mt = has_modtime ? (int64_t)modtime.tv_sec : 0;
                    if (rec_bt <= 0) rec_bt = rec_mt;
                    int64_t rec_acq = (rec_bt > rec_mt) ? rec_bt : rec_mt;
                    uint32_t rec_acq_u32 =
                        (rec_acq <= 0) ? 0u
                                       : ((rec_acq < (int64_t)UINT32_MAX) ? (uint32_t)rec_acq : UINT32_MAX);
                    bool deduped = false;

                    /* Trap #1a: Hardlink deduplication on (dev_id, file_id) when linkcount > 1. */
                    if (is_reg && has_link_count && link_count > 1u && has_file_id) {
                        if (dw_darwin_recording_active(ctx)) {
                            if (!dw_ensure_batch_shared_cap(scratch, batch_shared_count + 1u)) {
                                dw_darwin_disable_recording(ctx);
                            } else {
                                DwCacheSharedRef *sr = &scratch->batch_shared_refs[batch_shared_count++];
                                memset(sr, 0, sizeof(*sr));
                                sr->key_lo = file_id;
                                sr->file_id = file_id;
                                sr->raw_alloc = raw_alloc_for_cache;
                                sr->logical_size = logical_bytes;
                                sr->node_id = batch_count;
                                sr->dev_id = (uint32_t)dev_key;
                                sr->link_count = link_count;
                                sr->acquired_time = rec_acq_u32;
                                sr->kind = DW_SHARED_KIND_HARDLINK;
                                sr->from_worker = 1u;
                            }
                        }
                        DwError derr = DW_OK;
                        bool is_first = dw_dedup_insert_if_absent(ctx->hardlink_dedup,
                                                                  dev_key,
                                                                  file_id,
                                                                  &derr);
                        if (derr != DW_OK) {
                            dw_record_fatal_error(ctx->fatal_error, derr);
                            result = derr;
                            break;
                        }
                        if (!is_first) {
                            node_flags |= DW_FLAG_HARDLINK_DUP;
                            if (alloc_bytes > 0u) {
                                dw_atomic_add_u64(ctx->hardlink_dedup_saved_bytes, alloc_bytes);
                            }
                            dw_atomic_add_u64(&ctx->progress->hardlinks_deduped, 1u);
                            alloc_bytes = 0u;
                            private_bytes = 0u;
                            deduped = true;
                        }
                    }

                    /*
                     * Trap #1b: Full APFS CoW clone deduplication ONLY when
                     * EF_SHARES_ALL_BLOCKS is set. Record clone membership even if
                     * hardlink dedup already fired (P0-3), and record partial clones
                     * (EF_MAY_SHARE_BLOCKS only) so Step 4 tracks divergence (P0-4).
                     */
                    if (is_reg && has_ext_flags) {
                        if ((ext_flags & EF_SHARES_ALL_BLOCKS) != 0u) {
                            if (has_clone_id && clone_id != 0u) {
                                uint8_t tag = 0u;
                                if ((ext_flags & EF_IS_SPARSE) != 0u) {
                                    tag |= DW_CLONE_TAG_SPARSE;
                                }
                                if ((ext_flags & EF_IS_PURGEABLE) != 0u) {
                                    tag |= DW_CLONE_TAG_PURGEABLE;
                                }
                                if (dw_darwin_recording_active(ctx)) {
                                    if (!dw_ensure_batch_shared_cap(scratch, batch_shared_count + 1u)) {
                                        dw_darwin_disable_recording(ctx);
                                    } else {
                                        DwCacheSharedRef *sr =
                                            &scratch->batch_shared_refs[batch_shared_count++];
                                        memset(sr, 0, sizeof(*sr));
                                        sr->key_lo = clone_id;
                                        sr->file_id = has_file_id ? file_id : 0u;
                                        sr->raw_alloc = raw_alloc_for_cache;
                                        sr->logical_size = logical_bytes;
                                        sr->node_id = batch_count;
                                        sr->dev_id = (uint32_t)dev_key;
                                        sr->acquired_time = rec_acq_u32;
                                        sr->kind = DW_SHARED_KIND_CLONE;
                                        sr->clone_tag = tag;
                                        sr->from_worker = 1u;
                                    }
                                }
                                if (!deduped) {
                                    DwError derr = DW_OK;
                                    bool is_first = dw_dedup_insert_tagged(ctx->clone_dedup,
                                                                           dev_key,
                                                                           clone_id,
                                                                           tag,
                                                                           &derr);
                                    if (derr != DW_OK) {
                                        dw_record_fatal_error(ctx->fatal_error, derr);
                                        result = derr;
                                        break;
                                    }
                                    if (!is_first) {
                                        node_flags |= DW_FLAG_CLONE_SHARED;
                                        if (alloc_bytes > 0u) {
                                            dw_atomic_add_u64(ctx->clone_dedup_saved_bytes, alloc_bytes);
                                        }
                                        dw_atomic_add_u64(&ctx->progress->clones_deduped, 1u);
                                        dir_clone_dups++;
                                        alloc_bytes = 0u;
                                        private_bytes = 0u;
                                    }
                                }
                            }
                        } else if ((ext_flags & EF_MAY_SHARE_BLOCKS) != 0u) {
                            if (!deduped) {
                                node_flags |= DW_FLAG_CLONE_PARTIAL;
                            }
                            if (dw_darwin_recording_active(ctx)) {
                                if (!dw_ensure_batch_shared_cap(scratch, batch_shared_count + 1u)) {
                                    dw_darwin_disable_recording(ctx);
                                } else {
                                    DwCacheSharedRef *sr =
                                        &scratch->batch_shared_refs[batch_shared_count++];
                                    memset(sr, 0, sizeof(*sr));
                                    sr->key_lo = has_clone_id ? clone_id : 0u;
                                    sr->file_id = has_file_id ? file_id : 0u;
                                    sr->raw_alloc = raw_alloc_for_cache;
                                    sr->logical_size = logical_bytes;
                                    sr->node_id = batch_count;
                                    sr->dev_id = (uint32_t)dev_key;
                                    sr->acquired_time = rec_acq_u32;
                                    sr->kind = DW_SHARED_KIND_PARTIAL;
                                    sr->from_worker = 1u;
                                }
                            }
                        }
                    }
                }

                batch_files++;
                batch_bytes += alloc_bytes;
                dir_regular += is_reg ? 1u : 0u;
            }

            int64_t bt = has_crtime ? (int64_t)crtime.tv_sec : 0;
            int64_t mt = has_modtime ? (int64_t)modtime.tv_sec : 0;
            if (bt <= 0) {
                bt = mt;
            }

            if (!dw_ensure_batch_cap(scratch, batch_count + 1u)) {
                result = DW_ERR_OOM;
                break;
            }

            DwNodeInput *inp = &scratch->batch[batch_count++];
            inp->name = name_ptr;
            inp->name_len = (uint16_t)name_len;
            inp->flags = node_flags;
            inp->alloc_size = alloc_bytes;
            inp->logical_size = logical_bytes;
            inp->private_size = private_bytes;
            inp->birthtime = bt;
            inp->mtime = mt;
            inp->file_type = (uint8_t)dw_infer_node_type(&scratch->ext_cache, name_ptr, name_len, is_dir);
        }

        if (batch_files > 0u) {
            dw_atomic_add_u64(&ctx->progress->files_scanned, batch_files);
        }
        if (batch_bytes > 0u) {
            dw_atomic_add_u64(&ctx->progress->bytes_scanned, batch_bytes);
        }
        if (batch_dataless > 0u) {
            dw_atomic_add_u64(&ctx->progress->dataless_skipped, batch_dataless);
        }
        if (batch_eperm > 0u) {
            dw_atomic_add_u64(&ctx->progress->errors_eperm, batch_eperm);
        }
        if (batch_other_err > 0u) {
            dw_atomic_add_u64(&ctx->progress->errors_other, batch_other_err);
        }

        if (result != DW_OK) {
            break;
        }

        if (batch_count > 0u) {
            DwNodeId first_id = DW_NODE_NONE;
            DwError berr = dw_tree_add_batch(ctx->tree,
                                             dir_node_id,
                                             scratch->batch,
                                             batch_count,
                                             &first_id);
            if (berr != DW_OK) {
                result = berr;
                break;
            }
            berr = dw_darwin_flush_cache_meta(ctx,
                                              scratch,
                                              first_id,
                                              batch_dir_ino_count,
                                              batch_shared_count);
            if (berr != DW_OK) {
                result = berr;
                break;
            }

            /*
             * Hybrid scheduling: offload top levels (depth <= 2), when global
             * queue dips below worker_count * 4, or when the local FD stack is
             * full; otherwise keep children on the local frame for fast 1-step
             * openat(parent_fd, child_name) DFS.
             */
            uint16_t child_depth = (uint16_t)(dir_depth + 1u);
            for (uint32_t d = 0u; d < pending_dir_count; d++) {
                if (dw_wq_is_cancelled(ctx->wq)) {
                    break;
                }
                const DwPendingChildDir *pd = &scratch->pending_dirs[d];
                DwNodeId child_id = first_id + pd->batch_idx;

                bool offload = (dir_depth <= 2u) ||
                               (frame_idx + 1u >= local_fd_stack_max) ||
                               (dw_atomic_load_u32_rlx(&ctx->backend->queued_dirs) < low_water);
                if (offload) {
                    DwError perr = dw_darwin_wq_push_dir(ctx,
                                                         scratch->dfs_path_buf,
                                                         parent_len,
                                                         child_id,
                                                         child_depth,
                                                         pd->name,
                                                         (size_t)pd->name_len);
                    if (perr != DW_OK) {
                        result = perr;
                        break;
                    }
                } else {
                    if (!dw_local_push_child(scratch,
                                             child_id,
                                             pd->name,
                                             (size_t)pd->name_len,
                                             pd->is_cache_dir)) {
                        result = DW_ERR_OOM;
                        break;
                    }
                }
            }
            if (result != DW_OK) {
                break;
            }
        }
    }
    dw_folder_warmer_finish(warmer);

    if (dir_regular > 0u) {
        scratch->clone_heavy = (uint64_t)dir_clone_dups * 4u >= (uint64_t)dir_regular * 3u;
    }
    dw_tree_add_flags(ctx->tree, dir_node_id, parent_extra_flags);
    return result;
}

DwError dw_scanner_backend_scan_dir(DwScannerWorkerCtx *ctx,
                                    DwScannerWorkerScratch *scratch,
                                    const DwWorkItem *item) {
    int open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    if (item->depth > 0u && !ctx->opts->follow_symlinks) {
        open_flags |= O_NOFOLLOW;
    }

    int root_fd = -1;
    int root_open_err = 0;
    for (uint32_t attempt = 0u; attempt < 32u; attempt++) {
        root_fd = dw_open_folder(ctx, scratch->watch, AT_FDCWD, item->path, open_flags, &root_open_err);
        if (root_fd < 0 && (root_open_err == EMFILE || root_open_err == ENFILE) &&
            !dw_wq_is_cancelled(ctx->wq)) {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = (attempt < 8u) ? 200000L : 1000000L;
            (void)nanosleep(&ts, NULL);
            continue;
        }
        break;
    }
    if (root_fd < 0) {
        if (item->expected_ino != 0u) {
            /* P0-6: Planned incremental dir vanished or became unopenable before scan. */
            dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
        }
        if (root_open_err == EPERM || root_open_err == EACCES) {
            dw_tree_add_flags(ctx->tree, item->dir_node_id, DW_FLAG_EPERM_SKIPPED);
            dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
        } else if (item->depth > 0u && item->expected_ino == 0u &&
                   (root_open_err == ENOENT || root_open_err == ENOTDIR || root_open_err == ELOOP)) {
            /* Work-shed child directory vanished/replaced concurrently after pre-scan watermark. */
        } else {
            dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
        }
        return DW_OK;
    }

    /*
     * Defense-in-depth on directly queued directories (P0-6, P0-10, P1-26):
     * Require successful fstat(), verify expected inode for incremental items,
     * verify filesystem boundary, and refresh the directory's live metadata.
     */
    bool root_is_cache_dir =
        ctx->backend->has_cache_dir_id &&
        ctx->backend->root_dev == ctx->backend->cache_dir_dev &&
        ctx->backend->root_file_id == ctx->backend->cache_dir_ino;

    if (item->depth > 0u || item->expected_ino != 0u) {
        struct stat fst;
        int fst_rc = -1;
        do {
            fst_rc = fstat(root_fd, &fst);
        } while (fst_rc != 0 && errno == EINTR);
        if (fst_rc != 0 || !S_ISDIR(fst.st_mode)) {
            dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
            if (item->expected_ino != 0u) {
                dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
            }
            dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
            (void)close(root_fd);
            return DW_OK;
        }
        if (item->expected_ino != 0u &&
            ((uint64_t)(uint32_t)fst.st_dev != ctx->backend->root_dev ||
             (uint64_t)fst.st_ino != item->expected_ino)) {
            dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
            (void)close(root_fd);
            return DW_OK;
        }
        root_is_cache_dir = ctx->backend->has_cache_dir_id &&
                            (uint64_t)(uint32_t)fst.st_dev == ctx->backend->cache_dir_dev &&
                            (uint64_t)fst.st_ino == ctx->backend->cache_dir_ino;
        if (item->depth > 0u) {
            bool foreign_dev = ctx->opts->stay_on_filesystem &&
                               (uint64_t)(uint32_t)fst.st_dev != ctx->backend->root_dev;
            bool is_dl = false;
#ifdef SF_DATALESS
            is_dl = (fst.st_flags & SF_DATALESS) != 0u;
#endif
            bool foreign_fl = false;
#ifdef SF_FIRMLINK
            foreign_fl = ctx->opts->stay_on_filesystem &&
                         (fst.st_flags & SF_FIRMLINK) != 0u &&
                         !(ctx->backend->is_volume_root_scan &&
                           (uint64_t)(uint32_t)fst.st_dev == ctx->backend->root_dev);
#endif
            if (foreign_dev || is_dl || foreign_fl) {
                if (item->expected_ino != 0u) {
                    dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
                }
                uint32_t bfl = (foreign_dev ? DW_FLAG_MOUNTPOINT : 0u) |
                               (is_dl ? DW_FLAG_DATALESS : 0u) |
                               (foreign_fl ? DW_FLAG_FIRMLINK : 0u);
                dw_tree_add_flags(ctx->tree, item->dir_node_id, bfl);
                (void)close(root_fd);
                return DW_OK;
            }
            int64_t dbt = (int64_t)fst.st_birthtimespec.tv_sec;
            int64_t dmt = (int64_t)fst.st_mtimespec.tv_sec;
            if (dbt <= 0) {
                dbt = dmt;
            }
            const char *sl = strrchr(item->path, '/');
            const char *bn = (sl != NULL) ? (sl + 1) : item->path;
            uint32_t hfl = (bn[0] == '.' || (fst.st_flags & UF_HIDDEN) != 0u) ? DW_FLAG_HIDDEN : 0u;
            if (dw_tree_update_dir_meta(ctx->tree,
                                        item->dir_node_id,
                                        dbt,
                                        dmt,
                                        hfl,
                                        (~hfl) & DW_FLAG_HIDDEN) != DW_OK) {
                dw_atomic_store_u32_rel(&ctx->backend->incomplete_read, 1u);
                if (item->expected_ino != 0u) {
                    dw_atomic_store_u32_rel(&ctx->backend->incremental_invalidated, 1u);
                }
            }
        }
    }

    size_t root_path_len = strlen(item->path);
    if (!dw_dfs_path_ensure(scratch, root_path_len + 1u)) {
        (void)close(root_fd);
        return DW_ERR_OOM;
    }
    memcpy(scratch->dfs_path_buf, item->path, root_path_len + 1u);

    scratch->local_children_len = 0u;
    scratch->local_child_names_len = 0u;

    const size_t local_fd_stack_max = dw_effective_local_fd_stack_max(ctx->backend);

    size_t stack_len = 1u;
    DwLocalDfsFrame *f0 = &scratch->frames[0];
    f0->dirfd = root_fd;
    f0->dir_node_id = item->dir_node_id;
    f0->depth = item->depth;
    f0->is_cache_dir = root_is_cache_dir;
    f0->path_len = root_path_len;
    f0->names_mark = 0u;
    f0->child_start = 0u;
    f0->child_next = 0u;
    f0->child_end = 0u;

    DwShallowDirInfo *shallow =
        (item->shallow_idx != DW_SHALLOW_NONE)
            ? dw_shallow_table_get_mut(ctx->shallow_table, item->shallow_idx)
            : NULL;
    const char *slash0 = strrchr(scratch->dfs_path_buf, '/');
    const char *base0 = (slash0 != NULL) ? (slash0 + 1) : scratch->dfs_path_buf;
    size_t base0_len =
        (slash0 != NULL) ? (root_path_len - (size_t)(base0 - scratch->dfs_path_buf)) : root_path_len;
    bool root_tm_cand = ctx->opts->check_tm_xattr &&
                        ((item->depth > 0u && dw_is_tm_xattr_candidate(base0, base0_len)) ||
                         (item->depth == 0u && shallow != NULL));

    DwError result =
        dw_scan_open_dir_bulk(ctx, scratch, 0u, local_fd_stack_max, root_tm_cand, shallow);
    f0->child_end = scratch->local_children_len;
    if (result != DW_OK || f0->child_end == f0->child_start) {
        goto cleanup;
    }

    const int child_open_flags =
        O_RDONLY | O_DIRECTORY | O_CLOEXEC | (ctx->opts->follow_symlinks ? 0 : O_NOFOLLOW);
    const uint32_t low_water =
        (ctx->backend->worker_count > 0u) ? (ctx->backend->worker_count * 4u) : 32u;

    while (stack_len > 0u && result == DW_OK) {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }

        size_t top = stack_len - 1u;
        DwLocalDfsFrame *parent = &scratch->frames[top];

        if (parent->child_next >= parent->child_end) {
            if (parent->dirfd >= 0) {
                (void)close(parent->dirfd);
                parent->dirfd = -1;
            }
            scratch->local_children_len = parent->child_start;
            scratch->local_child_names_len = parent->names_mark;
            stack_len--;
            if (stack_len > 0u) {
                scratch->dfs_path_buf[scratch->frames[stack_len - 1u].path_len] = '\0';
            }
            continue;
        }

        const DwLocalChildDir child = scratch->local_children[parent->child_next++];
        const char *child_name = scratch->local_child_names + child.name_off;
        const size_t child_name_len = (size_t)child.name_len;
        const uint16_t child_depth = (uint16_t)(parent->depth + 1u);

        /*
         * Work-shedding: if other workers are running low on work and this
         * frame still has additional siblings after this child, offload this
         * child to DwWorkQueue so all 16 threads stay saturated through the tail.
         */
        if (parent->child_next < parent->child_end &&
            dw_atomic_load_u32_rlx(&ctx->backend->queued_dirs) < low_water) {
            result = dw_darwin_wq_push_dir(ctx,
                                           scratch->dfs_path_buf,
                                           parent->path_len,
                                           child.node_id,
                                           child_depth,
                                           child_name,
                                           child_name_len);
            continue;
        }

        int open_err = 0;
        int child_fd =
            dw_open_folder(ctx, scratch->watch, parent->dirfd, child_name, child_open_flags, &open_err);

        /* Release parent FD early once its final child has been opened. */
        if (parent->child_next >= parent->child_end && parent->dirfd >= 0) {
            (void)close(parent->dirfd);
            parent->dirfd = -1;
        }

        if (child_fd < 0) {
            if (open_err == EPERM || open_err == EACCES) {
                dw_tree_add_flags(ctx->tree, child.node_id, DW_FLAG_EPERM_SKIPPED);
                dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
            } else if (open_err == EMFILE || open_err == ENFILE) {
                /*
                 * Graceful FD-pressure unwind: offload this child plus all
                 * remaining local children on this worker's stack to DwWorkQueue
                 * and close every held FD immediately so no FDs remain pinned.
                 */
                result = dw_darwin_wq_push_dir(ctx,
                                               scratch->dfs_path_buf,
                                               parent->path_len,
                                               child.node_id,
                                               child_depth,
                                               child_name,
                                               child_name_len);
                while (result == DW_OK && stack_len > 0u) {
                    size_t u = stack_len - 1u;
                    DwLocalDfsFrame *uf = &scratch->frames[u];
                    if (uf->dirfd >= 0) {
                        (void)close(uf->dirfd);
                        uf->dirfd = -1;
                    }
                    scratch->dfs_path_buf[uf->path_len] = '\0';
                    uint16_t u_child_depth = (uint16_t)(uf->depth + 1u);
                    while (uf->child_next < uf->child_end && !dw_wq_is_cancelled(ctx->wq)) {
                        const DwLocalChildDir rem = scratch->local_children[uf->child_next++];
                        const char *rname = scratch->local_child_names + rem.name_off;
                        result = dw_darwin_wq_push_dir(ctx,
                                                       scratch->dfs_path_buf,
                                                       uf->path_len,
                                                       rem.node_id,
                                                       u_child_depth,
                                                       rname,
                                                       (size_t)rem.name_len);
                        if (result != DW_OK) {
                            break;
                        }
                    }
                    scratch->local_children_len = uf->child_start;
                    scratch->local_child_names_len = uf->names_mark;
                    stack_len--;
                }
                break;
            } else if (open_err == ENOENT || open_err == ENOTDIR || open_err == ELOOP) {
                /* Child directory vanished or was replaced concurrently after pre-scan watermark. */
            } else {
                dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
            }
            continue;
        }

        size_t child_path_len = 0u;
        if (!dw_dfs_path_push(scratch, parent->path_len, child_name, child_name_len, &child_path_len)) {
            (void)close(child_fd);
            result = DW_ERR_OOM;
            break;
        }

        bool child_tm_cand = ctx->opts->check_tm_xattr &&
                             dw_is_tm_xattr_candidate(child_name, child_name_len);

        size_t child_frame_idx = stack_len;
        DwLocalDfsFrame *cf = &scratch->frames[child_frame_idx];
        cf->dirfd = child_fd;
        cf->dir_node_id = child.node_id;
        cf->depth = child_depth;
        cf->is_cache_dir = child.is_cache_dir;
        cf->path_len = child_path_len;
        cf->names_mark = scratch->local_child_names_len;
        cf->child_start = scratch->local_children_len;
        cf->child_next = scratch->local_children_len;
        cf->child_end = scratch->local_children_len;
        stack_len++;

        result = dw_scan_open_dir_bulk(ctx, scratch, child_frame_idx, local_fd_stack_max, child_tm_cand, NULL);
        cf->child_end = scratch->local_children_len;

        /* Fast-close leaf directories immediately to keep active FD count minimal. */
        if (result == DW_OK && cf->child_end == cf->child_start) {
            (void)close(cf->dirfd);
            cf->dirfd = -1;
            scratch->local_children_len = cf->child_start;
            scratch->local_child_names_len = cf->names_mark;
            stack_len--;
            scratch->dfs_path_buf[parent->path_len] = '\0';
        }
    }

cleanup:
    for (size_t fi = 0u; fi < stack_len; fi++) {
        if (scratch->frames[fi].dirfd >= 0) {
            (void)close(scratch->frames[fi].dirfd);
            scratch->frames[fi].dirfd = -1;
        }
    }
    scratch->local_children_len = 0u;
    scratch->local_child_names_len = 0u;
    return result;
}

#else

typedef int dw_scanner_darwin_unused_tu;

#endif /* defined(__APPLE__) */
