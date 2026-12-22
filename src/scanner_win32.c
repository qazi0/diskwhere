#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "dw_scanner.h"
#include "dw_platform.h"

#include <stdlib.h>
#include <string.h>
#include <windows.h>

/* ============================================================================
 * Constants And Atomic Helpers
 * ============================================================================ */

#define DW_WIN_BATCH_FLUSH_SIZE 256u
#define DW_WIN_INITIAL_NAME_CAP (16u * 1024u)
#define DW_WIN_INITIAL_DIRS_CAP 64u

#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000u
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000u
#endif
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT 0xA0000003u
#endif
#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000Cu
#endif

static const char DW_CACHEDIR_TAG_SIG[] =
    "Signature: 8a477f597d28d172789f06886806bc55";
#define DW_CACHEDIR_TAG_SIG_LEN 43u

#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)

static inline void dw_atomic_add_u64(DW_ATOMIC_U64 *p, uint64_t delta) {
    (void)InterlockedExchangeAdd64((volatile LONG64 *)p, (LONG64)delta);
}

static inline void dw_atomic_store_u32_rel(DW_ATOMIC_U32 *p, uint32_t v) {
    (void)InterlockedExchange((volatile LONG *)p, (LONG)v);
}

static inline void dw_atomic_add_u32_rlx(DW_ATOMIC_U32 *p, uint32_t delta) {
    (void)InterlockedExchangeAdd((volatile LONG *)p, (LONG)delta);
}

static inline void dw_atomic_sub_u32_rlx(DW_ATOMIC_U32 *p, uint32_t delta) {
    (void)InterlockedExchangeAdd((volatile LONG *)p, -(LONG)delta);
}

static inline void dw_record_fatal_error(DW_ATOMIC_U32 *fatal_error, DwError err) {
    (void)InterlockedCompareExchange((volatile LONG *)fatal_error, (LONG)err, (LONG)DW_OK);
}

#else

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

#endif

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

typedef struct DwWinPendingDir {
    uint32_t batch_idx;
    size_t name_off;
    uint16_t name_len;
} DwWinPendingDir;

typedef struct DwScannerWorkerScratch {
    DwNodeInput *batch;
    size_t *batch_name_offs;
    uint32_t batch_cap;

    char *name_buf;
    size_t name_buf_len;
    size_t name_buf_cap;

    DwWinPendingDir *pending_dirs;
    uint32_t pending_dirs_cap;

    DwExtCache ext_cache;
} DwScannerWorkerScratch;

/* ============================================================================
 * Win32 UTF-8/UTF-16 And Time Helpers
 * ============================================================================ */

static int64_t dw_filetime_to_epoch(FILETIME ft) {
    uint64_t ticks = ((uint64_t)ft.dwHighDateTime << 32u) | (uint64_t)ft.dwLowDateTime;
    const uint64_t epoch_bias = 116444736000000000ULL;
    if (ticks < epoch_bias) {
        return 0;
    }
    return (int64_t)((ticks - epoch_bias) / 10000000ULL);
}

static wchar_t *dw_utf8_to_wide_ext(const char *utf8, const char *suffix) {
    size_t len1 = strlen(utf8);
    size_t len2 = (suffix != NULL) ? strlen(suffix) : 0u;
    if (len1 > SIZE_MAX - len2 - 1u) {
        return NULL;
    }
    size_t total_utf8 = len1 + len2;

    char *combined = (char *)malloc(total_utf8 + 1u);
    if (combined == NULL) {
        return NULL;
    }
    memcpy(combined, utf8, len1);
    if (len2 > 0u) {
        memcpy(combined + len1, suffix, len2);
    }
    combined[total_utf8] = '\0';

    for (size_t i = 0u; i < total_utf8; i++) {
        if (combined[i] == '/') {
            combined[i] = '\\';
        }
    }

    int needed = MultiByteToWideChar(CP_UTF8, 0, combined, -1, NULL, 0);
    if (needed <= 0) {
        free(combined);
        return NULL;
    }

    bool add_prefix = (needed >= 240 && !(total_utf8 >= 4u && memcmp(combined, "\\\\?\\", 4u) == 0));
    bool unc = add_prefix && combined[0] == '\\' && combined[1] == '\\';
    size_t prefix_wlen = unc ? 8u : (add_prefix ? 4u : 0u);
    wchar_t *wbuf = (wchar_t *)malloc((prefix_wlen + (size_t)needed) * sizeof(wchar_t));
    if (wbuf == NULL) {
        free(combined);
        return NULL;
    }
    if (add_prefix) {
        memcpy(wbuf, unc ? L"\\\\?\\UNC\\" : L"\\\\?\\", prefix_wlen * sizeof(wchar_t));
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, combined + (unc ? 2 : 0), -1, wbuf + prefix_wlen, needed) <= 0) {
        free(wbuf);
        free(combined);
        return NULL;
    }
    free(combined);
    return wbuf;
}

