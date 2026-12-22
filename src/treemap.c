#include "dw_treemap.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * ============================================================================
 * DiskWhere Squarified Cushion Treemap Engine, Hit Testing, and 4-Lens Colors
 * ============================================================================
 *
 * Pure ISO C17 implementation with zero SDL3 or FreeType dependencies.
 * All layouts run iteratively on an explicit BFS work queue using reusable
 * scratch buffers (no recursion, no static mutable state, TSan/ASan-clean).
 *
 * SIZING INVARIANT:
 * - Tile areas use dw_tree_subtree_alloc() (deduplicated physical bytes) by default
 *   (or dw_tree_subtree_logical() when opts->use_logical_size == true).
 * - dw_tree_subtree_private() is NEVER used for treemap tile area.
 *
 * SMALL-FILE / FOLDER REMAINDER CONTRACT:
 * - Normal tiles: is_remainder == false, collapsed_count == 0,
 *   collapsed_dir_count == 0, collapsed_bytes == 0.
 * - Grouped remainder tiles: is_remainder == true, is_group_frame == false,
 *   node_id == parent_dir_id, collapsed_count == exact uint32_t collapsed file count,
 *   collapsed_dir_count == exact uint32_t collapsed sibling folder count (when
 *   directories dominate the remainder; 0 for pure-file or file-dominated remainders),
 *   and collapsed_bytes == exact uint64_t bytes covered by the remainder tile.
 */

/* --------------------------------------------------------------------------
 * Internal scalar and color math helpers
 * -------------------------------------------------------------------------- */

typedef struct DwRgbF {
    float r;
    float g;
    float b;
} DwRgbF;

static inline float dw_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline DwRgbF dw_rgb_from_u8(uint8_t r, uint8_t g, uint8_t b) {
    DwRgbF c;
    c.r = (float)r / 255.0f;
    c.g = (float)g / 255.0f;
    c.b = (float)b / 255.0f;
    return c;
}

static inline DwRgbF dw_rgb_lerp(DwRgbF a, DwRgbF b, float t) {
    float u = dw_clampf(t, 0.0f, 1.0f);
    DwRgbF out;
    out.r = a.r + u * (b.r - a.r);
    out.g = a.g + u * (b.g - a.g);
    out.b = a.b + u * (b.b - a.b);
    return out;
}

static inline DwColorRgba dw_rgba_pack(DwRgbF c, uint8_t alpha) {
    DwColorRgba out;
    out.r = (uint8_t)(dw_clampf(c.r, 0.0f, 1.0f) * 255.0f + 0.5f);
    out.g = (uint8_t)(dw_clampf(c.g, 0.0f, 1.0f) * 255.0f + 0.5f);
    out.b = (uint8_t)(dw_clampf(c.b, 0.0f, 1.0f) * 255.0f + 0.5f);
    out.a = alpha;
    return out;
}

/* Spotlight dimming blended over v2 recessed treemap well (#0B0E14). */
static DwRgbF dw_apply_spotlight_dim(DwRgbF c) {
    const float bg_r = 0.0431f;
    const float bg_g = 0.0549f;
    const float bg_b = 0.0784f;
    float gray = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    float dr = (gray + 0.22f * (c.r - gray)) * 0.42f;
    float dg = (gray + 0.22f * (c.g - gray)) * 0.42f;
    float db = (gray + 0.22f * (c.b - gray)) * 0.42f;
    DwRgbF out;
    out.r = dw_clampf(bg_r + 0.60f * (dr - bg_r), 0.0f, 1.0f);
    out.g = dw_clampf(bg_g + 0.60f * (dg - bg_g), 0.0f, 1.0f);
    out.b = dw_clampf(bg_b + 0.60f * (db - bg_b), 0.0f, 1.0f);
    return out;
}

/* Exact depth shading and deterministic sibling separation from DESIGN_SPEC.md Section 3.2. */
static DwRgbF dw_apply_depth_and_sibling_shading(DwRgbF base,
                                                 DwNodeId node_id,
                                                 uint16_t rel_depth) {
    uint16_t clamped_depth = (rel_depth > 6u) ? 6u : rel_depth;
    float depth_mult = 1.0f - 0.042f * (float)clamped_depth;
    uint32_t h = (node_id * 2654435761u) >> 28;
    float sibling_jitter = ((float)h - 7.5f) * 0.004f;
    float mult = dw_clampf(depth_mult + sibling_jitter, 0.68f, 1.04f);

    DwRgbF out;
    out.r = dw_clampf(base.r * mult, 0.0f, 1.0f);
    out.g = dw_clampf(base.g * mult, 0.0f, 1.0f);
    out.b = dw_clampf(base.b * mult, 0.0f, 1.0f);
    return out;
}

/* --------------------------------------------------------------------------
 * Per-node age and metric accessors
 * -------------------------------------------------------------------------- */

static int64_t dw_node_age_seconds(const DwTree *tree, DwNodeId node_id) {
    if (dw_tree_subtree_newest(tree, node_id) == 0u) {
        return 365 * 86400; /* No timestamp at all reads as old, not as hot */
    }
    return dw_tree_subtree_weighted_age(tree, node_id);
}

static uint64_t dw_node_metric_size(const DwTree *tree,
                                    DwNodeId node_id,
                                    bool use_logical) {
    if (dw_tree_is_deleted(tree, node_id)) {
        return 0u;
    }
    /* Physical deduplicated bytes by default (NEVER private bytes). */
    return use_logical ? dw_tree_subtree_logical(tree, node_id) : dw_tree_subtree_alloc(tree, node_id);
}

/* --------------------------------------------------------------------------
 * Four-lens base color engine (exact palettes from docs/DESIGN_SPEC.md)
 * -------------------------------------------------------------------------- */

static DwRgbF dw_lens_safety_color(const DwTree *tree, DwNodeId node_id) {
    uint8_t tier = dw_tree_safety_tier(tree, node_id);
    switch ((DwSafetyTier)tier) {
    case DW_SAFETY_SAFE_REGENERABLE:
        return dw_rgb_from_u8(0x1Du, 0x9Bu, 0x84u); /* #1D9B84 Safe emerald-teal */
    case DW_SAFETY_CAUTION_REDOWNLOAD:
        return dw_rgb_from_u8(0xD4u, 0x9Au, 0x2Au); /* #D49A2A Caution honey-amber */
    case DW_SAFETY_REVIEW_STATE:
        return dw_rgb_from_u8(0xC8u, 0x64u, 0x46u); /* #C86446 Review terracotta */
    case DW_SAFETY_PROTECTED_NOVEL:
    default:
        return dw_rgb_from_u8(0x38u, 0x48u, 0x63u); /* #384863 Protected basalt slate */
    }
}

static DwRgbF dw_lens_time_age_color(int64_t age_sec) {
    static const float knots[5] = {
        4.643856f,  /* log2(24 + 1)   = 24h */
        7.400879f,  /* log2(168 + 1)  = 7d  */
        9.493855f,  /* log2(720 + 1)  = 30d */
        11.077483f, /* log2(2160 + 1) = 90d */
        13.096879f  /* log2(8760 + 1) = 365d */
    };
    const DwRgbF stops[5] = {
        dw_rgb_from_u8(0xF0u, 0x56u, 0x4Au), /* #F0564A <= 24h Luminous coral */
        dw_rgb_from_u8(0xE8u, 0x8Bu, 0x38u), /* #E88B38 7d Vivid amber */
        dw_rgb_from_u8(0xD4u, 0xB2u, 0x48u), /* #D4B248 30d Honey gold */
        dw_rgb_from_u8(0x52u, 0x70u, 0x8Cu), /* #52708C 90d Cool steel */
        dw_rgb_from_u8(0x2Au, 0x36u, 0x48u)  /* #2A3648 >= 365d Deep basalt */
    };

    if (age_sec < 0) {
        age_sec = 0;
    }
    float age_hours = (float)((double)age_sec / 3600.0);

    if (age_hours <= 24.0f) {
        float boost = 1.0f;
        if (age_hours <= 2.0f) {
            boost = 1.05f;
        } else {
            boost = 1.05f - 0.05f * ((age_hours - 2.0f) / 22.0f);
        }
        DwRgbF c = stops[0];
        c.r = dw_clampf(c.r * boost, 0.0f, 1.0f);
        c.g = dw_clampf(c.g * boost, 0.0f, 1.0f);
        c.b = dw_clampf(c.b * boost, 0.0f, 1.0f);
        return c;
    }

    float t = log2f(age_hours + 1.0f);
    if (t >= knots[4]) {
        return stops[4];
    }

    for (int i = 0; i < 4; ++i) {
        if (t <= knots[i + 1]) {
            float span = knots[i + 1] - knots[i];
            float u = (span > 0.0f) ? ((t - knots[i]) / span) : 0.0f;
            return dw_rgb_lerp(stops[i], stops[i + 1], u);
        }
    }
    return stops[4];
}

