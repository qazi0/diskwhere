#ifndef DW_UI_H
#define DW_UI_H

#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * SDL3 + FreeType2 Graphical Interface Entry Point
 * ============================================================================
 *
 * This header intentionally does NOT include <SDL3/SDL.h> or FreeType headers
 * so main.c and core callers remain decoupled from GUI libraries.
 *
 * Supports two execution modes:
 * 1. Interactive desktop window (screenshot_path == NULL):
 *      Hardware-accelerated SDL_RenderGeometry cushion treemap + Retina HiDPI
 *      FreeType2 text rendering, live progressive scan overlay, Culprits and
 *      Worktrees Inspector, keyboard shortcuts, and guarded Trash/Prune actions.
 * 2. Automated visual verification mode (screenshot_path != NULL):
 *      Triggered via CLI "--screenshot <out.bmp> [--view treemap|rings|layers|list]
 *      [--lens cleanup|recent|kinds|safety|time|apfs|type]
 *      [--age all|24h|7d|30d|90d] [--tab wins|culprits|recent|worktrees] [path]".
 *      Scans and classifies the target synchronously, renders a complete frame
 *      at window_width x window_height, writes the image to screenshot_path,
 *      and exits cleanly with status 0.
 */

/* Primary left-canvas visualization mode. */
typedef enum DwViewMode {
    DW_VIEW_TREEMAP = 0,
    DW_VIEW_RINGS   = 1,
    DW_VIEW_LIST    = 2,
    DW_VIEW_PLATTERS = 3
} DwViewMode;

/* Inspector tab indices for DwUiConfig.initial_tab. */
#define DW_UI_TAB_QUICK_WINS 0 /* Quick Wins (Culprits) */
#define DW_UI_TAB_RECENT     1 /* Recent */
#define DW_UI_TAB_WORKTREES  2 /* Worktrees */

typedef struct DwUiConfig {
    const char *initial_path;               /* NULL -> launch screen that asks what to scan */
    const char *import_ncdu_path;           /* Optional ncdu JSON file to visualize directly */
    const char *snapshot_db_path;           /* NULL -> default app data snapshot DB */
    const char *cache_dir;                  /* NULL -> default app data cache directory */
    const char *screenshot_path;            /* Non-NULL enables single-frame image capture mode */
    DwViewMode initial_view;                /* Default: DW_VIEW_TREEMAP */
    DwColorLens initial_lens;               /* Default: DW_LENS_TYPE (Kinds) */
    DwAgeWindow initial_age_window;         /* Default: DW_AGE_ALL */
    int32_t initial_tab;                    /* 0 = Quick Wins (Culprits), 1 = Recent, 2 = Worktrees */
    uint32_t thread_count;                  /* 0 selects the scanner default */
    int32_t window_width;                   /* Default: 1440 */
    int32_t window_height;                  /* Default: 900 */
    bool start_worktrees_tab;               /* Legacy alias: if true and initial_tab == 0, opens Worktrees (2) */
    bool open_inspector;                    /* Start with the inspector open on initial_tab (--tab) */
    bool auto_save_snapshot;                /* Default: true in interactive mode, false in screenshot mode */
    bool use_cache;                         /* Default: true in interactive mode, false in screenshot mode */
    bool save_cache;                        /* Default: true in interactive mode, false in screenshot mode */
} DwUiConfig;

DwUiConfig dw_ui_config_default(void);

/* Launch the DiskWhere GUI (returns 0 on clean exit, non-zero on failure). */
int dw_ui_run(const DwUiConfig *config);

#ifdef __cplusplus
}
#endif

#endif /* DW_UI_H */
