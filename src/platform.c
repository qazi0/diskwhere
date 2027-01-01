#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "dw_platform.h"
#include "dw_types.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#include <malloc.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <pwd.h>
#include <spawn.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#if defined(__APPLE__)
#include <Availability.h>
#include <libproc.h>
#include <malloc/malloc.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#endif

#if defined(__linux__)
#include <malloc.h>
#endif

/* ============================================================================
 * Internal String And Path Helpers
 * ============================================================================
 */

static bool dw_str_ieq(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

#if defined(__APPLE__)
static bool dw_str_icontains(const char *haystack, const char *needle) {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; ++p) {
        size_t i = 0u;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}
#endif

#if !defined(_WIN32)
static const char *dw_path_basename_ptr(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}
#endif

static bool dw_path_sep(char ch) {
#if defined(_WIN32)
    return ch == '/' || ch == '\\';
#else
    return ch == '/';
#endif
}

static void dw_trim_trailing_seps(char *path) {
    size_t len = strlen(path);
    while (len > 1u && dw_path_sep(path[len - 1u])) {
        if (len == 3u && isalpha((unsigned char)path[0]) && path[1] == ':') {
            break;
        }
        path[--len] = '\0';
    }
}

static bool dw_path_is_prefix_or_eq(const char *candidate, const char *dir_prefix) {
    size_t dlen = strlen(dir_prefix);
    if (dlen == 0u) {
        return false;
    }
    if (dlen == 1u && dw_path_sep(dir_prefix[0])) {
        return candidate[0] == dir_prefix[0];
    }
#if defined(_WIN32)
    size_t clen = strlen(candidate);
    if (clen < dlen) {
        return false;
    }
    for (size_t i = 0u; i < dlen; ++i) {
        char ca = candidate[i] == '/' ? '\\' : (char)tolower((unsigned char)candidate[i]);
        char cb = dir_prefix[i] == '/' ? '\\' : (char)tolower((unsigned char)dir_prefix[i]);
        if (ca != cb) {
            return false;
        }
    }
    return clen == dlen || candidate[dlen] == '\\' || candidate[dlen] == '/';
#else
    if (strncmp(candidate, dir_prefix, dlen) != 0) {
        return false;
    }
    return candidate[dlen] == '\0' || candidate[dlen] == '/';
#endif
}

static DwError dw_copy_str_checked(const char *src, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0u) {
        return DW_ERR_INVALID_ARG;
    }
    size_t len = strlen(src);
    if (len >= dst_cap) {
        size_t copy_len = dst_cap - 1u;
        memcpy(dst, src, copy_len);
        dst[copy_len] = '\0';
        return DW_ERR_FULL;
    }
    memcpy(dst, src, len + 1u);
    return DW_OK;
}

#if !defined(_WIN32)
static DwError dw_map_errno(int err_no) {
    switch (err_no) {
    case ENOENT:
    case ENOTDIR:
        return DW_ERR_NOT_FOUND;
    case EACCES:
    case EPERM:
        return DW_ERR_PERM;
    case ENOMEM:
        return DW_ERR_OOM;
    case EBUSY:
        return DW_ERR_BUSY;
    case EINVAL:
    case ENAMETOOLONG:
        return DW_ERR_INVALID_ARG;
    default:
        return DW_ERR_IO;
    }
}

static bool dw_get_home_dir(char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap < 2u) {
        return false;
    }
    const char *env_home = getenv("HOME");
    if (env_home && env_home[0] == '/' && strcmp(env_home, "/") != 0) {
        struct stat st;
        if (stat(env_home, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (dw_copy_str_checked(env_home, out_buf, out_cap) == DW_OK) {
                dw_trim_trailing_seps(out_buf);
                if (strcmp(out_buf, "/") != 0) {
                    return true;
                }
            }
        }
    }

    struct passwd pwd;
    struct passwd *res = NULL;
    char pwbuf[4096];
    if (getpwuid_r(getuid(), &pwd, pwbuf, sizeof(pwbuf), &res) == 0 &&
        res != NULL && res->pw_dir != NULL && res->pw_dir[0] == '/' &&
        strcmp(res->pw_dir, "/") != 0) {
        if (dw_copy_str_checked(res->pw_dir, out_buf, out_cap) == DW_OK) {
            dw_trim_trailing_seps(out_buf);
            if (strcmp(out_buf, "/") != 0) {
                return true;
            }
        }
    }
    return false;
}

static DwError dw_mkdir_p(const char *path, mode_t mode) {
    if (!path || path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }
    char buf[DW_PATH_MAX];
    DwError err = dw_copy_str_checked(path, buf, sizeof(buf));
    if (err != DW_OK) {
        return err;
    }
    dw_trim_trailing_seps(buf);

    for (char *p = buf + 1; *p != '\0'; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                return dw_map_errno(errno);
            }
            *p = '/';
        }
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST) {
        return dw_map_errno(errno);
    }
    return DW_OK;
}

/*
 * Resolve path to an absolute path without resolving a final symlink target,
 * so symlinks themselves can be trashed safely and paths always start with '/'.
 */
static DwError dw_resolve_abs_no_follow_leaf(const char *path,
                                             char *out_buf,
                                             size_t out_cap) {
    if (!path || path[0] == '\0' || !out_buf || out_cap < 2u) {
        return DW_ERR_INVALID_ARG;
    }
    char work[DW_PATH_MAX];
    DwError err = dw_copy_str_checked(path, work, sizeof(work));
    if (err != DW_OK) {
        return err;
    }
    dw_trim_trailing_seps(work);

    if (strcmp(work, "/") == 0) {
        return dw_copy_str_checked("/", out_buf, out_cap);
    }

    char *slash = strrchr(work, '/');
    char parent_raw[DW_PATH_MAX];
    const char *leaf = NULL;
    if (!slash) {
        parent_raw[0] = '.';
        parent_raw[1] = '\0';
        leaf = work;
    } else if (slash == work) {
        parent_raw[0] = '/';
        parent_raw[1] = '\0';
        leaf = slash + 1;
    } else {
        size_t plen = (size_t)(slash - work);
        memcpy(parent_raw, work, plen);
        parent_raw[plen] = '\0';
        leaf = slash + 1;
    }

    if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) {
        char resolved[PATH_MAX];
        if (!realpath(work, resolved)) {
            return dw_map_errno(errno);
        }
        return dw_copy_str_checked(resolved, out_buf, out_cap);
    }

    char parent_real[PATH_MAX];
    if (!realpath(parent_raw, parent_real)) {
        return dw_map_errno(errno);
    }

    int written = 0;
    if (strcmp(parent_real, "/") == 0) {
        written = snprintf(out_buf, out_cap, "/%s", leaf);
    } else {
        written = snprintf(out_buf, out_cap, "%s/%s", parent_real, leaf);
    }
    if (written < 0 || (size_t)written >= out_cap) {
        return DW_ERR_FULL;
    }
    return DW_OK;
}

static bool dw_stat_is_firmlink(const struct stat *st) {
#if defined(__APPLE__) && defined(SF_FIRMLINK)
    return st != NULL && (st->st_flags & SF_FIRMLINK) != 0u;
#else
    (void)st;
    return false;
#endif
}

static bool dw_stat_matches_path_id(const char *protected_path,
                                    const struct stat *target_st) {
    if (!protected_path || protected_path[0] == '\0' || !target_st) {
        return false;
    }
    struct stat pst;
    if (stat(protected_path, &pst) != 0) {
        return false;
    }
    return pst.st_dev == target_st->st_dev && pst.st_ino == target_st->st_ino;
}

static bool dw_is_protected_trash_target(const char *abs_path,
                                         const struct stat *target_lstat) {
    if (!abs_path || abs_path[0] == '\0') {
        return true;
    }
    if (abs_path[0] == '/' && dw_platform_is_protected_path(abs_path)) {
        return true;
    }
    static const char *const k_protected[] = {
        "/",
        "/System",
        "/System/Volumes",
        "/System/Volumes/Data",
        "/Users",
        "/home",
        "/Applications",
        "/Library",
        "/Volumes",
        "/usr",
        "/bin",
        "/sbin",
        "/etc",
        "/var",
        "/tmp",
        "/private",
        "/private/etc",
        "/private/var",
        "/private/tmp",
        "/dev",
        "/proc",
        "/sys",
        NULL
    };
    bool check_inode = (target_lstat != NULL && !S_ISLNK(target_lstat->st_mode));
    for (size_t i = 0u; k_protected[i] != NULL; ++i) {
        if (strcmp(abs_path, k_protected[i]) == 0) {
            return true;
        }
        if (check_inode && dw_stat_matches_path_id(k_protected[i], target_lstat)) {
            return true;
        }
    }

    char home[DW_PATH_MAX];
    if (dw_get_home_dir(home, sizeof(home))) {
        if (strcmp(abs_path, home) == 0 ||
            (check_inode && dw_stat_matches_path_id(home, target_lstat))) {
            return true;
        }
        char home_real[PATH_MAX];
        if (realpath(home, home_real) && strcmp(abs_path, home_real) == 0) {
            return true;
        }
        char trash_dir[DW_PATH_MAX];
        int n = snprintf(trash_dir, sizeof(trash_dir), "%s/.Trash", home);
        if (n > 0 && (size_t)n < sizeof(trash_dir)) {
            if (strcmp(abs_path, trash_dir) == 0 ||
                (check_inode && dw_stat_matches_path_id(trash_dir, target_lstat))) {
                return true;
            }
        }
    }
    return false;
}

static void dw_set_cloexec(int fd) {
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

/*
 * Create a CLOEXEC pipe whose ends are guaranteed > STDERR_FILENO so child
 * posix_spawn file actions on stdin/stdout/stderr never collide with pipe FDs
 * even if the caller previously closed fd 0, 1, or 2.
 */
static int dw_pipe_cloexec_above_stdio(int pipefd[2]) {
    if (pipe(pipefd) != 0) {
        return -1;
    }
    for (int i = 0; i < 2; ++i) {
        if (pipefd[i] <= STDERR_FILENO) {
#if defined(F_DUPFD_CLOEXEC)
            int moved = fcntl(pipefd[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
#else
            int moved = fcntl(pipefd[i], F_DUPFD, STDERR_FILENO + 1);
            if (moved >= 0) {
                dw_set_cloexec(moved);
            }
#endif
            int saved = errno;
            (void)close(pipefd[i]);
            if (moved < 0) {
                (void)close(pipefd[1 - i]);
                pipefd[0] = -1;
                pipefd[1] = -1;
                errno = saved;
                return -1;
            }
            pipefd[i] = moved;
        } else {
            dw_set_cloexec(pipefd[i]);
        }
    }
    return 0;
}

typedef struct DwReapArg {
    pid_t pid;
} DwReapArg;

static void *dw_detached_reaper_thread(void *arg) {
    DwReapArg *ra = (DwReapArg *)arg;
    pid_t pid = ra->pid;
    free(ra);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return NULL;
}

static DwError dw_build_spawn_argv(const char *const *argv,
                                   char **stack_buf,
                                   size_t stack_cap,
                                   char ***out_vec) {
    size_t argc = 0u;
    while (argv[argc] != NULL) {
        argc++;
        if (argc > 4096u) {
            return DW_ERR_INVALID_ARG;
        }
    }
    if (argc == 0u || argv[0][0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }

    char **vec = stack_buf;
    if (argc + 1u > stack_cap) {
        vec = (char **)malloc((argc + 1u) * sizeof(char *));
        if (!vec) {
            return DW_ERR_OOM;
        }
    }
    for (size_t i = 0u; i < argc; ++i) {
        /* posix_spawn never mutates argv strings; cast matches POSIX signature. */
        memcpy(&vec[i], &argv[i], sizeof(char *));
    }
    vec[argc] = NULL;
    *out_vec = vec;
    return DW_OK;
}

static DwError dw_platform_spawn_detached(const char *const *argv) {
    char *stack_argv[64];
    char **spawn_argv = NULL;
    DwError err = dw_build_spawn_argv(argv, stack_argv, 64u, &spawn_argv);
    if (err != DW_OK) {
        return err;
    }

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        if (spawn_argv != stack_argv) {
            free(spawn_argv);
        }
        return DW_ERR_OOM;
    }

    (void)posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    (void)posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

    pid_t pid = -1;
    int rc = posix_spawnp(&pid, spawn_argv[0], &actions, NULL, spawn_argv, environ);
    (void)posix_spawn_file_actions_destroy(&actions);
    if (spawn_argv != stack_argv) {
        free(spawn_argv);
    }

    if (rc != 0) {
        return (rc == ENOENT) ? DW_ERR_NOT_FOUND : DW_ERR_PROCESS;
    }

    /* Spawn a tiny detached thread to reap the child without blocking the caller. */
    DwReapArg *ra = (DwReapArg *)malloc(sizeof(DwReapArg));
    if (ra) {
        ra->pid = pid;
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) == 0) {
            (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_t tid;
            if (pthread_create(&tid, &attr, dw_detached_reaper_thread, ra) != 0) {
                free(ra);
            }
            (void)pthread_attr_destroy(&attr);
        } else {
            free(ra);
        }
    }
    return DW_OK;
}

static DwError dw_platform_spawn_stdin(const char *const *argv,
                                       const char *stdin_data,
                                       size_t stdin_len,
                                       int *out_exit_code) {
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    char *stack_argv[64];
    char **spawn_argv = NULL;
    DwError err = dw_build_spawn_argv(argv, stack_argv, 64u, &spawn_argv);
    if (err != DW_OK) {
        return err;
    }

    int pipefd[2] = { -1, -1 };
    if (dw_pipe_cloexec_above_stdio(pipefd) != 0) {
        if (spawn_argv != stack_argv) {
            free(spawn_argv);
        }
        return dw_map_errno(errno);
    }
#if defined(F_SETNOSIGPIPE)
    (void)fcntl(pipefd[1], F_SETNOSIGPIPE, 1);
#endif

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        if (spawn_argv != stack_argv) {
            free(spawn_argv);
        }
        return DW_ERR_OOM;
    }

    int fa_rc = posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO);
    if (fa_rc == 0 && pipefd[0] > STDERR_FILENO) {
        fa_rc = posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    }
    if (fa_rc == 0 && pipefd[1] > STDERR_FILENO) {
        fa_rc = posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    }
    if (fa_rc == 0) {
        fa_rc = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (fa_rc == 0) {
        fa_rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }

    pid_t pid = -1;
    int spawn_rc = (fa_rc == 0)
                 ? posix_spawnp(&pid, spawn_argv[0], &actions, NULL, spawn_argv, environ)
                 : fa_rc;
    (void)posix_spawn_file_actions_destroy(&actions);
    if (spawn_argv != stack_argv) {
        free(spawn_argv);
    }

    (void)close(pipefd[0]);
    if (spawn_rc != 0) {
        (void)close(pipefd[1]);
        return (spawn_rc == ENOENT) ? DW_ERR_NOT_FOUND : DW_ERR_PROCESS;
    }

    size_t written = 0u;
    bool write_failed = false;
    while (written < stdin_len) {
        ssize_t n = write(pipefd[1], stdin_data + written, stdin_len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            write_failed = true;
            break;
        }
        written += (size_t)n;
    }
    (void)close(pipefd[1]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return DW_ERR_PROCESS;
        }
    }

    int code = -1;
    if (WIFEXITED(status)) {
        code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        code = 128 + WTERMSIG(status);
    }
    if (out_exit_code) {
        *out_exit_code = code;
    }
    if (write_failed) {
        return DW_ERR_IO;
    }
    return (code == 0) ? DW_OK : DW_ERR_PROCESS;
}
#endif /* !_WIN32 */