static DwRgbF dw_lens_time_diff_color(int64_t delta_bytes) {
    const DwRgbF c_shrink_hi = dw_rgb_from_u8(0x24u, 0xA8u, 0x8Eu); /* #24A88E -1.0 */
    const DwRgbF c_shrink_lo = dw_rgb_from_u8(0x2Du, 0x7Bu, 0x6Eu); /* #2D7B6E -0.5 */
    const DwRgbF c_zero      = dw_rgb_from_u8(0x2Au, 0x36u, 0x48u); /* #2A3648  0.0 */
    const DwRgbF c_grow_lo   = dw_rgb_from_u8(0xC8u, 0x6Au, 0x48u); /* #C86A48 +0.5 */
    const DwRgbF c_grow_hi   = dw_rgb_from_u8(0xECu, 0x52u, 0x4Eu); /* #EC524E +1.0 */

    if (delta_bytes == 0) {
        return c_zero;
    }

    double abs_bytes = (delta_bytes < 0) ? -(double)delta_bytes : (double)delta_bytes;
    float abs_mb = (float)(abs_bytes / (1024.0 * 1024.0));
    float mag = dw_clampf(log10f(1.0f + abs_mb) / 4.0f, 0.0f, 1.0f);
    float s = (delta_bytes > 0) ? mag : -mag;

    if (s <= -0.5f) {
        return dw_rgb_lerp(c_shrink_hi, c_shrink_lo, (s + 1.0f) * 2.0f);
    }
    if (s < 0.0f) {
        return dw_rgb_lerp(c_shrink_lo, c_zero, (s + 0.5f) * 2.0f);
    }
    if (s <= 0.5f) {
        return dw_rgb_lerp(c_zero, c_grow_lo, s * 2.0f);
    }
    return dw_rgb_lerp(c_grow_lo, c_grow_hi, (s - 0.5f) * 2.0f);
}

static DwRgbF dw_lens_time_color(const DwTree *tree, DwNodeId node_id) {
    if (tree->has_growth_diff) {
        return dw_lens_time_diff_color(dw_tree_subtree_growth_delta(tree, node_id));
    }
    return dw_lens_time_age_color(dw_node_age_seconds(tree, node_id));
}

static DwRgbF dw_lens_apfs_color(const DwTree *tree, DwNodeId node_id) {
    uint32_t flags = dw_tree_flags(tree, node_id);

    /* Strict flag priority order from docs/DESIGN_SPEC.md Section 3.4. */
    if ((flags & DW_FLAG_DATALESS) != 0u) {
        return dw_rgb_from_u8(0x4Bu, 0x57u, 0x68u); /* #4B5768 Dataless iCloud */
    }
    if ((flags & (DW_FLAG_CLONE_SHARED | DW_FLAG_CLONE_PARTIAL)) != 0u) {
        return dw_rgb_from_u8(0x26u, 0x98u, 0xBAu); /* #2698BA APFS CoW Clone */
    }
    if ((flags & DW_FLAG_PURGEABLE) != 0u) {
        return dw_rgb_from_u8(0xD4u, 0x9Au, 0x2Au); /* #D49A2A Purgeable Storage */
    }
    if ((flags & (DW_FLAG_SPARSE | DW_FLAG_COMPRESSED)) != 0u) {
        return dw_rgb_from_u8(0x86u, 0x6Bu, 0xC4u); /* #866BC4 Sparse Or Compressed */
    }
    if ((flags & DW_FLAG_HARDLINK_DUP) != 0u) {
        return dw_rgb_from_u8(0x3Au, 0x7Cu, 0x96u); /* #3A7C96 Hardlink Alias */
    }

    /*
     * Surface primary copies of deduplicated APFS CoW clones and hardlinks
     * (whose duplicate siblings carry alloc_size == 0 and thus 0 px area in
     * Physical Size mode) as well as majority-shared directories: when physical
     * allocation exceeds immediately reclaimable private bytes, blocks are shared.
     */
    bool is_dir = (flags & DW_FLAG_DIR) != 0u;
    if (!is_dir) {
        {
            uint64_t alloc = dw_tree_subtree_alloc(tree, node_id);
            uint64_t priv = dw_tree_subtree_private(tree, node_id);
            if (alloc > 0u && priv < alloc) {
                return dw_rgb_from_u8(0x26u, 0x98u, 0xBAu); /* #2698BA APFS Shared Blocks */
            }
        }
    } else {
        {
            uint64_t sub_alloc = dw_tree_subtree_alloc(tree, node_id);
            uint64_t sub_priv = dw_tree_subtree_private(tree, node_id);
            if (sub_alloc > 0u && sub_priv < sub_alloc && (sub_alloc - sub_priv) > sub_priv) {
                return dw_rgb_from_u8(0x26u, 0x98u, 0xBAu); /* #2698BA Majority Shared Dir */
            }
        }
    }

    return dw_rgb_from_u8(0x33u, 0x41u, 0x56u);     /* #334156 Unique Physical */
}

static DwRgbF dw_lens_type_color(const DwTree *tree, DwNodeId node_id) {
    uint8_t ftype = dw_tree_dominant_type(tree, node_id);
    switch ((DwFileTypeGroup)ftype) {
    case DW_FTYPE_CODE:
        return dw_rgb_from_u8(0x3Eu, 0x82u, 0xB3u); /* #3E82B3 Code */
    case DW_FTYPE_BINARY:
        return dw_rgb_from_u8(0x69u, 0x70u, 0xB5u); /* #6970B5 Binaries And Libs */
    case DW_FTYPE_MEDIA:
        return dw_rgb_from_u8(0xB5u, 0x5Eu, 0x7Bu); /* #B55E7B Media */
    case DW_FTYPE_ARCHIVE:
        return dw_rgb_from_u8(0xC2u, 0x8Bu, 0x3Cu); /* #C28B3C Archives And VMs */
    case DW_FTYPE_DATABASE:
        return dw_rgb_from_u8(0x38u, 0x96u, 0x85u); /* #389685 Databases And Logs */
    case DW_FTYPE_MODEL:
        return dw_rgb_from_u8(0x8Eu, 0x63u, 0xB8u); /* #8E63B8 Models And Weights */
    case DW_FTYPE_DOCS:
        return dw_rgb_from_u8(0x6Du, 0x94u, 0x58u); /* #6D9458 Documents */
    case DW_FTYPE_OTHER:
    default:
        return dw_rgb_from_u8(0x48u, 0x55u, 0x69u); /* #485569 Other */
    }
}

static DwColorRgba dw_compute_node_color(const DwTree *tree,
                                         DwNodeId node_id,
                                         DwColorLens lens,
                                         DwAgeWindow age_window,
                                         uint16_t rel_depth,
                                         bool extra_dim,
                                         bool *out_dimmed) {
    if (!tree || node_id >= tree->count) {
        if (out_dimmed != NULL) {
            *out_dimmed = false;
        }
        DwColorRgba fallback = { 0x3Du, 0x4Eu, 0x6Eu, 0xFFu };
        return fallback;
    }

    DwRgbF base;
    switch (lens) {
    case DW_LENS_TIME:
        base = dw_lens_time_color(tree, node_id);
        break;
    case DW_LENS_APFS:
        base = dw_lens_apfs_color(tree, node_id);
        break;
    case DW_LENS_TYPE:
        base = dw_lens_type_color(tree, node_id);
        break;
    case DW_LENS_SAFETY:
    default:
        base = dw_lens_safety_color(tree, node_id);
        break;
    }

    DwRgbF shaded = dw_apply_depth_and_sibling_shading(base, node_id, rel_depth);

    bool age_dimmed = !dw_tree_in_window(tree, node_id, age_window);
    bool dimmed = age_dimmed || extra_dim;
    if (out_dimmed != NULL) {
        *out_dimmed = dimmed;
    }

    if (dimmed) {
        shaded = dw_apply_spotlight_dim(shaded);
    }

    return dw_rgba_pack(shaded, 0xFFu);
}

/* --------------------------------------------------------------------------
 * Case-insensitive search filter matching (iterative, cycle-safe)
 * -------------------------------------------------------------------------- */

static inline unsigned char dw_ascii_lower(unsigned char c) {
    if (c >= (unsigned char)'A' && c <= (unsigned char)'Z') {
        return (unsigned char)(c + ((unsigned char)'a' - (unsigned char)'A'));
    }
    return c;
}

static bool dw_ascii_contains_ci(const char *haystack,
                                 size_t hay_len,
                                 const char *needle,
                                 size_t needle_len) {
    if (needle_len == 0u) {
        return true;
    }
    if (!haystack || !needle || hay_len < needle_len) {
        return false;
    }
    unsigned char first = dw_ascii_lower((unsigned char)needle[0]);
    size_t limit = hay_len - needle_len;
    for (size_t i = 0u; i <= limit; ++i) {
        if (dw_ascii_lower((unsigned char)haystack[i]) != first) {
            continue;
        }
        size_t j = 1u;
        while (j < needle_len &&
               dw_ascii_lower((unsigned char)haystack[i + j]) ==
                   dw_ascii_lower((unsigned char)needle[j])) {
            ++j;
        }
        if (j == needle_len) {
            return true;
        }
    }
    return false;
}

static void dw_node_name_slice(const DwTree *tree,
                               DwNodeId node_id,
                               const char **out_ptr,
                               size_t *out_len) {
    *out_ptr = dw_tree_node_name(tree, node_id);
    *out_len = strlen(*out_ptr);
}

/*
 * Two-bit-per-node search index for the active zoom subtree:
 *   bit 0 (0x1): this node OR a descendant matched the filter
 *   bit 1 (0x2): this node's own path matched (so its entire subtree matches)
 */
typedef struct DwSearchIndex {
    uint8_t *bits;
    size_t byte_len;
    bool active;
    bool root_all_matched;
} DwSearchIndex;

static inline bool dw_search_get_any(const DwSearchIndex *idx, DwNodeId id) {
    if (!idx->bits) return false;
    size_t bit = (size_t)id * 2u;
    return (((unsigned int)idx->bits[bit >> 3] >> (bit & 7u)) & 1u) != 0u;
}

