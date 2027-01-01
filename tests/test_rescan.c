/*
 * Changes a folder at random and checks after every round that an incremental rescan gives
 * the same tree as a fresh scan (macOS).
 *
 *   test_rescan [seeds] [rounds] [first seed]
 */
#include "dw_arena.h"
#include "dw_platform.h"
#include "dw_scanner.h"

#include <stdio.h>

#if !defined(__APPLE__)
int main(void) {
    puts("test_rescan: skipped, there are no incremental rescans here");
    return 0;
}
#else

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_PATHS 20000

static uint64_t g_rng;
static char g_work[512];
static char g_root[600];
static char g_outside[600];
static char g_cache[600];
static char *g_files[MAX_PATHS];
static char *g_dirs[MAX_PATHS];
static int g_file_count;
static int g_dir_count;
static int g_serial;
static bool g_partners_allowed;
static bool g_private_unknown; /* A link made outside is reported nowhere in the folder */
static char g_log[200000];
static size_t g_log_len;

static uint32_t rnd(uint32_t n) {
    g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return (uint32_t)((g_rng >> 33) % n);
}

static void note(const char *what, const char *a, const char *b) {
    const size_t skip = strlen(g_work);
    const int n = snprintf(g_log + g_log_len, sizeof(g_log) - g_log_len, "    %s %s %s\n", what,
                           (a != NULL) ? a + skip : "", (b != NULL) ? b + skip : "");
    g_log_len += (n > 0 && (size_t)n < sizeof(g_log) - g_log_len) ? (size_t)n : 0u;
}

static int collect_one(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st;
    (void)ftw;
    if (type == FTW_D && g_dir_count < MAX_PATHS) {
        g_dirs[g_dir_count++] = strdup(path);
    } else if (type == FTW_F && g_file_count < MAX_PATHS) {
        g_files[g_file_count++] = strdup(path);
    }
    return 0;
}

static void collect(void) {
    while (g_file_count > 0) free(g_files[--g_file_count]);
    while (g_dir_count > 0) free(g_dirs[--g_dir_count]);
    (void)nftw(g_root, collect_one, 32, FTW_PHYS);
}

static int remove_one(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st; (void)type; (void)ftw;
    return remove(path);
}

static int unlock_one(const char *path, const struct stat *st, int type, struct FTW *ftw) {
    (void)st; (void)ftw;
    if (type == FTW_DNR) (void)chmod(path, 0755);
    return 0;
}

static void remove_tree(const char *path) {
    (void)nftw(path, unlock_one, 32, FTW_PHYS);
    (void)nftw(path, remove_one, 32, FTW_PHYS | FTW_DEPTH);
}

static void write_bytes(const char *path, int flags, off_t at, size_t len) {
    static unsigned char buf[65536];
    memset(buf, (int)(1u + rnd(250)), sizeof(buf));
    const int fd = open(path, O_WRONLY | flags, 0644);
    if (fd < 0) return;
    while (len > 0u) {
        const size_t n = (len < sizeof(buf)) ? len : sizeof(buf);
        if (pwrite(fd, buf, n, at) != (ssize_t)n) break;
        at += (off_t)n;
        len -= n;
    }
    (void)close(fd);
}

static size_t some_size(void) {
    static const size_t sizes[] = { 0u, 1u, 100u, 4096u, 5000u, 20000u, 70000u, 300000u };
    return sizes[rnd(8)];
}

static const char *any_dir(void) { return g_dirs[rnd((uint32_t)g_dir_count)]; }
static const char *any_file(void) { return (g_file_count > 0) ? g_files[rnd((uint32_t)g_file_count)] : NULL; }

static void fresh(char out[1200], const char *dir) {
    static const char *names[] = { "file", ".hidden", "node_modules", "target", "Cache", "x.js", "y.log", "CACHEDIR.TAG", ".git" };
    if (rnd(4) == 0u) {
        (void)snprintf(out, 1200, "%s/%s", dir, names[rnd(9)]); /* May exist already, which is useful too */
    } else {
        (void)snprintf(out, 1200, "%s/%s%d", dir, names[rnd(7)], g_serial++);
    }
}

