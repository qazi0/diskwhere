#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "dw_arena.h"
#include "dw_platform.h"
#include "dw_types.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
#define DW_USE_WIN32_ATOMICS 1
#else
#include <stdatomic.h>
#define DW_USE_WIN32_ATOMICS 0
#endif

/* ============================================================================
 * Internal Synchronization Primitives
 * ============================================================================
 */

#if defined(_WIN32)
typedef struct DwMutex {
    CRITICAL_SECTION cs;
} DwMutex;

typedef struct DwCond {
    CONDITION_VARIABLE cv;
} DwCond;

static bool dw_mutex_init(DwMutex *m) {
    InitializeCriticalSection(&m->cs);
    return true;
}

static void dw_mutex_destroy(DwMutex *m) {
    DeleteCriticalSection(&m->cs);
}

static void dw_mutex_lock(DwMutex *m) {
    EnterCriticalSection(&m->cs);
}

static void dw_mutex_unlock(DwMutex *m) {
    LeaveCriticalSection(&m->cs);
}

static bool dw_cond_init(DwCond *c) {
    InitializeConditionVariable(&c->cv);
    return true;
}

static void dw_cond_destroy(DwCond *c) {
    (void)c;
}

static void dw_cond_wait(DwCond *c, DwMutex *m) {
    (void)SleepConditionVariableCS(&c->cv, &m->cs, INFINITE);
}

static void dw_cond_signal(DwCond *c) {
    WakeConditionVariable(&c->cv);
}

static void dw_cond_broadcast(DwCond *c) {
    WakeAllConditionVariable(&c->cv);
}
#else
typedef struct DwMutex {
    pthread_mutex_t mu;
} DwMutex;

typedef struct DwCond {
    pthread_cond_t cv;
} DwCond;

static bool dw_mutex_init(DwMutex *m) {
    return pthread_mutex_init(&m->mu, NULL) == 0;
}

static void dw_mutex_destroy(DwMutex *m) {
    (void)pthread_mutex_destroy(&m->mu);
}

static void dw_mutex_lock(DwMutex *m) {
    (void)pthread_mutex_lock(&m->mu);
}

static void dw_mutex_unlock(DwMutex *m) {
    (void)pthread_mutex_unlock(&m->mu);
}

static bool dw_cond_init(DwCond *c) {
    return pthread_cond_init(&c->cv, NULL) == 0;
}

static void dw_cond_destroy(DwCond *c) {
    (void)pthread_cond_destroy(&c->cv);
}

static void dw_cond_wait(DwCond *c, DwMutex *m) {
    (void)pthread_cond_wait(&c->cv, &m->mu);
}

static void dw_cond_signal(DwCond *c) {
    (void)pthread_cond_signal(&c->cv);
}

static void dw_cond_broadcast(DwCond *c) {
    (void)pthread_cond_broadcast(&c->cv);
}
#endif

/* ============================================================================
 * dw_types.h String And Formatting Helpers
 * ============================================================================
 */

const char *dw_error_string(DwError err_code) {
    switch (err_code) {
    case DW_OK:                 return "OK";
    case DW_ERR_INVALID_ARG:    return "Invalid argument";
    case DW_ERR_OOM:            return "Out of memory";
    case DW_ERR_IO:             return "I/O error";
    case DW_ERR_PERM:           return "Permission denied";
    case DW_ERR_NOT_FOUND:      return "Not found";
    case DW_ERR_CANCELLED:      return "Cancelled";
    case DW_ERR_UNSUPPORTED:    return "Unsupported operation";
    case DW_ERR_SQLITE:         return "Database error";
    case DW_ERR_PARSE:          return "Parse error";
    case DW_ERR_PROCESS:        return "Subprocess error";
    case DW_ERR_BUSY:           return "Resource busy";
    case DW_ERR_SAFETY_BLOCKED: return "Blocked by safety policy";
    case DW_ERR_FULL:           return "Capacity limit reached";
    default:                    return "Unknown error";
    }
}

const char *dw_safety_tier_name(DwSafetyTier tier) {
    switch (tier) {
    case DW_SAFETY_SAFE_REGENERABLE:   return "Safe";
    case DW_SAFETY_CAUTION_REDOWNLOAD: return "Caution";
    case DW_SAFETY_REVIEW_STATE:       return "Review";
    case DW_SAFETY_PROTECTED_NOVEL:    return "Protected";
    case DW_SAFETY_COUNT:
    default:                           return "Protected";
    }
}

const char *dw_category_name(DwCulpritCategory category) {
    switch (category) {
    case DW_CAT_NONE:           return "None";
    case DW_CAT_DEV_CACHE:      return "Dev Cache";
    case DW_CAT_AI_AGENT_CACHE: return "AI Agent Cache";
    case DW_CAT_AI_AGENT_STATE: return "AI Agent State";
    case DW_CAT_LLM_WEIGHTS:    return "LLM Weights";
    case DW_CAT_GIT_WORKTREE:   return "Git Worktree";
    case DW_CAT_VM_CONTAINER:   return "VM & Container";
    case DW_CAT_SYSTEM_APP:     return "System & App";
    case DW_CAT_USER_NOVEL:     return "User Data";
    case DW_CAT_COUNT:
    default:                    return "Unknown";
    }
}

const char *dw_file_type_name(DwFileTypeGroup group) {
    switch (group) {
    case DW_FTYPE_OTHER:    return "Other";
    case DW_FTYPE_CODE:     return "Code";
    case DW_FTYPE_BINARY:   return "Binary";
    case DW_FTYPE_MEDIA:    return "Media";
    case DW_FTYPE_ARCHIVE:  return "Archive";
    case DW_FTYPE_DATABASE: return "Database";
    case DW_FTYPE_MODEL:    return "Model";
    case DW_FTYPE_DOCS:     return "Docs";
    case DW_FTYPE_COUNT:
    default:                return "Other";
    }
}

const char *dw_lens_name(DwColorLens lens) {
    switch (lens) {
    case DW_LENS_SAFETY: return "Safety";
    case DW_LENS_TIME:   return "Time";
    case DW_LENS_APFS:   return "APFS";
    case DW_LENS_TYPE:   return "Type";
    case DW_LENS_COUNT:
    default:             return "Safety";
    }
}

const char *dw_age_window_name(DwAgeWindow window) {
    switch (window) {
    case DW_AGE_ALL:   return "All";
    case DW_AGE_24H:   return "24h";
    case DW_AGE_7D:    return "7d";
    case DW_AGE_30D:   return "30d";
    case DW_AGE_90D:   return "90d";
    case DW_AGE_COUNT:
    default:           return "All";
    }
}

int64_t dw_age_window_seconds(DwAgeWindow window) {
    switch (window) {
    case DW_AGE_ALL:   return 0;
    case DW_AGE_24H:   return (int64_t)24 * 3600;
    case DW_AGE_7D:    return (int64_t)7 * 86400;
    case DW_AGE_30D:   return (int64_t)30 * 86400;
    case DW_AGE_90D:   return (int64_t)90 * 86400;
    case DW_AGE_COUNT:
    default:           return 0;
    }
}

void dw_format_bytes(uint64_t bytes, char *out_buf, size_t out_cap) {
    static const char *const k_units[] = { "B", "KiB", "MiB", "GiB", "TiB", "PiB" };
    if (!out_buf || out_cap == 0u) {
        return;
    }
    if (bytes < 1024u) {
        (void)snprintf(out_buf, out_cap, "%llu B", (unsigned long long)bytes);
        return;
    }

    double val = (double)bytes;
    size_t unit = 0u;
    const size_t max_unit = (sizeof(k_units) / sizeof(k_units[0])) - 1u;
    while (val >= 1023.95 && unit < max_unit) {
        val /= 1024.0;
        unit++;
    }
    (void)snprintf(out_buf, out_cap, "%.1f %s", val, k_units[unit]);
}

void dw_format_delta_bytes(int64_t delta_bytes, char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0u) {
        return;
    }
    if (delta_bytes == 0) {
        (void)snprintf(out_buf, out_cap, "0 B");
        return;
    }

    char sign = '+';
    uint64_t mag = 0u;
    if (delta_bytes < 0) {
        sign = '-';
        mag = (uint64_t)(-(delta_bytes + 1)) + 1u;
    } else {
        mag = (uint64_t)delta_bytes;
    }

    char tmp[64];
    dw_format_bytes(mag, tmp, sizeof(tmp));
    (void)snprintf(out_buf, out_cap, "%c%s", sign, tmp);
}

void dw_format_age(int64_t age_seconds, char *out_buf, size_t out_cap) {
    if (!out_buf || out_cap == 0u) {
        return;
    }
    if (age_seconds < 0) {
        age_seconds = 0;
    }

    if (age_seconds < 60) {
        (void)snprintf(out_buf, out_cap, "<1m");
    } else if (age_seconds < 3600) {
        (void)snprintf(out_buf, out_cap, "%lldm", (long long)(age_seconds / 60));
    } else if (age_seconds < 86400) {
        (void)snprintf(out_buf, out_cap, "%lldh", (long long)(age_seconds / 3600));
    } else if (age_seconds < (int64_t)30 * 86400) {
        (void)snprintf(out_buf, out_cap, "%lldd", (long long)(age_seconds / 86400));
    } else if (age_seconds < (int64_t)365 * 86400) {
        long long months = (long long)(age_seconds / ((int64_t)30 * 86400));
        if (months < 1) {
            months = 1;
        }
        (void)snprintf(out_buf, out_cap, "%lldmo", months);
    } else {
        double years = (double)age_seconds / (86400.0 * 365.25);
        if (years < 10.0) {
            (void)snprintf(out_buf, out_cap, "%.1fy", years);
        } else {
            (void)snprintf(out_buf, out_cap, "%.0fy", years);
        }
    }
}

/* ============================================================================
 * File Type Extension Inference
 * ============================================================================
 */

static uint64_t dw_mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* Lowercase extension without the dot. Dotfiles such as ".gitignore" have none. */
static bool dw_extract_lower_ext(const char *name,
                                 size_t name_len,
                                 char *out_ext,
                                 size_t out_cap) {
    if (!name || name_len == 0u || !out_ext || out_cap < 2u) {
        return false;
    }
    size_t dot = name_len;
    for (size_t i = name_len; i > 0u; --i) {
        if (name[i - 1u] == '.') {
            dot = i - 1u;
            break;
        }
    }
    if (dot == name_len || dot == 0u || dot + 1u >= name_len) {
        return false;
    }
    size_t ext_len = name_len - (dot + 1u);
    if (ext_len >= out_cap) {
        return false;
    }
    for (size_t i = 0u; i < ext_len; ++i) {
        unsigned char ch = (unsigned char)name[dot + 1u + i];
        out_ext[i] = (char)tolower(ch);
    }
    out_ext[ext_len] = '\0';
    return true;
}

static DwFileTypeGroup dw_infer_dir_bundle_type(const char *name, size_t name_len) {
    static const struct {
        const char *ext;
        DwFileTypeGroup type;
    } k_bundles[] = {
        { "app", DW_FTYPE_BINARY },        { "framework", DW_FTYPE_BINARY }, { "dsym", DW_FTYPE_BINARY },
        { "kext", DW_FTYPE_BINARY },       { "xpc", DW_FTYPE_BINARY },       { "appex", DW_FTYPE_BINARY },
        { "bundle", DW_FTYPE_BINARY },     { "mlpackage", DW_FTYPE_MODEL },  { "mlmodelc", DW_FTYPE_MODEL },
        { "xcarchive", DW_FTYPE_ARCHIVE }, { "sparsebundle", DW_FTYPE_ARCHIVE },
    };
    char ext[32];
    if (dw_extract_lower_ext(name, name_len, ext, sizeof(ext))) {
        for (size_t i = 0u; i < sizeof(k_bundles) / sizeof(k_bundles[0]); ++i) {
            if (strcmp(ext, k_bundles[i].ext) == 0) {
                return k_bundles[i].type;
            }
        }
    }
    return DW_FTYPE_OTHER;
}