static inline bool dw_search_get_self(const DwSearchIndex *idx, DwNodeId id) {
    if (!idx->bits) return false;
    size_t bit = (size_t)id * 2u + 1u;
    return (((unsigned int)idx->bits[bit >> 3] >> (bit & 7u)) & 1u) != 0u;
}

static inline void dw_search_set_any(DwSearchIndex *idx, DwNodeId id) {
    size_t bit = (size_t)id * 2u;
    idx->bits[bit >> 3] = (uint8_t)(idx->bits[bit >> 3] | (1u << (bit & 7u)));
}

static inline void dw_search_set_self(DwSearchIndex *idx, DwNodeId id) {
    size_t bit = (size_t)id * 2u + 1u;
    idx->bits[bit >> 3] = (uint8_t)(idx->bits[bit >> 3] | (1u << (bit & 7u)));
}

static void dw_search_index_destroy(DwSearchIndex *idx) {
    free(idx->bits);
    idx->bits = NULL;
    idx->byte_len = 0u;
    idx->active = false;
    idx->root_all_matched = false;
}

static bool dw_path_buf_append(char **buf,
                               size_t *cap,
                               size_t *len,
                               const char *seg,
                               size_t seg_len) {
    if (seg_len == 0u) {
        return true;
    }
    bool need_sep = (*len > 0u) && ((*buf)[*len - 1u] != '/');
    size_t add = seg_len + (need_sep ? 1u : 0u);
    if (*len + add + 1u > *cap) {
        size_t new_cap = (*cap == 0u) ? 512u : *cap;
        while (new_cap < *len + add + 1u) {
            if (new_cap > (SIZE_MAX / 2u)) {
                return false;
            }
            new_cap *= 2u;
        }
        char *nb = (char *)realloc(*buf, new_cap);
        if (!nb) {
            return false;
        }
        *buf = nb;
        *cap = new_cap;
    }
    if (need_sep) {
        (*buf)[(*len)++] = '/';
    }
    memcpy(*buf + *len, seg, seg_len);
    *len += seg_len;
    (*buf)[*len] = '\0';
    return true;
}

/* Build the path string of root_node_id for initial prefix matching. */
static bool dw_build_node_prefix_path(const DwTree *tree,
                                      DwNodeId target,
                                      char **out_buf,
                                      size_t *out_cap,
                                      size_t *out_len) {
    *out_len = 0u;
    size_t root_len = strlen(tree->root_path);
    if (root_len > 0u) {
        if (!dw_path_buf_append(out_buf, out_cap, out_len, tree->root_path, root_len)) {
            return false;
        }
    } else if (tree->count > 0u) {
        const char *rn = NULL;
        size_t rnl = 0u;
        dw_node_name_slice(tree, 0u, &rn, &rnl);
        if (rnl > 0u && !dw_path_buf_append(out_buf, out_cap, out_len, rn, rnl)) {
            return false;
        }
    }

    if (target == 0u) {
        return true;
    }

    /* Collect ancestor chain from target up to node 0 iteratively. */
    DwNodeId inline_chain[64];
    DwNodeId *chain = inline_chain;
    size_t chain_cap = 64u;
    size_t chain_len = 0u;

    DwNodeId cur = target;
    uint32_t guard = 0u;
    while (cur != 0u && cur != DW_NODE_NONE && cur < tree->count && guard < tree->count) {
        if (chain_len == chain_cap) {
            size_t new_cap = chain_cap * 2u;
            DwNodeId *nc = (chain == inline_chain)
                               ? (DwNodeId *)malloc(new_cap * sizeof(DwNodeId))
                               : (DwNodeId *)realloc(chain, new_cap * sizeof(DwNodeId));
            if (!nc) {
                if (chain != inline_chain) free(chain);
                return false;
            }
            if (chain == inline_chain) {
                memcpy(nc, inline_chain, chain_len * sizeof(DwNodeId));
            }
            chain = nc;
            chain_cap = new_cap;
        }
        chain[chain_len++] = cur;
        cur = dw_tree_parent(tree, cur);
        ++guard;
    }

    bool ok = true;
    for (size_t i = chain_len; i > 0u; --i) {
        const char *seg = NULL;
        size_t seg_len = 0u;
        dw_node_name_slice(tree, chain[i - 1u], &seg, &seg_len);
        if (!dw_path_buf_append(out_buf, out_cap, out_len, seg, seg_len)) {
            ok = false;
            break;
        }
    }

    if (chain != inline_chain) {
        free(chain);
    }
    return ok;
}

typedef struct DwSearchFrame {
    DwNodeId node_id;
    DwNodeId next_child;
    size_t prev_path_len;
} DwSearchFrame;

static DwError dw_search_index_build(const DwTree *tree,
                                     DwNodeId root_node_id,
                                     const char *filter,
                                     DwSearchIndex *out_idx) {
    memset(out_idx, 0, sizeof(*out_idx));
    if (!filter || filter[0] == '\0') {
        return DW_OK;
    }

    size_t filter_len = strlen(filter);
    out_idx->active = true;

    /* Normalize a copy of filter if it contains backslashes so path separators match. */

    char *norm_heap = NULL;
    const char *needle = filter;
    bool has_sep = strchr(filter, '/') != NULL;
#if defined(_WIN32)
    char norm_inline[128];
    bool has_backslash = false;
    for (size_t i = 0u; i < filter_len; ++i) {
        if (filter[i] == '\\') {
            has_sep = true;
            has_backslash = true;
        }
    }
    if (has_backslash) {
        char *dst = norm_inline;
        if (filter_len + 1u > sizeof(norm_inline)) {
            norm_heap = (char *)malloc(filter_len + 1u);
            if (!norm_heap) {
                return DW_ERR_OOM;
            }
            dst = norm_heap;
        }
        for (size_t i = 0u; i < filter_len; ++i) {
            dst[i] = (filter[i] == '\\') ? '/' : filter[i];
        }
        dst[filter_len] = '\0';
        needle = dst;
    }
#endif

    char *path_buf = NULL;
    size_t path_cap = 0u;
    size_t path_len = 0u;
    if (!dw_build_node_prefix_path(tree, root_node_id, &path_buf, &path_cap, &path_len)) {
        free(norm_heap);
        free(path_buf);
        return DW_ERR_OOM;
    }

    /* Fast path: if root_node_id's own full path already matches, every tile matches. */
    if (dw_ascii_contains_ci(path_buf, path_len, needle, filter_len)) {
        out_idx->root_all_matched = true;
        free(norm_heap);
        free(path_buf);
        return DW_OK;
    }

    size_t total_bits = (size_t)tree->count * 2u;
    size_t byte_len = (total_bits + 7u) / 8u;
    out_idx->bits = (uint8_t *)calloc(byte_len > 0u ? byte_len : 1u, 1u);
    if (!out_idx->bits) {
        free(norm_heap);
        free(path_buf);
        return DW_ERR_OOM;
    }
    out_idx->byte_len = byte_len;

    DwSearchFrame inline_stack[128];
    DwSearchFrame *stack = inline_stack;
    size_t stack_cap = 128u;
    size_t stack_len = 0u;

    stack[stack_len].node_id = root_node_id;
    stack[stack_len].next_child = dw_tree_first_child(tree, root_node_id);
    stack[stack_len].prev_path_len = path_len;
    stack_len++;

    DwError err = DW_OK;
    uint32_t visits = 0u;

    while (stack_len > 0u) {
        DwSearchFrame *top = &stack[stack_len - 1u];
        DwNodeId child = top->next_child;

        if (child == DW_NODE_NONE || child >= tree->count || visits >= tree->count) {
            path_len = top->prev_path_len;
            if (path_buf && path_len < path_cap) {
                path_buf[path_len] = '\0';
            }
            stack_len--;
            continue;
        }

        top->next_child = dw_tree_next_sibling(tree, child);
        visits++;

        if (dw_tree_is_deleted(tree, child)) {
            continue;
        }

        const char *cname = NULL;
        size_t clen = 0u;
        dw_node_name_slice(tree, child, &cname, &clen);

        size_t saved_len = path_len;
        bool matched = false;
        if (!has_sep) {
            matched = dw_ascii_contains_ci(cname, clen, needle, filter_len);
        } else {
            if (!dw_path_buf_append(&path_buf, &path_cap, &path_len, cname, clen)) {
                err = DW_ERR_OOM;
                break;
            }
            matched = dw_ascii_contains_ci(path_buf, path_len, needle, filter_len);
        }

        if (matched) {
            dw_search_set_self(out_idx, child);
            dw_search_set_any(out_idx, child);
            /* Propagate descendant-match bit up the current DFS stack. */
            for (size_t s = stack_len; s > 0u; --s) {
                DwNodeId anc = stack[s - 1u].node_id;
                if (dw_search_get_any(out_idx, anc)) {
                    break;
                }
                dw_search_set_any(out_idx, anc);
            }
            /* Restore path buffer; no need to descend since entire subtree matches. */
            path_len = saved_len;
            if (path_buf && path_len < path_cap) {
                path_buf[path_len] = '\0';
            }
            continue;
        }

        bool is_dir = dw_tree_is_dir(tree, child);
        DwNodeId first_grandchild = dw_tree_first_child(tree, child);
        if (is_dir && first_grandchild != DW_NODE_NONE && first_grandchild < tree->count &&
            stack_len < tree->count) {
            if (stack_len == stack_cap) {
                if (stack_cap > (SIZE_MAX / 2u / sizeof(DwSearchFrame))) {
                    err = DW_ERR_OOM;
                    break;
                }
                size_t new_cap = stack_cap * 2u;
                DwSearchFrame *ns = (stack == inline_stack)
                                        ? (DwSearchFrame *)malloc(new_cap * sizeof(DwSearchFrame))
                                        : (DwSearchFrame *)realloc(stack, new_cap * sizeof(DwSearchFrame));
                if (!ns) {
                    err = DW_ERR_OOM;
                    break;
                }
                if (stack == inline_stack) {
                    memcpy(ns, inline_stack, stack_len * sizeof(DwSearchFrame));
                }
                stack = ns;
                stack_cap = new_cap;
            }
            stack[stack_len].node_id = child;
            stack[stack_len].next_child = first_grandchild;
            stack[stack_len].prev_path_len = saved_len;
            stack_len++;
        } else {
            path_len = saved_len;
            if (path_buf && path_len < path_cap) {
                path_buf[path_len] = '\0';
            }
        }
    }

    if (stack != inline_stack) {
        free(stack);
    }
    free(norm_heap);
    free(path_buf);
    if (err != DW_OK) {
        dw_search_index_destroy(out_idx);
    }
    return err;
}

