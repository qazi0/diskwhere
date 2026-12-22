#ifndef DW_TYPES_H
#define DW_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
#define DW_ATOMIC_U64 volatile uint64_t
#define DW_ATOMIC_U32 volatile uint32_t
#define DW_ATOMIC_I32 volatile int32_t
#else
#include <stdatomic.h>
#define DW_ATOMIC_U64 _Atomic uint64_t
#define DW_ATOMIC_U32 _Atomic uint32_t
#define DW_ATOMIC_I32 _Atomic int32_t
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DISKWHERE_VERSION_MAJOR 1
#define DISKWHERE_VERSION_MINOR 0
#define DISKWHERE_VERSION_PATCH 1
#define DISKWHERE_VERSION_STRING "1.0.1"

#define DW_PATH_MAX   4096u
#define DW_NAME_MAX   1024u
#define DW_REASON_MAX 256u
#define DW_CMD_MAX    512u

/* Dense index into DwTree Structure-of-Arrays storage. Node 0 is scan root. */
typedef uint32_t DwNodeId;
#define DW_NODE_NONE UINT32_MAX

/* Unified error codes returned across all DiskWhere modules. */
typedef enum DwError {
    DW_OK = 0,
    DW_ERR_INVALID_ARG = 1,
    DW_ERR_OOM = 2,
    DW_ERR_IO = 3,
    DW_ERR_PERM = 4,
    DW_ERR_NOT_FOUND = 5,
    DW_ERR_CANCELLED = 6,
    DW_ERR_UNSUPPORTED = 7,
    DW_ERR_SQLITE = 8,
    DW_ERR_PARSE = 9,
    DW_ERR_PROCESS = 10,
    DW_ERR_BUSY = 11,
    DW_ERR_SAFETY_BLOCKED = 12,
    DW_ERR_FULL = 13
} DwError;

/*
 * Four-tier semantic safety classification.
 * Unknown paths MUST default to DW_SAFETY_PROTECTED_NOVEL.
 */
typedef enum DwSafetyTier {
    DW_SAFETY_SAFE_REGENERABLE   = 0, /* Tier 1: proven regenerable cache or clean merged worktree */
    DW_SAFETY_CAUTION_REDOWNLOAD = 1, /* Tier 2: active cache, LLM weights, VMs, Playwright, .venv */
    DW_SAFETY_REVIEW_STATE       = 2, /* Tier 3: agent transcripts, Archives/dSYMs, dirty worktrees */
    DW_SAFETY_PROTECTED_NOVEL    = 3, /* Tier 4: tracked/novel code, secrets (.env), user data */
    DW_SAFETY_COUNT              = 4
} DwSafetyTier;

/* High-level semantic culprit categories for grouping and UI cards. */
typedef enum DwCulpritCategory {
    DW_CAT_NONE           = 0,
    DW_CAT_DEV_CACHE      = 1, /* Xcode, Homebrew, Cargo, npm/pnpm/bun, uv/pip, Go, Gradle, Bazel */
    DW_CAT_AI_AGENT_CACHE = 2, /* Claude debug/caches, Codex Crashpad, Antigravity browser/recordings, Playwright */
    DW_CAT_AI_AGENT_STATE = 3, /* Claude projects, Codex sessions/sqlite, Antigravity brain, Cursor state.vscdb */
    DW_CAT_LLM_WEIGHTS    = 4, /* Ollama, Hugging Face/Xet/MLX, LM Studio, PyTorch/Whisper */
    DW_CAT_GIT_WORKTREE   = 5, /* Git linked, agent-spawned, and orphaned worktrees */
    DW_CAT_VM_CONTAINER   = 6, /* Docker.raw, OrbStack, Colima/Lima, claudevm.bundle, CoreSimulator */
    DW_CAT_SYSTEM_APP     = 7, /* General OS/app caches, logs, Archives, browser caches */
    DW_CAT_USER_NOVEL     = 8, /* Novel user source, media, documents, configs */
    DW_CAT_COUNT          = 9
} DwCulpritCategory;

/* Eight-group file type taxonomy for Lens 4 (File Type). */
typedef enum DwFileTypeGroup {
    DW_FTYPE_OTHER    = 0,
    DW_FTYPE_CODE     = 1,
    DW_FTYPE_BINARY   = 2,
    DW_FTYPE_MEDIA    = 3,
    DW_FTYPE_ARCHIVE  = 4,
    DW_FTYPE_DATABASE = 5,
    DW_FTYPE_MODEL    = 6,
    DW_FTYPE_DOCS     = 7,
    DW_FTYPE_COUNT    = 8
} DwFileTypeGroup;

/*
 * Per-node bitflags stored in DwTree.flags[id].
 * Flags encode filesystem type, APFS storage attributes, and single-pass markers.
 */