static void change(void) {
    char to[1200];
    char out[1200];
    const char *f = any_file();
    const char *d = any_dir();
    fresh(to, any_dir());
    (void)snprintf(out, sizeof(out), "%s/o%d", g_outside, (int)rnd(40));
    uint32_t op = rnd(27);
    if (op == 19u || op == 20u) {
        op = g_partners_allowed ? op : 15u;
        g_private_unknown = g_private_unknown || g_partners_allowed;
    }
    if (f == NULL || op < 4u) {
        note("write", to, NULL);
        write_bytes(to, O_CREAT, 0, some_size());
        return;
    }
    switch (op) {
    case 4: note("append", f, NULL); write_bytes(f, O_APPEND, 0, 1u + some_size()); break;
    case 5: note("overwrite", f, NULL); write_bytes(f, 0, 0, 1u + some_size()); break;
    case 6: note("truncate", f, NULL); (void)truncate(f, (off_t)some_size()); break;
    case 7: case 8: note("unlink", f, NULL); (void)unlink(f); break;
    case 9: note("mkdir", to, NULL); (void)mkdir(to, 0755); break;
    case 10: if (strcmp(d, g_root) != 0) { note("rmtree", d, NULL); remove_tree(d); } break;
    case 11: note("rename file", f, to); (void)rename(f, to); break;
    case 12: if (strcmp(d, g_root) != 0) { note("rename dir", d, to); (void)rename(d, to); } break;
    case 13: case 14: note("link", f, to); (void)link(f, to); break;
    case 15: case 16: case 17: note("clone", f, to); (void)clonefile(f, to, 0); break;
    case 18: {
        note("change a clone", f, to);
        if (clonefile(f, to, 0) == 0) write_bytes(to, 0, 0, 4096u);
        break;
    }
    case 19: note("clone out", f, out); (void)unlink(out); (void)clonefile(f, out, 0); break;
    case 20: note("link out", f, out); (void)unlink(out); (void)link(f, out); break;
    case 21: note("unlink out", out, NULL); (void)unlink(out); break;
    case 22: note("append out", out, NULL); write_bytes(out, O_APPEND, 0, 30000u); break;
    case 23: note("clone in", out, to); (void)clonefile(out, to, 0); break;
    case 24: {
        struct stat st;
        note("hide", f, NULL);
        if (lstat(f, &st) == 0) (void)lchflags(f, st.st_flags ^ (unsigned)UF_HIDDEN);
        break;
    }
    case 25: {
        const struct timeval t[2] = { { 1000000000 + (time_t)rnd(1000000), 0 }, { 1000000000 + (time_t)rnd(1000000), 0 } };
        note("utimes", (rnd(2) != 0u) ? f : d, NULL);
        (void)utimes((rnd(2) != 0u) ? f : d, t);
        break;
    }
    default: {
        /* A folder becomes a file, a link, or unreadable */
        if (strcmp(d, g_root) == 0) break;
        struct stat st;
        if (rnd(2) != 0u) {
            note("lock or unlock", d, NULL);
            if (lstat(d, &st) == 0) (void)chmod(d, ((st.st_mode & 0700) != 0) ? 0000 : 0755);
            break;
        }
        char copy[1200];
        (void)snprintf(copy, sizeof(copy), "%s", d);
        note("replace dir", d, NULL);
        remove_tree(copy);
        if (rnd(2) != 0u) write_bytes(copy, O_CREAT, 0, 10000u); else (void)symlink("nowhere", copy);
        break;
    }
    }
}

/* ---- Comparing Trees ---- */

typedef struct Row {
    char *path;
    uint64_t logical;
    int64_t acquired;
    int64_t mtime;
    uint32_t flags;
    uint32_t type;
} Row;

#define SHARING (DW_FLAG_HARDLINK_DUP | DW_FLAG_CLONE_SHARED)

static int by_path(const void *a, const void *b) {
    return strcmp(((const Row *)a)->path, ((const Row *)b)->path);
}

static Row *rows_of(const DwTree *t) {
    Row *rows = calloc(t->count, sizeof(*rows));
    char path[DW_PATH_MAX];
    for (DwNodeId i = 0u; i < t->count; i++) {
        (void)dw_tree_build_path(t, i, path, sizeof(path), NULL);
        rows[i].path = strdup(path);
        rows[i].logical = dw_tree_own_logical(t, i);
        rows[i].acquired = dw_tree_acquired_time(t, i);
        rows[i].mtime = dw_tree_mtime(t, i);
        /* Which copy of a shared file counts is arbitrary, and with it where "partial" shows */
        rows[i].flags = dw_tree_flags(t, i) & ~(SHARING | DW_FLAG_CLONE_PARTIAL);
        rows[i].type = (dw_tree_node(t, i)->attrs & DW_ATTR_FTYPE_MASK) >> DW_ATTR_FTYPE_SHIFT;
    }
    qsort(rows, t->count, sizeof(*rows), by_path);
    return rows;
}