/* ============================================================================
 * Safe Direct Subprocess Execution (dw_platform_exec_capture)
 * ============================================================================
 */

#if !defined(_WIN32)
static DwError dw_platform_exec_capture_ex(const char *const *argv,
                                           const char *cwd,
                                           char **out_stdout,
                                           size_t *out_len,
                                           int *out_exit_code,
                                           size_t max_output_bytes,
                                           bool *out_truncated) {
    if (out_stdout) {
        *out_stdout = NULL;
    }
    if (out_len) {
        *out_len = 0u;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    if (!argv || !argv[0] || argv[0][0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }

    char *stack_argv[64];
    char **spawn_argv = NULL;
    DwError err = dw_build_spawn_argv(argv, stack_argv, 64u, &spawn_argv);
    if (err != DW_OK) {
        return err;
    }

    int pipefd[2] = { -1, -1 };
    if (dw_pipe_cloexec_above_stdio(pipefd) != 0) {
        if (spawn_argv != stack_argv) {
            free(spawn_argv);
        }
        return dw_map_errno(errno);
    }

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        (void)close(pipefd[0]);
        (void)close(pipefd[1]);
        if (spawn_argv != stack_argv) {
            free(spawn_argv);
        }
        return DW_ERR_OOM;
    }

    int fa_rc = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (fa_rc == 0) {
        fa_rc = posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
    }
    if (fa_rc == 0) {
        fa_rc = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (fa_rc == 0 && pipefd[0] > STDERR_FILENO) {
        fa_rc = posix_spawn_file_actions_addclose(&actions, pipefd[0]);
    }
    if (fa_rc == 0 && pipefd[1] > STDERR_FILENO) {
        fa_rc = posix_spawn_file_actions_addclose(&actions, pipefd[1]);
    }
    if (fa_rc == 0 && cwd && cwd[0] != '\0') {
#if defined(__APPLE__) && defined(__MAC_26_0) && (__MAC_OS_X_VERSION_MIN_REQUIRED >= __MAC_26_0)
        fa_rc = posix_spawn_file_actions_addchdir(&actions, cwd);
#else
        fa_rc = posix_spawn_file_actions_addchdir_np(&actions, cwd);
#endif
    }

    pid_t pid = -1;
    int spawn_rc = (fa_rc == 0)
                 ? posix_spawnp(&pid, spawn_argv[0], &actions, NULL, spawn_argv, environ)
                 : fa_rc;
    (void)posix_spawn_file_actions_destroy(&actions);
    if (spawn_argv != stack_argv) {
        free(spawn_argv);
    }

    /* Always close write end in parent so read loop sees EOF on child exit. */
    (void)close(pipefd[1]);

    if (spawn_rc != 0) {
        (void)close(pipefd[0]);
        if (spawn_rc == ENOENT) {
            return DW_ERR_NOT_FOUND;
        }
        if (spawn_rc == EACCES || spawn_rc == EPERM) {
            return DW_ERR_PERM;
        }
        return DW_ERR_PROCESS;
    }

    size_t cap_limit = (max_output_bytes == 0u) ? (4u * 1024u * 1024u) : max_output_bytes;
    if (cap_limit > SIZE_MAX - 1u) {
        cap_limit = SIZE_MAX - 1u;
    }
    char *buf = NULL;
    size_t buf_len = 0u;
    size_t buf_cap = 0u;
    bool oom = false;

    if (out_stdout) {
        buf_cap = (cap_limit < 4096u) ? (cap_limit + 1u) : 4096u;
        buf = (char *)malloc(buf_cap);
        if (!buf) {
            oom = true;
        }
    }

    bool read_failed = false;
    bool truncated = false;
    char scratch[4096];
    for (;;) {
        ssize_t n = read(pipefd[0], scratch, sizeof(scratch));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            read_failed = true;
            break;
        }
        if (n == 0) {
            break;
        }

        if (out_stdout && !oom) {
            if (buf_len >= cap_limit) {
                truncated = true;
                continue;
            }
            size_t avail = cap_limit - buf_len;
            size_t take = ((size_t)n < avail) ? (size_t)n : avail;
            if ((size_t)n > avail) {
                truncated = true;
            }
            if (buf_len + take + 1u > buf_cap) {
                size_t max_buf = cap_limit + 1u;
                size_t new_cap = buf_cap;
                while (new_cap < buf_len + take + 1u) {
                    if (new_cap > max_buf / 2u) {
                        new_cap = max_buf;
                        break;
                    }
                    new_cap *= 2u;
                }
                char *grown = (char *)realloc(buf, new_cap);
                if (!grown) {
                    oom = true;
                } else {
                    buf = grown;
                    buf_cap = new_cap;
                }
            }
            if (!oom && take > 0u) {
                memcpy(buf + buf_len, scratch, take);
                buf_len += take;
            }
        }
    }
    (void)close(pipefd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            free(buf);
            return DW_ERR_PROCESS;
        }
    }

    int code = -1;
    if (WIFEXITED(status)) {
        code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        code = 128 + WTERMSIG(status);
    }

    if (read_failed) {
        free(buf);
        return DW_ERR_IO;
    }
    if (oom) {
        free(buf);
        if (out_exit_code) {
            *out_exit_code = code;
        }
        return DW_ERR_OOM;
    }

    if (out_exit_code) {
        *out_exit_code = code;
    } else if (code != 0) {
        free(buf);
        return DW_ERR_PROCESS;
    }

    if (out_stdout) {
        buf[buf_len] = '\0';
        *out_stdout = buf;
    }
    if (out_len) {
        *out_len = buf_len;
    }
    if (out_truncated) {
        *out_truncated = truncated;
    }
    return DW_OK;
}

DwError dw_platform_exec_capture(const char *const *argv,
                                 const char *cwd,
                                 char **out_stdout,
                                 size_t *out_len,
                                 int *out_exit_code,
                                 size_t max_output_bytes) {
    return dw_platform_exec_capture_ex(argv, cwd, out_stdout, out_len,
                                       out_exit_code, max_output_bytes, NULL);
}
#else
static wchar_t *dw_utf8_to_wide(const char *utf8) {
    if (!utf8) {
        return NULL;
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    if (n <= 0) {
        return NULL;
    }
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (!w) {
        return NULL;
    }
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, w, n) <= 0) {
        free(w);
        return NULL;
    }
    return w;
}

static bool dw_append_win_arg(wchar_t **buf, size_t *len, size_t *cap, const wchar_t *arg) {
    size_t alen = wcslen(arg);
    bool need_quotes = (alen == 0u);
    for (size_t i = 0u; i < alen; ++i) {
        if (arg[i] == L' ' || arg[i] == L'\t' || arg[i] == L'"') {
            need_quotes = true;
            break;
        }
    }

    size_t worst = alen * 2u + 4u;
    if (*len + worst + 1u > *cap) {
        size_t new_cap = (*cap == 0u) ? 256u : *cap;
        while (new_cap < *len + worst + 1u) {
            new_cap *= 2u;
        }
        wchar_t *grown = (wchar_t *)realloc(*buf, new_cap * sizeof(wchar_t));
        if (!grown) {
            return false;
        }
        *buf = grown;
        *cap = new_cap;
    }

    if (*len > 0u) {
        (*buf)[(*len)++] = L' ';
    }
    if (!need_quotes) {
        memcpy(*buf + *len, arg, alen * sizeof(wchar_t));
        *len += alen;
        (*buf)[*len] = L'\0';
        return true;
    }

    (*buf)[(*len)++] = L'"';
    size_t backslashes = 0u;
    for (size_t i = 0u; i < alen; ++i) {
        if (arg[i] == L'\\') {
            backslashes++;
        } else if (arg[i] == L'"') {
            for (size_t b = 0u; b < backslashes * 2u + 1u; ++b) {
                (*buf)[(*len)++] = L'\\';
            }
            (*buf)[(*len)++] = L'"';
            backslashes = 0u;
        } else {
            for (size_t b = 0u; b < backslashes; ++b) {
                (*buf)[(*len)++] = L'\\';
            }
            backslashes = 0u;
            (*buf)[(*len)++] = arg[i];
        }
    }
    for (size_t b = 0u; b < backslashes * 2u; ++b) {
        (*buf)[(*len)++] = L'\\';
    }
    (*buf)[(*len)++] = L'"';
    (*buf)[*len] = L'\0';
    return true;
}

static DwError dw_platform_exec_capture_ex(const char *const *argv,
                                           const char *cwd,
                                           char **out_stdout,
                                           size_t *out_len,
                                           int *out_exit_code,
                                           size_t max_output_bytes,
                                           bool *out_truncated) {
    if (out_stdout) {
        *out_stdout = NULL;
    }
    if (out_len) {
        *out_len = 0u;
    }
    if (out_exit_code) {
        *out_exit_code = -1;
    }
    if (out_truncated) {
        *out_truncated = false;
    }
    if (!argv || !argv[0] || argv[0][0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }

    wchar_t *cmdline = NULL;
    size_t cmd_len = 0u;
    size_t cmd_cap = 0u;
    for (size_t i = 0u; argv[i] != NULL; ++i) {
        wchar_t *warg = dw_utf8_to_wide(argv[i]);
        if (!warg || !dw_append_win_arg(&cmdline, &cmd_len, &cmd_cap, warg)) {
            free(warg);
            free(cmdline);
            return DW_ERR_OOM;
        }
        free(warg);
    }

    wchar_t *wcwd = (cwd && cwd[0] != '\0') ? dw_utf8_to_wide(cwd) : NULL;
    if (cwd && cwd[0] != '\0' && !wcwd) {
        free(cmdline);
        return DW_ERR_OOM;
    }

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = NULL;
    HANDLE wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        free(wcwd);
        free(cmdline);
        return DW_ERR_IO;
    }
    (void)SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    HANDLE nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE nul_err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                 &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (nul_in != INVALID_HANDLE_VALUE) ? nul_in : NULL;
    si.hStdOutput = wr;
    si.hStdError = (nul_err != INVALID_HANDLE_VALUE) ? nul_err : wr;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    BOOL ok = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                             NULL, wcwd, &si, &pi);
    CloseHandle(wr);
    if (nul_in != INVALID_HANDLE_VALUE) {
        CloseHandle(nul_in);
    }
    if (nul_err != INVALID_HANDLE_VALUE) {
        CloseHandle(nul_err);
    }
    free(wcwd);
    free(cmdline);

    if (!ok) {
        CloseHandle(rd);
        return DW_ERR_PROCESS;
    }

    size_t cap_limit = (max_output_bytes == 0u) ? (4u * 1024u * 1024u) : max_output_bytes;
    if (cap_limit > SIZE_MAX - 1u) {
        cap_limit = SIZE_MAX - 1u;
    }
    char *buf = NULL;
    size_t buf_len = 0u;
    size_t buf_cap = 0u;
    bool oom = false;

    if (out_stdout) {
        buf_cap = (cap_limit < 4096u) ? (cap_limit + 1u) : 4096u;
        buf = (char *)malloc(buf_cap);
        if (!buf) {
            oom = true;
        }
    }

    char scratch[4096];
    DWORD got = 0u;
    bool truncated = false;
    BOOL read_ok;
    while ((read_ok = ReadFile(rd, scratch, (DWORD)sizeof(scratch), &got, NULL)) && got > 0u) {
        if (out_stdout && !oom) {
            if (buf_len >= cap_limit) {
                truncated = true;
                continue;
            }
            size_t avail = cap_limit - buf_len;
            size_t take = ((size_t)got < avail) ? (size_t)got : avail;
            if ((size_t)got > avail) {
                truncated = true;
            }
            if (buf_len + take + 1u > buf_cap) {
                size_t max_buf = cap_limit + 1u;
                size_t new_cap = buf_cap;
                while (new_cap < buf_len + take + 1u) {
                    if (new_cap > max_buf / 2u) {
                        new_cap = max_buf;
                        break;
                    }
                    new_cap *= 2u;
                }
                char *grown = (char *)realloc(buf, new_cap);
                if (!grown) {
                    oom = true;
                } else {
                    buf = grown;
                    buf_cap = new_cap;
                }
            }
            if (!oom && take > 0u) {
                memcpy(buf + buf_len, scratch, take);
                buf_len += take;
            }
        }
    }
    bool read_failed = !read_ok && GetLastError() != ERROR_BROKEN_PIPE;
    CloseHandle(rd);

    DWORD exit_dw = 0u;
    bool exit_known = WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0 &&
                      GetExitCodeProcess(pi.hProcess, &exit_dw);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (read_failed || !exit_known) {
        free(buf);
        return DW_ERR_IO;
    }
    int code = (int)exit_dw;
    if (oom) {
        free(buf);
        if (out_exit_code) {
            *out_exit_code = code;
        }
        return DW_ERR_OOM;
    }
    if (out_exit_code) {
        *out_exit_code = code;
    } else if (code != 0) {
        free(buf);
        return DW_ERR_PROCESS;
    }
    if (out_stdout) {
        buf[buf_len] = '\0';
        *out_stdout = buf;
    }
    if (out_len) {
        *out_len = buf_len;
    }
    if (out_truncated) {
        *out_truncated = truncated;
    }
    return DW_OK;
}

