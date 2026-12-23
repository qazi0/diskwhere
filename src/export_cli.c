#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_WIN32)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "dw_export.h"

#include "dw_arena.h"
#include "dw_classifier.h"
#include "dw_platform.h"
#include "dw_scanner.h"
#include "dw_snapshot.h"
#include "dw_types.h"
#include "dw_worktree.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <io.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

/* ============================================================================
 * Internal Constants And Utility Helpers
 * ============================================================================ */

#define DW_JSON_BUF_CAP       65536u
#define DW_NCDU_MAX_DEPTH     512u
#define DW_JSON_SKIP_MAX_DEP  64u
#define DW_EXPORT_MAX_DEPTH   65536u
#define DW_DEFAULT_TOP_N      15u
#define DW_JSON_TOP_LIMIT     50u

static bool dw_stdout_is_tty(void) {
    const char *no_color = getenv("NO_COLOR");
    if (no_color != NULL && no_color[0] != '\0') {
        return false;
    }
#if defined(_WIN32)
    return _isatty(_fileno(stdout)) != 0;
#elif defined(__unix__) || defined(__APPLE__)
    return isatty(STDOUT_FILENO) != 0;
#else
    return false;
#endif
}

static int dw_strcasecmp_ascii(const char *a, const char *b) {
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

static bool dw_parse_u32_strict(const char *s, uint32_t *out_val) {
    if (s == NULL || out_val == NULL || s[0] == '\0') {
        return false;
    }
    if (s[0] == '-' || s[0] == '+' || isspace((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0' || v > (unsigned long long)UINT32_MAX) {
        return false;
    }
    *out_val = (uint32_t)v;
    return true;
}

static bool dw_parse_u64_strict(const char *s, uint64_t *out_val) {
    if (s == NULL || out_val == NULL || s[0] == '\0') {
        return false;
    }
    if (s[0] == '-' || s[0] == '+' || isspace((unsigned char)s[0])) {
        return false;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0') {
        return false;
    }
    *out_val = (uint64_t)v;
    return true;
}

static bool dw_parse_age_window_arg(const char *s, DwAgeWindow *out_window) {
    if (s == NULL || out_window == NULL) {
        return false;
    }
    if (dw_strcasecmp_ascii(s, "all") == 0) {
        *out_window = DW_AGE_ALL;
        return true;
    }
    if (dw_strcasecmp_ascii(s, "24h") == 0 || dw_strcasecmp_ascii(s, "1d") == 0) {
        *out_window = DW_AGE_24H;
        return true;
    }
    if (dw_strcasecmp_ascii(s, "7d") == 0 || dw_strcasecmp_ascii(s, "1w") == 0) {
        *out_window = DW_AGE_7D;
        return true;
    }
    if (dw_strcasecmp_ascii(s, "30d") == 0 || dw_strcasecmp_ascii(s, "1m") == 0) {
        *out_window = DW_AGE_30D;
        return true;
    }
    if (dw_strcasecmp_ascii(s, "90d") == 0 || dw_strcasecmp_ascii(s, "3m") == 0) {
        *out_window = DW_AGE_90D;
        return true;
    }
    return false;
}

static const char *dw_worktree_status_label(DwWorktreeStatus status) {
    switch (status) {
        case DW_WT_KEEP_ACTIVE:
            return "Keep Active";
        case DW_WT_SAFE_REMOVE:
            return "Safe Remove";
        case DW_WT_NEEDS_DECISION:
            return "Needs Decision";
    }
    return "Unknown";
}

static const char *dw_worktree_status_json(DwWorktreeStatus status) {
    switch (status) {
        case DW_WT_KEEP_ACTIVE:
            return "keep_active";
        case DW_WT_SAFE_REMOVE:
            return "safe_remove";
        case DW_WT_NEEDS_DECISION:
            return "needs_decision";
    }
    return "unknown";
}

static uint64_t dw_abs_i64_to_u64(int64_t val) {
    if (val >= 0) {
        return (uint64_t)val;
    }
    return (uint64_t)(-(val + 1)) + 1u;
}

static void dw_sanitize_display_in_place(char *s) {
    if (s == NULL) {
        return;
    }
    for (size_t i = 0u; s[i] != '\0'; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu) {
            s[i] = '?';
        }
    }
}

static void dw_truncate_middle(const char *src, char *dst, size_t dst_cap, size_t max_chars) {
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t limit = max_chars;
    if (limit >= dst_cap) {
        limit = dst_cap - 1u;
    }
    size_t len = strlen(src);
    if (len <= limit) {
        memcpy(dst, src, len + 1u);
        dw_sanitize_display_in_place(dst);
        return;
    }
    if (limit <= 5u) {
        memcpy(dst, src, limit);
        dst[limit] = '\0';
        dw_sanitize_display_in_place(dst);
        return;
    }
    size_t keep = limit - 3u;
    size_t head_len = keep / 3u;
    if (head_len < 4u && keep > 8u) {
        head_len = 4u;
    }
    size_t tail_len = keep - head_len;
    memcpy(dst, src, head_len);
    dst[head_len] = '.';
    dst[head_len + 1u] = '.';
    dst[head_len + 2u] = '.';
    memcpy(dst + head_len + 3u, src + (len - tail_len), tail_len);
    dst[head_len + 3u + tail_len] = '\0';
    dw_sanitize_display_in_place(dst);
}

static void dw_truncate_right(const char *src, char *dst, size_t dst_cap, size_t max_chars) {
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t limit = max_chars;
    if (limit >= dst_cap) {
        limit = dst_cap - 1u;
    }
    size_t len = strlen(src);
    if (len <= limit) {
        memcpy(dst, src, len + 1u);
        dw_sanitize_display_in_place(dst);
        return;
    }
    if (limit <= 3u) {
        memcpy(dst, src, limit);
        dst[limit] = '\0';
        dw_sanitize_display_in_place(dst);
        return;
    }
    size_t keep = limit - 3u;
    memcpy(dst, src, keep);
    dst[keep] = '.';
    dst[keep + 1u] = '.';
    dst[keep + 2u] = '.';
    dst[keep + 3u] = '\0';
    dw_sanitize_display_in_place(dst);
}

static void dw_build_node_path_safe(const DwTree *tree,
                                    DwNodeId node_id,
                                    char *out_buf,
                                    size_t out_cap) {
    if (out_buf == NULL || out_cap == 0u) {
        return;
    }
    out_buf[0] = '\0';
    if (tree == NULL || node_id >= tree->count) {
        return;
    }
    if (dw_tree_build_path(tree, node_id, out_buf, out_cap, NULL) == DW_OK) {
        return;
    }
    const char *fallback = dw_tree_node_name(tree, node_id);
    if (fallback != NULL) {
        (void)snprintf(out_buf, out_cap, "%s", fallback);
    }
}

static DwError dw_open_output_file(const char *out_path, FILE **out_fp, bool *out_should_close) {
    if (out_fp == NULL || out_should_close == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    if (out_path == NULL || strcmp(out_path, "-") == 0) {
        *out_fp = stdout;
        *out_should_close = false;
        return DW_OK;
    }
    FILE *fp = fopen(out_path, "wb");
    if (fp == NULL) {
        if (errno == EACCES || errno == EPERM) {
            return DW_ERR_PERM;
        }
        if (errno == ENOENT) {
            return DW_ERR_NOT_FOUND;
        }
        return DW_ERR_IO;
    }
    *out_fp = fp;
    *out_should_close = true;
    return DW_OK;
}

/* ============================================================================
 * Buffered RFC 8259 JSON Writer
 * ============================================================================ */

typedef struct DwJsonWriter {
    FILE *fp;
    char *buf;
    size_t len;
    size_t cap;
    DwError err;
} DwJsonWriter;

static DwError dw_jw_init(DwJsonWriter *jw, FILE *fp) {
    if (jw == NULL || fp == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    memset(jw, 0, sizeof(*jw));
    jw->buf = (char *)malloc(DW_JSON_BUF_CAP);
    if (jw->buf == NULL) {
        return DW_ERR_OOM;
    }
    jw->fp = fp;
    jw->cap = DW_JSON_BUF_CAP;
    jw->len = 0u;
    jw->err = DW_OK;
    return DW_OK;
}

static void dw_jw_flush(DwJsonWriter *jw) {
    if (jw == NULL || jw->err != DW_OK || jw->len == 0u) {
        return;
    }
    size_t written = fwrite(jw->buf, 1u, jw->len, jw->fp);
    if (written != jw->len) {
        jw->err = DW_ERR_IO;
    }
    jw->len = 0u;
}

static DwError dw_jw_finish(DwJsonWriter *jw) {
    if (jw == NULL) {
        return DW_ERR_INVALID_ARG;
    }
    dw_jw_flush(jw);
    if (jw->err == DW_OK && fflush(jw->fp) != 0) {
        jw->err = DW_ERR_IO;
    }
    DwError res = jw->err;
    free(jw->buf);
    jw->buf = NULL;
    jw->cap = 0u;
    jw->len = 0u;
    return res;
}

static void dw_jw_write_bytes(DwJsonWriter *jw, const char *data, size_t n) {
    if (jw->err != DW_OK || n == 0u) {
        return;
    }
    if (n > jw->cap - jw->len) {
        dw_jw_flush(jw);
        if (jw->err != DW_OK) {
            return;
        }
        if (n >= jw->cap) {
            if (fwrite(data, 1u, n, jw->fp) != n) {
                jw->err = DW_ERR_IO;
            }
            return;
        }
    }
    memcpy(jw->buf + jw->len, data, n);
    jw->len += n;
}

static void dw_jw_write_char(DwJsonWriter *jw, char c) {
    if (jw->err != DW_OK) {
        return;
    }
    if (jw->len >= jw->cap) {
        dw_jw_flush(jw);
        if (jw->err != DW_OK) {
            return;
        }
    }
    jw->buf[jw->len++] = c;
}

static void dw_jw_write_raw(DwJsonWriter *jw, const char *s) {
    if (s == NULL) {
        return;
    }
    dw_jw_write_bytes(jw, s, strlen(s));
}

static void dw_jw_write_u64(DwJsonWriter *jw, uint64_t val) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%" PRIu64, val);
    if (n > 0 && (size_t)n < sizeof(tmp)) {
        dw_jw_write_bytes(jw, tmp, (size_t)n);
    }
}

static void dw_jw_write_i64(DwJsonWriter *jw, int64_t val) {
    char tmp[32];
    int n = snprintf(tmp, sizeof(tmp), "%" PRId64, val);
    if (n > 0 && (size_t)n < sizeof(tmp)) {
        dw_jw_write_bytes(jw, tmp, (size_t)n);
    }
}

static void dw_jw_write_bool(DwJsonWriter *jw, bool val) {
    if (val) {
        dw_jw_write_bytes(jw, "true", 4u);
    } else {
        dw_jw_write_bytes(jw, "false", 5u);
    }
}

static void dw_jw_write_str_len(DwJsonWriter *jw, const char *s, size_t len) {
    static const char hex_digits[] = "0123456789abcdef";
    dw_jw_write_char(jw, '"');
    if (s != NULL && len > 0u) {
        size_t chunk_start = 0u;
        for (size_t i = 0u; i < len; i++) {
            unsigned char c = (unsigned char)s[i];
            if (c == '"' || c == '\\' || c < 0x20u) {
                if (i > chunk_start) {
                    dw_jw_write_bytes(jw, s + chunk_start, i - chunk_start);
                }
                switch (c) {
                    case '"':
                        dw_jw_write_bytes(jw, "\\\"", 2u);
                        break;
                    case '\\':
                        dw_jw_write_bytes(jw, "\\\\", 2u);
                        break;
                    case '\b':
                        dw_jw_write_bytes(jw, "\\b", 2u);
                        break;
                    case '\f':
                        dw_jw_write_bytes(jw, "\\f", 2u);
                        break;
                    case '\n':
                        dw_jw_write_bytes(jw, "\\n", 2u);
                        break;
                    case '\r':
                        dw_jw_write_bytes(jw, "\\r", 2u);
                        break;
                    case '\t':
                        dw_jw_write_bytes(jw, "\\t", 2u);
                        break;
                    default: {
                        char esc[6];
                        esc[0] = '\\';
                        esc[1] = 'u';
                        esc[2] = '0';
                        esc[3] = '0';
                        esc[4] = hex_digits[(c >> 4u) & 0x0Fu];
                        esc[5] = hex_digits[c & 0x0Fu];
                        dw_jw_write_bytes(jw, esc, 6u);
                        break;
                    }
                }
                chunk_start = i + 1u;
            }
        }
        if (len > chunk_start) {
            dw_jw_write_bytes(jw, s + chunk_start, len - chunk_start);
        }
    }
    dw_jw_write_char(jw, '"');
}

static void dw_jw_write_str(DwJsonWriter *jw, const char *s) {
    if (s == NULL) {
        dw_jw_write_bytes(jw, "\"\"", 2u);
        return;
    }
    dw_jw_write_str_len(jw, s, strlen(s));
}

/* ============================================================================
 * 1. ncdu 1.x/2.x Compatible JSON Export (Iterative Traversal)
 * ============================================================================ */

static void dw_ncdu_write_entry_object(DwJsonWriter *jw,
                                       const DwTree *tree,
                                       DwNodeId node_id,
                                       bool is_root) {
    const char *name = NULL;
    size_t name_len = 0u;
    if (is_root && tree->root_path[0] != '\0') {
        name = tree->root_path;
        name_len = strlen(name);
    } else {
        name = dw_tree_node_name(tree, node_id);
        name_len = strlen(name);
    }

    uint32_t flags = dw_tree_flags(tree, node_id);
    uint64_t asize = dw_tree_own_logical(tree, node_id);
    /* ncdu adds up folders itself, so a folder has no size of its own here */
    uint64_t dsize = ((flags & DW_FLAG_DIR) == 0u) ? dw_tree_subtree_alloc(tree, node_id) : 0u;
    int64_t mtime = dw_tree_mtime(tree, node_id);

    dw_jw_write_raw(jw, "{\"name\":");
    dw_jw_write_str_len(jw, name, name_len);

    if (asize > 0u || (flags & DW_FLAG_DIR) == 0u) {
        dw_jw_write_raw(jw, ",\"asize\":");
        dw_jw_write_u64(jw, asize);
    }
    if (dsize > 0u || (flags & DW_FLAG_DIR) == 0u) {
        dw_jw_write_raw(jw, ",\"dsize\":");
        dw_jw_write_u64(jw, dsize);
    }
    if (mtime > 0) {
        dw_jw_write_raw(jw, ",\"mtime\":");
        dw_jw_write_i64(jw, mtime);
    }
    if ((flags & DW_FLAG_SYMLINK) != 0u) {
        dw_jw_write_raw(jw, ",\"notreg\":true");
    }
    if ((flags & DW_FLAG_HARDLINK_DUP) != 0u) {
        dw_jw_write_raw(jw, ",\"hlnkc\":true");
    }
    if ((flags & DW_FLAG_EPERM_SKIPPED) != 0u) {
        dw_jw_write_raw(jw, ",\"read_error\":true");
    }
    if ((flags & (DW_FLAG_MOUNTPOINT | DW_FLAG_FIRMLINK)) != 0u &&
        dw_tree_first_child(tree, node_id) == DW_NODE_NONE) {
        dw_jw_write_raw(jw, ",\"excluded\":\"otherfs\"");
    }

    dw_jw_write_char(jw, '}');
}

typedef struct DwNcduExportFrame {
    DwNodeId next_child;
} DwNcduExportFrame;

DwError dw_export_ncdu_json(const DwTree *tree, const char *out_path) {
    if (tree == NULL || tree->count == 0u) {
        return DW_ERR_INVALID_ARG;
    }

    FILE *fp = NULL;
    bool should_close = false;
    DwError err = dw_open_output_file(out_path, &fp, &should_close);
    if (err != DW_OK) {
        return err;
    }

    DwJsonWriter jw;
    err = dw_jw_init(&jw, fp);
    if (err != DW_OK) {
        if (should_close) {
            (void)fclose(fp);
        }
        return err;
    }

    DwNcduExportFrame *stack = NULL;
    size_t stack_len = 0u;
    size_t stack_cap = 256u;
    stack = (DwNcduExportFrame *)malloc(stack_cap * sizeof(*stack));
    if (stack == NULL) {
        (void)dw_jw_finish(&jw);
        if (should_close) {
            (void)fclose(fp);
        }
        return DW_ERR_OOM;
    }

    int64_t ts = tree->scan_epoch > 0 ? tree->scan_epoch : (int64_t)time(NULL);
    dw_jw_write_raw(&jw, "[1,0,{\"progname\":\"diskwhere\",\"progver\":");
    dw_jw_write_str(&jw, DISKWHERE_VERSION_STRING);
    dw_jw_write_raw(&jw, ",\"timestamp\":");
    dw_jw_write_i64(&jw, ts);
    dw_jw_write_raw(&jw, "},\n");

    bool root_is_dir = ((dw_tree_flags(tree, 0) & DW_FLAG_DIR) != 0u) ||
                       (dw_tree_first_child(tree, 0) != DW_NODE_NONE);

    if (!root_is_dir) {
        dw_ncdu_write_entry_object(&jw, tree, 0u, true);
    } else {
        dw_jw_write_char(&jw, '[');
        dw_ncdu_write_entry_object(&jw, tree, 0u, true);
        stack[stack_len++].next_child = dw_tree_first_child(tree, 0);

        uint32_t emitted_nodes = 1u;
        while (stack_len > 0u && jw.err == DW_OK) {
            DwNcduExportFrame *frame = &stack[stack_len - 1u];
            DwNodeId child = frame->next_child;

            while (child != DW_NODE_NONE) {
                if (child >= tree->count) {
                    err = DW_ERR_INVALID_ARG;
                    break;
                }
                if ((dw_tree_flags(tree, child) & DW_FLAG_DELETED) == 0u) {
                    break;
                }
                child = dw_tree_next_sibling(tree, child);
            }

            if (err != DW_OK) {
                break;
            }

            if (child == DW_NODE_NONE) {
                dw_jw_write_char(&jw, ']');
                stack_len--;
                continue;
            }

            frame->next_child = dw_tree_next_sibling(tree, child);
            emitted_nodes++;
            if (emitted_nodes > tree->count) {
                /* Cycle guard against corrupted tree topology */
                err = DW_ERR_INVALID_ARG;
                break;
            }

            dw_jw_write_raw(&jw, ",\n");

            bool child_is_dir = ((dw_tree_flags(tree, child) & DW_FLAG_DIR) != 0u) ||
                                (dw_tree_first_child(tree, child) != DW_NODE_NONE);
            if (child_is_dir) {
                if (stack_len >= DW_EXPORT_MAX_DEPTH) {
                    err = DW_ERR_FULL;
                    break;
                }
                if (stack_len >= stack_cap) {
                    size_t new_cap = stack_cap * 2u;
                    if (new_cap > DW_EXPORT_MAX_DEPTH) {
                        new_cap = DW_EXPORT_MAX_DEPTH;
                    }
                    DwNcduExportFrame *grown =
                        (DwNcduExportFrame *)realloc(stack, new_cap * sizeof(*grown));
                    if (grown == NULL) {
                        err = DW_ERR_OOM;
                        break;
                    }
                    stack = grown;
                    stack_cap = new_cap;
                }
                dw_jw_write_char(&jw, '[');
                dw_ncdu_write_entry_object(&jw, tree, child, false);
                stack[stack_len++].next_child = dw_tree_first_child(tree, child);
            } else {
                dw_ncdu_write_entry_object(&jw, tree, child, false);
            }
        }
    }

    if (err == DW_OK) {
        dw_jw_write_raw(&jw, "]\n");
    }

    free(stack);
    DwError finish_err = dw_jw_finish(&jw);
    if (should_close) {
        if (fclose(fp) != 0 && err == DW_OK) {
            err = DW_ERR_IO;
        }
    }
    return (err != DW_OK) ? err : finish_err;
}

/* ============================================================================
 * 2. ncdu 1.x/2.x JSON Import (Strict Streaming Iterative Parser)
 * ============================================================================ */

typedef struct DwJsonReader {
    FILE *fp;
    unsigned char *buf;
    size_t pos;
    size_t len;
    size_t cap;
    bool eof;
    bool io_error;
} DwJsonReader;

static DwError dw_jr_init(DwJsonReader *jr, FILE *fp) {
    memset(jr, 0, sizeof(*jr));
    jr->buf = (unsigned char *)malloc(DW_JSON_BUF_CAP);
    if (jr->buf == NULL) {
        return DW_ERR_OOM;
    }
    jr->fp = fp;
    jr->cap = DW_JSON_BUF_CAP;
    return DW_OK;
}

static void dw_jr_destroy(DwJsonReader *jr) {
    free(jr->buf);
    jr->buf = NULL;
    jr->pos = 0u;
    jr->len = 0u;
    jr->cap = 0u;
}

static bool dw_jr_fill(DwJsonReader *jr) {
    if (jr->eof || jr->io_error) {
        return false;
    }
    size_t n = fread(jr->buf, 1u, jr->cap, jr->fp);
    jr->pos = 0u;
    jr->len = n;
    if (n < jr->cap) {
        if (ferror(jr->fp) != 0) {
            jr->io_error = true;
            jr->len = 0u;
            return false;
        }
        if (feof(jr->fp) != 0 || n == 0u) {
            jr->eof = true;
        }
    }
    return n > 0u;
}

static int dw_jr_peek(DwJsonReader *jr) {
    if (jr->pos >= jr->len) {
        if (!dw_jr_fill(jr)) {
            return -1;
        }
    }
    return (int)jr->buf[jr->pos];
}

static int dw_jr_getc(DwJsonReader *jr) {
    if (jr->pos >= jr->len) {
        if (!dw_jr_fill(jr)) {
            return -1;
        }
    }
    return (int)jr->buf[jr->pos++];
}

static void dw_jr_skip_ws(DwJsonReader *jr) {
    for (;;) {
        int c = dw_jr_peek(jr);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            (void)dw_jr_getc(jr);
        } else {
            break;
        }
    }
}

static int dw_hex_value(int c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static DwError dw_jr_read_hex4(DwJsonReader *jr, uint32_t *out_code) {
    uint32_t val = 0u;
    for (int i = 0; i < 4; i++) {
        int c = dw_jr_getc(jr);
        int hv = dw_hex_value(c);
        if (hv < 0) {
            return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
        }
        val = (val << 4u) | (uint32_t)hv;
    }
    *out_code = val;
    return DW_OK;
}

static void dw_append_utf8_capped(char *out_buf,
                                  size_t out_cap,
                                  size_t *io_len,
                                  uint32_t cp) {
    if (out_buf == NULL || out_cap == 0u || io_len == NULL) {
        return;
    }
    unsigned char encoded[4];
    size_t enc_len = 0u;
    if (cp == 0u) {
        return;
    } else if (cp <= 0x7Fu) {
        encoded[0] = (unsigned char)cp;
        enc_len = 1u;
    } else if (cp <= 0x7FFu) {
        encoded[0] = (unsigned char)(0xC0u | (cp >> 6u));
        encoded[1] = (unsigned char)(0x80u | (cp & 0x3Fu));
        enc_len = 2u;
    } else if (cp <= 0xFFFFu) {
        encoded[0] = (unsigned char)(0xE0u | (cp >> 12u));
        encoded[1] = (unsigned char)(0x80u | ((cp >> 6u) & 0x3Fu));
        encoded[2] = (unsigned char)(0x80u | (cp & 0x3Fu));
        enc_len = 3u;
    } else if (cp <= 0x10FFFFu) {
        encoded[0] = (unsigned char)(0xF0u | (cp >> 18u));
        encoded[1] = (unsigned char)(0x80u | ((cp >> 12u) & 0x3Fu));
        encoded[2] = (unsigned char)(0x80u | ((cp >> 6u) & 0x3Fu));
        encoded[3] = (unsigned char)(0x80u | (cp & 0x3Fu));
        enc_len = 4u;
    } else {
        return;
    }
    if (*io_len + enc_len < out_cap) {
        memcpy(out_buf + *io_len, encoded, enc_len);
        *io_len += enc_len;
    }
}

/*
 * Parse a JSON string token. If out_buf is NULL, validates and skips without
 * storing. If out_buf is non-NULL, decodes UTF-8 up to out_cap - 1 bytes.
 * Sets *out_truncated = true if decoded text exceeded out_cap - 1 bytes.
 */
static DwError dw_jr_parse_string(DwJsonReader *jr,
                                  char *out_buf,
                                  size_t out_cap,
                                  size_t *out_len,
                                  bool *out_truncated) {
    if (out_truncated != NULL) {
        *out_truncated = false;
    }
    dw_jr_skip_ws(jr);
    if (dw_jr_getc(jr) != '"') {
        return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
    }

    size_t written = 0u;
    for (;;) {
        int c = dw_jr_getc(jr);
        if (c < 0) {
            return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
        }
        if (c == '"') {
            break;
        }
        if (c < 0x20) {
            /* RFC 8259 forbids unescaped control characters inside strings. */
            return DW_ERR_PARSE;
        }
        if (c != '\\') {
            if (out_buf != NULL && out_cap > 0u) {
                if (written + 1u < out_cap) {
                    out_buf[written++] = (char)c;
                } else if (out_truncated != NULL) {
                    *out_truncated = true;
                }
            }
            continue;
        }

        int esc = dw_jr_getc(jr);
        if (esc < 0) {
            return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
        }
        char decoded = '\0';
        bool is_simple = true;
        switch (esc) {
            case '"':  decoded = '"';  break;
            case '\\': decoded = '\\'; break;
            case '/':  decoded = '/';  break;
            case 'b':  decoded = '\b'; break;
            case 'f':  decoded = '\f'; break;
            case 'n':  decoded = '\n'; break;
            case 'r':  decoded = '\r'; break;
            case 't':  decoded = '\t'; break;
            case 'u':  is_simple = false; break;
            default:   return DW_ERR_PARSE;
        }
        if (is_simple) {
            if (out_buf != NULL && out_cap > 0u) {
                if (written + 1u < out_cap) {
                    out_buf[written++] = decoded;
                } else if (out_truncated != NULL) {
                    *out_truncated = true;
                }
            }
        } else {
            uint32_t u1 = 0u;
            DwError err = dw_jr_read_hex4(jr, &u1);
            if (err != DW_OK) {
                return err;
            }
            if (u1 == 0u) {
                return DW_ERR_PARSE;
            }
            uint32_t cp = u1;
            if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                /* High surrogate: require low surrogate pair if present. */
                if (dw_jr_peek(jr) == '\\') {
                    (void)dw_jr_getc(jr);
                    if (dw_jr_getc(jr) != 'u') {
                        return DW_ERR_PARSE;
                    }
                    uint32_t u2 = 0u;
                    err = dw_jr_read_hex4(jr, &u2);
                    if (err != DW_OK) {
                        return err;
                    }
                    if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                        cp = 0x10000u + (((u1 - 0xD800u) << 10u) | (u2 - 0xDC00u));
                    } else {
                        cp = 0xFFFDu;
                    }
                } else {
                    cp = 0xFFFDu;
                }
            } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                cp = 0xFFFDu;
            }

            if (out_buf != NULL && out_cap > 0u) {
                size_t before = written;
                dw_append_utf8_capped(out_buf, out_cap, &written, cp);
                if (cp != 0u && written == before && out_truncated != NULL) {
                    *out_truncated = true;
                }
            }
        }
    }

    if (out_buf != NULL && out_cap > 0u) {
        out_buf[written] = '\0';
    }
    if (out_len != NULL) {
        *out_len = written;
    }
    return DW_OK;
}

