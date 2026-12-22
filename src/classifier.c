#include "dw_classifier.h"
#include "dw_platform.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* ============================================================================
 * Rule IDs And Metadata Table
 * ============================================================================
 */

typedef enum DwLlmStoreKind {
    DW_LLM_STORE_NONE        = 0,
    DW_LLM_STORE_OLLAMA      = 1,
    DW_LLM_STORE_HUGGINGFACE = 2,
    DW_LLM_STORE_LMSTUDIO    = 3,
    DW_LLM_STORE_PYTORCH     = 4,
    DW_LLM_STORE_WHISPER     = 5
} DwLlmStoreKind;

typedef enum DwRuleId {
    DW_RULE_NONE                      = 0,

    /* Tier 4: Explicit Protected Rules */
    DW_RULE_PROTECTED_SECRET          = 1,
    DW_RULE_PROTECTED_AGENT_CONFIG    = 2,
    DW_RULE_PROTECTED_GIT_TRACKED     = 3,

    /* Tier 1: Xcode & Apple Developer Caches */
    DW_RULE_XCODE_DERIVED_DATA        = 4,
    DW_RULE_XCODE_DEVICE_SUPPORT      = 5,
    DW_RULE_CORESIMULATOR_CACHES      = 6,
    DW_RULE_XCODE_APP_CACHE           = 7,

    /* Tier 2 / 3: Xcode & CoreSimulator Caution / Review */
    DW_RULE_CORESIMULATOR_DEVICES     = 8,
    DW_RULE_CORESIMULATOR_IMAGES      = 9,
    DW_RULE_XCODE_ARCHIVES            = 10,

    /* Tier 1: Global Developer Package & Build Caches */
    DW_RULE_HOMEBREW_CACHE            = 11,
    DW_RULE_UV_CACHE                  = 12,
    DW_RULE_PIP_CACHE                 = 13,
    DW_RULE_CONDA_PKGS                = 14,
    DW_RULE_POETRY_CACHE              = 15,
    DW_RULE_NPM_CACHE                 = 16,
    DW_RULE_PNPM_STORE                = 17,
    DW_RULE_PNPM_CACHE                = 18,
    DW_RULE_YARN_CACHE                = 19,
    DW_RULE_BUN_CACHE                 = 20,
    DW_RULE_CARGO_REGISTRY            = 21,
    DW_RULE_CARGO_GIT                 = 22,
    DW_RULE_RUSTUP_TOOLCHAINS         = 23,
    DW_RULE_GO_BUILD_CACHE            = 24,
    DW_RULE_GO_MOD_CACHE              = 25,
    DW_RULE_GRADLE_GLOBAL_CACHE       = 26,
    DW_RULE_MAVEN_REPO_CACHE          = 27,
    DW_RULE_BAZEL_CACHE               = 28,
    DW_RULE_COCOAPODS_CACHE           = 29,
    DW_RULE_SWIFTPM_CACHE             = 30,
    DW_RULE_VSCODE_CACHE              = 31,
    DW_RULE_USER_LIBRARY_CACHE        = 32,
    DW_RULE_USER_LIBRARY_CLOUD_CACHE  = 33,

    /* Tier 1 / 2: Manifest-Paired Project Build Artifacts */
    DW_RULE_PROJ_NODE_MODULES         = 34,
    DW_RULE_PROJ_RUST_TARGET          = 35,
    DW_RULE_PROJ_MAVEN_TARGET         = 36,
    DW_RULE_PROJ_VENV_LOCKED          = 37,
    DW_RULE_PROJ_VENV_UNLOCKED        = 38,
    DW_RULE_PROJ_PODS                 = 39,
    DW_RULE_PROJ_JS_BUILD_CACHE       = 40,
    DW_RULE_PROJ_GRADLE_BUILD         = 41,
    DW_RULE_PROJ_SWIFTPM_BUILD        = 42,
    DW_RULE_PROJ_PYTHON_CACHE         = 43,
    DW_RULE_PROJ_ZIG_BUILD            = 44,
    DW_RULE_PROJ_ELIXIR_BUILD         = 45,
    DW_RULE_PROJ_CMAKE_BUILD          = 46,
    DW_RULE_PROJ_DIST_OUTPUT          = 47,

    /* Tier 1 / 2: CACHEDIR.TAG */
    DW_RULE_CACHEDIR_TAG_CORROBORATED = 48,
    DW_RULE_CACHEDIR_TAG_UNVERIFIED   = 49,

    /* Tier 2: VMs, Containers, Browser Automation */
    DW_RULE_DOCKER_RAW                = 50,
    DW_RULE_ORBSTACK_VM               = 51,
    DW_RULE_COLIMA_VM                 = 52,
    DW_RULE_PLAYWRIGHT_BROWSERS       = 53,
    DW_RULE_PUPPETEER_BROWSERS        = 54,
    DW_RULE_CLAUDE_VM_BUNDLE          = 55,

    /* Tier 2: Local LLM Weights */
    DW_RULE_OLLAMA_MODELS             = 56,
    DW_RULE_HUGGINGFACE_HUB           = 57,
    DW_RULE_HUGGINGFACE_XET           = 58,
    DW_RULE_LMSTUDIO_MODELS           = 59,
    DW_RULE_PYTORCH_CACHE             = 60,
    DW_RULE_WHISPER_CACHE             = 61,

    /* Tier 1 / 3: Claude Code & Claude Desktop */
    DW_RULE_CLAUDE_DEBUG              = 62,
    DW_RULE_CLAUDE_SHELL_SNAPSHOTS    = 63,
    DW_RULE_CLAUDE_PASTE_CACHE        = 64,
    DW_RULE_CLAUDE_CLI_CACHE          = 65,
    DW_RULE_CLAUDE_DESKTOP_LOGS       = 66,
    DW_RULE_CLAUDE_DESKTOP_CACHE      = 67,
    DW_RULE_CLAUDE_PROJECTS           = 68,
    DW_RULE_CLAUDE_FILE_HISTORY       = 69,
    DW_RULE_CLAUDE_HISTORY_JSONL      = 70,
    DW_RULE_CLAUDE_STATE_JSON         = 71,

    /* Tier 1 / 3: OpenAI Codex & ChatGPT macOS App */
    DW_RULE_CODEX_CRASHPAD            = 72,
    DW_RULE_CODEX_STAGING_CACHE       = 73,
    DW_RULE_CHATGPT_CACHE             = 74,
    DW_RULE_CHATGPT_APP_SUPPORT       = 75,
    DW_RULE_CODEX_SESSIONS            = 76,
    DW_RULE_CODEX_ARCHIVED_SESSIONS   = 77,
    DW_RULE_CODEX_LOGS_SQLITE         = 78,
    DW_RULE_CODEX_STATE_SQLITE        = 79,

    /* Tier 1 / 3: Antigravity & Gemini CLI */
    DW_RULE_ANTIGRAVITY_BROWSER_PROF      = 80,
    DW_RULE_ANTIGRAVITY_RECORDINGS        = 81,
    DW_RULE_GEMINI_TMP_CACHE              = 82,
    DW_RULE_ANTIGRAVITY_BRAIN             = 83,
    DW_RULE_ANTIGRAVITY_CONVERSATIONS     = 84,
    DW_RULE_ANTIGRAVITY_CODE_TRACKER      = 85,
    DW_RULE_ANTIGRAVITY_IMPLICIT          = 86,

    /* Tier 1 / 3: Cursor & Windsurf */
    DW_RULE_CURSOR_CACHE                  = 87,
    DW_RULE_WINDSURF_CACHE                = 88,
    DW_RULE_WINDSURF_CASCADE_CACHE        = 89,
    DW_RULE_CURSOR_STATE_VSCDB            = 90,
    DW_RULE_CURSOR_AI_TRACKING_DB         = 91,
    DW_RULE_CURSOR_WORKSPACE_STORAGE      = 92,
    DW_RULE_WINDSURF_STATE_VSCDB          = 93,
    DW_RULE_WINDSURF_WORKSPACE_STOR       = 94,
    DW_RULE_WINDSURF_CASCADE_STATE        = 95,

    /* Tier 1 / 3: Aider */
    DW_RULE_AIDER_TAGS_CACHE              = 96,
    DW_RULE_AIDER_CHAT_HISTORY            = 97,

    /* Tier 1 / 3: Antigravity CLI (~/.gemini/antigravity-cli) */
    DW_RULE_ANTIGRAVITY_CLI_CONVERSATIONS = 98,
    DW_RULE_ANTIGRAVITY_CLI_ARTIFACTS     = 99,
    DW_RULE_ANTIGRAVITY_CLI_RECORDINGS    = 100,
    DW_RULE_ANTIGRAVITY_CLI_TMP           = 101,
    DW_RULE_ANTIGRAVITY_CLI_CACHE         = 102,
    DW_RULE_ANTIGRAVITY_CLI_LOGS          = 103,
    DW_RULE_ANTIGRAVITY_CLI_STATE         = 104,

    /* Tier 1: Terraform / OpenTofu Provider Binaries */
    DW_RULE_PROJ_TERRAFORM_PROVIDERS      = 105,

    DW_RULE_PROTECTED_CONTENTS            = 106,
    DW_RULE_CACHE_LINK                    = 107,
    DW_RULE_COUNT                         = 108
} DwRuleId;

typedef struct DwRuleDef {
    uint16_t id;
    const char *name;
    const char *reason;
    DwSafetyTier default_tier;
    DwCulpritCategory category;
    const char *proc_primary;
    const char *proc_secondary;
    const char *cli_cmd;
    uint8_t llm_store;
} DwRuleDef;

_Static_assert((uint32_t)DW_RULE_COUNT <= DW_CLASS_RULE_MAX + 1u, "Rule IDs must fit in dw_class_pack()");