DwError dw_platform_exec_capture(const char *const *argv,
                                 const char *cwd,
                                 char **out_stdout,
                                 size_t *out_len,
                                 int *out_exit_code,
                                 size_t max_output_bytes) {
    return dw_platform_exec_capture_ex(argv, cwd, out_stdout, out_len,
                                       out_exit_code, max_output_bytes, NULL);
}
#endif

#if defined(_WIN32)
/* Convert DOS and UNC names to extended paths only for Win32 filesystem calls. */
static wchar_t *dw_win_extended_path(const char *path) {
    wchar_t *raw = dw_utf8_to_wide(path);
    if (!raw) {
        return NULL;
    }
    wchar_t absolute[DW_PATH_MAX];
    DWORD n = GetFullPathNameW(raw, DW_PATH_MAX, absolute, NULL);
    free(raw);
    if (n == 0u || n >= DW_PATH_MAX || wcsncmp(absolute, L"\\\\.\\", 4u) == 0) {
        return NULL;
    }
    bool extended = wcsncmp(absolute, L"\\\\?\\", 4u) == 0;
    bool unc = !extended && wcsncmp(absolute, L"\\\\", 2u) == 0;
    const wchar_t *prefix = extended ? L"" : (unc ? L"\\\\?\\UNC\\" : L"\\\\?\\");
    wchar_t *result = (wchar_t *)malloc(((size_t)n + 9u) * sizeof(wchar_t));
    if (result) {
        wcscpy(result, prefix);
        wcscat(result, absolute + (unc ? 2 : 0));
    }
    return result;
}

static DwError dw_win_resolve(const char *path, char *out, size_t cap, bool follow_leaf) {
    wchar_t *full = dw_win_extended_path(path);
    if (!full) {
        return DW_ERR_INVALID_ARG;
    }
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    if (!follow_leaf) {
        flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    }
    HANDLE handle = CreateFileW(full, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, flags, NULL);
    DWORD open_error = handle == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(full);
    if (handle == INVALID_HANDLE_VALUE) {
        return (open_error == ERROR_FILE_NOT_FOUND || open_error == ERROR_PATH_NOT_FOUND)
                   ? DW_ERR_NOT_FOUND : DW_ERR_IO;
    }
    wchar_t resolved[DW_PATH_MAX];
    DWORD n = GetFinalPathNameByHandleW(handle, resolved, DW_PATH_MAX, FILE_NAME_NORMALIZED);
    CloseHandle(handle);
    if (n == 0u || n >= DW_PATH_MAX || cap > INT_MAX) {
        return DW_ERR_IO;
    }
    wchar_t *name = resolved;
    if (_wcsnicmp(name, L"\\\\?\\UNC\\", 8u) == 0) {
        name += 6;
        name[0] = L'\\';
    } else if (wcsncmp(name, L"\\\\?\\", 4u) == 0) {
        name += 4;
    }
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, name, -1, out, (int)cap,
                             NULL, NULL)) {
        return DW_ERR_FULL;
    }
    return DW_OK;
}
#endif

DwError dw_platform_canonical_path(const char *path, char *out, size_t cap) {
    if (!path || !*path || !out || cap < 2u) {
        return DW_ERR_INVALID_ARG;
    }
#if defined(_WIN32)
    DwError err = dw_win_resolve(path, out, cap, true);
    if (err == DW_OK) {
        for (char *p = out; *p; ++p) {
            if (*p == '\\') {
                *p = '/';
            }
        }
    }
    return err;
#else
    char resolved[PATH_MAX];
    if (!realpath(path, resolved)) {
        return dw_map_errno(errno);
    }
    return dw_copy_str_checked(resolved, out, cap);
#endif
}

#if defined(__linux__)
static DwError dw_trash_info_write(int fd, const char *path, const char *date) {
    static const char hex[] = "0123456789ABCDEF";
    char body[3u * DW_PATH_MAX + 128u] = "[Trash Info]\nPath=";
    size_t len = strlen(body);
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || strchr("/-._~", c) != NULL) {
            body[len++] = (char)c;
        } else {
            body[len++] = '%';
            body[len++] = hex[c >> 4u];
            body[len++] = hex[c & 15u];
        }
    }
    int n = snprintf(body + len, sizeof(body) - len, "\nDeletionDate=%s\n", date);
    DwError err = DW_OK;
    if (n < 0 || (size_t)n >= sizeof(body) - len) {
        err = DW_ERR_FULL;
    } else {
        len += (size_t)n;
        size_t off = 0u;
        while (off < len) {
            ssize_t written = write(fd, body + off, len - off);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                err = DW_ERR_IO;
                break;
            }
            off += (size_t)written;
        }
    }
    return close(fd) == 0 ? err : DW_ERR_IO;
}
#endif

/* ============================================================================
 * OS Trash, File Manager Reveal, Quick Look, Clipboard
 * ============================================================================
 */

#if defined(_WIN32)
static bool dw_win_cleanup_path(const char *path, char *canonical);
#endif

