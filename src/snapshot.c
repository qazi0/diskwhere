#if !defined(_WIN32)
#  if defined(__APPLE__)
#    ifndef _DARWIN_C_SOURCE
#      define _DARWIN_C_SOURCE 1
#    endif
#  else
#    ifndef _POSIX_C_SOURCE
#      define _POSIX_C_SOURCE 200809L
#    endif
#  endif
#endif

#include "dw_snapshot.h"
#include "dw_platform.h"

#include <errno.h>
#include <limits.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#if defined(_WIN32)
#  include <direct.h>
#endif

/* ============================================================================
 * Internal Constants and Types
 * ============================================================================ */

#define DW_SNAPSHOT_SCHEMA_VERSION 2
#define DW_SNAPSHOT_DEFAULT_MIN_FILE_BYTES (1024ULL * 1024ULL) /* 1 MiB */
#define DW_SNAPSHOT_DEFAULT_MAX_DEPTH 0u
#define DW_SNAPSHOT_INIT_PATH_CAP 4096u
#define DW_SNAPSHOT_INIT_STACK_CAP 256u
#define DW_SNAPSHOT_INIT_QUEUE_CAP 256u
#define DW_SNAPSHOT_INIT_LIST_CAP 16u
#define DW_SNAPSHOT_INIT_MAP_CAP 64u
#define DW_SNAPSHOT_INIT_STR_CAP 4096u

struct DwSnapshotDb {
    sqlite3 *conn;
    char path[DW_PATH_MAX];
};

typedef struct DwPathBuf {
    char *data;
    size_t len;
    size_t cap;
} DwPathBuf;

typedef struct DwSaveQueueItem {
    DwNodeId dir_id;
    uint32_t depth;
} DwSaveQueueItem;

typedef struct DwDiffFrame {
    DwNodeId dir_id;
    DwNodeId child;
    size_t dir_path_len;
    uint64_t accounted_children_bytes;
    uint64_t base_untracked;
    struct DwSnapMap *small; /* Loaded on demand, released on leaving this directory */
} DwDiffFrame;

typedef struct DwSnapMapSlot {
    uint64_t hash;
    size_t path_off;
    uint32_t path_len;
    uint8_t is_dir;
    uint8_t occupied;
    uint8_t matched;
    uint8_t has_small;
    uint64_t alloc_size;
    uint64_t unaccounted_base;
} DwSnapMapSlot;

typedef struct DwSnapMap {
    DwSnapMapSlot *slots;
    size_t capacity; /* Power of two, or 0 when unallocated */
    size_t count;
    char *str_buf;   /* Contiguous NUL-terminated UTF-8 path arena */
    size_t str_len;
    size_t str_cap;
} DwSnapMap;

/* ============================================================================
 * Numeric Conversion and Error Mapping Helpers
 * ============================================================================ */

static sqlite3_int64 dw_u64_to_i64_sat(uint64_t value) {
    if (value > (uint64_t)INT64_MAX) {
        return (sqlite3_int64)INT64_MAX;
    }
    return (sqlite3_int64)value;
}

static uint64_t dw_i64_to_u64_clamp(sqlite3_int64 value) {
    if (value <= 0) {
        return 0u;
    }
    return (uint64_t)value;
}