/* --------------------------------------------------------------------------
 * Reusable layout scratch buffers (children sorter + iterative BFS queue)
 * -------------------------------------------------------------------------- */

typedef struct DwChildEntry {
    DwNodeId id;
    uint64_t size;
} DwChildEntry;

typedef struct DwLayoutJob {
    DwNodeId dir_id;
    DwRect rect;
    uint32_t frame_tile_idx; /* UINT32_MAX for zoom root */
    uint16_t child_depth;
    bool ancestor_matched;
    float parent_dx;
    float parent_dy;
} DwLayoutJob;

static int dw_child_cmp_desc(const void *a, const void *b) {
    const DwChildEntry *ca = (const DwChildEntry *)a;
    const DwChildEntry *cb = (const DwChildEntry *)b;
    if (ca->size > cb->size) return -1;
    if (ca->size < cb->size) return 1;
    if (ca->id < cb->id) return -1;
    if (ca->id > cb->id) return 1;
    return 0;
}

static DwError dw_ensure_tile_capacity(DwTreemapLayout *layout,
                                       uint32_t needed,
                                       uint32_t max_tiles) {
    if (needed <= layout->capacity) {
        return DW_OK;
    }
    uint32_t new_cap = (layout->capacity == 0u) ? 256u : layout->capacity;
    while (new_cap < needed) {
        if (new_cap >= max_tiles) {
            new_cap = max_tiles;
            break;
        }
        if (new_cap > (UINT32_MAX / 2u)) {
            new_cap = needed;
            break;
        }
        new_cap *= 2u;
    }
    if (new_cap > max_tiles) {
        new_cap = max_tiles;
    }
    if (new_cap < needed) {
        return DW_ERR_FULL;
    }
    DwTreemapTile *nt = (DwTreemapTile *)realloc(
        layout->tiles, (size_t)new_cap * sizeof(DwTreemapTile));
    if (!nt) {
        return DW_ERR_OOM;
    }
    layout->tiles = nt;
    layout->capacity = new_cap;
    return DW_OK;
}

/* Bruls-Huizing-van Wijk worst aspect ratio for a descending-sorted candidate row. */
static inline double dw_squarify_worst(double max_area,
                                       double min_area,
                                       double row_area,
                                       double side) {
    double s2 = side * side;
    double r2 = row_area * row_area;
    if (r2 <= 0.0 || s2 <= 0.0 || min_area <= 0.0) {
        return 1e30;
    }
    double w1 = (s2 * max_area) / r2;
    double w2 = r2 / (s2 * min_area);
    return (w1 > w2) ? w1 : w2;
}

static bool dw_frame_has_header(DwRect frame_rect,
                                uint16_t depth,
                                float group_header_px) {
    if (group_header_px <= 0.0f) {
        return false;
    }
    if (depth == 0u) {
        return (frame_rect.w >= 84.0f) && (frame_rect.h >= 44.0f);
    }
    if (depth == 1u) {
        return (frame_rect.w >= 110.0f) && (frame_rect.h >= 52.0f);
    }
    return false;
}

static DwRect dw_inset_tile_rect(DwRect raw, uint16_t depth, float pad_px) {
    if (pad_px <= 0.0f) {
        return raw;
    }

    float inset = 0.0f;
    if (depth == 0u) {
        /* Depth 0: crisp 4px inter-group spacing (2px per side) on normal frames. */
        if (raw.w >= 14.0f && raw.h >= 14.0f) {
            inset = 2.0f * pad_px;
        } else if (raw.w >= 8.0f && raw.h >= 8.0f) {
            inset = 1.0f * pad_px;
        } else if (raw.w >= 4.0f && raw.h >= 4.0f) {
            inset = 0.5f * pad_px;
        }
    } else {
        /* Depth 1+: 1px logical seam (0.5px per side), tightening for small tiles. */
        float min_wh = (raw.w < raw.h) ? raw.w : raw.h;
        if (min_wh >= 4.0f) {
            inset = 0.5f * pad_px;
        } else if (min_wh >= 2.5f) {
            inset = 0.25f * pad_px;
        }
    }

    if (inset <= 0.0f) {
        return raw;
    }
    /* Never collapse width or height below 1px. */
    float max_ix = (raw.w > 1.0f) ? ((raw.w - 1.0f) * 0.5f) : 0.0f;
    float max_iy = (raw.h > 1.0f) ? ((raw.h - 1.0f) * 0.5f) : 0.0f;
    float ix = (inset < max_ix) ? inset : max_ix;
    float iy = (inset < max_iy) ? inset : max_iy;

    DwRect out;
    out.x = raw.x + ix;
    out.y = raw.y + iy;
    out.w = raw.w - 2.0f * ix;
    out.h = raw.h - 2.0f * iy;
    return out;
}

/* Compute inner child bounds inside a directory container tile, reserving v2 headers. */
static DwRect dw_directory_inner_rect(DwRect frame_rect,
                                      uint16_t depth,
                                      float pad_px,
                                      float group_header_px) {
    float pad = (pad_px > 0.0f) ? pad_px : 0.0f;
    float side_inset = 0.0f;
    float top_inset = 0.0f;
    bool has_header = dw_frame_has_header(frame_rect, depth, group_header_px);

    if (depth == 0u) {
        float header_h = has_header ? group_header_px : 0.0f;
        side_inset = 2.0f * pad;
        top_inset = has_header ? (header_h + pad) : (2.0f * pad);
    } else if (depth == 1u) {
        float d1_hdr = (group_header_px > 4.0f) ? (group_header_px - 4.0f) : group_header_px;
        float header_h = has_header ? d1_hdr : 0.0f;
        side_inset = 1.0f * pad;
        top_inset = has_header ? (header_h + pad) : (1.0f * pad);
    } else {
        side_inset = 1.0f * pad;
        top_inset = 1.0f * pad;
    }

    DwRect inner;
    inner.x = frame_rect.x + side_inset;
    inner.y = frame_rect.y + top_inset;
    inner.w = frame_rect.w - 2.0f * side_inset;
    inner.h = frame_rect.h - top_inset - side_inset;
    if (inner.w < 0.0f) inner.w = 0.0f;
    if (inner.h < 0.0f) inner.h = 0.0f;
    return inner;
}

static float dw_compute_cushion_intensity(DwRect rect,
                                          uint16_t depth,
                                          bool is_group_frame,
                                          bool dimmed) {
    float intensity;
    if (is_group_frame) {
        intensity = 0.38f * powf(0.86f, (float)depth);
        intensity = dw_clampf(intensity, 0.20f, 0.42f);
    } else {
        intensity = powf(0.84f, (float)depth);
        intensity = dw_clampf(intensity, 0.40f, 1.00f);
        float min_wh = (rect.w < rect.h) ? rect.w : rect.h;
        if (min_wh < 8.0f) {
            intensity *= (0.55f + 0.45f * (min_wh / 8.0f));
        }
    }
    if (dimmed) {
        intensity *= 0.65f;
    }
    return dw_clampf(intensity, 0.0f, 1.0f);
}

static void dw_compute_cushion_gradient(DwRect tile_rect,
                                        DwRect parent_rect,
                                        float parent_dx,
                                        float parent_dy,
                                        float *out_dx,
                                        float *out_dy) {
    float local_dx = 0.0f;
    float local_dy = 0.0f;
    if (parent_rect.w > 0.0f) {
        float cx = tile_rect.x + tile_rect.w * 0.5f;
        float px = parent_rect.x + parent_rect.w * 0.5f;
        local_dx = dw_clampf(((cx - px) / (parent_rect.w * 0.5f)), -1.0f, 1.0f);
    }
    if (parent_rect.h > 0.0f) {
        float cy = tile_rect.y + tile_rect.h * 0.5f;
        float py = parent_rect.y + parent_rect.h * 0.5f;
        local_dy = dw_clampf(((cy - py) / (parent_rect.h * 0.5f)), -1.0f, 1.0f);
    }
    *out_dx = dw_clampf(parent_dx * 0.5f + local_dx * 0.5f, -1.0f, 1.0f);
    *out_dy = dw_clampf(parent_dy * 0.5f + local_dy * 0.5f, -1.0f, 1.0f);
}

/* --------------------------------------------------------------------------
 * Public API implementation
 * -------------------------------------------------------------------------- */