DwError dw_platform_move_to_trash(const char *path) {
    if (!path || path[0] == '\0') {
        return DW_ERR_SAFETY_BLOCKED;
    }

#if defined(__APPLE__)
    char raw_norm[DW_PATH_MAX];
    DwError err = dw_copy_str_checked(path, raw_norm, sizeof(raw_norm));
    if (err != DW_OK) {
        return err;
    }
    dw_trim_trailing_seps(raw_norm);

    if (strcmp(raw_norm, "/") == 0 ||
        strcmp(raw_norm, ".") == 0 ||
        strcmp(raw_norm, "..") == 0 ||
        dw_is_protected_trash_target(raw_norm, NULL)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    struct stat st;
    if (lstat(raw_norm, &st) != 0) {
        return dw_map_errno(errno);
    }

    char abs_path[DW_PATH_MAX];
    err = dw_resolve_abs_no_follow_leaf(raw_norm, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    if (dw_is_protected_trash_target(abs_path, &st) || dw_stat_is_firmlink(&st)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    /* Primary macOS Trash: /usr/bin/trash -s <abs_path> (starts with '/', never option). */
    if (access("/usr/bin/trash", X_OK) == 0) {
        const char *argv[] = { "/usr/bin/trash", "-s", abs_path, NULL };
        int exit_code = -1;
        err = dw_platform_exec_capture(argv, NULL, NULL, NULL, &exit_code, 4096u);
        if (err == DW_OK && exit_code == 0) {
            return DW_OK;
        }
        if (lstat(abs_path, &st) != 0 && errno == ENOENT) {
            return DW_OK;
        }
    }

    /* Collision-free fallback move to ~/.Trash using atomic RENAME_EXCL. */
    char home[DW_PATH_MAX];
    if (!dw_get_home_dir(home, sizeof(home))) {
        return DW_ERR_IO;
    }
    char trash_dir[DW_PATH_MAX];
    int n = snprintf(trash_dir, sizeof(trash_dir), "%s/.Trash", home);
    if (n < 0 || (size_t)n >= sizeof(trash_dir)) {
        return DW_ERR_FULL;
    }
    err = dw_mkdir_p(trash_dir, 0700);
    if (err != DW_OK) {
        return err;
    }

    const char *base = dw_path_basename_ptr(abs_path);
    long long now_sec = (long long)time(NULL);
    for (unsigned int attempt = 0u; attempt < 1000u; ++attempt) {
        char dst[DW_PATH_MAX];
        if (attempt == 0u) {
            n = snprintf(dst, sizeof(dst), "%s/%s", trash_dir, base);
        } else {
            n = snprintf(dst, sizeof(dst), "%s/%s %lld-%u",
                         trash_dir, base, now_sec, attempt);
        }
        if (n < 0 || (size_t)n >= sizeof(dst)) {
            return DW_ERR_FULL;
        }
        if (renameatx_np(AT_FDCWD, abs_path, AT_FDCWD, dst, RENAME_EXCL) == 0) {
            return DW_OK;
        }
        if (errno == EEXIST) {
            continue;
        }
        return dw_map_errno(errno);
    }
    return DW_ERR_BUSY;

#elif defined(__linux__)
    char raw_norm[DW_PATH_MAX];
    DwError err = dw_copy_str_checked(path, raw_norm, sizeof(raw_norm));
    if (err != DW_OK) {
        return err;
    }
    dw_trim_trailing_seps(raw_norm);

    if (strcmp(raw_norm, "/") == 0 ||
        strcmp(raw_norm, ".") == 0 ||
        strcmp(raw_norm, "..") == 0 ||
        dw_is_protected_trash_target(raw_norm, NULL)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    struct stat st;
    if (lstat(raw_norm, &st) != 0) {
        return dw_map_errno(errno);
    }

    char abs_path[DW_PATH_MAX];
    err = dw_resolve_abs_no_follow_leaf(raw_norm, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    if (dw_is_protected_trash_target(abs_path, &st)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    /* Primary Linux Trash: gio trash -- <abs_path>. */
    const char *argv[] = { "gio", "trash", "--", abs_path, NULL };
    int exit_code = -1;
    err = dw_platform_exec_capture(argv, NULL, NULL, NULL, &exit_code, 4096u);
    if (err == DW_OK && exit_code == 0) {
        return DW_OK;
    }

    /* Fallback: FreeDesktop.org Trash specification ($XDG_DATA_HOME/Trash). */
    char trash_root[DW_PATH_MAX];
    const char *xdg = getenv("XDG_DATA_HOME");
    int n = 0;
    if (xdg && xdg[0] == '/') {
        n = snprintf(trash_root, sizeof(trash_root), "%s/Trash", xdg);
    } else {
        char home[DW_PATH_MAX];
        if (!dw_get_home_dir(home, sizeof(home))) {
            return DW_ERR_IO;
        }
        n = snprintf(trash_root, sizeof(trash_root), "%s/.local/share/Trash", home);
    }
    if (n < 0 || (size_t)n >= sizeof(trash_root)) {
        return DW_ERR_FULL;
    }

    char files_dir[DW_PATH_MAX];
    char info_dir[DW_PATH_MAX];
    if (snprintf(files_dir, sizeof(files_dir), "%s/files", trash_root) >= (int)sizeof(files_dir) ||
        snprintf(info_dir, sizeof(info_dir), "%s/info", trash_root) >= (int)sizeof(info_dir)) {
        return DW_ERR_FULL;
    }
    err = dw_mkdir_p(files_dir, 0700);
    if (err != DW_OK) {
        return err;
    }
    err = dw_mkdir_p(info_dir, 0700);
    if (err != DW_OK) {
        return err;
    }

    const char *base = dw_path_basename_ptr(abs_path);
    time_t now = time(NULL);
    struct tm tm_local;
    char date_str[32];
    if (!localtime_r(&now, &tm_local) ||
        strftime(date_str, sizeof(date_str), "%Y-%m-%dT%H:%M:%S", &tm_local) == 0u) {
        return DW_ERR_IO;
    }

    for (unsigned int attempt = 0u; attempt < 1000u; ++attempt) {
        char unique_name[DW_NAME_MAX];
        if (attempt == 0u) {
            n = snprintf(unique_name, sizeof(unique_name), "%s", base);
        } else {
            n = snprintf(unique_name, sizeof(unique_name), "%s.%lld.%u",
                         base, (long long)now, attempt);
        }
        if (n < 0 || (size_t)n >= sizeof(unique_name)) {
            return DW_ERR_FULL;
        }

        char info_path[DW_PATH_MAX];
        char dst_path[DW_PATH_MAX];
        if (snprintf(info_path, sizeof(info_path), "%s/%s.trashinfo",
                     info_dir, unique_name) >= (int)sizeof(info_path) ||
            snprintf(dst_path, sizeof(dst_path), "%s/%s",
                     files_dir, unique_name) >= (int)sizeof(dst_path)) {
            return DW_ERR_FULL;
        }

        int fd = open(info_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) {
            if (errno == EEXIST) {
                continue;
            }
            return dw_map_errno(errno);
        }

        err = dw_trash_info_write(fd, abs_path, date_str);
        if (err != DW_OK) {
            (void)unlink(info_path);
            return err;
        }
        if (renameat2(AT_FDCWD, abs_path, AT_FDCWD, dst_path, RENAME_NOREPLACE) == 0) {
            return DW_OK;
        }
        int saved_errno = errno;
        if ((saved_errno == ENOSYS || saved_errno == EINVAL || saved_errno == EOPNOTSUPP) &&
            !S_ISDIR(st.st_mode)) {
            if (link(abs_path, dst_path) == 0) {
                if (unlink(abs_path) == 0) {
                    return DW_OK;
                }
                saved_errno = errno;
                if (unlink(dst_path) != 0) {
                    return DW_ERR_IO;
                }
            } else {
                saved_errno = errno;
            }
        }
        if (unlink(info_path) != 0) {
            return DW_ERR_IO;
        }
        if (saved_errno != EEXIST && saved_errno != ENOTEMPTY) {
            return dw_map_errno(saved_errno);
        }
    }
    return DW_ERR_BUSY;

#elif defined(_WIN32)
    char canonical[DW_PATH_MAX];
    if (!dw_win_cleanup_path(path, canonical)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    wchar_t *wpath = dw_utf8_to_wide(canonical);
    if (!wpath) {
        return DW_ERR_OOM;
    }
    if (GetFileAttributesW(wpath) == INVALID_FILE_ATTRIBUTES) {
        free(wpath);
        return DW_ERR_NOT_FOUND;
    }

    size_t wlen = wcslen(wpath);
    wchar_t *zz = (wchar_t *)calloc(wlen + 2u, sizeof(wchar_t));
    if (!zz) {
        free(wpath);
        return DW_ERR_OOM;
    }
    memcpy(zz, wpath, wlen * sizeof(wchar_t));
    free(wpath);

    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = zz;
    /* Recycle only the requested entry. Never ask the shell to walk its children. */
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT |
                FOF_NORECURSION | FOF_NO_CONNECTED_ELEMENTS;
    int rc = SHFileOperationW(&op);
    bool moved = rc == 0 && !op.fAnyOperationsAborted && GetFileAttributesW(zz) == INVALID_FILE_ATTRIBUTES;
    DWORD status = moved ? GetLastError() : ERROR_SUCCESS;
    free(zz);
    return moved && (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND)
               ? DW_OK : DW_ERR_IO;
#else
    (void)path;
    return DW_ERR_UNSUPPORTED;
#endif
}

#if !defined(_WIN32)
typedef struct DwDelFrame {
    int dir_fd;
    DIR *dp;
    char *name;
    bool deleted_in_pass;
    uint32_t rewind_count;
} DwDelFrame;

static int dw_del_reopen_frame_fd(const DwDelFrame *stack,
                                  size_t target_idx,
                                  dev_t root_dev) {
    /* Find nearest open ancestor at or below target_idx. */
    size_t anchor = target_idx;
    while (anchor > 0u && stack[anchor].dir_fd < 0) {
        anchor--;
    }
    if (stack[anchor].dir_fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (anchor == target_idx) {
        return stack[anchor].dir_fd;
    }

    int cur_fd = stack[anchor].dir_fd;
    bool owns_cur = false;
    for (size_t i = anchor + 1u; i <= target_idx; ++i) {
        int next_fd = openat(cur_fd, stack[i].name,
                             O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (owns_cur) {
            (void)close(cur_fd);
        }
        if (next_fd < 0) {
            return -1;
        }
        struct stat st;
        if (fstat(next_fd, &st) != 0) {
            int saved = errno;
            (void)close(next_fd);
            errno = saved;
            return -1;
        }
        if (!S_ISDIR(st.st_mode) || st.st_dev != root_dev || dw_stat_is_firmlink(&st)) {
            (void)close(next_fd);
            errno = EPERM;
            return -1;
        }
        cur_fd = next_fd;
        owns_cur = true;
    }
    return cur_fd;
}

static DwError dw_del_unlink_child_at(int parent_fd, const char *name, int flags) {
    if (unlinkat(parent_fd, name, flags) == 0) {
        return DW_OK;
    }
    int err_no = errno;
    if (err_no == EACCES || err_no == EPERM) {
        struct stat pst;
        if (fstat(parent_fd, &pst) == 0 && (pst.st_mode & S_IWUSR) == 0) {
            if (fchmod(parent_fd, (pst.st_mode & 07777u) | S_IRWXU) == 0) {
                if (unlinkat(parent_fd, name, flags) == 0) {
                    return DW_OK;
                }
                err_no = errno;
            }
        }
    }
    return dw_map_errno(err_no);
}

static DwError dw_platform_delete_tree_posix(const char *abs_path, dev_t root_dev) {
    const size_t k_max_open_depth = 64u;

    /* Split abs_path into parent directory and leaf so root rmdir uses unlinkat. */
    char parent_path[DW_PATH_MAX];
    const char *slash = strrchr(abs_path, '/');
    if (!slash || slash[1] == '\0') {
        return DW_ERR_SAFETY_BLOCKED;
    }
    const char *root_leaf = slash + 1;
    if (slash == abs_path) {
        parent_path[0] = '/';
        parent_path[1] = '\0';
    } else {
        size_t plen = (size_t)(slash - abs_path);
        if (plen >= sizeof(parent_path)) {
            return DW_ERR_FULL;
        }
        memcpy(parent_path, abs_path, plen);
        parent_path[plen] = '\0';
    }

    int root_parent_fd = open(parent_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_parent_fd < 0) {
        return dw_map_errno(errno);
    }

    if (faccessat(root_parent_fd, ".", W_OK | X_OK, 0) != 0) {
        int saved = errno;
        (void)close(root_parent_fd);
        return dw_map_errno(saved);
    }
    int root_fd = openat(root_parent_fd, root_leaf,
                         O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_fd < 0) {
        int saved = errno;
        (void)close(root_parent_fd);
        return dw_map_errno(saved);
    }

    struct stat verified_root;
    if (fstat(root_fd, &verified_root) != 0 ||
        !S_ISDIR(verified_root.st_mode) ||
        verified_root.st_dev != root_dev ||
        dw_stat_is_firmlink(&verified_root) ||
        dw_is_protected_trash_target(abs_path, &verified_root)) {
        (void)close(root_fd);
        (void)close(root_parent_fd);
        return DW_ERR_SAFETY_BLOCKED;
    }

    DIR *root_dp = fdopendir(root_fd);
    if (!root_dp) {
        int saved = errno;
        (void)close(root_fd);
        (void)close(root_parent_fd);
        return dw_map_errno(saved);
    }

    size_t stack_cap = 32u;
    size_t stack_len = 0u;
    DwDelFrame *stack = (DwDelFrame *)calloc(stack_cap, sizeof(DwDelFrame));
    if (!stack) {
        (void)closedir(root_dp);
        (void)close(root_parent_fd);
        return DW_ERR_OOM;
    }

    size_t root_leaf_len = strlen(root_leaf);
    char *root_name_copy = (char *)malloc(root_leaf_len + 1u);
    if (!root_name_copy) {
        free(stack);
        (void)closedir(root_dp);
        (void)close(root_parent_fd);
        return DW_ERR_OOM;
    }
    memcpy(root_name_copy, root_leaf, root_leaf_len + 1u);

    stack[0].dir_fd = root_fd;
    stack[0].dp = root_dp;
    stack[0].name = root_name_copy;
    stack[0].deleted_in_pass = false;
    stack[0].rewind_count = 0u;
    stack_len = 1u;

    DwError result = DW_OK;

    while (stack_len > 0u && result == DW_OK) {
        size_t top_idx = stack_len - 1u;
        DwDelFrame *cur = &stack[top_idx];

        if (!cur->dp) {
            int reopened_fd = dw_del_reopen_frame_fd(stack, top_idx, root_dev);
            if (reopened_fd < 0) {
                result = dw_map_errno(errno);
                break;
            }
            DIR *reopened_dp = fdopendir(reopened_fd);
            if (!reopened_dp) {
                int saved = errno;
                (void)close(reopened_fd);
                result = dw_map_errno(saved);
                break;
            }
            cur->dir_fd = reopened_fd;
            cur->dp = reopened_dp;
            cur->deleted_in_pass = false;
        }

        bool descended = false;
        for (;;) {
            errno = 0;
            struct dirent *de = readdir(cur->dp);
            if (!de) {
                if (errno != 0) {
                    result = dw_map_errno(errno);
                }
                break;
            }
            const char *dname = de->d_name;
            if (dname[0] == '.' &&
                (dname[1] == '\0' || (dname[1] == '.' && dname[2] == '\0'))) {
                continue;
            }

            /* Fast path: non-dir d_type can be unlinked without an extra fstatat. */
            bool need_stat = true;
#if defined(DT_UNKNOWN) && defined(DT_DIR)
            if (de->d_type != DT_UNKNOWN && de->d_type != DT_DIR) {
                DwError uerr = dw_del_unlink_child_at(cur->dir_fd, dname, 0);
                if (uerr == DW_OK || uerr == DW_ERR_NOT_FOUND) {
                    cur->deleted_in_pass = true;
                    need_stat = false;
                }
            }
#endif
            if (!need_stat) {
                continue;
            }

            struct stat cst;
            if (fstatat(cur->dir_fd, dname, &cst, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT) {
                    continue;
                }
                result = dw_map_errno(errno);
                break;
            }

            if (!S_ISDIR(cst.st_mode)) {
                DwError uerr = dw_del_unlink_child_at(cur->dir_fd, dname, 0);
                if (uerr != DW_OK && uerr != DW_ERR_NOT_FOUND) {
                    result = uerr;
                    break;
                }
                cur->deleted_in_pass = true;
                continue;
            }

            /* Never cross filesystem mountpoints or APFS firmlinks. */
            if (cst.st_dev != root_dev) {
                result = DW_ERR_SAFETY_BLOCKED;
                break;
            }
#if defined(__APPLE__) && defined(SF_FIRMLINK)
            if ((cst.st_flags & SF_FIRMLINK) != 0u) {
                result = DW_ERR_SAFETY_BLOCKED;
                break;
            }
#endif

            int child_fd = openat(cur->dir_fd, dname,
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child_fd < 0) {
                if (errno == ENOENT) {
                    continue;
                }
                result = dw_map_errno(errno);
                break;
            }

            struct stat verify_child;
            if (fstat(child_fd, &verify_child) != 0 ||
                !S_ISDIR(verify_child.st_mode) ||
                verify_child.st_dev != root_dev ||
                dw_stat_is_firmlink(&verify_child)) {
                (void)close(child_fd);
                result = DW_ERR_SAFETY_BLOCKED;
                break;
            }

            DIR *child_dp = fdopendir(child_fd);
            if (!child_dp) {
                int saved = errno;
                (void)close(child_fd);
                result = dw_map_errno(saved);
                break;
            }

            if (stack_len == stack_cap) {
                if (stack_cap > SIZE_MAX / 2u / sizeof(DwDelFrame)) {
                    (void)closedir(child_dp);
                    result = DW_ERR_OOM;
                    break;
                }
                size_t new_cap = stack_cap * 2u;
                DwDelFrame *grown = (DwDelFrame *)realloc(stack, new_cap * sizeof(DwDelFrame));
                if (!grown) {
                    (void)closedir(child_dp);
                    result = DW_ERR_OOM;
                    break;
                }
                stack = grown;
                stack_cap = new_cap;
                cur = &stack[top_idx];
            }

            size_t nlen = strlen(dname);
            char *name_copy = (char *)malloc(nlen + 1u);
            if (!name_copy) {
                (void)closedir(child_dp);
                result = DW_ERR_OOM;
                break;
            }
            memcpy(name_copy, dname, nlen + 1u);

            /* Cap open FDs on very deep trees to prevent EMFILE. */
            if (stack_len >= k_max_open_depth && cur->dp) {
                (void)closedir(cur->dp);
                cur->dp = NULL;
                cur->dir_fd = -1;
            }

            stack[stack_len].dir_fd = child_fd;
            stack[stack_len].dp = child_dp;
            stack[stack_len].name = name_copy;
            stack[stack_len].deleted_in_pass = false;
            stack[stack_len].rewind_count = 0u;
            stack_len++;
            descended = true;
            break;
        }

        if (result != DW_OK || descended) {
            continue;
        }

        /*
         * Re-verify directory is empty after unlinking entries during readdir()
         * to handle APFS/POSIX directory cookie shifts cleanly.
         */
        if (cur->deleted_in_pass && cur->rewind_count < 1024u) {
            cur->deleted_in_pass = false;
            cur->rewind_count++;
            rewinddir(cur->dp);
            continue;
        }

        (void)closedir(cur->dp);
        cur->dp = NULL;
        cur->dir_fd = -1;
        char *finished_name = cur->name;
        cur->name = NULL;
        stack_len--;

        if (stack_len == 0u) {
            /* This parent survives the operation. Never change its mode. */
            DwError rerr = unlinkat(root_parent_fd, finished_name, AT_REMOVEDIR) == 0
                               ? DW_OK : dw_map_errno(errno);
            if (rerr != DW_OK && rerr != DW_ERR_NOT_FOUND) {
                result = rerr;
            }
        } else {
            size_t parent_idx = stack_len - 1u;
            DwDelFrame *parent = &stack[parent_idx];
            if (parent->dir_fd < 0) {
                int reopened_fd = dw_del_reopen_frame_fd(stack, parent_idx, root_dev);
                if (reopened_fd < 0) {
                    free(finished_name);
                    result = dw_map_errno(errno);
                    break;
                }
                DIR *reopened_dp = fdopendir(reopened_fd);
                if (!reopened_dp) {
                    int saved = errno;
                    (void)close(reopened_fd);
                    free(finished_name);
                    result = dw_map_errno(saved);
                    break;
                }
                parent->dir_fd = reopened_fd;
                parent->dp = reopened_dp;
            }
            DwError rerr = dw_del_unlink_child_at(parent->dir_fd, finished_name, AT_REMOVEDIR);
            if (rerr != DW_OK && rerr != DW_ERR_NOT_FOUND) {
                result = rerr;
            } else {
                parent->deleted_in_pass = true;
            }
        }
        free(finished_name);
    }

    for (size_t i = 0u; i < stack_len; ++i) {
        if (stack[i].dp) {
            (void)closedir(stack[i].dp);
        } else if (stack[i].dir_fd >= 0) {
            (void)close(stack[i].dir_fd);
        }
        free(stack[i].name);
    }
    free(stack);
    (void)close(root_parent_fd);
    return result;
}
#else
static bool dw_win_is_protected_target(const char *norm) {
    if (!norm || !*norm) {
        return true;
    }
    bool drive = isalpha((unsigned char)norm[0]) && norm[1] == ':' && norm[2] == '\\';
    if (drive) {
        if (norm[3] == '\0') {
            return true;
        }
        static const char *const roots[] = {
            "Windows", "Users", "Program Files", "Program Files (x86)", "ProgramData", NULL
        };
        for (size_t i = 0u; roots[i]; ++i) {
            if (dw_str_ieq(norm + 3, roots[i])) {
                return true;
            }
        }
    } else {
        if (strncmp(norm, "\\\\", 2u) != 0) {
            return true;
        }
        const char *server = strchr(norm + 2, '\\');
        const char *share = server ? strchr(server + 1, '\\') : NULL;
        if (!share || share[1] == '\0') {
            return true;
        }
    }
    const char *win = getenv("SystemRoot");
    if (win && dw_path_is_prefix_or_eq(norm, win)) {
        return true;
    }
    const char *home = getenv("USERPROFILE");
    if (home && dw_path_is_prefix_or_eq(norm, home)) {
        const char *rel = norm + strlen(home);
        return !*rel || dw_str_ieq(rel, "\\Desktop") || dw_str_ieq(rel, "\\Documents") ||
               dw_str_ieq(rel, "\\Downloads") || dw_str_ieq(rel, "\\AppData");
    }
    return false;
}

static bool dw_win_cleanup_path(const char *path, char *canonical) {
    if (!path || !((isalpha((unsigned char)path[0]) && path[1] == ':' && dw_path_sep(path[2])) ||
                   (dw_path_sep(path[0]) && dw_path_sep(path[1])))) {
        return false;
    }
    return dw_win_resolve(path, canonical, DW_PATH_MAX, false) == DW_OK &&
           !dw_win_is_protected_target(canonical);
}

typedef struct DwWinDelFrame {
    wchar_t *dir_path;
    HANDLE hfind;
    HANDLE directory;
    bool started;
} DwWinDelFrame;

static DwError dw_win_delete_tree(const wchar_t *root_wpath) {
    size_t cap = 32u;
    size_t len = 0u;
    DwWinDelFrame *stack = (DwWinDelFrame *)calloc(cap, sizeof(DwWinDelFrame));
    if (!stack) {
        return DW_ERR_OOM;
    }

    size_t rlen = wcslen(root_wpath);
    wchar_t *rcopy = (wchar_t *)malloc((rlen + 1u) * sizeof(wchar_t));
    if (!rcopy) {
        free(stack);
        return DW_ERR_OOM;
    }
    memcpy(rcopy, root_wpath, (rlen + 1u) * sizeof(wchar_t));

    stack[0].dir_path = rcopy;
    stack[0].hfind = INVALID_HANDLE_VALUE;
    stack[0].directory = INVALID_HANDLE_VALUE;
    stack[0].started = false;
    len = 1u;

    DwError result = DW_OK;
    while (len > 0u && result == DW_OK) {
        DwWinDelFrame *cur = &stack[len - 1u];
        WIN32_FIND_DATAW fd;
        BOOL has_entry = FALSE;

        if (!cur->started) {
            /* Pin the directory without delete sharing while its children are
             * visited. Reject a link substituted since the parent listing. */
            cur->directory = CreateFileW(cur->dir_path, FILE_READ_ATTRIBUTES,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
            BY_HANDLE_FILE_INFORMATION info;
            if (cur->directory == INVALID_HANDLE_VALUE ||
                !GetFileInformationByHandle(cur->directory, &info)) {
                result = DW_ERR_IO;
                break;
            }
            if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
                FILE_ATTRIBUTE_DIRECTORY) {
                result = DW_ERR_SAFETY_BLOCKED;
                break;
            }
            size_t dlen = wcslen(cur->dir_path);
            wchar_t *pattern = (wchar_t *)malloc((dlen + 4u) * sizeof(wchar_t));
            if (!pattern) {
                result = DW_ERR_OOM;
                break;
            }
            memcpy(pattern, cur->dir_path, dlen * sizeof(wchar_t));
            pattern[dlen] = L'\\';
            pattern[dlen + 1u] = L'*';
            pattern[dlen + 2u] = L'\0';
            cur->hfind = FindFirstFileExW(pattern, FindExInfoBasic, &fd,
                                          FindExSearchNameMatch, NULL, 0);
            free(pattern);
            cur->started = true;
            has_entry = (cur->hfind != INVALID_HANDLE_VALUE);
        } else if (cur->hfind != INVALID_HANDLE_VALUE) {
            has_entry = FindNextFileW(cur->hfind, &fd);
        }

        if (!has_entry) {
            if (cur->hfind != INVALID_HANDLE_VALUE) {
                FindClose(cur->hfind);
                cur->hfind = INVALID_HANDLE_VALUE;
            }
            DWORD attrs = GetFileAttributesW(cur->dir_path);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY) != 0u) {
                (void)SetFileAttributesW(cur->dir_path, attrs & ~(DWORD)FILE_ATTRIBUTE_READONLY);
            }
            CloseHandle(cur->directory);
            cur->directory = INVALID_HANDLE_VALUE;
            if (!RemoveDirectoryW(cur->dir_path)) {
                DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                    result = (err == ERROR_ACCESS_DENIED) ? DW_ERR_PERM : DW_ERR_IO;
                }
            }
            free(cur->dir_path);
            cur->dir_path = NULL;
            len--;
            continue;
        }

        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) {
            continue;
        }

        size_t dlen = wcslen(cur->dir_path);
        size_t nlen = wcslen(fd.cFileName);
        wchar_t *child = (wchar_t *)malloc((dlen + nlen + 2u) * sizeof(wchar_t));
        if (!child) {
            result = DW_ERR_OOM;
            break;
        }
        memcpy(child, cur->dir_path, dlen * sizeof(wchar_t));
        child[dlen] = L'\\';
        memcpy(child + dlen + 1u, fd.cFileName, (nlen + 1u) * sizeof(wchar_t));

        bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u;
        bool is_reparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;

        if (is_dir && !is_reparse) {
            if (len == cap) {
                size_t new_cap = cap * 2u;
                DwWinDelFrame *grown = (DwWinDelFrame *)realloc(stack, new_cap * sizeof(DwWinDelFrame));
                if (!grown) {
                    free(child);
                    result = DW_ERR_OOM;
                    break;
                }
                stack = grown;
                cap = new_cap;
            }
            stack[len].dir_path = child;
            stack[len].hfind = INVALID_HANDLE_VALUE;
            stack[len].directory = INVALID_HANDLE_VALUE;
            stack[len].started = false;
            len++;
        } else {
            /* Junctions and directory links go to RemoveDirectoryW as leaves. */
            if (!is_reparse && (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0u) {
                (void)SetFileAttributesW(child,
                                         fd.dwFileAttributes & ~(DWORD)FILE_ATTRIBUTE_READONLY);
            }
            BOOL ok = is_dir ? RemoveDirectoryW(child) : DeleteFileW(child);
            if (!ok) {
                DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                    result = (err == ERROR_ACCESS_DENIED) ? DW_ERR_PERM : DW_ERR_IO;
                }
            }
            free(child);
        }
    }

    for (size_t i = 0u; i < len; ++i) {
        if (stack[i].hfind != INVALID_HANDLE_VALUE) {
            FindClose(stack[i].hfind);
        }
        if (stack[i].directory != INVALID_HANDLE_VALUE) {
            CloseHandle(stack[i].directory);
        }
        free(stack[i].dir_path);
    }
    free(stack);
    return result;
}
#endif

#if !defined(_WIN32)
/* Lexically normalize an absolute path: collapses "//", ".", and ".." segments. */
static bool dw_lexical_clean_abs(const char *path, char *out, size_t cap) {
    if (path[0] != '/' || cap < 2u) {
        return false;
    }
    size_t len = 0u;
    const char *p = path;
    while (*p != '\0') {
        while (*p == '/') {
            ++p;
        }
        const char *seg = p;
        while (*p != '\0' && *p != '/') {
            ++p;
        }
        size_t n = (size_t)(p - seg);
        if (n == 0u || (n == 1u && seg[0] == '.')) {
            continue;
        }
        if (n == 2u && seg[0] == '.' && seg[1] == '.') {
            while (len > 0u && out[len - 1u] != '/') {
                --len;
            }
            if (len > 0u) {
                --len;
            }
            continue;
        }
        if (n + 2u > cap - len) {
            return false;
        }
        out[len++] = '/';
        memcpy(out + len, seg, n);
        len += n;
    }
    if (len == 0u) {
        out[len++] = '/';
    }
    out[len] = '\0';
    return true;
}

/* Match path against prefix itself, or against anything below it when subtree. */
static bool dw_prot_match(const char *path, const char *prefix, bool subtree) {
    size_t n = 0u;
    for (; prefix[n] != '\0'; ++n) {
        char a = path[n];
        char b = prefix[n];
#if defined(__APPLE__)
        /* Default APFS volumes are case-insensitive, so "/system" is "/System". */
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
#endif
        if (a != b) {
            return false;
        }
    }
    return path[n] == '\0' || (subtree && path[n] == '/');
}

/* True when path is exactly one segment below dir ("/Users/me" below "/Users"). */
static bool dw_prot_is_direct_child(const char *path, const char *dir) {
    if (!dw_prot_match(path, dir, true)) {
        return false;
    }
    size_t n = strlen(dir);
    return path[n] == '/' && strchr(path + n + 1u, '/') == NULL;
}

#if defined(__APPLE__)
static bool dw_prot_has_system_flags(const char *path) {
    struct stat st;
    if (lstat(path, &st) == 0) {
        unsigned int mask = 0u;
#if defined(SF_RESTRICTED)
        mask |= (unsigned int)SF_RESTRICTED;
#endif
#if defined(SF_NOUNLINK)
        mask |= (unsigned int)SF_NOUNLINK;
#endif
        if ((st.st_flags & mask) != 0u) {
            return true;
        }
    }
#if defined(SF_RESTRICTED)
    const char *slash = strrchr(path, '/');
    if (slash != NULL && slash != path) {
        char parent[DW_PATH_MAX];
        size_t plen = (size_t)(slash - path);
        if (plen >= sizeof(parent)) {
            return true;
        }
        memcpy(parent, path, plen);
        parent[plen] = '\0';
        if (lstat(parent, &st) == 0 && (st.st_flags & (unsigned int)SF_RESTRICTED) != 0u) {
            return true;
        }
    }
#endif
    return false;
}
#endif

bool dw_platform_is_protected_path(const char *path) {
    if (path == NULL || path[0] != '/') {
        return true;
    }
    char clean[DW_PATH_MAX] = { 0 };
    if (!dw_lexical_clean_abs(path, clean, sizeof(clean))) {
        return true;
    }

    /* Fold the Data volume prefix so both spellings of a path agree. */
    const char *p = clean;
    static const char k_data[] = "/System/Volumes/Data";
    if (dw_prot_match(clean, k_data, true)) {
        p = clean + (sizeof(k_data) - 1u);
        if (*p == '\0') {
            return true;
        }
    }

    /* "/" itself and volume bookkeeping such as /.Spotlight-V100 and /.fseventsd. */
    if (p[1] == '\0' || p[1] == '.') {
        return true;
    }

    /* Protected together with everything below. */
    static const char *const k_subtree[] = {
        "/System", "/bin", "/sbin", "/dev", "/etc",
        "/Library/Apple",
        "/private/etc", "/private/var/vm", "/private/var/db",
        "/var/vm", "/var/db",
        "/boot", "/lib", "/lib64", "/proc", "/sys",
        NULL
    };
    for (size_t i = 0u; k_subtree[i] != NULL; ++i) {
        if (dw_prot_match(p, k_subtree[i], true)) {
            return true;
        }
    }
    /* All of /usr belongs to the system except the contents of /usr/local. */
    if (dw_prot_match(p, "/usr", true) &&
        (!dw_prot_match(p, "/usr/local", true) || dw_prot_match(p, "/usr/local", false))) {
        return true;
    }

    /* Container folders: protected themselves, contents remain removable. */
    static const char *const k_exact[] = {
        "/Applications", "/Applications/Utilities", "/Library", "/Network",
        "/Users", "/home", "/root", "/Volumes", "/opt", "/cores", "/mnt", "/media",
        "/private", "/private/var", "/private/tmp", "/private/var/folders",
        "/var", "/tmp",
        NULL
    };
    for (size_t i = 0u; k_exact[i] != NULL; ++i) {
        if (dw_prot_match(p, k_exact[i], false)) {
            return true;
        }
    }
    /* Any account home folder and any mounted volume root. */
    if (dw_prot_is_direct_child(p, "/Users") ||
        dw_prot_is_direct_child(p, "/home") ||
        dw_prot_is_direct_child(p, "/Volumes")) {
        return true;
    }

    char home[DW_PATH_MAX];
    bool have_home = dw_get_home_dir(home, sizeof(home));
    if (have_home && !dw_prot_match(p, home, true)) {
        char canonical[DW_PATH_MAX];
        if (dw_platform_canonical_path(home, canonical, sizeof(canonical)) == DW_OK) {
            (void)dw_copy_str_checked(canonical, home, sizeof(home));
        }
    }
    if (have_home && dw_prot_match(p, home, true)) {
        const char *rel = p + strlen(home);
        if (*rel == '\0') {
            return true;
        }
        static const char *const k_home_exact[] = {
            "/.Trash", "/Applications", "/Desktop", "/Documents", "/Downloads",
            "/Library", "/Library/Application Support", "/Library/Containers",
            "/Library/Group Containers", "/Library/Keychains",
            "/Library/Mobile Documents", "/Library/Preferences",
            "/Movies", "/Music", "/Pictures", "/Public",
            NULL
        };
        for (size_t i = 0u; k_home_exact[i] != NULL; ++i) {
            if (dw_prot_match(rel, k_home_exact[i], false)) {
                return true;
            }
        }
    }

#if defined(__APPLE__)
    if (dw_prot_has_system_flags(p)) {
        return true;
    }
#endif
    return false;
}
#else
bool dw_platform_is_protected_path(const char *path) {
    char canonical[DW_PATH_MAX];
    return !dw_win_cleanup_path(path, canonical);
}
#endif

DwError dw_platform_delete_permanently(const char *path) {
    if (!path || path[0] == '\0') {
        return DW_ERR_SAFETY_BLOCKED;
    }

#if !defined(_WIN32)
    char raw_norm[DW_PATH_MAX];
    DwError err = dw_copy_str_checked(path, raw_norm, sizeof(raw_norm));
    if (err != DW_OK) {
        return err;
    }
    dw_trim_trailing_seps(raw_norm);

    if (strcmp(raw_norm, "/") == 0 ||
        strcmp(raw_norm, ".") == 0 ||
        strcmp(raw_norm, "..") == 0 ||
        dw_is_protected_trash_target(raw_norm, NULL)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    struct stat st;
    if (lstat(raw_norm, &st) != 0) {
        return dw_map_errno(errno);
    }

    char abs_path[DW_PATH_MAX];
    err = dw_resolve_abs_no_follow_leaf(raw_norm, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    if (dw_is_protected_trash_target(abs_path, &st)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    if (!S_ISDIR(st.st_mode)) {
        if (unlink(abs_path) != 0) {
            return dw_map_errno(errno);
        }
        return DW_OK;
    }

    if (dw_stat_is_firmlink(&st)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    return dw_platform_delete_tree_posix(abs_path, st.st_dev);
#else
    char canonical[DW_PATH_MAX];
    if (!dw_win_cleanup_path(path, canonical)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    wchar_t *wpath = dw_win_extended_path(canonical);
    if (!wpath) {
        return DW_ERR_OOM;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        free(wpath);
        return DW_ERR_NOT_FOUND;
    }

    bool is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    bool is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u;

    DwError err = DW_OK;
    if (!is_dir || is_reparse) {
        if (!is_reparse && (attrs & FILE_ATTRIBUTE_READONLY) != 0u) {
            (void)SetFileAttributesW(wpath, attrs & ~(DWORD)FILE_ATTRIBUTE_READONLY);
        }
        BOOL ok = is_dir ? RemoveDirectoryW(wpath) : DeleteFileW(wpath);
        if (!ok) {
            DWORD werr = GetLastError();
            err = (werr == ERROR_ACCESS_DENIED) ? DW_ERR_PERM : DW_ERR_IO;
        }
    } else {
        err = dw_win_delete_tree(wpath);
    }
    free(wpath);
    return err;
#endif
}

DwError dw_platform_reveal_in_file_manager(const char *path) {
    if (!path || path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }

#if defined(__APPLE__)
    struct stat st;
    if (lstat(path, &st) != 0) {
        return dw_map_errno(errno);
    }
    char abs_path[DW_PATH_MAX];
    DwError err = dw_resolve_abs_no_follow_leaf(path, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    const char *argv[] = { "/usr/bin/open", "-R", abs_path, NULL };
    int exit_code = -1;
    err = dw_platform_exec_capture(argv, NULL, NULL, NULL, &exit_code, 4096u);
    return (err == DW_OK && exit_code == 0) ? DW_OK : (err != DW_OK ? err : DW_ERR_PROCESS);

#elif defined(__linux__)
    struct stat st;
    if (lstat(path, &st) != 0) {
        return dw_map_errno(errno);
    }
    char abs_path[DW_PATH_MAX];
    DwError err = dw_resolve_abs_no_follow_leaf(path, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    char target[DW_PATH_MAX];
    (void)dw_copy_str_checked(abs_path, target, sizeof(target));
    if (!S_ISDIR(st.st_mode)) {
        char *slash = strrchr(target, '/');
        if (slash && slash != target) {
            *slash = '\0';
        } else if (slash == target) {
            target[1] = '\0';
        }
    }
    const char *argv[] = { "xdg-open", target, NULL };
    return dw_platform_spawn_detached(argv);

#elif defined(_WIN32)
    wchar_t *wpath = dw_utf8_to_wide(path);
    if (!wpath) {
        return DW_ERR_OOM;
    }
    size_t cap = wcslen(wpath) + 32u;
    wchar_t *params = (wchar_t *)malloc(cap * sizeof(wchar_t));
    if (!params) {
        free(wpath);
        return DW_ERR_OOM;
    }
    (void)_snwprintf(params, cap, L"/select,\"%ls\"", wpath);
    HINSTANCE res = ShellExecuteW(NULL, L"open", L"explorer.exe", params, NULL, SW_SHOWNORMAL);
    free(params);
    free(wpath);
    return ((intptr_t)res > 32) ? DW_OK : DW_ERR_PROCESS;
#else
    return DW_ERR_UNSUPPORTED;
#endif
}

DwError dw_platform_quick_preview(const char *path) {
    if (!path || path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }

#if defined(__APPLE__)
    struct stat st;
    if (lstat(path, &st) != 0) {
        return dw_map_errno(errno);
    }
    char abs_path[DW_PATH_MAX];
    DwError err = dw_resolve_abs_no_follow_leaf(path, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    const char *argv[] = { "/usr/bin/qlmanage", "-p", abs_path, NULL };
    return dw_platform_spawn_detached(argv);

#elif defined(__linux__)
    struct stat st;
    if (lstat(path, &st) != 0) {
        return dw_map_errno(errno);
    }
    char abs_path[DW_PATH_MAX];
    DwError err = dw_resolve_abs_no_follow_leaf(path, abs_path, sizeof(abs_path));
    if (err != DW_OK) {
        return err;
    }
    const char *argv[] = { "xdg-open", abs_path, NULL };
    return dw_platform_spawn_detached(argv);

#elif defined(_WIN32)
    wchar_t *wpath = dw_utf8_to_wide(path);
    if (!wpath) {
        return DW_ERR_OOM;
    }
    HINSTANCE res = ShellExecuteW(NULL, L"open", wpath, NULL, NULL, SW_SHOWNORMAL);
    free(wpath);
    return ((intptr_t)res > 32) ? DW_OK : DW_ERR_PROCESS;
#else
    return DW_ERR_UNSUPPORTED;
#endif
}

DwError dw_platform_copy_clipboard(const char *utf8_text) {
    if (!utf8_text) {
        return DW_ERR_INVALID_ARG;
    }
    size_t len = strlen(utf8_text);

#if defined(__APPLE__)
    const char *argv[] = { "/usr/bin/pbcopy", NULL };
    int exit_code = -1;
    return dw_platform_spawn_stdin(argv, utf8_text, len, &exit_code);

#elif defined(__linux__)
    int exit_code = -1;
    if (getenv("WAYLAND_DISPLAY") != NULL) {
        const char *wl[] = { "wl-copy", NULL };
        if (dw_platform_spawn_stdin(wl, utf8_text, len, &exit_code) == DW_OK) {
            return DW_OK;
        }
    }
    const char *xc[] = { "xclip", "-selection", "clipboard", NULL };
    if (dw_platform_spawn_stdin(xc, utf8_text, len, &exit_code) == DW_OK) {
        return DW_OK;
    }
    const char *xs[] = { "xsel", "--clipboard", "--input", NULL };
    return dw_platform_spawn_stdin(xs, utf8_text, len, &exit_code);

#elif defined(_WIN32)
    (void)len;
    wchar_t *wtext = dw_utf8_to_wide(utf8_text);
    if (!wtext) {
        return DW_ERR_OOM;
    }
    size_t bytes = (wcslen(wtext) + 1u) * sizeof(wchar_t);
    if (!OpenClipboard(NULL)) {
        free(wtext);
        return DW_ERR_BUSY;
    }
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) {
        CloseClipboard();
        free(wtext);
        return DW_ERR_OOM;
    }
    void *dst = GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        CloseClipboard();
        free(wtext);
        return DW_ERR_OOM;
    }
    memcpy(dst, wtext, bytes);
    GlobalUnlock(mem);
    free(wtext);
    if (!SetClipboardData(CF_UNICODETEXT, mem)) {
        GlobalFree(mem);
        CloseClipboard();
        return DW_ERR_IO;
    }
    CloseClipboard();
    return DW_OK;
#else
    (void)len;
    return DW_ERR_UNSUPPORTED;
#endif
}

/* ============================================================================
 * macOS Full Disk Access Probe & Settings Shortcut
 * ============================================================================
 */

bool dw_platform_check_fda(void) {
#if defined(__APPLE__)
    char home[DW_PATH_MAX];
    bool has_home = dw_get_home_dir(home, sizeof(home));
    bool saw_denied = false;

    if (has_home) {
        static const char *const k_tcc_dirs[] = {
            "Library/Mail",
            "Library/Safari",
            "Library/Messages",
            NULL
        };
        for (size_t i = 0u; k_tcc_dirs[i] != NULL; ++i) {
            char probe[DW_PATH_MAX];
            int n = snprintf(probe, sizeof(probe), "%s/%s", home, k_tcc_dirs[i]);
            if (n < 0 || (size_t)n >= sizeof(probe)) {
                continue;
            }
            DIR *d = opendir(probe);
            if (d) {
                (void)closedir(d);
                return true;
            }
            if (errno == EPERM || errno == EACCES) {
                saw_denied = true;
            }
        }

        char user_tcc[DW_PATH_MAX];
        int n = snprintf(user_tcc, sizeof(user_tcc),
                         "%s/Library/Application Support/com.apple.TCC/TCC.db", home);
        if (n > 0 && (size_t)n < sizeof(user_tcc)) {
            int fd = open(user_tcc, O_RDONLY);
            if (fd >= 0) {
                (void)close(fd);
                return true;
            }
            if (errno == EPERM || errno == EACCES) {
                saw_denied = true;
            }
        }
    }

    int sys_fd = open("/Library/Application Support/com.apple.TCC/TCC.db", O_RDONLY);
    if (sys_fd >= 0) {
        (void)close(sys_fd);
        return true;
    }
    if (errno == EPERM || errno == EACCES) {
        saw_denied = true;
    }

    return !saw_denied;
#else
    return true;
#endif
}

DwError dw_platform_open_fda_settings(void) {
#if defined(__APPLE__)
    const char *argv[] = {
        "/usr/bin/open",
        "x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles",
        NULL
    };
    int exit_code = -1;
    DwError err = dw_platform_exec_capture(argv, NULL, NULL, NULL, &exit_code, 4096u);
    return (err == DW_OK && exit_code == 0) ? DW_OK : (err != DW_OK ? err : DW_ERR_PROCESS);
#else
    return DW_ERR_UNSUPPORTED;
#endif
}

/* ============================================================================
 * Unprivileged APFS Local Snapshot Enumeration
 * ============================================================================
 */

#if defined(__APPLE__)
static int64_t dw_parse_tm_snapshot_epoch(const char *name) {
    /* Format: com.apple.TimeMachine.YYYY-MM-DD-HHMMSS(.local) */
    const char *prefix = "com.apple.TimeMachine.";
    size_t plen = strlen(prefix);
    if (strncmp(name, prefix, plen) != 0) {
        return 0;
    }
    const char *p = name + plen;
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
    if (sscanf(p, "%4d-%2d-%2d-%2d%2d%2d", &yr, &mo, &dy, &hr, &mn, &sc) != 6) {
        return 0;
    }
    if (yr < 1970 || mo < 1 || mo > 12 || dy < 1 || dy > 31 ||
        hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 60) {
        return 0;
    }
    struct tm tm_val;
    memset(&tm_val, 0, sizeof(tm_val));
    tm_val.tm_year  = yr - 1900;
    tm_val.tm_mon   = mo - 1;
    tm_val.tm_mday  = dy;
    tm_val.tm_hour  = hr;
    tm_val.tm_min   = mn;
    tm_val.tm_sec   = sc;
    tm_val.tm_isdst = -1;
    time_t t = mktime(&tm_val);
    return (t > 0) ? (int64_t)t : 0;
}

static char *dw_trim_ws(char *s) {
    while (*s != '\0' && isspace((unsigned char)*s)) {
        s++;
    }
    size_t len = strlen(s);
    while (len > 0u && isspace((unsigned char)s[len - 1u])) {
        s[--len] = '\0';
    }
    return s;
}
#endif

DwError dw_platform_list_apfs_snapshots(const char *mount_point,
                                        DwApfsSnapshotInfo **out_items,
                                        uint32_t *out_count) {
    if (!out_items || !out_count) {
        return DW_ERR_INVALID_ARG;
    }
    *out_items = NULL;
    *out_count = 0u;

#if defined(__APPLE__)
    const char *target = (mount_point && mount_point[0] != '\0') ? mount_point : "/";
    struct statfs sfs;
    if (statfs(target, &sfs) != 0) {
        return dw_map_errno(errno);
    }
    if (strcmp(sfs.f_fstypename, "apfs") != 0) {
        return DW_OK;
    }

    const char *mnt = (sfs.f_mntonname[0] != '\0') ? sfs.f_mntonname : target;
    const char *argv[] = { "/usr/sbin/diskutil", "apfs", "listSnapshots", mnt, NULL };
    char *output = NULL;
    size_t output_len = 0u;
    int exit_code = -1;
    bool truncated = false;

    DwError err = dw_platform_exec_capture_ex(argv, NULL, &output, &output_len,
                                              &exit_code, 1024u * 1024u, &truncated);
    if (err != DW_OK) {
        free(output);
        return err;
    }
    if (truncated || exit_code != 0 || !output || output_len == 0u) {
        free(output);
        return DW_ERR_IO;
    }

    DwApfsSnapshotInfo *items = NULL;
    uint32_t count = 0u;
    uint32_t cap = 0u;
    DwApfsSnapshotInfo *cur = NULL;
    bool cur_has_xid = false;
    bool parse_ok = true;
    bool saw_empty_header = false;
    bool saw_count_header = false;
    uint32_t declared_count = 0u;

    char *line = output;
    while (line && *line != '\0' && parse_ok) {
        char *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
        }
        size_t llen = strlen(line);
        if (llen > 0u && line[llen - 1u] == '\r') {
            line[llen - 1u] = '\0';
        }

        char *raw = dw_trim_ws(line);
        if (cur == NULL) {
            if (strncmp(raw, "No snapshots for ", 17) == 0 || strcmp(raw, "No snapshots") == 0) {
                saw_empty_header = true;
                line = nl ? (nl + 1) : NULL;
                continue;
            }
            if (strncmp(raw, "Snapshot for ", 13) == 0 || strncmp(raw, "Snapshots for ", 14) == 0) {
                const char *open = strchr(raw, '(');
                if (open != NULL) {
                    char *end = NULL;
                    errno = 0;
                    unsigned long long parsed = strtoull(open + 1, &end, 10);
                    if (errno == 0 && end != open + 1 && end != NULL &&
                        strcmp(end, " found)") == 0 && parsed <= (unsigned long long)UINT32_MAX) {
                        saw_count_header = true;
                        declared_count = (uint32_t)parsed;
                    }
                }
                line = nl ? (nl + 1) : NULL;
                continue;
            }
        }

        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '|') {
            p++;
        }

        if (strncmp(p, "+--", 3) == 0) {
            if (cur != NULL && (cur->uuid[0] == '\0' || !cur_has_xid)) {
                parse_ok = false;
                break;
            }
            char *uuid_str = dw_trim_ws(p + 3);
            if (uuid_str[0] == '\0') {
                parse_ok = false;
                break;
            }
            if (count == cap) {
                uint32_t new_cap = (cap == 0u) ? 8u : cap * 2u;
                if ((size_t)new_cap > SIZE_MAX / sizeof(DwApfsSnapshotInfo)) {
                    free(items);
                    free(output);
                    return DW_ERR_OOM;
                }
                DwApfsSnapshotInfo *grown = (DwApfsSnapshotInfo *)realloc(
                    items, (size_t)new_cap * sizeof(DwApfsSnapshotInfo));
                if (!grown) {
                    free(items);
                    free(output);
                    return DW_ERR_OOM;
                }
                items = grown;
                cap = new_cap;
            }
            cur = &items[count++];
            memset(cur, 0, sizeof(*cur));
            cur_has_xid = false;
            (void)dw_copy_str_checked(uuid_str, cur->uuid, sizeof(cur->uuid));
        } else if (cur != NULL) {
            if (strncmp(p, "Name:", 5) == 0) {
                char *val = dw_trim_ws(p + 5);
                (void)dw_copy_str_checked(val, cur->name, sizeof(cur->name));
                if (cur->created_epoch == 0) {
                    cur->created_epoch = dw_parse_tm_snapshot_epoch(cur->name);
                }
            } else if (strncmp(p, "XID:", 4) == 0) {
                char *val = dw_trim_ws(p + 4);
                char *end = NULL;
                errno = 0;
                unsigned long long xid = strtoull(val, &end, 10);
                if (errno == 0 && end != val && end != NULL && *end == '\0') {
                    cur->xid = (uint64_t)xid;
                    cur_has_xid = true;
                } else {
                    parse_ok = false;
                    break;
                }
            } else if (strncmp(p, "Purgeable:", 10) == 0) {
                char *val = dw_trim_ws(p + 10);
                cur->is_purgeable = dw_str_ieq(val, "Yes") || dw_str_ieq(val, "True");
            } else if (strncmp(p, "NOTE:", 5) == 0) {
                if (dw_str_icontains(p + 5, "limits the minimum size")) {
                    cur->limits_shrink = true;
                }
            } else if (dw_str_icontains(p, "Size:")) {
                const char *paren = strchr(p, '(');
                const char *num = paren ? (paren + 1) : (strchr(p, ':') + 1);
                if (num) {
                    unsigned long long bytes = strtoull(num, NULL, 10);
                    if (bytes > 0u) {
                        cur->purgeable_bytes = (uint64_t)bytes;
                    }
                }
            }
        }

        line = nl ? (nl + 1) : NULL;
    }

    free(output);
    if (cur != NULL && (cur->uuid[0] == '\0' || !cur_has_xid)) {
        parse_ok = false;
    }
    if (!parse_ok) {
        free(items);
        return DW_ERR_PARSE;
    }
    if (saw_empty_header && !saw_count_header && count == 0u) {
        free(items);
        return DW_OK;
    }
    if (!saw_count_header || saw_empty_header || count == 0u || count != declared_count) {
        free(items);
        return DW_ERR_PARSE;
    }
    *out_items = items;
    *out_count = count;
    return DW_OK;
#else
    (void)mount_point;
    return DW_OK;
#endif
}

/* ============================================================================
 * Default System Font Paths, App Data Dir, And Default Scan Path
 * ============================================================================
 */

static bool dw_file_is_readable(const char *path) {
#if defined(_WIN32)
    wchar_t *w = dw_utf8_to_wide(path);
    if (!w) {
        return false;
    }
    DWORD attrs = GetFileAttributesW(w);
    free(w);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
#else
    return access(path, R_OK) == 0;
#endif
}

static bool dw_pick_first_font(const char *const *candidates,
                               char *out_buf,
                               size_t out_cap) {
    for (size_t i = 0u; candidates[i] != NULL; ++i) {
        if (dw_file_is_readable(candidates[i])) {
            return dw_copy_str_checked(candidates[i], out_buf, out_cap) == DW_OK;
        }
    }
    return false;
}

DwError dw_platform_default_font_paths(DwFontPaths *out_paths) {
    if (!out_paths) {
        return DW_ERR_INVALID_ARG;
    }
    memset(out_paths, 0, sizeof(*out_paths));

#if defined(__APPLE__)
    static const char *const k_sans_reg[] = {
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/HelveticaNeue.ttc",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        NULL
    };
    static const char *const k_sans_bold[] = {
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/HelveticaNeue.ttc",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        NULL
    };
    static const char *const k_mono_reg[] = {
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "/System/Library/Fonts/Monaco.ttf",
        "/System/Library/Fonts/Courier.ttc",
        NULL
    };
#elif defined(_WIN32)
    static const char *const k_sans_reg[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf",
        NULL
    };
    static const char *const k_sans_bold[] = {
        "C:\\Windows\\Fonts\\seguisb.ttf",
        "C:\\Windows\\Fonts\\segoeuib.ttf",
        "C:\\Windows\\Fonts\\arialbd.ttf",
        "C:\\Windows\\Fonts\\segoeui.ttf",
        NULL
    };
    static const char *const k_mono_reg[] = {
        "C:\\Windows\\Fonts\\CascadiaMono.ttf",
        "C:\\Windows\\Fonts\\consola.ttf",
        "C:\\Windows\\Fonts\\cour.ttf",
        NULL
    };
#else
    static const char *const k_sans_reg[] = {
        "/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        NULL
    };
    static const char *const k_sans_bold[] = {
        "/usr/share/fonts/truetype/inter/Inter-SemiBold.ttf",
        "/usr/share/fonts/truetype/inter/Inter-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        NULL
    };
    static const char *const k_mono_reg[] = {
        "/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        NULL
    };
#endif

    bool has_sans = dw_pick_first_font(k_sans_reg, out_paths->sans_regular,
                                       sizeof(out_paths->sans_regular));
    bool has_bold = dw_pick_first_font(k_sans_bold, out_paths->sans_bold,
                                       sizeof(out_paths->sans_bold));
    bool has_mono = dw_pick_first_font(k_mono_reg, out_paths->mono_regular,
                                       sizeof(out_paths->mono_regular));

    if (!has_sans && has_bold) {
        (void)dw_copy_str_checked(out_paths->sans_bold, out_paths->sans_regular,
                                  sizeof(out_paths->sans_regular));
        has_sans = true;
    }
    if (!has_sans && has_mono) {
        (void)dw_copy_str_checked(out_paths->mono_regular, out_paths->sans_regular,
                                  sizeof(out_paths->sans_regular));
        has_sans = true;
    }
    if (!has_bold && has_sans) {
        (void)dw_copy_str_checked(out_paths->sans_regular, out_paths->sans_bold,
                                  sizeof(out_paths->sans_bold));
    }
    if (!has_mono && has_sans) {
        (void)dw_copy_str_checked(out_paths->sans_regular, out_paths->mono_regular,
                                  sizeof(out_paths->mono_regular));
        has_mono = true;
    }

    return (has_sans || has_mono) ? DW_OK : DW_ERR_NOT_FOUND;
}

DwError dw_platform_app_data_dir_path(char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0u) {
        return DW_ERR_INVALID_ARG;
    }

    char dir[DW_PATH_MAX];
#if defined(__APPLE__)
    char home[DW_PATH_MAX];
    if (!dw_get_home_dir(home, sizeof(home))) {
        return DW_ERR_NOT_FOUND;
    }
    int n = snprintf(dir, sizeof(dir), "%s/Library/Application Support/DiskWhere", home);
    if (n < 0 || (size_t)n >= sizeof(dir)) {
        return DW_ERR_FULL;
    }
    return dw_copy_str_checked(dir, out_buf, out_cap);

#elif defined(_WIN32)
    const char *base = getenv("LOCALAPPDATA");
    if (!base || base[0] == '\0') {
        base = getenv("APPDATA");
    }
    if (!base || base[0] == '\0') {
        base = "C:\\ProgramData";
    }
    int n = snprintf(dir, sizeof(dir), "%s\\DiskWhere", base);
    if (n < 0 || (size_t)n >= sizeof(dir)) {
        return DW_ERR_FULL;
    }
    return dw_copy_str_checked(dir, out_buf, out_cap);

#else
    const char *xdg = getenv("XDG_DATA_HOME");
    int n = 0;
    if (xdg && xdg[0] == '/') {
        n = snprintf(dir, sizeof(dir), "%s/diskwhere", xdg);
    } else {
        char home[DW_PATH_MAX];
        if (!dw_get_home_dir(home, sizeof(home))) {
            return DW_ERR_NOT_FOUND;
        }
        n = snprintf(dir, sizeof(dir), "%s/.local/share/diskwhere", home);
    }
    if (n < 0 || (size_t)n >= sizeof(dir)) {
        return DW_ERR_FULL;
    }
    return dw_copy_str_checked(dir, out_buf, out_cap);
#endif
}

DwError dw_platform_app_data_dir(char *out_buf, size_t out_cap) {
    char dir[DW_PATH_MAX];
    DwError err = dw_platform_app_data_dir_path(dir, sizeof(dir));
    if (err != DW_OK) {
        return err;
    }
#if defined(_WIN32)
    wchar_t *wdir = dw_utf8_to_wide(dir);
    if (!wdir) {
        return DW_ERR_OOM;
    }
    (void)CreateDirectoryW(wdir, NULL);
    free(wdir);
#else
    err = dw_mkdir_p(dir, 0700);
    if (err != DW_OK) {
        return err;
    }
#endif
    return dw_copy_str_checked(dir, out_buf, out_cap);
}

DwError dw_platform_default_scan_path(char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0u) {
        return DW_ERR_INVALID_ARG;
    }

#if defined(_WIN32)
    const char *profile = getenv("USERPROFILE");
    if (profile && profile[0] != '\0') {
        return dw_copy_str_checked(profile, out_buf, out_cap);
    }
    return dw_copy_str_checked("C:\\", out_buf, out_cap);
#else
    char home[DW_PATH_MAX];
    if (dw_get_home_dir(home, sizeof(home))) {
        return dw_copy_str_checked(home, out_buf, out_cap);
    }
    return dw_copy_str_checked("/", out_buf, out_cap);
#endif
}

/* ============================================================================
 * Process Inspection Guards
 * ============================================================================
 */

#if defined(__APPLE__)
static size_t dw_apple_list_procs(struct kinfo_proc **out_procs) {
    *out_procs = NULL;
    int mib[3] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL };
    size_t sz = 0u;
    if (sysctl(mib, 3u, NULL, &sz, NULL, 0u) != 0 || sz == 0u) {
        return 0u;
    }
    /* Allocate headroom for processes spawned between size probe and fetch. */
    size_t extra = (sz / 4u) + (32u * sizeof(struct kinfo_proc));
    if (extra > SIZE_MAX - sz) {
        return 0u;
    }
    size_t alloc_sz = sz + extra;
    struct kinfo_proc *procs = (struct kinfo_proc *)malloc(alloc_sz);
    if (!procs) {
        return 0u;
    }
    sz = alloc_sz;
    if (sysctl(mib, 3u, procs, &sz, NULL, 0u) != 0) {
        free(procs);
        return 0u;
    }
    *out_procs = procs;
    return sz / sizeof(struct kinfo_proc);
}

static bool dw_apple_path_matches_app_bundle(const char *proc_path, const char *target) {
    char pattern[256];
    int n = snprintf(pattern, sizeof(pattern), "/%s.app/Contents/MacOS/", target);
    if (n <= 0 || (size_t)n >= sizeof(pattern)) {
        return false;
    }
    return dw_str_icontains(proc_path, pattern);
}
#endif

bool dw_platform_is_process_running(const char *process_name) {
    if (!process_name || process_name[0] == '\0') {
        return false;
    }

#if defined(__APPLE__)
    struct kinfo_proc *procs = NULL;
    size_t nprocs = dw_apple_list_procs(&procs);
    if (nprocs == 0u || !procs) {
        free(procs);
        return false;
    }

    bool found = false;
    char name_buf[256];
    char path_buf[PROC_PIDPATHINFO_MAXSIZE];

    for (size_t i = 0u; i < nprocs; ++i) {
        pid_t pid = procs[i].kp_proc.p_pid;
        if (pid <= 0) {
            continue;
        }
        if (procs[i].kp_proc.p_comm[0] != '\0' &&
            dw_str_ieq(procs[i].kp_proc.p_comm, process_name)) {
            found = true;
            break;
        }
        name_buf[0] = '\0';
        if (proc_name(pid, name_buf, (uint32_t)sizeof(name_buf)) > 0) {
            name_buf[sizeof(name_buf) - 1u] = '\0';
            if (dw_str_ieq(name_buf, process_name)) {
                found = true;
                break;
            }
        }
        path_buf[0] = '\0';
        if (proc_pidpath(pid, path_buf, (uint32_t)sizeof(path_buf)) > 0) {
            path_buf[sizeof(path_buf) - 1u] = '\0';
            const char *base = dw_path_basename_ptr(path_buf);
            if (dw_str_ieq(base, process_name) ||
                dw_apple_path_matches_app_bundle(path_buf, process_name)) {
                found = true;
                break;
            }
        }
    }

    free(procs);
    return found;

#elif defined(__linux__)
    DIR *proc = opendir("/proc");
    if (!proc) {
        return false;
    }
    bool found = false;
    struct dirent *de = NULL;
    while ((de = readdir(proc)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) {
            continue;
        }
        char comm_path[256];
        int n = snprintf(comm_path, sizeof(comm_path), "/proc/%s/comm", de->d_name);
        if (n > 0 && (size_t)n < sizeof(comm_path)) {
            FILE *fp = fopen(comm_path, "r");
            if (fp) {
                char comm[256];
                if (fgets(comm, (int)sizeof(comm), fp) != NULL) {
                    size_t clen = strlen(comm);
                    while (clen > 0u && (comm[clen - 1u] == '\n' || comm[clen - 1u] == '\r')) {
                        comm[--clen] = '\0';
                    }
                    if (dw_str_ieq(comm, process_name)) {
                        found = true;
                    }
                }
                (void)fclose(fp);
                if (found) {
                    break;
                }
            }
        }

        char exe_link[256];
        char exe_target[DW_PATH_MAX];
        n = snprintf(exe_link, sizeof(exe_link), "/proc/%s/exe", de->d_name);
        if (n > 0 && (size_t)n < sizeof(exe_link)) {
            ssize_t rlen = readlink(exe_link, exe_target, sizeof(exe_target) - 1u);
            if (rlen > 0) {
                exe_target[rlen] = '\0';
                if (dw_str_ieq(dw_path_basename_ptr(exe_target), process_name)) {
                    found = true;
                    break;
                }
            }
        }
    }
    (void)closedir(proc);
    return found;

#elif defined(_WIN32)
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W pe;
    memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            char exe_utf8[512];
            int len = WideCharToMultiByte(CP_UTF8, 0, pe.szExeFile, -1,
                                          exe_utf8, (int)sizeof(exe_utf8), NULL, NULL);
            if (len > 0) {
                if (dw_str_ieq(exe_utf8, process_name)) {
                    found = true;
                    break;
                }
                size_t elen = strlen(exe_utf8);
                if (elen > 4u && dw_str_ieq(exe_utf8 + elen - 4u, ".exe")) {
                    exe_utf8[elen - 4u] = '\0';
                    if (dw_str_ieq(exe_utf8, process_name)) {
                        found = true;
                        break;
                    }
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
#else
    (void)process_name;
    return false;
#endif
}

/* Other users' processes and descriptors that close mid-query may be
 * inaccessible. Do not turn failures to allocate or enumerate into "idle". */
#if defined(__APPLE__)
static bool dw_apple_open_under(pid_t pid, const char *dir) {
    errno = 0;
    int need = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (need <= 0) {
        return errno != 0 && errno != ESRCH && errno != EPERM && errno != EACCES;
    }
    if (need > INT_MAX / 2) {
        return true;
    }
    int cap = need * 2;
    struct proc_fdinfo *fds = (struct proc_fdinfo *)malloc((size_t)cap);
    if (!fds) {
        return true;
    }
    errno = 0;
    int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, cap);
    bool busy = bytes >= cap || (bytes <= 0 && errno != 0 &&
                                 errno != ESRCH && errno != EPERM && errno != EACCES);
    for (int i = 0; !busy && i < bytes / (int)sizeof(*fds); ++i) {
        if (fds[i].proc_fdtype != PROX_FDTYPE_VNODE) {
            continue;
        }
        struct vnode_fdinfowithpath info;
        int got = proc_pidfdinfo(pid, fds[i].proc_fd, PROC_PIDFDVNODEPATHINFO,
                                 &info, (int)sizeof(info));
        if (got == (int)sizeof(info)) {
            info.pvip.vip_path[sizeof(info.pvip.vip_path) - 1u] = '\0';
            busy = dw_path_is_prefix_or_eq(info.pvip.vip_path, dir);
        }
    }
    free(fds);
    return busy;
}
#elif defined(__linux__)
static bool dw_linux_open_under(const char *pid, const char *dir) {
    char path[DW_PATH_MAX];
    int n = snprintf(path, sizeof(path), "/proc/%s/fd", pid);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        return true;
    }
    DIR *fds = opendir(path);
    if (!fds) {
        return errno != ENOENT && errno != ESRCH && errno != EPERM && errno != EACCES;
    }
    bool busy = false;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(fds);
        if (!de) {
            busy = errno != 0;
            break;
        }
        if (!isdigit((unsigned char)de->d_name[0])) {
            continue;
        }
        char target[DW_PATH_MAX];
        ssize_t len = readlinkat(dirfd(fds), de->d_name, target, sizeof(target) - 1u);
        if (len < 0) {
            if (errno == ENOENT || errno == ESRCH || errno == EPERM || errno == EACCES) {
                continue;
            }
            busy = true;
            break;
        }
        target[len] = '\0';
        if (dw_path_is_prefix_or_eq(target, dir)) {
            busy = true;
            break;
        }
    }
    return closedir(fds) != 0 || busy;
}
#endif

bool dw_platform_path_has_active_process(const char *dir_path) {
    if (!dir_path || dir_path[0] == '\0') {
        return false;
    }

#if defined(__APPLE__)
    char norm_dir[DW_PATH_MAX];
    if (dw_platform_canonical_path(dir_path, norm_dir, sizeof(norm_dir)) != DW_OK) {
        return true;
    }

    struct kinfo_proc *procs = NULL;
    size_t nprocs = dw_apple_list_procs(&procs);
    if (nprocs == 0u || !procs) {
        free(procs);
        return true;
    }

    bool active = false;
    char exe_buf[PROC_PIDPATHINFO_MAXSIZE];
    for (size_t i = 0u; i < nprocs; ++i) {
        pid_t pid = procs[i].kp_proc.p_pid;
        if (pid <= 0) {
            continue;
        }
        if (dw_apple_open_under(pid, norm_dir)) {
            active = true;
            break;
        }
        struct proc_vnodepathinfo vpi;
        memset(&vpi, 0, sizeof(vpi));
        int got = proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &vpi, (int)sizeof(vpi));
        if (got == (int)sizeof(vpi) && vpi.pvi_cdir.vip_path[0] != '\0') {
            vpi.pvi_cdir.vip_path[sizeof(vpi.pvi_cdir.vip_path) - 1u] = '\0';
            if (dw_path_is_prefix_or_eq(vpi.pvi_cdir.vip_path, norm_dir)) {
                active = true;
                break;
            }
        }
        exe_buf[0] = '\0';
        if (proc_pidpath(pid, exe_buf, (uint32_t)sizeof(exe_buf)) > 0) {
            exe_buf[sizeof(exe_buf) - 1u] = '\0';
            if (dw_path_is_prefix_or_eq(exe_buf, norm_dir)) {
                active = true;
                break;
            }
        }
    }

    free(procs);
    return active;

#elif defined(__linux__)
    char norm_dir[DW_PATH_MAX];
    if (dw_platform_canonical_path(dir_path, norm_dir, sizeof(norm_dir)) != DW_OK) {
        return true;
    }

    DIR *proc = opendir("/proc");
    if (!proc) {
        return true;
    }
    bool active = false;
    struct dirent *de = NULL;
    char link_path[256];
    char target[DW_PATH_MAX];
    for (;;) {
        errno = 0;
        de = readdir(proc);
        if (!de) {
            active = errno != 0;
            break;
        }
        if (!isdigit((unsigned char)de->d_name[0])) {
            continue;
        }
        if (dw_linux_open_under(de->d_name, norm_dir)) {
            active = true;
            break;
        }
        int n = snprintf(link_path, sizeof(link_path), "/proc/%s/cwd", de->d_name);
        if (n > 0 && (size_t)n < sizeof(link_path)) {
            ssize_t rlen = readlink(link_path, target, sizeof(target) - 1u);
            if (rlen > 0) {
                target[rlen] = '\0';
                if (dw_path_is_prefix_or_eq(target, norm_dir)) {
                    active = true;
                    break;
                }
            }
        }
        n = snprintf(link_path, sizeof(link_path), "/proc/%s/exe", de->d_name);
        if (n > 0 && (size_t)n < sizeof(link_path)) {
            ssize_t rlen = readlink(link_path, target, sizeof(target) - 1u);
            if (rlen > 0) {
                target[rlen] = '\0';
                if (dw_path_is_prefix_or_eq(target, norm_dir)) {
                    active = true;
                    break;
                }
            }
        }
    }
    (void)closedir(proc);
    return active;

#elif defined(_WIN32)
    char norm_dir[DW_PATH_MAX];
    if (dw_copy_str_checked(dir_path, norm_dir, sizeof(norm_dir)) != DW_OK) {
        return false;
    }
    dw_trim_trailing_seps(norm_dir);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    PROCESSENTRY32W pe;
    memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    bool active = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            HANDLE hproc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (hproc) {
                wchar_t wimg[DW_PATH_MAX];
                DWORD sz = (DWORD)(sizeof(wimg) / sizeof(wimg[0]));
                if (QueryFullProcessImageNameW(hproc, 0, wimg, &sz)) {
                    char img_utf8[DW_PATH_MAX];
                    int len = WideCharToMultiByte(CP_UTF8, 0, wimg, -1,
                                                  img_utf8, (int)sizeof(img_utf8), NULL, NULL);
                    if (len > 0 && dw_path_is_prefix_or_eq(img_utf8, norm_dir)) {
                        active = true;
                    }
                }
                CloseHandle(hproc);
                if (active) {
                    break;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return active;
#else
    (void)dir_path;
    return false;
#endif
}

/* ============================================================================
 * Hardware And Monotonic Clock Utilities
 * ============================================================================
 */

#if !defined(_WIN32)
typedef struct DwParallelJob {
    void (*fn)(void *ctx, uint32_t i, uint32_t worker);
    void *ctx;
    uint32_t count;
    _Atomic uint32_t next;
    _Atomic uint32_t next_worker;
} DwParallelJob;

static void *dw_parallel_main(void *arg) {
    DwParallelJob *job = (DwParallelJob *)arg;
    const uint32_t worker = atomic_fetch_add_explicit(&job->next_worker, 1u, memory_order_relaxed);
    for (;;) {
        const uint32_t i = atomic_fetch_add_explicit(&job->next, 1u, memory_order_relaxed);
        if (i >= job->count) {
            return NULL;
        }
        job->fn(job->ctx, i, worker);
    }
}
#endif

void dw_platform_parallel_for(uint32_t count, void (*fn)(void *ctx, uint32_t i, uint32_t worker), void *ctx) {
#if !defined(_WIN32)
    DwParallelJob job;
    job.fn = fn;
    job.ctx = ctx;
    job.count = count;
    atomic_init(&job.next, 0u);
    atomic_init(&job.next_worker, 0u);
    uint32_t want = dw_platform_cpu_count();
    want = (want > DW_PARALLEL_MAX) ? DW_PARALLEL_MAX : want;
    want = (want > count) ? count : want;
    pthread_t helpers[DW_PARALLEL_MAX];
    uint32_t started = 0u;
    while (started + 1u < want && pthread_create(&helpers[started], NULL, dw_parallel_main, &job) == 0) {
        started++;
    }
    (void)dw_parallel_main(&job);
    for (uint32_t i = 0u; i < started; i++) {
        (void)pthread_join(helpers[i], NULL);
    }
#else
    for (uint32_t i = 0u; i < count; i++) {
        fn(ctx, i, 0u);
    }
#endif
}

uint32_t dw_platform_cpu_count(void) {
#if defined(__APPLE__)
    int count = 0;
    size_t sz = sizeof(count);
    if (sysctlbyname("hw.logicalcpu", &count, &sz, NULL, 0) == 0 && count > 0) {
        return (uint32_t)count;
    }
    sz = sizeof(count);
    if (sysctlbyname("hw.perflevel0.logicalcpu", &count, &sz, NULL, 0) == 0 && count > 0) {
        return (uint32_t)count;
    }
    sz = sizeof(count);
    if (sysctlbyname("hw.ncpu", &count, &sz, NULL, 0) == 0 && count > 0) {
        return (uint32_t)count;
    }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1u;
#elif defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (si.dwNumberOfProcessors > 0u) ? (uint32_t)si.dwNumberOfProcessors : 1u;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1u;
#endif
}

double dw_platform_monotonic_seconds(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq;
    LARGE_INTEGER now;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0 ||
        !QueryPerformanceCounter(&now)) {
        return 0.0;
    }
    return (double)now.QuadPart / (double)freq.QuadPart;
#else
    struct timespec ts;
    memset(&ts, 0, sizeof(ts));
#if defined(__APPLE__) && defined(CLOCK_UPTIME_RAW)
    if (clock_gettime(CLOCK_UPTIME_RAW, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
#endif
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return 0.0;
#endif
}

/* Sanitizer builds use the heap, so reads past the end of a buffer are still caught. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define DW_PAGES_FROM_HEAP 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define DW_PAGES_FROM_HEAP 1
#endif
#endif

void *dw_platform_alloc_pages(size_t bytes) {
    if (bytes == 0u) {
        return NULL;
    }
#if defined(DW_PAGES_FROM_HEAP)
    return calloc(1u, bytes);
#elif defined(_WIN32)
    return VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    void *pages = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return (pages != MAP_FAILED) ? pages : NULL;
#endif
}

void dw_platform_free_pages(void *pages, size_t bytes) {
    if (pages == NULL) {
        return;
    }
#if defined(DW_PAGES_FROM_HEAP)
    (void)bytes;
    free(pages);
#elif defined(_WIN32)
    (void)bytes;
    (void)VirtualFree(pages, 0u, MEM_RELEASE);
#else
    (void)munmap(pages, bytes);
#endif
}

void dw_platform_release_free_memory(void) {
#if defined(__APPLE__)
    (void)malloc_zone_pressure_relief(NULL, 0u);
#elif defined(_WIN32)
    (void)_heapmin();
#elif defined(__GLIBC__)
    (void)malloc_trim(0u);
#endif
}