/* Slow path: walks every list. ext is lowercase and NUL-terminated. */
static DwFileTypeGroup dw_ext_type_from_lists(const char *ext) {
    static const char *const k_exts[DW_FTYPE_COUNT][93] = {
        [DW_FTYPE_CODE] = {
            "c", "h", "cc", "cpp", "cxx", "hh", "hpp", "hxx", "m", "mm", "rs", "go", "ts",
            "tsx", "mts", "cts", "js", "jsx", "mjs", "cjs", "py", "pyi", "swift", "zig", "java",
            "kt", "kts", "scala", "rb", "php", "cs", "fs", "lua", "ex", "exs", "erl", "dart",
            "sh", "bash", "zsh", "fish", "ps1", "bat", "cmd", "sql", "html", "htm", "css",
            "scss", "sass", "less", "vue", "svelte", "astro", "json", "jsonc", "yaml", "yml",
            "toml", "xml", "plist", "ini", "cfg", "conf", "cmake", "mk", "gradle", "tf", "hcl",
            "nix", "proto", "graphql", "gql", "glsl", "metal", "wgsl", "r", "jl", "asm", "s",
            "pl", "json5", "hs", "ml", "mli", "clj", "el", "vim", "hlsl", "cu", "cuh", "lock"
        },
        [DW_FTYPE_BINARY] = {
            "o", "a", "so", "dylib", "dll", "exe", "bin", "wasm", "rlib", "rmeta", "pyc", "pyo",
            "pyd", "class", "jar", "war", "ear", "dex", "obj", "lib", "pdb", "bc", "node",
            "elf", "macho", "framework", "app", "dsym", "tbd", "beam", "ll", "dwo",
            "swiftmodule", "swiftdoc", "pcm", "pch", "gch", "bundle", "kext"
        },
        [DW_FTYPE_MEDIA] = {
            "mp4", "mov", "mkv", "webm", "avi", "m4v", "wmv", "flv", "png", "jpg", "jpeg",
            "webp", "heic", "heif", "avif", "gif", "svg", "psd", "bmp", "ico", "icns", "tiff",
            "tif", "raw", "dng", "cr2", "nef", "arw", "wav", "mp3", "flac", "aac", "ogg", "m4a",
            "opus", "aiff", "mpg", "mpeg", "ai", "eps", "wma", "aif", "mid", "midi", "ttf",
            "otf", "ttc", "woff", "woff2", "exr", "hdr", "glb", "gltf", "fbx", "usdz", "blend"
        },
        [DW_FTYPE_ARCHIVE] = {
            "zip", "tar", "gz", "tgz", "zst", "zstd", "xz", "bz2", "7z", "rar", "dmg", "iso",
            "img", "pkg", "whl", "deb", "rpm", "qcow2", "vmdk", "vdi", "ova", "ovf", "crate",
            "gem", "apk", "ipa", "nupkg", "lz4", "br", "cab", "txz", "tbz2", "lzma", "mpkg",
            "egg", "snap", "flatpak", "appimage", "msi", "vhd", "vhdx", "sparseimage",
            "sparsebundle", "xip", "cpio", "ar", "vsix", "asar"
        },
        [DW_FTYPE_DATABASE] = {
            "db", "sqlite", "sqlite3", "jsonl", "ndjson", "log", "vscdb", "ldb", "sst",
            "parquet", "duckdb", "csv", "tsv", "arrow", "feather", "wal", "db-wal", "db-shm",
            "sqlite-wal", "sqlite-shm", "sqlite3-wal", "sqlite3-shm", "avro", "orc", "mdb",
            "accdb", "realm", "rdb", "aof", "idx", "pack", "rev", "vscdb-wal"
        },
        [DW_FTYPE_MODEL] = {
            "gguf", "safetensors", "pt", "pth", "ckpt", "onnx", "mlmodel", "mlpackage", "mlx",
            "ggml", "tflite", "lora", "mlmodelc", "pb", "coreml", "h5", "hdf5", "npy", "npz",
            "pkl", "pickle", "joblib", "weights", "model", "trt", "engine"
        },
        [DW_FTYPE_DOCS] = {
            "pdf", "md", "mdx", "txt", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "rtf",
            "epub", "pages", "numbers", "key", "tex", "bib", "rst", "adoc", "org", "odt", "ods",
            "odp", "markdown", "text", "mobi", "man"
        },
    };

    for (int type = 1; type < (int)DW_FTYPE_COUNT; ++type) {
        for (size_t i = 0u; k_exts[type][i] != NULL; ++i) {
            if (strcmp(ext, k_exts[type][i]) == 0) {
                return (DwFileTypeGroup)type;
            }
        }
    }
    return DW_FTYPE_OTHER;
}

static DwFileTypeGroup dw_ext_cache_get(DwExtCache *cache, const char *ext) {
    size_t len = strlen(ext);
    if (!cache || len > sizeof(uint64_t)) {
        return dw_ext_type_from_lists(ext);
    }
    uint64_t key = 0u;
    memcpy(&key, ext, len);
    DwExtCacheSlot *slot = &cache->slots[dw_mix64(key) & (DW_EXT_CACHE_SLOTS - 1u)];
    if (slot->key != key || !slot->used) {
        slot->key = key;
        slot->type = (uint8_t)dw_ext_type_from_lists(ext);
        slot->used = true;
    }
    return (DwFileTypeGroup)slot->type;
}

static bool dw_name_is(const char *name, size_t name_len, const char *lower) {
    size_t i = 0u;
    while (i < name_len && lower[i] != '\0' && tolower((unsigned char)name[i]) == lower[i]) {
        ++i;
    }
    return i == name_len && lower[i] == '\0';
}

DwFileTypeGroup dw_infer_node_type(DwExtCache *cache, const char *name, size_t name_len, bool is_dir) {
    if (is_dir) {
        return dw_infer_dir_bundle_type(name, name_len);
    }
    char ext[32];
    if (!dw_extract_lower_ext(name, name_len, ext, sizeof(ext))) {
        static const char *const k_build_files[] = { "makefile", "dockerfile", "podfile", "gemfile", "justfile" };
        for (size_t i = 0u; name_len >= 7u && i < sizeof(k_build_files) / sizeof(k_build_files[0]); ++i) {
            if (dw_name_is(name, name_len, k_build_files[i])) {
                return DW_FTYPE_CODE;
            }
        }
        return DW_FTYPE_OTHER;
    }
    /* A few whole names mean something else than their extension */
    if (strcmp(ext, "raw") == 0 && dw_name_is(name, name_len, "docker.raw")) {
        return DW_FTYPE_ARCHIVE;
    }
    if (strcmp(ext, "txt") == 0 && dw_name_is(name, name_len, "cmakelists.txt")) {
        return DW_FTYPE_CODE;
    }
    if (strcmp(ext, "backup") == 0 && name_len > 13u &&
        dw_name_is(name + name_len - 13u, 13u, ".vscdb.backup")) {
        return DW_FTYPE_DATABASE;
    }
    return dw_ext_cache_get(cache, ext);
}

/* ============================================================================
 * Tree Store: Blocks And Side Columns
 * ============================================================================
 */

_Static_assert(sizeof(DwNode) == 28u, "DwNode must stay packed: a disk has millions of them");
_Static_assert(sizeof(DwDirStats) == 80u, "DwDirStats must stay packed");
_Static_assert(DW_NAME_BLOCK_LEN > (uint32_t)UINT16_MAX + 1u, "A name must fit in one block");
_Static_assert((DW_FLAG_DELETED & ~DW_FLAG_MASK) == 0u, "DW_FLAG_MASK must cover every public flag");

#define DW_MAX_NODES (UINT32_MAX - 1u)

static DwNode *dw_node_mut(DwTree *tree, DwNodeId id) {
    return &tree->node_blocks[id >> DW_NODE_BLOCK_SHIFT][id & (DW_NODE_BLOCK_LEN - 1u)];
}

static DwDirStats *dw_dir_at(DwTree *tree, uint32_t idx) {
    return &tree->dir_blocks[idx >> DW_DIR_BLOCK_SHIFT][idx & (DW_DIR_BLOCK_LEN - 1u)];
}

/* Totals of a directory for writing, or NULL for a file. */
static DwDirStats *dw_dir_mut(DwTree *tree, DwNodeId id) {
    uint32_t idx = dw_tree_dir_index(tree, id);
    return (idx != DW_DIR_NONE) ? dw_dir_at(tree, idx) : NULL;
}

/*
 * Append blocks until the store has at least `needed`. Only the small list of
 * block pointers is ever reallocated. Pages of a new block cost nothing until used.
 */
static DwError dw_reserve_blocks(void ***list, uint32_t *count, uint32_t *cap, uint32_t needed, size_t bytes) {
    if (needed > *cap) {
        uint32_t new_cap = (*cap == 0u) ? 16u : *cap;
        while (new_cap < needed) {
            new_cap *= 2u;
        }
        void **grown = (void **)realloc(*list, (size_t)new_cap * sizeof(void *));
        if (!grown) {
            return DW_ERR_OOM;
        }
        *list = grown;
        *cap = new_cap;
    }
    while (*count < needed) {
        void *block = dw_platform_alloc_pages(bytes);
        if (!block) {
            return DW_ERR_OOM;
        }
        (*list)[(*count)++] = block;
    }
    return DW_OK;
}

static void dw_release_blocks(void **list, uint32_t *count, uint32_t keep, size_t bytes) {
    while (*count > keep) {
        dw_platform_free_pages(list[--(*count)], bytes);
    }
}

#define DW_NODE_BLOCK_BYTES  (DW_NODE_BLOCK_LEN * sizeof(DwNode))
#define DW_MTIME_BLOCK_BYTES (DW_NODE_BLOCK_LEN * sizeof(uint32_t))
#define DW_DIR_BLOCK_BYTES   (DW_DIR_BLOCK_LEN * sizeof(DwDirStats))

static uint32_t dw_blocks_for(uint32_t items, uint32_t shift) {
    return (items >> shift) + (((items & ((1u << shift) - 1u)) != 0u) ? 1u : 0u);
}

static void dw_release_nodes(DwTree *tree, uint32_t keep) {
    for (uint32_t i = keep; i < tree->node_block_count; ++i) {
        dw_platform_free_pages(tree->mtime_blocks[i], DW_MTIME_BLOCK_BYTES);
    }
    dw_release_blocks((void **)tree->node_blocks, &tree->node_block_count, keep, DW_NODE_BLOCK_BYTES);
}

static DwError dw_reserve_nodes(DwTree *tree, uint32_t needed) {
    const uint32_t have = tree->node_block_count;
    const uint32_t blocks = dw_blocks_for(needed, DW_NODE_BLOCK_SHIFT);
    if (blocks <= have) {
        return DW_OK;
    }
    /* One entry per node block. This list only ever holds a few hundred pointers */
    uint32_t **mtimes = (uint32_t **)realloc(tree->mtime_blocks, (size_t)blocks * sizeof(*mtimes));
    if (!mtimes) {
        return DW_ERR_OOM;
    }
    tree->mtime_blocks = mtimes;
    for (uint32_t i = have; i < blocks; ++i) {
        mtimes[i] = NULL;
    }
    return dw_reserve_blocks((void ***)&tree->node_blocks, &tree->node_block_count, &tree->node_block_cap,
                             blocks, DW_NODE_BLOCK_BYTES);
}

/* Keep an mtime that differs from acquired_time. Untouched pages of the column stay free. */
static DwError dw_store_mtime(DwTree *tree, DwNodeId id, uint32_t mtime) {
    uint32_t **block = &tree->mtime_blocks[id >> DW_NODE_BLOCK_SHIFT];
    if (!*block) {
        *block = (uint32_t *)dw_platform_alloc_pages(DW_MTIME_BLOCK_BYTES);
        if (!*block) {
            return DW_ERR_OOM;
        }
    }
    (*block)[id & (DW_NODE_BLOCK_LEN - 1u)] = mtime;
    return DW_OK;
}

static DwError dw_reserve_dirs(DwTree *tree, uint32_t needed) {
    return dw_reserve_blocks((void ***)&tree->dir_blocks, &tree->dir_block_count, &tree->dir_block_cap,
                             dw_blocks_for(needed, DW_DIR_BLOCK_SHIFT), DW_DIR_BLOCK_BYTES);
}

/* Nodes are stored in ID order, so appending keeps the column sorted. */
static DwError dw_side_append(DwSideColumn *col, DwNodeId id, uint64_t value) {
    if (col->count == col->cap) {
        uint32_t new_cap = (col->cap < 64u) ? 64u : col->cap + col->cap / 2u;
        if (new_cap <= col->cap) {
            return DW_ERR_FULL;
        }
        DwNodeId *ids = (DwNodeId *)realloc(col->ids, (size_t)new_cap * sizeof(*ids));
        if (!ids) {
            return DW_ERR_OOM;
        }
        col->ids = ids;
        uint64_t *values = (uint64_t *)realloc(col->values, (size_t)new_cap * sizeof(*values));
        if (!values) {
            return DW_ERR_OOM;
        }
        col->values = values;
        col->cap = new_cap;
    }
    col->ids[col->count] = id;
    col->values[col->count] = value;
    col->count++;
    return DW_OK;
}

/* Position of id in a sorted list, or count when it is not there. */
static uint32_t dw_find_id(const DwNodeId *ids, uint32_t count, DwNodeId id) {
    uint32_t lo = 0u;
    uint32_t hi = count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (ids[mid] < id) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return (lo < count && ids[lo] == id) ? lo : count;
}

uint64_t dw_tree_side_value(const DwTree *tree, DwSideKind kind, DwNodeId node_id) {
    const DwSideColumn *col = &tree->side[kind];
    uint32_t at = dw_find_id(col->ids, col->count, node_id);
    return (at < col->count) ? col->values[at] : 0u;
}

static void dw_side_free(DwSideColumn *col) {
    free(col->ids);
    free(col->values);
    memset(col, 0, sizeof(*col));
}

/* ============================================================================
 * Tree Store: Names
 * ============================================================================
 *
 * A disk repeats its basenames: 16.5 million nodes in one home folder have 2.0
 * million different names. The index maps a name to its stored copy while nodes
 * are being added. A slot holds the hash in its high half and the name_ref in
 * its low half, and 0 is a free slot because name_ref 0 is the empty name.
 */

struct DwNameIndex {
    uint64_t *slots;
    uint32_t cap; /* Power of two */
    uint32_t used;
};

static uint32_t dw_name_hash(const char *name, size_t len) {
    uint64_t h = (uint64_t)len * 0x9e3779b97f4a7c15ULL;
    while (len >= 8u) {
        uint64_t w;
        memcpy(&w, name, sizeof(w));
        h = (h ^ w) * 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 31;
        name += 8;
        len -= 8u;
    }
    uint64_t tail = 0u;
    memcpy(&tail, name, len);
    return (uint32_t)(dw_mix64(h ^ tail) >> 32);
}