static uint32_t dw_i64_to_u32_clamp(sqlite3_int64 value) {
    if (value <= 0) {
        return 0u;
    }
    if ((uint64_t)value > (uint64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)value;
}

static int64_t dw_u64_diff_i64(uint64_t curr_sz, uint64_t base_sz) {
    if (curr_sz >= base_sz) {
        uint64_t d = curr_sz - base_sz;
        return (d > (uint64_t)INT64_MAX) ? INT64_MAX : (int64_t)d;
    }
    uint64_t d = base_sz - curr_sz;
    if (d > (uint64_t)INT64_MAX) {
        return INT64_MIN;
    }
    return -(int64_t)d;
}

static DwError dw_map_sqlite_err(int rc) {
    int base = rc & 0xFF;
    switch (base) {
        case SQLITE_OK:
        case SQLITE_ROW:
        case SQLITE_DONE:
            return DW_OK;
        case SQLITE_NOMEM:
            return DW_ERR_OOM;
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
            return DW_ERR_BUSY;
        case SQLITE_FULL:
            return DW_ERR_FULL;
        case SQLITE_PERM:
        case SQLITE_READONLY:
        case SQLITE_AUTH:
            return DW_ERR_PERM;
        case SQLITE_IOERR:
            return DW_ERR_IO;
        default:
            return DW_ERR_SQLITE;
    }
}

static DwError dw_exec_sql(sqlite3 *conn, const char *sql) {
    int rc = sqlite3_exec(conn, sql, NULL, NULL, NULL);
    return dw_map_sqlite_err(rc);
}

static int64_t dw_now_epoch(void) {
    time_t now = time(NULL);
    if (now < (time_t)0) {
        return 0;
    }
    return (int64_t)now;
}

/* ============================================================================
 * Path Normalization and Parent Directory Creation
 * ============================================================================ */

static bool dw_is_sep(char ch) {
#if defined(_WIN32)
    return ch == '/' || ch == '\\';
#else
    return ch == '/';
#endif
}

static DwError dw_normalize_root_path(const char *src, char *dst, size_t cap) {
    if (src == NULL || dst == NULL || cap == 0u) {
        return DW_ERR_INVALID_ARG;
    }
    size_t len = strlen(src);
    if (len >= cap) {
        return DW_ERR_INVALID_ARG;
    }
    memcpy(dst, src, len + 1u);

    while (len > 1u && dw_is_sep(dst[len - 1u])) {
#if defined(_WIN32)
        /* Keep Windows drive root like "C:\" intact. */
        if (len == 3u && dst[1] == ':') {
            break;
        }
#endif
        dst[--len] = '\0';
    }
#if defined(__APPLE__)
    /*
     * A macOS "/" scan covers the Data volume. Key it by that mount point so it
     * never matches older "/" rows, which hold only the sealed System volume.
     */
    static const char k_data_root[] = "/System/Volumes/Data";
    if (len == 1u && dst[0] == '/') {
        if (cap < sizeof(k_data_root)) {
            return DW_ERR_INVALID_ARG;
        }
        memcpy(dst, k_data_root, sizeof(k_data_root));
    }
#endif
    return DW_OK;
}

static bool dw_path_is_dir(const char *path) {
#if defined(_WIN32)
    struct _stat st;
    if (_stat(path, &st) != 0) {
        return false;
    }
    return (st.st_mode & _S_IFDIR) != 0;
#else
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    return S_ISDIR(st.st_mode);
#endif
}

static DwError dw_mkdir_single(const char *dir_path) {
#if defined(_WIN32)
    int rc = _mkdir(dir_path);
#else
    int rc = mkdir(dir_path, 0755);
#endif
    if (rc == 0) {
        return DW_OK;
    }
    if (errno == EEXIST) {
        return dw_path_is_dir(dir_path) ? DW_OK : DW_ERR_IO;
    }
    if (errno == EACCES || errno == EPERM) {
        return DW_ERR_PERM;
    }
    return DW_ERR_IO;
}

static DwError dw_ensure_parent_dir(const char *file_path) {
    if (file_path == NULL || file_path[0] == '\0') {
        return DW_ERR_INVALID_ARG;
    }
    if (strcmp(file_path, ":memory:") == 0) {
        return DW_OK;
    }

    size_t len = strlen(file_path);
    if (len >= DW_PATH_MAX) {
        return DW_ERR_INVALID_ARG;
    }

    size_t last_sep = SIZE_MAX;
    for (size_t i = 0u; i < len; ++i) {
        if (dw_is_sep(file_path[i])) {
            last_sep = i;
        }
    }
    if (last_sep == SIZE_MAX || last_sep == 0u) {
        return DW_OK;
    }

    char dir_buf[DW_PATH_MAX];
    memcpy(dir_buf, file_path, last_sep);
    dir_buf[last_sep] = '\0';

    if (dw_path_is_dir(dir_buf)) {
        return DW_OK;
    }

    size_t start = 0u;
#if defined(_WIN32)
    if (last_sep >= 2u && dir_buf[1] == ':') {
        start = 2u;
    }
#endif
    while (start < last_sep && dw_is_sep(dir_buf[start])) {
        start++;
    }

    for (size_t i = start; i < last_sep; ++i) {
        if (dw_is_sep(dir_buf[i])) {
            char saved = dir_buf[i];
            dir_buf[i] = '\0';
            if (dir_buf[0] != '\0') {
                DwError err = dw_mkdir_single(dir_buf);
                if (err != DW_OK) {
                    return err;
                }
            }
            dir_buf[i] = saved;
            while (i + 1u < last_sep && dw_is_sep(dir_buf[i + 1u])) {
                i++;
            }
        }
    }

    return dw_mkdir_single(dir_buf);
}

/* ============================================================================
 * Dynamic Path Buffer Helper (Zero Per-Node Allocations During Tree Walks)
 * ============================================================================ */

static DwError dw_pathbuf_init(DwPathBuf *pb, size_t init_cap) {
    pb->data = (char *)malloc(init_cap);
    if (pb->data == NULL) {
        pb->len = 0u;
        pb->cap = 0u;
        return DW_ERR_OOM;
    }
    pb->data[0] = '\0';
    pb->len = 0u;
    pb->cap = init_cap;
    return DW_OK;
}

static void dw_pathbuf_destroy(DwPathBuf *pb) {
    free(pb->data);
    pb->data = NULL;
    pb->len = 0u;
    pb->cap = 0u;
}

static DwError dw_pathbuf_set_child(DwPathBuf *pb,
                                    size_t base_len,
                                    const char *name,
                                    size_t name_len) {
    size_t sep_len = (base_len > 0u) ? 1u : 0u;
    if (name_len > SIZE_MAX - base_len - sep_len - 1u) {
        return DW_ERR_OOM;
    }
    size_t needed = base_len + sep_len + name_len + 1u;
    if (needed > pb->cap) {
        size_t new_cap = pb->cap;
        while (new_cap < needed) {
            if (new_cap > SIZE_MAX / 2u) {
                new_cap = needed;
                break;
            }
            new_cap *= 2u;
        }
        char *grown = (char *)realloc(pb->data, new_cap);
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        pb->data = grown;
        pb->cap = new_cap;
    }
    if (sep_len > 0u) {
        pb->data[base_len] = '/';
    }
    if (name_len > 0u) {
        memcpy(pb->data + base_len + sep_len, name, name_len);
    }
    pb->len = base_len + sep_len + name_len;
    pb->data[pb->len] = '\0';
    return DW_OK;
}

/* ============================================================================
 * Open-Addressing Path Hash Map (FNV-1a 64-bit + Exact String Verification)
 * ============================================================================ */

static uint64_t dw_fnv1a_64(const char *data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint64_t)(unsigned char)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static size_t dw_slot_index_for_hash(uint64_t hash, size_t mask) {
    /* Mix upper 32 bits into lower bits for uniform table indexing. */
    uint64_t mixed = hash ^ (hash >> 32);
    return (size_t)(mixed & (uint64_t)mask);
}

static size_t dw_next_pow2(size_t n) {
    size_t cap = DW_SNAPSHOT_INIT_MAP_CAP;
    while (cap < n) {
        if (cap > SIZE_MAX / 2u) {
            return 0u;
        }
        cap *= 2u;
    }
    return cap;
}

static void dw_snap_map_init(DwSnapMap *map) {
    map->slots = NULL;
    map->capacity = 0u;
    map->count = 0u;
    map->str_buf = NULL;
    map->str_len = 0u;
    map->str_cap = 0u;
}

static void dw_snap_map_destroy(DwSnapMap *map) {
    free(map->slots);
    free(map->str_buf);
    dw_snap_map_init(map);
}

static DwError dw_snap_map_reserve_slots(DwSnapMap *map, size_t target_cap) {
    size_t new_cap = dw_next_pow2(target_cap);
    if (new_cap == 0u || new_cap > SIZE_MAX / sizeof(DwSnapMapSlot)) {
        return DW_ERR_OOM;
    }
    if (new_cap <= map->capacity) {
        return DW_OK;
    }

    DwSnapMapSlot *new_slots = (DwSnapMapSlot *)calloc(new_cap, sizeof(DwSnapMapSlot));
    if (new_slots == NULL) {
        return DW_ERR_OOM;
    }

    size_t mask = new_cap - 1u;
    for (size_t i = 0u; i < map->capacity; ++i) {
        if (!map->slots[i].occupied) {
            continue;
        }
        size_t idx = dw_slot_index_for_hash(map->slots[i].hash, mask);
        while (new_slots[idx].occupied) {
            idx = (idx + 1u) & mask;
        }
        new_slots[idx] = map->slots[i];
    }

    free(map->slots);
    map->slots = new_slots;
    map->capacity = new_cap;
    return DW_OK;
}

static DwError dw_snap_map_append_str(DwSnapMap *map,
                                      const char *str,
                                      size_t len,
                                      size_t *out_off) {
    if (len > SIZE_MAX - map->str_len - 1u) {
        return DW_ERR_OOM;
    }
    size_t needed = map->str_len + len + 1u;
    if (needed > map->str_cap) {
        size_t new_cap = (map->str_cap == 0u) ? DW_SNAPSHOT_INIT_STR_CAP : map->str_cap;
        while (new_cap < needed) {
            if (new_cap > SIZE_MAX / 2u) {
                new_cap = needed;
                break;
            }
            new_cap *= 2u;
        }
        char *grown = (char *)realloc(map->str_buf, new_cap);
        if (grown == NULL) {
            return DW_ERR_OOM;
        }
        map->str_buf = grown;
        map->str_cap = new_cap;
    }
    size_t off = map->str_len;
    if (len > 0u) {
        memcpy(map->str_buf + off, str, len);
    }
    map->str_buf[off + len] = '\0';
    map->str_len = off + len + 1u;
    *out_off = off;
    return DW_OK;
}

static DwError dw_snap_map_insert(DwSnapMap *map,
                                  const char *path,
                                  size_t path_len,
                                  uint8_t is_dir,
                                  uint64_t alloc_size) {
    if (path_len > (size_t)UINT32_MAX) {
        return DW_ERR_INVALID_ARG;
    }
    if (map->capacity == 0u || (map->count + 1u) * 2u > map->capacity) {
        size_t next_cap = (map->capacity == 0u) ? DW_SNAPSHOT_INIT_MAP_CAP : (map->capacity * 2u);
        if (map->capacity > SIZE_MAX / 2u) {
            return DW_ERR_OOM;
        }
        DwError err = dw_snap_map_reserve_slots(map, next_cap);
        if (err != DW_OK) {
            return err;
        }
    }

    uint64_t hash = dw_fnv1a_64(path, path_len);
    size_t mask = map->capacity - 1u;
    size_t idx = dw_slot_index_for_hash(hash, mask);

    while (map->slots[idx].occupied) {
        DwSnapMapSlot *s = &map->slots[idx];
        if (s->hash == hash &&
            (size_t)s->path_len == path_len &&
            (path_len == 0u || memcmp(map->str_buf + s->path_off, path, path_len) == 0)) {
            s->is_dir = is_dir;
            s->alloc_size = alloc_size;
            s->unaccounted_base = alloc_size;
            return DW_OK;
        }
        idx = (idx + 1u) & mask;
    }

    size_t path_off = 0u;
    DwError err = dw_snap_map_append_str(map, path, path_len, &path_off);
    if (err != DW_OK) {
        return err;
    }

    DwSnapMapSlot *slot = &map->slots[idx];
    slot->hash = hash;
    slot->path_off = path_off;
    slot->path_len = (uint32_t)path_len;
    slot->is_dir = is_dir;
    slot->occupied = 1u;
    slot->matched = 0u;
    slot->has_small = 0u;
    slot->alloc_size = alloc_size;
    slot->unaccounted_base = alloc_size;
    map->count++;
    return DW_OK;
}

static DwSnapMapSlot *dw_snap_map_find(DwSnapMap *map, const char *path, size_t path_len) {
    if (map->capacity == 0u || map->slots == NULL) {
        return NULL;
    }
    uint64_t hash = dw_fnv1a_64(path, path_len);
    size_t mask = map->capacity - 1u;
    size_t idx = dw_slot_index_for_hash(hash, mask);

    while (map->slots[idx].occupied) {
        DwSnapMapSlot *s = &map->slots[idx];
        if (s->hash == hash &&
            (size_t)s->path_len == path_len &&
            (path_len == 0u || memcmp(map->str_buf + s->path_off, path, path_len) == 0)) {
            return s;
        }
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

/*
 * Partition baseline bytes into disjoint per-directory unaccounted small-file
 * balances plus individual tracked file sizes so gross_added and gross_removed
 * never double-count nested directories.
 */
static void dw_snap_map_compute_unaccounted(DwSnapMap *map) {
    for (size_t i = 0u; i < map->capacity; ++i) {
        if (!map->slots[i].occupied) {
            continue;
        }
        const char *p = map->str_buf + map->slots[i].path_off;
        size_t len = (size_t)map->slots[i].path_len;
        if (len == 1u && p[0] == '.') {
            continue;
        }

        const char *parent_str = ".";
        size_t parent_len = 1u;
        for (size_t j = len; j > 0u; --j) {
            if (p[j - 1u] == '/') {
                if (j > 1u) {
                    parent_str = p;
                    parent_len = j - 1u;
                }
                break;
            }
        }

        DwSnapMapSlot *parent = dw_snap_map_find(map, parent_str, parent_len);
        if (parent != NULL && parent->is_dir != 0u) {
            uint64_t child_sz = map->slots[i].alloc_size;
            if (parent->unaccounted_base >= child_sz) {
                parent->unaccounted_base -= child_sz;
            } else {
                parent->unaccounted_base = 0u;
            }
        }
    }
}

/* ============================================================================
 * Tree Validation and Node Helpers
 * ============================================================================ */

static bool dw_tree_is_valid(const DwTree *tree) {
    return tree != NULL && tree->count > 0u && tree->root_path[0] != '\0';
}

/* ============================================================================
 * Schema Initialization and Pragmas
 * ============================================================================ */

static DwError dw_read_user_version(sqlite3 *conn, int *out_version) {
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(conn, "PRAGMA user_version;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return dw_map_sqlite_err(rc);
    }
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        *out_version = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
        return DW_OK;
    }
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? DW_ERR_SQLITE : dw_map_sqlite_err(rc);
}

static DwError dw_init_schema(sqlite3 *conn) {
    DwError err = dw_exec_sql(conn, "PRAGMA busy_timeout = 5000;");
    if (err != DW_OK) {
        return err;
    }
    err = dw_exec_sql(conn, "PRAGMA foreign_keys = ON;");
    if (err != DW_OK) {
        return err;
    }
    err = dw_exec_sql(conn, "PRAGMA journal_mode = WAL;");
    if (err != DW_OK) {
        return err;
    }
    err = dw_exec_sql(conn, "PRAGMA synchronous = NORMAL;");
    if (err != DW_OK) {
        return err;
    }
    err = dw_exec_sql(conn, "PRAGMA cache_size = -16000;");
    if (err != DW_OK) {
        return err;
    }
    err = dw_exec_sql(conn, "PRAGMA temp_store = MEMORY;");
    if (err != DW_OK) {
        return err;
    }

    int user_version = 0;
    err = dw_read_user_version(conn, &user_version);
    if (err != DW_OK) {
        return err;
    }
    if (user_version > DW_SNAPSHOT_SCHEMA_VERSION) {
        return DW_ERR_UNSUPPORTED;
    }
    if (user_version == DW_SNAPSHOT_SCHEMA_VERSION) {
        return DW_OK;
    }

    /* Enable incremental vacuum before creating tables on a brand new DB. */
    err = dw_exec_sql(conn, "PRAGMA auto_vacuum = INCREMENTAL;");
    if (err != DW_OK) {
        return err;
    }

    err = dw_exec_sql(conn, "BEGIN IMMEDIATE;");
    if (err != DW_OK) {
        return err;
    }

    /* Another opener may have migrated the database while we waited. */
    err = dw_read_user_version(conn, &user_version);
    if (err != DW_OK || user_version >= DW_SNAPSHOT_SCHEMA_VERSION) {
        (void)dw_exec_sql(conn, "ROLLBACK;");
        return err != DW_OK ? err : (user_version == DW_SNAPSHOT_SCHEMA_VERSION ? DW_OK : DW_ERR_UNSUPPORTED);
    }

    static const char *const kSchemaSql =
        "CREATE TABLE IF NOT EXISTS snapshots ("
        "    id             INTEGER PRIMARY KEY AUTOINCREMENT,"
        "    root_path      TEXT    NOT NULL,"
        "    created_at     INTEGER NOT NULL,"
        "    total_alloc    INTEGER NOT NULL,"
        "    total_logical  INTEGER NOT NULL DEFAULT 0,"
        "    total_private  INTEGER NOT NULL DEFAULT 0,"
        "    entry_count    INTEGER NOT NULL DEFAULT 0,"
        "    total_files    INTEGER NOT NULL DEFAULT 0,"
        "    total_dirs     INTEGER NOT NULL DEFAULT 0,"
        "    min_file_bytes INTEGER NOT NULL DEFAULT 1048576,"
        "    max_depth      INTEGER NOT NULL DEFAULT 0"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_snapshots_root_created "
        "    ON snapshots(root_path, created_at DESC, id DESC);"
        "CREATE TABLE IF NOT EXISTS entries ("
        "    snapshot_id INTEGER NOT NULL REFERENCES snapshots(id) ON DELETE CASCADE,"
        "    rel_path    TEXT    NOT NULL,"
        "    is_dir      INTEGER NOT NULL,"
        "    alloc_size  INTEGER NOT NULL,"
        "    PRIMARY KEY (snapshot_id, rel_path)"
        ") WITHOUT ROWID;"
        "ALTER TABLE entries ADD COLUMN small_files BLOB;"
        "ALTER TABLE snapshots ADD COLUMN complete INTEGER NOT NULL DEFAULT 0;"
        "PRAGMA user_version = 2;";

    err = dw_exec_sql(conn, kSchemaSql);
    if (err != DW_OK) {
        (void)dw_exec_sql(conn, "ROLLBACK;");
        return err;
    }

    err = dw_exec_sql(conn, "COMMIT;");
    if (err != DW_OK) {
        (void)dw_exec_sql(conn, "ROLLBACK;");
        return err;
    }
    return DW_OK;
}

/* ============================================================================
 * Public Options and List Lifecycle Helpers
 * ============================================================================ */

DwSnapshotSaveOptions dw_snapshot_save_options_default(void) {
    DwSnapshotSaveOptions opts;
    opts.min_file_bytes = DW_SNAPSHOT_DEFAULT_MIN_FILE_BYTES;
    opts.max_depth = DW_SNAPSHOT_DEFAULT_MAX_DEPTH;
    return opts;
}

void dw_snapshot_list_init(DwSnapshotList *list) {
    if (list == NULL) {
        return;
    }
    list->items = NULL;
    list->count = 0u;
    list->capacity = 0u;
}

void dw_snapshot_list_destroy(DwSnapshotList *list) {
    if (list == NULL) {
        return;
    }
    free(list->items);
    list->items = NULL;
    list->count = 0u;
    list->capacity = 0u;
}

/* ============================================================================
 * Open / Close
 * ============================================================================ */

DwError dw_snapshot_open(const char *db_path, DwSnapshotDb **out_db) {
    if (out_db == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    *out_db = NULL;

    char resolved_path[DW_PATH_MAX];
    if (db_path == NULL || db_path[0] == '\0') {
        char data_dir[DW_PATH_MAX];
        DwError dir_err = dw_platform_app_data_dir(data_dir, sizeof(data_dir));
        if (dir_err != DW_OK) {
            return dir_err;
        }
        size_t dlen = strlen(data_dir);
        while (dlen > 1u && dw_is_sep(data_dir[dlen - 1u])) {
#if defined(_WIN32)
            if (dlen == 3u && data_dir[1] == ':') {
                break;
            }
#endif
            data_dir[--dlen] = '\0';
        }
        int written = snprintf(resolved_path, sizeof(resolved_path),
                               "%s%ssnapshots.sqlite3",
                               data_dir,
                               (dlen > 0u && dw_is_sep(data_dir[dlen - 1u])) ? "" : "/");
        if (written < 0 || (size_t)written >= sizeof(resolved_path)) {
            return DW_ERR_IO;
        }
    } else {
        size_t plen = strlen(db_path);
        if (plen >= sizeof(resolved_path)) {
            return DW_ERR_INVALID_ARG;
        }
        memcpy(resolved_path, db_path, plen + 1u);
    }

    if (strcmp(resolved_path, ":memory:") != 0 && dw_path_is_dir(resolved_path)) {
        return DW_ERR_IO;
    }

    DwError err = dw_ensure_parent_dir(resolved_path);
    if (err != DW_OK) {
        return err;
    }

    DwSnapshotDb *db = (DwSnapshotDb *)calloc(1u, sizeof(DwSnapshotDb));
    if (db == NULL) {
        return DW_ERR_OOM;
    }
    memcpy(db->path, resolved_path, strlen(resolved_path) + 1u);

    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    int rc = sqlite3_open_v2(resolved_path, &db->conn, flags, NULL);
    if (rc != SQLITE_OK) {
        DwError open_err = dw_map_sqlite_err(rc);
        if (db->conn != NULL) {
            sqlite3_close_v2(db->conn);
            db->conn = NULL;
        }
        free(db);
        return open_err;
    }

    err = dw_init_schema(db->conn);
    if (err != DW_OK) {
        sqlite3_close_v2(db->conn);
        db->conn = NULL;
        free(db);
        return err;
    }

    *out_db = db;
    return DW_OK;
}

void dw_snapshot_close(DwSnapshotDb *db) {
    if (db == NULL) {
        return;
    }
    if (db->conn != NULL) {
        sqlite3_close_v2(db->conn);
        db->conn = NULL;
    }
    free(db);
}

/* ============================================================================
 * Save Snapshot (Single Transaction + Reusable Prepared Statement)
 * ============================================================================ */

/* Reuse one SQLite-owned buffer per directory. Each record is a NUL-terminated
 * basename and eight little-endian bytes. Zero-sized entries need no baseline. */
static int dw_bind_small_files(sqlite3_stmt *stmt, const DwTree *tree, DwNodeId dir,
                               uint64_t threshold) {
    sqlite3_str *buf = NULL;
    for (DwNodeId id = dw_tree_first_child(tree, dir); id != DW_NODE_NONE;
         id = dw_tree_next_sibling(tree, id)) {
        if (dw_tree_is_dir(tree, id) || dw_tree_is_deleted(tree, id)) {
            continue;
        }
        uint64_t bytes = dw_tree_subtree_alloc(tree, id);
        if (!bytes || bytes >= threshold) {
            continue;
        }
        if (!buf) {
            buf = sqlite3_str_new(sqlite3_db_handle(stmt));
        }
        const char *name = dw_tree_node_name(tree, id);
        sqlite3_str_append(buf, name, (int)strlen(name) + 1);
        unsigned char size[8];
        for (unsigned i = 0; i < 8u; ++i) {
            size[i] = (unsigned char)(bytes >> (8u * i));
        }
        sqlite3_str_append(buf, (const char *)size, 8);
    }
    if (!buf) {
        return SQLITE_OK;
    }
    int rc = sqlite3_str_errcode(buf);
    int len = sqlite3_str_length(buf);
    char *data = sqlite3_str_finish(buf);
    if (rc != SQLITE_OK || !data) {
        sqlite3_free(data);
        return rc != SQLITE_OK ? rc : SQLITE_NOMEM;
    }
    return sqlite3_bind_blob(stmt, 5, data, len, sqlite3_free);
}

static DwError dw_bind_and_insert_entry(sqlite3_stmt *stmt, const DwTree *tree,
                                        DwNodeId id, uint64_t threshold,
                                        sqlite3_int64 snap_id,
                                        const char *rel_path,
                                        size_t rel_path_len,
                                        bool is_dir,
                                        uint64_t alloc_size) {
    if (rel_path_len > (size_t)INT_MAX) {
        return DW_ERR_INVALID_ARG;
    }
    int rc = sqlite3_bind_int64(stmt, 1, snap_id);
    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_text(stmt, 2, rel_path, (int)rel_path_len, SQLITE_STATIC);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int(stmt, 3, is_dir ? 1 : 0);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_int64(stmt, 4, dw_u64_to_i64_sat(alloc_size));
    }
    if (rc == SQLITE_OK && is_dir && threshold != 0u) {
        rc = dw_bind_small_files(stmt, tree, id, threshold);
    }
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);
    }
    int reset_rc = sqlite3_reset(stmt);
    int clear_rc = sqlite3_clear_bindings(stmt);

    if (rc != SQLITE_DONE) {
        return dw_map_sqlite_err(rc);
    }
    if (reset_rc != SQLITE_OK) {
        return dw_map_sqlite_err(reset_rc);
    }
    if (clear_rc != SQLITE_OK) {
        return dw_map_sqlite_err(clear_rc);
    }
    return DW_OK;
}