static const DwRuleDef k_rules[DW_RULE_COUNT] = {
    [DW_RULE_NONE] = {
        DW_RULE_NONE,
        "Unclassified Protected Item",
        "No Cleanup Rule Matches, Check Before Removing",
        DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
        NULL, NULL, NULL, DW_LLM_STORE_NONE
    },
    [DW_RULE_CACHE_LINK] = {
        DW_RULE_CACHE_LINK,
        "Cache Link",
        "Only The Link Is Removed With Its Parent Cache",
        DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
        NULL, NULL, NULL, DW_LLM_STORE_NONE
    },
    [DW_RULE_PROTECTED_CONTENTS] = {
        DW_RULE_PROTECTED_CONTENTS,
        "Protected Contents",
        "Contains Protected Files Or Incomplete Verification",
        DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
        NULL, NULL, NULL, DW_LLM_STORE_NONE
    },
    [DW_RULE_PROTECTED_SECRET] = {
        DW_RULE_PROTECTED_SECRET,
        "Protected Secret Or Credential",
        "Contains Environment Secrets, Private Keys, Or Credentials",
        DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
        NULL, NULL, NULL, DW_LLM_STORE_NONE
    },
    [DW_RULE_PROTECTED_AGENT_CONFIG] = {
        DW_RULE_PROTECTED_AGENT_CONFIG,
        "Protected Agent Configuration",
        "User Agent Settings, Instructions, Memory, Or Skills",
        DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
        NULL, NULL, NULL, DW_LLM_STORE_NONE
    },
    [DW_RULE_PROTECTED_GIT_TRACKED] = {
        DW_RULE_PROTECTED_GIT_TRACKED,
        "Git Tracked Artifact",
        "Contains Git Tracked Files; Protected From Automatic Cleanup",
        DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
        NULL, NULL, NULL, DW_LLM_STORE_NONE
    },

    /* Xcode & Apple Dev */
    [DW_RULE_XCODE_DERIVED_DATA] = {
        DW_RULE_XCODE_DERIVED_DATA,
        "Xcode DerivedData",
        "Regenerable Xcode Build Intermediates And Indexes",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "Xcode", NULL, "rm -rf ~/Library/Developer/Xcode/DerivedData",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_XCODE_DEVICE_SUPPORT] = {
        DW_RULE_XCODE_DEVICE_SUPPORT,
        "Xcode Device Support",
        "Cached Device Debugging Symbols Re-Extracted On Reconnect",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "Xcode", NULL, "rm -rf ~/Library/Developer/Xcode/*DeviceSupport",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CORESIMULATOR_CACHES] = {
        DW_RULE_CORESIMULATOR_CACHES,
        "CoreSimulator Caches",
        "Regenerable Apple Simulator Runtime And Dyld Caches",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_VM_CONTAINER,
        "Simulator", "Xcode", "xcrun simctl delete unavailable",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_XCODE_APP_CACHE] = {
        DW_RULE_XCODE_APP_CACHE,
        "Xcode Application Cache",
        "Regenerable Xcode Download And Symbol Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "Xcode", NULL, "rm -rf ~/Library/Caches/com.apple.dt.Xcode",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CORESIMULATOR_DEVICES] = {
        DW_RULE_CORESIMULATOR_DEVICES,
        "CoreSimulator Devices",
        "Simulator Device Images; Prune Unavailable Runtimes With Simctl",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_VM_CONTAINER,
        "Simulator", "Xcode", "xcrun simctl delete unavailable",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CORESIMULATOR_IMAGES] = {
        DW_RULE_CORESIMULATOR_IMAGES,
        "CoreSimulator Runtime Images",
        "Downloaded Simulator Runtime Disk Images Managed By Xcode",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_VM_CONTAINER,
        "Simulator", "Xcode", "xcrun simctl runtime list",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_XCODE_ARCHIVES] = {
        DW_RULE_XCODE_ARCHIVES,
        "Xcode Archives",
        "Contains Release Builds And dSYM Symbols Needed For Crash Symbolication",
        DW_SAFETY_REVIEW_STATE, DW_CAT_SYSTEM_APP,
        "Xcode", NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* Global Developer Caches */
    [DW_RULE_HOMEBREW_CACHE] = {
        DW_RULE_HOMEBREW_CACHE,
        "Homebrew Cache",
        "Downloaded Homebrew Bottles And Formula Archives",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "brew", NULL, "brew cleanup --prune=all",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_UV_CACHE] = {
        DW_RULE_UV_CACHE,
        "Uv Package Cache",
        "Regenerable Python Wheel And Archive Cache Managed By Uv",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "uv", NULL, "uv cache prune",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PIP_CACHE] = {
        DW_RULE_PIP_CACHE,
        "Pip Package Cache",
        "Downloaded Python Pip Wheel And HTTP Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "pip", "pip3", "pip cache purge",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CONDA_PKGS] = {
        DW_RULE_CONDA_PKGS,
        "Conda Package Cache",
        "Extracted Conda Package Tarballs And Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "conda", NULL, "conda clean --all",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_POETRY_CACHE] = {
        DW_RULE_POETRY_CACHE,
        "Poetry Package Cache",
        "Regenerable Poetry Python Dependency Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "poetry", NULL, "poetry cache clear --all .",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_NPM_CACHE] = {
        DW_RULE_NPM_CACHE,
        "Npm Package Cache",
        "Regenerable Npm Tarball And Metadata Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "npm", NULL, "npm cache clean --force",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PNPM_STORE] = {
        DW_RULE_PNPM_STORE,
        "Pnpm Content Store",
        "Content-Addressable Pnpm Global Package Store",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "pnpm", NULL, "pnpm store prune",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PNPM_CACHE] = {
        DW_RULE_PNPM_CACHE,
        "Pnpm Cache",
        "Regenerable Pnpm Metadata And Download Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "pnpm", NULL, "pnpm store prune",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_YARN_CACHE] = {
        DW_RULE_YARN_CACHE,
        "Yarn Package Cache",
        "Regenerable Yarn Package Archive Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "yarn", NULL, "yarn cache clean",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_BUN_CACHE] = {
        DW_RULE_BUN_CACHE,
        "Bun Install Cache",
        "Regenerable Bun Global Package Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "bun", NULL, "bun pm cache rm",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CARGO_REGISTRY] = {
        DW_RULE_CARGO_REGISTRY,
        "Cargo Registry Cache",
        "Downloaded Rust Crate Archives And Extracted Sources",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "cargo", "rustc", "rm -rf ~/.cargo/registry/cache ~/.cargo/registry/src",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CARGO_GIT] = {
        DW_RULE_CARGO_GIT,
        "Cargo Git Checkouts",
        "Cached Rust Git Dependency Clones",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "cargo", "rustc", "rm -rf ~/.cargo/git/checkouts ~/.cargo/git/db",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_RUSTUP_TOOLCHAINS] = {
        DW_RULE_RUSTUP_TOOLCHAINS,
        "Rustup Toolchains",
        "Installed Rust Compiler Toolchains Requiring Re-Download If Removed",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_DEV_CACHE,
        "rustc", "cargo", "rustup toolchain list",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_GO_BUILD_CACHE] = {
        DW_RULE_GO_BUILD_CACHE,
        "Go Build Cache",
        "Compiled Go Build Artifact Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "go", NULL, "go clean -cache",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_GO_MOD_CACHE] = {
        DW_RULE_GO_MOD_CACHE,
        "Go Module Cache",
        "Downloaded Go Module Dependency Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "go", NULL, "go clean -modcache",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_GRADLE_GLOBAL_CACHE] = {
        DW_RULE_GRADLE_GLOBAL_CACHE,
        "Gradle Global Cache",
        "Regenerable Gradle Dependency, Wrapper, And Daemon Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "gradle", "java", "rm -rf ~/.gradle/caches ~/.gradle/daemon",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_MAVEN_REPO_CACHE] = {
        DW_RULE_MAVEN_REPO_CACHE,
        "Maven Repository Cache",
        "Downloaded Maven Artifact Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "mvn", "java", "rm -rf ~/.m2/repository",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_BAZEL_CACHE] = {
        DW_RULE_BAZEL_CACHE,
        "Bazel Output Cache",
        "Regenerable Bazel Build Output And Repository Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "bazel", NULL, "bazel clean --expunge",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_COCOAPODS_CACHE] = {
        DW_RULE_COCOAPODS_CACHE,
        "CocoaPods Global Cache",
        "Downloaded CocoaPods Specifications And Pod Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "pod", NULL, "pod cache clean --all",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_SWIFTPM_CACHE] = {
        DW_RULE_SWIFTPM_CACHE,
        "SwiftPM Global Cache",
        "Regenerable Swift Package Manager Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "swift", "Xcode", "swift package purge-cache",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_VSCODE_CACHE] = {
        DW_RULE_VSCODE_CACHE,
        "VS Code Editor Cache",
        "Regenerable VS Code Electron Cache, Logs, Or Crash Dumps",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "Code", "Electron", NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_USER_LIBRARY_CACHE] = {
        DW_RULE_USER_LIBRARY_CACHE,
        "User Application Cache",
        "Regenerable macOS User Application Cache Under Library/Caches",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_SYSTEM_APP,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_USER_LIBRARY_CLOUD_CACHE] = {
        DW_RULE_USER_LIBRARY_CLOUD_CACHE,
        "Cloud Sync Application Cache",
        "iCloud Or CloudKit Sync Cache; Re-Downloads From Cloud If Cleared",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_SYSTEM_APP,
        "bird", NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* Manifest-Paired Project Artifacts */
    [DW_RULE_PROJ_NODE_MODULES] = {
        DW_RULE_PROJ_NODE_MODULES,
        "Node Modules",
        "Regenerable Node Dependencies Beside package.json",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_RUST_TARGET] = {
        DW_RULE_PROJ_RUST_TARGET,
        "Rust Target Build",
        "Regenerable Rust Build Artifacts Beside Cargo.toml",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "cargo", "rustc", "cargo clean",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_MAVEN_TARGET] = {
        DW_RULE_PROJ_MAVEN_TARGET,
        "Maven Target Build",
        "Regenerable Maven Build Artifacts Beside pom.xml",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "mvn", NULL, "mvn clean",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_VENV_LOCKED] = {
        DW_RULE_PROJ_VENV_LOCKED,
        "Python Virtual Environment",
        "Regenerable Python Virtual Environment Backed By Lockfile",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_VENV_UNLOCKED] = {
        DW_RULE_PROJ_VENV_UNLOCKED,
        "Python Virtual Environment (No Lockfile)",
        "Python Virtual Environment Without Lockfile; Verify Packages Before Removal",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_PODS] = {
        DW_RULE_PROJ_PODS,
        "CocoaPods Dependencies",
        "Regenerable CocoaPods Dependencies Beside Podfile",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "pod", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_JS_BUILD_CACHE] = {
        DW_RULE_PROJ_JS_BUILD_CACHE,
        "Frontend Build Cache",
        "Regenerable Web Framework Build Cache Beside package.json",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_GRADLE_BUILD] = {
        DW_RULE_PROJ_GRADLE_BUILD,
        "Gradle Build Artifacts",
        "Regenerable Gradle Build Output Beside build.gradle",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "gradle", NULL, "./gradlew clean",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_SWIFTPM_BUILD] = {
        DW_RULE_PROJ_SWIFTPM_BUILD,
        "SwiftPM Build Artifacts",
        "Regenerable Swift Package Build Artifacts Beside Package.swift",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "swift", NULL, "swift package clean",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_PYTHON_CACHE] = {
        DW_RULE_PROJ_PYTHON_CACHE,
        "Python Tool Cache",
        "Regenerable Python Bytecode Or Linter Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_ZIG_BUILD] = {
        DW_RULE_PROJ_ZIG_BUILD,
        "Zig Build Cache",
        "Regenerable Zig Build Output Beside build.zig",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "zig", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_ELIXIR_BUILD] = {
        DW_RULE_PROJ_ELIXIR_BUILD,
        "Elixir Mix Build",
        "Regenerable Mix Build Output Beside mix.exs",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "beam.smp", NULL, "mix clean",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_CMAKE_BUILD] = {
        DW_RULE_PROJ_CMAKE_BUILD,
        "CMake Build Directory",
        "Regenerable CMake Build Artifacts Beside CMakeLists.txt",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PROJ_DIST_OUTPUT] = {
        DW_RULE_PROJ_DIST_OUTPUT,
        "Project Dist Output",
        "Build Distribution Directory Beside package.json; May Hold Release Exports",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* CACHEDIR.TAG */
    [DW_RULE_CACHEDIR_TAG_CORROBORATED] = {
        DW_RULE_CACHEDIR_TAG_CORROBORATED,
        "Verified Cache Directory",
        "Valid CACHEDIR.TAG Corroborated By Known Developer Tool Or Cache Context",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CACHEDIR_TAG_UNVERIFIED] = {
        DW_RULE_CACHEDIR_TAG_UNVERIFIED,
        "Backup-Excluded Cache",
        "Valid CACHEDIR.TAG With Unknown Writer; Verify Before Deleting",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_SYSTEM_APP,
        NULL, NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* VMs, Containers, Browser Automation */
    [DW_RULE_DOCKER_RAW] = {
        DW_RULE_DOCKER_RAW,
        "Docker Desktop VM Disk",
        "Docker VM Image And Data; May Hold Stateful Volumes And Images",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_VM_CONTAINER,
        "Docker", "com.docker.backend", "docker system prune --volumes",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ORBSTACK_VM] = {
        DW_RULE_ORBSTACK_VM,
        "OrbStack VM Storage",
        "OrbStack Container And Linux VM Disk Storage; May Contain Volumes",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_VM_CONTAINER,
        "OrbStack", NULL, "docker system prune",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_COLIMA_VM] = {
        DW_RULE_COLIMA_VM,
        "Colima VM Storage",
        "Colima Linux VM Disk Images And Container Data",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_VM_CONTAINER,
        "colima", "limactl", "docker system prune",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PLAYWRIGHT_BROWSERS] = {
        DW_RULE_PLAYWRIGHT_BROWSERS,
        "Playwright Browsers",
        "Downloaded Playwright Browser Binaries; Re-Downloaded On Next Run",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_AI_AGENT_CACHE,
        "playwright", NULL, "npx playwright uninstall --all",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_PUPPETEER_BROWSERS] = {
        DW_RULE_PUPPETEER_BROWSERS,
        "Puppeteer Browsers",
        "Downloaded Puppeteer Browser Binaries; Re-Downloaded On Demand",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_AI_AGENT_CACHE,
        "puppeteer", NULL, "rm -rf ~/Library/Caches/puppeteer ~/.cache/puppeteer",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_VM_BUNDLE] = {
        DW_RULE_CLAUDE_VM_BUNDLE,
        "Claude Desktop VM Bundle",
        "Re-Downloadable Claude Sandbox VM Bundle And Rootfs Image (10 To 14 GB)",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_AI_AGENT_CACHE,
        "Claude", NULL, "rm -rf ~/Library/Application\\ Support/Claude/vm_bundles",
        DW_LLM_STORE_NONE
    },

    /* Local LLM Weights */
    [DW_RULE_OLLAMA_MODELS] = {
        DW_RULE_OLLAMA_MODELS,
        "Ollama Model Cache",
        "Local Ollama LLM Weights; Remove Models With Ollama CLI",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_LLM_WEIGHTS,
        "ollama", NULL, "ollama rm <model>",
        DW_LLM_STORE_OLLAMA
    },
    [DW_RULE_HUGGINGFACE_HUB] = {
        DW_RULE_HUGGINGFACE_HUB,
        "Hugging Face Model Cache",
        "Downloaded Hugging Face And MLX Model Weights",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_LLM_WEIGHTS,
        NULL, NULL, "hf cache scan",
        DW_LLM_STORE_HUGGINGFACE
    },
    [DW_RULE_HUGGINGFACE_XET] = {
        DW_RULE_HUGGINGFACE_XET,
        "Hugging Face Xet Cache",
        "Hugging Face Xet Chunk Deduplication Cache For Local Models",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_LLM_WEIGHTS,
        NULL, NULL, "hf cache scan",
        DW_LLM_STORE_HUGGINGFACE
    },
    [DW_RULE_LMSTUDIO_MODELS] = {
        DW_RULE_LMSTUDIO_MODELS,
        "LM Studio Model Cache",
        "Local LM Studio GGUF And MLX Model Weights",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_LLM_WEIGHTS,
        "LM Studio", NULL, "lms ls",
        DW_LLM_STORE_LMSTUDIO
    },
    [DW_RULE_PYTORCH_CACHE] = {
        DW_RULE_PYTORCH_CACHE,
        "PyTorch Model Cache",
        "Downloaded PyTorch Hub Weights And Checkpoints",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_LLM_WEIGHTS,
        NULL, NULL, "rm -rf ~/.cache/torch",
        DW_LLM_STORE_PYTORCH
    },
    [DW_RULE_WHISPER_CACHE] = {
        DW_RULE_WHISPER_CACHE,
        "Whisper Model Cache",
        "Downloaded Whisper Speech Recognition Model Weights",
        DW_SAFETY_CAUTION_REDOWNLOAD, DW_CAT_LLM_WEIGHTS,
        NULL, NULL, "rm -rf ~/.cache/whisper",
        DW_LLM_STORE_WHISPER
    },

    /* Claude Code & Desktop */
    [DW_RULE_CLAUDE_DEBUG] = {
        DW_RULE_CLAUDE_DEBUG,
        "Claude Code Debug Logs",
        "Regenerable Claude Code Diagnostic Debug Logs",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "claude", NULL, "rm -rf ~/.claude/debug",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_SHELL_SNAPSHOTS] = {
        DW_RULE_CLAUDE_SHELL_SNAPSHOTS,
        "Claude Shell Snapshots",
        "Regenerable Claude Code Shell Environment Snapshots",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "claude", NULL, "rm -rf ~/.claude/shell-snapshots",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_PASTE_CACHE] = {
        DW_RULE_CLAUDE_PASTE_CACHE,
        "Claude Paste Cache",
        "Regenerable Claude Code Clipboard Paste Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "claude", NULL, "rm -rf ~/.claude/paste-cache",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_CLI_CACHE] = {
        DW_RULE_CLAUDE_CLI_CACHE,
        "Claude CLI Node Cache",
        "Regenerable Claude CLI Runtime Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "claude", NULL, "rm -rf ~/Library/Caches/claude-cli-nodejs",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_DESKTOP_LOGS] = {
        DW_RULE_CLAUDE_DESKTOP_LOGS,
        "Claude Desktop Logs",
        "Regenerable Claude Desktop Application Logs",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Claude", NULL, "rm -rf ~/Library/Logs/Claude",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_DESKTOP_CACHE] = {
        DW_RULE_CLAUDE_DESKTOP_CACHE,
        "Claude Desktop Cache",
        "Regenerable Claude Desktop Electron And GPU Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Claude", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_PROJECTS] = {
        DW_RULE_CLAUDE_PROJECTS,
        "Claude Code Transcripts",
        "Agent Session Transcripts And Tool Outputs; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "claude", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_FILE_HISTORY] = {
        DW_RULE_CLAUDE_FILE_HISTORY,
        "Claude File History",
        "Per-Session File Edit Backups; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "claude", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_HISTORY_JSONL] = {
        DW_RULE_CLAUDE_HISTORY_JSONL,
        "Claude Prompt History",
        "Claude Code Command And Prompt History; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "claude", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CLAUDE_STATE_JSON] = {
        DW_RULE_CLAUDE_STATE_JSON,
        "Claude Global State File",
        "Claude Code Global State And Project Entries; Prune Orphans Carefully",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "claude", NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* OpenAI Codex & ChatGPT */
    [DW_RULE_CODEX_CRASHPAD] = {
        DW_RULE_CODEX_CRASHPAD,
        "Codex Crashpad Dumps",
        "Regenerable Codex Crash Dumps Known To Balloon Rapidly",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Codex", NULL, "rm -rf ~/Library/Application\\ Support/Codex/Crashpad/pending",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CODEX_STAGING_CACHE] = {
        DW_RULE_CODEX_STAGING_CACHE,
        "Codex Desktop Cache",
        "Regenerable Codex Caches, Sparkle Updates, Or Stale Daemons",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Codex", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CHATGPT_CACHE] = {
        DW_RULE_CHATGPT_CACHE,
        "ChatGPT Desktop Cache",
        "Regenerable ChatGPT App Cache; Conversations Persist Server-Side",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "ChatGPT", NULL, "rm -rf ~/Library/Caches/com.openai.chat",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CHATGPT_APP_SUPPORT] = {
        DW_RULE_CHATGPT_APP_SUPPORT,
        "ChatGPT WebView Cache",
        "Regenerable ChatGPT WebView Cache; Cloud History Is Server-Side",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "ChatGPT", NULL, "rm -rf ~/Library/Application\\ Support/com.openai.chat",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CODEX_SESSIONS] = {
        DW_RULE_CODEX_SESSIONS,
        "Codex Session Transcripts",
        "Local Codex Agent Session Transcripts; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "codex", "Codex", NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CODEX_ARCHIVED_SESSIONS] = {
        DW_RULE_CODEX_ARCHIVED_SESSIONS,
        "Codex Archived Sessions",
        "Archived Codex Agent Transcripts; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "codex", "Codex", NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CODEX_LOGS_SQLITE] = {
        DW_RULE_CODEX_LOGS_SQLITE,
        "Codex SQLite Logs",
        "Codex Log Database Without Auto-Retention; Compact With VACUUM Or Review",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "codex", "Codex", NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CODEX_STATE_SQLITE] = {
        DW_RULE_CODEX_STATE_SQLITE,
        "Codex SQLite State",
        "Codex Agent State Database; Compact With VACUUM Or Review",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "codex", "Codex", NULL,
        DW_LLM_STORE_NONE
    },

    /* Antigravity & Gemini CLI */
    [DW_RULE_ANTIGRAVITY_BROWSER_PROF] = {
        DW_RULE_ANTIGRAVITY_BROWSER_PROF,
        "Antigravity Browser Profile",
        "Regenerable Embedded Chromium Profile And GPU Caches",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Antigravity", NULL, "rm -rf ~/.gemini/antigravity-browser-profile",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_RECORDINGS] = {
        DW_RULE_ANTIGRAVITY_RECORDINGS,
        "Antigravity Recordings",
        "Regenerable Browser Capture Frames That Can Grow To Tens Of GB",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Antigravity", NULL, "rm -rf ~/.gemini/antigravity/browser_recordings",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_GEMINI_TMP_CACHE] = {
        DW_RULE_GEMINI_TMP_CACHE,
        "Gemini CLI Temp Cache",
        "Regenerable Gemini CLI Temporary Session Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "gemini", NULL, "rm -rf ~/.gemini/tmp",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_BRAIN] = {
        DW_RULE_ANTIGRAVITY_BRAIN,
        "Antigravity Brain Artifacts",
        "Session Plans, Artifacts, And Background Task Logs; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CONVERSATIONS] = {
        DW_RULE_ANTIGRAVITY_CONVERSATIONS,
        "Antigravity Conversation DB",
        "Local Conversation Databases And WAL Files; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CODE_TRACKER] = {
        DW_RULE_ANTIGRAVITY_CODE_TRACKER,
        "Antigravity Code Tracker",
        "Indexed Code Context State; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_IMPLICIT] = {
        DW_RULE_ANTIGRAVITY_IMPLICIT,
        "Antigravity Implicit State",
        "Implicit Workspace Context State; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* Cursor & Windsurf */
    [DW_RULE_CURSOR_CACHE] = {
        DW_RULE_CURSOR_CACHE,
        "Cursor Editor Cache",
        "Regenerable Cursor Electron Cache, Logs, Or Crash Dumps",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Cursor", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_WINDSURF_CACHE] = {
        DW_RULE_WINDSURF_CACHE,
        "Windsurf Editor Cache",
        "Regenerable Windsurf Electron Cache, Logs, Or Crash Dumps",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Windsurf", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_WINDSURF_CASCADE_CACHE] = {
        DW_RULE_WINDSURF_CASCADE_CACHE,
        "Windsurf Cascade Cache",
        "Regenerable Windsurf Cascade Internal Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Windsurf", NULL, "rm -rf ~/.codeium/windsurf/cascade/.cache",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CURSOR_STATE_VSCDB] = {
        DW_RULE_CURSOR_STATE_VSCDB,
        "Cursor Global State DB",
        "Cursor Agent KV Blobs And Chat History; Compact Inside Cursor Or Review",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Cursor", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CURSOR_AI_TRACKING_DB] = {
        DW_RULE_CURSOR_AI_TRACKING_DB,
        "Cursor AI Code Tracking DB",
        "Cursor AI Code Tracking Database; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Cursor", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_CURSOR_WORKSPACE_STORAGE] = {
        DW_RULE_CURSOR_WORKSPACE_STORAGE,
        "Cursor Workspace Storage",
        "Per-Workspace Editor Checkpoints And State; Review For Orphaned Projects",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Cursor", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_WINDSURF_STATE_VSCDB] = {
        DW_RULE_WINDSURF_STATE_VSCDB,
        "Windsurf Global State DB",
        "Windsurf Agent State And Chat History; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Windsurf", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_WINDSURF_WORKSPACE_STOR] = {
        DW_RULE_WINDSURF_WORKSPACE_STOR,
        "Windsurf Workspace Storage",
        "Per-Workspace Windsurf State; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Windsurf", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_WINDSURF_CASCADE_STATE] = {
        DW_RULE_WINDSURF_CASCADE_STATE,
        "Windsurf Cascade State",
        "Windsurf Cascade Agent Conversation History; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Windsurf", NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* Aider */
    [DW_RULE_AIDER_TAGS_CACHE] = {
        DW_RULE_AIDER_TAGS_CACHE,
        "Aider Repo Map Cache",
        "Regenerable Aider Tree-Sitter Repository Tag Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "aider", NULL, NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_AIDER_CHAT_HISTORY] = {
        DW_RULE_AIDER_CHAT_HISTORY,
        "Aider Chat History",
        "Aider Conversation History Markdown; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "aider", NULL, NULL,
        DW_LLM_STORE_NONE
    },

    /* Antigravity CLI (~/.gemini/antigravity-cli) */
    [DW_RULE_ANTIGRAVITY_CLI_CONVERSATIONS] = {
        DW_RULE_ANTIGRAVITY_CLI_CONVERSATIONS,
        "Antigravity CLI Conversations",
        "Local Antigravity CLI Conversation History And Databases; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", "antigravity", NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CLI_ARTIFACTS] = {
        DW_RULE_ANTIGRAVITY_CLI_ARTIFACTS,
        "Antigravity CLI Artifacts",
        "Antigravity CLI Session Plans, Brain Artifacts, And Task Logs; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", "antigravity", NULL,
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CLI_RECORDINGS] = {
        DW_RULE_ANTIGRAVITY_CLI_RECORDINGS,
        "Antigravity CLI Recordings",
        "Regenerable Antigravity CLI Browser Capture Frames",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Antigravity", "antigravity", "rm -rf ~/.gemini/antigravity-cli/browser_recordings",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CLI_TMP] = {
        DW_RULE_ANTIGRAVITY_CLI_TMP,
        "Antigravity CLI Temp Cache",
        "Regenerable Antigravity CLI Temporary Session Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Antigravity", "antigravity", "rm -rf ~/.gemini/antigravity-cli/tmp",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CLI_CACHE] = {
        DW_RULE_ANTIGRAVITY_CLI_CACHE,
        "Antigravity CLI Cache",
        "Regenerable Antigravity CLI Runtime Cache",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Antigravity", "antigravity", "rm -rf ~/.gemini/antigravity-cli/cache",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CLI_LOGS] = {
        DW_RULE_ANTIGRAVITY_CLI_LOGS,
        "Antigravity CLI Logs",
        "Regenerable Antigravity CLI Diagnostic Logs And Crash Dumps",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_AI_AGENT_CACHE,
        "Antigravity", "antigravity", "rm -rf ~/.gemini/antigravity-cli/log",
        DW_LLM_STORE_NONE
    },
    [DW_RULE_ANTIGRAVITY_CLI_STATE] = {
        DW_RULE_ANTIGRAVITY_CLI_STATE,
        "Antigravity CLI State",
        "Antigravity CLI Implicit Context Or Summary Databases; Review Before Trashing",
        DW_SAFETY_REVIEW_STATE, DW_CAT_AI_AGENT_STATE,
        "Antigravity", "antigravity", NULL,
        DW_LLM_STORE_NONE
    },

    /* Terraform / OpenTofu Provider Binaries */
    [DW_RULE_PROJ_TERRAFORM_PROVIDERS] = {
        DW_RULE_PROJ_TERRAFORM_PROVIDERS,
        "Terraform / OpenTofu Providers",
        "Regenerable Provider Binaries (Rebuilt By tofu init / terraform init)",
        DW_SAFETY_SAFE_REGENERABLE, DW_CAT_DEV_CACHE,
        "tofu", "terraform", "tofu init",
        DW_LLM_STORE_NONE
    }
};

/* ============================================================================
 * Pure ASCII String & Formatting Helpers
 * ============================================================================
 */

static char dw_ascii_tolower(char c) {
    if (c >= 'A' && c <= 'Z') {
        return (char)(c + ('a' - 'A'));
    }
    return c;
}

/*
 * The rules compare every node with hundreds of string literals, and nearly all
 * of them differ in length. Forced inlining folds strlen() of the literal at
 * compile time, so a mismatch costs one integer comparison and no call.
 */
#if defined(__GNUC__) || defined(__clang__)
#define DW_FORCE_INLINE static inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#define DW_FORCE_INLINE static __forceinline
#else
#define DW_FORCE_INLINE static inline
#endif

static bool dw_mem_ieq_n(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (dw_ascii_tolower(a[i]) != dw_ascii_tolower(b[i])) {
            return false;
        }
    }
    return true;
}

DW_FORCE_INLINE bool dw_mem_eq_str(const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    return a_len == b_len && memcmp(a, b, b_len) == 0;
}

DW_FORCE_INLINE bool dw_mem_ieq_str(const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    return a_len == b_len && dw_mem_ieq_n(a, b, b_len);
}

DW_FORCE_INLINE bool dw_mem_starts_with(const char *a, size_t a_len, const char *prefix) {
    size_t p_len = strlen(prefix);
    return a_len >= p_len && memcmp(a, prefix, p_len) == 0;
}

DW_FORCE_INLINE bool dw_mem_istarts_with(const char *a, size_t a_len, const char *prefix) {
    size_t p_len = strlen(prefix);
    return a_len >= p_len && dw_mem_ieq_n(a, prefix, p_len);
}

DW_FORCE_INLINE bool dw_mem_ends_with(const char *a, size_t a_len, const char *suffix) {
    size_t s_len = strlen(suffix);
    return a_len >= s_len && memcmp(a + (a_len - s_len), suffix, s_len) == 0;
}

DW_FORCE_INLINE bool dw_mem_iends_with(const char *a, size_t a_len, const char *suffix) {
    size_t s_len = strlen(suffix);
    return a_len >= s_len && dw_mem_ieq_n(a + (a_len - s_len), suffix, s_len);
}

static bool dw_mem_icontains(const char *hay, size_t hay_len, const char *needle) {
    size_t n_len = strlen(needle);
    if (n_len == 0) {
        return true;
    }
    if (hay_len < n_len) {
        return false;
    }
    size_t limit = hay_len - n_len;
    for (size_t i = 0; i <= limit; ++i) {
        size_t j = 0;
        while (j < n_len &&
               dw_ascii_tolower(hay[i + j]) == dw_ascii_tolower(needle[j])) {
            ++j;
        }
        if (j == n_len) {
            return true;
        }
    }
    return false;
}

static void dw_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t len = strlen(src);
    if (len >= cap) {
        len = cap - 1u;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void dw_append_str(char *dst, size_t cap, const char *suffix) {
    if (!dst || !suffix || cap == 0) {
        return;
    }
    size_t cur = strlen(dst);
    if (cur + 1u >= cap) {
        return;
    }
    dw_copy_str(dst + cur, cap - cur, suffix);
}

/* Measure the complete quoted word before publishing any part of it. */
static bool dw_format_shell_quoted_cmd(char *dst, size_t cap, const char *prefix,
                                       const char *path, const char *suffix) {
    if (!dst || cap == 0u) {
        return false;
    }
    dst[0] = '\0';
    if (!path || !*path || cap < 3u) {
        return false;
    }
    const char *lead = prefix ? prefix : "";
    const char *tail = suffix ? suffix : "";
    size_t lead_len = strlen(lead);
    size_t tail_len = strlen(tail);
    size_t room = cap - 3u; /* Two single quotes and the terminator. */
    if (lead_len > room || tail_len > room - lead_len) {
        return false;
    }
    room -= lead_len + tail_len;
    for (const char *p = path; *p; ++p) {
        size_t width = *p == '\'' ? 4u : 1u;
        if (room < width) {
            return false;
        }
        room -= width;
    }

    memcpy(dst, lead, lead_len);
    size_t at = lead_len;
    dst[at++] = '\'';
    for (const char *p = path; *p; ++p) {
        if (*p == '\'') {
            memcpy(dst + at, "'\\''", 4u);
            at += 4u;
        } else {
            dst[at++] = *p;
        }
    }
    dst[at++] = '\'';
    memcpy(dst + at, tail, tail_len + 1u);
    return true;
}

/* ============================================================================
 * Process Running Memoization Cache
 * ============================================================================
 */

#define DW_PROC_CACHE_MAX 128u

typedef struct DwProcCacheEntry {
    char name[64];
    bool is_running;
} DwProcCacheEntry;

typedef struct DwProcCache {
    DwProcCacheEntry entries[DW_PROC_CACHE_MAX];
    uint32_t count;
    bool enabled;
} DwProcCache;

static bool dw_proc_cache_check(DwProcCache *cache, const char *proc_name) {
    if (!cache || !cache->enabled || !proc_name || proc_name[0] == '\0') {
        return false;
    }
    for (uint32_t i = 0; i < cache->count; ++i) {
        if (strcmp(cache->entries[i].name, proc_name) == 0) {
            return cache->entries[i].is_running;
        }
    }
    bool running = dw_platform_is_process_running(proc_name);
    if (cache->count < DW_PROC_CACHE_MAX) {
        dw_copy_str(cache->entries[cache->count].name,
                    sizeof(cache->entries[cache->count].name),
                    proc_name);
        cache->entries[cache->count].is_running = running;
        cache->count++;
    }
    return running;
}

/* Map common ~/Library/Caches/<entry> names to their macOS app process names. */
static const char *dw_guess_library_cache_process(const char *name,
                                                  size_t len,
                                                  char *scratch,
                                                  size_t scratch_cap) {
    static const struct {
        const char *cache_key;
        const char *proc_name;
    } k_cache_procs[] = {
        { "Google",                          "Google Chrome" },
        { "com.google.Chrome",               "Google Chrome" },
        { "com.google.Chrome.canary",        "Google Chrome Canary" },
        { "Firefox",                         "firefox" },
        { "org.mozilla.firefox",             "firefox" },
        { "com.apple.Safari",                "Safari" },
        { "com.brave.Browser",               "Brave Browser" },
        { "company.thebrowser.Browser",      "Arc" },
        { "com.spotify.client",              "Spotify" },
        { "com.tinyspeck.slackmacgap",       "Slack" },
        { "com.hnc.Discord",                 "Discord" },
        { "com.microsoft.VSCode",            "Code" },
        { "com.microsoft.VSCode.ShipIt",     "Code" },
        { "com.todesktop.230313mzl4w4u92",   "Cursor" },
        { "com.anthropic.claudefordesktop",  "Claude" },
        { "com.figma.Desktop",               "Figma" },
        { "us.zoom.xos",                     "zoom.us" },
        { "com.linear",                      "Linear" },
        { "notion.id",                       "Notion" },
        { "com.jetbrains",                   "idea" },
        { "JetBrains",                       "idea" }
    };

    for (size_t i = 0; i < sizeof(k_cache_procs) / sizeof(k_cache_procs[0]); ++i) {
        if (dw_mem_ieq_str(name, len, k_cache_procs[i].cache_key)) {
            return k_cache_procs[i].proc_name;
        }
    }

    /* If name looks like a plain app name (no reverse-DNS dots), check it. */
    bool has_dot = false;
    for (size_t i = 0; i < len; ++i) {
        if (name[i] == '.') {
            has_dot = true;
            break;
        }
    }
    if (!has_dot && len >= 3u && len < scratch_cap) {
        memcpy(scratch, name, len);
        scratch[len] = '\0';
        return scratch;
    }
    return NULL;
}

/* ============================================================================
 * Segment Stack & Path Matching Helpers
 * ============================================================================
 */

#define DW_MAX_SEGMENTS 256u

typedef struct DwPathSeg {
    const char *ptr;
    uint16_t len;
    uint16_t path_len;
} DwPathSeg;

typedef struct DwSegStack {
    char norm_path[DW_PATH_MAX];
    size_t norm_len;
    DwPathSeg segs[DW_MAX_SEGMENTS];
    uint32_t count;
    uint32_t root_seg_count;
    uint32_t overflow_depth;
} DwSegStack;

static void dw_seg_stack_init(DwSegStack *st, const char *root_path) {
    memset(st, 0, sizeof(*st));
    if (!root_path || root_path[0] == '\0') {
        st->norm_path[0] = '/';
        st->norm_path[1] = '\0';
        st->norm_len = 1u;
        return;
    }

    /* Normalize slashes into st->norm_path and strip trailing slash unless root. */
    size_t raw_len = strlen(root_path);
    if (raw_len >= DW_PATH_MAX) {
        st->overflow_depth = 1u;
        raw_len = DW_PATH_MAX - 1u;
    }
    for (size_t i = 0; i < raw_len; ++i) {
#if defined(_WIN32)
        st->norm_path[i] = (root_path[i] == '\\') ? '/' : root_path[i];
#else
        st->norm_path[i] = root_path[i];
#endif
    }
    while (raw_len > 1u && st->norm_path[raw_len - 1u] == '/') {
        --raw_len;
    }
    st->norm_path[raw_len] = '\0';
    st->norm_len = raw_len;

    /* Index root path segments. */
    size_t pos = 0;
    while (pos < st->norm_len) {
        while (pos < st->norm_len && st->norm_path[pos] == '/') {
            ++pos;
        }
        if (pos >= st->norm_len) {
            break;
        }
        size_t start = pos;
        while (pos < st->norm_len && st->norm_path[pos] != '/') {
            ++pos;
        }
        size_t seg_len = pos - start;
        if (st->count >= DW_MAX_SEGMENTS || seg_len > UINT16_MAX) {
            st->overflow_depth++;
            continue;
        }
        if (seg_len > 0) {
            st->segs[st->count].ptr = st->norm_path + start;
            st->segs[st->count].len = (uint16_t)seg_len;
            st->segs[st->count].path_len = (uint16_t)(pos < DW_PATH_MAX ? pos : DW_PATH_MAX - 1u);
            st->count++;
        }
    }
    st->root_seg_count = st->count;
}

static void dw_seg_stack_push(DwSegStack *st, const char *name, size_t name_len) {
    if (st->overflow_depth > 0u || st->count >= DW_MAX_SEGMENTS || name_len > UINT16_MAX) {
        st->overflow_depth++;
        return;
    }

    size_t prev_len = st->norm_len;
    bool need_slash = (prev_len > 0 && st->norm_path[prev_len - 1u] != '/');
    size_t start_off = prev_len + (need_slash ? 1u : 0u);

    if (start_off + name_len >= DW_PATH_MAX) {
        st->overflow_depth++;
        return;
    }

    if (need_slash) {
        st->norm_path[prev_len] = '/';
    }
    memcpy(st->norm_path + start_off, name, name_len);
    st->norm_len = start_off + name_len;
    st->norm_path[st->norm_len] = '\0';

    st->segs[st->count].ptr = st->norm_path + start_off;
    st->segs[st->count].len = (uint16_t)name_len;
    st->segs[st->count].path_len = (uint16_t)st->norm_len;
    st->count++;
}

static void dw_seg_stack_pop(DwSegStack *st,
                             size_t prev_norm_len,
                             uint32_t prev_count,
                             uint32_t prev_overflow_depth) {
    st->norm_len = prev_norm_len;
    if (st->norm_len < DW_PATH_MAX) {
        st->norm_path[st->norm_len] = '\0';
    }
    st->count = prev_count;
    st->overflow_depth = prev_overflow_depth;
}

/* Return segment `back` steps from the tip (0 = basename, 1 = parent, ...). */
DW_FORCE_INLINE const DwPathSeg *dw_seg_back(const DwSegStack *st, uint32_t back) {
    if (back >= st->count) {
        return NULL;
    }
    return &st->segs[st->count - 1u - back];
}

DW_FORCE_INLINE bool dw_seg_eq(const DwSegStack *st, uint32_t back, const char *lit) {
    const DwPathSeg *s = dw_seg_back(st, back);
    return s != NULL && dw_mem_eq_str(s->ptr, s->len, lit);
}

DW_FORCE_INLINE bool dw_seg_suffix2(const DwSegStack *st, const char *a, const char *b) {
    return dw_seg_eq(st, 1u, a) && dw_seg_eq(st, 0u, b);
}

DW_FORCE_INLINE bool dw_seg_suffix3(const DwSegStack *st,
                           const char *a,
                           const char *b,
                           const char *c) {
    return dw_seg_eq(st, 2u, a) && dw_seg_eq(st, 1u, b) && dw_seg_eq(st, 0u, c);
}

DW_FORCE_INLINE bool dw_seg_suffix4(const DwSegStack *st,
                           const char *a,
                           const char *b,
                           const char *c,
                           const char *d) {
    return dw_seg_eq(st, 3u, a) && dw_seg_eq(st, 2u, b) &&
           dw_seg_eq(st, 1u, c) && dw_seg_eq(st, 0u, d);
}

DW_FORCE_INLINE bool dw_seg_has_ancestor(const DwSegStack *st, const char *name) {
    /* Exclude tip segment (index count - 1). */
    if (st->count <= 1u) {
        return false;
    }
    for (uint32_t i = 0; i + 1u < st->count; ++i) {
        if (dw_mem_eq_str(st->segs[i].ptr, st->segs[i].len, name)) {
            return true;
        }
    }
    return false;
}

static bool dw_is_system_library_path(const DwSegStack *st, uint32_t library_back) {
    const DwPathSeg *above = dw_seg_back(st, library_back + 1u);
    return above != NULL && dw_mem_ieq_str(above->ptr, above->len, "System");
}

/* ============================================================================
 * Sibling Manifest, Git Tracking, And CACHEDIR.TAG Helpers
 * ============================================================================
 */

static const char *dw_safe_node_name(const DwTree *tree, DwNodeId id, size_t *out_len) {
    if (!tree || id >= tree->count) {
        if (out_len) {
            *out_len = 0;
        }
        return "";
    }
    const char *nm = dw_tree_node_name(tree, id);
    if (!nm) {
        if (out_len) {
            *out_len = 0;
        }
        return "";
    }
    if (out_len) {
        *out_len = strlen(nm);
    }
    return nm;
}

static bool dw_parent_has_sibling(const DwTree *tree,
                                  DwNodeId parent_id,
                                  const char *target_name) {
    if (!tree || parent_id == DW_NODE_NONE || parent_id >= tree->count) {
        return false;
    }
    DwNodeId cur = dw_tree_first_child(tree, parent_id);
    while (cur != DW_NODE_NONE && cur < tree->count) {
        if ((dw_tree_flags(tree, cur) & DW_FLAG_DELETED) == 0u) {
            size_t nlen = 0;
            const char *nm = dw_safe_node_name(tree, cur, &nlen);
            if (dw_mem_eq_str(nm, nlen, target_name)) {
                return true;
            }
        }
        cur = dw_tree_next_sibling(tree, cur);
    }
    return false;
}

static bool dw_parent_has_file_ext(const DwTree *tree,
                                   DwNodeId parent_id,
                                   const char *ext) {
    if (!tree || parent_id == DW_NODE_NONE || parent_id >= tree->count || !ext) {
        return false;
    }
    DwNodeId cur = dw_tree_first_child(tree, parent_id);
    while (cur != DW_NODE_NONE && cur < tree->count) {
        if ((dw_tree_flags(tree, cur) & DW_FLAG_DELETED) == 0u &&
            (dw_tree_flags(tree, cur) & DW_FLAG_DIR) == 0u) {
            size_t nlen = 0;
            const char *nm = dw_safe_node_name(tree, cur, &nlen);
            if (dw_mem_iends_with(nm, nlen, ext)) {
                return true;
            }
        }
        cur = dw_tree_next_sibling(tree, cur);
    }
    return false;
}

static const char *dw_detect_js_lockfile_cmd(const DwTree *tree, DwNodeId parent_id) {
    if (dw_parent_has_sibling(tree, parent_id, "pnpm-lock.yaml")) {
        return "pnpm install";
    }
    if (dw_parent_has_sibling(tree, parent_id, "yarn.lock")) {
        return "yarn install";
    }
    if (dw_parent_has_sibling(tree, parent_id, "bun.lockb") ||
        dw_parent_has_sibling(tree, parent_id, "bun.lock")) {
        return "bun install";
    }
    if (dw_parent_has_sibling(tree, parent_id, "package-lock.json") ||
        dw_parent_has_sibling(tree, parent_id, "npm-shrinkwrap.json")) {
        return "npm ci";
    }
    return NULL;
}

static const char *dw_detect_py_lockfile_cmd(const DwTree *tree, DwNodeId parent_id) {
    if (dw_parent_has_sibling(tree, parent_id, "uv.lock")) {
        return "uv sync";
    }
    if (dw_parent_has_sibling(tree, parent_id, "poetry.lock")) {
        return "poetry install";
    }
    if (dw_parent_has_sibling(tree, parent_id, "Pipfile.lock")) {
        return "pipenv sync";
    }
    if (dw_parent_has_sibling(tree, parent_id, "pdm.lock")) {
        return "pdm sync";
    }
    if (dw_parent_has_sibling(tree, parent_id, "requirements.lock") ||
        dw_parent_has_sibling(tree, parent_id, "conda-lock.yml")) {
        return "pip install -r requirements.lock";
    }
    return NULL;
}

static bool dw_parent_has_any_manifest(const DwTree *tree, DwNodeId parent_id) {
    static const char *const k_manifests[] = {
        "package.json", "Cargo.toml", "pyproject.toml", "requirements.txt",
        "setup.py", "Pipfile", "Package.swift", "Podfile", "go.mod",
        "pom.xml", "build.gradle", "build.gradle.kts", "CMakeLists.txt",
        "Makefile", "build.zig", "mix.exs", "composer.json", "Gemfile"
    };
    for (size_t i = 0; i < sizeof(k_manifests) / sizeof(k_manifests[0]); ++i) {
        if (dw_parent_has_sibling(tree, parent_id, k_manifests[i])) {
            return true;
        }
    }
    return false;
}

/* Check if path actually exists as a readable regular file via pure ISO C17. */
static bool dw_file_exists_readable(const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return false;
    }
    fclose(fp);
    return true;
}

typedef enum DwGitTrackStatus {
    DW_GIT_TRACK_UNTRACKED  = 0,
    DW_GIT_TRACK_TRACKED    = 1,
    DW_GIT_TRACK_UNVERIFIED = 2
} DwGitTrackStatus;

typedef struct DwGitCand {
    DwNodeId node_id;
    DwNodeId repo_id;
    size_t path_off;         /* Offset into DwGitCandList.path_slab */
    uint16_t repo_path_len;
    uint16_t node_path_len;
    uint8_t status;          /* DwGitTrackStatus */
} DwGitCand;

typedef struct DwGitCandList {
    DwGitCand *items;
    uint32_t count;
    uint32_t capacity;
    char *path_slab;
    size_t slab_len;
    size_t slab_cap;
} DwGitCandList;

static void dw_git_cand_list_destroy(DwGitCandList *list) {
    if (!list) {
        return;
    }
    free(list->items);
    free(list->path_slab);
    memset(list, 0, sizeof(*list));
}

/* True if count items of this size do not fit in memory at all (possible on 32-bit systems). */
static bool dw_array_too_large(size_t count, size_t item_size) {
    return count > SIZE_MAX / item_size;
}

static DwError dw_git_cand_list_push(DwGitCandList *list,
                                     DwNodeId node_id,
                                     DwNodeId repo_id,
                                     const char *node_path,
                                     size_t node_path_len,
                                     uint16_t repo_path_len) {
    if (!list || !node_path || node_path_len == 0u || node_path_len > UINT16_MAX) {
        return DW_ERR_INVALID_ARG;
    }
    if (list->count >= list->capacity) {
        uint32_t new_cap = (list->capacity == 0u) ? 32u : (list->capacity * 2u);
        if (new_cap < list->capacity || dw_array_too_large(new_cap, sizeof(DwGitCand))) {
            return DW_ERR_OOM;
        }
        DwGitCand *grown = (DwGitCand *)realloc(
            list->items, (size_t)new_cap * sizeof(DwGitCand));
        if (!grown) {
            return DW_ERR_OOM;
        }
        list->items = grown;
        list->capacity = new_cap;
    }

    size_t need = list->slab_len + node_path_len + 1u;
    if (need < list->slab_len) {
        return DW_ERR_OOM;
    }
    if (need > list->slab_cap) {
        size_t new_cap = (list->slab_cap == 0u) ? 4096u : (list->slab_cap * 2u);
        while (new_cap < need) {
            if (new_cap > SIZE_MAX / 2u) {
                return DW_ERR_OOM;
            }
            new_cap *= 2u;
        }
        char *grown = (char *)realloc(list->path_slab, new_cap);
        if (!grown) {
            return DW_ERR_OOM;
        }
        list->path_slab = grown;
        list->slab_cap = new_cap;
    }

    size_t off = list->slab_len;
    memcpy(list->path_slab + off, node_path, node_path_len);
    list->path_slab[off + node_path_len] = '\0';
    list->slab_len = off + node_path_len + 1u;

    DwGitCand *c = &list->items[list->count++];
    c->node_id = node_id;
    c->repo_id = repo_id;
    c->path_off = off;
    c->repo_path_len = repo_path_len;
    c->node_path_len = (uint16_t)node_path_len;
    c->status = (uint8_t)DW_GIT_TRACK_UNTRACKED;
    return DW_OK;
}

static int dw_compare_git_cands(const void *lhs, const void *rhs) {
    const DwGitCand *a = (const DwGitCand *)lhs;
    const DwGitCand *b = (const DwGitCand *)rhs;
    if (a->repo_id < b->repo_id) {
        return -1;
    }
    if (a->repo_id > b->repo_id) {
        return 1;
    }
    if (a->node_id < b->node_id) {
        return -1;
    }
    if (a->node_id > b->node_id) {
        return 1;
    }
    return 0;
}

static bool dw_git_entry_matches_rel(const char *entry,
                                     size_t entry_len,
                                     const char *rel,
                                     size_t rel_len) {
    if (entry_len < rel_len || memcmp(entry, rel, rel_len) != 0) {
        return false;
    }
    return entry_len == rel_len || entry[rel_len] == '/';
}

/* One byte suffices to prove the index contains a match. Only a successful
 * command with an empty result can establish that nothing is tracked. */
static DwError dw_verify_git_untracked(const char *parent, const char *name) {
    if (getenv("GIT_DIR") || getenv("GIT_WORK_TREE") || getenv("GIT_INDEX_FILE") ||
        getenv("GIT_COMMON_DIR")) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    const char *argv[] = {
        "git", "--no-optional-locks", "-C", parent,
        "-c", "core.useBuiltinFSMonitor=false", "-c", "core.fsmonitor=false",
        "--literal-pathspecs", "ls-files", "--cached", "-z", "--", name, NULL
    };
    char *output = NULL;
    size_t len = 0u;
    int status = -1;
    DwError err = dw_platform_exec_capture(argv, NULL, &output, &len, &status, 1u);
    bool verified = err == DW_OK && status == 0 && output != NULL;
    free(output);
    if (!verified) {
        return err == DW_ERR_OOM ? DW_ERR_OOM : DW_ERR_IO;
    }
    return len == 0u ? DW_OK : DW_ERR_SAFETY_BLOCKED;
}

static void dw_set_class(DwTree *tree, DwNodeId id, uint8_t tier, uint8_t cat, uint16_t rule) {
    tree->node_class[id] = dw_class_pack(tier, cat, rule);
}

/* Unknown Git status cannot certify a directory for automatic cleanup. */
static void dw_protect_subtree(DwTree *tree, DwNodeId root_id, uint16_t rule) {
    DwNodeId cur = root_id;
    while (cur != DW_NODE_NONE) {
        bool deleted = dw_tree_is_deleted(tree, cur);
        if (!deleted && dw_tree_safety_tier(tree, cur) != DW_SAFETY_PROTECTED_NOVEL) {
            dw_set_class(tree, cur, DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL, rule);
        }
        cur = dw_tree_walk_next(tree, root_id, cur, !deleted);
    }
}

static void dw_verify_git_candidates_batch(DwTree *tree, DwGitCandList *cands) {
    if (!tree || !cands || cands->count == 0u) {
        return;
    }
    if (cands->count > 1u) {
        qsort(cands->items, cands->count, sizeof(DwGitCand), dw_compare_git_cands);
    }

    const size_t k_batch_max_bytes = 65536u;
    const uint32_t k_batch_size = 64u;
    uint32_t fallback_budget = 256u;

    uint32_t idx = 0u;
    while (idx < cands->count) {
        DwNodeId repo_id = cands->items[idx].repo_id;
        uint32_t group_end = idx + 1u;
        while (group_end < cands->count && cands->items[group_end].repo_id == repo_id) {
            group_end++;
        }

        uint16_t repo_plen = cands->items[idx].repo_path_len;
        const char *first_path = cands->path_slab + cands->items[idx].path_off;
        if (repo_plen == 0u || repo_plen >= DW_PATH_MAX ||
            cands->items[idx].node_path_len <= repo_plen + 1u) {
            for (uint32_t k = idx; k < group_end; ++k) {
                cands->items[k].status = (uint8_t)DW_GIT_TRACK_UNVERIFIED;
            }
            idx = group_end;
            continue;
        }

        char repo_path[DW_PATH_MAX];
        memcpy(repo_path, first_path, repo_plen);
        repo_path[repo_plen] = '\0';

        /* Fast skip for synthetic in-memory test trees not backed by a real .git dir. */
        char probe_path[DW_PATH_MAX];
        bool repo_exists = false;
        if ((dw_tree_flags(tree, repo_id) & DW_FLAG_GIT_WORKTREE) != 0u) {
            int n = snprintf(probe_path, sizeof(probe_path), "%s/.git", repo_path);
            repo_exists = (n > 0 && (size_t)n < sizeof(probe_path) &&
                           dw_file_exists_readable(probe_path));
        } else {
            int n = snprintf(probe_path, sizeof(probe_path), "%s/.git/HEAD", repo_path);
            repo_exists = (n > 0 && (size_t)n < sizeof(probe_path) &&
                           dw_file_exists_readable(probe_path));
        }

        if (!repo_exists) {
            for (uint32_t k = idx; k < group_end; ++k) {
                cands->items[k].status = DW_GIT_TRACK_UNVERIFIED;
            }
            idx = group_end;
            continue;
        }

        /* Batch up to 64 candidate relative paths per git ls-files -z invocation. */
        uint32_t chunk_start = idx;
        while (chunk_start < group_end) {
            uint32_t chunk_len = group_end - chunk_start;
            if (chunk_len > k_batch_size) {
                chunk_len = k_batch_size;
            }

            const char *argv[7u + 64u + 1u];
            uint32_t argc = 0u;
            argv[argc++] = "git";
            argv[argc++] = "-c";
            argv[argc++] = "core.useBuiltinFSMonitor=false";
            argv[argc++] = "--literal-pathspecs";
            argv[argc++] = "ls-files";
            argv[argc++] = "-z";
            argv[argc++] = "--";

            uint32_t valid_in_chunk = 0u;
            for (uint32_t j = 0u; j < chunk_len; ++j) {
                DwGitCand *c = &cands->items[chunk_start + j];
                const char *full = cands->path_slab + c->path_off;
                if (c->node_path_len > repo_plen + 1u && full[repo_plen] == '/') {
                    argv[argc++] = full + repo_plen + 1u;
                    valid_in_chunk++;
                } else {
                    c->status = (uint8_t)DW_GIT_TRACK_UNVERIFIED;
                }
            }
            argv[argc] = NULL;

            if (valid_in_chunk == 0u) {
                chunk_start += chunk_len;
                continue;
            }

            char *stdout_buf = NULL;
            size_t stdout_len = 0u;
            int exit_code = -1;
            DwError err = dw_platform_exec_capture(
                argv, repo_path, &stdout_buf, &stdout_len, &exit_code, k_batch_max_bytes);

            if (err != DW_OK || exit_code != 0) {
                for (uint32_t j = 0u; j < chunk_len; ++j) {
                    cands->items[chunk_start + j].status = (uint8_t)DW_GIT_TRACK_UNVERIFIED;
                }
                free(stdout_buf);
                chunk_start += chunk_len;
                continue;
            }

            if (stdout_buf != NULL && stdout_len > 0u) {
                size_t pos = 0u;
                while (pos < stdout_len) {
                    const char *entry = stdout_buf + pos;
                    size_t entry_len = 0u;
                    while (pos + entry_len < stdout_len && entry[entry_len] != '\0') {
                        entry_len++;
                    }
                    if (entry_len > 0u) {
                        for (uint32_t j = 0u; j < chunk_len; ++j) {
                            DwGitCand *c = &cands->items[chunk_start + j];
                            if (c->status == (uint8_t)DW_GIT_TRACK_TRACKED ||
                                c->node_path_len <= repo_plen + 1u) {
                                continue;
                            }
                            const char *rel = cands->path_slab + c->path_off + repo_plen + 1u;
                            size_t rel_len = (size_t)(c->node_path_len - repo_plen - 1u);
                            if (dw_git_entry_matches_rel(entry, entry_len, rel, rel_len)) {
                                c->status = (uint8_t)DW_GIT_TRACK_TRACKED;
                            }
                        }
                    }
                    pos += entry_len + 1u;
                }
            }

            bool truncated = (stdout_len >= k_batch_max_bytes);
            free(stdout_buf);

            if (truncated) {
                for (uint32_t j = 0u; j < chunk_len; ++j) {
                    DwGitCand *c = &cands->items[chunk_start + j];
                    if (c->status == (uint8_t)DW_GIT_TRACK_UNTRACKED &&
                        c->node_path_len > repo_plen + 1u) {
                        const char *rel = cands->path_slab + c->path_off + repo_plen + 1u;
                        if (fallback_budget == 0u) {
                            c->status = DW_GIT_TRACK_UNVERIFIED;
                            continue;
                        }
                        --fallback_budget;
                        DwError check = dw_verify_git_untracked(repo_path, rel);
                        if (check != DW_OK) {
                            c->status = check == DW_ERR_SAFETY_BLOCKED
                                            ? DW_GIT_TRACK_TRACKED : DW_GIT_TRACK_UNVERIFIED;
                        }
                    }
                }
            }

            chunk_start += chunk_len;
        }

        idx = group_end;
    }

    /* The final protection pass filters the ranked list after walking ancestors. */
    for (uint32_t i = 0u; i < cands->count; ++i) {
        const DwGitCand *c = &cands->items[i];
        if (c->status != DW_GIT_TRACK_UNTRACKED) {
            dw_protect_subtree(tree, c->node_id,
                               c->status == DW_GIT_TRACK_TRACKED ? DW_RULE_PROTECTED_GIT_TRACKED
                                                                 : DW_RULE_PROTECTED_CONTENTS);
        }
    }
}

/*
 * Corroborate a CACHEDIR.TAG directory with known developer parent context,
 * sibling manifest, directory name, or writer comment inside CACHEDIR.TAG.
 */
static bool dw_corroborate_cachedir_tag(const DwTree *tree,
                                        DwNodeId node_id,
                                        const DwSegStack *st) {
    /* 1. Known cache ancestor context */
    if (dw_seg_has_ancestor(st, "Caches") ||
        dw_seg_has_ancestor(st, ".cache") ||
        dw_seg_has_ancestor(st, ".cargo") ||
        dw_seg_has_ancestor(st, ".gradle") ||
        dw_seg_has_ancestor(st, ".npm") ||
        dw_seg_has_ancestor(st, "DerivedData")) {
        return true;
    }

    /* 2. Sibling project manifest in parent directory */
    DwNodeId parent_id = dw_tree_parent(tree, node_id);
    if (parent_id != DW_NODE_NONE && dw_parent_has_any_manifest(tree, parent_id)) {
        return true;
    }

    /* 3. Known developer cache folder basename */
    const DwPathSeg *tip = dw_seg_back(st, 0u);
    if (tip != NULL) {
        static const char *const k_dev_names[] = {
            "target", "cache", "caches", ".cache", "build", "_build",
            "ccache", ".ccache", "sccache", ".pytest_cache",
            ".mypy_cache", ".ruff_cache", ".tox", ".nox", ".zig-cache"
        };
        for (size_t i = 0; i < sizeof(k_dev_names) / sizeof(k_dev_names[0]); ++i) {
            if (dw_mem_ieq_str(tip->ptr, tip->len, k_dev_names[i])) {
                return true;
            }
        }
    }

    if (tree->is_imported) {
        return false;
    }
    /* Optional writer verification by reading CACHEDIR.TAG on disk. */
    char tag_path[DW_PATH_MAX];
    int n = snprintf(tag_path, sizeof(tag_path), "%s/CACHEDIR.TAG", st->norm_path);
    if (n > 0 && (size_t)n < sizeof(tag_path)) {
        FILE *fp = fopen(tag_path, "rb");
        if (fp != NULL) {
            char buf[512];
            size_t got = fread(buf, 1u, sizeof(buf) - 1u, fp);
            fclose(fp);
            buf[got] = '\0';
            static const char *const k_known_writers[] = {
                "cargo", "rust", "swift", "golang", "go build", "pytest",
                "mypy", "ruff", "ccache", "sccache", "bazel", "gradle",
                "uv", "pip", "npm", "yarn", "pnpm", "bun", "zig", "cmake",
                "homebrew", "fontconfig", "mesa", "shader"
            };
            for (size_t i = 0; i < sizeof(k_known_writers) / sizeof(k_known_writers[0]); ++i) {
                if (dw_mem_icontains(buf, got, k_known_writers[i])) {
                    return true;
                }
            }
        }
    }

    return false;
}

/* ============================================================================
 * Protected Secret / Agent Config Detection
 * ============================================================================
 */

bool dw_is_protected_secret_name(const char *name, size_t len, bool is_dir) {
    if (!name || len == 0 || is_dir) {
        return false;
    }
    /* Environment files, local databases and infrastructure state. */
    if (dw_mem_istarts_with(name, len, ".env") ||
        dw_mem_istarts_with(name, len, "terraform.tfstate") ||
        dw_mem_icontains(name, len, ".sqlite") ||
        dw_mem_iends_with(name, len, ".db") ||
        dw_mem_iends_with(name, len, ".db-wal") ||
        dw_mem_iends_with(name, len, ".db-shm") ||
        dw_mem_ieq_str(name, len, "settings.json") ||
        dw_mem_ieq_str(name, len, "settings.local.json") ||
        dw_mem_ieq_str(name, len, "AGENTS.md") ||
        dw_mem_ieq_str(name, len, "CLAUDE.md") ||
        dw_mem_ieq_str(name, len, "GEMINI.md") ||
        dw_mem_ieq_str(name, len, "service-account.json")) {
        return true;
    }
    /* Private keys, certificates, and infrastructure state / secrets */
    if (dw_mem_iends_with(name, len, ".pem") ||
        dw_mem_iends_with(name, len, ".key") ||
        dw_mem_iends_with(name, len, ".p12") ||
        dw_mem_iends_with(name, len, ".pfx") ||
        dw_mem_iends_with(name, len, ".jks") ||
        dw_mem_iends_with(name, len, ".keystore") ||
        dw_mem_iends_with(name, len, ".secret") ||
        dw_mem_iends_with(name, len, ".tfstate") ||
        dw_mem_icontains(name, len, ".tfstate.") ||
        dw_mem_iends_with(name, len, ".tfvars") ||
        dw_mem_icontains(name, len, ".tfvars.")) {
        return true;
    }
    /* Credentials and SSH/auth files */
    if (dw_mem_istarts_with(name, len, "credentials") ||
        dw_mem_ieq_str(name, len, "id_rsa") ||
        dw_mem_ieq_str(name, len, "id_ed25519") ||
        dw_mem_ieq_str(name, len, "id_ecdsa") ||
        dw_mem_ieq_str(name, len, "id_dsa") ||
        dw_mem_ieq_str(name, len, ".netrc") ||
        dw_mem_ieq_str(name, len, ".pypirc") ||
        dw_mem_ieq_str(name, len, "secrets.json") ||
        dw_mem_ieq_str(name, len, "secrets.yaml") ||
        dw_mem_ieq_str(name, len, "secrets.yml") ||
        dw_mem_ieq_str(name, len, "auth.json") ||
        dw_mem_ieq_str(name, len, "oauth_creds.json") ||
        dw_mem_iends_with(name, len, "-oauth-token")) {
        return true;
    }
    return false;
}

static bool dw_is_protected_agent_config(const DwSegStack *st, bool is_dir) {
    const DwPathSeg *tip = dw_seg_back(st, 0u);
    if (!tip) {
        return false;
    }

    /* Always protected instruction files anywhere */
    if (!is_dir &&
        (dw_mem_ieq_str(tip->ptr, tip->len, "CLAUDE.md") ||
         dw_mem_ieq_str(tip->ptr, tip->len, "AGENTS.md") ||
         dw_mem_ieq_str(tip->ptr, tip->len, "GEMINI.md"))) {
        return true;
    }

    /* Protected settings, memory, skills, commands, hooks inside agent/editor dirs */
    bool in_agent_dir = dw_seg_has_ancestor(st, ".claude") ||
                        dw_seg_has_ancestor(st, ".codex") ||
                        dw_seg_has_ancestor(st, ".gemini") ||
                        dw_seg_has_ancestor(st, ".cursor") ||
                        dw_seg_has_ancestor(st, ".agents") ||
                        dw_seg_has_ancestor(st, ".codeium") ||
                        dw_seg_has_ancestor(st, "Cursor") ||
                        dw_seg_has_ancestor(st, "Windsurf");

    if (!in_agent_dir) {
        /* Standalone settings.json is still protected novel user config */
        if (!is_dir &&
            (dw_mem_ieq_str(tip->ptr, tip->len, "settings.json") ||
             dw_mem_ieq_str(tip->ptr, tip->len, "settings.local.json"))) {
            return true;
        }
        return false;
    }

    if (is_dir) {
        if (dw_mem_ieq_str(tip->ptr, tip->len, "memory") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "skills") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "commands") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "hooks") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "rules") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "agents")) {
            return true;
        }
    } else {
        if (dw_mem_ieq_str(tip->ptr, tip->len, "settings.json") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "settings.local.json") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "keybindings.json") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "mcp.json") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "config.toml") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "config.yaml") ||
            dw_mem_ieq_str(tip->ptr, tip->len, "google_accounts.json")) {
            return true;
        }
    }

    return false;
}