static DwError dw_jr_expect_literal(DwJsonReader *jr, const char *lit) {
    for (size_t i = 0u; lit[i] != '\0'; i++) {
        int c = dw_jr_getc(jr);
        if (c != (int)(unsigned char)lit[i]) {
            return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
        }
    }
    return DW_OK;
}

typedef struct DwJsonNumber {
    bool is_negative;
    bool is_float;
    uint64_t uval;
    int64_t ival;
    bool uval_overflow;
    bool ival_overflow;
} DwJsonNumber;

static DwError dw_jr_parse_number(DwJsonReader *jr, DwJsonNumber *out_num) {
    DwJsonNumber num;
    memset(&num, 0, sizeof(num));

    dw_jr_skip_ws(jr);
    int c = dw_jr_peek(jr);
    if (c < 0) {
        return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
    }
    if (c == '-') {
        num.is_negative = true;
        (void)dw_jr_getc(jr);
        c = dw_jr_peek(jr);
    }

    if (c == '0') {
        (void)dw_jr_getc(jr);
        int next = dw_jr_peek(jr);
        if (next >= '0' && next <= '9') {
            /* Leading zeros forbidden by RFC 8259 */
            return DW_ERR_PARSE;
        }
    } else if (c >= '1' && c <= '9') {
        while (c >= '0' && c <= '9') {
            uint64_t digit = (uint64_t)(c - '0');
            if (!num.uval_overflow) {
                if (num.uval > (UINT64_MAX - digit) / 10u) {
                    num.uval_overflow = true;
                } else {
                    num.uval = num.uval * 10u + digit;
                }
            }
            (void)dw_jr_getc(jr);
            c = dw_jr_peek(jr);
        }
    } else {
        return DW_ERR_PARSE;
    }

    c = dw_jr_peek(jr);
    if (c == '.') {
        num.is_float = true;
        (void)dw_jr_getc(jr);
        c = dw_jr_peek(jr);
        if (c < '0' || c > '9') {
            return DW_ERR_PARSE;
        }
        while (c >= '0' && c <= '9') {
            (void)dw_jr_getc(jr);
            c = dw_jr_peek(jr);
        }
    }

    c = dw_jr_peek(jr);
    if (c == 'e' || c == 'E') {
        num.is_float = true;
        (void)dw_jr_getc(jr);
        c = dw_jr_peek(jr);
        if (c == '+' || c == '-') {
            (void)dw_jr_getc(jr);
            c = dw_jr_peek(jr);
        }
        if (c < '0' || c > '9') {
            return DW_ERR_PARSE;
        }
        while (c >= '0' && c <= '9') {
            (void)dw_jr_getc(jr);
            c = dw_jr_peek(jr);
        }
    }

    if (num.uval_overflow) {
        num.ival_overflow = true;
    } else if (num.is_negative) {
        uint64_t max_neg = (uint64_t)INT64_MAX + 1u;
        if (num.uval > max_neg) {
            num.ival_overflow = true;
        } else if (num.uval == max_neg) {
            num.ival = INT64_MIN;
        } else {
            num.ival = -(int64_t)num.uval;
        }
    } else {
        if (num.uval > (uint64_t)INT64_MAX) {
            num.ival_overflow = true;
        } else {
            num.ival = (int64_t)num.uval;
        }
    }

    if (out_num != NULL) {
        *out_num = num;
    }
    return DW_OK;
}

static DwError dw_jr_parse_bool(DwJsonReader *jr, bool *out_val) {
    dw_jr_skip_ws(jr);
    int c = dw_jr_peek(jr);
    if (c == 't') {
        DwError err = dw_jr_expect_literal(jr, "true");
        if (err == DW_OK && out_val != NULL) {
            *out_val = true;
        }
        return err;
    }
    if (c == 'f') {
        DwError err = dw_jr_expect_literal(jr, "false");
        if (err == DW_OK && out_val != NULL) {
            *out_val = false;
        }
        return err;
    }
    return DW_ERR_PARSE;
}

/* Iterative JSON value skipper with strict nesting depth cap. */
static DwError dw_jr_skip_value(DwJsonReader *jr) {
    typedef struct SkipFrame {
        bool is_object;
        bool need_comma;
    } SkipFrame;

    SkipFrame frames[DW_JSON_SKIP_MAX_DEP];
    size_t depth = 0u;
    bool parse_value = true;

    for (;;) {
        if (parse_value) {
            dw_jr_skip_ws(jr);
            int c = dw_jr_peek(jr);
            if (c < 0) {
                return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
            }
            if (c == '"') {
                DwError err = dw_jr_parse_string(jr, NULL, 0u, NULL, NULL);
                if (err != DW_OK) {
                    return err;
                }
                parse_value = false;
            } else if (c == '{' || c == '[') {
                if (depth >= DW_JSON_SKIP_MAX_DEP) {
                    return DW_ERR_PARSE;
                }
                (void)dw_jr_getc(jr);
                frames[depth].is_object = (c == '{');
                frames[depth].need_comma = false;
                depth++;
                parse_value = false;
            } else if (c == 't') {
                DwError err = dw_jr_expect_literal(jr, "true");
                if (err != DW_OK) {
                    return err;
                }
                parse_value = false;
            } else if (c == 'f') {
                DwError err = dw_jr_expect_literal(jr, "false");
                if (err != DW_OK) {
                    return err;
                }
                parse_value = false;
            } else if (c == 'n') {
                DwError err = dw_jr_expect_literal(jr, "null");
                if (err != DW_OK) {
                    return err;
                }
                parse_value = false;
            } else if (c == '-' || (c >= '0' && c <= '9')) {
                DwError err = dw_jr_parse_number(jr, NULL);
                if (err != DW_OK) {
                    return err;
                }
                parse_value = false;
            } else {
                return DW_ERR_PARSE;
            }
        } else {
            if (depth == 0u) {
                return DW_OK;
            }
            SkipFrame *top = &frames[depth - 1u];
            dw_jr_skip_ws(jr);
            int c = dw_jr_peek(jr);
            if (c < 0) {
                return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
            }
            if (top->is_object) {
                if (c == '}') {
                    (void)dw_jr_getc(jr);
                    depth--;
                    continue;
                }
                if (top->need_comma) {
                    if (c != ',') {
                        return DW_ERR_PARSE;
                    }
                    (void)dw_jr_getc(jr);
                    dw_jr_skip_ws(jr);
                }
                DwError err = dw_jr_parse_string(jr, NULL, 0u, NULL, NULL);
                if (err != DW_OK) {
                    return err;
                }
                dw_jr_skip_ws(jr);
                if (dw_jr_getc(jr) != ':') {
                    return DW_ERR_PARSE;
                }
                top->need_comma = true;
                parse_value = true;
            } else {
                if (c == ']') {
                    (void)dw_jr_getc(jr);
                    depth--;
                    continue;
                }
                if (top->need_comma) {
                    if (c != ',') {
                        return DW_ERR_PARSE;
                    }
                    (void)dw_jr_getc(jr);
                }
                top->need_comma = true;
                parse_value = true;
            }
        }
    }
}

typedef struct DwNcduEntry {
    char name[DW_PATH_MAX];
    size_t name_len;
    bool has_name;
    uint64_t asize;
    uint64_t dsize;
    int64_t mtime;
    uint64_t ino;
    uint64_t dev;
    bool has_ino;
    bool has_dev;
    bool hlnkc;
    bool notreg;
    bool read_error;
    bool excluded_otherfs;
    bool excluded_firmlink;
} DwNcduEntry;