static DwError dw_build_rel_path(const DwTree *tree,
                                 DwNodeId node_id,
                                 DwNodeId **ancestors_io,
                                 size_t *ancestors_cap_io,
                                 DwPathBuf *pb) {
    if (node_id == 0u) {
        return dw_pathbuf_set_child(pb, 0u, ".", 1u);
    }

    size_t count = 0u;
    DwNodeId cur = node_id;
    while (cur != 0u && cur != DW_NODE_NONE) {
        if (cur >= tree->count || count >= (size_t)tree->count) {
            return DW_ERR_INVALID_ARG;
        }
        if (count == *ancestors_cap_io) {
            size_t new_cap = (*ancestors_cap_io == 0u) ? 64u : (*ancestors_cap_io * 2u);
            if (new_cap < *ancestors_cap_io || new_cap > SIZE_MAX / sizeof(DwNodeId)) {
                return DW_ERR_OOM;
            }
            DwNodeId *grown = (DwNodeId *)realloc(*ancestors_io, new_cap * sizeof(DwNodeId));
            if (grown == NULL) {
                return DW_ERR_OOM;
            }
            *ancestors_io = grown;
            *ancestors_cap_io = new_cap;
        }
        (*ancestors_io)[count++] = cur;
        cur = dw_tree_parent(tree, cur);
    }

    if (cur != 0u) {
        return DW_ERR_INVALID_ARG;
    }

    pb->len = 0u;
    pb->data[0] = '\0';
    for (size_t i = count; i > 0u; --i) {
        DwNodeId anc = (*ancestors_io)[i - 1u];
        const char *name = dw_tree_node_name(tree, anc);
        DwError err = dw_pathbuf_set_child(pb, pb->len, name, strlen(name));
        if (err != DW_OK) {
            return err;
        }
    }
    return DW_OK;
}