/* A link can name a secret file or a protected agent directory. Test both
 * interpretations without asking the filesystem what the link points to. */
static bool dw_link_name_protected(const DwSegStack *path) {
    const DwPathSeg *tip = dw_seg_back(path, 0u);
    return path->overflow_depth != 0u || !tip ||
           dw_mem_ieq_str(tip->ptr, tip->len, ".git") ||
           dw_is_protected_secret_name(tip->ptr, tip->len, false) ||
           dw_is_protected_agent_config(path, false) ||
           dw_is_protected_agent_config(path, true);
}

bool dw_classifier_is_protected_link_path(const char *path) {
    DwSegStack parts;
    dw_seg_stack_init(&parts, path);
    return dw_link_name_protected(&parts);
}

/* Live cleanup checks are deliberately independent of the cached scan. */
#define DW_LIVE_MAX_DEPTH 64u
#define DW_LIVE_MAX_ENTRIES 250000u

static bool dw_live_protected(const DwSegStack *path, bool is_dir) {
    const DwPathSeg *tip = &path->segs[path->count - 1u];
    return dw_mem_ieq_str(tip->ptr, tip->len, ".git") ||
           dw_is_protected_secret_name(tip->ptr, tip->len, is_dir) ||
           dw_is_protected_agent_config(path, is_dir) ||
           dw_platform_is_protected_path(path->norm_path);
}