DwTreemapOptions dw_treemap_options_default(void) {
    DwTreemapOptions opts;
    opts.lens = DW_LENS_SAFETY;
    opts.age_window = DW_AGE_ALL;
    opts.use_logical_size = false;
    opts.min_tile_px = 10.0f;
    opts.padding_px = 1.0f;
    opts.group_header_px = 22.0f;
    opts.max_nest_depth = 5u;
    opts.max_tiles = 50000u;
    opts.search_filter = NULL;
    opts.hovered_node = DW_NODE_NONE;
    opts.selected_node = DW_NODE_NONE;
    return opts;
}

void dw_treemap_layout_init(DwTreemapLayout *layout) {
    if (!layout) {
        return;
    }
    layout->tiles = NULL;
    layout->count = 0u;
    layout->capacity = 0u;
    layout->root_node_id = DW_NODE_NONE;
    layout->bounds.x = 0.0f;
    layout->bounds.y = 0.0f;
    layout->bounds.w = 0.0f;
    layout->bounds.h = 0.0f;
}

void dw_treemap_layout_destroy(DwTreemapLayout *layout) {
    if (!layout) {
        return;
    }
    free(layout->tiles);
    dw_treemap_layout_init(layout);
}

DwColorRgba dw_treemap_color_for_node(const DwTree *tree,
                                      DwNodeId node_id,
                                      DwColorLens lens,
                                      DwAgeWindow age_window,
                                      uint16_t rel_depth,
                                      bool *out_dimmed) {
    return dw_compute_node_color(tree, node_id, lens, age_window, rel_depth, false, out_dimmed);
}

