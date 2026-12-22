#ifndef DW_CUSHION_H
#define DW_CUSHION_H

#include "dw_arena.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Per-Pixel Van Wijk and van de Wetering (1999) Parabolic 3D Cushion Treemap
 * ============================================================================
 *
 * Pure C17 rasterizer with ZERO SDL3 or FreeType2 dependency (compiled into
 * diskwhere_core). Renders an entire nested hierarchy into a contiguous
 * RGBA8888 pixel buffer plus a matching per-pixel DwNodeId hit map and crisp
 * top-level/nested directory label overlay boxes.
 *
 * PIXEL FORMAT CONTRACT:
 * - pixels_rgba stores width * height packed 32-bit pixels in memory byte
 *   order [R, G, B, A] (matching SDL_PIXELFORMAT_RGBA32 on little-endian
 *   hosts: R = px & 0xFF, G = (px >> 8) & 0xFF, B = (px >> 16) & 0xFF,
 *   A = (px >> 24) & 0xFF).
 * - hit_map stores width * height exact DwNodeId entries (DW_NODE_NONE for
 *   uncovered background pixels).
 *
 * SIZING INVARIANT:
 * - Subtree areas ALWAYS use deduplicated physical subtree_alloc, NEVER
 *   subtree_private.
 */

typedef struct DwCushionOptions {
    uint32_t width;
    uint32_t height;
    DwLens lens;             /* Active color lens (DwColorLens) */
    DwAgeWindow age_window;  /* Active age filter window */
    int spotlight_tier;      /* -1 = none, else DwSafetyTier [0..3] */
    int spotlight_ftype;     /* -1 = none, else DwFileTypeGroup [0..7] */
    float cushion_height;    /* Initial parabolic height h (default: 0.68f) */
    float scale_factor;      /* Per-level attenuation f in (0, 1] (default: 0.72f) */
    float ambient;           /* Ambient illumination floor I_a (default: 0.28f) */
    bool show_folder_frames; /* Emit crisp directory label boxes / ridge borders */
    bool use_growth_diff;    /* DW_LENS_TIME: color by growth since the baseline, not by age */
} DwCushionOptions;

typedef struct DwCushionDirBox {
    float x;
    float y;
    float w;
    float h;
    DwNodeId node_id;
    uint8_t depth;
    uint8_t safety_tier;
} DwCushionDirBox;

typedef struct DwCushionBuffer {
    uint32_t width;
    uint32_t height;
    uint32_t *pixels_rgba;
    DwNodeId *hit_map;
    DwCushionDirBox *dir_boxes;
    uint32_t dir_box_count;
    uint32_t dir_box_cap;
} DwCushionBuffer;

DwCushionOptions dw_cushion_options_default(void);

void dw_cushion_buffer_init(DwCushionBuffer *buf);
void dw_cushion_buffer_destroy(DwCushionBuffer *buf);

/*
 * Rasterize the nested parabolic cushion treemap for subtree rooted at root
 * into out (reusing allocated buffers when dimensions match).
 */
DwError dw_cushion_render(const DwTree *tree,
                          DwNodeId root,
                          const DwCushionOptions *opts,
                          DwCushionBuffer *out);

/*
 * Flat canvas color of one node, without lighting, in the pixels_rgba format.
 * Lists and rings use it so every view shows a folder in the same color.
 */
uint32_t dw_cushion_node_color(const DwTree *tree,
                               DwNodeId id,
                               const DwCushionOptions *opts,
                               bool *out_dimmed);

/* Age in seconds that the Recent lens shows for a node. Folders lean toward their newest data. */
int64_t dw_cushion_node_age(const DwTree *tree, DwNodeId id);

/*
 * The palette behind dw_cushion_node_color(), for legends and grouped slices, so
 * every key shows the exact color used on the canvas.
 */
uint32_t dw_cushion_age_color(int64_t age_sec);          /* Recent lens, age in seconds */
uint32_t dw_cushion_kind_color(uint32_t file_type);      /* Kinds lens, DwFileTypeGroup */
uint32_t dw_cushion_tier_color(uint32_t safety_tier);    /* Cleanup lens, DwSafetyTier */

/* O(1) exact per-pixel hit test against out->hit_map (returns DW_NODE_NONE OOB). */
DwNodeId dw_cushion_hit_test(const DwCushionBuffer *buf, int px, int py);

#ifdef __cplusplus
}
#endif

#endif /* DW_CUSHION_H */