static const char *dw_name_at(const DwTree *tree, uint32_t ref) {
    return tree->name_blocks[ref >> DW_NAME_BLOCK_SHIFT] + (ref & (DW_NAME_BLOCK_LEN - 1u));
}

static void dw_name_index_free(DwTree *tree) {
    if (tree->name_index) {
        dw_platform_free_pages(tree->name_index->slots, (size_t)tree->name_index->cap * sizeof(uint64_t));
        free(tree->name_index);
        tree->name_index = NULL;
    }
}

/* Make room for `extra` more names at a load of at most 3/4. */
static DwError dw_name_index_reserve(DwTree *tree, uint32_t extra) {
    DwNameIndex *ix = tree->name_index;
    if (!ix) {
        ix = (DwNameIndex *)calloc(1u, sizeof(*ix));
        if (!ix) {
            return DW_ERR_OOM;
        }
        tree->name_index = ix;
    }
    uint64_t want = (uint64_t)ix->used + extra;
    if (want * 4u <= (uint64_t)ix->cap * 3u) {
        return DW_OK;
    }
    uint64_t new_cap = (ix->cap == 0u) ? 1024u : (uint64_t)ix->cap * 2u;
    while (want * 4u > new_cap * 3u) {
        new_cap *= 2u;
    }
    if (new_cap > (uint64_t)1u << 31) {
        return DW_ERR_FULL;
    }
    uint64_t *slots = (uint64_t *)dw_platform_alloc_pages((size_t)new_cap * sizeof(*slots));
    if (!slots) {
        return DW_ERR_OOM;
    }
    const uint32_t mask = (uint32_t)new_cap - 1u;
    for (uint32_t i = 0u; i < ix->cap; ++i) {
        if (ix->slots[i] != 0u) {
            uint32_t at = (uint32_t)(ix->slots[i] >> 32) & mask;
            while (slots[at] != 0u) {
                at = (at + 1u) & mask;
            }
            slots[at] = ix->slots[i];
        }
    }
    dw_platform_free_pages(ix->slots, (size_t)ix->cap * sizeof(*slots));
    ix->slots = slots;
    ix->cap = (uint32_t)new_cap;
    return DW_OK;
}

/* Copy a name into the store. The empty name is always ref 0. */
static DwError dw_name_store(DwTree *tree, const char *name, size_t len, uint32_t *out_ref) {
    if (tree->name_block_count == 0u || DW_NAME_BLOCK_LEN - tree->name_block_used < len + 1u) {
        if (tree->name_block_count >= (1u << (32u - DW_NAME_BLOCK_SHIFT))) {
            return DW_ERR_FULL; /* 4 GiB of different names */
        }
        DwError err = dw_reserve_blocks((void ***)&tree->name_blocks, &tree->name_block_count,
                                        &tree->name_block_cap, tree->name_block_count + 1u, DW_NAME_BLOCK_LEN);
        if (err != DW_OK) {
            return err;
        }
        tree->name_block_used = 0u;
        if (tree->name_block_count == 1u) {
            tree->name_blocks[0][0] = '\0';
            tree->name_block_used = 1u;
        }
    }
    uint32_t block = tree->name_block_count - 1u;
    char *dst = tree->name_blocks[block] + tree->name_block_used;
    memcpy(dst, name, len);
    dst[len] = '\0';
    *out_ref = (block << DW_NAME_BLOCK_SHIFT) | tree->name_block_used;
    tree->name_block_used += (uint32_t)len + 1u;
    return DW_OK;
}

/* Ref of a stored copy of the name. The index must have room, see dw_name_index_reserve(). */
static DwError dw_name_intern(DwTree *tree, const char *name, size_t len, uint32_t *out_ref) {
    if (len == 0u) {
        *out_ref = 0u;
        return DW_OK;
    }
    DwNameIndex *ix = tree->name_index;
    const uint32_t mask = ix->cap - 1u;
    uint32_t hash = dw_name_hash(name, len);
    uint32_t at = hash & mask;
    for (; ix->slots[at] != 0u; at = (at + 1u) & mask) {
        if ((uint32_t)(ix->slots[at] >> 32) == hash) {
            uint32_t ref = (uint32_t)ix->slots[at];
            const char *stored = dw_name_at(tree, ref);
            if (strncmp(stored, name, len) == 0 && stored[len] == '\0') {
                *out_ref = ref;
                return DW_OK;
            }
        }
    }
    DwError err = dw_name_store(tree, name, len, out_ref);
    if (err == DW_OK) {
        ix->slots[at] = ((uint64_t)hash << 32) | *out_ref;
        ix->used++;
    }
    return err;
}

/* ============================================================================
 * Growth Map
 * ============================================================================
 *
 * A file's delta is 0, or its whole size when it is new, or something else when
 * the baseline has it with another size. The baseline stores few files, so the
 * third case is a short sorted list and the second one bit per node.
 */

static size_t dw_growth_dir_bytes(uint32_t dir_count) {
    return ((size_t)dir_count + 1u) * sizeof(int64_t);
}

static size_t dw_growth_bit_bytes(uint32_t node_count) {
    return (size_t)node_count / 8u + 1u;
}

struct DwGrowthMap {
    int64_t *dir_delta;  /* By DwDirStats index */
    uint8_t *file_new;   /* Bit per node: the delta equals the file's physical bytes */
    DwNodeId *file_ids;  /* Sorted by dw_growth_seal() */
    int64_t *file_delta;
    uint32_t dir_count;
    uint32_t node_count;
    uint32_t file_count;
    uint32_t file_cap;
};

/* ============================================================================
 * Tree Lifecycle
 * ============================================================================
 */

static bool dw_is_path_sep(char ch) {
#if defined(_WIN32)
    return ch == '/' || ch == '\\';
#else
    return ch == '/';
#endif
}

static DwError dw_normalize_root_path(const char *src,
                                      char *out_buf,
                                      size_t out_cap) {
    if (!out_buf || out_cap < 2u) {
        return DW_ERR_INVALID_ARG;
    }
    if (!src || src[0] == '\0') {
        out_buf[0] = '/';
        out_buf[1] = '\0';
        return DW_OK;
    }

    size_t len = strlen(src);
    if (len >= out_cap) {
        return DW_ERR_INVALID_ARG;
    }

    while (len > 1u && dw_is_path_sep(src[len - 1u])) {
        /* Preserve Windows drive root such as "C:/" or "C:\". */
        if (len == 3u && isalpha((unsigned char)src[0]) && src[1] == ':') {
            break;
        }
        len--;
    }

    memcpy(out_buf, src, len);
    out_buf[len] = '\0';
    return DW_OK;
}

static void dw_extract_root_basename(const char *root_path,
                                     const char **out_name,
                                     uint16_t *out_len) {
    size_t len = strlen(root_path);
    if (len == 0u) {
        *out_name = "/";
        *out_len = 1u;
        return;
    }
    if (len == 1u && dw_is_path_sep(root_path[0])) {
        *out_name = root_path;
        *out_len = 1u;
        return;
    }
    if (len == 3u && isalpha((unsigned char)root_path[0]) &&
        root_path[1] == ':' && dw_is_path_sep(root_path[2])) {
        *out_name = root_path;
        *out_len = 3u;
        return;
    }

    size_t pos = len;
    while (pos > 0u && !dw_is_path_sep(root_path[pos - 1u])) {
        pos--;
    }
    size_t seg_len = len - pos;
    if (seg_len == 0u) {
        *out_name = root_path;
        *out_len = (len > (size_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)len;
        return;
    }
    *out_name = root_path + pos;
    *out_len = (seg_len > (size_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)seg_len;
}

static uint32_t dw_clamp_time(int64_t t) {
    return (t <= 0) ? 0u : ((t < (int64_t)UINT32_MAX) ? (uint32_t)t : UINT32_MAX);
}

/* Fill in one node. dir_idx is used only when the input is a directory. */
static DwError dw_store_node(DwTree *tree, DwNodeId id, DwNodeId parent, DwNodeId next, uint32_t name_ref,
                             const DwNodeInput *in, uint32_t flags, uint8_t file_type, uint32_t dir_idx) {
    const bool is_dir = (flags & DW_FLAG_DIR) != 0u;
    const int64_t acquired = (in->birthtime > in->mtime) ? in->birthtime : in->mtime;
    DwError err = DW_OK;

    DwNode *n = dw_node_mut(tree, id);
    n->parent = parent;
    n->next_sibling = next;
    n->name_ref = name_ref;
    n->acquired_time = dw_clamp_time(acquired);
    n->attrs = (flags & DW_FLAG_MASK) | ((uint32_t)file_type << DW_ATTR_FTYPE_SHIFT);

    const uint32_t mtime = dw_clamp_time(in->mtime);
    if (mtime != n->acquired_time) {
        n->attrs |= DW_ATTR_MTIME;
        err = dw_store_mtime(tree, id, mtime);
    }
    if (in->logical_size < DW_WIDE_U32) {
        n->logical_size = (uint32_t)in->logical_size;
    } else {
        n->logical_size = DW_WIDE_U32;
        err = (err == DW_OK) ? dw_side_append(&tree->side[DW_SIDE_LOGICAL], id, in->logical_size) : err;
    }

    if (is_dir) {
        n->alloc_or_dir = dir_idx;
        DwDirStats *d = dw_dir_at(tree, dir_idx);
        memset(d, 0, sizeof(*d));
        d->first_child = DW_NODE_NONE;
        return err;
    }

    if (in->alloc_size < DW_WIDE_U32) {
        n->alloc_or_dir = (uint32_t)in->alloc_size;
    } else {
        n->alloc_or_dir = DW_WIDE_U32;
        err = (err == DW_OK) ? dw_side_append(&tree->side[DW_SIDE_ALLOC], id, in->alloc_size) : err;
    }
    if (in->private_size == in->alloc_size) {
        n->attrs |= DW_ATTR_PRIVATE_ALL;
    } else if (in->private_size > 0u) {
        n->attrs |= DW_ATTR_PRIVATE_SIDE;
        err = (err == DW_OK) ? dw_side_append(&tree->side[DW_SIDE_PRIVATE], id, in->private_size) : err;
    }
    return err;
}

static DwError dw_tree_init_root_node_locked(DwTree *tree) {
    const char *name = NULL;
    uint16_t len = 0u;
    dw_extract_root_basename(tree->root_path, &name, &len);

    uint32_t ref = 0u;
    DwError err = dw_reserve_nodes(tree, 1u);
    if (err == DW_OK) {
        err = dw_reserve_dirs(tree, 1u);
    }
    if (err == DW_OK) {
        err = dw_name_store(tree, name, len, &ref);
    }
    if (err != DW_OK) {
        return err;
    }
    DwNodeInput root;
    memset(&root, 0, sizeof(root));
    err = dw_store_node(tree, 0u, DW_NODE_NONE, DW_NODE_NONE, ref, &root, DW_FLAG_DIR, (uint8_t)DW_FTYPE_OTHER, 0u);
    if (err == DW_OK) {
        tree->count = 1u;
        tree->dir_count = 1u;
    }
    return err;
}

/* Free all nodes and everything computed from them. */
static void dw_tree_clear_locked(DwTree *tree) {
    dw_release_nodes(tree, 0u);
    dw_release_blocks((void **)tree->dir_blocks, &tree->dir_block_count, 0u, DW_DIR_BLOCK_BYTES);
    dw_release_blocks((void **)tree->name_blocks, &tree->name_block_count, 0u, DW_NAME_BLOCK_LEN);
    tree->name_block_used = 0u;
    for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
        dw_side_free(&tree->side[k]);
    }
    dw_name_index_free(tree);
    dw_class_column_free(tree->node_class, tree->node_class_len);
    tree->node_class = NULL;
    tree->node_class_len = 0u;
    dw_growth_destroy(tree->growth);
    tree->growth = NULL;
    tree->count = 0u;
    tree->dir_count = 0u;
    tree->is_imported = false;
    tree->has_growth_diff = false;
    tree->growth_baseline_epoch = 0;
    tree->last_scan_incremental = false;
    tree->last_scan_cached_dirs = 0u;
    tree->last_scan_dirty_dirs = 0u;
    memset(&tree->volume, 0, sizeof(tree->volume));
}

DwError dw_tree_init(DwTree *tree, const char *root_path) {
    if (!tree) {
        return DW_ERR_INVALID_ARG;
    }
    memset(tree, 0, sizeof(*tree));

    DwError err = dw_normalize_root_path(root_path, tree->root_path, sizeof(tree->root_path));
    if (err != DW_OK) {
        return err;
    }

    DwMutex *mu = (DwMutex *)calloc(1u, sizeof(DwMutex));
    if (!mu) {
        return DW_ERR_OOM;
    }
    if (!dw_mutex_init(mu)) {
        free(mu);
        return DW_ERR_IO;
    }
    tree->lock = mu;

    tree->scan_epoch = (int64_t)time(NULL);
    err = dw_tree_init_root_node_locked(tree);
    if (err != DW_OK) {
        dw_tree_destroy(tree);
    }
    return err;
}

void dw_tree_destroy(DwTree *tree) {
    if (!tree) {
        return;
    }
    dw_tree_clear_locked(tree);
    free(tree->node_blocks);
    free(tree->mtime_blocks);
    free(tree->dir_blocks);
    free(tree->name_blocks);
    if (tree->lock) {
        DwMutex *mu = (DwMutex *)tree->lock;
        dw_mutex_destroy(mu);
        free(mu);
    }
    memset(tree, 0, sizeof(*tree));
}

DwError dw_tree_reset(DwTree *tree, const char *root_path) {
    if (!tree || !tree->lock) {
        return DW_ERR_INVALID_ARG;
    }

    char normalized[DW_PATH_MAX];
    DwError err = dw_normalize_root_path(root_path, normalized, sizeof(normalized));
    if (err != DW_OK) {
        return err;
    }

    dw_tree_lock(tree);
    memcpy(tree->root_path, normalized, sizeof(tree->root_path));
    dw_tree_clear_locked(tree);
    tree->scan_epoch = (int64_t)time(NULL);
    err = dw_tree_init_root_node_locked(tree);
    dw_tree_unlock(tree);
    return err;
}

void dw_tree_shrink_to_fit(DwTree *tree) {
    if (!tree) {
        return;
    }
    dw_name_index_free(tree);
    dw_release_nodes(tree, dw_blocks_for(tree->count, DW_NODE_BLOCK_SHIFT));
    dw_release_blocks((void **)tree->dir_blocks, &tree->dir_block_count,
                      dw_blocks_for(tree->dir_count, DW_DIR_BLOCK_SHIFT), DW_DIR_BLOCK_BYTES);
    for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
        DwSideColumn *col = &tree->side[k];
        if (col->count == 0u) {
            dw_side_free(col);
        } else if (col->count < col->cap) {
            /* A failed shrink leaves the old block in place, which is still valid */
            DwNodeId *ids = (DwNodeId *)realloc(col->ids, (size_t)col->count * sizeof(*ids));
            col->ids = ids ? ids : col->ids;
            uint64_t *values = (uint64_t *)realloc(col->values, (size_t)col->count * sizeof(*values));
            col->values = values ? values : col->values;
            col->cap = col->count;
        }
    }
}

