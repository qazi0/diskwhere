/*
 * In-process timings for the work after a scan: rollup, classification and
 * treemap rendering. Prints one JSON object per run, plus digests that do not
 * depend on node order, so two builds can be checked for identical results.
 *
 *   cc -std=c17 -O3 -Iinclude scripts/bench_core.c build/libdiskwhere_core.a \
 *      -lsqlite3 -lcompression -framework CoreFoundation -framework CoreServices \
 *      -framework Foundation -framework AppKit -lobjc -o /tmp/bench_core
 *   /tmp/bench_core PATH LABEL [REPEATS] [THREADS]
 *
 * Which file of a clone group carries the bytes depends on thread timing, and a
 * few rules depend on size. Pass THREADS=1 to compare digest_class across builds.
 */
#include "dw_arena.h"
#include "dw_classifier.h"
#include "dw_cushion.h"
#include "dw_platform.h"
#include "dw_scanner.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_REPEATS 32

static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *v, int n) {
    qsort(v, (size_t)n, sizeof(*v), cmp_double);
    return (n % 2) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

static void print_json_string(const char *value) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)value; *p; ++p) {
        if (*p == '"' || *p == '\\') {
            putchar('\\');
            putchar(*p);
        } else if (*p < 0x20u) {
            printf("\\u%04x", (unsigned)*p);
        } else {
            putchar(*p);
        }
    }
    putchar('"');
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s PATH LABEL [REPEATS] [THREADS]\n", argv[0]);
        return 2;
    }
    int repeats = (argc > 3) ? atoi(argv[3]) : 5;
    if (repeats < 1 || repeats > MAX_REPEATS) {
        repeats = 5;
    }

    DwTree tree;
    DwScanOptions sopts = dw_scan_options_default();
    sopts.use_cache = false;
    sopts.save_cache = false;
    if (argc > 4) {
        sopts.thread_count = (uint32_t)strtoul(argv[4], NULL, 10);
    }
    DwScanProgressSnapshot prog;
    if (dw_tree_init(&tree, argv[1]) != DW_OK ||
        dw_scan_sync(argv[1], &tree, &sopts, &prog) != DW_OK) {
        fprintf(stderr, "scan failed\n");
        return 1;
    }

    double t_roll[MAX_REPEATS], t_class[MAX_REPEATS], t_cush[MAX_REPEATS];
    DwCulpritList culprits;
    dw_culprit_list_init(&culprits);
    DwClassifyOptions copts = dw_classify_options_default();
    copts.check_running_processes = false; /* Process and git checks time other programs */
    copts.verify_git_untracked = false;
    DwCushionBuffer buf;
    dw_cushion_buffer_init(&buf);
    DwCushionOptions vopts = dw_cushion_options_default();
    vopts.width = 1784u;
    vopts.height = 1576u;
    vopts.lens = DW_LENS_TYPE;

    for (int i = 0; i < repeats; ++i) {
        double t0 = dw_platform_monotonic_seconds();
        if (dw_tree_rollup(&tree) != DW_OK) return 1;
        double t1 = dw_platform_monotonic_seconds();
        if (dw_classify_tree(&tree, &copts, &culprits) != DW_OK) return 1;
        double t2 = dw_platform_monotonic_seconds();
        if (dw_cushion_render(&tree, 0u, &vopts, &buf) != DW_OK) return 1;
        double t3 = dw_platform_monotonic_seconds();
        t_roll[i] = t1 - t0;
        t_class[i] = t2 - t1;
        t_cush[i] = t3 - t2;
    }

    uint64_t *path_hash = malloc((size_t)tree.count * sizeof(*path_hash));
    if (path_hash == NULL) return 1;
    uint64_t d_meta = 0u, d_class = 0u, d_rollup = 0u;
    uint32_t sparse = 0u, partial = 0u, purgeable = 0u;
    const uint32_t stable = ~(uint32_t)(DW_FLAG_CLONE_SHARED | DW_FLAG_HARDLINK_DUP);
    for (DwNodeId id = 0u; id < tree.count; ++id) {
        uint64_t h = (id == 0u) ? 1u : path_hash[dw_tree_parent(&tree, id)];
        const char *name = dw_tree_node_name(&tree, id);
        for (size_t k = 0u; id != 0u && name[k] != '\0'; ++k) {
            h = (h ^ (unsigned char)name[k]) * 1099511628211ULL;
        }
        h = mix(h + 0x2fu);
        path_hash[id] = h;
        d_meta += mix(h ^ mix(dw_tree_own_logical(&tree, id)) ^ mix((dw_tree_is_dir(&tree, id) ? 0u : dw_tree_subtree_private(&tree, id)) + 7u) ^
                      mix((dw_tree_flags(&tree, id) & stable) + 13u));
        d_class += mix(h ^ mix(((uint64_t)dw_tree_safety_tier(&tree, id) << 40) | ((uint64_t)dw_tree_culprit_cat(&tree, id) << 32) |
                               ((uint64_t)dw_tree_dominant_type(&tree, id) << 16) | dw_tree_rule_id(&tree, id)));
        d_rollup += mix(h ^ mix(dw_tree_subtree_logical(&tree, id)) ^ mix(dw_tree_subtree_private(&tree, id) + 3u) ^
                        mix(((uint64_t)dw_tree_subtree_file_count(&tree, id) << 32) | dw_tree_subtree_dir_count(&tree, id)));
        sparse += (dw_tree_flags(&tree, id) & DW_FLAG_SPARSE) != 0u;
        partial += (dw_tree_flags(&tree, id) & DW_FLAG_CLONE_PARTIAL) != 0u;
        purgeable += (dw_tree_flags(&tree, id) & DW_FLAG_PURGEABLE) != 0u;
    }
    fputs("{\"label\":", stdout);
    print_json_string(argv[2]);
    fputs(",\"path\":", stdout);
    print_json_string(argv[1]);
    printf(",\"repeats\":%d,\"nodes\":%u,\"rollup_s\":%.6f,"
           "\"classify_s\":%.6f,\"cushion_s\":%.6f,\"alloc_bytes\":%llu,\"private_bytes\":%llu,"
           "\"culprits\":%u,\"digest_meta\":\"%016llx\",\"digest_class\":\"%016llx\","
           "\"digest_rollup\":\"%016llx\",\"sparse\":%u,\"clone_partial\":%u,\"purgeable\":%u}\n",
           repeats, tree.count, median(t_roll, repeats), median(t_class, repeats),
           median(t_cush, repeats), (unsigned long long)dw_tree_subtree_alloc(&tree, 0),
           (unsigned long long)dw_tree_subtree_private(&tree, 0), culprits.count, (unsigned long long)d_meta,
           (unsigned long long)d_class, (unsigned long long)d_rollup, sparse, partial, purgeable);
    free(path_hash);
    dw_cushion_buffer_destroy(&buf);
    dw_culprit_list_destroy(&culprits);
    dw_tree_destroy(&tree);
    return 0;
}