DwError dw_snapshot_save(DwSnapshotDb *db,
                         const DwTree *tree,
                         const DwSnapshotSaveOptions *opts,
                         int64_t *out_snapshot_id) {
    if (db == NULL || db->conn == NULL || !dw_tree_is_valid(tree)) {
        return DW_ERR_INVALID_ARG;
    }

    DwSnapshotSaveOptions local_opts =
        (opts != NULL) ? *opts : dw_snapshot_save_options_default();
    uint64_t min_bytes = local_opts.min_file_bytes;
    uint32_t effective_max_depth = local_opts.max_depth;
    if (tree->is_imported || dw_tree_is_deleted(tree, 0u)) {
        return DW_ERR_SAFETY_BLOCKED;
    }

    char norm_root[DW_PATH_MAX];
    DwError err = dw_normalize_root_path(tree->root_path, norm_root, sizeof(norm_root));
    if (err != DW_OK) {
        return err;
    }

    int64_t created_epoch = (tree->scan_epoch > 0) ? tree->scan_epoch : dw_now_epoch();
    uint64_t root_alloc = dw_tree_subtree_alloc(tree, 0);
    uint64_t root_logical = dw_tree_subtree_logical(tree, 0);
    uint64_t root_private = dw_tree_subtree_private(tree, 0);
    if (root_alloc > INT64_MAX || root_logical > INT64_MAX || root_private > INT64_MAX ||
        min_bytes > INT64_MAX) {
        return DW_ERR_FULL;
    }
    uint32_t root_files = dw_tree_subtree_file_count(tree, 0);
    uint32_t root_dirs = dw_tree_subtree_dir_count(tree, 0) + 1u;

    DwPathBuf pb;
    pb.data = NULL;
    pb.len = 0u;
    pb.cap = 0u;

    DwSaveQueueItem *queue = NULL;
    size_t q_head = 0u;
    size_t q_tail = 0u;
    size_t q_cap = DW_SNAPSHOT_INIT_QUEUE_CAP;

    DwNodeId *ancestors = NULL;
    size_t ancestors_cap = 0u;

    sqlite3_stmt *meta_stmt = NULL;
    sqlite3_stmt *ins_stmt = NULL;
    sqlite3_stmt *upd_stmt = NULL;
    bool in_txn = false;
    sqlite3_int64 snap_id = 0;

    err = dw_pathbuf_init(&pb, DW_SNAPSHOT_INIT_PATH_CAP);
    if (err != DW_OK) {
        goto cleanup;
    }

    queue = (DwSaveQueueItem *)malloc(q_cap * sizeof(DwSaveQueueItem));
    if (queue == NULL) {
        err = DW_ERR_OOM;
        goto cleanup;
    }

    err = dw_exec_sql(db->conn, "BEGIN IMMEDIATE;");
    if (err != DW_OK) {
        goto cleanup;
    }
    in_txn = true;

    {
        static const char *const kInsertMetaSql =
            "INSERT INTO snapshots ("
            "    root_path, created_at, total_alloc, total_logical, total_private,"
            "    entry_count, total_files, total_dirs, min_file_bytes, max_depth, complete"
            ") VALUES (?1, ?2, ?3, ?4, ?5, 0, ?6, ?7, ?8, ?9, 1);";

        int rc = sqlite3_prepare_v2(db->conn, kInsertMetaSql, -1, &meta_stmt, NULL);
        if (rc != SQLITE_OK) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
        size_t norm_len = strlen(norm_root);
        if (norm_len > (size_t)INT_MAX) {
            err = DW_ERR_INVALID_ARG;
            goto cleanup;
        }
        rc = sqlite3_bind_text(meta_stmt, 1, norm_root, (int)norm_len, SQLITE_STATIC);
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 2, (sqlite3_int64)created_epoch);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 3, dw_u64_to_i64_sat(root_alloc));
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 4, dw_u64_to_i64_sat(root_logical));
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 5, dw_u64_to_i64_sat(root_private));
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 6, (sqlite3_int64)root_files);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 7, (sqlite3_int64)root_dirs);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 8, dw_u64_to_i64_sat(min_bytes));
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(meta_stmt, 9, (sqlite3_int64)effective_max_depth);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_step(meta_stmt);
        }
        sqlite3_finalize(meta_stmt);
        meta_stmt = NULL;

        if (rc != SQLITE_DONE) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
        snap_id = sqlite3_last_insert_rowid(db->conn);
    }

    {
        static const char *const kInsertEntrySql =
            "INSERT INTO entries (snapshot_id, rel_path, is_dir, alloc_size, small_files) "
            "VALUES (?1, ?2, ?3, ?4, ?5);";

        int rc = sqlite3_prepare_v2(db->conn, kInsertEntrySql, -1, &ins_stmt, NULL);
        if (rc != SQLITE_OK) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
    }

    uint64_t saved_entries = 0u;
    uint32_t seen_files = 0u;
    uint32_t seen_dirs = 0u;

    /* Always persist root directory node 0 as rel_path ".". */
    if ((dw_tree_flags(tree, 0) & DW_FLAG_DELETED) == 0u) {
        err = dw_bind_and_insert_entry(ins_stmt, tree, 0u, min_bytes, snap_id, ".", 1u, true, root_alloc);
        if (err != DW_OK) {
            goto cleanup;
        }
        saved_entries++;
        seen_dirs++;

        if (dw_tree_first_child(tree, 0) != DW_NODE_NONE) {
            queue[q_tail].dir_id = 0u;
            queue[q_tail].depth = 0u;
            q_tail++;
        }
    }

    /* Persist every directory within the requested depth, regardless of size. */
    while (q_head < q_tail) {
        DwSaveQueueItem item = queue[q_head++];
        size_t parent_path_len = 0u;
        if (item.dir_id == 0u) {
            pb.len = 0u;
            pb.data[0] = '\0';
        } else {
            err = dw_build_rel_path(tree, item.dir_id, &ancestors, &ancestors_cap, &pb);
            if (err != DW_OK) {
                goto cleanup;
            }
            parent_path_len = pb.len;
        }

        uint32_t child_depth = item.depth + 1u;
        for (DwNodeId cur = dw_tree_first_child(tree, item.dir_id);
             cur != DW_NODE_NONE;
             cur = dw_tree_next_sibling(tree, cur)) {
            if (cur >= tree->count) {
                err = DW_ERR_INVALID_ARG;
                goto cleanup;
            }
            if ((dw_tree_flags(tree, cur) & DW_FLAG_DELETED) != 0u) {
                continue;
            }

            bool is_dir = (dw_tree_flags(tree, cur) & DW_FLAG_DIR) != 0u;
            uint64_t node_sz = dw_tree_subtree_alloc(tree, cur);

            if (!is_dir && node_sz < min_bytes) {
                continue;
            }

            const char *name_ptr = dw_tree_node_name(tree, cur);
            size_t name_len = strlen(name_ptr);

            err = dw_pathbuf_set_child(&pb, parent_path_len, name_ptr, name_len);
            if (err != DW_OK) {
                goto cleanup;
            }

            uint64_t threshold = effective_max_depth == child_depth ? 0u : min_bytes;
            err = dw_bind_and_insert_entry(ins_stmt, tree, cur, threshold,
                                           snap_id, pb.data, pb.len, is_dir, node_sz);
            if (err != DW_OK) {
                goto cleanup;
            }
            saved_entries++;

            if (is_dir) {
                seen_dirs++;
                if ((!effective_max_depth || child_depth < effective_max_depth) &&
                    dw_tree_first_child(tree, cur) != DW_NODE_NONE) {
                    if (q_tail == q_cap) {
                        if (q_cap > SIZE_MAX / 2u ||
                            q_cap * 2u > SIZE_MAX / sizeof(DwSaveQueueItem)) {
                            err = DW_ERR_OOM;
                            goto cleanup;
                        }
                        size_t new_cap = q_cap * 2u;
                        DwSaveQueueItem *grown =
                            (DwSaveQueueItem *)realloc(queue, new_cap * sizeof(DwSaveQueueItem));
                        if (grown == NULL) {
                            err = DW_ERR_OOM;
                            goto cleanup;
                        }
                        queue = grown;
                        q_cap = new_cap;
                    }
                    queue[q_tail].dir_id = cur;
                    queue[q_tail].depth = child_depth;
                    q_tail++;
                }
            } else {
                seen_files++;
            }
        }
    }

    sqlite3_finalize(ins_stmt);
    ins_stmt = NULL;

    {
        uint32_t final_files = (root_files > 0u) ? root_files : seen_files;
        uint32_t final_dirs = (dw_tree_subtree_dir_count(tree, 0) > 0u) ? root_dirs : seen_dirs;

        static const char *const kUpdateMetaSql =
            "UPDATE snapshots "
            "SET entry_count = ?1, total_files = ?2, total_dirs = ?3 "
            "WHERE id = ?4;";

        int rc = sqlite3_prepare_v2(db->conn, kUpdateMetaSql, -1, &upd_stmt, NULL);
        if (rc != SQLITE_OK) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
        rc = sqlite3_bind_int64(upd_stmt, 1, dw_u64_to_i64_sat(saved_entries));
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(upd_stmt, 2, (sqlite3_int64)final_files);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(upd_stmt, 3, (sqlite3_int64)final_dirs);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(upd_stmt, 4, snap_id);
        }
        if (rc == SQLITE_OK) {
            rc = sqlite3_step(upd_stmt);
        }
        sqlite3_finalize(upd_stmt);
        upd_stmt = NULL;

        if (rc != SQLITE_DONE) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
    }

    err = dw_exec_sql(db->conn, "COMMIT;");
    if (err != DW_OK) {
        goto cleanup;
    }
    in_txn = false;

    if (out_snapshot_id != NULL) {
        *out_snapshot_id = (int64_t)snap_id;
    }