size_t dw_tree_memory_bytes(const DwTree *tree) {
    if (!tree) {
        return 0u;
    }
    /* Pages of the last block are only backed by memory once nodes use them */
    size_t bytes = (size_t)tree->count * sizeof(DwNode) + (size_t)tree->dir_count * sizeof(DwDirStats);
    if (tree->name_block_count > 0u) {
        bytes += (size_t)(tree->name_block_count - 1u) * DW_NAME_BLOCK_LEN + tree->name_block_used;
    }
    for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
        bytes += (size_t)tree->side[k].cap * (sizeof(DwNodeId) + sizeof(uint64_t));
    }
    if (tree->name_index) {
        bytes += (size_t)tree->name_index->cap * sizeof(uint64_t);
    }
    bytes += (size_t)tree->node_class_len * sizeof(uint16_t);
    if (tree->growth) {
        const DwGrowthMap *g = tree->growth;
        bytes += (size_t)g->dir_count * sizeof(int64_t) + ((size_t)g->node_count + 7u) / 8u +
                 (size_t)g->file_cap * (sizeof(DwNodeId) + sizeof(int64_t));
    }
    return bytes;
}

void dw_tree_lock(DwTree *tree) {
    if (tree && tree->lock) {
        dw_mutex_lock((DwMutex *)tree->lock);
    }
}

void dw_tree_unlock(DwTree *tree) {
    if (tree && tree->lock) {
        dw_mutex_unlock((DwMutex *)tree->lock);
    }
}

/* ============================================================================
 * Adding Nodes
 * ============================================================================
 */

static size_t dw_input_name_len(const DwNodeInput *in) {
    if (!in->name) {
        return 0u;
    }
    /* Stored names are read up to their NUL, so an embedded one ends the name here too */
    const size_t max = (in->name_len > 0u) ? in->name_len : UINT16_MAX;
    const char *nul = (const char *)memchr(in->name, '\0', max);
    return nul ? (size_t)(nul - in->name) : max;
}

static DwError dw_add_batch_locked(DwTree *tree, DwNodeId parent_id, const DwNodeInput *inputs,
                                   uint32_t batch_count, DwNodeId *out_first_id) {
    if (parent_id >= tree->count || !dw_tree_is_dir(tree, parent_id)) {
        return DW_ERR_INVALID_ARG;
    }
    if (batch_count > DW_MAX_NODES - tree->count) {
        return DW_ERR_FULL;
    }
    uint32_t new_dirs = 0u;
    for (uint32_t i = 0u; i < batch_count; ++i) {
        new_dirs += ((inputs[i].flags & DW_FLAG_DIR) != 0u) ? 1u : 0u;
    }

    const DwNodeId first_id = tree->count;
    DwError err = dw_reserve_nodes(tree, first_id + batch_count);
    if (err == DW_OK) {
        err = dw_reserve_dirs(tree, tree->dir_count + new_dirs);
    }
    if (err == DW_OK) {
        err = dw_name_index_reserve(tree, batch_count);
    }

    /* Nothing below is visible before the counts are raised, so an error leaves the tree as it was */
    uint32_t side_counts[DW_SIDE_COUNT];
    for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
        side_counts[k] = tree->side[k].count;
    }
    const DwNodeId prev_first = dw_tree_first_child(tree, parent_id);
    uint32_t dir_idx = tree->dir_count;
    for (uint32_t i = 0u; i < batch_count && err == DW_OK; ++i) {
        const DwNodeInput *in = &inputs[i];
        const size_t len = dw_input_name_len(in);
        uint32_t flags = in->flags;
        if (len > 0u && in->name[0] == '.') {
            flags |= DW_FLAG_HIDDEN;
        }
        const bool is_dir = (flags & DW_FLAG_DIR) != 0u;
        uint8_t type = (uint8_t)DW_FTYPE_OTHER;
        if (!is_dir) {
            type = (in->file_type < (uint8_t)DW_FTYPE_COUNT)
                       ? in->file_type
                       : (uint8_t)dw_infer_node_type(NULL, in->name, len, false);
        }
        uint32_t ref = 0u;
        err = dw_name_intern(tree, in->name, len, &ref);
        if (err == DW_OK) {
            DwNodeId next = (i + 1u < batch_count) ? first_id + i + 1u : prev_first;
            err = dw_store_node(tree, first_id + i, parent_id, next, ref, in, flags, type, dir_idx);
            dir_idx += is_dir ? 1u : 0u;
        }
    }
    if (err != DW_OK) {
        for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
            tree->side[k].count = side_counts[k];
        }
        return err;
    }

    dw_dir_mut(tree, parent_id)->first_child = first_id;
    tree->count += batch_count;
    tree->dir_count = dir_idx;
    if (out_first_id) {
        *out_first_id = first_id;
    }
    return DW_OK;
}

DwError dw_tree_add_batch(DwTree *tree,
                          DwNodeId parent_id,
                          const DwNodeInput *inputs,
                          uint32_t batch_count,
                          DwNodeId *out_first_id) {
    if (!tree || !tree->lock) {
        return DW_ERR_INVALID_ARG;
    }
    if (batch_count == 0u) {
        if (out_first_id) {
            *out_first_id = DW_NODE_NONE;
        }
        return DW_OK;
    }
    if (!inputs) {
        return DW_ERR_INVALID_ARG;
    }
    dw_tree_lock(tree);
    DwError err = dw_add_batch_locked(tree, parent_id, inputs, batch_count, out_first_id);
    dw_tree_unlock(tree);
    return err;
}

DwError dw_tree_add_node(DwTree *tree,
                         DwNodeId parent_id,
                         const DwNodeInput *input,
                         DwNodeId *out_id) {
    if (!input) {
        return DW_ERR_INVALID_ARG;
    }
    return dw_tree_add_batch(tree, parent_id, input, 1u, out_id);
}

DwError dw_tree_set_root(DwTree *tree, const DwNodeInput *root) {
    if (!tree || !tree->lock || !root) {
        return DW_ERR_INVALID_ARG;
    }
    dw_tree_lock(tree);
    DwError err = DW_ERR_INVALID_ARG;
    if (tree->count == 1u) {
        for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
            tree->side[k].count = 0u;
        }
        uint8_t type = (root->file_type < (uint8_t)DW_FTYPE_COUNT) ? root->file_type : (uint8_t)DW_FTYPE_OTHER;
        err = dw_store_node(tree, 0u, DW_NODE_NONE, DW_NODE_NONE, dw_tree_node(tree, 0u)->name_ref, root,
                            root->flags, type, 0u);
        tree->dir_count = ((root->flags & DW_FLAG_DIR) != 0u) ? 1u : 0u;
    }
    dw_tree_unlock(tree);
    return err;
}

void dw_tree_add_flags(DwTree *tree, DwNodeId node_id, uint32_t extra_flags) {
    if (!tree || extra_flags == 0u) {
        return;
    }
    dw_tree_lock(tree);
    if (node_id < tree->count) {
        /* A file has no DwDirStats, so it can never become a directory here */
        dw_node_mut(tree, node_id)->attrs |= extra_flags & DW_FLAG_MASK & ~DW_FLAG_DIR;
    }
    dw_tree_unlock(tree);
}

void dw_tree_clear_flags(DwTree *tree, DwNodeId node_id, uint32_t clear_flags) {
    if (!tree || clear_flags == 0u) {
        return;
    }
    const uint32_t safe_mask = clear_flags & DW_FLAG_MASK & ~(DW_FLAG_DIR | DW_FLAG_DELETED);
    if (safe_mask == 0u) {
        return;
    }
    dw_tree_lock(tree);
    if (node_id < tree->count) {
        dw_node_mut(tree, node_id)->attrs &= ~safe_mask;
    }
    dw_tree_unlock(tree);
}

DwError dw_tree_update_dir_meta(DwTree *tree,
                                DwNodeId node_id,
                                int64_t birthtime,
                                int64_t mtime,
                                uint32_t set_flags,
                                uint32_t clear_flags,
                                bool *out_changed) {
    if (!tree || !tree->lock) {
        return DW_ERR_INVALID_ARG;
    }
    dw_tree_lock(tree);
    DwError err = DW_ERR_INVALID_ARG;
    if (node_id < tree->count && dw_tree_is_dir(tree, node_id)) {
        DwNode *n = dw_node_mut(tree, node_id);
        const DwNode before = *n;
        const int64_t mtime_before = dw_tree_mtime(tree, node_id);
        const uint32_t safe_clear = clear_flags & DW_FLAG_MASK & ~(DW_FLAG_DIR | DW_FLAG_DELETED);
        const uint32_t safe_set = set_flags & DW_FLAG_MASK & ~(DW_FLAG_DIR | DW_FLAG_DELETED);
        n->attrs = (n->attrs & ~safe_clear) | safe_set;

        const int64_t acquired = (birthtime > mtime) ? birthtime : mtime;
        n->acquired_time = dw_clamp_time(acquired);
        const uint32_t clamped_mt = dw_clamp_time(mtime);
        if (clamped_mt != n->acquired_time) {
            err = dw_store_mtime(tree, node_id, clamped_mt);
            if (err == DW_OK) {
                n->attrs |= DW_ATTR_MTIME;
            }
        } else {
            n->attrs &= ~DW_ATTR_MTIME;
            err = DW_OK;
        }
        if (out_changed) {
            *out_changed = before.attrs != n->attrs || before.acquired_time != n->acquired_time ||
                           mtime_before != dw_tree_mtime(tree, node_id);
        }
    }
    dw_tree_unlock(tree);
    return err;
}

/* ============================================================================
 * Tree Store: Patching A Saved Tree
 * ============================================================================ */

DwError dw_tree_alloc_shape(DwTree *tree, uint32_t nodes, uint32_t dirs, uint32_t name_blocks, uint32_t name_used) {
    if (!tree || nodes == 0u || dirs == 0u || name_blocks == 0u || name_used == 0u || name_used > DW_NAME_BLOCK_LEN) {
        return DW_ERR_INVALID_ARG;
    }
    dw_tree_clear_locked(tree);
    DwError err = dw_reserve_nodes(tree, nodes);
    if (err == DW_OK) {
        err = dw_reserve_dirs(tree, dirs);
    }
    if (err == DW_OK) {
        err = dw_reserve_blocks((void ***)&tree->name_blocks, &tree->name_block_count, &tree->name_block_cap,
                                name_blocks, DW_NAME_BLOCK_LEN);
    }
    if (err == DW_OK) {
        tree->name_block_used = name_used;
        tree->count = nodes;
        tree->dir_count = dirs;
    }
    return err;
}

uint32_t *dw_tree_alloc_mtime_block(DwTree *tree, uint32_t block) {
    if (tree->mtime_blocks[block] == NULL) {
        tree->mtime_blocks[block] = (uint32_t *)dw_platform_alloc_pages(DW_MTIME_BLOCK_BYTES);
    }
    return tree->mtime_blocks[block];
}

static uint32_t dw_name_block_end(const DwTree *tree, uint32_t block) {
    return (block + 1u == tree->name_block_count) ? tree->name_block_used : DW_NAME_BLOCK_LEN;
}

typedef struct DwNameJob {
    DwTree *tree;
    uint32_t counts[DW_PARALLEL_MAX];
} DwNameJob;

