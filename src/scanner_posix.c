#if !defined(_WIN32)

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "dw_scanner.h"
#include "dw_platform.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#endif

/* ============================================================================
 * Constants And Atomic Helpers
 * ============================================================================ */

#define DW_POSIX_BATCH_FLUSH_SIZE 256u
#define DW_POSIX_INITIAL_NAME_CAP (16u * 1024u)
#define DW_POSIX_INITIAL_DIRS_CAP 64u

static const char DW_CACHEDIR_TAG_SIG[] =
    "Signature: 8a477f597d28d172789f06886806bc55";
#define DW_CACHEDIR_TAG_SIG_LEN 43u

static inline void dw_atomic_add_u64(DW_ATOMIC_U64 *p, uint64_t delta) {
    (void)atomic_fetch_add_explicit(p, delta, memory_order_relaxed);
}

static inline void dw_atomic_store_u32_rel(DW_ATOMIC_U32 *p, uint32_t v) {
    atomic_store_explicit(p, v, memory_order_release);
}

static inline void dw_atomic_add_u32_rlx(DW_ATOMIC_U32 *p, uint32_t delta) {
    (void)atomic_fetch_add_explicit(p, delta, memory_order_relaxed);
}

static inline void dw_atomic_sub_u32_rlx(DW_ATOMIC_U32 *p, uint32_t delta) {
    (void)atomic_fetch_sub_explicit(p, delta, memory_order_relaxed);
}

static inline void dw_record_fatal_error(DW_ATOMIC_U32 *fatal_error, DwError err) {
    uint32_t expected = (uint32_t)DW_OK;
    (void)atomic_compare_exchange_strong_explicit(fatal_error,
                                                  &expected,
                                                  (uint32_t)err,
                                                  memory_order_release,
                                                  memory_order_relaxed);
}

/* ============================================================================
 * Package-Internal Scanner Backend Contract (matches scanner.c)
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

typedef struct DwPosixPendingDir {
    uint32_t batch_idx;
    size_t name_off;
    uint16_t name_len;
} DwPosixPendingDir;

typedef struct DwScannerWorkerScratch {
    DwNodeInput *batch;
    size_t *batch_name_offs;
    uint32_t batch_cap;

    char *name_buf;
    size_t name_buf_len;
    size_t name_buf_cap;

    DwPosixPendingDir *pending_dirs;
    uint32_t pending_dirs_cap;

    DwExtCache ext_cache;
} DwScannerWorkerScratch;

/* ============================================================================
 * Helpers
 * ============================================================================ */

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
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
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

static bool dw_scratch_append_name(DwScannerWorkerScratch *scratch,
                                   const char *name,
                                   size_t name_len,
                                   size_t *out_off) {
    size_t need = scratch->name_buf_len + name_len + 1u;
    if (need > scratch->name_buf_cap) {
        size_t next_cap =
            (scratch->name_buf_cap == 0u) ? DW_POSIX_INITIAL_NAME_CAP : scratch->name_buf_cap;
        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2u) {
                return false;
            }
            next_cap *= 2u;
        }
        char *grown = (char *)realloc(scratch->name_buf, next_cap);
        if (grown == NULL) {
            return false;
        }
        scratch->name_buf = grown;
        scratch->name_buf_cap = next_cap;
    }
    size_t off = scratch->name_buf_len;
    memcpy(scratch->name_buf + off, name, name_len);
    scratch->name_buf[off + name_len] = '\0';
    scratch->name_buf_len = off + name_len + 1u;
    *out_off = off;
    return true;
}