static void free_rows(Row *rows, uint32_t n) {
    for (uint32_t i = 0u; i < n; i++) free(rows[i].path);
    free(rows);
}

static bool same_trees(const DwTree *a, const DwTree *b, const DwScanProgressSnapshot *pa, const DwScanProgressSnapshot *pb) {
    bool ok = true;
    const DwDirStats *x = dw_tree_dir(a, 0u);
    const DwDirStats *y = dw_tree_dir(b, 0u);
#define SAME(what, l, r)                                                                                          \
    if ((l) != (r)) {                                                                                             \
        printf("  %s: rescan %llu, fresh %llu\n", what, (unsigned long long)(l), (unsigned long long)(r)); \
        ok = false;                                                                                               \
    }
    SAME("nodes", a->count, b->count)
    SAME("folders", a->dir_count, b->dir_count)
    /*
     * Files with one clone ID can differ in size once one is cut short. Which of them counts is
     * arbitrary, so add what the others would have taken.
     */
    SAME("physical before sharing",
         x->alloc + a->volume.clone_dedup_saved_bytes + a->volume.hardlink_dedup_saved_bytes,
         y->alloc + b->volume.clone_dedup_saved_bytes + b->volume.hardlink_dedup_saved_bytes)
    SAME("logical", x->logical, y->logical)
    if (!g_private_unknown) {
        SAME("private", x->private_bytes, y->private_bytes)
    }
    SAME("file count", x->file_count, y->file_count)
    SAME("clones", pa->clones_deduped, pb->clones_deduped)
    SAME("hard links", pa->hardlinks_deduped, pb->hardlinks_deduped)
    SAME("refused", pa->errors_eperm, pb->errors_eperm)
    SAME("saved by links", a->volume.hardlink_dedup_saved_bytes, b->volume.hardlink_dedup_saved_bytes)
    Row *ra = rows_of(a);
    Row *rb = rows_of(b);
    int shown = 0;
    for (uint32_t i = 0u, j = 0u; (i < a->count || j < b->count) && shown < 8;) {
        const int c = (i == a->count) ? 1 : (j == b->count) ? -1 : strcmp(ra[i].path, rb[j].path);
        if (c != 0) {
            printf("  only in the %s: %s\n", (c < 0) ? "rescan" : "fresh scan", (c < 0) ? ra[i].path : rb[j].path);
            shown++;
        } else if (ra[i].logical != rb[j].logical || ra[i].acquired != rb[j].acquired || ra[i].mtime != rb[j].mtime ||
                   ra[i].flags != rb[j].flags || ra[i].type != rb[j].type) {
            printf("  differs: %s\n    rescan logical %llu acquired %lld mtime %lld flags %x type %u\n"
                   "    fresh  logical %llu acquired %lld mtime %lld flags %x type %u\n",
                   ra[i].path, (unsigned long long)ra[i].logical, (long long)ra[i].acquired, (long long)ra[i].mtime,
                   ra[i].flags, ra[i].type, (unsigned long long)rb[j].logical, (long long)rb[j].acquired,
                   (long long)rb[j].mtime, rb[j].flags, rb[j].type);
            shown++;
        }
        i += (c <= 0) ? 1u : 0u;
        j += (c >= 0) ? 1u : 0u;
    }
    free_rows(ra, a->count);
    free_rows(rb, b->count);
    return ok && shown == 0;
}

static DwError scan(DwTree *t, bool cached, DwScanProgressSnapshot *p) {
    DwScanOptions o = dw_scan_options_default();
    o.use_cache = cached;
    o.save_cache = cached;
    o.cache_dir = g_cache;
    const DwError err = dw_tree_init(t, g_root);
    return (err == DW_OK) ? dw_scan_sync(g_root, t, &o, p) : err;
}