/*
 * Visit every stored name of a block. The root's name comes first in block 0. It is stored
 * without looking for a copy, so leave it out and keep every indexed name unique.
 */
#define DW_EACH_NAME(tree, block, at, len)                                                        \
    for (uint32_t at = (block) == 0u ? 1u + (uint32_t)strlen((tree)->name_blocks[0] + 1) + 1u : 0u, \
                  end_ = dw_name_block_end(tree, block), len = 0u;                                \
         at < end_ && (len = (uint32_t)strlen((tree)->name_blocks[block] + at)) > 0u; at += len + 1u)

static void dw_name_count_block(void *ctx, uint32_t block, uint32_t worker) {
    DwNameJob *job = (DwNameJob *)ctx;
    uint32_t n = 0u;
    DW_EACH_NAME(job->tree, block, at, len) {
        ++n;
    }
    job->counts[worker] += n;
}

static void dw_name_index_block(void *ctx, uint32_t block, uint32_t worker) {
    DwTree *tree = ((DwNameJob *)ctx)->tree;
    DwNameIndex *ix = tree->name_index;
    const uint32_t mask = ix->cap - 1u;
    (void)worker;
    DW_EACH_NAME(tree, block, at, len) {
        const uint32_t hash = dw_name_hash(tree->name_blocks[block] + at, len);
        const uint64_t slot = ((uint64_t)hash << 32) | (block << DW_NAME_BLOCK_SHIFT) | at;
        uint32_t i = hash & mask;
#if defined(__GNUC__) || defined(__clang__)
        uint64_t unused = 0u;
        while (!__atomic_compare_exchange_n(&ix->slots[i], &unused, slot, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            i = (i + 1u) & mask;
            unused = 0u;
        }
#else
        while (ix->slots[i] != 0u) {
            i = (i + 1u) & mask;
        }
        ix->slots[i] = slot;
#endif
    }
}

DwError dw_tree_index_names(DwTree *tree) {
    DwNameJob job;
    memset(&job, 0, sizeof(job));
    job.tree = tree;
    dw_platform_parallel_for(tree->name_block_count, dw_name_count_block, &job);
    uint32_t names = 0u;
    for (uint32_t i = 0u; i < DW_PARALLEL_MAX; ++i) {
        names += job.counts[i];
    }
    dw_name_index_free(tree);
    DwError err = dw_name_index_reserve(tree, names + 1u);
    if (err == DW_OK) {
        dw_platform_parallel_for(tree->name_block_count, dw_name_index_block, &job);
        tree->name_index->used = names;
    }
    return err;
}

DwNodeId dw_tree_find_child(const DwTree *tree, DwNodeId dir, const char *name, size_t len, const uint64_t *dead) {
    const DwNameIndex *ix = tree->name_index;
    if (!ix || ix->cap == 0u || len == 0u) {
        return DW_NODE_NONE;
    }
    const uint32_t hash = dw_name_hash(name, len);
    uint32_t ref = 0u;
    for (uint32_t at = hash & (ix->cap - 1u); ix->slots[at] != 0u && ref == 0u; at = (at + 1u) & (ix->cap - 1u)) {
        if ((uint32_t)(ix->slots[at] >> 32) == hash) {
            const char *stored = dw_name_at(tree, (uint32_t)ix->slots[at]);
            if (strncmp(stored, name, len) == 0 && stored[len] == '\0') {
                ref = (uint32_t)ix->slots[at];
            }
        }
    }
    DwNodeId child = (ref != 0u) ? dw_tree_first_child(tree, dir) : DW_NODE_NONE;
    while (child != DW_NODE_NONE && (dw_tree_node(tree, child)->name_ref != ref || (dead && dw_bit_get(dead, child)))) {
        child = dw_tree_next_sibling(tree, child);
    }
    return child;
}

DwError dw_tree_compact_names(DwTree *tree) {
    DwTree kept;
    memset(&kept, 0, sizeof(kept));
    DwError err = DW_OK;
    for (DwNodeId id = 0u; id < tree->count && err == DW_OK; ++id) {
        DwNode *n = dw_node_mut(tree, id);
        const char *name = dw_name_at(tree, n->name_ref);
        const size_t len = strlen(name);
        if (id == 0u) {
            err = dw_name_store(&kept, name, len, &n->name_ref);
            continue;
        }
        err = dw_name_index_reserve(&kept, 1u);
        if (err == DW_OK) {
            err = dw_name_intern(&kept, name, len, &n->name_ref);
        }
    }
    /* Nodes may already point into the new store, so an error leaves the tree unusable */
    dw_name_index_free(&kept);
    dw_name_index_free(tree);
    dw_release_blocks((void **)tree->name_blocks, &tree->name_block_count, 0u, DW_NAME_BLOCK_LEN);
    free(tree->name_blocks);
    tree->name_blocks = kept.name_blocks;
    tree->name_block_count = kept.name_block_count;
    tree->name_block_cap = kept.name_block_cap;
    tree->name_block_used = kept.name_block_used;
    return err;
}

static void dw_link_reset_dirs(void *ctx, uint32_t block, uint32_t worker) {
    DwTree *tree = (DwTree *)ctx;
    (void)worker;
    for (uint32_t i = 0u; i < DW_DIR_BLOCK_LEN; ++i) {
        tree->dir_blocks[block][i].first_child = DW_NODE_NONE;
    }
}

/*
 * Nodes of one listing sit next to each other, so link each run of siblings locally and
 * put it in front of the list its folder has so far. Only that last step is shared.
 */
static void dw_link_block(void *ctx, uint32_t block, uint32_t worker) {
    DwTree *tree = (DwTree *)ctx;
    (void)worker;
    const uint32_t base = block << DW_NODE_BLOCK_SHIFT;
    const uint32_t end = (tree->count - base < DW_NODE_BLOCK_LEN) ? tree->count - base : DW_NODE_BLOCK_LEN;
    DwNode *nodes = tree->node_blocks[block];
    uint32_t i = (base == 0u) ? 1u : 0u;
    while (i < end) {
        const uint32_t first = i;
        const DwNodeId parent = nodes[i].parent;
        while (i + 1u < end && nodes[i + 1u].parent == parent) {
            nodes[i].next_sibling = base + i + 1u;
            ++i;
        }
        DwDirStats *d = dw_dir_mut(tree, parent);
#if defined(__GNUC__) || defined(__clang__)
        nodes[i].next_sibling = __atomic_exchange_n(&d->first_child, base + first, __ATOMIC_RELAXED);
#else
        nodes[i].next_sibling = d->first_child;
        d->first_child = base + first;
#endif
        ++i;
    }
}

void dw_tree_link_children(DwTree *tree) {
    dw_platform_parallel_for(dw_blocks_for(tree->dir_count, DW_DIR_BLOCK_SHIFT), dw_link_reset_dirs, tree);
    dw_platform_parallel_for(dw_blocks_for(tree->count, DW_NODE_BLOCK_SHIFT), dw_link_block, tree);
    tree->node_blocks[0][0].next_sibling = DW_NODE_NONE;
}

static int dw_file_update_cmp(const void *a, const void *b) {
    const DwNodeId x = ((const DwFileUpdate *)a)->node_id;
    const DwNodeId y = ((const DwFileUpdate *)b)->node_id;
    return (x < y) ? -1 : (x > y);
}

/* Value an updated file keeps in a side column. False when it fits the node. */
static bool dw_update_side_value(const DwFileUpdate *u, DwSideKind kind, uint64_t *out) {
    switch (kind) {
    case DW_SIDE_ALLOC:
        *out = u->alloc_size;
        return u->alloc_size >= DW_WIDE_U32;
    case DW_SIDE_LOGICAL:
        *out = u->logical_size;
        return u->logical_size >= DW_WIDE_U32;
    default:
        *out = u->private_size;
        return u->private_size > 0u && u->private_size != u->alloc_size;
    }
}

/* Replace the entries of every updated file in one pass over the sorted column. */
static DwError dw_side_update(DwSideColumn *col, DwSideKind kind, const DwFileUpdate *updates, uint32_t count) {
    uint64_t value = 0u;
    uint32_t added = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        added += dw_update_side_value(&updates[i], kind, &value) ? 1u : 0u;
    }
    if (col->count == 0u && added == 0u) {
        return DW_OK;
    }
    if (added > UINT32_MAX - col->count) {
        return DW_ERR_FULL;
    }
    const uint32_t cap = col->count + added;
    DwNodeId *ids = (DwNodeId *)malloc((size_t)cap * sizeof(*ids));
    uint64_t *values = (uint64_t *)malloc((size_t)cap * sizeof(*values));
    if (!ids || !values) {
        free(ids);
        free(values);
        return DW_ERR_OOM;
    }
    uint32_t n = 0u;
    uint32_t u = 0u;
    for (uint32_t c = 0u; c < col->count || u < count;) {
        if (u == count || (c < col->count && col->ids[c] < updates[u].node_id)) {
            ids[n] = col->ids[c];
            values[n++] = col->values[c++];
            continue;
        }
        if (c < col->count && col->ids[c] == updates[u].node_id) {
            ++c;
        }
        if (dw_update_side_value(&updates[u], kind, &value)) {
            ids[n] = updates[u].node_id;
            values[n++] = value;
        }
        ++u;
    }
    free(col->ids);
    free(col->values);
    col->ids = ids;
    col->values = values;
    col->count = n;
    col->cap = cap;
    return DW_OK;
}

DwError dw_tree_update_files(DwTree *tree, DwFileUpdate *updates, uint32_t count) {
    if (count == 0u) {
        return DW_OK;
    }
    qsort(updates, count, sizeof(*updates), dw_file_update_cmp);
    for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
        DwError err = dw_side_update(&tree->side[k], (DwSideKind)k, updates, count);
        if (err != DW_OK) {
            return err;
        }
    }
    for (uint32_t i = 0u; i < count; ++i) {
        const DwFileUpdate *u = &updates[i];
        DwNode *n = dw_node_mut(tree, u->node_id);
        uint32_t attrs = (n->attrs & ~(u->flags_clear & DW_FLAG_MASK & ~DW_FLAG_DIR)) |
                         (u->flags_set & DW_FLAG_MASK & ~DW_FLAG_DIR);
        attrs &= ~(DW_ATTR_PRIVATE_ALL | DW_ATTR_PRIVATE_SIDE | DW_ATTR_MTIME);
        if (u->private_size == u->alloc_size) {
            attrs |= DW_ATTR_PRIVATE_ALL;
        } else if (u->private_size > 0u) {
            attrs |= DW_ATTR_PRIVATE_SIDE;
        }
        n->alloc_or_dir = (u->alloc_size < DW_WIDE_U32) ? (uint32_t)u->alloc_size : DW_WIDE_U32;
        n->logical_size = (u->logical_size < DW_WIDE_U32) ? (uint32_t)u->logical_size : DW_WIDE_U32;
        n->acquired_time = dw_clamp_time((u->birthtime > u->mtime) ? u->birthtime : u->mtime);
        const uint32_t mtime = dw_clamp_time(u->mtime);
        if (mtime != n->acquired_time) {
            attrs |= DW_ATTR_MTIME;
            DwError err = dw_store_mtime(tree, u->node_id, mtime);
            if (err != DW_OK) {
                return err;
            }
        }
        n->attrs = attrs;
    }
    return DW_OK;
}

uint32_t dw_live_rank_build(const uint64_t *dead, uint32_t count, uint32_t *rank) {
    uint32_t live = 0u;
    for (uint32_t id = 0u; id < count; id += 64u) {
        rank[id >> 6] = live;
        const uint32_t last = (count - id > 64u) ? id + 63u : count - 1u;
        live = dw_live_rank(dead, rank, last) + (dw_bit_get(dead, last) ? 0u : 1u);
        if (count - id <= 64u) {
            break;
        }
    }
    return live;
}

static void dw_side_compact(DwSideColumn *col, const uint64_t *dead, const uint32_t *rank) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < col->count; ++i) {
        if (!dw_bit_get(dead, col->ids[i])) {
            col->ids[n] = dw_live_rank(dead, rank, col->ids[i]);
            col->values[n++] = col->values[i];
        }
    }
    col->count = n;
}

DwError dw_tree_compact(DwTree *tree, const uint64_t *dead, const uint32_t *rank,
                        void (*dir_moved)(void *ctx, uint32_t from, uint32_t to), void *ctx) {
    DwNodeId count = 0u;
    uint32_t dirs = 0u;
    for (DwNodeId id = 0u; id < tree->count; ++id) {
        if (dw_bit_get(dead, id)) {
            continue;
        }
        DwNode moved = *dw_node_mut(tree, id);
        const uint32_t mtime = ((moved.attrs & DW_ATTR_MTIME) != 0u)
                                   ? tree->mtime_blocks[id >> DW_NODE_BLOCK_SHIFT][id & (DW_NODE_BLOCK_LEN - 1u)]
                                   : 0u;
        if (id > 0u) {
            moved.parent = dw_live_rank(dead, rank, moved.parent);
        }
        if ((moved.attrs & DW_FLAG_DIR) != 0u) {
            dir_moved(ctx, moved.alloc_or_dir, dirs);
            moved.alloc_or_dir = dirs++;
        }
        *dw_node_mut(tree, count) = moved;
        if ((moved.attrs & DW_ATTR_MTIME) != 0u) {
            DwError err = dw_store_mtime(tree, count, mtime);
            if (err != DW_OK) {
                return err;
            }
        }
        ++count;
    }
    tree->count = count;
    tree->dir_count = dirs;
    for (int k = 0; k < (int)DW_SIDE_COUNT; ++k) {
        dw_side_compact(&tree->side[k], dead, rank);
    }
    return DW_OK;
}

