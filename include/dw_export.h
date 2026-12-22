#ifndef DW_EXPORT_H
#define DW_EXPORT_H

#include "dw_arena.h"
#include "dw_classifier.h"
#include "dw_types.h"
#include "dw_worktree.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * ncdu JSON Interop, DiskWhere JSON Export, and Headless CLI Dispatcher
 * ============================================================================
 */

/*
 * Export tree in standard ncdu 1.x JSON format:
 *   [1, 0, {"progname":"diskwhere","progver":"...","timestamp":...}, [root, ...]]
 * Writes to stdout if out_path is NULL or "-".
 */
DwError dw_export_ncdu_json(const DwTree *tree, const char *out_path);

/*
 * Import an ncdu 1.x JSON file into out_tree (resets out_tree and runs
 * dw_tree_rollup() on completion). Imported trees are read-only for cleanup.
 */
DwError dw_import_ncdu_json(const char *in_path, DwTree *out_tree);

/*
 * Export full DiskWhere JSON report including volume stats, top entries, ranked
 * culprits (optional), and git worktrees (optional).
 * Writes to stdout if out_path is NULL or "-".
 */
DwError dw_export_diskwhere_json(const DwTree *tree,
                              const DwCulpritList *culprits,
                              const DwWorktreeList *worktrees,
                              const char *out_path);

/*
 * Render a concise human-readable terminal report to stdout.
 * culprits and worktrees may be NULL.
 */
DwError dw_export_cli_report(const DwTree *tree,
                             const DwCulpritList *culprits,
                             const DwWorktreeList *worktrees,
                             uint32_t top_n,
                             bool use_color);

/*
 * Execute headless CLI subcommands:
 *   diskwhere scan [path] [--json] [--top N] [--save-snapshot] [--diff 24h|7d|30d]
 *   diskwhere culprits [path] [--json] [--min-mb N]
 *   diskwhere worktrees [path] [--json] [--prune-safe] [--dry-run]
 *   diskwhere snapshots list [path]
 *   diskwhere diff [path] [--window 24h|7d|30d|90d] [--json]
 *   diskwhere export-ncdu <path> -o <file.json>
 *   diskwhere import-ncdu <file.json> [--top N] [--json]
 * Returns process exit code (0 on success, non-zero on error).
 */
int dw_cli_run(int argc, char **argv);

#ifdef __cplusplus
}
#endif

#endif /* DW_EXPORT_H */