static bool dw_ensure_pending_dirs_cap(DwScannerWorkerScratch *scratch, uint32_t needed) {
    if (needed <= scratch->pending_dirs_cap) {
        return true;
    }
    uint32_t next_cap =
        (scratch->pending_dirs_cap == 0u) ? DW_POSIX_INITIAL_DIRS_CAP : scratch->pending_dirs_cap;
    while (next_cap < needed) {
        if (next_cap > UINT32_MAX / 2u) {
            return false;
        }
        next_cap *= 2u;
    }
    DwPosixPendingDir *grown =
        (DwPosixPendingDir *)realloc(scratch->pending_dirs, (size_t)next_cap * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    scratch->pending_dirs = grown;
    scratch->pending_dirs_cap = next_cap;
    return true;
}

typedef struct DwPosixStatInfo {
    uint64_t dev_id;
    uint64_t file_id;
    uint64_t nlink;
    uint64_t alloc_bytes;
    uint64_t logical_bytes;
    int64_t birthtime;
    int64_t mtime;
    mode_t mode;
} DwPosixStatInfo;

static int dw_posix_stat_entry(int dirfd, const char *name, DwPosixStatInfo *out) {
#if defined(__linux__) && defined(STATX_BASIC_STATS)
    struct statx stx;
    unsigned int mask = STATX_TYPE | STATX_NLINK | STATX_INO | STATX_SIZE |
                        STATX_BLOCKS | STATX_MTIME | STATX_BTIME;
    int flags = AT_SYMLINK_NOFOLLOW;
#ifdef AT_NO_AUTOMOUNT
    flags |= AT_NO_AUTOMOUNT;
#endif
    if (statx(dirfd, name, flags, mask, &stx) == 0) {
        out->dev_id = (uint64_t)makedev(stx.stx_dev_major, stx.stx_dev_minor);
        out->file_id = (uint64_t)stx.stx_ino;
        out->nlink = (uint64_t)stx.stx_nlink;
        out->alloc_bytes = (uint64_t)stx.stx_blocks * 512u;
        out->logical_bytes = (uint64_t)stx.stx_size;
        out->mtime = (int64_t)stx.stx_mtime.tv_sec;
        out->birthtime = ((stx.stx_mask & STATX_BTIME) != 0u)
                             ? (int64_t)stx.stx_btime.tv_sec
                             : out->mtime;
        out->mode = (mode_t)stx.stx_mode;
        return 0;
    }
    if (errno != ENOSYS && errno != EINVAL) {
        return -1;
    }
#endif

    struct stat st;
    if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return -1;
    }
    out->dev_id = (uint64_t)st.st_dev;
    out->file_id = (uint64_t)st.st_ino;
    out->nlink = (uint64_t)st.st_nlink;
    out->alloc_bytes = (st.st_blocks > 0) ? (uint64_t)st.st_blocks * 512u : 0u;
    out->logical_bytes = (st.st_size > 0) ? (uint64_t)st.st_size : 0u;
    out->mtime = (int64_t)st.st_mtime;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__)
    out->birthtime = (int64_t)st.st_birthtimespec.tv_sec;
    if (out->birthtime <= 0) {
        out->birthtime = out->mtime;
    }
#else
    out->birthtime = out->mtime;
#endif
    out->mode = st.st_mode;
    return 0;
}

#if defined(__linux__)
static const char *dw_linux_fs_name(unsigned long f_type) {
    switch (f_type) {
        case 0xEF53ul: return "ext4";
        case 0x9123683Eul: return "btrfs";
        case 0x58465342ul: return "xfs";
        case 0x2FC12FC1ul: return "zfs";
        case 0x01021994ul: return "tmpfs";
        case 0x6969ul: return "nfs";
        case 0xFF534D42ul: return "smb";
        case 0x65735546ul: return "fuse";
        case 0x794C7630ul: return "overlay";
        default: return "posix";
    }
}
#endif

/* ============================================================================
 * Backend Lifecycle
 * ============================================================================ */

DwError dw_scanner_backend_init(const char *root_path,
                                const DwScanOptions *opts,
                                DwScannerBackendState *out_backend,
                                DwVolumeStats *out_volume,
                                int64_t *out_root_birthtime,
                                int64_t *out_root_mtime,
                                uint32_t *out_root_flags) {
    (void)opts;
    memset(out_backend, 0, sizeof(*out_backend));
    memset(out_volume, 0, sizeof(*out_volume));
    *out_root_birthtime = 0;
    *out_root_mtime = 0;
    *out_root_flags = DW_FLAG_DIR;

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

    out_backend->root_dev = (uint64_t)root_st.st_dev;
    *out_root_mtime = (int64_t)root_st.st_mtime;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__)
    *out_root_birthtime = (int64_t)root_st.st_birthtimespec.tv_sec;
    if (*out_root_birthtime <= 0) {
        *out_root_birthtime = *out_root_mtime;
    }
#else
    *out_root_birthtime = *out_root_mtime;
#endif

    struct statvfs svfs;
    if (statvfs(root_path, &svfs) == 0) {
        uint64_t frsize = (svfs.f_frsize > 0u) ? (uint64_t)svfs.f_frsize : (uint64_t)svfs.f_bsize;
        out_volume->total_bytes = (uint64_t)svfs.f_blocks * frsize;
        out_volume->free_bytes = (uint64_t)svfs.f_bfree * frsize;
        out_volume->avail_bytes = (uint64_t)svfs.f_bavail * frsize;
        out_volume->used_bytes = (out_volume->total_bytes >= out_volume->free_bytes)
                                     ? (out_volume->total_bytes - out_volume->free_bytes)
                                     : 0u;
    }

