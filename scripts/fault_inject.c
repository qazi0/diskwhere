/*
 * Fault injection for scripts/ci_faults.py (macOS, DYLD_INSERT_LIBRARIES).
 * DW_FAULT picks one fault and DW_FAULT_NAME the file or folder it applies to.
 * Every fault fires once, on the first open of that name.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define INTERPOSE(fake, real)                                                              \
    __attribute__((used)) static const struct { const void *f; const void *r; }            \
        interpose_##real __attribute__((section("__DATA,__interpose"))) = {                \
            (const void *)(uintptr_t)&fake, (const void *)(uintptr_t)&real }

static _Atomic int fired;

/* What a process inherits from a parent that handles SIGURG, such as any Go program. */
__attribute__((constructor)) static void leave_signal_flags(void) {
    struct sigaction inherited;
    memset(&inherited, 0, sizeof(inherited));
    inherited.sa_handler = SIG_DFL;
    inherited.sa_flags = SA_SIGINFO | SA_RESTART;
    (void)sigaction(SIGURG, &inherited, NULL);
}

/* Returns true when the call must fail with errno already set. */
static int inject(int dirfd, const char *path, int flags) {
    const char *fault = getenv("DW_FAULT");
    const char *want = getenv("DW_FAULT_NAME");
    if (fault == NULL || want == NULL || path == NULL) {
        return 0;
    }
    const char *slash = strrchr(path, '/');
    if (strcmp(slash != NULL ? slash + 1 : path, want) != 0 || atomic_exchange(&fired, 1) != 0) {
        return 0;
    }
    if (strcmp(fault, "interrupt") == 0) {
        errno = EINTR;
        return 1;
    }
    if (strcmp(fault, "io") == 0) {
        errno = EIO;
        return 1;
    }
    if (strcmp(fault, "stall") == 0) {
        /* A lost sandboxd reply: open() sleeps for 5 s unless a signal wakes it. */
        struct timespec t = { 5, 0 };
        (void)nanosleep(&t, NULL);
        errno = EINTR;
        return 1;
    }
    /* The folder changes between its parent's listing and this open. */
    const char *aside = getenv("DW_FAULT_ASIDE");
    if ((flags & O_DIRECTORY) != 0 && aside != NULL && renameat(dirfd, path, AT_FDCWD, aside) == 0) {
        if (strcmp(fault, "file") == 0) {
            int fd = openat(dirfd, path, O_CREAT | O_EXCL | O_WRONLY, 0600);
            static const char bytes[12288] = { 1 };
            if (fd < 0 || write(fd, bytes, sizeof(bytes)) != (ssize_t)sizeof(bytes)) {
                abort();
            }
            (void)close(fd);
        } else if (strcmp(fault, "link") == 0 && symlinkat(aside, dirfd, path) != 0) {
            abort();
        }
    }
    return 0;
}

static int mode_arg(int flags, va_list ap) {
    return (flags & O_CREAT) != 0 ? va_arg(ap, int) : 0;
}

static int fake_openat(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = mode_arg(flags, ap);
    va_end(ap);
    return inject(dirfd, path, flags) ? -1 : openat(dirfd, path, flags, mode);
}

static int fake_open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = mode_arg(flags, ap);
    va_end(ap);
    return inject(AT_FDCWD, path, flags) ? -1 : open(path, flags, mode);
}

INTERPOSE(fake_openat, openat);
INTERPOSE(fake_open, open);