#if !defined(_WIN32)
static DwError dw_live_errno(void) {
    if (errno == ENOMEM) {
        return DW_ERR_OOM;
    }
    return errno == ELOOP || errno == ENOTDIR ? DW_ERR_SAFETY_BLOCKED : DW_ERR_IO;
}

/* Resolve each parent relative to an already opened directory. Never follow
 * a link in an intermediate component or descend through a mount in the walk. */
static DwError dw_live_parent(DwSegStack *path, int *out) {
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int fd = open("/", flags);
    if (fd < 0) {
        return dw_live_errno();
    }
    for (uint32_t i = 0u; i + 1u < path->count; ++i) {
        const DwPathSeg *part = &path->segs[i];
        char *end = path->norm_path + part->path_len;
        *end = '\0';
        int next = openat(fd, part->ptr, flags);
        *end = '/';
        DwError err = next < 0 ? dw_live_errno() : DW_OK;
        if (close(fd) != 0 || err != DW_OK) {
            if (next >= 0) {
                (void)close(next);
            }
            return err != DW_OK ? err : DW_ERR_IO;
        }
        fd = next;
    }
    *out = fd;
    return DW_OK;
}

static bool dw_live_same(const struct stat *a, const struct stat *b) {
    if (a->st_dev != b->st_dev || a->st_ino != b->st_ino || a->st_mode != b->st_mode ||
        a->st_ctime != b->st_ctime) {
        return false;
    }
#if defined(__APPLE__)
    return a->st_ctimespec.tv_nsec == b->st_ctimespec.tv_nsec;
#else
    return a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
#endif
}