#if defined(__linux__)
    struct statfs lsfs;
    const char *fs_name = "posix";
    if (statfs(root_path, &lsfs) == 0) {
        fs_name = dw_linux_fs_name((unsigned long)lsfs.f_type);
    }
    size_t flen = strlen(fs_name);
    if (flen >= sizeof(out_volume->fs_type)) {
        flen = sizeof(out_volume->fs_type) - 1u;
    }
    memcpy(out_volume->fs_type, fs_name, flen);
    out_volume->fs_type[flen] = '\0';
#else
    memcpy(out_volume->fs_type, "posix", 6u);
#endif

    /* Detect whether root_path itself is a filesystem mount point (parent has different dev). */
    char resolved[PATH_MAX];
    const char *canon = (realpath(root_path, resolved) != NULL) ? resolved : root_path;
    if (strcmp(canon, "/") == 0) {
        out_volume->is_volume_root_scan = true;
        memcpy(out_volume->mount_point, "/", 2u);
    } else {
        char parent_buf[DW_PATH_MAX];
        size_t clen = strlen(canon);
        if (clen < sizeof(parent_buf)) {
            memcpy(parent_buf, canon, clen + 1u);
            char *slash = strrchr(parent_buf, '/');
            if (slash != NULL) {
                if (slash == parent_buf) {
                    parent_buf[1] = '\0';
                } else {
                    *slash = '\0';
                }
                struct stat pst;
                if (stat(parent_buf, &pst) == 0 && (uint64_t)pst.st_dev != out_backend->root_dev) {
                    out_volume->is_volume_root_scan = true;
                    memcpy(out_volume->mount_point, canon, clen + 1u);
                }
            }
        }
    }

    out_volume->is_apfs = false;
    out_volume->supports_clone_mapping = false;
    out_volume->fda_granted = true;

    out_backend->is_apfs = false;
    out_backend->supports_clone_mapping = false;
    out_backend->is_volume_root_scan = out_volume->is_volume_root_scan;
    dw_atomic_store_u32_rel(&out_backend->use_cmnext, 0u);
    return DW_OK;
}

DwScannerWorkerScratch *dw_scanner_backend_scratch_create(void) {
    DwScannerWorkerScratch *scratch = (DwScannerWorkerScratch *)calloc(1u, sizeof(*scratch));
    if (scratch == NULL) {
        return NULL;
    }
    scratch->batch =
        (DwNodeInput *)malloc(DW_POSIX_BATCH_FLUSH_SIZE * sizeof(*scratch->batch));
    scratch->batch_name_offs =
        (size_t *)malloc(DW_POSIX_BATCH_FLUSH_SIZE * sizeof(*scratch->batch_name_offs));
    scratch->name_buf = (char *)malloc(DW_POSIX_INITIAL_NAME_CAP);
    scratch->pending_dirs =
        (DwPosixPendingDir *)malloc(DW_POSIX_INITIAL_DIRS_CAP * sizeof(*scratch->pending_dirs));
    if (scratch->batch == NULL || scratch->batch_name_offs == NULL ||
        scratch->name_buf == NULL || scratch->pending_dirs == NULL) {
        free(scratch->batch);
        free(scratch->batch_name_offs);
        free(scratch->name_buf);
        free(scratch->pending_dirs);
        free(scratch);
        return NULL;
    }
    scratch->batch_cap = DW_POSIX_BATCH_FLUSH_SIZE;
    scratch->name_buf_cap = DW_POSIX_INITIAL_NAME_CAP;
    scratch->pending_dirs_cap = DW_POSIX_INITIAL_DIRS_CAP;
    return scratch;
}

void dw_scanner_backend_scratch_destroy(DwScannerWorkerScratch *scratch) {
    if (scratch == NULL) {
        return;
    }
    free(scratch->batch);
    free(scratch->batch_name_offs);
    free(scratch->name_buf);
    free(scratch->pending_dirs);
    free(scratch);
}

/* ============================================================================
 * Directory Scan Flush Helper & Main Loop
 * ============================================================================ */