DwError dw_treemap_layout(const DwTree *tree,
                          DwNodeId root_node_id,
                          DwRect bounds,
                          const DwTreemapOptions *opts_in,
                          DwTreemapLayout *out_layout) {
    if (!tree || !out_layout) {
        return DW_ERR_INVALID_ARG;
    }

    out_layout->count = 0u;
    out_layout->root_node_id = root_node_id;
    out_layout->bounds = bounds;

    if (tree->count == 0u) {
        return DW_OK;
    }
    if (root_node_id >= tree->count) {
        return DW_ERR_INVALID_ARG;
    }
    if (!isfinite(bounds.x) || !isfinite(bounds.y) ||
        !isfinite(bounds.w) || !isfinite(bounds.h) ||
        bounds.w <= 0.0f || bounds.h <= 0.0f) {
        return DW_OK;
    }
    if (dw_tree_is_deleted(tree, root_node_id)) {
        return DW_OK;
    }

    DwTreemapOptions opts = (opts_in != NULL) ? *opts_in : dw_treemap_options_default();
    uint32_t max_tiles = (opts.max_tiles > 0u) ? opts.max_tiles : 50000u;
    float pad_px = (opts.padding_px > 0.0f) ? opts.padding_px : 0.0f;
    float min_dim = (opts.min_tile_px > 0.0f) ? opts.min_tile_px : 10.0f;
    /* v2 anti-noise thresholds: at default 10pt -> min_area = 160pt^2, min_dir_side = 16pt. */
    double min_area = (double)min_dim * (double)min_dim * 1.6;
    if (min_dim >= 1.5f && min_area < 4.0) {
        min_area = 4.0;
    }
    float min_subdivide_px = (min_dim * 1.6f > 3.0f) ? (min_dim * 1.6f) : 3.0f;
    /*
     * Minimum tile dimensions that ui_app.c can label directly (>= 64x32 pt).
     * When a headerless directory (Depth >= 2 or narrow Depth 0/1) cannot produce
     * any labelable child, we keep the directory itself as a crisp solid labeled
     * tile instead of shattering it into an unlabelled blank checkerboard.
     */
    float label_min_w = (min_dim >= 8.0f) ? 64.0f : 0.0f;
    float label_min_h = (min_dim >= 8.0f) ? 32.0f : 0.0f;

    /* Apply 4px outer canvas internal inset when padding is enabled and bounds permit. */
    DwRect canvas = bounds;
    if (pad_px > 0.0f) {
        float outer_inset = pad_px * 4.0f;
        if (outer_inset > 4.0f) {
            outer_inset = 4.0f;
        }
        if (canvas.w > 2.0f * outer_inset + 4.0f && canvas.h > 2.0f * outer_inset + 4.0f) {
            canvas.x += outer_inset;
            canvas.y += outer_inset;
            canvas.w -= 2.0f * outer_inset;
            canvas.h -= 2.0f * outer_inset;
        }
    }

    DwSearchIndex search_idx;
    DwError err = dw_search_index_build(tree, root_node_id, opts.search_filter, &search_idx);
    if (err != DW_OK) {
        return err;
    }

    /* Check if root itself is a file or has no children (emit single leaf tile if sized). */
    bool root_is_dir = dw_tree_is_dir(tree, root_node_id);
    bool root_has_children = root_is_dir &&
                             (dw_tree_first_child(tree, root_node_id) != DW_NODE_NONE) &&
                             (dw_tree_first_child(tree, root_node_id) < tree->count);

    if (!root_has_children) {
        uint64_t rsize = dw_node_metric_size(tree, root_node_id, opts.use_logical_size);
        if (rsize > 0u) {
            err = dw_ensure_tile_capacity(out_layout, 1u, max_tiles);
            if (err == DW_OK) {
                bool extra_dim = search_idx.active && !search_idx.root_all_matched;
                bool dimmed = false;
                DwTreemapTile *t = &out_layout->tiles[0];
                t->collapsed_bytes = 0u;
                t->rect = canvas;
                t->node_id = root_node_id;
                t->collapsed_count = 0u;
                t->collapsed_dir_count = 0u;
                t->cushion_dx = 0.0f;
                t->cushion_dy = 0.0f;
                t->cushion_intensity = dw_compute_cushion_intensity(canvas, 0u, false, dimmed);
                t->color_rgba = dw_compute_node_color(
                    tree, root_node_id, opts.lens, opts.age_window, 0u, extra_dim, &dimmed);
                t->depth = 0u;
                t->dimmed = dimmed;
                t->is_hovered = (opts.hovered_node != DW_NODE_NONE && root_node_id == opts.hovered_node);
                t->is_selected = (opts.selected_node != DW_NODE_NONE && root_node_id == opts.selected_node);
                t->is_group_frame = false;
                t->is_remainder = false;
                out_layout->count = 1u;
            }
        }
        dw_search_index_destroy(&search_idx);
        return (err == DW_ERR_FULL) ? DW_OK : err;
    }

    /* Reusable scratch buffer for sorting children (inline fast-path + heap growth). */
    DwChildEntry inline_children[256];
    DwChildEntry *children = inline_children;
    size_t children_cap = 256u;

    /* Explicit iterative BFS work queue (guarantees depth-monotonic painter's order). */
    DwLayoutJob inline_queue[256];
    DwLayoutJob *queue = inline_queue;
    size_t queue_cap = 256u;
    size_t queue_head = 0u;
    size_t queue_tail = 0u;

    queue[queue_tail].dir_id = root_node_id;
    queue[queue_tail].rect = canvas;
    queue[queue_tail].frame_tile_idx = UINT32_MAX;
    queue[queue_tail].child_depth = 0u;
    queue[queue_tail].ancestor_matched = search_idx.root_all_matched;
    queue[queue_tail].parent_dx = 0.0f;
    queue[queue_tail].parent_dy = 0.0f;
    queue_tail++;

    while (queue_head < queue_tail && out_layout->count < max_tiles) {
        DwLayoutJob job = queue[queue_head++];
        double area_avail = (double)job.rect.w * (double)job.rect.h;

        /*
         * Single-pass child gather + exact proportional total:
         * Use dir_hint = dw_node_metric_size(dir_id) as a conservative filter
         * threshold (0.5x of exact min_area cutoff) so 1M-file directories only
         * touch the sibling list ONCE. If dir_hint was stale (total_val < 0.5 * dir_hint
         * or dir_hint == 0), fall back to a second pass with exact total_val.
         */
        uint64_t dir_hint = dw_node_metric_size(tree, job.dir_id, opts.use_logical_size);
        double thresh_sz = 0.0;
        if (dir_hint > 0u && area_avail > 0.0) {
            thresh_sz = ((min_area * (double)dir_hint) / area_avail) * 0.5;
        }

        uint64_t total_val = 0u;
        uint64_t total_child_files = 0u;
        size_t total_child_dirs = 0u;
        size_t nonzero_count = 0u;
        size_t kept_count = 0u;
        bool already_sorted = true;
        uint64_t prev_sz = UINT64_MAX;
        DwNodeId prev_id = 0u;

        DwNodeId child = dw_tree_first_child(tree, job.dir_id);
        uint32_t step_guard = 0u;
        while (child != DW_NODE_NONE && child < tree->count && step_guard < tree->count) {
            uint64_t sz = dw_node_metric_size(tree, child, opts.use_logical_size);
            if (sz > 0u) {
                if (UINT64_MAX - total_val < sz) {
                    total_val = UINT64_MAX;
                } else {
                    total_val += sz;
                }
                nonzero_count++;
                if (dw_tree_is_dir(tree, child)) {
                    total_child_dirs++;
                }
                uint64_t fcnt = (dw_tree_subtree_file_count(tree, child) > 0u)
                                    ? (uint64_t)dw_tree_subtree_file_count(tree, child)
                                    : 1u;
                if (UINT64_MAX - total_child_files < fcnt) {
                    total_child_files = UINT64_MAX;
                } else {
                    total_child_files += fcnt;
                }

                if (thresh_sz <= 0.0 || (double)sz >= thresh_sz) {
                    if (kept_count == children_cap) {
                        if (children_cap > (SIZE_MAX / 2u / sizeof(DwChildEntry))) {
                            err = DW_ERR_OOM;
                            break;
                        }
                        size_t new_cap = children_cap * 2u;
                        DwChildEntry *nc = (children == inline_children)
                                               ? (DwChildEntry *)malloc(new_cap * sizeof(DwChildEntry))
                                               : (DwChildEntry *)realloc(children, new_cap * sizeof(DwChildEntry));
                        if (!nc) {
                            err = DW_ERR_OOM;
                            break;
                        }
                        if (children == inline_children) {
                            memcpy(nc, inline_children, kept_count * sizeof(DwChildEntry));
                        }
                        children = nc;
                        children_cap = new_cap;
                    }
                    if (kept_count > 0u) {
                        if (sz > prev_sz || (sz == prev_sz && child < prev_id)) {
                            already_sorted = false;
                        }
                    }
                    prev_sz = sz;
                    prev_id = child;
                    children[kept_count].id = child;
                    children[kept_count].size = sz;
                    kept_count++;
                }
            }
            child = dw_tree_next_sibling(tree, child);
            step_guard++;
        }

        if (err != DW_OK) {
            break;
        }

        if (total_val == 0u || nonzero_count == 0u || area_avail < min_area) {
            if (job.frame_tile_idx != UINT32_MAX) {
                DwTreemapTile *ft = &out_layout->tiles[job.frame_tile_idx];
                ft->is_group_frame = false;
                ft->cushion_intensity = dw_compute_cushion_intensity(
                    ft->rect, ft->depth, false, ft->dimmed);
            }
            continue;
        }

        /* Fallback re-gather only if dir_hint was significantly larger than true sum. */
        if (thresh_sz > 0.0 && (double)total_val < (double)dir_hint * 0.5) {
            double exact_scale = area_avail / (double)total_val;
            kept_count = 0u;
            already_sorted = true;
            prev_sz = UINT64_MAX;
            prev_id = 0u;

            child = dw_tree_first_child(tree, job.dir_id);
            step_guard = 0u;
            while (child != DW_NODE_NONE && child < tree->count && step_guard < tree->count) {
                uint64_t sz = dw_node_metric_size(tree, child, opts.use_logical_size);
                if (sz > 0u && ((double)sz * exact_scale) >= min_area) {
                    if (kept_count == children_cap) {
                        if (children_cap > (SIZE_MAX / 2u / sizeof(DwChildEntry))) {
                            err = DW_ERR_OOM;
                            break;
                        }
                        size_t new_cap = children_cap * 2u;
                        DwChildEntry *nc = (children == inline_children)
                                               ? (DwChildEntry *)malloc(new_cap * sizeof(DwChildEntry))
                                               : (DwChildEntry *)realloc(children, new_cap * sizeof(DwChildEntry));
                        if (!nc) {
                            err = DW_ERR_OOM;
                            break;
                        }
                        if (children == inline_children) {
                            memcpy(nc, inline_children, kept_count * sizeof(DwChildEntry));
                        }
                        children = nc;
                        children_cap = new_cap;
                    }
                    if (kept_count > 0u) {
                        if (sz > prev_sz || (sz == prev_sz && child < prev_id)) {
                            already_sorted = false;
                        }
                    }
                    prev_sz = sz;
                    prev_id = child;
                    children[kept_count].id = child;
                    children[kept_count].size = sz;
                    kept_count++;
                }
                child = dw_tree_next_sibling(tree, child);
                step_guard++;
            }

            if (err != DW_OK) {
                break;
            }
        }

        if (kept_count > 1u && !already_sorted) {
            qsort(children, kept_count, sizeof(DwChildEntry), dw_child_cmp_desc);
        }

        /* Squarified Treemap layout (Bruls-Huizing-van Wijk) over children[0..kept_count). */
        bool is_nested = (job.frame_tile_idx != UINT32_MAX);
        bool parent_has_hdr = false;
        bool parent_is_labelable = false;
        if (is_nested) {
            const DwTreemapTile *pft = &out_layout->tiles[job.frame_tile_idx];
            parent_has_hdr = dw_frame_has_header(pft->rect, pft->depth, opts.group_header_px);
            parent_is_labelable = (label_min_w > 0.0f) &&
                                  (pft->rect.w >= label_min_w) &&
                                  (pft->rect.h >= label_min_h);
        }

        uint32_t saved_tile_count = out_layout->count;
        size_t enqueued_for_dir = 0u;
        uint32_t labelable_children = 0u;

        /*
         * Anti-sliver peer folding thresholds:
         * - Inside nested dirs: fold >= 6 small siblings (< 0.8% of parent or < 36x22 pt).
         * - At zoom root (e.g. .worktrees with 60 peers): fold >= 4 sub-threshold tail
         *   siblings (< 0.4% of canvas or < 54x28 pt slivers) into one honest remainder
         *   tile ("42 Other Folders . 10.2 GB") instead of unlabeled blank vertical slivers.
         */
        size_t group_min_siblings = is_nested ? 6u : 4u;
        double peer_share_area = 0.0;
        double sliver_min_w = 0.0;
        double sliver_min_h = 0.0;
        if (min_dim >= 8.0f) {
            peer_share_area = is_nested ? (area_avail * 0.010) : (area_avail * 0.006);
            /* Raw dimensions before inset (Depth-0 inset is 4px -> >= 64x32 pt guaranteed labelable). */
            sliver_min_w = is_nested ? 40.0 : 68.0;
            sliver_min_h = is_nested ? 24.0 : 36.0;
        } else if (is_nested) {
            peer_share_area = area_avail * 0.008;
        }

        double rx = (double)job.rect.x;
        double ry = (double)job.rect.y;
        double rw = (double)job.rect.w;
        double rh = (double)job.rect.h;
        uint64_t rem_val = total_val;
        size_t idx = 0u;
        uint32_t emitted_for_dir = 0u;
        size_t emitted_siblings = 0u;
        size_t emitted_child_dirs = 0u;
        uint64_t emitted_child_files = 0u;
        uint64_t emitted_bytes = 0u;

        while (idx < kept_count && rem_val > 0u && out_layout->count < max_tiles) {
            if (rw < (double)min_dim || rh < (double)min_dim || (rw * rh) < min_area) {
                break;
            }

            bool vertical_strip = (rw >= rh);
            double side = vertical_strip ? rh : rw;
            double area_scale = (rw * rh) / (double)rem_val;

            double first_area = (double)children[idx].size * area_scale;
            if (first_area < min_area) {
                break;
            }

            size_t rem_siblings = (nonzero_count > emitted_siblings)
                                      ? (nonzero_count - emitted_siblings)
                                      : 0u;
            if (peer_share_area > 0.0 && rem_siblings >= group_min_siblings &&
                first_area < peer_share_area) {
                break;
            }

            size_t row_start = idx;
            size_t row_end = idx + 1u;
            uint64_t row_val = children[row_start].size;
            double row_area = first_area;
            double max_a = first_area;
            double cur_worst = dw_squarify_worst(max_a, first_area, row_area, side);

            while (row_end < kept_count) {
                double next_a = (double)children[row_end].size * area_scale;
                if (next_a <= 0.0) {
                    break;
                }
                size_t rem_after = (nonzero_count > (emitted_siblings + (row_end - row_start)))
                                       ? (nonzero_count - (emitted_siblings + (row_end - row_start)))
                                       : 0u;
                if (peer_share_area > 0.0 && rem_after >= group_min_siblings &&
                    next_a < peer_share_area) {
                    break;
                }
                double new_area = row_area + next_a;
                double cand_thick = new_area / side;
                double cand_span = (new_area > 0.0) ? (side * (next_a / new_area)) : 0.0;
                if (cand_thick < (double)min_dim || cand_span < (double)min_dim) {
                    break;
                }
                /* Prevent row extension from squeezing items into unreadable slivers. */
                if (sliver_min_w > 0.0 && rem_after >= group_min_siblings) {
                    double span_limit = vertical_strip ? sliver_min_h : sliver_min_w;
                    if (cand_span < span_limit) {
                        break;
                    }
                }
                double new_worst = dw_squarify_worst(max_a, next_a, new_area, side);
                if (new_worst <= cur_worst) {
                    if (UINT64_MAX - row_val < children[row_end].size) {
                        row_val = UINT64_MAX;
                    } else {
                        row_val += children[row_end].size;
                    }
                    row_area = new_area;
                    cur_worst = new_worst;
                    row_end++;
                } else {
                    break;
                }
            }

            double strip_thick = row_area / side;
            if (vertical_strip) {
                if (strip_thick > rw) strip_thick = rw;
            } else {
                if (strip_thick > rh) strip_thick = rh;
            }
            if (strip_thick < (double)min_dim) {
                break;
            }

            /*
             * Sliver guard: if >= group_min_siblings remain and any tile in this
             * optimal squarified strip would be an unlabeled sliver (< sliver_min_w
             * or < sliver_min_h), stop emitting individual slivers so all remaining
             * peers fold cleanly into one honest readable remainder tile.
             */
            if (sliver_min_w > 0.0 && rem_siblings >= group_min_siblings) {
                double min_span = (row_val > 0u)
                                      ? (side * ((double)children[row_end - 1u].size / (double)row_val))
                                      : 0.0;
                double row_min_w = vertical_strip ? strip_thick : min_span;
                double row_min_h = vertical_strip ? min_span : strip_thick;
                if (row_min_w < sliver_min_w || row_min_h < sliver_min_h) {
                    break;
                }
            }

            /* Emit all visible tiles in this committed strip. */
            double cursor = vertical_strip ? ry : rx;
            double strip_end = vertical_strip ? (ry + rh) : (rx + rw);

            for (size_t k = row_start; k < row_end && out_layout->count < max_tiles; ++k) {
                double frac = (row_val > 0u) ? ((double)children[k].size / (double)row_val) : 0.0;
                double span = side * frac;
                if (k + 1u == row_end) {
                    span = strip_end - cursor;
                    if (span < 0.0) span = 0.0;
                }

                DwRect raw_rect;
                if (vertical_strip) {
                    raw_rect.x = (float)rx;
                    raw_rect.y = (float)cursor;
                    raw_rect.w = (float)strip_thick;
                    raw_rect.h = (float)span;
                } else {
                    raw_rect.x = (float)cursor;
                    raw_rect.y = (float)ry;
                    raw_rect.w = (float)span;
                    raw_rect.h = (float)strip_thick;
                }
                cursor += span;

                if (raw_rect.w < min_dim || raw_rect.h < min_dim ||
                    ((double)raw_rect.w * (double)raw_rect.h) < min_area) {
                    continue;
                }

                DwRect tile_rect = dw_inset_tile_rect(raw_rect, job.child_depth, pad_px);
                if (tile_rect.w <= 0.0f || tile_rect.h <= 0.0f) {
                    continue;
                }

                DwError cap_err = dw_ensure_tile_capacity(
                    out_layout, out_layout->count + 1u, max_tiles);
                if (cap_err != DW_OK) {
                    if (cap_err == DW_ERR_OOM) {
                        err = DW_ERR_OOM;
                    }
                    break;
                }

                DwNodeId cid = children[k].id;
                bool child_is_dir = dw_tree_is_dir(tree, cid);
                bool child_has_kids = child_is_dir &&
                                      (dw_tree_first_child(tree, cid) != DW_NODE_NONE) &&
                                      (dw_tree_first_child(tree, cid) < tree->count);

                DwRect child_inner = { 0.0f, 0.0f, 0.0f, 0.0f };
                bool will_subdivide = false;
                if (child_has_kids && job.child_depth < opts.max_nest_depth) {
                    child_inner = dw_directory_inner_rect(
                        tile_rect, job.child_depth, pad_px, opts.group_header_px);
                    bool child_has_hdr = dw_frame_has_header(
                        tile_rect, job.child_depth, opts.group_header_px);
                    float req_w = (child_has_hdr || label_min_w <= 0.0f)
                                      ? min_subdivide_px
                                      : ((label_min_w > min_subdivide_px) ? label_min_w : min_subdivide_px);
                    float req_h = (child_has_hdr || label_min_h <= 0.0f)
                                      ? min_subdivide_px
                                      : ((label_min_h > min_subdivide_px) ? label_min_h : min_subdivide_px);
                    if (child_inner.w >= req_w &&
                        child_inner.h >= req_h &&
                        ((double)child_inner.w * (double)child_inner.h) >= min_area) {
                        will_subdivide = true;
                    }
                }

                bool child_self_matched = job.ancestor_matched ||
                                          (search_idx.active && dw_search_get_self(&search_idx, cid));
                bool child_matches_search = !search_idx.active || child_self_matched ||
                                            dw_search_get_any(&search_idx, cid);

                bool dimmed = false;
                uint32_t tile_idx = out_layout->count++;
                DwTreemapTile *tile = &out_layout->tiles[tile_idx];
                tile->collapsed_bytes = 0u;
                tile->rect = tile_rect;
                tile->node_id = cid;
                tile->collapsed_count = 0u;
                tile->collapsed_dir_count = 0u;
                tile->color_rgba = dw_compute_node_color(
                    tree, cid, opts.lens, opts.age_window, job.child_depth,
                    !child_matches_search, &dimmed);
                dw_compute_cushion_gradient(
                    tile_rect, job.rect, job.parent_dx, job.parent_dy,
                    &tile->cushion_dx, &tile->cushion_dy);
                tile->cushion_intensity = dw_compute_cushion_intensity(
                    tile_rect, job.child_depth, will_subdivide, dimmed);
                tile->depth = job.child_depth;
                tile->dimmed = dimmed;
                tile->is_hovered = (opts.hovered_node != DW_NODE_NONE && cid == opts.hovered_node);
                tile->is_selected = (opts.selected_node != DW_NODE_NONE && cid == opts.selected_node);
                tile->is_group_frame = will_subdivide;
                tile->is_remainder = false;

                emitted_for_dir++;
                emitted_siblings++;
                if (child_is_dir) {
                    emitted_child_dirs++;
                }
                if (label_min_w > 0.0f &&
                    tile_rect.w >= label_min_w && tile_rect.h >= label_min_h) {
                    labelable_children++;
                }
                if (UINT64_MAX - emitted_bytes < children[k].size) {
                    emitted_bytes = UINT64_MAX;
                } else {
                    emitted_bytes += children[k].size;
                }
                uint64_t cfcnt = (dw_tree_subtree_file_count(tree, cid) > 0u)
                                     ? (uint64_t)dw_tree_subtree_file_count(tree, cid)
                                     : 1u;
                if (UINT64_MAX - emitted_child_files < cfcnt) {
                    emitted_child_files = UINT64_MAX;
                } else {
                    emitted_child_files += cfcnt;
                }

                if (will_subdivide) {
                    if (queue_tail == queue_cap) {
                        /* Compact consumed prefix if at least half of queue is free. */
                        if (queue_head > 0u && queue_head >= (queue_cap / 2u)) {
                            size_t live = queue_tail - queue_head;
                            memmove(queue, queue + queue_head, live * sizeof(DwLayoutJob));
                            queue_head = 0u;
                            queue_tail = live;
                        } else {
                            if (queue_cap > (SIZE_MAX / 2u / sizeof(DwLayoutJob))) {
                                err = DW_ERR_OOM;
                                break;
                            }
                            size_t new_cap = queue_cap * 2u;
                            DwLayoutJob *nq = (queue == inline_queue)
                                                  ? (DwLayoutJob *)malloc(new_cap * sizeof(DwLayoutJob))
                                                  : (DwLayoutJob *)realloc(queue, new_cap * sizeof(DwLayoutJob));
                            if (!nq) {
                                err = DW_ERR_OOM;
                                break;
                            }
                            if (queue == inline_queue) {
                                memcpy(nq, inline_queue, queue_tail * sizeof(DwLayoutJob));
                            }
                            queue = nq;
                            queue_cap = new_cap;
                        }
                    }
                    queue[queue_tail].dir_id = cid;
                    queue[queue_tail].rect = child_inner;
                    queue[queue_tail].frame_tile_idx = tile_idx;
                    queue[queue_tail].child_depth = (uint16_t)(job.child_depth + 1u);
                    queue[queue_tail].ancestor_matched = child_self_matched;
                    queue[queue_tail].parent_dx = tile->cushion_dx;
                    queue[queue_tail].parent_dy = tile->cushion_dy;
                    queue_tail++;
                    enqueued_for_dir++;
                }
            }

            if (err != DW_OK) {
                break;
            }

            if (vertical_strip) {
                rx += strip_thick;
                rw -= strip_thick;
            } else {
                ry += strip_thick;
                rh -= strip_thick;
            }
            rem_val = (rem_val > row_val) ? (rem_val - row_val) : 0u;
            idx = row_end;
        }

        if (err != DW_OK) {
            break;
        }

        /*
         * Small-File / Folder Sibling Grouping & Honest Remainder Aggregation:
         * Collapse remaining sub-threshold siblings into one clean remainder tile
         * with exact uint32_t collapsed_count, uint32_t collapsed_dir_count (when
         * sibling folders dominate the remainder), and uint64_t collapsed_bytes.
         */
        size_t collapsed_siblings = (nonzero_count > emitted_siblings)
                                        ? (nonzero_count - emitted_siblings)
                                        : 0u;
        size_t collapsed_dirs = (total_child_dirs > emitted_child_dirs)
                                    ? (total_child_dirs - emitted_child_dirs)
                                    : 0u;
        uint64_t collapsed_files = (total_child_files > emitted_child_files)
                                       ? (total_child_files - emitted_child_files)
                                       : (uint64_t)collapsed_siblings;
        uint64_t collapsed_bytes = (total_val > emitted_bytes)
                                       ? (total_val - emitted_bytes)
                                       : rem_val;

        bool is_grouped_rem = false;
        uint32_t rem_count_u32 = 0u;
        uint32_t rem_dir_u32 = 0u;
        if ((!is_nested && collapsed_siblings >= 2u) ||
            (is_nested && collapsed_siblings >= group_min_siblings)) {
            is_grouped_rem = true;
            if (collapsed_files == 0u) {
                rem_count_u32 = (collapsed_siblings > UINT32_MAX)
                                    ? UINT32_MAX
                                    : (uint32_t)collapsed_siblings;
            } else if (collapsed_files > UINT32_MAX) {
                rem_count_u32 = UINT32_MAX;
            } else {
                rem_count_u32 = (uint32_t)collapsed_files;
            }
            /* Report folder count when sibling dirs are >= 2 and at least half of remainder siblings. */
            if (collapsed_dirs >= 2u && (collapsed_dirs * 2u) >= collapsed_siblings) {
                rem_dir_u32 = (collapsed_dirs > UINT32_MAX)
                                  ? UINT32_MAX
                                  : (uint32_t)collapsed_dirs;
            }
        }

        bool emit_remainder = false;
        if (rem_val > 0u && collapsed_bytes > 0u && out_layout->count < max_tiles &&
            rw >= (double)min_dim && rh >= (double)min_dim &&
            (rw * rh) >= min_area) {
            if (!is_nested) {
                emit_remainder = (emitted_for_dir == 0u || collapsed_siblings > 0u);
            } else if (is_grouped_rem) {
                emit_remainder = (emitted_for_dir > 0u || parent_has_hdr);
            }
        }

        if (emit_remainder) {
            DwRect rem_raw = { (float)rx, (float)ry, (float)rw, (float)rh };
            DwRect rem_rect = (!is_nested && emitted_for_dir == 0u)
                                  ? canvas
                                  : dw_inset_tile_rect(rem_raw, job.child_depth, pad_px);
            if (rem_rect.w > 0.0f && rem_rect.h > 0.0f) {
                DwError cap_err = dw_ensure_tile_capacity(
                    out_layout, out_layout->count + 1u, max_tiles);
                if (cap_err == DW_OK) {
                    bool matched = !search_idx.active || job.ancestor_matched ||
                                   dw_search_get_any(&search_idx, job.dir_id);
                    bool dimmed = false;
                    DwTreemapTile *t = &out_layout->tiles[out_layout->count++];
                    t->collapsed_bytes = is_grouped_rem ? collapsed_bytes : 0u;
                    t->rect = rem_rect;
                    t->node_id = job.dir_id;
                    t->collapsed_count = is_grouped_rem ? rem_count_u32 : 0u;
                    t->collapsed_dir_count = is_grouped_rem ? rem_dir_u32 : 0u;
                    t->color_rgba = dw_compute_node_color(
                        tree, job.dir_id, opts.lens, opts.age_window,
                        job.child_depth, !matched, &dimmed);
                    dw_compute_cushion_gradient(
                        rem_rect, job.rect, job.parent_dx, job.parent_dy,
                        &t->cushion_dx, &t->cushion_dy);
                    t->cushion_intensity = dw_compute_cushion_intensity(
                        rem_rect, job.child_depth, is_grouped_rem, dimmed);
                    t->depth = job.child_depth;
                    t->dimmed = dimmed;
                    t->is_hovered = (opts.hovered_node != DW_NODE_NONE && job.dir_id == opts.hovered_node);
                    t->is_selected = (opts.selected_node != DW_NODE_NONE && job.dir_id == opts.selected_node);
                    t->is_group_frame = false;
                    t->is_remainder = is_grouped_rem;
                    emitted_for_dir++;
                    if (label_min_w > 0.0f &&
                        rem_rect.w >= label_min_w && rem_rect.h >= label_min_h) {
                        labelable_children++;
                    }
                } else if (cap_err == DW_ERR_OOM) {
                    err = DW_ERR_OOM;
                    break;
                }
            }
        }

        /*
         * Blank-Tile Prevention: if a headerless labelable directory (Depth >= 2
         * or narrow Depth 0/1) produced zero labelable children (>= 64x32 pt),
         * roll back its fragmented children and render the directory itself as a
         * single crisp labeled tile so no large block ever renders blank.
         */
        if (is_nested && !parent_has_hdr && parent_is_labelable &&
            emitted_for_dir > 0u && labelable_children == 0u) {
            out_layout->count = saved_tile_count;
            queue_tail -= enqueued_for_dir;
            emitted_for_dir = 0u;
        }

        /*
         * If a directory frame ended up emitting zero visible children, promote it
         * back to a solid leaf-style cushion tile so it keeps crisp dome shading
         * and receives a direct multi-line label in ui_app.c.
         */
        if (emitted_for_dir == 0u && job.frame_tile_idx != UINT32_MAX) {
            DwTreemapTile *ft = &out_layout->tiles[job.frame_tile_idx];
            ft->is_group_frame = false;
            ft->is_remainder = false;
            ft->collapsed_count = 0u;
            ft->collapsed_dir_count = 0u;
            ft->collapsed_bytes = 0u;
            ft->cushion_intensity = dw_compute_cushion_intensity(
                ft->rect, ft->depth, false, ft->dimmed);
        }
    }

    /*
     * If max_tiles stopped the BFS loop while some queued directory frames were
     * still unexpanded, convert those unexpanded frames into solid leaf tiles so
     * no empty group headers remain.
     */
    while (queue_head < queue_tail) {
        DwLayoutJob pending = queue[queue_head++];
        if (pending.frame_tile_idx != UINT32_MAX &&
            pending.frame_tile_idx < out_layout->count) {
            DwTreemapTile *ft = &out_layout->tiles[pending.frame_tile_idx];
            ft->is_group_frame = false;
            ft->cushion_intensity = dw_compute_cushion_intensity(
                ft->rect, ft->depth, false, ft->dimmed);
        }
    }

    if (children != inline_children) {
        free(children);
    }
    if (queue != inline_queue) {
        free(queue);
    }
    dw_search_index_destroy(&search_idx);

    return err;
}

