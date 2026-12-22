#ifndef DW_TREEMAP_H
#define DW_TREEMAP_H

#include "dw_arena.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Squarified Cushion Treemap Layout, Hit Testing, and 4-Lens Color Engine
 * ============================================================================
 *
 * Pure CPU C17 module with ZERO SDL3 or FreeType dependency (compiled into
 * diskwhere_core so layout math, culling, hit-testing, and colors can be tested
 * headlessly under ASan/UBSan).
 *
 * SIZING INVARIANT:
 * - Tile areas are ALWAYS computed from deduplicated physical subtree_alloc
 *   (or subtree_logical only when opts->use_logical_size == true).
 * - subtree_private is NEVER used for treemap area.
 */

typedef struct DwRect {
    float x;
    float y;
    float w;
    float h;
} DwRect;

typedef struct DwColorRgba {
    uint8_t r;
    uint8_t g;
    uint8_t b;
    uint8_t a;
} DwColorRgba;

typedef struct DwTreemapTile {
    uint64_t collapsed_bytes;     /* Exact physical bytes covered by a remainder tile (0 for normal tiles) */
    DwRect rect;
    DwNodeId node_id;
    uint32_t collapsed_count;     /* Exact count of collapsed small files in a remainder tile (0 for normal tiles) */
    uint32_t collapsed_dir_count; /* Exact count of collapsed sibling subdirectories in a remainder tile (0 for normal tiles) */
    float cushion_dx;             /* Horizontal ridge gradient */
    float cushion_dy;             /* Vertical ridge gradient */
    float cushion_intensity;      /* Surface curvature strength [0.0f, 1.0f] */
    DwColorRgba color_rgba;
    uint16_t depth;               /* Relative nesting depth below current zoom root */
    bool dimmed;                  /* Dimmed by active Age Scrubber or search filter */
    bool is_hovered;
    bool is_selected;
    bool is_group_frame;          /* True for directory header/frame tiles */
    bool is_remainder;            /* True for grouped small-file or folder remainder tiles */
} DwTreemapTile;

typedef struct DwTreemapLayout {
    DwTreemapTile *tiles;
    uint32_t count;
    uint32_t capacity;
    DwNodeId root_node_id;
    DwRect bounds;
} DwTreemapLayout;

typedef struct DwTreemapOptions {
    DwColorLens lens;
    DwAgeWindow age_window;
    bool use_logical_size;     /* Default false: physical deduplicated subtree_alloc */
    float min_tile_px;         /* Default 10.0f: sub-pixel leaves aggregate into parent */
    float padding_px;          /* Default 1.0f: hairline border gap */
    float group_header_px;     /* Default 22.0f: top-level directory header height */
    uint16_t max_nest_depth;   /* Default 5 */
    uint32_t max_tiles;        /* Default 50000 */
    const char *search_filter; /* Optional case-insensitive substring (NULL = off) */
    DwNodeId hovered_node;     /* DW_NODE_NONE if none */
    DwNodeId selected_node;    /* DW_NODE_NONE if none */
} DwTreemapOptions;

DwTreemapOptions dw_treemap_options_default(void);

void dw_treemap_layout_init(DwTreemapLayout *layout);
void dw_treemap_layout_destroy(DwTreemapLayout *layout);

/*
 * Compute nested squarified cushion treemap for subtree rooted at root_node_id
 * inside bounds. Reuses out_layout->tiles capacity across calls to avoid
 * per-frame allocations during resize/hover.
 */
DwError dw_treemap_layout(const DwTree *tree,
                          DwNodeId root_node_id,
                          DwRect bounds,
                          const DwTreemapOptions *opts,
                          DwTreemapLayout *out_layout);

/*
 * Hit-test logical point (px, py) against computed tiles.
 * Prefers the deepest non-frame tile containing (px, py), falling back to an
 * enclosing group frame. Returns DW_NODE_NONE if outside all tiles.
 * If out_tile_index != NULL and a tile matched, writes its index in layout->tiles.
 */
DwNodeId dw_treemap_hit_test(const DwTreemapLayout *layout,
                             float px,
                             float py,
                             uint32_t *out_tile_index);

/*
 * Compute RGBA color for node_id under the active lens and age window.
 * If out_dimmed != NULL, sets *out_dimmed = true when node falls outside the
 * active age_window filter.
 */
DwColorRgba dw_treemap_color_for_node(const DwTree *tree,
                                      DwNodeId node_id,
                                      DwColorLens lens,
                                      DwAgeWindow age_window,
                                      uint16_t rel_depth,
                                      bool *out_dimmed);

/*
 * Generate a procedural tex_size x tex_size RGBA8 cushion shading texture
 * (parabolic surface ridge + soft top-left key light + subtle edge occlusion)
 * for single-pass SDL_RenderGeometry vertex-color multiplication.
 * out_rgba must have capacity >= (size_t)tex_size * (size_t)tex_size * 4u.
 */
void dw_treemap_generate_cushion_texture(uint8_t *out_rgba, uint32_t tex_size);

#ifdef __cplusplus
}
#endif

#endif /* DW_TREEMAP_H */