cleanup:
    if (meta_stmt != NULL) {
        sqlite3_finalize(meta_stmt);
    }
    if (ins_stmt != NULL) {
        sqlite3_finalize(ins_stmt);
    }
    if (upd_stmt != NULL) {
        sqlite3_finalize(upd_stmt);
    }
    if (in_txn) {
        (void)dw_exec_sql(db->conn, "ROLLBACK;");
    }
    free(ancestors);
    free(queue);
    dw_pathbuf_destroy(&pb);
    return err;
}

/* ============================================================================
 * List Snapshots (Newest-First)
 * ============================================================================ */

DwError dw_snapshot_list(DwSnapshotDb *db,
                         const char *root_path,
                         DwSnapshotList *out_list) {
    if (db == NULL || db->conn == NULL || out_list == NULL) {
        return DW_ERR_INVALID_ARG;
    }

    out_list->count = 0u;

    bool filter_root = (root_path != NULL && root_path[0] != '\0');
    char norm_root[DW_PATH_MAX];
    if (filter_root) {
        DwError norm_err = dw_normalize_root_path(root_path, norm_root, sizeof(norm_root));
        if (norm_err != DW_OK) {
            return norm_err;
        }
    }

    static const char *const kListFilteredSql =
        "SELECT id, root_path, created_at, total_alloc, total_logical, "
        "       total_private, entry_count, total_files, complete "
        "FROM snapshots "
        "WHERE root_path = ?1 "
        "ORDER BY created_at DESC, id DESC;";

    static const char *const kListAllSql =
        "SELECT id, root_path, created_at, total_alloc, total_logical, "
        "       total_private, entry_count, total_files, complete "
        "FROM snapshots "
        "ORDER BY created_at DESC, id DESC;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->conn,
                                filter_root ? kListFilteredSql : kListAllSql,
                                -1,
                                &stmt,
                                NULL);
    if (rc != SQLITE_OK) {
        return dw_map_sqlite_err(rc);
    }

    if (filter_root) {
        size_t norm_len = strlen(norm_root);
        if (norm_len > (size_t)INT_MAX) {
            sqlite3_finalize(stmt);
            return DW_ERR_INVALID_ARG;
        }
        rc = sqlite3_bind_text(stmt, 1, norm_root, (int)norm_len, SQLITE_STATIC);
        if (rc != SQLITE_OK) {
            sqlite3_finalize(stmt);
            return dw_map_sqlite_err(rc);
        }
    }

    DwError err = DW_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (out_list->count == out_list->capacity) {
            size_t new_cap_sz = (out_list->capacity == 0u)
                                    ? (size_t)DW_SNAPSHOT_INIT_LIST_CAP
                                    : ((size_t)out_list->capacity * 2u);
            if (new_cap_sz < (size_t)out_list->capacity ||
                new_cap_sz > (size_t)UINT32_MAX ||
                new_cap_sz > SIZE_MAX / sizeof(DwSnapshotMeta)) {
                err = DW_ERR_OOM;
                break;
            }
            uint32_t new_cap = (uint32_t)new_cap_sz;
            DwSnapshotMeta *grown =
                (DwSnapshotMeta *)realloc(out_list->items,
                                          (size_t)new_cap * sizeof(DwSnapshotMeta));
            if (grown == NULL) {
                err = DW_ERR_OOM;
                break;
            }
            out_list->items = grown;
            out_list->capacity = new_cap;
        }

        DwSnapshotMeta *m = &out_list->items[out_list->count];
        memset(m, 0, sizeof(*m));
        m->id = (int64_t)sqlite3_column_int64(stmt, 0);

        const unsigned char *rp = sqlite3_column_text(stmt, 1);
        int rp_bytes = sqlite3_column_bytes(stmt, 1);
        if (rp != NULL && rp_bytes > 0) {
            size_t copy_len = (size_t)rp_bytes;
            if (copy_len >= sizeof(m->root_path)) {
                copy_len = sizeof(m->root_path) - 1u;
            }
            memcpy(m->root_path, rp, copy_len);
            m->root_path[copy_len] = '\0';
        }

        m->created_epoch = (int64_t)sqlite3_column_int64(stmt, 2);
        m->total_alloc_bytes = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 3));
        m->total_logical_bytes = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 4));
        m->total_private_bytes = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 5));
        m->entry_count = dw_i64_to_u32_clamp(sqlite3_column_int64(stmt, 6));
        m->file_count = dw_i64_to_u32_clamp(sqlite3_column_int64(stmt, 7));

        m->complete = sqlite3_column_int(stmt, 8) == 1;
        out_list->count++;
    }

    if (err == DW_OK && rc != SQLITE_DONE) {
        err = dw_map_sqlite_err(rc);
    }

    sqlite3_finalize(stmt);
    return err;
}