static DwError dw_posix_flush_batch(DwScannerWorkerCtx *ctx,
                                    DwScannerWorkerScratch *scratch,
                                    const DwWorkItem *item,
                                    size_t parent_len,
                                    uint32_t batch_count,
                                    uint32_t pending_dir_count) {
    if (batch_count == 0u) {
        return DW_OK;
    }

    for (uint32_t i = 0u; i < batch_count; i++) {
        scratch->batch[i].name = scratch->name_buf + scratch->batch_name_offs[i];
    }

    DwNodeId first_id = DW_NODE_NONE;
    DwError berr = dw_tree_add_batch(ctx->tree,
                                     item->dir_node_id,
                                     scratch->batch,
                                     batch_count,
                                     &first_id);
    if (berr != DW_OK) {
        return berr;
    }

    uint16_t child_depth = (uint16_t)(item->depth + 1u);
    for (uint32_t d = 0u; d < pending_dir_count; d++) {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }
        const DwPosixPendingDir *pd = &scratch->pending_dirs[d];
        const char *child_name = scratch->name_buf + pd->name_off;
        char stack_path[DW_PATH_MAX];
        char *child_path = NULL;
        bool heap_path = false;
        if (!dw_join_child_path(item->path,
                                parent_len,
                                child_name,
                                (size_t)pd->name_len,
                                stack_path,
                                sizeof(stack_path),
                                &child_path,
                                &heap_path)) {
            return DW_ERR_OOM;
        }
        dw_atomic_add_u32_rlx(&ctx->backend->queued_dirs, 1u);
        DwError perr = dw_wq_push(ctx->wq, first_id + pd->batch_idx, child_depth, child_path);
        if (perr != DW_OK) {
            dw_atomic_sub_u32_rlx(&ctx->backend->queued_dirs, 1u);
        }
        if (heap_path) {
            free(child_path);
        }
        if (perr != DW_OK) {
            return perr;
        }
    }

    return DW_OK;
}