void dw_class_column_free(uint16_t *column, uint32_t count) {
    dw_platform_free_pages(column, (size_t)count * sizeof(*column));
}

DwError dw_tree_ensure_class(DwTree *tree) {
    if (!tree) {
        return DW_ERR_INVALID_ARG;
    }
    if (tree->count == 0u) {
        dw_class_column_free(tree->node_class, tree->node_class_len);
        tree->node_class = NULL;
        tree->node_class_len = 0u;
        return DW_OK;
    }
    if (tree->node_class && tree->node_class_len == tree->count) {
        return DW_OK;
    }
    uint16_t *column = (uint16_t *)dw_platform_alloc_pages((size_t)tree->count * sizeof(*column));
    if (!column) {
        return DW_ERR_OOM;
    }
    dw_class_column_free(tree->node_class, tree->node_class_len);
    tree->node_class = column;
    tree->node_class_len = tree->count;
    const uint16_t none = dw_class_pack((uint8_t)DW_SAFETY_PROTECTED_NOVEL, (uint8_t)DW_CAT_NONE, 0u);
    for (uint32_t i = 0u; i < tree->count; ++i) {
        column[i] = none;
    }
    return DW_OK;
}

/* ============================================================================
 * Names And Paths
 * ============================================================================
 */

const char *dw_tree_node_name(const DwTree *tree, DwNodeId node_id) {
    if (!tree || node_id >= tree->count) {
        return "";
    }
    return dw_name_at(tree, dw_tree_node(tree, node_id)->name_ref);
}

uint32_t dw_tree_depth(const DwTree *tree, DwNodeId node_id) {
    uint32_t depth = 0u;
    for (DwNodeId up = dw_tree_parent(tree, node_id); up != DW_NODE_NONE; up = dw_tree_parent(tree, up)) {
        depth++;
    }
    return depth;
}

DwError dw_tree_build_path(const DwTree *tree,
                           DwNodeId node_id,
                           char *out_buf,
                           size_t out_cap,
                           size_t *out_len) {
    if (!tree || !out_buf || out_cap == 0u || node_id >= tree->count) {
        return DW_ERR_INVALID_ARG;
    }

    size_t root_len = strlen(tree->root_path);
    if (node_id == 0u) {
        if (root_len >= out_cap) {
            size_t copy_len = out_cap - 1u;
            memcpy(out_buf, tree->root_path, copy_len);
            out_buf[copy_len] = '\0';
            if (out_len) {
                *out_len = copy_len;
            }
            return DW_ERR_FULL;
        }
        memcpy(out_buf, tree->root_path, root_len + 1u);
        if (out_len) {
            *out_len = root_len;
        }
        return DW_OK;
    }

    DwNodeId stack_chain[256];
    DwNodeId *chain = stack_chain;
    size_t chain_cap = sizeof(stack_chain) / sizeof(stack_chain[0]);
    size_t chain_len = 0u;

    DwNodeId cur = node_id;
    uint32_t guard = 0u;
    while (cur != 0u) {
        if (cur >= tree->count || guard >= tree->count) {
            if (chain != stack_chain) {
                free(chain);
            }
            return DW_ERR_INVALID_ARG;
        }
        if (chain_len == chain_cap) {
            if (chain_cap > SIZE_MAX / 2u / sizeof(DwNodeId)) {
                if (chain != stack_chain) {
                    free(chain);
                }
                return DW_ERR_OOM;
            }
            size_t new_cap = chain_cap * 2u;
            DwNodeId *next = NULL;
            if (chain == stack_chain) {
                next = (DwNodeId *)malloc(new_cap * sizeof(DwNodeId));
                if (next) {
                    memcpy(next, stack_chain, chain_len * sizeof(DwNodeId));
                }
            } else {
                next = (DwNodeId *)realloc(chain, new_cap * sizeof(DwNodeId));
            }
            if (!next) {
                if (chain != stack_chain) {
                    free(chain);
                }
                return DW_ERR_OOM;
            }
            chain = next;
            chain_cap = new_cap;
        }
        chain[chain_len++] = cur;
        cur = dw_tree_parent(tree, cur);
        guard++;
    }

    char sep = '/';
#if defined(_WIN32)
    if (strchr(tree->root_path, '\\') != NULL) {
        sep = '\\';
    }
#endif

    size_t pos = 0u;
    bool truncated = false;

    if (root_len >= out_cap) {
        size_t copy_len = out_cap - 1u;
        memcpy(out_buf, tree->root_path, copy_len);
        pos = copy_len;
        truncated = true;
    } else {
        memcpy(out_buf, tree->root_path, root_len);
        pos = root_len;
    }

    bool need_sep = !(root_len > 0u && dw_is_path_sep(tree->root_path[root_len - 1u]));

    for (size_t i = chain_len; i > 0u && !truncated; --i) {
        DwNodeId seg_id = chain[i - 1u];
        const char *seg_name = dw_tree_node_name(tree, seg_id);
        size_t seg_len = strlen(seg_name);

        if (need_sep) {
            if (pos + 1u >= out_cap) {
                truncated = true;
                break;
            }
            out_buf[pos++] = sep;
        }
        need_sep = true;

        if (seg_len >= out_cap - pos) {
            size_t avail = (out_cap - 1u) - pos;
            if (avail > 0u) {
                memcpy(out_buf + pos, seg_name, avail);
                pos += avail;
            }
            truncated = true;
            break;
        }
        if (seg_len > 0u) {
            memcpy(out_buf + pos, seg_name, seg_len);
            pos += seg_len;
        }
    }

    out_buf[pos] = '\0';
    if (out_len) {
        *out_len = pos;
    }
    if (chain != stack_chain) {
        free(chain);
    }
    return truncated ? DW_ERR_FULL : DW_OK;
}

DwError dw_tree_find_by_path(const DwTree *tree,
                             const char *full_path,
                             DwNodeId *out_id) {
    if (!tree || !full_path || !out_id || tree->count == 0u) {
        return DW_ERR_INVALID_ARG;
    }
    *out_id = DW_NODE_NONE;

    size_t plen = strlen(full_path);
    if (plen == 0u) {
        return DW_ERR_INVALID_ARG;
    }
    while (plen > 1u && dw_is_path_sep(full_path[plen - 1u])) {
        if (plen == 3u && isalpha((unsigned char)full_path[0]) && full_path[1] == ':') {
            break;
        }
        plen--;
    }

    size_t rlen = strlen(tree->root_path);
    const char *cursor = NULL;

    if (rlen == 1u && dw_is_path_sep(tree->root_path[0])) {
        if (!dw_is_path_sep(full_path[0])) {
            return DW_ERR_NOT_FOUND;
        }
        if (plen == 1u) {
            *out_id = 0u;
            return DW_OK;
        }
        cursor = full_path + 1u;
    } else {
        if (plen < rlen || memcmp(full_path, tree->root_path, rlen) != 0) {
            return DW_ERR_NOT_FOUND;
        }
        if (plen == rlen) {
            *out_id = 0u;
            return DW_OK;
        }
        if (dw_is_path_sep(tree->root_path[rlen - 1u])) {
            cursor = full_path + rlen;
        } else {
            if (!dw_is_path_sep(full_path[rlen])) {
                return DW_ERR_NOT_FOUND;
            }
            cursor = full_path + rlen + 1u;
        }
    }

    const char *end = full_path + plen;
    DwNodeId cur = 0u;

    while (cursor < end) {
        while (cursor < end && dw_is_path_sep(*cursor)) {
            cursor++;
        }
        if (cursor >= end) {
            break;
        }
        const char *seg_start = cursor;
        while (cursor < end && !dw_is_path_sep(*cursor)) {
            cursor++;
        }
        size_t seg_len = (size_t)(cursor - seg_start);

        DwNodeId found = DW_NODE_NONE;
        for (DwNodeId child = dw_tree_first_child(tree, cur);
             child != DW_NODE_NONE && child < tree->count;
             child = dw_tree_next_sibling(tree, child)) {
            const char *name = dw_tree_node_name(tree, child);
            if (strncmp(name, seg_start, seg_len) == 0 && name[seg_len] == '\0') {
                found = child;
                break;
            }
        }
        if (found == DW_NODE_NONE) {
            return DW_ERR_NOT_FOUND;
        }
        cur = found;
    }

    *out_id = cur;
    return DW_OK;
}

/* ============================================================================
 * Soft Delete
 * ============================================================================
 */

static uint64_t dw_sub_sat_u64(uint64_t a, uint64_t b) {
    return (a > b) ? (a - b) : 0u;
}

static uint32_t dw_sub_sat_u32(uint32_t a, uint32_t b) {
    return (a > b) ? (a - b) : 0u;
}

/* Only one child shrank at each level. Reinsert it in the existing sort order. */
static void dw_reorder_child(DwTree *tree, DwDirStats *parent, DwNodeId child) {
    DwNodeId *link = &parent->first_child;
    while (*link != DW_NODE_NONE && *link != child) {
        link = &dw_node_mut(tree, *link)->next_sibling;
    }
    if (*link == DW_NODE_NONE) {
        return;
    }
    DwNode *node = dw_node_mut(tree, child);
    *link = node->next_sibling;
    uint64_t alloc = dw_tree_subtree_alloc(tree, child);
    uint64_t logical = dw_tree_subtree_logical(tree, child);
    while (*link != DW_NODE_NONE) {
        uint64_t next = dw_tree_subtree_alloc(tree, *link);
        if (next < alloc) {
            break;
        }
        if (next == alloc) {
            uint64_t size = dw_tree_subtree_logical(tree, *link);
            if (size < logical || (size == logical && *link > child)) {
                break;
            }
        }
        link = &dw_node_mut(tree, *link)->next_sibling;
    }
    node->next_sibling = *link;
    *link = child;
}

void dw_tree_mark_deleted(DwTree *tree, DwNodeId node_id) {
    if (!tree || !tree->lock) {
        return;
    }

    dw_tree_lock(tree);
    if (tree->is_imported || node_id >= tree->count || dw_tree_is_deleted(tree, node_id)) {
        dw_tree_unlock(tree);
        return;
    }

    DwDirStats gone;
    memset(&gone, 0, sizeof(gone));
    const DwDirStats *own = dw_tree_dir(tree, node_id);
    if (own) {
        gone = *own;
        gone.dir_count += 1u;
    } else {
        gone.alloc = dw_tree_subtree_alloc(tree, node_id);
        gone.logical = dw_tree_own_logical(tree, node_id);
        gone.private_bytes = dw_tree_subtree_private(tree, node_id);
        for (uint32_t w = 0u; w < 4u; ++w) {
            gone.recent[w] = dw_tree_subtree_recent(tree, node_id, (DwAgeWindow)(w + 1u));
        }
        gone.file_count = 1u;
    }

    for (DwNodeId cur = node_id; cur != DW_NODE_NONE; cur = dw_tree_walk_next(tree, node_id, cur, true)) {
        DwNode *n = dw_node_mut(tree, cur);
        n->attrs = (n->attrs | DW_FLAG_DELETED) & ~(DW_ATTR_PRIVATE_ALL | DW_ATTR_PRIVATE_SIDE);
        n->logical_size = 0u;
        DwDirStats *d = dw_dir_mut(tree, cur);
        if (!d) {
            n->alloc_or_dir = 0u;
            continue;
        }
        d->alloc = 0u;
        d->logical = 0u;
        d->private_bytes = 0u;
        memset(d->recent, 0, sizeof(d->recent));
        d->file_count = 0u;
        d->dir_count = 0u;
        d->dominant_file_type = DW_FTYPE_OTHER;
        d->weighted_age = 0u;
        d->newest = 0u;
    }

    /* The stored dominant kind and rounded mean cannot be subtracted. Carry
     * exact weights upward, visiting each surviving sibling subtree once. */
    uint64_t physical[DW_FTYPE_COUNT] = {0};
    uint64_t logical[DW_FTYPE_COUNT] = {0};
    double weighted = 0.0;
    double dated = 0.0;
    DwNodeId changed = node_id;
    for (DwNodeId up = dw_tree_parent(tree, node_id); up != DW_NODE_NONE; up = dw_tree_parent(tree, up)) {
        DwDirStats *d = dw_dir_mut(tree, up);
        d->alloc = dw_sub_sat_u64(d->alloc, gone.alloc);
        d->logical = dw_sub_sat_u64(d->logical, gone.logical);
        d->private_bytes = dw_sub_sat_u64(d->private_bytes, gone.private_bytes);
        for (uint32_t w = 0u; w < 4u; ++w) {
            d->recent[w] = dw_sub_sat_u64(d->recent[w], gone.recent[w]);
        }
        d->file_count = dw_sub_sat_u32(d->file_count, gone.file_count);
        d->dir_count = dw_sub_sat_u32(d->dir_count, gone.dir_count);
        d->newest = dw_tree_node(tree, up)->acquired_time;
        for (DwNodeId child = d->first_child; child != DW_NODE_NONE; child = dw_tree_next_sibling(tree, child)) {
            if (dw_tree_is_deleted(tree, child)) {
                continue;
            }
            uint32_t newest = dw_tree_subtree_newest(tree, child);
            if (newest > d->newest) {
                d->newest = newest;
            }
            if (child == changed) {
                continue;
            }
            for (DwNodeId id = child; id != DW_NODE_NONE;
                 id = dw_tree_walk_next(tree, child, id, !dw_tree_is_deleted(tree, id))) {
                if (dw_tree_is_dir(tree, id) || dw_tree_is_deleted(tree, id)) {
                    continue;
                }
                uint8_t type = dw_tree_dominant_type(tree, id);
                uint64_t size = dw_tree_subtree_alloc(tree, id);
                physical[type] += size;
                logical[type] += dw_tree_own_logical(tree, id);
                if (dw_tree_acquired_time(tree, id) > 0) {
                    weighted += (double)size * (double)dw_tree_own_age(tree, id);
                    dated += (double)size;
                }
            }
        }
        d->dominant_file_type = dw_dominant_kind(d->alloc ? physical : logical);
        double age = dated > 0.0 ? weighted / dated + 0.5 : (double)dw_tree_own_age(tree, up);
        d->weighted_age = age < (double)UINT32_MAX ? (uint32_t)age : UINT32_MAX;
        dw_reorder_child(tree, d, changed);
        changed = up;
    }

    tree->volume.scanned_alloc_bytes = dw_sub_sat_u64(tree->volume.scanned_alloc_bytes, gone.alloc);
    tree->volume.scanned_private_bytes = dw_sub_sat_u64(tree->volume.scanned_private_bytes, gone.private_bytes);

    if (tree->volume.is_volume_root_scan) {
        tree->volume.hidden_unaccounted_bytes =
            dw_sub_sat_u64(tree->volume.used_bytes, tree->volume.scanned_alloc_bytes);
    }

    dw_tree_unlock(tree);
}