DwNodeId dw_treemap_hit_test(const DwTreemapLayout *layout,
                             float px,
                             float py,
                             uint32_t *out_tile_index) {
    if (!isfinite(px) || !isfinite(py) || !layout || !layout->tiles || layout->count == 0u) {
        return DW_NODE_NONE;
    }

    if (layout->bounds.w > 0.0f && layout->bounds.h > 0.0f) {
        if (px < layout->bounds.x || px >= layout->bounds.x + layout->bounds.w ||
            py < layout->bounds.y || py >= layout->bounds.y + layout->bounds.h) {
            return DW_NODE_NONE;
        }
    }

    bool found_leaf = false;
    uint16_t best_leaf_depth = 0u;
    uint32_t best_leaf_idx = 0u;

    bool found_frame = false;
    uint16_t best_frame_depth = 0u;
    uint32_t best_frame_idx = 0u;

    const DwTreemapTile *tiles = layout->tiles;
    const uint32_t count = layout->count;

    for (uint32_t i = 0u; i < count; ++i) {
        const DwRect r = tiles[i].rect;
        if (px < r.x || px >= r.x + r.w || py < r.y || py >= r.y + r.h) {
            continue;
        }

        if (!tiles[i].is_group_frame) {
            if (!found_leaf || tiles[i].depth >= best_leaf_depth) {
                found_leaf = true;
                best_leaf_depth = tiles[i].depth;
                best_leaf_idx = i;
            }
        } else {
            if (!found_frame || tiles[i].depth >= best_frame_depth) {
                found_frame = true;
                best_frame_depth = tiles[i].depth;
                best_frame_idx = i;
            }
        }
    }

    if (found_leaf) {
        if (out_tile_index != NULL) {
            *out_tile_index = best_leaf_idx;
        }
        return tiles[best_leaf_idx].node_id;
    }
    if (found_frame) {
        if (out_tile_index != NULL) {
            *out_tile_index = best_frame_idx;
        }
        return tiles[best_frame_idx].node_id;
    }

    return DW_NODE_NONE;
}

