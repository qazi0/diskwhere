#ifndef DW_PLATFORM_H
#define DW_PLATFORM_H

#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Cross-Platform Safe OS Operations
 * ============================================================================
 *
 * SECURITY INVARIANT:
 * Every subprocess operation MUST use posix_spawn (POSIX/macOS) or
 * CreateProcessW (Windows) with explicit argv arrays. NEVER call system() or
 * popen() with interpolated paths or commands.
 */

typedef struct DwFontPaths {
    char sans_regular[DW_PATH_MAX];
    char sans_bold[DW_PATH_MAX];
    char mono_regular[DW_PATH_MAX];
} DwFontPaths;

/*
 * Move file or directory at path to the OS Trash / Recycle Bin.
 * macOS: /usr/bin/trash -- <path> via posix_spawn.
 * Linux: gio trash / freedesktop Trash fallback.
 * Windows: Recycle Bin shell API.
 * Rejects empty paths, "/", and the user's home root with DW_ERR_SAFETY_BLOCKED.
 */
DwError dw_platform_move_to_trash(const char *path);

/*
 * Permanently remove a file, symlink, or directory tree without moving to Trash.
 * Uses safe iterative openat()/unlinkat() with O_NOFOLLOW on POSIX/macOS (and
 * native Win32 traversal without following reparse points on Windows): never
 * follows symlinks and never invokes a shell or system("rm -rf").
 * Refuses "", "/", ".", "..", $HOME, and critical top-level system directories
 * (/System, /Applications, /Users, /Library, /usr, /bin, /sbin, /etc, /var,
 * /private, /Volumes, and Windows drive roots) with DW_ERR_SAFETY_BLOCKED.
 */
DwError dw_platform_delete_permanently(const char *path);

/*
 * True when path must never be offered for (or accepted by) Move To Trash or
 * Delete Permanently: SIP and system locations with everything below them, plus
 * container folders such as /Applications, /Users, $HOME, and $HOME/Library
 * whose contents remain removable. Paths are compared after lexical cleanup
 * and after folding the /System/Volumes/Data prefix, so
 * /System/Volumes/Data/Users/me and /Users/me give the same answer. On macOS an
 * item is also protected when it carries SF_RESTRICTED or SF_NOUNLINK, or when
 * its parent folder carries SF_RESTRICTED.
 * NULL, empty, and relative paths return true (fail closed).
 * dw_platform_move_to_trash() and dw_platform_delete_permanently() enforce the
 * same rule, so a caller that forgets to check still cannot remove these paths.
 */
bool dw_platform_is_protected_path(const char *path);

/* Reveal path in Finder (macOS open -R), file manager (Linux), or Explorer (Windows). */
DwError dw_platform_reveal_in_file_manager(const char *path);

/* Launch native Quick Look preview (macOS qlmanage -p) or default viewer detached. */
DwError dw_platform_quick_preview(const char *path);

/* Copy UTF-8 text to the OS clipboard (macOS pbcopy, Linux wl-copy/xclip, Win32). */
DwError dw_platform_copy_clipboard(const char *utf8_text);

/*
 * Check macOS Full Disk Access (FDA) via a non-invasive read-only TCC probe.
 * Returns true if FDA appears granted (or on non-macOS platforms).
 */
bool dw_platform_check_fda(void);

/* Open macOS System Settings directly to Privacy & Security -> Full Disk Access. */
DwError dw_platform_open_fda_settings(void);

/*
 * Enumerate APFS local snapshots on mount_point without elevated privileges
 * (macOS: /usr/sbin/diskutil apfs listSnapshots <mount_point>).
 * Caller frees *out_items with free(). On non-APFS or non-macOS systems,
 * sets *out_items = NULL, *out_count = 0, and returns DW_OK.
 */
DwError dw_platform_list_apfs_snapshots(const char *mount_point,
                                        DwApfsSnapshotInfo **out_items,
                                        uint32_t *out_count);

/* Locate verified system sans-serif and monospace fonts for FreeType2 rendering. */
DwError dw_platform_default_font_paths(DwFontPaths *out_paths);

/* Return (and create if needed) the per-user DiskWhere data directory for SQLite snapshots. */
DwError dw_platform_app_data_dir(char *out_buf, size_t out_cap);

/* Return the per-user DiskWhere data directory path without creating any directories. */
DwError dw_platform_app_data_dir_path(char *out_buf, size_t out_cap);

/* Return the default scan target path (user home directory, falling back to "/"). */
DwError dw_platform_default_scan_path(char *out_buf, size_t out_cap);

/*
 * Safe direct subprocess execution (no shell) capturing stdout up to
 * max_output_bytes. argv MUST be NULL-terminated and argv[0] is the executable.
 * Optional cwd may be NULL. Caller frees *out_stdout with free().
 */
DwError dw_platform_exec_capture(const char *const *argv,
                                 const char *cwd,
                                 char **out_stdout,
                                 size_t *out_len,
                                 int *out_exit_code,
                                 size_t max_output_bytes);

/* Process guards used by the classifier and worktree inspector. macOS and
 * Linux inspect visible working directories, executables and open descriptors.
 * OS privacy restrictions and processes that exit mid-query limit coverage. */
bool dw_platform_is_process_running(const char *process_name);
bool dw_platform_path_has_active_process(const char *dir_path);

/* Resolve an existing path without truncating it. */
DwError dw_platform_canonical_path(const char *path, char *out, size_t cap);

/* Hardware and clock utilities. */
uint32_t dw_platform_cpu_count(void);

/*
 * Call fn(ctx, i, worker) once for every i below count from up to 16 threads and wait for
 * all of them. worker is below DW_PARALLEL_MAX and unique among the running calls. Runs on
 * the calling thread alone when count is small or threads are unavailable.
 */
#define DW_PARALLEL_MAX 16u
void dw_platform_parallel_for(uint32_t count, void (*fn)(void *ctx, uint32_t i, uint32_t worker), void *ctx);
double dw_platform_monotonic_seconds(void);

/*
 * Zero-filled memory straight from the system, for large buffers. A page costs memory
 * only once it is used, and freeing returns all of it at once. free() does not do that
 * on macOS: the allocator keeps large freed blocks, and they still count as used.
 * Pass the same size to dw_platform_free_pages(). It ignores NULL.
 */
void *dw_platform_alloc_pages(size_t bytes);
void dw_platform_free_pages(void *pages, size_t bytes);

/* Ask the C allocator to return freed memory to the system, where it supports that. */
void dw_platform_release_free_memory(void);

#ifdef __cplusplus
}
#endif

#endif /* DW_PLATFORM_H */