DwError dw_snapshot_get_latest_totals(DwSnapshotDb *db,
                                      const char *root_path,
                                      uint64_t *out_nodes,
                                      uint64_t *out_bytes) {
    if (db == NULL || db->conn == NULL || root_path == NULL || root_path[0] == '\0' ||
        out_nodes == NULL || out_bytes == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    *out_nodes = 0u;
    *out_bytes = 0u;

    char norm_root[DW_PATH_MAX];
    DwError err = dw_normalize_root_path(root_path, norm_root, sizeof(norm_root));
    if (err != DW_OK) {
        return err;
    }

    static const char *const kLatestTotalsSql =
        "SELECT total_files, total_dirs, total_alloc "
        "FROM snapshots "
        "WHERE root_path = ?1 "
        "ORDER BY created_at DESC, id DESC "
        "LIMIT 1;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db->conn, kLatestTotalsSql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return dw_map_sqlite_err(rc);
    }
    rc = sqlite3_bind_text(stmt, 1, norm_root, -1, SQLITE_STATIC);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(stmt);
    }
    if (rc == SQLITE_ROW) {
        *out_nodes = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 0)) +
                     dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 1));
        *out_bytes = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 2));
    } else {
        err = (rc == SQLITE_DONE) ? DW_ERR_NOT_FOUND : dw_map_sqlite_err(rc);
    }
    sqlite3_finalize(stmt);
    return err;
}

/* ============================================================================
 * Diff Engine: Baseline Selection + O(N) Hash-Join Growth Computation
 * ============================================================================ */

typedef struct DwBaselineInfo {
    int64_t id;
    int64_t created_epoch;
    uint64_t total_alloc;
    uint32_t entry_count;
    uint64_t min_file_bytes;
    uint32_t max_depth;
} DwBaselineInfo;

static DwError dw_query_baseline_row(sqlite3 *conn,
                                     const char *sql,
                                     const char *norm_root,
                                     int64_t explicit_id,
                                     int64_t bound_epoch,
                                     bool has_target_epoch,
                                     int64_t target_epoch,
                                     DwBaselineInfo *out_info,
                                     bool *out_found) {
    *out_found = false;
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(conn, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return dw_map_sqlite_err(rc);
    }

    if (explicit_id > 0) {
        rc = sqlite3_bind_int64(stmt, 1, (sqlite3_int64)explicit_id);
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_text(stmt, 2, norm_root, -1, SQLITE_STATIC);
        }
    } else {
        size_t norm_len = strlen(norm_root);
        if (norm_len > (size_t)INT_MAX) {
            sqlite3_finalize(stmt);
            return DW_ERR_INVALID_ARG;
        }
        rc = sqlite3_bind_text(stmt, 1, norm_root, (int)norm_len, SQLITE_STATIC);
        if (rc == SQLITE_OK) {
            rc = sqlite3_bind_int64(stmt, 2, (sqlite3_int64)bound_epoch);
        }
        if (rc == SQLITE_OK && has_target_epoch) {
            rc = sqlite3_bind_int64(stmt, 3, (sqlite3_int64)target_epoch);
        }
    }

    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return dw_map_sqlite_err(rc);
    }

    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        out_info->id = (int64_t)sqlite3_column_int64(stmt, 0);
        out_info->created_epoch = (int64_t)sqlite3_column_int64(stmt, 1);
        out_info->total_alloc = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 2));
        out_info->entry_count = dw_i64_to_u32_clamp(sqlite3_column_int64(stmt, 3));
        out_info->min_file_bytes = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 4));
        out_info->max_depth = dw_i64_to_u32_clamp(sqlite3_column_int64(stmt, 5));
        *out_found = true;
        sqlite3_finalize(stmt);
        return DW_OK;
    }

    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        return DW_OK;
    }
    return dw_map_sqlite_err(rc);
}

static DwError dw_select_baseline(sqlite3 *conn,
                                  const char *norm_root,
                                  int64_t current_epoch,
                                  DwAgeWindow target_window,
                                  int64_t explicit_snapshot_id,
                                  DwBaselineInfo *out_info) {
    bool found = false;
    DwError err = DW_OK;

    if (explicit_snapshot_id > 0) {
        static const char *const kByIdSql =
            "SELECT id, created_at, total_alloc, entry_count, min_file_bytes, max_depth "
            "FROM snapshots WHERE id = ?1 AND root_path = ?2 AND complete = 1 LIMIT 1;";
        err = dw_query_baseline_row(conn, kByIdSql, norm_root, explicit_snapshot_id,
                                    0, false, 0, out_info, &found);
        if (err != DW_OK) {
            return err;
        }
        return found ? DW_OK : DW_ERR_NOT_FOUND;
    }

    int64_t window_sec = (target_window == DW_AGE_ALL) ? 0 : dw_age_window_seconds(target_window);
    if (window_sec <= 0) {
        /* Most recent strictly prior snapshot; fall back to <= current_epoch for same-second runs. */
        static const char *const kLatestPriorSql =
            "SELECT id, created_at, total_alloc, entry_count, min_file_bytes, max_depth "
            "FROM snapshots "
            "WHERE complete = 1 AND root_path = ?1 AND created_at < ?2 "
            "ORDER BY created_at DESC, id DESC LIMIT 1;";
        static const char *const kLatestLeqSql =
            "SELECT id, created_at, total_alloc, entry_count, min_file_bytes, max_depth "
            "FROM snapshots "
            "WHERE complete = 1 AND root_path = ?1 AND created_at <= ?2 "
            "ORDER BY created_at DESC, id DESC LIMIT 1;";

        err = dw_query_baseline_row(conn, kLatestPriorSql, norm_root, 0,
                                    current_epoch, false, 0, out_info, &found);
        if (err != DW_OK) {
            return err;
        }
        if (!found) {
            err = dw_query_baseline_row(conn, kLatestLeqSql, norm_root, 0,
                                        current_epoch, false, 0, out_info, &found);
            if (err != DW_OK) {
                return err;
            }
        }
        return found ? DW_OK : DW_ERR_NOT_FOUND;
    }

    int64_t target_epoch = (current_epoch >= INT64_MIN + window_sec)
                               ? (current_epoch - window_sec)
                               : INT64_MIN;

    static const char *const kClosestPriorSql =
        "SELECT id, created_at, total_alloc, entry_count, min_file_bytes, max_depth "
        "FROM snapshots "
        "WHERE complete = 1 AND root_path = ?1 AND created_at < ?2 "
        "ORDER BY ABS(created_at - ?3) ASC, created_at DESC, id DESC LIMIT 1;";
    static const char *const kClosestLeqSql =
        "SELECT id, created_at, total_alloc, entry_count, min_file_bytes, max_depth "
        "FROM snapshots "
        "WHERE complete = 1 AND root_path = ?1 AND created_at <= ?2 "
        "ORDER BY ABS(created_at - ?3) ASC, created_at DESC, id DESC LIMIT 1;";

    err = dw_query_baseline_row(conn, kClosestPriorSql, norm_root, 0,
                                current_epoch, true, target_epoch, out_info, &found);
    if (err != DW_OK) {
        return err;
    }
    if (!found) {
        err = dw_query_baseline_row(conn, kClosestLeqSql, norm_root, 0,
                                    current_epoch, true, target_epoch, out_info, &found);
        if (err != DW_OK) {
            return err;
        }
    }
    return found ? DW_OK : DW_ERR_NOT_FOUND;
}