/* ============================================================================
 * Growth Map Operations
 * ============================================================================
 */

DwGrowthMap *dw_growth_create(const DwTree *tree) {
    if (!tree) {
        return NULL;
    }
    DwGrowthMap *map = (DwGrowthMap *)calloc(1u, sizeof(*map));
    if (!map) {
        return NULL;
    }
    map->dir_count = tree->dir_count;
    map->node_count = tree->count;
    map->dir_delta = (int64_t *)dw_platform_alloc_pages(dw_growth_dir_bytes(map->dir_count));
    map->file_new = (uint8_t *)dw_platform_alloc_pages(dw_growth_bit_bytes(map->node_count));
    if (!map->dir_delta || !map->file_new) {
        dw_growth_destroy(map);
        return NULL;
    }
    return map;
}

void dw_growth_destroy(DwGrowthMap *map) {
    if (!map) {
        return;
    }
    dw_platform_free_pages(map->dir_delta, dw_growth_dir_bytes(map->dir_count));
    dw_platform_free_pages(map->file_new, dw_growth_bit_bytes(map->node_count));
    free(map->file_ids);
    free(map->file_delta);
    free(map);
}

DwGrowthMap *dw_growth_clone(const DwGrowthMap *map) {
    if (!map) {
        return NULL;
    }
    DwGrowthMap *copy = (DwGrowthMap *)calloc(1u, sizeof(*copy));
    if (!copy) {
        return NULL;
    }
    copy->dir_count = map->dir_count;
    copy->node_count = map->node_count;
    copy->file_count = map->file_count;
    copy->file_cap = map->file_count;
    const size_t dir_bytes = dw_growth_dir_bytes(map->dir_count);
    const size_t bit_bytes = dw_growth_bit_bytes(map->node_count);
    copy->dir_delta = (int64_t *)dw_platform_alloc_pages(dir_bytes);
    copy->file_new = (uint8_t *)dw_platform_alloc_pages(bit_bytes);
    copy->file_ids = (DwNodeId *)malloc((size_t)map->file_count * sizeof(DwNodeId) + 1u);
    copy->file_delta = (int64_t *)malloc((size_t)map->file_count * sizeof(int64_t) + 1u);
    if (!copy->dir_delta || !copy->file_new || !copy->file_ids || !copy->file_delta) {
        dw_growth_destroy(copy);
        return NULL;
    }
    memcpy(copy->dir_delta, map->dir_delta, dir_bytes);
    memcpy(copy->file_new, map->file_new, bit_bytes);
    if (map->file_count > 0u) {
        memcpy(copy->file_ids, map->file_ids, (size_t)map->file_count * sizeof(DwNodeId));
        memcpy(copy->file_delta, map->file_delta, (size_t)map->file_count * sizeof(int64_t));
    }
    return copy;
}

DwError dw_growth_set(const DwTree *tree, DwGrowthMap *map, DwNodeId node_id, int64_t delta) {
    if (!tree || !map || node_id >= map->node_count) {
        return DW_ERR_INVALID_ARG;
    }
    const uint32_t dir = dw_tree_dir_index(tree, node_id);
    if (dir != DW_DIR_NONE) {
        map->dir_delta[dir] = delta;
        return DW_OK;
    }
    if (delta == 0) {
        return DW_OK;
    }
    if (delta > 0 && (uint64_t)delta == dw_tree_subtree_alloc(tree, node_id)) {
        map->file_new[node_id >> 3] |= (uint8_t)(1u << (node_id & 7u));
        return DW_OK;
    }
    if (map->file_count == map->file_cap) {
        uint32_t cap = (map->file_cap == 0u) ? 256u : map->file_cap * 2u;
        if (cap <= map->file_cap) {
            return DW_ERR_FULL;
        }
        DwNodeId *ids = (DwNodeId *)realloc(map->file_ids, (size_t)cap * sizeof(*ids));
        if (!ids) {
            return DW_ERR_OOM;
        }
        map->file_ids = ids;
        int64_t *deltas = (int64_t *)realloc(map->file_delta, (size_t)cap * sizeof(*deltas));
        if (!deltas) {
            return DW_ERR_OOM;
        }
        map->file_delta = deltas;
        map->file_cap = cap;
    }
    map->file_ids[map->file_count] = node_id;
    map->file_delta[map->file_count] = delta;
    map->file_count++;
    return DW_OK;
}

/* Heapsort of the two parallel arrays by node ID. */
static void dw_growth_sift(DwGrowthMap *map, uint32_t root, uint32_t end) {
    const DwNodeId id = map->file_ids[root];
    const int64_t delta = map->file_delta[root];
    for (uint32_t child = root * 2u + 1u; child < end; child = root * 2u + 1u) {
        if (child + 1u < end && map->file_ids[child + 1u] > map->file_ids[child]) {
            child++;
        }
        if (map->file_ids[child] <= id) {
            break;
        }
        map->file_ids[root] = map->file_ids[child];
        map->file_delta[root] = map->file_delta[child];
        root = child;
    }
    map->file_ids[root] = id;
    map->file_delta[root] = delta;
}

void dw_growth_seal(DwGrowthMap *map) {
    if (!map || map->file_count < 2u) {
        return;
    }
    for (uint32_t i = map->file_count / 2u; i-- > 0u;) {
        dw_growth_sift(map, i, map->file_count);
    }
    for (uint32_t end = map->file_count - 1u; end > 0u; --end) {
        const DwNodeId id = map->file_ids[0];
        const int64_t delta = map->file_delta[0];
        map->file_ids[0] = map->file_ids[end];
        map->file_delta[0] = map->file_delta[end];
        map->file_ids[end] = id;
        map->file_delta[end] = delta;
        dw_growth_sift(map, 0u, end);
    }
}

int64_t dw_growth_delta(const DwTree *tree, const DwGrowthMap *map, DwNodeId node_id) {
    if (node_id >= map->node_count || dw_tree_is_deleted(tree, node_id)) {
        return 0;
    }
    const uint32_t dir = dw_tree_dir_index(tree, node_id);
    if (dir != DW_DIR_NONE) {
        return map->dir_delta[dir];
    }
    if ((map->file_new[node_id >> 3] & (1u << (node_id & 7u))) != 0u) {
        uint64_t bytes = dw_tree_subtree_alloc(tree, node_id);
        return (bytes < (uint64_t)INT64_MAX) ? (int64_t)bytes : INT64_MAX;
    }
    uint32_t at = dw_find_id(map->file_ids, map->file_count, node_id);
    return (at < map->file_count) ? map->file_delta[at] : 0;
}

/* ============================================================================
 * Thread-Safe MPMC Directory Work Queue (DwWorkQueue)
 * ============================================================================
 */

struct DwWorkQueue {
    DwMutex mutex;
    DwCond cond;
    DwWorkItem *items;
    uint32_t cap;
    uint32_t head;
    uint32_t len;
    uint32_t active_workers;
#if DW_USE_WIN32_ATOMICS
    volatile LONG cancelled;
#else
    _Atomic bool cancelled;
#endif
};

static bool dw_wq_load_cancelled(const DwWorkQueue *wq) {
#if DW_USE_WIN32_ATOMICS
    return InterlockedCompareExchange((volatile LONG *)&wq->cancelled, 0, 0) != 0;
#else
    return atomic_load_explicit(&wq->cancelled, memory_order_acquire);
#endif
}

static void dw_wq_store_cancelled(DwWorkQueue *wq, bool val) {
#if DW_USE_WIN32_ATOMICS
    InterlockedExchange(&wq->cancelled, val ? 1 : 0);
#else
    atomic_store_explicit(&wq->cancelled, val, memory_order_release);
#endif
}

static uint32_t dw_next_pow2_u32(uint32_t v, uint32_t min_val, uint32_t max_val) {
    if (v <= min_val) {
        return min_val;
    }
    if (v >= max_val) {
        return max_val;
    }
    uint32_t p = min_val;
    while (p < v && p <= max_val / 2u) {
        p *= 2u;
    }
    return (p < v) ? max_val : p;
}

static char *dw_dup_str(const char *src) {
    size_t len = strlen(src);
    char *copy = (char *)malloc(len + 1u);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, src, len + 1u);
    return copy;
}

DwWorkQueue *dw_wq_create(uint32_t initial_cap) {
    DwWorkQueue *wq = (DwWorkQueue *)calloc(1u, sizeof(DwWorkQueue));
    if (!wq) {
        return NULL;
    }

    uint32_t cap = dw_next_pow2_u32(initial_cap == 0u ? 1024u : initial_cap,
                                    16u,
                                    1u << 26);
    wq->items = (DwWorkItem *)calloc((size_t)cap, sizeof(DwWorkItem));
    if (!wq->items) {
        free(wq);
        return NULL;
    }

    if (!dw_mutex_init(&wq->mutex)) {
        free(wq->items);
        free(wq);
        return NULL;
    }
    if (!dw_cond_init(&wq->cond)) {
        dw_mutex_destroy(&wq->mutex);
        free(wq->items);
        free(wq);
        return NULL;
    }

    wq->cap = cap;
    dw_wq_store_cancelled(wq, false);
    return wq;
}

void dw_wq_destroy(DwWorkQueue *wq) {
    if (!wq) {
        return;
    }
    for (uint32_t i = 0u; i < wq->len; ++i) {
        uint32_t idx = (wq->head + i) & (wq->cap - 1u);
        free(wq->items[idx].path);
        wq->items[idx].path = NULL;
    }
    free(wq->items);
    dw_cond_destroy(&wq->cond);
    dw_mutex_destroy(&wq->mutex);
    free(wq);
}

static DwError dw_wq_grow_locked(DwWorkQueue *wq) {
    if (wq->cap > (UINT32_MAX / 2u)) {
        return DW_ERR_FULL;
    }
    uint32_t new_cap = wq->cap * 2u;
    DwWorkItem *new_items = (DwWorkItem *)calloc((size_t)new_cap, sizeof(DwWorkItem));
    if (!new_items) {
        return DW_ERR_OOM;
    }

    uint32_t first_part = wq->cap - wq->head;
    if (first_part > wq->len) {
        first_part = wq->len;
    }
    if (first_part > 0u) {
        memcpy(new_items, wq->items + wq->head, (size_t)first_part * sizeof(DwWorkItem));
    }
    uint32_t second_part = wq->len - first_part;
    if (second_part > 0u) {
        memcpy(new_items + first_part, wq->items, (size_t)second_part * sizeof(DwWorkItem));
    }

    free(wq->items);
    wq->items = new_items;
    wq->cap   = new_cap;
    wq->head  = 0u;
    return DW_OK;
}

DwError dw_wq_push_shallow(DwWorkQueue *wq,
                           DwNodeId dir_node_id,
                           uint16_t depth,
                           uint32_t shallow_idx,
                           uint64_t expected_ino,
                           const char *path) {
    if (!wq || !path) {
        return DW_ERR_INVALID_ARG;
    }
    if (dw_wq_load_cancelled(wq)) {
        return DW_ERR_CANCELLED;
    }

    char *dup = dw_dup_str(path);
    if (!dup) {
        return DW_ERR_OOM;
    }

    dw_mutex_lock(&wq->mutex);
    if (dw_wq_load_cancelled(wq)) {
        dw_mutex_unlock(&wq->mutex);
        free(dup);
        return DW_ERR_CANCELLED;
    }

    if (wq->len == wq->cap) {
        DwError err = dw_wq_grow_locked(wq);
        if (err != DW_OK) {
            dw_mutex_unlock(&wq->mutex);
            free(dup);
            return err;
        }
    }

    uint32_t tail = (wq->head + wq->len) & (wq->cap - 1u);
    wq->items[tail].dir_node_id  = dir_node_id;
    wq->items[tail].shallow_idx  = shallow_idx;
    wq->items[tail].depth        = depth;
    wq->items[tail].pad          = 0u;
    wq->items[tail].expected_ino = expected_ino;
    wq->items[tail].path         = dup;
    wq->len++;

    dw_cond_signal(&wq->cond);
    dw_mutex_unlock(&wq->mutex);
    return DW_OK;
}