/*
 * DiskWhere v2 procedural analytic cushion RGBA8 texture generator:
 * Sleek modern soft bevel (zero muddy darkening, zero highlight clipping;
 * at 64x64: min = 170, max = 250, mean = 228).
 */
void dw_treemap_generate_cushion_texture(uint8_t *out_rgba, uint32_t tex_size) {
    if (!out_rgba || tex_size == 0u) {
        return;
    }

    const float h0 = 0.22f;
    const float lx = -0.349995f;
    const float ly = -0.449994f;
    const float lz = 0.821589f;
    const float hx = -0.183367f;
    const float hy = -0.235758f;
    const float hz = 0.954356f;
    const float ka = 0.71f;
    const float kd = 0.23f;
    const float ks = 0.05f;
    const float fsize = (float)tex_size;
    const uint32_t last = tex_size - 1u;

    for (uint32_t py = 0u; py < tex_size; ++py) {
        float v = ((float)py + 0.5f) / fsize;
        float y = 2.0f * v - 1.0f;
        for (uint32_t px = 0u; px < tex_size; ++px) {
            float u = ((float)px + 0.5f) / fsize;
            float x = 2.0f * u - 1.0f;

            float nx = 2.0f * h0 * x;
            float ny = 2.0f * h0 * y;
            float nz = 1.0f;
            float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
            nx *= inv_n;
            ny *= inv_n;
            nz *= inv_n;

            float ndotl = nx * lx + ny * ly + nz * lz;
            if (ndotl < 0.0f) {
                ndotl = 0.0f;
            }

            float ndoth = nx * hx + ny * hy + nz * hz;
            if (ndoth < 0.0f) {
                ndoth = 0.0f;
            }

            float diff = ka + kd * ndotl;
            float spec = ks * powf(ndoth, 14.0f);

            float ex = (u < (1.0f - u)) ? u : (1.0f - u);
            float ey = (v < (1.0f - v)) ? v : (1.0f - v);
            float e = (ex < ey) ? ex : ey;
            float t = e / 0.07f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.0f) t = 1.0f;
            float s = t * t * (3.0f - 2.0f * t);
            float ao = 0.91f + 0.09f * s;

            float seam = 1.0f;
            if (tex_size > 1u) {
                if (px == 0u || py == 0u) seam = 1.02f;
                if (px == last || py == last) seam = 0.91f;
            }

            float val = (diff + spec) * ao * seam;
            if (val < 0.66f) val = 0.66f;
            if (val > 1.00f) val = 1.00f;

            uint8_t c = (uint8_t)(val * 255.0f + 0.5f);
            size_t idx = ((size_t)py * (size_t)tex_size + (size_t)px) * 4u;
            out_rgba[idx + 0u] = c;
            out_rgba[idx + 1u] = c;
            out_rgba[idx + 2u] = c;
            out_rgba[idx + 3u] = 255u;
        }
    }
}
