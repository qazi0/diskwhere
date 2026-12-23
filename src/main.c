#include "dw_export.h"
#include "dw_platform.h"
#include "dw_types.h"

#ifndef DISKWHERE_HAS_GUI
#if defined(DISKWHERE_BUILD_GUI) && DISKWHERE_BUILD_GUI
#define DISKWHERE_HAS_GUI 1
#else
#define DISKWHERE_HAS_GUI 0
#endif
#endif

#if DISKWHERE_HAS_GUI
#include "dw_ui.h"
#endif

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if DISKWHERE_HAS_GUI
static int dw_main_strcasecmp(const char *a, const char *b) {
    if (a == NULL && b == NULL) {
        return 0;
    }
    if (a == NULL) {
        return -1;
    }
    if (b == NULL) {
        return 1;
    }
    while (*a != '\0' && *b != '\0') {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

static bool dw_main_parse_i32_range(const char *s, int32_t min_v, int32_t max_v, int32_t *out_val) {
    if (s == NULL || out_val == NULL || s[0] == '\0') {
        return false;
    }
    if (s[0] == '+' || s[0] == '-' || isspace((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') {
        return false;
    }
    if (v < (long long)min_v || v > (long long)max_v) {
        return false;
    }
    *out_val = (int32_t)v;
    return true;
}

static bool dw_main_parse_view(const char *s, DwViewMode *out_view) {
    if (s == NULL || out_view == NULL) {
        return false;
    }
    if (dw_main_strcasecmp(s, "treemap") == 0 || dw_main_strcasecmp(s, "cushion") == 0) {
        *out_view = DW_VIEW_TREEMAP;
        return true;
    }
    if (dw_main_strcasecmp(s, "rings") == 0) {
        *out_view = DW_VIEW_RINGS;
        return true;
    }
    if (dw_main_strcasecmp(s, "layers") == 0 ||
        dw_main_strcasecmp(s, "layer") == 0 ||
        dw_main_strcasecmp(s, "platters") == 0 ||
        dw_main_strcasecmp(s, "3d") == 0) {
        *out_view = DW_VIEW_PLATTERS;
        return true;
    }
    if (dw_main_strcasecmp(s, "list") == 0) {
        *out_view = DW_VIEW_LIST;
        return true;
    }
    return false;
}

static bool dw_main_parse_lens(const char *s, DwColorLens *out_lens) {
    if (s == NULL || out_lens == NULL) {
        return false;
    }
    if (dw_main_strcasecmp(s, "cleanup") == 0 || dw_main_strcasecmp(s, "safety") == 0) {
        *out_lens = DW_LENS_SAFETY;
        return true;
    }
    if (dw_main_strcasecmp(s, "recent") == 0 ||
        dw_main_strcasecmp(s, "time") == 0 ||
        dw_main_strcasecmp(s, "growth") == 0) {
        *out_lens = DW_LENS_TIME;
        return true;
    }
    if (dw_main_strcasecmp(s, "apfs") == 0 || dw_main_strcasecmp(s, "storage") == 0) {
        *out_lens = DW_LENS_APFS;
        return true;
    }
    if (dw_main_strcasecmp(s, "kinds") == 0 ||
        dw_main_strcasecmp(s, "kind") == 0 ||
        dw_main_strcasecmp(s, "type") == 0) {
        *out_lens = DW_LENS_TYPE;
        return true;
    }
    return false;
}

static bool dw_main_parse_age(const char *s, DwAgeWindow *out_age) {
    if (s == NULL || out_age == NULL) {
        return false;
    }
    if (dw_main_strcasecmp(s, "all") == 0) {
        *out_age = DW_AGE_ALL;
        return true;
    }
    if (dw_main_strcasecmp(s, "24h") == 0 || dw_main_strcasecmp(s, "1d") == 0) {
        *out_age = DW_AGE_24H;
        return true;
    }
    if (dw_main_strcasecmp(s, "7d") == 0 || dw_main_strcasecmp(s, "1w") == 0) {
        *out_age = DW_AGE_7D;
        return true;
    }
    if (dw_main_strcasecmp(s, "30d") == 0 || dw_main_strcasecmp(s, "1m") == 0) {
        *out_age = DW_AGE_30D;
        return true;
    }
    if (dw_main_strcasecmp(s, "90d") == 0 || dw_main_strcasecmp(s, "3m") == 0) {
        *out_age = DW_AGE_90D;
        return true;
    }
    return false;
}
#endif

static bool dw_is_macos_psn_arg(const char *arg) {
    return arg != NULL && strncmp(arg, "-psn_", 5u) == 0;
}

static bool dw_is_cli_subcommand(const char *arg) {
    if (arg == NULL) {
        return false;
    }
    return strcmp(arg, "scan") == 0 ||
           strcmp(arg, "culprits") == 0 ||
           strcmp(arg, "worktrees") == 0 ||
           strcmp(arg, "snapshots") == 0 ||
           strcmp(arg, "diff") == 0 ||
           strcmp(arg, "export-ncdu") == 0 ||
           strcmp(arg, "import-ncdu") == 0;
}

static bool dw_is_cli_only_flag(const char *arg) {
    if (arg == NULL) {
        return false;
    }
    return strcmp(arg, "--cli") == 0 ||
           strcmp(arg, "--json") == 0 ||
           strcmp(arg, "--export-ncdu") == 0 ||
           strcmp(arg, "--worktrees") == 0 ||
           strcmp(arg, "--culprits") == 0 ||
           strcmp(arg, "--growth") == 0 ||
           strcmp(arg, "--diff") == 0 ||
           strcmp(arg, "--window") == 0 ||
           strcmp(arg, "--save-snapshot") == 0 ||
           strcmp(arg, "--bench") == 0 ||
           strcmp(arg, "--top") == 0 ||
           strcmp(arg, "--min-mb") == 0 ||
           strcmp(arg, "--prune-safe") == 0 ||
           strcmp(arg, "--dry-run") == 0 ||
           strcmp(arg, "--max-depth") == 0 ||
           strcmp(arg, "--cross-fs") == 0 ||
           strcmp(arg, "--color") == 0 ||
           strcmp(arg, "--no-color") == 0 ||
           strcmp(arg, "-o") == 0 ||
           strcmp(arg, "--output") == 0 ||
           strcmp(arg, "-h") == 0 ||
           strcmp(arg, "--help") == 0 ||
           strcmp(arg, "-v") == 0 ||
           strcmp(arg, "--version") == 0;
}

int main(int argc, char **argv) {
    int first_arg = 1;
    while (first_arg < argc && dw_is_macos_psn_arg(argv[first_arg])) {
        first_arg++;
    }
    if (first_arg < argc && dw_is_cli_subcommand(argv[first_arg])) {
        return dw_cli_run(argc, argv);
    }

    bool force_cli = false;
    bool requested_gui_only = false;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (dw_is_macos_psn_arg(arg)) {
            continue;
        }
        if (strcmp(arg, "--") == 0) {
            break;
        }
        if (dw_is_cli_only_flag(arg)) {
            force_cli = true;
            break;
        }
        if (strcmp(arg, "--screenshot") == 0 ||
            strcmp(arg, "--view") == 0 ||
            strcmp(arg, "--lens") == 0 ||
            strcmp(arg, "--tab") == 0 ||
            strcmp(arg, "--width") == 0 ||
            strcmp(arg, "--height") == 0) {
            requested_gui_only = true;
        }
    }

    if (force_cli) {
        return dw_cli_run(argc, argv);
    }

#if DISKWHERE_HAS_GUI
    (void)requested_gui_only;
    DwUiConfig cfg = dw_ui_config_default();
    bool no_snapshot_explicit = false;
    bool no_cache_seen = false;
    bool full_scan_seen = false;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (dw_is_macos_psn_arg(arg)) {
            continue;
        }
        if (strcmp(arg, "--screenshot") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --screenshot requires an output file path\n");
                return 2;
            }
            cfg.screenshot_path = argv[++i];
            if (!no_snapshot_explicit) {
                cfg.auto_save_snapshot = false;
            }
            continue;
        }
        if (strcmp(arg, "--import-ncdu") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --import-ncdu requires an input file path\n");
                return 2;
            }
            cfg.import_ncdu_path = argv[++i];
            continue;
        }
        if (strcmp(arg, "--snapshot-db") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --snapshot-db requires a file path\n");
                return 2;
            }
            cfg.snapshot_db_path = argv[++i];
            continue;
        }
        if (strcmp(arg, "--view") == 0) {
            if (i + 1 >= argc || !dw_main_parse_view(argv[i + 1], &cfg.initial_view)) {
                fprintf(stderr,
                        "Error: --view requires one of treemap|rings|layers|platters|3d|list\n");
                return 2;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--lens") == 0) {
            if (i + 1 >= argc || !dw_main_parse_lens(argv[i + 1], &cfg.initial_lens)) {
                fprintf(stderr,
                        "Error: --lens requires one of cleanup|recent|kinds|safety|time|apfs|type\n");
                return 2;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--age") == 0) {
            if (i + 1 >= argc || !dw_main_parse_age(argv[i + 1], &cfg.initial_age_window)) {
                fprintf(stderr,
                        "Error: --age requires one of all|24h|7d|30d|90d\n");
                return 2;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--tab") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --tab requires one of wins|culprits|recent|worktrees\n");
                return 2;
            }
            i++;
            if (dw_main_strcasecmp(argv[i], "wins") == 0 ||
                dw_main_strcasecmp(argv[i], "quick-wins") == 0 ||
                dw_main_strcasecmp(argv[i], "culprits") == 0) {
                cfg.initial_tab = DW_UI_TAB_QUICK_WINS;
                cfg.start_worktrees_tab = false;
            } else if (dw_main_strcasecmp(argv[i], "recent") == 0) {
                cfg.initial_tab = DW_UI_TAB_RECENT;
                cfg.start_worktrees_tab = false;
            } else if (dw_main_strcasecmp(argv[i], "worktrees") == 0) {
                cfg.initial_tab = DW_UI_TAB_WORKTREES;
                cfg.start_worktrees_tab = true;
            } else {
                fprintf(stderr,
                        "Error: Invalid --tab '%s' (expected wins|culprits|recent|worktrees)\n",
                        argv[i]);
                return 2;
            }
            cfg.open_inspector = true;
            continue;
        }
        if (strcmp(arg, "--width") == 0) {
            if (i + 1 >= argc ||
                !dw_main_parse_i32_range(argv[i + 1], 320, 8192, &cfg.window_width)) {
                fprintf(stderr, "Error: --width requires an integer between 320 and 8192\n");
                return 2;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--height") == 0) {
            if (i + 1 >= argc ||
                !dw_main_parse_i32_range(argv[i + 1], 240, 8192, &cfg.window_height)) {
                fprintf(stderr, "Error: --height requires an integer between 240 and 8192\n");
                return 2;
            }
            i++;
            continue;
        }
        if (strcmp(arg, "--threads") == 0) {
            int32_t parsed_threads = 0;
            if (i + 1 >= argc || !dw_main_parse_i32_range(argv[i + 1], 0, 64, &parsed_threads)) {
                fprintf(stderr, "Error: --threads requires an integer between 0 and 64\n");
                return 2;
            }
            cfg.thread_count = (uint32_t)parsed_threads;
            i++;
            continue;
        }
        if (strcmp(arg, "--no-snapshot") == 0) {
            cfg.auto_save_snapshot = false;
            no_snapshot_explicit = true;
            continue;
        }
        if (strcmp(arg, "--no-cache") == 0) {
            no_cache_seen = true;
            cfg.use_cache = false;
            cfg.save_cache = false;
            continue;
        }
        if (strcmp(arg, "--full-scan") == 0) {
            full_scan_seen = true;
            cfg.use_cache = false;
            cfg.save_cache = true;
            continue;
        }
        if (strcmp(arg, "--cache-dir") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --cache-dir requires a directory path\n");
                return 2;
            }
            cfg.cache_dir = argv[++i];
            continue;
        }
        if (strcmp(arg, "--") == 0) {
            if (i + 1 < argc && cfg.initial_path == NULL) {
                cfg.initial_path = argv[i + 1];
            }
            break;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "Error: Unknown option '%s' (run with --help for usage)\n", arg);
            return 2;
        }
        if (cfg.initial_path == NULL) {
            cfg.initial_path = arg;
        } else {
            fprintf(stderr, "Error: Unexpected extra positional argument '%s'\n", arg);
            return 2;
        }
    }

    if (no_cache_seen && full_scan_seen) {
        fprintf(stderr, "Error: --no-cache and --full-scan cannot be combined\n");
        return 2;
    }

    char default_scan_path[DW_PATH_MAX];
    default_scan_path[0] = '\0';
    if (cfg.initial_path == NULL &&
        cfg.import_ncdu_path == NULL &&
        cfg.screenshot_path != NULL) {
        if (dw_platform_default_scan_path(default_scan_path, sizeof(default_scan_path)) == DW_OK &&
            default_scan_path[0] != '\0' &&
            strcmp(default_scan_path, "/") != 0) {
            cfg.initial_path = default_scan_path;
        }
    }

    return dw_ui_run(&cfg);
#else
    if (requested_gui_only) {
        fprintf(stderr,
                "Error: GUI options (--screenshot, --view, --lens, --tab, --width, --height) "
                "require a GUI build (DISKWHERE_BUILD_GUI=ON).\n");
        return 2;
    }
    return dw_cli_run(argc, argv);
#endif
}