static DwError dw_live_visit(DwSegStack *path, int parent, dev_t device,
                             uint32_t depth, uint32_t *remaining) {
    const char *name = path->segs[path->count - 1u].ptr;
    struct stat before;
    if (fstatat(parent, name, &before, AT_SYMLINK_NOFOLLOW) != 0) {
        return dw_live_errno();
    }
    if (S_ISLNK(before.st_mode)) {
        /* AT_SYMLINK_NOFOLLOW inspected the entry itself. Never open it. */
        return depth == 0u || before.st_dev != device || dw_link_name_protected(path)
                   ? DW_ERR_SAFETY_BLOCKED : DW_OK;
    }
    bool directory = S_ISDIR(before.st_mode);
    if ((!directory && !S_ISREG(before.st_mode)) || before.st_dev != device) {
        return DW_ERR_SAFETY_BLOCKED;
    }
#if defined(__APPLE__)
    if ((before.st_flags & (SF_DATALESS | SF_FIRMLINK)) != 0u) {
        return DW_ERR_SAFETY_BLOCKED;
    }
#endif
    if (dw_live_protected(path, directory)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (!directory) {
        return DW_OK;
    }

    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return dw_live_errno();
    }
    struct stat actual;
    if (fstat(fd, &actual) != 0 || !dw_live_same(&before, &actual)) {
        (void)close(fd);
        return DW_ERR_IO;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) {
        DwError err = dw_live_errno();
        (void)close(fd);
        return err;
    }

    DwError err = DW_OK;
    while (err == DW_OK) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) {
                err = dw_live_errno();
            }
            break;
        }
        const char *child = entry->d_name;
        if (!strcmp(child, ".") || !strcmp(child, "..")) {
            continue;
        }
        if (!*remaining || depth >= DW_LIVE_MAX_DEPTH) {
            err = DW_ERR_SAFETY_BLOCKED;
            break;
        }
        --*remaining;
        size_t len = path->norm_len;
        uint32_t count = path->count;
        dw_seg_stack_push(path, child, strlen(child));
        err = path->overflow_depth ? DW_ERR_SAFETY_BLOCKED
                                   : dw_live_visit(path, fd, device, depth + 1u, remaining);
        dw_seg_stack_pop(path, len, count, 0u);
    }
    if (closedir(dir) != 0 && err == DW_OK) {
        err = DW_ERR_IO;
    }
    if (err == DW_OK && (fstatat(parent, name, &actual, AT_SYMLINK_NOFOLLOW) != 0 ||
                         !dw_live_same(&before, &actual))) {
        err = DW_ERR_IO;
    }
    return err;
}

static DwError dw_live_inspect(DwSegStack *path) {
    int parent = -1;
    DwError err = dw_live_parent(path, &parent);
    if (err != DW_OK) {
        return err;
    }
    struct stat st;
    uint32_t remaining = DW_LIVE_MAX_ENTRIES;
    err = fstat(parent, &st) == 0 ? dw_live_visit(path, parent, st.st_dev, 0u, &remaining)
                                  : dw_live_errno();
    return close(parent) == 0 ? err : DW_ERR_IO;
}
#else
/* Keep one extended UTF-16 path for the entire walk. Each level restores
 * its parent's terminator before returning. Only a child entry identified by
 * enumeration as a symlink or junction can be skipped without opening it. */
static DwError dw_live_visit(DwSegStack *path, wchar_t *wide, size_t length,
                             uint32_t depth, uint32_t *remaining) {
    DWORD attrs = GetFileAttributesW(wide);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return DW_ERR_IO;
    }
    bool directory = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u;
    if ((attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_DEVICE)) ||
        dw_live_protected(path, directory)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (!directory) {
        return DW_OK;
    }
    HANDLE folder = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS |
                                FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (folder == INVALID_HANDLE_VALUE) {
        return DW_ERR_IO;
    }
    BY_HANDLE_FILE_INFORMATION before;
    if (!GetFileInformationByHandle(folder, &before) ||
        (before.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        (void)CloseHandle(folder);
        return DW_ERR_IO;
    }
    wcscpy(wide + length, L"\\*");
    WIN32_FIND_DATAW entry;
    HANDLE search = FindFirstFileW(wide, &entry);
    DwError err = DW_OK;
    if (search == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) {
            err = DW_ERR_IO;
        }
    } else {
        do {
            if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) {
                continue;
            }
            if (!*remaining || depth >= DW_LIVE_MAX_DEPTH) {
                err = DW_ERR_SAFETY_BLOCKED;
                break;
            }
            --*remaining;
            char child[DW_NAME_MAX];
            int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.cFileName,
                                        -1, child, (int)sizeof(child), NULL, NULL);
            if (n <= 1) {
                err = DW_ERR_IO;
                break;
            }
            size_t len = path->norm_len;
            uint32_t count = path->count;
            dw_seg_stack_push(path, child, (size_t)n - 1u);
            if (path->overflow_depth) {
                err = DW_ERR_SAFETY_BLOCKED;
            } else if ((entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
                if ((entry.dwReserved0 != IO_REPARSE_TAG_SYMLINK &&
                     entry.dwReserved0 != IO_REPARSE_TAG_MOUNT_POINT) ||
                    dw_link_name_protected(path)) {
                    err = DW_ERR_SAFETY_BLOCKED;
                }
            } else {
                wcscpy(wide + length + 1u, entry.cFileName);
                err = dw_live_visit(path, wide, length + 1u + wcslen(entry.cFileName),
                                    depth + 1u, remaining);
            }
            dw_seg_stack_pop(path, len, count, 0u);
            if (err != DW_OK) {
                break;
            }
        } while (FindNextFileW(search, &entry));
        if (err == DW_OK && GetLastError() != ERROR_NO_MORE_FILES) {
            err = DW_ERR_IO;
        }
        if (!FindClose(search)) {
            err = DW_ERR_IO;
        }
    }
    wide[length] = L'\0';
    BY_HANDLE_FILE_INFORMATION after;
    if (!GetFileInformationByHandle(folder, &after) ||
        CompareFileTime(&before.ftLastWriteTime, &after.ftLastWriteTime) != 0) {
        err = DW_ERR_IO;
    }
    return CloseHandle(folder) ? err : DW_ERR_IO;
}

static DwError dw_live_inspect(DwSegStack *path) {
    bool unc = strncmp(path->norm_path, "//", 2u) == 0;
    if (unc && path->count < 3u) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    /* UTF-16 never uses more code units than the validated UTF-8 byte
     * length. Allow extra space for the extended prefix and search mask. */
    wchar_t wide[DW_PATH_MAX + 12u];
    wcscpy(wide, unc ? L"\\\\?\\UNC\\" : L"\\\\?\\");
    size_t prefix = wcslen(wide);
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path->norm_path + (unc ? 2 : 0),
                                -1, wide + prefix, DW_PATH_MAX);
    if (n <= 0) {
        return DW_ERR_IO;
    }
    unsigned skip = unc ? 2u : 0u;
    for (wchar_t *p = wide + prefix; *p; ++p) {
        if (*p != L'/') {
            continue;
        }
        if (skip) {
            --skip;
        } else if (!unc && p == wide + prefix + 2) {
            /* Drive root. */
        } else {
            *p = L'\0';
            DWORD attrs = GetFileAttributesW(wide);
            if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                return DW_ERR_SAFETY_BLOCKED;
            }
        }
        *p = L'\\';
    }
    uint32_t remaining = DW_LIVE_MAX_ENTRIES;
    return dw_live_visit(path, wide, wcslen(wide), 0u, &remaining);
}
#endif

DwError dw_classifier_verify_live_cleanup_target(const char *path, bool verify_git_untracked) {
    if (!path || !*path || strlen(path) >= DW_PATH_MAX) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    DwSegStack target;
    dw_seg_stack_init(&target, path);
    if (!target.count || target.overflow_depth) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    char *full = target.norm_path;
#if defined(_WIN32)
    bool drive = ((full[0] >= 'A' && full[0] <= 'Z') || (full[0] >= 'a' && full[0] <= 'z')) &&
                 full[1] == ':' && full[2] == '/';
    if ((!drive && strncmp(full, "//", 2u) != 0) || strchr(full + (drive ? 2 : 0), ':') ||
        strncmp(full, "//?/", 4u) == 0 || strstr(full + (drive ? 0 : 2), "//")) {
        return DW_ERR_SAFETY_BLOCKED;
    }
#else
    if (full[0] != '/' || strstr(full, "//")) {
        return DW_ERR_SAFETY_BLOCKED;
    }
#if defined(__APPLE__)
    /* /tmp is the standard spelling of /private/tmp on macOS. Resolve only
     * this system alias, never arbitrary caller-supplied links. */
    if (!strncmp(full, "/tmp/", 5u)) {
        char expanded[DW_PATH_MAX];
        int n = snprintf(expanded, sizeof(expanded), "/private%s", full);
        if (n < 0 || (size_t)n >= sizeof(expanded)) {
            return DW_ERR_SAFETY_BLOCKED;
        }
        dw_seg_stack_init(&target, expanded);
    }
#endif
#endif
    for (uint32_t i = 0u; i < target.count; ++i) {
        const DwPathSeg *part = &target.segs[i];
        if (dw_mem_eq_str(part->ptr, part->len, ".") || dw_mem_eq_str(part->ptr, part->len, "..") ||
            dw_mem_ieq_str(part->ptr, part->len, ".git")) {
            return DW_ERR_SAFETY_BLOCKED;
        }
    }
    if (target.overflow_depth || dw_platform_is_protected_path(full)) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    DwError err = dw_live_inspect(&target);
    if (err != DW_OK || !verify_git_untracked) {
        return err;
    }

    /* Query from the parent so a file, a directory and a Git submodule all
     * use the containing checkout's index. The pathspec is one literal name. */
    char *leaf = strrchr(full, '/');
    if (!leaf || !leaf[1]) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (leaf == full) {
        return dw_verify_git_untracked("/", leaf + 1);
    }
#if defined(_WIN32)
    if (drive && leaf == full + 2) {
        return DW_ERR_SAFETY_BLOCKED;
    }
#endif
    *leaf = '\0';
    return dw_verify_git_untracked(full, leaf + 1);
}

/* Check if a directory directly contains a protected secret child. */
static bool dw_dir_has_direct_secret(const DwTree *tree, DwNodeId dir_id) {
    DwNodeId child = dw_tree_first_child(tree, dir_id);
    while (child != DW_NODE_NONE && child < tree->count) {
        if ((dw_tree_flags(tree, child) & DW_FLAG_DELETED) == 0u) {
            bool c_is_dir = (dw_tree_flags(tree, child) & DW_FLAG_DIR) != 0u;
            size_t clen = 0;
            const char *cname = dw_safe_node_name(tree, child, &clen);
            if (dw_is_protected_secret_name(cname, clen, c_is_dir)) {
                return true;
            }
        }
        child = dw_tree_next_sibling(tree, child);
    }
    return false;
}

/* ============================================================================
 * Direct Node Rule Matching
 * ============================================================================
 */

typedef struct DwRuleMatch {
    uint16_t rule_id;
    bool is_manifest_paired;
    bool allow_override_parent_review;
    char custom_display[128];
    char custom_reason[DW_REASON_MAX];
    const char *custom_cli;
    const char *path_prefix;
    const char *path_suffix;
    char custom_proc[64];
} DwRuleMatch;

static bool dw_is_electron_cache_dir(const char *name, size_t len) {
    return dw_mem_eq_str(name, len, "Cache") ||
           dw_mem_eq_str(name, len, "Cache.noindex") ||
           dw_mem_eq_str(name, len, "Code Cache") ||
           dw_mem_eq_str(name, len, "CachedData") ||
           dw_mem_eq_str(name, len, "CachedExtensions") ||
           dw_mem_eq_str(name, len, "CachedExtensionVSIXs") ||
           dw_mem_eq_str(name, len, "GPUCache") ||
           dw_mem_eq_str(name, len, "GPUPersistentCache") ||
           dw_mem_eq_str(name, len, "DawnGraphiteCache") ||
           dw_mem_eq_str(name, len, "GraphiteDawnCache") ||
           dw_mem_eq_str(name, len, "DawnWebGPUCache") ||
           dw_mem_eq_str(name, len, "logs");
}