static bool dw_wide_to_utf8_buf(const wchar_t *wstr, char *out, size_t out_cap, size_t *out_len) {
    int needed = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out, (int)out_cap, NULL, NULL);
    if (needed <= 1) {
        return false;
    }
    *out_len = (size_t)(needed - 1);
    return true;
}

static bool dw_join_win_path(const char *parent_path,
                             size_t parent_len,
                             const char *name,
                             size_t name_len,
                             char *stack_buf,
                             size_t stack_cap,
                             char **out_path,
                             bool *out_heap) {
    bool ends_sep = (parent_len > 0u &&
                     (parent_path[parent_len - 1u] == '\\' ||
                      parent_path[parent_len - 1u] == '/'));
    size_t sep_len = ends_sep ? 0u : 1u;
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
        dst[pos++] = '\\';
    }
    memcpy(dst + pos, name, name_len);
    dst[pos + name_len] = '\0';

    *out_path = dst;
    *out_heap = heap;
    return true;
}

static bool dw_scratch_append_name(DwScannerWorkerScratch *scratch,
                                   const char *name,
                                   size_t name_len,
                                   size_t *out_off) {
    size_t need = scratch->name_buf_len + name_len + 1u;
    if (need > scratch->name_buf_cap) {
        size_t next_cap =
            (scratch->name_buf_cap == 0u) ? DW_WIN_INITIAL_NAME_CAP : scratch->name_buf_cap;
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
        (scratch->pending_dirs_cap == 0u) ? DW_WIN_INITIAL_DIRS_CAP : scratch->pending_dirs_cap;
    while (next_cap < needed) {
        if (next_cap > UINT32_MAX / 2u) {
            return false;
        }
        next_cap *= 2u;
    }
    DwWinPendingDir *grown =
        (DwWinPendingDir *)realloc(scratch->pending_dirs, (size_t)next_cap * sizeof(*grown));
    if (grown == NULL) {
        return false;
    }
    scratch->pending_dirs = grown;
    scratch->pending_dirs_cap = next_cap;
    return true;
}

static bool dw_win_verify_cachedir_tag(const char *full_path) {
    wchar_t *wpath = dw_utf8_to_wide_ext(full_path, NULL);
    if (wpath == NULL) {
        return false;
    }
    HANDLE h = CreateFileW(wpath,
                           GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                           NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    char sig[DW_CACHEDIR_TAG_SIG_LEN];
    size_t total = 0u;
    while (total < DW_CACHEDIR_TAG_SIG_LEN) {
        DWORD got = 0u;
        BOOL ok = ReadFile(h,
                           sig + total,
                           (DWORD)(DW_CACHEDIR_TAG_SIG_LEN - total),
                           &got,
                           NULL);
        if (!ok || got == 0u) {
            break;
        }
        total += (size_t)got;
    }
    CloseHandle(h);
    return total == DW_CACHEDIR_TAG_SIG_LEN &&
           memcmp(sig, DW_CACHEDIR_TAG_SIG, DW_CACHEDIR_TAG_SIG_LEN) == 0;
}

static bool dw_win_query_file_alloc_and_links(const char *full_path,
                                              uint64_t *out_alloc,
                                              uint32_t *out_links,
                                              uint64_t *out_vol_serial,
                                              uint64_t *out_file_index) {
    wchar_t *wpath = dw_utf8_to_wide_ext(full_path, NULL);
    if (wpath == NULL) {
        return false;
    }
    HANDLE h = CreateFileW(wpath,
                           0u,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL,
                           OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                           NULL);
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    bool ok = false;
    FILE_STANDARD_INFO std_info;
    if (GetFileInformationByHandleEx(h, FileStandardInfo, &std_info, (DWORD)sizeof(std_info))) {
        if (std_info.AllocationSize.QuadPart > 0) {
            *out_alloc = (uint64_t)std_info.AllocationSize.QuadPart;
        }
        *out_links = (uint32_t)std_info.NumberOfLinks;
        ok = true;
    }

    BY_HANDLE_FILE_INFORMATION bhfi;
    if (GetFileInformationByHandle(h, &bhfi)) {
        *out_links = (uint32_t)bhfi.nNumberOfLinks;
        *out_vol_serial = (uint64_t)bhfi.dwVolumeSerialNumber;
        *out_file_index =
            ((uint64_t)bhfi.nFileIndexHigh << 32u) | (uint64_t)bhfi.nFileIndexLow;
        ok = true;
    }

    CloseHandle(h);
    return ok;
}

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

    wchar_t *wroot = dw_utf8_to_wide_ext(root_path, NULL);
    if (wroot == NULL) {
        return DW_ERR_OOM;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wroot, GetFileExInfoStandard, &fad)) {
        DWORD le = GetLastError();
        free(wroot);
        if (le == ERROR_ACCESS_DENIED) {
            return DW_ERR_PERM;
        }
        if (le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) {
            return DW_ERR_NOT_FOUND;
        }
        return DW_ERR_IO;
    }
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        free(wroot);
        return DW_ERR_INVALID_ARG;
    }

    *out_root_birthtime = dw_filetime_to_epoch(fad.ftCreationTime);
    *out_root_mtime = dw_filetime_to_epoch(fad.ftLastWriteTime);
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0u) {
        *out_root_flags |= DW_FLAG_HIDDEN;
    }

    wchar_t vol_path[MAX_PATH];
    if (GetVolumePathNameW(wroot, vol_path, MAX_PATH)) {
        size_t mlen = 0u;
        (void)dw_wide_to_utf8_buf(vol_path,
                                  out_volume->mount_point,
                                  sizeof(out_volume->mount_point),
                                  &mlen);

        DWORD serial = 0u;
        wchar_t fs_name[64];
        if (GetVolumeInformationW(vol_path, NULL, 0u, &serial, NULL, NULL, fs_name, 64u)) {
            out_backend->root_dev = (uint64_t)serial;
            size_t flen = 0u;
            (void)dw_wide_to_utf8_buf(fs_name, out_volume->fs_type, sizeof(out_volume->fs_type), &flen);
        }

        ULARGE_INTEGER avail, total, freeb;
        if (GetDiskFreeSpaceExW(vol_path, &avail, &total, &freeb)) {
            out_volume->avail_bytes = (uint64_t)avail.QuadPart;
            out_volume->total_bytes = (uint64_t)total.QuadPart;
            out_volume->free_bytes = (uint64_t)freeb.QuadPart;
            out_volume->used_bytes = (out_volume->total_bytes >= out_volume->free_bytes)
                                         ? (out_volume->total_bytes - out_volume->free_bytes)
                                         : 0u;
        }

        if (_wcsicmp(wroot, vol_path) == 0) {
            out_volume->is_volume_root_scan = true;
        }
    }

    free(wroot);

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
        (DwNodeInput *)malloc(DW_WIN_BATCH_FLUSH_SIZE * sizeof(*scratch->batch));
    scratch->batch_name_offs =
        (size_t *)malloc(DW_WIN_BATCH_FLUSH_SIZE * sizeof(*scratch->batch_name_offs));
    scratch->name_buf = (char *)malloc(DW_WIN_INITIAL_NAME_CAP);
    scratch->pending_dirs =
        (DwWinPendingDir *)malloc(DW_WIN_INITIAL_DIRS_CAP * sizeof(*scratch->pending_dirs));
    if (scratch->batch == NULL || scratch->batch_name_offs == NULL ||
        scratch->name_buf == NULL || scratch->pending_dirs == NULL) {
        free(scratch->batch);
        free(scratch->batch_name_offs);
        free(scratch->name_buf);
        free(scratch->pending_dirs);
        free(scratch);
        return NULL;
    }
    scratch->batch_cap = DW_WIN_BATCH_FLUSH_SIZE;
    scratch->name_buf_cap = DW_WIN_INITIAL_NAME_CAP;
    scratch->pending_dirs_cap = DW_WIN_INITIAL_DIRS_CAP;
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
 * Win32 Directory Enumeration
 * ============================================================================ */

