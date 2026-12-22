#ifndef DW_WORKTREE_H
#define DW_WORKTREE_H

#include "dw_arena.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Git Worktree Inspector and Guarded Cleanup Engine
 * ============================================================================
 *
 * Discovers git worktrees from both the scanned DwTree (via DW_FLAG_GIT_REPO
 * and DW_FLAG_GIT_WORKTREE) and known AI agent worktree roots
 * (~/.codex/worktrees, ~/.cursor/worktrees, <repo>/.claude/worktrees, .worktrees).
 *
 * All git invocations MUST use posix_spawn (via dw_platform_exec_capture) with
 * "-c core.useBuiltinFSMonitor=false" and NEVER invoke a shell via system().
 */

typedef enum DwWorktreeStatus {
    DW_WT_KEEP_ACTIVE    = 0, /* Main checkout, locked, active process, or recently edited */
    DW_WT_SAFE_REMOVE    = 1, /* Clean, merged and verified inside the scan root */
    DW_WT_NEEDS_DECISION = 2  /* Dirty, unmerged, detached unique commits, secrets, or orphan */
} DwWorktreeStatus;

typedef struct DwWorktreeItem {
    DwNodeId node_id;                  /* Matched DwTree node, or DW_NODE_NONE */
    char scan_root[DW_PATH_MAX];       /* Canonical scope from discovery, required for cleanup */
    char repo_root[DW_PATH_MAX];
    char worktree_path[DW_PATH_MAX];
    char branch[256];                  /* Branch ref or "(detached)" */
    char head_sha[64];
    DwWorktreeStatus status;
    bool is_main;
    bool is_locked;
    bool is_prunable;
    bool is_orphaned;                  /* .git file points to missing repo/gitdir */
    bool is_dirty;                     /* Staged, unstaged, or untracked non-ignored changes */
    bool is_merged;                    /* Confirmed merged via ancestor check or git cherry */
    bool verification_incomplete;      /* Inaccessible, truncated or cancelled inspection */
    bool has_ignored_secrets;          /* .env*, *.pem, *.key, *.sqlite*, credentials.json */
    bool has_active_process;           /* Running process has cwd/fd inside worktree */
    uint64_t total_bytes;              /* Total deduplicated physical bytes */
    uint64_t build_artifacts_bytes;    /* Inner regenerable node_modules/target/.venv/.next */
    int64_t last_modified_epoch;
    char agent_origin[64];             /* "Codex", "Claude Code", "Cursor", "Manual", etc. */
    char reason[DW_REASON_MAX];
} DwWorktreeItem;

typedef struct DwWorktreeList {
    DwWorktreeItem *items;
    uint32_t count;
    uint32_t capacity;
    uint64_t total_reclaimable_bytes;
} DwWorktreeList;

typedef struct DwWorktreeScanOptions {
    int64_t active_recency_seconds; /* Default: 86400 (24 hours) */
    bool scan_known_agent_roots;    /* Default: true */
    bool check_active_processes;    /* Default: true */
    bool check_cherry_merge;        /* Default: true (detects squash/rebase merges) */
    DW_ATOMIC_I32 *cancel_flag;     /* Optional cancel flag (non-zero cancels scan; NULL = none) */
    DW_ATOMIC_U32 *progress_done;   /* Optional live completed-job counter (NULL = none) */
    DW_ATOMIC_U32 *progress_total;  /* Optional live discovered-job total (NULL = none) */
} DwWorktreeScanOptions;

DwWorktreeScanOptions dw_worktree_scan_options_default(void);

void dw_worktree_list_init(DwWorktreeList *list);
void dw_worktree_list_destroy(DwWorktreeList *list);

/*
 * Discover and classify git worktrees.
 * tree may be NULL (in which case only known agent worktree roots are scanned).
 */
DwError dw_worktree_scan(const DwTree *tree,
                         const DwWorktreeScanOptions *opts,
                         DwWorktreeList *out_list);

/*
 * Remove a verified linked worktree within its recorded scan root.
 * Re-verifies ALL safety invariants live right before execution:
 *   - Refuses is_main, is_locked, has_active_process, is_dirty,
 *     has_ignored_secrets, or is_prunable, or !is_merged with
 *     DW_ERR_SAFETY_BLOCKED.
 *   - Uses "git worktree remove" without force. Stale metadata requires manual review.
 *   - When dry_run is true, validates invariants and writes the planned action
 *     into out_message without mutating disk.
 */
DwError dw_worktree_remove_safe(const DwWorktreeItem *item,
                                bool dry_run,
                                char *out_message,
                                size_t out_cap);

/*
 * Move inner regenerable build artifacts (node_modules, target, .next, etc.)
 * inside a non-active worktree to OS Trash without deleting the worktree itself
 * or any ignored secrets (.env, *.sqlite).
 * Kept as a Trash wrapper for backward compatibility (equivalent to
 * dw_worktree_prune_artifacts_ex(..., false, out_freed_bytes) when !dry_run).
 */
DwError dw_worktree_prune_artifacts(const DwWorktreeItem *item,
                                    bool dry_run,
                                    uint64_t *out_freed_bytes);

/*
 * Remove inner regenerable build artifacts (node_modules, target, .next, etc.)
 * inside a non-active worktree without deleting the worktree itself or any
 * ignored secrets (.env, *.sqlite).
 * When permanent is false, moves each artifact directory to OS Trash via
 * dw_platform_move_to_trash(). When permanent is true, removes each artifact
 * directory immediately via dw_platform_delete_permanently().
 */
DwError dw_worktree_prune_artifacts_ex(const DwWorktreeItem *item,
                                       bool permanent,
                                       uint64_t *out_freed_bytes);

#ifdef __cplusplus
}
#endif

#endif /* DW_WORKTREE_H */
