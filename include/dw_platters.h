#ifndef DW_PLATTERS_H
#define DW_PLATTERS_H

#include "dw_arena.h"
#include "dw_cushion.h"
#include "dw_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ============================================================================
 * Platters: the disk as a platter stack, split by when data last changed
 * ============================================================================
 *
 * One circular treemap of the open folder is laid out once. Every tile's area is
 * proportional to its physical bytes, and the scale is the same on every platter.
 * Each tile then sits on the platter of the period in which its data last changed:
 * newest on top, oldest at the bottom. A tile keeps its position in the circle, so
 * the platters are exact cut-outs of the same map. Seen from straight above with
 * the gap closed they form the complete circle again.
 *
 * All tiles have the same thickness, so size is only ever read from area. A folder
 * is a vertical column through the stack, and that column shows its history.
 *
 * Pure C17 software renderer with no SDL3 or FreeType2 dependency. Pixels use the
 * same RGBA32 layout as dw_cushion.h.
 */

#define DW_PLATTER_COUNT 5u      /* Exclusive periods, newest first */
#define DW_PLATTER_MIX_MAX 8u    /* Color shares kept per platter */
#define DW_PLATTER_TILE_NONE UINT32_MAX
#define DW_PLATTER_HUB_R 0.30f   /* Inner radius of the data area, outer radius is 1 */

/* A block of the circular map. u is the angle over 2 pi, r the radius. */
typedef struct DwPlatterRect {
    float u0;
    float u1;
    float r0;
    float r1;
} DwPlatterRect;

typedef struct DwPlatterTile {
    DwPlatterRect at;
    float lin[3];      /* Linear lens color */
    DwNodeId node;     /* File, small folder, or the folder whose small items this tile collects */
    uint32_t top;      /* Region index of the folder one level below the root */
    uint32_t sub;      /* Region index of the folder two levels below the root */
    uint32_t platter;
    uint64_t bytes;
    bool is_group;     /* Small files of one period, drawn as one block */
    bool is_part;      /* The files of one period in a small folder */
} DwPlatterTile;

/* One folder's block. Its tiles can sit on any platter. */
typedef struct DwPlatterRegion {
    DwPlatterRect at;
    DwNodeId node;
    uint32_t depth;    /* 1 = direct child of the root, 0 = the root's small items */
} DwPlatterRegion;

typedef struct DwPlatterMix {
    uint32_t rgba;
    uint64_t bytes;
} DwPlatterMix;

typedef struct DwPlatterCamera {
    float azimuth;     /* Radians the stack is turned around its axis */
    float elevation;   /* Radians above the platter plane, pi/2 looks straight down */
    float gap;         /* Distance between platters, in platter radii */
    float zoom;        /* 1 = the whole stack fits */
    float pan_x;       /* Image offset as a fraction of the frame height */
    float pan_y;
} DwPlatterCamera;

typedef struct DwPlatterView {
    DwPlatterCamera cam;
    float inset_l;     /* Frame pixels kept free for labels */
    float inset_t;
    float inset_r;
    float inset_b;
    DwPlatterRect focus;     /* Selected block, everything outside it recedes */
    float focus_amount;      /* 0 = no selection, 1 = fully applied */
    float visible[DW_PLATTER_COUNT]; /* Tile opacity per platter */
    uint32_t backdrop_rgba;  /* Canvas color the picture blends into at its edges */
    float active[DW_PLATTER_COUNT];  /* 1 = shown as one solid disc with a lit rim, 0 = glass */
} DwPlatterView;

/* Projection of the last rendered frame, in frame pixels. */
typedef struct DwPlatterProjection {
    float sin_a, cos_a;
    float sin_e, cos_e;
    float focal;
    float cx, cy;
    float eye_y, eye_z;
    float z_top[DW_PLATTER_COUNT];
    float z_bot[DW_PLATTER_COUNT];
} DwPlatterProjection;