static bool dw_match_node_rule(const DwTree *tree,
                               DwNodeId node_id,
                               const DwSegStack *st,
                               DwRuleMatch *out) {
    memset(out, 0, sizeof(*out));
    const DwPathSeg *tip = dw_seg_back(st, 0u);
    if (!tip || tip->len == 0) {
        return false;
    }

    uint32_t flags = dw_tree_flags(tree, node_id);
    bool is_dir = (flags & DW_FLAG_DIR) != 0u;
    const char *name = tip->ptr;
    size_t len = tip->len;
    DwNodeId parent_id = dw_tree_parent(tree, node_id);

    if (dw_is_protected_secret_name(name, len, is_dir)) {
        out->rule_id = DW_RULE_PROTECTED_SECRET;
        return true;
    }
    if (dw_is_protected_agent_config(st, is_dir)) {
        out->rule_id = DW_RULE_PROTECTED_AGENT_CONFIG;
        return true;
    }

    /* ------------------------------------------------------------------
     * 2. Agentic-Era Caches & Reviewable State
     *    (Evaluated before generic Library/Caches so agent rules win.)
     * ------------------------------------------------------------------ */

    /* Claude Code & Claude Desktop */
    if (dw_seg_suffix2(st, ".claude", "debug") && is_dir) {
        out->rule_id = DW_RULE_CLAUDE_DEBUG;
        return true;
    }
    if (dw_seg_suffix2(st, ".claude", "shell-snapshots") && is_dir) {
        out->rule_id = DW_RULE_CLAUDE_SHELL_SNAPSHOTS;
        return true;
    }
    if (dw_seg_suffix2(st, ".claude", "paste-cache") && is_dir) {
        out->rule_id = DW_RULE_CLAUDE_PASTE_CACHE;
        return true;
    }
    if ((dw_seg_suffix3(st, "Library", "Caches", "claude-cli-nodejs") ||
         (dw_seg_suffix2(st, "Caches", "claude-cli-nodejs") && !dw_seg_has_ancestor(st, "System")) ||
         dw_seg_suffix2(st, ".cache", "claude-cli-nodejs")) &&
        is_dir) {
        out->rule_id = DW_RULE_CLAUDE_CLI_CACHE;
        return true;
    }
    if ((dw_seg_suffix3(st, "Library", "Logs", "Claude") ||
         (dw_seg_suffix2(st, "Logs", "Claude") && !dw_seg_has_ancestor(st, "System"))) &&
        is_dir) {
        out->rule_id = DW_RULE_CLAUDE_DESKTOP_LOGS;
        return true;
    }
    if (dw_seg_suffix3(st, "Application Support", "Claude", "vm_bundles") ||
        dw_seg_suffix2(st, "Claude", "vm_bundles") ||
        dw_seg_suffix3(st, "Application Support", "Claude", "claude-code-vm") ||
        dw_seg_suffix2(st, "Claude", "claude-code-vm") ||
        dw_mem_ieq_str(name, len, "claudevm.bundle") ||
        (!is_dir &&
         (dw_mem_ieq_str(name, len, "rootfs.img") ||
          dw_mem_ieq_str(name, len, "rootfs.img.zst") ||
          dw_mem_ieq_str(name, len, "sessiondata.img")) &&
         dw_seg_has_ancestor(st, "Claude") &&
         (dw_seg_has_ancestor(st, "vm_bundles") ||
          dw_seg_has_ancestor(st, "claude-code-vm") ||
          dw_seg_has_ancestor(st, "claudevm.bundle")))) {
        out->rule_id = DW_RULE_CLAUDE_VM_BUNDLE;
        if (dw_mem_eq_str(name, len, "claude-code-vm")) {
            out->custom_cli = "rm -rf ~/Library/Application\\ Support/Claude/claude-code-vm";
        }
        return true;
    }
    if (dw_seg_eq(st, 1u, "Claude") &&
        dw_seg_eq(st, 2u, "Application Support") &&
        is_dir &&
        (dw_is_electron_cache_dir(name, len) || dw_mem_eq_str(name, len, "Crashpad"))) {
        out->rule_id = DW_RULE_CLAUDE_DESKTOP_CACHE;
        return true;
    }
    if (dw_seg_suffix2(st, ".claude", "projects") && is_dir) {
        out->rule_id = DW_RULE_CLAUDE_PROJECTS;
        return true;
    }
    if (dw_seg_suffix2(st, ".claude", "file-history") && is_dir) {
        out->rule_id = DW_RULE_CLAUDE_FILE_HISTORY;
        return true;
    }
    if (dw_seg_suffix2(st, ".claude", "history.jsonl") && !is_dir) {
        out->rule_id = DW_RULE_CLAUDE_HISTORY_JSONL;
        return true;
    }
    if (!is_dir && dw_mem_eq_str(name, len, ".claude.json")) {
        out->rule_id = DW_RULE_CLAUDE_STATE_JSON;
        return true;
    }

    /* OpenAI Codex & ChatGPT macOS App */
    if ((dw_seg_suffix3(st, "Codex", "Crashpad", "pending") ||
         dw_seg_suffix3(st, "Codex", "Crashpad", "completed")) &&
        is_dir) {
        out->rule_id = DW_RULE_CODEX_CRASHPAD;
        return true;
    }
    if (dw_seg_eq(st, 1u, "Codex") &&
        (dw_seg_eq(st, 2u, "Application Support") || dw_seg_eq(st, 2u, "Caches")) &&
        is_dir &&
        (dw_is_electron_cache_dir(name, len) ||
         dw_mem_ieq_str(name, len, "Sparkle") ||
         dw_mem_ieq_str(name, len, "daemons") ||
         dw_mem_ieq_str(name, len, "old_daemons") ||
         dw_mem_ieq_str(name, len, "runtimes") ||
         dw_mem_ieq_str(name, len, "updates") ||
         dw_mem_ieq_str(name, len, "marketplace"))) {
        out->rule_id = DW_RULE_CODEX_STAGING_CACHE;
        return true;
    }
    if ((dw_seg_suffix3(st, "Library", "Caches", "com.openai.codex") ||
         dw_seg_suffix3(st, "Library", "Caches", "Codex")) &&
        is_dir) {
        out->rule_id = DW_RULE_CODEX_STAGING_CACHE;
        return true;
    }
    if ((dw_seg_suffix3(st, "Library", "Caches", "com.openai.chat") ||
         (dw_seg_suffix2(st, "Caches", "com.openai.chat") && !dw_seg_has_ancestor(st, "System"))) &&
        is_dir) {
        out->rule_id = DW_RULE_CHATGPT_CACHE;
        return true;
    }
    if ((dw_seg_suffix3(st, "Library", "Application Support", "com.openai.chat") ||
         (dw_seg_suffix2(st, "Application Support", "com.openai.chat") && !dw_seg_has_ancestor(st, "System"))) &&
        is_dir) {
        out->rule_id = DW_RULE_CHATGPT_APP_SUPPORT;
        return true;
    }
    if (dw_seg_suffix2(st, ".codex", "sessions") && is_dir) {
        out->rule_id = DW_RULE_CODEX_SESSIONS;
        return true;
    }
    if (dw_seg_suffix2(st, ".codex", "archived_sessions") && is_dir) {
        out->rule_id = DW_RULE_CODEX_ARCHIVED_SESSIONS;
        return true;
    }
    if (!is_dir && dw_seg_has_ancestor(st, ".codex")) {
        if ((dw_mem_istarts_with(name, len, "logs_") || dw_mem_ieq_str(name, len, "logs.sqlite")) &&
            dw_mem_icontains(name, len, ".sqlite")) {
            out->rule_id = DW_RULE_CODEX_LOGS_SQLITE;
            out->path_prefix = "sqlite3 ";
            out->path_suffix = " 'VACUUM;'";
            return true;
        }
        if ((dw_mem_istarts_with(name, len, "state_") || dw_mem_ieq_str(name, len, "state.sqlite")) &&
            dw_mem_icontains(name, len, ".sqlite")) {
            out->rule_id = DW_RULE_CODEX_STATE_SQLITE;
            out->path_prefix = "sqlite3 ";
            out->path_suffix = " 'VACUUM;'";
            return true;
        }
    }

    /* Antigravity & Gemini CLI */
    if (dw_seg_suffix2(st, ".gemini", "antigravity-browser-profile") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_BROWSER_PROF;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity", "browser_recordings") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_RECORDINGS;
        return true;
    }
    if (dw_seg_suffix2(st, ".gemini", "tmp") && is_dir) {
        out->rule_id = DW_RULE_GEMINI_TMP_CACHE;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity", "brain") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_BRAIN;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity", "conversations") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CONVERSATIONS;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity", "code_tracker") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CODE_TRACKER;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity", "implicit") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_IMPLICIT;
        return true;
    }

    /* Antigravity CLI (~/.gemini/antigravity-cli) */
    if (dw_seg_suffix3(st, ".gemini", "antigravity-cli", "conversations") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_CONVERSATIONS;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity-cli", "brain") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_ARTIFACTS;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity-cli", "browser_recordings") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_RECORDINGS;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity-cli", "tmp") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_TMP;
        return true;
    }
    if (dw_seg_suffix3(st, ".gemini", "antigravity-cli", "cache") && is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_CACHE;
        return true;
    }
    if ((dw_seg_suffix3(st, ".gemini", "antigravity-cli", "log") ||
         dw_seg_suffix3(st, ".gemini", "antigravity-cli", "crashes")) &&
        is_dir) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_LOGS;
        if (dw_mem_eq_str(name, len, "crashes")) {
            out->custom_cli = "rm -rf ~/.gemini/antigravity-cli/crashes";
        }
        return true;
    }
    if ((is_dir &&
         (dw_seg_suffix3(st, ".gemini", "antigravity-cli", "implicit") ||
          dw_seg_suffix3(st, ".gemini", "antigravity-cli", "code_tracker"))) ||
        (!is_dir && dw_seg_eq(st, 1u, "antigravity-cli") && dw_seg_eq(st, 2u, ".gemini") &&
         (dw_mem_starts_with(name, len, "conversation_summaries.db") ||
          dw_mem_eq_str(name, len, "history.jsonl")))) {
        out->rule_id = DW_RULE_ANTIGRAVITY_CLI_STATE;
        return true;
    }

    /* Cursor & Windsurf (Codeium) */
    if (dw_seg_suffix4(st, ".codeium", "windsurf", "cascade", ".cache") && is_dir) {
        out->rule_id = DW_RULE_WINDSURF_CASCADE_CACHE;
        out->allow_override_parent_review = true;
        return true;
    }
    if (dw_seg_suffix3(st, ".codeium", "windsurf", "cascade") && is_dir) {
        out->rule_id = DW_RULE_WINDSURF_CASCADE_STATE;
        return true;
    }
    if (is_dir &&
        (dw_seg_eq(st, 1u, "Cursor") ||
         (dw_seg_eq(st, 2u, "Cursor") && dw_seg_eq(st, 1u, "Crashpad")))) {
        bool parent_is_git = (parent_id != DW_NODE_NONE &&
                              ((dw_tree_flags(tree, parent_id) & (DW_FLAG_GIT_REPO | DW_FLAG_GIT_WORKTREE)) != 0u));
        bool in_app_dir = dw_seg_has_ancestor(st, "Application Support") ||
                          dw_seg_has_ancestor(st, ".config") ||
                          dw_seg_has_ancestor(st, "Library");
        if (!parent_is_git) {
            if ((dw_seg_eq(st, 1u, "Cursor") && dw_is_electron_cache_dir(name, len) &&
                 (in_app_dir || !dw_mem_eq_str(name, len, "logs") ||
                  dw_parent_has_sibling(tree, parent_id, "Cache") ||
                  dw_parent_has_sibling(tree, parent_id, "User"))) ||
                (dw_seg_eq(st, 1u, "Crashpad") &&
                 (dw_mem_eq_str(name, len, "completed") || dw_mem_eq_str(name, len, "pending")))) {
                out->rule_id = DW_RULE_CURSOR_CACHE;
                return true;
            }
        }
    }
    if (is_dir &&
        (dw_seg_eq(st, 1u, "Windsurf") ||
         (dw_seg_eq(st, 2u, "Windsurf") && dw_seg_eq(st, 1u, "Crashpad")))) {
        bool parent_is_git = (parent_id != DW_NODE_NONE &&
                              ((dw_tree_flags(tree, parent_id) & (DW_FLAG_GIT_REPO | DW_FLAG_GIT_WORKTREE)) != 0u));
        bool in_app_dir = dw_seg_has_ancestor(st, "Application Support") ||
                          dw_seg_has_ancestor(st, ".config") ||
                          dw_seg_has_ancestor(st, "Library");
        if (!parent_is_git) {
            if ((dw_seg_eq(st, 1u, "Windsurf") && dw_is_electron_cache_dir(name, len) &&
                 (in_app_dir || !dw_mem_eq_str(name, len, "logs") ||
                  dw_parent_has_sibling(tree, parent_id, "Cache") ||
                  dw_parent_has_sibling(tree, parent_id, "User"))) ||
                (dw_seg_eq(st, 1u, "Crashpad") &&
                 (dw_mem_eq_str(name, len, "completed") || dw_mem_eq_str(name, len, "pending")))) {
                out->rule_id = DW_RULE_WINDSURF_CACHE;
                return true;
            }
        }
    }
    if (is_dir && dw_mem_eq_str(name, len, "workspaceStorage")) {
        if (dw_seg_has_ancestor(st, "Cursor")) {
            out->rule_id = DW_RULE_CURSOR_WORKSPACE_STORAGE;
            return true;
        }
        if (dw_seg_has_ancestor(st, "Windsurf")) {
            out->rule_id = DW_RULE_WINDSURF_WORKSPACE_STOR;
            return true;
        }
        if (dw_seg_eq(st, 1u, "User")) {
            out->rule_id = DW_RULE_CURSOR_WORKSPACE_STORAGE;
            dw_copy_str(out->custom_display, sizeof(out->custom_display), "Editor Workspace Storage");
            return true;
        }
    }
    if (!is_dir && dw_seg_eq(st, 1u, "globalStorage")) {
        bool is_vscdb = dw_mem_eq_str(name, len, "state.vscdb") ||
                        dw_mem_eq_str(name, len, "state.vscdb-wal") ||
                        dw_mem_eq_str(name, len, "state.vscdb.backup");
        bool is_ai_track = dw_mem_eq_str(name, len, "ai-code-tracking.db") ||
                           dw_mem_eq_str(name, len, "ai-code-tracking.db-wal");
        if (dw_seg_has_ancestor(st, "Windsurf")) {
            if (is_vscdb) {
                out->rule_id = DW_RULE_WINDSURF_STATE_VSCDB;
                return true;
            }
            if (is_ai_track) {
                out->rule_id = DW_RULE_CURSOR_AI_TRACKING_DB;
                dw_copy_str(out->custom_display, sizeof(out->custom_display), "Windsurf AI Code Tracking DB");
                dw_copy_str(out->custom_proc, sizeof(out->custom_proc), "Windsurf");
                return true;
            }
        } else if (dw_seg_has_ancestor(st, "Cursor") || is_vscdb || is_ai_track) {
            if (is_vscdb) {
                out->rule_id = DW_RULE_CURSOR_STATE_VSCDB;
                return true;
            }
            if (is_ai_track) {
                out->rule_id = DW_RULE_CURSOR_AI_TRACKING_DB;
                return true;
            }
        }
    }
    if (!is_dir &&
        (dw_mem_eq_str(name, len, "ai-code-tracking.db") ||
         dw_mem_eq_str(name, len, "ai-code-tracking.db-wal")) &&
        (dw_seg_has_ancestor(st, "Cursor") || dw_seg_has_ancestor(st, "Windsurf") ||
         dw_seg_has_ancestor(st, ".cursor"))) {
        out->rule_id = DW_RULE_CURSOR_AI_TRACKING_DB;
        return true;
    }

    /* Aider */
    if (dw_mem_starts_with(name, len, ".aider.tags.cache.")) {
        out->rule_id = DW_RULE_AIDER_TAGS_CACHE;
        return true;
    }
    if (!is_dir && dw_mem_eq_str(name, len, ".aider.chat.history.md")) {
        out->rule_id = DW_RULE_AIDER_CHAT_HISTORY;
        return true;
    }

    /* ------------------------------------------------------------------
     * 3. Local LLM Weights (Tier 2 Caution)
     * ------------------------------------------------------------------ */
    if (dw_seg_suffix2(st, ".ollama", "models") && is_dir) {
        out->rule_id = DW_RULE_OLLAMA_MODELS;
        return true;
    }
    if (dw_seg_suffix3(st, ".cache", "huggingface", "hub") && is_dir) {
        out->rule_id = DW_RULE_HUGGINGFACE_HUB;
        return true;
    }
    if ((dw_seg_suffix3(st, ".cache", "huggingface", "xet") ||
         dw_seg_suffix2(st, ".cache", "hf_xet") ||
         dw_seg_suffix3(st, "Library", "Caches", "hf_xet") ||
         (dw_mem_eq_str(name, len, "hf_xet") && is_dir)) &&
        is_dir) {
        out->rule_id = DW_RULE_HUGGINGFACE_XET;
        return true;
    }
    if ((dw_seg_suffix2(st, ".lmstudio", "models") ||
         dw_seg_suffix2(st, ".cache", "lm-studio") ||
         dw_seg_suffix3(st, ".cache", "lm-studio", "models")) &&
        is_dir) {
        out->rule_id = DW_RULE_LMSTUDIO_MODELS;
        return true;
    }
    if ((dw_seg_suffix2(st, ".cache", "torch") ||
         dw_seg_suffix3(st, "Library", "Caches", "torch")) &&
        is_dir) {
        out->rule_id = DW_RULE_PYTORCH_CACHE;
        return true;
    }
    if ((dw_seg_suffix2(st, ".cache", "whisper") ||
         dw_seg_suffix3(st, "Library", "Caches", "whisper")) &&
        is_dir) {
        out->rule_id = DW_RULE_WHISPER_CACHE;
        return true;
    }

    /* ------------------------------------------------------------------
     * 4. Containers, VMs, & Browser Automation Binaries (Tier 2 Caution)
     * ------------------------------------------------------------------ */
    if ((is_dir &&
         (dw_seg_suffix3(st, "com.docker.docker", "Data", "vms") ||
          (dw_seg_has_ancestor(st, "com.docker.docker") &&
           (dw_seg_suffix3(st, "Data", "vms", "0") ||
            dw_seg_suffix3(st, "vms", "0", "data"))))) ||
        (!is_dir &&
         (dw_mem_eq_str(name, len, "Docker.raw") || dw_mem_eq_str(name, len, "Docker.qcow2")) &&
         (dw_seg_has_ancestor(st, "com.docker.docker") || dw_seg_has_ancestor(st, "vms")))) {
        out->rule_id = DW_RULE_DOCKER_RAW;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Containers", "dev.orbstack.OrbStack") ||
         dw_seg_suffix3(st, "Library", "Group Containers", "HUAQ24HBR6.dev.orbstack"))) {
        out->rule_id = DW_RULE_ORBSTACK_VM;
        return true;
    }
    if (is_dir &&
        dw_mem_eq_str(name, len, "OrbStack") &&
        (flags & DW_FLAG_GIT_REPO) == 0u &&
        (flags & DW_FLAG_GIT_WORKTREE) == 0u) {
        /* Match ~/OrbStack (Users/<u >/OrbStack, home/<u>/OrbStack, or test root child) */
        bool under_home = (dw_seg_eq(st, 2u, "Users") || dw_seg_eq(st, 2u, "home"));
        bool at_scan_top = (parent_id == DW_NODE_NONE || parent_id == 0u);
        if (under_home || at_scan_top) {
            out->rule_id = DW_RULE_ORBSTACK_VM;
            return true;
        }
    }
    if (is_dir &&
        (dw_seg_suffix2(st, ".lima", "colima") || dw_mem_eq_str(name, len, ".colima"))) {
        out->rule_id = DW_RULE_COLIMA_VM;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "ms-playwright") ||
         dw_seg_suffix2(st, ".cache", "ms-playwright") ||
         dw_mem_eq_str(name, len, "ms-playwright"))) {
        out->rule_id = DW_RULE_PLAYWRIGHT_BROWSERS;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "puppeteer") ||
         dw_seg_suffix2(st, ".cache", "puppeteer"))) {
        out->rule_id = DW_RULE_PUPPETEER_BROWSERS;
        return true;
    }

    /* ------------------------------------------------------------------
     * 5. Xcode, Apple Dev, & Global Developer Caches
     * ------------------------------------------------------------------ */
    if (is_dir &&
        (dw_seg_suffix4(st, "Library", "Developer", "Xcode", "Archives") ||
         dw_seg_suffix2(st, "Xcode", "Archives"))) {
        /* NEVER mark Xcode/Archives as Safe: holds release dSYMs */
        out->rule_id = DW_RULE_XCODE_ARCHIVES;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix4(st, "Library", "Developer", "Xcode", "DerivedData") ||
         dw_seg_suffix2(st, "Xcode", "DerivedData"))) {
        out->rule_id = DW_RULE_XCODE_DERIVED_DATA;
        return true;
    }
    if (is_dir &&
        dw_seg_eq(st, 1u, "Xcode") &&
        dw_mem_ends_with(name, len, "DeviceSupport")) {
        out->rule_id = DW_RULE_XCODE_DEVICE_SUPPORT;
        snprintf(out->custom_display, sizeof(out->custom_display), "Xcode %.*s", (int)len, name);
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix4(st, "Library", "Developer", "CoreSimulator", "Caches") ||
         dw_seg_suffix2(st, "CoreSimulator", "Caches"))) {
        out->rule_id = DW_RULE_CORESIMULATOR_CACHES;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix4(st, "Library", "Developer", "CoreSimulator", "Devices") ||
         dw_seg_suffix2(st, "CoreSimulator", "Devices"))) {
        out->rule_id = DW_RULE_CORESIMULATOR_DEVICES;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix4(st, "Library", "Developer", "CoreSimulator", "Images") ||
         dw_seg_suffix2(st, "CoreSimulator", "Images"))) {
        out->rule_id = DW_RULE_CORESIMULATOR_IMAGES;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "com.apple.dt.Xcode") ||
         (dw_seg_suffix2(st, "Caches", "com.apple.dt.Xcode") && !dw_seg_has_ancestor(st, "System")))) {
        out->rule_id = DW_RULE_XCODE_APP_CACHE;
        return true;
    }

    /* Homebrew */
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "Homebrew") ||
         (dw_seg_suffix2(st, "Caches", "Homebrew") && !dw_seg_has_ancestor(st, "System")) ||
         dw_seg_suffix2(st, ".cache", "homebrew"))) {
        out->rule_id = DW_RULE_HOMEBREW_CACHE;
        return true;
    }

    /* Python global caches */
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "uv") ||
         (dw_seg_suffix2(st, "Caches", "uv") && !dw_seg_has_ancestor(st, "System")) ||
         dw_seg_suffix2(st, ".cache", "uv"))) {
        out->rule_id = DW_RULE_UV_CACHE;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "pip") ||
         (dw_seg_suffix2(st, "Caches", "pip") && !dw_seg_has_ancestor(st, "System")) ||
         dw_seg_suffix2(st, ".cache", "pip"))) {
        out->rule_id = DW_RULE_PIP_CACHE;
        return true;
    }
    if (is_dir &&
        dw_mem_eq_str(name, len, "pkgs") &&
        (dw_seg_eq(st, 1u, ".conda") ||
         dw_seg_eq(st, 1u, "miniconda3") ||
         dw_seg_eq(st, 1u, "miniconda") ||
         dw_seg_eq(st, 1u, "anaconda3") ||
         dw_seg_eq(st, 1u, "anaconda") ||
         dw_seg_eq(st, 1u, "miniforge3") ||
         dw_seg_eq(st, 1u, "mambaforge") ||
         dw_seg_eq(st, 1u, "micromamba"))) {
        out->rule_id = DW_RULE_CONDA_PKGS;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "pypoetry") ||
         dw_seg_suffix2(st, ".cache", "pypoetry"))) {
        out->rule_id = DW_RULE_POETRY_CACHE;
        return true;
    }

    /* JS/TS global caches */
    if (is_dir &&
        (dw_mem_eq_str(name, len, ".npm") || dw_seg_suffix2(st, ".npm", "_cacache"))) {
        out->rule_id = DW_RULE_NPM_CACHE;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "pnpm", "store") ||
         dw_seg_suffix4(st, ".local", "share", "pnpm", "store") ||
         dw_mem_eq_str(name, len, ".pnpm-store"))) {
        out->rule_id = DW_RULE_PNPM_STORE;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "pnpm") ||
         dw_seg_suffix2(st, ".cache", "pnpm"))) {
        out->rule_id = DW_RULE_PNPM_CACHE;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "Yarn") ||
         dw_seg_suffix2(st, ".cache", "yarn") ||
         dw_seg_suffix3(st, ".yarn", "berry", "cache") ||
         dw_seg_suffix2(st, ".yarn", "cache"))) {
        out->rule_id = DW_RULE_YARN_CACHE;
        return true;
    }
    if (is_dir && dw_seg_suffix3(st, ".bun", "install", "cache")) {
        out->rule_id = DW_RULE_BUN_CACHE;
        return true;
    }

    /* Rust global caches */
    if (is_dir &&
        (dw_seg_suffix3(st, ".cargo", "registry", "cache") ||
         dw_seg_suffix3(st, ".cargo", "registry", "src"))) {
        out->rule_id = DW_RULE_CARGO_REGISTRY;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, ".cargo", "git", "checkouts") ||
         dw_seg_suffix3(st, ".cargo", "git", "db"))) {
        out->rule_id = DW_RULE_CARGO_GIT;
        return true;
    }
    if (is_dir && dw_seg_suffix2(st, ".rustup", "toolchains")) {
        out->rule_id = DW_RULE_RUSTUP_TOOLCHAINS;
        return true;
    }

    /* Go global caches */
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "go-build") ||
         (dw_seg_suffix2(st, "Caches", "go-build") && !dw_seg_has_ancestor(st, "System")) ||
         dw_seg_suffix2(st, ".cache", "go-build"))) {
        out->rule_id = DW_RULE_GO_BUILD_CACHE;
        return true;
    }
    if (is_dir && dw_seg_suffix3(st, "go", "pkg", "mod")) {
        out->rule_id = DW_RULE_GO_MOD_CACHE;
        return true;
    }

    /* JVM / Bazel / CocoaPods / SwiftPM / VS Code */
    if (is_dir &&
        (dw_seg_suffix2(st, ".gradle", "caches") ||
         dw_seg_suffix2(st, ".gradle", "wrapper") ||
         dw_seg_suffix3(st, ".gradle", "wrapper", "dists") ||
         dw_seg_suffix2(st, ".gradle", "daemon"))) {
        out->rule_id = DW_RULE_GRADLE_GLOBAL_CACHE;
        return true;
    }
    if (is_dir && dw_seg_suffix2(st, ".m2", "repository")) {
        out->rule_id = DW_RULE_MAVEN_REPO_CACHE;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "bazel") ||
         dw_seg_suffix2(st, ".cache", "bazel") ||
         (dw_seg_eq(st, 2u, "var") && dw_seg_eq(st, 1u, "tmp") &&
          dw_mem_starts_with(name, len, "_bazel_")))) {
        out->rule_id = DW_RULE_BAZEL_CACHE;
        return true;
    }
    if (is_dir && dw_seg_suffix3(st, "Library", "Caches", "CocoaPods")) {
        out->rule_id = DW_RULE_COCOAPODS_CACHE;
        return true;
    }
    if (is_dir &&
        (dw_seg_suffix3(st, "Library", "Caches", "org.swift.swiftpm") ||
         dw_seg_suffix2(st, ".cache", "org.swift.swiftpm"))) {
        out->rule_id = DW_RULE_SWIFTPM_CACHE;
        return true;
    }
    if (is_dir &&
        (dw_seg_eq(st, 1u, "Code") ||
         (dw_seg_eq(st, 2u, "Code") && dw_seg_eq(st, 1u, "Crashpad"))) &&
        (dw_seg_has_ancestor(st, "Application Support") || dw_seg_has_ancestor(st, ".config"))) {
        if ((dw_seg_eq(st, 1u, "Code") && dw_is_electron_cache_dir(name, len)) ||
            (dw_seg_eq(st, 1u, "Crashpad") &&
             (dw_mem_eq_str(name, len, "completed") || dw_mem_eq_str(name, len, "pending")))) {
            out->rule_id = DW_RULE_VSCODE_CACHE;
            return true;
        }
    }

    /* ------------------------------------------------------------------
     * 6. Guarded ~/Library/Caches/<entry> (Exclude /System/Library/Caches)
     * ------------------------------------------------------------------ */
    if (is_dir &&
        dw_seg_eq(st, 1u, "Caches") &&
        dw_seg_eq(st, 2u, "Library") &&
        !dw_is_system_library_path(st, 2u)) {
        if (dw_mem_ieq_str(name, len, "CloudKit") ||
            dw_mem_ieq_str(name, len, "com.apple.bird") ||
            dw_mem_istarts_with(name, len, "com.apple.icloud")) {
            out->rule_id = DW_RULE_USER_LIBRARY_CLOUD_CACHE;
            snprintf(out->custom_display, sizeof(out->custom_display), "Cloud Cache (%.*s)", (int)len, name);
            return true;
        }
        /* Guard against accidentally marking a cache dir with direct secrets as Safe */
        if (!dw_dir_has_direct_secret(tree, node_id)) {
            out->rule_id = DW_RULE_USER_LIBRARY_CACHE;
            snprintf(out->custom_display, sizeof(out->custom_display), "App Cache (%.*s)", (int)len, name);
            const char *guessed = dw_guess_library_cache_process(
                name, len, out->custom_proc, sizeof(out->custom_proc));
            if (guessed && guessed != out->custom_proc) {
                dw_copy_str(out->custom_proc, sizeof(out->custom_proc), guessed);
            }
            return true;
        }
    }

    /* ------------------------------------------------------------------
     * 7. Manifest-Paired Project Build Artifacts
     *    (Requires verified sibling manifest in parent_id inside DwTree.)
     * ------------------------------------------------------------------ */
    const DwPathSeg *parent_seg = dw_seg_back(st, 1u);

    if (is_dir && parent_id != DW_NODE_NONE) {
        if (dw_mem_eq_str(name, len, "node_modules") &&
            dw_parent_has_sibling(tree, parent_id, "package.json")) {
            out->rule_id = DW_RULE_PROJ_NODE_MODULES;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "Node Modules (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            const char *reinstall = dw_detect_js_lockfile_cmd(tree, parent_id);
            if (reinstall) {
                dw_copy_str(out->custom_reason, sizeof(out->custom_reason),
                            "Regenerable Node Dependencies Beside package.json And Lockfile");
            }
            out->path_prefix = "rm -rf ";
            return true;
        }

        if (dw_mem_eq_str(name, len, "target")) {
            if (dw_parent_has_sibling(tree, parent_id, "Cargo.toml")) {
                out->rule_id = DW_RULE_PROJ_RUST_TARGET;
                out->is_manifest_paired = true;
                if (parent_seg && parent_seg->len > 0) {
                    snprintf(out->custom_display, sizeof(out->custom_display),
                             "Rust Target (%.*s)", (int)parent_seg->len, parent_seg->ptr);
                }
                return true;
            }
            if (dw_parent_has_sibling(tree, parent_id, "pom.xml")) {
                out->rule_id = DW_RULE_PROJ_MAVEN_TARGET;
                out->is_manifest_paired = true;
                if (parent_seg && parent_seg->len > 0) {
                    snprintf(out->custom_display, sizeof(out->custom_display),
                             "Maven Target (%.*s)", (int)parent_seg->len, parent_seg->ptr);
                }
                return true;
            }
        }

        if ((dw_mem_eq_str(name, len, ".venv") || dw_mem_eq_str(name, len, "venv")) &&
            (dw_parent_has_sibling(tree, parent_id, "pyproject.toml") ||
             dw_parent_has_sibling(tree, parent_id, "requirements.txt") ||
             dw_parent_has_sibling(tree, parent_id, "setup.py") ||
             dw_parent_has_sibling(tree, parent_id, "Pipfile"))) {
            const char *py_lock = dw_detect_py_lockfile_cmd(tree, parent_id);
            out->is_manifest_paired = true;
            if (py_lock != NULL && !dw_dir_has_direct_secret(tree, node_id)) {
                out->rule_id = DW_RULE_PROJ_VENV_LOCKED;
                if (parent_seg && parent_seg->len > 0) {
                    snprintf(out->custom_display, sizeof(out->custom_display),
                             "Python Venv (%.*s)", (int)parent_seg->len, parent_seg->ptr);
                }
                out->path_prefix = "rm -rf ";
            } else {
                out->rule_id = DW_RULE_PROJ_VENV_UNLOCKED;
                if (parent_seg && parent_seg->len > 0) {
                    snprintf(out->custom_display, sizeof(out->custom_display),
                             "Python Venv (%.*s)", (int)parent_seg->len, parent_seg->ptr);
                }
            }
            return true;
        }

        if (dw_mem_eq_str(name, len, "Pods") &&
            dw_parent_has_sibling(tree, parent_id, "Podfile")) {
            out->rule_id = DW_RULE_PROJ_PODS;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "CocoaPods (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            out->path_prefix = "rm -rf ";
            return true;
        }

        if ((dw_mem_eq_str(name, len, ".next") ||
             dw_mem_eq_str(name, len, ".nuxt") ||
             dw_mem_eq_str(name, len, ".turbo") ||
             dw_mem_eq_str(name, len, ".vite") ||
             dw_mem_eq_str(name, len, ".parcel-cache") ||
             dw_mem_eq_str(name, len, ".svelte-kit") ||
             dw_mem_eq_str(name, len, ".astro")) &&
            dw_parent_has_sibling(tree, parent_id, "package.json")) {
            out->rule_id = DW_RULE_PROJ_JS_BUILD_CACHE;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "Frontend Cache %.*s (%.*s)",
                         (int)len, name,
                         (int)parent_seg->len, parent_seg->ptr);
            }
            out->path_prefix = "rm -rf ";
            return true;
        }

        if ((dw_mem_eq_str(name, len, ".gradle") || dw_mem_eq_str(name, len, "build")) &&
            (dw_parent_has_sibling(tree, parent_id, "build.gradle") ||
             dw_parent_has_sibling(tree, parent_id, "build.gradle.kts") ||
             dw_parent_has_sibling(tree, parent_id, "settings.gradle") ||
             dw_parent_has_sibling(tree, parent_id, "settings.gradle.kts"))) {
            out->rule_id = DW_RULE_PROJ_GRADLE_BUILD;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "Gradle Build (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            return true;
        }

        if (dw_mem_eq_str(name, len, ".build") &&
            dw_parent_has_sibling(tree, parent_id, "Package.swift")) {
            out->rule_id = DW_RULE_PROJ_SWIFTPM_BUILD;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "SwiftPM Build (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            return true;
        }

        if ((dw_mem_eq_str(name, len, "zig-cache") ||
             dw_mem_eq_str(name, len, ".zig-cache") ||
             dw_mem_eq_str(name, len, "zig-out")) &&
            dw_parent_has_sibling(tree, parent_id, "build.zig")) {
            out->rule_id = DW_RULE_PROJ_ZIG_BUILD;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "Zig Build (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            out->path_prefix = "rm -rf ";
            return true;
        }

        if (dw_mem_eq_str(name, len, "_build") &&
            dw_parent_has_sibling(tree, parent_id, "mix.exs")) {
            out->rule_id = DW_RULE_PROJ_ELIXIR_BUILD;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "Mix Build (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            return true;
        }

        if (dw_mem_starts_with(name, len, "cmake-build-") &&
            dw_parent_has_sibling(tree, parent_id, "CMakeLists.txt")) {
            out->rule_id = DW_RULE_PROJ_CMAKE_BUILD;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "CMake Build (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            out->path_prefix = "rm -rf ";
            return true;
        }

        if ((dw_mem_eq_str(name, len, "dist") || dw_mem_eq_str(name, len, "out")) &&
            dw_parent_has_sibling(tree, parent_id, "package.json")) {
            out->rule_id = DW_RULE_PROJ_DIST_OUTPUT;
            out->is_manifest_paired = true;
            if (parent_seg && parent_seg->len > 0) {
                snprintf(out->custom_display, sizeof(out->custom_display),
                         "Dist Output (%.*s)", (int)parent_seg->len, parent_seg->ptr);
            }
            return true;
        }
    }

    /* Terraform / OpenTofu provider binary directories (roll up cleanly under .terraform) */
    if (is_dir) {
        if (dw_mem_eq_str(name, len, ".terraform") &&
            (dw_parent_has_sibling(tree, node_id, "providers") ||
             dw_parent_has_sibling(tree, node_id, "modules") ||
             (parent_id != DW_NODE_NONE &&
              (dw_parent_has_sibling(tree, parent_id, ".terraform.lock.hcl") ||
               dw_parent_has_file_ext(tree, parent_id, ".tf")))) &&
            !dw_dir_has_direct_secret(tree, node_id)) {
            out->rule_id = DW_RULE_PROJ_TERRAFORM_PROVIDERS;
            out->is_manifest_paired = true;
            return true;
        }
        if ((dw_seg_suffix2(st, ".terraform", "providers") ||
             ((dw_mem_eq_str(name, len, "registry.opentofu.org") ||
               dw_mem_eq_str(name, len, "registry.terraform.io")) &&
              (dw_seg_has_ancestor(st, ".terraform") || dw_seg_eq(st, 1u, "providers")))) &&
            !dw_dir_has_direct_secret(tree, node_id)) {
            out->rule_id = DW_RULE_PROJ_TERRAFORM_PROVIDERS;
            out->is_manifest_paired = true;
            return true;
        }
    }

    /* Python bytecode and tool caches (safe anywhere when not git-tracked) */
    if (is_dir &&
        (dw_mem_eq_str(name, len, "__pycache__") ||
         dw_mem_eq_str(name, len, ".pytest_cache") ||
         dw_mem_eq_str(name, len, ".mypy_cache") ||
         dw_mem_eq_str(name, len, ".ruff_cache"))) {
        out->rule_id = DW_RULE_PROJ_PYTHON_CACHE;
        out->is_manifest_paired = true;
        if (parent_seg && parent_seg->len > 0) {
            snprintf(out->custom_display, sizeof(out->custom_display),
                     "Python Cache %.*s (%.*s)",
                     (int)len, name,
                     (int)parent_seg->len, parent_seg->ptr);
        }
        out->path_prefix = "rm -rf ";
        return true;
    }

    /* ------------------------------------------------------------------
     * 8. Valid CACHEDIR.TAG (Corroborated -> Safe; Unknown Writer -> Caution)
     * ------------------------------------------------------------------ */
    if (is_dir && (flags & DW_FLAG_CACHEDIR_TAG) != 0u) {
        bool has_secret = dw_dir_has_direct_secret(tree, node_id);
        if (!has_secret && dw_corroborate_cachedir_tag(tree, node_id, st)) {
            out->rule_id = DW_RULE_CACHEDIR_TAG_CORROBORATED;
            snprintf(out->custom_display, sizeof(out->custom_display),
                     "Verified Cache (%.*s)", (int)len, name);
        } else {
            out->rule_id = DW_RULE_CACHEDIR_TAG_UNVERIFIED;
            snprintf(out->custom_display, sizeof(out->custom_display),
                     "Backup-Excluded Cache (%.*s)", (int)len, name);
        }
        return true;
    }

    return false;
}