static DwError dw_jr_parse_ncdu_entry(DwJsonReader *jr, DwNcduEntry *out_entry, bool root) {
    memset(out_entry, 0, sizeof(*out_entry));
    dw_jr_skip_ws(jr);
    if (dw_jr_getc(jr) != '{') {
        return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
    }

    bool first = true;
    for (;;) {
        dw_jr_skip_ws(jr);
        int c = dw_jr_peek(jr);
        if (c < 0) {
            return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
        }
        if (c == '}') {
            (void)dw_jr_getc(jr);
            break;
        }
        if (!first) {
            if (c != ',') {
                return DW_ERR_PARSE;
            }
            (void)dw_jr_getc(jr);
            dw_jr_skip_ws(jr);
        }
        first = false;

        char key[64];
        bool key_trunc = false;
        DwError err = dw_jr_parse_string(jr, key, sizeof(key), NULL, &key_trunc);
        if (err != DW_OK) {
            return err;
        }
        dw_jr_skip_ws(jr);
        if (dw_jr_getc(jr) != ':') {
            return DW_ERR_PARSE;
        }

        if (!key_trunc && strcmp(key, "name") == 0) {
            bool truncated = false;
            if (out_entry->has_name) {
                return DW_ERR_PARSE;
            }
            err = dw_jr_parse_string(jr, out_entry->name,
                                     root ? sizeof(out_entry->name) : DW_NAME_MAX,
                                     &out_entry->name_len, &truncated);
            if (err != DW_OK) {
                return err;
            }
            /* Only the root may be a path. All descendants are single components. */
            const char *name = out_entry->name;
            if (truncated || out_entry->name_len > UINT16_MAX || !*name ||
                strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                (!root && strchr(name, '/') != NULL)) {
                return DW_ERR_PARSE;
            }
#if defined(_WIN32)
            if (!root && (strchr(name, '\\') != NULL || strchr(name, ':') != NULL)) {
                return DW_ERR_PARSE;
            }
#endif
            out_entry->has_name = true;
        } else if (!key_trunc && strcmp(key, "asize") == 0) {
            DwJsonNumber num;
            err = dw_jr_parse_number(jr, &num);
            if (err != DW_OK || num.is_float || num.is_negative || num.uval_overflow) {
                return (err != DW_OK) ? err : DW_ERR_PARSE;
            }
            out_entry->asize = num.uval;
        } else if (!key_trunc && strcmp(key, "dsize") == 0) {
            DwJsonNumber num;
            err = dw_jr_parse_number(jr, &num);
            if (err != DW_OK || num.is_float || num.is_negative || num.uval_overflow) {
                return (err != DW_OK) ? err : DW_ERR_PARSE;
            }
            out_entry->dsize = num.uval;
        } else if (!key_trunc && strcmp(key, "mtime") == 0) {
            DwJsonNumber num;
            err = dw_jr_parse_number(jr, &num);
            if (err != DW_OK || num.is_float || num.ival_overflow) {
                return (err != DW_OK) ? err : DW_ERR_PARSE;
            }
            out_entry->mtime = num.ival;
        } else if (!key_trunc && strcmp(key, "ino") == 0) {
            DwJsonNumber num;
            err = dw_jr_parse_number(jr, &num);
            if (err != DW_OK || num.is_float || num.is_negative || num.uval_overflow) {
                return (err != DW_OK) ? err : DW_ERR_PARSE;
            }
            out_entry->ino = num.uval;
            out_entry->has_ino = true;
        } else if (!key_trunc && strcmp(key, "dev") == 0) {
            DwJsonNumber num;
            err = dw_jr_parse_number(jr, &num);
            if (err != DW_OK || num.is_float || num.is_negative || num.uval_overflow) {
                return (err != DW_OK) ? err : DW_ERR_PARSE;
            }
            out_entry->dev = num.uval;
            out_entry->has_dev = true;
        } else if (!key_trunc && strcmp(key, "hlnkc") == 0) {
            err = dw_jr_parse_bool(jr, &out_entry->hlnkc);
            if (err != DW_OK) {
                return err;
            }
        } else if (!key_trunc && strcmp(key, "notreg") == 0) {
            err = dw_jr_parse_bool(jr, &out_entry->notreg);
            if (err != DW_OK) {
                return err;
            }
        } else if (!key_trunc && strcmp(key, "read_error") == 0) {
            err = dw_jr_parse_bool(jr, &out_entry->read_error);
            if (err != DW_OK) {
                return err;
            }
        } else if (!key_trunc && strcmp(key, "excluded") == 0) {
            char ex_val[32];
            err = dw_jr_parse_string(jr, ex_val, sizeof(ex_val), NULL, NULL);
            if (err != DW_OK) {
                return err;
            }
            if (strcmp(ex_val, "otherfs") == 0) {
                out_entry->excluded_otherfs = true;
            } else if (strcmp(ex_val, "frmlnk") == 0) {
                out_entry->excluded_firmlink = true;
            }
        } else {
            err = dw_jr_skip_value(jr);
            if (err != DW_OK) {
                return err;
            }
        }
    }

    if (!out_entry->has_name || out_entry->name_len == 0u) {
        return DW_ERR_PARSE;
    }
    return DW_OK;
}

static DwError dw_jr_parse_ncdu_metadata(DwJsonReader *jr, int64_t *out_timestamp) {
    *out_timestamp = 0;
    dw_jr_skip_ws(jr);
    if (dw_jr_getc(jr) != '{') {
        return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
    }

    bool first = true;
    for (;;) {
        dw_jr_skip_ws(jr);
        int c = dw_jr_peek(jr);
        if (c < 0) {
            return jr->io_error ? DW_ERR_IO : DW_ERR_PARSE;
        }
        if (c == '}') {
            (void)dw_jr_getc(jr);
            return DW_OK;
        }
        if (!first) {
            if (c != ',') {
                return DW_ERR_PARSE;
            }
            (void)dw_jr_getc(jr);
            dw_jr_skip_ws(jr);
        }
        first = false;

        char key[64];
        bool key_trunc = false;
        DwError err = dw_jr_parse_string(jr, key, sizeof(key), NULL, &key_trunc);
        if (err != DW_OK) {
            return err;
        }
        dw_jr_skip_ws(jr);
        if (dw_jr_getc(jr) != ':') {
            return DW_ERR_PARSE;
        }

        if (!key_trunc && strcmp(key, "timestamp") == 0) {
            DwJsonNumber num;
            err = dw_jr_parse_number(jr, &num);
            if (err != DW_OK || num.is_float || num.ival_overflow) {
                return (err != DW_OK) ? err : DW_ERR_PARSE;
            }
            *out_timestamp = num.ival;
        } else {
            err = dw_jr_skip_value(jr);
            if (err != DW_OK) {
                return err;
            }
        }
    }
}

static uint32_t dw_ncdu_entry_flags(const DwNcduEntry *e, bool is_dir, bool is_root) {
    uint32_t flags = 0u;
    if (is_dir) {
        flags |= DW_FLAG_DIR;
    }
    if (e->notreg && !is_dir) {
        flags |= DW_FLAG_SYMLINK;
    }
    if (e->read_error) {
        flags |= DW_FLAG_EPERM_SKIPPED;
    }
    if (e->excluded_otherfs) {
        flags |= DW_FLAG_MOUNTPOINT;
    }
    if (e->excluded_firmlink) {
        flags |= DW_FLAG_FIRMLINK;
    }
    if (!is_root && e->name[0] == '.' &&
        strcmp(e->name, ".") != 0 && strcmp(e->name, "..") != 0) {
        flags |= DW_FLAG_HIDDEN;
    }
    return flags;
}

typedef struct DwNcduImportFrame {
    DwNodeId dir_id;
    uint64_t dev_id;
} DwNcduImportFrame;

DwError dw_import_ncdu_json(const char *in_path, DwTree *out_tree) {
    if (in_path == NULL || out_tree == NULL) {
        return DW_ERR_INVALID_ARG;
    }

    FILE *fp = NULL;
    bool should_close = false;
    if (strcmp(in_path, "-") == 0) {
        fp = stdin;
    } else {
        fp = fopen(in_path, "rb");
        if (fp == NULL) {
            if (errno == ENOENT) {
                return DW_ERR_NOT_FOUND;
            }
            if (errno == EACCES || errno == EPERM) {
                return DW_ERR_PERM;
            }
            return DW_ERR_IO;
        }
        should_close = true;
    }

    DwJsonReader jr;
    DwError err = dw_jr_init(&jr, fp);
    if (err != DW_OK) {
        if (should_close) {
            (void)fclose(fp);
        }
        return err;
    }

    DwNcduImportFrame *stack = NULL;
    DwDedupTable *hl_dedup = NULL;
    DwNcduEntry *entry = NULL;
    bool we_inited_tree = false;

    stack = (DwNcduImportFrame *)malloc(DW_NCDU_MAX_DEPTH * sizeof(*stack));
    entry = (DwNcduEntry *)malloc(sizeof(*entry));
    hl_dedup = dw_dedup_create(16u, 256u);
    if (stack == NULL || entry == NULL || hl_dedup == NULL) {
        err = DW_ERR_OOM;
        goto cleanup;
    }

    /* Parse top-level header: [ major, minor, metadata, root ] */
    dw_jr_skip_ws(&jr);
    if (dw_jr_getc(&jr) != '[') {
        err = jr.io_error ? DW_ERR_IO : DW_ERR_PARSE;
        goto cleanup;
    }

    DwJsonNumber major_num;
    err = dw_jr_parse_number(&jr, &major_num);
    if (err != DW_OK || major_num.is_negative || major_num.uval_overflow || major_num.is_float || major_num.uval != 1u) {
        err = (err == DW_ERR_IO) ? DW_ERR_IO : DW_ERR_PARSE;
        goto cleanup;
    }

    dw_jr_skip_ws(&jr);
    if (dw_jr_getc(&jr) != ',') {
        err = DW_ERR_PARSE;
        goto cleanup;
    }

    DwJsonNumber minor_num;
    err = dw_jr_parse_number(&jr, &minor_num);
    if (err != DW_OK || minor_num.is_negative || minor_num.uval_overflow || minor_num.is_float) {
        err = (err == DW_ERR_IO) ? DW_ERR_IO : DW_ERR_PARSE;
        goto cleanup;
    }

    dw_jr_skip_ws(&jr);
    if (dw_jr_getc(&jr) != ',') {
        err = DW_ERR_PARSE;
        goto cleanup;
    }

    int64_t meta_timestamp = 0;
    err = dw_jr_parse_ncdu_metadata(&jr, &meta_timestamp);
    if (err != DW_OK) {
        goto cleanup;
    }

    dw_jr_skip_ws(&jr);
    if (dw_jr_getc(&jr) != ',') {
        err = DW_ERR_PARSE;
        goto cleanup;
    }

    dw_jr_skip_ws(&jr);
    int root_tok = dw_jr_peek(&jr);
    bool root_is_dir = false;
    if (root_tok == '[') {
        root_is_dir = true;
        (void)dw_jr_getc(&jr);
    } else if (root_tok == '{') {
        root_is_dir = false;
    } else {
        err = jr.io_error ? DW_ERR_IO : DW_ERR_PARSE;
        goto cleanup;
    }

    err = dw_jr_parse_ncdu_entry(&jr, entry, true);
    if (err != DW_OK) {
        goto cleanup;
    }

    if (out_tree->lock == NULL) {
        err = dw_tree_init(out_tree, entry->name);
        if (err == DW_OK) {
            we_inited_tree = true;
        }
    } else {
        err = dw_tree_reset(out_tree, entry->name);
    }
    if (err != DW_OK) {
        goto cleanup;
    }

    out_tree->is_imported = true;
    out_tree->scan_epoch = (meta_timestamp > 0) ? meta_timestamp : (int64_t)time(NULL);
    DwNodeInput root_input;
    memset(&root_input, 0, sizeof(root_input));
    root_input.flags = dw_ncdu_entry_flags(entry, root_is_dir, true);
    root_input.alloc_size = root_is_dir ? 0u : entry->dsize;
    root_input.logical_size = entry->asize;
    root_input.private_size = root_input.alloc_size;
    root_input.mtime = entry->mtime;
    root_input.file_type = (uint8_t)DW_FTYPE_OTHER;
    err = dw_tree_set_root(out_tree, &root_input);
    if (err != DW_OK) {
        goto cleanup;
    }
    if (entry->read_error) {
        out_tree->volume.eperm_dir_count++;
    }

    if (root_is_dir) {
        size_t depth = 0u;
        stack[depth].dir_id = 0u;
        stack[depth].dev_id = entry->has_dev ? entry->dev : 0u;
        depth++;

        while (depth > 0u) {
            dw_jr_skip_ws(&jr);
            int c = dw_jr_peek(&jr);
            if (c < 0) {
                err = jr.io_error ? DW_ERR_IO : DW_ERR_PARSE;
                goto cleanup;
            }
            if (c == ']') {
                (void)dw_jr_getc(&jr);
                depth--;
                continue;
            }
            if (c != ',') {
                err = DW_ERR_PARSE;
                goto cleanup;
            }
            (void)dw_jr_getc(&jr);
            dw_jr_skip_ws(&jr);

            int next = dw_jr_peek(&jr);
            if (next == '[') {
                if (depth >= DW_NCDU_MAX_DEPTH) {
                    err = DW_ERR_PARSE;
                    goto cleanup;
                }
                (void)dw_jr_getc(&jr);
                err = dw_jr_parse_ncdu_entry(&jr, entry, false);
                if (err != DW_OK) {
                    goto cleanup;
                }

                DwNodeInput input;
                memset(&input, 0, sizeof(input));
                input.name = entry->name;
                input.name_len = (uint16_t)entry->name_len;
                input.flags = dw_ncdu_entry_flags(entry, true, false);
                input.alloc_size = 0u;
                input.logical_size = entry->asize;
                input.private_size = 0u;
                input.birthtime = entry->mtime;
                input.mtime = entry->mtime;
                input.file_type = (uint8_t)DW_FTYPE_AUTO;

                DwNodeId parent_id = stack[depth - 1u].dir_id;
                uint64_t parent_dev = stack[depth - 1u].dev_id;
                DwNodeId child_id = DW_NODE_NONE;
                err = dw_tree_add_node(out_tree, parent_id, &input, &child_id);
                if (err != DW_OK) {
                    goto cleanup;
                }
                if (entry->read_error) {
                    out_tree->volume.eperm_dir_count++;
                }

                stack[depth].dir_id = child_id;
                stack[depth].dev_id = entry->has_dev ? entry->dev : parent_dev;
                depth++;
            } else if (next == '{') {
                err = dw_jr_parse_ncdu_entry(&jr, entry, false);
                if (err != DW_OK) {
                    goto cleanup;
                }

                uint32_t flags = dw_ncdu_entry_flags(entry, false, false);
                uint64_t alloc = entry->dsize;
                uint64_t dev = entry->has_dev ? entry->dev : stack[depth - 1u].dev_id;

                if (entry->has_ino && entry->ino != 0u) {
                    DwError dedup_err = DW_OK;
                    bool is_first = dw_dedup_insert_if_absent(hl_dedup, dev, entry->ino, &dedup_err);
                    if (dedup_err != DW_OK) {
                        err = dedup_err;
                        goto cleanup;
                    }
                    if (!is_first) {
                        flags |= DW_FLAG_HARDLINK_DUP;
                        if (UINT64_MAX - out_tree->volume.hardlink_dedup_saved_bytes < alloc) {
                            err = DW_ERR_PARSE;
                            goto cleanup;
                        }
                        out_tree->volume.hardlink_dedup_saved_bytes += alloc;
                        alloc = 0u;
                    }
                } else if (entry->hlnkc && alloc == 0u) {
                    flags |= DW_FLAG_HARDLINK_DUP;
                }

                DwNodeInput input;
                memset(&input, 0, sizeof(input));
                input.name = entry->name;
                input.name_len = (uint16_t)entry->name_len;
                input.flags = flags;
                input.alloc_size = alloc;
                input.logical_size = entry->asize;
                input.private_size = alloc;
                input.birthtime = entry->mtime;
                input.mtime = entry->mtime;
                input.file_type = (uint8_t)DW_FTYPE_AUTO;

                DwNodeId parent_id = stack[depth - 1u].dir_id;
                DwNodeId child_id = DW_NODE_NONE;
                err = dw_tree_add_node(out_tree, parent_id, &input, &child_id);
                if (err != DW_OK) {
                    goto cleanup;
                }
            } else {
                err = DW_ERR_PARSE;
                goto cleanup;
            }
        }
    }

    dw_jr_skip_ws(&jr);
    if (dw_jr_getc(&jr) != ']') {
        err = DW_ERR_PARSE;
        goto cleanup;
    }

    dw_jr_skip_ws(&jr);
    if (dw_jr_peek(&jr) >= 0) {
        err = DW_ERR_PARSE;
        goto cleanup;
    }
    if (jr.io_error) {
        err = DW_ERR_IO;
        goto cleanup;
    }

    dw_tree_shrink_to_fit(out_tree);
    err = dw_tree_rollup(out_tree);
    if (err == DW_ERR_FULL) {
        err = DW_ERR_PARSE;
    }

cleanup:
    if (err != DW_OK && we_inited_tree) {
        dw_tree_destroy(out_tree);
    }
    dw_dedup_destroy(hl_dedup);
    free(entry);
    free(stack);
    dw_jr_destroy(&jr);
    if (should_close) {
        (void)fclose(fp);
    }
    return err;
}

/* ============================================================================
 * Ranking Helpers Shared By DiskWhere JSON Export And CLI Report
 * ============================================================================ */

typedef struct DwRankedNode {
    DwNodeId id;
    uint64_t primary_u64;
    int64_t secondary_i64;
} DwRankedNode;

static int dw_cmp_ranked_desc(const void *pa, const void *pb) {
    const DwRankedNode *a = (const DwRankedNode *)pa;
    const DwRankedNode *b = (const DwRankedNode *)pb;
    if (a->primary_u64 > b->primary_u64) {
        return -1;
    }
    if (a->primary_u64 < b->primary_u64) {
        return 1;
    }
    if (a->secondary_i64 > b->secondary_i64) {
        return -1;
    }
    if (a->secondary_i64 < b->secondary_i64) {
        return 1;
    }
    if (a->id < b->id) {
        return -1;
    }
    if (a->id > b->id) {
        return 1;
    }
    return 0;
}

/*
 * The best `limit` nodes seen so far, so a ranking never holds more than it prints.
 * items is a heap with the worst kept node on top until dw_top_finish() sorts it.
 */
typedef struct DwTopList {
    DwRankedNode *items;
    uint32_t count;
    uint32_t limit;
} DwTopList;

static DwError dw_top_init(DwTopList *top, uint32_t limit) {
    top->count = 0u;
    top->limit = limit;
    top->items = (DwRankedNode *)malloc((size_t)limit * sizeof(*top->items));
    return (top->items != NULL) ? DW_OK : DW_ERR_OOM;
}

static void dw_top_offer(DwTopList *top, DwNodeId id, uint64_t primary, int64_t secondary) {
    const DwRankedNode node = { id, primary, secondary };
    DwRankedNode *heap = top->items;
    if (top->count < top->limit) {
        uint32_t at = top->count++;
        for (; at > 0u && dw_cmp_ranked_desc(&node, &heap[(at - 1u) / 2u]) > 0; at = (at - 1u) / 2u) {
            heap[at] = heap[(at - 1u) / 2u];
        }
        heap[at] = node;
        return;
    }
    if (dw_cmp_ranked_desc(&node, &heap[0]) >= 0) {
        return;
    }
    uint32_t at = 0u;
    for (uint32_t child = 1u; child < top->count; child = at * 2u + 1u) {
        if (child + 1u < top->count && dw_cmp_ranked_desc(&heap[child + 1u], &heap[child]) > 0) {
            child++;
        }
        if (dw_cmp_ranked_desc(&heap[child], &node) <= 0) {
            break;
        }
        heap[at] = heap[child];
        at = child;
    }
    heap[at] = node;
}