struct DwPlatterPool;

typedef struct DwPlatterScene {
    DwPlatterTile *tiles;
    uint32_t tile_count;
    uint32_t tile_cap;
    DwPlatterRegion *regions;
    uint32_t region_count;
    uint32_t region_cap;

    /* Exact physical bytes per platter for the open folder */
    uint64_t platter_bytes[DW_PLATTER_COUNT];
    uint64_t total_bytes;
    DwPlatterMix mix[DW_PLATTER_COUNT][DW_PLATTER_MIX_MAX];
    uint32_t mix_count[DW_PLATTER_COUNT];

    uint32_t *map;     /* Tile per texel, seen from above, platter in the top 3 bits */
    uint32_t map_dim;
    float *occ;        /* Blurred coverage per platter, for soft shadows */
    float *light;      /* Key light and sky visibility per platter, rebuilt per frame */
    uint32_t light_dim;

    DwPlatterProjection proj;
    uint32_t frame_w;
    uint32_t frame_h;
    uint32_t *pixels_rgba;
    uint32_t *pick;    /* Tile per pixel, platter in the top 3 bits */
    float *accum;
    uint32_t samples;  /* Samples accumulated in accum */
    size_t frame_cap;

    struct DwPlatterPool *pool;
} DwPlatterScene;

void dw_platters_init(DwPlatterScene *scene);
void dw_platters_destroy(DwPlatterScene *scene);

/* Exact physical bytes of a node in each period. */
void dw_platters_split(const DwTree *tree, DwNodeId id, uint64_t out[DW_PLATTER_COUNT]);

/* "Under 24 Hours", "1 To 7 Days", ... */
const char *dw_platters_period_name(uint32_t platter);

/*
 * Lay out the folder at root and color it with the active lens. radius_px is the
 * platter radius on screen; it decides which files are large enough to draw alone.
 */
DwError dw_platters_layout(DwPlatterScene *scene,
                           const DwTree *tree,
                           DwNodeId root,
                           const DwCushionOptions *opts,
                           float radius_px);

/*
 * Render into scene->pixels_rgba. With keep set the new samples are added to the
 * previous ones, which removes jagged edges while the picture stands still.
 */
DwError dw_platters_render(DwPlatterScene *scene,
                           const DwPlatterView *view,
                           uint32_t width,
                           uint32_t height,
                           uint32_t samples,
                           bool keep);

/* Tile under a frame pixel, or DW_PLATTER_TILE_NONE. */
uint32_t dw_platters_pick(const DwPlatterScene *scene, int px, int py, uint32_t *out_platter);

/* Circular glass plate (0..DW_PLATTER_COUNT-1) under a frame pixel, or -1 if none. */
int32_t dw_platters_pick_plate(const DwPlatterScene *scene, int px, int py);

/*
 * Like dw_platters_pick, but independent of how faded each platter is. only limits the
 * search to one platter, or is -1 to take the first tile from front to back.
 */
uint32_t dw_platters_probe(const DwPlatterScene *scene, int px, int py, int32_t only, uint32_t *out_platter);

/* True when the disc of a platter, without its open middle, covers a frame pixel. */
bool dw_platters_on_plate(const DwPlatterScene *scene, int px, int py, uint32_t platter);

/* Frame position of a point on top of a platter. */
void dw_platters_project(const DwPlatterProjection *proj,
                         float u,
                         float r,
                         float z,
                         float *out_x,
                         float *out_y);

/*
 * Block of a node, or of its closest ancestor that has one. out_platter is the
 * platter that holds the block, or DW_PLATTER_COUNT for a column through all of them.
 */
bool dw_platters_locate(const DwPlatterScene *scene,
                        const DwTree *tree,
                        DwNodeId id,
                        DwPlatterRect *out_rect,
                        uint32_t *out_platter);

#ifdef __cplusplus
}
#endif

#endif /* DW_PLATTERS_H */