/* ============================================================================
 * Cross-Tool LLM Model Duplication Detection
 * ============================================================================
 */

static const char *const k_llm_families[] = {
    "llama", "qwen", "mistral", "gemma", "deepseek", "phi",
    "mixtral", "starcoder", "whisper", "codellama", "falcon",
    "devstral", "gpt-oss", "nemotron", "granite", "command-r",
    "flux", "sdxl", "nomic", "bge"
};

static const char *const k_llm_family_titles[] = {
    "Llama", "Qwen", "Mistral", "Gemma", "DeepSeek", "Phi",
    "Mixtral", "StarCoder", "Whisper", "CodeLlama", "Falcon",
    "Devstral", "GPT-OSS", "Nemotron", "Granite", "Command-R",
    "Flux", "SDXL", "Nomic", "BGE"
};

static const char *dw_llm_store_title(uint8_t store_kind) {
    switch ((DwLlmStoreKind)store_kind) {
        case DW_LLM_STORE_OLLAMA:      return "Ollama";
        case DW_LLM_STORE_HUGGINGFACE: return "Hugging Face";
        case DW_LLM_STORE_LMSTUDIO:    return "LM Studio";
        case DW_LLM_STORE_PYTORCH:     return "PyTorch";
        case DW_LLM_STORE_WHISPER:     return "Whisper";
        case DW_LLM_STORE_NONE:
        default:                       return "Local LLM";
    }
}

/* Look for known family names in the first 4096 nodes of a model store, largest folders first. */
static uint32_t dw_scan_llm_family_mask(const DwTree *tree, DwNodeId root_id) {
    uint32_t mask = 0u;
    DwNodeId cur = (root_id < tree->count) ? root_id : DW_NODE_NONE;
    for (uint32_t visited = 0u; cur != DW_NODE_NONE && visited < 4096u; ++visited) {
        size_t nlen = 0;
        const char *nm = dw_safe_node_name(tree, cur, &nlen);
        if (nlen >= 3u) {
            for (size_t f = 0; f < sizeof(k_llm_families) / sizeof(k_llm_families[0]); ++f) {
                if ((mask & (1u << f)) == 0u && dw_mem_icontains(nm, nlen, k_llm_families[f])) {
                    mask |= (1u << f);
                }
            }
        }
        cur = dw_tree_walk_next(tree, root_id, cur, !dw_tree_is_deleted(tree, cur));
    }
    return mask;
}

static void dw_detect_duplicate_llm_models(const DwTree *tree, DwCulpritList *list) {
    if (!tree || !list || list->count < 2u) {
        return;
    }

    uint32_t store_family_masks[6] = { 0 };
    bool store_present[6] = { false };
    uint32_t primary_store_count = 0u;

    for (uint32_t i = 0; i < list->count; ++i) {
        uint16_t rid = list->items[i].rule_id;
        if (rid >= DW_RULE_COUNT) {
            continue;
        }
        uint8_t sk = k_rules[rid].llm_store;
        if (sk == DW_LLM_STORE_NONE || sk >= 6u) {
            continue;
        }
        if (!store_present[sk]) {
            store_present[sk] = true;
            if (sk == DW_LLM_STORE_OLLAMA ||
                sk == DW_LLM_STORE_HUGGINGFACE ||
                sk == DW_LLM_STORE_LMSTUDIO) {
                primary_store_count++;
            }
        }
        store_family_masks[sk] |= dw_scan_llm_family_mask(tree, list->items[i].node_id);
    }

    /* Check pairwise shared model families across distinct stores. */
    uint32_t shared_mask = 0u;
    for (uint32_t a = 1u; a < 6u; ++a) {
        if (!store_present[a]) {
            continue;
        }
        for (uint32_t b = a + 1u; b < 6u; ++b) {
            if (!store_present[b]) {
                continue;
            }
            shared_mask |= (store_family_masks[a] & store_family_masks[b]);
        }
    }

    if (primary_store_count < 2u && shared_mask == 0u) {
        return;
    }

    /* Build concise list of active local model stores. */
    char store_names[128];
    store_names[0] = '\0';
    bool first_store = true;
    for (uint32_t s = 1u; s < 6u; ++s) {
        if (!store_present[s]) {
            continue;
        }
        bool relevant = (s <= DW_LLM_STORE_LMSTUDIO && primary_store_count >= 2u) ||
                        ((store_family_masks[s] & shared_mask) != 0u);
        if (!relevant) {
            continue;
        }
        if (!first_store) {
            dw_append_str(store_names, sizeof(store_names), ", ");
        }
        dw_append_str(store_names, sizeof(store_names), dw_llm_store_title((uint8_t)s));
        first_store = false;
    }

    /* Build concise list of overlapping model families if detected. */
    char shared_names[96];
    shared_names[0] = '\0';
    if (shared_mask != 0u) {
        bool first_fam = true;
        uint32_t listed = 0u;
        for (size_t f = 0; f < sizeof(k_llm_families) / sizeof(k_llm_families[0]); ++f) {
            if ((shared_mask & (1u << f)) != 0u) {
                if (!first_fam) {
                    dw_append_str(shared_names, sizeof(shared_names), ", ");
                }
                dw_append_str(shared_names, sizeof(shared_names), k_llm_family_titles[f]);
                first_fam = false;
                listed++;
                if (listed >= 3u) {
                    break;
                }
            }
        }
    }

    /* Flag matching LLM culprits and enrich their reasons. */
    for (uint32_t i = 0; i < list->count; ++i) {
        uint16_t rid = list->items[i].rule_id;
        if (rid >= DW_RULE_COUNT) {
            continue;
        }
        uint8_t sk = k_rules[rid].llm_store;
        if (sk == DW_LLM_STORE_NONE || sk >= 6u) {
            continue;
        }
        bool is_dup = false;
        if (primary_store_count >= 2u &&
            (sk == DW_LLM_STORE_OLLAMA ||
             sk == DW_LLM_STORE_HUGGINGFACE ||
             sk == DW_LLM_STORE_LMSTUDIO)) {
            is_dup = true;
        }
        if ((store_family_masks[sk] & shared_mask) != 0u) {
            is_dup = true;
        }
        if (!is_dup) {
            continue;
        }

        list->items[i].is_duplicate_model = true;
        if (shared_names[0] != '\0') {
            snprintf(list->items[i].reason, sizeof(list->items[i].reason),
                     "Duplicate Local LLM Weights (%.90s) Across %.90s; Consolidate Unused Store",
                     shared_names, store_names);
        } else {
            snprintf(list->items[i].reason, sizeof(list->items[i].reason),
                     "Multiple Local LLM Stores On Disk (%.120s); Check For Duplicate Model Weights",
                     store_names);
        }
    }
}

/* Seconds between the newest file of a subtree and the scan. */
static int64_t dw_newest_acquired_age(const DwTree *tree, DwNodeId root_id) {
    if (root_id >= tree->count) {
        return 0;
    }
    int64_t newest = (int64_t)dw_tree_subtree_newest(tree, root_id);
    return (newest > 0 && tree->scan_epoch > newest) ? tree->scan_epoch - newest : 0;
}

/* ============================================================================
 * Culprit Candidate List & Sorting
 * ============================================================================
 */

static DwError dw_culprit_list_push(DwCulpritList *list, const DwCulpritItem *item) {
    if (!list || !item) {
        return DW_ERR_INVALID_ARG;
    }
    if (list->count >= list->capacity) {
        uint32_t new_cap = (list->capacity == 0u) ? 32u : (list->capacity * 2u);
        if (new_cap < list->capacity || dw_array_too_large(new_cap, sizeof(DwCulpritItem))) {
            return DW_ERR_OOM;
        }
        DwCulpritItem *grown = (DwCulpritItem *)realloc(
            list->items, (size_t)new_cap * sizeof(DwCulpritItem));
        if (!grown) {
            return DW_ERR_OOM;
        }
        list->items = grown;
        list->capacity = new_cap;
    }
    list->items[list->count++] = *item;
    return DW_OK;
}

static int dw_compare_culprits(const void *lhs, const void *rhs) {
    const DwCulpritItem *a = (const DwCulpritItem *)lhs;
    const DwCulpritItem *b = (const DwCulpritItem *)rhs;

    if (a->alloc_size > b->alloc_size) {
        return -1;
    }
    if (a->alloc_size < b->alloc_size) {
        return 1;
    }
    if (a->safety_tier < b->safety_tier) {
        return -1;
    }
    if (a->safety_tier > b->safety_tier) {
        return 1;
    }
    if (a->node_id < b->node_id) {
        return -1;
    }
    if (a->node_id > b->node_id) {
        return 1;
    }
    return 0;
}

/* ============================================================================
 * Iterative DFS Traversal Frame
 * ============================================================================
 */

typedef struct DwDfsFrame {
    DwNodeId node_id;
    DwNodeId next_child;
    size_t prev_norm_len;
    uint32_t prev_seg_count;
    uint32_t prev_overflow_depth;
    uint16_t inh_rule_id;
    uint8_t inh_tier;
    uint8_t inh_cat;
    bool inh_has_culprit;
    bool inh_protected_subtree;
    DwNodeId inh_git_repo_id;
    uint16_t inh_git_repo_path_len;
    bool entered;
} DwDfsFrame;

/* ============================================================================
 * Public API Implementation
 * ============================================================================
 */

DwClassifyOptions dw_classify_options_default(void) {
    DwClassifyOptions opts;
    opts.min_culprit_bytes = 10u * 1024u * 1024u;
    opts.max_culprits = 256u;
    opts.check_running_processes = true;
    opts.detect_duplicate_models = true;
    opts.verify_git_untracked = true;
    return opts;
}