static DwError dw_win_flush_batch(DwScannerWorkerCtx *ctx,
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
        const DwWinPendingDir *pd = &scratch->pending_dirs[d];
        const char *child_name = scratch->name_buf + pd->name_off;
        char stack_path[DW_PATH_MAX];
        char *child_path = NULL;
        bool heap_path = false;
        if (!dw_join_win_path(item->path,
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
    const size_t parent_len = strlen(item->path);
    const char *suffix =
        (parent_len > 0u && (item->path[parent_len - 1u] == '\\' || item->path[parent_len - 1u] == '/'))
            ? "*"
            : "\\*";

    wchar_t *pattern = dw_utf8_to_wide_ext(item->path, suffix);
    if (pattern == NULL) {
        return DW_ERR_OOM;
    }

    WIN32_FIND_DATAW ffd;
    HANDLE hFind = FindFirstFileExW(pattern,
                                    FindExInfoBasic,
                                    &ffd,
                                    FindExSearchNameMatch,
                                    NULL,
                                    FIND_FIRST_EX_LARGE_FETCH);
    DWORD le = (hFind == INVALID_HANDLE_VALUE) ? GetLastError() : ERROR_SUCCESS;
    free(pattern);

    if (hFind == INVALID_HANDLE_VALUE) {
        if (le == ERROR_ACCESS_DENIED) {
            dw_tree_add_flags(ctx->tree, item->dir_node_id, DW_FLAG_EPERM_SKIPPED);
            dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
        } else if (le != ERROR_FILE_NOT_FOUND && le != ERROR_NO_MORE_FILES) {
            dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
        }
        return DW_OK;
    }

    dw_atomic_add_u64(&ctx->progress->dirs_scanned, 1u);

    uint32_t parent_extra_flags = 0u;
    uint32_t batch_count = 0u;
    uint32_t pending_dir_count = 0u;
    uint64_t batch_files = 0u;
    uint64_t batch_bytes = 0u;
    uint64_t batch_dataless = 0u;
    scratch->name_buf_len = 0u;

    DwError result = DW_OK;

    BOOL more = TRUE;
    do {
        if (dw_wq_is_cancelled(ctx->wq)) {
            break;
        }
        if (ffd.cFileName[0] == L'.' &&
            (ffd.cFileName[1] == L'\0' ||
             (ffd.cFileName[1] == L'.' && ffd.cFileName[2] == L'\0'))) {
            continue;
        }

        char utf8_name[DW_NAME_MAX];
        size_t name_len = 0u;
        if (!dw_wide_to_utf8_buf(ffd.cFileName, utf8_name, sizeof(utf8_name), &name_len) ||
            name_len == 0u || name_len > (size_t)UINT16_MAX) {
            continue;
        }

        DWORD attrs = ffd.dwFileAttributes;
        bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
        bool is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;
        bool is_dataless =
            (attrs & (FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN |
                      FILE_ATTRIBUTE_OFFLINE)) != 0u;

        uint32_t node_flags = 0u;
        if (utf8_name[0] == '.' || (attrs & FILE_ATTRIBUTE_HIDDEN) != 0u) {
            node_flags |= DW_FLAG_HIDDEN;
        }
        if ((attrs & FILE_ATTRIBUTE_COMPRESSED) != 0u) {
            node_flags |= DW_FLAG_COMPRESSED;
        }
        if ((attrs & FILE_ATTRIBUTE_SPARSE_FILE) != 0u) {
            node_flags |= DW_FLAG_SPARSE;
        }
        if (is_dataless) {
            node_flags |= DW_FLAG_DATALESS;
        }
        if (is_dir && !is_reparse) {
            node_flags |= DW_FLAG_DIR;
        }
        if (is_reparse) {
            if (ffd.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT) {
                node_flags |= DW_FLAG_MOUNTPOINT | DW_FLAG_SYMLINK;
            } else if (ffd.dwReserved0 == IO_REPARSE_TAG_SYMLINK) {
                node_flags |= DW_FLAG_SYMLINK;
            } else {
                /* An unknown reparse tag is an uninspected boundary, not a cache link. */
                node_flags |= DW_FLAG_MOUNTPOINT;
            }
        }

        if (!is_reparse && ctx->opts->detect_git_markers && name_len == 4u &&
            memcmp(utf8_name, ".git", 4u) == 0) {
            if (is_dir) {
                parent_extra_flags |= DW_FLAG_GIT_REPO;
            } else {
                parent_extra_flags |= DW_FLAG_GIT_WORKTREE;
            }
        }

        if (ctx->opts->check_cachedir_tag && !is_reparse && !is_dir && !is_dataless &&
            name_len == 12u && memcmp(utf8_name, "CACHEDIR.TAG", 12u) == 0) {
            char stack_p[DW_PATH_MAX];
            char *full_p = NULL;
            bool heap_p = false;
            if (dw_join_win_path(item->path,
                                 parent_len,
                                 utf8_name,
                                 name_len,
                                 stack_p,
                                 sizeof(stack_p),
                                 &full_p,
                                 &heap_p)) {
                if (dw_win_verify_cachedir_tag(full_p)) {
                    parent_extra_flags |= DW_FLAG_CACHEDIR_TAG;
                }
                if (heap_p) {
                    free(full_p);
                }
            }
        }

        uint64_t logical_bytes = 0u;
        uint64_t alloc_bytes = 0u;
        uint64_t private_bytes = 0u;

        if (!is_dir) {
            logical_bytes =
                ((uint64_t)ffd.nFileSizeHigh << 32u) | (uint64_t)ffd.nFileSizeLow;

            if (is_dataless) {
                alloc_bytes = 0u;
                private_bytes = 0u;
                batch_dataless++;
            } else {
                alloc_bytes = logical_bytes;
                uint32_t links = 1u;
                uint64_t vol_serial = ctx->backend->root_dev;
                uint64_t file_index = 0u;

                /*
                 * Query physical allocation and hardlink count on compressed,
                 * sparse, or non-empty files without hydrating cloud placeholders.
                 */
                bool need_info = ((attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) != 0u) ||
                                 (logical_bytes > 0u);
                if (need_info && !is_reparse) {
                    char stack_p[DW_PATH_MAX];
                    char *full_p = NULL;
                    bool heap_p = false;
                    if (dw_join_win_path(item->path,
                                         parent_len,
                                         utf8_name,
                                         name_len,
                                         stack_p,
                                         sizeof(stack_p),
                                         &full_p,
                                         &heap_p)) {
                        (void)dw_win_query_file_alloc_and_links(full_p,
                                                                &alloc_bytes,
                                                                &links,
                                                                &vol_serial,
                                                                &file_index);
                        if ((attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) != 0u) {
                            wchar_t *wp = dw_utf8_to_wide_ext(full_p, NULL);
                            if (wp != NULL) {
                                DWORD hi = 0u;
                                DWORD lo = GetCompressedFileSizeW(wp, &hi);
                                if (lo != INVALID_FILE_SIZE || GetLastError() == NO_ERROR) {
                                    alloc_bytes = ((uint64_t)hi << 32u) | (uint64_t)lo;
                                }
                                free(wp);
                            }
                        }
                        if (heap_p) {
                            free(full_p);
                        }
                    }
                }

                private_bytes = (links > 1u) ? 0u : alloc_bytes;

                if (links > 1u && file_index != 0u) {
                    DwError derr = DW_OK;
                    bool is_first = dw_dedup_insert_if_absent(ctx->hardlink_dedup,
                                                              vol_serial,
                                                              file_index,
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
            }
            batch_files++;
            batch_bytes += alloc_bytes;
        } else if (is_dataless) {
            batch_dataless++;
        }

        size_t name_off = 0u;
        if (!dw_scratch_append_name(scratch, utf8_name, name_len, &name_off)) {
            result = DW_ERR_OOM;
            break;
        }

        if (is_dir && !is_dataless && !is_reparse &&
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

        int64_t bt = dw_filetime_to_epoch(ffd.ftCreationTime);
        int64_t mt = dw_filetime_to_epoch(ffd.ftLastWriteTime);
        if (bt <= 0) {
            bt = mt;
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
        inp->birthtime = bt;
        inp->mtime = mt;
        inp->file_type = (uint8_t)dw_infer_node_type(&scratch->ext_cache, utf8_name, name_len, is_dir);

        if (batch_count >= scratch->batch_cap) {
            result = dw_win_flush_batch(ctx,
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
    } while ((more = FindNextFileW(hFind, &ffd)) != FALSE);
    if (!more) {
        DWORD last = GetLastError();
        if (last == ERROR_ACCESS_DENIED) {
            parent_extra_flags |= DW_FLAG_EPERM_SKIPPED;
            dw_atomic_add_u64(&ctx->progress->errors_eperm, 1u);
        } else if (last != ERROR_NO_MORE_FILES) {
            dw_atomic_add_u64(&ctx->progress->errors_other, 1u);
            result = DW_ERR_IO;
        }
    }

    if (result == DW_OK && batch_count > 0u) {
        result = dw_win_flush_batch(ctx,
                                    scratch,
                                    item,
                                    parent_len,
                                    batch_count,
                                    pending_dir_count);
    }

    (void)FindClose(hFind);

    if (batch_files > 0u) {
        dw_atomic_add_u64(&ctx->progress->files_scanned, batch_files);
    }
    if (batch_bytes > 0u) {
        dw_atomic_add_u64(&ctx->progress->bytes_scanned, batch_bytes);
    }
    if (batch_dataless > 0u) {
        dw_atomic_add_u64(&ctx->progress->dataless_skipped, batch_dataless);
    }

    dw_tree_add_flags(ctx->tree, item->dir_node_id, parent_extra_flags);
    return result;
}

#else

typedef int dw_scanner_win32_unused_tu;

#endif /* defined(_WIN32) */
