#ifndef DW_CLASSIFIER_H
#define DW_CLASSIFIER_H

#include "dw_arena.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Semantic Regenerable-vs-Novel Classification Engine and Culprit Ranker
 * ============================================================================
 *
 * Multi-signal safety design:
 * 1. Never equate .gitignore with safe-to-delete (.env, *.pem, *.sqlite,
 *    credentials.json, settings.json, CLAUDE.md, memory/, skills/ stay Tier 4).
 * 2. CACHEDIR.TAG requires writer corroboration or known cache context before
 *    granting Tier 1 (per backup-exclusion semantics).
 * 3. Manifest-paired project artifacts (node_modules beside package.json, target beside Cargo.toml/pom.xml, Pods beside Podfile, .build
 *    beside Package.swift, .gradle beside build.gradle*, etc.) require
 *    non-tracked verification before Tier 1.
 * 4. Running owning process escalates Tier 1 caches to Tier 2 (Caution).
 * 5. AI agent directories explicitly split safe caches/logs/recordings from
 *    reviewable transcripts/DBs and protected configs/memory/skills.
 * 6. Local LLM weight stores (Ollama, Hugging Face/Xet/MLX, LM Studio) detect
 *    cross-tool duplicate models and mark is_duplicate_model = true.
 */

typedef struct DwCulpritItem {
    DwNodeId node_id;
    char display_name[128];
    char path[DW_PATH_MAX];
    DwCulpritCategory category;
    DwSafetyTier safety_tier;
    uint64_t alloc_size;
    uint64_t private_size;
    int64_t growth_delta;
    int64_t newest_acquired_age;
    char reason[DW_REASON_MAX];
    char cli_clean_cmd[DW_CMD_MAX];
    char owning_process[64];
    bool is_process_running;
    bool is_duplicate_model;
    uint16_t rule_id;
} DwCulpritItem;

typedef struct DwCulpritList {
    DwCulpritItem *items;
    uint32_t count;
    uint32_t capacity;
    /* Non-overlapping KPI rollup totals for Inspector header tiles */
    uint64_t total_safe_bytes;
    uint64_t total_caution_bytes;
    uint64_t total_review_bytes;
    uint64_t total_agent_bloat_bytes;
    uint64_t total_llm_weights_bytes;
    uint64_t total_recent_7d_bytes;
} DwCulpritList;

typedef struct DwClassifyOptions {
    uint64_t min_culprit_bytes;     /* Default: 10 MiB; set 0 in unit tests */
    uint32_t max_culprits;          /* Default: 256 */
    bool check_running_processes;   /* Default: true */
    bool detect_duplicate_models;   /* Default: true */
    bool verify_git_untracked;      /* Default: true */
} DwClassifyOptions;

/* Shared basename policy for classification and live cleanup checks. */
bool dw_is_protected_secret_name(const char *name, size_t len, bool is_dir);

/* Check a link's own name and agent-directory context without resolving it. */
bool dw_classifier_is_protected_link_path(const char *path);

/* Live preflight for a cleanup candidate, immediately before each operation.
 * Only DW_OK permits proceeding. Supply the absolute path from a live scan.
 * Reject links at or above the target, protected locations, secrets, nested Git
 * metadata and incomplete walks (maximum 64 levels and 250000 descendants).
 * Ordinary child links are leaves. Check their names without resolving them.
 * When verify_git_untracked is true, a successful Git index check in the
 * parent checkout is mandatory.
 * The caller still checks import status, scan scope, eligibility and activity.
 * This check does not reserve the path or authorize ordinary manual deletion. */
DwError dw_classifier_verify_live_cleanup_target(const char *path, bool verify_git_untracked);

DwClassifyOptions dw_classify_options_default(void);

void dw_culprit_list_init(DwCulpritList *list);
void dw_culprit_list_destroy(DwCulpritList *list);

/*
 * Classify every node in tree (populating safety_tier, culprit_cat, rule_id)
 * and optionally populate out_culprits with a deduplicated, size-ranked list
 * of actionable disk culprits.
 *
 * Precondition: tree has finished dw_tree_rollup() and has no concurrent writers.
 */
DwError dw_classify_tree(DwTree *tree,
                         const DwClassifyOptions *opts,
                         DwCulpritList *out_culprits);

/* Rule metadata lookups for status bar and inspector tooltips. */
const char *dw_classifier_rule_name(uint16_t rule_id);
const char *dw_classifier_rule_reason(uint16_t rule_id);

#ifdef __cplusplus
}
#endif

#endif /* DW_CLASSIFIER_H */