void dw_culprit_list_init(DwCulpritList *list) {
    if (!list) {
        return;
    }
    memset(list, 0, sizeof(*list));
}

void dw_culprit_list_destroy(DwCulpritList *list) {
    if (!list) {
        return;
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

const char *dw_classifier_rule_name(uint16_t rule_id) {
    if (rule_id >= DW_RULE_COUNT) {
        return k_rules[DW_RULE_NONE].name;
    }
    return k_rules[rule_id].name;
}

const char *dw_classifier_rule_reason(uint16_t rule_id) {
    if (rule_id >= DW_RULE_COUNT) {
        return k_rules[DW_RULE_NONE].reason;
    }
    return k_rules[rule_id].reason;
}

DwError dw_classify_tree(DwTree *tree,
                         const DwClassifyOptions *opts,
                         DwCulpritList *out_culprits) {
    if (!tree) {
        return DW_ERR_INVALID_ARG;
    }

    DwClassifyOptions opt = opts ? *opts : dw_classify_options_default();
    if (tree->is_imported) {
        opt.check_running_processes = false;
        opt.verify_git_untracked = false;
    }
    uint32_t max_culprits = (opt.max_culprits > 0u) ? opt.max_culprits : 256u;

    if (out_culprits) {
        out_culprits->count = 0u;
        out_culprits->total_safe_bytes = 0u;
        out_culprits->total_caution_bytes = 0u;
        out_culprits->total_review_bytes = 0u;
        out_culprits->total_agent_bloat_bytes = 0u;
        out_culprits->total_llm_weights_bytes = 0u;
        out_culprits->total_recent_7d_bytes = 0u;
    }

    if (tree->count == 0u) {
        return DW_OK;
    }

    /* Pass 0: Every node starts as the user's own data. File types were settled by the scan. */
    if (dw_tree_ensure_class(tree) != DW_OK) {
        return DW_ERR_OOM;
    }
    for (uint32_t id = 0u; id < tree->count; ++id) {
        dw_set_class(tree, id, (uint8_t)DW_SAFETY_PROTECTED_NOVEL, (uint8_t)DW_CAT_USER_NOVEL, DW_RULE_NONE);
    }

    /* Allocate iterative traversal buffers on heap (never recurse). */
    uint32_t stack_cap = 256u;
    DwDfsFrame *dfs = (DwDfsFrame *)malloc((size_t)stack_cap * sizeof(DwDfsFrame));
    if (!dfs) {
        return DW_ERR_OOM;
    }

    DwSegStack segs;
    dw_seg_stack_init(&segs, tree->root_path);

    DwProcCache proc_cache;
    memset(&proc_cache, 0, sizeof(proc_cache));
    proc_cache.enabled = opt.check_running_processes;

    DwGitCandList git_cands;
    memset(&git_cands, 0, sizeof(git_cands));

    uint32_t sp = 0u;

    /* Push root node (node 0). */
    memset(&dfs[0], 0, sizeof(dfs[0]));
    dfs[0].node_id = 0u;
    dfs[0].prev_norm_len = segs.norm_len;
    dfs[0].prev_seg_count = segs.count;
    dfs[0].prev_overflow_depth = segs.overflow_depth;
    dfs[0].inh_rule_id = DW_RULE_NONE;
    dfs[0].inh_tier = (uint8_t)DW_SAFETY_PROTECTED_NOVEL;
    dfs[0].inh_cat = (uint8_t)DW_CAT_USER_NOVEL;
    dfs[0].inh_has_culprit = false;
    dfs[0].inh_protected_subtree = false;
    dfs[0].inh_git_repo_id = DW_NODE_NONE;
    dfs[0].inh_git_repo_path_len = 0u;
    dfs[0].entered = false;
    sp = 1u;

    DwError result = DW_OK;

    /* Pass 1: Top-down iterative DFS rule matching and subtree propagation. */
    while (sp > 0u) {
        DwDfsFrame *f = &dfs[sp - 1u];
        DwNodeId id = f->node_id;

        if (!f->entered) {
            f->entered = true;
            f->next_child = dw_tree_first_child(tree, id);

            if (id != 0u) {
                size_t nlen = 0;
                const char *nm = dw_safe_node_name(tree, id, &nlen);
                dw_seg_stack_push(&segs, nm, nlen);
            }

            uint32_t flags = dw_tree_flags(tree, id);
            bool is_deleted = (flags & DW_FLAG_DELETED) != 0u;
            bool is_symlink = (flags & DW_FLAG_SYMLINK) != 0u;
            bool is_dir = (flags & DW_FLAG_DIR) != 0u;

            /* Track nearest git repo / worktree ancestor for untracked verification. */
            DwNodeId cur_repo_id = f->inh_git_repo_id;
            uint16_t cur_repo_plen = f->inh_git_repo_path_len;
            if (is_dir && !is_deleted && segs.overflow_depth == 0u &&
                ((flags & DW_FLAG_GIT_REPO) != 0u || (flags & DW_FLAG_GIT_WORKTREE) != 0u)) {
                cur_repo_id = id;
                cur_repo_plen = (uint16_t)(segs.norm_len < DW_PATH_MAX ? segs.norm_len : 0u);
            }
            f->inh_git_repo_id = cur_repo_id;
            f->inh_git_repo_path_len = cur_repo_plen;

            if (is_symlink) {
                /* Even a benign link is Protected as an independent target.
                 * Only its enclosing cleanup candidate may remove the entry. */
                f->next_child = DW_NODE_NONE;
                if (!is_deleted && f->inh_has_culprit && !f->inh_protected_subtree &&
                    (flags & (DW_FLAG_EPERM_SKIPPED | DW_FLAG_DATALESS)) == 0u &&
                    !dw_link_name_protected(&segs)) {
                    dw_set_class(tree, id, DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
                                 DW_RULE_CACHE_LINK);
                }
            } else if (!is_deleted) {
                uint32_t uninspected = DW_FLAG_EPERM_SKIPPED | DW_FLAG_DATALESS;
#if defined(_WIN32)
                /* Known junctions were handled as links above. */
                uninspected |= DW_FLAG_MOUNTPOINT;
#endif
                if (f->inh_protected_subtree) {
                    dw_set_class(tree, id, (uint8_t)DW_SAFETY_PROTECTED_NOVEL, (uint8_t)DW_CAT_USER_NOVEL, f->inh_rule_id);
                } else if (segs.overflow_depth > 0u || (flags & uninspected) != 0u) {
                    dw_set_class(tree, id, DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
                                 DW_RULE_PROTECTED_CONTENTS);
                    f->inh_protected_subtree = true;
                    f->inh_rule_id = DW_RULE_PROTECTED_CONTENTS;
                } else {
                DwRuleMatch match;
                bool matched = dw_match_node_rule(
                    tree, id, &segs, &match);

                /* Decide whether direct match applies over inherited culprit context. */
                bool apply_direct = false;
                if (matched) {
                    const DwRuleDef *def = &k_rules[match.rule_id];
                    if (def->default_tier == DW_SAFETY_PROTECTED_NOVEL) {
                        /* Explicit protected rules always apply. */
                        apply_direct = true;
                    } else if (!f->inh_has_culprit) {
                        apply_direct = true;
                    } else if (match.allow_override_parent_review &&
                               f->inh_tier == (uint8_t)DW_SAFETY_REVIEW_STATE) {
                        /* Example: .codeium/windsurf/cascade/.cache (Safe) inside cascade (Review). */
                        apply_direct = true;
                    }
                }

                if (apply_direct && match.is_manifest_paired && cur_repo_id != DW_NODE_NONE &&
                    (!opt.verify_git_untracked || cur_repo_plen == 0u)) {
                    /* The preliminary UI pass cannot certify Git artifacts. */
                    match.rule_id = DW_RULE_PROTECTED_CONTENTS;
                }
                if (apply_direct) {
                    const DwRuleDef *def = &k_rules[match.rule_id];
                    uint16_t final_rule = match.rule_id;
                    DwSafetyTier final_tier = def->default_tier;
                    DwCulpritCategory final_cat = def->category;
                    bool is_running = false;
                    const char *running_proc = "";

                    /* Owning-process guard: downgrade Tier 1 Safe -> Tier 2 Caution if running. */
                    if (final_tier != DW_SAFETY_PROTECTED_NOVEL) {
                        const char *p1 = (match.custom_proc[0] != '\0')
                                             ? match.custom_proc
                                             : k_rules[final_rule].proc_primary;
                        const char *p2 = k_rules[final_rule].proc_secondary;
                        if (p1 && dw_proc_cache_check(&proc_cache, p1)) {
                            is_running = true;
                            running_proc = p1;
                        } else if (p2 && dw_proc_cache_check(&proc_cache, p2)) {
                            is_running = true;
                            running_proc = p2;
                        }
                        if (is_running && final_tier == DW_SAFETY_SAFE_REGENERABLE) {
                            final_tier = DW_SAFETY_CAUTION_REDOWNLOAD;
                        }
                    }

                    dw_set_class(tree, id, (uint8_t)final_tier, (uint8_t)final_cat, final_rule);

                    /* Propagate this classification to descendants. */
                    f->inh_rule_id = final_rule;
                    f->inh_tier = (uint8_t)final_tier;
                    f->inh_cat = (uint8_t)final_cat;
                    f->inh_has_culprit = (final_tier != DW_SAFETY_PROTECTED_NOVEL);
                    if (is_dir && final_tier == DW_SAFETY_PROTECTED_NOVEL &&
                        final_rule != DW_RULE_NONE) {
                        f->inh_protected_subtree = true;
                    }


                    /* Emit culprit item if actionable and meets size threshold. */
                    if (out_culprits != NULL && final_tier != DW_SAFETY_PROTECTED_NOVEL) {
                        uint64_t node_alloc = dw_tree_subtree_alloc(tree, id);
                        uint64_t node_priv = dw_tree_subtree_private(tree, id);

                        if (node_alloc >= opt.min_culprit_bytes &&
                            (flags & DW_FLAG_DATALESS) == 0u) {
                            DwCulpritItem item;
                            memset(&item, 0, sizeof(item));
                            item.node_id = id;
                            item.category = final_cat;
                            item.safety_tier = final_tier;
                            item.alloc_size = node_alloc;
                            item.private_size = node_priv;
                            item.growth_delta = dw_tree_subtree_growth_delta(tree, id);
                            item.is_process_running = is_running;
                            item.is_duplicate_model = false;
                            item.rule_id = final_rule;

                            if (match.custom_display[0] != '\0') {
                                dw_copy_str(item.display_name, sizeof(item.display_name),
                                            match.custom_display);
                            } else {
                                dw_copy_str(item.display_name, sizeof(item.display_name),
                                            k_rules[final_rule].name);
                            }

                            dw_copy_str(item.path, sizeof(item.path), segs.norm_path);

                            if (match.custom_reason[0] != '\0') {
                                dw_copy_str(item.reason, sizeof(item.reason), match.custom_reason);
                            } else {
                                dw_copy_str(item.reason, sizeof(item.reason),
                                            k_rules[final_rule].reason);
                            }

                            /* Secondary confidence corroborator: Time Machine exclusion xattr. */
                            if ((flags & DW_FLAG_TM_EXCLUDED) != 0u) {
                                dw_append_str(item.reason, sizeof(item.reason),
                                              " (Time Machine Excluded)");
                            }

                            /* Owning process active note. */
                            if (is_running && running_proc[0] != '\0') {
                                dw_copy_str(item.owning_process, sizeof(item.owning_process),
                                            running_proc);
                                char proc_note[96];
                                snprintf(proc_note, sizeof(proc_note),
                                         " (%s Is Running)", running_proc);
                                dw_append_str(item.reason, sizeof(item.reason), proc_note);
                            } else if (match.custom_proc[0] != '\0') {
                                dw_copy_str(item.owning_process, sizeof(item.owning_process),
                                            match.custom_proc);
                            } else if (k_rules[final_rule].proc_primary != NULL) {
                                dw_copy_str(item.owning_process, sizeof(item.owning_process),
                                            k_rules[final_rule].proc_primary);
                            }

                            /* Select once. An oversized custom command must never fall back
                             * to a different command, especially a recursive removal. */
                            const char *fixed = match.custom_cli ? match.custom_cli : def->cli_cmd;
                            const char *prefix = match.path_prefix;
                            if (!prefix && !fixed && def->default_tier == DW_SAFETY_SAFE_REGENERABLE) {
                                prefix = "rm -rf ";
                            }
                            if (prefix) {
                                (void)dw_format_shell_quoted_cmd(item.cli_clean_cmd, sizeof(item.cli_clean_cmd),
                                                                 prefix, segs.norm_path, match.path_suffix);
                            } else if (fixed && strlen(fixed) < sizeof(item.cli_clean_cmd)) {
                                memcpy(item.cli_clean_cmd, fixed, strlen(fixed) + 1u);
                            }

                            result = dw_culprit_list_push(out_culprits, &item);
                            if (result != DW_OK) {
                                break;
                            }
                        }
                    }

                    /* Queue manifest-paired artifact inside a git repo for batched ls-files check. */
                    if (opt.verify_git_untracked &&
                        match.is_manifest_paired &&
                        final_tier != DW_SAFETY_PROTECTED_NOVEL &&
                        cur_repo_id != DW_NODE_NONE &&
                        cur_repo_plen > 0u) {
                        result = dw_git_cand_list_push(&git_cands,
                                                       id,
                                                       cur_repo_id,
                                                       segs.norm_path,
                                                       segs.norm_len,
                                                       cur_repo_plen);
                        if (result != DW_OK) {
                            break;
                        }
                    }
                } else if (f->inh_has_culprit) {
                    /* Inherit enclosing culprit's tier, category, and rule ID. */
                    dw_set_class(tree, id, f->inh_tier, f->inh_cat, f->inh_rule_id);
                }
                }
            }
        }

        /* Advance to next non-deleted child if directory. */
        DwNodeId next_c = f->next_child;
        if (next_c != DW_NODE_NONE && next_c < tree->count) {
            f->next_child = dw_tree_next_sibling(tree, next_c);

            if (sp >= stack_cap) {
                uint32_t new_cap = stack_cap * 2u;
                if (new_cap < stack_cap || dw_array_too_large(new_cap, sizeof(DwDfsFrame))) {
                    result = DW_ERR_OOM;
                    break;
                }
                DwDfsFrame *grown = (DwDfsFrame *)realloc(
                    dfs, (size_t)new_cap * sizeof(DwDfsFrame));
                if (!grown) {
                    result = DW_ERR_OOM;
                    break;
                }
                dfs = grown;
                stack_cap = new_cap;
                f = &dfs[sp - 1u];
            }

            DwDfsFrame *child_frame = &dfs[sp];
            child_frame->node_id = next_c;
            child_frame->next_child = DW_NODE_NONE;
            child_frame->prev_norm_len = segs.norm_len;
            child_frame->prev_seg_count = segs.count;
            child_frame->prev_overflow_depth = segs.overflow_depth;
            child_frame->inh_rule_id = f->inh_rule_id;
            child_frame->inh_tier = f->inh_tier;
            child_frame->inh_cat = f->inh_cat;
            child_frame->inh_has_culprit = f->inh_has_culprit;
            child_frame->inh_protected_subtree = f->inh_protected_subtree;
            child_frame->inh_git_repo_id = f->inh_git_repo_id;
            child_frame->inh_git_repo_path_len = f->inh_git_repo_path_len;
            child_frame->entered = false;
            sp++;
        } else {
            /* Post-order finish for node `id`. */
            if (id != 0u) {
                dw_seg_stack_pop(
                    &segs, f->prev_norm_len, f->prev_seg_count, f->prev_overflow_depth);
            }
            sp--;
        }
    }

    free(dfs);
    dfs = NULL;

    if (result != DW_OK) {
        dw_git_cand_list_destroy(&git_cands);
        return result;
    }

    /* Pass 2: Batched per-repo git ls-files verification for manifest artifacts. */
    if (git_cands.count > 0u) {
        dw_verify_git_candidates_batch(tree, &git_cands);
    }
    dw_git_cand_list_destroy(&git_cands);

    /* Parents precede their children, including across worker batches. */
    for (DwNodeId id = tree->count; id-- > 1u;) {
        if (dw_tree_is_deleted(tree, id) ||
            dw_tree_safety_tier(tree, id) != DW_SAFETY_PROTECTED_NOVEL ||
            dw_tree_rule_id(tree, id) == DW_RULE_CACHE_LINK) {
            continue;
        }
        DwNodeId parent = dw_tree_parent(tree, id);
        if (dw_tree_safety_tier(tree, parent) != DW_SAFETY_PROTECTED_NOVEL) {
            dw_set_class(tree, parent, DW_SAFETY_PROTECTED_NOVEL, DW_CAT_USER_NOVEL,
                         DW_RULE_PROTECTED_CONTENTS);
        }
    }
    if (!out_culprits) {
        return DW_OK;
    }
    uint32_t kept = 0u;
    for (uint32_t i = 0u; i < out_culprits->count; ++i) {
        DwCulpritItem *item = &out_culprits->items[i];
        if (dw_tree_safety_tier(tree, item->node_id) != DW_SAFETY_PROTECTED_NOVEL) {
            out_culprits->items[kept++] = *item;
        }
    }
    out_culprits->count = kept;

    /* Pass 3: Strictly non-overlapping KPI rollup across leaf/file nodes. */
    uint64_t kpi_safe = 0u;
    uint64_t kpi_caution = 0u;
    uint64_t kpi_review = 0u;
    uint64_t kpi_agent = 0u;
    uint64_t kpi_llm = 0u;

    for (uint32_t id = 0u; id < tree->count; ++id) {
        uint32_t flags = dw_tree_flags(tree, id);
        if ((flags & DW_FLAG_DELETED) != 0u || (flags & DW_FLAG_SYMLINK) != 0u) {
            continue;
        }

        if ((flags & DW_FLAG_DIR) != 0u) {
            continue;
        }
        uint64_t bytes = dw_tree_subtree_alloc(tree, id);
        if (bytes == 0u) {
            continue;
        }

        switch ((DwSafetyTier)dw_tree_safety_tier(tree, id)) {
            case DW_SAFETY_SAFE_REGENERABLE:
                kpi_safe += bytes;
                break;
            case DW_SAFETY_CAUTION_REDOWNLOAD:
                kpi_caution += bytes;
                break;
            case DW_SAFETY_REVIEW_STATE:
                kpi_review += bytes;
                break;
            case DW_SAFETY_PROTECTED_NOVEL:
            case DW_SAFETY_COUNT:
            default:
                break;
        }

        DwCulpritCategory cat = (DwCulpritCategory)dw_tree_culprit_cat(tree, id);
        if (cat == DW_CAT_AI_AGENT_CACHE || cat == DW_CAT_AI_AGENT_STATE) {
            kpi_agent += bytes;
        } else if (cat == DW_CAT_LLM_WEIGHTS) {
            kpi_llm += bytes;
        }
    }

    out_culprits->total_safe_bytes = kpi_safe;
    out_culprits->total_caution_bytes = kpi_caution;
    out_culprits->total_review_bytes = kpi_review;
    out_culprits->total_agent_bloat_bytes = kpi_agent;
    out_culprits->total_llm_weights_bytes = kpi_llm;
    out_culprits->total_recent_7d_bytes =
        dw_tree_subtree_recent_7d(tree, 0);

    /* Pass 4: Populate newest_acquired_age for emitted culprits. */
    for (uint32_t i = 0u; i < out_culprits->count; ++i) {
        out_culprits->items[i].newest_acquired_age = dw_newest_acquired_age(tree, out_culprits->items[i].node_id);
    }

    /* Pass 5: Detect cross-tool local LLM weight duplication. */
    if (opt.detect_duplicate_models && out_culprits->count >= 2u) {
        dw_detect_duplicate_llm_models(tree, out_culprits);
    }


    /* Pass 6: Sort culprits by physical alloc_size descending and cap to max_culprits. */
    if (out_culprits->count > 1u) {
        qsort(out_culprits->items,
              out_culprits->count,
              sizeof(DwCulpritItem),
              dw_compare_culprits);
    }
    if (out_culprits->count > max_culprits) {
        out_culprits->count = max_culprits;
    }

    return DW_OK;
}