/* Hand the sorted items to the caller, who frees them. */
static void dw_top_finish(DwTopList *top, DwRankedNode **out_items, uint32_t *out_count) {
    qsort(top->items, top->count, sizeof(*top->items), dw_cmp_ranked_desc);
    *out_items = top->items;
    *out_count = top->count;
}

static DwError dw_collect_top_children(const DwTree *tree,
                                       DwNodeId parent_id,
                                       DwRankedNode **out_items,
                                       uint32_t *out_count) {
    *out_items = NULL;
    *out_count = 0u;
    if (tree == NULL || parent_id >= tree->count) {
        return DW_OK;
    }

    uint32_t count = 0u;
    for (DwNodeId c = dw_tree_first_child(tree, parent_id); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        if (c >= tree->count) {
            break;
        }
        if ((dw_tree_flags(tree, c) & DW_FLAG_DELETED) == 0u) {
            count++;
        }
    }
    if (count == 0u) {
        return DW_OK;
    }

    DwRankedNode *items = (DwRankedNode *)malloc((size_t)count * sizeof(*items));
    if (items == NULL) {
        return DW_ERR_OOM;
    }
    uint32_t idx = 0u;
    for (DwNodeId c = dw_tree_first_child(tree, parent_id); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        if (c >= tree->count) {
            break;
        }
        if ((dw_tree_flags(tree, c) & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        items[idx].id = c;
        items[idx].primary_u64 = dw_tree_subtree_alloc(tree, c);
        items[idx].secondary_i64 = dw_tree_acquired_time(tree, c);
        idx++;
    }
    qsort(items, idx, sizeof(*items), dw_cmp_ranked_desc);
    *out_items = items;
    *out_count = idx;
    return DW_OK;
}

static DwError dw_collect_top_dirs(const DwTree *tree,
                                   uint32_t max_items,
                                   DwRankedNode **out_items,
                                   uint32_t *out_count) {
    *out_items = NULL;
    *out_count = 0u;
    if (tree == NULL || tree->count <= 1u || max_items == 0u) {
        return DW_OK;
    }
    DwTopList top;
    DwError err = dw_top_init(&top, max_items);
    if (err != DW_OK) {
        return err;
    }
    for (DwNodeId id = 1u; id < tree->count; id++) {
        const DwDirStats *dir = dw_tree_dir(tree, id);
        if (dir != NULL && dir->alloc > 0u && !dw_tree_is_deleted(tree, id)) {
            dw_top_offer(&top, id, dir->alloc, dw_tree_subtree_growth_delta(tree, id));
        }
    }
    dw_top_finish(&top, out_items, out_count);
    return DW_OK;
}

/* True if one child accounts for at least 90% of a folder's growth. */
static bool dw_growth_is_one_child(const DwTree *tree, DwNodeId dir, int64_t delta) {
    uint64_t most = (dw_abs_i64_to_u64(delta) / 10u) * 9u;
    for (DwNodeId c = dw_tree_first_child(tree, dir); c != DW_NODE_NONE; c = dw_tree_next_sibling(tree, c)) {
        int64_t cd = dw_tree_subtree_growth_delta(tree, c);
        if (((delta > 0 && cd > 0) || (delta < 0 && cd < 0)) && dw_abs_i64_to_u64(cd) >= most) {
            return true;
        }
    }
    return false;
}

static DwError dw_collect_growth_nodes(const DwTree *tree,
                                       uint32_t max_items,
                                       DwRankedNode **out_items,
                                       uint32_t *out_count) {
    *out_items = NULL;
    *out_count = 0u;
    if (tree == NULL || tree->count <= 1u || !tree->has_growth_diff || max_items == 0u) {
        return DW_OK;
    }
    DwTopList top;
    DwError err = dw_top_init(&top, max_items);
    if (err != DW_OK) {
        return err;
    }

    /*
     * Prefer leaf growth sources: files with non-zero growth delta, plus
     * directories whose growth is not trivially dominated (>= 90%) by a single
     * child directory/file (avoids repeating the same +GB up every ancestor).
     * If that leaves nothing, take every node that changed.
     */
    for (int pass = 0; pass < 2 && top.count == 0u; pass++) {
        for (DwNodeId id = 1u; id < tree->count; id++) {
            int64_t delta = dw_tree_subtree_growth_delta(tree, id);
            if (delta != 0 && (pass == 1 || !dw_growth_is_one_child(tree, id, delta))) {
                dw_top_offer(&top, id, dw_abs_i64_to_u64(delta), delta);
            }
        }
    }
    dw_top_finish(&top, out_items, out_count);
    return DW_OK;
}

/* True for a file with physical bytes and a known age, which goes to *out_age. */
static bool dw_dated_file(const DwTree *tree, DwNodeId id, int64_t now_epoch, int64_t *out_age) {
    int64_t acq = dw_tree_acquired_time(tree, id);
    if ((dw_tree_flags(tree, id) & (DW_FLAG_DELETED | DW_FLAG_DIR)) != 0u || acq <= 0 ||
        dw_tree_subtree_alloc(tree, id) == 0u) {
        return false;
    }
    *out_age = (now_epoch > acq) ? (now_epoch - acq) : 0;
    return true;
}

static DwError dw_collect_recent_additions(const DwTree *tree,
                                           uint32_t max_items,
                                           DwAgeWindow *out_used_window,
                                           DwRankedNode **out_items,
                                           uint32_t *out_count) {
    *out_items = NULL;
    *out_count = 0u;
    if (out_used_window != NULL) {
        *out_used_window = DW_AGE_7D;
    }
    if (tree == NULL || tree->count <= 1u || max_items == 0u) {
        return DW_OK;
    }

    int64_t now_epoch = tree->scan_epoch > 0 ? tree->scan_epoch : (int64_t)time(NULL);
    int64_t youngest = INT64_MAX;
    int64_t age = 0;
    for (DwNodeId id = 1u; id < tree->count; id++) {
        if (dw_dated_file(tree, id, now_epoch, &age) && age < youngest) {
            youngest = age;
        }
    }
    if (youngest == INT64_MAX) {
        return DW_OK;
    }

    /* The shortest window that has any file in it */
    static const DwAgeWindow windows[] = { DW_AGE_7D, DW_AGE_30D, DW_AGE_90D };
    DwAgeWindow chosen = DW_AGE_ALL;
    int64_t max_age = INT64_MAX;
    for (size_t w = 0u; w < sizeof(windows) / sizeof(windows[0]); w++) {
        if (youngest <= dw_age_window_seconds(windows[w])) {
            chosen = windows[w];
            max_age = dw_age_window_seconds(chosen);
            break;
        }
    }
    if (out_used_window != NULL) {
        *out_used_window = chosen;
    }

    DwTopList top;
    DwError err = dw_top_init(&top, max_items);
    if (err != DW_OK) {
        return err;
    }
    for (DwNodeId id = 1u; id < tree->count; id++) {
        if (dw_dated_file(tree, id, now_epoch, &age) && age <= max_age) {
            dw_top_offer(&top, id, dw_tree_subtree_alloc(tree, id), dw_tree_acquired_time(tree, id));
        }
    }
    dw_top_finish(&top, out_items, out_count);
    return DW_OK;
}

/* ============================================================================
 * 3. Rich Structured DiskWhere JSON Export
 * ============================================================================ */

static void dw_jw_write_node_summary(DwJsonWriter *jw,
                                     const DwTree *tree,
                                     DwNodeId id,
                                     char *path_buf,
                                     size_t path_cap) {
    dw_build_node_path_safe(tree, id, path_buf, path_cap);
    const char *name = dw_tree_node_name(tree, id);
    uint32_t flags = dw_tree_flags(tree, id);
    DwSafetyTier tier = (DwSafetyTier)dw_tree_safety_tier(tree, id);
    DwCulpritCategory cat = (DwCulpritCategory)dw_tree_culprit_cat(tree, id);

    dw_jw_write_raw(jw, "{\"name\":");
    dw_jw_write_str(jw, name != NULL ? name : "");
    dw_jw_write_raw(jw, ",\"path\":");
    dw_jw_write_str(jw, path_buf);
    dw_jw_write_raw(jw, ",\"is_dir\":");
    dw_jw_write_bool(jw, (flags & DW_FLAG_DIR) != 0u);
    dw_jw_write_raw(jw, ",\"depth\":");
    dw_jw_write_u64(jw, (uint64_t)dw_tree_depth(tree, id));
    dw_jw_write_raw(jw, ",\"alloc_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_alloc(tree, id));
    dw_jw_write_raw(jw, ",\"logical_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_logical(tree, id));
    dw_jw_write_raw(jw, ",\"private_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_private(tree, id));
    dw_jw_write_raw(jw, ",\"recent_24h_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_recent_24h(tree, id));
    dw_jw_write_raw(jw, ",\"recent_7d_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_recent_7d(tree, id));
    dw_jw_write_raw(jw, ",\"recent_30d_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_recent_30d(tree, id));
    dw_jw_write_raw(jw, ",\"recent_90d_bytes\":");
    dw_jw_write_u64(jw, dw_tree_subtree_recent_90d(tree, id));
    dw_jw_write_raw(jw, ",\"acquired_epoch\":");
    dw_jw_write_i64(jw, dw_tree_acquired_time(tree, id));
    dw_jw_write_raw(jw, ",\"weighted_age_seconds\":");
    dw_jw_write_i64(jw, dw_tree_subtree_weighted_age(tree, id));
    dw_jw_write_raw(jw, ",\"growth_delta_bytes\":");
    dw_jw_write_i64(jw, dw_tree_subtree_growth_delta(tree, id));
    dw_jw_write_raw(jw, ",\"file_count\":");
    dw_jw_write_u64(jw, (uint64_t)dw_tree_subtree_file_count(tree, id));
    dw_jw_write_raw(jw, ",\"dir_count\":");
    dw_jw_write_u64(jw, (uint64_t)dw_tree_subtree_dir_count(tree, id));
    dw_jw_write_raw(jw, ",\"safety_tier\":");
    dw_jw_write_str(jw, dw_safety_tier_name(tier));
    dw_jw_write_raw(jw, ",\"category\":");
    dw_jw_write_str(jw, dw_category_name(cat));
    dw_jw_write_raw(jw, ",\"flags\":");
    dw_jw_write_u64(jw, (uint64_t)flags);
    dw_jw_write_char(jw, '}');
}

DwError dw_export_diskwhere_json(const DwTree *tree,
                              const DwCulpritList *culprits,
                              const DwWorktreeList *worktrees,
                              const char *out_path) {
    if (tree == NULL || tree->count == 0u) {
        return DW_ERR_INVALID_ARG;
    }

    FILE *fp = NULL;
    bool should_close = false;
    DwError err = dw_open_output_file(out_path, &fp, &should_close);
    if (err != DW_OK) {
        return err;
    }

    DwJsonWriter jw;
    err = dw_jw_init(&jw, fp);
    if (err != DW_OK) {
        if (should_close) {
            (void)fclose(fp);
        }
        return err;
    }

    DwRankedNode *top_children = NULL;
    uint32_t top_children_count = 0u;
    DwRankedNode *top_dirs = NULL;
    uint32_t top_dirs_count = 0u;
    DwRankedNode *growth_nodes = NULL;
    uint32_t growth_count = 0u;
    DwRankedNode *recent_nodes = NULL;
    uint32_t recent_count = 0u;
    DwAgeWindow recent_window = DW_AGE_7D;
    char *path_buf = (char *)malloc(DW_PATH_MAX);

    if (path_buf == NULL) {
        err = DW_ERR_OOM;
        goto cleanup;
    }

    err = dw_collect_top_children(tree, 0u, &top_children, &top_children_count);
    if (err != DW_OK) {
        goto cleanup;
    }
    err = dw_collect_top_dirs(tree, DW_JSON_TOP_LIMIT, &top_dirs, &top_dirs_count);
    if (err != DW_OK) {
        goto cleanup;
    }
    err = dw_collect_growth_nodes(tree, DW_JSON_TOP_LIMIT, &growth_nodes, &growth_count);
    if (err != DW_OK) {
        goto cleanup;
    }
    err = dw_collect_recent_additions(tree,
                                      DW_JSON_TOP_LIMIT,
                                      &recent_window,
                                      &recent_nodes,
                                      &recent_count);
    if (err != DW_OK) {
        goto cleanup;
    }

    dw_jw_write_raw(&jw, "{\n  \"schema_version\":1,\n  \"progname\":\"diskwhere\",\n  \"progver\":");
    dw_jw_write_str(&jw, DISKWHERE_VERSION_STRING);

    /* Scan stats */
    dw_jw_write_raw(&jw, ",\n  \"scan\":{\n    \"root_path\":");
    dw_jw_write_str(&jw, tree->root_path);
    dw_jw_write_raw(&jw, ",\n    \"scan_epoch\":");
    dw_jw_write_i64(&jw, tree->scan_epoch);
    dw_jw_write_raw(&jw, ",\n    \"total_nodes\":");
    dw_jw_write_u64(&jw, (uint64_t)tree->count);
    dw_jw_write_raw(&jw, ",\n    \"total_files\":");
    dw_jw_write_u64(&jw, (uint64_t)dw_tree_subtree_file_count(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"total_dirs\":");
    dw_jw_write_u64(&jw, (uint64_t)dw_tree_subtree_dir_count(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"alloc_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_alloc(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"logical_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_logical(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"private_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_private(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"recent_24h_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_recent_24h(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"recent_7d_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_recent_7d(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"recent_30d_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_recent_30d(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"recent_90d_bytes\":");
    dw_jw_write_u64(&jw, dw_tree_subtree_recent_90d(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"has_growth_diff\":");
    dw_jw_write_bool(&jw, tree->has_growth_diff);
    dw_jw_write_raw(&jw, ",\n    \"growth_baseline_epoch\":");
    dw_jw_write_i64(&jw, tree->growth_baseline_epoch);
    dw_jw_write_raw(&jw, ",\n    \"growth_delta_bytes\":");
    dw_jw_write_i64(&jw, dw_tree_subtree_growth_delta(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"was_incremental\":");
    dw_jw_write_bool(&jw, tree->last_scan_incremental);
    dw_jw_write_raw(&jw, ",\n    \"cached_dirs_reused\":");
    dw_jw_write_u64(&jw, tree->last_scan_cached_dirs);
    dw_jw_write_raw(&jw, ",\n    \"dirty_dirs_rescanned\":");
    dw_jw_write_u64(&jw, tree->last_scan_dirty_dirs);
    dw_jw_write_raw(&jw, "\n  }");

    /* APFS / Volume summary */
    const DwVolumeStats *vol = &tree->volume;
    dw_jw_write_raw(&jw, ",\n  \"volume\":{\n    \"mount_point\":");
    dw_jw_write_str(&jw, vol->mount_point);
    dw_jw_write_raw(&jw, ",\n    \"fs_type\":");
    dw_jw_write_str(&jw, vol->fs_type);
    dw_jw_write_raw(&jw, ",\n    \"is_apfs\":");
    dw_jw_write_bool(&jw, vol->is_apfs);
    dw_jw_write_raw(&jw, ",\n    \"is_volume_root_scan\":");
    dw_jw_write_bool(&jw, vol->is_volume_root_scan);
    dw_jw_write_raw(&jw, ",\n    \"supports_clone_mapping\":");
    dw_jw_write_bool(&jw, vol->supports_clone_mapping);
    dw_jw_write_raw(&jw, ",\n    \"fda_granted\":");
    dw_jw_write_bool(&jw, vol->fda_granted);
    dw_jw_write_raw(&jw, ",\n    \"total_bytes\":");
    dw_jw_write_u64(&jw, vol->total_bytes);
    dw_jw_write_raw(&jw, ",\n    \"free_bytes\":");
    dw_jw_write_u64(&jw, vol->free_bytes);
    dw_jw_write_raw(&jw, ",\n    \"avail_bytes\":");
    dw_jw_write_u64(&jw, vol->avail_bytes);
    dw_jw_write_raw(&jw, ",\n    \"used_bytes\":");
    dw_jw_write_u64(&jw, vol->used_bytes);
    dw_jw_write_raw(&jw, ",\n    \"scanned_alloc_bytes\":");
    dw_jw_write_u64(&jw, vol->scanned_alloc_bytes);
    dw_jw_write_raw(&jw, ",\n    \"scanned_private_bytes\":");
    dw_jw_write_u64(&jw, vol->scanned_private_bytes);
    dw_jw_write_raw(&jw, ",\n    \"hidden_unaccounted_bytes\":");
    dw_jw_write_u64(&jw, vol->hidden_unaccounted_bytes);
    dw_jw_write_raw(&jw, ",\n    \"clone_dedup_saved_bytes\":");
    dw_jw_write_u64(&jw, vol->clone_dedup_saved_bytes);
    dw_jw_write_raw(&jw, ",\n    \"hardlink_dedup_saved_bytes\":");
    dw_jw_write_u64(&jw, vol->hardlink_dedup_saved_bytes);
    dw_jw_write_raw(&jw, ",\n    \"snapshot_count\":");
    dw_jw_write_u64(&jw, (uint64_t)vol->snapshot_count);
    dw_jw_write_raw(&jw, ",\n    \"eperm_dir_count\":");
    dw_jw_write_u64(&jw, (uint64_t)vol->eperm_dir_count);
    dw_jw_write_raw(&jw, "\n  }");

    /* Top direct entries */
    dw_jw_write_raw(&jw, ",\n  \"top_entries\":[");
    uint32_t entry_limit = top_children_count < DW_JSON_TOP_LIMIT
                               ? top_children_count
                               : DW_JSON_TOP_LIMIT;
    for (uint32_t i = 0u; i < entry_limit; i++) {
        dw_jw_write_raw(&jw, i == 0u ? "\n    " : ",\n    ");
        dw_jw_write_node_summary(&jw, tree, top_children[i].id, path_buf, DW_PATH_MAX);
    }
    dw_jw_write_raw(&jw, entry_limit > 0u ? "\n  ]" : "]");

    /* Top directories across subtree */
    dw_jw_write_raw(&jw, ",\n  \"top_directories\":[");
    for (uint32_t i = 0u; i < top_dirs_count; i++) {
        dw_jw_write_raw(&jw, i == 0u ? "\n    " : ",\n    ");
        dw_jw_write_node_summary(&jw, tree, top_dirs[i].id, path_buf, DW_PATH_MAX);
    }
    dw_jw_write_raw(&jw, top_dirs_count > 0u ? "\n  ]" : "]");

    /* Ranked culprits */
    if (culprits == NULL) {
        dw_jw_write_raw(&jw, ",\n  \"culprits\":null");
    } else {
        dw_jw_write_raw(&jw, ",\n  \"culprits\":{\n    \"count\":");
        dw_jw_write_u64(&jw, (uint64_t)culprits->count);
        dw_jw_write_raw(&jw, ",\n    \"total_safe_bytes\":");
        dw_jw_write_u64(&jw, culprits->total_safe_bytes);
        dw_jw_write_raw(&jw, ",\n    \"total_caution_bytes\":");
        dw_jw_write_u64(&jw, culprits->total_caution_bytes);
        dw_jw_write_raw(&jw, ",\n    \"total_review_bytes\":");
        dw_jw_write_u64(&jw, culprits->total_review_bytes);
        dw_jw_write_raw(&jw, ",\n    \"total_agent_bloat_bytes\":");
        dw_jw_write_u64(&jw, culprits->total_agent_bloat_bytes);
        dw_jw_write_raw(&jw, ",\n    \"total_llm_weights_bytes\":");
        dw_jw_write_u64(&jw, culprits->total_llm_weights_bytes);
        dw_jw_write_raw(&jw, ",\n    \"total_recent_7d_bytes\":");
        dw_jw_write_u64(&jw, culprits->total_recent_7d_bytes);
        dw_jw_write_raw(&jw, ",\n    \"items\":[");
        for (uint32_t i = 0u; i < culprits->count; i++) {
            const DwCulpritItem *it = &culprits->items[i];
            dw_jw_write_raw(&jw, i == 0u ? "\n      {" : ",\n      {");
            dw_jw_write_raw(&jw, "\"display_name\":");
            dw_jw_write_str(&jw, it->display_name);
            dw_jw_write_raw(&jw, ",\"path\":");
            dw_jw_write_str(&jw, it->path);
            dw_jw_write_raw(&jw, ",\"category\":");
            dw_jw_write_str(&jw, dw_category_name(it->category));
            dw_jw_write_raw(&jw, ",\"safety_tier\":");
            dw_jw_write_str(&jw, dw_safety_tier_name(it->safety_tier));
            dw_jw_write_raw(&jw, ",\"safety_tier_level\":");
            dw_jw_write_u64(&jw, (uint64_t)it->safety_tier + 1u);
            dw_jw_write_raw(&jw, ",\"alloc_bytes\":");
            dw_jw_write_u64(&jw, it->alloc_size);
            dw_jw_write_raw(&jw, ",\"private_bytes\":");
            dw_jw_write_u64(&jw, it->private_size);
            dw_jw_write_raw(&jw, ",\"growth_delta_bytes\":");
            dw_jw_write_i64(&jw, it->growth_delta);
            dw_jw_write_raw(&jw, ",\"newest_acquired_age_seconds\":");
            dw_jw_write_i64(&jw, it->newest_acquired_age);
            dw_jw_write_raw(&jw, ",\"reason\":");
            dw_jw_write_str(&jw, it->reason);
            dw_jw_write_raw(&jw, ",\"cli_clean_cmd\":");
            dw_jw_write_str(&jw, it->cli_clean_cmd);
            dw_jw_write_raw(&jw, ",\"owning_process\":");
            dw_jw_write_str(&jw, it->owning_process);
            dw_jw_write_raw(&jw, ",\"is_process_running\":");
            dw_jw_write_bool(&jw, it->is_process_running);
            dw_jw_write_raw(&jw, ",\"is_duplicate_model\":");
            dw_jw_write_bool(&jw, it->is_duplicate_model);
            dw_jw_write_raw(&jw, ",\"rule_id\":");
            dw_jw_write_u64(&jw, (uint64_t)it->rule_id);
            dw_jw_write_char(&jw, '}');
        }
        dw_jw_write_raw(&jw, culprits->count > 0u ? "\n    ]\n  }" : "]\n  }");
    }

    /* Git worktrees */
    if (worktrees == NULL) {
        dw_jw_write_raw(&jw, ",\n  \"worktrees\":null");
    } else {
        dw_jw_write_raw(&jw, ",\n  \"worktrees\":{\n    \"count\":");
        dw_jw_write_u64(&jw, (uint64_t)worktrees->count);
        dw_jw_write_raw(&jw, ",\n    \"total_reclaimable_bytes\":");
        dw_jw_write_u64(&jw, worktrees->total_reclaimable_bytes);
        dw_jw_write_raw(&jw, ",\n    \"items\":[");
        for (uint32_t i = 0u; i < worktrees->count; i++) {
            const DwWorktreeItem *wt = &worktrees->items[i];
            dw_jw_write_raw(&jw, i == 0u ? "\n      {" : ",\n      {");
            dw_jw_write_raw(&jw, "\"repo_root\":");
            dw_jw_write_str(&jw, wt->repo_root);
            dw_jw_write_raw(&jw, ",\"worktree_path\":");
            dw_jw_write_str(&jw, wt->worktree_path);
            dw_jw_write_raw(&jw, ",\"branch\":");
            dw_jw_write_str(&jw, wt->branch);
            dw_jw_write_raw(&jw, ",\"head_sha\":");
            dw_jw_write_str(&jw, wt->head_sha);
            dw_jw_write_raw(&jw, ",\"status\":");
            dw_jw_write_str(&jw, dw_worktree_status_json(wt->status));
            dw_jw_write_raw(&jw, ",\"status_label\":");
            dw_jw_write_str(&jw, dw_worktree_status_label(wt->status));
            dw_jw_write_raw(&jw, ",\"is_main\":");
            dw_jw_write_bool(&jw, wt->is_main);
            dw_jw_write_raw(&jw, ",\"is_locked\":");
            dw_jw_write_bool(&jw, wt->is_locked);
            dw_jw_write_raw(&jw, ",\"is_prunable\":");
            dw_jw_write_bool(&jw, wt->is_prunable);
            dw_jw_write_raw(&jw, ",\"is_orphaned\":");
            dw_jw_write_bool(&jw, wt->is_orphaned);
            dw_jw_write_raw(&jw, ",\"is_dirty\":");
            dw_jw_write_bool(&jw, wt->is_dirty);
            dw_jw_write_raw(&jw, ",\"is_merged\":");
            dw_jw_write_bool(&jw, wt->is_merged);
            dw_jw_write_raw(&jw, ",\"has_ignored_secrets\":");
            dw_jw_write_bool(&jw, wt->has_ignored_secrets);
            dw_jw_write_raw(&jw, ",\"verification_incomplete\":");
            dw_jw_write_bool(&jw, wt->verification_incomplete);
            dw_jw_write_raw(&jw, ",\"has_active_process\":");
            dw_jw_write_bool(&jw, wt->has_active_process);
            dw_jw_write_raw(&jw, ",\"total_bytes\":");
            dw_jw_write_u64(&jw, wt->total_bytes);
            dw_jw_write_raw(&jw, ",\"build_artifacts_bytes\":");
            dw_jw_write_u64(&jw, wt->build_artifacts_bytes);
            dw_jw_write_raw(&jw, ",\"last_modified_epoch\":");
            dw_jw_write_i64(&jw, wt->last_modified_epoch);
            dw_jw_write_raw(&jw, ",\"agent_origin\":");
            dw_jw_write_str(&jw, wt->agent_origin);
            dw_jw_write_raw(&jw, ",\"reason\":");
            dw_jw_write_str(&jw, wt->reason);
            dw_jw_write_char(&jw, '}');
        }
        dw_jw_write_raw(&jw, worktrees->count > 0u ? "\n    ]\n  }" : "]\n  }");
    }

    /* Snapshot growth deltas */
    dw_jw_write_raw(&jw, ",\n  \"growth\":{\n    \"has_snapshot_diff\":");
    dw_jw_write_bool(&jw, tree->has_growth_diff);
    dw_jw_write_raw(&jw, ",\n    \"baseline_epoch\":");
    dw_jw_write_i64(&jw, tree->growth_baseline_epoch);
    dw_jw_write_raw(&jw, ",\n    \"current_epoch\":");
    dw_jw_write_i64(&jw, tree->scan_epoch);
    dw_jw_write_raw(&jw, ",\n    \"net_delta_bytes\":");
    dw_jw_write_i64(&jw, dw_tree_subtree_growth_delta(tree, 0));
    dw_jw_write_raw(&jw, ",\n    \"deltas\":[");
    for (uint32_t i = 0u; i < growth_count; i++) {
        DwNodeId nid = growth_nodes[i].id;
        dw_build_node_path_safe(tree, nid, path_buf, DW_PATH_MAX);
        dw_jw_write_raw(&jw, i == 0u ? "\n      {" : ",\n      {");
        dw_jw_write_raw(&jw, "\"path\":");
        dw_jw_write_str(&jw, path_buf);
        dw_jw_write_raw(&jw, ",\"is_dir\":");
        dw_jw_write_bool(&jw, (dw_tree_flags(tree, nid) & DW_FLAG_DIR) != 0u);
        dw_jw_write_raw(&jw, ",\"growth_delta_bytes\":");
        dw_jw_write_i64(&jw, dw_tree_subtree_growth_delta(tree, nid));
        dw_jw_write_raw(&jw, ",\"alloc_bytes\":");
        dw_jw_write_u64(&jw, dw_tree_subtree_alloc(tree, nid));
        dw_jw_write_raw(&jw, ",\"safety_tier\":");
        dw_jw_write_str(&jw, dw_safety_tier_name((DwSafetyTier)dw_tree_safety_tier(tree, nid)));
        dw_jw_write_raw(&jw, ",\"category\":");
        dw_jw_write_str(&jw, dw_category_name((DwCulpritCategory)dw_tree_culprit_cat(tree, nid)));
        dw_jw_write_char(&jw, '}');
    }
    dw_jw_write_raw(&jw, growth_count > 0u ? "\n    ]" : "]");

    dw_jw_write_raw(&jw, ",\n    \"recent_additions_window\":");
    dw_jw_write_str(&jw, dw_age_window_name(recent_window));
    dw_jw_write_raw(&jw, ",\n    \"recent_additions\":[");
    for (uint32_t i = 0u; i < recent_count; i++) {
        DwNodeId nid = recent_nodes[i].id;
        dw_build_node_path_safe(tree, nid, path_buf, DW_PATH_MAX);
        dw_jw_write_raw(&jw, i == 0u ? "\n      {" : ",\n      {");
        dw_jw_write_raw(&jw, "\"path\":");
        dw_jw_write_str(&jw, path_buf);
        dw_jw_write_raw(&jw, ",\"alloc_bytes\":");
        dw_jw_write_u64(&jw, dw_tree_subtree_alloc(tree, nid));
        dw_jw_write_raw(&jw, ",\"logical_bytes\":");
        dw_jw_write_u64(&jw, dw_tree_own_logical(tree, nid));
        dw_jw_write_raw(&jw, ",\"acquired_epoch\":");
        dw_jw_write_i64(&jw, dw_tree_acquired_time(tree, nid));
        dw_jw_write_raw(&jw, ",\"safety_tier\":");
        dw_jw_write_str(&jw, dw_safety_tier_name((DwSafetyTier)dw_tree_safety_tier(tree, nid)));
        dw_jw_write_raw(&jw, ",\"category\":");
        dw_jw_write_str(&jw, dw_category_name((DwCulpritCategory)dw_tree_culprit_cat(tree, nid)));
        dw_jw_write_char(&jw, '}');
    }
    dw_jw_write_raw(&jw, recent_count > 0u ? "\n    ]\n  }\n}\n" : "]\n  }\n}\n");

cleanup:
    free(path_buf);
    free(recent_nodes);
    free(growth_nodes);
    free(top_dirs);
    free(top_children);
    DwError finish_err = dw_jw_finish(&jw);
    if (should_close) {
        if (fclose(fp) != 0 && err == DW_OK) {
            err = DW_ERR_IO;
        }
    }
    return (err != DW_OK) ? err : finish_err;
}

/* ============================================================================
 * 4. Terminal CLI Report Renderer
 * ============================================================================ */

static const char *dw_ansi_tier(DwSafetyTier tier, bool use_color) {
    if (!use_color) {
        return "";
    }
    switch (tier) {
        case DW_SAFETY_SAFE_REGENERABLE:
            return "\x1b[32m";
        case DW_SAFETY_CAUTION_REDOWNLOAD:
            return "\x1b[33m";
        case DW_SAFETY_REVIEW_STATE:
            return "\x1b[31m";
        case DW_SAFETY_PROTECTED_NOVEL:
        case DW_SAFETY_COUNT:
            return "\x1b[90m";
    }
    return "";
}

static const char *dw_ansi_wt_status(DwWorktreeStatus status, bool use_color) {
    if (!use_color) {
        return "";
    }
    switch (status) {
        case DW_WT_SAFE_REMOVE:
            return "\x1b[32m";
        case DW_WT_NEEDS_DECISION:
            return "\x1b[33m";
        case DW_WT_KEEP_ACTIVE:
            return "\x1b[90m";
    }
    return "";
}

static const char *dw_short_tier_label(DwSafetyTier tier) {
    switch (tier) {
        case DW_SAFETY_SAFE_REGENERABLE:
            return "Safe";
        case DW_SAFETY_CAUTION_REDOWNLOAD:
            return "Caution";
        case DW_SAFETY_REVIEW_STATE:
            return "Review";
        case DW_SAFETY_PROTECTED_NOVEL:
        case DW_SAFETY_COUNT:
            return "Protected";
    }
    return "Protected";
}

static void dw_print_section_header(const char *title, bool use_color) {
    const char *c_hdr = use_color ? "\x1b[1;36m" : "";
    const char *c_dim = use_color ? "\x1b[90m" : "";
    const char *c_rst = use_color ? "\x1b[0m" : "";
    printf("\n%s%s%s\n", c_hdr, title, c_rst);
    printf("%s--------------------------------------------------------------------------------%s\n",
           c_dim,
           c_rst);
}

static uint64_t dw_compute_fallback_safe_bytes(const DwTree *tree) {
    if (tree == NULL || tree->count == 0u) {
        return 0u;
    }
    uint64_t sum = 0u;
    for (DwNodeId id = 1u; id < tree->count; id++) {
        if ((dw_tree_flags(tree, id) & (DW_FLAG_DELETED | DW_FLAG_DIR)) != 0u) {
            continue;
        }
        if ((DwSafetyTier)dw_tree_safety_tier(tree, id) == DW_SAFETY_SAFE_REGENERABLE) {
            sum += dw_tree_subtree_alloc(tree, id);
        }
    }
    return sum;
}

static void dw_print_culprits_table(const DwCulpritList *culprits,
                                    uint32_t top_n,
                                    bool use_color) {
    if (culprits == NULL || culprits->count == 0u) {
        return;
    }
    const char *c_dim = use_color ? "\x1b[90m" : "";
    const char *c_rst = use_color ? "\x1b[0m" : "";
    const char *c_warn = use_color ? "\x1b[33m" : "";

    dw_print_section_header("Top Culprits", use_color);
    printf("%10s  %-9s  %-16s  %-22s  %s\n",
           "Size",
           "Safety",
           "Category",
           "Culprit",
           "Path");

    uint32_t limit = culprits->count < top_n ? culprits->count : top_n;
    for (uint32_t i = 0u; i < limit; i++) {
        const DwCulpritItem *it = &culprits->items[i];
        char sz_buf[32];
        char name_buf[32];
        char cat_buf[24];
        char path_buf[64];
        dw_format_bytes(it->alloc_size, sz_buf, sizeof(sz_buf));
        dw_truncate_right(it->display_name, name_buf, sizeof(name_buf), 22u);
        dw_truncate_right(dw_category_name(it->category), cat_buf, sizeof(cat_buf), 16u);
        dw_truncate_middle(it->path, path_buf, sizeof(path_buf), 42u);

        printf("%10s  %s%-9s%s  %-16s  %-22s  %s\n",
               sz_buf,
               dw_ansi_tier(it->safety_tier, use_color),
               dw_short_tier_label(it->safety_tier),
               c_rst,
               cat_buf,
               name_buf,
               path_buf);

        char priv_buf[32];
        dw_format_bytes(it->private_size, priv_buf, sizeof(priv_buf));
        bool is_cleanable = (it->safety_tier == DW_SAFETY_SAFE_REGENERABLE ||
                             it->safety_tier == DW_SAFETY_CAUTION_REDOWNLOAD);
        const char *c_priv = is_cleanable ? dw_ansi_tier(it->safety_tier, use_color) : c_dim;

        printf("            %s%s: %s%s",
               c_priv,
               is_cleanable ? "Frees Now" : "Unshared",
               priv_buf,
               c_dim);
        if (it->is_process_running) {
            printf(" | %s[Running: %s]%s",
                   c_warn,
                   it->owning_process[0] != '\0' ? it->owning_process : "Active",
                   c_dim);
        }
        if (it->is_duplicate_model) {
            printf(" | %s[Duplicate Model]%s", c_warn, c_dim);
        }
        if (it->reason[0] != '\0') {
            char reason_short[96];
            dw_truncate_right(it->reason, reason_short, sizeof(reason_short), 72u);
            printf(" | %s", reason_short);
        }
        if (it->cli_clean_cmd[0] != '\0') {
            char cmd_short[96];
            dw_truncate_right(it->cli_clean_cmd, cmd_short, sizeof(cmd_short), 64u);
            printf(" | Cmd: %s", cmd_short);
        }
        printf("%s\n", c_rst);
    }
    if (culprits->count > limit) {
        printf("%s... %u additional culprits omitted (use --top %u to show all)%s\n",
               c_dim,
               culprits->count - limit,
               culprits->count,
               c_rst);
    }
}

static void dw_print_worktrees_table(const DwWorktreeList *worktrees,
                                     uint32_t top_n,
                                     bool use_color) {
    if (worktrees == NULL || worktrees->count == 0u) {
        return;
    }
    const char *c_dim = use_color ? "\x1b[90m" : "";
    const char *c_rst = use_color ? "\x1b[0m" : "";

    dw_print_section_header("Git Worktrees", use_color);
    printf("%10s  %10s  %-14s  %-12s  %-18s  %s\n",
           "Total",
           "Artifacts",
           "Status",
           "Origin",
           "Branch",
           "Worktree Path");

    uint32_t limit = worktrees->count < top_n ? worktrees->count : top_n;
    for (uint32_t i = 0u; i < limit; i++) {
        const DwWorktreeItem *wt = &worktrees->items[i];
        char tot_buf[32];
        char art_buf[32];
        char orig_buf[20];
        char br_buf[24];
        char path_buf[48];
        dw_format_bytes(wt->total_bytes, tot_buf, sizeof(tot_buf));
        dw_format_bytes(wt->build_artifacts_bytes, art_buf, sizeof(art_buf));
        dw_truncate_right(wt->agent_origin[0] != '\0' ? wt->agent_origin : "Manual",
                          orig_buf,
                          sizeof(orig_buf),
                          12u);
        dw_truncate_right(wt->branch[0] != '\0' ? wt->branch : "(detached)",
                          br_buf,
                          sizeof(br_buf),
                          18u);
        dw_truncate_middle(wt->worktree_path, path_buf, sizeof(path_buf), 36u);

        printf("%10s  %10s  %s%-14s%s  %-12s  %-18s  %s\n",
               tot_buf,
               art_buf,
               dw_ansi_wt_status(wt->status, use_color),
               dw_worktree_status_label(wt->status),
               c_rst,
               orig_buf,
               br_buf,
               path_buf);

        if (wt->reason[0] != '\0' || wt->is_dirty || wt->has_ignored_secrets ||
            wt->is_locked || wt->is_orphaned || wt->has_active_process) {
            printf("            %s", c_dim);
            if (wt->is_main) {
                printf("[Main] ");
            }
            if (wt->is_locked) {
                printf("[Locked] ");
            }
            if (wt->has_active_process) {
                printf("[Active Process] ");
            }
            if (wt->is_dirty) {
                printf("[Dirty] ");
            }
            if (wt->has_ignored_secrets) {
                printf("[Ignored Secrets] ");
            }
            if (wt->is_orphaned) {
                printf("[Orphaned] ");
            }
            if (wt->is_prunable) {
                printf("[Prunable] ");
            } else if (wt->is_merged) {
                printf("[Merged] ");
            }
            if (wt->reason[0] != '\0') {
                char reason_short[96];
                dw_truncate_right(wt->reason, reason_short, sizeof(reason_short), 72u);
                printf("%s", reason_short);
            }
            printf("%s\n", c_rst);
        }
    }
    if (worktrees->count > limit) {
        printf("%s... %u additional worktrees omitted (use --top %u to show all)%s\n",
               c_dim,
               worktrees->count - limit,
               worktrees->count,
               c_rst);
    }
}

DwError dw_export_cli_report(const DwTree *tree,
                             const DwCulpritList *culprits,
                             const DwWorktreeList *worktrees,
                             uint32_t top_n,
                             bool use_color) {
    if (tree == NULL || tree->count == 0u) {
        return DW_ERR_INVALID_ARG;
    }
    if (top_n == 0u) {
        top_n = DW_DEFAULT_TOP_N;
    }

    const char *c_bold = use_color ? "\x1b[1m" : "";
    const char *c_dim = use_color ? "\x1b[90m" : "";
    const char *c_grn = use_color ? "\x1b[32m" : "";
    const char *c_yel = use_color ? "\x1b[33m" : "";
    const char *c_cyn = use_color ? "\x1b[36m" : "";
    const char *c_rst = use_color ? "\x1b[0m" : "";

    int64_t now_epoch = tree->scan_epoch > 0 ? tree->scan_epoch : (int64_t)time(NULL);

    char alloc_buf[32];
    char logical_buf[32];
    char priv_buf[32];
    dw_format_bytes(dw_tree_subtree_alloc(tree, 0), alloc_buf, sizeof(alloc_buf));
    dw_format_bytes(dw_tree_subtree_logical(tree, 0), logical_buf, sizeof(logical_buf));
    dw_format_bytes(dw_tree_subtree_private(tree, 0), priv_buf, sizeof(priv_buf));

    printf("%sDiskWhere Disk Analysis Report%s  %s(v%s)%s\n",
           c_bold,
           c_rst,
           c_dim,
           DISKWHERE_VERSION_STRING,
           c_rst);
    printf("================================================================================\n");
    printf("  %-24s %s\n", "Target Path:", tree->root_path);
    printf("  %-24s %s%s%s  (Logical: %s, Unshared: %s)\n",
           "Scanned Physical:",
           c_bold,
           alloc_buf,
           c_rst,
           logical_buf,
           priv_buf);
    printf("  %-24s %u Files, %u Directories (%u Nodes)\n",
           "Tree Summary:",
           dw_tree_subtree_file_count(tree, 0),
           dw_tree_subtree_dir_count(tree, 0),
           tree->count);

    const DwVolumeStats *vol = &tree->volume;
    if (vol->total_bytes > 0u) {
        char vol_used[32];
        char vol_tot[32];
        char vol_avail[32];
        dw_format_bytes(vol->used_bytes, vol_used, sizeof(vol_used));
        dw_format_bytes(vol->total_bytes, vol_tot, sizeof(vol_tot));
        dw_format_bytes(vol->avail_bytes, vol_avail, sizeof(vol_avail));
        printf("  %-24s %s (%s) - %s Used / %s Total (%s Available)\n",
               "Volume:",
               vol->mount_point[0] != '\0' ? vol->mount_point : "/",
               vol->fs_type[0] != '\0' ? vol->fs_type : "unknown",
               vol_used,
               vol_tot,
               vol_avail);
    }

    if (vol->is_apfs || vol->snapshot_count > 0u ||
        vol->clone_dedup_saved_bytes > 0u || vol->hardlink_dedup_saved_bytes > 0u ||
        vol->hidden_unaccounted_bytes > 0u) {
        char hidden_buf[32];
        char clone_buf[32];
        char hl_buf[32];
        dw_format_bytes(vol->hidden_unaccounted_bytes, hidden_buf, sizeof(hidden_buf));
        dw_format_bytes(vol->clone_dedup_saved_bytes, clone_buf, sizeof(clone_buf));
        dw_format_bytes(vol->hardlink_dedup_saved_bytes, hl_buf, sizeof(hl_buf));
        printf("  %-24s %sSnapshots: %u%s | Hidden/Snapshots: %s | Clones Saved: %s | Hardlinks Saved: %s\n",
               "Storage Telemetry:",
               c_cyn,
               vol->snapshot_count,
               c_rst,
               hidden_buf,
               clone_buf,
               hl_buf);
    }

    if (vol->eperm_dir_count > 0u) {
        printf("  %-24s %s%u Directories Skipped (Permission Denied%s)%s\n",
               "Access Notice:",
               c_yel,
               vol->eperm_dir_count,
               vol->fda_granted ? "" : ", Full Disk Access Not Granted",
               c_rst);
    }

    /* Key Metrics KPIs */
    uint64_t safe_bytes = (culprits != NULL)
                              ? culprits->total_safe_bytes
                              : dw_compute_fallback_safe_bytes(tree);
    uint64_t agent_bloat_bytes = (culprits != NULL) ? culprits->total_agent_bloat_bytes : 0u;
    uint64_t llm_bytes = (culprits != NULL) ? culprits->total_llm_weights_bytes : 0u;
    uint64_t wt_reclaim = (worktrees != NULL) ? worktrees->total_reclaimable_bytes : 0u;
    uint32_t wt_count = (worktrees != NULL) ? worktrees->count : 0u;

    char kpi_safe[32];
    char kpi_agent[32];
    char kpi_llm[32];
    char kpi_wt[32];
    char kpi_growth[80];
    dw_format_bytes(safe_bytes, kpi_safe, sizeof(kpi_safe));
    dw_format_bytes(agent_bloat_bytes, kpi_agent, sizeof(kpi_agent));
    dw_format_bytes(llm_bytes, kpi_llm, sizeof(kpi_llm));
    dw_format_bytes(wt_reclaim, kpi_wt, sizeof(kpi_wt));

    if (tree->has_growth_diff) {
        char delta_str[32];
        char age_str[32];
        dw_format_delta_bytes(dw_tree_subtree_growth_delta(tree, 0), delta_str, sizeof(delta_str));
        int64_t base_age = (now_epoch > tree->growth_baseline_epoch && tree->growth_baseline_epoch > 0)
                               ? (now_epoch - tree->growth_baseline_epoch)
                               : 0;
        dw_format_age(base_age, age_str, sizeof(age_str));
        (void)snprintf(kpi_growth, sizeof(kpi_growth), "%s (vs %s)", delta_str, age_str);
    } else {
        char r7_str[32];
        char r24_str[32];
        dw_format_bytes(dw_tree_subtree_recent_7d(tree, 0), r7_str, sizeof(r7_str));
        dw_format_bytes(dw_tree_subtree_recent_24h(tree, 0), r24_str, sizeof(r24_str));
        (void)snprintf(kpi_growth, sizeof(kpi_growth), "%s (7d) / %s (24h)", r7_str, r24_str);
    }

    char wt_summary[64];
    (void)snprintf(wt_summary, sizeof(wt_summary), "%u Found (%s)", wt_count, kpi_wt);

    dw_print_section_header("Key Metrics", use_color);
    printf("  %-18s %s%-24s%s  %-16s %s%s%s",
           "Safe To Clean:",
           c_grn,
           kpi_safe,
           c_rst,
           "Agent Bloat:",
           c_yel,
           kpi_agent,
           c_rst);
    if (llm_bytes > 0u) {
        printf(" (LLM Weights: %s)", kpi_llm);
    }
    printf("\n");
    printf("  %-18s %-24s  %-16s %s\n",
           "Worktrees:",
           wt_summary,
           "Recent Growth:",
           kpi_growth);

    /* Top Entries under root */
    DwRankedNode *children = NULL;
    uint32_t child_count = 0u;
    DwError err = dw_collect_top_children(tree, 0u, &children, &child_count);
    if (err != DW_OK) {
        return err;
    }

    if (child_count > 0u) {
        dw_print_section_header("Top Entries", use_color);
        printf("%10s  %6s  %10s  %-9s  %10s  %s\n",
               "Physical",
               "Share",
               "Unshared",
               "Safety",
               tree->has_growth_diff ? "Growth" : "7d Added",
               "Entry");
        uint32_t limit = child_count < top_n ? child_count : top_n;
        uint64_t root_total = dw_tree_subtree_alloc(tree, 0);
        for (uint32_t i = 0u; i < limit; i++) {
            DwNodeId cid = children[i].id;
            char sz_buf[32];
            char pv_buf[32];
            char gr_buf[32];
            char name_buf[64];
            dw_format_bytes(dw_tree_subtree_alloc(tree, cid), sz_buf, sizeof(sz_buf));
            dw_format_bytes(dw_tree_subtree_private(tree, cid), pv_buf, sizeof(pv_buf));
            if (tree->has_growth_diff) {
                dw_format_delta_bytes(dw_tree_subtree_growth_delta(tree, cid), gr_buf, sizeof(gr_buf));
            } else {
                dw_format_bytes(dw_tree_subtree_recent_7d(tree, cid), gr_buf, sizeof(gr_buf));
            }
            double pct = (root_total > 0u)
                             ? (100.0 * (double)dw_tree_subtree_alloc(tree, cid) / (double)root_total)
                             : 0.0;
            const char *raw_name = dw_tree_node_name(tree, cid);
            char decorated[DW_NAME_MAX + 4u];
            if ((dw_tree_flags(tree, cid) & DW_FLAG_DIR) != 0u) {
                (void)snprintf(decorated, sizeof(decorated), "%s/", raw_name != NULL ? raw_name : "");
            } else {
                (void)snprintf(decorated, sizeof(decorated), "%s", raw_name != NULL ? raw_name : "");
            }
            dw_truncate_right(decorated, name_buf, sizeof(name_buf), 42u);
            DwSafetyTier tier = (DwSafetyTier)dw_tree_safety_tier(tree, cid);
            printf("%10s  %5.1f%%  %10s  %s%-9s%s  %10s  %s\n",
                   sz_buf,
                   pct,
                   pv_buf,
                   dw_ansi_tier(tier, use_color),
                   dw_short_tier_label(tier),
                   c_rst,
                   gr_buf,
                   name_buf);
        }
    }
    free(children);

    /* Top Culprits Table */
    dw_print_culprits_table(culprits, top_n, use_color);

    /* Git Worktrees Table */
    dw_print_worktrees_table(worktrees, top_n, use_color);

    /* Snapshot Growth Deltas Table (when diff available) */
    char *full_path_buf = (char *)malloc(DW_PATH_MAX);
    if (full_path_buf == NULL) {
        return DW_ERR_OOM;
    }

    if (tree->has_growth_diff) {
        DwRankedNode *growth = NULL;
        uint32_t growth_count = 0u;
        err = dw_collect_growth_nodes(tree, top_n, &growth, &growth_count);
        if (err != DW_OK) {
            free(full_path_buf);
            return err;
        }
        if (growth_count > 0u) {
            dw_print_section_header("Snapshot Growth Deltas", use_color);
            printf("%11s  %10s  %-5s  %s\n", "Delta", "Current", "Kind", "Path");
            for (uint32_t i = 0u; i < growth_count; i++) {
                DwNodeId nid = growth[i].id;
                char d_buf[32];
                char s_buf[32];
                char p_short[64];
                dw_format_delta_bytes(dw_tree_subtree_growth_delta(tree, nid), d_buf, sizeof(d_buf));
                dw_format_bytes(dw_tree_subtree_alloc(tree, nid), s_buf, sizeof(s_buf));
                dw_build_node_path_safe(tree, nid, full_path_buf, DW_PATH_MAX);
                dw_truncate_middle(full_path_buf, p_short, sizeof(p_short), 52u);
                const char *dc = "";
                if (use_color) {
                    dc = dw_tree_subtree_growth_delta(tree, nid) > 0 ? "\x1b[31m" : "\x1b[32m";
                }
                printf("%s%11s%s  %10s  %-5s  %s\n",
                       dc,
                       d_buf,
                       c_rst,
                       s_buf,
                       (dw_tree_flags(tree, nid) & DW_FLAG_DIR) != 0u ? "Dir" : "File",
                       p_short);
            }
        }
        free(growth);
    }

    /* Largest Recent Additions Table */
    DwRankedNode *recent = NULL;
    uint32_t recent_count = 0u;
    DwAgeWindow used_win = DW_AGE_7D;
    err = dw_collect_recent_additions(tree, top_n, &used_win, &recent, &recent_count);
    if (err != DW_OK) {
        free(full_path_buf);
        return err;
    }
    if (recent_count > 0u) {
        char hdr[64];
        (void)snprintf(hdr,
                       sizeof(hdr),
                       "Largest Recent Additions (%s)",
                       dw_age_window_name(used_win));
        dw_print_section_header(hdr, use_color);
        printf("%10s  %10s  %-9s  %s\n", "Size", "Acquired", "Safety", "Path");
        for (uint32_t i = 0u; i < recent_count; i++) {
            DwNodeId nid = recent[i].id;
            char s_buf[32];
            char a_buf[32];
            char p_short[64];
            dw_format_bytes(dw_tree_subtree_alloc(tree, nid), s_buf, sizeof(s_buf));
            int64_t age = (now_epoch > dw_tree_acquired_time(tree, nid))
                              ? (now_epoch - dw_tree_acquired_time(tree, nid))
                              : 0;
            dw_format_age(age, a_buf, sizeof(a_buf));
            dw_build_node_path_safe(tree, nid, full_path_buf, DW_PATH_MAX);
            dw_truncate_middle(full_path_buf, p_short, sizeof(p_short), 50u);
            DwSafetyTier tier = (DwSafetyTier)dw_tree_safety_tier(tree, nid);
            printf("%10s  %10s  %s%-9s%s  %s\n",
                   s_buf,
                   a_buf,
                   dw_ansi_tier(tier, use_color),
                   dw_short_tier_label(tier),
                   c_rst,
                   p_short);
        }
    }
    free(recent);
    free(full_path_buf);

    printf("\n");
    return DW_OK;
}

/* ============================================================================
 * 5. Headless CLI Subcommand And Flag Dispatcher
 * ============================================================================ */

typedef enum DwCliMode {
    DW_CLI_MODE_SCAN = 0,
    DW_CLI_MODE_CULPRITS = 1,
    DW_CLI_MODE_WORKTREES = 2,
    DW_CLI_MODE_SNAPSHOTS = 3,
    DW_CLI_MODE_DIFF = 4,
    DW_CLI_MODE_EXPORT_NCDU = 5,
    DW_CLI_MODE_IMPORT_NCDU = 6,
    DW_CLI_MODE_BENCH = 7
} DwCliMode;

static void dw_cli_print_help(FILE *out) {
    fprintf(out,
            "DiskWhere %s - Visual Disk Analyzer And Storage Intelligence\n"
            "\n"
            "Usage:\n"
            "  diskwhere [path] [options]\n"
            "  diskwhere <command> [path] [options]\n"
            "\n"
            "Commands:\n"
            "  scan [path]                 Scan path and render full analysis report\n"
            "  culprits [path]             Rank regenerable caches, AI bloat, and LLM stores\n"
            "  worktrees [path]            Inspect git worktrees and safe cleanup status\n"
            "  snapshots [list] [path]     List saved SQLite growth snapshots\n"
            "  diff [path]                 Compare scan against a saved snapshot baseline\n"
            "  export-ncdu [path] -o FILE  Export scan tree in ncdu 1.x/2.x JSON format\n"
            "  import-ncdu FILE            Load an ncdu JSON export and analyze it\n"
            "\n"
            "CLI Options:\n"
            "  --cli                       Force headless terminal report mode\n"
            "  --json                      Emit structured JSON output\n"
            "  -o, --output FILE           Write JSON or ncdu output to FILE ('-' for stdout)\n"
            "  --culprits                  Run ranked culprits report\n"
            "  --worktrees                 Run git worktree inspection\n"
            "  --growth                    Diff scan against saved snapshot baseline\n"
            "  --diff [WINDOW]             Diff against baseline (all|24h|7d|30d|90d)\n"
            "  --window WINDOW             Time or diff window (all|24h|7d|30d|90d)\n"
            "  --save-snapshot             Persist compact snapshot into SQLite WAL DB\n"
            "  --no-snapshot               Skip saving a snapshot\n"
            "  --snapshot-db FILE          Override SQLite snapshot database path\n"
            "  --export-ncdu FILE          Scan target and write ncdu JSON to FILE\n"
            "  --import-ncdu FILE          Load ncdu JSON file instead of scanning disk\n"
            "  --threads N                 Scanner worker thread count (0 = auto)\n"
            "  --max-depth N               Maximum directory recursion depth\n"
            "  --cross-fs                  Cross mountpoint and firmlink boundaries\n"
            "  --full-scan                 Force full scan from scratch and update local cache\n"
            "  --no-cache                  Disable reading and writing the local scan cache\n"
            "  --cache-dir DIR             Override local incremental scan cache directory\n"
            "  --bench                     Run scanner benchmark and print throughput metrics\n"
            "  --top N                     Limit table rows (default: %u)\n"
            "  --min-mb N                  Minimum culprit size in MiB (default: 10)\n"
            "  --prune-safe                Remove verified Safe Remove worktrees\n"
            "  --dry-run                   Preview --prune-safe without mutating disk\n"
            "  --color / --no-color        Force or disable ANSI terminal colors\n"
            "\n"
            "GUI Options:\n"
            "  --screenshot FILE           Capture deterministic PNG/BMP screenshot and exit\n"
            "  --view VIEW                 Initial canvas view (treemap|rings|layers)\n"
            "  --height H                  Initial window height in logical points\n"
            "  --lens LENS                 Initial focus (cleanup|recent|kinds|safety|time|apfs|type)\n"
            "  --age WINDOW                Initial age filter (all|24h|7d|30d|90d)\n"
            "  --tab TAB                   Initial inspector tab (wins|culprits|recent|worktrees)\n"
            "  --width W                   Initial window width in logical points\n"
            "\n"
            "General Options:\n"
            "  -h, --help                  Show this help message and exit\n"
            "  -v, --version               Print DiskWhere version and exit\n",
            DISKWHERE_VERSION_STRING,
            DW_DEFAULT_TOP_N);
}

static int dw_cli_run_snapshots(const char *snapshot_db_path,
                                const char *filter_path,
                                bool json_mode,
                                const char *out_path,
                                bool use_color) {
    DwSnapshotDb *db = NULL;
    DwError err = dw_snapshot_open(snapshot_db_path, &db);
    if (err != DW_OK) {
        fprintf(stderr, "Error: Failed to open snapshot database: %s\n", dw_error_string(err));
        return 1;
    }

    DwSnapshotList list;
    dw_snapshot_list_init(&list);
    char canonical[DW_PATH_MAX];
    if (filter_path && dw_platform_canonical_path(filter_path, canonical, sizeof(canonical)) == DW_OK) {
        filter_path = canonical;
    }
    err = dw_snapshot_list(db, filter_path, &list);
    if (err != DW_OK) {
        fprintf(stderr, "Error: Failed to list snapshots: %s\n", dw_error_string(err));
        dw_snapshot_list_destroy(&list);
        dw_snapshot_close(db);
        return 1;
    }

    int exit_code = 0;
    if (json_mode) {
        FILE *fp = NULL;
        bool should_close = false;
        err = dw_open_output_file(out_path, &fp, &should_close);
        if (err != DW_OK) {
            fprintf(stderr, "Error: Failed to open output: %s\n", dw_error_string(err));
            exit_code = 1;
        } else {
            DwJsonWriter jw;
            err = dw_jw_init(&jw, fp);
            if (err != DW_OK) {
                fprintf(stderr, "Error: Out of memory\n");
                exit_code = 1;
            } else {
                dw_jw_write_raw(&jw, "{\n  \"count\":");
                dw_jw_write_u64(&jw, (uint64_t)list.count);
                dw_jw_write_raw(&jw, ",\n  \"snapshots\":[");
                for (uint32_t i = 0u; i < list.count; i++) {
                    const DwSnapshotMeta *m = &list.items[i];
                    dw_jw_write_raw(&jw, i == 0u ? "\n    {" : ",\n    {");
                    dw_jw_write_raw(&jw, "\"id\":");
                    dw_jw_write_i64(&jw, m->id);
                    dw_jw_write_raw(&jw, ",\"root_path\":");
                    dw_jw_write_str(&jw, m->root_path);
                    dw_jw_write_raw(&jw, ",\"created_epoch\":");
                    dw_jw_write_i64(&jw, m->created_epoch);
                    dw_jw_write_raw(&jw, ",\"total_alloc_bytes\":");
                    dw_jw_write_u64(&jw, m->total_alloc_bytes);
                    dw_jw_write_raw(&jw, ",\"total_logical_bytes\":");
                    dw_jw_write_u64(&jw, m->total_logical_bytes);
                    dw_jw_write_raw(&jw, ",\"total_private_bytes\":");
                    dw_jw_write_u64(&jw, m->total_private_bytes);
                    dw_jw_write_raw(&jw, ",\"entry_count\":");
                    dw_jw_write_u64(&jw, (uint64_t)m->entry_count);
                    dw_jw_write_raw(&jw, ",\"complete\":");
                    dw_jw_write_bool(&jw, m->complete);
                    dw_jw_write_raw(&jw, ",\"file_count\":");
                    dw_jw_write_u64(&jw, (uint64_t)m->file_count);
                    dw_jw_write_char(&jw, '}');
                }
                dw_jw_write_raw(&jw, list.count > 0u ? "\n  ]\n}\n" : "]\n}\n");
                err = dw_jw_finish(&jw);
                if (err != DW_OK) {
                    fprintf(stderr, "Error: Failed writing JSON output: %s\n", dw_error_string(err));
                    exit_code = 1;
                }
            }
            if (should_close && fclose(fp) != 0) {
                exit_code = 1;
            }
        }
    } else {
        dw_print_section_header("Saved Snapshots", use_color);
        if (list.count == 0u) {
            printf("No snapshots recorded%s%s.\n\n",
                   filter_path != NULL ? " for " : "",
                   filter_path != NULL ? filter_path : "");
        } else {
            int64_t now_epoch = (int64_t)time(NULL);
            printf("%6s  %10s  %10s  %10s  %8s  %s\n",
                   "ID",
                   "Age",
                   "Allocated",
                   "Unshared",
                   "Entries",
                   "Root Path");
            for (uint32_t i = 0u; i < list.count; i++) {
                const DwSnapshotMeta *m = &list.items[i];
                char age_buf[32];
                char alloc_buf[32];
                char priv_buf[32];
                char path_buf[48];
                int64_t age = (now_epoch > m->created_epoch) ? (now_epoch - m->created_epoch) : 0;
                dw_format_age(age, age_buf, sizeof(age_buf));
                dw_format_bytes(m->total_alloc_bytes, alloc_buf, sizeof(alloc_buf));
                dw_format_bytes(m->total_private_bytes, priv_buf, sizeof(priv_buf));
                dw_truncate_middle(m->root_path, path_buf, sizeof(path_buf), 40u);
                printf("%6" PRId64 "  %10s  %10s  %10s  %8u  %s%s\n",
                       m->id,
                       age_buf,
                       alloc_buf,
                       priv_buf,
                       m->entry_count,
                       path_buf, m->complete ? "" : " (Incomplete)");
            }
            printf("\n");
        }
    }

    dw_snapshot_list_destroy(&list);
    dw_snapshot_close(db);
    return exit_code;
}

static uint32_t dw_cli_effective_threads(uint32_t requested) {
    if (requested > 0u) {
        return (requested > 64u) ? 64u : requested;
    }

    uint32_t cpus = dw_platform_cpu_count();
#if defined(__APPLE__)
    int ncpu = 0;
    size_t nsz = sizeof(ncpu);
    if (sysctlbyname("hw.ncpu", &ncpu, &nsz, NULL, 0) == 0 && ncpu > 0) {
        cpus = (uint32_t)ncpu;
    }
#endif
    if (cpus < 8u) {
        return 8u;
    }
    if (cpus > 16u) {
        return 16u;
    }
    return cpus;
}

static int dw_cli_print_bench(const DwTree *tree,
                              const DwScanProgressSnapshot *prog,
                              double elapsed_sec,
                              uint32_t threads_requested,
                              bool json_mode,
                              const char *out_path,
                              bool use_color) {
    double secs = elapsed_sec > 0.0 ? elapsed_sec : prog->elapsed_seconds;
    if (secs <= 0.0) {
        secs = 1e-6;
    }
    uint64_t total_entries = prog->files_scanned + prog->dirs_scanned;
    double entries_per_sec = (double)total_entries / secs;
    double mib_per_sec = ((double)dw_tree_subtree_alloc(tree, 0) / (1024.0 * 1024.0)) / secs;
    uint32_t effective_threads = dw_cli_effective_threads(threads_requested);

    if (json_mode) {
        FILE *fp = NULL;
        bool should_close = false;
        DwError err = dw_open_output_file(out_path, &fp, &should_close);
        if (err != DW_OK) {
            fprintf(stderr, "Error: Failed to open output: %s\n", dw_error_string(err));
            return 1;
        }
        DwJsonWriter jw;
        err = dw_jw_init(&jw, fp);
        if (err != DW_OK) {
            if (should_close) {
                (void)fclose(fp);
            }
            return 1;
        }
        char num_buf[64];
        dw_jw_write_raw(&jw, "{\n  \"root_path\":");
        dw_jw_write_str(&jw, tree->root_path);
        dw_jw_write_raw(&jw, ",\n  \"threads\":");
        dw_jw_write_u64(&jw, (uint64_t)effective_threads);
        dw_jw_write_raw(&jw, ",\n  \"elapsed_seconds\":");
        (void)snprintf(num_buf, sizeof(num_buf), "%.6f", secs);
        dw_jw_write_raw(&jw, num_buf);
        dw_jw_write_raw(&jw, ",\n  \"files_scanned\":");
        dw_jw_write_u64(&jw, prog->files_scanned);
        dw_jw_write_raw(&jw, ",\n  \"dirs_scanned\":");
        dw_jw_write_u64(&jw, prog->dirs_scanned);
        dw_jw_write_raw(&jw, ",\n  \"nodes_stored\":");
        dw_jw_write_u64(&jw, (uint64_t)tree->count);
        dw_jw_write_raw(&jw, ",\n  \"entries_per_second\":");
        (void)snprintf(num_buf, sizeof(num_buf), "%.2f", entries_per_sec);
        dw_jw_write_raw(&jw, num_buf);
        dw_jw_write_raw(&jw, ",\n  \"alloc_bytes\":");
        dw_jw_write_u64(&jw, dw_tree_subtree_alloc(tree, 0));
        dw_jw_write_raw(&jw, ",\n  \"logical_bytes\":");
        dw_jw_write_u64(&jw, dw_tree_subtree_logical(tree, 0));
        dw_jw_write_raw(&jw, ",\n  \"private_bytes\":");
        dw_jw_write_u64(&jw, dw_tree_subtree_private(tree, 0));
        dw_jw_write_raw(&jw, ",\n  \"mib_per_second\":");
        (void)snprintf(num_buf, sizeof(num_buf), "%.2f", mib_per_sec);
        dw_jw_write_raw(&jw, num_buf);
        dw_jw_write_raw(&jw, ",\n  \"hardlinks_deduped\":");
        dw_jw_write_u64(&jw, prog->hardlinks_deduped);
        dw_jw_write_raw(&jw, ",\n  \"clones_deduped\":");
        dw_jw_write_u64(&jw, prog->clones_deduped);
        dw_jw_write_raw(&jw, ",\n  \"dataless_skipped\":");
        dw_jw_write_u64(&jw, prog->dataless_skipped);
        dw_jw_write_raw(&jw, ",\n  \"errors_eperm\":");
        dw_jw_write_u64(&jw, prog->errors_eperm);
        dw_jw_write_raw(&jw, ",\n  \"errors_other\":");
        dw_jw_write_u64(&jw, prog->errors_other);
        dw_jw_write_raw(&jw, ",\n  \"tree_bytes\":");
        dw_jw_write_u64(&jw, (uint64_t)dw_tree_memory_bytes(tree));
        dw_jw_write_raw(&jw, "\n}\n");
        err = dw_jw_finish(&jw);
        if (should_close && fclose(fp) != 0) {
            err = DW_ERR_IO;
        }
        return (err == DW_OK) ? 0 : 1;
    }

    char alloc_buf[32];
    char logical_buf[32];
    char priv_buf[32];
    dw_format_bytes(dw_tree_subtree_alloc(tree, 0), alloc_buf, sizeof(alloc_buf));
    dw_format_bytes(dw_tree_subtree_logical(tree, 0), logical_buf, sizeof(logical_buf));
    dw_format_bytes(dw_tree_subtree_private(tree, 0), priv_buf, sizeof(priv_buf));

    dw_print_section_header("DiskWhere Scanner Benchmark", use_color);
    printf("  %-24s %s\n", "Target Path:", tree->root_path);
    printf("  %-24s %u\n", "Threads:", effective_threads);
    printf("  %-24s %.3f s\n", "Elapsed Time:", secs);
    printf("  %-24s %" PRIu64 " Files, %" PRIu64 " Directories (%u Nodes)\n",
           "Entries Scanned:",
           prog->files_scanned,
           prog->dirs_scanned,
           tree->count);
    printf("  %-24s %.0f Entries/s (%.1f MiB/s)\n",
           "Throughput:",
           entries_per_sec,
           mib_per_sec);
    printf("  %-24s %s (Logical: %s, Unshared: %s)\n",
           "Physical Allocated:",
           alloc_buf,
           logical_buf,
           priv_buf);
    printf("  %-24s Hardlinks: %" PRIu64 " | Clones: %" PRIu64 " | Dataless: %" PRIu64 "\n",
           "Deduplication:",
           prog->hardlinks_deduped,
           prog->clones_deduped,
           prog->dataless_skipped);
    printf("  %-24s Permission Denied: %" PRIu64 " | Other: %" PRIu64 "\n\n",
           "Scan Errors:",
           prog->errors_eperm,
           prog->errors_other);
    return 0;
}

int dw_cli_run(int argc, char **argv) {
    if (argc <= 0 || argv == NULL) {
        return 1;
    }

    DwCliMode mode = DW_CLI_MODE_SCAN;
    const char *target_path = NULL;
    const char *out_path = NULL;
    const char *export_ncdu_path = NULL;
    const char *import_ncdu_path = NULL;
    const char *snapshot_db_path = NULL;
    const char *cache_dir_path = NULL;
    DwAgeWindow diff_window = DW_AGE_7D;
    uint32_t top_n = DW_DEFAULT_TOP_N;
    uint32_t threads = 0u;
    uint32_t max_depth = 0u;
    uint64_t min_mb = 10u;
    bool min_mb_set = false;
    bool json_mode = false;
    bool save_snapshot = false;
    bool do_diff = false;
    bool prune_safe = false;
    bool dry_run = false;
    bool stay_on_fs = true;
    bool use_cache = true;
    bool save_cache = true;
    bool no_cache_seen = false;
    bool full_scan_seen = false;
    bool want_culprits = false;
    bool want_worktrees = false;
    bool want_snapshots = false;
    bool want_export_ncdu = false;
    bool want_import_ncdu = false;
    bool want_bench = false;
    bool use_color = dw_stdout_is_tty();

    int arg_i = 1;
    while (arg_i < argc && strncmp(argv[arg_i], "-psn_", 5u) == 0) {
        arg_i++;
    }
    if (arg_i < argc && argv[arg_i][0] != '-') {
        if (strcmp(argv[arg_i], "scan") == 0) {
            arg_i++;
        } else if (strcmp(argv[arg_i], "culprits") == 0) {
            want_culprits = true;
            arg_i++;
        } else if (strcmp(argv[arg_i], "worktrees") == 0) {
            want_worktrees = true;
            arg_i++;
        } else if (strcmp(argv[arg_i], "snapshots") == 0) {
            want_snapshots = true;
            arg_i++;
            if (arg_i < argc && strcmp(argv[arg_i], "list") == 0) {
                arg_i++;
            }
        } else if (strcmp(argv[arg_i], "diff") == 0) {
            do_diff = true;
            arg_i++;
        } else if (strcmp(argv[arg_i], "export-ncdu") == 0) {
            want_export_ncdu = true;
            arg_i++;
        } else if (strcmp(argv[arg_i], "import-ncdu") == 0) {
            want_import_ncdu = true;
            arg_i++;
        }
    }

    for (; arg_i < argc; arg_i++) {
        const char *arg = argv[arg_i];
        if (strncmp(arg, "-psn_", 5u) == 0) {
            continue;
        }
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            dw_cli_print_help(stdout);
            return 0;
        }
        if (strcmp(arg, "-v") == 0 || strcmp(arg, "--version") == 0) {
            printf("DiskWhere %s\n", DISKWHERE_VERSION_STRING);
            return 0;
        }
        if (strcmp(arg, "--cli") == 0) {
            continue;
        }
        if (strcmp(arg, "--json") == 0) {
            json_mode = true;
            continue;
        }
        if (strcmp(arg, "--worktrees") == 0) {
            want_worktrees = true;
            continue;
        }
        if (strcmp(arg, "--culprits") == 0) {
            want_culprits = true;
            continue;
        }
        if (strcmp(arg, "--growth") == 0) {
            do_diff = true;
            continue;
        }
        if (strcmp(arg, "--diff") == 0) {
            do_diff = true;
            if (arg_i + 1 < argc) {
                DwAgeWindow parsed_win = DW_AGE_7D;
                if (dw_parse_age_window_arg(argv[arg_i + 1], &parsed_win)) {
                    diff_window = parsed_win;
                    arg_i++;
                }
            }
            continue;
        }
        if (strcmp(arg, "--window") == 0 || strcmp(arg, "--age") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Error: %s requires a value (all|24h|7d|30d|90d)\n", arg);
                return 2;
            }
            arg_i++;
            if (!dw_parse_age_window_arg(argv[arg_i], &diff_window)) {
                fprintf(stderr, "Error: Invalid window '%s' (expected all|24h|7d|30d|90d)\n", argv[arg_i]);
                return 2;
            }
            continue;
        }
        if (strcmp(arg, "--save-snapshot") == 0) {
            save_snapshot = true;
            continue;
        }
        if (strcmp(arg, "--no-snapshot") == 0) {
            save_snapshot = false;
            continue;
        }
        if (strcmp(arg, "--snapshot-db") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Error: --snapshot-db requires a file path\n");
                return 2;
            }
            snapshot_db_path = argv[++arg_i];
            continue;
        }
        if (strcmp(arg, "--export-ncdu") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Error: --export-ncdu requires an output file path\n");
                return 2;
            }
            export_ncdu_path = argv[++arg_i];
            want_export_ncdu = true;
            continue;
        }
        if (strcmp(arg, "--import-ncdu") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Error: --import-ncdu requires an input file path\n");
                return 2;
            }
            import_ncdu_path = argv[++arg_i];
            want_import_ncdu = true;
            continue;
        }
        if (strcmp(arg, "-o") == 0 || strcmp(arg, "--output") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Error: %s requires an output file path\n", arg);
                return 2;
            }
            out_path = argv[++arg_i];
            continue;
        }
        if (strcmp(arg, "--threads") == 0) {
            if (arg_i + 1 >= argc || !dw_parse_u32_strict(argv[arg_i + 1], &threads) || threads > 64u) {
                fprintf(stderr, "Error: --threads requires an integer from 0 to 64\n");
                return 2;
            }
            arg_i++;
            continue;
        }
        if (strcmp(arg, "--max-depth") == 0) {
            if (arg_i + 1 >= argc || !dw_parse_u32_strict(argv[arg_i + 1], &max_depth)) {
                fprintf(stderr, "Error: --max-depth requires a non-negative integer\n");
                return 2;
            }
            arg_i++;
            continue;
        }
        if (strcmp(arg, "--cross-fs") == 0) {
            stay_on_fs = false;
            continue;
        }
        if (strcmp(arg, "--no-cache") == 0) {
            no_cache_seen = true;
            use_cache = false;
            save_cache = false;
            continue;
        }
        if (strcmp(arg, "--full-scan") == 0) {
            full_scan_seen = true;
            use_cache = false;
            save_cache = true;
            continue;
        }
        if (strcmp(arg, "--cache-dir") == 0) {
            if (arg_i + 1 >= argc) {
                fprintf(stderr, "Error: --cache-dir requires a directory path\n");
                return 2;
            }
            cache_dir_path = argv[++arg_i];
            continue;
        }
        if (strcmp(arg, "--bench") == 0) {
            want_bench = true;
            continue;
        }
        if (strcmp(arg, "--top") == 0) {
            if (arg_i + 1 >= argc || !dw_parse_u32_strict(argv[arg_i + 1], &top_n) || top_n == 0u) {
                fprintf(stderr, "Error: --top requires a positive integer\n");
                return 2;
            }
            arg_i++;
            continue;
        }
        if (strcmp(arg, "--min-mb") == 0) {
            if (arg_i + 1 >= argc || !dw_parse_u64_strict(argv[arg_i + 1], &min_mb) ||
                min_mb > UINT64_MAX / 1048576u) {
                fprintf(stderr, "Error: --min-mb requires a non-negative integer\n");
                return 2;
            }
            min_mb_set = true;
            arg_i++;
            continue;
        }
        if (strcmp(arg, "--prune-safe") == 0) {
            prune_safe = true;
            continue;
        }
        if (strcmp(arg, "--dry-run") == 0) {
            dry_run = true;
            continue;
        }
        if (strcmp(arg, "--color") == 0) {
            use_color = true;
            continue;
        }
        if (strcmp(arg, "--no-color") == 0) {
            use_color = false;
            continue;
        }
        if (strcmp(arg, "--") == 0) {
            if (arg_i + 1 < argc) {
                if (want_import_ncdu && import_ncdu_path == NULL) {
                    import_ncdu_path = argv[arg_i + 1];
                } else if (target_path == NULL) {
                    target_path = argv[arg_i + 1];
                }
            }
            break;
        }
        if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "Error: Unknown option '%s' (run with --help for usage)\n", arg);
            return 2;
        }

        if (want_import_ncdu && import_ncdu_path == NULL) {
            import_ncdu_path = arg;
        } else if (target_path == NULL) {
            target_path = arg;
        } else {
            fprintf(stderr, "Error: Unexpected extra positional argument '%s'\n", arg);
            return 2;
        }
    }

    if (no_cache_seen && full_scan_seen) {
        fprintf(stderr, "Error: --no-cache and --full-scan cannot be combined\n");
        return 2;
    }

    int exclusive_modes = (want_snapshots ? 1 : 0) +
                          (want_bench ? 1 : 0) +
                          (want_export_ncdu ? 1 : 0) +
                          (want_import_ncdu ? 1 : 0);
    if (exclusive_modes > 1) {
        fprintf(stderr,
                "Error: Conflicting modes specified (cannot combine snapshots, "
                "--bench, --export-ncdu, and --import-ncdu)\n");
        return 2;
    }
    if (want_snapshots && (want_culprits || want_worktrees || do_diff || prune_safe || save_snapshot)) {
        fprintf(stderr,
                "Error: snapshots command cannot be combined with scan or analysis flags\n");
        return 2;
    }
    if (want_bench && (want_culprits || want_worktrees || do_diff || save_snapshot || prune_safe)) {
        fprintf(stderr,
                "Error: --bench cannot be combined with analysis or snapshot save flags\n");
        return 2;
    }
    if (want_export_ncdu && (want_culprits || want_worktrees || do_diff || prune_safe || save_snapshot)) {
        fprintf(stderr,
                "Error: --export-ncdu cannot be combined with --culprits, --worktrees, --save-snapshot, or --diff\n");
        return 2;
    }
    if (want_import_ncdu && (want_worktrees || save_snapshot || prune_safe || do_diff)) {
        fprintf(stderr,
                "Error: --import-ncdu cannot be combined with --worktrees, --diff, --save-snapshot, or --prune-safe\n");
        return 2;
    }
    if (prune_safe && (!want_worktrees || want_culprits || do_diff)) {
        fprintf(stderr, "Error: --prune-safe requires worktrees or --worktrees without --culprits or --diff\n");
        return 2;
    }

    if (want_snapshots) {
        mode = DW_CLI_MODE_SNAPSHOTS;
    } else if (want_bench) {
        mode = DW_CLI_MODE_BENCH;
    } else if (want_export_ncdu) {
        mode = DW_CLI_MODE_EXPORT_NCDU;
    } else if (want_import_ncdu) {
        mode = DW_CLI_MODE_IMPORT_NCDU;
    } else if (want_culprits && !want_worktrees && !do_diff) {
        mode = DW_CLI_MODE_CULPRITS;
    } else if (want_worktrees && !want_culprits && !do_diff) {
        mode = DW_CLI_MODE_WORKTREES;
    } else if (do_diff && !want_culprits && !want_worktrees) {
        mode = DW_CLI_MODE_DIFF;
    } else {
        mode = DW_CLI_MODE_SCAN;
    }

    if (mode == DW_CLI_MODE_SNAPSHOTS) {
        return dw_cli_run_snapshots(snapshot_db_path, target_path, json_mode, out_path, use_color);
    }

    char default_path_buf[DW_PATH_MAX];
    default_path_buf[0] = '\0';
    if (mode != DW_CLI_MODE_IMPORT_NCDU && target_path == NULL) {
        if (dw_platform_default_scan_path(default_path_buf, sizeof(default_path_buf)) == DW_OK &&
            default_path_buf[0] != '\0') {
            target_path = default_path_buf;
        } else {
            target_path = ".";
        }
    }

    if (mode == DW_CLI_MODE_IMPORT_NCDU && import_ncdu_path == NULL) {
        fprintf(stderr, "Error: import-ncdu requires an input JSON file path\n");
        return 2;
    }

    DwTree tree;
    memset(&tree, 0, sizeof(tree));
    DwCulpritList culprits;
    dw_culprit_list_init(&culprits);
    DwWorktreeList worktrees;
    dw_worktree_list_init(&worktrees);
    bool tree_initialized = false;
    int exit_code = 0;

    if (mode == DW_CLI_MODE_IMPORT_NCDU) {
        DwError err = dw_tree_init(&tree, "");
        if (err != DW_OK) {
            fprintf(stderr, "Error: Failed to initialize tree: %s\n", dw_error_string(err));
            exit_code = 1;
            goto cleanup;
        }
        tree_initialized = true;

        err = dw_import_ncdu_json(import_ncdu_path, &tree);
        if (err != DW_OK) {
            fprintf(stderr,
                    "Error: Failed to import ncdu JSON '%s': %s\n",
                    import_ncdu_path,
                    dw_error_string(err));
            exit_code = 1;
            goto cleanup;
        }

        DwClassifyOptions copts = dw_classify_options_default();
        copts.check_running_processes = false;
        copts.verify_git_untracked = false;
        if (min_mb_set) {
            copts.min_culprit_bytes = min_mb * 1024u * 1024u;
        }
        err = dw_classify_tree(&tree, &copts, &culprits);
        if (err != DW_OK) {
            fprintf(stderr, "Error: Classification failed: %s\n", dw_error_string(err));
            exit_code = 1;
            goto cleanup;
        }

        if (json_mode) {
            err = dw_export_diskwhere_json(&tree, &culprits, NULL, out_path);
        } else if (want_culprits) {
            dw_print_culprits_table(&culprits, top_n, use_color);
            if (culprits.count == 0u) {
                printf("No culprits above threshold found in %s.\n\n", tree.root_path);
            } else {
                printf("\n");
            }
            err = DW_OK;
        } else {
            err = dw_export_cli_report(&tree, &culprits, NULL, top_n, use_color);
        }
        if (err != DW_OK) {
            fprintf(stderr, "Error: Report output failed: %s\n", dw_error_string(err));
            exit_code = 1;
        }
        goto cleanup;
    }

    /* Scan target path into DwTree */
    DwError err = dw_tree_init(&tree, target_path);
    if (err != DW_OK) {
        fprintf(stderr, "Error: Failed to initialize tree: %s\n", dw_error_string(err));
        exit_code = 1;
        goto cleanup;
    }
    tree_initialized = true;

    DwScanOptions scan_opts = dw_scan_options_default();
    scan_opts.thread_count = threads;
    scan_opts.max_depth = max_depth;
    scan_opts.stay_on_filesystem = stay_on_fs;
    if (mode == DW_CLI_MODE_BENCH) {
        scan_opts.use_cache = false;
        scan_opts.save_cache = false;
    } else {
        scan_opts.use_cache = use_cache;
        scan_opts.save_cache = save_cache;
        scan_opts.cache_dir = cache_dir_path;
    }

    DwScanProgressSnapshot prog;
    memset(&prog, 0, sizeof(prog));
    double t0 = dw_platform_monotonic_seconds();
    err = dw_scan_sync(target_path, &tree, &scan_opts, &prog);
    double t1 = dw_platform_monotonic_seconds();
    if (err != DW_OK) {
        fprintf(stderr,
                "Error: Scan of '%s' failed: %s\n",
                target_path,
                dw_error_string(err));
        exit_code = 1;
        goto cleanup;
    }

    if (prog.was_incremental && !json_mode && mode != DW_CLI_MODE_EXPORT_NCDU &&
        mode != DW_CLI_MODE_BENCH) {
        fprintf(stderr,
                "Incremental scan: reused %" PRIu64 " cached folder%s, rescanned %" PRIu64
                " changed folder%s in %.2fs\n",
                prog.cached_dirs_reused,
                prog.cached_dirs_reused == 1u ? "" : "s",
                prog.dirty_dirs_rescanned,
                prog.dirty_dirs_rescanned == 1u ? "" : "s",
                t1 - t0);
    }

    if (mode == DW_CLI_MODE_BENCH) {
        exit_code = dw_cli_print_bench(&tree, &prog, t1 - t0, threads, json_mode, out_path, use_color);
        goto cleanup;
    }

    if (mode == DW_CLI_MODE_EXPORT_NCDU) {
        const char *ncdu_dest = export_ncdu_path != NULL ? export_ncdu_path : out_path;
        err = dw_export_ncdu_json(&tree, ncdu_dest);
        if (err != DW_OK) {
            fprintf(stderr, "Error: Failed to export ncdu JSON: %s\n", dw_error_string(err));
            exit_code = 1;
        }
        goto cleanup;
    }

    /* Snapshot diff BEFORE saving a new snapshot so diff compares against prior baseline. */
    if (do_diff || save_snapshot) {
        DwSnapshotDb *db = NULL;
        DwError db_err = dw_snapshot_open(snapshot_db_path, &db);
        if (db_err != DW_OK) {
            fprintf(stderr,
                    "Error: Snapshot database unavailable (%s)\n",
                    dw_error_string(db_err));
            exit_code = 1;
            goto cleanup;
        } else {
            if (do_diff) {
                DwSnapshotDiffSummary diff_sum;
                memset(&diff_sum, 0, sizeof(diff_sum));
                DwError diff_err = dw_snapshot_diff_tree(db, &tree, diff_window, 0, &diff_sum);
                if (diff_err != DW_OK) {
                    fprintf(stderr, "Error: Snapshot diff failed: %s%s\n",
                            dw_error_string(diff_err),
                            diff_err == DW_ERR_NOT_FOUND ? ". Run --save-snapshot first" : "");
                    exit_code = 1;
                }
            }
            if (save_snapshot) {
                DwSnapshotSaveOptions save_opts = dw_snapshot_save_options_default();
                int64_t snap_id = 0;
                DwError save_err = dw_snapshot_save(db, &tree, &save_opts, &snap_id);
                if (save_err != DW_OK) {
                    exit_code = 1;
                    fprintf(stderr,
                            "Error: Failed to save snapshot: %s\n",
                            dw_error_string(save_err));
                } else if (!json_mode) {
                    fprintf(stderr, "Saved Snapshot #%" PRId64 " for %s\n", snap_id, tree.root_path);
                }
            }
            dw_snapshot_close(db);
        }
    }

    /* Classification */
    bool need_classify = (mode != DW_CLI_MODE_WORKTREES);
    if (need_classify) {
        DwClassifyOptions copts = dw_classify_options_default();
        if (min_mb_set) {
            copts.min_culprit_bytes = min_mb * 1024u * 1024u;
        }
        err = dw_classify_tree(&tree, &copts, &culprits);
        if (err != DW_OK) {
            fprintf(stderr, "Error: Classification failed: %s\n", dw_error_string(err));
            exit_code = 1;
            goto cleanup;
        }
    }

    /* Worktree discovery */
    bool need_worktrees = (mode == DW_CLI_MODE_SCAN || mode == DW_CLI_MODE_WORKTREES);
    if (need_worktrees) {
        DwWorktreeScanOptions wopts = dw_worktree_scan_options_default();
        DwError wt_err = dw_worktree_scan(&tree, &wopts, &worktrees);
        if (wt_err != DW_OK && mode == DW_CLI_MODE_WORKTREES) {
            fprintf(stderr, "Error: Worktree scan failed: %s\n", dw_error_string(wt_err));
            exit_code = 1;
            goto cleanup;
        }
    }

    /* Optional guarded safe worktree pruning */
    if (mode == DW_CLI_MODE_WORKTREES && prune_safe) {
        uint32_t pruned_count = 0u;
        for (uint32_t i = 0u; i < worktrees.count; i++) {
            const DwWorktreeItem *wt = &worktrees.items[i];
            if (wt->status != DW_WT_SAFE_REMOVE) {
                continue;
            }
            char msg[DW_REASON_MAX];
            msg[0] = '\0';
            DwError rm_err = dw_worktree_remove_safe(wt, dry_run, msg, sizeof(msg));
            if (rm_err == DW_OK) {
                pruned_count++;
                if (!json_mode) {
                    printf("%s: %s (%s)\n",
                           dry_run ? "Dry Run Safe Prune" : "Pruned Worktree",
                           wt->worktree_path,
                           msg[0] != '\0' ? msg : "OK");
                }
            } else {
                exit_code = 1;
                fprintf(stderr,
                        "Skipped '%s': %s (%s)\n",
                        wt->worktree_path,
                        dw_error_string(rm_err),
                        msg[0] != '\0' ? msg : "Safety guard active");
            }
        }
        if (!json_mode) {
            printf("Safe Prune Summary: %u %s.\n",
                   pruned_count,
                   dry_run ? "eligible (dry run)" : "removed");
        }
    }

    if (json_mode) {
        const DwCulpritList *c_arg = need_classify ? &culprits : NULL;
        const DwWorktreeList *w_arg = need_worktrees ? &worktrees : NULL;
        err = dw_export_diskwhere_json(&tree, c_arg, w_arg, out_path);
        if (err != DW_OK) {
            fprintf(stderr, "Error: JSON export failed: %s\n", dw_error_string(err));
            exit_code = 1;
        }
    } else if (mode == DW_CLI_MODE_CULPRITS) {
        dw_print_culprits_table(&culprits, top_n, use_color);
        if (culprits.count == 0u) {
            printf("No culprits above threshold found under %s.\n\n", tree.root_path);
        } else {
            printf("\n");
        }
    } else if (mode == DW_CLI_MODE_WORKTREES) {
        dw_print_worktrees_table(&worktrees, top_n, use_color);
        if (worktrees.count == 0u) {
            printf("No git worktrees found.\n\n");
        } else {
            printf("\n");
        }
    } else {
        const DwCulpritList *c_arg = need_classify ? &culprits : NULL;
        const DwWorktreeList *w_arg = need_worktrees ? &worktrees : NULL;
        err = dw_export_cli_report(&tree, c_arg, w_arg, top_n, use_color);
        if (err != DW_OK) {
            fprintf(stderr, "Error: Report output failed: %s\n", dw_error_string(err));
            exit_code = 1;
        }
    }

cleanup:
    dw_worktree_list_destroy(&worktrees);
    dw_culprit_list_destroy(&culprits);
    if (tree_initialized) {
        dw_tree_destroy(&tree);
    }
    return exit_code;
}