DwError dw_scanner_backend_scan_dir(DwScannerWorkerCtx *ctx,
                                    DwScannerWorkerScratch *scratch,
                                    const DwWorkItem *item) {
    int open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    if (item->depth > 0u && !ctx->opts->follow_symlinks) {
        open_flags |= O_NOFOLLOW;
    }

    int dirfd = open(item->path, open_flags);
    if (dirfd < 0) {
        int e = errno;
        if (e == EPERM || e == EACCES) {
            dw_tree_add_flags(ctx->tree, item->dir_node_id, DW_FLAG_EPERM_SKIPPED);
            dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
        } else {
            dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
        }
        return DW_OK;
    }

    DIR *dp = fdopendir(dirfd);
    if (dp == NULL) {
        (void)close(dirfd);
        dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
        return DW_OK;
    }

    dw_atomic_add_u64(&ctx->progress->dirs_scanned, 1u);

    const size_t parent_len = strlen(item->path);
    uint32_t parent_extra_flags = 0u;
    uint32_t batch_count = 0u;
    uint32_t pending_dir_count = 0u;
    uint64_t batch_files = 0u;
    uint64_t batch_bytes = 0u;
    uint64_t batch_eperm = 0u;
    uint64_t batch_other_err = 0u;
    scratch->name_buf_len = 0u;

    DwError result = DW_OK;

    for (;;) {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }

        errno = 0;
        struct dirent *de = readdir(dp);
        if (de == NULL) {
            if (errno != 0) {
                if (errno == EPERM || errno == EACCES) {
                    parent_extra_flags |= DW_FLAG_EPERM_SKIPPED;
                    batch_eperm++;
                } else {
                    batch_other_err++;
                }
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

        DwPosixStatInfo st;
        if (dw_posix_stat_entry(dirfd, name, &st) != 0) {
            if (errno == EPERM || errno == EACCES) {
                batch_eperm++;
            } else {
                batch_other_err++;
            }
            continue;
        }

        uint32_t node_flags = 0u;
        if (name[0] == '.') {
            node_flags |= DW_FLAG_HIDDEN;
        }

        bool is_dir = S_ISDIR(st.mode);
        bool is_reg = S_ISREG(st.mode);
        bool is_lnk = S_ISLNK(st.mode);

        if (is_dir) {
            node_flags |= DW_FLAG_DIR;
            if (st.dev_id != ctx->backend->root_dev) {
                node_flags |= DW_FLAG_MOUNTPOINT;
            }
        } else if (is_lnk) {
            node_flags |= DW_FLAG_SYMLINK;
        }

        if (ctx->opts->detect_git_markers && name_len == 4u && memcmp(name, ".git", 4u) == 0) {
            if (is_dir) {
                parent_extra_flags |= DW_FLAG_GIT_REPO;
            } else if (is_reg) {
                parent_extra_flags |= DW_FLAG_GIT_WORKTREE;
            }
        }
        if (ctx->opts->check_cachedir_tag && is_reg &&
            name_len == 12u && memcmp(name, "CACHEDIR.TAG", 12u) == 0) {
            if (dw_verify_cachedir_tag(dirfd, "CACHEDIR.TAG")) {
                parent_extra_flags |= DW_FLAG_CACHEDIR_TAG;
            }
        }

        uint64_t alloc_bytes = 0u;
        uint64_t logical_bytes = 0u;
        uint64_t private_bytes = 0u;

        if (!is_dir) {
            logical_bytes = st.logical_bytes;
            alloc_bytes = st.alloc_bytes;
            private_bytes = (st.nlink > 1u) ? 0u : alloc_bytes;

            if (is_reg && logical_bytes > 0u && alloc_bytes < logical_bytes) {
                node_flags |= DW_FLAG_SPARSE;
            }

            if (is_reg && st.nlink > 1u) {
                DwError derr = DW_OK;
                bool is_first = dw_dedup_insert_if_absent(ctx->hardlink_dedup,
                                                          st.dev_id,
                                                          st.file_id,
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
                }
            }
            batch_files++;
            batch_bytes += alloc_bytes;
        }

        size_t name_off = 0u;
        if (!dw_scratch_append_name(scratch, name, name_len, &name_off)) {
            result = DW_ERR_OOM;
            break;
        }

        if (is_dir &&
            (!ctx->opts->stay_on_filesystem || (node_flags & DW_FLAG_MOUNTPOINT) == 0u) &&
            (uint32_t)item->depth + 1u <= ctx->effective_max_depth) {
            if (!dw_ensure_pending_dirs_cap(scratch, pending_dir_count + 1u)) {
                result = DW_ERR_OOM;
                break;
            }
            scratch->pending_dirs[pending_dir_count].batch_idx = batch_count;
            scratch->pending_dirs[pending_dir_count].name_off = name_off;
            scratch->pending_dirs[pending_dir_count].name_len = (uint16_t)name_len;
            pending_dir_count++;
        }

        DwNodeInput *inp = &scratch->batch[batch_count];
        scratch->batch_name_offs[batch_count] = name_off;
        batch_count++;

        inp->name = NULL;
        inp->name_len = (uint16_t)name_len;
        inp->flags = node_flags;
        inp->alloc_size = alloc_bytes;
        inp->logical_size = logical_bytes;
        inp->private_size = private_bytes;
        inp->birthtime = st.birthtime;
        inp->mtime = st.mtime;
        inp->file_type = (uint8_t)dw_infer_node_type(&scratch->ext_cache, name, name_len, is_dir);

        if (batch_count >= scratch->batch_cap) {
            result = dw_posix_flush_batch(ctx,
                                          scratch,
                                          item,
                                          parent_len,
                                          batch_count,
                                          pending_dir_count);
            batch_count = 0u;
            pending_dir_count = 0u;
            scratch->name_buf_len = 0u;
            if (result != DW_OK) {
                break;
            }
        }
    }

    if (result == DW_OK && batch_count > 0u) {
        result = dw_posix_flush_batch(ctx,
                                      scratch,
                                      item,
                                      parent_len,
                                      batch_count,
                                      pending_dir_count);
    }

    /* closedir() closes the underlying dirfd owned by fdopendir(). */
    (void)closedir(dp);

    if (batch_files > 0u) {
        dw_atomic_add_u64(&ctx->progress->files_scanned, batch_files);
    }
    if (batch_bytes > 0u) {
        dw_atomic_add_u64(&ctx->progress->bytes_scanned, batch_bytes);
    }
    if (batch_eperm > 0u) {
        dw_atomic_add_u64(&ctx->progress->errors_eperm, batch_eperm);
    }
    if (batch_other_err > 0u) {
        dw_atomic_add_u64(&ctx->progress->errors_other, batch_other_err);
    }

    dw_tree_add_flags(ctx->tree, item->dir_node_id, parent_extra_flags);
    return result;
}

#else

typedef int dw_scanner_posix_unused_tu;

#endif /* !defined(_WIN32) */