DwError dw_wq_push(DwWorkQueue *wq,
                   DwNodeId dir_node_id,
                   uint16_t depth,
                   const char *path) {
    return dw_wq_push_shallow(wq, dir_node_id, depth, DW_SHALLOW_NONE, 0u, path);
}

bool dw_wq_pop(DwWorkQueue *wq, DwWorkItem *out_item) {
    if (!wq || !out_item) {
        return false;
    }
    memset(out_item, 0, sizeof(*out_item));

    dw_mutex_lock(&wq->mutex);
    for (;;) {
        if (dw_wq_load_cancelled(wq)) {
            dw_mutex_unlock(&wq->mutex);
            return false;
        }
        if (wq->len > 0u) {
            *out_item = wq->items[wq->head];
            memset(&wq->items[wq->head], 0, sizeof(DwWorkItem));
            wq->head = (wq->head + 1u) & (wq->cap - 1u);
            wq->len--;
            wq->active_workers++;
            dw_mutex_unlock(&wq->mutex);
            return true;
        }
        if (wq->active_workers == 0u) {
            dw_cond_broadcast(&wq->cond);
            dw_mutex_unlock(&wq->mutex);
            return false;
        }
        dw_cond_wait(&wq->cond, &wq->mutex);
    }
}

void dw_wq_task_done(DwWorkQueue *wq) {
    if (!wq) {
        return;
    }
    dw_mutex_lock(&wq->mutex);
    if (wq->active_workers > 0u) {
        wq->active_workers--;
    }
    if (wq->active_workers == 0u && wq->len == 0u) {
        dw_cond_broadcast(&wq->cond);
    }
    dw_mutex_unlock(&wq->mutex);
}

void dw_wq_cancel(DwWorkQueue *wq) {
    if (!wq) {
        return;
    }
    dw_mutex_lock(&wq->mutex);
    dw_wq_store_cancelled(wq, true);
    dw_cond_broadcast(&wq->cond);
    dw_mutex_unlock(&wq->mutex);
}

bool dw_wq_is_cancelled(const DwWorkQueue *wq) {
    if (!wq) {
        return true;
    }
    return dw_wq_load_cancelled(wq);
}

void dw_wq_item_free(DwWorkItem *item) {
    if (!item) {
        return;
    }
    free(item->path);
    item->path = NULL;
}

/* ============================================================================
 * Sharded Concurrent Deduplication Table (DwDedupTable)
 * ============================================================================
 */

/*
 * Open addressing with the key split over two arrays: 8 bytes of file or clone
 * ID and a 2-byte mark per slot. A scan sees only a few devices, so the mark
 * holds an index into the shard's list of them instead of the 8-byte device ID.
 */
#define DW_DEDUP_TAG_BITS 4u
#define DW_DEDUP_MAX_DEVS 4095u

typedef struct DwDedupShard {
    DwMutex mutex;
    uint64_t *ids;
    uint16_t *marks; /* 0 = free, else tag in the low 4 bits and device index + 1 above */
    size_t cap;
    size_t count;
    uint64_t *devs;
    uint32_t dev_count;
    uint32_t dev_cap;
    char cache_pad[64];
} DwDedupShard;

struct DwDedupTable {
    DwDedupShard *shards;
    uint32_t shard_count;
    uint32_t shard_mask;
#if DW_USE_WIN32_ATOMICS
    volatile LONG64 total_count;
#else
    _Atomic uint64_t total_count;
#endif
};

static uint64_t dw_dedup_hash(uint64_t key_hi, uint64_t key_lo) {
    return dw_mix64(key_hi ^ dw_mix64(key_lo));
}

static void dw_dedup_total_add(DwDedupTable *table, uint64_t delta) {
#if DW_USE_WIN32_ATOMICS
    InterlockedAdd64(&table->total_count, (LONG64)delta);
#else
    atomic_fetch_add_explicit(&table->total_count, delta, memory_order_relaxed);
#endif
}

static void dw_dedup_total_sub(DwDedupTable *table, uint64_t delta) {
#if DW_USE_WIN32_ATOMICS
    InterlockedAdd64(&table->total_count, -(LONG64)delta);
#else
    atomic_fetch_sub_explicit(&table->total_count, delta, memory_order_relaxed);
#endif
}

DwDedupTable *dw_dedup_create(uint32_t shard_count, uint32_t initial_per_shard_cap) {
    uint32_t nshards = dw_next_pow2_u32(shard_count == 0u ? 64u : shard_count, 1u, 1024u);
    uint32_t scap = dw_next_pow2_u32(initial_per_shard_cap == 0u ? 256u : initial_per_shard_cap,
                                     16u,
                                     1u << 24);

    DwDedupTable *table = (DwDedupTable *)calloc(1u, sizeof(DwDedupTable));
    if (!table) {
        return NULL;
    }
    table->shards = (DwDedupShard *)calloc((size_t)nshards, sizeof(DwDedupShard));
    if (!table->shards) {
        free(table);
        return NULL;
    }
    table->shard_mask = nshards - 1u;

    for (uint32_t i = 0u; i < nshards; ++i) {
        DwDedupShard *sh = &table->shards[i];
        if (!dw_mutex_init(&sh->mutex)) {
            dw_dedup_destroy(table);
            return NULL;
        }
        table->shard_count = i + 1u; /* dw_dedup_destroy() covers the shards up to here */
        sh->ids = (uint64_t *)malloc((size_t)scap * sizeof(*sh->ids));
        sh->marks = (uint16_t *)calloc((size_t)scap, sizeof(*sh->marks));
        if (!sh->ids || !sh->marks) {
            dw_dedup_destroy(table);
            return NULL;
        }
        sh->cap = (size_t)scap;
    }
    return table;
}

void dw_dedup_destroy(DwDedupTable *table) {
    if (!table) {
        return;
    }
    for (uint32_t i = 0u; i < table->shard_count; ++i) {
        DwDedupShard *sh = &table->shards[i];
        free(sh->ids);
        free(sh->marks);
        free(sh->devs);
        dw_mutex_destroy(&sh->mutex);
    }
    free(table->shards);
    free(table);
}

void dw_dedup_clear(DwDedupTable *table) {
    if (!table) {
        return;
    }
    for (uint32_t i = 0u; i < table->shard_count; ++i) {
        DwDedupShard *sh = &table->shards[i];
        dw_mutex_lock(&sh->mutex);
        memset(sh->marks, 0, sh->cap * sizeof(*sh->marks));
        dw_dedup_total_sub(table, (uint64_t)sh->count);
        sh->count = 0u;
        sh->dev_count = 0u;
        dw_mutex_unlock(&sh->mutex);
    }
}

/* Index of a device in the shard's list, or dev_count when it is new. */
static uint32_t dw_dedup_dev_index(const DwDedupShard *sh, uint64_t key_hi) {
    uint32_t i = 0u;
    while (i < sh->dev_count && sh->devs[i] != key_hi) {
        ++i;
    }
    return i;
}

/* Slot of (dev, key_lo), or the free slot where it belongs. The shard always has a free slot. */
static size_t dw_dedup_probe(const DwDedupShard *sh, uint64_t hash, uint32_t dev, uint64_t key_lo) {
    const size_t mask = sh->cap - 1u;
    size_t at = (size_t)(hash & (uint64_t)mask);
    while (sh->marks[at] != 0u &&
           (sh->ids[at] != key_lo || ((uint32_t)sh->marks[at] >> DW_DEDUP_TAG_BITS) != dev + 1u)) {
        at = (at + 1u) & mask;
    }
    return at;
}

static bool dw_dedup_shard_grow_locked(DwDedupShard *sh) {
    if (sh->cap > SIZE_MAX / 2u / sizeof(uint64_t)) {
        return false;
    }
    const size_t new_cap = sh->cap * 2u;
    uint64_t *ids = (uint64_t *)malloc(new_cap * sizeof(*ids));
    uint16_t *marks = (uint16_t *)calloc(new_cap, sizeof(*marks));
    if (!ids || !marks) {
        free(ids);
        free(marks);
        return false;
    }
    const size_t mask = new_cap - 1u;
    for (size_t i = 0u; i < sh->cap; ++i) {
        if (sh->marks[i] == 0u) {
            continue;
        }
        uint64_t dev = sh->devs[((uint32_t)sh->marks[i] >> DW_DEDUP_TAG_BITS) - 1u];
        size_t at = (size_t)(dw_dedup_hash(dev, sh->ids[i]) & (uint64_t)mask);
        while (marks[at] != 0u) {
            at = (at + 1u) & mask;
        }
        ids[at] = sh->ids[i];
        marks[at] = sh->marks[i];
    }
    free(sh->ids);
    free(sh->marks);
    sh->ids = ids;
    sh->marks = marks;
    sh->cap = new_cap;
    return true;
}

bool dw_dedup_insert_if_absent(DwDedupTable *table,
                               uint64_t key_hi,
                               uint64_t key_lo,
                               DwError *out_err) {
    return dw_dedup_insert_tagged(table, key_hi, key_lo, 0u, out_err);
}

static DwError dw_dedup_insert_locked(DwDedupShard *sh, uint64_t hash, uint64_t key_hi, uint64_t key_lo,
                                      uint8_t tag, bool *out_inserted) {
    *out_inserted = true;
    uint32_t dev = dw_dedup_dev_index(sh, key_hi);
    if (dev == sh->dev_count) {
        if (dev >= DW_DEDUP_MAX_DEVS) {
            return DW_ERR_FULL;
        }
        if (sh->dev_count == sh->dev_cap) {
            uint32_t cap = (sh->dev_cap == 0u) ? 2u : sh->dev_cap * 2u;
            uint64_t *devs = (uint64_t *)realloc(sh->devs, (size_t)cap * sizeof(*devs));
            if (!devs) {
                return DW_ERR_OOM;
            }
            sh->devs = devs;
            sh->dev_cap = cap;
        }
        sh->devs[sh->dev_count++] = key_hi;
    }
    size_t at = dw_dedup_probe(sh, hash, dev, key_lo);
    if (sh->marks[at] != 0u) {
        sh->marks[at] = (uint16_t)(sh->marks[at] | DW_DEDUP_AGAIN);
        *out_inserted = false;
        return DW_OK;
    }
    /* At most 3/4 full, so probes stay short and always end */
    if ((sh->count + 1u) * 4u > sh->cap * 3u) {
        if (!dw_dedup_shard_grow_locked(sh)) {
            return DW_ERR_OOM;
        }
        at = dw_dedup_probe(sh, hash, dev, key_lo);
    }
    sh->ids[at] = key_lo;
    sh->marks[at] = (uint16_t)(((dev + 1u) << DW_DEDUP_TAG_BITS) | (tag & ((1u << DW_DEDUP_TAG_BITS) - 1u)));
    sh->count++;
    return DW_OK;
}

bool dw_dedup_insert_tagged(DwDedupTable *table,
                            uint64_t key_hi,
                            uint64_t key_lo,
                            uint8_t tag,
                            DwError *out_err) {
    bool inserted = true;
    DwError err = DW_ERR_INVALID_ARG;
    if (table) {
        uint64_t hash = dw_dedup_hash(key_hi, key_lo);
        DwDedupShard *sh = &table->shards[(uint32_t)((hash >> 48) & (uint64_t)table->shard_mask)];
        dw_mutex_lock(&sh->mutex);
        err = dw_dedup_insert_locked(sh, hash, key_hi, key_lo, tag, &inserted);
        dw_mutex_unlock(&sh->mutex);
        if (err == DW_OK && inserted) {
            dw_dedup_total_add(table, 1u);
        }
    }
    if (out_err) {
        *out_err = err;
    }
    return inserted;
}

bool dw_dedup_find(DwDedupTable *table, uint64_t key_hi, uint64_t key_lo, uint8_t *out_tag) {
    if (!table) {
        return false;
    }
    uint64_t hash = dw_dedup_hash(key_hi, key_lo);
    DwDedupShard *sh = &table->shards[(uint32_t)((hash >> 48) & (uint64_t)table->shard_mask)];
    bool found = false;
    dw_mutex_lock(&sh->mutex);
    uint32_t dev = dw_dedup_dev_index(sh, key_hi);
    if (dev < sh->dev_count) {
        size_t at = dw_dedup_probe(sh, hash, dev, key_lo);
        found = sh->marks[at] != 0u;
        if (found && out_tag) {
            *out_tag = (uint8_t)(sh->marks[at] & ((1u << DW_DEDUP_TAG_BITS) - 1u));
        }
    }
    dw_mutex_unlock(&sh->mutex);
    return found;
}

uint64_t dw_dedup_count(const DwDedupTable *table) {
    if (!table) {
        return 0u;
    }
#if DW_USE_WIN32_ATOMICS
    return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&table->total_count, 0, 0);
#else
    return atomic_load_explicit(&table->total_count, memory_order_relaxed);
#endif
}