#define DW_FLAG_DIR           (1u << 0)  /* Directory entry */
#define DW_FLAG_HARDLINK_DUP  (1u << 1)  /* Secondary hard link; alloc_size zeroed to prevent double-count */
#define DW_FLAG_CLONE_SHARED  (1u << 2)  /* APFS full CoW clone duplicate (CLONEID + EF_SHARES_ALL_BLOCKS) */
#define DW_FLAG_CLONE_PARTIAL (1u << 3)  /* Partially diverged APFS clone (EF_MAY_SHARE_BLOCKS only) */
#define DW_FLAG_SPARSE        (1u << 4)  /* Sparse file (EF_IS_SPARSE or alloc < logical) */
#define DW_FLAG_COMPRESSED    (1u << 5)  /* Transparent APFS/HFS compression (UF_COMPRESSED) */
#define DW_FLAG_DATALESS      (1u << 6)  /* Cloud/iCloud placeholder (SF_DATALESS); local physical size = 0 */
#define DW_FLAG_PURGEABLE     (1u << 7)  /* Purgeable storage (EF_IS_PURGEABLE) */
#define DW_FLAG_FIRMLINK      (1u << 8)  /* APFS firmlink boundary (SF_FIRMLINK) */
#define DW_FLAG_SYMLINK       (1u << 9)  /* Symbolic link; never traversed */
#define DW_FLAG_EPERM_SKIPPED (1u << 10) /* Directory skipped due to EPERM/EACCES/TCC */
#define DW_FLAG_CACHEDIR_TAG  (1u << 11) /* Directory contains valid CACHEDIR.TAG signature */
#define DW_FLAG_TM_EXCLUDED   (1u << 12) /* macOS Time Machine backup-exclusion xattr present */
#define DW_FLAG_MOUNTPOINT    (1u << 13) /* Volume/mountpoint boundary (DIR_MNTSTATUS_MNTPOINT or dev change) */
#define DW_FLAG_GIT_REPO      (1u << 14) /* Directory contains a .git directory */
#define DW_FLAG_GIT_WORKTREE  (1u << 15) /* Directory contains a .git file (linked/agent worktree) */
#define DW_FLAG_HIDDEN        (1u << 16) /* Leading-dot or hidden filesystem entry */
#define DW_FLAG_DELETED       (1u << 17) /* Soft-deleted in memory after Trash/Prune action */

/* Single active visual color lens (hotkeys 1-4). */
typedef enum DwColorLens {
    DW_LENS_SAFETY = 0, /* [1] Safety And Regenerability */
    DW_LENS_TIME   = 1, /* [2] Time And Growth */
    DW_LENS_APFS   = 2, /* APFS and Storage (CLI lens) */
    DW_LENS_TYPE   = 3, /* [3] File Type (default) */
    DW_LENS_COUNT  = 4
} DwColorLens;

/* Concise alias used by the cushion API. */
typedef DwColorLens DwLens;

/* Age scrubber filter window for Time Lens and snapshot diff selection. */
typedef enum DwAgeWindow {
    DW_AGE_ALL = 0,
    DW_AGE_24H = 1,
    DW_AGE_7D  = 2,
    DW_AGE_30D = 3,
    DW_AGE_90D = 4,
    DW_AGE_COUNT = 5
} DwAgeWindow;

/* Single APFS local snapshot descriptor (parsed from diskutil apfs listSnapshots). */
typedef struct DwApfsSnapshotInfo {
    char name[256];
    char uuid[64];
    uint64_t xid;
    int64_t created_epoch;
    uint64_t purgeable_bytes;
    bool is_purgeable;
    bool limits_shrink;
} DwApfsSnapshotInfo;

/* Volume-level telemetry and APFS reconciliation stats populated during scan. */
typedef struct DwVolumeStats {
    char mount_point[DW_PATH_MAX];
    char fs_type[32];
    uint64_t total_bytes;
    uint64_t free_bytes;
    uint64_t avail_bytes;
    uint64_t used_bytes;
    uint64_t scanned_alloc_bytes;
    uint64_t scanned_private_bytes;
    uint64_t hidden_unaccounted_bytes;
    uint64_t clone_dedup_saved_bytes;
    uint64_t hardlink_dedup_saved_bytes;
    uint32_t snapshot_count;
    uint32_t eperm_dir_count;
    bool is_apfs;
    bool is_volume_root_scan;
    bool supports_clone_mapping;
    bool fda_granted;
} DwVolumeStats;

/* Human-readable names and formatting helpers (implemented in src/arena.c). */
const char *dw_error_string(DwError err_code);
const char *dw_safety_tier_name(DwSafetyTier tier);
const char *dw_category_name(DwCulpritCategory category);
const char *dw_file_type_name(DwFileTypeGroup group);
const char *dw_lens_name(DwColorLens lens);
const char *dw_age_window_name(DwAgeWindow window);
int64_t dw_age_window_seconds(DwAgeWindow window);

void dw_format_bytes(uint64_t bytes, char *out_buf, size_t out_cap);
void dw_format_delta_bytes(int64_t delta_bytes, char *out_buf, size_t out_cap);
void dw_format_age(int64_t age_seconds, char *out_buf, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* DW_TYPES_H */
