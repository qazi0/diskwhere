#include "dw_ui.h"

#include "dw_arena.h"
#include "dw_classifier.h"
#include "dw_cushion.h"
#include "dw_export.h"
#include "dw_platform.h"
#include "dw_platters.h"
#include "dw_scanner.h"
#include "dw_snapshot.h"
#include "dw_treemap.h"
#include "dw_worktree.h"
#include "ui_internal.h"

#include <SDL3/SDL.h>

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(_WIN32)
#include <sys/statvfs.h>
#endif

/* ============================================================================
 * 1. DiskWhere v5 Layout Constants And Soft-Surface Apple-Native Color Tokens
 * ============================================================================ */

#define DW_WIN_DEFAULT_W      1440
#define DW_WIN_DEFAULT_H      900
#define DW_WIN_MIN_W          1024
#define DW_WIN_MIN_H          680

#define DW_ZOOM_STEPS         4     /* 100% and three larger sizes */
#define DW_ZOOM_MIN_W         960   /* Smallest layout, in points, a zoomed window may shrink to */
#define DW_ZOOM_MIN_H         600

#define DW_TOOLBAR_H          48.0f
#define DW_TOOLBAR_TALL_H     84.0f  /* Two rows, for layouts under DW_TOOLBAR_WRAP_W */
#define DW_TOOLBAR_WRAP_W     1000.0f
#define DW_PANE_BAR_H         34.0f /* Lens control or inspector summary above the right pane */
#define DW_CRUMB_SEP_W       16.0f
#define DW_STATUSBAR_H        30.0f
#define DW_INSP_FILTER_H      34.0f
#define DW_INSP_ROW_H         54.0f
#define DW_LIST_HDR_H         28.0f
#define DW_LIST_ROW_H         26.0f
#define DW_TREE_MAX_INDENT    12u   /* Deeper rows stop indenting so names stay readable */
#define DW_TREE_NAME_X        18.0f /* Name position after the indent */
#define DW_TREE_MAX_DEPTH     256u
#define DW_NAV_MAX            64
#define DW_RING_MAX_DEPTH     4u

#define DW_SEARCH_MAX         256u
#define DW_MAX_CRUMBS         64
#define DW_LABEL_MAX          800    /* One macOS file name: 255 UTF-16 units, up to 765 bytes */
#define DW_MAX_CTX_ITEMS      12
#define DW_RULE_NONE          0u
#define DW_PI_F               3.14159265358979323846f

static inline SDL_FColor dw_rgba_hex(uint32_t rgba) {
    SDL_FColor c;
    c.r = (float)((rgba >> 24) & 0xFFu) / 255.0f;
    c.g = (float)((rgba >> 16) & 0xFFu) / 255.0f;
    c.b = (float)((rgba >> 8)  & 0xFFu) / 255.0f;
    c.a = (float)(rgba & 0xFFu) / 255.0f;
    return c;
}

static inline SDL_FColor dw_with_alpha(SDL_FColor c, float a) {
    c.a = a;
    return c;
}

static inline float dw_clampf(float v, float lo, float hi) {
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

static inline bool dw_rect_contains(DwRect r, float px, float py) {
    return px >= r.x && px < (r.x + r.w) && py >= r.y && py < (r.y + r.h);
}

/* Neutral graphite chrome: color is reserved for disk data and safety warnings */
#define COL_BG_WINDOW        dw_rgba_hex(0x1B1B1EFFu)
#define COL_BG_CANVAS        dw_rgba_hex(0x141416FFu)
#define COL_BG_TRACK         dw_rgba_hex(0x141416FFu)
#define COL_BG_PANEL         dw_rgba_hex(0x1B1B1EFFu)
#define COL_BG_CARD          dw_rgba_hex(0x232327FFu)
#define COL_BG_CARD_HOVER    dw_rgba_hex(0x2A2A2FFFu)
#define COL_BG_CARD_SELECTED dw_rgba_hex(0x313137FFu)
#define COL_BG_CONTROL       dw_rgba_hex(0x2E2E33FFu)
#define COL_BG_CONTROL_HOVER dw_rgba_hex(0x3A3A40FFu)
#define COL_BG_TRASH_BTN     dw_rgba_hex(0x2E2E33FFu)
#define COL_BG_TRASH_HOVER   dw_rgba_hex(0x3A3A40FFu)
#define COL_BG_RESCAN        dw_rgba_hex(0x28282CFFu)
#define COL_BG_RESCAN_HOVER  dw_rgba_hex(0x343439FFu)
#define COL_BG_MODAL         dw_rgba_hex(0x232327FFu)
#define COL_BG_MODAL_TARGET  dw_rgba_hex(0x18181BFFu)
#define COL_BG_SCRIM         dw_rgba_hex(0x000000A6u)
#define COL_BG_DIR_HEADER    dw_rgba_hex(0x1B1B1EEEu)
#define COL_BG_DIR_HDR_HOV   dw_rgba_hex(0x313137F2u)

/* Translucent subtle hairlines */
#define COL_HAIRLINE_REST    dw_rgba_hex(0xFFFFFF0Fu) /* rgba(255,255,255,0.06) */
#define COL_HAIRLINE_HOVER   dw_rgba_hex(0xFFFFFF1Fu) /* rgba(255,255,255,0.12) */
#define COL_SPECULAR_TOP     dw_rgba_hex(0xFFFFFF08u) /* rgba(255,255,255,0.03) */
#define COL_TICK_DIVIDER     dw_rgba_hex(0xFFFFFF14u) /* rgba(255,255,255,0.08) */
#define COL_BORDER_GROOVE    dw_rgba_hex(0x0E0E10FFu)
#define COL_SCROLL_THUMB     dw_rgba_hex(0x4A4A50FFu)
#define COL_TREE_LINE        dw_rgba_hex(0x4B4B52FFu)

/* Typography */
#define COL_TEXT_PRIMARY     dw_rgba_hex(0xECECEEFFu)
#define COL_TEXT_SECONDARY   dw_rgba_hex(0xA9A9B0FFu)
#define COL_TEXT_MUTED       dw_rgba_hex(0x8C8C94FFu)
#define COL_TEXT_TILE_LIGHT  dw_rgba_hex(0xF5F5F6FFu)
#define COL_TEXT_TILE_DARK   dw_rgba_hex(0x111113FFu)
#define COL_ACCENT_FOCUS     dw_rgba_hex(0xC9C9CFFFu)
#define COL_ACCENT_DANGER    dw_rgba_hex(0xFF7D75FFu)

/* Soft & solid crimson permanent delete tokens */
#define COL_DELETE_BG        dw_rgba_hex(0x3A1C20FFu)
#define COL_DELETE_BG_HOVER  dw_rgba_hex(0x522329FFu)
#define COL_DELETE_FG        dw_rgba_hex(0xFF7D75FFu)
#define COL_CTA_DELETE_BG    dw_rgba_hex(0xC23030FFu)
#define COL_CTA_DELETE_HOVER dw_rgba_hex(0xD43B3BFFu)
#define COL_CTA_DELETE_FG    dw_rgba_hex(0xFFFFFFFFu)

/* Refreshed non-muddy semantic tier tokens */
#define COL_L1_SAFE_TILE     dw_rgba_hex(0x1D9B84FFu)
#define COL_L1_SAFE_FG       dw_rgba_hex(0x3DD1B7FFu)
#define COL_L1_SAFE_BG       dw_rgba_hex(0x14332EFFu)

#define COL_L1_CAUTION_TILE  dw_rgba_hex(0xD49A2AFFu)
#define COL_L1_CAUTION_FG    dw_rgba_hex(0xF0C45AFFu)
#define COL_L1_CAUTION_BG    dw_rgba_hex(0x332714FFu)

#define COL_L1_REVIEW_TILE   dw_rgba_hex(0xC86446FFu)
#define COL_L1_REVIEW_FG     dw_rgba_hex(0xF29574FFu)
#define COL_L1_REVIEW_BG     dw_rgba_hex(0x341E17FFu)

#define COL_L1_PROT_TILE     dw_rgba_hex(0x4A4A52FFu)
#define COL_L1_PROT_FG       dw_rgba_hex(0xB4B4BCFFu)
#define COL_L1_PROT_BG       dw_rgba_hex(0x28282CFFu)

/* Recent lens legend dots, equal to the age stops in src/cushion.c */

/* Cleanup lens legend dots, equal to the tier colors in src/cushion.c */
#define COL_L1_SAFE_DATA     dw_rgba_hex(0x22D3A6FFu)
#define COL_L1_CAUTION_DATA  dw_rgba_hex(0xFFB648FFu)
#define COL_L1_REVIEW_DATA   dw_rgba_hex(0xFF705DFFu)
#define COL_L1_PROT_DATA     dw_rgba_hex(0x62708FFFu)
#define COL_BAR_FILL         dw_rgba_hex(0x63636BFFu)

/* Lens 3 APFS & Telemetry accents */
#define COL_L3_CLONE_FG      dw_rgba_hex(0x52CCF0FFu)
#define COL_L3_SPARSE_FG     dw_rgba_hex(0xB09AE8FFu)
#define COL_L3_SPARSE_BG     dw_rgba_hex(0x251E38FFu)
#define COL_HIDDEN_AMETHYST  dw_rgba_hex(0x6E5B9EFFu)

/* ============================================================================
 * 2. Portable C17 String, Formatting, And Color Math Helpers
 * ============================================================================ */

static void dw_copy_str(char *dst, size_t dst_cap, const char *src) {
    if (dst == NULL || dst_cap == 0u) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    if (dst == src) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_cap) {
        n = dst_cap - 1u;
    }
    memmove(dst, src, n);
    dst[n] = '\0';
}

static bool dw_str_contains_ci(const char *haystack, const char *needle) {
    if (needle == NULL || needle[0] == '\0') {
        return true;
    }
    if (haystack == NULL || haystack[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h != '\0'; ++h) {
        size_t i = 0u;
        while (i < nlen && h[i] != '\0') {
            int ca = tolower((unsigned char)h[i]);
            int cb = tolower((unsigned char)needle[i]);
            if (ca != cb) {
                break;
            }
            ++i;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool dw_ends_with_ci(const char *str, const char *suffix) {
    if (str == NULL || suffix == NULL) {
        return false;
    }
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen) {
        return false;
    }
    const char *p = str + (slen - suflen);
    for (size_t i = 0u; i < suflen; ++i) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) {
            return false;
        }
    }
    return true;
}

static void dw_format_u64_commas(uint64_t val, char *out, size_t cap) {
    char raw[32];
    int len = snprintf(raw, sizeof(raw), "%llu", (unsigned long long)val);
    if (len <= 0 || out == NULL || cap == 0u) {
        if (out != NULL && cap > 0u) {
            out[0] = '\0';
        }
        return;
    }
    size_t pos = 0u;
    for (int i = 0; i < len && pos + 1u < cap; ++i) {
        int rem = len - i;
        if (i > 0 && (rem % 3) == 0 && pos + 1u < cap) {
            out[pos++] = ',';
        }
        out[pos++] = raw[i];
    }
    out[pos] = '\0';
}

static void dw_format_compact_count(uint64_t val, char *out, size_t cap) {
    if (out == NULL || cap == 0u) {
        return;
    }
    if (val >= 1000000000ull) {
        (void)snprintf(out, cap, "%.1fB", (double)val / 1000000000.0);
    } else if (val >= 10000000ull) {
        (void)snprintf(out, cap, "%.1fM", (double)val / 1000000.0);
    } else if (val >= 1000000ull) {
        (void)snprintf(out, cap, "%.2fM", (double)val / 1000000.0);
    } else if (val >= 10000ull) {
        (void)snprintf(out, cap, "%.1fk", (double)val / 1000.0);
    } else {
        dw_format_u64_commas(val, out, cap);
    }
}

static bool dw_str_eq_ci(const char *a, const char *b) {
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int dw_str_cmp_ci(const char *a, const char *b) {
    if (a == NULL && b == NULL) return 0;
    if (a == NULL) return -1;
    if (b == NULL) return 1;
    while (*a != '\0' && *b != '\0') {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) {
            return (ca < cb) ? -1 : 1;
        }
        ++a;
        ++b;
    }
    if (*a == '\0' && *b == '\0') return 0;
    return (*a == '\0') ? -1 : 1;
}

/* A backslash separates folders only on Windows. Everywhere else it is a letter like any other. */
static inline bool ui_is_path_sep(char c) {
#if defined(_WIN32)
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

static bool ui_paths_equal(const char *a, const char *b) {
    if (a == NULL || b == NULL || a[0] == '\0' || b[0] == '\0') {
        return false;
    }
    size_t la = strlen(a);
    size_t lb = strlen(b);
    while (la > 1u && ui_is_path_sep(a[la - 1u])) {
        la--;
    }
    while (lb > 1u && ui_is_path_sep(b[lb - 1u])) {
        lb--;
    }
    return la == lb && memcmp(a, b, la) == 0;
}

/* True for dir itself and everything below it. */
static bool ui_path_is_within(const char *path, const char *dir) {
    if (dir[0] == '\0') {
        return false;
    }
    size_t n = strlen(dir);
    while (n > 0u && ui_is_path_sep(dir[n - 1u])) {
        --n;
    }
    return strncmp(path, dir, n) == 0 && (path[n] == '\0' || ui_is_path_sep(path[n]));
}

static bool dw_is_generic_dirname(const char *name) {
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    static const char *const k_generic[] = {
        "0", "1", "2", "data", "vms", "build", "dist", "zips",
        "target", "node_modules", "cache", "caches", "projects",
        "sessions", "conversations", "worktrees", "logs", "tmp",
        "temp", "images", "frames", "models", "debug", "release",
        "bin", "lib", "app", "src", "out", "output", "blobs",
        "objects", "packages", "store"
    };
    size_t cnt = sizeof(k_generic) / sizeof(k_generic[0]);
    for (size_t i = 0u; i < cnt; ++i) {
        if (dw_str_eq_ci(name, k_generic[i])) {
            return true;
        }
    }
    return false;
}

static void ui_format_tile_display_name(const DwTree *tree,
                                        DwNodeId node_id,
                                        DwNodeId zoom_root,
                                        char *out,
                                        size_t cap) {
    if (out == NULL || cap == 0u) {
        return;
    }
    out[0] = '\0';
    if (tree == NULL || node_id >= tree->count) {
        return;
    }
    const char *name = dw_tree_node_name(tree, node_id);
    if (name == NULL) {
        return;
    }
    if (!dw_is_generic_dirname(name)) {
        dw_copy_str(out, cap, name);
        return;
    }
    DwNodeId p = dw_tree_parent(tree, node_id);
    const char *chosen_parent = NULL;
    const char *first_parent = NULL;
    for (int hop = 0; hop < 4 && p != DW_NODE_NONE && p != zoom_root && p != 0u && p < tree->count; ++hop) {
        const char *pname = dw_tree_node_name(tree, p);
        if (pname != NULL && pname[0] != '\0') {
            if (first_parent == NULL) {
                first_parent = pname;
            }
            if (!dw_is_generic_dirname(pname)) {
                chosen_parent = pname;
                break;
            }
        }
        p = dw_tree_parent(tree, p);
    }
    if (chosen_parent == NULL) {
        chosen_parent = first_parent;
    }
    if (chosen_parent != NULL && chosen_parent[0] != '\0') {
        (void)snprintf(out, cap, "%s / %s", chosen_parent, name);
    } else {
        dw_copy_str(out, cap, name);
    }
}

/* Opaque color from the canvas palette (0xAABBGGRR). */
static SDL_FColor ui_canvas_color(uint32_t px) {
    SDL_FColor c;
    c.r = (float)(px & 0xFFu) / 255.0f;
    c.g = (float)((px >> 8) & 0xFFu) / 255.0f;
    c.b = (float)((px >> 16) & 0xFFu) / 255.0f;
    c.a = 1.0f;
    return c;
}

static const char *ui_kind_name(int file_type) {
    switch (file_type) {
        case DW_FTYPE_CODE:     return "Code";
        case DW_FTYPE_BINARY:   return "Binaries";
        case DW_FTYPE_MEDIA:    return "Media";
        case DW_FTYPE_ARCHIVE:  return "Archives";
        case DW_FTYPE_DATABASE: return "Databases";
        case DW_FTYPE_MODEL:    return "Models";
        case DW_FTYPE_DOCS:     return "Docs";
        default:                return "Other";
    }
}

static const char *dw_path_basename(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return "";
    }
    const char *last = path;
    for (const char *p = path; *p != '\0'; ++p) {
        if (ui_is_path_sep(*p) && p[1] != '\0') {
            last = p + 1;
        }
    }
    return last;
}

static float dw_srgb_to_linear(float c) {
    if (c <= 0.04045f) {
        return c / 12.92f;
    }
    return powf((c + 0.055f) / 1.055f, 2.4f);
}

/* Calibrated against v2 sleek cushion texture mean intensity (~0.895). */
static float dw_tile_shaded_luminance(SDL_FColor base) {
    float r = dw_srgb_to_linear(dw_clampf(base.r * 0.89f, 0.0f, 1.0f));
    float g = dw_srgb_to_linear(dw_clampf(base.g * 0.89f, 0.0f, 1.0f));
    float b = dw_srgb_to_linear(dw_clampf(base.b * 0.89f, 0.0f, 1.0f));
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

static void dw_tier_colors(DwSafetyTier tier,
                           SDL_FColor *out_tile,
                           SDL_FColor *out_fg,
                           SDL_FColor *out_bg,
                           const char **out_short_label) {
    switch (tier) {
        case DW_SAFETY_SAFE_REGENERABLE:
            if (out_tile) *out_tile = COL_L1_SAFE_TILE;
            if (out_fg) *out_fg = COL_L1_SAFE_FG;
            if (out_bg) *out_bg = COL_L1_SAFE_BG;
            if (out_short_label) *out_short_label = "Safe";
            break;
        case DW_SAFETY_CAUTION_REDOWNLOAD:
            if (out_tile) *out_tile = COL_L1_CAUTION_TILE;
            if (out_fg) *out_fg = COL_L1_CAUTION_FG;
            if (out_bg) *out_bg = COL_L1_CAUTION_BG;
            if (out_short_label) *out_short_label = "Caution";
            break;
        case DW_SAFETY_REVIEW_STATE:
            if (out_tile) *out_tile = COL_L1_REVIEW_TILE;
            if (out_fg) *out_fg = COL_L1_REVIEW_FG;
            if (out_bg) *out_bg = COL_L1_REVIEW_BG;
            if (out_short_label) *out_short_label = "Review";
            break;
        case DW_SAFETY_PROTECTED_NOVEL:
        default:
            if (out_tile) *out_tile = COL_L1_PROT_TILE;
            if (out_fg) *out_fg = COL_L1_PROT_FG;
            if (out_bg) *out_bg = COL_L1_PROT_BG;
            if (out_short_label) *out_short_label = "Your Files";
            break;
    }
}

static void dw_wt_status_colors(DwWorktreeStatus status,
                                SDL_FColor *out_stripe,
                                SDL_FColor *out_fg,
                                SDL_FColor *out_bg,
                                const char **out_label) {
    switch (status) {
        case DW_WT_SAFE_REMOVE:
            if (out_stripe) *out_stripe = COL_L1_SAFE_TILE;
            if (out_fg) *out_fg = COL_L1_SAFE_FG;
            if (out_bg) *out_bg = COL_L1_SAFE_BG;
            if (out_label) *out_label = "Safe";
            break;
        case DW_WT_NEEDS_DECISION:
            if (out_stripe) *out_stripe = COL_L1_REVIEW_TILE;
            if (out_fg) *out_fg = COL_L1_REVIEW_FG;
            if (out_bg) *out_bg = COL_L1_REVIEW_BG;
            if (out_label) *out_label = "Review";
            break;
        case DW_WT_KEEP_ACTIVE:
        default:
            if (out_stripe) *out_stripe = COL_L1_PROT_TILE;
            if (out_fg) *out_fg = COL_L1_PROT_FG;
            if (out_bg) *out_bg = COL_L1_PROT_BG;
            if (out_label) *out_label = "Keep Active";
            break;
    }
}

/* ============================================================================
 * 3. Application State And Interactive Geometry Types
 * ============================================================================ */

typedef enum DwInspectorTab {
    DW_TAB_QUICK_WINS = DW_UI_TAB_QUICK_WINS,
    DW_TAB_RECENT     = DW_UI_TAB_RECENT,
    DW_TAB_WORKTREES  = DW_UI_TAB_WORKTREES
} DwInspectorTab;

typedef enum DwCulpritFilter {
    DW_CFILT_ALL     = 0,
    DW_CFILT_SAFE    = 1,
    DW_CFILT_AI      = 2,
    DW_CFILT_VM      = 3,
    DW_CFILT_REVIEW  = 4,
    DW_CFILT_COUNT   = 5
} DwCulpritFilter;

/* Inspector filter row: every DwCulpritFilter plus Recent Additions in the last slot. */
#define DW_INSP_FILTERS       6
#define DW_INSP_FILTER_RECENT 5
#define DW_LENS_CHIPS_MAX     DW_FTYPE_COUNT

typedef struct DwLensChip {
    char label[64];
    SDL_FColor dot_color;
    DwRect rect;
    bool clickable;
    bool active;
    int kind;   /* 0 = Cleanup tier, 1 = Recent window, 3 = Kinds file type */
    int value;  /* DwSafetyTier / DwAgeWindow / DwFileTypeGroup */
} DwLensChip;

typedef struct DwQuickWinRow {
    bool is_group;
    bool is_child_of_expanded;
    uint16_t rule_id;
    uint32_t culprit_idx;
    uint32_t group_count;
    uint32_t removable_count; /* Group members Trash All may touch. Running and protected ones do not count */
    uint64_t total_bytes;
    uint64_t private_bytes;
    DwSafetyTier safety_tier;
    DwCulpritCategory category;
    bool any_running;
    char title[128];
    char reason[DW_REASON_MAX];
} DwQuickWinRow;

typedef struct DwRecentItem {
    DwNodeId node_id;
    uint64_t bytes;
    uint64_t private_bytes;
    int64_t growth_delta;
    int64_t age_sec;
    DwSafetyTier safety_tier;
    bool is_dir;
    char name[128];
    char rel_path[256];
} DwRecentItem;

typedef struct DwRingArc {
    DwNodeId node_id;
    uint16_t ring_depth;
    float a0;
    float a1;
    float r_in;
    float r_out;
    uint64_t bytes;
    SDL_FColor color; /* Middle of the wedge. The inner edge is a little darker, the rim lighter */
    bool dimmed;
    bool is_dir;
    bool is_other_slice;
    uint32_t other_count;
} DwRingArc;

/* One visible Folder Tree row. */
typedef struct DwListRow {
    DwNodeId node_id;
    float y;            /* Position and height in the list: long names make a row taller */
    float h;
    uint64_t bytes;
    int64_t age_sec;
    uint32_t file_count;
    uint16_t depth;
    DwSafetyTier safety_tier;
    uint16_t guides;    /* Bit n: the tree line of level n continues below this row */
    bool last_child;
    bool is_dir;
    bool dimmed;
    bool has_children;
    bool expanded;
    bool protect_known; /* is_protected is resolved the first time the row is drawn */
    bool is_protected;
    const char *name;   /* Points into the tree, valid until the next scan */
} DwListRow;

/* One bit per DwNodeId. */
typedef struct DwNodeBits {
    uint8_t *bits;
    uint32_t cap;
} DwNodeBits;

typedef struct DwActionPopover {
    bool open;
    DwNodeId node_id;
    int culprit_index;
    bool is_dir;
    DwRect card_rect;
    DwRect close_rect;
    DwRect btn_open;
    DwRect btn_reveal;
    DwRect btn_copy;
    DwRect btn_trash;
    DwRect btn_delete;
    bool has_open;
    float anchor_x;
    float anchor_y;
} DwActionPopover;

typedef enum DwModalKind {
    DW_MODAL_NONE               = 0,
    DW_MODAL_TRASH_NODE         = 1,
    DW_MODAL_DELETE_PERMANENT   = 2,
    DW_MODAL_PRUNE_WORKTREE     = 3,
    DW_MODAL_TRASH_WT_ARTIFACT  = 4,
    DW_MODAL_DELETE_WT_ARTIFACT = 5,
    DW_MODAL_BATCH_TRASH_GROUP  = 6,
    DW_MODAL_BATCH_DELETE_GROUP = 7
} DwModalKind;

typedef enum DwToastLevel {
    DW_TOAST_SUCCESS = 0,
    DW_TOAST_INFO    = 1,
    DW_TOAST_ERROR   = 2
} DwToastLevel;

typedef enum DwPostStage {
    DW_POST_STAGE_IDLE         = 0,
    DW_POST_STAGE_SNAPSHOT     = 1,
    DW_POST_STAGE_WORKTREES    = 2,
    DW_POST_STAGE_CLASSIFY     = 3,
    DW_POST_STAGE_FAST_CLASSIFY = 4
} DwPostStage;

/* Legend totals of one folder. node is DW_NODE_NONE while empty. */
typedef struct DwScopeTotals {
    DwNodeId node;
    uint64_t tier[DW_SAFETY_COUNT];
    uint64_t age[4];
    uint64_t ftype[DW_FTYPE_COUNT];
} DwScopeTotals;

typedef struct DwPostScanJob {
    SDL_Mutex *mutex;
    SDL_Thread *thread;
    bool running;
    bool worktrees_applied;
    bool finished;

    DW_ATOMIC_I32 cancel;
    DW_ATOMIC_U32 wt_done;
    DW_ATOMIC_U32 wt_total;
    DwPostStage stage;

    /* Immutable snapshot of inputs captured before spawning worker */
    const DwTree *src_tree;
    uint32_t node_count;
    char snapshot_db_path[DW_PATH_MAX];
    char mount_point[DW_PATH_MAX];
    bool is_apfs;
    bool is_imported;
    bool auto_save_snapshot;
    bool screenshot_mode;
    DwAgeWindow age_window;

    /* Staged results written by worker under mutex, consumed by main thread */
    bool has_apfs;
    DwApfsSnapshotInfo *ready_apfs;
    uint32_t ready_apfs_count;

    bool has_growth;
    DwGrowthMap *ready_growth;
    int64_t ready_growth_baseline_epoch;
    DwSnapshotDiffSummary ready_diff_summary;

    bool has_worktrees;
    DwWorktreeList ready_worktrees;

    bool has_culprits;
    bool ready_verified;           /* Git was asked about these results. False for the quick first pass */
    DwCulpritList ready_culprits;
    uint16_t *ready_class; /* One entry per node */
    uint64_t ready_tier_bytes[DW_SAFETY_COUNT];
    uint64_t ready_age_bytes[4];
    uint64_t ready_ftype_bytes[DW_FTYPE_COUNT];
    uint32_t ready_safe_count;
    DwNodeId home_node;            /* Home inside the scanned tree, or DW_NODE_NONE */
    DwScopeTotals ready_home;
} DwPostScanJob;

static inline int32_t ui_atomic_load_i32(const DW_ATOMIC_I32 *p) {
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    return *p;
#else
    return atomic_load_explicit(p, memory_order_acquire);
#endif
}

static inline void ui_atomic_store_i32(DW_ATOMIC_I32 *p, int32_t v) {
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    *p = v;
#else
    atomic_store_explicit(p, v, memory_order_release);
#endif
}

static inline uint32_t ui_atomic_load_u32(const DW_ATOMIC_U32 *p) {
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    return *p;
#else
    return atomic_load_explicit(p, memory_order_acquire);
#endif
}

static inline void ui_atomic_store_u32(DW_ATOMIC_U32 *p, uint32_t v) {
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    *p = v;
#else
    atomic_store_explicit(p, v, memory_order_release);
#endif
}

typedef struct DwBreadcrumbSeg {
    DwNodeId node_id;
    DwNodeId target_id;
    char label[DW_LABEL_MAX];
    char size_label[32];
    DwRect rect;
    bool is_ellipsis;
    bool is_terminal;
} DwBreadcrumbSeg;

typedef struct DwContextMenu {
    bool open;
    float x;
    float y;
    float w;
    float h;
    DwNodeId node_id;
    int culprit_index;
    int hover_item;
} DwContextMenu;

typedef struct DwSafetyModal {
    DwModalKind kind;
    DwNodeId node_id;
    int item_index;
    uint16_t batch_rule_id;
    uint32_t batch_count;
    uint32_t batch_skipped;     /* Group members left out as protected or running */
    DwNodeId *batch_nodes;
    uint32_t batch_node_count;
    DwSafetyTier tier;
    bool is_process_running;
    bool is_permanent;
    char owning_process[64];
    char title[128];
    char path[DW_PATH_MAX];
    char reason[DW_REASON_MAX + 64u];
    char confirm_label[64];
    uint64_t physical_bytes;    /* Bytes on disk that leave the folder */
    uint64_t reclaimable_bytes; /* Estimate of what the volume gets back: blocks no clone or snapshot shares */
    bool reclaim_known;
    uint32_t file_count;
    DwRect card_rect;
    DwRect cancel_rect;
    DwRect trash_alt_rect;
    DwRect confirm_rect;
} DwSafetyModal;

typedef struct DwToast {
    bool active;
    char message[DW_LABEL_MAX + 160];
    DwToastLevel level;
    double expires_at;
} DwToast;

#define DW_VIEW_TABS 3

typedef struct DwUiRegions {
    /* Toolbar (single row) */
    DwRect toolbar;
    DwRect root_track;
    DwRect root_btns[3];     /* Macintosh HD | Home (~) | Open... */
    DwRect nav_back_btn;
    DwRect nav_fwd_btn;
    DwRect breadcrumb_bar;
    DwRect view_track;
    DwRect view_btns[DW_VIEW_TABS]; /* Treemap | Rings | Layers */
    DwRect insp_track;
    DwRect insp_btns[2];     /* Cleanup | Worktrees */
    DwRect search_box;
    DwRect search_clear;
    DwRect rescan_btn;

    /* Left pane: Folder Tree */
    DwRect workspace;
    DwRect tree_pane;
    DwRect list_hdr_rect;
    DwRect list_col_hdrs[4]; /* Name | Size | % | Modified */
    DwRect list_body_rect;
    DwRect list_sb_track;
    DwRect list_sb_thumb;

    /* Right pane: lens control, legend, and the Treemap or Rings canvas */
    DwRect lens_bar;
    DwRect lens_btns[3];     /* Kinds | Cleanup | Recent */
    DwRect pill_snapshots;
    bool show_snapshots_pill;
    DwRect pill_fda;
    bool show_fda_pill;
    DwRect diff_track;
    DwRect diff_btn_age;
    DwRect diff_btn_diff;
    bool show_diff_toggle;
    DwRect treemap_well;
    DwRect treemap_inner;
    DwRect scan_cancel_btn;

    /* Right pane while the Cleanup or Worktrees inspector covers the canvas */
    bool show_inspector;
    DwRect inspector;
    DwRect insp_close_btn;
    DwRect scope_btn_folder;
    DwRect scope_btn_disk;
    bool show_scope_bar;
    DwRect filter_pills[DW_INSP_FILTERS];
    DwRect list_rect;
    DwRect scrollbar_track;
    DwRect scrollbar_thumb;
    DwRect empty_reset_btn;

    DwRect statusbar;
} DwUiRegions;

/* ---- Layers view state. The code calls a layer a platter, after the disk part it is drawn as. ---- */

#define DW_PLAT_CALLOUTS 9
#define DW_PLAT_PRESETS 3
#define DW_PLAT_STILL_SAMPLES 16u

/* Folder name beside the stack, tied to one point on a platter */
typedef struct DwPlatCallout {
    DwNodeId node;
    DwPlatterRect rect;
    char line[2][128];
    int lines;
    DwFontSize size;
    char sub[48];
    float text_w;
    bool anchored;
    float u;
    float r;
    uint32_t platter;
    float ax;            /* Anchor and label position on screen */
    float ay;
    float y;
    float alpha;
} DwPlatCallout;

typedef struct DwPlattersUi {
    DwPlatterScene scene;
    SDL_Texture *tex;
    int tex_w;
    int tex_h;
    bool valid;               /* The layout matches the folder, lens and pane size */
    float layout_radius;
    DwPlatterView drawn;      /* What the current picture shows */
    uint32_t drawn_w;
    uint32_t drawn_h;
    float quality;            /* Render scale while something moves */
    float render_ms;
    bool busy;                /* More frames are needed */

    DwPlatterCamera cam;
    DwPlatterCamera from;     /* Preset transition */
    DwPlatterCamera to;
    float tween;              /* 0..1, 1 = no transition running */
    float tween_seconds;
    float aspect;
    float stack_gap;          /* Preset distances, chosen so the stack fills the pane */
    float spread_gap;
    float spin;               /* Leftover turn after a drag, radians per second */
    double last_time;
    bool opened;

    DwNodeId focus_node;
    DwPlatterRect focus_rect;
    bool has_focus;
    float focus_amount;
    int solo;                 /* Period shown alone while its label is hovered, or -1 */
    int pinned;               /* Period kept alone after a click, or -1 */
    int hot;                  /* Platter under the pointer, or -1 */
    int hot_next;             /* Platter that takes over once the pointer has rested on it */
    double hot_since;
    float visible[DW_PLATTER_COUNT];
    float active[DW_PLATTER_COUNT]; /* 1 = drawn as one solid disc */

    DwNodeId hover_node;
    DwPlatterRect hover_rect;
    uint32_t hover_platter; /* DW_PLATTER_COUNT for a column through all platters */
    bool hover_ok;
    bool hover_is_dir;
    uint32_t hover_tile;

    bool pressed;
    bool dragged;
    int press_clicks;
    float press_x;
    float press_y;
    float last_x;
    float last_y;
    double last_move;

    DwRect preset_track;
    DwRect preset_btns[DW_PLAT_PRESETS];
    DwRect period_rects[DW_PLATTER_COUNT];
    float period_y[DW_PLATTER_COUNT];
    DwPlatCallout callouts[DW_PLAT_CALLOUTS];
    int callout_n;
    float callout_w;
    int callout_platter;      /* Platter the callouts describe, or -1 for the whole folder */
    DwRect show_all_btn;      /* Only while one platter is pinned */
} DwPlattersUi;

/* ---- Launch screen: where to scan ---- */

#define DW_PICK_COUNT 3

typedef enum DwPickRow {
    DW_PICK_HOME   = 0,
    DW_PICK_DISK   = 1,
    DW_PICK_FOLDER = 2
} DwPickRow;

typedef struct DwPicker {
    bool open;
    int sel;                          /* DwPickRow */
    char size[DW_PICK_COUNT][32];     /* From the newest saved scan, empty when there is none */
    char scanned[DW_PICK_COUNT][32];
    uint64_t disk_total;
    uint64_t disk_free;
    double disk_read_at;
    DwRect rows[DW_PICK_COUNT];
    DwRect start_btn;
} DwPicker;

typedef struct DwUiApp {
    SDL_Window *window;
    SDL_Renderer *renderer;
    DwFontManager *fonts;
    Uint32 open_folder_event;

    int win_w;                /* Layout size: window points divided by the zoom */
    int win_h;
    float scale;              /* Pixels per layout point: display scale times zoom */
    float zoom;
    int zoom_step;            /* 0 = 100%, up to DW_ZOOM_STEPS - 1 */
    double zoom_hud_until;
    int zoom_base_w;          /* Window size before zooming in had to enlarge it, or 0 */
    int zoom_base_h;
    int zoom_grown_w;
    int zoom_grown_h;
    DwPicker picker;
    bool running;
    bool screenshot_mode;
    bool auto_save_snapshot;
    bool use_cache;
    bool save_cache;
    uint32_t thread_count;    /* Scanner workers, 0 = automatic */
    char snapshot_db_path[DW_PATH_MAX];
    char cache_dir[DW_PATH_MAX];

    /* Core data */
    DwTree tree;
    bool tree_initialized;
    DwScanner *scanner;
    bool scanning;
    DwScanProgressSnapshot scan_progress;
    uint64_t scan_vol_used_bytes;
    uint64_t scan_est_nodes;       /* Previous snapshot file + folder count, 0 if none */
    float scan_frac;               /* Monotonic 0..1 progress */
    double scan_eta_seconds;       /* < 0 while no estimate is available */
    double scan_entries_per_sec;   /* EMA smoothed */
    double scan_rate_time;
    uint64_t scan_rate_entries;
    uint32_t scan_attempt_gen;
    char scan_current_dir[DW_PATH_MAX];
    double scan_done_time;
    bool post_scan_complete;
    bool class_verified;           /* The tiers on screen come from the pass that asked Git */

    DwCulpritList culprits;
    DwWorktreeList worktrees;
    DwSnapshotDiffSummary diff_summary;
    DwPostScanJob post;

    /* Per-pixel Van Wijk 3D Cushion Treemap state */
    DwCushionBuffer cushion_buf;
    SDL_Texture *cushion_rt_tex;
    uint32_t cushion_tex_w;
    uint32_t cushion_tex_h;
    bool cushion_valid;
    DwNodeId cushion_hover_node;
    DwRect cushion_hover_rect;
    bool cushion_hover_valid;
    DwNodeId cushion_sel_node;
    DwRect cushion_sel_rect;
    bool cushion_sel_valid;

    DwApfsSnapshotInfo *apfs_snapshots;
    uint32_t apfs_snapshot_count;

    /* Full-tree totals */
    uint64_t tier_bytes[DW_SAFETY_COUNT];
    uint64_t age_bucket_bytes[4];
    uint64_t ftype_bytes[DW_FTYPE_COUNT];
    uint32_t safe_culprit_count;

    /* Scoped totals (reflects zoom_root when !scope_whole_disk, or root 0) */
    uint64_t scope_total_bytes;
    uint64_t scope_tier_bytes[DW_SAFETY_COUNT];
    DwScopeTotals home_totals;     /* Summed in the background so jumping Home is immediate */
    uint64_t scope_age_bytes[4];
    uint64_t scope_ftype_bytes[DW_FTYPE_COUNT];
    uint32_t scope_safe_count;
    uint64_t scope_agent_wt_bytes;
    uint32_t scope_wt_count;
    uint64_t scope_recent_7d_bytes;

    /* View & navigation state */
    char home_path[DW_PATH_MAX];
    char current_root_path[DW_PATH_MAX];
    DwNodeId zoom_root;
    DwViewMode active_view;
    DwColorLens active_lens;
    DwAgeWindow age_window;
    bool use_growth_diff;
    bool scope_whole_disk;
    DwCulpritFilter culprit_filter;
    uint32_t cfilt_counts[DW_CFILT_COUNT];
    int spotlight_tier;  /* -1 = off, 0..3 = DwSafetyTier */
    int spotlight_ftype; /* -1 = off, 0..7 = DwFileTypeGroup */
    DwInspectorTab active_tab;
    bool inspector_open; /* Cleanup or Worktrees covers the right pane */
    DwNodeId nav_hist[DW_NAV_MAX];
    int nav_count;
    int nav_pos;
    bool layout_dirty;
    bool rings_dirty;
    bool list_dirty;

    /* Selection and hover, shared by the tree, the canvas and the inspector */
    DwNodeId hover_node;
    DwNodeId selected_node;
    int hover_card_vis_idx;
    int selected_card_vis_idx;

    /* Rings state */
    DwRingArc *ring_arcs;
    uint32_t ring_arc_count;
    uint32_t ring_arc_cap;
    float ring_cx;
    float ring_cy;
    float ring_hub_r;
    float ring_max_r;
    int hover_ring_idx;
    bool hover_ring_hub;

    DwPlattersUi plat;

    /* Folder Tree state */
    DwListRow *list_rows;
    uint32_t list_row_count;
    uint32_t list_row_cap;
    DwNodeBits tree_expanded; /* Folders the user opened */
    DwNodeBits search_hits;   /* Name matches and every folder that contains one */
    float list_scroll_y;
    float list_laid_w;  /* Pane width the row heights were computed for */
    float tree_step;    /* Indent per level, smaller when deep folders are open in a narrow pane */
    float list_max_scroll_y;
    int hover_list_row;
    int list_sort_col; /* 0 = Name, 1 = Size, 2 = Share (same order as Size), 3 = Modified */
    bool list_sort_asc;
    bool dragging_list_sb;
    float list_sb_drag_off;

    /* Inspector Quick Wins (grouped rollups + children), Recent, & Worktrees */
    DwQuickWinRow *qw_rows;
    uint32_t qw_row_count;
    uint32_t qw_row_cap;
    uint16_t expanded_rule_id;

    DwRecentItem *recent_items;
    uint32_t recent_count;
    uint32_t recent_cap;

    uint32_t *filt_worktrees;
    uint32_t filt_worktree_count;
    uint32_t filt_worktree_cap;
    float scroll_y;
    float max_scroll_y;
    bool dragging_scrollbar;
    float scrollbar_drag_offset;

    /* Search box state */
    char search_query[DW_SEARCH_MAX];
    bool search_focused;
    uint32_t search_match_count;

    /* Mouse & transient overlays */
    float mouse_x;
    float mouse_y;
    DwActionPopover popover;
    DwContextMenu ctx_menu;
    DwSafetyModal modal;
    DwToast toast;

    /* Cached geometry & breadcrumbs */
    DwUiRegions reg;
    DwBreadcrumbSeg crumbs[DW_MAX_CRUMBS];
    int crumb_count;
    DwLensChip lens_chips[DW_LENS_CHIPS_MAX];
    int lens_chip_count;
} DwUiApp;

/* ============================================================================
 * 4. Smooth Anti-Aliased SDL_RenderGeometry Drawing Helpers
 * ============================================================================ */

static void ui_set_clip(DwUiApp *app, DwRect r) {
    SDL_Rect phys;
    phys.x = (int)floorf(r.x * app->scale);
    phys.y = (int)floorf(r.y * app->scale);
    phys.w = (int)ceilf(r.w * app->scale);
    phys.h = (int)ceilf(r.h * app->scale);
    if (phys.w < 0) phys.w = 0;
    if (phys.h < 0) phys.h = 0;
    (void)SDL_SetRenderClipRect(app->renderer, &phys);
}

static void ui_clear_clip(DwUiApp *app) {
    (void)SDL_SetRenderClipRect(app->renderer, NULL);
}

static void ui_fill_rect(DwUiApp *app, DwRect r, SDL_FColor col) {
    if (r.w <= 0.0f || r.h <= 0.0f || col.a <= 0.0f) {
        return;
    }
    float x0 = floorf(r.x * app->scale + 0.5f);
    float y0 = floorf(r.y * app->scale + 0.5f);
    float x1 = floorf((r.x + r.w) * app->scale + 0.5f);
    float y1 = floorf((r.y + r.h) * app->scale + 0.5f);
    if (x1 <= x0) x1 = x0 + 1.0f;
    if (y1 <= y0) y1 = y0 + 1.0f;

    SDL_Vertex v[4];
    v[0].position.x = x0; v[0].position.y = y0; v[0].color = col; v[0].tex_coord.x = 0.0f; v[0].tex_coord.y = 0.0f;
    v[1].position.x = x1; v[1].position.y = y0; v[1].color = col; v[1].tex_coord.x = 0.0f; v[1].tex_coord.y = 0.0f;
    v[2].position.x = x1; v[2].position.y = y1; v[2].color = col; v[2].tex_coord.x = 0.0f; v[2].tex_coord.y = 0.0f;
    v[3].position.x = x0; v[3].position.y = y1; v[3].color = col; v[3].tex_coord.x = 0.0f; v[3].tex_coord.y = 0.0f;
    static const int idx[6] = { 0, 1, 2, 0, 2, 3 };
    (void)SDL_RenderGeometry(app->renderer, NULL, v, 4, idx, 6);
}

static void ui_stroke_rect(DwUiApp *app, DwRect r, float thickness_log, SDL_FColor col) {
    if (r.w <= 0.0f || r.h <= 0.0f || thickness_log <= 0.0f) {
        return;
    }
    float t = thickness_log;
    ui_fill_rect(app, (DwRect){ r.x, r.y, r.w, t }, col);
    ui_fill_rect(app, (DwRect){ r.x, r.y + r.h - t, r.w, t }, col);
    ui_fill_rect(app, (DwRect){ r.x, r.y + t, t, r.h - 2.0f * t }, col);
    ui_fill_rect(app, (DwRect){ r.x + r.w - t, r.y + t, t, r.h - 2.0f * t }, col);
}

/*
 * Silky anti-aliased rounded rectangle (12 arc segments per corner = 52 perimeter
 * vertices plus a 1px physical outer alpha-feather fringe, single draw call).
 */
static void ui_fill_rounded_rect(DwUiApp *app, DwRect r, float radius_log, SDL_FColor col) {
    if (r.w <= 0.0f || r.h <= 0.0f || col.a <= 0.0f) {
        return;
    }
    float max_r = (r.w < r.h ? r.w : r.h) * 0.5f;
    float rad = dw_clampf(radius_log, 0.0f, max_r);
    if (rad < 0.75f) {
        ui_fill_rect(app, r, col);
        return;
    }

    enum { SEGS = 12, RING_N = 4 * (SEGS + 1) };
    SDL_Vertex verts[1 + RING_N * 2];
    int indices[RING_N * 9];

    float x0 = r.x * app->scale;
    float y0 = r.y * app->scale;
    float x1 = (r.x + r.w) * app->scale;
    float y1 = (r.y + r.h) * app->scale;
    float rr = rad * app->scale;
    float aa = 1.0f;
    float r_in = (rr > 0.5f) ? (rr - 0.5f) : rr;
    float r_out = r_in + aa;

    verts[0].position.x = (x0 + x1) * 0.5f;
    verts[0].position.y = (y0 + y1) * 0.5f;
    verts[0].color = col;
    verts[0].tex_coord.x = 0.0f;
    verts[0].tex_coord.y = 0.0f;

    SDL_FColor edge_col = dw_with_alpha(col, 0.0f);
    const float cx[4] = { x1 - rr, x0 + rr, x0 + rr, x1 - rr };
    const float cy[4] = { y0 + rr, y0 + rr, y1 - rr, y1 - rr };

    int k = 0;
    for (int corner = 0; corner < 4; ++corner) {
        for (int s = 0; s <= SEGS; ++s) {
            float angle = -((float)corner * DW_PI_F * 0.5f) -
                          ((float)s / (float)SEGS) * (DW_PI_F * 0.5f);
            float ca = cosf(angle);
            float sa = sinf(angle);

            int in_idx = 1 + k;
            int out_idx = 1 + RING_N + k;

            verts[in_idx].position.x = cx[corner] + ca * r_in;
            verts[in_idx].position.y = cy[corner] + sa * r_in;
            verts[in_idx].color = col;
            verts[in_idx].tex_coord.x = 0.0f;
            verts[in_idx].tex_coord.y = 0.0f;

            verts[out_idx].position.x = cx[corner] + ca * r_out;
            verts[out_idx].position.y = cy[corner] + sa * r_out;
            verts[out_idx].color = edge_col;
            verts[out_idx].tex_coord.x = 0.0f;
            verts[out_idx].tex_coord.y = 0.0f;
            k++;
        }
    }

    int ii = 0;
    for (int p = 0; p < RING_N; ++p) {
        int next = (p + 1) % RING_N;
        int i0 = 1 + p;
        int i1 = 1 + next;
        int o0 = 1 + RING_N + p;
        int o1 = 1 + RING_N + next;

        /* Solid core fan */
        indices[ii++] = 0;
        indices[ii++] = i0;
        indices[ii++] = i1;
        /* Outer 1px AA alpha-feather quad */
        indices[ii++] = i0;
        indices[ii++] = o0;
        indices[ii++] = o1;
        indices[ii++] = i0;
        indices[ii++] = o1;
        indices[ii++] = i1;
    }

    (void)SDL_RenderGeometry(app->renderer, NULL, verts, 1 + RING_N * 2, indices, ii);
}

/* Smooth anti-aliased rounded stroke (12 segments/corner + subtle outer AA feather). */
static void ui_stroke_rounded_rect(DwUiApp *app,
                                   DwRect r,
                                   float radius_log,
                                   float thickness_log,
                                   SDL_FColor col) {
    if (r.w <= 0.0f || r.h <= 0.0f || thickness_log <= 0.0f || col.a <= 0.0f) {
        return;
    }
    float max_r = (r.w < r.h ? r.w : r.h) * 0.5f;
    float rad = dw_clampf(radius_log, 0.0f, max_r);
    if (rad < 0.75f) {
        ui_stroke_rect(app, r, thickness_log, col);
        return;
    }

    enum { SEGS = 12, RING_N = 4 * (SEGS + 1) };
    /* 4 concentric rings: inner_aa (alpha 0), inner (alpha 1), outer (alpha 1), outer_aa (alpha 0) */
    SDL_Vertex verts[RING_N * 4];
    int indices[RING_N * 18];

    float x0 = r.x * app->scale;
    float y0 = r.y * app->scale;
    float x1 = (r.x + r.w) * app->scale;
    float y1 = (r.y + r.h) * app->scale;
    float rr = rad * app->scale;
    float th = thickness_log * app->scale;
    if (th < 1.0f) {
        th = 1.0f;
    }
    float aa = 0.75f;
    float r_out = rr;
    float r_in = (rr > th) ? (rr - th) : 0.0f;
    float r_in_aa = (r_in > aa) ? (r_in - aa) : 0.0f;
    float r_out_aa = r_out + aa;

    SDL_FColor fade = dw_with_alpha(col, 0.0f);
    const float cx[4] = { x1 - rr, x0 + rr, x0 + rr, x1 - rr };
    const float cy[4] = { y0 + rr, y0 + rr, y1 - rr, y1 - rr };

    int k = 0;
    for (int corner = 0; corner < 4; ++corner) {
        for (int s = 0; s <= SEGS; ++s) {
            float angle = -((float)corner * DW_PI_F * 0.5f) -
                          ((float)s / (float)SEGS) * (DW_PI_F * 0.5f);
            float ca = cosf(angle);
            float sa = sinf(angle);
            const float radii[4] = { r_in_aa, r_in, r_out, r_out_aa };
            const SDL_FColor cols[4] = { fade, col, col, fade };
            for (int ring = 0; ring < 4; ++ring) {
                int idx = k * 4 + ring;
                verts[idx].position.x = cx[corner] + ca * radii[ring];
                verts[idx].position.y = cy[corner] + sa * radii[ring];
                verts[idx].color = cols[ring];
                verts[idx].tex_coord.x = 0.0f;
                verts[idx].tex_coord.y = 0.0f;
            }
            k++;
        }
    }

    int ii = 0;
    for (int p = 0; p < RING_N; ++p) {
        int next = (p + 1) % RING_N;
        for (int band = 0; band < 3; ++band) {
            int a0 = p * 4 + band;
            int a1 = p * 4 + band + 1;
            int b0 = next * 4 + band;
            int b1 = next * 4 + band + 1;
            indices[ii++] = a0; indices[ii++] = b0; indices[ii++] = b1;
            indices[ii++] = a0; indices[ii++] = b1; indices[ii++] = a1;
        }
    }

    (void)SDL_RenderGeometry(app->renderer, NULL, verts, RING_N * 4, indices, ii);
}

static void ui_fill_circle(DwUiApp *app, float cx_log, float cy_log, float r_log, SDL_FColor col) {
    if (r_log <= 0.25f || col.a <= 0.0f) {
        return;
    }
    enum { MAX_SEGS = 64 };
    int segs = (r_log >= 24.0f) ? 64 : ((r_log >= 8.0f) ? 28 : 16);
    SDL_Vertex verts[1 + MAX_SEGS * 2];
    int indices[MAX_SEGS * 9];
    float cx = cx_log * app->scale;
    float cy = cy_log * app->scale;
    float r_in = r_log * app->scale;
    float r_out = r_in + 1.0f;
    SDL_FColor fade = dw_with_alpha(col, 0.0f);

    verts[0].position.x = cx;
    verts[0].position.y = cy;
    verts[0].color = col;
    verts[0].tex_coord.x = 0.0f;
    verts[0].tex_coord.y = 0.0f;

    for (int i = 0; i < segs; ++i) {
        float ang = ((float)i / (float)segs) * 2.0f * DW_PI_F;
        float ca = cosf(ang);
        float sa = sinf(ang);
        verts[1 + i].position.x = cx + ca * r_in;
        verts[1 + i].position.y = cy + sa * r_in;
        verts[1 + i].color = col;
        verts[1 + i].tex_coord.x = 0.0f;
        verts[1 + i].tex_coord.y = 0.0f;

        verts[1 + segs + i].position.x = cx + ca * r_out;
        verts[1 + segs + i].position.y = cy + sa * r_out;
        verts[1 + segs + i].color = fade;
        verts[1 + segs + i].tex_coord.x = 0.0f;
        verts[1 + segs + i].tex_coord.y = 0.0f;
    }

    int ii = 0;
    for (int i = 0; i < segs; ++i) {
        int next = (i + 1) % segs;
        int i0 = 1 + i;
        int i1 = 1 + next;
        int o0 = 1 + segs + i;
        int o1 = 1 + segs + next;
        indices[ii++] = 0;  indices[ii++] = i0; indices[ii++] = i1;
        indices[ii++] = i0; indices[ii++] = o0; indices[ii++] = o1;
        indices[ii++] = i0; indices[ii++] = o1; indices[ii++] = i1;
    }
    (void)SDL_RenderGeometry(app->renderer, NULL, verts, 1 + segs * 2, indices, ii);
}

/* Smooth anti-aliased annular arc wedge (Baobab / DaisyDisk sunburst ring segment). */
/*
 * Ring segment with antialiased edges on all four sides. inset0 and inset1 move the
 * two straight edges inward by a distance in points, so the gap between neighbors
 * has parallel sides at every radius. The color runs from the inner to the outer rim.
 */
static void ui_fill_wedge(DwUiApp *app, float cx_log, float cy_log, float r_in_log, float r_out_log,
                          float a0, float a1, float inset0, float inset1,
                          SDL_FColor inner, SDL_FColor outer) {
    float span = a1 - a0;
    if (r_out_log <= r_in_log + 0.5f || inner.a <= 0.0f) {
        return;
    }
    enum { MAX_SEGS = 160 };
    int segs = (int)ceilf((span * r_out_log) / 5.0f);
    if (segs < 4) segs = 4;
    if (segs > MAX_SEGS) segs = MAX_SEGS;

    /* Columns: feather, segs + 1 solid ones, feather. Rows: feather, inner, outer, feather */
    SDL_Vertex verts[(MAX_SEGS + 3) * 4];
    int indices[(MAX_SEGS + 2) * 18];

    const float cx = cx_log * app->scale;
    const float cy = cy_log * app->scale;
    const float aa = 0.85f;
    const float rin = r_in_log * app->scale;
    const float rout = r_out_log * app->scale;
    const float radii[4] = { fmaxf(rin - aa, 0.0f), rin, rout, rout + aa };
    const bool full_circle = span > 6.28f;

    for (int b = 0; b < 4; ++b) {
        const float r = fmaxf(radii[b], 1.0f);
        const float edge0 = a0 + inset0 * app->scale / r;
        const float edge1 = a1 - inset1 * app->scale / r;
        const float feather = full_circle ? 0.0f : aa / r;
        const SDL_FColor col = (b < 2) ? inner : outer;
        for (int c = 0; c < segs + 3; ++c) {
            float t = (float)(c - 1) / (float)segs;
            float ang = edge0 + dw_clampf(t, 0.0f, 1.0f) * (edge1 - edge0);
            bool solid = (b == 1 || b == 2) && c > 0 && c < segs + 2;
            if (c == 0) ang -= feather;
            if (c == segs + 2) ang += feather;
            SDL_Vertex *v = &verts[c * 4 + b];
            v->position.x = cx + cosf(ang) * radii[b];
            v->position.y = cy + sinf(ang) * radii[b];
            v->color = solid ? col : dw_with_alpha(col, 0.0f);
            v->tex_coord.x = 0.0f;
            v->tex_coord.y = 0.0f;
        }
        if (edge1 <= edge0) {
            return; /* Narrower than its own gap */
        }
    }

    int ii = 0;
    for (int c = 0; c < segs + 2; ++c) {
        for (int band = 0; band < 3; ++band) {
            int p0 = c * 4 + band;
            int q0 = p0 + 4;
            indices[ii++] = p0; indices[ii++] = q0; indices[ii++] = q0 + 1;
            indices[ii++] = p0; indices[ii++] = q0 + 1; indices[ii++] = p0 + 1;
        }
    }
    (void)SDL_RenderGeometry(app->renderer, NULL, verts, (segs + 3) * 4, indices, ii);
}

static void ui_fill_annular_wedge(DwUiApp *app, float cx, float cy, float r_in, float r_out,
                                  float a0, float a1, SDL_FColor col) {
    if (a1 - a0 > 0.001f) {
        ui_fill_wedge(app, cx, cy, r_in, r_out, a0, a1, 0.0f, 0.0f, col, col);
    }
}

static void ui_stroke_circle(DwUiApp *app,
                             float cx_log,
                             float cy_log,
                             float r_log,
                             float thickness_log,
                             SDL_FColor col) {
    if (r_log <= 1.0f || thickness_log <= 0.0f || col.a <= 0.0f) {
        return;
    }
    float rin = (r_log > thickness_log) ? (r_log - thickness_log) : 0.0f;
    ui_fill_annular_wedge(app, cx_log, cy_log, rin, r_log, 0.0f, 2.0f * DW_PI_F, col);
}

/* Straight line with a one pixel feathered edge, for small icon strokes. */
static void ui_draw_stroke(DwUiApp *app, float x0, float y0, float x1, float y1, float width, SDL_FColor col) {
    float ax = x0 * app->scale;
    float ay = y0 * app->scale;
    float bx = x1 * app->scale;
    float by = y1 * app->scale;
    float dx = bx - ax;
    float dy = by - ay;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f || col.a <= 0.0f) {
        return;
    }
    float nx = -dy / len;
    float ny = dx / len;
    float half = width * app->scale * 0.5f;
    const float off[4] = { half + 0.5f, half - 0.5f, 0.5f - half, -half - 0.5f };
    SDL_Vertex v[8];
    for (int i = 0; i < 4; ++i) {
        SDL_FColor c = col;
        if (i == 0 || i == 3) {
            c.a = 0.0f;
        }
        for (int e = 0; e < 2; ++e) {
            v[i * 2 + e].position.x = ((e == 0) ? ax : bx) + nx * off[i];
            v[i * 2 + e].position.y = ((e == 0) ? ay : by) + ny * off[i];
            v[i * 2 + e].color = c;
            v[i * 2 + e].tex_coord.x = 0.0f;
            v[i * 2 + e].tex_coord.y = 0.0f;
        }
    }
    static const int k_idx[18] = { 0, 1, 3, 0, 3, 2, 2, 3, 5, 2, 5, 4, 4, 5, 7, 4, 7, 6 };
    (void)SDL_RenderGeometry(app->renderer, NULL, v, 8, k_idx, 18);
}

/* Open chevron pointing right (dir = 1) or left (dir = -1), h tall and h / 2 wide. */
static void ui_draw_angle(DwUiApp *app, float cx, float cy, float h, float dir, float width, SDL_FColor col) {
    float q = h * 0.25f * dir;
    float r = h * 0.5f;
    ui_draw_stroke(app, cx - q, cy - r, cx + q, cy, width, col);
    ui_draw_stroke(app, cx + q, cy, cx - q, cy + r, width, col);
}

static void ui_draw_cross(DwUiApp *app, DwRect box, float size, SDL_FColor col) {
    float cx = box.x + box.w * 0.5f;
    float cy = box.y + box.h * 0.5f;
    float r = size * 0.5f;
    ui_draw_stroke(app, cx - r, cy - r, cx + r, cy + r, 1.4f, col);
    ui_draw_stroke(app, cx - r, cy + r, cx + r, cy - r, 1.4f, col);
}

/* ============================================================================
 * Whole Labels: a name is shown in full or not at all
 * ============================================================================ */

#define DW_FIT_LINES 16

typedef struct DwFitText {
    DwFontSize size;
    int lines;
    float w;                               /* Widest line */
    uint32_t at[DW_FIT_LINES];             /* Start of each line in text */
    char text[DW_PATH_MAX + DW_FIT_LINES]; /* Lines, each ending in a zero byte */
} DwFitText;

static const char *ui_fit_line(const DwFitText *t, int i) {
    return t->text + t->at[i];
}

static void ui_fit_single(DwFitText *t, DwFontSize size, float w, const char *text) {
    t->size = size;
    t->lines = 1;
    t->w = w;
    t->at[0] = 0u;
    dw_copy_str(t->text, sizeof(t->text), text);
}

static const DwFontSize k_font_steps[DW_FONT_SIZE_COUNT] = {
    DW_FONT_16, DW_FONT_15, DW_FONT_14, DW_FONT_13, DW_FONT_12, DW_FONT_11, DW_FONT_10, DW_FONT_9
};

static int ui_font_step(DwFontSize size) {
    for (int i = 0; i < DW_FONT_SIZE_COUNT; ++i) {
        if (k_font_steps[i] == size) {
            return i;
        }
    }
    return 4;
}

/* Bytes of text that fit in max_w, ending after a separator when there is one. */
static size_t ui_line_break(DwUiApp *app, DwFontStyle style, DwFontSize size, const char *text, float max_w) {
    size_t len = strlen(text);
    if (dw_font_measure_width(app->fonts, style, size, text) <= max_w) {
        return len;
    }
    char buf[DW_PATH_MAX];
    if (len >= sizeof(buf)) {
        len = sizeof(buf) - 1u;
    }
    size_t lo = 0u;
    size_t hi = len;
    while (lo + 1u < hi) {
        size_t mid = (lo + hi) / 2u;
        memcpy(buf, text, mid);
        buf[mid] = '\0';
        if (dw_font_measure_width(app->fonts, style, size, buf) <= max_w) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    size_t cut = lo;
    while (cut > 0u && ((unsigned char)text[cut] & 0xC0u) == 0x80u) {
        cut--; /* Never split a UTF-8 character */
    }
    for (size_t i = cut; i > cut / 3u && i > 1u; --i) {
        char c = text[i - 1u];
        if (c == ' ' || c == '-' || c == '_' || c == '.' || c == '/' || c == ',') {
            return i;
        }
    }
    return cut;
}

/*
 * Fit text into max_w: first on one line, stepping the size down from max to min,
 * then wrapped over up to max_lines lines. Returns false when even that is too
 * narrow, and the caller then leaves the label out.
 */
static bool ui_fit_text(DwUiApp *app, DwFontStyle style, DwFontSize max_size, DwFontSize min_size,
                        const char *text, float max_w, int max_lines, DwFitText *out) {
    int first = ui_font_step(max_size);
    int last = ui_font_step(min_size);
    out->lines = 0;
    out->w = 0.0f;
    out->size = max_size;
    if (text == NULL || text[0] == '\0' || max_w < 8.0f) {
        return false;
    }
    for (int s = first; s <= last; ++s) {
        float w = dw_font_measure_width(app->fonts, style, k_font_steps[s], text);
        if (w <= max_w) {
            ui_fit_single(out, k_font_steps[s], w, text);
            return true;
        }
    }
    if (max_lines > DW_FIT_LINES) {
        max_lines = DW_FIT_LINES;
    }
    for (int s = first; s <= last && max_lines > 1; ++s) {
        const char *rest = text;
        int n = 0;
        size_t used = 0u;
        float widest = 0.0f;
        while (rest[0] != '\0' && n < max_lines) {
            size_t take = ui_line_break(app, style, k_font_steps[s], rest, max_w);
            if (take == 0u || used + take + 1u > sizeof(out->text)) {
                break;
            }
            char *line = out->text + used;
            size_t len = take;
            memcpy(line, rest, len);
            while (len > 0u && line[len - 1u] == ' ') {
                len--;
            }
            line[len] = '\0';
            out->at[n] = (uint32_t)used;
            used += len + 1u;
            float w = dw_font_measure_width(app->fonts, style, k_font_steps[s], line);
            widest = (w > widest) ? w : widest;
            rest += take;
            while (rest[0] == ' ') {
                rest++;
            }
            ++n;
        }
        if (rest[0] == '\0') {
            out->size = k_font_steps[s];
            out->lines = n;
            out->w = widest;
            return true;
        }
    }
    return false;
}

static float ui_fit_height(DwUiApp *app, DwFontStyle style, const DwFitText *t) {
    return (float)t->lines * dw_font_line_height(app->fonts, style, t->size);
}

/* Draw fitted text from the top left. align: 0 = left, 1 = centered on x. */
static void ui_draw_fit(DwUiApp *app, DwFontStyle style, const DwFitText *t, float x, float y, int align,
                        SDL_FColor col) {
    float lh = dw_font_line_height(app->fonts, style, t->size);
    for (int i = 0; i < t->lines; ++i) {
        float lx = x;
        if (align == 1) {
            lx -= dw_font_measure_width(app->fonts, style, t->size, ui_fit_line(t, i)) * 0.5f;
        }
        (void)dw_font_draw_text(app->fonts, style, t->size, lx, y + (float)i * lh, ui_fit_line(t, i), col);
    }
}

/* Text wrapped at a fixed size with its own line pitch. Returns the height it needs. */
static float ui_draw_paragraph(DwUiApp *app, DwFontStyle style, const DwFitText *t, float x, float y, float pitch,
                               SDL_FColor col) {
    for (int i = 0; i < t->lines; ++i) {
        (void)dw_font_draw_text(app->fonts, style, t->size, x, y + (float)i * pitch, ui_fit_line(t, i), col);
    }
    return (float)t->lines * pitch;
}

/* Draw fitted text as one block, centered on the middle of a row. */
static void ui_draw_fit_vcenter(DwUiApp *app, DwFontStyle style, const DwFitText *t, float x, float y, float h,
                                SDL_FColor col) {
    if (t->lines == 1) {
        (void)dw_font_draw_text_vcenter(app->fonts, style, t->size, x, y, h, ui_fit_line(t, 0), col);
        return;
    }
    float lh = h / (float)t->lines;
    float full = dw_font_line_height(app->fonts, style, t->size);
    if (lh > full) {
        lh = full;
    }
    float top = y + (h - lh * (float)t->lines) * 0.5f;
    for (int i = 0; i < t->lines; ++i) {
        (void)dw_font_draw_text_vcenter(app->fonts, style, t->size, x, top + (float)i * lh, lh, ui_fit_line(t, i), col);
    }
}

/* DiskWhere mark: three stacked slabs, 20x20px, neutral so it never reads as disk data */
static void ui_draw_brand_mark(DwUiApp *app, float x_log, float y_log) {
    const SDL_FColor slab_cols[3] = {
        COL_TEXT_PRIMARY,
        COL_TEXT_SECONDARY,
        COL_TEXT_MUTED
    };
    const float skew = 3.0f;
    const float slab_w = 13.0f;
    const float slab_h = 4.0f;
    const float gap = 2.0f;
    const float step_x = 2.0f;

    SDL_Vertex verts[12];
    int indices[18];

    for (int s = 0; s < 3; ++s) {
        float sx = x_log + (float)s * step_x;
        float sy = y_log + 2.0f + (float)s * (slab_h + gap);
        float px0 = (sx + skew) * app->scale;
        float px1 = (sx + skew + slab_w) * app->scale;
        float px2 = (sx + slab_w) * app->scale;
        float px3 = sx * app->scale;
        float py0 = sy * app->scale;
        float py1 = (sy + slab_h) * app->scale;

        int b = s * 4;
        verts[b + 0].position.x = px0; verts[b + 0].position.y = py0;
        verts[b + 1].position.x = px1; verts[b + 1].position.y = py0;
        verts[b + 2].position.x = px2; verts[b + 2].position.y = py1;
        verts[b + 3].position.x = px3; verts[b + 3].position.y = py1;
        for (int j = 0; j < 4; ++j) {
            verts[b + j].color = slab_cols[s];
            verts[b + j].tex_coord.x = 0.0f;
            verts[b + j].tex_coord.y = 0.0f;
        }
        indices[s * 6 + 0] = b + 0;
        indices[s * 6 + 1] = b + 1;
        indices[s * 6 + 2] = b + 2;
        indices[s * 6 + 3] = b + 0;
        indices[s * 6 + 4] = b + 2;
        indices[s * 6 + 5] = b + 3;
    }
    (void)SDL_RenderGeometry(app->renderer, NULL, verts, 12, indices, 18);
}

/* Borderless soft tinted badge (v2: zero heavy rectangular outline). */
static float ui_draw_badge(DwUiApp *app,
                           float x_log,
                           float y_log,
                           float h_log,
                           const char *label,
                           SDL_FColor fg,
                           SDL_FColor bg) {
    float tw = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_11, label);
    float bw = ceilf(tw) + 12.0f;
    DwRect r = { x_log, y_log, bw, h_log };
    ui_fill_rounded_rect(app, r, 4.0f, bg);
    (void)dw_font_draw_text_vcenter(app->fonts,
                                    DW_FONT_SANS_SEMIBOLD,
                                    DW_FONT_11,
                                    x_log + 6.0f,
                                    y_log,
                                    h_log,
                                    label,
                                    fg);
    return bw;
}

static void ui_show_toast(DwUiApp *app, DwToastLevel level, const char *msg) {
    if (msg == NULL || msg[0] == '\0') {
        return;
    }
    app->toast.active = true;
    app->toast.level = level;
    dw_copy_str(app->toast.message, sizeof(app->toast.message), msg);
    app->toast.expires_at = dw_platform_monotonic_seconds() + 3.5;
}

/* ============================================================================
 * 5. Tree Queries, Filtering, And View Layout Helpers
 * ============================================================================ */

static bool ui_node_is_descendant_of(const DwTree *tree, DwNodeId node_id, DwNodeId ancestor_id) {
    if (node_id == DW_NODE_NONE || ancestor_id == DW_NODE_NONE) {
        return false;
    }
    if (node_id >= tree->count || ancestor_id >= tree->count) {
        return false;
    }
    DwNodeId cur = node_id;
    uint32_t guard = 0u;
    while (cur != DW_NODE_NONE && guard < 512u) {
        if (cur == ancestor_id) {
            return true;
        }
        cur = dw_tree_parent(tree, cur);
        guard++;
    }
    return false;
}

/* Seconds since the last change to a file, or to anything inside a folder. */
static int64_t ui_node_age(const DwTree *t, DwNodeId id) {
    bool is_dir = (dw_tree_flags(t, id) & DW_FLAG_DIR) != 0u;
    int64_t when = is_dir ? (int64_t)dw_tree_subtree_newest(t, id) : dw_tree_acquired_time(t, id);
    return (when > 0 && t->scan_epoch > when) ? (t->scan_epoch - when) : 0;
}

/*
 * Whether anything may be removed right now. Buttons, menus, shortcuts and the code that removes files
 * all ask this one function.
 */
typedef enum DwCleanupState {
    DW_CLEANUP_READY = 0,
    DW_CLEANUP_NO_SCAN,    /* No finished scan on screen */
    DW_CLEANUP_READ_ONLY,  /* Imported data: its paths may belong to another computer */
    DW_CLEANUP_CHECKING,   /* The background checks still run */
    DW_CLEANUP_UNVERIFIED  /* They ended without a verified result */
} DwCleanupState;

static DwCleanupState ui_cleanup_state(const DwUiApp *app) {
    if (!app->tree_initialized || app->scanning || app->picker.open || app->tree.count == 0u) {
        return DW_CLEANUP_NO_SCAN;
    }
    if (app->tree.is_imported) {
        return DW_CLEANUP_READ_ONLY;
    }
    if (app->post.running) {
        return DW_CLEANUP_CHECKING;
    }
    return (app->post_scan_complete && app->class_verified) ? DW_CLEANUP_READY : DW_CLEANUP_UNVERIFIED;
}

/* True when removal is allowed. Otherwise a toast says why it is not. */
static bool ui_require_cleanup(DwUiApp *app) {
    switch (ui_cleanup_state(app)) {
        case DW_CLEANUP_READY:
            return true;
        case DW_CLEANUP_READ_ONLY:
            ui_show_toast(app, DW_TOAST_INFO, "Imported Scan Is Read-Only");
            break;
        case DW_CLEANUP_CHECKING:
            ui_show_toast(app, DW_TOAST_INFO, "Safety Checks Are Still Running");
            break;
        case DW_CLEANUP_UNVERIFIED:
            ui_show_toast(app, DW_TOAST_ERROR, "Safety Checks Did Not Finish, Rescan First");
            break;
        case DW_CLEANUP_NO_SCAN:
        default:
            break;
    }
    return false;
}

/* True when Trash and Delete must not be offered for node_id (fails closed). */
static bool ui_node_is_protected(const DwUiApp *app, DwNodeId node_id) {
    if (!app->tree_initialized || app->scanning || app->tree.is_imported ||
        node_id == 0u || node_id >= app->tree.count) {
        return true;
    }
    char path[DW_PATH_MAX];
    if (dw_tree_build_path(&app->tree, node_id, path, sizeof(path), NULL) != DW_OK) {
        return true;
    }
    return dw_platform_is_protected_path(path);
}

static bool ui_can_remove(const DwUiApp *app, DwNodeId node_id) {
    return ui_cleanup_state(app) == DW_CLEANUP_READY && !ui_node_is_protected(app, node_id) &&
           !dw_tree_is_deleted(&app->tree, node_id);
}

/* What a row shows in place of Trash and Delete, or NULL when it may show them. */
static const char *ui_removal_note(const DwUiApp *app, bool is_protected) {
    DwCleanupState state = ui_cleanup_state(app);
    if (state == DW_CLEANUP_READ_ONLY) {
        return "Read-Only";
    }
    if (is_protected || state == DW_CLEANUP_NO_SCAN) {
        return "Protected";
    }
    if (state == DW_CLEANUP_CHECKING) {
        return "Checking";
    }
    return (state == DW_CLEANUP_UNVERIFIED) ? "Unverified" : NULL;
}

/* Quiet right-aligned label drawn where Trash and Delete buttons would sit. */
static void ui_draw_removal_note(DwUiApp *app, const char *note, float right_x, float y, float h) {
    float tw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, note);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11,
                                    right_x - tw, y, h, note, COL_TEXT_MUTED);
}

/* While a scan runs its threads own the tree, so this answers without looking at it. */
static DwNodeId ui_active_scope_root(const DwUiApp *app) {
    if (!app->tree_initialized || app->scanning || app->tree.count == 0u || app->scope_whole_disk) {
        return 0u;
    }
    return (app->zoom_root < app->tree.count) ? app->zoom_root : 0u;
}

static bool ui_culprit_matches_filter(const DwCulpritItem *it, DwCulpritFilter filt) {
    if (it == NULL) {
        return false;
    }
    switch (filt) {
        case DW_CFILT_SAFE:
            return it->safety_tier == DW_SAFETY_SAFE_REGENERABLE;
        case DW_CFILT_AI:
            return it->category == DW_CAT_AI_AGENT_CACHE ||
                   it->category == DW_CAT_AI_AGENT_STATE ||
                   it->category == DW_CAT_LLM_WEIGHTS ||
                   it->category == DW_CAT_GIT_WORKTREE;
        case DW_CFILT_VM:
            return it->category == DW_CAT_VM_CONTAINER ||
                   it->category == DW_CAT_LLM_WEIGHTS ||
                   it->safety_tier == DW_SAFETY_CAUTION_REDOWNLOAD;
        case DW_CFILT_REVIEW:
            return it->safety_tier == DW_SAFETY_REVIEW_STATE;
        case DW_CFILT_ALL:
        default:
            return true;
    }
}

static bool ui_find_node_by_path(const DwTree *tree, const char *target_path, DwNodeId *out_id);

/* Sum the files of one folder by safety tier, age and kind. out->node stays DW_NODE_NONE on failure. */
static void ui_sum_scope(const DwTree *tree, DwNodeId scope, DwScopeTotals *out) {
    memset(out, 0, sizeof(*out));
    out->node = DW_NODE_NONE;
    if (scope >= tree->count) {
        return;
    }
    int64_t scan_ep = tree->scan_epoch;
    bool deleted = false;
    for (DwNodeId id = scope; id != DW_NODE_NONE; id = dw_tree_walk_next(tree, scope, id, !deleted)) {
        uint32_t fl = dw_tree_flags(tree, id);
        deleted = id != scope && (fl & DW_FLAG_DELETED) != 0u;
        uint64_t bytes = ((fl & DW_FLAG_DIR) == 0u && !deleted) ? dw_tree_subtree_alloc(tree, id) : 0u;
        if (bytes == 0u) {
            continue;
        }
        out->tier[dw_tree_safety_tier(tree, id)] += bytes;

        int64_t age_s = scan_ep - dw_tree_acquired_time(tree, id);
        if (age_s <= 86400) out->age[0] += bytes;
        else if (age_s <= 7 * 86400) out->age[1] += bytes;
        else if (age_s <= 30 * 86400) out->age[2] += bytes;
        else out->age[3] += bytes;

        out->ftype[dw_tree_dominant_type(tree, id)] += bytes;
    }
    out->node = scope;
}

static void ui_recompute_scope_stats(DwUiApp *app) {
    app->scope_total_bytes = 0u;
    for (int i = 0; i < DW_SAFETY_COUNT; ++i) app->scope_tier_bytes[i] = 0u;
    for (int i = 0; i < 4; ++i) app->scope_age_bytes[i] = 0u;
    for (int i = 0; i < DW_FTYPE_COUNT; ++i) app->scope_ftype_bytes[i] = 0u;
    app->scope_safe_count = 0u;
    app->scope_agent_wt_bytes = 0u;
    app->scope_wt_count = 0u;
    app->scope_recent_7d_bytes = 0u;

    if (!app->tree_initialized || app->scanning || app->tree.count == 0u) {
        return;
    }
    DwNodeId scope = ui_active_scope_root(app);
    app->scope_total_bytes = dw_tree_subtree_alloc(&app->tree, scope);
    app->scope_recent_7d_bytes = dw_tree_subtree_recent_7d(&app->tree, scope);

    if (scope == 0u) {
        for (int i = 0; i < DW_SAFETY_COUNT; ++i) app->scope_tier_bytes[i] = app->tier_bytes[i];
        for (int i = 0; i < 4; ++i) app->scope_age_bytes[i] = app->age_bucket_bytes[i];
        for (int i = 0; i < DW_FTYPE_COUNT; ++i) app->scope_ftype_bytes[i] = app->ftype_bytes[i];
    } else {
        DwScopeTotals walked;
        const DwScopeTotals *t = &app->home_totals;
        if (t->node != scope) {
            ui_sum_scope(&app->tree, scope, &walked);
            t = &walked;
        }
        for (int i = 0; i < DW_SAFETY_COUNT; ++i) app->scope_tier_bytes[i] = t->tier[i];
        for (int i = 0; i < 4; ++i) app->scope_age_bytes[i] = t->age[i];
        for (int i = 0; i < DW_FTYPE_COUNT; ++i) app->scope_ftype_bytes[i] = t->ftype[i];
    }

    uint64_t agent_bytes = 0u;
    for (uint32_t i = 0u; i < app->culprits.count; ++i) {
        const DwCulpritItem *it = &app->culprits.items[i];
        if (it->node_id < app->tree.count && (dw_tree_flags(&app->tree, it->node_id) & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        if (scope != 0u && !ui_node_is_descendant_of(&app->tree, it->node_id, scope)) {
            continue;
        }
        if (it->safety_tier == DW_SAFETY_SAFE_REGENERABLE) {
            app->scope_safe_count++;
        }
        if (it->category == DW_CAT_AI_AGENT_CACHE ||
            it->category == DW_CAT_AI_AGENT_STATE ||
            it->category == DW_CAT_LLM_WEIGHTS) {
            agent_bytes += it->alloc_size;
        }
    }

    uint64_t wt_bytes = 0u;
    uint32_t wt_cnt = 0u;
    for (uint32_t i = 0u; i < app->worktrees.count; ++i) {
        const DwWorktreeItem *wt = &app->worktrees.items[i];
        if (wt->node_id != DW_NODE_NONE && wt->node_id < app->tree.count &&
            (dw_tree_flags(&app->tree, wt->node_id) & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        if (scope != 0u) {
            if (wt->node_id == DW_NODE_NONE || !ui_node_is_descendant_of(&app->tree, wt->node_id, scope)) {
                continue;
            }
        }
        wt_cnt++;
        if (wt->status == DW_WT_SAFE_REMOVE) {
            wt_bytes += wt->total_bytes;
        } else {
            wt_bytes += wt->build_artifacts_bytes;
        }
    }
    app->scope_wt_count = wt_cnt;
    app->scope_agent_wt_bytes = agent_bytes + wt_bytes;
}

static void ui_compute_totals_from_shadow(const DwTree *tree,
                                          const DwCulpritList *culprits,
                                          uint64_t out_tier[DW_SAFETY_COUNT],
                                          uint64_t out_age[4],
                                          uint64_t out_ftype[DW_FTYPE_COUNT],
                                          uint32_t *out_safe_count) {
    for (int i = 0; i < DW_SAFETY_COUNT; ++i) {
        out_tier[i] = 0u;
    }
    for (int i = 0; i < 4; ++i) {
        out_age[i] = 0u;
    }
    for (int i = 0; i < DW_FTYPE_COUNT; ++i) {
        out_ftype[i] = 0u;
    }
    if (out_safe_count != NULL) {
        *out_safe_count = 0u;
    }
    if (tree == NULL || tree->count == 0u) {
        return;
    }

    int64_t scan_ep = tree->scan_epoch;
    for (uint32_t i = 0u; i < tree->count; ++i) {
        uint32_t fl = dw_tree_flags(tree, i);
        if ((fl & (DW_FLAG_DIR | DW_FLAG_DELETED)) != 0u) {
            continue;
        }
        uint64_t bytes = dw_tree_subtree_alloc(tree, i);
        if (bytes == 0u) {
            continue;
        }
        out_tier[dw_tree_safety_tier(tree, i)] += bytes;

        int64_t age_s = scan_ep - dw_tree_acquired_time(tree, i);
        if (age_s < 0) {
            age_s = 0;
        }
        if (age_s <= 86400) {
            out_age[0] += bytes;
        } else if (age_s <= 7 * 86400) {
            out_age[1] += bytes;
        } else if (age_s <= 30 * 86400) {
            out_age[2] += bytes;
        } else {
            out_age[3] += bytes;
        }

        out_ftype[dw_tree_dominant_type(tree, i)] += bytes;
    }

    uint32_t safe_cnt = 0u;
    if (culprits != NULL) {
        for (uint32_t i = 0u; i < culprits->count; ++i) {
            DwNodeId nid = culprits->items[i].node_id;
            if (nid < tree->count && (dw_tree_flags(tree, nid) & DW_FLAG_DELETED) != 0u) {
                continue;
            }
            if (culprits->items[i].safety_tier == DW_SAFETY_SAFE_REGENERABLE) {
                safe_cnt++;
            }
        }
    }
    if (out_safe_count != NULL) {
        *out_safe_count = safe_cnt;
    }
}

static void ui_recompute_tier_totals(DwUiApp *app) {
    app->home_totals.node = DW_NODE_NONE;
    if (!app->tree_initialized || app->tree.count == 0u) {
        for (int i = 0; i < DW_SAFETY_COUNT; ++i) app->tier_bytes[i] = 0u;
        for (int i = 0; i < 4; ++i) app->age_bucket_bytes[i] = 0u;
        for (int i = 0; i < DW_FTYPE_COUNT; ++i) app->ftype_bytes[i] = 0u;
        app->safe_culprit_count = 0u;
        ui_recompute_scope_stats(app);
        return;
    }
    ui_compute_totals_from_shadow(&app->tree,
                                  &app->culprits,
                                  app->tier_bytes,
                                  app->age_bucket_bytes,
                                  app->ftype_bytes,
                                  &app->safe_culprit_count);
    ui_recompute_scope_stats(app);
}

static int ui_cmp_qw_row(const void *a, const void *b) {
    const DwQuickWinRow *ra = (const DwQuickWinRow *)a;
    const DwQuickWinRow *rb = (const DwQuickWinRow *)b;
    if (rb->total_bytes > ra->total_bytes) return 1;
    if (rb->total_bytes < ra->total_bytes) return -1;
    return 0;
}

static int ui_cmp_recent_item(const void *a, const void *b) {
    const DwRecentItem *ra = (const DwRecentItem *)a;
    const DwRecentItem *rb = (const DwRecentItem *)b;
    if (rb->bytes > ra->bytes) return 1;
    if (rb->bytes < ra->bytes) return -1;
    return 0;
}

typedef struct DwWtSortEntry {
    uint32_t idx;
    uint8_t rank; /* 0 = SAFE_REMOVE, 1 = has artifacts, 2 = rest */
    uint64_t primary_bytes;
    uint64_t total_bytes;
} DwWtSortEntry;

static int ui_cmp_wt_sort(const void *a, const void *b) {
    const DwWtSortEntry *wa = (const DwWtSortEntry *)a;
    const DwWtSortEntry *wb = (const DwWtSortEntry *)b;
    if (wa->rank != wb->rank) {
        return (wa->rank < wb->rank) ? -1 : 1;
    }
    if (wb->primary_bytes > wa->primary_bytes) return 1;
    if (wb->primary_bytes < wa->primary_bytes) return -1;
    if (wb->total_bytes > wa->total_bytes) return 1;
    if (wb->total_bytes < wa->total_bytes) return -1;
    return 0;
}

static uint64_t ui_node_recent_bytes_for_window(const DwTree *tree, DwNodeId id, DwAgeWindow win) {
    if (tree == NULL || id >= tree->count) {
        return 0u;
    }
    bool is_dir = (dw_tree_flags(tree, id) & DW_FLAG_DIR) != 0u;
    if (is_dir) {
        switch (win) {
            case DW_AGE_24H: return dw_tree_subtree_recent_24h(tree, id);
            case DW_AGE_7D:  return dw_tree_subtree_recent_7d(tree, id);
            case DW_AGE_30D: return dw_tree_subtree_recent_30d(tree, id);
            case DW_AGE_90D: return dw_tree_subtree_recent_90d(tree, id);
            case DW_AGE_ALL:
            default:         return dw_tree_subtree_recent_7d(tree, id);
        }
    }
    int64_t wsec = dw_age_window_seconds((win == DW_AGE_ALL) ? DW_AGE_7D : win);
    int64_t age = tree->scan_epoch - dw_tree_acquired_time(tree, id);
    if (age < 0) age = 0;
    return (age <= wsec) ? dw_tree_subtree_alloc(tree, id) : 0u;
}

/*
 * Fast O(1)-pruned Recent tab builder: skips any subtree whose pre-aggregated
 * subtree_recent_<win> is 0, so even on a 17.45M-node $HOME scan it runs in <1 ms.
 */
static void ui_rebuild_recent_list(DwUiApp *app) {
    app->recent_count = 0u;
    if (!app->tree_initialized || app->scanning || app->tree.count == 0u) {
        return;
    }
    DwNodeId scope = ui_active_scope_root(app);
    DwAgeWindow win = (app->age_window == DW_AGE_ALL) ? DW_AGE_7D : app->age_window;
    uint64_t scope_rec = ui_node_recent_bytes_for_window(&app->tree, scope, win);
    if (scope_rec == 0u) {
        return;
    }
    uint64_t min_bytes = scope_rec / 400u;
    if (min_bytes < 64u * 1024u) {
        min_bytes = 64u * 1024u;
    }
    if (min_bytes > 5u * 1024u * 1024u) {
        min_bytes = 5u * 1024u * 1024u;
    }

    uint32_t stack_cap = 2048u;
    DwNodeId *stack = (DwNodeId *)malloc((size_t)stack_cap * sizeof(DwNodeId));
    if (stack == NULL) {
        return;
    }
    uint32_t top = 0u;
    for (DwNodeId ch = dw_tree_first_child(&app->tree, scope);
         ch != DW_NODE_NONE;
         ch = dw_tree_next_sibling(&app->tree, ch)) {
        if (top < stack_cap) {
            stack[top++] = ch;
        }
    }

    uint32_t max_emit = 256u;
    if (app->recent_cap < max_emit) {
        DwRecentItem *nr = (DwRecentItem *)realloc(app->recent_items, (size_t)max_emit * sizeof(DwRecentItem));
        if (nr != NULL) {
            app->recent_items = nr;
            app->recent_cap = max_emit;
        }
    }

    while (top > 0u && app->recent_count < app->recent_cap) {
        DwNodeId cur = stack[--top];
        if (cur >= app->tree.count) {
            continue;
        }
        uint32_t fl = dw_tree_flags(&app->tree, cur);
        if ((fl & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        uint64_t rec = ui_node_recent_bytes_for_window(&app->tree, cur, win);
        if (rec < min_bytes) {
            continue;
        }
        bool is_dir = (fl & DW_FLAG_DIR) != 0u;
        bool emit_self = !is_dir;

        if (is_dir) {
            /* Stop at semantic culprits or folders whose recent mass is spread across many small files */
            bool is_culprit_dir = (dw_tree_rule_id(&app->tree, cur) != DW_RULE_NONE);
            uint64_t max_child_rec = 0u;
            uint32_t qualifying_children = 0u;
            for (DwNodeId ch = dw_tree_first_child(&app->tree, cur);
                 ch != DW_NODE_NONE;
                 ch = dw_tree_next_sibling(&app->tree, ch)) {
                if ((dw_tree_flags(&app->tree, ch) & DW_FLAG_DELETED) != 0u) {
                    continue;
                }
                uint64_t cr = ui_node_recent_bytes_for_window(&app->tree, ch, win);
                if (cr > max_child_rec) {
                    max_child_rec = cr;
                }
                if (cr >= min_bytes) {
                    qualifying_children++;
                }
            }
            if (is_culprit_dir || qualifying_children == 0u || max_child_rec * 4u < rec) {
                emit_self = true;
            } else {
                for (DwNodeId ch = dw_tree_first_child(&app->tree, cur);
                     ch != DW_NODE_NONE;
                     ch = dw_tree_next_sibling(&app->tree, ch)) {
                    if ((dw_tree_flags(&app->tree, ch) & DW_FLAG_DELETED) != 0u) {
                        continue;
                    }
                    if (ui_node_recent_bytes_for_window(&app->tree, ch, win) >= min_bytes) {
                        if (top >= stack_cap) {
                            uint32_t ncap = stack_cap * 2u;
                            DwNodeId *ns = (DwNodeId *)realloc(stack, (size_t)ncap * sizeof(DwNodeId));
                            if (ns == NULL) {
                                break;
                            }
                            stack = ns;
                            stack_cap = ncap;
                        }
                        stack[top++] = ch;
                    }
                }
            }
        }

        if (emit_self) {
            char full_p[DW_PATH_MAX];
            full_p[0] = '\0';
            (void)dw_tree_build_path(&app->tree, cur, full_p, sizeof(full_p), NULL);
            if (app->search_query[0] != '\0' &&
                !dw_str_contains_ci(full_p, app->search_query)) {
                continue;
            }
            DwRecentItem *ri = &app->recent_items[app->recent_count++];
            memset(ri, 0, sizeof(*ri));
            ri->node_id = cur;
            ri->bytes = rec;
            ri->private_bytes = dw_tree_subtree_private(&app->tree, cur);
            ri->growth_delta = dw_tree_subtree_growth_delta(&app->tree, cur);
            ri->age_sec = ui_node_age(&app->tree, cur);
            ri->safety_tier = (DwSafetyTier)dw_tree_safety_tier(&app->tree, cur);
            ri->is_dir = is_dir;
            ui_format_tile_display_name(&app->tree, cur, scope, ri->name, sizeof(ri->name));
            dw_copy_str(ri->rel_path, sizeof(ri->rel_path), full_p);
        }
    }
    free(stack);

    if (app->recent_count > 1u) {
        qsort(app->recent_items, app->recent_count, sizeof(DwRecentItem), ui_cmp_recent_item);
    }
    if (app->recent_count > 120u) {
        app->recent_count = 120u;
    }
}

static bool ui_push_qw_row(DwUiApp *app, const DwQuickWinRow *row) {
    if (app->qw_row_count >= app->qw_row_cap) {
        uint32_t ncap = (app->qw_row_cap == 0u) ? 64u : (app->qw_row_cap * 2u);
        DwQuickWinRow *nr = (DwQuickWinRow *)realloc(app->qw_rows, (size_t)ncap * sizeof(DwQuickWinRow));
        if (nr == NULL) {
            return false;
        }
        app->qw_rows = nr;
        app->qw_row_cap = ncap;
    }
    app->qw_rows[app->qw_row_count++] = *row;
    return true;
}

static bool ui_culprit_matches_active_view(const DwUiApp *app,
                                           const DwCulpritItem *it,
                                           DwNodeId scope) {
    if (it == NULL || it->node_id == DW_NODE_NONE || it->node_id >= app->tree.count) {
        return false;
    }
    if ((dw_tree_flags(&app->tree, it->node_id) & DW_FLAG_DELETED) != 0u) {
        return false;
    }
    if (scope != 0u && !ui_node_is_descendant_of(&app->tree, it->node_id, scope)) {
        return false;
    }
    if (app->search_query[0] != '\0') {
        if (!dw_str_contains_ci(it->display_name, app->search_query) &&
            !dw_str_contains_ci(it->path, app->search_query) &&
            !dw_str_contains_ci(it->reason, app->search_query)) {
            return false;
        }
    }
    return ui_culprit_matches_filter(it, app->culprit_filter);
}

static bool ui_bits_reserve(DwNodeBits *b, uint32_t node_count) {
    if (node_count <= b->cap) {
        return true;
    }
    size_t old_bytes = ((size_t)b->cap + 7u) / 8u;
    size_t new_bytes = ((size_t)node_count + 7u) / 8u;
    uint8_t *nb = (uint8_t *)realloc(b->bits, new_bytes);
    if (nb == NULL) {
        return false;
    }
    memset(nb + old_bytes, 0, new_bytes - old_bytes);
    b->bits = nb;
    b->cap = node_count;
    return true;
}

static void ui_bits_clear(DwNodeBits *b) {
    if (b->bits != NULL) {
        memset(b->bits, 0, ((size_t)b->cap + 7u) / 8u);
    }
}

static bool ui_bits_get(const DwNodeBits *b, DwNodeId nid) {
    if (b->bits == NULL || nid >= b->cap) {
        return false;
    }
    return ((b->bits[nid >> 3] >> (nid & 7u)) & 1) != 0;
}

static void ui_bits_set(DwNodeBits *b, DwNodeId nid, bool on) {
    if (b->bits == NULL || nid >= b->cap) {
        return;
    }
    uint8_t mask = (uint8_t)(1u << (nid & 7u));
    uint8_t cur = b->bits[nid >> 3];
    b->bits[nid >> 3] = on ? (uint8_t)(cur | mask) : (uint8_t)(cur & (uint8_t)~mask);
}

static uint32_t ui_inspector_row_count(const DwUiApp *app) {
    if (app->active_tab == DW_TAB_QUICK_WINS) {
        return app->qw_row_count;
    }
    if (app->active_tab == DW_TAB_RECENT) {
        return app->recent_count;
    }
    return app->filt_worktree_count;
}

static void ui_update_inspector_scroll_range(DwUiApp *app) {
    float content_h = (float)ui_inspector_row_count(app) * DW_INSP_ROW_H + 8.0f;
    float view_h = app->reg.list_rect.h;
    app->max_scroll_y = (content_h > view_h) ? (content_h - view_h) : 0.0f;
    app->scroll_y = dw_clampf(app->scroll_y, 0.0f, app->max_scroll_y);
}

static int ui_find_culprit_for_node(const DwUiApp *app, DwNodeId node_id) {
    if (node_id == DW_NODE_NONE) {
        return -1;
    }
    for (uint32_t i = 0u; i < app->culprits.count; ++i) {
        if (app->culprits.items[i].node_id == node_id) {
            return (int)i;
        }
    }
    return -1;
}

/*
 * The culprit entry for a member of a Trash All or Delete All group, or NULL when that member must be left
 * alone. An item without an entry stays, because nothing says which app owns it.
 */
static const DwCulpritItem *ui_batch_candidate(const DwUiApp *app, DwNodeId node_id, uint16_t rule_id) {
    int ci = ui_can_remove(app, node_id) ? ui_find_culprit_for_node(app, node_id) : -1;
    if (ci < 0) {
        return NULL;
    }
    const DwCulpritItem *it = &app->culprits.items[ci];
    bool blocked = it->rule_id != rule_id || it->is_process_running ||
                   it->safety_tier == DW_SAFETY_PROTECTED_NOVEL ||
                   dw_tree_safety_tier(&app->tree, node_id) == DW_SAFETY_PROTECTED_NOVEL;
    return blocked ? NULL : it;
}

/*
 * Rows of the inspector tabs and the search matches. During a scan they stay empty: the scanner's threads
 * are still adding nodes, and ui_begin_post_scan_analysis() builds the lists once they are done.
 */
static void ui_rebuild_filtered_lists(DwUiApp *app) {
    for (int f = 0; f < DW_CFILT_COUNT; ++f) {
        app->cfilt_counts[f] = 0u;
    }
    app->qw_row_count = 0u;
    app->recent_count = 0u;
    app->filt_worktree_count = 0u;
    app->search_match_count = 0u;
    if (!app->tree_initialized || app->scanning) {
        ui_update_inspector_scroll_range(app);
        return;
    }
    DwNodeId scope = ui_active_scope_root(app);

    /* 1. Filter culprits in active scope & build grouped rollup + individual rows */
    uint32_t *matched = NULL;
    uint32_t matched_n = 0u;
    if (app->culprits.count > 0u) {
        matched = (uint32_t *)malloc((size_t)app->culprits.count * sizeof(uint32_t));
    }
    if (matched != NULL) {
        for (uint32_t i = 0u; i < app->culprits.count; ++i) {
            const DwCulpritItem *it = &app->culprits.items[i];
            if (it->node_id == DW_NODE_NONE || it->node_id >= app->tree.count) {
                continue;
            }
            if ((dw_tree_flags(&app->tree, it->node_id) & DW_FLAG_DELETED) != 0u) {
                continue;
            }
            if (scope != 0u && !ui_node_is_descendant_of(&app->tree, it->node_id, scope)) {
                continue;
            }
            if (app->search_query[0] != '\0') {
                if (!dw_str_contains_ci(it->display_name, app->search_query) &&
                    !dw_str_contains_ci(it->path, app->search_query) &&
                    !dw_str_contains_ci(it->reason, app->search_query)) {
                    continue;
                }
            }
            for (int f = 0; f < DW_CFILT_COUNT; ++f) {
                if (ui_culprit_matches_filter(it, (DwCulpritFilter)f)) {
                    app->cfilt_counts[f]++;
                }
            }
            if (!ui_culprit_matches_filter(it, app->culprit_filter)) {
                continue;
            }
            matched[matched_n++] = i;
        }
    }

    if (matched != NULL && matched_n > 0u) {
        /* Count occurrences per rule_id to auto-group repeated culprits (count >= 2) */
        uint16_t seen_rules[128];
        uint32_t seen_cnt[128];
        uint32_t seen_n = 0u;

        for (uint32_t m = 0u; m < matched_n; ++m) {
            uint16_t rid = app->culprits.items[matched[m]].rule_id;
            if (rid == DW_RULE_NONE) {
                continue;
            }
            bool found = false;
            for (uint32_t s = 0u; s < seen_n; ++s) {
                if (seen_rules[s] == rid) {
                    seen_cnt[s]++;
                    found = true;
                    break;
                }
            }
            if (!found && seen_n < 128u) {
                seen_rules[seen_n] = rid;
                seen_cnt[seen_n] = 1u;
                seen_n++;
            }
        }

        /* Build top-level rows (rollups + singletons), sort descending by total_bytes */
        uint32_t top_cap = matched_n;
        DwQuickWinRow *top_rows = (DwQuickWinRow *)malloc((size_t)top_cap * sizeof(DwQuickWinRow));
        uint32_t top_n = 0u;
        bool emitted_rule[128];
        memset(emitted_rule, 0, sizeof(emitted_rule));

        if (top_rows != NULL) {
            for (uint32_t m = 0u; m < matched_n; ++m) {
                uint32_t ci = matched[m];
                const DwCulpritItem *it = &app->culprits.items[ci];
                uint16_t rid = it->rule_id;
                int rslot = -1;
                if (rid != DW_RULE_NONE) {
                    for (uint32_t s = 0u; s < seen_n; ++s) {
                        if (seen_rules[s] == rid) {
                            rslot = (int)s;
                            break;
                        }
                    }
                }
                if (rslot >= 0 && seen_cnt[rslot] >= 2u) {
                    if (emitted_rule[rslot]) {
                        continue;
                    }
                    emitted_rule[rslot] = true;
                    DwQuickWinRow grp;
                    memset(&grp, 0, sizeof(grp));
                    grp.is_group = true;
                    grp.rule_id = rid;
                    grp.culprit_idx = ci;
                    grp.safety_tier = it->safety_tier;
                    grp.category = it->category;
                    const char *rname = dw_classifier_rule_name(rid);
                    dw_copy_str(grp.title, sizeof(grp.title),
                                (rname != NULL && rname[0] != '\0') ? rname : it->display_name);
                    const char *rreason = dw_classifier_rule_reason(rid);
                    dw_copy_str(grp.reason, sizeof(grp.reason),
                                (rreason != NULL && rreason[0] != '\0') ? rreason : it->reason);
                    for (uint32_t k = 0u; k < matched_n; ++k) {
                        const DwCulpritItem *sub = &app->culprits.items[matched[k]];
                        if (sub->rule_id == rid) {
                            grp.group_count++;
                            grp.total_bytes += sub->alloc_size;
                            grp.private_bytes += sub->private_size;
                            if (sub->is_process_running) {
                                grp.any_running = true;
                            }
                            if (ui_batch_candidate(app, sub->node_id, rid) != NULL) {
                                grp.removable_count++;
                            }
                            if (sub->safety_tier > grp.safety_tier) {
                                grp.safety_tier = sub->safety_tier;
                            }
                        }
                    }
                    top_rows[top_n++] = grp;
                } else {
                    DwQuickWinRow single;
                    memset(&single, 0, sizeof(single));
                    single.is_group = false;
                    single.rule_id = rid;
                    single.culprit_idx = ci;
                    single.group_count = 1u;
                    single.total_bytes = it->alloc_size;
                    single.private_bytes = it->private_size;
                    single.safety_tier = it->safety_tier;
                    single.category = it->category;
                    single.any_running = it->is_process_running;
                    dw_copy_str(single.title, sizeof(single.title),
                                it->display_name[0] != '\0' ? it->display_name : dw_path_basename(it->path));
                    dw_copy_str(single.reason, sizeof(single.reason), it->reason);
                    top_rows[top_n++] = single;
                }
            }

            if (top_n > 1u) {
                qsort(top_rows, top_n, sizeof(DwQuickWinRow), ui_cmp_qw_row);
            }

            for (uint32_t t = 0u; t < top_n; ++t) {
                (void)ui_push_qw_row(app, &top_rows[t]);
                if (top_rows[t].is_group &&
                    app->expanded_rule_id != DW_RULE_NONE &&
                    top_rows[t].rule_id == app->expanded_rule_id) {
                    for (uint32_t k = 0u; k < matched_n; ++k) {
                        uint32_t ci = matched[k];
                        const DwCulpritItem *sub = &app->culprits.items[ci];
                        if (sub->rule_id != top_rows[t].rule_id) {
                            continue;
                        }
                        DwQuickWinRow child;
                        memset(&child, 0, sizeof(child));
                        child.is_group = false;
                        child.is_child_of_expanded = true;
                        child.rule_id = sub->rule_id;
                        child.culprit_idx = ci;
                        child.group_count = 1u;
                        child.total_bytes = sub->alloc_size;
                        child.private_bytes = sub->private_size;
                        child.safety_tier = sub->safety_tier;
                        child.category = sub->category;
                        child.any_running = sub->is_process_running;
                        dw_copy_str(child.title, sizeof(child.title),
                                    sub->display_name[0] != '\0' ? sub->display_name : dw_path_basename(sub->path));
                        dw_copy_str(child.reason, sizeof(child.reason), sub->path);
                        (void)ui_push_qw_row(app, &child);
                    }
                }
            }
            free(top_rows);
        }
    }
    free(matched);

    /* 2. Rebuild Recent tab items */
    ui_rebuild_recent_list(app);

    /* 3. Filter & prioritize Worktrees (Safe To Prune first, then largest build artifact bloat) */
    if (app->worktrees.count > app->filt_worktree_cap) {
        uint32_t *nw = (uint32_t *)realloc(app->filt_worktrees,
                                           (size_t)app->worktrees.count * sizeof(uint32_t));
        if (nw != NULL) {
            app->filt_worktrees = nw;
            app->filt_worktree_cap = app->worktrees.count;
        }
    }
    DwWtSortEntry *ws = (app->worktrees.count > 0u)
        ? (DwWtSortEntry *)malloc((size_t)app->worktrees.count * sizeof(DwWtSortEntry))
        : NULL;
    uint32_t wn = 0u;
    for (uint32_t i = 0u; i < app->worktrees.count; ++i) {
        const DwWorktreeItem *wt = &app->worktrees.items[i];
        if (wt->node_id != DW_NODE_NONE && wt->node_id < app->tree.count &&
            (dw_tree_flags(&app->tree, wt->node_id) & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        if (scope != 0u) {
            if (wt->node_id == DW_NODE_NONE || !ui_node_is_descendant_of(&app->tree, wt->node_id, scope)) {
                continue;
            }
        }
        if (app->search_query[0] != '\0') {
            if (!dw_str_contains_ci(wt->worktree_path, app->search_query) &&
                !dw_str_contains_ci(wt->repo_root, app->search_query) &&
                !dw_str_contains_ci(wt->branch, app->search_query) &&
                !dw_str_contains_ci(wt->agent_origin, app->search_query) &&
                !dw_str_contains_ci(wt->reason, app->search_query)) {
                continue;
            }
        }
        if (ws != NULL) {
            ws[wn].idx = i;
            if (wt->status == DW_WT_SAFE_REMOVE) {
                ws[wn].rank = 0u;
                ws[wn].primary_bytes = wt->total_bytes;
            } else if (wt->build_artifacts_bytes > 0u) {
                ws[wn].rank = 1u;
                ws[wn].primary_bytes = wt->build_artifacts_bytes;
            } else {
                ws[wn].rank = 2u;
                ws[wn].primary_bytes = wt->total_bytes;
            }
            ws[wn].total_bytes = wt->total_bytes;
            wn++;
        } else if (app->filt_worktree_count < app->filt_worktree_cap) {
            app->filt_worktrees[app->filt_worktree_count++] = i;
        }
    }
    if (ws != NULL) {
        if (wn > 1u) {
            qsort(ws, wn, sizeof(DwWtSortEntry), ui_cmp_wt_sort);
        }
        for (uint32_t k = 0u; k < wn && k < app->filt_worktree_cap; ++k) {
            app->filt_worktrees[app->filt_worktree_count++] = ws[k].idx;
        }
        free(ws);
    }

    /* Count name matches, and mark each match plus its ancestors so the Folder Tree can filter */
    if (app->search_query[0] != '\0') {
        ui_bits_clear(&app->search_hits);
        bool have_bits = ui_bits_reserve(&app->search_hits, app->tree.count);
        for (uint32_t i = 0u; i < app->tree.count; ++i) {
            if ((dw_tree_flags(&app->tree, i) & DW_FLAG_DELETED) != 0u) {
                continue;
            }
            const char *nm = dw_tree_node_name(&app->tree, i);
            if (!dw_str_contains_ci(nm, app->search_query)) {
                continue;
            }
            app->search_match_count++;
            DwNodeId up = i;
            while (have_bits && up != DW_NODE_NONE && !ui_bits_get(&app->search_hits, up)) {
                ui_bits_set(&app->search_hits, up, true);
                up = dw_tree_parent(&app->tree, up);
            }
        }
    }

    ui_update_inspector_scroll_range(app);
}

static int ui_cmp_list_size_desc(const void *a, const void *b) {
    const DwListRow *la = (const DwListRow *)a;
    const DwListRow *lb = (const DwListRow *)b;
    if (lb->bytes > la->bytes) return 1;
    if (lb->bytes < la->bytes) return -1;
    return dw_str_cmp_ci(la->name, lb->name);
}

static int ui_cmp_list_size_asc(const void *a, const void *b) {
    const DwListRow *la = (const DwListRow *)a;
    const DwListRow *lb = (const DwListRow *)b;
    if (la->bytes > lb->bytes) return 1;
    if (la->bytes < lb->bytes) return -1;
    return dw_str_cmp_ci(la->name, lb->name);
}

static int ui_cmp_list_name_asc(const void *a, const void *b) {
    const DwListRow *la = (const DwListRow *)a;
    const DwListRow *lb = (const DwListRow *)b;
    int c = dw_str_cmp_ci(la->name, lb->name);
    if (c != 0) return c;
    return ui_cmp_list_size_desc(a, b);
}

static int ui_cmp_list_name_desc(const void *a, const void *b) {
    const DwListRow *la = (const DwListRow *)a;
    const DwListRow *lb = (const DwListRow *)b;
    int c = dw_str_cmp_ci(lb->name, la->name);
    if (c != 0) return c;
    return ui_cmp_list_size_desc(a, b);
}

static int ui_cmp_list_age_asc(const void *a, const void *b) {
    const DwListRow *la = (const DwListRow *)a;
    const DwListRow *lb = (const DwListRow *)b;
    if (la->age_sec < lb->age_sec) return -1;
    if (la->age_sec > lb->age_sec) return 1;
    return ui_cmp_list_size_desc(a, b);
}

static int ui_cmp_list_age_desc(const void *a, const void *b) {
    const DwListRow *la = (const DwListRow *)a;
    const DwListRow *lb = (const DwListRow *)b;
    if (lb->age_sec < la->age_sec) return -1;
    if (lb->age_sec > la->age_sec) return 1;
    return ui_cmp_list_size_desc(a, b);
}

typedef int (*DwListCmpFn)(const void *, const void *);

static DwListCmpFn ui_list_comparator(const DwUiApp *app) {
    if (app->list_sort_col == 0) {
        return app->list_sort_asc ? ui_cmp_list_name_asc : ui_cmp_list_name_desc;
    }
    if (app->list_sort_col == 3) {
        return app->list_sort_asc ? ui_cmp_list_age_asc : ui_cmp_list_age_desc;
    }
    return app->list_sort_asc ? ui_cmp_list_size_asc : ui_cmp_list_size_desc;
}

static DwCushionOptions ui_cushion_options(const DwUiApp *app) {
    DwCushionOptions opts = dw_cushion_options_default();
    opts.lens = app->active_lens;
    opts.age_window = app->age_window;
    opts.spotlight_tier = (app->active_lens == DW_LENS_SAFETY) ? app->spotlight_tier : -1;
    opts.spotlight_ftype = (app->active_lens == DW_LENS_TYPE) ? app->spotlight_ftype : -1;
    opts.use_growth_diff = app->use_growth_diff;
    return opts;
}

/* Tree dots and ring slices take their color from the Treemap, so all three always agree. */
static SDL_FColor ui_node_focus_color(const DwUiApp *app, DwNodeId nid, bool *out_dim) {
    DwCushionOptions opts = ui_cushion_options(app);
    bool dimmed = false;
    uint32_t px = dw_cushion_node_color(&app->tree, nid, &opts, &dimmed);
    SDL_FColor c = ui_canvas_color(px);
    if (!dimmed && app->search_query[0] != '\0' && nid < app->tree.count &&
        !dw_str_contains_ci(dw_tree_node_name(&app->tree, nid), app->search_query)) {
        dimmed = true;
        c.r *= 0.35f;
        c.g *= 0.35f;
        c.b *= 0.35f;
    }
    if (out_dim != NULL) {
        *out_dim = dimmed;
    }
    return c;
}

/* Deleted nodes are hidden. A search keeps matches and the folders that lead to them. */
static bool ui_tree_node_visible(const DwUiApp *app, DwNodeId nid) {
    if ((dw_tree_flags(&app->tree, nid) & DW_FLAG_DELETED) != 0u) {
        return false;
    }
    return app->search_query[0] == '\0' || ui_bits_get(&app->search_hits, nid);
}

static void ui_fill_list_row(const DwUiApp *app, DwNodeId nid, uint16_t depth, DwListRow *row) {
    memset(row, 0, sizeof(*row));
    bool is_dir = (dw_tree_flags(&app->tree, nid) & DW_FLAG_DIR) != 0u;
    row->node_id = nid;
    row->depth = depth;
    row->is_dir = is_dir;
    row->bytes = dw_tree_subtree_alloc(&app->tree, nid);
    row->age_sec = ui_node_age(&app->tree, nid);
    row->file_count = is_dir ? dw_tree_subtree_file_count(&app->tree, nid) : 1u;
    row->safety_tier = (DwSafetyTier)dw_tree_safety_tier(&app->tree, nid);
    row->has_children = is_dir && dw_tree_first_child(&app->tree, nid) != DW_NODE_NONE;
    row->expanded = row->has_children && ui_bits_get(&app->tree_expanded, nid);
    (void)ui_node_focus_color(app, nid, &row->dimmed);
    row->name = dw_tree_node_name(&app->tree, nid);
}

static bool ui_push_list_row(DwUiApp *app, const DwListRow *row) {
    if (app->list_row_count >= app->list_row_cap) {
        uint32_t ncap = (app->list_row_cap == 0u) ? 256u : (app->list_row_cap * 2u);
        DwListRow *nr = (DwListRow *)realloc(app->list_rows, (size_t)ncap * sizeof(DwListRow));
        if (nr == NULL) {
            return false;
        }
        app->list_rows = nr;
        app->list_row_cap = ncap;
    }
    app->list_rows[app->list_row_count++] = *row;
    return true;
}

/*
 * Append parent's children in sort order, descending into every expanded folder.
 * guides holds the tree lines of the levels above that still have rows to come.
 */
static void ui_append_tree_children(DwUiApp *app, DwNodeId parent, uint16_t depth, uint16_t guides) {
    if (depth >= DW_TREE_MAX_DEPTH) {
        return;
    }
    uint32_t n = 0u;
    for (DwNodeId ch = dw_tree_first_child(&app->tree, parent);
         ch != DW_NODE_NONE;
         ch = dw_tree_next_sibling(&app->tree, ch)) {
        if (ui_tree_node_visible(app, ch)) {
            n++;
        }
    }
    if (n == 0u) {
        return;
    }
    DwListRow *kids = (DwListRow *)malloc((size_t)n * sizeof(DwListRow));
    if (kids == NULL) {
        return;
    }
    uint32_t filled = 0u;
    for (DwNodeId ch = dw_tree_first_child(&app->tree, parent);
         ch != DW_NODE_NONE && filled < n;
         ch = dw_tree_next_sibling(&app->tree, ch)) {
        if (ui_tree_node_visible(app, ch)) {
            ui_fill_list_row(app, ch, depth, &kids[filled]);
            filled++;
        }
    }
    if (filled > 1u) {
        qsort(kids, filled, sizeof(DwListRow), ui_list_comparator(app));
    }
    uint32_t level = (depth > DW_TREE_MAX_INDENT) ? DW_TREE_MAX_INDENT : depth;
    for (uint32_t i = 0u; i < filled; ++i) {
        kids[i].guides = guides;
        kids[i].last_child = (i + 1u == filled);
        if (!ui_push_list_row(app, &kids[i])) {
            break;
        }
        if (kids[i].expanded) {
            uint16_t below = guides;
            if (level > 0u) {
                uint16_t own = (uint16_t)(1u << (level - 1u));
                below = kids[i].last_child ? (uint16_t)(below & (uint16_t)~own) : (uint16_t)(below | own);
            }
            ui_append_tree_children(app, kids[i].node_id, (uint16_t)(depth + 1u), below);
        }
    }
    free(kids);
}

/* Column edges. Numeric columns are right-aligned, so their right edge is stored. */
typedef struct DwTreeColumns {
    float name_right;
    float long_right; /* A long name may cover the size bar and end here */
    float bar_x;
    float bar_w;      /* 0 when the pane is too narrow for bars */
    float size_right;
    float pct_right;
    float mod_right;
} DwTreeColumns;

static DwTreeColumns ui_tree_columns(const DwUiApp *app) {
    DwRect pane = app->reg.tree_pane;
    DwTreeColumns c;
    c.mod_right = pane.x + pane.w - 14.0f;
    c.pct_right = c.mod_right - 66.0f;
    c.size_right = c.pct_right - 72.0f;
    c.bar_w = (pane.w >= 460.0f) ? 64.0f : 0.0f;
    c.bar_x = c.size_right - ((c.bar_w > 0.0f) ? 84.0f : 74.0f) - c.bar_w; /* "1023.9 MiB" is 73 points wide */
    c.name_right = c.bar_x - 10.0f;
    c.long_right = (c.bar_w > 0.0f) ? c.size_right - 84.0f : c.name_right;
    return c;
}

static uint32_t ui_tree_level(const DwListRow *lr) {
    return (lr->depth > DW_TREE_MAX_INDENT) ? DW_TREE_MAX_INDENT : lr->depth;
}

static float ui_tree_indent(const DwUiApp *app, const DwListRow *lr) {
    return 8.0f + (float)ui_tree_level(lr) * app->tree_step;
}

/* Largest indent per level that leaves names on the deepest open level about 90 points. */
static float ui_tree_pick_step(const DwUiApp *app, const DwTreeColumns *c) {
    uint32_t deepest = 0u;
    for (uint32_t i = 0u; i < app->list_row_count; ++i) {
        uint32_t level = ui_tree_level(&app->list_rows[i]);
        deepest = (level > deepest) ? level : deepest;
    }
    float room = c->long_right - 14.0f - app->reg.tree_pane.x - 8.0f - DW_TREE_NAME_X - 90.0f;
    float step = 16.0f;
    while (step > 8.0f && step * (float)deepest > room) {
        step -= 4.0f;
    }
    return step;
}

/*
 * A name wider than its column: one point smaller, then across the size bar, then wrapped. Two lines
 * fit a normal row and more lines make the row taller. Returns false for names that keep the bar.
 */
static bool ui_fit_row_name(DwUiApp *app, const DwTreeColumns *c, const DwListRow *lr, float x, DwFitText *out) {
    DwFontStyle st = lr->is_dir ? DW_FONT_SANS_MEDIUM : DW_FONT_SANS_REGULAR;
    if (ui_fit_text(app, st, DW_FONT_11, DW_FONT_11, lr->name, c->name_right - 14.0f - x, 1, out)) {
        return false;
    }
    float room = c->long_right - 14.0f - x; /* 14 points stay free for the padlock */
    if (!ui_fit_text(app, st, DW_FONT_12, DW_FONT_10, lr->name, room, 1, out) &&
        !ui_fit_text(app, st, DW_FONT_10, DW_FONT_9, lr->name, room, 2, out) &&
        !ui_fit_text(app, st, DW_FONT_10, DW_FONT_9, lr->name, room, DW_FIT_LINES, out)) {
        /* Only reachable with hundreds of wide characters. The status bar shows the complete path. */
        char cut[DW_PATH_MAX];
        dw_font_truncate_path_middle(app->fonts, st, DW_FONT_10, lr->name, room, cut, sizeof(cut));
        ui_fit_single(out, DW_FONT_10, room, cut);
    }
    return true;
}

/* Stack the rows, giving extra height only to names that need three or more lines. */
static void ui_layout_list_rows(DwUiApp *app) {
    DwTreeColumns c = ui_tree_columns(app);
    float pane_w = app->reg.tree_pane.w;
    float y = 0.0f;
    app->tree_step = ui_tree_pick_step(app, &c);
    for (uint32_t i = 0u; i < app->list_row_count; ++i) {
        DwListRow *lr = &app->list_rows[i];
        float x = app->reg.tree_pane.x + ui_tree_indent(app, lr) + DW_TREE_NAME_X;
        lr->y = y;
        lr->h = DW_LIST_ROW_H;
        /* No letter is wider than its point size, so short names need no measuring */
        if (app->fonts != NULL && pane_w > 0.0f && (float)strlen(lr->name) * 10.0f > c.long_right - 14.0f - x) {
            DwFitText fit;
            (void)ui_fit_row_name(app, &c, lr, x, &fit);
            if (fit.lines > 2) {
                lr->h = 6.0f + 12.0f * (float)fit.lines;
            }
        }
        y += lr->h;
    }
    app->list_laid_w = pane_w;
}

/* Index of the row at a list position, or of the last row when y is below it. */
static int ui_list_row_at(const DwUiApp *app, float y) {
    int lo = 0;
    int hi = (int)app->list_row_count - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (app->list_rows[mid].y <= y) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return lo;
}

static void ui_update_list_scroll_range(DwUiApp *app) {
    if (app->list_laid_w != app->reg.tree_pane.w) {
        ui_layout_list_rows(app);
    }
    const DwListRow *end = (app->list_row_count > 0u) ? &app->list_rows[app->list_row_count - 1u] : NULL;
    float content_h = (end != NULL) ? end->y + end->h + 8.0f : 8.0f;
    float view_h = app->reg.list_body_rect.h;
    app->list_max_scroll_y = (content_h > view_h) ? (content_h - view_h) : 0.0f;
    app->list_scroll_y = dw_clampf(app->list_scroll_y, 0.0f, app->list_max_scroll_y);
}

static void ui_rebuild_list_rows(DwUiApp *app) {
    app->list_row_count = 0u;
    app->hover_list_row = -1;
    if (app->tree_initialized && !app->scanning && app->zoom_root < app->tree.count) {
        ui_append_tree_children(app, app->zoom_root, 0u, 0u);
    }
    ui_layout_list_rows(app);
    ui_update_list_scroll_range(app);
}

static int ui_tree_find_row(const DwUiApp *app, DwNodeId nid) {
    if (nid == DW_NODE_NONE) {
        return -1;
    }
    for (uint32_t i = 0u; i < app->list_row_count; ++i) {
        if (app->list_rows[i].node_id == nid) {
            return (int)i;
        }
    }
    return -1;
}

static void ui_tree_scroll_to_row(DwUiApp *app, int idx) {
    if (idx < 0) {
        return;
    }
    float top = app->list_rows[idx].y;
    float bot = top + app->list_rows[idx].h;
    float view_h = app->reg.list_body_rect.h;
    if (top < app->list_scroll_y) {
        app->list_scroll_y = top;
    } else if (bot > app->list_scroll_y + view_h) {
        app->list_scroll_y = bot - view_h + 8.0f;
    }
    app->list_scroll_y = dw_clampf(app->list_scroll_y, 0.0f, app->list_max_scroll_y);
}

static void ui_tree_set_expanded(DwUiApp *app, DwNodeId nid, bool expanded) {
    if (!app->tree_initialized || app->scanning || nid >= app->tree.count ||
        !ui_bits_reserve(&app->tree_expanded, app->tree.count)) {
        return;
    }
    ui_bits_set(&app->tree_expanded, nid, expanded);
    ui_rebuild_list_rows(app);
}

/* Open every folder between the current view and nid, then scroll nid into view. */
static void ui_tree_reveal_node(DwUiApp *app, DwNodeId nid) {
    if (!app->tree_initialized || app->scanning || nid == app->zoom_root ||
        !ui_node_is_descendant_of(&app->tree, nid, app->zoom_root) ||
        !ui_bits_reserve(&app->tree_expanded, app->tree.count)) {
        return;
    }
    DwNodeId up = dw_tree_parent(&app->tree, nid);
    while (up != DW_NODE_NONE && up != app->zoom_root) {
        ui_bits_set(&app->tree_expanded, up, true);
        up = dw_tree_parent(&app->tree, up);
    }
    ui_rebuild_list_rows(app);
    ui_tree_scroll_to_row(app, ui_tree_find_row(app, nid));
}

static bool ui_push_ring_arc(DwUiApp *app, const DwRingArc *arc) {
    if (app->ring_arc_count >= app->ring_arc_cap) {
        uint32_t ncap = (app->ring_arc_cap == 0u) ? 256u : (app->ring_arc_cap * 2u);
        DwRingArc *na = (DwRingArc *)realloc(app->ring_arcs, (size_t)ncap * sizeof(DwRingArc));
        if (na == NULL) {
            return false;
        }
        app->ring_arcs = na;
        app->ring_arc_cap = ncap;
    }
    app->ring_arcs[app->ring_arc_count++] = *arc;
    return true;
}

/* ----------------------------------------------------------------------------
 * Ring Colors
 *
 * Every wedge starts from the canvas color of its folder or file, so Rings, Treemap,
 * Layers and the legend agree. In OKLCH, hue, strength and lightness then move
 * separately: siblings step a few degrees of hue, a branch keeps part of its parent's
 * step, and each ring outward is a little lighter and softer.
 * -------------------------------------------------------------------------- */

typedef struct DwOklch {
    float l;
    float c;
    float h; /* Radians */
} DwOklch;

static float dw_linear_to_srgb(float c) {
    c = dw_clampf(c, 0.0f, 1.0f);
    return (c <= 0.0031308f) ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static DwOklch ui_oklch_from(SDL_FColor col) {
    float r = dw_srgb_to_linear(col.r);
    float g = dw_srgb_to_linear(col.g);
    float b = dw_srgb_to_linear(col.b);
    float l = cbrtf(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
    float m = cbrtf(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
    float s = cbrtf(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
    float ca = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
    float cb = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
    DwOklch out;
    out.l = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
    out.c = sqrtf(ca * ca + cb * cb);
    out.h = atan2f(cb, ca);
    return out;
}

static SDL_FColor ui_oklch_to(DwOklch v) {
    float ca = v.c * cosf(v.h);
    float cb = v.c * sinf(v.h);
    float l = v.l + 0.3963377774f * ca + 0.2158037573f * cb;
    float m = v.l - 0.1055613458f * ca - 0.0638541728f * cb;
    float s = v.l - 0.0894841775f * ca - 1.2914855480f * cb;
    l = l * l * l;
    m = m * m * m;
    s = s * s * s;
    SDL_FColor out;
    out.r = dw_linear_to_srgb(4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s);
    out.g = dw_linear_to_srgb(-1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s);
    out.b = dw_linear_to_srgb(-0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s);
    out.a = 1.0f;
    return out;
}

/* Same hue, lighter or darker. */
static SDL_FColor ui_shift_lightness(SDL_FColor col, float dl) {
    DwOklch v = ui_oklch_from(col);
    v.l = dw_clampf(v.l + dl, 0.0f, 1.0f);
    SDL_FColor out = ui_oklch_to(v);
    out.a = col.a;
    return out;
}

/* One folder whose children become the next ring. */
typedef struct DwRingSpan {
    DwNodeId dir;
    uint16_t depth; /* 0 = the innermost ring */
    float a0;
    float a1;
    float drift;    /* -1 to 1: how far the parent sits from its base hue */
} DwRingSpan;

/* Wedges that carry no kind, tier or age of their own may use a wide range of blues. */
static bool ui_ring_is_neutral(const DwUiApp *app, uint32_t bucket) {
    return (app->active_lens == DW_LENS_TYPE && bucket == (uint32_t)DW_FTYPE_OTHER) ||
           (app->active_lens == DW_LENS_SAFETY && bucket == (uint32_t)DW_SAFETY_PROTECTED_NOVEL);
}

/* Value the active lens groups by: file kind, cleanup tier, or age window. */
static uint32_t ui_ring_bucket(const DwUiApp *app, DwNodeId nid) {
    if (app->active_lens == DW_LENS_TYPE) {
        return dw_tree_dominant_type(&app->tree, nid);
    }
    if (app->active_lens == DW_LENS_SAFETY) {
        return dw_tree_safety_tier(&app->tree, nid);
    }
    int64_t age = dw_cushion_node_age(&app->tree, nid);
    uint32_t w = 0u;
    while (w < 4u && age > dw_age_window_seconds((DwAgeWindow)(w + 1u))) {
        ++w;
    }
    return w;
}

static SDL_FColor ui_ring_bucket_color(const DwUiApp *app, uint32_t bucket) {
    if (app->active_lens == DW_LENS_TYPE) {
        return ui_canvas_color(dw_cushion_kind_color(bucket));
    }
    if (app->active_lens == DW_LENS_SAFETY) {
        return ui_canvas_color(dw_cushion_tier_color(bucket));
    }
    int64_t age = (bucket < 4u) ? dw_age_window_seconds((DwAgeWindow)(bucket + 1u)) : 365 * 86400;
    return ui_canvas_color(dw_cushion_age_color(age));
}

/* A slice of small items: dark, with a trace of the hue most of them have. */
static SDL_FColor ui_ring_quiet(SDL_FColor col) {
    const float deg = DW_PI_F / 180.0f;
    DwOklch v = ui_oklch_from(col);
    if (v.h > 60.0f * deg && v.h < 118.0f * deg) {
        v.h = 60.0f * deg; /* Dark yellow reads as olive, dark orange as bronze */
    }
    v.l = 0.36f;
    v.c = fmaxf(v.c * 0.42f, 0.032f);
    return ui_oklch_to(v);
}

/* A wedge older than the chosen window: still on the age ramp, a step back. */
static SDL_FColor ui_ring_aged(SDL_FColor col, uint32_t step) {
    DwOklch v = ui_oklch_from(col);
    v.l *= ((step & 1u) != 0u) ? 0.74f : 0.79f;
    v.c *= 0.86f;
    return ui_oklch_to(v);
}

/* drift is -1 to 1 and moves the hue, step is the wedge's place among its siblings. */
static SDL_FColor ui_ring_shade(const DwUiApp *app, SDL_FColor base, uint32_t bucket,
                                uint16_t depth, uint32_t step, float drift) {
    const float deg = DW_PI_F / 180.0f;
    float range = 11.0f * deg;                  /* Kinds: clearly the same kind, still told apart */
    if (ui_ring_is_neutral(app, bucket)) {
        range = 30.0f * deg;                    /* Teal blue to violet blue */
    } else if (app->active_lens != DW_LENS_TYPE) {
        range = 4.0f * deg;                     /* Tiers and ages are read from the hue itself */
    }
    DwOklch v = ui_oklch_from(base);
    v.h += drift * range;
    v.c *= 1.0f - 0.05f * (float)depth;
    v.l += 0.013f * (float)depth + (((step & 1u) != 0u) ? -0.022f : 0.010f);
    return ui_oklch_to(v);
}

#define DW_RING_MAX_WEDGES 48u

static void ui_build_ring_level(DwUiApp *app, const DwRingSpan *span,
                                const float r_in_tbl[DW_RING_MAX_DEPTH],
                                const float r_out_tbl[DW_RING_MAX_DEPTH]) {
    const uint32_t level = span->depth;
    const float width = span->a1 - span->a0;
    if (level >= DW_RING_MAX_DEPTH || width < 0.018f || app->ring_arc_count >= 1200u) {
        return;
    }

    /* The largest children by size, and the bytes of all of them by lens value */
    DwNodeId top[DW_RING_MAX_WEDGES];
    uint64_t top_bytes[DW_RING_MAX_WEDGES];
    uint64_t rest_bytes[DW_FTYPE_COUNT] = { 0u };
    uint32_t top_count = 0u;
    uint32_t child_count = 0u;
    uint64_t total = 0u;
    for (DwNodeId ch = dw_tree_first_child(&app->tree, span->dir);
         ch != DW_NODE_NONE;
         ch = dw_tree_next_sibling(&app->tree, ch)) {
        uint64_t b = dw_tree_subtree_alloc(&app->tree, ch);
        if (b == 0u || dw_tree_is_deleted(&app->tree, ch)) {
            continue;
        }
        total += b;
        child_count++;
        rest_bytes[ui_ring_bucket(app, ch)] += b;
        uint32_t at = top_count;
        while (at > 0u && top_bytes[at - 1u] < b) {
            --at;
        }
        if (at < DW_RING_MAX_WEDGES) {
            uint32_t moved = ((top_count < DW_RING_MAX_WEDGES) ? top_count++ : DW_RING_MAX_WEDGES - 1u) - at;
            memmove(&top[at + 1u], &top[at], moved * sizeof(top[0]));
            memmove(&top_bytes[at + 1u], &top_bytes[at], moved * sizeof(top_bytes[0]));
            top[at] = ch;
            top_bytes[at] = b;
        }
    }
    if (total == 0u) {
        return;
    }

    static const float k_drift[8] = { 0.0f, 0.62f, -0.62f, 1.0f, -0.28f, 0.36f, -1.0f, 0.80f };
    const float min_ang = (level == 0u) ? 0.022f : 0.026f;
    float cur = span->a0;
    uint64_t shown = 0u;
    uint32_t n = 0u;
    for (; n < top_count; ++n) {
        const float w = (float)((double)top_bytes[n] / (double)total) * width;
        if (w < min_ang) {
            break;
        }
        const DwNodeId id = top[n];
        const uint32_t bucket = ui_ring_bucket(app, id);
        const float drift = dw_clampf(0.55f * span->drift + ((level == 0u) ? 1.0f : 0.5f) * k_drift[n % 8u],
                                      -1.0f, 1.0f);
        DwRingArc arc;
        memset(&arc, 0, sizeof(arc));
        arc.node_id = id;
        arc.ring_depth = (uint16_t)(level + 1u);
        arc.a0 = cur;
        arc.a1 = cur + w;
        arc.r_in = r_in_tbl[level];
        arc.r_out = r_out_tbl[level];
        arc.bytes = top_bytes[n];
        arc.is_dir = dw_tree_is_dir(&app->tree, id);
        arc.color = ui_node_focus_color(app, id, &arc.dimmed);
        if (!arc.dimmed) {
            arc.color = ui_ring_shade(app, arc.color, bucket, (uint16_t)level, n, drift);
        } else if (app->active_lens == DW_LENS_TIME && !app->use_growth_diff && app->search_query[0] == '\0') {
            arc.color = ui_ring_aged(ui_canvas_color(dw_cushion_age_color(dw_cushion_node_age(&app->tree, id))), n);
        }
        (void)ui_push_ring_arc(app, &arc);
        shown += top_bytes[n];
        rest_bytes[bucket] -= top_bytes[n];
        cur += w;

        if (arc.is_dir && w >= 0.045f) {
            const DwRingSpan next = { id, (uint16_t)(level + 1u), arc.a0, arc.a1, drift };
            ui_build_ring_level(app, &next, r_in_tbl, r_out_tbl);
        }
    }

    if (shown < total && span->a1 - cur >= 0.018f) {
        /* Everything too small to draw, in a quiet shade of whatever most of it is */
        uint32_t bucket = 0u;
        for (uint32_t k = 1u; k < (uint32_t)DW_FTYPE_COUNT; ++k) {
            bucket = (rest_bytes[k] > rest_bytes[bucket]) ? k : bucket;
        }
        DwRingArc rem;
        memset(&rem, 0, sizeof(rem));
        rem.node_id = span->dir;
        rem.ring_depth = (uint16_t)(level + 1u);
        rem.a0 = cur;
        rem.a1 = span->a1;
        rem.r_in = r_in_tbl[level];
        rem.r_out = r_out_tbl[level];
        rem.bytes = total - shown;
        rem.color = ui_ring_quiet(ui_ring_bucket_color(app, bucket));
        rem.is_other_slice = true;
        rem.other_count = child_count - n;
        (void)ui_push_ring_arc(app, &rem);
    }
}

static void ui_rebuild_rings_layout(DwUiApp *app) {
    app->ring_arc_count = 0u;
    DwRect inner = app->reg.treemap_inner;
    app->ring_cx = inner.x + inner.w * 0.5f;
    app->ring_cy = inner.y + inner.h * 0.5f;
    float min_dim = (inner.w < inner.h) ? inner.w : inner.h;
    app->ring_max_r = min_dim * 0.46f;
    if (app->ring_max_r < 80.0f) {
        app->ring_max_r = 80.0f;
    }
    app->ring_hub_r = dw_clampf(app->ring_max_r * 0.28f, 58.0f, 106.0f);

    if (!app->tree_initialized || app->scanning || app->tree.count == 0u ||
        app->zoom_root >= app->tree.count) {
        return;
    }
    float gap = 3.0f;
    float span = app->ring_max_r - (app->ring_hub_r + 6.0f) - gap * (float)(DW_RING_MAX_DEPTH - 1u);
    if (span < 40.0f) {
        return;
    }
    static const float k_weights[DW_RING_MAX_DEPTH] = { 0.29f, 0.26f, 0.23f, 0.22f };
    float r_in_tbl[DW_RING_MAX_DEPTH];
    float r_out_tbl[DW_RING_MAX_DEPTH];
    float cur_r = app->ring_hub_r + 6.0f;
    for (uint32_t d = 0u; d < DW_RING_MAX_DEPTH; ++d) {
        float w = span * k_weights[d];
        r_in_tbl[d] = cur_r;
        r_out_tbl[d] = cur_r + w;
        cur_r += w + gap;
    }

    const DwRingSpan all = { app->zoom_root, 0u, -0.5f * DW_PI_F, 1.5f * DW_PI_F, 0.0f };
    ui_build_ring_level(app, &all, r_in_tbl, r_out_tbl);
}

static void ui_sync_view_invalidation(DwUiApp *app) {
    if (!app->layout_dirty) {
        return;
    }
    app->layout_dirty = false;
    app->cushion_valid = false;
    app->cushion_hover_valid = false;
    app->cushion_sel_valid = false;
    app->rings_dirty = true;
    app->plat.valid = false;
    app->list_dirty = true;

    if (!app->tree_initialized || app->scanning || app->tree.count == 0u) {
        app->ring_arc_count = 0u;
        app->list_row_count = 0u;
        return;
    }
    if (app->zoom_root >= app->tree.count) {
        app->zoom_root = 0u;
    }
}

static void ui_rebuild_cushion(DwUiApp *app) {
    app->cushion_valid = false;
    app->cushion_hover_valid = false;
    app->cushion_sel_valid = false;

    if (!app->tree_initialized || app->scanning || app->tree.count == 0u ||
        app->renderer == NULL) {
        return;
    }
    DwRect inner = app->reg.treemap_inner;
    if (inner.w < 8.0f || inner.h < 8.0f) {
        return;
    }
    if (app->zoom_root >= app->tree.count) {
        app->zoom_root = 0u;
    }

    uint32_t pw = (uint32_t)floorf(inner.w * app->scale + 0.5f);
    uint32_t ph = (uint32_t)floorf(inner.h * app->scale + 0.5f);
    if (pw < 8u) pw = 8u;
    if (ph < 8u) ph = 8u;
    if (pw > 4096u) pw = 4096u;
    if (ph > 4096u) ph = 4096u;

    DwCushionOptions opts = ui_cushion_options(app);
    opts.width = pw;
    opts.height = ph;

    if (dw_cushion_render(&app->tree, app->zoom_root, &opts, &app->cushion_buf) != DW_OK ||
        app->cushion_buf.pixels_rgba == NULL ||
        app->cushion_buf.width == 0u || app->cushion_buf.height == 0u) {
        return;
    }

    uint32_t bw = app->cushion_buf.width;
    uint32_t bh = app->cushion_buf.height;
    if (app->cushion_rt_tex == NULL || app->cushion_tex_w != bw || app->cushion_tex_h != bh) {
        if (app->cushion_rt_tex != NULL) {
            SDL_DestroyTexture(app->cushion_rt_tex);
            app->cushion_rt_tex = NULL;
        }
        app->cushion_rt_tex = SDL_CreateTexture(app->renderer,
                                                SDL_PIXELFORMAT_RGBA32,
                                                SDL_TEXTUREACCESS_STREAMING,
                                                (int)bw,
                                                (int)bh);
        if (app->cushion_rt_tex == NULL) {
            app->cushion_tex_w = 0u;
            app->cushion_tex_h = 0u;
            return;
        }
        (void)SDL_SetTextureScaleMode(app->cushion_rt_tex, SDL_SCALEMODE_LINEAR);
        (void)SDL_SetTextureBlendMode(app->cushion_rt_tex, SDL_BLENDMODE_NONE);
        app->cushion_tex_w = bw;
        app->cushion_tex_h = bh;
    }

    void *tex_pixels = NULL;
    int tex_pitch = 0;
    if (SDL_LockTexture(app->cushion_rt_tex, NULL, &tex_pixels, &tex_pitch)) {
        size_t row_bytes = (size_t)bw * 4u;
        if (tex_pitch == (int)row_bytes) {
            memcpy(tex_pixels, app->cushion_buf.pixels_rgba, row_bytes * (size_t)bh);
        } else if (tex_pitch > 0 && (size_t)tex_pitch >= row_bytes) {
            const uint8_t *src = (const uint8_t *)app->cushion_buf.pixels_rgba;
            uint8_t *dst = (uint8_t *)tex_pixels;
            for (uint32_t row = 0u; row < bh; ++row) {
                memcpy(dst + (size_t)row * (size_t)tex_pitch,
                       src + (size_t)row * row_bytes,
                       row_bytes);
            }
        }
        SDL_UnlockTexture(app->cushion_rt_tex);
    }

    app->cushion_valid = true;
}

static DwNodeId ui_cushion_hit_test_logical(const DwUiApp *app,
                                            float mx,
                                            float my,
                                            int *out_px,
                                            int *out_py) {
    if (!app->cushion_valid || app->cushion_buf.hit_map == NULL ||
        app->cushion_buf.width == 0u || app->cushion_buf.height == 0u) {
        return DW_NODE_NONE;
    }
    DwRect inner = app->reg.treemap_inner;
    if (inner.w <= 1.0f || inner.h <= 1.0f || !dw_rect_contains(inner, mx, my)) {
        return DW_NODE_NONE;
    }
    int px = (int)floorf((mx - inner.x) * ((float)app->cushion_buf.width / inner.w));
    int py = (int)floorf((my - inner.y) * ((float)app->cushion_buf.height / inner.h));
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px >= (int)app->cushion_buf.width) px = (int)app->cushion_buf.width - 1;
    if (py >= (int)app->cushion_buf.height) py = (int)app->cushion_buf.height - 1;
    if (out_px != NULL) *out_px = px;
    if (out_py != NULL) *out_py = py;
    return dw_cushion_hit_test(&app->cushion_buf, px, py);
}

static bool ui_cushion_find_dir_box(const DwUiApp *app, DwNodeId nid, DwRect *out_log) {
    if (!app->cushion_valid || nid == DW_NODE_NONE ||
        app->cushion_buf.width == 0u || app->cushion_buf.height == 0u) {
        return false;
    }
    DwRect inner = app->reg.treemap_inner;
    float sx = inner.w / (float)app->cushion_buf.width;
    float sy = inner.h / (float)app->cushion_buf.height;
    for (uint32_t i = 0u; i < app->cushion_buf.dir_box_count; ++i) {
        const DwCushionDirBox *db = &app->cushion_buf.dir_boxes[i];
        if (db->node_id == nid) {
            out_log->x = inner.x + db->x * sx;
            out_log->y = inner.y + db->y * sy;
            out_log->w = db->w * sx;
            out_log->h = db->h * sy;
            return true;
        }
    }
    return false;
}

static bool ui_cushion_bbox_at_pixel(const DwUiApp *app,
                                     int px,
                                     int py,
                                     DwNodeId nid,
                                     DwRect *out_log) {
    if (ui_cushion_find_dir_box(app, nid, out_log)) {
        return true;
    }
    if (!app->cushion_valid || app->cushion_buf.hit_map == NULL ||
        app->cushion_buf.width == 0u || app->cushion_buf.height == 0u) {
        return false;
    }
    int w = (int)app->cushion_buf.width;
    int h = (int)app->cushion_buf.height;
    if (px < 0 || py < 0 || px >= w || py >= h) {
        return false;
    }
    const DwNodeId *hm = app->cushion_buf.hit_map;
    if (hm[(size_t)py * (size_t)w + (size_t)px] != nid) {
        return false;
    }
    int x0 = px;
    int x1 = px;
    int y0 = py;
    int y1 = py;
    size_t row_off = (size_t)py * (size_t)w;
    while (x0 > 0 && hm[row_off + (size_t)(x0 - 1)] == nid) {
        x0--;
    }
    while (x1 + 1 < w && hm[row_off + (size_t)(x1 + 1)] == nid) {
        x1++;
    }
    while (y0 > 0 && hm[(size_t)(y0 - 1) * (size_t)w + (size_t)px] == nid) {
        y0--;
    }
    while (y1 + 1 < h && hm[(size_t)(y1 + 1) * (size_t)w + (size_t)px] == nid) {
        y1++;
    }
    DwRect inner = app->reg.treemap_inner;
    float sx = inner.w / (float)w;
    float sy = inner.h / (float)h;
    out_log->x = inner.x + (float)x0 * sx;
    out_log->y = inner.y + (float)y0 * sy;
    out_log->w = (float)(x1 - x0 + 1) * sx;
    out_log->h = (float)(y1 - y0 + 1) * sy;
    return true;
}

/* Find nid's block on the canvas. Files have no stored box, so scan the hit map for one pixel. */
static bool ui_cushion_rect_for_node(const DwUiApp *app, DwNodeId nid, DwRect *out_log) {
    if (ui_cushion_find_dir_box(app, nid, out_log)) {
        return true;
    }
    if (!app->cushion_valid || nid == DW_NODE_NONE || app->cushion_buf.hit_map == NULL ||
        app->cushion_buf.width == 0u) {
        return false;
    }
    size_t w = (size_t)app->cushion_buf.width;
    size_t total = w * (size_t)app->cushion_buf.height;
    const DwNodeId *hm = app->cushion_buf.hit_map;
    for (size_t i = 0u; i < total; ++i) {
        if (hm[i] == nid) {
            return ui_cushion_bbox_at_pixel(app, (int)(i % w), (int)(i / w), nid, out_log);
        }
    }
    return false;
}

/* Tree to canvas sync: outline the hovered or selected row's block on the Treemap. */
static void ui_cushion_track_hover(DwUiApp *app, DwNodeId nid) {
    app->cushion_hover_node = nid;
    app->cushion_hover_valid = app->active_view == DW_VIEW_TREEMAP &&
                               ui_cushion_rect_for_node(app, nid, &app->cushion_hover_rect);
}

static void ui_cushion_track_selection(DwUiApp *app, DwNodeId nid) {
    app->cushion_sel_node = nid;
    app->cushion_sel_valid = app->active_view == DW_VIEW_TREEMAP &&
                             ui_cushion_rect_for_node(app, nid, &app->cushion_sel_rect);
}

/* ============================================================================
 * 7. Scan Lifecycle And 100% Async Background Post-Scan Pipeline
 * ============================================================================ */

static void ui_free_post_staging_locked(DwPostScanJob *job) {
    free(job->ready_apfs);
    job->ready_apfs = NULL;
    job->ready_apfs_count = 0u;
    job->has_apfs = false;

    dw_growth_destroy(job->ready_growth);
    job->ready_growth = NULL;
    job->has_growth = false;

    dw_worktree_list_destroy(&job->ready_worktrees);
    dw_worktree_list_init(&job->ready_worktrees);
    job->has_worktrees = false;

    dw_culprit_list_destroy(&job->ready_culprits);
    dw_culprit_list_init(&job->ready_culprits);
    dw_class_column_free(job->ready_class, job->node_count);
    job->ready_class = NULL;
    job->has_culprits = false;
}

static void ui_stop_post_scan_worker(DwUiApp *app) {
    DwPostScanJob *job = &app->post;
    if (job->thread != NULL) {
        ui_atomic_store_i32(&job->cancel, 1);
        SDL_WaitThread(job->thread, NULL);
        job->thread = NULL;
    }
    if (job->mutex != NULL) {
        SDL_LockMutex(job->mutex);
        ui_free_post_staging_locked(job);
        job->stage = DW_POST_STAGE_IDLE;
        job->finished = false;
        SDL_UnlockMutex(job->mutex);
    } else {
        ui_free_post_staging_locked(job);
    }
    ui_atomic_store_u32(&job->wt_done, 0u);
    ui_atomic_store_u32(&job->wt_total, 0u);
    job->running = false;
    job->worktrees_applied = false;
}

/*
 * Classify the worker's view of the tree and hand the result to the main thread,
 * which swaps in the class column without copying it.
 */
static void ui_worker_classify(DwPostScanJob *job, DwTree *shadow, bool verify_git) {
    if (ui_atomic_load_i32(&job->cancel) != 0) {
        return;
    }
    SDL_LockMutex(job->mutex);
    job->stage = verify_git ? DW_POST_STAGE_CLASSIFY : DW_POST_STAGE_FAST_CLASSIFY;
    SDL_UnlockMutex(job->mutex);

    DwCulpritList found;
    dw_culprit_list_init(&found);
    DwClassifyOptions opts = dw_classify_options_default();
    opts.verify_git_untracked = verify_git;
    if (dw_tree_subtree_alloc(shadow, 0u) < 50u * 1024u * 1024u) {
        opts.min_culprit_bytes = 64u * 1024u;
    }
    if (dw_classify_tree(shadow, &opts, &found) == DW_OK && ui_atomic_load_i32(&job->cancel) == 0) {
        uint64_t t_bytes[DW_SAFETY_COUNT] = { 0u };
        uint64_t a_bytes[4] = { 0u };
        uint64_t ft_bytes[DW_FTYPE_COUNT] = { 0u };
        uint32_t safe_cnt = 0u;
        DwScopeTotals home;
        memset(&home, 0, sizeof(home));
        home.node = DW_NODE_NONE;
        ui_compute_totals_from_shadow(shadow, &found, t_bytes, a_bytes, ft_bytes, &safe_cnt);
        if (job->home_node != DW_NODE_NONE) {
            ui_sum_scope(shadow, job->home_node, &home);
        }

        SDL_LockMutex(job->mutex);
        dw_culprit_list_destroy(&job->ready_culprits);
        job->ready_culprits = found;
        dw_culprit_list_init(&found);
        dw_class_column_free(job->ready_class, job->node_count);
        job->ready_class = shadow->node_class;
        shadow->node_class = NULL;
        for (int i = 0; i < DW_SAFETY_COUNT; ++i) job->ready_tier_bytes[i] = t_bytes[i];
        for (int i = 0; i < 4; ++i) job->ready_age_bytes[i] = a_bytes[i];
        for (int i = 0; i < DW_FTYPE_COUNT; ++i) job->ready_ftype_bytes[i] = ft_bytes[i];
        job->ready_safe_count = safe_cnt;
        job->ready_home = home;
        job->ready_verified = verify_git;
        job->has_culprits = true;
        SDL_UnlockMutex(job->mutex);
    }
    dw_culprit_list_destroy(&found);
    dw_class_column_free(shadow->node_class, shadow->node_class_len);
    shadow->node_class = NULL;
    shadow->node_class_len = 0u;
}

static int SDLCALL ui_post_scan_worker(void *userdata) {
    DwPostScanJob *job = (DwPostScanJob *)userdata;
    if (job == NULL || job->src_tree == NULL || job->node_count == 0u) {
        return 0;
    }

    /*
     * The worker's own view of the finished tree. Nodes, folder totals and names are
     * shared and read-only from here on. Only the class column and the growth map are
     * private to the worker, and the main thread takes them over by pointer.
     */
    DwTree shadow = *job->src_tree;
    shadow.lock = NULL;
    shadow.has_growth_diff = false;
    shadow.growth_baseline_epoch = 0;
    shadow.growth = NULL;
    shadow.node_class = NULL;
    shadow.node_class_len = 0u;

    /*
     * Step 0: Fast async first-pass classification (verify_git_untracked=false)
     * so Safety colors, Quick Wins, and Row 2 breakdowns populate in <150 ms
     * without ever blocking the main UI thread (skipped in screenshot mode,
     * which waits for Step C). Nothing may be removed on this result.
     */
    const bool live = !job->is_imported;
    if (!job->screenshot_mode || !live) {
        ui_worker_classify(job, &shadow, false);
    }

    /* The remaining steps look at this computer or write to the snapshot database, so an import skips them */

    /* Step A1: APFS local snapshot enumeration (for telemetry tooltip) */
    if (live && ui_atomic_load_i32(&job->cancel) == 0 && job->is_apfs && job->mount_point[0] != '\0') {
        DwApfsSnapshotInfo *snaps = NULL;
        uint32_t snap_cnt = 0u;
        if (dw_platform_list_apfs_snapshots(job->mount_point, &snaps, &snap_cnt) == DW_OK) {
            SDL_LockMutex(job->mutex);
            free(job->ready_apfs);
            job->ready_apfs = snaps;
            job->ready_apfs_count = snap_cnt;
            job->has_apfs = true;
            SDL_UnlockMutex(job->mutex);
        } else {
            free(snaps);
        }
    }

    /* Step A2: SQLite WAL snapshot diff + optional save (worker-local connection) */
    if (live && ui_atomic_load_i32(&job->cancel) == 0) {
        SDL_LockMutex(job->mutex);
        job->stage = DW_POST_STAGE_SNAPSHOT;
        SDL_UnlockMutex(job->mutex);

        DwSnapshotDb *db = NULL;
        const char *db_p = (job->snapshot_db_path[0] != '\0') ? job->snapshot_db_path : NULL;
        if (dw_snapshot_open(db_p, &db) == DW_OK && db != NULL) {
            DwSnapshotDiffSummary dsum;
            memset(&dsum, 0, sizeof(dsum));
            DwAgeWindow diff_win = (job->age_window == DW_AGE_ALL) ? DW_AGE_7D : job->age_window;
            DwError derr = dw_snapshot_diff_tree(db, &shadow, diff_win, 0, &dsum);
            if (derr != DW_OK && ui_atomic_load_i32(&job->cancel) == 0) {
                derr = dw_snapshot_diff_tree(db, &shadow, DW_AGE_ALL, 0, &dsum);
            }
            if (derr == DW_OK && shadow.has_growth_diff && ui_atomic_load_i32(&job->cancel) == 0) {
                /* Step C still reads the worker's map, so the main thread gets a copy */
                DwGrowthMap *copy = dw_growth_clone(shadow.growth);
                if (copy != NULL) {
                    SDL_LockMutex(job->mutex);
                    dw_growth_destroy(job->ready_growth);
                    job->ready_growth = copy;
                    job->ready_growth_baseline_epoch = shadow.growth_baseline_epoch;
                    job->ready_diff_summary = dsum;
                    job->has_growth = true;
                    SDL_UnlockMutex(job->mutex);
                }
            }
            if (ui_atomic_load_i32(&job->cancel) == 0 &&
                job->auto_save_snapshot && !job->screenshot_mode) {
                DwSnapshotSaveOptions sopts = dw_snapshot_save_options_default();
                int64_t saved_id = 0;
                if (dw_snapshot_save(db, &shadow, &sopts, &saved_id) == DW_OK) {
                    (void)dw_snapshot_prune(db, 30u);
                }
            }
            dw_snapshot_close(db);
        }
    }

    /* Step B: Cancellable 12-thread git worktree discovery with live atomic progress */
    if (live && ui_atomic_load_i32(&job->cancel) == 0) {
        ui_atomic_store_u32(&job->wt_done, 0u);
        ui_atomic_store_u32(&job->wt_total, 0u);
        SDL_LockMutex(job->mutex);
        job->stage = DW_POST_STAGE_WORKTREES;
        SDL_UnlockMutex(job->mutex);

        DwWorktreeList wt_staged;
        dw_worktree_list_init(&wt_staged);
        DwWorktreeScanOptions wopts = dw_worktree_scan_options_default();
        wopts.cancel_flag = &job->cancel;
        wopts.progress_done = &job->wt_done;
        wopts.progress_total = &job->wt_total;
        if (job->screenshot_mode) {
            wopts.scan_known_agent_roots = false;
        }
        DwError werr = dw_worktree_scan(&shadow, &wopts, &wt_staged);

        if (werr == DW_OK && ui_atomic_load_i32(&job->cancel) == 0) {
            SDL_LockMutex(job->mutex);
            dw_worktree_list_destroy(&job->ready_worktrees);
            job->ready_worktrees = wt_staged;
            job->has_worktrees = true;
            SDL_UnlockMutex(job->mutex);
        } else {
            dw_worktree_list_destroy(&wt_staged);
        }
    }

    /* Step C: Git-verified semantic classification */
    if (live) {
        ui_worker_classify(job, &shadow, true);
    }

    dw_growth_destroy(shadow.growth);
    dw_platform_release_free_memory();

    SDL_LockMutex(job->mutex);
    job->stage = DW_POST_STAGE_IDLE;
    job->finished = true;
    SDL_UnlockMutex(job->mutex);
    return 0;
}

static void ui_start_post_scan_worker(DwUiApp *app) {
    ui_stop_post_scan_worker(app);
    if (!app->tree_initialized || app->tree.count == 0u || app->post.mutex == NULL) {
        return;
    }

    DwPostScanJob *job = &app->post;
    uint32_t n = app->tree.count;
    job->src_tree = &app->tree;
    job->node_count = n;
    dw_copy_str(job->snapshot_db_path, sizeof(job->snapshot_db_path), app->snapshot_db_path);
    dw_copy_str(job->mount_point, sizeof(job->mount_point), app->tree.volume.mount_point);
    job->is_apfs = app->tree.volume.is_apfs;
    job->is_imported = app->tree.is_imported;
    job->auto_save_snapshot = app->auto_save_snapshot;
    job->screenshot_mode = app->screenshot_mode;
    job->age_window = app->age_window;
    job->home_node = DW_NODE_NONE;
    if (app->home_path[0] != '\0' && !ui_paths_equal(app->current_root_path, app->home_path)) {
        DwNodeId home = DW_NODE_NONE;
        if (ui_find_node_by_path(&app->tree, app->home_path, &home) && home != 0u) {
            job->home_node = home;
        }
    }
    job->worktrees_applied = false;
    job->finished = false;
    job->stage = app->screenshot_mode ? DW_POST_STAGE_SNAPSHOT : DW_POST_STAGE_FAST_CLASSIFY;
    ui_atomic_store_i32(&job->cancel, 0);
    ui_atomic_store_u32(&job->wt_done, 0u);
    ui_atomic_store_u32(&job->wt_total, 0u);

    job->thread = SDL_CreateThread(ui_post_scan_worker, "diskwhere_post", job);
    if (job->thread != NULL) {
        job->running = true;
    } else {
        job->stage = DW_POST_STAGE_IDLE;
    }
}

static void ui_poll_post_scan(DwUiApp *app) {
    DwPostScanJob *job = &app->post;
    if (!job->running || job->mutex == NULL) {
        return;
    }

    bool got_apfs = false;
    DwApfsSnapshotInfo *apfs = NULL;
    uint32_t apfs_cnt = 0u;

    bool got_growth = false;
    DwGrowthMap *gd = NULL;
    int64_t gd_epoch = 0;
    DwSnapshotDiffSummary gd_sum;
    memset(&gd_sum, 0, sizeof(gd_sum));

    bool got_wt = false;
    DwWorktreeList wt_list;
    dw_worktree_list_init(&wt_list);

    bool got_cls = false;
    bool cls_verified = false;
    DwCulpritList cls_list;
    dw_culprit_list_init(&cls_list);
    uint16_t *cls_column = NULL;
    uint64_t cls_tier_bytes[DW_SAFETY_COUNT];
    uint64_t cls_age_bytes[4];
    uint64_t cls_ftype_bytes[DW_FTYPE_COUNT];
    uint32_t cls_safe_count = 0u;
    DwScopeTotals cls_home;
    memset(&cls_home, 0, sizeof(cls_home));
    cls_home.node = DW_NODE_NONE;
    memset(cls_tier_bytes, 0, sizeof(cls_tier_bytes));
    memset(cls_age_bytes, 0, sizeof(cls_age_bytes));
    memset(cls_ftype_bytes, 0, sizeof(cls_ftype_bytes));

    bool is_done = false;
    uint32_t n = job->node_count;

    SDL_LockMutex(job->mutex);
    if (job->has_apfs) {
        got_apfs = true;
        apfs = job->ready_apfs;
        apfs_cnt = job->ready_apfs_count;
        job->ready_apfs = NULL;
        job->ready_apfs_count = 0u;
        job->has_apfs = false;
    }
    if (job->has_growth) {
        got_growth = true;
        gd = job->ready_growth;
        gd_epoch = job->ready_growth_baseline_epoch;
        gd_sum = job->ready_diff_summary;
        job->ready_growth = NULL;
        job->has_growth = false;
    }
    if (job->has_worktrees) {
        got_wt = true;
        wt_list = job->ready_worktrees;
        dw_worktree_list_init(&job->ready_worktrees);
        job->has_worktrees = false;
    }
    if (job->has_culprits) {
        got_cls = true;
        cls_verified = job->ready_verified;
        cls_list = job->ready_culprits;
        dw_culprit_list_init(&job->ready_culprits);
        cls_column = job->ready_class;
        for (int i = 0; i < DW_SAFETY_COUNT; ++i) cls_tier_bytes[i] = job->ready_tier_bytes[i];
        for (int i = 0; i < 4; ++i) cls_age_bytes[i] = job->ready_age_bytes[i];
        for (int i = 0; i < DW_FTYPE_COUNT; ++i) cls_ftype_bytes[i] = job->ready_ftype_bytes[i];
        cls_safe_count = job->ready_safe_count;
        cls_home = job->ready_home;
        job->ready_class = NULL;
        job->has_culprits = false;
    }
    is_done = job->finished;
    SDL_UnlockMutex(job->mutex);

    bool need_filter_refresh = false;

    if (got_apfs) {
        free(app->apfs_snapshots);
        app->apfs_snapshots = apfs;
        app->apfs_snapshot_count = apfs_cnt;
        if (app->tree_initialized && apfs_cnt > app->tree.volume.snapshot_count) {
            app->tree.volume.snapshot_count = apfs_cnt;
        }
    }

    if (got_growth) {
        if (app->tree_initialized && n == app->tree.count) {
            dw_growth_destroy(app->tree.growth);
            app->tree.growth = gd;
            gd = NULL;
            app->tree.has_growth_diff = true;
            app->tree.growth_baseline_epoch = gd_epoch;
            app->diff_summary = gd_sum;
            app->layout_dirty = true;
        }
        dw_growth_destroy(gd);
    }

    if (got_wt) {
        dw_worktree_list_destroy(&app->worktrees);
        app->worktrees = wt_list;
        job->worktrees_applied = true;
        ui_recompute_scope_stats(app);
        need_filter_refresh = true;
    }

    if (got_cls) {
        if (app->tree_initialized && n == app->tree.count) {
            dw_class_column_free(app->tree.node_class, app->tree.node_class_len);
            app->tree.node_class = cls_column;
            app->tree.node_class_len = n;
            app->class_verified = cls_verified;
            cls_column = NULL;
            dw_culprit_list_destroy(&app->culprits);
            app->culprits = cls_list;
            for (int i = 0; i < DW_SAFETY_COUNT; ++i) app->tier_bytes[i] = cls_tier_bytes[i];
            for (int i = 0; i < 4; ++i) app->age_bucket_bytes[i] = cls_age_bytes[i];
            for (int i = 0; i < DW_FTYPE_COUNT; ++i) app->ftype_bytes[i] = cls_ftype_bytes[i];
            app->safe_culprit_count = cls_safe_count;
            app->home_totals = cls_home;
            ui_recompute_scope_stats(app);
            need_filter_refresh = true;
            app->layout_dirty = true;
        } else {
            dw_culprit_list_destroy(&cls_list);
        }
        dw_class_column_free(cls_column, n);
    }

    if (is_done) {
        if (job->thread != NULL) {
            SDL_WaitThread(job->thread, NULL);
            job->thread = NULL;
        }
        job->running = false;
        app->post_scan_complete = true;
        need_filter_refresh = true; /* Groups can offer their buttons from here on */
    }

    if (need_filter_refresh) {
        ui_rebuild_filtered_lists(app);
    }
}

static void ui_wait_post_scan_worker(DwUiApp *app) {
    if (app->post.thread != NULL) {
        SDL_WaitThread(app->post.thread, NULL);
        app->post.thread = NULL;
    }
    ui_poll_post_scan(app);
    app->post.running = false;
    app->post_scan_complete = true;
}

/*
 * 100% async post-scan launch: performs ZERO full-tree walks on the main thread
 * so even 17M-node scans stay completely beachball-free. Fast classification,
 * snapshot diffing, cancellable worktree discovery, and git-verified safety
 * checks all execute on the background worker and O(1) pointer-swap back in.
 */
static void ui_begin_post_scan_analysis(DwUiApp *app, bool wait_sync) {
    if (!app->tree_initialized || app->tree.count == 0u) {
        return;
    }

    app->scope_total_bytes = dw_tree_subtree_alloc(&app->tree, 0);
    app->scope_recent_7d_bytes = dw_tree_subtree_recent_7d(&app->tree, 0);
    app->layout_dirty = true;

    ui_start_post_scan_worker(app);
    ui_rebuild_filtered_lists(app); /* Left empty during the scan */
    if (wait_sync) {
        ui_wait_post_scan_worker(app);
    }
}

static void ui_cancel_and_destroy_scanner(DwUiApp *app) {
    if (app->scanner != NULL) {
        dw_scan_cancel(app->scanner);
        (void)dw_scan_wait(app->scanner);
        dw_scan_destroy(app->scanner);
        app->scanner = NULL;
    }
    app->scanning = false;
}

static void ui_close_modal(DwUiApp *app) {
    free(app->modal.batch_nodes);
    app->modal.batch_nodes = NULL;
    app->modal.batch_node_count = 0u;
    app->modal.kind = DW_MODAL_NONE;
}

/* Scan progress stays below this until the tree is finalized. */
#define DW_SCAN_FRAC_CAP 0.96f

/* File + folder count of the newest snapshot for root_path, or 0 if there is none. */
static uint64_t ui_previous_scan_nodes(const DwUiApp *app, const char *root_path) {
    DwSnapshotDb *db = NULL;
    const char *db_p = (app->snapshot_db_path[0] != '\0') ? app->snapshot_db_path : NULL;
    if (dw_snapshot_open(db_p, &db) != DW_OK || db == NULL) {
        return 0u;
    }
    uint64_t nodes = 0u;
    uint64_t bytes = 0u;
    if (dw_snapshot_get_latest_totals(db, root_path, &nodes, &bytes) != DW_OK) {
        nodes = 0u;
    }
    dw_snapshot_close(db);
    return nodes;
}

/*
 * Progress comes from the previous scan's entry count when there is one, else
 * from the volume's used bytes. Used bytes overstate a first scan of a single
 * folder, so that case shows no time estimate.
 */
static void ui_update_scan_estimate(DwUiApp *app, double now) {
    const DwScanProgressSnapshot *p = &app->scan_progress;
    if (p->state == DW_SCAN_ROLLING_UP) {
        app->scan_frac = DW_SCAN_FRAC_CAP;
        app->scan_eta_seconds = -1.0;
        return;
    }
    if (p->state != DW_SCAN_RUNNING) {
        return;
    }

    uint64_t entries = p->files_scanned + p->dirs_scanned;
    if (p->attempt_gen != app->scan_attempt_gen || entries < app->scan_rate_entries) {
        /* Scan restarted (for example incremental fallback to full scan): reset baseline. */
        app->scan_attempt_gen = p->attempt_gen;
        app->scan_frac = 0.0f;
        app->scan_eta_seconds = -1.0;
        app->scan_entries_per_sec = 0.0;
        app->scan_rate_time = now;
        app->scan_rate_entries = entries;
    }
    double dt = now - app->scan_rate_time;
    if (dt >= 0.1 && entries >= app->scan_rate_entries) {
        double inst = (double)(entries - app->scan_rate_entries) / dt;
        double alpha = 1.0 - exp(-dt / 1.5);
        app->scan_entries_per_sec = (app->scan_entries_per_sec > 0.0)
            ? app->scan_entries_per_sec + alpha * (inst - app->scan_entries_per_sec)
            : inst;
        app->scan_rate_time = now;
        app->scan_rate_entries = entries;
    }

    double frac = 0.0;
    double eta = -1.0;
    if (app->scan_est_nodes > 0u) {
        frac = (double)entries / (double)app->scan_est_nodes;
        if (entries < app->scan_est_nodes && app->scan_entries_per_sec > 1.0) {
            eta = (double)(app->scan_est_nodes - entries) / app->scan_entries_per_sec;
        }
    } else if (app->scan_vol_used_bytes > 0u) {
        frac = (double)p->bytes_scanned / (double)app->scan_vol_used_bytes;
        if (ui_paths_equal(app->current_root_path, "/") && frac > 0.01 && frac < 1.0) {
            eta = p->elapsed_seconds * (1.0 - frac) / frac;
        }
    }
    float capped = dw_clampf((float)frac, 0.0f, DW_SCAN_FRAC_CAP);
    if (capped > app->scan_frac) {
        app->scan_frac = capped;
    }
    app->scan_eta_seconds = (p->elapsed_seconds >= 0.5) ? eta : -1.0;
}

/* Size and free space of the volume that holds path. False where the system cannot tell. */
static bool ui_volume_space(const char *path, uint64_t *total, uint64_t *unused, uint64_t *available) {
#if !defined(_WIN32)
#if defined(__APPLE__)
    if (ui_paths_equal(path, "/")) {
        path = "/System/Volumes/Data"; /* "/" itself is the small sealed system volume */
    }
#endif
    struct statvfs sv;
    if (statvfs(path, &sv) != 0 || sv.f_blocks <= sv.f_bfree) {
        return false;
    }
    uint64_t unit = (sv.f_frsize > 0u) ? (uint64_t)sv.f_frsize : (uint64_t)sv.f_bsize;
    *total = (uint64_t)sv.f_blocks * unit;
    *unused = (uint64_t)sv.f_bfree * unit;
    *available = (uint64_t)sv.f_bavail * unit;
    return true;
#else
    (void)path;
    (void)total;
    (void)unused;
    (void)available;
    return false;
#endif
}

/* Show the launch screen. Nothing is scanned until the user picks a location there. */
static void ui_picker_open(DwUiApp *app) {
    DwPicker *k = &app->picker;
    int sel = ui_paths_equal(app->current_root_path, "/") ? DW_PICK_DISK : DW_PICK_HOME;
    memset(k, 0, sizeof(*k));
    k->open = true;
    k->sel = (app->home_path[0] == '\0') ? DW_PICK_DISK : sel;
    app->current_root_path[0] = '\0';
    app->layout_dirty = true;

    DwSnapshotDb *db = NULL;
    if (dw_snapshot_open((app->snapshot_db_path[0] != '\0') ? app->snapshot_db_path : NULL, &db) != DW_OK ||
        db == NULL) {
        return;
    }
    const char *const paths[2] = { app->home_path, "/" };
    for (int i = 0; i < 2; ++i) {
        DwSnapshotList list;
        dw_snapshot_list_init(&list);
        if (paths[i][0] != '\0' && dw_snapshot_list(db, paths[i], &list) == DW_OK && list.count > 0u) {
            int64_t age = (int64_t)time(NULL) - list.items[0].created_epoch;
            char ago[24];
            dw_format_age((age > 0) ? age : 0, ago, sizeof(ago));
            dw_format_bytes(list.items[0].total_alloc_bytes, k->size[i], sizeof(k->size[i]));
            (void)snprintf(k->scanned[i], sizeof(k->scanned[i]), "Scanned %.16s Ago", ago);
        }
        dw_snapshot_list_destroy(&list);
    }
    dw_snapshot_close(db);
}

static void ui_platters_free_picture(DwPlattersUi *p);

static void ui_start_scan_ex(DwUiApp *app, const char *root_path, bool force_full) {
    if (root_path == NULL || root_path[0] == '\0') {
        return;
    }
    ui_stop_post_scan_worker(app);
    ui_cancel_and_destroy_scanner(app);

    dw_copy_str(app->current_root_path, sizeof(app->current_root_path), root_path);
    app->zoom_root = 0u;
    app->hover_node = DW_NODE_NONE;
    app->selected_node = DW_NODE_NONE;
    app->spotlight_tier = -1;
    app->spotlight_ftype = -1;
    app->culprit_filter = DW_CFILT_ALL;
    app->scope_whole_disk = false;
    app->expanded_rule_id = DW_RULE_NONE;
    app->home_totals.node = DW_NODE_NONE;
    app->nav_count = 0;
    app->nav_pos = 0;
    ui_bits_clear(&app->tree_expanded);
    ui_bits_clear(&app->search_hits);
    app->scroll_y = 0.0f;
    app->list_scroll_y = 0.0f;
    app->popover.open = false;
    app->ctx_menu.open = false;
    ui_close_modal(app);
    app->post_scan_complete = false;
    app->class_verified = false;
    app->scan_done_time = 0.0;
    memset(&app->diff_summary, 0, sizeof(app->diff_summary));
    memset(&app->scan_progress, 0, sizeof(app->scan_progress));

    for (int i = 0; i < DW_SAFETY_COUNT; ++i) {
        app->tier_bytes[i] = 0u;
        app->scope_tier_bytes[i] = 0u;
    }
    for (int i = 0; i < 4; ++i) {
        app->age_bucket_bytes[i] = 0u;
        app->scope_age_bytes[i] = 0u;
    }
    for (int i = 0; i < DW_FTYPE_COUNT; ++i) {
        app->ftype_bytes[i] = 0u;
        app->scope_ftype_bytes[i] = 0u;
    }
    app->safe_culprit_count = 0u;
    app->scope_total_bytes = 0u;
    app->scope_safe_count = 0u;
    app->scope_agent_wt_bytes = 0u;
    app->scope_wt_count = 0u;
    app->scope_recent_7d_bytes = 0u;

    dw_culprit_list_destroy(&app->culprits);
    dw_culprit_list_init(&app->culprits);
    dw_worktree_list_destroy(&app->worktrees);
    dw_worktree_list_init(&app->worktrees);
    app->qw_row_count = 0u;
    app->recent_count = 0u;
    app->ring_arc_count = 0u;
    app->list_row_count = 0u;
    app->filt_worktree_count = 0u;
    ui_platters_free_picture(&app->plat);
    app->cushion_valid = false;
    app->cushion_hover_valid = false;
    app->cushion_sel_valid = false;
    app->rings_dirty = true;
    app->list_dirty = true;

    app->scan_vol_used_bytes = 0u;
    app->scan_frac = 0.0f;
    app->scan_eta_seconds = -1.0;
    app->scan_entries_per_sec = 0.0;
    app->scan_rate_time = dw_platform_monotonic_seconds();
    app->scan_rate_entries = 0u;
    app->scan_attempt_gen = 0u;
    app->scan_current_dir[0] = '\0';
    app->scan_est_nodes = ui_previous_scan_nodes(app, root_path);
    uint64_t vol_total, vol_unused, vol_available;
    if (ui_volume_space(root_path, &vol_total, &vol_unused, &vol_available)) {
        app->scan_vol_used_bytes = vol_total - vol_unused;
    }

    if (!app->tree_initialized) {
        if (dw_tree_init(&app->tree, root_path) != DW_OK) {
            ui_show_toast(app, DW_TOAST_ERROR, "Failed To Initialize Scan Tree");
            return;
        }
        app->tree_initialized = true;
    } else {
        if (dw_tree_reset(&app->tree, root_path) != DW_OK) {
            ui_show_toast(app, DW_TOAST_ERROR, "Failed To Reset Scan Tree");
            return;
        }
    }

    DwScanOptions sopts = dw_scan_options_default();
    sopts.thread_count = app->thread_count;
    sopts.use_cache = (!force_full) && app->use_cache;
    sopts.save_cache = app->save_cache;
    sopts.cache_dir = (app->cache_dir[0] != '\0') ? app->cache_dir : NULL;
    DwError err = dw_scan_start(root_path, &app->tree, &sopts, &app->scanner);
    if (err != DW_OK) {
        char msg[192];
        (void)snprintf(msg, sizeof(msg), "Scan Failed: %s", dw_error_string(err));
        ui_show_toast(app, DW_TOAST_ERROR, msg);
        ui_picker_open(app);
        return;
    }
    /* The scanner may rewrite the root (/System/Volumes/Data becomes "/"). */
    dw_tree_lock(&app->tree);
    dw_copy_str(app->current_root_path, sizeof(app->current_root_path), app->tree.root_path);
    dw_tree_unlock(&app->tree);
    app->scanning = true;
    app->picker.open = false;
    app->layout_dirty = true;
}

static void ui_start_scan(DwUiApp *app, const char *root_path) {
    ui_start_scan_ex(app, root_path, false);
}

static void ui_poll_scan(DwUiApp *app) {
    if (!app->scanning || app->scanner == NULL) {
        return;
    }
    dw_scan_poll_progress(app->scanner, &app->scan_progress);
    double now = dw_platform_monotonic_seconds();
    ui_update_scan_estimate(app, now);

    char cur_dir[DW_PATH_MAX];
    dw_scan_current_dir(app->scanner, cur_dir, sizeof(cur_dir));
    if (cur_dir[0] != '\0') {
        dw_copy_str(app->scan_current_dir, sizeof(app->scan_current_dir), cur_dir);
    }

    if (app->scan_progress.state == DW_SCAN_DONE ||
        app->scan_progress.state == DW_SCAN_CANCELLED ||
        app->scan_progress.state == DW_SCAN_ERROR) {
        DwScanState final_state = app->scan_progress.state;
        DwError wait_err = dw_scan_wait(app->scanner);
        dw_scan_poll_progress(app->scanner, &app->scan_progress);

        /* The scan already freed its large tables, so this is quick */
        dw_scan_destroy(app->scanner);
        app->scanner = NULL;
        app->scanning = false;
        app->scan_done_time = now;

        if (final_state == DW_SCAN_DONE && wait_err == DW_OK) {
            if (app->scan_progress.was_incremental) {
                char msg[128];
                if (app->scan_progress.dirty_dirs_rescanned == 0u) {
                    (void)snprintf(msg, sizeof(msg), "Up To Date In %.2fs",
                                   app->scan_progress.elapsed_seconds);
                } else {
                    (void)snprintf(msg, sizeof(msg), "Updated %llu Changed %s In %.2fs",
                                   (unsigned long long)app->scan_progress.dirty_dirs_rescanned,
                                   app->scan_progress.dirty_dirs_rescanned == 1u ? "Folder" : "Folders",
                                   app->scan_progress.elapsed_seconds);
                }
                ui_show_toast(app, DW_TOAST_INFO, msg);
            }
            ui_begin_post_scan_analysis(app, false);
        } else if (final_state == DW_SCAN_CANCELLED) {
            ui_show_toast(app, DW_TOAST_INFO, "Scan Cancelled");
            ui_picker_open(app); /* A partial tree has no totals to show */
        } else {
            char msg[192];
            (void)snprintf(msg, sizeof(msg), "Scan Error: %s", dw_error_string(wait_err));
            ui_show_toast(app, DW_TOAST_ERROR, msg);
            ui_picker_open(app);
        }
    }
}

/* ============================================================================
 * 8. Open Folder Callback (Thread-Safe Via SDL User Event)
 * ============================================================================ */

static void SDLCALL ui_open_folder_cb(void *userdata, const char *const *filelist, int filter) {
    (void)filter;
    if (filelist == NULL || filelist[0] == NULL || filelist[0][0] == '\0') {
        return;
    }
    Uint32 ev_type = (Uint32)(uintptr_t)userdata;
    if (ev_type == 0u) {
        return;
    }
    size_t len = strlen(filelist[0]);
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return;
    }
    memcpy(copy, filelist[0], len + 1u);

    SDL_Event ev;
    SDL_zero(ev);
    ev.type = ev_type;
    ev.user.data1 = copy;
    if (!SDL_PushEvent(&ev)) {
        free(copy);
    }
}

static void ui_trigger_open_folder(DwUiApp *app) {
    if (app->open_folder_event == 0u || app->window == NULL) {
        return;
    }
    const char *def_loc = (app->current_root_path[0] != '\0') ? app->current_root_path : app->home_path;
    if (def_loc[0] == '\0') {
        def_loc = NULL;
    }
    SDL_ShowOpenFolderDialog(ui_open_folder_cb,
                             (void *)(uintptr_t)app->open_folder_event,
                             app->window,
                             def_loc,
                             false);
}

/* ============================================================================
 * 9. Safety Guard FSM, Trash, Permanent Delete, And OS Actions
 * ============================================================================ */

static void ui_close_popover(DwUiApp *app) {
    app->popover.open = false;
    app->popover.node_id = DW_NODE_NONE;
}

static void ui_open_popover(DwUiApp *app, DwNodeId node_id, float anchor_x, float anchor_y) {
    if (!app->tree_initialized || app->scanning || node_id == DW_NODE_NONE ||
        node_id == 0u || node_id >= app->tree.count ||
        (dw_tree_flags(&app->tree, node_id) & DW_FLAG_DELETED) != 0u) {
        ui_close_popover(app);
        return;
    }
    app->ctx_menu.open = false;
    app->selected_node = node_id;
    app->popover.open = true;
    app->popover.node_id = node_id;
    app->popover.culprit_index = ui_find_culprit_for_node(app, node_id);
    app->popover.is_dir = (dw_tree_flags(&app->tree, node_id) & DW_FLAG_DIR) != 0u;
    app->popover.anchor_x = anchor_x;
    app->popover.anchor_y = anchor_y;
}

/* A culprit that contained a removed item is smaller now. */
static void ui_refresh_culprit_sizes(DwUiApp *app) {
    for (uint32_t i = 0u; i < app->culprits.count; ++i) {
        DwCulpritItem *it = &app->culprits.items[i];
        if (it->node_id < app->tree.count) {
            it->alloc_size = dw_tree_subtree_alloc(&app->tree, it->node_id);
            it->private_size = dw_tree_subtree_private(&app->tree, it->node_id);
        }
    }
}

static void ui_apply_node_removed_from_tree(DwUiApp *app, DwNodeId node_id) {
    /* Stop and join any background post-scan thread BEFORE mutating app->tree. */
    ui_stop_post_scan_worker(app);
    dw_tree_mark_deleted(&app->tree, node_id);
    ui_refresh_culprit_sizes(app);
    if (app->popover.open && (app->popover.node_id == node_id ||
        ui_node_is_descendant_of(&app->tree, app->popover.node_id, node_id))) {
        ui_close_popover(app);
    }
    if (app->zoom_root == node_id || ui_node_is_descendant_of(&app->tree, app->zoom_root, node_id)) {
        app->zoom_root = (dw_tree_parent(&app->tree, node_id) != DW_NODE_NONE) ? dw_tree_parent(&app->tree, node_id) : 0u;
    }
    if (app->selected_node == node_id || ui_node_is_descendant_of(&app->tree, app->selected_node, node_id)) {
        app->selected_node = DW_NODE_NONE;
    }
    if (app->hover_node == node_id || ui_node_is_descendant_of(&app->tree, app->hover_node, node_id)) {
        app->hover_node = DW_NODE_NONE;
    }
    ui_recompute_tier_totals(app);
    ui_rebuild_filtered_lists(app);
    app->layout_dirty = true;
}

/*
 * Live process checks take about 4 ms by name and 15 ms by path. They run on a click, once per item, and
 * again right before an item goes, never per frame.
 */
static bool ui_culprit_is_running(const DwCulpritItem *it) {
    return it->is_process_running || dw_platform_is_process_running(it->owning_process);
}

/* True when an app that owns the item runs, or any process has something open in it. */
static bool ui_node_in_use(const DwUiApp *app, DwNodeId node_id) {
    char path[DW_PATH_MAX];
    char live[DW_PATH_MAX];
    int ci = ui_find_culprit_for_node(app, node_id);
    if (ci >= 0 && ui_culprit_is_running(&app->culprits.items[ci])) {
        return true;
    }
    /* A path that no longer resolves is not in use. The removal itself reports that it is gone. */
    return node_id < app->tree.count &&
           dw_tree_build_path(&app->tree, node_id, path, sizeof(path), NULL) == DW_OK &&
           dw_platform_canonical_path(path, live, sizeof(live)) == DW_OK &&
           dw_platform_path_has_active_process(path);
}

/*
 * A group member that can go right now, with its path, or NULL. The dialog counts with this and the removal
 * asks again, so both leave out the same items.
 */
static const DwCulpritItem *ui_batch_ready(const DwUiApp *app, DwNodeId node_id, uint16_t rule_id,
                                           char path[DW_PATH_MAX]) {
    const DwCulpritItem *it = ui_batch_candidate(app, node_id, rule_id);
    if (it == NULL || ui_culprit_is_running(it) ||
        dw_tree_build_path(&app->tree, node_id, path, DW_PATH_MAX, NULL) != DW_OK ||
        dw_platform_path_has_active_process(path)) {
        return NULL;
    }
    return it;
}

/*
 * True when a Git checkout holds the item, so Git has to confirm that it is untracked. The scan knows the
 * checkouts inside its root. The disk also knows those above it and new ones. Anything unclear counts as yes.
 */
static bool ui_is_in_checkout(const DwTree *tree, DwNodeId node_id, const char *path) {
    for (DwNodeId id = node_id; id != DW_NODE_NONE; id = dw_tree_parent(tree, id)) {
        if ((dw_tree_flags(tree, id) & (DW_FLAG_GIT_REPO | DW_FLAG_GIT_WORKTREE)) != 0u) {
            return true;
        }
    }
    char probe[DW_PATH_MAX];
    char live[DW_PATH_MAX];
    size_t n = strlen(path);
    if (n + sizeof("/.git") > sizeof(probe)) {
        return true;
    }
    memcpy(probe, path, n + 1u);
    while (n > 0u) {
        --n;
        if (!ui_is_path_sep(probe[n])) {
            continue;
        }
        memcpy(probe + n, "/.git", sizeof("/.git"));
        if (dw_platform_canonical_path(probe, live, sizeof(live)) != DW_ERR_NOT_FOUND) {
            return true;
        }
    }
    return false;
}

/*
 * Last look at a classified item on disk. The scan may be old, and a secret, a link or a tracked file added
 * since then keeps the item. Only DW_OK allows the removal, and a failed Git check is never repeated without Git.
 */
static DwError ui_verify_live_target(const DwUiApp *app, DwNodeId node_id, const char *path) {
    return dw_classifier_verify_live_cleanup_target(path, ui_is_in_checkout(&app->tree, node_id, path));
}

static const char *ui_folder_noun(uint32_t count) {
    return (count == 1u) ? "Folder" : "Folders";
}

static void ui_open_batch_group_modal(DwUiApp *app, uint32_t qw_idx, bool permanent) {
    if (!ui_require_cleanup(app) || qw_idx >= app->qw_row_count) {
        return;
    }
    const DwQuickWinRow *row = &app->qw_rows[qw_idx];
    if (!row->is_group || row->rule_id == DW_RULE_NONE) {
        return;
    }
    DwNodeId *nodes = (DwNodeId *)malloc((size_t)app->culprits.count * sizeof(DwNodeId) + 1u);
    if (nodes == NULL) {
        ui_show_toast(app, DW_TOAST_ERROR, "Out Of Memory Preparing Batch Cleanup");
        return;
    }

    /*
     * Freeze the visible members of the group (scope, search and filter) that may be removed. The counts and
     * bytes in the dialog cover exactly these, and confirming can never reach anything else.
     */
    DwNodeId scope = ui_active_scope_root(app);
    uint32_t n = 0u;
    uint32_t skipped = 0u;
    uint64_t disk_bytes = 0u;
    uint64_t private_bytes = 0u;
    uint64_t files = 0u;
    DwSafetyTier max_tier = DW_SAFETY_SAFE_REGENERABLE;
    for (uint32_t i = 0u; i < app->culprits.count; ++i) {
        const DwCulpritItem *it = &app->culprits.items[i];
        if (it->rule_id != row->rule_id || !ui_culprit_matches_active_view(app, it, scope)) {
            continue;
        }
        char path[DW_PATH_MAX];
        if (ui_batch_ready(app, it->node_id, row->rule_id, path) == NULL) {
            skipped++;
            continue;
        }
        DwSafetyTier tier = (DwSafetyTier)dw_tree_safety_tier(&app->tree, it->node_id);
        tier = (it->safety_tier > tier) ? it->safety_tier : tier;
        max_tier = (tier > max_tier) ? tier : max_tier;
        nodes[n++] = it->node_id;
        disk_bytes += it->alloc_size;
        private_bytes += it->private_size;
        files += dw_tree_subtree_file_count(&app->tree, it->node_id);
    }
    if (n == 0u) {
        free(nodes);
        ui_show_toast(app, DW_TOAST_INFO, (skipped > 0u) ? "Nothing To Remove, All Items Are Protected Or Running"
                                                         : "No Matching Folders In This View");
        return;
    }

    ui_close_popover(app);
    ui_close_modal(app);
    DwSafetyModal *m = &app->modal;
    memset(m, 0, sizeof(*m));
    m->kind = permanent ? DW_MODAL_BATCH_DELETE_GROUP : DW_MODAL_BATCH_TRASH_GROUP;
    m->is_permanent = permanent;
    m->node_id = DW_NODE_NONE;
    m->batch_rule_id = row->rule_id;
    m->batch_count = n;
    m->batch_skipped = skipped;
    m->batch_nodes = nodes;
    m->batch_node_count = n;
    m->tier = max_tier;
    m->physical_bytes = disk_bytes;
    m->reclaimable_bytes = private_bytes;
    m->reclaim_known = true;
    m->file_count = (files < UINT32_MAX) ? (uint32_t)files : UINT32_MAX;
    (void)snprintf(m->path, sizeof(m->path), "%u %s (%s)", n, ui_folder_noun(n), row->title);
    (void)snprintf(m->title, sizeof(m->title), permanent ? "Delete %u %s Permanently" : "Move %u %s To Trash", n,
                   ui_folder_noun(n));
    dw_copy_str(m->confirm_label, sizeof(m->confirm_label), permanent ? "Delete Permanently" : "Move To Trash");

    const char *undone = permanent ? " This Cannot Be Undone." : "";
    if (skipped > 0u) {
        (void)snprintf(m->reason, sizeof(m->reason), "%u Skipped As Protected Or Running.%s", skipped, undone);
    } else {
        dw_copy_str(m->reason, sizeof(m->reason), permanent ? undone + 1 : row->reason);
    }
}

/* Bring the view, the selection and every total in line after nodes were marked deleted. */
static void ui_sync_after_removals(DwUiApp *app) {
    /* Walk zoom_root up to the nearest non-deleted ancestor (including if an ancestor was deleted) */
    if (app->zoom_root >= app->tree.count) {
        app->zoom_root = 0u;
    }
    if (app->zoom_root != 0u) {
        DwNodeId anc = app->zoom_root;
        DwNodeId highest_del = DW_NODE_NONE;
        uint32_t guard = 0u;
        while (anc != DW_NODE_NONE && anc < app->tree.count && guard < 512u) {
            if ((dw_tree_flags(&app->tree, anc) & DW_FLAG_DELETED) != 0u) {
                highest_del = anc;
            }
            anc = dw_tree_parent(&app->tree, anc);
            guard++;
        }
        if (highest_del != DW_NODE_NONE) {
            DwNodeId p = dw_tree_parent(&app->tree, highest_del);
            app->zoom_root = (p != DW_NODE_NONE && p < app->tree.count) ? p : 0u;
        }
    }

    ui_close_popover(app);
    app->ctx_menu.open = false;
    app->selected_node = DW_NODE_NONE;
    app->hover_node = DW_NODE_NONE;
    app->hover_ring_idx = -1;
    app->hover_list_row = -1;
    app->selected_card_vis_idx = -1;
    app->expanded_rule_id = DW_RULE_NONE;
    ui_refresh_culprit_sizes(app);
    ui_recompute_tier_totals(app);
    ui_rebuild_filtered_lists(app);
    app->layout_dirty = true;
}

/*
 * Take folders out of the tree that a cleanup below top has removed from disk. Returns false without memory
 * for the list, and then only a rescan brings the tree up to date.
 */
static bool ui_drop_missing_folders(DwUiApp *app, DwNodeId top) {
    DwNodeId *gone = NULL; /* Marking reorders siblings, so the walk finishes first */
    size_t n = 0u;
    size_t cap = 0u;
    bool skip = false;
    for (DwNodeId id = top; id != DW_NODE_NONE; id = dw_tree_walk_next(&app->tree, top, id, !skip)) {
        char path[DW_PATH_MAX];
        char live[DW_PATH_MAX];
        skip = dw_tree_is_deleted(&app->tree, id);
        if (skip || !dw_tree_is_dir(&app->tree, id) ||
            dw_tree_build_path(&app->tree, id, path, sizeof(path), NULL) != DW_OK ||
            dw_platform_canonical_path(path, live, sizeof(live)) != DW_ERR_NOT_FOUND) {
            continue;
        }
        if (n == cap) {
            size_t ncap = (cap == 0u) ? 64u : cap * 2u;
            DwNodeId *grown = (DwNodeId *)realloc(gone, ncap * sizeof(DwNodeId));
            if (grown == NULL) {
                free(gone);
                return false;
            }
            gone = grown;
            cap = ncap;
        }
        gone[n++] = id;
        skip = true;
    }
    for (size_t i = 0u; i < n; ++i) {
        dw_tree_mark_deleted(&app->tree, gone[i]);
    }
    free(gone);
    return true;
}

static void ui_execute_batch_group(DwUiApp *app,
                                   DwNodeId *batch_nodes,
                                   uint32_t batch_node_count,
                                   uint16_t rule_id,
                                   bool permanent) {
    if (!ui_require_cleanup(app) || rule_id == DW_RULE_NONE || batch_nodes == NULL || batch_node_count == 0u) {
        free(batch_nodes);
        return;
    }
    ui_stop_post_scan_worker(app);
    ui_close_popover(app);

    uint32_t removed = 0u;
    uint32_t skipped = 0u;
    uint32_t failed = 0u;
    uint64_t disk_bytes = 0u;
    uint64_t private_bytes = 0u;

    for (uint32_t i = 0u; i < batch_node_count; ++i) {
        /* The dialog may have been open for a while, so every item is checked again right before it goes */
        DwNodeId nid = batch_nodes[i];
        char path[DW_PATH_MAX];
        const DwCulpritItem *it = ui_batch_ready(app, nid, rule_id, path);
        if (it == NULL || ui_verify_live_target(app, nid, path) != DW_OK) {
            skipped++;
            continue;
        }
        DwError err = permanent
            ? dw_platform_delete_permanently(path)
            : dw_platform_move_to_trash(path);
        if (err == DW_OK) {
            dw_tree_mark_deleted(&app->tree, nid);
            disk_bytes += it->alloc_size;
            private_bytes += it->private_size;
            removed++;
        } else {
            failed++;
        }
    }
    free(batch_nodes);

    char rest[64] = "";
    if (skipped > 0u && failed > 0u) {
        (void)snprintf(rest, sizeof(rest), ", %u Skipped, %u Failed", skipped, failed);
    } else if (skipped > 0u || failed > 0u) {
        (void)snprintf(rest, sizeof(rest), ", %u %s", skipped + failed, (skipped > 0u) ? "Skipped" : "Failed");
    }
    char msg[256];
    if (removed > 0u) {
        ui_sync_after_removals(app);

        char on_disk[32], freed[32];
        dw_format_bytes(disk_bytes, on_disk, sizeof(on_disk));
        dw_format_bytes(private_bytes, freed, sizeof(freed));
        if (permanent) {
            (void)snprintf(msg, sizeof(msg), "Deleted %u %s (%s On Disk, Est. %s Freed%s)", removed,
                           ui_folder_noun(removed), on_disk, freed, rest);
        } else {
            (void)snprintf(msg, sizeof(msg), "Moved %u %s To Trash (%s On Disk%s)", removed,
                           ui_folder_noun(removed), on_disk, rest);
        }
        ui_show_toast(app, (failed > 0u) ? DW_TOAST_ERROR : DW_TOAST_SUCCESS, msg);
    } else {
        (void)snprintf(msg, sizeof(msg), "Nothing Was Removed%s", rest);
        ui_show_toast(app, (failed > 0u) ? DW_TOAST_ERROR : DW_TOAST_INFO, msg);
    }
}

/* Remove one item. The caller has asked the user, except for an idle Safe cache that goes to the Trash. */
static void ui_execute_remove_node(DwUiApp *app, DwNodeId node_id, bool permanent) {
    if (!ui_require_cleanup(app)) {
        return;
    }
    char path[DW_PATH_MAX];
    if (!ui_can_remove(app, node_id) ||
        dw_tree_build_path(&app->tree, node_id, path, sizeof(path), NULL) != DW_OK) {
        ui_show_toast(app, DW_TOAST_ERROR, "This Item Can No Longer Be Removed");
        return;
    }
    char on_disk[32], freed[32];
    dw_format_bytes(dw_tree_subtree_alloc(&app->tree, node_id), on_disk, sizeof(on_disk));
    dw_format_bytes(dw_tree_subtree_private(&app->tree, node_id), freed, sizeof(freed));

    ui_stop_post_scan_worker(app);
    /* Your Files go on the user's word alone. Anything DiskWhere called a cache has to still look like one. */
    bool classified = dw_tree_safety_tier(&app->tree, node_id) != DW_SAFETY_PROTECTED_NOVEL ||
                      ui_find_culprit_for_node(app, node_id) >= 0;
    if (classified && ui_verify_live_target(app, node_id, path) != DW_OK) {
        ui_show_toast(app, DW_TOAST_ERROR, "Live Safety Check Failed, Rescan First");
        return;
    }
    DwError err = permanent ? dw_platform_delete_permanently(path) : dw_platform_move_to_trash(path);
    const char *name = dw_tree_node_name(&app->tree, node_id);
    char msg[DW_LABEL_MAX + 160];
    if (err != DW_OK) {
        /* A folder can fail halfway, and then the sizes on screen are too large */
        const char *hint = (permanent && err != DW_ERR_SAFETY_BLOCKED) ? ", Rescan To Update Sizes" : "";
        (void)snprintf(msg, sizeof(msg), "%s: %s%s", permanent ? "Delete Failed" : "Move To Trash Failed",
                       dw_error_string(err), hint);
        ui_show_toast(app, DW_TOAST_ERROR, msg);
        return;
    }

    ui_apply_node_removed_from_tree(app, node_id);
    if (permanent) {
        (void)snprintf(msg, sizeof(msg), "Deleted %s (%s On Disk, Est. %s Freed)", name, on_disk, freed);
    } else {
        (void)snprintf(msg, sizeof(msg), "Moved %s To Trash (%s On Disk)", name, on_disk);
    }
    ui_show_toast(app, DW_TOAST_SUCCESS, msg);
}

static void ui_open_node_delete_modal(DwUiApp *app, DwNodeId node_id, int culprit_idx, bool permanent) {
    /* Single gate shared by buttons, context menu, and keyboard shortcuts. */
    if (!ui_require_cleanup(app) || node_id >= app->tree.count || dw_tree_is_deleted(&app->tree, node_id)) {
        return;
    }
    if (node_id == 0u) {
        ui_show_toast(app, DW_TOAST_ERROR,
                      permanent ? "Cannot Delete Scan Root Directory" : "Cannot Trash Scan Root Directory");
        return;
    }
    if (ui_node_is_protected(app, node_id)) {
        ui_show_toast(app, DW_TOAST_INFO, "Protected Folder Or System File: Removal Is Disabled");
        return;
    }

    DwSafetyTier tier = (DwSafetyTier)dw_tree_safety_tier(&app->tree, node_id);
    bool is_running = ui_node_in_use(app, node_id);
    bool has_culprit = false;
    const char *owning_proc = "";
    const char *reason = dw_classifier_rule_reason(dw_tree_rule_id(&app->tree, node_id));

    if (culprit_idx < 0 ||
        (uint32_t)culprit_idx >= app->culprits.count ||
        app->culprits.items[culprit_idx].node_id != node_id) {
        culprit_idx = ui_find_culprit_for_node(app, node_id);
    }
    if (culprit_idx >= 0 && (uint32_t)culprit_idx < app->culprits.count &&
        app->culprits.items[culprit_idx].node_id == node_id) {
        const DwCulpritItem *ci = &app->culprits.items[culprit_idx];
        tier = ci->safety_tier;
        has_culprit = true;
        owning_proc = (is_running && ui_culprit_is_running(ci)) ? ci->owning_process : "";
        if (ci->reason[0] != '\0') {
            reason = ci->reason;
        }
    }
    if ((DwSafetyTier)dw_tree_safety_tier(&app->tree, node_id) == DW_SAFETY_PROTECTED_NOVEL) {
        tier = DW_SAFETY_PROTECTED_NOVEL;
    }

    /*
     * Move To Trash stays 1-click instant for non-running Safe Regenerable items. Without a culprit entry
     * nothing says which app owns the item, so that case asks first.
     */
    if (!permanent && tier == DW_SAFETY_SAFE_REGENERABLE && has_culprit && !is_running) {
        ui_execute_remove_node(app, node_id, false);
        return;
    }

    ui_close_modal(app);
    DwSafetyModal *m = &app->modal;
    memset(m, 0, sizeof(*m));
    m->kind = permanent ? DW_MODAL_DELETE_PERMANENT : DW_MODAL_TRASH_NODE;
    m->is_permanent = permanent;
    m->node_id = node_id;
    m->item_index = culprit_idx;
    m->tier = tier;
    m->is_process_running = is_running;
    dw_copy_str(m->owning_process, sizeof(m->owning_process), owning_proc);
    (void)dw_tree_build_path(&app->tree, node_id, m->path, sizeof(m->path), NULL);

    bool is_dir = (dw_tree_flags(&app->tree, node_id) & DW_FLAG_DIR) != 0u;
    m->physical_bytes = dw_tree_subtree_alloc(&app->tree, node_id);
    m->reclaimable_bytes = dw_tree_subtree_private(&app->tree, node_id);
    m->reclaim_known = true;
    m->file_count = is_dir ? dw_tree_subtree_file_count(&app->tree, node_id) : 1u;
    if (m->file_count == 0u) {
        m->file_count = 1u;
    }

    const char *action = permanent ? "Delete Permanently" : "Move To Trash";
    dw_copy_str(m->title, sizeof(m->title), action);
    dw_copy_str(m->confirm_label, sizeof(m->confirm_label), action);

    bool has_reason = reason != NULL && reason[0] != '\0';
    bool has_rule = dw_tree_rule_id(&app->tree, node_id) != DW_RULE_NONE && has_reason;
    char why[DW_REASON_MAX];
    if (is_running && owning_proc[0] != '\0') {
        (void)snprintf(why, sizeof(why), "%s Is Running. Quit It First", owning_proc);
    } else if (is_running) {
        dw_copy_str(why, sizeof(why), "In Use By A Running App");
    } else if (tier == DW_SAFETY_PROTECTED_NOVEL) {
        dw_copy_str(why, sizeof(why), has_rule ? reason : "Your Files, Not A Cache");
    } else if (permanent && tier != DW_SAFETY_REVIEW_STATE) {
        why[0] = '\0';
    } else if (has_reason) {
        dw_copy_str(why, sizeof(why), reason);
    } else {
        dw_copy_str(why, sizeof(why), permanent ? "Contains State Or History" : "May Need A Re-Download");
    }
    (void)snprintf(m->reason, sizeof(m->reason), "%s%s%s", why, (why[0] != '\0') ? "." : "",
                   !permanent ? "" : ((why[0] != '\0') ? " This Cannot Be Undone." : "This Cannot Be Undone."));
}

static void ui_request_trash_node(DwUiApp *app, DwNodeId node_id, int culprit_idx) {
    ui_open_node_delete_modal(app, node_id, culprit_idx, false);
}

static void ui_request_delete_permanent_node(DwUiApp *app, DwNodeId node_id, int culprit_idx) {
    ui_open_node_delete_modal(app, node_id, culprit_idx, true);
}

/*
 * A worktree gets removal controls only when the scan fully checked it inside its own folder. The main
 * checkout and anything locked, active, stale, protected or outside the scan gets none.
 */
static bool ui_worktree_is_removable(const DwUiApp *app, const DwWorktreeItem *wt) {
    if (ui_cleanup_state(app) != DW_CLEANUP_READY || wt->status == DW_WT_KEEP_ACTIVE || wt->is_main ||
        wt->is_locked || wt->has_active_process || wt->is_prunable || wt->verification_incomplete) {
        return false;
    }
    if (wt->node_id < app->tree.count && dw_tree_is_deleted(&app->tree, wt->node_id)) {
        return false;
    }
    return ui_path_is_within(wt->worktree_path, wt->scan_root) &&
           !ui_paths_equal(wt->worktree_path, wt->scan_root) &&
           !dw_platform_is_protected_path(wt->worktree_path);
}

static bool ui_worktree_allows(const DwUiApp *app, const DwWorktreeItem *wt, DwModalKind action) {
    if (!ui_worktree_is_removable(app, wt)) {
        return false;
    }
    if (action == DW_MODAL_PRUNE_WORKTREE) {
        return wt->status == DW_WT_SAFE_REMOVE && wt->is_merged && !wt->is_dirty && !wt->is_orphaned &&
               !wt->has_ignored_secrets;
    }
    return wt->status == DW_WT_NEEDS_DECISION && wt->build_artifacts_bytes > 0u;
}

static void ui_request_worktree_action(DwUiApp *app, uint32_t wt_idx, DwModalKind action_kind) {
    if (!ui_require_cleanup(app) || wt_idx >= app->worktrees.count) {
        return;
    }
    const DwWorktreeItem *wt = &app->worktrees.items[wt_idx];
    if (!ui_worktree_allows(app, wt, action_kind)) {
        ui_show_toast(app, DW_TOAST_INFO, "This Worktree Is Kept");
        return;
    }
    ui_close_modal(app);
    DwSafetyModal *m = &app->modal;
    memset(m, 0, sizeof(*m));
    m->kind = action_kind;
    m->is_permanent = (action_kind == DW_MODAL_DELETE_WT_ARTIFACT);
    m->item_index = (int)wt_idx;
    m->node_id = wt->node_id;
    m->tier = DW_SAFETY_SAFE_REGENERABLE;
    dw_copy_str(m->path, sizeof(m->path), wt->worktree_path);

    if (action_kind == DW_MODAL_PRUNE_WORKTREE) {
        m->physical_bytes = wt->total_bytes;
        if (wt->node_id < app->tree.count) {
            m->reclaimable_bytes = dw_tree_subtree_private(&app->tree, wt->node_id);
            m->reclaim_known = true;
        }
        dw_copy_str(m->title, sizeof(m->title), "Prune Worktree");
        dw_copy_str(m->confirm_label, sizeof(m->confirm_label), "Prune Worktree");
        dw_copy_str(m->reason, sizeof(m->reason), wt->reason);
        return;
    }
    m->physical_bytes = wt->build_artifacts_bytes; /* Shared blocks were not counted for these folders */
    if (m->is_permanent) {
        dw_copy_str(m->title, sizeof(m->title), "Delete Build Artifacts Permanently");
        dw_copy_str(m->confirm_label, sizeof(m->confirm_label), "Delete Permanently");
        dw_copy_str(m->reason, sizeof(m->reason),
                    "Build Folders Only. Source And Ignored Secrets Stay. This Cannot Be Undone.");
    } else {
        dw_copy_str(m->title, sizeof(m->title), "Move Build Artifacts To Trash");
        dw_copy_str(m->confirm_label, sizeof(m->confirm_label), "Move Artifacts To Trash");
        dw_copy_str(m->reason, sizeof(m->reason),
                    "Build Folders Only. Source And Ignored Secrets Stay.");
    }
}

static void ui_execute_worktree_prune(DwUiApp *app, DwWorktreeItem *wt) {
    char out_msg[256] = "";
    char msg[640];
    DwError err = dw_worktree_remove_safe(wt, false, out_msg, sizeof(out_msg));
    if (err != DW_OK) {
        (void)snprintf(msg, sizeof(msg), "Prune Stopped: %s", (out_msg[0] != '\0') ? out_msg : dw_error_string(err));
        ui_show_toast(app, DW_TOAST_ERROR, msg);
        return;
    }
    char on_disk[32];
    dw_format_bytes(wt->total_bytes, on_disk, sizeof(on_disk));
    (void)snprintf(msg, sizeof(msg), "Pruned Worktree %s (%s On Disk)", wt->branch, on_disk);
    if (wt->node_id < app->tree.count) {
        ui_apply_node_removed_from_tree(app, wt->node_id);
    }
    ui_show_toast(app, DW_TOAST_SUCCESS, msg);
}

static void ui_execute_artifact_cleanup(DwUiApp *app, DwWorktreeItem *wt, bool permanent) {
    uint64_t removed = 0u; /* Measured on the way out, also when the cleanup stops halfway */
    DwError err = dw_worktree_prune_artifacts_ex(wt, permanent, &removed);
    wt->build_artifacts_bytes -= (removed < wt->build_artifacts_bytes) ? removed : wt->build_artifacts_bytes;
    wt->total_bytes -= (removed < wt->total_bytes) ? removed : wt->total_bytes;
    bool in_step = removed == 0u || wt->node_id >= app->tree.count || ui_drop_missing_folders(app, wt->node_id);
    ui_sync_after_removals(app);

    char size[32], msg[256];
    dw_format_bytes(removed, size, sizeof(size));
    if (err != DW_OK && removed == 0u) {
        (void)snprintf(msg, sizeof(msg), "No Build Artifacts Removed: %s", dw_error_string(err));
    } else if (err != DW_OK) {
        (void)snprintf(msg, sizeof(msg), "Stopped After %s Of Build Artifacts: %s", size, dw_error_string(err));
    } else if (removed == 0u) {
        dw_copy_str(msg, sizeof(msg), "No Build Artifacts Removed");
    } else {
        (void)snprintf(msg, sizeof(msg), permanent ? "Deleted Build Artifacts (%s On Disk)"
                                                   : "Moved Build Artifacts To Trash (%s On Disk)", size);
    }
    ui_show_toast(app, (err != DW_OK) ? DW_TOAST_ERROR : ((removed > 0u) ? DW_TOAST_SUCCESS : DW_TOAST_INFO), msg);
    if (!in_step) {
        ui_start_scan(app, app->current_root_path); /* Frees the worktree list, so nothing may use wt below */
    }
}

/* Carry out the open dialog. as_trash is the Move To Trash Instead button of a permanent delete. */
static void ui_finish_modal(DwUiApp *app, bool as_trash) {
    if (!ui_require_cleanup(app)) {
        ui_close_modal(app);
        return;
    }
    const DwModalKind kind = app->modal.kind;
    const DwNodeId nid = app->modal.node_id;
    const int idx = app->modal.item_index;
    const uint16_t rule_id = app->modal.batch_rule_id;
    const bool warned = app->modal.is_process_running;
    const bool permanent = !as_trash && (kind == DW_MODAL_DELETE_PERMANENT || kind == DW_MODAL_BATCH_DELETE_GROUP ||
                                         kind == DW_MODAL_DELETE_WT_ARTIFACT);
    DwNodeId *batch_nodes = app->modal.batch_nodes;
    const uint32_t batch_n = app->modal.batch_node_count;
    app->modal.batch_nodes = NULL;
    app->modal.batch_node_count = 0u;
    app->modal.kind = DW_MODAL_NONE;

    if (kind == DW_MODAL_BATCH_TRASH_GROUP || kind == DW_MODAL_BATCH_DELETE_GROUP) {
        ui_execute_batch_group(app, batch_nodes, batch_n, rule_id, permanent); /* Frees the list */
        return;
    }
    free(batch_nodes);
    if (kind == DW_MODAL_TRASH_NODE || kind == DW_MODAL_DELETE_PERMANENT) {
        if (!warned && ui_node_in_use(app, nid)) {
            /* An app opened it after the dialog did, so ask again with the warning in place */
            ui_open_node_delete_modal(app, nid, idx, permanent);
        } else {
            ui_execute_remove_node(app, nid, permanent);
        }
        return;
    }
    if (kind != DW_MODAL_PRUNE_WORKTREE && kind != DW_MODAL_TRASH_WT_ARTIFACT &&
        kind != DW_MODAL_DELETE_WT_ARTIFACT) {
        return;
    }
    if (idx < 0 || (uint32_t)idx >= app->worktrees.count ||
        !ui_worktree_allows(app, &app->worktrees.items[idx], kind)) {
        ui_show_toast(app, DW_TOAST_INFO, "This Worktree Is Kept");
        return;
    }
    ui_stop_post_scan_worker(app);
    if (kind == DW_MODAL_PRUNE_WORKTREE) {
        ui_execute_worktree_prune(app, &app->worktrees.items[idx]);
    } else {
        ui_execute_artifact_cleanup(app, &app->worktrees.items[idx], permanent);
    }
}

static void ui_confirm_modal(DwUiApp *app) {
    ui_finish_modal(app, false);
}

static void ui_modal_trash_instead(DwUiApp *app) {
    ui_finish_modal(app, true);
}

/* Reveal and Quick Look act on this computer, where the paths of an import need not exist. */
static bool ui_require_live_paths(DwUiApp *app) {
    if (!app->tree_initialized || app->scanning || app->picker.open) {
        return false;
    }
    if (app->tree.is_imported) {
        ui_show_toast(app, DW_TOAST_INFO, "Not Available For An Imported Scan");
        return false;
    }
    return true;
}

static void ui_quick_look_node(DwUiApp *app, DwNodeId node_id) {
    char path[DW_PATH_MAX];
    if (ui_require_live_paths(app) && node_id < app->tree.count &&
        dw_tree_build_path(&app->tree, node_id, path, sizeof(path), NULL) == DW_OK) {
        (void)dw_platform_quick_preview(path);
    }
}

/* Cleanup command of a culprit, or NULL while that culprit may not be removed. */
static const char *ui_clean_command(const DwUiApp *app, int culprit_idx) {
    if (culprit_idx < 0 || (uint32_t)culprit_idx >= app->culprits.count) {
        return NULL;
    }
    const DwCulpritItem *it = &app->culprits.items[culprit_idx];
    bool ok = it->cli_clean_cmd[0] != '\0' && ui_can_remove(app, it->node_id) &&
              dw_tree_safety_tier(&app->tree, it->node_id) != DW_SAFETY_PROTECTED_NOVEL;
    return ok ? it->cli_clean_cmd : NULL;
}

/* Append lead and then arg, quoted so that a shell takes it as one plain word. Clears cmd and returns false when it does not fit. */
static bool ui_append_arg(char *cmd, size_t cap, const char *lead, const char *arg) {
#if defined(_WIN32)
    const char quote = '"';
#else
    const char quote = '\'';
#endif
    size_t at = strlen(cmd);
    size_t lead_n = strlen(lead);
    if (arg[0] == '\0' || at + lead_n + 1u >= cap) {
        cmd[0] = '\0';
        return false;
    }
    memcpy(cmd + at, lead, lead_n);
    at += lead_n;
    cmd[at++] = quote;
    for (const char *p = arg; *p != '\0'; ++p) {
        if (at + 6u >= cap) {
            cmd[0] = '\0';
            return false;
        }
        if (*p == quote) {
#if defined(_WIN32)
            cmd[0] = '\0';
            return false; /* Not a legal character in a Windows path */
#else
            memcpy(cmd + at, "'\\''", 4u); /* Close, one escaped quote, reopen */
            at += 4u;
            continue;
#endif
        }
        cmd[at++] = *p;
    }
    cmd[at++] = quote;
    cmd[at] = '\0';
    return true;
}

#define DW_WT_CMD_MAX (2u * DW_PATH_MAX + 64u)

/* Command that removes a worktree, or false with an empty cmd unless Prune is allowed for it and all of it fits. */
static bool ui_worktree_command(const DwUiApp *app, const DwWorktreeItem *wt, char cmd[DW_WT_CMD_MAX]) {
    cmd[0] = '\0';
    return ui_worktree_allows(app, wt, DW_MODAL_PRUNE_WORKTREE) &&
           ui_append_arg(cmd, DW_WT_CMD_MAX, "git -C ", wt->repo_root) &&
           ui_append_arg(cmd, DW_WT_CMD_MAX, " worktree remove -- ", wt->worktree_path);
}

/* A shell runs the command later, out of reach of any check here, so the target must have passed one just now. */
static void ui_copy_command(DwUiApp *app, const char *cmd, bool verified) {
    if (!verified) {
        ui_show_toast(app, DW_TOAST_ERROR, "Live Safety Check Failed, Rescan First");
    } else if (dw_platform_copy_clipboard(cmd) == DW_OK) {
        ui_show_toast(app, DW_TOAST_SUCCESS, "Copied Command");
    }
}

/* Click on Copy Command of a worktree. The dry run repeats every check of Prune on disk. */
static void ui_copy_worktree_command(DwUiApp *app, const DwWorktreeItem *wt) {
    char cmd[DW_WT_CMD_MAX];
    char why[256];
    if (ui_worktree_command(app, wt, cmd)) {
        ui_copy_command(app, cmd, dw_worktree_remove_safe(wt, true, why, sizeof(why)) == DW_OK);
    }
}

/* Click on Copy Command of a cleanup item, in the inspector or the context menu. */
static void ui_copy_clean_command(DwUiApp *app, int culprit_idx) {
    const char *cmd = ui_clean_command(app, culprit_idx);
    if (cmd == NULL) {
        return;
    }
    DwNodeId nid = app->culprits.items[culprit_idx].node_id;
    char path[DW_PATH_MAX];
    ui_copy_command(app, cmd, !ui_node_in_use(app, nid) &&
                              dw_tree_build_path(&app->tree, nid, path, sizeof(path), NULL) == DW_OK &&
                              ui_verify_live_target(app, nid, path) == DW_OK);
}

static void ui_reveal_node(DwUiApp *app, DwNodeId node_id) {
    char path[DW_PATH_MAX];
    if (ui_require_live_paths(app) && node_id < app->tree.count &&
        dw_tree_build_path(&app->tree, node_id, path, sizeof(path), NULL) == DW_OK &&
        dw_platform_reveal_in_file_manager(path) == DW_OK) {
        ui_show_toast(app, DW_TOAST_INFO, "Revealed In File Manager");
    }
}

static void ui_copy_node_path(DwUiApp *app, DwNodeId node_id) {
    if (!app->tree_initialized || node_id == DW_NODE_NONE) {
        return;
    }
    char path[DW_PATH_MAX];
    bool ok = false;
    if (app->scanning) {
        dw_tree_lock(&app->tree);
    }
    if (node_id < app->tree.count) {
        ok = (dw_tree_build_path(&app->tree, node_id, path, sizeof(path), NULL) == DW_OK);
    }
    if (app->scanning) {
        dw_tree_unlock(&app->tree);
    }
    if (ok && dw_platform_copy_clipboard(path) == DW_OK) {
        ui_show_toast(app, DW_TOAST_SUCCESS, "Copied Path");
    }
}

/* Move the view to a folder without touching the back/forward history. */
static void ui_apply_zoom(DwUiApp *app, DwNodeId node_id) {
    ui_close_popover(app);
    app->zoom_root = node_id;
    app->hover_node = DW_NODE_NONE;
    app->list_scroll_y = 0.0f;
    app->scroll_y = 0.0f;
    app->expanded_rule_id = DW_RULE_NONE;
    if (!app->scanning) {
        ui_recompute_scope_stats(app);
        ui_rebuild_filtered_lists(app);
    }
    app->layout_dirty = true;
}

static void ui_nav_record(DwUiApp *app, DwNodeId node_id) {
    if (app->nav_count == 0) {
        app->nav_hist[0] = app->zoom_root;
        app->nav_count = 1;
        app->nav_pos = 0;
    }
    if (app->nav_hist[app->nav_pos] == node_id) {
        return;
    }
    if (app->nav_pos + 1 >= DW_NAV_MAX) {
        memmove(&app->nav_hist[0], &app->nav_hist[1],
                (size_t)(DW_NAV_MAX - 1) * sizeof(app->nav_hist[0]));
        app->nav_pos--;
    }
    app->nav_pos++;
    app->nav_hist[app->nav_pos] = node_id;
    app->nav_count = app->nav_pos + 1;
}

/* Nearest history entry in the given direction that still exists, or -1. */
static int ui_nav_target(const DwUiApp *app, int dir) {
    if (!app->tree_initialized || app->scanning) {
        return -1;
    }
    for (int i = app->nav_pos + dir; i >= 0 && i < app->nav_count; i += dir) {
        DwNodeId nid = app->nav_hist[i];
        if (nid < app->tree.count && nid != app->zoom_root &&
            (dw_tree_flags(&app->tree, nid) & DW_FLAG_DELETED) == 0u) {
            return i;
        }
    }
    return -1;
}

static void ui_nav_step(DwUiApp *app, int dir) {
    int target = ui_nav_target(app, dir);
    if (target < 0) {
        return;
    }
    app->nav_pos = target;
    ui_apply_zoom(app, app->nav_hist[target]);
}

static void ui_zoom_to_node(DwUiApp *app, DwNodeId node_id) {
    if (!app->tree_initialized || node_id == DW_NODE_NONE) {
        return;
    }
    bool valid = false;
    if (app->scanning) {
        dw_tree_lock(&app->tree);
    }
    if (node_id < app->tree.count) {
        valid = true;
        if ((dw_tree_flags(&app->tree, node_id) & DW_FLAG_DIR) == 0u) {
            node_id = dw_tree_parent(&app->tree, node_id);
            if (node_id == DW_NODE_NONE) {
                node_id = 0u;
            }
        }
    }
    if (app->scanning) {
        dw_tree_unlock(&app->tree);
    }
    if (valid && app->zoom_root != node_id) {
        ui_nav_record(app, node_id);
        ui_apply_zoom(app, node_id);
    }
}

static bool ui_find_node_by_path(const DwTree *tree, const char *target_path, DwNodeId *out_id) {
    if (tree == NULL || target_path == NULL || target_path[0] == '\0' || out_id == NULL) {
        return false;
    }
    DwNodeId found = DW_NODE_NONE;
    if (dw_tree_find_by_path(tree, target_path, &found) == DW_OK &&
        found < tree->count &&
        (dw_tree_flags(tree, found) & DW_FLAG_DELETED) == 0u &&
        (dw_tree_flags(tree, found) & DW_FLAG_DIR) != 0u) {
        *out_id = found;
        return true;
    }
#if defined(__APPLE__)
    /* APFS firmlink fallback when root_path is "/" and target lives under /System/Volumes/Data */
    if (ui_paths_equal(tree->root_path, "/") &&
        target_path[0] == '/' &&
        strncmp(target_path, "/System/Volumes/Data", 20u) != 0) {
        char alt[DW_PATH_MAX];
        int n = snprintf(alt, sizeof(alt), "/System/Volumes/Data%s", target_path);
        if (n > 0 && (size_t)n < sizeof(alt) &&
            dw_tree_find_by_path(tree, alt, &found) == DW_OK &&
            found < tree->count &&
            (dw_tree_flags(tree, found) & DW_FLAG_DELETED) == 0u &&
            (dw_tree_flags(tree, found) & DW_FLAG_DIR) != 0u) {
            *out_id = found;
            return true;
        }
    }
#endif
    return false;
}

static void ui_navigate_or_scan_path(DwUiApp *app, const char *target_path) {
    if (target_path == NULL || target_path[0] == '\0') {
        return;
    }
    /* An import is no substitute for the folder on this computer, so from there every location is scanned */
    if (app->tree_initialized && !app->scanning && !app->picker.open && !app->tree.is_imported &&
        app->tree.count > 0u) {
        if (ui_paths_equal(app->current_root_path, target_path)) {
            bool scope_changed = app->scope_whole_disk;
            app->scope_whole_disk = false;
            if (app->zoom_root != 0u) {
                ui_zoom_to_node(app, 0u);
            } else if (scope_changed) {
                ui_recompute_scope_stats(app);
                ui_rebuild_filtered_lists(app);
            }
            return;
        }
        DwNodeId found = DW_NODE_NONE;
        if (ui_find_node_by_path(&app->tree, target_path, &found)) {
            bool scope_changed = app->scope_whole_disk;
            app->scope_whole_disk = false;
            if (app->zoom_root != found) {
                ui_zoom_to_node(app, found);
            } else if (scope_changed) {
                ui_recompute_scope_stats(app);
                ui_rebuild_filtered_lists(app);
            }
            return;
        }
    }
    ui_start_scan(app, target_path);
}

static void ui_zoom_out(DwUiApp *app) {
    if (!app->tree_initialized || app->zoom_root == 0u) {
        return;
    }
    DwNodeId parent = 0u;
    if (app->scanning) {
        dw_tree_lock(&app->tree);
    }
    if (app->zoom_root < app->tree.count) {
        DwNodeId p = dw_tree_parent(&app->tree, app->zoom_root);
        parent = (p != DW_NODE_NONE) ? p : 0u;
    }
    if (app->scanning) {
        dw_tree_unlock(&app->tree);
    }
    ui_nav_record(app, parent);
    ui_apply_zoom(app, parent);
}

/* Select a node and keep the Folder Tree and the canvas in step. */
static void ui_select_node(DwUiApp *app, DwNodeId node_id, bool reveal_in_tree) {
    app->selected_node = node_id;
    ui_cushion_track_selection(app, node_id);
    if (reveal_in_tree) {
        ui_tree_reveal_node(app, node_id);
    }
}

static void ui_jump_to_card_node(DwUiApp *app, DwNodeId node_id) {
    if (!app->tree_initialized || app->scanning || node_id == DW_NODE_NONE || node_id >= app->tree.count) {
        return;
    }
    ui_close_popover(app);
    if (!ui_node_is_descendant_of(&app->tree, node_id, app->zoom_root)) {
        DwNodeId target_zoom = dw_tree_parent(&app->tree, node_id);
        if (target_zoom == DW_NODE_NONE) {
            target_zoom = 0u;
        }
        ui_nav_record(app, target_zoom);
        app->zoom_root = target_zoom;
        app->list_scroll_y = 0.0f;
        ui_recompute_scope_stats(app);
        ui_rebuild_filtered_lists(app);
        app->layout_dirty = true;
    }
    ui_select_node(app, node_id, true);
}

/* ============================================================================
 * 10. Layout: Single-Row Toolbar, Folder Tree Left, Canvas Or Inspector Right
 * ============================================================================ */

static const char *const k_view_labels[DW_VIEW_TABS] = { "Treemap", "Rings", "Layers" };
static const DwViewMode k_view_modes[DW_VIEW_TABS] = { DW_VIEW_TREEMAP, DW_VIEW_RINGS, DW_VIEW_PLATTERS };
static const char *const k_lens_labels[3] = { "Kinds", "Cleanup", "Recent" };
static const DwColorLens k_lens_modes[3] = { DW_LENS_TYPE, DW_LENS_SAFETY, DW_LENS_TIME };
static const char *const k_insp_labels[2] = { "Cleanup", "Worktrees" };

static const char *ui_root_label(const DwUiApp *app, int idx) {
    /* The two-row toolbar has room for the full names again */
    bool compact = app->win_w < 1180 && (float)app->win_w >= DW_TOOLBAR_WRAP_W;
    if (idx == 0) {
#if defined(__APPLE__)
        return compact ? "Mac HD" : "Macintosh HD";
#else
        return compact ? "Root" : "Root (/)";
#endif
    }
    if (idx == 1) {
        return compact ? "Home" : "Home (~)";
    }
    return compact ? "Open" : "Open...";
}

static void ui_filter_label(const DwUiApp *app, int idx, char *out, size_t cap) {
    static const char *const k_labels[DW_INSP_FILTERS] = {
        "All", "Safe", "AI & Agents", "VMs & Models", "Review", "Recent Additions"
    };
    uint32_t n = (idx < DW_CFILT_COUNT) ? app->cfilt_counts[idx] : app->recent_count;
    if (n > 0u) {
        (void)snprintf(out, cap, "%s %u", k_labels[idx], n);
    } else {
        dw_copy_str(out, cap, k_labels[idx]);
    }
}

/* Count shown next to Cleanup in the toolbar; empty when nothing is safe to remove. */
static void ui_safe_badge(const DwUiApp *app, char *out, size_t cap) {
    out[0] = '\0';
    if (app->tree_initialized && !app->scanning && app->scope_safe_count > 0u) {
        (void)snprintf(out, cap, "%u", app->scope_safe_count);
    }
}

static float ui_segment_width(const DwUiApp *app, const char *label) {
    float tw = (app->fonts != NULL)
        ? dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, label)
        : 60.0f;
    return ceilf(tw) + 20.0f;
}

static void ui_compute_toolbar_regions(DwUiApp *app, float W) {
    DwUiRegions *r = &app->reg;
    const float cy = 10.0f;
    const float ch = 28.0f;
    const float gap = 8.0f;

    /* Under DW_TOOLBAR_WRAP_W the view, inspector and search controls move to a second row */
    const bool wrap = W < DW_TOOLBAR_WRAP_W;
    r->toolbar = (DwRect){ 0.0f, 0.0f, W, wrap ? DW_TOOLBAR_TALL_H : DW_TOOLBAR_H };
    const float cy2 = wrap ? cy + ch + 8.0f : cy;

    const float rescan_w = 64.0f;
    r->rescan_btn = (DwRect){ W - 12.0f - rescan_w, cy, rescan_w, ch };

    char badge[16];
    ui_safe_badge(app, badge, sizeof(badge));
    float insp_w[2] = { ui_segment_width(app, k_insp_labels[0]), ui_segment_width(app, k_insp_labels[1]) };
    if (badge[0] != '\0' && app->fonts != NULL) {
        insp_w[0] += ceilf(dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, badge)) + 6.0f;
    }
    const float insp_tw = insp_w[0] + insp_w[1] + 6.0f;
    float view_tw = 6.0f;
    for (int i = 0; i < DW_VIEW_TABS; ++i) {
        view_tw += ui_segment_width(app, k_view_labels[i]);
    }

    float search_w = (W >= 1360.0f) ? 168.0f : ((W >= 1140.0f) ? 132.0f : 88.0f);
    float view_at, insp_at, search_at;
    if (wrap) {
        view_at = 12.0f;
        insp_at = view_at + view_tw + gap;
        search_w = dw_clampf(W - 12.0f - (insp_at + insp_tw + gap), 88.0f, 240.0f);
        search_at = W - 12.0f - search_w;
    } else {
        search_at = r->rescan_btn.x - gap - search_w;
        insp_at = search_at - gap - insp_tw;
        view_at = insp_at - gap - view_tw;
    }
    r->search_box = (DwRect){ search_at, cy2, search_w, ch };
    r->search_clear = (DwRect){ search_at + search_w - 22.0f, cy2 + 6.0f, 16.0f, 16.0f };
    r->insp_track = (DwRect){ insp_at, cy2, insp_tw, ch };
    r->insp_btns[0] = (DwRect){ insp_at + 3.0f, cy2 + 3.0f, insp_w[0], ch - 6.0f };
    r->insp_btns[1] = (DwRect){ insp_at + 3.0f + insp_w[0], cy2 + 3.0f, insp_w[1], ch - 6.0f };
    r->view_track = (DwRect){ view_at, cy2, view_tw, ch };
    float view_x = view_at + 3.0f;
    for (int i = 0; i < DW_VIEW_TABS; ++i) {
        float sw = ui_segment_width(app, k_view_labels[i]);
        r->view_btns[i] = (DwRect){ view_x, cy2 + 3.0f, sw, ch - 6.0f };
        view_x += sw;
    }

    float lx = 44.0f;
    float seg_x = lx + 3.0f;
    for (int i = 0; i < 3; ++i) {
        float sw = ui_segment_width(app, ui_root_label(app, i));
        r->root_btns[i] = (DwRect){ seg_x, cy + 3.0f, sw, ch - 6.0f };
        seg_x += sw;
    }
    r->root_track = (DwRect){ lx, cy, seg_x + 3.0f - lx, ch };

    float nav_x = r->root_track.x + r->root_track.w + gap;
    r->nav_back_btn = (DwRect){ nav_x, cy, 26.0f, ch };
    r->nav_fwd_btn = (DwRect){ nav_x + 26.0f, cy, 26.0f, ch };

    float crumb_x = nav_x + 52.0f + gap;
    float crumb_w = (wrap ? r->rescan_btn.x : r->view_track.x) - gap - crumb_x;
    if (crumb_w < 60.0f) {
        crumb_w = 60.0f;
    }
    r->breadcrumb_bar = (DwRect){ crumb_x, cy, crumb_w, ch };
}

static void ui_compute_regions(DwUiApp *app) {
    float W = (float)app->win_w;
    float H = (float)app->win_h;
    DwUiRegions *r = &app->reg;
    const DwRect none = { 0.0f, 0.0f, 0.0f, 0.0f };

    r->statusbar = (DwRect){ 0.0f, H - DW_STATUSBAR_H, W, DW_STATUSBAR_H };
    ui_compute_toolbar_regions(app, W);

    float ws_y = r->toolbar.h;
    float ws_h = H - r->toolbar.h - DW_STATUSBAR_H;
    if (ws_h < 100.0f) {
        ws_h = 100.0f;
    }
    r->workspace = (DwRect){ 0.0f, ws_y, W, ws_h };

    /* Left pane: Folder Tree. A running scan gets the whole workspace instead. */
    float tree_w = roundf(dw_clampf(W * 0.38f, fminf(440.0f, W * 0.5f), 720.0f));
    const bool full = app->scanning || app->picker.open; /* One page over the whole workspace */
    if (full) {
        tree_w = 0.0f;
    }
    r->tree_pane = (DwRect){ 0.0f, ws_y, tree_w, ws_h };
    r->list_hdr_rect = (DwRect){ 0.0f, ws_y, tree_w, DW_LIST_HDR_H };
    r->list_body_rect = (DwRect){ 0.0f, ws_y + DW_LIST_HDR_H, tree_w, ws_h - DW_LIST_HDR_H };
    r->list_sb_track = (DwRect){
        tree_w - 8.0f, r->list_body_rect.y + 4.0f, 5.0f, r->list_body_rect.h - 8.0f
    };

    /* Right pane, separated from the tree by a 1px divider */
    float right_x = full ? 0.0f : (tree_w + 1.0f);
    float right_w = W - right_x;
    float bar_h = full ? 0.0f : DW_PANE_BAR_H;
    r->treemap_well = (DwRect){ right_x, ws_y + bar_h, right_w, ws_h - bar_h };
    float inset = (app->active_view == DW_VIEW_RINGS) ? 8.0f : 0.0f;
    r->treemap_inner = (DwRect){
        r->treemap_well.x + inset, r->treemap_well.y + inset,
        r->treemap_well.w - 2.0f * inset, r->treemap_well.h - 2.0f * inset
    };
    r->show_inspector = app->inspector_open && app->tree_initialized && !full;

    r->lens_bar = none;
    r->diff_track = none;
    r->diff_btn_age = none;
    r->diff_btn_diff = none;
    r->show_diff_toggle = false;
    for (int i = 0; i < 3; ++i) {
        r->lens_btns[i] = none;
    }
    if (!full && !r->show_inspector) {
        r->lens_bar = (DwRect){ right_x, ws_y, right_w, DW_PANE_BAR_H };
        float sx = right_x + 8.0f;
        for (int i = 0; i < 3; ++i) {
            float sw = ui_segment_width(app, k_lens_labels[i]);
            r->lens_btns[i] = (DwRect){ sx, ws_y + 6.0f, sw, 22.0f };
            sx += sw;
        }
        r->show_diff_toggle = app->active_lens == DW_LENS_TIME && app->tree_initialized &&
                              app->tree.has_growth_diff;
        if (r->show_diff_toggle) {
            r->diff_track = (DwRect){ W - 12.0f - 88.0f, ws_y + 6.0f, 88.0f, 22.0f };
            r->diff_btn_age = (DwRect){ r->diff_track.x, r->diff_track.y, 44.0f, 22.0f };
            r->diff_btn_diff = (DwRect){ r->diff_track.x + 44.0f, r->diff_track.y, 44.0f, 22.0f };
        }
    }

    /* Inspector: summary line, filter row, then rows. Everything collapses to zero when closed. */
    r->inspector = none;
    r->insp_close_btn = none;
    r->scope_btn_folder = none;
    r->scope_btn_disk = none;
    r->show_scope_bar = false;
    r->list_rect = none;
    r->scrollbar_track = none;
    for (int i = 0; i < DW_INSP_FILTERS; ++i) {
        r->filter_pills[i] = none;
    }
    if (r->show_inspector) {
        r->inspector = (DwRect){ right_x, ws_y, right_w, ws_h };
        r->insp_close_btn = (DwRect){ W - 12.0f - 48.0f, ws_y + 6.0f, 48.0f, 22.0f };
        r->show_scope_bar = (app->zoom_root != 0u);
        if (r->show_scope_bar) {
            float half = 84.0f;
            float sx = r->insp_close_btn.x - 10.0f - half * 2.0f;
            r->scope_btn_folder = (DwRect){ sx, ws_y + 6.0f, half, 22.0f };
            r->scope_btn_disk = (DwRect){ sx + half, ws_y + 6.0f, half, 22.0f };
        }
        float list_y = ws_y + DW_PANE_BAR_H;
        if (app->active_tab != DW_TAB_WORKTREES) {
            float px = right_x + 8.0f;
            for (int i = 0; i < DW_INSP_FILTERS; ++i) {
                char lbl[48];
                ui_filter_label(app, i, lbl, sizeof(lbl));
                float pw = ui_segment_width(app, lbl);
                if (px + pw > W - 8.0f) {
                    break;
                }
                r->filter_pills[i] = (DwRect){ px, list_y + 5.0f, pw, 24.0f };
                px += pw + 2.0f;
            }
            list_y += DW_INSP_FILTER_H;
        }
        float list_h = ws_y + ws_h - list_y;
        r->list_rect = (DwRect){ right_x, list_y, right_w, list_h };
        r->scrollbar_track = (DwRect){ W - 8.0f, list_y + 4.0f, 5.0f, list_h - 8.0f };
    } else {
        r->scrollbar_thumb = none;
        r->empty_reset_btn = none;
    }

    if (!app->scanning) {
        r->scan_cancel_btn = none;
    }
}

/* Name of the scanned folder. The disk root is the volume, not a slash. */
static const char *ui_root_display_name(const char *root_path) {
    if (root_path[0] == '/' && root_path[1] == '\0') {
#if defined(__APPLE__)
        return "Macintosh HD";
#else
        return "Root (/)";
#endif
    }
    const char *base = dw_path_basename(root_path);
    return (base != NULL && base[0] != '\0') ? base : root_path;
}

static float ui_crumb_width(DwUiApp *app, const DwBreadcrumbSeg *seg) {
    DwFontStyle st = seg->is_terminal ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_MEDIUM;
    float w = ceilf(dw_font_measure_width(app->fonts, st, DW_FONT_13, seg->label)) + 12.0f;
    if (seg->size_label[0] != '\0') {
        w += ceilf(dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, seg->size_label)) + 5.0f;
    }
    return w;
}

static void ui_compute_breadcrumbs(DwUiApp *app) {
    app->crumb_count = 0;
    if (!app->tree_initialized || app->picker.open) {
        return;
    }
    if (app->scanning) {
        /* Avoid locking app->tree during scan: show current root basename cleanly */
        DwBreadcrumbSeg seg;
        memset(&seg, 0, sizeof(seg));
        seg.node_id = 0u;
        seg.target_id = 0u;
        seg.is_terminal = true;
        dw_copy_str(seg.label, sizeof(seg.label), ui_root_display_name(app->current_root_path));
        float w = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_13, seg.label) + 12.0f;
        if (w > app->reg.breadcrumb_bar.w) {
            w = app->reg.breadcrumb_bar.w;
        }
        seg.rect = (DwRect){ app->reg.breadcrumb_bar.x, app->reg.breadcrumb_bar.y + 2.0f, w, 24.0f };
        app->crumbs[app->crumb_count++] = seg;
        return;
    }
    if (app->tree.count == 0u) {
        return;
    }
    DwNodeId chain[DW_MAX_CRUMBS];
    int n = 0;
    DwNodeId cur = app->zoom_root;
    if (cur >= app->tree.count) {
        cur = 0u;
    }
    while (cur != DW_NODE_NONE && n < DW_MAX_CRUMBS) {
        chain[n++] = cur;
        cur = dw_tree_parent(&app->tree, cur);
    }

    DwBreadcrumbSeg raw[DW_MAX_CRUMBS];
    for (int i = 0; i < n; ++i) {
        DwNodeId nid = chain[n - 1 - i];
        memset(&raw[i], 0, sizeof(raw[i]));
        raw[i].node_id = nid;
        raw[i].target_id = nid;
        raw[i].is_terminal = (i == n - 1);
        if (nid == 0u) {
            dw_copy_str(raw[i].label, sizeof(raw[i].label), ui_root_display_name(app->tree.root_path));
        } else {
            dw_copy_str(raw[i].label, sizeof(raw[i].label), dw_tree_node_name(&app->tree, nid));
        }
        /* Only the current folder shows its total size */
        uint64_t sb = dw_tree_subtree_alloc(&app->tree, nid);
        if (raw[i].is_terminal && sb > 0u) {
            dw_format_bytes(sb, raw[i].size_label, sizeof(raw[i].size_label));
        }
    }

    const DwRect bar = app->reg.breadcrumb_bar;
    const float chev_w = DW_CRUMB_SEP_W;
    const float dots_w = 28.0f + chev_w;

    float w[DW_MAX_CRUMBS];
    for (int i = 0; i < n; ++i) {
        w[i] = ui_crumb_width(app, &raw[i]);
    }

    /* The open folder comes first, then the scan root, then its parents from the inside out */
    bool shown[DW_MAX_CRUMBS] = { false };
    int last = n - 1;
    if (w[last] > bar.w && raw[last].size_label[0] != '\0') {
        raw[last].size_label[0] = '\0';
        w[last] = ui_crumb_width(app, &raw[last]);
    }
    if (w[last] > bar.w) {
        w[last] = bar.w; /* Steps down or wraps when drawn */
    }
    shown[last] = true;
    float used = w[last];
    int hidden = n - 1;
    for (int k = 0; k < n - 1; ++k) {
        int i = (k == 0) ? 0 : (n - 1 - k);
        float need = used + w[i] + chev_w + ((hidden > 1) ? dots_w : 0.0f);
        if (need > bar.w) {
            if (k == 0) {
                continue;
            }
            break;
        }
        shown[i] = true;
        used += w[i] + chev_w;
        hidden--;
    }

    float cx = bar.x;
    bool dots = (hidden > 0) && used + dots_w <= bar.w;
    for (int i = 0; i < n; ++i) {
        if (!shown[i]) {
            if (dots && shown[i + 1]) {
                /* Opens the innermost folder that had no room */
                DwBreadcrumbSeg ell;
                memset(&ell, 0, sizeof(ell));
                ell.node_id = DW_NODE_NONE;
                ell.target_id = raw[i].node_id;
                ell.is_ellipsis = true;
                ell.rect = (DwRect){ cx, bar.y + 2.0f, 28.0f, 24.0f };
                app->crumbs[app->crumb_count++] = ell;
                cx += dots_w;
            }
            continue;
        }
        raw[i].rect = (DwRect){ cx, bar.y + 2.0f, w[i], 24.0f };
        app->crumbs[app->crumb_count++] = raw[i];
        cx += w[i] + chev_w;
    }
}

/* ============================================================================
 * 11. Toolbar And Lens Bar
 * ============================================================================ */

static bool ui_hovered(const DwUiApp *app, DwRect rect) {
    return app->modal.kind == DW_MODAL_NONE && dw_rect_contains(rect, app->mouse_x, app->mouse_y);
}

/* One segment of any segmented control. A filled background is the only active state. */
static void ui_draw_segment(DwUiApp *app, DwRect rect, const char *label, const char *badge, bool active) {
    if (rect.w <= 0.0f) {
        return;
    }
    bool hov = ui_hovered(app, rect);
    if (active) {
        ui_fill_rounded_rect(app, rect, 5.0f, COL_BG_CONTROL);
    } else if (hov) {
        ui_fill_rounded_rect(app, rect, 5.0f, COL_BG_CARD);
    }
    DwFontStyle st = active ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_MEDIUM;
    float tw = dw_font_measure_width(app->fonts, st, DW_FONT_12, label);
    float bw = 0.0f;
    if (badge != NULL && badge[0] != '\0') {
        bw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, badge) + 6.0f;
    }
    float x = rect.x + (rect.w - tw - bw) * 0.5f;
    (void)dw_font_draw_text_vcenter(app->fonts, st, DW_FONT_12, x, rect.y, rect.h, label,
                                    (active || hov) ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);
    if (bw > 0.0f) {
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                        x + tw + 6.0f, rect.y, rect.h, badge, COL_L1_SAFE_FG);
    }
}

static void ui_draw_nav_button(DwUiApp *app, DwRect rect, float dir, bool enabled) {
    bool hov = enabled && ui_hovered(app, rect);
    if (hov) {
        ui_fill_rounded_rect(app, rect, 5.0f, COL_BG_CARD_HOVER);
    }
    SDL_FColor col = hov ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY;
    ui_draw_angle(app, rect.x + rect.w * 0.5f, rect.y + rect.h * 0.5f, 9.0f, dir, 1.6f,
                  enabled ? col : dw_with_alpha(col, 0.35f));
}

/* 0 = Macintosh HD, 1 = Home, -1 = some other scanned folder. */
static int ui_active_root_index(const DwUiApp *app) {
    if (app->tree_initialized && !app->scanning && app->tree.is_imported) {
        return -1;
    }
    bool disk_scan = ui_paths_equal(app->current_root_path, "/");
    if (app->home_path[0] != '\0' &&
        (disk_scan || ui_paths_equal(app->current_root_path, app->home_path))) {
        char view[DW_PATH_MAX];
        dw_copy_str(view, sizeof(view), app->current_root_path);
        if (app->tree_initialized && !app->scanning && app->zoom_root < app->tree.count &&
            dw_tree_build_path(&app->tree, app->zoom_root, view, sizeof(view), NULL) != DW_OK) {
            dw_copy_str(view, sizeof(view), app->current_root_path);
        }
        if (ui_path_is_within(view, app->home_path)) {
            return 1;
        }
    }
    return disk_scan ? 0 : -1;
}

static void ui_render_toolbar(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    ui_fill_rect(app, r->toolbar, COL_BG_WINDOW);
    ui_fill_rect(app, (DwRect){ 0.0f, r->toolbar.h - 1.0f, (float)app->win_w, 1.0f }, COL_HAIRLINE_REST);
    ui_draw_brand_mark(app, 14.0f, 14.0f);

    ui_fill_rounded_rect(app, r->root_track, 7.0f, COL_BG_TRACK);
    int active_root = ui_active_root_index(app);
    for (int i = 0; i < 3; ++i) {
        ui_draw_segment(app, r->root_btns[i], ui_root_label(app, i), NULL, i == active_root);
    }

    ui_draw_nav_button(app, r->nav_back_btn, -1.0f, ui_nav_target(app, -1) >= 0);
    ui_draw_nav_button(app, r->nav_fwd_btn, 1.0f, ui_nav_target(app, 1) >= 0);

    ui_compute_breadcrumbs(app);
    ui_set_clip(app, r->breadcrumb_bar);
    const float chev_w = DW_CRUMB_SEP_W;
    for (int i = 0; i < app->crumb_count; ++i) {
        const DwBreadcrumbSeg *seg = &app->crumbs[i];
        bool hov = dw_rect_contains(seg->rect, app->mouse_x, app->mouse_y) &&
                   app->modal.kind == DW_MODAL_NONE;
        if (hov && !seg->is_terminal) {
            ui_fill_rounded_rect(app, seg->rect, 5.0f, COL_BG_CARD_HOVER);
        }
        if (seg->is_ellipsis) {
            for (int d = -1; d <= 1; ++d) {
                ui_fill_circle(app, seg->rect.x + seg->rect.w * 0.5f + (float)d * 5.0f,
                               seg->rect.y + seg->rect.h * 0.5f, 1.4f, hov ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);
            }
        }
        DwFontStyle st = seg->is_terminal ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_MEDIUM;
        SDL_FColor tc = seg->is_terminal ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY;
        float sz_w = (seg->size_label[0] != '\0')
            ? (dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, seg->size_label) + 5.0f)
            : 0.0f;
        float drawn_w = 0.0f;
        DwFitText fit;
        if (ui_fit_text(app, st, DW_FONT_13, DW_FONT_11, seg->label, seg->rect.w - 11.0f - sz_w, 1, &fit) ||
            ui_fit_text(app, st, DW_FONT_10, DW_FONT_9, seg->label, seg->rect.w - 11.0f - sz_w, 2, &fit)) {
            ui_draw_fit_vcenter(app, st, &fit, seg->rect.x + 6.0f, seg->rect.y, seg->rect.h, tc);
            drawn_w = fit.w;
        }
        if (seg->size_label[0] != '\0') {
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                            seg->rect.x + 6.0f + drawn_w + 5.0f,
                                            seg->rect.y, seg->rect.h, seg->size_label, COL_TEXT_MUTED);
        }
        if (i + 1 < app->crumb_count) {
            float gx = seg->rect.x + seg->rect.w + 4.0f;
            if (gx + chev_w <= r->breadcrumb_bar.x + r->breadcrumb_bar.w) {
                ui_draw_angle(app, gx + 3.0f, seg->rect.y + seg->rect.h * 0.5f, 7.0f, 1.0f, 1.2f,
                              COL_TEXT_MUTED);
            }
        }
    }
    ui_clear_clip(app);

    /* The right pane shows either a canvas or the inspector, so only one of these is ever active */
    ui_fill_rounded_rect(app, r->view_track, 7.0f, COL_BG_TRACK);
    for (int i = 0; i < DW_VIEW_TABS; ++i) {
        ui_draw_segment(app, r->view_btns[i], k_view_labels[i], NULL,
                        !r->show_inspector && !(app->picker.open && app->inspector_open) &&
                            app->active_view == k_view_modes[i]);
    }

    /* On the launch screen these choose what opens after the scan */
    const bool insp = r->show_inspector || (app->picker.open && app->inspector_open);
    char badge[16];
    ui_safe_badge(app, badge, sizeof(badge));
    ui_fill_rounded_rect(app, r->insp_track, 7.0f, COL_BG_TRACK);
    ui_draw_segment(app, r->insp_btns[0], k_insp_labels[0], badge,
                    insp && app->active_tab != DW_TAB_WORKTREES);
    ui_draw_segment(app, r->insp_btns[1], k_insp_labels[1], NULL,
                    insp && app->active_tab == DW_TAB_WORKTREES);

    /* Search: the focus ring appears only while focused */
    ui_fill_rounded_rect(app, r->search_box, 7.0f, COL_BG_TRACK);
    if (app->search_focused) {
        ui_stroke_rounded_rect(app, r->search_box, 7.0f, 1.25f, COL_ACCENT_FOCUS);
    }
    if (app->search_query[0] == '\0') {
        if (!app->search_focused) {
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12,
                                            r->search_box.x + 10.0f, r->search_box.y, r->search_box.h,
                                            "Search", COL_TEXT_MUTED);
        } else if (((SDL_GetTicks() / 500u) & 1u) == 0u) {
            ui_fill_rect(app, (DwRect){ r->search_box.x + 10.0f, r->search_box.y + 6.0f, 1.5f, 16.0f },
                         COL_ACCENT_FOCUS);
        }
        if (!app->picker.open) {
            DwRect kcap = { r->search_box.x + r->search_box.w - 23.0f, r->search_box.y + 5.0f, 18.0f, 18.0f };
            ui_fill_rounded_rect(app, kcap, 4.0f, COL_BG_CARD);
            float sw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, "/");
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                            kcap.x + (kcap.w - sw) * 0.5f, kcap.y, kcap.h, "/", COL_TEXT_MUTED);
        }
    } else {
        bool clr_hov = dw_rect_contains(r->search_clear, app->mouse_x, app->mouse_y);
        ui_fill_rounded_rect(app, r->search_clear, 4.0f, clr_hov ? COL_BG_CONTROL_HOVER : COL_BG_CARD);
        ui_draw_cross(app, r->search_clear, 6.5f, clr_hov ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);

        char mchip[24];
        (void)snprintf(mchip, sizeof(mchip), "%u", app->search_match_count);
        float mcw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, mchip) + 8.0f;
        DwRect mcr = { r->search_clear.x - 4.0f - mcw, r->search_box.y + 5.0f, mcw, 18.0f };
        ui_fill_rounded_rect(app, mcr, 4.0f, COL_BG_CARD);
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                        mcr.x + 4.0f, mcr.y, mcr.h, mchip, COL_TEXT_MUTED);

        DwRect text_box = { r->search_box.x + 10.0f, r->search_box.y, mcr.x - r->search_box.x - 14.0f,
                            r->search_box.h };
        float full_w = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12, app->search_query);
        float scroll = fmaxf(full_w + 3.0f - text_box.w, 0.0f);
        ui_set_clip(app, text_box);
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12, text_box.x - scroll,
                                        text_box.y, text_box.h, app->search_query, COL_TEXT_PRIMARY);
        ui_clear_clip(app);
        float drawn = full_w - scroll;
        if (app->search_focused && (((SDL_GetTicks() / 500u) & 1u) == 0u)) {
            float cx_pos = r->search_box.x + 11.0f + drawn;
            if (cx_pos < mcr.x - 3.0f) {
                ui_fill_rect(app, (DwRect){ cx_pos, r->search_box.y + 6.0f, 1.5f, 16.0f }, COL_ACCENT_FOCUS);
            }
        }
    }

    /* Rescan turns into Cancel while a scan runs */
    bool res_hov = ui_hovered(app, r->rescan_btn);
    const char *rlbl = app->scanning ? "Cancel" : (app->picker.open ? "Scan" : "Rescan");
    ui_fill_rounded_rect(app, r->rescan_btn, 6.0f, res_hov ? COL_BG_RESCAN_HOVER : COL_BG_RESCAN);
    float rw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12, rlbl);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12,
                                    r->rescan_btn.x + (r->rescan_btn.w - rw) * 0.5f,
                                    r->rescan_btn.y, r->rescan_btn.h, rlbl, COL_TEXT_PRIMARY);
}

/* Current background step after a scan, with live worktree counts. False when idle. */
static bool ui_post_scan_label(DwUiApp *app, char *out, size_t cap) {
    if (!app->post.running || app->screenshot_mode || app->post.mutex == NULL) {
        return false;
    }
    SDL_LockMutex(app->post.mutex);
    DwPostStage stage = app->post.stage;
    SDL_UnlockMutex(app->post.mutex);
    if (stage == DW_POST_STAGE_FAST_CLASSIFY) {
        dw_copy_str(out, cap, "Classifying Caches...");
    } else if (stage == DW_POST_STAGE_SNAPSHOT) {
        dw_copy_str(out, cap, "Updating Growth Diff...");
    } else if (stage == DW_POST_STAGE_CLASSIFY) {
        dw_copy_str(out, cap, "Verifying Git Safety...");
    } else {
        uint32_t done = ui_atomic_load_u32(&app->post.wt_done);
        uint32_t total = ui_atomic_load_u32(&app->post.wt_total);
        if (total > 0u) {
            (void)snprintf(out, cap, "Scanning Worktrees (%u/%u)...", done, total);
        } else {
            dw_copy_str(out, cap, "Scanning Worktrees...");
        }
    }
    return true;
}

/* Text-only button whose right edge sits at right_x. Returns its rect. */
static DwRect ui_draw_text_button(DwUiApp *app, float right_x, float y, float h,
                                  const char *label, SDL_FColor col) {
    float w = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, label)) + 12.0f;
    DwRect rect = { right_x - w, y, w, h };
    if (ui_hovered(app, rect)) {
        ui_fill_rounded_rect(app, rect, 5.0f, COL_BG_CARD_HOVER);
    }
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11,
                                    rect.x + 6.0f, rect.y, rect.h, label, col);
    return rect;
}

/* Legend entries for the active lens. Dot colors are the colors on the canvas. */
static int ui_collect_lens_chips(const DwUiApp *app, DwLensChip out[DW_LENS_CHIPS_MAX]) {
    memset(out, 0, (size_t)DW_LENS_CHIPS_MAX * sizeof(out[0]));
    int n = 0;
    if (app->active_lens == DW_LENS_TIME) {
        static const char *const k_labels[4] = { "24h", "7 Days", "30 Days", "90 Days" };
        static const DwAgeWindow k_windows[4] = { DW_AGE_24H, DW_AGE_7D, DW_AGE_30D, DW_AGE_90D };
        for (int i = 0; i < 4; ++i) {
            dw_copy_str(out[n].label, sizeof(out[n].label), k_labels[i]);
            out[n].dot_color = ui_canvas_color(dw_cushion_age_color(dw_age_window_seconds(k_windows[i])));
            out[n].active = (app->age_window == k_windows[i]);
            out[n].kind = 1;
            out[n].value = (int)k_windows[i];
            n++;
        }
    } else if (app->active_lens == DW_LENS_TYPE) {
        /* Kinds in the current folder, largest first. The bar shows as many as fit. */
        bool used[DW_FTYPE_COUNT] = { false };
        while (n < DW_LENS_CHIPS_MAX) {
            int best = -1;
            for (int g = 0; g < DW_FTYPE_COUNT; ++g) {
                if (!used[g] && app->scope_ftype_bytes[g] > 0u &&
                    (best < 0 || app->scope_ftype_bytes[g] > app->scope_ftype_bytes[best])) {
                    best = g;
                }
            }
            if (best < 0) {
                break;
            }
            used[best] = true;
            const char *name = ui_kind_name(best);
            out[n].dot_color = ui_canvas_color(dw_cushion_kind_color((uint32_t)best));
            char size[24];
            dw_format_bytes(app->scope_ftype_bytes[best], size, sizeof(size));
            (void)snprintf(out[n].label, sizeof(out[n].label), "%s %s", name, size);
            out[n].active = (app->spotlight_ftype == best);
            out[n].kind = 3;
            out[n].value = best;
            n++;
        }
    } else if (app->active_lens == DW_LENS_SAFETY) {
        for (int i = 0; i < 4; ++i) {
            const char *name = "";
            dw_tier_colors((DwSafetyTier)i, NULL, NULL, NULL, &name);
            char size[24];
            dw_format_bytes(app->scope_tier_bytes[i], size, sizeof(size));
            (void)snprintf(out[n].label, sizeof(out[n].label), "%s %s", name, size);
            out[n].dot_color = ui_canvas_color(dw_cushion_tier_color((uint32_t)i));
            out[n].active = (app->spotlight_tier == i);
            out[n].kind = 0;
            out[n].value = i;
            n++;
        }
    }
    for (int i = 0; i < n; ++i) {
        out[i].clickable = true;
    }
    return n;
}

static float ui_lens_chip_width(DwUiApp *app, const DwLensChip *chip) {
    DwFontStyle st = chip->active ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_REGULAR;
    return dw_font_measure_width(app->fonts, st, DW_FONT_11, chip->label) + 26.0f;
}

static void ui_render_lens_bar(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    const DwRect none = { 0.0f, 0.0f, 0.0f, 0.0f };
    app->lens_chip_count = 0;
    r->show_fda_pill = false;
    r->pill_fda = none;
    r->show_snapshots_pill = false;
    r->pill_snapshots = none;

    DwRect bar = r->lens_bar;
    if (bar.w <= 0.0f) {
        return;
    }
    ui_fill_rect(app, bar, COL_BG_WINDOW);
    ui_fill_rect(app, (DwRect){ bar.x, bar.y + bar.h - 1.0f, bar.w, 1.0f }, COL_HAIRLINE_REST);
    for (int i = 0; i < 3; ++i) {
        ui_draw_segment(app, r->lens_btns[i], k_lens_labels[i], NULL, app->active_lens == k_lens_modes[i]);
    }

    float right = bar.x + bar.w - 12.0f;
    float btn_y = bar.y + 6.0f;
    if (r->show_diff_toggle) {
        ui_draw_segment(app, r->diff_btn_age, "Age", NULL, !app->use_growth_diff);
        ui_draw_segment(app, r->diff_btn_diff, "Diff", NULL, app->use_growth_diff);
        right = r->diff_track.x - 8.0f;
    }
    if (!app->tree_initialized || app->tree.count == 0u) {
        return;
    }

    /* Folders the scan could not read make every total too low, so this one keeps its color */
    uint32_t denied = app->tree.volume.eperm_dir_count;
    if (denied > 0u) {
        char lbl[64];
        (void)snprintf(lbl, sizeof(lbl), "Grant Full Disk Access (%u)", denied);
        r->pill_fda = ui_draw_text_button(app, right, btn_y, 22.0f, lbl, COL_L1_CAUTION_FG);
        r->show_fda_pill = true;
        right = r->pill_fda.x - 6.0f;
    }

    float x = r->lens_btns[2].x + r->lens_btns[2].w + 8.0f;
    ui_fill_rect(app, (DwRect){ x, bar.y + 11.0f, 1.0f, 12.0f }, COL_TICK_DIVIDER);
    x += 6.0f;

    DwLensChip chips[DW_LENS_CHIPS_MAX];
    int chip_n = ui_collect_lens_chips(app, chips);
    /* Every kind on the canvas needs its key, so the smallest ones give up their size first */
    for (int k = chip_n - 1; k >= 0 && app->active_lens == DW_LENS_TYPE; --k) {
        float need = x;
        for (int i = 0; i < chip_n; ++i) {
            need += ui_lens_chip_width(app, &chips[i]);
        }
        if (need <= right) {
            break;
        }
        dw_copy_str(chips[k].label, sizeof(chips[k].label), ui_kind_name(chips[k].value));
    }
    for (int i = 0; i < chip_n; ++i) {
        DwFontStyle st = chips[i].active ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_REGULAR;
        float w = ui_lens_chip_width(app, &chips[i]);
        if (x + w > right) {
            break;
        }
        chips[i].rect = (DwRect){ x, btn_y, w, 22.0f };
        bool hov = ui_hovered(app, chips[i].rect);
        if (chips[i].active) {
            ui_fill_rounded_rect(app, chips[i].rect, 5.0f, COL_BG_CONTROL);
        } else if (hov) {
            ui_fill_rounded_rect(app, chips[i].rect, 5.0f, COL_BG_CARD);
        }
        ui_fill_circle(app, x + 10.0f, btn_y + 11.0f, 3.0f, chips[i].dot_color);
        (void)dw_font_draw_text_vcenter(app->fonts, st, DW_FONT_11, x + 18.0f, btn_y, 22.0f,
                                        chips[i].label,
                                        (chips[i].active || hov) ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);
        app->lens_chips[app->lens_chip_count++] = chips[i];
        x += w;
    }
    x += 10.0f;

    /* Everything below is secondary and appears only when the bar still has room */
    if (app->active_lens == DW_LENS_TIME) {
        DwAgeWindow win = (app->age_window == DW_AGE_ALL) ? DW_AGE_7D : app->age_window;
        const char *span = "7 Days";
        if (win == DW_AGE_24H) {
            span = "24 Hours";
        } else if (win == DW_AGE_30D) {
            span = "30 Days";
        } else if (win == DW_AGE_90D) {
            span = "90 Days";
        }
        char size[24], story[96];
        dw_format_bytes(ui_node_recent_bytes_for_window(&app->tree, ui_active_scope_root(app), win),
                        size, sizeof(size));
        (void)snprintf(story, sizeof(story), "%s Added In Last %s", size, span);
        float sw = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, story);
        if (x + sw <= right) {
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11,
                                            x, btn_y, 22.0f, story, COL_TEXT_MUTED);
            x += sw + 12.0f;
        }
    }

    char lbl[64];
    if (ui_post_scan_label(app, lbl, sizeof(lbl))) {
        float pw = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, lbl);
        if (right - pw >= x) {
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11,
                                            right - pw, btn_y, 22.0f, lbl, COL_TEXT_MUTED);
            right -= pw + 12.0f;
        }
    }

    uint32_t snap_count = app->tree.volume.snapshot_count;
    if (app->apfs_snapshot_count > snap_count) {
        snap_count = app->apfs_snapshot_count;
    }
    if (snap_count > 0u) {
        uint64_t hidden = app->tree.volume.hidden_unaccounted_bytes;
        if (hidden > 0u) {
            char size[24];
            dw_format_bytes(hidden, size, sizeof(size));
            (void)snprintf(lbl, sizeof(lbl), "Local Snapshots (%s)", size);
        } else {
            (void)snprintf(lbl, sizeof(lbl), "Local Snapshots (%u)", snap_count);
        }
        float sw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, lbl) + 13.0f;
        if (right - sw >= x) {
            r->pill_snapshots = ui_draw_text_button(app, right, btn_y, 22.0f, lbl, COL_TEXT_MUTED);
            r->show_snapshots_pill = true;
        }
    }
}

/* ============================================================================
 * 12. Canvas Renderers: Scan Progress, Treemap, Rings
 * ============================================================================ */

static void ui_draw_soft_btn(DwUiApp *app,
                             DwRect br,
                             const char *label,
                             SDL_FColor bg,
                             SDL_FColor bg_hover,
                             SDL_FColor fg,
                             DwFontStyle style,
                             float radius);

static bool ui_rects_overlap(DwRect a, DwRect b) {
    return a.x < (b.x + b.w) && (a.x + a.w) > b.x &&
           a.y < (b.y + b.h) && (a.y + a.h) > b.y;
}

static void ui_format_eta(double seconds, char *out, size_t cap) {
    if (seconds < 0.0) {
        dw_copy_str(out, cap, "Estimating");
    } else if (seconds < 1.0) {
        dw_copy_str(out, cap, "Under 1s");
    } else if (seconds < 60.0) {
        (void)snprintf(out, cap, "%.0fs", seconds);
    } else if (seconds < 3600.0) {
        int total = (int)seconds;
        (void)snprintf(out, cap, "%dm %02ds", total / 60, total % 60);
    } else {
        (void)snprintf(out, cap, "Over 1h");
    }
}

/*
 * A percentage needs something to measure against: the previous scan of this folder, or the
 * used bytes of the volume for Macintosh HD and Home. Any other first scan shows counters only.
 */
static bool ui_scan_has_estimate(const DwUiApp *app) {
    if (app->scan_est_nodes > 0u) {
        return true;
    }
    return app->scan_vol_used_bytes > 0u &&
           (ui_paths_equal(app->current_root_path, "/") ||
            (app->home_path[0] != '\0' && ui_paths_equal(app->current_root_path, app->home_path)));
}

/* Folder being read, below the scan root. Deep paths show the outer folders, each with its whole name. */
static void ui_draw_scan_folder(DwUiApp *app, float x, float y, float w) {
    const char *dir = app->scan_current_dir;
    if (dir[0] == '\0') {
        return;
    }
    size_t root_len = strlen(app->current_root_path);
    if (root_len > 1u && strncmp(dir, app->current_root_path, root_len) == 0 && dir[root_len] == '/') {
        dir += root_len + 1u;
    }
    char shown[DW_PATH_MAX];
    dw_copy_str(shown, sizeof(shown), dir);
    DwFitText fit;
    while (!ui_fit_text(app, DW_FONT_MONO_REGULAR, DW_FONT_11, DW_FONT_10, shown, w, 2, &fit)) {
        char *slash = strrchr(shown, '/');
        if (slash == NULL || slash == shown) {
            return;
        }
        *slash = '\0';
    }
    (void)ui_draw_paragraph(app, DW_FONT_MONO_REGULAR, &fit, x, y, 15.0f, COL_TEXT_MUTED);
}

static void ui_render_scanning_dashboard(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    ui_fill_rect(app, r->treemap_well, COL_BG_CANVAS);

    ui_set_clip(app, r->treemap_inner);

    const DwScanProgressSnapshot *p = &app->scan_progress;
    bool finalizing = (p->state == DW_SCAN_ROLLING_UP);

    float card_w = dw_clampf(r->treemap_inner.w - 48.0f, 340.0f, 460.0f);
    bool has_est = ui_scan_has_estimate(app);
    DwFitText root_fit;
    if (!ui_fit_text(app, DW_FONT_MONO_REGULAR, DW_FONT_12, DW_FONT_11, app->current_root_path, card_w - 48.0f, 1,
                     &root_fit)) {
        (void)ui_fit_text(app, DW_FONT_MONO_REGULAR, DW_FONT_11, DW_FONT_9, app->current_root_path,
                          card_w - 48.0f, DW_FIT_LINES, &root_fit);
    }
    float card_h = (has_est ? 326.0f : 288.0f) + (float)(root_fit.lines > 1 ? root_fit.lines - 1 : 0) * 15.0f;
    if (card_h > r->treemap_inner.h - 24.0f) {
        card_h = r->treemap_inner.h - 24.0f;
    }
    DwRect card = {
        floorf(r->treemap_inner.x + (r->treemap_inner.w - card_w) * 0.5f),
        floorf(r->treemap_inner.y + (r->treemap_inner.h - card_h) * 0.5f),
        card_w,
        card_h
    };

    ui_fill_rounded_rect(app, card, 8.0f, COL_BG_PANEL);
    ui_stroke_rounded_rect(app, card, 8.0f, 1.0f, COL_HAIRLINE_HOVER);

    float pad = 24.0f;
    float cx = card.x + pad;
    float cw = card.w - pad * 2.0f;
    float cy = card.y + 20.0f;

    const char *title = ui_paths_equal(app->current_root_path, "/") ? "Scanning Macintosh HD"
                                                                     : "Scanning Folder";
#if !defined(__APPLE__)
    title = "Scanning";
#endif
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_16,
                            cx, cy, title, COL_TEXT_PRIMARY);

    if (has_est) {
        char pct_str[16];
        (void)snprintf(pct_str, sizeof(pct_str), "%d%%", (int)(app->scan_frac * 100.0f + 0.5f));
        float pw = dw_font_measure_width(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_16, pct_str);
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_16,
                                cx + cw - pw, cy, pct_str, COL_TEXT_PRIMARY);
    } else {
        static const char k_first[] = "First Scan";
        float fw = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12, k_first);
        (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12,
                                cx + cw - fw, cy + 3.0f, k_first, COL_TEXT_MUTED);
    }
    cy += 26.0f;

    /* Scan target path */
    cy += ui_draw_paragraph(app, DW_FONT_MONO_REGULAR, &root_fit, cx, cy, 15.0f, COL_TEXT_SECONDARY) + 9.0f;

    /* Progress bar: always determinate, never moves backward */
    if (has_est) {
        DwRect bar_track = { cx, cy, cw, 6.0f };
        ui_fill_rounded_rect(app, bar_track, 3.0f, COL_BG_CONTROL);
        float fill_w = bar_track.w * dw_clampf(app->scan_frac, 0.0f, 1.0f);
        if (fill_w >= 6.0f) {
            ui_fill_rounded_rect(app, (DwRect){ bar_track.x, bar_track.y, fill_w, bar_track.h },
                                 3.0f, COL_ACCENT_FOCUS);
        }
        cy += 16.0f;
    }

    /* Phase line: the current phase is bright, the others are muted */
    static const char *const k_phases[3] = { "Indexing", "Finalizing", "Ready" };
    int phase = finalizing ? 1 : 0;
    float px = cx;
    for (int pi = 0; pi < 3; ++pi) {
        DwFontStyle pst = (pi == phase) ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_REGULAR;
        (void)dw_font_draw_text(app->fonts, pst, DW_FONT_11, px, cy, k_phases[pi],
                                (pi == phase) ? COL_TEXT_PRIMARY : COL_TEXT_MUTED);
        px += dw_font_measure_width(app->fonts, pst, DW_FONT_11, k_phases[pi]) + 10.0f;
        if (pi < 2) {
            ui_draw_angle(app, px + 3.0f, cy + 7.0f, 7.0f, 1.0f, 1.2f, COL_TEXT_MUTED);
            px += DW_CRUMB_SEP_W;
        }
    }
    cy += 24.0f;
    ui_fill_rect(app, (DwRect){ cx, cy, cw, 1.0f }, COL_HAIRLINE_REST);
    cy += 10.0f;

    char vals[4][48];
    static const char *const k_labels[4] = {
        "Est. Time Remaining",
        "Files & Folders Indexed",
        "Entries / sec",
        "Physical Space Found"
    };
    if (finalizing) {
        dw_copy_str(vals[0], sizeof(vals[0]), "Finalizing");
    } else {
        ui_format_eta(app->scan_eta_seconds, vals[0], sizeof(vals[0]));
    }
    dw_format_u64_commas(p->files_scanned + p->dirs_scanned, vals[1], sizeof(vals[1]));
    dw_format_u64_commas((uint64_t)app->scan_entries_per_sec, vals[2], sizeof(vals[2]));
    dw_format_bytes(p->bytes_scanned, vals[3], sizeof(vals[3]));
    for (int ri = has_est ? 0 : 1; ri < 4; ++ri) {
        (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12,
                                cx, cy, k_labels[ri], COL_TEXT_SECONDARY);
        float vw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_12, vals[ri]);
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_12,
                                cx + cw - vw, cy, vals[ri], COL_TEXT_PRIMARY);
        cy += 22.0f;
    }

    static const char k_folder_lbl[] = "Current Folder";
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12,
                            cx, cy, k_folder_lbl, COL_TEXT_SECONDARY);
    ui_draw_scan_folder(app, cx, cy + 19.0f, cw);
    cy += 68.0f;

    float btn_w = 96.0f;
    r->scan_cancel_btn = (DwRect){ cx + cw - btn_w, cy, btn_w, 28.0f };
    ui_draw_soft_btn(app, r->scan_cancel_btn, "Cancel",
                     COL_BG_CONTROL, COL_BG_CONTROL_HOVER, COL_TEXT_PRIMARY,
                     DW_FONT_SANS_MEDIUM, 6.0f);

    ui_clear_clip(app);
}

#define DW_TILE_LABELS_MAX 48
#define DW_TILE_LABEL_H    18.0f
#define DW_TILE_LABEL_PAD  6.0f

/* Folder name on a treemap block, always whole. The size follows when there is room for it. */
typedef struct DwTileLabel {
    DwRect rect;
    const char *name; /* Points into the tree */
    char size[32];
    DwFontSize pt;
    float name_w;
} DwTileLabel;

/* Places a label in the top-left corner of box, below any label already there. */
static bool ui_place_tile_label(DwUiApp *app, DwRect box, DwNodeId nid, uint32_t depth,
                                const DwTileLabel *placed, int placed_n, DwTileLabel *out) {
    bool large = (depth == 0u) ? (box.w >= 84.0f && box.h >= 44.0f)
                               : (box.w >= 190.0f && box.h >= 120.0f);
    if (!large) {
        return false;
    }
    float room = box.w - 8.0f - 2.0f * DW_TILE_LABEL_PAD;
    out->name = dw_tree_node_name(&app->tree, nid);
    out->pt = DW_FONT_11;
    out->name_w = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, out->pt, out->name);
    if (out->name_w > room) {
        out->pt = DW_FONT_10;
        out->name_w = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, out->pt, out->name);
    }
    if (out->name[0] == '\0' || out->name_w > room) {
        return false; /* A block too narrow for the whole name stays unlabeled */
    }
    float w = out->name_w;
    dw_format_bytes(dw_tree_subtree_alloc(&app->tree, nid), out->size, sizeof(out->size));
    float size_w = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, out->pt, out->size);
    if (w + 7.0f + size_w <= room) {
        w += 7.0f + size_w;
    } else {
        out->size[0] = '\0';
    }
    out->rect = (DwRect){ floorf(box.x) + 4.0f, floorf(box.y) + 4.0f,
                          ceilf(w) + 2.0f * DW_TILE_LABEL_PAD, DW_TILE_LABEL_H };
    for (int i = 0; i < placed_n; ++i) {
        if (ui_rects_overlap(out->rect, placed[i].rect)) {
            out->rect.y = placed[i].rect.y + placed[i].rect.h + 3.0f;
            i = -1; /* recheck against every label from the new position */
        }
        if (out->rect.y + out->rect.h + 14.0f > box.y + box.h) {
            return false;
        }
    }
    return true;
}

static void ui_render_empty_canvas(DwUiApp *app) {
    DwRect well = app->reg.treemap_well;
    const char *msg = (app->current_root_path[0] == '\0')
        ? "No Folder Scanned"
        : "This Folder Takes No Disk Space";
    float mw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_13, msg);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_13, well.x + (well.w - mw) * 0.5f,
                                    well.y + well.h * 0.48f, 24.0f, msg, COL_TEXT_MUTED);
}

static void ui_render_cushion(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    ui_fill_rect(app, r->treemap_well, COL_BG_CANVAS);

    ui_sync_view_invalidation(app);

    DwRect inner = r->treemap_inner;
    uint32_t want_pw = (uint32_t)floorf(inner.w * app->scale + 0.5f);
    uint32_t want_ph = (uint32_t)floorf(inner.h * app->scale + 0.5f);
    if (want_pw > 4096u) want_pw = 4096u;
    if (want_ph > 4096u) want_ph = 4096u;

    bool rebuilt = false;
    if (!app->cushion_valid ||
        app->cushion_buf.width != want_pw ||
        app->cushion_buf.height != want_ph) {
        ui_rebuild_cushion(app);
        rebuilt = true;
    }
    if (rebuilt || app->cushion_sel_node != app->selected_node) {
        ui_cushion_track_selection(app, app->selected_node);
    }

    ui_set_clip(app, inner);

    if (!app->tree_initialized || app->tree.count == 0u ||
        !app->cushion_valid || app->cushion_rt_tex == NULL ||
        (app->zoom_root < app->tree.count && dw_tree_subtree_alloc(&app->tree, app->zoom_root) == 0u)) {
        ui_render_empty_canvas(app);
        ui_clear_clip(app);
        return;
    }

    /* Pass 1: Blit pre-shaded Van Wijk 3D Parabolic Cushion texture in a single GPU draw */
    SDL_FRect dst = {
        floorf(inner.x * app->scale + 0.5f),
        floorf(inner.y * app->scale + 0.5f),
        floorf(inner.w * app->scale + 0.5f),
        floorf(inner.h * app->scale + 0.5f)
    };
    (void)SDL_RenderTexture(app->renderer, app->cushion_rt_tex, NULL, &dst);

    float sx = inner.w / (float)app->cushion_buf.width;
    float sy = inner.h / (float)app->cushion_buf.height;

    /* Pass 2: outlines for search matches, folders around the hovered block, selection, hover */
    for (uint32_t i = 0u; i < app->cushion_buf.dir_box_count; ++i) {
        const DwCushionDirBox *db = &app->cushion_buf.dir_boxes[i];
        if (db->node_id >= app->tree.count) {
            continue;
        }
        DwRect box = {
            inner.x + db->x * sx,
            inner.y + db->y * sy,
            db->w * sx,
            db->h * sy
        };
        if (app->search_query[0] != '\0' &&
            dw_str_contains_ci(dw_tree_node_name(&app->tree, db->node_id), app->search_query)) {
            ui_stroke_rect(app, box, 1.5f, dw_rgba_hex(0xF0C45ACCu));
        }
        if (app->hover_node != DW_NODE_NONE && db->node_id != app->hover_node &&
            ui_node_is_descendant_of(&app->tree, app->hover_node, db->node_id)) {
            ui_stroke_rect(app, box, 1.0f, dw_rgba_hex(0xFFFFFF80u));
        }
    }

    if (app->cushion_sel_valid) {
        DwRect sr = app->cushion_sel_rect;
        if (sr.w > 8.0f && sr.h > 8.0f) {
            ui_stroke_rect(app, (DwRect){ sr.x + 2.0f, sr.y + 2.0f, sr.w - 4.0f, sr.h - 4.0f }, 1.0f,
                           dw_rgba_hex(0x14141699u));
        }
        ui_stroke_rect(app, sr, 2.0f, COL_TEXT_PRIMARY);
    }
    if (app->hover_node != DW_NODE_NONE &&
        app->cushion_hover_valid && app->cushion_hover_node == app->hover_node) {
        DwRect hr = app->cushion_hover_rect;
        if (hr.w >= 2.0f && hr.h >= 2.0f) {
            if (hr.w > 6.0f && hr.h > 6.0f) {
                DwRect inner_halo = { hr.x + 2.0f, hr.y + 2.0f, hr.w - 4.0f, hr.h - 4.0f };
                ui_stroke_rect(app, inner_halo, 1.0f, COL_BORDER_GROOVE);
            }
            ui_stroke_rect(app, hr, 2.0f, COL_TEXT_PRIMARY);
        }
    }

    /* Pass 3: folder names, only on blocks large enough to read them */
    DwTileLabel labels[DW_TILE_LABELS_MAX];
    int label_n = 0;
    for (uint32_t i = 0u; i < app->cushion_buf.dir_box_count && label_n < DW_TILE_LABELS_MAX; ++i) {
        const DwCushionDirBox *db = &app->cushion_buf.dir_boxes[i];
        if (db->node_id >= app->tree.count || db->depth > 1u) {
            continue;
        }
        DwRect box = { inner.x + db->x * sx, inner.y + db->y * sy, db->w * sx, db->h * sy };
        if (ui_place_tile_label(app, box, db->node_id, db->depth, labels, label_n, &labels[label_n]) &&
            !(app->popover.open && ui_rects_overlap(labels[label_n].rect, app->popover.card_rect))) {
            label_n++; /* A pill half behind the popover would read as a cut name */
        }
    }
    for (int i = 0; i < label_n; ++i) {
        ui_fill_rounded_rect(app, labels[i].rect, 4.0f, dw_rgba_hex(0x141416D6u));
    }
    dw_font_begin_batch(app->fonts);
    for (int i = 0; i < label_n; ++i) {
        const DwTileLabel *l = &labels[i];
        float tx = l->rect.x + DW_TILE_LABEL_PAD;
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, l->pt, tx, l->rect.y,
                                        l->rect.h, l->name, COL_TEXT_PRIMARY);
        if (l->size[0] != '\0') {
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, l->pt,
                                            tx + l->name_w + 7.0f, l->rect.y, l->rect.h, l->size,
                                            COL_TEXT_SECONDARY);
        }
    }
    dw_font_end_batch(app->fonts);

    ui_clear_clip(app);
}

/* Half of the gap between two neighboring wedges, in points */
#define DW_RING_HALF_GAP 0.75f

/* A lone wedge is a closed ring and has no gap. */
static float ui_ring_inset(const DwRingArc *arc) {
    return (arc->a1 - arc->a0 < 6.28f) ? DW_RING_HALF_GAP : 0.0f;
}

/* Outline kept inside the wedge, so neighbors drawn later cannot cover it. */
static void ui_stroke_ring_arc(DwUiApp *app, float cx, float cy, const DwRingArc *arc, float t) {
    const SDL_FColor col = COL_TEXT_PRIMARY;
    const float gap = ui_ring_inset(arc);
    ui_fill_wedge(app, cx, cy, arc->r_out - t, arc->r_out, arc->a0, arc->a1, gap, gap, col, col);
    ui_fill_wedge(app, cx, cy, arc->r_in, arc->r_in + t, arc->a0, arc->a1, gap, gap, col, col);
    if (gap > 0.0f && (arc->a1 - arc->a0) * arc->r_out > 4.0f * t) {
        ui_fill_wedge(app, cx, cy, arc->r_in, arc->r_out, arc->a0, arc->a0, gap, -(gap + t), col, col);
        ui_fill_wedge(app, cx, cy, arc->r_in, arc->r_out, arc->a1, arc->a1, -(gap + t), gap, col, col);
    }
}

/* True when a two-line label of width w centered on (lx, ly) stays between both rims of the arc. */
static bool ui_ring_label_fits(const DwRingArc *arc, float dx, float dy, float w) {
    float hw = w * 0.5f;
    float near_dx = fmaxf(fabsf(dx) - hw, 0.0f);
    float near_dy = fmaxf(fabsf(dy) - 14.0f, 0.0f);
    float far_dx = fabsf(dx) + hw;
    float far_dy = fabsf(dy) + 14.0f;
    float lo = arc->r_in + 3.0f;
    float hi = arc->r_out - 3.0f;
    return near_dx * near_dx + near_dy * near_dy >= lo * lo &&
           far_dx * far_dx + far_dy * far_dy <= hi * hi;
}

/* Angle where a label of width w fits whole: the middle of the arc, else its bottom or sides. */
static bool ui_ring_label_angle(const DwRingArc *arc, float w, float *out_angle) {
    float r_mid = (arc->r_in + arc->r_out) * 0.5f;
    const float pi = 3.14159265f;
    const float angles[4] = { (arc->a0 + arc->a1) * 0.5f, pi * 0.5f, 0.0f, pi };
    for (int i = 0; i < 4; ++i) {
        float a = angles[i];
        /* Half-extent of the label along the arc: its width at top and bottom, its height at the sides */
        float half = (fabsf(sinf(a)) * w * 0.5f + fabsf(cosf(a)) * 14.0f + 6.0f) / r_mid;
        if (a - half >= arc->a0 && a + half <= arc->a1 &&
            ui_ring_label_fits(arc, cosf(a) * r_mid, sinf(a) * r_mid, w)) {
            *out_angle = a;
            return true;
        }
    }
    return false;
}

static void ui_render_rings(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    ui_fill_rect(app, r->treemap_well, COL_BG_CANVAS);

    ui_sync_view_invalidation(app);
    if (app->rings_dirty) {
        ui_rebuild_rings_layout(app);
        app->rings_dirty = false;
    }
    ui_set_clip(app, r->treemap_inner);

    if (!app->tree_initialized || app->tree.count == 0u || app->ring_arc_count == 0u) {
        ui_render_empty_canvas(app);
        ui_clear_clip(app);
        return;
    }

    float cx = app->ring_cx;
    float cy = app->ring_cy;

    /* Subtle guide track behind outer ring */
    ui_stroke_circle(app, cx, cy, app->ring_max_r + 1.0f, 1.0f, dw_rgba_hex(0xFFFFFF0Cu));

    /* Draw all concentric annular arc wedges */
    for (uint32_t i = 0u; i < app->ring_arc_count; ++i) {
        const DwRingArc *arc = &app->ring_arcs[i];
        SDL_FColor col = arc->color;
        bool is_hov = ((int)i == app->hover_ring_idx) ||
                      (!arc->is_other_slice && arc->node_id == app->hover_node);
        bool is_sel = (!arc->is_other_slice && arc->node_id == app->selected_node);
        if (is_hov || is_sel) {
            col = ui_shift_lightness(col, is_hov ? 0.07f : 0.03f);
        }
        const float gap = ui_ring_inset(arc);
        ui_fill_wedge(app, cx, cy, arc->r_in, arc->r_out, arc->a0, arc->a1, gap, gap,
                      ui_shift_lightness(col, -0.030f), ui_shift_lightness(col, 0.018f));
        if (is_sel || is_hov) {
            ui_stroke_ring_arc(app, cx, cy, arc, is_sel ? 2.0f : 1.0f);
        }
    }

    /* Inline crisp labels on large Ring-1 & Ring-2 wedges (geometrically clamped clear of hub & rims) */
    dw_font_begin_batch(app->fonts);
    for (uint32_t i = 0u; i < app->ring_arc_count; ++i) {
        const DwRingArc *arc = &app->ring_arcs[i];
        if (arc->ring_depth > 2u || arc->dimmed) {
            continue;
        }
        float span = arc->a1 - arc->a0;
        float r_mid = (arc->r_in + arc->r_out) * 0.5f;
        float arc_len = span * r_mid;
        float ring_thick = arc->r_out - arc->r_in;
        if (span < 0.28f || arc_len < 62.0f || ring_thick < 26.0f) {
            continue;
        }
        char lbl[DW_LABEL_MAX], sz[24];
        if (arc->is_other_slice) {
            (void)snprintf(lbl, sizeof(lbl), "%u Others", arc->other_count);
        } else {
            ui_format_tile_display_name(&app->tree, arc->node_id, app->zoom_root, lbl, sizeof(lbl));
        }
        dw_format_bytes(arc->bytes, sz, sizeof(sz));
        /* The whole name, a point or two smaller if needed. Otherwise the wedge stays unlabeled. */
        static const DwFontSize k_ring_pt[3] = { DW_FONT_11, DW_FONT_10, DW_FONT_9 };
        float label_a = 0.0f;
        float tw = 0.0f;
        float sw = 0.0f;
        DwFontSize pt = DW_FONT_11;
        bool fits = false;
        for (int k = 0; k < 3 && !fits; ++k) {
            pt = k_ring_pt[k];
            sw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, pt, sz);
            tw = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, pt, lbl);
            fits = ui_ring_label_angle(arc, fmaxf(tw, sw), &label_a);
        }
        if (!fits) {
            continue;
        }
        float lx = cx + cosf(label_a) * r_mid;
        float ly = cy + sinf(label_a) * r_mid;
        float lum = dw_tile_shaded_luminance(arc->color);
        bool dark_w = (lum <= 0.34f);
        SDL_FColor wtxt = dark_w ? COL_TEXT_TILE_LIGHT : COL_TEXT_TILE_DARK;
        SDL_FColor shd = dw_rgba_hex(0x0A0A0BB8u);
        if (dark_w) {
            (void)dw_font_draw_text_shadow(app->fonts, DW_FONT_SANS_SEMIBOLD, pt,
                                           lx - tw * 0.5f, ly - 13.0f, lbl, wtxt, shd);
        } else {
            (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_SEMIBOLD, pt,
                                    lx - tw * 0.5f, ly - 13.0f, lbl, wtxt);
        }
        if (dark_w) {
            (void)dw_font_draw_text_shadow(app->fonts, DW_FONT_MONO_REGULAR, pt, lx - sw * 0.5f,
                                           ly + 1.0f, sz, dw_with_alpha(wtxt, 0.88f), shd);
        } else {
            (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, pt, lx - sw * 0.5f,
                                    ly + 1.0f, sz, dw_with_alpha(wtxt, 0.88f));
        }
    }
    dw_font_end_batch(app->fonts);

    /* Center Hub Circle: hovered wedge readout or current folder summary (click to go up) */
    bool hub_hov = app->hover_ring_hub && app->zoom_root != 0u && app->modal.kind == DW_MODAL_NONE;
    ui_fill_circle(app, cx, cy, app->ring_hub_r, hub_hov ? COL_BG_CARD_HOVER : COL_BG_CARD);
    ui_stroke_circle(app, cx, cy, app->ring_hub_r, 1.5f,
                     hub_hov ? COL_ACCENT_FOCUS : COL_HAIRLINE_HOVER);

    DwNodeId hub_node = app->zoom_root;
    bool showing_hover = false;
    bool showing_other = false;
    uint32_t other_cnt = 0u;
    uint64_t hub_bytes = dw_tree_subtree_alloc(&app->tree, app->zoom_root);

    if (app->hover_ring_idx >= 0 && (uint32_t)app->hover_ring_idx < app->ring_arc_count) {
        const DwRingArc *ha = &app->ring_arcs[app->hover_ring_idx];
        showing_hover = true;
        hub_bytes = ha->bytes;
        if (ha->is_other_slice) {
            showing_other = true;
            other_cnt = ha->other_count;
        } else {
            hub_node = ha->node_id;
        }
    } else if (app->selected_node != DW_NODE_NONE && app->selected_node != app->zoom_root &&
               app->selected_node < app->tree.count &&
               ui_node_is_descendant_of(&app->tree, app->selected_node, app->zoom_root)) {
        showing_hover = true;
        hub_node = app->selected_node;
        hub_bytes = dw_tree_subtree_alloc(&app->tree, hub_node);
    }

    float hub_max_w = app->ring_hub_r * 1.68f;
    char hub_title[DW_LABEL_MAX], hub_sz[32], hub_sub[64];
    if (showing_other) {
        (void)snprintf(hub_title, sizeof(hub_title), "%u Other Items", other_cnt);
    } else if (hub_node == 0u) {
        dw_copy_str(hub_title, sizeof(hub_title), ui_root_display_name(app->tree.root_path));
    } else {
        ui_format_tile_display_name(&app->tree, hub_node, app->zoom_root, hub_title, sizeof(hub_title));
    }
    dw_format_bytes(hub_bytes, hub_sz, sizeof(hub_sz));

    uint64_t ref_bytes = dw_tree_subtree_alloc(&app->tree, app->zoom_root);
    if (showing_other) {
        dw_copy_str(hub_sub, sizeof(hub_sub), "Click To Show In Tree");
    } else if (showing_hover && ref_bytes > 0u) {
        double pct = 100.0 * (double)hub_bytes / (double)ref_bytes;
        int64_t age_s = ui_node_age(&app->tree, hub_node);
        char ab[20];
        dw_format_age(age_s, ab, sizeof(ab));
        (void)snprintf(hub_sub, sizeof(hub_sub), "%.1f%% \xC2\xB7 %s", pct, ab);
    } else if (app->zoom_root != 0u) {
        uint64_t root_b = dw_tree_subtree_alloc(&app->tree, 0);
        double pct = (root_b > 0u) ? (100.0 * (double)hub_bytes / (double)root_b) : 100.0;
        (void)snprintf(hub_sub, sizeof(hub_sub), "%.1f%% \xC2\xB7 Click Up", pct);
    } else {
        char fc[24];
        dw_format_compact_count((uint64_t)dw_tree_subtree_file_count(&app->tree, 0), fc, sizeof(fc));
        (void)snprintf(hub_sub, sizeof(hub_sub), "%s Files", fc);
    }

    float hsw = dw_font_measure_width(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_16, hub_sz);
    DwFontSize hsz_pt = (hsw <= hub_max_w) ? DW_FONT_16 : DW_FONT_14;
    if (hsz_pt == DW_FONT_14) {
        hsw = dw_font_measure_width(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_14, hub_sz);
    }
    float hsubw = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, hub_sub);

    /* The title sits on the size line and grows upward, where the circle gets narrower */
    DwFitText fit;
    float hub_r2 = app->ring_hub_r * app->ring_hub_r;
    for (int lines = 1; lines <= 3; ++lines) {
        float reach = 20.0f + 14.0f * (float)lines;
        if (reach * reach >= hub_r2) {
            break;
        }
        float chord = 2.0f * sqrtf(hub_r2 - reach * reach) - 10.0f;
        if (ui_fit_text(app, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, (lines == 1) ? DW_FONT_11 : DW_FONT_9, hub_title,
                        fminf(chord, hub_max_w), lines, &fit)) {
            ui_draw_fit(app, DW_FONT_SANS_SEMIBOLD, &fit, cx,
                        cy - 18.0f - ui_fit_height(app, DW_FONT_SANS_SEMIBOLD, &fit), 1, COL_TEXT_PRIMARY);
            break;
        }
    }
    (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_BOLD, hsz_pt,
                            cx - hsw * 0.5f, cy - 14.0f, hub_sz, COL_TEXT_PRIMARY);
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11,
                            cx - hsubw * 0.5f, cy + 10.0f, hub_sub,
                            hub_hov ? COL_ACCENT_FOCUS : COL_TEXT_SECONDARY);

    if (showing_hover && !showing_other && hub_node < app->tree.count && app->ring_hub_r >= 70.0f) {
        SDL_FColor bfg, bbg;
        const char *blbl = NULL;
        dw_tier_colors((DwSafetyTier)dw_tree_safety_tier(&app->tree, hub_node), NULL, &bfg, &bbg, &blbl);
        float bw = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_11, blbl)) + 12.0f;
        (void)ui_draw_badge(app, cx - bw * 0.5f, cy + 28.0f, 18.0f, blbl, bfg, bbg);
    }

    ui_clear_clip(app);
}

/* ============================================================================
 * 12b. Layers: One Circular Map, Split By When Data Last Changed
 * ============================================================================ */

static const char *const k_plat_preset_labels[DW_PLAT_PRESETS] = { "Flat", "Stack", "Spread" };

#define DW_PLAT_AZIMUTH (-0.52f)

static DwPlatterCamera ui_platters_preset(const DwPlattersUi *p, int preset, float azimuth) {
    static const float k_elevation[DW_PLAT_PRESETS] = { 90.0f, 31.0f, 17.0f };
    DwPlatterCamera c;
    c.azimuth = azimuth;
    c.elevation = k_elevation[preset] * DW_PI_F / 180.0f;
    c.gap = (preset == 0) ? 0.0f : ((preset == 1) ? p->stack_gap : p->spread_gap);
    c.zoom = 1.0f;
    c.pan_x = 0.0f;
    c.pan_y = 0.0f;
    return c;
}

static int ui_platters_active_preset(const DwPlattersUi *p) {
    const DwPlatterCamera *c = (p->tween < 1.0f) ? &p->to : &p->cam;
    for (int i = 0; i < DW_PLAT_PRESETS; ++i) {
        DwPlatterCamera t = ui_platters_preset(p, i, 0.0f);
        if (fabsf(c->elevation - t.elevation) < 0.01f && fabsf(c->gap - t.gap) < 0.01f) {
            return i;
        }
    }
    return -1;
}

static void ui_platters_go(DwPlattersUi *p, DwPlatterCamera to, float seconds) {
    p->from = p->cam;
    p->to = to;
    p->tween = 0.0f;
    p->tween_seconds = seconds;
    p->spin = 0.0f;
}

static void ui_platters_set_preset(DwPlattersUi *p, int preset) {
    ui_platters_go(p, ui_platters_preset(p, preset, p->cam.azimuth), 0.85f);
}

/* Back to the first view, turning the short way round. */
static void ui_platters_reset(DwPlattersUi *p) {
    float turns = roundf((p->cam.azimuth - DW_PLAT_AZIMUTH) / (2.0f * DW_PI_F));
    ui_platters_go(p, ui_platters_preset(p, 1, DW_PLAT_AZIMUTH + turns * 2.0f * DW_PI_F), 0.85f);
    p->pinned = -1;
}

static void ui_platters_init(DwPlattersUi *p) {
    dw_platters_init(&p->scene);
    p->quality = 0.75f;
    p->solo = -1;
    p->pinned = -1;
    p->hot = -1;
    p->hot_next = -1;
    p->callout_platter = -1;
    p->tween = 1.0f;
    p->stack_gap = 0.34f;
    p->spread_gap = 0.50f;
    p->cam = ui_platters_preset(p, 0, DW_PLAT_AZIMUTH - 0.9f);
    p->focus_node = DW_NODE_NONE;
    p->hover_node = DW_NODE_NONE;
    p->hover_tile = DW_PLATTER_TILE_NONE;
    for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
        p->visible[k] = 1.0f;
    }
}

/* Free the picture and its maps (about 85 MB at Retina size). The camera stays, and the next frame rebuilds them. */
static void ui_platters_free_picture(DwPlattersUi *p) {
    dw_platters_destroy(&p->scene);
    if (p->tex != NULL) {
        SDL_DestroyTexture(p->tex);
        p->tex = NULL;
    }
    p->valid = false;
    p->drawn_w = 0u;
    p->drawn_h = 0u;
    p->hover_tile = DW_PLATTER_TILE_NONE;
}

/* Room for the period labels on the left and the folder names on the right */
static float ui_platters_left_w(const DwUiApp *app) {
    return (app->reg.treemap_inner.w >= 520.0f) ? 156.0f : 132.0f;
}

static float ui_platters_right_w(const DwUiApp *app) {
    float w = app->reg.treemap_inner.w;
    return (w >= 820.0f) ? 190.0f : ((w >= 660.0f) ? 156.0f : 24.0f);
}

static bool ui_platter_rect_inside(const DwPlatterRect *a, const DwPlatterRect *outer) {
    const float e = 1e-4f;
    return a->u0 >= outer->u0 - e && a->u1 <= outer->u1 + e && a->r0 >= outer->r0 - e && a->r1 <= outer->r1 + e;
}

/* The one platter to show as a solid disc: the hovered label, the pinned period, or the platter under the pointer. */
static int ui_platters_active(const DwPlattersUi *p) {
    if (p->solo >= 0) {
        return p->solo;
    }
    return (p->pinned >= 0) ? p->pinned : p->hot;
}

typedef struct DwCalloutPick {
    const DwPlatterRegion *region;
    uint64_t bytes;
} DwCalloutPick;

static int ui_cmp_callouts(const void *a, const void *b) {
    const DwCalloutPick *x = (const DwCalloutPick *)a;
    const DwCalloutPick *y = (const DwCalloutPick *)b;
    if (x->bytes != y->bytes) {
        return (x->bytes < y->bytes) ? 1 : -1;
    }
    if (x->region->depth != y->region->depth) {
        return (x->region->depth > y->region->depth) ? 1 : -1;
    }
    return (x->region->node > y->region->node) - (x->region->node < y->region->node);
}

/* Bytes of a folder on the platter the callouts describe, or all of them. */
static uint64_t ui_platters_callout_bytes(const DwUiApp *app, DwNodeId node) {
    if (app->plat.callout_platter < 0) {
        return dw_tree_subtree_alloc(&app->tree, node);
    }
    uint64_t split[DW_PLATTER_COUNT];
    dw_platters_split(&app->tree, node, split);
    return split[app->plat.callout_platter];
}

/*
 * Choose which folders get a name: the largest ones, or the contents of the selected folder.
 * With one platter active, the names and sizes are those of the largest folders on it.
 */
static void ui_platters_choose_callouts(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    const DwPlatterScene *s = &p->scene;
    p->callout_n = 0;
    p->callout_w = ui_platters_right_w(app) - 30.0f;
    if (p->callout_w < 100.0f || s->total_bytes == 0u ||
        (p->callout_platter >= 0 && s->platter_bytes[p->callout_platter] == 0u)) {
        return;
    }
    const bool on_plate = p->callout_platter >= 0;
    const bool in_focus = p->has_focus && !on_plate;
    const uint64_t all = on_plate ? s->platter_bytes[p->callout_platter] : s->total_bytes;
    DwCalloutPick pool[256];
    int n = 0;
    for (uint32_t i = 0u; i < s->region_count && n < 256; ++i) {
        const DwPlatterRegion *r = &s->regions[i];
        uint64_t bytes = ui_platters_callout_bytes(app, r->node);
        bool want;
        if (in_focus) {
            want = ui_platter_rect_inside(&r->at, &p->focus_rect) &&
                   (r->node == p->focus_node || dw_tree_parent(&app->tree, r->node) == p->focus_node);
        } else {
            /* The largest folders, and what is inside any folder that holds a quarter of the disk */
            uint64_t holder = (r->depth >= 2u) ? ui_platters_callout_bytes(app, dw_tree_parent(&app->tree, r->node)) : 0u;
            want = r->depth == 1u || (r->depth == 2u && bytes * 20u >= all) ||
                   (r->depth > 2u && bytes * (on_plate ? 10u : 20u) >= all && holder * 4u >= all);
        }
        if (want && bytes > 0u) {
            pool[n].region = r;
            pool[n++].bytes = bytes;
        }
    }
    qsort(pool, (size_t)n, sizeof(pool[0]), ui_cmp_callouts);

    uint64_t whole = in_focus ? dw_tree_subtree_alloc(&app->tree, p->focus_node) : all;
    float row = 40.0f;
    int room = (int)((app->reg.treemap_inner.h - 90.0f) / row);
    room = (room > DW_PLAT_CALLOUTS) ? DW_PLAT_CALLOUTS : room;
    for (int i = 0; i < n && p->callout_n < room; ++i) {
        const DwPlatterRegion *r = pool[i].region;
        uint64_t bytes = pool[i].bytes;
        if (whole == 0u || bytes * (on_plate ? 100u : 250u) < whole) {
            break;
        }
        /* A folder whose parent is listed and nearly as large adds nothing */
        bool repeat = false;
        for (int c = 0; c < p->callout_n; ++c) {
            uint64_t other = ui_platters_callout_bytes(app, p->callouts[c].node);
            repeat = repeat || (dw_tree_parent(&app->tree, r->node) == p->callouts[c].node && bytes * 100u > other * 93u);
        }
        if (repeat) {
            continue;
        }
        DwPlatCallout *c = &p->callouts[p->callout_n];
        memset(c, 0, sizeof(*c));
        const char *name = dw_tree_node_name(&app->tree, r->node);
        char long_name[DW_LABEL_MAX];
        for (int j = 0; j < n; ++j) {
            const DwPlatterRegion *o = pool[j].region;
            if (r->depth > 1u && o != r && o->depth <= r->depth && pool[j].bytes * 250u >= whole &&
                strcmp(name, dw_tree_node_name(&app->tree, o->node)) == 0) {
                /* Two folders share this name, so the deeper one also shows its parent */
                (void)snprintf(long_name, sizeof(long_name), "%s/%s",
                               dw_tree_node_name(&app->tree, dw_tree_parent(&app->tree, r->node)), name);
                name = long_name;
                break;
            }
        }
        DwFitText fit;
        if (!ui_fit_text(app, DW_FONT_SANS_MEDIUM, DW_FONT_12, DW_FONT_11, name, p->callout_w, 2, &fit) &&
            !ui_fit_text(app, DW_FONT_SANS_MEDIUM, DW_FONT_10, DW_FONT_10, name, p->callout_w, 2, &fit)) {
            continue;
        }
        c->node = r->node;
        c->rect = r->at;
        c->lines = fit.lines;
        c->size = fit.size;
        c->text_w = fit.w;
        bool whole_name = true;
        for (int k = 0; k < fit.lines; ++k) {
            whole_name = whole_name && strlen(ui_fit_line(&fit, k)) < sizeof(c->line[k]);
            dw_copy_str(c->line[k], sizeof(c->line[k]), ui_fit_line(&fit, k));
        }
        if (!whole_name) {
            continue;
        }
        char size[32];
        dw_format_bytes(bytes, size, sizeof(size));
        (void)snprintf(c->sub, sizeof(c->sub), "%s  %.1f%%", size, 100.0 * (double)bytes / (double)all);
        p->callout_n++;
    }
}

static void ui_platters_track_focus(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    DwNodeId want = app->selected_node;
    if (want == app->zoom_root || want >= app->tree.count ||
        !ui_node_is_descendant_of(&app->tree, want, app->zoom_root)) {
        want = DW_NODE_NONE;
    }
    if (want == p->focus_node) {
        return;
    }
    p->focus_node = want;
    bool had = p->has_focus;
    DwPlatterRect rect;
    uint32_t platter;
    p->has_focus = want != DW_NODE_NONE && dw_platters_locate(&p->scene, &app->tree, want, &rect, &platter);
    if (p->has_focus) {
        p->focus_rect = rect;
    }
    if (had || p->has_focus) {
        ui_platters_choose_callouts(app);
    }
}

/* Distance between platters at which a tilted stack is as tall as the pane allows */
static float ui_platters_gap_for(float aspect, float elevation_deg, float lo, float hi) {
    float e = elevation_deg * DW_PI_F / 180.0f;
    return dw_clampf((2.0f * aspect - 2.0f * sinf(e)) / (4.0f * cosf(e)) * 0.95f, lo, hi);
}

static void ui_platters_fit_gaps(DwPlattersUi *p, float aspect) {
    int preset = ui_platters_active_preset(p);
    p->stack_gap = ui_platters_gap_for(aspect, 31.0f, 0.26f, 0.46f);
    p->spread_gap = ui_platters_gap_for(aspect, 17.0f, 0.40f, 0.70f);
    if (preset > 0) {
        /* Resizing the window keeps the chosen preset */
        DwPlatterCamera *c = (p->tween < 1.0f) ? &p->to : &p->cam;
        c->gap = (preset == 1) ? p->stack_gap : p->spread_gap;
    }
}

static void ui_platters_layout(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    float w = in.w - ui_platters_left_w(app) - ui_platters_right_w(app);
    float aspect = (in.h - 82.0f) / fmaxf(w, 40.0f);
    if (fabsf(aspect - p->aspect) > 0.002f) {
        p->aspect = aspect;
        ui_platters_fit_gaps(p, aspect);
    }
    float radius = 0.5f * fminf(w, in.h - 60.0f);
    radius = (radius < 40.0f) ? 40.0f : radius;
    if (p->valid && fabsf(radius - p->layout_radius) < 0.08f * p->layout_radius) {
        return;
    }
    DwCushionOptions opts = ui_cushion_options(app);
    p->layout_radius = radius;
    p->valid = dw_platters_layout(&p->scene, &app->tree, app->zoom_root, &opts, radius * app->scale) == DW_OK;
    p->focus_node = DW_NODE_NONE;
    p->has_focus = false;
    p->hover_node = DW_NODE_NONE;
    p->hover_ok = false;
    p->hover_tile = DW_PLATTER_TILE_NONE;
    p->drawn_w = 0u;
    ui_platters_choose_callouts(app);
}

static float ui_ease(float t) {
    return (t < 0.5f) ? 4.0f * t * t * t : 1.0f - 0.5f * powf(2.0f - 2.0f * t, 3.0f);
}

static float ui_toward(float from, float to, float k, bool *busy) {
    if (fabsf(to - from) < 0.002f) {
        return to;
    }
    *busy = true;
    return from + (to - from) * k;
}

static void ui_update_hover_state(DwUiApp *app);

/* Advance the camera, selection and period fades by the time since the last frame. */
static void ui_platters_step(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    double now = dw_platform_monotonic_seconds();
    float dt = (p->last_time > 0.0) ? (float)(now - p->last_time) : 0.0f;
    dt = dw_clampf(dt, 0.0f, 0.05f);
    p->last_time = now;
    if (!p->opened) {
        /* First look: the flat circle rises into the stack */
        p->opened = true;
        ui_platters_go(p, ui_platters_preset(p, 1, DW_PLAT_AZIMUTH), 1.5f);
        dt = 0.0f;
    }
    if (app->screenshot_mode) {
        if (p->tween < 1.0f) {
            p->cam = p->to;
            p->tween = 1.0f;
        }
        dt = 10.0f;
    }
    bool busy = false;
    if (p->tween < 1.0f) {
        p->tween = fminf(p->tween + dt / p->tween_seconds, 1.0f);
        float e = ui_ease(p->tween);
        const DwPlatterCamera *a = &p->from;
        const DwPlatterCamera *b = &p->to;
        p->cam.azimuth = a->azimuth + (b->azimuth - a->azimuth) * e;
        p->cam.elevation = a->elevation + (b->elevation - a->elevation) * e;
        p->cam.gap = a->gap + (b->gap - a->gap) * e;
        p->cam.zoom = a->zoom + (b->zoom - a->zoom) * e;
        p->cam.pan_x = a->pan_x + (b->pan_x - a->pan_x) * e;
        p->cam.pan_y = a->pan_y + (b->pan_y - a->pan_y) * e;
        busy = true;
    } else if (!p->pressed && fabsf(p->spin) > 0.02f) {
        p->cam.azimuth += p->spin * dt;
        p->spin *= expf(-dt * 4.5f);
        busy = true;
    }
    if (p->hot_next != p->hot) {
        /* A short rest before the highlight moves on, so crossing the stack does not flicker */
        if (now - p->hot_since >= 0.10) {
            p->hot = p->hot_next;
            ui_update_hover_state(app);
        }
        busy = true;
    }
    float k = 1.0f - expf(-dt * 13.0f);
    int act = ui_platters_active(p);
    /* A highlighted platter comes first; the selection then only keeps its outline */
    p->focus_amount = ui_toward(p->focus_amount, p->has_focus ? ((act >= 0) ? 0.25f : 1.0f) : 0.0f, k, &busy);
    for (int i = 0; i < (int)DW_PLATTER_COUNT; ++i) {
        /* Platters in front of the active one fade the most, so they never cover it */
        float rest = (i < act) ? 0.02f : 0.045f;
        p->visible[i] = ui_toward(p->visible[i], (act < 0 || act == i) ? 1.0f : rest, k, &busy);
        p->active[i] = ui_toward(p->active[i], (act == i) ? 1.0f : 0.0f, k, &busy);
    }
    if (p->callout_platter != act) {
        p->callout_platter = act;
        ui_platters_choose_callouts(app);
    }
    p->busy = busy || p->pressed;
}

static DwPlatterView ui_platters_view(DwUiApp *app, float px_per_pt) {
    DwPlattersUi *p = &app->plat;
    DwPlatterView v;
    memset(&v, 0, sizeof(v));
    v.cam = p->cam;
    v.inset_l = ui_platters_left_w(app) * px_per_pt;
    v.inset_r = ui_platters_right_w(app) * px_per_pt;
    v.inset_t = 26.0f * px_per_pt;
    v.inset_b = 56.0f * px_per_pt;
    v.focus = p->focus_rect;
    v.focus_amount = p->focus_amount;
    memcpy(v.visible, p->visible, sizeof(v.visible));
    memcpy(v.active, p->active, sizeof(v.active));
    v.backdrop_rgba = 0xFF161414u; /* COL_BG_CANVAS */
    return v;
}

static bool ui_platters_upload(DwUiApp *app, uint32_t w, uint32_t h, uint32_t full_w, uint32_t full_h) {
    DwPlattersUi *p = &app->plat;
    if (p->tex == NULL || p->tex_w != (int)full_w || p->tex_h != (int)full_h) {
        if (p->tex != NULL) {
            SDL_DestroyTexture(p->tex);
        }
        p->tex = SDL_CreateTexture(app->renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING,
                                   (int)full_w, (int)full_h);
        if (p->tex == NULL) {
            return false;
        }
        p->tex_w = (int)full_w;
        p->tex_h = (int)full_h;
        (void)SDL_SetTextureScaleMode(p->tex, SDL_SCALEMODE_LINEAR);
        (void)SDL_SetTextureBlendMode(p->tex, SDL_BLENDMODE_NONE);
    }
    SDL_Rect part = { 0, 0, (int)w, (int)h };
    return SDL_UpdateTexture(p->tex, &part, p->scene.pixels_rgba, (int)(w * 4u));
}

/*
 * Trace what changed. A moving picture uses one sample per pixel at a scale that
 * holds the frame rate. A still one gains samples until its edges are smooth.
 */
static void ui_platters_trace(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    uint32_t full_w = (uint32_t)dw_clampf(roundf(in.w * app->scale), 8.0f, 4096.0f);
    uint32_t full_h = (uint32_t)dw_clampf(roundf(in.h * app->scale), 8.0f, 4096.0f);
    float q = p->busy ? p->quality : 1.0f;
    uint32_t w = (uint32_t)roundf((float)full_w * q);
    uint32_t h = (uint32_t)roundf((float)full_h * q);
    DwPlatterView v = ui_platters_view(app, app->scale * (float)h / (float)full_h);
    bool same = w == p->drawn_w && h == p->drawn_h && memcmp(&v, &p->drawn, sizeof(v)) == 0;
    if (same && p->scene.samples >= DW_PLAT_STILL_SAMPLES) {
        return;
    }
    uint32_t samples = app->screenshot_mode ? DW_PLAT_STILL_SAMPLES : 1u;
    double t0 = dw_platform_monotonic_seconds();
    if (dw_platters_render(&p->scene, &v, w, h, samples, same) != DW_OK) {
        p->drawn_w = 0u;
        return;
    }
    p->render_ms = (float)((dw_platform_monotonic_seconds() - t0) * 1000.0);
    if (p->busy) {
        /* Hold about 6 ms, which leaves time for the rest of a 120 Hz frame */
        float fit = p->quality * sqrtf(dw_clampf(6.0f / fmaxf(p->render_ms, 0.5f), 0.5f, 1.5f));
        p->quality = dw_clampf(p->quality + (fit - p->quality) * 0.25f, 0.45f, 1.0f);
    }
    p->drawn = v;
    p->drawn_w = w;
    p->drawn_h = h;
    if (!ui_platters_upload(app, w, h, full_w, full_h)) {
        p->drawn_w = 0u;
    }
}

static void ui_platters_to_screen(const DwUiApp *app, float u, float r, uint32_t platter, float *x, float *y) {
    const DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    const DwPlatterProjection *pr = &p->scene.proj;
    float z = (pr->z_bot[platter] > pr->eye_z) ? pr->z_bot[platter] : pr->z_top[platter];
    float fx, fy;
    dw_platters_project(pr, u, r, z, &fx, &fy);
    *x = in.x + fx * in.w / (float)p->scene.frame_w;
    *y = in.y + fy * in.h / (float)p->scene.frame_h;
}

static uint32_t ui_platters_tile_at(const DwUiApp *app, float mx, float my, uint32_t *out_platter) {
    const DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    if (!p->valid || p->scene.frame_w == 0u || in.w < 1.0f || in.h < 1.0f || !dw_rect_contains(in, mx, my)) {
        return DW_PLATTER_TILE_NONE;
    }
    int px = (int)((mx - in.x) * (float)p->scene.frame_w / in.w);
    int py = (int)((my - in.y) * (float)p->scene.frame_h / in.h);
    return dw_platters_pick(&p->scene, px, py, out_platter);
}

/* Frame pixel under a layout point. False outside the picture. */
static bool ui_platters_pixel(const DwUiApp *app, float mx, float my, int *px, int *py) {
    const DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    if (!p->valid || p->scene.frame_w == 0u || in.w < 1.0f || in.h < 1.0f || !dw_rect_contains(in, mx, my)) {
        return false;
    }
    *px = (int)((mx - in.x) * (float)p->scene.frame_w / in.w);
    *py = (int)((my - in.y) * (float)p->scene.frame_h / in.h);
    return true;
}

/* Block the pointer acts on. While one platter is active, only its blocks can be reached. */
static uint32_t ui_platters_hot_tile(const DwUiApp *app, float mx, float my, uint32_t *out_platter) {
    int act = ui_platters_active(&app->plat);
    int px, py;
    if (act < 0) {
        return ui_platters_tile_at(app, mx, my, out_platter);
    }
    if (!ui_platters_pixel(app, mx, my, &px, &py)) {
        return DW_PLATTER_TILE_NONE;
    }
    return dw_platters_probe(&app->plat.scene, px, py, act, out_platter);
}

/*
 * Which platter the pointer is on. The active platter keeps the pointer while it is over one of its
 * blocks, or over its empty surface with no other block in front or behind.
 */
static void ui_platters_track_pointer(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    float mx = app->mouse_x;
    float my = app->mouse_y;
    int next = -1;
    int px, py;
    bool blocked = p->pinned >= 0 || p->dragged || p->cam.gap < 0.08f || app->popover.open || app->ctx_menu.open ||
                   app->active_view != DW_VIEW_PLATTERS || app->scanning || app->reg.show_inspector ||
                   dw_rect_contains(p->preset_track, mx, my) || dw_rect_contains(p->show_all_btn, mx, my);
    for (int k = 0; k < (int)DW_PLATTER_COUNT; ++k) {
        blocked = blocked || dw_rect_contains(p->period_rects[k], mx, my);
    }
    if (!blocked && ui_platters_pixel(app, mx, my, &px, &py)) {
        uint32_t k = DW_PLATTER_COUNT;
        if (p->hot >= 0 && dw_platters_probe(&p->scene, px, py, p->hot, NULL) != DW_PLATTER_TILE_NONE) {
            next = p->hot;
        } else if (dw_platters_probe(&p->scene, px, py, -1, &k) != DW_PLATTER_TILE_NONE) {
            next = (int)k;
        } else if (p->hot >= 0 && dw_platters_on_plate(&p->scene, px, py, (uint32_t)p->hot)) {
            next = p->hot;
        } else {
            next = dw_platters_pick_plate(&p->scene, px, py);
        }
    }
    if (next != p->hot_next) {
        p->hot_next = next;
        p->hot_since = dw_platform_monotonic_seconds();
    }
    if (p->hot < 0 || app->screenshot_mode) {
        p->hot = p->hot_next;
    }
}

/* Outline piece on one platter. Parts behind a closer platter are drawn much fainter. */
static void ui_platters_edge(DwUiApp *app, float x0, float y0, float x1, float y1, uint32_t platter,
                             float width, SDL_FColor col) {
    uint32_t top = DW_PLATTER_COUNT;
    if (ui_platters_tile_at(app, (x0 + x1) * 0.5f, (y0 + y1) * 0.5f, &top) != DW_PLATTER_TILE_NONE &&
        top != platter) {
        const DwPlatterProjection *pr = &app->plat.scene.proj;
        bool occluded = (pr->z_top[platter] <= pr->eye_z) ? (top < platter) : (top > platter);
        if (occluded) {
            col.a *= 0.14f;
        }
    }
    ui_draw_stroke(app, x0, y0, x1, y1, width, col);
}

static void ui_platters_outline(DwUiApp *app, const DwPlatterRect *a, uint32_t platter, float width, SDL_FColor col) {
    float x0, y0, x1, y1;
    int arc = (int)ceilf((a->u1 - a->u0) * 128.0f) + 1;
    bool full_ring = a->u1 - a->u0 > 0.9999f;
    for (int side = 0; side < 2; ++side) {
        float r = (side == 0) ? a->r0 : a->r1;
        ui_platters_to_screen(app, a->u0, r, platter, &x0, &y0);
        for (int i = 1; i <= arc; ++i) {
            ui_platters_to_screen(app, a->u0 + (a->u1 - a->u0) * (float)i / (float)arc, r, platter, &x1, &y1);
            ui_platters_edge(app, x0, y0, x1, y1, platter, width, col);
            x0 = x1;
            y0 = y1;
        }
        if (full_ring) {
            continue;
        }
        float u = (side == 0) ? a->u0 : a->u1;
        ui_platters_to_screen(app, u, a->r0, platter, &x0, &y0);
        for (int i = 1; i <= 6; ++i) {
            ui_platters_to_screen(app, u, a->r0 + (a->r1 - a->r0) * (float)i / 6.0f, platter, &x1, &y1);
            ui_platters_edge(app, x0, y0, x1, y1, platter, width, col);
            x0 = x1;
            y0 = y1;
        }
    }
}

/* Uprights that join a folder's block on every platter, so it reads as one column. */
static void ui_platters_column(DwUiApp *app, const DwPlatterRect *a, SDL_FColor col) {
    if (app->plat.cam.gap < 0.04f || a->u1 - a->u0 > 0.9999f) {
        return;
    }
    const float u[4] = { a->u0, a->u1, a->u0, a->u1 };
    const float r[4] = { a->r1, a->r1, a->r0, a->r0 };
    for (int c = 0; c < 4; ++c) {
        for (uint32_t k = 0u; k + 1u < DW_PLATTER_COUNT; ++k) {
            float x0, y0, x1, y1;
            ui_platters_to_screen(app, u[c], r[c], k, &x0, &y0);
            ui_platters_to_screen(app, u[c], r[c], k + 1u, &x1, &y1);
            for (int i = 0; i < 8; ++i) {
                float t0 = (float)i / 8.0f;
                float t1 = (float)(i + 1) / 8.0f;
                ui_platters_edge(app, x0 + (x1 - x0) * t0, y0 + (y1 - y0) * t0, x0 + (x1 - x0) * t1,
                                 y0 + (y1 - y0) * t1, k + 1u, 1.0f, col);
            }
        }
    }
}

static void ui_platters_draw_hover(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    if (p->has_focus && p->focus_amount > 0.05f) {
        ui_platters_column(app, &p->focus_rect, dw_rgba_hex(0xFFFFFF4Du));
    }
    if (app->hover_node != p->hover_node) {
        p->hover_node = app->hover_node;
        p->hover_ok = false;
        if (p->hover_node != DW_NODE_NONE && p->hover_node < app->tree.count && p->hover_node != app->zoom_root &&
            ui_node_is_descendant_of(&app->tree, p->hover_node, app->zoom_root)) {
            p->hover_ok = dw_platters_locate(&p->scene, &app->tree, p->hover_node, &p->hover_rect,
                                             &p->hover_platter);
            p->hover_is_dir = (dw_tree_flags(&app->tree, p->hover_node) & DW_FLAG_DIR) != 0u &&
                              p->hover_platter == DW_PLATTER_COUNT;
        }
    }
    if (p->dragged || p->tween < 1.0f) {
        return;
    }
    uint32_t platter = 0u;
    uint32_t tile = ui_platters_hot_tile(app, app->mouse_x, app->mouse_y, &platter);
    bool on_tile = tile != DW_PLATTER_TILE_NONE && app->hover_node == p->scene.tiles[tile].node;
    if (on_tile) {
        ui_platters_outline(app, &p->scene.tiles[tile].at, platter, 1.75f, COL_TEXT_PRIMARY);
    }
    if (p->hover_ok && (p->hover_is_dir || !on_tile) && app->hover_node != p->focus_node) {
        uint64_t split[DW_PLATTER_COUNT];
        dw_platters_split(&app->tree, p->hover_node, split);
        for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
            if ((!p->hover_is_dir && split[k] == 0u) ||
                (p->hover_platter != DW_PLATTER_COUNT && k != p->hover_platter)) {
                continue;
            }
            float strength = (split[k] > 0u) ? 0.85f : 0.28f;
            ui_platters_outline(app, &p->hover_rect, k, 1.25f, dw_with_alpha(COL_TEXT_PRIMARY, strength));
        }
        if (p->hover_is_dir) {
            ui_platters_column(app, &p->hover_rect, dw_rgba_hex(0xFFFFFF40u));
        }
    }
}

/* Period names beside the platters, with the bytes and kinds that sit on each one. */
static void ui_platters_draw_periods(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    const DwPlatterScene *s = &p->scene;
    DwRect in = app->reg.treemap_inner;
    const float x = in.x + 16.0f;
    const float w = ui_platters_left_w(app) - 32.0f;
    const float h = 46.0f;
    const float pitch = 54.0f;

    /*
     * Numbers follow the folder hovered in the tree, or the selected one. A single file has only one
     * date, so it keeps the totals, and so does a highlighted platter, whose label describes all of it.
     */
    int act = ui_platters_active(p);
    DwNodeId node = app->hover_node;
    if (node == DW_NODE_NONE || node >= app->tree.count || p->dragged ||
        (dw_tree_flags(&app->tree, node) & DW_FLAG_DIR) == 0u) {
        node = p->focus_node;
    }
    if (act >= 0 && app->hover_list_row < 0) {
        node = DW_NODE_NONE;
    }
    bool part = node != DW_NODE_NONE && node != app->zoom_root &&
                ui_node_is_descendant_of(&app->tree, node, app->zoom_root);
    uint64_t split[DW_PLATTER_COUNT];
    dw_platters_split(&app->tree, part ? node : app->zoom_root, split);
    uint64_t whole = part ? dw_tree_subtree_alloc(&app->tree, node) : s->total_bytes;

    float y[DW_PLATTER_COUNT];
    float rim_x[DW_PLATTER_COUNT];
    float rim_y[DW_PLATTER_COUNT];
    float left = 0.5f - p->cam.azimuth / (2.0f * DW_PI_F);
    for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
        ui_platters_to_screen(app, left, 1.0f, k, &rim_x[k], &rim_y[k]);
        y[k] = rim_y[k];
    }
    /* Keep the labels apart and on screen when the stack is closed or zoomed */
    float mid = in.y + (in.h - 40.0f) * 0.5f;
    for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
        float slot = mid + ((float)k - 2.0f) * pitch;
        float loose = dw_clampf((p->cam.gap - 0.02f) / 0.16f, 0.0f, 1.0f);
        loose *= dw_clampf(2.0f - p->cam.zoom, 0.0f, 1.0f);
        y[k] = slot + (y[k] - slot) * loose;
    }
    y[0] = fmaxf(y[0], in.y + 34.0f + h * 0.5f);
    for (uint32_t k = 1u; k < DW_PLATTER_COUNT; ++k) {
        y[k] = fmaxf(y[k], y[k - 1u] + pitch);
    }
    float over = y[DW_PLATTER_COUNT - 1u] + h * 0.5f - (in.y + in.h - 12.0f);
    if (over > 0.0f) {
        for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
            y[k] -= over;
        }
    }

    float caption_y = y[0] - h * 0.5f - 21.0f;
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, x, caption_y, "Last Changed",
                            COL_TEXT_MUTED);
    for (uint32_t k = 0u; k < DW_PLATTER_COUNT; ++k) {
        DwRect box = { in.x + 6.0f, y[k] - h * 0.5f - 3.0f, w + 20.0f, h + 6.0f };
        p->period_rects[k] = box;
        bool hot = (int)k == act;
        float lit = p->active[k];
        float quiet = 1.0f - 0.52f * (1.0f - p->visible[k]); /* Fades along with its platter */
        if (lit > 0.01f) {
            ui_fill_rounded_rect(app, box, 6.0f, dw_with_alpha(COL_BG_CONTROL, lit));
        }
        if ((int)k == p->pinned) {
            ui_stroke_rounded_rect(app, box, 6.0f, 1.0f, dw_with_alpha(COL_ACCENT_FOCUS, 0.55f));
        }
        float top = y[k] - h * 0.5f;
        bool empty = split[k] == 0u;
        SDL_FColor name = hot ? COL_TEXT_PRIMARY : (empty ? COL_TEXT_MUTED : dw_rgba_hex(0xD6D6DAFFu));
        name.a = quiet;
        (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, x, top, dw_platters_period_name(k), name);

        char size[32];
        char line[64];
        dw_format_bytes(split[k], size, sizeof(size));
        double pct = (whole > 0u) ? 100.0 * (double)split[k] / (double)whole : 0.0;
        if (empty) {
            dw_copy_str(line, sizeof(line), "Nothing");
        } else {
            (void)snprintf(line, sizeof(line), (pct < 9.95) ? "%s  %.1f%%" : "%s  %.0f%%", size, pct);
        }
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, x, top + 17.0f, line,
                                dw_with_alpha((empty && !hot) ? COL_TEXT_MUTED : COL_TEXT_SECONDARY, quiet));

        /* Bar: full width is the whole folder, colors are the kinds on this platter */
        DwRect track = { x, top + 38.0f, w, 4.0f };
        ui_fill_rect(app, track, dw_rgba_hex(0xFFFFFF14u));
        float bx = x;
        double scale = (s->total_bytes > 0u) ? (double)w / (double)s->total_bytes : 0.0;
        for (uint32_t m = 0u; m < s->mix_count[k]; ++m) {
            uint32_t c = s->mix[k][m].rgba;
            SDL_FColor col = { (float)(c & 0xFFu) / 255.0f, (float)((c >> 8) & 0xFFu) / 255.0f,
                               (float)((c >> 16) & 0xFFu) / 255.0f, (part ? 0.35f : 1.0f) * quiet };
            float bw = (float)((double)s->mix[k][m].bytes * scale);
            ui_fill_rect(app, (DwRect){ bx, track.y, bw, track.h }, col);
            bx += bw;
        }
        if (part) {
            ui_fill_rect(app, (DwRect){ x, track.y, fmaxf((float)((double)split[k] * scale), empty ? 0.0f : 1.5f), track.h },
                         dw_with_alpha(COL_TEXT_PRIMARY, quiet));
        }

        /* Leader to the platter's rim, gone while the stack is closed */
        float strength = dw_clampf((p->cam.gap - 0.05f) / 0.12f, 0.0f, 1.0f) * (0.32f + 0.55f * lit) *
                         (0.25f + 0.75f * p->visible[k]);
        float lx = x + dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, dw_platters_period_name(k)) + 8.0f;
        float ly = top + 8.0f;
        if (strength > 0.01f && rim_x[k] > lx + 12.0f && p->cam.zoom < 1.6f) {
            float bend = fmaxf(lx + 4.0f, rim_x[k] - fabsf(rim_y[k] - ly) - 6.0f);
            SDL_FColor lc = dw_with_alpha(COL_TEXT_PRIMARY, strength);
            ui_draw_stroke(app, lx, ly, bend, ly, 1.0f, lc);
            ui_draw_stroke(app, bend, ly, rim_x[k] - 3.0f, rim_y[k], 1.0f, lc);
            ui_fill_circle(app, rim_x[k] - 1.0f, rim_y[k], 2.0f, dw_with_alpha(COL_TEXT_PRIMARY, fminf(strength * 1.6f, 1.0f)));
        }
    }
}

/* Find a clearly visible spot for each folder's leader line. */
static void ui_platters_anchor_callouts(DwUiApp *app, bool settle) {
    DwPlattersUi *p = &app->plat;
    const DwPlatterScene *s = &p->scene;
    bool need = settle;
    for (int i = 0; i < p->callout_n; ++i) {
        DwPlatCallout *c = &p->callouts[i];
        if (!c->anchored) {
            need = true;
            continue;
        }
        float x, y;
        uint32_t k = DW_PLATTER_COUNT;
        ui_platters_to_screen(app, c->u, c->r, c->platter, &x, &y);
        uint32_t t = ui_platters_tile_at(app, x, y, &k);
        if (t == DW_PLATTER_TILE_NONE || k != c->platter || !ui_platter_rect_inside(&s->tiles[t].at, &c->rect)) {
            c->anchored = false;
            need = true;
        }
    }
    if (!need) {
        return;
    }
    typedef struct Spot { uint32_t count; float x; float y; float right; } Spot;
    Spot spots[DW_PLAT_CALLOUTS][DW_PLATTER_COUNT];
    memset(spots, 0, sizeof(spots));
    uint32_t step = s->frame_w / 128u;
    step = (step < 2u) ? 2u : step;
    for (int pass = 0; pass < 2; ++pass) {
        float want_x[DW_PLAT_CALLOUTS];
        float want_y[DW_PLAT_CALLOUTS];
        float best[DW_PLAT_CALLOUTS];
        uint32_t on[DW_PLAT_CALLOUTS];
        for (int i = 0; i < p->callout_n; ++i) {
            on[i] = DW_PLATTER_COUNT;
            best[i] = 1e18f;
            want_x[i] = 0.0f;
            want_y[i] = 0.0f;
            uint32_t most = 1u;
            for (uint32_t k = 0u; pass == 1 && k < DW_PLATTER_COUNT; ++k) {
                if (spots[i][k].count > most) {
                    most = spots[i][k].count;
                    on[i] = k;
                    float n = (float)spots[i][k].count;
                    float mx = spots[i][k].x / n;
                    want_x[i] = mx + (spots[i][k].right - mx) * 0.45f;
                    want_y[i] = spots[i][k].y / n;
                }
            }
        }
        for (uint32_t py = step / 2u; py < s->frame_h; py += step) {
            for (uint32_t px = step / 2u; px < s->frame_w; px += step) {
                uint32_t k = 0u;
                uint32_t t = dw_platters_pick(s, (int)px, (int)py, &k);
                if (t == DW_PLATTER_TILE_NONE || (p->callout_platter >= 0 && k != (uint32_t)p->callout_platter)) {
                    continue;
                }
                for (int i = 0; i < p->callout_n; ++i) {
                    DwPlatCallout *c = &p->callouts[i];
                    if (!ui_platter_rect_inside(&s->tiles[t].at, &c->rect)) {
                        continue;
                    }
                    /* A parent points at its own remainder, not at a child that has a name too */
                    bool named = false;
                    for (int j = 0; j < p->callout_n && !named; ++j) {
                        named = dw_tree_parent(&app->tree, p->callouts[j].node) == c->node &&
                                ui_platter_rect_inside(&s->tiles[t].at, &p->callouts[j].rect);
                    }
                    if (named) {
                        continue;
                    }
                    if (pass == 0) {
                        Spot *sp = &spots[i][k];
                        sp->right = (sp->count == 0u) ? (float)px : fmaxf(sp->right, (float)px);
                        sp->count++;
                        sp->x += (float)px;
                        sp->y += (float)py;
                    } else if (k == on[i] && (settle || !c->anchored)) {
                        float dx = (float)px - want_x[i];
                        float dy = ((float)py - want_y[i]) * 2.0f;
                        float d = dx * dx + dy * dy;
                        if (d < best[i]) {
                            best[i] = d;
                            /* The tile's middle is a point that stays put while the stack turns */
                            c->u = (s->tiles[t].at.u0 + s->tiles[t].at.u1) * 0.5f;
                            c->r = (s->tiles[t].at.r0 + s->tiles[t].at.r1) * 0.5f;
                            c->platter = k;
                        }
                    }
                }
            }
        }
        for (int i = 0; pass == 1 && i < p->callout_n; ++i) {
            if (settle || !p->callouts[i].anchored) {
                p->callouts[i].anchored = best[i] < 1e17f;
            }
        }
    }
}

/* Callouts from top to bottom in the given order, each as close to its anchor as its neighbors allow. */
static void ui_platters_stack_callouts(const DwUiApp *app, const int *order, int n, float *want, float *height) {
    DwRect in = app->reg.treemap_inner;
    const float gap = 11.0f;
    float top = in.y + ((app->plat.callout_platter >= 0) ? 40.0f : 16.0f);
    float bottom = in.y + in.h - 16.0f;
    for (int i = 0; i < n; ++i) {
        const DwPlatCallout *c = &app->plat.callouts[order[i]];
        height[i] = (float)c->lines * 15.0f + 15.0f;
        want[i] = fmaxf(c->ay - height[i] * 0.5f, top);
        top = want[i] + height[i] + gap;
    }
    for (int i = n - 1; i >= 0; --i) {
        want[i] = fminf(want[i], bottom - height[i]);
        bottom = want[i] - gap;
    }
}

/* True when the straight parts of two leaders, from their anchors to the shared bend, cross. */
static bool ui_leaders_cross(float ax, float ay, float a_end, float bx, float by, float b_end, float bend) {
    float x0 = fmaxf(ax, bx);
    if (x0 >= bend || ax >= bend || bx >= bend) {
        return false;
    }
    float a0 = ay + (a_end - ay) * (x0 - ax) / (bend - ax);
    float b0 = by + (b_end - by) * (x0 - bx) / (bend - bx);
    return (a0 - b0) * (a_end - b_end) < -0.5f;
}

static void ui_platters_draw_callouts(DwUiApp *app, float dt) {
    DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    if (p->callout_n == 0) {
        return;
    }
    float x = in.x + in.w - p->callout_w - 12.0f;
    if (p->callout_platter >= 0) {
        DwFitText head;
        DwRect at = { x, in.y + 13.0f, p->callout_w, 16.0f };
        if (ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_9, "Largest On This Layer", at.w, 1, &head) &&
            !(app->popover.open && ui_rects_overlap(at, app->popover.card_rect))) {
            ui_draw_fit(app, DW_FONT_SANS_REGULAR, &head, at.x, at.y, 0,
                        dw_with_alpha(COL_TEXT_MUTED, p->active[p->callout_platter]));
        }
    }
    int order[DW_PLAT_CALLOUTS];
    float want[DW_PLAT_CALLOUTS];
    float height[DW_PLAT_CALLOUTS];
    int n = 0;
    for (int i = 0; i < p->callout_n; ++i) {
        DwPlatCallout *c = &p->callouts[i];
        if (c->anchored) {
            ui_platters_to_screen(app, c->u, c->r, c->platter, &c->ax, &c->ay);
            c->anchored = dw_rect_contains(in, c->ax, c->ay);
        }
        if (!c->anchored) {
            c->alpha = 0.0f;
            continue;
        }
        int at = n++;
        while (at > 0 && p->callouts[order[at - 1]].ay > c->ay) {
            order[at] = order[at - 1];
            at--;
        }
        order[at] = i;
    }
    /* Swapping the slots of two leaders that cross always shortens them, so this untangles the lines */
    ui_platters_stack_callouts(app, order, n, want, height);
    float bend = x - 14.0f;
    bool crossed = true;
    for (int round = 0; round < 24 && crossed; ++round) {
        crossed = false;
        for (int i = 0; i < n && !crossed; ++i) {
            for (int j = i + 1; j < n && !crossed; ++j) {
                const DwPlatCallout *c0 = &p->callouts[order[i]];
                const DwPlatCallout *c1 = &p->callouts[order[j]];
                if (ui_leaders_cross(c0->ax, c0->ay, want[i] + 8.0f, c1->ax, c1->ay, want[j] + 8.0f, bend)) {
                    int keep = order[i];
                    order[i] = order[j];
                    order[j] = keep;
                    ui_platters_stack_callouts(app, order, n, want, height);
                    crossed = true;
                }
            }
        }
    }
    float k = app->screenshot_mode ? 1.0f : 1.0f - expf(-dt * 12.0f);
    DwRect card = app->popover.card_rect;
    for (int i = 0; i < n; ++i) {
        DwPlatCallout *c = &p->callouts[order[i]];
        /* A name half hidden by the popover would read as a cut name, so that callout steps aside */
        DwRect text = { x - 20.0f, want[i] - 4.0f, p->callout_w + 20.0f, height[i] + 8.0f };
        if (app->popover.open && (ui_rects_overlap(text, card) || dw_rect_contains(card, c->ax, c->ay))) {
            c->alpha = 0.0f;
            continue;
        }
        if (c->alpha <= 0.0f) {
            c->y = want[i];
        }
        c->y += (want[i] - c->y) * k;
        c->alpha += (1.0f - c->alpha) * k;
        if (fabsf(want[i] - c->y) > 0.3f || c->alpha < 0.99f) {
            p->busy = p->busy || !app->screenshot_mode;
        }
        bool hot = app->hover_node == c->node;
        float a = c->alpha * p->visible[c->platter];
        float ly = c->y + 8.0f;
        SDL_FColor line = dw_with_alpha(COL_TEXT_PRIMARY, a * (hot ? 0.85f : 0.27f));
        ui_draw_stroke(app, c->ax, c->ay, bend, ly, 1.0f, line);
        ui_draw_stroke(app, bend, ly, x - 5.0f, ly, 1.0f, line);
        ui_fill_circle(app, c->ax, c->ay, 3.5f, dw_with_alpha(COL_BG_CANVAS, 0.75f * a));
        ui_fill_circle(app, c->ax, c->ay, 2.0f, dw_with_alpha(COL_TEXT_PRIMARY, a));
        for (int l = 0; l < c->lines; ++l) {
            (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_MEDIUM, c->size, x, c->y + (float)l * 15.0f, c->line[l],
                                    dw_with_alpha(COL_TEXT_PRIMARY, c->alpha));
        }
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, x, c->y + (float)c->lines * 15.0f + 1.0f,
                                c->sub, dw_with_alpha(COL_TEXT_SECONDARY, c->alpha));
    }
}

static void ui_platters_draw_presets(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    float w = 6.0f;
    float seg[DW_PLAT_PRESETS];
    for (int i = 0; i < DW_PLAT_PRESETS; ++i) {
        seg[i] = ui_segment_width(app, k_plat_preset_labels[i]);
        w += seg[i];
    }
    float centre = in.x + ui_platters_left_w(app) + (in.w - ui_platters_left_w(app) - ui_platters_right_w(app)) * 0.5f;
    p->preset_track = (DwRect){ roundf(centre - w * 0.5f), in.y + in.h - 38.0f, w, 26.0f };
    ui_fill_rounded_rect(app, p->preset_track, 7.0f, dw_rgba_hex(0x1B1B1EF0u));
    ui_stroke_rounded_rect(app, p->preset_track, 7.0f, 1.0f, COL_HAIRLINE_HOVER);
    int active = ui_platters_active_preset(p);
    float x = p->preset_track.x + 3.0f;
    for (int i = 0; i < DW_PLAT_PRESETS; ++i) {
        p->preset_btns[i] = (DwRect){ x, p->preset_track.y + 3.0f, seg[i], 20.0f };
        ui_draw_segment(app, p->preset_btns[i], k_plat_preset_labels[i], NULL, i == active);
        x += seg[i];
    }
    p->show_all_btn = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
    if (p->pinned >= 0) {
        float aw = ui_segment_width(app, "Show All");
        p->show_all_btn = (DwRect){ p->preset_track.x + p->preset_track.w + 8.0f, p->preset_track.y, aw + 6.0f, 26.0f };
        ui_fill_rounded_rect(app, p->show_all_btn, 7.0f, COL_BG_CONTROL);
        ui_stroke_rounded_rect(app, p->show_all_btn, 7.0f, 1.0f, COL_HAIRLINE_HOVER);
        float tw = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, "Show All");
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12,
                                        p->show_all_btn.x + (p->show_all_btn.w - tw) * 0.5f, p->show_all_btn.y,
                                        p->show_all_btn.h, "Show All", COL_TEXT_PRIMARY);
    }
}

/* From straight above, the open middle of the disk names the folder. */
static void ui_platters_draw_hub(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    float a = dw_clampf((p->cam.elevation * 180.0f / DW_PI_F - 78.0f) / 10.0f, 0.0f, 1.0f) *
              dw_clampf(1.0f - p->cam.gap / 0.08f, 0.0f, 1.0f);
    if (a <= 0.01f) {
        return;
    }
    float cx, cy, ex, ey;
    ui_platters_to_screen(app, 0.0f, 0.0f, 0u, &cx, &cy);
    ui_platters_to_screen(app, 0.0f, DW_PLATTER_HUB_R - 0.03f, 0u, &ex, &ey);
    float radius = sqrtf((ex - cx) * (ex - cx) + (ey - cy) * (ey - cy));
    const char *name = (app->zoom_root == 0u) ? ui_root_display_name(app->tree.root_path)
                                              : dw_tree_node_name(&app->tree, app->zoom_root);
    char size[32];
    dw_format_bytes(p->scene.total_bytes, size, sizeof(size));
    DwFitText fit;
    if (ui_fit_text(app, DW_FONT_SANS_SEMIBOLD, DW_FONT_13, DW_FONT_11, name, radius * 1.45f, 2, &fit)) {
        float h = ui_fit_height(app, DW_FONT_SANS_SEMIBOLD, &fit);
        ui_draw_fit(app, DW_FONT_SANS_SEMIBOLD, &fit, cx, cy - 16.0f - h, 1, dw_with_alpha(COL_TEXT_PRIMARY, a));
    }
    float w = dw_font_measure_width(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_14, size);
    if (w < radius * 1.7f) {
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_14, cx - w * 0.5f, cy + 15.0f, size,
                                dw_with_alpha(COL_TEXT_PRIMARY, a));
    }
}

/* Name, size and age of the block under the pointer. */
static void ui_platters_draw_readout(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    if (p->pressed || p->tween < 1.0f || app->popover.open || app->ctx_menu.open || app->modal.kind != DW_MODAL_NONE) {
        return;
    }
    uint32_t platter = 0u;
    uint32_t t = ui_platters_hot_tile(app, app->mouse_x, app->mouse_y, &platter);
    if (t == DW_PLATTER_TILE_NONE || app->hover_node != p->scene.tiles[t].node) {
        return;
    }
    const DwPlatterTile *tile = &p->scene.tiles[t];
    char size[32];
    char sub[96];
    dw_format_bytes(tile->bytes, size, sizeof(size));
    if (tile->is_group) {
        (void)snprintf(sub, sizeof(sub), "%s In Small Files \xC2\xB7 %s", size, dw_platters_period_name(platter));
    } else if (tile->is_part) {
        (void)snprintf(sub, sizeof(sub), "%s \xC2\xB7 %s", size, dw_platters_period_name(platter));
    } else {
        char age[24];
        dw_format_age(ui_node_age(&app->tree, tile->node), age, sizeof(age));
        (void)snprintf(sub, sizeof(sub), "%s \xC2\xB7 Changed %s Ago", size, age);
    }
    DwFitText fit;
    if (!ui_fit_text(app, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, DW_FONT_11, dw_tree_node_name(&app->tree, tile->node),
                     300.0f, DW_FIT_LINES, &fit)) {
        return;
    }
    float name_h = ui_fit_height(app, DW_FONT_SANS_SEMIBOLD, &fit);
    float w = fmaxf(fit.w, dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, sub)) + 20.0f;
    float h = name_h + 15.0f + 14.0f;
    DwRect in = app->reg.treemap_inner;
    float x = app->mouse_x + 16.0f;
    float y = app->mouse_y + 18.0f;
    /* Stay left of the callout names */
    float limit = in.x + in.w - ((p->callout_n > 0) ? p->callout_w + 30.0f : 6.0f);
    if (x + w > limit) {
        x = app->mouse_x - w - 12.0f;
    }
    if (y + h > in.y + in.h - 6.0f) {
        y = app->mouse_y - h - 12.0f;
    }
    DwRect box = { fmaxf(roundf(x), in.x + 6.0f), roundf(y), ceilf(w), ceilf(h) };
    ui_fill_rounded_rect(app, box, 7.0f, dw_rgba_hex(0x232327F5u));
    ui_stroke_rounded_rect(app, box, 7.0f, 1.0f, COL_HAIRLINE_HOVER);
    ui_draw_fit(app, DW_FONT_SANS_SEMIBOLD, &fit, box.x + 10.0f, box.y + 6.0f, 0, COL_TEXT_PRIMARY);
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, box.x + 10.0f, box.y + 8.0f + name_h, sub,
                            COL_TEXT_SECONDARY);
}

static void ui_render_platters(DwUiApp *app) {
    DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    ui_fill_rect(app, app->reg.treemap_well, COL_BG_CANVAS);
    ui_sync_view_invalidation(app);
    if (!app->tree_initialized || app->tree.count == 0u || app->zoom_root >= app->tree.count ||
        dw_tree_subtree_alloc(&app->tree, app->zoom_root) == 0u) {
        ui_render_empty_canvas(app);
        return;
    }
    ui_platters_layout(app);
    if (!p->valid) {
        return;
    }
    double before = p->last_time;
    ui_platters_track_focus(app);
    ui_platters_step(app);
    bool was_moving = p->busy;
    ui_platters_trace(app);
    if (p->tex == NULL || p->drawn_w == 0u) {
        return;
    }
    ui_set_clip(app, in);
    /* Half a pixel less, so filtering never reaches stale pixels beside a small frame */
    SDL_FRect src = { 0.0f, 0.0f, (float)p->drawn_w - 0.5f, (float)p->drawn_h - 0.5f };
    if (p->drawn_w == (uint32_t)p->tex_w) {
        src.w = (float)p->drawn_w;
        src.h = (float)p->drawn_h;
    }
    SDL_FRect dst = { roundf(in.x * app->scale), roundf(in.y * app->scale), roundf(in.w * app->scale),
                      roundf(in.h * app->scale) };
    (void)SDL_RenderTexture(app->renderer, p->tex, &src, &dst);

    ui_platters_draw_hover(app);
    /* Look for better anchor points once, right after the stack stops moving */
    ui_platters_anchor_callouts(app, !was_moving && p->scene.samples == 1u);
    ui_platters_draw_callouts(app, dw_clampf((float)(p->last_time - before), 0.0f, 0.05f));
    ui_platters_draw_periods(app);
    ui_platters_draw_hub(app);
    ui_platters_draw_presets(app);
    ui_platters_draw_readout(app);
    ui_clear_clip(app);
    if (p->scene.samples < DW_PLAT_STILL_SAMPLES) {
        p->busy = true;
    }
}

/* True while the canvas still has frames to draw, so the event loop should not sleep. */
static bool ui_platters_animating(const DwUiApp *app) {
    return app->active_view == DW_VIEW_PLATTERS && app->tree_initialized && !app->scanning &&
           !app->reg.show_inspector && app->plat.busy;
}

/* ============================================================================
 * 13. Folder Tree (Left Pane)
 * ============================================================================ */

/* Row actions replace the % and Modified columns while a row is hovered or selected. */
typedef struct DwListRowButtons {
    DwRect reveal;
    DwRect trash;
    DwRect del;
} DwListRowButtons;

static DwListRowButtons ui_list_row_buttons(DwRect row) {
    DwListRowButtons b;
    float bh = DW_LIST_ROW_H - 6.0f;
    float by = row.y + (row.h - bh) * 0.5f;
    b.del = (DwRect){ row.x + row.w - 56.0f, by, 44.0f, bh };
    b.trash = (DwRect){ b.del.x - 40.0f, by, 38.0f, bh };
    b.reveal = (DwRect){ b.trash.x - 44.0f, by, 42.0f, bh };
    return b;
}

static DwRect ui_tree_row_rect(const DwUiApp *app, int idx) {
    DwRect body = app->reg.list_body_rect;
    const DwListRow *lr = &app->list_rows[idx];
    return (DwRect){ body.x, body.y + lr->y - app->list_scroll_y, body.w, lr->h };
}

/* Clickable area of the expand/collapse triangle. */
static DwRect ui_tree_chevron_rect(const DwUiApp *app, const DwListRow *lr, DwRect row) {
    return (DwRect){ row.x + ui_tree_indent(app, lr) - 2.0f, row.y, 18.0f, row.h };
}

/*
 * Tree lines: one vertical line under each open folder and a short branch to every
 * item in it. The last item ends its line with a rounded corner.
 */
static void ui_draw_tree_lines(DwUiApp *app, const DwListRow *lr, DwRect row, bool strong) {
    const SDL_FColor col = COL_TREE_LINE;
    const float step = app->tree_step;
    const uint32_t level = ui_tree_level(lr);
    const float x0 = row.x + 14.5f;
    const float mid = floorf(row.y + row.h * 0.5f);
    const float bottom = row.y + row.h;
    for (uint32_t l = 0u; l + 1u < level; ++l) {
        if ((lr->guides >> l & 1u) != 0u) {
            ui_fill_rect(app, (DwRect){ x0 + (float)l * step, row.y, 1.0f, row.h }, col);
        }
    }
    if (level > 0u) {
        const SDL_FColor own = strong ? COL_TEXT_MUTED : col;
        const float x = x0 + (float)(level - 1u) * step;
        const float end = row.x + ui_tree_indent(app, lr) + (lr->has_children ? 2.0f : DW_TREE_NAME_X - 4.0f);
        /* Rows past the deepest indent share one line, which then never ends in a corner */
        if (lr->last_child && lr->depth <= DW_TREE_MAX_INDENT) {
            const float r = 4.0f;
            ui_fill_rect(app, (DwRect){ x, row.y, 1.0f, mid + 1.0f - r - row.y }, col);
            ui_fill_annular_wedge(app, x + r, mid + 1.0f - r, r - 1.0f, r, DW_PI_F * 0.5f, DW_PI_F, own);
            ui_fill_rect(app, (DwRect){ x + r, mid, end - x - r, 1.0f }, own);
        } else {
            ui_fill_rect(app, (DwRect){ x, row.y, 1.0f, row.h }, col);
            ui_fill_rect(app, (DwRect){ x + 1.0f, mid, end - x - 1.0f, 1.0f }, own);
        }
    }
    if (lr->expanded && level < DW_TREE_MAX_INDENT) {
        ui_fill_rect(app, (DwRect){ x0 + (float)level * step, mid + 8.0f, 1.0f, bottom - mid - 8.0f }, col);
    }
}

typedef enum DwChevron {
    DW_CHEVRON_RIGHT = 0,
    DW_CHEVRON_DOWN  = 1,
    DW_CHEVRON_UP    = 2
} DwChevron;

/* Drawn as geometry because the UI font may not contain the triangle glyphs. */
static void ui_draw_chevron(DwUiApp *app, float cx, float cy, DwChevron dir, SDL_FColor col) {
    static const float k_pts[3][3][2] = {
        { { -2.0f, -4.0f }, { -2.0f, 4.0f }, { 3.5f, 0.0f } },
        { { -4.0f, -2.0f }, { 4.0f, -2.0f }, { 0.0f, 3.5f } },
        { { -4.0f, 2.0f }, { 4.0f, 2.0f }, { 0.0f, -3.5f } }
    };
    SDL_Vertex v[3];
    for (int i = 0; i < 3; ++i) {
        v[i].position.x = (cx + k_pts[dir][i][0]) * app->scale;
        v[i].position.y = (cy + k_pts[dir][i][1]) * app->scale;
        v[i].color = col;
        v[i].tex_coord.x = 0.0f;
        v[i].tex_coord.y = 0.0f;
    }
    (void)SDL_RenderGeometry(app->renderer, NULL, v, 3, NULL, 0);
}

/* Small padlock, 8px wide, marking folders that cannot be removed. */
static void ui_draw_lock(DwUiApp *app, float x, float cy, SDL_FColor col) {
    ui_stroke_rounded_rect(app, (DwRect){ x + 1.5f, cy - 5.0f, 5.0f, 7.0f }, 2.5f, 1.0f, col);
    ui_fill_rounded_rect(app, (DwRect){ x, cy - 1.0f, 8.0f, 6.0f }, 1.5f, col);
}

/* Row for nid, or for the nearest visible folder that contains it. -1 when out of view. */
static int ui_tree_find_visible_ancestor(const DwUiApp *app, DwNodeId nid) {
    uint32_t guard = 0u;
    while (nid != DW_NODE_NONE && nid < app->tree.count && nid != app->zoom_root && guard < 512u) {
        int idx = ui_tree_find_row(app, nid);
        if (idx >= 0) {
            return idx;
        }
        nid = dw_tree_parent(&app->tree, nid);
        guard++;
    }
    return -1;
}

static void ui_render_tree_header(DwUiApp *app, const DwTreeColumns *c) {
    DwUiRegions *r = &app->reg;
    DwRect hdr = r->list_hdr_rect;
    ui_fill_rect(app, hdr, COL_BG_PANEL);
    ui_fill_rect(app, (DwRect){ hdr.x, hdr.y + hdr.h - 1.0f, hdr.w, 1.0f }, COL_HAIRLINE_REST);

    static const char *const k_labels[4] = { "Name", "Size", "%", "Modified" };
    const float edges[4] = { hdr.x + 8.0f + DW_TREE_NAME_X, c->size_right, c->pct_right, c->mod_right };
    r->list_col_hdrs[0] = (DwRect){ hdr.x, hdr.y, c->name_right - hdr.x, hdr.h };
    r->list_col_hdrs[1] = (DwRect){ c->name_right, hdr.y, c->size_right + 6.0f - c->name_right, hdr.h };
    r->list_col_hdrs[2] = (DwRect){ c->size_right + 6.0f, hdr.y, c->pct_right - c->size_right, hdr.h };
    r->list_col_hdrs[3] = (DwRect){ c->pct_right + 6.0f, hdr.y,
                                    hdr.x + hdr.w - c->pct_right - 6.0f, hdr.h };
    for (int i = 0; i < 4; ++i) {
        bool active = (app->list_sort_col == i);
        bool hov = ui_hovered(app, r->list_col_hdrs[i]);
        DwFontStyle st = active ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_MEDIUM;
        float lw = dw_font_measure_width(app->fonts, st, DW_FONT_11, k_labels[i]);
        float lx = (i == 0) ? edges[i] : (edges[i] - lw);
        (void)dw_font_draw_text_vcenter(app->fonts, st, DW_FONT_11, lx, hdr.y, hdr.h, k_labels[i],
                                        (active || hov) ? COL_TEXT_PRIMARY : COL_TEXT_MUTED);
        if (active) {
            ui_draw_chevron(app, (i == 0) ? (lx + lw + 9.0f) : (lx - 9.0f), hdr.y + hdr.h * 0.5f,
                            app->list_sort_asc ? DW_CHEVRON_UP : DW_CHEVRON_DOWN, COL_TEXT_SECONDARY);
        }
    }
}

static void ui_render_tree_row(DwUiApp *app, int idx, const DwTreeColumns *c, bool linked,
                               uint64_t folder_bytes, uint64_t max_bytes) {
    DwListRow *lr = &app->list_rows[idx];
    DwRect row = ui_tree_row_rect(app, idx);
    float mid = row.y + row.h * 0.5f;
    bool hov = (idx == app->hover_list_row);
    bool sel = (app->selected_node != DW_NODE_NONE && lr->node_id == app->selected_node);

    if (sel) {
        ui_fill_rect(app, row, COL_BG_CARD_SELECTED);
    } else if (hov || linked) {
        ui_fill_rect(app, row, COL_BG_CARD_HOVER);
    }

    float ix = row.x + ui_tree_indent(app, lr);
    ui_draw_tree_lines(app, lr, row, hov || sel || linked);
    if (lr->has_children) {
        bool chev_hov = ui_hovered(app, ui_tree_chevron_rect(app, lr, row));
        ui_draw_chevron(app, ix + 7.0f, mid, lr->expanded ? DW_CHEVRON_DOWN : DW_CHEVRON_RIGHT,
                        chev_hov ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);
    }

    /* is_protected needs a path build and a stat, so resolve it once per row */
    if (!lr->protect_known) {
        lr->is_protected = ui_node_is_protected(app, lr->node_id);
        lr->protect_known = true;
    }
    float name_x = ix + DW_TREE_NAME_X;
    const bool imported = app->tree.is_imported;
    const bool locked = lr->is_protected && !imported;
    float name_right = c->name_right - (locked ? 14.0f : 0.0f);
    DwFontStyle st = lr->is_dir ? DW_FONT_SANS_MEDIUM : DW_FONT_SANS_REGULAR;
    SDL_FColor name_col = lr->dimmed ? COL_TEXT_MUTED : COL_TEXT_PRIMARY;
    bool show_bar = (c->bar_w > 0.0f && lr->bytes > 0u);
    float nw = dw_font_measure_width(app->fonts, st, DW_FONT_12, lr->name);
    if (name_x + nw <= name_right) {
        (void)dw_font_draw_text_vcenter(app->fonts, st, DW_FONT_12, name_x, row.y, row.h, lr->name, name_col);
        if (lr->is_dir && lr->file_count > 0u) {
            char count[24];
            dw_format_compact_count((uint64_t)lr->file_count, count, sizeof(count));
            float cw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, count);
            if (name_x + nw + 8.0f + cw <= name_right) {
                (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                                name_x + nw + 8.0f, row.y, row.h, count, COL_TEXT_MUTED);
            }
        }
    } else {
        DwFitText fit;
        show_bar = !ui_fit_row_name(app, c, lr, name_x, &fit) && show_bar;
        ui_draw_fit_vcenter(app, st, &fit, name_x, row.y, row.h, name_col);
    }

    if (locked) {
        ui_draw_lock(app, (name_x + nw <= name_right || show_bar) ? name_right + 4.0f : c->long_right - 10.0f, mid,
                     COL_TEXT_MUTED);
    }

    if (show_bar) {
        float fill = (float)((double)lr->bytes / (double)max_bytes) * c->bar_w;
        ui_fill_rounded_rect(app, (DwRect){ c->bar_x, mid - 2.0f, c->bar_w, 4.0f }, 2.0f,
                             dw_rgba_hex(0xFFFFFF0Au));
        ui_fill_rounded_rect(app, (DwRect){ c->bar_x, mid - 2.0f, dw_clampf(fill, 2.0f, c->bar_w), 4.0f },
                             2.0f, COL_BAR_FILL);
    }

    char text[32];
    dw_format_bytes(lr->bytes, text, sizeof(text));
    float tw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_12, text);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_12,
                                    c->size_right - tw, row.y, row.h, text, COL_TEXT_PRIMARY);

    /* An import has no row actions, so its columns stay in place */
    if ((hov || sel) && !imported) {
        DwListRowButtons b = ui_list_row_buttons(row);
        ui_draw_soft_btn(app, b.reveal, "Reveal", COL_BG_CONTROL, COL_BG_CONTROL_HOVER, COL_TEXT_PRIMARY,
                         DW_FONT_SANS_MEDIUM, 4.0f);
        const char *note = ui_removal_note(app, lr->is_protected);
        if (note != NULL) {
            ui_draw_removal_note(app, note, b.del.x + b.del.w, row.y, row.h);
        } else {
            ui_draw_soft_btn(app, b.trash, "Trash", COL_BG_CONTROL, COL_BG_CONTROL_HOVER, COL_TEXT_PRIMARY,
                             DW_FONT_SANS_MEDIUM, 4.0f);
            ui_draw_soft_btn(app, b.del, "Delete", COL_BG_CONTROL, COL_DELETE_BG_HOVER, COL_DELETE_FG,
                             DW_FONT_SANS_MEDIUM, 4.0f);
        }
        return;
    }

    if (folder_bytes > 0u) {
        double pct = 100.0 * (double)lr->bytes / (double)folder_bytes;
        if (pct >= 0.1 || lr->bytes == 0u) {
            (void)snprintf(text, sizeof(text), "%.1f%%", pct);
        } else {
            dw_copy_str(text, sizeof(text), "<0.1%");
        }
        tw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, text);
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                        c->pct_right - tw, row.y, row.h, text, COL_TEXT_SECONDARY);
    }
    dw_format_age(lr->age_sec, text, sizeof(text));
    tw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, text);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                    c->mod_right - tw, row.y, row.h, text, COL_TEXT_MUTED);
}

static void ui_render_folder_tree(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    ui_fill_rect(app, r->tree_pane, COL_BG_PANEL);
    ui_fill_rect(app, (DwRect){ r->tree_pane.x + r->tree_pane.w, r->tree_pane.y, 1.0f, r->tree_pane.h },
                 COL_BORDER_GROOVE);

    ui_sync_view_invalidation(app);
    if (app->list_dirty) {
        ui_rebuild_list_rows(app);
        app->list_dirty = false;
    }
    ui_update_list_scroll_range(app);

    DwTreeColumns cols = ui_tree_columns(app);
    ui_render_tree_header(app, &cols);

    ui_set_clip(app, r->list_body_rect);

    if (app->list_row_count == 0u) {
        const char *msg = "This Folder Is Empty";
        if (app->current_root_path[0] == '\0') {
            msg = "No Folder Scanned";
        } else if (app->search_query[0] != '\0') {
            msg = "No Matches In This Folder";
        }
        float mw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12, msg);
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12,
                                        r->list_body_rect.x + (r->list_body_rect.w - mw) * 0.5f,
                                        r->list_body_rect.y + 64.0f, 24.0f, msg, COL_TEXT_MUTED);
        r->list_sb_thumb = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
        ui_clear_clip(app);
        return;
    }

    uint64_t folder_bytes = (app->zoom_root < app->tree.count)
        ? dw_tree_subtree_alloc(&app->tree, app->zoom_root) : 0u;
    uint64_t max_bytes = 1u;
    for (uint32_t m = 0u; m < app->list_row_count; ++m) {
        if (app->list_rows[m].bytes > max_bytes) {
            max_bytes = app->list_rows[m].bytes;
        }
    }

    /* Hovering a block or an inspector row lights up the matching tree row */
    int linked = (app->hover_list_row < 0) ? ui_tree_find_visible_ancestor(app, app->hover_node) : -1;

    int first = ui_list_row_at(app, app->list_scroll_y);
    int last = ui_list_row_at(app, app->list_scroll_y + r->list_body_rect.h) + 1;
    for (int i = first; i < last; ++i) {
        ui_render_tree_row(app, i, &cols, i == linked, folder_bytes, max_bytes);
    }

    if (app->list_max_scroll_y > 0.5f) {
        float total_h = r->list_body_rect.h + app->list_max_scroll_y;
        float thumb_h = dw_clampf((r->list_body_rect.h / total_h) * r->list_sb_track.h,
                                  24.0f, r->list_sb_track.h);
        float frac = app->list_scroll_y / app->list_max_scroll_y;
        float thumb_y = r->list_sb_track.y + frac * (r->list_sb_track.h - thumb_h);
        r->list_sb_thumb = (DwRect){ r->list_sb_track.x, thumb_y, r->list_sb_track.w, thumb_h };
        bool sb_hov = app->dragging_list_sb ||
                      dw_rect_contains(r->list_sb_thumb, app->mouse_x, app->mouse_y);
        ui_fill_rounded_rect(app, r->list_sb_thumb, 2.0f, sb_hov ? COL_ACCENT_FOCUS : COL_SCROLL_THUMB);
    } else {
        r->list_sb_thumb = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
    }

    ui_clear_clip(app);
}

/* Location icons, 20 points square, drawn with thin neutral lines. */
static void ui_draw_pick_icon(DwUiApp *app, int row, float x, float y, SDL_FColor col) {
    const float w = 1.4f;
    if (row == DW_PICK_HOME) {
        ui_draw_stroke(app, x + 1.5f, y + 10.0f, x + 10.0f, y + 2.5f, w, col);
        ui_draw_stroke(app, x + 10.0f, y + 2.5f, x + 18.5f, y + 10.0f, w, col);
        ui_draw_stroke(app, x + 4.0f, y + 8.4f, x + 4.0f, y + 17.5f, w, col);
        ui_draw_stroke(app, x + 16.0f, y + 8.4f, x + 16.0f, y + 17.5f, w, col);
        ui_draw_stroke(app, x + 3.3f, y + 17.5f, x + 16.7f, y + 17.5f, w, col);
        ui_draw_stroke(app, x + 8.0f, y + 17.5f, x + 8.0f, y + 12.0f, w, col);
        ui_draw_stroke(app, x + 7.3f, y + 12.0f, x + 12.7f, y + 12.0f, w, col);
        ui_draw_stroke(app, x + 12.0f, y + 12.0f, x + 12.0f, y + 17.5f, w, col);
    } else if (row == DW_PICK_DISK) {
        ui_stroke_rounded_rect(app, (DwRect){ x + 1.0f, y + 4.0f, 18.0f, 12.5f }, 3.0f, w, col);
        ui_draw_stroke(app, x + 1.7f, y + 11.6f, x + 18.3f, y + 11.6f, w, col);
        ui_fill_circle(app, x + 15.4f, y + 14.1f, 0.9f, col);
    } else {
        ui_stroke_rounded_rect(app, (DwRect){ x + 1.5f, y + 5.5f, 17.0f, 11.5f }, 2.2f, w, col);
        ui_draw_stroke(app, x + 2.2f, y + 6.2f, x + 2.2f, y + 3.6f, w, col);
        ui_draw_stroke(app, x + 1.5f, y + 3.6f, x + 7.6f, y + 3.6f, w, col);
        ui_draw_stroke(app, x + 7.4f, y + 3.6f, x + 9.6f, y + 6.0f, w, col);
    }
}

/* Launch screen: three locations, the disk they live on, and one button. */
static void ui_render_picker(DwUiApp *app) {
    DwPicker *k = &app->picker;
    DwRect well = app->reg.treemap_well;
    ui_fill_rect(app, well, COL_BG_CANVAS);

    double now = dw_platform_monotonic_seconds();
    if (k->disk_read_at <= 0.0 || now - k->disk_read_at > 2.0) {
        uint64_t unused;
        if (!ui_volume_space("/", &k->disk_total, &unused, &k->disk_free)) {
            k->disk_total = 0u;
        }
        k->disk_read_at = now;
    }

    const float pad = 24.0f;
    const float gap = 6.0f;
    const float disk_h = (k->disk_total > 0u) ? 52.0f : 6.0f;
    const float fixed = 62.0f + 2.0f * gap + disk_h + 34.0f + pad + 14.0f;
    const float row_h = floorf(dw_clampf((well.h - 24.0f - fixed) / 3.0f, 44.0f, 58.0f));
    const float w = dw_clampf(well.w - 48.0f, 360.0f, 540.0f);
    const float h = fixed + 3.0f * row_h;
    DwRect card = { floorf(well.x + (well.w - w) * 0.5f), floorf(well.y + fmaxf((well.h - h) * 0.46f, 8.0f)), w, h };
    ui_fill_rounded_rect(app, card, 12.0f, COL_BG_PANEL);
    ui_stroke_rounded_rect(app, card, 12.0f, 1.0f, COL_HAIRLINE_HOVER);

    const float x = card.x + pad;
    const float cw = w - 2.0f * pad;
    float y = card.y + 22.0f;
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_16, x, y, "Choose What To Scan", COL_TEXT_PRIMARY);
    y = card.y + 62.0f;

    const char *const titles[DW_PICK_COUNT] = { "Home", ui_root_display_name("/"), "Choose Folder..." };
    const char *const notes[DW_PICK_COUNT] = {
        app->home_path, "/", ""
    };
    for (int i = 0; i < DW_PICK_COUNT; ++i) {
        DwRect row = { x, y, cw, row_h };
        k->rows[i] = row;
        bool sel = (i == k->sel);
        ui_fill_rounded_rect(app, row, 8.0f,
                             sel ? COL_BG_CARD_SELECTED : (ui_hovered(app, row) ? COL_BG_CARD_HOVER : COL_BG_CARD));
        if (sel) {
            ui_stroke_rounded_rect(app, row, 8.0f, 1.25f, dw_with_alpha(COL_ACCENT_FOCUS, 0.75f));
        }
        ui_draw_pick_icon(app, i, row.x + 16.0f, row.y + (row_h - 20.0f) * 0.5f, sel ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);

        /* Key hint, then the newest saved scan of this location */
        const char key[2] = { (char)('1' + i), '\0' };
        DwRect cap = { row.x + cw - 32.0f, row.y + (row_h - 18.0f) * 0.5f, 18.0f, 18.0f };
        ui_fill_rounded_rect(app, cap, 4.0f, sel ? COL_BG_CONTROL_HOVER : COL_BG_CONTROL);
        float kw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, key);
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, cap.x + (cap.w - kw) * 0.5f, cap.y,
                                        cap.h, key, COL_TEXT_SECONDARY);
        float right = cap.x - 14.0f;
        const float line1 = row.y + row_h * 0.5f - 18.0f;
        const float line2 = row.y + row_h * 0.5f + 1.0f;
        if (k->size[i][0] != '\0') {
            float sw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_12, k->size[i]);
            float aw = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, k->scanned[i]);
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_12, right - sw, line1, 17.0f,
                                            k->size[i], COL_TEXT_PRIMARY);
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, right - aw, line2, 17.0f,
                                            k->scanned[i], COL_TEXT_MUTED);
            right -= fmaxf(sw, aw) + 16.0f;
        }
        const float tx = row.x + 50.0f;
        if (notes[i][0] == '\0') {
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_13, tx, row.y, row_h, titles[i],
                                            COL_TEXT_PRIMARY);
            y += row_h + gap;
            continue;
        }
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_13, tx, line1, 17.0f, titles[i],
                                        COL_TEXT_PRIMARY);
        DwFitText note;
        if (ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_9, notes[i], right - tx, 1, &note) ||
            ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_9, DW_FONT_9, notes[i], right - tx, 2, &note)) {
            ui_draw_fit_vcenter(app, DW_FONT_SANS_REGULAR, &note, tx, line2, 17.0f, COL_TEXT_SECONDARY);
        }
        y += row_h + gap;
    }
    y += 12.0f;

    if (k->disk_total > 0u) {
        char total[32], avail[32], text[80];
        dw_format_bytes(k->disk_total, total, sizeof(total));
        dw_format_bytes(k->disk_free, avail, sizeof(avail));
        (void)snprintf(text, sizeof(text), "%s Free Of %s", avail, total);
        (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, x, y, ui_root_display_name("/"),
                                COL_TEXT_SECONDARY);
        float tw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, text);
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, x + cw - tw, y, text, COL_TEXT_SECONDARY);
        DwRect track = { x, y + 20.0f, cw, 6.0f };
        double used = (double)(k->disk_total - ((k->disk_free < k->disk_total) ? k->disk_free : k->disk_total));
        ui_fill_rounded_rect(app, track, 3.0f, COL_BG_CONTROL);
        ui_fill_rounded_rect(app, (DwRect){ track.x, track.y, fmaxf(cw * (float)(used / (double)k->disk_total), 6.0f), 6.0f },
                             3.0f, COL_TEXT_MUTED);
    }

    const char *label = (k->sel == DW_PICK_FOLDER) ? "Choose Folder..." : "Start Scan";
    k->start_btn = (DwRect){ x + cw - 136.0f, card.y + h - pad - 34.0f + 4.0f, 136.0f, 32.0f };
    ui_fill_rounded_rect(app, k->start_btn, 7.0f,
                         ui_hovered(app, k->start_btn) ? dw_rgba_hex(0xFFFFFFFFu) : dw_rgba_hex(0xE2E2E6FFu));
    float lw = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, label);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, k->start_btn.x + (136.0f - lw) * 0.5f,
                                    k->start_btn.y, k->start_btn.h, label, COL_TEXT_TILE_DARK);
}

static void ui_picker_start(DwUiApp *app) {
    if (app->picker.sel == DW_PICK_FOLDER) {
        ui_trigger_open_folder(app); /* The scan starts once a folder is chosen */
    } else if (app->picker.sel == DW_PICK_DISK) {
        ui_start_scan(app, "/");
    } else {
        ui_start_scan(app, app->home_path);
    }
}

static void ui_picker_click(DwUiApp *app, float mx, float my, int clicks) {
    DwPicker *k = &app->picker;
    if (dw_rect_contains(k->start_btn, mx, my)) {
        ui_picker_start(app);
        return;
    }
    for (int i = 0; i < DW_PICK_COUNT; ++i) {
        if (dw_rect_contains(k->rows[i], mx, my)) {
            k->sel = i;
            /* The folder row opens its dialog at once, so its second click has nothing left to do */
            if ((i == DW_PICK_FOLDER) ? (clicks < 2) : (clicks >= 2)) {
                ui_picker_start(app);
            }
            return;
        }
    }
}

static bool ui_picker_key(DwUiApp *app, SDL_Keycode key) {
    DwPicker *k = &app->picker;
    if (key == SDLK_UP || key == SDLK_DOWN) {
        int next = k->sel + ((key == SDLK_DOWN) ? 1 : -1);
        k->sel = (next < 0) ? 0 : ((next >= DW_PICK_COUNT) ? DW_PICK_COUNT - 1 : next);
    } else if (key >= SDLK_1 && key <= SDLK_3) {
        k->sel = (int)(key - SDLK_1);
    } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
        ui_picker_start(app);
    } else {
        return false;
    }
    return true;
}

static void ui_render_canvas(DwUiApp *app) {
    if (app->picker.open) {
        ui_render_picker(app);
    } else if (app->scanning) {
        ui_render_scanning_dashboard(app);
    } else if (app->active_view == DW_VIEW_RINGS) {
        ui_render_rings(app);
    } else if (app->active_view == DW_VIEW_PLATTERS) {
        ui_render_platters(app);
    } else {
        ui_render_cushion(app);
    }
}

/* ============================================================================
 * 14. Cleanup And Worktrees Inspector
 * ============================================================================ */

static void ui_draw_soft_btn(DwUiApp *app,
                             DwRect br,
                             const char *label,
                             SDL_FColor bg,
                             SDL_FColor bg_hover,
                             SDL_FColor fg,
                             DwFontStyle style,
                             float radius) {
    bool blocked_by_pop = app->popover.open &&
                          !dw_rect_contains(app->popover.card_rect,
                                            br.x + br.w * 0.5f, br.y + br.h * 0.5f);
    bool hov = ui_hovered(app, br) && !app->ctx_menu.open && !blocked_by_pop;
    ui_fill_rounded_rect(app, br, radius, hov ? bg_hover : bg);
    float tw = dw_font_measure_width(app->fonts, style, DW_FONT_11, label);
    (void)dw_font_draw_text_vcenter(app->fonts, style, DW_FONT_11,
                                    br.x + (br.w - tw) * 0.5f, br.y, br.h, label, fg);
}

static SDL_FColor ui_tier_dot(DwSafetyTier tier) {
    if (tier == DW_SAFETY_SAFE_REGENERABLE) {
        return COL_L1_SAFE_DATA;
    }
    if (tier == DW_SAFETY_CAUTION_REDOWNLOAD) {
        return COL_L1_CAUTION_DATA;
    }
    return (tier == DW_SAFETY_REVIEW_STATE) ? COL_L1_REVIEW_DATA : COL_L1_PROT_DATA;
}

/* Everything one inspector row shows. A group row has node_id == DW_NODE_NONE. */
typedef struct DwInspRow {
    DwNodeId node_id;
    uint64_t bytes;
    SDL_FColor dot;
    SDL_FColor tag_col;
    const char *tag; /* Short status after the title, or NULL */
    bool is_group;
    bool is_child;
    bool expanded;
    bool sub_is_path;
    char title[400];
    char sub[DW_PATH_MAX];
} DwInspRow;

static void ui_insp_fill_culprit(const DwUiApp *app, const DwQuickWinRow *qr, DwInspRow *out) {
    const char *tier = "";
    dw_tier_colors(qr->safety_tier, NULL, NULL, NULL, &tier);
    out->dot = ui_tier_dot(qr->safety_tier);
    out->bytes = qr->total_bytes;
    dw_copy_str(out->title, sizeof(out->title), qr->title);
    if (qr->any_running) {
        out->tag = qr->is_group ? "Some Running" : "Running";
        out->tag_col = COL_L1_CAUTION_FG;
    }
    if (qr->is_group) {
        out->is_group = true;
        out->expanded = (app->expanded_rule_id == qr->rule_id);
        (void)snprintf(out->sub, sizeof(out->sub), "%s \xC2\xB7 %u Folders \xC2\xB7 %s",
                       tier, qr->group_count, qr->reason);
        return;
    }
    const DwCulpritItem *it = &app->culprits.items[qr->culprit_idx];
    out->node_id = it->node_id;
    if (it->is_duplicate_model && out->tag == NULL) {
        out->tag = "Duplicate";
        out->tag_col = COL_TEXT_SECONDARY;
    }
    if (qr->is_child_of_expanded) {
        out->is_child = true;
        out->sub_is_path = true;
        dw_copy_str(out->sub, sizeof(out->sub), it->path);
        return;
    }
    const char *why = (it->reason[0] != '\0') ? it->reason : dw_category_name(it->category);
    if (it->private_size < it->alloc_size) {
        /* Clones and snapshots share blocks, so deleting frees less than the size shown */
        char frees[32];
        dw_format_bytes(it->private_size, frees, sizeof(frees));
        (void)snprintf(out->sub, sizeof(out->sub), "%s \xC2\xB7 Est. %s Freed, Rest Is Shared \xC2\xB7 %s", tier, frees,
                       why);
    } else {
        (void)snprintf(out->sub, sizeof(out->sub), "%s \xC2\xB7 %s", tier, why);
    }
}

static void ui_insp_fill_recent(const DwRecentItem *ri, DwInspRow *out) {
    char age[24];
    dw_format_age(ri->age_sec, age, sizeof(age));
    out->node_id = ri->node_id;
    out->bytes = ri->bytes;
    out->dot = ui_tier_dot(ri->safety_tier);
    dw_copy_str(out->title, sizeof(out->title), ri->name);
    if (ri->growth_delta > 0) {
        char delta[32];
        dw_format_delta_bytes(ri->growth_delta, delta, sizeof(delta));
        (void)snprintf(out->sub, sizeof(out->sub), "Modified %s \xC2\xB7 %s \xC2\xB7 %s", age, delta, ri->rel_path);
    } else {
        (void)snprintf(out->sub, sizeof(out->sub), "Modified %s \xC2\xB7 %s", age, ri->rel_path);
    }
}

static void ui_insp_fill_worktree(const DwWorktreeItem *wt, DwInspRow *out) {
    const char *status = "";
    dw_wt_status_colors(wt->status, &out->dot, NULL, NULL, &status);
    if (wt->status == DW_WT_SAFE_REMOVE) {
        out->dot = COL_L1_SAFE_DATA;
    } else if (wt->status == DW_WT_NEEDS_DECISION) {
        out->dot = COL_L1_REVIEW_DATA;
    } else {
        out->dot = COL_L1_PROT_DATA;
    }
    out->node_id = wt->node_id;
    out->bytes = wt->total_bytes;

    const char *repo = dw_path_basename(wt->repo_root);
    /* Several worktrees of one repo can sit on a detached HEAD, so name those by commit */
    char branch[sizeof(wt->branch) + 16u];
    if (wt->branch[0] != '\0' && strcmp(wt->branch, "(detached)") != 0) {
        dw_copy_str(branch, sizeof(branch), wt->branch);
    } else if (wt->head_sha[0] != '\0') {
        (void)snprintf(branch, sizeof(branch), "Detached At %.7s", wt->head_sha);
    } else {
        dw_copy_str(branch, sizeof(branch), "Detached");
    }
    if (repo[0] != '\0') {
        (void)snprintf(out->title, sizeof(out->title), "%.120s / %s", repo, branch);
    } else {
        dw_copy_str(out->title, sizeof(out->title), branch);
    }

    out->tag_col = COL_TEXT_SECONDARY;
    if (wt->has_ignored_secrets) {
        out->tag = "Ignored Secrets";
        out->tag_col = COL_L1_CAUTION_FG;
    } else if (wt->is_dirty) {
        out->tag = "Dirty";
        out->tag_col = COL_L1_REVIEW_FG;
    } else if (wt->is_locked) {
        out->tag = "Locked";
    } else if (wt->is_orphaned) {
        out->tag = "Orphaned";
        out->tag_col = COL_L1_REVIEW_FG;
    } else if (wt->is_merged) {
        out->tag = "Merged";
    }

    const char *why = (wt->reason[0] != '\0') ? wt->reason : wt->worktree_path;
    const char *origin = (wt->agent_origin[0] != '\0') ? wt->agent_origin : "Git";
    /* Last two folders of the worktree path tell apart checkouts of the same repo */
    const char *folder = dw_path_basename(wt->worktree_path);
    if (folder > wt->worktree_path + 1) {
        const char *q = folder - 1;
        while (q > wt->worktree_path && q[-1] != '/') {
            --q;
        }
        folder = q;
    }
    if (wt->build_artifacts_bytes > 0u) {
        char art[32];
        dw_format_bytes(wt->build_artifacts_bytes, art, sizeof(art));
        (void)snprintf(out->sub, sizeof(out->sub),
                       "%s \xC2\xB7 %s \xC2\xB7 %s \xC2\xB7 %s Build Artifacts \xC2\xB7 %s",
                       status, origin, folder, art, why);
    } else {
        (void)snprintf(out->sub, sizeof(out->sub), "%s \xC2\xB7 %s \xC2\xB7 %s \xC2\xB7 %s",
                       status, origin, folder, why);
    }
}

static bool ui_insp_row(const DwUiApp *app, int vi, DwInspRow *out) {
    memset(out, 0, sizeof(*out));
    out->node_id = DW_NODE_NONE;
    if (vi < 0 || (uint32_t)vi >= ui_inspector_row_count(app)) {
        return false;
    }
    if (app->active_tab == DW_TAB_QUICK_WINS) {
        ui_insp_fill_culprit(app, &app->qw_rows[vi], out);
    } else if (app->active_tab == DW_TAB_RECENT) {
        ui_insp_fill_recent(&app->recent_items[vi], out);
    } else {
        ui_insp_fill_worktree(&app->worktrees.items[app->filt_worktrees[vi]], out);
    }
    return true;
}

typedef enum DwInspAction {
    DW_INSP_TOGGLE_GROUP,
    DW_INSP_REVEAL,
    DW_INSP_COPY_CMD,
    DW_INSP_TRASH,
    DW_INSP_DELETE,
    DW_INSP_TRASH_ALL,
    DW_INSP_DELETE_ALL,
    DW_INSP_PRUNE,
    DW_INSP_TRASH_ARTIFACTS,
    DW_INSP_DELETE_ARTIFACTS
} DwInspAction;

typedef struct DwInspButton {
    DwInspAction action;
    const char *label;
    bool danger;
    DwRect rect;
} DwInspButton;

#define DW_INSP_MAX_BUTTONS 4
#define DW_INSP_SIZE_COL_W  84.0f

static DwRect ui_insp_row_rect(const DwUiApp *app, int vi) {
    DwRect list = app->reg.list_rect;
    return (DwRect){ list.x, list.y + (float)vi * DW_INSP_ROW_H - app->scroll_y, list.w, DW_INSP_ROW_H };
}

/*
 * Buttons for one row, laid out leftward from the size column. Drawing and clicking both use
 * this list, so a button that is absent here (a protected path) can be neither seen nor hit.
 */
/* Narrow inspectors put the buttons below the title, so a long name keeps the full width while they show. */
static bool ui_insp_stacked(const DwUiApp *app) {
    return app->reg.list_rect.w < 700.0f;
}

/* out_note is the label drawn in place of missing removal buttons, or NULL. */
static int ui_insp_buttons(const DwUiApp *app, int vi, DwInspButton out[DW_INSP_MAX_BUTTONS], const char **out_note) {
    int n = 0;
    *out_note = NULL;
    if (app->active_tab == DW_TAB_WORKTREES) {
        const DwWorktreeItem *wt = &app->worktrees.items[app->filt_worktrees[vi]];
        *out_note = ui_removal_note(app, false);
        out[n++] = (DwInspButton){ .action = DW_INSP_REVEAL, .label = "Reveal" };
        char cmd[DW_WT_CMD_MAX];
        if (ui_worktree_command(app, wt, cmd)) {
            out[n++] = (DwInspButton){ .action = DW_INSP_COPY_CMD, .label = "Copy Command" };
        }
        if (ui_worktree_allows(app, wt, DW_MODAL_PRUNE_WORKTREE)) {
            out[n++] = (DwInspButton){ .action = DW_INSP_PRUNE, .label = "Prune" };
        } else if (ui_worktree_allows(app, wt, DW_MODAL_TRASH_WT_ARTIFACT)) {
            out[n++] = (DwInspButton){ .action = DW_INSP_TRASH_ARTIFACTS, .label = "Trash Artifacts" };
            out[n++] = (DwInspButton){ .action = DW_INSP_DELETE_ARTIFACTS, .label = "Delete Artifacts", .danger = true };
        }
    } else if (app->active_tab == DW_TAB_QUICK_WINS && app->qw_rows[vi].is_group) {
        bool open = (app->expanded_rule_id == app->qw_rows[vi].rule_id);
        out[n++] = (DwInspButton){ .action = DW_INSP_TOGGLE_GROUP, .label = open ? "Collapse" : "Expand" };
        if (ui_cleanup_state(app) == DW_CLEANUP_READY && app->qw_rows[vi].removable_count > 0u) {
            out[n++] = (DwInspButton){ .action = DW_INSP_TRASH_ALL, .label = "Trash All" };
            out[n++] = (DwInspButton){ .action = DW_INSP_DELETE_ALL, .label = "Delete All", .danger = true };
        }
    } else {
        DwNodeId nid = DW_NODE_NONE;
        if (!app->tree.is_imported) {
            out[n++] = (DwInspButton){ .action = DW_INSP_REVEAL, .label = "Reveal" };
        }
        if (app->active_tab == DW_TAB_RECENT) {
            nid = app->recent_items[vi].node_id;
        } else {
            int ci = (int)app->qw_rows[vi].culprit_idx;
            nid = app->culprits.items[ci].node_id;
            if (ui_clean_command(app, ci) != NULL) {
                out[n++] = (DwInspButton){ .action = DW_INSP_COPY_CMD, .label = "Copy Command" };
            }
        }
        *out_note = ui_removal_note(app, ui_node_is_protected(app, nid));
        if (*out_note == NULL) {
            out[n++] = (DwInspButton){ .action = DW_INSP_TRASH, .label = "Trash" };
            out[n++] = (DwInspButton){ .action = DW_INSP_DELETE, .label = "Delete", .danger = true };
        }
    }

    DwRect row = ui_insp_row_rect(app, vi);
    float x = row.x + row.w - 18.0f - DW_INSP_SIZE_COL_W - 10.0f;
    if (*out_note != NULL) {
        x -= dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, *out_note) + 10.0f;
    }
    for (int i = n - 1; i >= 0; --i) {
        float w = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, out[i].label)) + 16.0f;
        x -= w;
        out[i].rect = (DwRect){ x, row.y + (ui_insp_stacked(app) ? 28.0f : (row.h - 22.0f) * 0.5f), w, 22.0f };
        x -= 6.0f;
    }
    return n;
}

/*
 * Second line of an inspector row. Text too long for the space loses whole parts, never part of a word:
 * outer folders of a path, or the last of the facts separated by dots.
 */
static bool ui_fit_insp_note(DwUiApp *app, const DwInspRow *info, float room, int max_lines, DwFitText *out) {
    static const char k_sep[] = " \xC2\xB7 ";
    char text[DW_PATH_MAX];
    dw_copy_str(text, sizeof(text), info->sub);
    const char *from = text;
    for (;;) {
        if (ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_10, from, room, 1, out) ||
            ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_10, DW_FONT_9, from, room, max_lines, out)) {
            return true;
        }
        if (info->sub_is_path) {
            const char *slash = (from[0] != '\0') ? strchr(from + 1, '/') : NULL;
            if (slash == NULL) {
                return false;
            }
            from = slash + 1;
        } else {
            char *last = NULL;
            for (char *q = strstr(text, k_sep); q != NULL; q = strstr(q + 1, k_sep)) {
                last = q;
            }
            if (last == NULL) {
                return false;
            }
            *last = '\0';
        }
    }
}

static void ui_render_insp_row(DwUiApp *app, int vi) {
    DwInspRow info;
    if (!ui_insp_row(app, vi, &info)) {
        return;
    }
    DwRect row = ui_insp_row_rect(app, vi);
    bool hov = (vi == app->hover_card_vis_idx);
    bool sel = (vi == app->selected_card_vis_idx) ||
               (info.node_id != DW_NODE_NONE && info.node_id == app->selected_node);
    if (sel) {
        ui_fill_rect(app, row, COL_BG_CARD_SELECTED);
    } else if (hov) {
        ui_fill_rect(app, row, COL_BG_CARD_HOVER);
    }
    float x = row.x + 14.0f + (info.is_child ? 18.0f : 0.0f);
    if (app->active_tab == DW_TAB_QUICK_WINS) {
        /* Groups expand, so this list keeps a disclosure column */
        if (info.is_group) {
            ui_draw_chevron(app, x + 4.0f, row.y + 19.0f,
                            info.expanded ? DW_CHEVRON_DOWN : DW_CHEVRON_RIGHT,
                            hov ? COL_TEXT_PRIMARY : COL_TEXT_MUTED);
        }
        x += 14.0f;
    }
    ui_fill_circle(app, x + 4.0f, row.y + 19.0f, 3.5f, info.dot);
    x += 17.0f;
    ui_fill_rect(app, (DwRect){ x, row.y + row.h - 1.0f, row.x + row.w - x, 1.0f }, COL_HAIRLINE_REST);

    char size[32];
    dw_format_bytes(info.bytes, size, sizeof(size));
    float right = row.x + row.w - 18.0f;
    float sw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_13, size);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_13,
                                    right - sw, row.y, row.h, size, COL_TEXT_PRIMARY);
    right -= DW_INSP_SIZE_COL_W + 10.0f;

    /* Group actions are always visible. Single rows show theirs on hover or selection. */
    const bool actions = hov || sel || info.is_group;
    const bool stacked = actions && ui_insp_stacked(app);
    const float title_right = right;
    if (actions) {
        DwInspButton btns[DW_INSP_MAX_BUTTONS];
        const char *note_lbl = NULL;
        int n = ui_insp_buttons(app, vi, btns, &note_lbl);
        if (note_lbl != NULL) {
            ui_draw_removal_note(app, note_lbl, right, stacked ? row.y + 28.0f : row.y, stacked ? 22.0f : row.h);
            right -= dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, note_lbl) + 12.0f;
        }
        for (int i = 0; i < n; ++i) {
            ui_draw_soft_btn(app, btns[i].rect, btns[i].label, COL_BG_CONTROL,
                             btns[i].danger ? COL_DELETE_BG_HOVER : COL_BG_CONTROL_HOVER,
                             btns[i].danger ? COL_DELETE_FG : COL_TEXT_PRIMARY,
                             DW_FONT_SANS_MEDIUM, 5.0f);
        }
        if (n > 0) {
            right = btns[0].rect.x - 12.0f;
        }
    }

    float tag_w = (info.tag != NULL)
        ? dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11, info.tag) + 10.0f
        : 0.0f;
    float room = right - x;
    float title_room = (stacked ? title_right : right) - x - tag_w;
    DwFitText title, note;
    bool has_title = ui_fit_text(app, DW_FONT_SANS_MEDIUM, DW_FONT_13, DW_FONT_11, info.title, title_room, 1, &title) ||
                     ui_fit_text(app, DW_FONT_SANS_MEDIUM, DW_FONT_11, DW_FONT_9, info.title, title_room, 2, &title);
    bool has_note = ui_fit_insp_note(app, &info, room, ((has_title && title.lines > 1) || stacked) ? 2 : 3, &note);
    float title_h = (has_title && title.lines > 1) ? 26.0f : 20.0f;
    float note_h = (has_note && note.lines > 1) ? 12.0f * (float)note.lines : 18.0f;
    float top = row.y + (row.h - title_h - note_h) * 0.5f;
    if (stacked) {
        top = row.y + 27.0f - title_h;
        note_h = 24.0f;
    }
    if (has_title) {
        ui_draw_fit_vcenter(app, DW_FONT_SANS_MEDIUM, &title, x, top, title_h, COL_TEXT_PRIMARY);
    }
    if (info.tag != NULL) {
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_11,
                                        x + (has_title ? title.w + 10.0f : 0.0f), top, title_h, info.tag, info.tag_col);
    }
    if (has_note) {
        ui_draw_fit_vcenter(app, DW_FONT_SANS_REGULAR, &note, x, top + title_h, note_h, COL_TEXT_MUTED);
    }
}

/* One line above the rows: headline number, what it means, and background progress. */
static void ui_render_insp_summary(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    DwRect bar = { r->inspector.x, r->inspector.y, r->inspector.w, DW_PANE_BAR_H };
    ui_fill_rect(app, bar, COL_BG_WINDOW);
    ui_fill_rect(app, (DwRect){ bar.x, bar.y + bar.h - 1.0f, bar.w, 1.0f }, COL_HAIRLINE_REST);

    char head[48], rest[96];
    if (app->active_tab == DW_TAB_QUICK_WINS) {
        dw_format_bytes(app->scope_tier_bytes[DW_SAFETY_SAFE_REGENERABLE], head, sizeof(head));
        /* Only the verified pass calls something safe */
        (void)snprintf(rest, sizeof(rest), "%s In %u %s",
                       (ui_cleanup_state(app) == DW_CLEANUP_READY) ? "Safe To Clean" : "Regenerable",
                       app->scope_safe_count, app->scope_safe_count == 1u ? "Item" : "Items");
    } else if (app->active_tab == DW_TAB_RECENT) {
        dw_format_bytes(app->scope_recent_7d_bytes, head, sizeof(head));
        dw_copy_str(rest, sizeof(rest), "Added In Last 7 Days");
    } else {
        uint32_t safe = 0u;
        for (uint32_t i = 0u; i < app->filt_worktree_count; ++i) {
            if (app->worktrees.items[app->filt_worktrees[i]].status == DW_WT_SAFE_REMOVE) {
                safe++;
            }
        }
        if (app->filt_worktree_count == 0u) {
            dw_copy_str(head, sizeof(head), "Worktrees");
            rest[0] = '\0';
        } else {
            (void)snprintf(head, sizeof(head), "%u", app->filt_worktree_count);
            (void)snprintf(rest, sizeof(rest), "%s, %u Safe To Remove",
                           app->filt_worktree_count == 1u ? "Worktree" : "Worktrees", safe);
        }
    }

    float limit = r->show_scope_bar ? r->scope_btn_folder.x : r->insp_close_btn.x;
    float x = bar.x + 16.0f;
    x += dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_13, x, bar.y, bar.h,
                                   head, COL_TEXT_PRIMARY) + 6.0f;
    x += dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12, x, bar.y, bar.h,
                                   rest, COL_TEXT_SECONDARY) + 14.0f;
    char busy[64];
    if (ui_post_scan_label(app, busy, sizeof(busy)) &&
        x + dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, busy) < limit - 10.0f) {
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, x, bar.y, bar.h,
                                        busy, COL_TEXT_MUTED);
    }

    if (r->show_scope_bar) {
        ui_draw_segment(app, r->scope_btn_folder, "This Folder", NULL, !app->scope_whole_disk);
        ui_draw_segment(app, r->scope_btn_disk, "Whole Scan", NULL, app->scope_whole_disk);
    }
    ui_draw_segment(app, r->insp_close_btn, "Close", NULL, false);
}

static void ui_render_insp_empty(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    const char *msg = "No caches found.";
    if (app->active_tab == DW_TAB_RECENT) {
        msg = "No recent files in this window.";
    } else if (app->active_tab == DW_TAB_WORKTREES) {
        msg = (app->post.running && !app->post.worktrees_applied) ? "Checking worktrees..." : "No worktrees found.";
        if (app->tree.is_imported) {
            msg = "Worktrees need a live scan.";
        }
    }
    bool filtered = app->search_query[0] != '\0' ||
                    (app->active_tab == DW_TAB_QUICK_WINS && app->culprit_filter != DW_CFILT_ALL);
    if (filtered) {
        msg = "No matches.";
    }
    float cx = r->list_rect.x + r->list_rect.w * 0.5f;
    float y = r->list_rect.y + floorf(r->list_rect.h * 0.36f);
    float mw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_14, msg);
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_14, cx - mw * 0.5f, y, msg, COL_TEXT_SECONDARY);
    if (filtered) {
        r->empty_reset_btn = (DwRect){ floorf(cx - 50.0f), y + 32.0f, 100.0f, 26.0f };
        ui_draw_soft_btn(app, r->empty_reset_btn, "Reset Filters", COL_BG_CONTROL, COL_BG_CONTROL_HOVER,
                         COL_TEXT_PRIMARY, DW_FONT_SANS_MEDIUM, 5.0f);
    }
}

static void ui_render_inspector(DwUiApp *app) {
    DwUiRegions *r = &app->reg;
    ui_fill_rect(app, r->inspector, COL_BG_PANEL);
    ui_update_inspector_scroll_range(app);
    ui_render_insp_summary(app);

    if (app->active_tab != DW_TAB_WORKTREES) {
        int active = (app->active_tab == DW_TAB_RECENT) ? DW_INSP_FILTER_RECENT : (int)app->culprit_filter;
        for (int i = 0; i < DW_INSP_FILTERS; ++i) {
            char lbl[48];
            ui_filter_label(app, i, lbl, sizeof(lbl));
            ui_draw_segment(app, r->filter_pills[i], lbl, NULL, i == active);
        }
        ui_fill_rect(app, (DwRect){ r->list_rect.x, r->list_rect.y - 1.0f, r->list_rect.w, 1.0f }, COL_HAIRLINE_REST);
    }

    ui_set_clip(app, r->list_rect);
    r->empty_reset_btn = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
    r->scrollbar_thumb = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
    int count = (int)ui_inspector_row_count(app);
    if (count == 0) {
        ui_render_insp_empty(app);
        ui_clear_clip(app);
        return;
    }
    int first = (int)(app->scroll_y / DW_INSP_ROW_H);
    int last = first + (int)ceilf(r->list_rect.h / DW_INSP_ROW_H) + 1;
    if (last > count) {
        last = count;
    }
    for (int vi = first; vi < last; ++vi) {
        ui_render_insp_row(app, vi);
    }
    if (app->max_scroll_y > 0.5f) {
        DwRect track = r->scrollbar_track;
        float thumb_h = dw_clampf(r->list_rect.h / (r->list_rect.h + app->max_scroll_y) * track.h, 24.0f, track.h);
        float thumb_y = track.y + app->scroll_y / app->max_scroll_y * (track.h - thumb_h);
        r->scrollbar_thumb = (DwRect){ track.x, thumb_y, track.w, thumb_h };
        bool sb_hov = app->dragging_scrollbar || ui_hovered(app, r->scrollbar_thumb);
        ui_fill_rounded_rect(app, r->scrollbar_thumb, 2.0f, sb_hov ? COL_ACCENT_FOCUS : COL_SCROLL_THUMB);
    }
    ui_clear_clip(app);
}

/* ============================================================================
 * 15. Status Bar
 * ============================================================================ */

/* "System Protected" for folders macOS owns, "Protected Folder" for top-level user folders. */
static const char *ui_protected_caption(const char *path) {
    static const char *const k_system[] = {
        "/System", "/usr", "/bin", "/sbin", "/dev", "/etc", "/private", "/Library/Apple"
    };
    for (size_t i = 0u; i < sizeof(k_system) / sizeof(k_system[0]); ++i) {
        if (ui_path_is_within(path, k_system[i])) {
            return "System Protected";
        }
    }
    return "Protected Folder";
}

/* Like ui_removal_note(), with room for a few words more. */
static const char *ui_removal_caption(const DwUiApp *app, bool is_protected, const char *path) {
    DwCleanupState state = ui_cleanup_state(app);
    if (state == DW_CLEANUP_READ_ONLY) {
        return "Read-Only Import";
    }
    if (is_protected) {
        return ui_protected_caption(path);
    }
    if (state == DW_CLEANUP_CHECKING) {
        return "Checking Safety";
    }
    return (state == DW_CLEANUP_READY) ? NULL : "Rescan To Verify";
}

/* Whole path at the left of the status bar: smaller when long, then on two lines. */
static void ui_draw_status_text(DwUiApp *app, const char *text, float room, SDL_FColor col) {
    DwRect bar = app->reg.statusbar;
    DwFitText fit;
    if (!ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_12, DW_FONT_10, text, room, 1, &fit) &&
        !ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_10, DW_FONT_9, text, room, 2, &fit)) {
        if (!ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_9, text, bar.w - 28.0f, DW_FIT_LINES, &fit)) {
            return;
        }
        /* The bar grows upward for a path this long, and the path gets its full width */
        float h = 10.0f + 15.0f * (float)fit.lines;
        DwRect tall = { bar.x, bar.y - h, bar.w, h };
        ui_fill_rect(app, tall, COL_BG_WINDOW);
        ui_fill_rect(app, (DwRect){ tall.x, tall.y, tall.w, 1.0f }, COL_HAIRLINE_REST);
        (void)ui_draw_paragraph(app, DW_FONT_SANS_REGULAR, &fit, 14.0f, tall.y + 6.0f, 15.0f, col);
        return;
    }
    ui_draw_fit_vcenter(app, DW_FONT_SANS_REGULAR, &fit, 14.0f, bar.y + 1.0f, bar.h - 1.0f, col);
}

static void ui_render_status_message(DwUiApp *app, const char *left, const char *right) {
    DwRect bar = app->reg.statusbar;
    float rw = (right != NULL) ? dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, right) : 0.0f;
    if (right != NULL) {
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, bar.w - 14.0f - rw,
                                        bar.y, bar.h, right, COL_TEXT_SECONDARY);
    }
    ui_draw_status_text(app, left, bar.w - rw - 48.0f, COL_TEXT_MUTED);
}

typedef struct DwStatusItem {
    char text[48];
    SDL_FColor col;
    int drop_order; /* Lowest is dropped first when the path needs the room; 0 is never dropped */
    bool shown;
} DwStatusItem;

/* The path is what matters here: stats give way to it before it is ever shortened. */
static void ui_render_statusbar(DwUiApp *app) {
    DwRect bar = app->reg.statusbar;
    ui_fill_rect(app, bar, COL_BG_WINDOW);
    ui_fill_rect(app, (DwRect){ bar.x, bar.y, bar.w, 1.0f }, COL_HAIRLINE_REST);

    if (app->scanning) {
        char entries[32], bytes[32], right[96];
        dw_format_u64_commas(app->scan_progress.files_scanned + app->scan_progress.dirs_scanned,
                             entries, sizeof(entries));
        dw_format_bytes(app->scan_progress.bytes_scanned, bytes, sizeof(bytes));
        (void)snprintf(right, sizeof(right), "%s Entries \xC2\xB7 %s", entries, bytes);
        ui_render_status_message(app, app->current_root_path, right);
        return;
    }
    if (app->picker.open) {
        static const char *const k_pick_status[DW_PICK_COUNT] = { NULL, "/", "" };
        const char *left = (app->picker.sel == DW_PICK_HOME) ? app->home_path : k_pick_status[app->picker.sel];
        ui_render_status_message(app, left, NULL);
        return;
    }
    if (!app->tree_initialized || app->tree.count == 0u) {
        ui_render_status_message(app, "No Folder Scanned", NULL);
        return;
    }

    const DwTree *t = &app->tree;
    DwNodeId nid = app->hover_node;
    if (nid >= t->count) {
        nid = app->selected_node;
    }
    if (nid >= t->count) {
        nid = (app->zoom_root < t->count) ? app->zoom_root : 0u;
    }
    char path[DW_PATH_MAX];
    if (dw_tree_build_path(t, nid, path, sizeof(path), NULL) != DW_OK) {
        path[0] = '\0';
    }
    bool is_dir = (dw_tree_flags(t, nid) & DW_FLAG_DIR) != 0u;
    uint64_t bytes = dw_tree_subtree_alloc(t, nid);
    int64_t age = ui_node_age(t, nid);

    enum { ST_SIZE, ST_PCT, ST_FILES, ST_AGE, ST_SAFETY, ST_COUNT };
    DwStatusItem st[ST_COUNT];
    memset(st, 0, sizeof(st));
    for (int i = 0; i < ST_COUNT; ++i) {
        st[i].col = COL_TEXT_SECONDARY;
        st[i].shown = true;
    }
    dw_format_bytes(bytes, st[ST_SIZE].text, sizeof(st[ST_SIZE].text));
    st[ST_SIZE].col = COL_TEXT_PRIMARY;
    /* Same base as the Folder Tree column: the open folder, or the whole scan for anything outside it */
    DwNodeId base = (nid != app->zoom_root && ui_node_is_descendant_of(t, nid, app->zoom_root)) ? app->zoom_root : 0u;
    double pct = (dw_tree_subtree_alloc(t, base) > 0u) ? 100.0 * (double)bytes / (double)dw_tree_subtree_alloc(t, base) : 0.0;
    if (bytes > 0u && pct < 0.1) {
        dw_copy_str(st[ST_PCT].text, sizeof(st[ST_PCT].text), "<0.1%");
    } else {
        (void)snprintf(st[ST_PCT].text, sizeof(st[ST_PCT].text), "%.1f%%", pct);
    }
    st[ST_PCT].drop_order = 3;
    if (is_dir) {
        char n[24];
        uint32_t files = dw_tree_subtree_file_count(t, nid);
        dw_format_u64_commas((uint64_t)files, n, sizeof(n));
        (void)snprintf(st[ST_FILES].text, sizeof(st[ST_FILES].text), "%s %s", n, files == 1u ? "File" : "Files");
    } else {
        dw_copy_str(st[ST_FILES].text, sizeof(st[ST_FILES].text), "File");
    }
    st[ST_FILES].drop_order = 1;
    dw_format_age(age > 0 ? age : 0, st[ST_AGE].text, sizeof(st[ST_AGE].text));
    st[ST_AGE].drop_order = 2;
    bool prot = !t->is_imported && dw_platform_is_protected_path(path);
    if (prot) {
        dw_copy_str(st[ST_SAFETY].text, sizeof(st[ST_SAFETY].text), ui_protected_caption(path));
    } else {
        const char *tier = "";
        dw_tier_colors((DwSafetyTier)dw_tree_safety_tier(t, nid), NULL, &st[ST_SAFETY].col, NULL, &tier);
        dw_copy_str(st[ST_SAFETY].text, sizeof(st[ST_SAFETY].text), tier);
    }

    const float sep = 18.0f;
    float w[ST_COUNT];
    float stats_w = prot ? 14.0f : 0.0f;
    for (int i = 0; i < ST_COUNT; ++i) {
        w[i] = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12, st[i].text);
        stats_w += w[i] + ((i > 0) ? sep : 0.0f);
    }
    float path11 = dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, path);
    for (int order = 1; order <= 3 && path11 > bar.w - 52.0f - stats_w; ++order) {
        for (int i = 0; i < ST_COUNT; ++i) {
            if (st[i].shown && st[i].drop_order == order) {
                st[i].shown = false;
                stats_w -= w[i] + sep;
            }
        }
    }

    float x = bar.x + bar.w - 14.0f - stats_w;
    float avail = x - 24.0f - 14.0f;
    bool first = true;
    for (int i = 0; i < ST_COUNT; ++i) {
        if (!st[i].shown) {
            continue;
        }
        if (!first) {
            ui_fill_circle(app, x + sep * 0.5f, bar.y + bar.h * 0.5f, 1.0f, COL_TEXT_MUTED);
            x += sep;
        }
        first = false;
        if (i == ST_SAFETY && prot) {
            ui_draw_lock(app, x, bar.y + bar.h * 0.5f, COL_TEXT_SECONDARY);
            x += 14.0f;
        }
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_12, x, bar.y, bar.h,
                                        st[i].text, st[i].col);
        x += w[i];
    }

    ui_draw_status_text(app, path, avail, COL_TEXT_PRIMARY);
}

/* ============================================================================
 * 16. Action Popover, Context Menu, Confirmation Modal, Tooltips, Toast
 * ============================================================================ */

/* A full 1024-byte path needs at most 20 lines at the widths used by the popover and the dialogs. */
#define DW_PATH_LINES 24

static int ui_wrap_path_lines(DwFontManager *fonts,
                              const char *path,
                              float max_w,
                              char (*out_lines)[256],
                              int max_lines) {
    for (int i = 0; i < max_lines; ++i) {
        out_lines[i][0] = '\0';
    }
    if (path == NULL || path[0] == '\0' || max_w <= 20.0f) {
        return 0;
    }
    const char *p = path;
    int line_n = 0;
    while (*p != '\0' && line_n < max_lines) {
        size_t rem_len = strlen(p);
        if (rem_len < 255u &&
            dw_font_measure_width(fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, p) <= max_w) {
            dw_copy_str(out_lines[line_n], 256u, p);
            line_n++;
            break;
        }
        /* Find longest UTF-8 prefix that fits within max_w; prefer breaking right after '/' */
        size_t fit_len = 0u;
        size_t last_sep = 0u;
        size_t lim = (rem_len < 254u) ? rem_len : 254u;
        char probe[256];
        for (size_t k = 1u; k <= lim; ++k) {
            if (k < lim && (((unsigned char)p[k]) & 0xC0u) == 0x80u) {
                continue;
            }
            memcpy(probe, p, k);
            probe[k] = '\0';
            if (dw_font_measure_width(fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, probe) <= max_w) {
                fit_len = k;
                if (ui_is_path_sep(p[k - 1u])) {
                    last_sep = k;
                }
            } else {
                break;
            }
        }
        if (fit_len == 0u) {
            fit_len = 1u;
        }
        size_t cut = (last_sep >= 8u && last_sep * 2u >= fit_len) ? last_sep : fit_len;
        memcpy(out_lines[line_n], p, cut);
        out_lines[line_n][cut] = '\0';
        line_n++;
        p += cut;
    }
    return line_n;
}

static void ui_render_action_popover(DwUiApp *app) {
    DwActionPopover *pop = &app->popover;
    if (!pop->open) {
        return;
    }
    if (!app->tree_initialized || app->scanning ||
        pop->node_id == DW_NODE_NONE || pop->node_id == 0u ||
        pop->node_id >= app->tree.count ||
        (dw_tree_flags(&app->tree, pop->node_id) & DW_FLAG_DELETED) != 0u) {
        ui_close_popover(app);
        return;
    }

    DwNodeId nid = pop->node_id;
    bool is_dir = (dw_tree_flags(&app->tree, nid) & DW_FLAG_DIR) != 0u;
    pop->is_dir = is_dir;
    pop->has_open = is_dir;

    char full_path[DW_PATH_MAX];
    full_path[0] = '\0';
    (void)dw_tree_build_path(&app->tree, nid, full_path, sizeof(full_path), NULL);

    const char *raw_name = dw_tree_node_name(&app->tree, nid);
    uint64_t phys = dw_tree_subtree_alloc(&app->tree, nid);
    uint64_t view_ref = (app->zoom_root < app->tree.count && dw_tree_subtree_alloc(&app->tree, app->zoom_root) > 0u)
        ? dw_tree_subtree_alloc(&app->tree, app->zoom_root)
        : dw_tree_subtree_alloc(&app->tree, 0);
    uint32_t fcnt = is_dir ? dw_tree_subtree_file_count(&app->tree, nid) : 1u;
    int64_t age_sec = ui_node_age(&app->tree, nid);
    int64_t growth = dw_tree_subtree_growth_delta(&app->tree, nid);

    DwSafetyTier tier = (DwSafetyTier)dw_tree_safety_tier(&app->tree, nid);
    const char *reason = NULL;
    if (pop->culprit_index >= 0 && (uint32_t)pop->culprit_index < app->culprits.count &&
        app->culprits.items[pop->culprit_index].node_id == nid) {
        const DwCulpritItem *ci = &app->culprits.items[pop->culprit_index];
        tier = ci->safety_tier;
        if (ci->reason[0] != '\0') {
            reason = ci->reason;
        }
    }
    if (reason == NULL || reason[0] == '\0') {
        reason = dw_classifier_rule_reason(dw_tree_rule_id(&app->tree, nid));
    }
    if (reason == NULL || reason[0] == '\0') {
        if (tier == DW_SAFETY_SAFE_REGENERABLE) {
            reason = "Regenerable Cache Or Build Output";
        } else if (tier == DW_SAFETY_CAUTION_REDOWNLOAD) {
            reason = "Re-Downloadable Cache, VM, Or Model Data";
        } else if (tier == DW_SAFETY_REVIEW_STATE) {
            reason = "Review Before Removing";
        } else {
            reason = "No Cleanup Rule Matches";
        }
    }

    DwRect bounds = app->reg.treemap_well;
    float pw = 396.0f;
    if (bounds.w - 16.0f < pw && bounds.w > 260.0f) {
        pw = bounds.w - 16.0f;
    }

    char path_lines[DW_PATH_LINES][256];
    int path_line_n = ui_wrap_path_lines(app->fonts, full_path, pw - 44.0f, path_lines, DW_PATH_LINES);
    if (path_line_n < 1) {
        path_line_n = 1;
    }
    float path_box_h = 12.0f + (float)path_line_n * 15.0f;
    /* A protected folder shows only its lock line, since advice about removing it would mislead */
    const bool imported = app->tree.is_imported;
    bool is_prot = !imported && ui_node_is_protected(app, nid);
    DwFitText why;
    bool has_why = ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_12, DW_FONT_12, reason, pw - 28.0f, 2, &why) ||
                   ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_10, reason, pw - 28.0f, DW_FIT_LINES, &why);
    float reason_h = (is_prot || !has_why) ? 0.0f : 6.0f + 18.0f * (float)why.lines;

    SDL_FColor b_fg, b_bg;
    const char *b_lbl = NULL;
    dw_tier_colors(tier, NULL, &b_fg, &b_bg, &b_lbl);
    float bw = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_11, b_lbl)) + 12.0f;

    /* The name shares its line with the badge and the close button, and wraps when it is long */
    char disp_title[DW_PATH_MAX];
    ui_format_tile_display_name(&app->tree, nid, app->zoom_root, disp_title, sizeof(disp_title));
    if (disp_title[0] == '\0') {
        dw_copy_str(disp_title, sizeof(disp_title), raw_name[0] != '\0' ? raw_name : full_path);
    }
    float name_w = pw - 14.0f - 14.0f - 22.0f - 10.0f - (is_prot ? 0.0f : bw + 8.0f);
    DwFitText title;
    if (!ui_fit_text(app, DW_FONT_SANS_SEMIBOLD, DW_FONT_14, DW_FONT_12, disp_title, name_w, 1, &title) &&
        !ui_fit_text(app, DW_FONT_SANS_SEMIBOLD, DW_FONT_13, DW_FONT_13, disp_title, name_w, 2, &title)) {
        (void)ui_fit_text(app, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, DW_FONT_9, disp_title, name_w, DW_FIT_LINES, &title);
    }
    float title_h = (title.lines > 1) ? ceilf(ui_fit_height(app, DW_FONT_SANS_SEMIBOLD, &title)) + 2.0f : 24.0f;

    float ph = 14.0f + title_h + 8.0f + path_box_h + 10.0f + 22.0f + reason_h + 12.0f + 28.0f + 8.0f + 30.0f + 14.0f;

    /* Anchor near click point, flipping left/up and strictly clamping inside canvas well */
    float px = pop->anchor_x + 14.0f;
    float py = pop->anchor_y + 14.0f;
    float max_px = bounds.x + bounds.w - pw - 8.0f;
    float max_py = bounds.y + bounds.h - ph - 8.0f;
    if (px > max_px) {
        px = pop->anchor_x - pw - 14.0f;
    }
    if (py > max_py) {
        py = pop->anchor_y - ph - 14.0f;
    }
    float min_px = bounds.x + 8.0f;
    float min_py = bounds.y + 8.0f;
    if (max_px < min_px) max_px = min_px;
    if (max_py < min_py) max_py = min_py;
    px = floorf(dw_clampf(px, min_px, max_px));
    py = floorf(dw_clampf(py, min_py, max_py));

    if (pop->card_rect.x != px || pop->card_rect.y != py || pop->card_rect.w != pw || pop->card_rect.h != ph) {
        app->plat.busy = true; /* Layers makes room for the card in its next frame */
    }
    pop->card_rect = (DwRect){ px, py, pw, ph };

    /* Soft neutral shadow */
    ui_fill_rounded_rect(app, (DwRect){ px - 4.0f, py + 1.0f, pw + 8.0f, ph + 8.0f },
                         13.0f, dw_rgba_hex(0x00000030u));
    ui_fill_rounded_rect(app, (DwRect){ px - 1.0f, py + 1.0f, pw + 2.0f, ph + 3.0f },
                         11.0f, dw_rgba_hex(0x00000058u));
    ui_fill_rounded_rect(app, pop->card_rect, 10.0f, COL_BG_MODAL);
    ui_stroke_rounded_rect(app, pop->card_rect, 10.0f, 1.0f, COL_HAIRLINE_HOVER);

    /* Header: Item Name (14px Semibold) + Borderless Safety Badge + Crisp x Close Button */
    float cy = py + 14.0f;
    pop->close_rect = (DwRect){ px + pw - 14.0f - 22.0f, cy + 1.0f, 22.0f, 22.0f };
    bool cls_hov = dw_rect_contains(pop->close_rect, app->mouse_x, app->mouse_y) &&
                   app->modal.kind == DW_MODAL_NONE;
    ui_fill_rounded_rect(app, pop->close_rect, 5.0f, cls_hov ? COL_BG_CONTROL_HOVER : COL_BG_TRACK);
    ui_draw_cross(app, pop->close_rect, 8.0f, cls_hov ? COL_TEXT_PRIMARY : COL_TEXT_SECONDARY);

    float badge_x = pop->close_rect.x - 8.0f - bw;
    if (!is_prot) {
        (void)ui_draw_badge(app, badge_x, cy + 2.0f, 20.0f, b_lbl, b_fg, b_bg);
    }
    ui_draw_fit_vcenter(app, DW_FONT_SANS_SEMIBOLD, &title, px + 14.0f, cy, title_h, COL_TEXT_PRIMARY);
    cy += title_h + 8.0f;

    /* Full wrapped path */
    DwRect pbox = { px + 14.0f, cy, pw - 28.0f, path_box_h };
    ui_fill_rounded_rect(app, pbox, 6.0f, COL_BG_MODAL_TARGET);
    for (int li = 0; li < path_line_n; ++li) {
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                pbox.x + 8.0f, pbox.y + 6.0f + (float)li * 15.0f,
                                path_lines[li], COL_TEXT_SECONDARY);
    }
    cy += path_box_h + 10.0f;

    /* Compact Metric Strip: Bold Size · % Of View · File Count · Age · Optional Growth */
    char sz_s[32], age_s[24], fcnt_s[24], metrics_sub[128];
    dw_format_bytes(phys, sz_s, sizeof(sz_s));
    dw_format_age(age_sec, age_s, sizeof(age_s));
    float sz_w = dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_14,
                                           px + 14.0f, cy, 22.0f, sz_s, COL_TEXT_PRIMARY);

    double pct = (view_ref > 0u) ? (100.0 * (double)phys / (double)view_ref) : 0.0;
    char pct_s[16];
    if (pct >= 0.1) {
        (void)snprintf(pct_s, sizeof(pct_s), "%.1f%%", pct);
    } else if (phys > 0u) {
        dw_copy_str(pct_s, sizeof(pct_s), "<0.1%");
    } else {
        dw_copy_str(pct_s, sizeof(pct_s), "0%");
    }
    if (is_dir) {
        dw_format_compact_count((uint64_t)fcnt, fcnt_s, sizeof(fcnt_s));
        if (growth != 0) {
            char d_s[24];
            dw_format_delta_bytes(growth, d_s, sizeof(d_s));
            (void)snprintf(metrics_sub, sizeof(metrics_sub),
                           "\xC2\xB7 %s \xC2\xB7 %s %s \xC2\xB7 %s \xC2\xB7 %s",
                           pct_s, fcnt_s, fcnt == 1u ? "File" : "Files", age_s, d_s);
        } else {
            (void)snprintf(metrics_sub, sizeof(metrics_sub),
                           "\xC2\xB7 %s \xC2\xB7 %s %s \xC2\xB7 %s",
                           pct_s, fcnt_s, fcnt == 1u ? "File" : "Files", age_s);
        }
    } else {
        if (growth != 0) {
            char d_s[24];
            dw_format_delta_bytes(growth, d_s, sizeof(d_s));
            (void)snprintf(metrics_sub, sizeof(metrics_sub),
                           "\xC2\xB7 %s \xC2\xB7 File \xC2\xB7 %s \xC2\xB7 %s",
                           pct_s, age_s, d_s);
        } else {
            (void)snprintf(metrics_sub, sizeof(metrics_sub),
                           "\xC2\xB7 %s \xC2\xB7 File \xC2\xB7 %s",
                           pct_s, age_s);
        }
    }
    float sub_x = px + 14.0f + sz_w + 8.0f;
    float sub_avail = (px + pw - 14.0f) - sub_x;
    DwFitText facts;
    if (ui_fit_text(app, DW_FONT_MONO_REGULAR, DW_FONT_11, DW_FONT_9, metrics_sub, sub_avail, 1, &facts)) {
        ui_draw_fit_vcenter(app, DW_FONT_MONO_REGULAR, &facts, sub_x, cy, 22.0f, COL_TEXT_SECONDARY);
    }
    cy += 22.0f;

    /* Plain-English Safety Status / Explanation */
    if (reason_h > 0.0f) {
        (void)ui_draw_paragraph(app, DW_FONT_SANS_REGULAR, &why, px + 14.0f, cy + 6.0f, 18.0f, COL_TEXT_SECONDARY);
    }
    cy += reason_h + 12.0f;

    /* Action Row 1: Open Folder (dirs) | Reveal In Finder (live scans) | Copy Path */
    float inner_w = pw - 28.0f;
    float gap = 6.0f;
#if defined(__APPLE__)
    const char *rev_lbl = "Reveal In Finder";
#else
    const char *rev_lbl = "Reveal In Files";
#endif
    struct {
        DwRect *rect;
        const char *label;
        float share; /* Relative width */
    } acts[3];
    int act_n = 0;
    float shares = 0.0f;
    /* Zero-sized rects keep the click handler from ever matching a button that is not drawn */
    pop->btn_open = pop->btn_reveal = pop->btn_trash = pop->btn_delete = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
    if (is_dir) {
        acts[act_n].rect = &pop->btn_open;
        acts[act_n].label = "Open Folder";
        acts[act_n++].share = 0.31f;
    }
    if (!imported) {
        acts[act_n].rect = &pop->btn_reveal;
        acts[act_n].label = rev_lbl;
        acts[act_n++].share = 0.40f;
    }
    acts[act_n].rect = &pop->btn_copy;
    acts[act_n].label = "Copy Path";
    acts[act_n++].share = 0.29f;
    for (int i = 0; i < act_n; ++i) {
        shares += acts[i].share;
    }
    float ax = px + 14.0f;
    for (int i = 0; i < act_n; ++i) {
        float w = floorf((inner_w - gap * (float)(act_n - 1)) * acts[i].share / shares);
        *acts[i].rect = (DwRect){ ax, cy, (i + 1 == act_n) ? px + 14.0f + inner_w - ax : w, 28.0f };
        ui_draw_soft_btn(app, *acts[i].rect, acts[i].label, COL_BG_CONTROL, COL_BG_CONTROL_HOVER, COL_TEXT_PRIMARY,
                         DW_FONT_SANS_MEDIUM, 6.0f);
        ax += w + gap;
    }
    cy += 28.0f + 8.0f;

    /* Action Row 2: Move To Trash | Crimson Delete Permanently, or why there is neither */
    const char *caption = ui_removal_caption(app, is_prot, full_path);
    if (caption != NULL) {
        float cap_x = px + 14.0f;
        if (is_prot || imported) {
            ui_draw_lock(app, cap_x + 1.0f, cy + 15.0f, COL_TEXT_MUTED);
            cap_x += 16.0f;
        }
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12,
                                        cap_x, cy, 30.0f, caption, COL_TEXT_MUTED);
        return;
    }
    float half_w = floorf((inner_w - gap) * 0.5f);
    float right_w = inner_w - gap - half_w;
    pop->btn_trash = (DwRect){ px + 14.0f, cy, half_w, 30.0f };
    pop->btn_delete = (DwRect){ pop->btn_trash.x + half_w + gap, cy, right_w, 30.0f };

    ui_draw_soft_btn(app, pop->btn_trash, "Move To Trash",
                     COL_BG_TRASH_BTN, COL_BG_TRASH_HOVER,
                     COL_TEXT_PRIMARY, DW_FONT_SANS_MEDIUM, 6.0f);
    ui_draw_soft_btn(app, pop->btn_delete, "Delete Permanently",
                     COL_DELETE_BG, COL_DELETE_BG_HOVER,
                     COL_DELETE_FG, DW_FONT_SANS_SEMIBOLD, 6.0f);
}

static void ui_handle_popover_click(DwUiApp *app, float mx, float my) {
    DwActionPopover *pop = &app->popover;
    DwNodeId nid = pop->node_id;
    int cidx = pop->culprit_index;
    if (dw_rect_contains(pop->close_rect, mx, my)) {
        ui_close_popover(app);
        return;
    }
    if (pop->has_open && dw_rect_contains(pop->btn_open, mx, my)) {
        ui_zoom_to_node(app, nid);
        return;
    }
    if (dw_rect_contains(pop->btn_reveal, mx, my)) {
        ui_reveal_node(app, nid);
        return;
    }
    if (dw_rect_contains(pop->btn_copy, mx, my)) {
        ui_copy_node_path(app, nid);
        return;
    }
    if (dw_rect_contains(pop->btn_trash, mx, my)) {
        ui_close_popover(app);
        ui_request_trash_node(app, nid, cidx);
        return;
    }
    if (dw_rect_contains(pop->btn_delete, mx, my)) {
        ui_close_popover(app);
        ui_request_delete_permanent_node(app, nid, cidx);
    }
}

typedef struct DwCtxEntry {
    const char *label;
    const char *hint;
    int action_id; /* 0 = separator */
    bool enabled;
    bool danger;
} DwCtxEntry;

static int ui_build_ctx_entries(DwUiApp *app, DwCtxEntry out[DW_MAX_CTX_ITEMS]) {
    DwNodeId nid = app->ctx_menu.node_id;
    bool valid = app->tree_initialized && !app->scanning && nid < app->tree.count;
    bool is_dir = valid && dw_tree_is_dir(&app->tree, nid);
    bool live = valid && !app->tree.is_imported;
    bool can_zoom_out = (app->zoom_root != 0u);
    bool has_cmd = valid && ui_clean_command(app, ui_find_culprit_for_node(app, nid)) != NULL;

#if defined(__APPLE__)
    const char *reveal_lbl = "Reveal In Finder";
    const char *copy_hint = "Cmd+C";
    const char *trash_hint = "Cmd+Del";
    const char *perm_hint = "Shift+Cmd+Del";
#else
    const char *reveal_lbl = "Reveal In File Manager";
    const char *copy_hint = "Ctrl+C";
    const char *trash_hint = "Ctrl+Bksp";
    const char *perm_hint = "Shift+Del";
#endif

    int n = 0;
    out[n++] = (DwCtxEntry){ "Zoom Into Folder", "Double-Click", 1, is_dir, false };
    out[n++] = (DwCtxEntry){ "Zoom Out", "Backspace", 2, can_zoom_out, false };
    out[n++] = (DwCtxEntry){ NULL, NULL, 0, false, false };
    out[n++] = (DwCtxEntry){ reveal_lbl, "F", 3, live, false };
    out[n++] = (DwCtxEntry){ "Quick Look", "Space", 4, live, false };
    out[n++] = (DwCtxEntry){ "Copy Path", copy_hint, 5, valid, false };
    out[n++] = (DwCtxEntry){ "Copy Command", "", 6, has_cmd, false };
    out[n++] = (DwCtxEntry){ NULL, NULL, 0, false, false };
    if (valid && ui_can_remove(app, nid)) {
        out[n++] = (DwCtxEntry){ "Move To Trash", trash_hint, 7, true, false };
        out[n++] = (DwCtxEntry){ "Delete Permanently", perm_hint, 8, true, true };
    } else {
        char path[DW_PATH_MAX];
        const char *caption = NULL;
        if (valid && dw_tree_build_path(&app->tree, nid, path, sizeof(path), NULL) == DW_OK) {
            caption = ui_removal_caption(app, ui_node_is_protected(app, nid), path);
        }
        out[n++] = (DwCtxEntry){ (caption != NULL) ? caption : "Protected Folder", NULL, 9, false, false };
    }
    return n;
}

static void ui_open_context_menu(DwUiApp *app, DwNodeId node_id, int culprit_idx, float mx, float my) {
    if (!app->tree_initialized || app->scanning || node_id == DW_NODE_NONE || node_id >= app->tree.count) {
        return;
    }
    app->ctx_menu.open = true;
    app->ctx_menu.node_id = node_id;
    app->ctx_menu.culprit_index = (culprit_idx >= 0) ? culprit_idx : ui_find_culprit_for_node(app, node_id);
    app->ctx_menu.w = 248.0f;
    DwCtxEntry items[DW_MAX_CTX_ITEMS];
    int n = ui_build_ctx_entries(app, items);
    app->ctx_menu.h = 10.0f;
    for (int i = 0; i < n; ++i) {
        app->ctx_menu.h += (items[i].action_id == 0) ? 9.0f : 28.0f;
    }
    float x = mx;
    float y = my;
    if (x + app->ctx_menu.w > (float)app->win_w - 8.0f) {
        x = (float)app->win_w - app->ctx_menu.w - 8.0f;
    }
    if (y + app->ctx_menu.h > (float)app->win_h - 8.0f) {
        y = (float)app->win_h - app->ctx_menu.h - 8.0f;
    }
    if (x < 8.0f) x = 8.0f;
    if (y < 8.0f) y = 8.0f;
    app->ctx_menu.x = x;
    app->ctx_menu.y = y;
    app->ctx_menu.hover_item = -1;
}

static void ui_render_context_menu(DwUiApp *app) {
    if (!app->ctx_menu.open) {
        return;
    }
    DwRect box = { app->ctx_menu.x, app->ctx_menu.y, app->ctx_menu.w, app->ctx_menu.h };
    ui_fill_rounded_rect(app, box, 8.0f, COL_BG_MODAL);
    ui_stroke_rounded_rect(app, box, 8.0f, 1.0f, COL_HAIRLINE_HOVER);

    DwCtxEntry items[DW_MAX_CTX_ITEMS];
    int n = ui_build_ctx_entries(app, items);
    float ry = box.y + 5.0f;
    app->ctx_menu.hover_item = -1;

    for (int i = 0; i < n; ++i) {
        if (items[i].action_id == 0) {
            ui_fill_rect(app, (DwRect){ box.x + 10.0f, ry + 4.0f, box.w - 20.0f, 1.0f }, COL_HAIRLINE_REST);
            ry += 9.0f;
            continue;
        }
        DwRect row = { box.x + 5.0f, ry, box.w - 10.0f, 28.0f };
        bool hov = items[i].enabled && dw_rect_contains(row, app->mouse_x, app->mouse_y);
        if (hov) {
            app->ctx_menu.hover_item = i;
            ui_fill_rounded_rect(app, row, 5.0f, items[i].danger ? COL_DELETE_BG : COL_BG_CONTROL);
        }
        SDL_FColor tc = !items[i].enabled
            ? dw_with_alpha(COL_TEXT_MUTED, 0.50f)
            : (items[i].danger ? COL_DELETE_FG : COL_TEXT_PRIMARY);
        DwFontStyle st = items[i].danger ? DW_FONT_SANS_SEMIBOLD : DW_FONT_SANS_MEDIUM;
        (void)dw_font_draw_text_vcenter(app->fonts, st, DW_FONT_12,
                                        row.x + 10.0f, row.y, row.h, items[i].label, tc);
        if (items[i].hint != NULL && items[i].hint[0] != '\0') {
            float hw = dw_font_measure_width(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11, items[i].hint);
            (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                            row.x + row.w - 10.0f - hw, row.y, row.h,
                                            items[i].hint,
                                            items[i].danger ? dw_with_alpha(COL_DELETE_FG, 0.78f) : COL_TEXT_MUTED);
        }
        ry += 28.0f;
    }
}

/* Second line under the size: how many files, what is shared, and when the space comes back. */
static void ui_modal_facts(const DwSafetyModal *m, char *out, size_t cap) {
    char files[48] = "";
    char tail[96] = "";
    if (m->file_count > 0u) {
        char count[32];
        dw_format_u64_commas(m->file_count, count, sizeof(count));
        (void)snprintf(files, sizeof(files), "%s %s", count, (m->file_count == 1u) ? "File" : "Files");
    }
    if (m->kind == DW_MODAL_PRUNE_WORKTREE) {
        dw_copy_str(tail, sizeof(tail), "Removed By Git, Not Moved To Trash");
    } else if (!m->is_permanent) {
        dw_copy_str(tail, sizeof(tail), "Space Returns When Trash Is Emptied");
    } else if (m->reclaim_known && m->reclaimable_bytes < m->physical_bytes) {
        char shared[32];
        dw_format_bytes(m->physical_bytes - m->reclaimable_bytes, shared, sizeof(shared));
        (void)snprintf(tail, sizeof(tail), "%s Shared With Clones Or Snapshots", shared);
    }
    (void)snprintf(out, cap, "%s%s%s", files, (files[0] != '\0' && tail[0] != '\0') ? ", " : "", tail);
}

static void ui_render_safety_modal(DwUiApp *app) {
    if (app->modal.kind == DW_MODAL_NONE) {
        return;
    }
    if (ui_cleanup_state(app) != DW_CLEANUP_READY) {
        ui_close_modal(app); /* Whatever it asked about is no longer on screen or not verified */
        return;
    }
    DwSafetyModal *m = &app->modal;
    bool perm = m->is_permanent;

    ui_fill_rect(app, (DwRect){ 0.0f, 0.0f, (float)app->win_w, (float)app->win_h }, COL_BG_SCRIM);

    /* The complete path is always shown: several matches can end in the same two folders */
    const float mw = 480.0f;
    char path_lines[DW_PATH_LINES][256];
    int path_n = ui_wrap_path_lines(app->fonts, m->path, mw - 40.0f - 24.0f, path_lines, DW_PATH_LINES);
    if (path_n < 1) {
        path_n = 1;
    }
    float path_h = (float)path_n * 16.0f;
    char facts[128];
    ui_modal_facts(m, facts, sizeof(facts));
    float tb_h = path_h + ((facts[0] != '\0') ? 60.0f : 44.0f);
    DwFitText why;
    if (!ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_12, DW_FONT_12, m->reason, mw - 40.0f, DW_FIT_LINES, &why)) {
        (void)ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_9, m->reason, mw - 40.0f, DW_FIT_LINES, &why);
    }
    float reason_h = (why.lines > 1) ? 18.0f * (float)why.lines - 2.0f : 16.0f;
    float mh = 54.0f + tb_h + 14.0f + reason_h + 18.0f + 32.0f + 20.0f;
    float mx = floorf(((float)app->win_w - mw) * 0.5f);
    float my = floorf(((float)app->win_h - mh) * 0.5f);
    m->card_rect = (DwRect){ mx, my, mw, mh };

    ui_fill_rounded_rect(app, m->card_rect, 12.0f, COL_BG_MODAL);
    ui_stroke_rounded_rect(app, m->card_rect, 12.0f, 1.0f, COL_HAIRLINE_HOVER);

    /* Header: Borderless Semantic Badge + 16px Semibold Title */
    SDL_FColor b_fg, b_bg;
    const char *b_lbl = NULL;
    dw_tier_colors(m->tier, NULL, &b_fg, &b_bg, &b_lbl);
    float bw = ui_draw_badge(app, mx + 20.0f, my + 20.0f, 20.0f, b_lbl, b_fg, b_bg);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_16,
                                    mx + 20.0f + bw + 10.0f, my + 18.0f, 24.0f,
                                    m->title, COL_TEXT_PRIMARY);

    /* Target path, its size on disk, and an estimate of the space that comes back */
    DwRect tbox = { mx + 20.0f, my + 54.0f, mw - 40.0f, tb_h };
    ui_fill_rounded_rect(app, tbox, 8.0f, COL_BG_MODAL_TARGET);

    for (int i = 0; i < path_n; ++i) {
        (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_REGULAR, DW_FONT_11,
                                tbox.x + 12.0f, tbox.y + 10.0f + (float)i * 16.0f, path_lines[i], COL_TEXT_PRIMARY);
    }
    float size_y = tbox.y + 10.0f + path_h + 6.0f;

    char on_disk[32], freed[32], line[96];
    dw_format_bytes(m->physical_bytes, on_disk, sizeof(on_disk));
    dw_format_bytes(m->reclaimable_bytes, freed, sizeof(freed));
    if (m->reclaim_known) {
        (void)snprintf(line, sizeof(line), "%s On Disk, Est. %s Reclaimable", on_disk, freed);
    } else {
        (void)snprintf(line, sizeof(line), "%s On Disk", on_disk);
    }
    SDL_FColor line_col = COL_TEXT_PRIMARY;
    if (m->reclaim_known && m->reclaimable_bytes < m->physical_bytes) {
        line_col = COL_L1_CAUTION_FG;
    } else if (perm && m->tier == DW_SAFETY_SAFE_REGENERABLE) {
        line_col = COL_L1_SAFE_FG;
    }
    (void)dw_font_draw_text(app->fonts, DW_FONT_MONO_BOLD, DW_FONT_12, tbox.x + 12.0f, size_y, line, line_col);
    DwFitText fit;
    if (ui_fit_text(app, DW_FONT_SANS_REGULAR, DW_FONT_11, DW_FONT_9, facts, tbox.w - 24.0f, 1, &fit)) {
        ui_draw_fit(app, DW_FONT_SANS_REGULAR, &fit, tbox.x + 12.0f, size_y + 19.0f, 0, COL_TEXT_SECONDARY);
    }

    /* One plain line of consequence, colored only when it is a warning */
    SDL_FColor reason_col = COL_TEXT_SECONDARY;
    if (m->is_process_running || (!perm && m->tier == DW_SAFETY_CAUTION_REDOWNLOAD)) {
        reason_col = COL_L1_CAUTION_FG;
    } else if (perm) {
        reason_col = COL_DELETE_FG;
    }
    (void)ui_draw_paragraph(app, DW_FONT_SANS_REGULAR, &why, mx + 20.0f, tbox.y + tbox.h + 14.0f, 18.0f, reason_col);

    /* Footer Buttons (32px tall, 6px radius, right-aligned) */
    float btn_y = my + mh - 20.0f - 32.0f;
    float btn_h = 32.0f;
    float rx = mx + mw - 20.0f;

    float conf_w = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, m->confirm_label)) + 24.0f;
    if (conf_w < 118.0f) conf_w = 118.0f;
    m->confirm_rect = (DwRect){ rx - conf_w, btn_y, conf_w, btn_h };
    rx = m->confirm_rect.x - 8.0f;

    if (perm) {
        const char *alt_lbl = "Move To Trash Instead";
        float alt_w = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12, alt_lbl)) + 20.0f;
        m->trash_alt_rect = (DwRect){ rx - alt_w, btn_y, alt_w, btn_h };
        rx = m->trash_alt_rect.x - 8.0f;
    } else {
        m->trash_alt_rect = (DwRect){ 0.0f, 0.0f, 0.0f, 0.0f };
    }

    float canc_w = 78.0f;
    m->cancel_rect = (DwRect){ rx - canc_w, btn_y, canc_w, btn_h };

    /* Cancel holds the default focus ring */
    bool canc_hov = dw_rect_contains(m->cancel_rect, app->mouse_x, app->mouse_y);
    ui_fill_rounded_rect(app, m->cancel_rect, 6.0f, canc_hov ? COL_BG_CONTROL_HOVER : COL_BG_CONTROL);
    ui_stroke_rounded_rect(app, m->cancel_rect, 6.0f, 1.5f, COL_ACCENT_FOCUS);
    float cw = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, "Cancel");
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12,
                                    m->cancel_rect.x + (canc_w - cw) * 0.5f,
                                    btn_y, btn_h, "Cancel", COL_TEXT_PRIMARY);

    /* Move To Trash Instead (escape hatch on permanent delete modal) */
    if (perm && m->trash_alt_rect.w > 0.0f) {
        bool alt_hov = dw_rect_contains(m->trash_alt_rect, app->mouse_x, app->mouse_y);
        ui_fill_rounded_rect(app, m->trash_alt_rect, 6.0f, alt_hov ? COL_BG_TRASH_HOVER : COL_BG_TRASH_BTN);
        const char *alt_lbl = "Move To Trash Instead";
        float aw = dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12, alt_lbl);
        (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12,
                                        m->trash_alt_rect.x + (m->trash_alt_rect.w - aw) * 0.5f,
                                        btn_y, btn_h, alt_lbl, COL_TEXT_PRIMARY);
    }

    /* Solid crimson Delete Permanently CTA (or soft danger for Trash confirm) */
    bool conf_hov = dw_rect_contains(m->confirm_rect, app->mouse_x, app->mouse_y);
    SDL_FColor cta_bg = perm
        ? (conf_hov ? COL_CTA_DELETE_HOVER : COL_CTA_DELETE_BG)
        : (conf_hov ? COL_DELETE_BG_HOVER : COL_DELETE_BG);
    SDL_FColor cta_fg = perm ? COL_CTA_DELETE_FG : COL_DELETE_FG;
    ui_fill_rounded_rect(app, m->confirm_rect, 6.0f, cta_bg);
    float fw = dw_font_measure_width(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, m->confirm_label);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12,
                                    m->confirm_rect.x + (conf_w - fw) * 0.5f,
                                    btn_y, btn_h, m->confirm_label, cta_fg);
}

static void ui_draw_tooltip(DwUiApp *app, DwRect anchor, const char *text) {
    float w = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, text)) + 16.0f;
    float x = dw_clampf(anchor.x, 8.0f, (float)app->win_w - w - 8.0f);
    DwRect tip = { x, anchor.y + anchor.h + 6.0f, w, 24.0f };
    ui_fill_rounded_rect(app, tip, 5.0f, COL_BG_MODAL);
    ui_stroke_rounded_rect(app, tip, 5.0f, 1.0f, COL_HAIRLINE_HOVER);
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11,
                                    tip.x + 8.0f, tip.y, tip.h, text, COL_TEXT_PRIMARY);
}

static void ui_render_snapshot_tooltip(DwUiApp *app) {
    DwRect anchor = app->reg.pill_snapshots;
    uint32_t shown = (app->apfs_snapshot_count > 5u) ? 5u : app->apfs_snapshot_count;
    float w = 380.0f;
    DwFitText names[5];
    float names_h = 0.0f;
    for (uint32_t i = 0u; i < shown; ++i) {
        /* Update snapshots end in a 96-digit hash, which takes two lines */
        if (!ui_fit_text(app, DW_FONT_MONO_REGULAR, DW_FONT_11, DW_FONT_10, app->apfs_snapshots[i].name, w - 24.0f,
                         DW_FIT_LINES, &names[i])) {
            names[i].lines = 0;
        }
        names_h += 16.0f * (float)names[i].lines;
    }
    DwRect tip = {
        dw_clampf(anchor.x + anchor.w - w, 8.0f, (float)app->win_w - w - 8.0f),
        anchor.y + anchor.h + 6.0f, w, 50.0f + names_h
    };
    ui_fill_rounded_rect(app, tip, 6.0f, COL_BG_MODAL);
    ui_stroke_rounded_rect(app, tip, 6.0f, 1.0f, COL_HAIRLINE_HOVER);
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_SEMIBOLD, DW_FONT_12, tip.x + 12.0f, tip.y + 8.0f,
                            "APFS Local Snapshots", COL_TEXT_PRIMARY);
    float y = tip.y + 27.0f;
    for (uint32_t i = 0u; i < shown; ++i) {
        y += ui_draw_paragraph(app, DW_FONT_MONO_REGULAR, &names[i], tip.x + 12.0f, y, 16.0f, COL_TEXT_SECONDARY);
    }
    (void)dw_font_draw_text(app->fonts, DW_FONT_SANS_REGULAR, DW_FONT_11, tip.x + 12.0f, y + 1.0f,
                            "Click to copy command", COL_TEXT_MUTED);
}

static void ui_render_tooltips(DwUiApp *app) {
    if (app->modal.kind != DW_MODAL_NONE || app->ctx_menu.open ||
        app->popover.open || app->screenshot_mode || app->scanning) {
        return;
    }
    DwUiRegions *r = &app->reg;
    const struct {
        DwRect rect;
        const char *text;
    } tips[] = {
        { r->nav_back_btn, "Back (Cmd+[)" },
        { r->nav_fwd_btn, "Forward (Cmd+])" },
        { r->view_btns[0], "Treemap (G)" },
        { r->view_btns[1], "Rings (B)" },
        { r->view_btns[2], "Layers (L)" },
        { r->insp_btns[0], "Cleanup (T)" },
        { r->insp_btns[1], "Worktrees (T)" },
        { r->rescan_btn, app->picker.open ? "Start Scan (Return)" : "Rescan (R), Full Scan (Shift+R)" },
        { r->lens_btns[0], "Kinds Lens (3)" },
        { r->lens_btns[1], "Cleanup Lens (1)" },
        { r->lens_btns[2], "Recent Lens (2)" },
        { r->diff_btn_diff, "Growth Diff (D)" },
        { r->pill_fda, "Open Full Disk Access Settings" }
    };
    for (size_t i = 0u; i < sizeof(tips) / sizeof(tips[0]); ++i) {
        if (dw_rect_contains(tips[i].rect, app->mouse_x, app->mouse_y)) {
            ui_draw_tooltip(app, tips[i].rect, tips[i].text);
            return;
        }
    }
    if (dw_rect_contains(r->pill_snapshots, app->mouse_x, app->mouse_y)) {
        ui_render_snapshot_tooltip(app);
    }
}

static void ui_render_toast(DwUiApp *app) {
    if (!app->toast.active || app->screenshot_mode) {
        return;
    }
    double now = dw_platform_monotonic_seconds();
    if (now >= app->toast.expires_at) {
        app->toast.active = false;
        return;
    }
    double rem = app->toast.expires_at - now;
    float alpha = (rem < 0.35) ? (float)(rem / 0.35) : 1.0f;

    SDL_FColor dot_c = COL_L1_SAFE_FG;
    if (app->toast.level == DW_TOAST_INFO) dot_c = COL_ACCENT_FOCUS;
    if (app->toast.level == DW_TOAST_ERROR) dot_c = COL_DELETE_FG;

    DwFitText fit;
    if (!ui_fit_text(app, DW_FONT_SANS_MEDIUM, DW_FONT_12, DW_FONT_12, app->toast.message, 422.0f, 3, &fit) &&
        !ui_fit_text(app, DW_FONT_SANS_MEDIUM, DW_FONT_11, DW_FONT_9, app->toast.message, 422.0f, DW_FIT_LINES, &fit)) {
        return;
    }
    float tw = fmaxf(ceilf(fit.w) + 38.0f, 160.0f);
    float th = 20.0f + 16.0f * (float)fit.lines;
    DwRect box = { (float)app->win_w - 16.0f - tw, (float)app->win_h - DW_STATUSBAR_H - 12.0f - th, tw, th };
    ui_fill_rounded_rect(app, box, 8.0f, dw_with_alpha(COL_BG_MODAL, 0.96f * alpha));
    ui_stroke_rounded_rect(app, box, 8.0f, 1.0f, dw_with_alpha(COL_HAIRLINE_HOVER, COL_HAIRLINE_HOVER.a * alpha));
    ui_fill_circle(app, box.x + 15.0f, box.y + box.h * 0.5f, 4.0f, dw_with_alpha(dot_c, alpha));
    ui_draw_fit_vcenter(app, DW_FONT_SANS_MEDIUM, &fit, box.x + 26.0f, box.y + 10.0f, box.h - 20.0f,
                        dw_with_alpha(COL_TEXT_PRIMARY, alpha));
}

/* ---- UI Zoom: 100% and three larger sizes. Text and canvases are drawn at the new size, never stretched. ---- */

static const float k_ui_zoom[DW_ZOOM_STEPS] = { 1.0f, 1.15f, 1.30f, 1.45f };

/* Layout size and pixel scale from the window size, the display and the zoom step. */
static void ui_sync_window_metrics(DwUiApp *app) {
    if (app->window == NULL || app->renderer == NULL) {
        return;
    }
    int lw = 0;
    int lh = 0;
    int pw = 0;
    int ph = 0;
    (void)SDL_GetWindowSize(app->window, &lw, &lh);
    (void)SDL_GetCurrentRenderOutputSize(app->renderer, &pw, &ph);
    float display = (lw > 0 && pw > 0) ? (float)pw / (float)lw : SDL_GetWindowDisplayScale(app->window);
    display = dw_clampf(display, 1.0f, 4.0f);
    app->zoom = fminf(k_ui_zoom[app->zoom_step], 4.0f / display); /* The glyph atlas ends at 4 pixels per point */
    if (lw > 0 && lh > 0) {
        /* Rounded up, so the last pixel column and row are always covered */
        app->win_w = (int)ceilf((float)lw / app->zoom - 0.01f);
        app->win_h = (int)ceilf((float)lh / app->zoom - 0.01f);
    }
    float scale = display * app->zoom;
    if (fabsf(scale - app->scale) > 0.01f) {
        app->scale = scale;
        app->list_laid_w = -1.0f; /* Text widths changed a little, so row heights may too */
        if (app->fonts != NULL) {
            (void)dw_font_manager_set_scale(app->fonts, app->scale);
        }
    }
    app->layout_dirty = true;
}

/*
 * A small window grows, within its display, when a larger UI would no longer fit in it.
 * Zooming out again gives it back its old size unless it was resized since.
 */
static void ui_fit_window_to_zoom(DwUiApp *app) {
    if (app->window == NULL) {
        return;
    }
    float zoom = k_ui_zoom[app->zoom_step];
    int min_w = DW_WIN_MIN_W;
    int min_h = DW_WIN_MIN_H;
    if (app->zoom_step > 0) {
        min_w = (int)ceilf((float)DW_ZOOM_MIN_W * zoom);
        min_h = (int)ceilf((float)DW_ZOOM_MIN_H * zoom);
    }
    SDL_Rect area = { 0, 0, 0, 0 };
    int title_h = 0;
    bool known = SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(app->window), &area);
    (void)SDL_GetWindowBordersSize(app->window, &title_h, NULL, NULL, NULL);
    if (known) {
        min_w = SDL_min(min_w, SDL_max(area.w, DW_WIN_MIN_W));
        min_h = SDL_min(min_h, SDL_max(area.h - title_h, DW_WIN_MIN_H));
    }
    int w = 0;
    int h = 0;
    (void)SDL_GetWindowSize(app->window, &w, &h);
    int base_w = w;
    int base_h = h;
    if (app->zoom_grown_w > 0 && w == app->zoom_grown_w && h == app->zoom_grown_h) {
        base_w = app->zoom_base_w;
        base_h = app->zoom_base_h;
    }
    int want_w = SDL_max(base_w, min_w);
    int want_h = SDL_max(base_h, min_h);
    (void)SDL_SetWindowMinimumSize(app->window, min_w, min_h);
    bool grown = want_w != base_w || want_h != base_h;
    app->zoom_base_w = grown ? base_w : 0;
    app->zoom_base_h = grown ? base_h : 0;
    app->zoom_grown_w = grown ? want_w : 0;
    app->zoom_grown_h = grown ? want_h : 0;
    if ((SDL_GetWindowFlags(app->window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED)) != 0 ||
        (want_w == w && want_h == h)) {
        return;
    }
    (void)SDL_SetWindowSize(app->window, want_w, want_h);
    int x = 0;
    int y = 0;
    if (known && SDL_GetWindowPosition(app->window, &x, &y)) {
        int nx = SDL_max(SDL_min(x, area.x + area.w - want_w), area.x);
        int ny = SDL_max(SDL_min(y, area.y + area.h - want_h), area.y + title_h);
        if (nx != x || ny != y) {
            (void)SDL_SetWindowPosition(app->window, nx, ny);
        }
    }
}

/* Steps past either end change nothing, but still show the current size. */
static void ui_set_zoom_step(DwUiApp *app, int step) {
    step = (step < 0) ? 0 : ((step >= DW_ZOOM_STEPS) ? DW_ZOOM_STEPS - 1 : step);
    app->zoom_hud_until = dw_platform_monotonic_seconds() + 1.5;
    if (step == app->zoom_step) {
        return;
    }
    float before = (app->zoom > 0.0f) ? app->zoom : 1.0f;
    app->zoom_step = step;
    ui_fit_window_to_zoom(app);
    ui_sync_window_metrics(app);
    float f = before / app->zoom;
    app->mouse_x *= f;
    app->mouse_y *= f;
    app->popover.anchor_x *= f;
    app->popover.anchor_y *= f;
    app->ctx_menu.open = false;
    app->dragging_list_sb = false;
    app->dragging_scrollbar = false;
    app->plat.pressed = false;
    app->plat.dragged = false;
    ui_compute_regions(app);
    ui_rebuild_filtered_lists(app);
    ui_update_hover_state(app);
}

/* Pointer positions arrive in window points, and the layout is that size divided by the zoom. */
static void ui_event_to_layout(const DwUiApp *app, SDL_Event *ev) {
    if (!(app->zoom > 1.0f)) {
        return;
    }
    if (ev->type == SDL_EVENT_MOUSE_MOTION) {
        ev->motion.x /= app->zoom;
        ev->motion.y /= app->zoom;
        ev->motion.xrel /= app->zoom;
        ev->motion.yrel /= app->zoom;
    } else if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN || ev->type == SDL_EVENT_MOUSE_BUTTON_UP) {
        ev->button.x /= app->zoom;
        ev->button.y /= app->zoom;
    } else if (ev->type == SDL_EVENT_MOUSE_WHEEL) {
        ev->wheel.mouse_x /= app->zoom;
        ev->wheel.mouse_y /= app->zoom;
    }
}

/* Current size with one mark per step, shown for a moment after each zoom key. */
static void ui_render_zoom_hud(DwUiApp *app) {
    double left = app->zoom_hud_until - dw_platform_monotonic_seconds();
    if (left <= 0.0) {
        return;
    }
    float a = (float)fmin(left / 0.3, 1.0);
    char text[24];
    (void)snprintf(text, sizeof(text), "Zoom %.0f%%", (double)(k_ui_zoom[app->zoom_step] * 100.0f));
    const float mark = 14.0f;
    const float marks_w = (float)DW_ZOOM_STEPS * (mark + 4.0f) - 4.0f;
    float tw = ceilf(dw_font_measure_width(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12, text));
    float w = 14.0f + tw + 14.0f + marks_w + 14.0f;
    DwRect box = { floorf(((float)app->win_w - w) * 0.5f), app->reg.statusbar.y - 44.0f, w, 32.0f };
    ui_fill_rounded_rect(app, box, 8.0f, dw_with_alpha(COL_BG_MODAL, 0.97f * a));
    ui_stroke_rounded_rect(app, box, 8.0f, 1.0f, dw_with_alpha(COL_HAIRLINE_HOVER, COL_HAIRLINE_HOVER.a * a));
    (void)dw_font_draw_text_vcenter(app->fonts, DW_FONT_SANS_MEDIUM, DW_FONT_12, box.x + 14.0f, box.y, box.h, text,
                                    dw_with_alpha(COL_TEXT_PRIMARY, a));
    float x = box.x + 28.0f + tw;
    for (int i = 0; i < DW_ZOOM_STEPS; ++i) {
        SDL_FColor c = (i <= app->zoom_step) ? COL_TEXT_PRIMARY : COL_BG_CONTROL_HOVER;
        ui_fill_rounded_rect(app, (DwRect){ x, box.y + 14.0f, mark, 4.0f }, 2.0f, dw_with_alpha(c, a));
        x += mark + 4.0f;
    }
}

static void ui_render_frame(DwUiApp *app) {
    ui_compute_regions(app);

    SDL_FColor bg = COL_BG_WINDOW;
    (void)SDL_SetRenderDrawColorFloat(app->renderer, bg.r, bg.g, bg.b, 1.0f);
    (void)SDL_RenderClear(app->renderer);

    ui_render_toolbar(app);
    if (app->reg.show_inspector) {
        ui_sync_view_invalidation(app);
        ui_render_inspector(app);
    } else {
        ui_render_canvas(app);
    }
    ui_render_lens_bar(app);
    if (!app->scanning && !app->picker.open) {
        ui_render_folder_tree(app);
    }
    ui_render_statusbar(app);
    ui_render_action_popover(app);
    ui_render_context_menu(app);
    ui_render_safety_modal(app);
    ui_render_tooltips(app);
    ui_render_toast(app);
    ui_render_zoom_hud(app);
}

/* ============================================================================
 * 17. Input Handling (Mouse, Wheel, Keyboard, Text Input)
 * ============================================================================ */

static int ui_hit_test_rings(const DwUiApp *app, float mx, float my, bool *out_hub) {
    if (out_hub != NULL) {
        *out_hub = false;
    }
    if (!app->tree_initialized || app->scanning || app->ring_arc_count == 0u) {
        return -1;
    }
    float dx = mx - app->ring_cx;
    float dy = my - app->ring_cy;
    float dist = sqrtf(dx * dx + dy * dy);
    if (dist <= app->ring_hub_r) {
        if (out_hub != NULL) {
            *out_hub = true;
        }
        return -1;
    }
    if (dist > app->ring_max_r + 4.0f) {
        return -1;
    }
    float ang = atan2f(dy, dx);
    float start_ang = -DW_PI_F * 0.5f;
    if (ang < start_ang) {
        ang += 2.0f * DW_PI_F;
    }
    for (uint32_t i = 0u; i < app->ring_arc_count; ++i) {
        const DwRingArc *arc = &app->ring_arcs[i];
        if (dist >= arc->r_in - 1.5f && dist <= arc->r_out + 2.5f &&
            ang >= arc->a0 && ang <= arc->a1) {
            return (int)i;
        }
    }
    return -1;
}

static int ui_hit_test_list_row(const DwUiApp *app, float mx, float my) {
    if (!app->tree_initialized || app->scanning || app->picker.open || app->list_row_count == 0u) {
        return -1;
    }
    DwRect body = app->reg.list_body_rect;
    if (!dw_rect_contains(body, mx, my) || mx >= body.x + body.w - 8.0f) {
        return -1;
    }
    float rel_y = (my - body.y) + app->list_scroll_y;
    if (rel_y < 0.0f) {
        return -1;
    }
    int idx = ui_list_row_at(app, rel_y);
    return (rel_y < app->list_rows[idx].y + app->list_rows[idx].h) ? idx : -1;
}

static bool ui_canvas_visible(const DwUiApp *app) {
    return app->tree_initialized && !app->scanning && !app->picker.open && !app->reg.show_inspector;
}

static int ui_hit_test_insp_row(const DwUiApp *app, float mx, float my) {
    if (!app->reg.show_inspector || !dw_rect_contains(app->reg.list_rect, mx, my) ||
        mx >= app->reg.scrollbar_track.x - 2.0f) {
        return -1;
    }
    int vi = (int)((my - app->reg.list_rect.y + app->scroll_y) / DW_INSP_ROW_H);
    return ((uint32_t)vi < ui_inspector_row_count(app)) ? vi : -1;
}

/* Node under the pointer on the Treemap or Rings canvas. "Others" slices and the hub return NONE. */
static DwNodeId ui_canvas_node_at(const DwUiApp *app, float mx, float my) {
    if (!ui_canvas_visible(app) || !dw_rect_contains(app->reg.treemap_inner, mx, my)) {
        return DW_NODE_NONE;
    }
    if (app->active_view == DW_VIEW_PLATTERS) {
        uint32_t tile = ui_platters_hot_tile(app, mx, my, NULL);
        return (tile == DW_PLATTER_TILE_NONE) ? DW_NODE_NONE : app->plat.scene.tiles[tile].node;
    }
    if (app->active_view != DW_VIEW_RINGS) {
        return ui_cushion_hit_test_logical(app, mx, my, NULL, NULL);
    }
    int idx = ui_hit_test_rings(app, mx, my, NULL);
    if (idx < 0 || app->ring_arcs[idx].is_other_slice) {
        return DW_NODE_NONE;
    }
    return app->ring_arcs[idx].node_id;
}

static void ui_update_hover_state(DwUiApp *app) {
    if (app->modal.kind != DW_MODAL_NONE || app->ctx_menu.open) {
        return;
    }
    float mx = app->mouse_x;
    float my = app->mouse_y;

    app->hover_card_vis_idx = -1;
    app->hover_ring_idx = -1;
    app->hover_ring_hub = false;
    app->hover_list_row = -1;
    app->hover_node = DW_NODE_NONE;
    app->plat.solo = -1;
    ui_platters_track_pointer(app);

    if (app->popover.open && dw_rect_contains(app->popover.card_rect, mx, my)) {
        app->hover_node = app->popover.node_id;
        return;
    }

    int row = ui_hit_test_list_row(app, mx, my);
    if (row >= 0) {
        app->hover_list_row = row;
        app->hover_node = app->list_rows[row].node_id;
        /* Finding a file's block scans the hit map, so only do it when the row changes */
        if (ui_canvas_visible(app) && app->cushion_hover_node != app->hover_node) {
            ui_cushion_track_hover(app, app->hover_node);
        }
        return;
    }

    int vi = ui_hit_test_insp_row(app, mx, my);
    if (vi >= 0) {
        app->hover_card_vis_idx = vi;
        DwInspRow info;
        if (ui_insp_row(app, vi, &info)) {
            app->hover_node = info.node_id;
        }
        return;
    }

    if (!ui_canvas_visible(app) || !dw_rect_contains(app->reg.treemap_inner, mx, my)) {
        return;
    }
    if (app->active_view == DW_VIEW_PLATTERS) {
        for (int k = 0; k < (int)DW_PLATTER_COUNT; ++k) {
            if (dw_rect_contains(app->plat.period_rects[k], mx, my)) {
                app->plat.solo = k;
                return;
            }
        }
        if (!dw_rect_contains(app->plat.preset_track, mx, my) && !dw_rect_contains(app->plat.show_all_btn, mx, my)) {
            DwNodeId nid = ui_canvas_node_at(app, mx, my);
            app->hover_node = (nid == app->zoom_root) ? DW_NODE_NONE : nid;
        }
        return;
    }
    if (app->active_view == DW_VIEW_RINGS) {
        bool on_hub = false;
        int idx = ui_hit_test_rings(app, mx, my, &on_hub);
        app->hover_ring_hub = on_hub;
        app->hover_ring_idx = idx;
        if (idx >= 0) {
            app->hover_node = app->ring_arcs[idx].node_id;
        } else if (on_hub) {
            app->hover_node = app->zoom_root;
        }
        return;
    }
    int px = 0;
    int py = 0;
    DwNodeId hit = ui_cushion_hit_test_logical(app, mx, my, &px, &py);
    app->hover_node = hit;
    if (hit == DW_NODE_NONE) {
        app->cushion_hover_valid = false;
        app->cushion_hover_node = DW_NODE_NONE;
    } else if (!app->cushion_hover_valid || app->cushion_hover_node != hit) {
        app->cushion_hover_node = hit;
        app->cushion_hover_valid = ui_cushion_bbox_at_pixel(app, px, py, hit, &app->cushion_hover_rect);
    }
}

static void ui_set_search_focus(DwUiApp *app, bool focused) {
    if (app->search_focused == focused) {
        return;
    }
    app->search_focused = focused;
    if (app->window != NULL) {
        if (focused) {
            (void)SDL_StartTextInput(app->window);
        } else {
            (void)SDL_StopTextInput(app->window);
        }
    }
}

static void ui_handle_context_menu_click(DwUiApp *app, float mx, float my) {
    DwRect box = { app->ctx_menu.x, app->ctx_menu.y, app->ctx_menu.w, app->ctx_menu.h };
    if (!dw_rect_contains(box, mx, my)) {
        app->ctx_menu.open = false;
        return;
    }
    DwCtxEntry items[DW_MAX_CTX_ITEMS];
    int n = ui_build_ctx_entries(app, items);
    float ry = box.y + 5.0f;
    DwNodeId nid = app->ctx_menu.node_id;
    int cidx = app->ctx_menu.culprit_index;

    for (int i = 0; i < n; ++i) {
        if (items[i].action_id == 0) {
            ry += 9.0f;
            continue;
        }
        DwRect row = { box.x + 5.0f, ry, box.w - 10.0f, 28.0f };
        if (dw_rect_contains(row, mx, my)) {
            if (!items[i].enabled) {
                return;
            }
            app->ctx_menu.open = false;
            switch (items[i].action_id) {
                case 1:
                    ui_zoom_to_node(app, nid);
                    break;
                case 2:
                    ui_zoom_out(app);
                    break;
                case 3:
                    ui_reveal_node(app, nid);
                    break;
                case 4:
                    ui_quick_look_node(app, nid);
                    break;
                case 5:
                    ui_copy_node_path(app, nid);
                    break;
                case 6:
                    ui_copy_clean_command(app, ui_find_culprit_for_node(app, nid));
                    break;
                case 7:
                    ui_request_trash_node(app, nid, cidx);
                    break;
                case 8:
                    ui_request_delete_permanent_node(app, nid, cidx);
                    break;
                default:
                    break;
            }
            return;
        }
        ry += 28.0f;
    }
    app->ctx_menu.open = false;
}

/* Largest child that was folded into an "Others" slice of arc's parent folder. */
static DwNodeId ui_ring_largest_hidden_child(const DwUiApp *app, DwNodeId parent) {
    DwNodeId best = DW_NODE_NONE;
    uint64_t best_bytes = 0u;
    for (DwNodeId ch = dw_tree_first_child(&app->tree, parent); ch != DW_NODE_NONE; ch = dw_tree_next_sibling(&app->tree, ch)) {
        if ((dw_tree_flags(&app->tree, ch) & DW_FLAG_DELETED) != 0u) {
            continue;
        }
        uint64_t bytes = dw_tree_subtree_alloc(&app->tree, ch);
        if (bytes <= best_bytes) {
            continue;
        }
        bool drawn = false;
        for (uint32_t i = 0u; i < app->ring_arc_count && !drawn; ++i) {
            drawn = app->ring_arcs[i].node_id == ch && !app->ring_arcs[i].is_other_slice;
        }
        if (!drawn) {
            best = ch;
            best_bytes = bytes;
        }
    }
    return best;
}

static void ui_set_lens(DwUiApp *app, DwColorLens lens) {
    app->active_lens = lens;
    app->spotlight_tier = -1;
    app->spotlight_ftype = -1;
    if (lens == DW_LENS_TIME && app->age_window == DW_AGE_ALL) {
        app->age_window = DW_AGE_7D;
        ui_rebuild_filtered_lists(app);
    }
    app->layout_dirty = true;
}

static void ui_set_view(DwUiApp *app, DwViewMode view) {
    ui_close_popover(app);
    if (app->active_view == DW_VIEW_PLATTERS && view != DW_VIEW_PLATTERS) {
        ui_platters_free_picture(&app->plat);
    }
    app->active_view = view;
    app->inspector_open = false;
    app->layout_dirty = true;
}

static void ui_open_inspector(DwUiApp *app, DwInspectorTab tab) {
    ui_close_popover(app);
    app->inspector_open = true;
    app->active_tab = tab;
    app->scroll_y = 0.0f;
    app->selected_card_vis_idx = -1;
    ui_rebuild_filtered_lists(app);
}

static void ui_rescan_or_cancel(DwUiApp *app, bool force_full) {
    if (app->picker.open) {
        ui_picker_start(app);
    } else if (app->scanning && app->scanner != NULL) {
        dw_scan_cancel(app->scanner);
    } else if (app->current_root_path[0] != '\0') {
        ui_start_scan_ex(app, app->current_root_path, force_full);
    } else {
        ui_trigger_open_folder(app);
    }
}

static void ui_reset_filters(DwUiApp *app) {
    app->search_query[0] = '\0';
    app->culprit_filter = DW_CFILT_ALL;
    app->spotlight_tier = -1;
    app->spotlight_ftype = -1;
    ui_rebuild_filtered_lists(app);
    app->layout_dirty = true;
}

static bool ui_click_toolbar(DwUiApp *app, float mx, float my) {
    DwUiRegions *r = &app->reg;
    if (!dw_rect_contains(r->toolbar, mx, my)) {
        return false;
    }
    if (dw_rect_contains(r->search_box, mx, my)) {
        if (app->picker.open) {
            return true; /* Nothing to search yet */
        }
        if (app->search_query[0] != '\0' && dw_rect_contains(r->search_clear, mx, my)) {
            app->search_query[0] = '\0';
            ui_rebuild_filtered_lists(app);
            app->layout_dirty = true;
            ui_set_search_focus(app, false);
        } else {
            ui_set_search_focus(app, true);
        }
        return true;
    }
    if (dw_rect_contains(r->root_btns[0], mx, my)) {
        ui_navigate_or_scan_path(app, "/");
    } else if (dw_rect_contains(r->root_btns[1], mx, my)) {
        ui_navigate_or_scan_path(app, app->home_path);
    } else if (dw_rect_contains(r->root_btns[2], mx, my)) {
        ui_trigger_open_folder(app);
    } else if (dw_rect_contains(r->nav_back_btn, mx, my)) {
        ui_nav_step(app, -1);
    } else if (dw_rect_contains(r->nav_fwd_btn, mx, my)) {
        ui_nav_step(app, 1);
    } else if (dw_rect_contains(r->rescan_btn, mx, my)) {
        ui_rescan_or_cancel(app, (SDL_GetModState() & SDL_KMOD_SHIFT) != 0);
    } else {
        for (int i = 0; i < DW_VIEW_TABS; ++i) {
            if (dw_rect_contains(r->view_btns[i], mx, my)) {
                ui_set_view(app, k_view_modes[i]);
                return true;
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (dw_rect_contains(r->insp_btns[i], mx, my)) {
                DwInspectorTab tab = (i == 0) ? DW_TAB_QUICK_WINS : DW_TAB_WORKTREES;
                bool showing = app->inspector_open &&
                               (app->active_tab == DW_TAB_WORKTREES) == (tab == DW_TAB_WORKTREES);
                if (showing) {
                    app->inspector_open = false;
                    app->layout_dirty = true;
                } else {
                    ui_open_inspector(app, tab);
                }
                return true;
            }
        }
        for (int i = 0; i < app->crumb_count; ++i) {
            if (dw_rect_contains(app->crumbs[i].rect, mx, my)) {
                ui_zoom_to_node(app, app->crumbs[i].target_id);
                return true;
            }
        }
    }
    return true;
}

static bool ui_click_lens_bar(DwUiApp *app, float mx, float my) {
    DwUiRegions *r = &app->reg;
    if (!dw_rect_contains(r->lens_bar, mx, my)) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        if (dw_rect_contains(r->lens_btns[i], mx, my)) {
            ui_set_lens(app, k_lens_modes[i]);
            return true;
        }
    }
    if (dw_rect_contains(r->diff_btn_age, mx, my) || dw_rect_contains(r->diff_btn_diff, mx, my)) {
        app->use_growth_diff = dw_rect_contains(r->diff_btn_diff, mx, my);
        app->layout_dirty = true;
        return true;
    }
    if (dw_rect_contains(r->pill_snapshots, mx, my)) {
        if (dw_platform_copy_clipboard("diskutil apfs listSnapshots /System/Volumes/Data") == DW_OK) {
            ui_show_toast(app, DW_TOAST_INFO, "Copied Snapshot Command");
        }
        return true;
    }
    if (dw_rect_contains(r->pill_fda, mx, my)) {
        if (dw_platform_open_fda_settings() == DW_OK) {
            ui_show_toast(app, DW_TOAST_INFO, "Opened Full Disk Access Settings");
        }
        return true;
    }
    for (int i = 0; i < app->lens_chip_count; ++i) {
        const DwLensChip *ch = &app->lens_chips[i];
        if (!ch->clickable || !dw_rect_contains(ch->rect, mx, my)) {
            continue;
        }
        if (ch->kind == 0) {
            app->spotlight_tier = (app->spotlight_tier == ch->value) ? -1 : ch->value;
        } else if (ch->kind == 1) {
            DwAgeWindow win = (DwAgeWindow)ch->value;
            app->age_window = (app->age_window == win) ? DW_AGE_ALL : win;
            ui_rebuild_filtered_lists(app);
        } else {
            app->spotlight_ftype = (app->spotlight_ftype == ch->value) ? -1 : ch->value;
        }
        app->layout_dirty = true;
        break;
    }
    return true;
}

static bool ui_click_folder_tree(DwUiApp *app, float mx, float my, int clicks) {
    DwUiRegions *r = &app->reg;
    if (!dw_rect_contains(r->tree_pane, mx, my)) {
        return false;
    }
    if (app->list_max_scroll_y > 0.5f && mx >= r->list_sb_track.x - 3.0f &&
        dw_rect_contains(r->list_body_rect, mx, my)) {
        /* Grab the thumb, or jump it under the pointer when the empty track is clicked */
        DwRect th = r->list_sb_thumb;
        app->dragging_list_sb = true;
        app->list_sb_drag_off = (my >= th.y && my < th.y + th.h) ? (my - th.y) : (th.h * 0.5f);
        return true;
    }
    if (dw_rect_contains(r->list_hdr_rect, mx, my)) {
        for (int i = 0; i < 4; ++i) {
            if (!dw_rect_contains(r->list_col_hdrs[i], mx, my)) {
                continue;
            }
            if (app->list_sort_col == i) {
                app->list_sort_asc = !app->list_sort_asc;
            } else {
                app->list_sort_col = i;
                app->list_sort_asc = (i == 0 || i == 3); /* A to Z, newest first; sizes largest first */
            }
            app->list_scroll_y = 0.0f;
            ui_rebuild_list_rows(app);
            break;
        }
        return true;
    }
    int idx = ui_hit_test_list_row(app, mx, my);
    if (idx < 0) {
        return true;
    }
    const DwListRow lr = app->list_rows[idx];
    DwRect row = ui_tree_row_rect(app, idx);
    if (lr.has_children && dw_rect_contains(ui_tree_chevron_rect(app, &lr, row), mx, my)) {
        ui_tree_set_expanded(app, lr.node_id, !lr.expanded);
        return true;
    }
    /* The pointer is over this row, so its action buttons are on screen */
    DwListRowButtons b = ui_list_row_buttons(row);
    if (!app->tree.is_imported && dw_rect_contains(b.reveal, mx, my)) {
        ui_reveal_node(app, lr.node_id);
        return true;
    }
    if (ui_can_remove(app, lr.node_id)) {
        if (dw_rect_contains(b.trash, mx, my)) {
            ui_request_trash_node(app, lr.node_id, -1);
            return true;
        }
        if (dw_rect_contains(b.del, mx, my)) {
            ui_request_delete_permanent_node(app, lr.node_id, -1);
            return true;
        }
    }
    if (clicks >= 2 && lr.is_dir) {
        ui_zoom_to_node(app, lr.node_id);
    } else {
        ui_select_node(app, lr.node_id, false);
    }
    return true;
}

/* ---- Layers input ---- */

static void ui_platters_press(DwUiApp *app, float mx, float my, int clicks) {
    DwPlattersUi *p = &app->plat;
    for (int i = 0; i < DW_PLAT_PRESETS; ++i) {
        if (dw_rect_contains(p->preset_btns[i], mx, my)) {
            ui_platters_set_preset(p, i);
            return;
        }
    }
    if (dw_rect_contains(p->show_all_btn, mx, my)) {
        p->pinned = -1;
        return;
    }
    if (dw_rect_contains(p->preset_track, mx, my)) {
        return;
    }
    for (int k = 0; k < (int)DW_PLATTER_COUNT; ++k) {
        if (dw_rect_contains(p->period_rects[k], mx, my)) {
            p->pinned = (p->pinned == k) ? -1 : k;
            return;
        }
    }
    p->pressed = true;
    p->dragged = false;
    p->press_clicks = clicks;
    p->press_x = mx;
    p->press_y = my;
    p->last_x = mx;
    p->last_y = my;
    p->last_move = dw_platform_monotonic_seconds();
    p->spin = 0.0f;
}

/* Drag turns and tilts the stack, Shift and drag moves the picture. */
static void ui_platters_drag(DwUiApp *app, float mx, float my) {
    DwPlattersUi *p = &app->plat;
    if (!p->dragged) {
        float dx = mx - p->press_x;
        float dy = my - p->press_y;
        if (dx * dx + dy * dy < 16.0f) {
            return;
        }
        p->dragged = true;
        p->hot = p->hot_next = -1; /* Turning the stack shows all of it */
        p->tween = 1.0f;
        p->last_x = mx;
        p->last_y = my;
        ui_close_popover(app);
    }
    float dx = mx - p->last_x;
    float dy = my - p->last_y;
    p->last_x = mx;
    p->last_y = my;
    DwRect in = app->reg.treemap_inner;
    if ((SDL_GetModState() & SDL_KMOD_SHIFT) != 0) {
        float limit = (p->cam.zoom - 1.0f) * 0.6f + 0.02f;
        p->cam.pan_x = dw_clampf(p->cam.pan_x + dx / in.h, -limit, limit);
        p->cam.pan_y = dw_clampf(p->cam.pan_y + dy / in.h, -limit, limit);
        return;
    }
    /* The front of the platter follows the pointer */
    float turn = dx / fmaxf(p->layout_radius * p->cam.zoom, 60.0f);
    p->cam.azimuth += turn;
    p->cam.elevation = dw_clampf(p->cam.elevation + dy * 0.0055f, 0.0f, DW_PI_F * 0.5f);
    if (p->cam.gap <= p->stack_gap + 0.001f) {
        /* Tilting away from straight above separates the platters */
        float t = dw_clampf((DW_PI_F * 0.5f - p->cam.elevation) / 0.85f, 0.0f, 1.0f);
        float open = p->stack_gap * t * t * (3.0f - 2.0f * t);
        p->cam.gap = (dy < 0.0f) ? fmaxf(p->cam.gap, open) : fminf(p->cam.gap, fmaxf(open, 0.0f));
    }
    double now = dw_platform_monotonic_seconds();
    float dt = dw_clampf((float)(now - p->last_move), 0.002f, 0.1f);
    p->last_move = now;
    p->spin += (dw_clampf(turn / dt, -6.0f, 6.0f) - p->spin) * 0.35f;
}

/* Folder one level below the open one that holds this block. */
static DwNodeId ui_platters_top_folder(const DwUiApp *app, uint32_t tile) {
    const DwPlatterScene *s = &app->plat.scene;
    DwNodeId id = s->regions[s->tiles[tile].top].node;
    if (id == app->zoom_root) {
        id = s->tiles[tile].node; /* A small folder without a column of its own */
    }
    if (id == app->zoom_root) {
        return DW_NODE_NONE;
    }
    return ((dw_tree_flags(&app->tree, id) & DW_FLAG_DIR) != 0u) ? id : DW_NODE_NONE;
}

static void ui_platters_release(DwUiApp *app, float mx, float my) {
    DwPlattersUi *p = &app->plat;
    if (!p->pressed) {
        return;
    }
    p->pressed = false;
    if (p->dragged) {
        p->dragged = false;
        if (dw_platform_monotonic_seconds() - p->last_move > 0.06) {
            p->spin = 0.0f; /* The pointer rested before letting go */
        }
        ui_update_hover_state(app);
        return;
    }
    p->spin = 0.0f;
    uint32_t tile = ui_platters_hot_tile(app, mx, my, NULL);
    if (tile == DW_PLATTER_TILE_NONE) {
        if (p->press_clicks >= 2) {
            ui_platters_reset(p);
        }
        ui_close_popover(app);
        app->selected_node = DW_NODE_NONE;
        return;
    }
    if (p->press_clicks >= 2) {
        DwNodeId folder = ui_platters_top_folder(app, tile);
        if (folder != DW_NODE_NONE) {
            ui_zoom_to_node(app, folder);
        }
        return;
    }
    DwNodeId nid = p->scene.tiles[tile].node;
    if (nid == app->zoom_root) {
        return; /* Loose small files of the open folder itself */
    }
    ui_select_node(app, nid, true);
    ui_open_popover(app, nid, mx, my);
}

static void ui_platters_wheel(DwUiApp *app, float dy) {
    DwPlattersUi *p = &app->plat;
    DwRect in = app->reg.treemap_inner;
    p->tween = 1.0f;
    p->spin = 0.0f;
    float old = p->cam.zoom;
    float zoom = dw_clampf(old * expf(dy * 0.11f), 1.0f, 9.0f);
    /* Keep the point under the pointer in place */
    float left = ui_platters_left_w(app);
    float cx = in.x + left + (in.w - left - ui_platters_right_w(app)) * 0.5f;
    float cy = in.y + 26.0f + (in.h - 82.0f) * 0.5f;
    float f = zoom / old;
    float ox = (app->mouse_x - cx) / in.h;
    float oy = (app->mouse_y - cy) / in.h;
    float limit = (zoom - 1.0f) * 0.6f;
    p->cam.zoom = zoom;
    p->cam.pan_x = dw_clampf(ox - (ox - p->cam.pan_x) * f, -limit, limit);
    p->cam.pan_y = dw_clampf(oy - (oy - p->cam.pan_y) * f, -limit, limit);
}

static void ui_click_canvas(DwUiApp *app, float mx, float my, int clicks) {
    if (!dw_rect_contains(app->reg.treemap_inner, mx, my)) {
        return;
    }
    if (app->active_view == DW_VIEW_PLATTERS) {
        ui_platters_press(app, mx, my, clicks);
        return;
    }
    if (app->active_view == DW_VIEW_RINGS) {
        bool on_hub = false;
        int idx = ui_hit_test_rings(app, mx, my, &on_hub);
        if (on_hub) {
            ui_zoom_out(app);
            return;
        }
        if (idx >= 0 && app->ring_arcs[idx].is_other_slice) {
            DwNodeId hidden = ui_ring_largest_hidden_child(app, app->ring_arcs[idx].node_id);
            if (hidden != DW_NODE_NONE) {
                ui_select_node(app, hidden, true);
            }
            return;
        }
    }
    DwNodeId nid = ui_canvas_node_at(app, mx, my);
    if (nid == DW_NODE_NONE) {
        return;
    }
    if (clicks >= 2 && (dw_tree_flags(&app->tree, nid) & DW_FLAG_DIR) != 0u) {
        ui_zoom_to_node(app, nid);
        return;
    }
    ui_select_node(app, nid, true);
    ui_open_popover(app, nid, mx, my);
}

static void ui_run_insp_action(DwUiApp *app, int vi, DwInspAction action) {
    if (action == DW_INSP_TRASH_ALL || action == DW_INSP_DELETE_ALL) {
        ui_open_batch_group_modal(app, (uint32_t)vi, action == DW_INSP_DELETE_ALL);
        return;
    }
    if (action == DW_INSP_TOGGLE_GROUP) {
        uint16_t rule = app->qw_rows[vi].rule_id;
        app->expanded_rule_id = (app->expanded_rule_id == rule) ? DW_RULE_NONE : rule;
        app->selected_card_vis_idx = -1;
        ui_rebuild_filtered_lists(app);
        return;
    }
    if (app->active_tab == DW_TAB_WORKTREES) {
        uint32_t wi = app->filt_worktrees[vi];
        const DwWorktreeItem *wt = &app->worktrees.items[wi];
        if (action == DW_INSP_REVEAL) {
            if (ui_require_live_paths(app) && dw_platform_reveal_in_file_manager(wt->worktree_path) == DW_OK) {
                ui_show_toast(app, DW_TOAST_INFO, "Revealed In File Manager");
            }
        } else if (action == DW_INSP_COPY_CMD) {
            ui_copy_worktree_command(app, wt);
        } else if (action == DW_INSP_PRUNE) {
            ui_request_worktree_action(app, wi, DW_MODAL_PRUNE_WORKTREE);
        } else if (action == DW_INSP_TRASH_ARTIFACTS) {
            ui_request_worktree_action(app, wi, DW_MODAL_TRASH_WT_ARTIFACT);
        } else if (action == DW_INSP_DELETE_ARTIFACTS) {
            ui_request_worktree_action(app, wi, DW_MODAL_DELETE_WT_ARTIFACT);
        }
        return;
    }
    int ci = (app->active_tab == DW_TAB_QUICK_WINS) ? (int)app->qw_rows[vi].culprit_idx : -1;
    DwNodeId nid = (ci >= 0) ? app->culprits.items[ci].node_id : app->recent_items[vi].node_id;
    if (action == DW_INSP_REVEAL) {
        ui_reveal_node(app, nid);
    } else if (action == DW_INSP_COPY_CMD) {
        ui_copy_clean_command(app, ci);
    } else if (action == DW_INSP_TRASH) {
        ui_request_trash_node(app, nid, ci);
    } else if (action == DW_INSP_DELETE) {
        ui_request_delete_permanent_node(app, nid, ci);
    }
}

/* Select an inspector row and follow it in the Folder Tree. */
static void ui_select_insp_row(DwUiApp *app, int vi) {
    DwInspRow info;
    if (!ui_insp_row(app, vi, &info)) {
        return;
    }
    if (info.node_id == DW_NODE_NONE) {
        app->selected_node = DW_NODE_NONE;
        app->selected_card_vis_idx = vi;
        return;
    }
    float keep_scroll = app->scroll_y;
    ui_jump_to_card_node(app, info.node_id);
    /* Leaving the current folder rebuilds the list, so find the row again */
    app->selected_card_vis_idx = -1;
    int n = (int)ui_inspector_row_count(app);
    for (int i = 0; i < n; ++i) {
        DwInspRow other;
        if (ui_insp_row(app, i, &other) && other.node_id == info.node_id) {
            app->selected_card_vis_idx = i;
            break;
        }
    }
    app->scroll_y = keep_scroll;
    ui_update_inspector_scroll_range(app);
}

static void ui_click_inspector(DwUiApp *app, float mx, float my) {
    DwUiRegions *r = &app->reg;
    if (dw_rect_contains(r->insp_close_btn, mx, my)) {
        app->inspector_open = false;
        app->layout_dirty = true;
        return;
    }
    if (dw_rect_contains(r->scope_btn_folder, mx, my) || dw_rect_contains(r->scope_btn_disk, mx, my)) {
        app->scope_whole_disk = dw_rect_contains(r->scope_btn_disk, mx, my);
        app->scroll_y = 0.0f;
        ui_recompute_scope_stats(app);
        ui_rebuild_filtered_lists(app);
        return;
    }
    for (int i = 0; i < DW_INSP_FILTERS; ++i) {
        if (!dw_rect_contains(r->filter_pills[i], mx, my)) {
            continue;
        }
        app->active_tab = (i == DW_INSP_FILTER_RECENT) ? DW_TAB_RECENT : DW_TAB_QUICK_WINS;
        app->culprit_filter = (i == DW_INSP_FILTER_RECENT) ? DW_CFILT_ALL : (DwCulpritFilter)i;
        app->scroll_y = 0.0f;
        app->selected_card_vis_idx = -1;
        ui_rebuild_filtered_lists(app);
        return;
    }
    if (dw_rect_contains(r->empty_reset_btn, mx, my)) {
        ui_reset_filters(app);
        return;
    }
    if (app->max_scroll_y > 0.5f && mx >= r->scrollbar_track.x - 3.0f && dw_rect_contains(r->list_rect, mx, my)) {
        DwRect th = r->scrollbar_thumb;
        app->dragging_scrollbar = true;
        app->scrollbar_drag_offset = (my >= th.y && my < th.y + th.h) ? (my - th.y) : (th.h * 0.5f);
        return;
    }
    int vi = ui_hit_test_insp_row(app, mx, my);
    if (vi < 0) {
        return;
    }
    DwInspButton btns[DW_INSP_MAX_BUTTONS];
    const char *note = NULL;
    int n = ui_insp_buttons(app, vi, btns, &note);
    for (int i = 0; i < n; ++i) {
        if (dw_rect_contains(btns[i].rect, mx, my)) {
            ui_run_insp_action(app, vi, btns[i].action);
            return;
        }
    }
    if (app->active_tab == DW_TAB_QUICK_WINS && app->qw_rows[vi].is_group) {
        ui_run_insp_action(app, vi, DW_INSP_TOGGLE_GROUP);
        return;
    }
    ui_select_insp_row(app, vi);
}

static void ui_handle_right_click(DwUiApp *app, float mx, float my) {
    ui_close_popover(app);
    ui_set_search_focus(app, false);
    if (app->scanning || app->picker.open) {
        return;
    }
    int row = ui_hit_test_list_row(app, mx, my);
    if (row >= 0) {
        DwNodeId nid = app->list_rows[row].node_id;
        ui_select_node(app, nid, false);
        ui_open_context_menu(app, nid, -1, mx, my);
        return;
    }
    int vi = ui_hit_test_insp_row(app, mx, my);
    if (vi >= 0) {
        DwInspRow info;
        if (ui_insp_row(app, vi, &info) && info.node_id != DW_NODE_NONE) {
            app->selected_card_vis_idx = vi;
            ui_select_node(app, info.node_id, true);
            ui_open_context_menu(app, info.node_id, -1, mx, my);
        }
        return;
    }
    DwNodeId nid = ui_canvas_node_at(app, mx, my);
    if (nid != DW_NODE_NONE && nid != 0u) {
        ui_select_node(app, nid, true);
        ui_open_context_menu(app, nid, -1, mx, my);
    }
}

static void ui_handle_mouse_down(DwUiApp *app, const SDL_MouseButtonEvent *ev) {
    float mx = ev->x;
    float my = ev->y;
    app->mouse_x = mx;
    app->mouse_y = my;
    ui_compute_regions(app);

    /* The confirmation modal intercepts all mouse input */
    if (app->modal.kind != DW_MODAL_NONE) {
        if (ev->button == SDL_BUTTON_LEFT) {
            if (dw_rect_contains(app->modal.cancel_rect, mx, my) ||
                !dw_rect_contains(app->modal.card_rect, mx, my)) {
                ui_close_modal(app);
            } else if (app->modal.is_permanent &&
                       app->modal.trash_alt_rect.w > 0.0f &&
                       dw_rect_contains(app->modal.trash_alt_rect, mx, my)) {
                ui_modal_trash_instead(app);
            } else if (dw_rect_contains(app->modal.confirm_rect, mx, my)) {
                ui_confirm_modal(app);
            }
        }
        return;
    }
    if (app->ctx_menu.open) {
        if (ev->button == SDL_BUTTON_LEFT) {
            ui_handle_context_menu_click(app, mx, my);
            return;
        }
        app->ctx_menu.open = false;
    }
    if (ev->button == SDL_BUTTON_X1) {
        ui_nav_step(app, -1);
        return;
    }
    if (ev->button == SDL_BUTTON_X2) {
        ui_nav_step(app, 1);
        return;
    }
    if (ev->button == SDL_BUTTON_RIGHT) {
        ui_handle_right_click(app, mx, my);
        return;
    }
    if (ev->button != SDL_BUTTON_LEFT) {
        return;
    }

    if (app->popover.open) {
        if (dw_rect_contains(app->popover.card_rect, mx, my)) {
            ui_handle_popover_click(app, mx, my);
            return;
        }
        /*
         * A click on another block moves the popover there; a click on the same block dismisses it.
         * The first click of a double-click opened this popover, so the second one still zooms.
         */
        DwNodeId shown = app->popover.node_id;
        bool platters = app->active_view == DW_VIEW_PLATTERS && ev->clicks >= 2;
        if (!platters && ui_canvas_node_at(app, mx, my) == shown) {
            if (ev->clicks >= 2 && app->popover.is_dir) {
                ui_zoom_to_node(app, shown);
            } else if (ev->clicks < 2) {
                ui_close_popover(app);
            }
            return;
        }
        ui_close_popover(app);
    }

    if (ui_click_toolbar(app, mx, my)) {
        if (!dw_rect_contains(app->reg.search_box, mx, my)) {
            ui_set_search_focus(app, false);
        }
        return;
    }
    ui_set_search_focus(app, false);
    if (app->picker.open) {
        ui_picker_click(app, mx, my, ev->clicks);
        return;
    }
    if (app->scanning) {
        if (dw_rect_contains(app->reg.scan_cancel_btn, mx, my) && app->scanner != NULL) {
            dw_scan_cancel(app->scanner);
        }
        return;
    }
    if (ui_click_folder_tree(app, mx, my, ev->clicks) || ui_click_lens_bar(app, mx, my)) {
        return;
    }
    if (app->reg.show_inspector) {
        ui_click_inspector(app, mx, my);
    } else if (ui_canvas_visible(app)) {
        ui_click_canvas(app, mx, my, ev->clicks);
    }
}

static void ui_handle_mouse_wheel(DwUiApp *app, const SDL_MouseWheelEvent *ev) {
    if (app->modal.kind != DW_MODAL_NONE || app->ctx_menu.open || app->scanning || app->picker.open) {
        return;
    }
    float dy = ev->y;
    if (ev->direction == SDL_MOUSEWHEEL_FLIPPED) {
        dy = -dy;
    }
    if (dw_rect_contains(app->reg.tree_pane, app->mouse_x, app->mouse_y)) {
        app->list_scroll_y = dw_clampf(app->list_scroll_y - dy * 42.0f, 0.0f, app->list_max_scroll_y);
    } else if (dw_rect_contains(app->reg.list_rect, app->mouse_x, app->mouse_y)) {
        app->scroll_y = dw_clampf(app->scroll_y - dy * 42.0f, 0.0f, app->max_scroll_y);
    } else if (app->active_view == DW_VIEW_PLATTERS && ui_canvas_visible(app) &&
               dw_rect_contains(app->reg.treemap_inner, app->mouse_x, app->mouse_y) &&
               !(app->popover.open && dw_rect_contains(app->popover.card_rect, app->mouse_x, app->mouse_y))) {
        ui_close_popover(app);
        ui_platters_wheel(app, dy);
    } else {
        return;
    }
    ui_update_hover_state(app);
}

static void ui_tree_select_row(DwUiApp *app, int idx) {
    if (idx < 0 || idx >= (int)app->list_row_count) {
        return;
    }
    ui_close_popover(app);
    ui_select_node(app, app->list_rows[idx].node_id, false);
    ui_tree_scroll_to_row(app, idx);
}

/* Standard outline-view keys. Returns false when key is not one of them. */
static bool ui_handle_tree_key(DwUiApp *app, SDL_Keycode key) {
    if (key != SDLK_UP && key != SDLK_DOWN && key != SDLK_LEFT && key != SDLK_RIGHT) {
        return false;
    }
    int idx = ui_tree_find_row(app, app->selected_node);
    if (idx < 0) {
        idx = ui_tree_find_visible_ancestor(app, app->selected_node);
    }
    if (idx < 0) {
        ui_tree_select_row(app, 0);
        return true;
    }
    const DwListRow lr = app->list_rows[idx];
    if (key == SDLK_UP || key == SDLK_DOWN) {
        ui_tree_select_row(app, (key == SDLK_UP) ? (idx - 1) : (idx + 1));
    } else if (key == SDLK_RIGHT) {
        if (lr.has_children && !lr.expanded) {
            ui_tree_set_expanded(app, lr.node_id, true);
        } else if (lr.expanded) {
            ui_tree_select_row(app, idx + 1);
        }
    } else if (lr.expanded) {
        ui_tree_set_expanded(app, lr.node_id, false);
    } else {
        ui_tree_select_row(app, ui_tree_find_row(app, dw_tree_parent(&app->tree, lr.node_id)));
    }
    return true;
}

static bool ui_handle_inspector_key(DwUiApp *app, SDL_Keycode key) {
    int count = (int)ui_inspector_row_count(app);
    int cur = app->selected_card_vis_idx;
    if (key == SDLK_UP || key == SDLK_DOWN) {
        if (count == 0) {
            return true;
        }
        int next = (cur < 0) ? 0 : (key == SDLK_DOWN ? cur + 1 : cur - 1);
        if (next < 0 || next >= count) {
            return true;
        }
        ui_select_insp_row(app, next);
        float top = (float)app->selected_card_vis_idx * DW_INSP_ROW_H;
        float view_h = app->reg.list_rect.h;
        if (top < app->scroll_y) {
            app->scroll_y = top;
        } else if (top + DW_INSP_ROW_H > app->scroll_y + view_h) {
            app->scroll_y = top + DW_INSP_ROW_H - view_h;
        }
        ui_update_inspector_scroll_range(app);
        return true;
    }
    if (app->active_tab == DW_TAB_QUICK_WINS && cur >= 0 && cur < count && app->qw_rows[cur].is_group) {
        bool open = (app->expanded_rule_id == app->qw_rows[cur].rule_id);
        if ((key == SDLK_RIGHT && !open) || (key == SDLK_LEFT && open) || key == SDLK_RETURN) {
            ui_run_insp_action(app, cur, DW_INSP_TOGGLE_GROUP);
            app->selected_card_vis_idx = cur;
            return true;
        }
    }
    return false;
}

static void ui_handle_key_down(DwUiApp *app, const SDL_KeyboardEvent *ev) {
    SDL_Keycode key = ev->key;
    SDL_Keymod mod = ev->mod;
#if defined(__APPLE__)
    bool primary_mod = (mod & SDL_KMOD_GUI) != 0;
#else
    bool primary_mod = (mod & SDL_KMOD_CTRL) != 0;
#endif
    bool shift_mod = (mod & SDL_KMOD_SHIFT) != 0;

    /* Modal traps keyboard: Esc and Enter ALWAYS cancel (Enter NEVER confirms destructive delete). */
    if (app->modal.kind != DW_MODAL_NONE) {
        if (key == SDLK_ESCAPE || key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            ui_close_modal(app);
        }
        return;
    }

    if (primary_mod) {
        int zoom = -1;
        if (key == SDLK_EQUALS || key == SDLK_PLUS || key == SDLK_KP_PLUS) {
            zoom = app->zoom_step + 1;
        } else if (key == SDLK_MINUS || key == SDLK_KP_MINUS) {
            zoom = (app->zoom_step > 0) ? app->zoom_step - 1 : 0;
        } else if (key == SDLK_0 || key == SDLK_KP_0) {
            zoom = 0;
        }
        if (zoom >= 0) {
            if (!ev->repeat) { /* One step per key press */
                ui_set_zoom_step(app, zoom);
            }
            return;
        }
    }

    if (app->picker.open) {
        /* The view keys still work here and choose what opens after the scan */
        bool view_key = key == SDLK_G || key == SDLK_B || key == SDLK_L || key == SDLK_P || key == SDLK_M;
        if (primary_mod ? (key != SDLK_O) : (ui_picker_key(app, key) || !view_key)) {
            return;
        }
    }

    if (key == SDLK_ESCAPE) {
        if (app->ctx_menu.open) {
            app->ctx_menu.open = false;
            return;
        }
        if (app->popover.open) {
            ui_close_popover(app);
            return;
        }
        if (app->search_focused || app->search_query[0] != '\0') {
            app->search_query[0] = '\0';
            ui_set_search_focus(app, false);
            ui_rebuild_filtered_lists(app);
            app->layout_dirty = true;
            return;
        }
        if (app->inspector_open) {
            app->inspector_open = false;
            app->layout_dirty = true;
            return;
        }
        if (app->active_view == DW_VIEW_PLATTERS && app->plat.pinned >= 0) {
            app->plat.pinned = -1;
            return;
        }
        if (app->spotlight_tier >= 0 || app->spotlight_ftype >= 0) {
            app->spotlight_tier = -1;
            app->spotlight_ftype = -1;
            app->layout_dirty = true;
            return;
        }
        ui_zoom_out(app);
        return;
    }

    if (primary_mod && key == SDLK_O) {
        ui_trigger_open_folder(app);
        return;
    }

    if (app->search_focused) {
        if (key == SDLK_BACKSPACE) {
            size_t len = strlen(app->search_query);
            while (len > 0u) {
                len--;
                unsigned char ch = (unsigned char)app->search_query[len];
                app->search_query[len] = '\0';
                if ((ch & 0xC0u) != 0x80u) {
                    break;
                }
            }
            ui_rebuild_filtered_lists(app);
            app->layout_dirty = true;
        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            ui_set_search_focus(app, false);
        }
        return;
    }

    if (key == SDLK_SLASH && !primary_mod) {
        ui_set_search_focus(app, true);
        return;
    }
    if (primary_mod && (key == SDLK_LEFTBRACKET || key == SDLK_RIGHTBRACKET)) {
        ui_nav_step(app, (key == SDLK_LEFTBRACKET) ? -1 : 1);
        return;
    }
    if (!primary_mod && key >= SDLK_1 && key <= SDLK_3) {
        static const DwColorLens k_lens_keys[3] = { DW_LENS_SAFETY, DW_LENS_TIME, DW_LENS_TYPE };
        ui_set_lens(app, k_lens_keys[key - SDLK_1]);
        return;
    }
    if (!primary_mod && (key == SDLK_G || key == SDLK_B || key == SDLK_L || key == SDLK_P)) {
        ui_set_view(app, (key == SDLK_G) ? DW_VIEW_TREEMAP : ((key == SDLK_B) ? DW_VIEW_RINGS : DW_VIEW_PLATTERS));
        return;
    }
    if (!primary_mod && key == SDLK_M) {
        int at = 0;
        for (int i = 0; i < DW_VIEW_TABS; ++i) {
            at = (app->active_view == k_view_modes[i]) ? i : at;
        }
        ui_set_view(app, k_view_modes[(at + 1) % DW_VIEW_TABS]);
        return;
    }
    if (!primary_mod && app->active_view == DW_VIEW_PLATTERS && ui_canvas_visible(app) &&
        (key == SDLK_0 || key == SDLK_V)) {
        /* 0 returns to the first view, V steps through Flat, Stack and Spread */
        if (key == SDLK_0) {
            ui_platters_reset(&app->plat);
        } else {
            ui_platters_set_preset(&app->plat, (ui_platters_active_preset(&app->plat) + 1) % DW_PLAT_PRESETS);
        }
        return;
    }
    /* T steps through Cleanup, Worktrees, then back to the canvas */
    if (key == SDLK_T && !primary_mod) {
        if (!app->inspector_open) {
            ui_open_inspector(app, DW_TAB_QUICK_WINS);
        } else if (app->active_tab != DW_TAB_WORKTREES) {
            ui_open_inspector(app, DW_TAB_WORKTREES);
        } else {
            app->inspector_open = false;
            app->layout_dirty = true;
        }
        return;
    }
    if (key == SDLK_D && !primary_mod) {
        if (app->tree_initialized && !app->scanning && app->tree.has_growth_diff) {
            app->active_lens = DW_LENS_TIME;
            app->use_growth_diff = !app->use_growth_diff;
            app->layout_dirty = true;
        }
        return;
    }
    if (key == SDLK_R && !primary_mod) {
        if (!ev->repeat) {
            ui_rescan_or_cancel(app, shift_mod);
        }
        return;
    }

    if (app->reg.show_inspector && ui_handle_inspector_key(app, key)) {
        return;
    }

    DwNodeId act_node = (app->selected_node != DW_NODE_NONE) ? app->selected_node : app->hover_node;

    if (key == SDLK_F && !primary_mod) {
        if (act_node != DW_NODE_NONE) {
            ui_reveal_node(app, act_node);
        }
        return;
    }
    if (key == SDLK_SPACE && !primary_mod) {
        if (act_node != DW_NODE_NONE) {
            ui_quick_look_node(app, act_node);
        }
        return;
    }
    if (primary_mod && key == SDLK_C) {
        ui_copy_node_path(app, act_node);
        return;
    }
    /* Permanent delete shortcut: Shift+Cmd+Backspace (macOS) or Shift+Delete / Shift+Ctrl+Backspace */
    if ((shift_mod && primary_mod && key == SDLK_BACKSPACE) ||
        (shift_mod && key == SDLK_DELETE)) {
        ui_request_delete_permanent_node(app, act_node, -1);
        return;
    }
    if (primary_mod && key == SDLK_BACKSPACE) {
        ui_request_trash_node(app, act_node, -1);
        return;
    }
    if (key == SDLK_BACKSPACE && !primary_mod) {
        ui_zoom_out(app);
        return;
    }
    if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && !primary_mod) {
        if (act_node != DW_NODE_NONE) {
            ui_zoom_to_node(app, act_node);
        }
        return;
    }
    if (app->tree_initialized && !app->scanning) {
        (void)ui_handle_tree_key(app, key);
    }
}

static void ui_handle_text_input(DwUiApp *app, const SDL_TextInputEvent *ev) {
    if (!app->search_focused || app->modal.kind != DW_MODAL_NONE || ev->text == NULL) {
        return;
    }
    if (app->search_query[0] == '\0' && ev->text[0] == '/' && ev->text[1] == '\0') {
        return;
    }
    size_t cur = strlen(app->search_query);
    size_t add = strlen(ev->text);
    if (cur + add + 1u < sizeof(app->search_query)) {
        memcpy(app->search_query + cur, ev->text, add + 1u);
        ui_rebuild_filtered_lists(app);
        app->layout_dirty = true;
    }
}

/* ============================================================================
 * 18. Resource Cleanup, Screenshot Capture, And Public Entry Points
 * ============================================================================ */

static void ui_app_cleanup(DwUiApp *app) {
    if (app->open_folder_event != 0u) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == app->open_folder_event && ev.user.data1 != NULL) {
                free(ev.user.data1);
            }
        }
    }

    ui_stop_post_scan_worker(app);
    ui_cancel_and_destroy_scanner(app);
    ui_close_modal(app);

    if (app->post.mutex != NULL) {
        SDL_DestroyMutex(app->post.mutex);
        app->post.mutex = NULL;
    }
    free(app->apfs_snapshots);
    app->apfs_snapshots = NULL;
    app->apfs_snapshot_count = 0u;

    dw_culprit_list_destroy(&app->culprits);
    dw_worktree_list_destroy(&app->worktrees);
    dw_cushion_buffer_destroy(&app->cushion_buf);
    ui_platters_free_picture(&app->plat);

    if (app->tree_initialized) {
        dw_tree_destroy(&app->tree);
        app->tree_initialized = false;
    }

    free(app->qw_rows);
    free(app->recent_items);
    free(app->ring_arcs);
    free(app->list_rows);
    free(app->tree_expanded.bits);
    free(app->search_hits.bits);
    free(app->filt_worktrees);

    if (app->fonts != NULL) {
        dw_font_manager_destroy(app->fonts);
        app->fonts = NULL;
    }
    if (app->cushion_rt_tex != NULL) {
        SDL_DestroyTexture(app->cushion_rt_tex);
        app->cushion_rt_tex = NULL;
    }
    if (app->renderer != NULL) {
        SDL_DestroyRenderer(app->renderer);
        app->renderer = NULL;
    }
    if (app->window != NULL) {
        SDL_DestroyWindow(app->window);
        app->window = NULL;
    }
    SDL_Quit();
}

static void ui_apply_start_options(DwUiApp *app, const DwUiConfig *cfg) {
    /* The Folder Tree is always on screen, so the old List view opens as the Treemap */
    app->active_view = (cfg->initial_view == DW_VIEW_LIST) ? DW_VIEW_TREEMAP : cfg->initial_view;
    app->active_lens = cfg->initial_lens;
    app->age_window = cfg->initial_age_window;
    if (app->active_lens == DW_LENS_TIME && app->age_window == DW_AGE_ALL) {
        app->age_window = DW_AGE_7D;
    }
    int32_t tab = cfg->start_worktrees_tab ? DW_UI_TAB_WORKTREES : cfg->initial_tab;
    if (tab < DW_UI_TAB_QUICK_WINS || tab > DW_UI_TAB_WORKTREES) {
        tab = DW_UI_TAB_QUICK_WINS;
    }
    app->active_tab = (DwInspectorTab)tab;
    app->inspector_open = cfg->open_inspector;
}

/* Show an ncdu file in place of a scan. The tree stays read-only until a live scan replaces it. */
static bool ui_open_import(DwUiApp *app, const char *json_path) {
    if (dw_tree_init(&app->tree, json_path) != DW_OK) {
        return false;
    }
    if (dw_import_ncdu_json(json_path, &app->tree) != DW_OK || !app->tree.is_imported) {
        dw_tree_destroy(&app->tree); /* A file read halfway must not pass for a scan */
        return false;
    }
    app->tree_initialized = true;
    dw_copy_str(app->current_root_path, sizeof(app->current_root_path), app->tree.root_path);
    return true;
}

/* Largest folder three levels down, so a capture shows an expanded Folder Tree. */
static DwNodeId ui_screenshot_pick(const DwTree *tree) {
    DwNodeId cur = 0u;
    for (int level = 0; level < 3; ++level) {
        DwNodeId best = DW_NODE_NONE;
        for (DwNodeId ch = dw_tree_first_child(tree, cur); ch != DW_NODE_NONE; ch = dw_tree_next_sibling(tree, ch)) {
            if ((dw_tree_flags(tree, ch) & DW_FLAG_DIR) != 0u &&
                (best == DW_NODE_NONE || dw_tree_subtree_alloc(tree, ch) > dw_tree_subtree_alloc(tree, best))) {
                best = ch;
            }
        }
        if (best == DW_NODE_NONE) {
            break;
        }
        cur = best;
    }
    return (cur != 0u) ? cur : DW_NODE_NONE;
}

static bool ui_env_flag(const char *name) {
    const char *env = getenv(name);
    return env != NULL && env[0] == '1';
}

/* Render at the display's pixel density into a texture and save it. */
static int ui_save_screenshot(DwUiApp *app, const DwUiConfig *cfg, const float *pointer) {
    float ds = SDL_GetWindowDisplayScale(app->window);
    if (ds < 1.0f || ds > 2.0f) {
        ds = 1.0f;
    }
    int phys_w = (int)roundf((float)cfg->window_width * ds);
    int phys_h = (int)roundf((float)cfg->window_height * ds);
    SDL_Texture *target = SDL_CreateTexture(app->renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET,
                                            phys_w, phys_h);
    if (target != NULL) {
        (void)SDL_SetRenderTarget(app->renderer, target);
        app->scale = ds * app->zoom;
        (void)dw_font_manager_set_scale(app->fonts, app->scale);
    } else {
        ui_sync_window_metrics(app);
    }

    ui_render_frame(app);
    app->layout_dirty = false;
    if (pointer != NULL) {
        app->mouse_x = pointer[0];
        app->mouse_y = pointer[1];
        ui_update_hover_state(app);
    }
    ui_render_frame(app);

    SDL_Surface *surf = SDL_RenderReadPixels(app->renderer, NULL);
    if (target != NULL) {
        (void)SDL_SetRenderTarget(app->renderer, NULL);
        SDL_DestroyTexture(target);
    }
    if (surf == NULL) {
        return 1;
    }

    bool saved = false;
#if SDL_VERSION_ATLEAST(3, 4, 0)
    if (dw_ends_with_ci(cfg->screenshot_path, ".png")) {
        saved = SDL_SavePNG(surf, cfg->screenshot_path);
    } else {
        saved = SDL_SaveBMP(surf, cfg->screenshot_path);
    }
#else
    saved = SDL_SaveBMP(surf, cfg->screenshot_path);
#endif
    SDL_DestroySurface(surf);
    return saved ? 0 : 1;
}

static int ui_run_screenshot_mode(DwUiApp *app, const DwUiConfig *cfg) {
    /*
     * Capture states that otherwise need a keyboard or a pointer:
     *   DISKWHERE_SCREENSHOT_PICKER=1 (launch screen, nothing is scanned)
     *   DISKWHERE_SCREENSHOT_ZOOM=0..3 (UI size as after that many Cmd+ presses)
     *   DISKWHERE_SCREENSHOT_SELECT=/path/inside/the/scan
     *   DISKWHERE_SCREENSHOT_POPOVER=1
     *   DISKWHERE_SCREENSHOT_CAMERA=azimuth,elevation,gap,zoom (degrees, Layers only)
     *   DISKWHERE_SCREENSHOT_LAYER=1..5 (keep one layer, as after a click on its label)
     *   DISKWHERE_SCREENSHOT_POINTER=x,y (layout points, so window points divided by the zoom)
     */
    const char *env = getenv("DISKWHERE_SCREENSHOT_ZOOM");
    if (env != NULL && env[0] >= '0' && env[0] < '0' + DW_ZOOM_STEPS && env[1] == '\0') {
        app->zoom_step = env[0] - '0';
        app->zoom = k_ui_zoom[app->zoom_step];
        app->win_w = (int)ceilf((float)cfg->window_width / app->zoom - 0.01f);
        app->win_h = (int)ceilf((float)cfg->window_height / app->zoom - 0.01f);
        app->zoom_hud_until = dw_platform_monotonic_seconds() + 3600.0;
    }
    float pointer[2];
    env = getenv("DISKWHERE_SCREENSHOT_POINTER");
    bool has_pointer = env != NULL && sscanf(env, "%f,%f", &pointer[0], &pointer[1]) == 2;
    if (ui_env_flag("DISKWHERE_SCREENSHOT_PICKER")) {
        ui_picker_open(app);
        return ui_save_screenshot(app, cfg, has_pointer ? pointer : NULL);
    }

    if (cfg->import_ncdu_path != NULL && cfg->import_ncdu_path[0] != '\0') {
        if (!ui_open_import(app, cfg->import_ncdu_path)) {
            return 1;
        }
    } else {
        if (dw_tree_init(&app->tree, app->current_root_path) != DW_OK) {
            return 1;
        }
        app->tree_initialized = true;
        DwScanOptions sopts = dw_scan_options_default();
        sopts.thread_count = app->thread_count;
        sopts.use_cache = false;
        sopts.save_cache = false;
        DwError serr = dw_scan_sync(app->current_root_path, &app->tree, &sopts, &app->scan_progress);
        if (serr != DW_OK) {
            return 1;
        }
    }

    ui_begin_post_scan_analysis(app, true);

    ui_apply_start_options(app, cfg);
    app->hover_node = DW_NODE_NONE;
    app->scroll_y = 0.0f;
    app->list_scroll_y = 0.0f;
    app->toast.active = false;
    app->popover.open = false;
    app->ctx_menu.open = false;
    ui_close_modal(app);
    ui_rebuild_filtered_lists(app);

    DwNodeId pick = ui_screenshot_pick(&app->tree);
    env = getenv("DISKWHERE_SCREENSHOT_SELECT");
    DwNodeId wanted = DW_NODE_NONE;
    bool chosen = env != NULL && dw_tree_find_by_path(&app->tree, env, &wanted) == DW_OK && wanted < app->tree.count;
    if (chosen) {
        pick = wanted;
    }
    ui_compute_regions(app);
    ui_select_node(app, pick, true);
    app->layout_dirty = true;

    if (ui_env_flag("DISKWHERE_SCREENSHOT_POPOVER") && pick != DW_NODE_NONE && pick != 0u) {
        ui_open_popover(app, pick, 900.0f, 260.0f);
    } else if (app->active_view == DW_VIEW_PLATTERS && !chosen) {
        app->selected_node = DW_NODE_NONE; /* A selection dims the rest of the stack */
    }
    env = getenv("DISKWHERE_SCREENSHOT_CAMERA");
    float cam[4];
    if (env != NULL && sscanf(env, "%f,%f,%f,%f", &cam[0], &cam[1], &cam[2], &cam[3]) == 4) {
        DwPlatterCamera c = ui_platters_preset(&app->plat, 1, cam[0] * DW_PI_F / 180.0f);
        c.elevation = dw_clampf(cam[1], 0.0f, 90.0f) * DW_PI_F / 180.0f;
        c.gap = dw_clampf(cam[2], 0.0f, 1.0f);
        c.zoom = dw_clampf(cam[3], 1.0f, 9.0f);
        app->plat.opened = true;
        app->plat.cam = c;
    }
    env = getenv("DISKWHERE_SCREENSHOT_LAYER");
    if (env != NULL && env[0] >= '1' && env[0] < '1' + (int)DW_PLATTER_COUNT) {
        app->plat.pinned = env[0] - '1';
    }
    return ui_save_screenshot(app, cfg, has_pointer ? pointer : NULL);
}

DwUiConfig dw_ui_config_default(void) {
    DwUiConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.initial_view = DW_VIEW_TREEMAP;
    cfg.initial_lens = DW_LENS_TYPE;
    cfg.initial_age_window = DW_AGE_ALL;
    cfg.initial_tab = DW_UI_TAB_QUICK_WINS;
    cfg.window_width = DW_WIN_DEFAULT_W;
    cfg.window_height = DW_WIN_DEFAULT_H;
    cfg.start_worktrees_tab = false;
    cfg.auto_save_snapshot = true;
    cfg.use_cache = true;
    cfg.save_cache = true;
    return cfg;
}

int dw_ui_run(const DwUiConfig *config) {
    DwUiConfig cfg = (config != NULL) ? *config : dw_ui_config_default();
    if (cfg.window_width < DW_WIN_MIN_W) {
        cfg.window_width = (cfg.window_width > 0) ? DW_WIN_MIN_W : DW_WIN_DEFAULT_W;
    }
    if (cfg.window_height < DW_WIN_MIN_H) {
        cfg.window_height = (cfg.window_height > 0) ? DW_WIN_MIN_H : DW_WIN_DEFAULT_H;
    }

    DwUiApp *app = (DwUiApp *)calloc(1u, sizeof(DwUiApp));
    if (app == NULL) {
        return 1;
    }
    app->win_w = cfg.window_width;
    app->win_h = cfg.window_height;
    app->scale = 1.0f;
    app->zoom = 1.0f;
    app->running = true;
    app->screenshot_mode = (cfg.screenshot_path != NULL && cfg.screenshot_path[0] != '\0');
    app->auto_save_snapshot = app->screenshot_mode ? false : cfg.auto_save_snapshot;
    app->use_cache = app->screenshot_mode ? false : cfg.use_cache;
    app->save_cache = app->screenshot_mode ? false : cfg.save_cache;
    app->thread_count = cfg.thread_count;
    ui_apply_start_options(app, &cfg);
    app->hover_node = DW_NODE_NONE;
    app->selected_node = DW_NODE_NONE;
    app->cushion_hover_node = DW_NODE_NONE;
    app->cushion_sel_node = DW_NODE_NONE;
    app->popover.node_id = DW_NODE_NONE;
    app->spotlight_tier = -1;
    app->spotlight_ftype = -1;
    app->culprit_filter = DW_CFILT_ALL;
    app->expanded_rule_id = DW_RULE_NONE;
    app->hover_card_vis_idx = -1;
    app->selected_card_vis_idx = -1;
    app->hover_ring_idx = -1;
    app->hover_list_row = -1;
    app->list_sort_col = 1; /* Size descending default */
    app->list_sort_asc = false;
    app->layout_dirty = true;
    app->rings_dirty = true;
    app->list_dirty = true;

    if (dw_platform_default_scan_path(app->home_path, sizeof(app->home_path)) != DW_OK ||
        strcmp(app->home_path, "/") == 0) {
        app->home_path[0] = '\0';
    }

    if (cfg.snapshot_db_path != NULL && cfg.snapshot_db_path[0] != '\0') {
        dw_copy_str(app->snapshot_db_path, sizeof(app->snapshot_db_path), cfg.snapshot_db_path);
    }
    if (cfg.cache_dir != NULL && cfg.cache_dir[0] != '\0') {
        dw_copy_str(app->cache_dir, sizeof(app->cache_dir), cfg.cache_dir);
    }

    if (cfg.initial_path != NULL && cfg.initial_path[0] != '\0') {
        dw_copy_str(app->current_root_path, sizeof(app->current_root_path), cfg.initial_path);
    } else if (app->home_path[0] != '\0') {
        dw_copy_str(app->current_root_path, sizeof(app->current_root_path), app->home_path);
    } else {
        app->current_root_path[0] = '\0';
    }

    dw_culprit_list_init(&app->culprits);
    dw_worktree_list_init(&app->worktrees);
    dw_cushion_buffer_init(&app->cushion_buf);
    ui_platters_init(&app->plat);
    dw_worktree_list_init(&app->post.ready_worktrees);
    dw_culprit_list_init(&app->post.ready_culprits);

    (void)SDL_SetAppMetadata("DiskWhere", DISKWHERE_VERSION_STRING, "com.diskwhere.app");
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        ui_app_cleanup(app);
        free(app);
        return 1;
    }

    app->post.mutex = SDL_CreateMutex();
    if (app->post.mutex == NULL) {
        ui_app_cleanup(app);
        free(app);
        return 1;
    }

    app->open_folder_event = SDL_RegisterEvents(1);

    SDL_WindowFlags wflags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (app->screenshot_mode) {
        wflags |= SDL_WINDOW_HIDDEN;
    }
    app->window = SDL_CreateWindow("DiskWhere", app->win_w, app->win_h, wflags);
    if (app->window == NULL) {
        ui_app_cleanup(app);
        free(app);
        return 1;
    }
    (void)SDL_SetWindowMinimumSize(app->window, DW_WIN_MIN_W, DW_WIN_MIN_H);

    app->renderer = SDL_CreateRenderer(app->window, NULL);
    if (app->renderer == NULL) {
        ui_app_cleanup(app);
        free(app);
        return 1;
    }
    (void)SDL_SetRenderDrawBlendMode(app->renderer, SDL_BLENDMODE_BLEND);
    if (!app->screenshot_mode) {
        (void)SDL_SetRenderVSync(app->renderer, 1);
    }

    ui_sync_window_metrics(app);

    app->fonts = dw_font_manager_create(app->renderer, app->scale);
    if (app->fonts == NULL) {
        ui_app_cleanup(app);
        free(app);
        return 1;
    }

    if (app->screenshot_mode) {
        int rc = ui_run_screenshot_mode(app, &cfg);
        ui_app_cleanup(app);
        free(app);
        return rc;
    }

    if (cfg.import_ncdu_path != NULL && cfg.import_ncdu_path[0] != '\0') {
        if (ui_open_import(app, cfg.import_ncdu_path)) {
            ui_begin_post_scan_analysis(app, false);
        } else {
            ui_show_toast(app, DW_TOAST_ERROR, "Failed To Import ncdu JSON File");
            ui_picker_open(app);
        }
    } else if (cfg.initial_path != NULL && cfg.initial_path[0] != '\0') {
        ui_start_scan(app, app->current_root_path);
    } else {
        ui_picker_open(app);
    }

    while (app->running) {
        SDL_Event ev;
        int wait_ms = (app->scanning || app->post.running || app->toast.active || app->search_focused) ? 8 : 16;
        if (ui_platters_animating(app)) {
            wait_ms = 0; /* The display refresh paces the animation */
        }
        if (SDL_WaitEventTimeout(&ev, wait_ms)) {
            do {
                ui_event_to_layout(app, &ev);
                if (ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                    app->running = false;
                } else if (ev.type == SDL_EVENT_WINDOW_RESIZED ||
                           ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                           ev.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
                    ui_sync_window_metrics(app);
                    ui_compute_regions(app);
                    ui_rebuild_filtered_lists(app);
                } else if (ev.type == SDL_EVENT_MOUSE_MOTION) {
                    app->mouse_x = ev.motion.x;
                    app->mouse_y = ev.motion.y;
                    if (app->dragging_list_sb && app->list_max_scroll_y > 0.5f) {
                        float avail_track = app->reg.list_sb_track.h - app->reg.list_sb_thumb.h;
                        if (avail_track > 1.0f) {
                            float ty = (ev.motion.y - app->list_sb_drag_off) - app->reg.list_sb_track.y;
                            float frac = dw_clampf(ty / avail_track, 0.0f, 1.0f);
                            app->list_scroll_y = frac * app->list_max_scroll_y;
                        }
                    } else if (app->dragging_scrollbar && app->max_scroll_y > 0.5f) {
                        float avail_track = app->reg.scrollbar_track.h - app->reg.scrollbar_thumb.h;
                        if (avail_track > 1.0f) {
                            float ty = (ev.motion.y - app->scrollbar_drag_offset) - app->reg.scrollbar_track.y;
                            float frac = dw_clampf(ty / avail_track, 0.0f, 1.0f);
                            app->scroll_y = frac * app->max_scroll_y;
                        }
                    } else if (app->plat.pressed) {
                        ui_platters_drag(app, ev.motion.x, ev.motion.y);
                    } else {
                        ui_update_hover_state(app);
                    }
                } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                    ui_handle_mouse_down(app, &ev.button);
                } else if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                    if (ev.button.button == SDL_BUTTON_LEFT) {
                        app->dragging_scrollbar = false;
                        app->dragging_list_sb = false;
                        ui_platters_release(app, ev.button.x, ev.button.y);
                    }
                } else if (ev.type == SDL_EVENT_MOUSE_WHEEL) {
                    ui_handle_mouse_wheel(app, &ev.wheel);
                } else if (ev.type == SDL_EVENT_KEY_DOWN) {
                    ui_handle_key_down(app, &ev.key);
                } else if (ev.type == SDL_EVENT_TEXT_INPUT) {
                    ui_handle_text_input(app, &ev.text);
                } else if (app->open_folder_event != 0u && ev.type == app->open_folder_event) {
                    char *chosen = (char *)ev.user.data1;
                    if (chosen != NULL) {
                        ui_navigate_or_scan_path(app, chosen);
                        free(chosen);
                    }
                }
            } while (app->running && SDL_PollEvent(&ev));
        }

        if (!app->running) {
            break;
        }

        ui_poll_scan(app);
        ui_poll_post_scan(app);
        ui_render_frame(app);
        (void)SDL_RenderPresent(app->renderer);
    }

    ui_app_cleanup(app);
    free(app);
    return 0;
}