/* One seed. Returns how many rescans were incremental, or -1 on a difference. */
static int run_seed(uint64_t seed, int rounds) {
    g_rng = seed * 7919u + 1u;
    g_serial = 0;
    g_partners_allowed = seed % 2u == 0u;
    g_private_unknown = false;
    (void)mkdir(g_root, 0755);
    (void)mkdir(g_outside, 0755);
    (void)mkdir(g_cache, 0755);
    /* With thousands of folders, small changes do not rewrite the saved scan */
    const bool large = seed % 3u == 0u;
    for (int i = 0; large && i < 4000; i++) {
        char p[1200];
        (void)snprintf(p, sizeof(p), "%s/many%d", g_root, i % 40);
        (void)mkdir(p, 0755);
        (void)snprintf(p, sizeof(p), "%s/many%d/d%d", g_root, i % 40, i);
        (void)mkdir(p, 0755);
    }
    int incremental = 0;
    for (int round = 0; round < rounds; round++) {
        g_log_len = 0u;
        const int changes = (round == 0) ? 150 : large ? (int)rnd(4) : (int)rnd(25);
        for (int i = 0; i < changes; i++) {
            if (i % 5 == 0 || round > 0) collect();
            change();
        }
        sync();
        DwTree a;
        DwTree b;
        DwScanProgressSnapshot pa;
        DwScanProgressSnapshot pb;
        const DwError ea = scan(&a, true, &pa);
        const DwError eb = scan(&b, false, &pb);
        if (ea != DW_OK || eb != DW_OK) {
            printf("seed %llu round %d: rescan %s, fresh scan %s, after:\n%s", (unsigned long long)seed, round,
                   dw_error_string(ea), dw_error_string(eb), g_log);
            return -1;
        }
        incremental += pa.was_incremental ? 1 : 0;
        g_private_unknown = g_private_unknown && pa.was_incremental;
        const bool same = same_trees(&a, &b, &pa, &pb);
        dw_tree_destroy(&a);
        dw_tree_destroy(&b);
        if (!same) {
            printf("seed %llu round %d, %s, after:\n%s", (unsigned long long)seed, round,
                   pa.was_incremental ? "incremental" : "full", g_log);
            return -1;
        }
    }
    return incremental;
}

/* Enough replaced file names that the rescan cleans up its name store. */
static bool run_many_names(void) {
    (void)mkdir(g_root, 0755);
    (void)mkdir(g_cache, 0755);
    bool ok = true;
    for (int round = 0; round < 4 && ok; round++) {
        char dir[700];
        (void)snprintf(dir, sizeof(dir), "%s/batch", g_root);
        remove_tree(dir);
        (void)mkdir(dir, 0755);
        for (int i = 0; round > 0 && i < 30000; i++) {
            char path[1200];
            (void)snprintf(path, sizeof(path), "%s/%d-%d-%0200d", dir, round, i, i);
            (void)close(open(path, O_CREAT | O_WRONLY, 0644));
        }
        DwTree a;
        DwTree b;
        DwScanProgressSnapshot pa;
        DwScanProgressSnapshot pb;
        ok = scan(&a, true, &pa) == DW_OK && scan(&b, false, &pb) == DW_OK && same_trees(&a, &b, &pa, &pb) &&
             a.name_block_count <= b.name_block_count + 1u;
        if (!ok) {
            printf("many names, round %d: incremental %d, %u name blocks, %u in a fresh scan\n", round, pa.was_incremental,
                   a.name_block_count, b.name_block_count);
        }
        dw_tree_destroy(&a);
        dw_tree_destroy(&b);
    }
    remove_tree(g_root);
    remove_tree(g_cache);
    return ok;
}

int main(int argc, char **argv) {
    const int seeds = (argc > 1) ? atoi(argv[1]) : 12;
    const int rounds = (argc > 2) ? atoi(argv[2]) : 12;
    const int first = (argc > 3) ? atoi(argv[3]) : 1;
    (void)setenv("DW_CACHE_HISTORY_SECONDS", "10", 1);
    char tmp[] = "/tmp/dw-rescan-XXXXXX";
    if (mkdtemp(tmp) == NULL || realpath(tmp, g_work) == NULL) {
        return 1;
    }
    (void)snprintf(g_root, sizeof(g_root), "%s/root", g_work);
    (void)snprintf(g_outside, sizeof(g_outside), "%s/outside", g_work);
    (void)snprintf(g_cache, sizeof(g_cache), "%s/cache", g_work);
    int incremental = 0;
    int failed = 0;
    for (int s = first; s < first + seeds; s++) {
        const int n = run_seed((uint64_t)s, rounds);
        failed += (n < 0) ? 1 : 0;
        incremental += (n > 0) ? n : 0;
        remove_tree(g_root);
        remove_tree(g_outside);
        remove_tree(g_cache);
    }
    failed += run_many_names() ? 0 : 1;
    remove_tree(g_work);
    printf("test_rescan: %d seeds of %d rounds, %d rescans were incremental, %d failed\n", seeds, rounds, incremental, failed);
    return (failed > 0) ? 1 : 0;
}
#endif