static DwError dw_load_baseline_entries(sqlite3 *conn,
                                        const DwBaselineInfo *baseline,
                                        DwSnapMap *map) {
    if (baseline->entry_count > 0u) {
        size_t est_slots = (size_t)baseline->entry_count * 2u;
        if (est_slots > DW_SNAPSHOT_INIT_MAP_CAP) {
            DwError rerr = dw_snap_map_reserve_slots(map, est_slots);
            if (rerr != DW_OK) {
                return rerr;
            }
        }
    }

    static const char *const kEntriesSql =
        "SELECT rel_path, is_dir, alloc_size, small_files IS NOT NULL "
        "FROM entries "
        "WHERE snapshot_id = ?1;";

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(conn, kEntriesSql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        return dw_map_sqlite_err(rc);
    }

    rc = sqlite3_bind_int64(stmt, 1, (sqlite3_int64)baseline->id);
    if (rc != SQLITE_OK) {
        sqlite3_finalize(stmt);
        return dw_map_sqlite_err(rc);
    }

    DwError err = DW_OK;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const unsigned char *rp = sqlite3_column_text(stmt, 0);
        int rp_bytes = sqlite3_column_bytes(stmt, 0);
        if (rp == NULL || rp_bytes <= 0 || sqlite3_column_int64(stmt, 2) < 0) {
            err = DW_ERR_SQLITE;
            break;
        }
        uint8_t is_dir = (sqlite3_column_int(stmt, 1) != 0) ? 1u : 0u;
        uint64_t alloc_sz = dw_i64_to_u64_clamp(sqlite3_column_int64(stmt, 2));

        err = dw_snap_map_insert(map, (const char *)rp, (size_t)rp_bytes, is_dir, alloc_sz);
        if (err != DW_OK) {
            break;
        }
        if (sqlite3_column_int(stmt, 3)) {
            DwSnapMapSlot *slot = dw_snap_map_find(map, (const char *)rp, (size_t)rp_bytes);
            if (!slot) {
                err = DW_ERR_SQLITE;
                break;
            }
            slot->has_small = 1u;
        }
    }

    if (err == DW_OK && rc != SQLITE_DONE) {
        err = dw_map_sqlite_err(rc);
    }
    sqlite3_finalize(stmt);
    return err;
}

static DwError dw_load_small_files(sqlite3_stmt *stmt, const DwBaselineInfo *baseline,
                                    const DwSnapMap *map, const DwSnapMapSlot *slot,
                                    DwSnapMap **out) {
    *out = NULL;
    if (!slot || !slot->has_small) {
        return DW_OK;
    }
    int rc = sqlite3_bind_int64(stmt, 1, baseline->id);
    if (rc == SQLITE_OK) {
        rc = sqlite3_bind_text(stmt, 2, map->str_buf + slot->path_off, (int)slot->path_len, SQLITE_STATIC);
    }
    if (rc != SQLITE_OK || sqlite3_step(stmt) != SQLITE_ROW) {
        return DW_ERR_SQLITE;
    }
    const unsigned char *p = (const unsigned char *)sqlite3_column_blob(stmt, 0);
    int len = sqlite3_column_bytes(stmt, 0);
    if (!p || len <= 0) {
        return DW_ERR_SQLITE;
    }
    DwSnapMap *files = (DwSnapMap *)calloc(1u, sizeof(*files));
    if (!files) {
        return DW_ERR_OOM;
    }
    DwError err = DW_OK;
    const unsigned char *end = p + len;
    while (p < end) {
        const unsigned char *nul = (const unsigned char *)memchr(p, 0, (size_t)(end - p));
        if (!nul || nul == p || end - nul < 9) {
            err = DW_ERR_SQLITE;
            break;
        }
        uint64_t size = 0u;
        for (unsigned i = 0u; i < 8u; ++i) {
            size |= (uint64_t)nul[i + 1u] << (8u * i);
        }
        err = dw_snap_map_insert(files, (const char *)p, (size_t)(nul - p), 0u, size);
        if (err != DW_OK) {
            break;
        }
        p = nul + 9;
    }
    if (sqlite3_reset(stmt) != SQLITE_OK || sqlite3_clear_bindings(stmt) != SQLITE_OK) {
        err = DW_ERR_SQLITE;
    }
    if (err != DW_OK) {
        dw_snap_map_destroy(files);
        free(files);
        return err;
    }
    *out = files;
    return DW_OK;
}

static void dw_accumulate_gross(uint64_t curr_sz,
                                uint64_t base_sz,
                                uint64_t *gross_added,
                                uint64_t *gross_removed) {
    if (curr_sz > base_sz) {
        *gross_added += (curr_sz - base_sz);
    } else if (base_sz > curr_sz) {
        *gross_removed += (base_sz - curr_sz);
    }
}

DwError dw_snapshot_diff_tree(DwSnapshotDb *db,
                              DwTree *tree,
                              DwAgeWindow target_window,
                              int64_t explicit_snapshot_id,
                              DwSnapshotDiffSummary *out_summary) {
    if (db == NULL || db->conn == NULL || !dw_tree_is_valid(tree)) {
        return DW_ERR_INVALID_ARG;
    }

    if (tree->is_imported) {
        return DW_ERR_SAFETY_BLOCKED;
    }
    if (out_summary != NULL) {
        memset(out_summary, 0, sizeof(*out_summary));
    }

    /* Reset previous diff state cleanly before searching for a baseline. */
    dw_growth_destroy(tree->growth);
    tree->growth = NULL;
    tree->has_growth_diff = false;
    tree->growth_baseline_epoch = 0;

    char norm_root[DW_PATH_MAX];
    DwError err = dw_normalize_root_path(tree->root_path, norm_root, sizeof(norm_root));
    if (err != DW_OK) {
        return err;
    }

    int64_t current_epoch = (tree->scan_epoch > 0) ? tree->scan_epoch : dw_now_epoch();
    DwBaselineInfo baseline;
    memset(&baseline, 0, sizeof(baseline));

    err = dw_select_baseline(db->conn, norm_root, current_epoch,
                             target_window, explicit_snapshot_id, &baseline);
    if (err != DW_OK) {
        return err;
    }

    DwSnapMap map;
    dw_snap_map_init(&map);

    DwPathBuf pb;
    pb.data = NULL;
    pb.len = 0u;
    pb.cap = 0u;

    DwGrowthMap *growth = NULL;
    sqlite3_stmt *small_stmt = NULL;
    DwDiffFrame *stack = NULL;
    size_t stack_len = 0u;
    size_t stack_cap = DW_SNAPSHOT_INIT_STACK_CAP;

    growth = dw_growth_create(tree);
    if (growth == NULL) {
        err = DW_ERR_OOM;
        goto cleanup;
    }

    err = dw_load_baseline_entries(db->conn, &baseline, &map);
    if (err != DW_OK) {
        goto cleanup;
    }
    if (map.count != baseline.entry_count || !dw_snap_map_find(&map, ".", 1u)) {
        err = DW_ERR_SQLITE;
        goto cleanup;
    }
    dw_snap_map_compute_unaccounted(&map);
    if (sqlite3_prepare_v2(db->conn, "SELECT small_files FROM entries WHERE snapshot_id=?1 AND rel_path=?2",
                           -1, &small_stmt, NULL) != SQLITE_OK) {
        err = DW_ERR_SQLITE;
        goto cleanup;
    }

    err = dw_pathbuf_init(&pb, DW_SNAPSHOT_INIT_PATH_CAP);
    if (err != DW_OK) {
        goto cleanup;
    }

    stack = (DwDiffFrame *)malloc(stack_cap * sizeof(DwDiffFrame));
    if (stack == NULL) {
        err = DW_ERR_OOM;
        goto cleanup;
    }

    uint64_t gross_added = 0u;
    uint64_t gross_removed = 0u;
    uint32_t matched_nodes = 0u;
    uint32_t new_nodes = 0u;

    /* Process root node 0 ("."). */
    if ((dw_tree_flags(tree, 0) & DW_FLAG_DELETED) == 0u) {
        uint64_t root_curr = dw_tree_subtree_alloc(tree, 0);
        DwSnapMapSlot *root_slot = dw_snap_map_find(&map, ".", 1u);
        uint64_t root_base = baseline.total_alloc;
        uint64_t root_untracked = baseline.total_alloc;
        if (root_slot != NULL) {
            root_slot->matched = 1u;
            root_base = root_slot->alloc_size;
            root_untracked = root_slot->unaccounted_base;
        }
        err = dw_growth_set(tree, growth, 0u, dw_u64_diff_i64(root_curr, root_base));
        if (err != DW_OK) {
            goto cleanup;
        }
        matched_nodes++;

        stack[0].dir_id = 0u;
        stack[0].child = dw_tree_first_child(tree, 0);
        stack[0].dir_path_len = 0u;
        stack[0].accounted_children_bytes = 0u;
        stack[0].base_untracked = root_untracked;
        err = dw_load_small_files(small_stmt, &baseline, &map, root_slot, &stack[0].small);
        if (err != DW_OK) {
            goto cleanup;
        }
        stack_len = 1u;
    }

    while (stack_len > 0u) {
        DwDiffFrame *top = &stack[stack_len - 1u];
        DwNodeId cur = top->child;
        if (cur == DW_NODE_NONE) {
            uint64_t dir_alloc = dw_tree_subtree_alloc(tree, top->dir_id);
            if (dir_alloc < top->accounted_children_bytes) {
                err = DW_ERR_SQLITE;
                goto cleanup;
            }
            dw_accumulate_gross(dir_alloc - top->accounted_children_bytes, top->base_untracked,
                                &gross_added, &gross_removed);
            if (top->small) {
                dw_snap_map_destroy(top->small);
                free(top->small);
            }
            stack_len--;
            continue;
        }
        if (cur >= tree->count) {
            err = DW_ERR_INVALID_ARG;
            goto cleanup;
        }
        top->child = dw_tree_next_sibling(tree, cur);

        if ((dw_tree_flags(tree, cur) & DW_FLAG_DELETED) != 0u) {
            continue;
        }

        const char *name_ptr = dw_tree_node_name(tree, cur);
        size_t name_len = strlen(name_ptr);

        err = dw_pathbuf_set_child(&pb, top->dir_path_len, name_ptr, name_len);
        if (err != DW_OK) {
            goto cleanup;
        }

        bool is_dir = (dw_tree_flags(tree, cur) & DW_FLAG_DIR) != 0u;
        uint64_t curr_sz = dw_tree_subtree_alloc(tree, cur);
        size_t cur_depth = stack_len; /* Root is depth 0; children of frame 0 are depth 1. */
        DwSnapMapSlot *slot = dw_snap_map_find(&map, pb.data, pb.len);
        if (!slot && top->small) {
            slot = dw_snap_map_find(top->small, name_ptr, name_len);
            if (slot) {
                if (slot->alloc_size > top->base_untracked) {
                    err = DW_ERR_SQLITE;
                    goto cleanup;
                }
                top->base_untracked -= slot->alloc_size;
            }
        }
        if (slot) {
            slot->matched = 1u;
            matched_nodes++;
        } else {
            new_nodes++;
        }
        int64_t delta = dw_u64_diff_i64(curr_sz, slot ? slot->alloc_size : 0u);
        err = dw_growth_set(tree, growth, cur, delta);
        if (err != DW_OK) {
            goto cleanup;
        }
        top->accounted_children_bytes += curr_sz;
        uint64_t base = slot ? slot->unaccounted_base : 0u;
        if (is_dir && (!baseline.max_depth || cur_depth < baseline.max_depth)) {
            if (stack_len < (size_t)tree->count) {
                if (stack_len == stack_cap) {
                    if (stack_cap > SIZE_MAX / 2u ||
                        stack_cap * 2u > SIZE_MAX / sizeof(DwDiffFrame)) {
                        err = DW_ERR_OOM;
                        goto cleanup;
                    }
                    size_t new_cap = stack_cap * 2u;
                    DwDiffFrame *grown =
                        (DwDiffFrame *)realloc(stack, new_cap * sizeof(DwDiffFrame));
                    if (grown == NULL) {
                        err = DW_ERR_OOM;
                        goto cleanup;
                    }
                    stack = grown;
                    stack_cap = new_cap;
                }
                DwDiffFrame *child_frame = &stack[stack_len];
                child_frame->dir_id = cur;
                child_frame->child = dw_tree_first_child(tree, cur);
                child_frame->dir_path_len = pb.len;
                child_frame->accounted_children_bytes = 0u;
                child_frame->base_untracked = base;
                err = dw_load_small_files(small_stmt, &baseline, &map, slot, &child_frame->small);
                if (err != DW_OK) {
                    goto cleanup;
                }
                stack_len++;
            }
        } else {
            dw_accumulate_gross(curr_sz, base, &gross_added, &gross_removed);
        }
    }

    /* Account for baseline entries removed since the baseline snapshot. */
    for (size_t i = 0u; i < map.capacity; ++i) {
        if (!map.slots[i].occupied || map.slots[i].matched != 0u) {
            continue;
        }
        if (map.slots[i].is_dir != 0u) {
            gross_removed += map.slots[i].unaccounted_base;
        } else {
            gross_removed += map.slots[i].alloc_size;
        }
    }

    dw_growth_seal(growth);
    tree->growth = growth;
    growth = NULL;
    tree->has_growth_diff = true;
    tree->growth_baseline_epoch = baseline.created_epoch;

    if (out_summary != NULL) {
        out_summary->baseline_snapshot_id = baseline.id;
        out_summary->baseline_epoch = baseline.created_epoch;
        out_summary->current_epoch = current_epoch;
        out_summary->net_delta_bytes = dw_tree_subtree_growth_delta(tree, 0);
        out_summary->gross_added_bytes = gross_added;
        out_summary->gross_removed_bytes = gross_removed;
        out_summary->matched_nodes = matched_nodes;
        out_summary->new_nodes = new_nodes;
    }

cleanup:
    sqlite3_finalize(small_stmt);
    while (stack_len > 0u) {
        DwSnapMap *small = stack[--stack_len].small;
        if (small) {
            dw_snap_map_destroy(small);
            free(small);
        }
    }
    free(stack);
    dw_growth_destroy(growth);
    dw_pathbuf_destroy(&pb);
    dw_snap_map_destroy(&map);
    return err;
}

/* ============================================================================
 * Prune Old Snapshots Per Root + Maintenance
 * ============================================================================ */

DwError dw_snapshot_prune(DwSnapshotDb *db, uint32_t keep_per_root) {
    if (db == NULL || db->conn == NULL) {
        return DW_ERR_INVALID_ARG;
    }

    sqlite3_stmt *stmt = NULL;
    bool in_txn = false;
    int deleted_rows = 0;

    DwError err = dw_exec_sql(db->conn, "BEGIN IMMEDIATE;");
    if (err != DW_OK) {
        goto cleanup;
    }
    in_txn = true;

    {
        static const char *const kPruneSql =
            "DELETE FROM snapshots "
            "WHERE id IN ("
            "    SELECT id FROM ("
            "        SELECT id,"
            "               ROW_NUMBER() OVER ("
            "                   PARTITION BY root_path "
            "                   ORDER BY created_at DESC, id DESC"
            "               ) AS rn "
            "        FROM snapshots"
            "    ) "
            "    WHERE rn > ?1"
            ");";

        int rc = sqlite3_prepare_v2(db->conn, kPruneSql, -1, &stmt, NULL);
        if (rc != SQLITE_OK) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
        rc = sqlite3_bind_int64(stmt, 1, (sqlite3_int64)keep_per_root);
        if (rc == SQLITE_OK) {
            rc = sqlite3_step(stmt);
        }
        sqlite3_finalize(stmt);
        stmt = NULL;

        if (rc != SQLITE_DONE) {
            err = dw_map_sqlite_err(rc);
            goto cleanup;
        }
        deleted_rows = sqlite3_changes(db->conn);
    }

    err = dw_exec_sql(db->conn, "COMMIT;");
    if (err != DW_OK) {
        goto cleanup;
    }
    in_txn = false;

    /* Post-commit maintenance: incremental page reclamation, WAL checkpoint, optimizer stats. */
    if (deleted_rows > 0) {
        (void)dw_exec_sql(db->conn, "PRAGMA incremental_vacuum(256);");
        (void)dw_exec_sql(db->conn, "PRAGMA wal_checkpoint(PASSIVE);");
    }
    (void)dw_exec_sql(db->conn, "PRAGMA optimize;");

cleanup:
    if (stmt != NULL) {
        sqlite3_finalize(stmt);
    }
    if (in_txn) {
        (void)dw_exec_sql(db->conn, "ROLLBACK;");
    }
    return err;
}
