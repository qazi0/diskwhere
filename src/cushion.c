#include "dw_cushion.h"
#include "dw_platform.h"

#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
#include <windows.h>
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * ============================================================================
 * Per-Pixel Van Wijk and van de Wetering (1999) Parabolic 3D Cushion Treemap
 * ============================================================================
 *
 * Pure ISO C17 rasterizer with zero SDL3 or FreeType dependencies.
 * Physically calibrated linear-RGB lighting with key + opposing fill light,
 * power-24 Blinn-Phong specular sheen, ancestor slope clamping, smooth 4-tier
 * LOD, and byte-weighted irregular woven-fabric micro-mosaics for sub-2px
 * clusters.
 *
 * PIXEL MEMORY LAYOUT:
 * - pixels_rgba packs each pixel as little-endian 0xAABBGGRR:
 *     ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r
 *   so memory byte order is [R, G, B, A], matching SDL_PIXELFORMAT_ABGR8888 /
 *   SDL_PIXELFORMAT_RGBA32 on little-endian hosts for direct GPU upload.
 *
 * SIZING INVARIANT:
 * - Tile areas strictly use dw_tree_subtree_alloc() (deduplicated physical bytes).
 * - dw_tree_subtree_private() is NEVER used for treemap area.
 */

#define DW_CUSHION_MAX_DIR_BOXES  64u
#define DW_CUSHION_MAX_DIM        16384u
#define DW_CUSHION_MAX_DEPTH      48u
#define DW_CUSHION_MIN_SIDE       2.0f
#define DW_CUSHION_MIN_AREA       4.0
#define DW_CUSHION_HIST_BUCKETS   12u

/* --------------------------------------------------------------------------
 * Thread-safe precomputed sRGB <-> Linear-RGB LUTs (zero powf in pixel loop)
 * -------------------------------------------------------------------------- */

static float g_srgb_to_lin[256];
static uint8_t g_lin_to_srgb[4096];
static DW_ATOMIC_I32 g_lut_state = 0; /* 0 = uninit, 1 = building, 2 = ready */

static void dw_ensure_color_luts(void) {
#if defined(_MSC_VER) && defined(__STDC_NO_ATOMICS__)
    volatile LONG *state = (volatile LONG *)&g_lut_state;
    if (InterlockedCompareExchange(state, 1, 0) != 0) {
        while (InterlockedCompareExchange(state, 2, 2) != 2) {
            SwitchToThread();
        }
        return;
    }
    for (uint32_t i = 0u; i < 256u; ++i) {
        float s = (float)i / 255.0f;
        g_srgb_to_lin[i] = (s <= 0.04045f)
                               ? (s / 12.92f)
                               : powf((s + 0.055f) / 1.055f, 2.4f);
    }
    for (uint32_t i = 0u; i < 4096u; ++i) {
        float l = (float)i / 4095.0f;
        float s = (l <= 0.0031308f)
                      ? (12.92f * l)
                      : (1.055f * powf(l, 1.0f / 2.4f) - 0.055f);
        if (s < 0.0f) s = 0.0f;
        if (s > 1.0f) s = 1.0f;
        g_lin_to_srgb[i] = (uint8_t)(s * 255.0f + 0.5f);
    }
    (void)InterlockedExchange(state, 2);
#else
    if (atomic_load_explicit(&g_lut_state, memory_order_acquire) == 2) {
        return;
    }
    int32_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &g_lut_state, &expected, 1, memory_order_acq_rel, memory_order_acquire)) {
        for (uint32_t i = 0u; i < 256u; ++i) {
            float s = (float)i / 255.0f;
            g_srgb_to_lin[i] = (s <= 0.04045f)
                                   ? (s / 12.92f)
                                   : powf((s + 0.055f) / 1.055f, 2.4f);
        }
        for (uint32_t i = 0u; i < 4096u; ++i) {
            float l = (float)i / 4095.0f;
            float s = (l <= 0.0031308f)
                          ? (12.92f * l)
                          : (1.055f * powf(l, 1.0f / 2.4f) - 0.055f);
            if (s < 0.0f) s = 0.0f;
            if (s > 1.0f) s = 1.0f;
            g_lin_to_srgb[i] = (uint8_t)(s * 255.0f + 0.5f);
        }
        atomic_store_explicit(&g_lut_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&g_lut_state, memory_order_acquire) != 2) {
            /* Brief wait for concurrent initializer (~0.05 ms). */
        }
    }
#endif
}

/* --------------------------------------------------------------------------
 * Scalar, color, and van Wijk parabolic surface math
 * -------------------------------------------------------------------------- */

typedef struct DwRgbF {
    float r;
    float g;
    float b;
} DwRgbF;

/*
 * Additive parabolic height surface from van Wijk and van de Wetering (1999):
 *   z(x, y) = x2 * x^2 + y2 * y^2 + x1 * x + y1 * y + c
 * Outward screen-space surface normal (+x right, +y down, +z toward viewer):
 *   nx = -(2 * x2 * x + x1),  ny = -(2 * y2 * y + y1),  nz = 1.0
 */
typedef struct DwSurface {
    float x1;
    float x2;
    float y1;
    float y2;
} DwSurface;

static inline float dw_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline uint32_t dw_pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ((uint32_t)a << 24) |
           ((uint32_t)b << 16) |
           ((uint32_t)g << 8)  |
           (uint32_t)r;
}

static inline uint8_t dw_lin_to_srgb_u8(float lin) {
    if (lin <= 0.0f) return 0u;
    if (lin >= 1.0f) return 255u;
    return g_lin_to_srgb[(uint32_t)(lin * 4095.0f + 0.5f)];
}

static inline uint32_t dw_pack_lin_rgb(float r_lin, float g_lin, float b_lin) {
    return dw_pack_rgba(
        dw_lin_to_srgb_u8(r_lin),
        dw_lin_to_srgb_u8(g_lin),
        dw_lin_to_srgb_u8(b_lin),
        0xFFu);
}

static inline DwRgbF dw_rgb_u8(uint8_t r, uint8_t g, uint8_t b) {
    DwRgbF c;
    c.r = (float)r / 255.0f;
    c.g = (float)g / 255.0f;
    c.b = (float)b / 255.0f;
    return c;
}

static inline DwRgbF dw_srgb_to_lin_rgb(DwRgbF s) {
    uint32_t ir = (uint32_t)(dw_clampf(s.r, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint32_t ig = (uint32_t)(dw_clampf(s.g, 0.0f, 1.0f) * 255.0f + 0.5f);
    uint32_t ib = (uint32_t)(dw_clampf(s.b, 0.0f, 1.0f) * 255.0f + 0.5f);
    DwRgbF lin;
    lin.r = g_srgb_to_lin[ir];
    lin.g = g_srgb_to_lin[ig];
    lin.b = g_srgb_to_lin[ib];
    return lin;
}

static inline DwRgbF dw_rgb_lerp(DwRgbF a, DwRgbF b, float t) {
    float u = dw_clampf(t, 0.0f, 1.0f);
    DwRgbF out;
    out.r = a.r + u * (b.r - a.r);
    out.g = a.g + u * (b.g - a.g);
    out.b = a.b + u * (b.b - a.b);
    return out;
}

/*
 * Scale-invariant parabolic ridge addition (van Wijk and van de Wetering 1999):
 *   f(x) = (h / (xb - xa)) * (x - xa) * (xb - x)
 * Edge slope magnitude is strictly +/- h independent of pixel width/height.
 */
static inline void dw_surface_add_ridge(DwSurface *s,
                                        float xa,
                                        float xb,
                                        float ya,
                                        float yb,
                                        float h) {
    float dx = xb - xa;
    float dy = yb - ya;
    if (dx > 1e-4f) {
        float k = h / dx;
        s->x2 -= k;
        s->x1 += k * (xa + xb);
    }
    if (dy > 1e-4f) {
        float k = h / dy;
        s->y2 -= k;
        s->y1 += k * (ya + yb);
    }
}

static inline uint32_t dw_hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

/* --------------------------------------------------------------------------
 * Tree node attribute helpers
 * -------------------------------------------------------------------------- */

static inline uint64_t dw_node_phys_size(const DwTree *tree, DwNodeId id) {
    return dw_tree_is_deleted(tree, id) ? 0u : dw_tree_subtree_alloc(tree, id);
}

/*
 * A file shows its own age. A folder shows the age that the
 * newest 15% of its bytes stay under, so a folder with fresh data looks fresh even
 * when most of it is old. The value is interpolated between the age windows.
 */
int64_t dw_cushion_node_age(const DwTree *tree, DwNodeId id) {
    if (dw_tree_subtree_newest(tree, id) == 0u) {
        return 365 * 86400; /* No timestamp at all reads as old, not as hot */
    }
    const DwDirStats *d = dw_tree_dir(tree, id);
    if (d == NULL || d->alloc == 0u) {
        return dw_tree_subtree_weighted_age(tree, id);
    }
    const double need = 0.15 * (double)d->alloc;
    double below = 0.0;
    double from = 3600.0;
    for (uint32_t w = 0u; w < 4u; ++w) {
        double within = (double)d->recent[w];
        double to = (double)dw_age_window_seconds((DwAgeWindow)(w + 1u));
        if (within >= need) {
            double t = (within > below) ? (need - below) / (within - below) : 0.0;
            return (int64_t)(from * pow(to / from, t));
        }
        below = within;
        from = to;
    }
    int64_t oldest = dw_age_window_seconds(DW_AGE_90D);
    int64_t mean = (int64_t)d->weighted_age;
    return (mean > oldest) ? mean : oldest;
}

/* Stable per-sibling hash mixing node_id with basename for constant-hue +/-4% brightness variation. */
static uint32_t dw_node_stable_hash(const DwTree *tree, DwNodeId id) {
    uint32_t fnv = 2166136261u;
    const char *name = dw_tree_node_name(tree, id);
    for (size_t i = 0u; i < 32u && name[i] != '\0'; ++i) {
        fnv ^= (uint32_t)(unsigned char)name[i];
        fnv *= 16777619u;
    }
    return dw_hash_u32(id ^ 0x9E3779B9u) ^ dw_hash_u32(fnv);
}

/* --------------------------------------------------------------------------
 * Curated sRGB material palette (linearized via LUT for physical shading)
 * -------------------------------------------------------------------------- */

static uint32_t dw_kinds_bucket(const DwTree *tree, DwNodeId id) {
    uint8_t ftype = dw_tree_dominant_type(tree, id);
    return (ftype < (uint8_t)DW_FTYPE_COUNT) ? (uint32_t)ftype : 0u;
}

static DwRgbF dw_kinds_srgb_for_bucket(uint32_t bucket) {
    switch (bucket) {
    case DW_FTYPE_MEDIA:     return dw_rgb_u8(0xD9u, 0x6Cu, 0x9Au); /* #D96C9A Images / Video / Audio */
    case DW_FTYPE_ARCHIVE:   return dw_rgb_u8(0xE9u, 0x8Au, 0x38u); /* #E98A38 Archives / Disk Images */
    case DW_FTYPE_MODEL:     return dw_rgb_u8(0xEAu, 0xBFu, 0x43u); /* #EABF43 AI Models */
    case DW_FTYPE_DATABASE:  return dw_rgb_u8(0xA7u, 0xBDu, 0x48u); /* #A7BD48 Databases / Logs */
    case DW_FTYPE_CODE:      return dw_rgb_u8(0x36u, 0xB7u, 0xCCu); /* #36B7CC Source Code */
    case DW_FTYPE_BINARY:    return dw_rgb_u8(0x95u, 0x74u, 0xE2u); /* #9574E2 Binaries / Apps */
    case DW_FTYPE_DOCS:      return dw_rgb_u8(0x51u, 0xBEu, 0x91u); /* #51BE91 Documents */
    case DW_FTYPE_OTHER:
    default:                 return dw_rgb_u8(0x6Cu, 0x8Fu, 0xD6u); /* #6C8FD6 Other */
    }
}

static DwRgbF dw_tier_srgb(uint32_t tier) {
    switch (tier) {
    case DW_SAFETY_SAFE_REGENERABLE:   return dw_rgb_u8(0x22u, 0xD3u, 0xA6u); /* #22D3A6 Safe turquoise */
    case DW_SAFETY_CAUTION_REDOWNLOAD: return dw_rgb_u8(0xFFu, 0xB6u, 0x48u); /* #FFB648 Caution amber */
    case DW_SAFETY_REVIEW_STATE:       return dw_rgb_u8(0xFFu, 0x70u, 0x5Du); /* #FF705D Review coral */
    default:                           return dw_rgb_u8(0x62u, 0x70u, 0x8Fu); /* #62708F Your Files, muted so it recedes */
    }
}

static DwRgbF dw_safety_srgb_color(const DwTree *tree, DwNodeId id, uint32_t *out_bucket) {
    static const uint32_t k_buckets[DW_SAFETY_COUNT] = { 9u, 10u, 11u, 8u };
    uint32_t tier = dw_tree_safety_tier(tree, id);
    if (out_bucket) {
        *out_bucket = k_buckets[tier];
    }
    return dw_tier_srgb(tier);
}

/*
 * Coral for the last day, then amber and gold, and blue once data is months old. The
 * two dusk tones in between keep the step from gold to blue from turning into grey.
 */
#define DW_AGE_STOPS 7
static DwRgbF dw_age_ramp_srgb(int64_t age_sec, uint32_t *out_bucket) {
    static const float knots[DW_AGE_STOPS] = {
        4.643856f,  /* 24h */
        7.400879f,  /* 7d */
        9.493855f,  /* 30d */
        10.077483f, /* 45d */
        10.577483f, /* 64d */
        11.077483f, /* 90d */
        13.096879f  /* 365d */
    };
    static const uint32_t buckets[DW_AGE_STOPS] = { 0u, 1u, 2u, 3u, 3u, 3u, 4u };
    const DwRgbF stops[DW_AGE_STOPS] = {
        dw_rgb_u8(0xFFu, 0x5Bu, 0x4Bu), /* <=24h Fiery coral */
        dw_rgb_u8(0xFFu, 0x9Au, 0x3Cu), /* 7d Luminous amber */
        dw_rgb_u8(0xEDu, 0xC8u, 0x4Au), /* 30d Warm gold */
        dw_rgb_u8(0xCFu, 0x9Du, 0x8Cu), /* 45d Dusk rose */
        dw_rgb_u8(0x96u, 0x8Bu, 0xC4u), /* 64d Dusk lilac */
        dw_rgb_u8(0x5Eu, 0x86u, 0xD2u), /* 90d Cool blue */
        dw_rgb_u8(0x46u, 0x53u, 0x8Au)  /* >=365d Deep indigo */
    };

    if (age_sec < 0) age_sec = 0;
    float age_hours = (float)((double)age_sec / 3600.0);

    if (age_hours <= 24.0f) {
        if (out_bucket) *out_bucket = 0u;
        float boost = (age_hours <= 2.0f)
                          ? 1.04f
                          : (1.04f - 0.04f * ((age_hours - 2.0f) / 22.0f));
        DwRgbF c = stops[0];
        c.r = dw_clampf(c.r * boost, 0.0f, 1.0f);
        c.g = dw_clampf(c.g * boost, 0.0f, 1.0f);
        c.b = dw_clampf(c.b * boost, 0.0f, 1.0f);
        return c;
    }

    float t = log2f(age_hours + 1.0f);
    int i = 0;
    while (i + 2 < DW_AGE_STOPS && t > knots[i + 1]) {
        ++i;
    }
    float u = dw_clampf((t - knots[i]) / (knots[i + 1] - knots[i]), 0.0f, 1.0f);
    if (out_bucket) *out_bucket = buckets[i + 1];
    return dw_rgb_lerp(stops[i], stops[i + 1], u);
}

static DwRgbF dw_time_srgb_color(const DwTree *tree,
                                 DwNodeId id,
                                 bool use_growth_diff,
                                 uint32_t *out_bucket) {
    if (use_growth_diff && tree->has_growth_diff) {
        int64_t delta = dw_tree_subtree_growth_delta(tree, id);
        const DwRgbF c_shrink_hi = dw_rgb_u8(0x22u, 0xD3u, 0xA6u);
        const DwRgbF c_shrink_lo = dw_rgb_u8(0x2Eu, 0x8Fu, 0x7Eu);
        const DwRgbF c_zero      = dw_rgb_u8(0x4Au, 0x4Au, 0x52u);
        const DwRgbF c_grow_lo   = dw_rgb_u8(0xE0u, 0x7Eu, 0x4Cu);
        const DwRgbF c_grow_hi   = dw_rgb_u8(0xFFu, 0x56u, 0x52u);
        if (delta == 0) {
            if (out_bucket) *out_bucket = 2u;
            return c_zero;
        }
        double abs_b = (delta < 0) ? -(double)delta : (double)delta;
        float abs_mb = (float)(abs_b / (1024.0 * 1024.0));
        float mag = dw_clampf(log10f(1.0f + abs_mb) / 4.0f, 0.0f, 1.0f);
        float s = (delta > 0) ? mag : -mag;
        if (out_bucket) {
            if (s <= -0.5f)      *out_bucket = 0u;
            else if (s < 0.0f)   *out_bucket = 1u;
            else if (s <= 0.5f)  *out_bucket = 3u;
            else                 *out_bucket = 4u;
        }
        if (s <= -0.5f) return dw_rgb_lerp(c_shrink_hi, c_shrink_lo, (s + 1.0f) * 2.0f);
        if (s < 0.0f)   return dw_rgb_lerp(c_shrink_lo, c_zero, (s + 0.5f) * 2.0f);
        if (s <= 0.5f)  return dw_rgb_lerp(c_zero, c_grow_lo, s * 2.0f);
        return dw_rgb_lerp(c_grow_lo, c_grow_hi, (s - 0.5f) * 2.0f);
    }

    return dw_age_ramp_srgb(dw_cushion_node_age(tree, id), out_bucket);
}

static DwRgbF dw_apfs_srgb_color(const DwTree *tree, DwNodeId id, uint32_t *out_bucket) {
    uint32_t flags = dw_tree_flags(tree, id);
    if ((flags & DW_FLAG_DATALESS) != 0u) {
        if (out_bucket) *out_bucket = 0u;
        return dw_rgb_u8(0x6Eu, 0x6Eu, 0x78u);
    }
    if ((flags & (DW_FLAG_CLONE_SHARED | DW_FLAG_CLONE_PARTIAL)) != 0u) {
        if (out_bucket) *out_bucket = 1u;
        return dw_rgb_u8(0x32u, 0xC0u, 0xE8u);
    }
    if ((flags & DW_FLAG_PURGEABLE) != 0u) {
        if (out_bucket) *out_bucket = 2u;
        return dw_rgb_u8(0xFFu, 0xB6u, 0x48u);
    }
    if ((flags & (DW_FLAG_SPARSE | DW_FLAG_COMPRESSED)) != 0u) {
        if (out_bucket) *out_bucket = 3u;
        return dw_rgb_u8(0x95u, 0x74u, 0xE2u);
    }
    if ((flags & DW_FLAG_HARDLINK_DUP) != 0u) {
        if (out_bucket) *out_bucket = 4u;
        return dw_rgb_u8(0x46u, 0x9Au, 0xBAu);
    }
    bool is_dir = (flags & DW_FLAG_DIR) != 0u;
    if (!is_dir) {
        {
            uint64_t alloc = dw_tree_subtree_alloc(tree, id);
            uint64_t priv = dw_tree_subtree_private(tree, id);
            if (alloc > 0u && priv < alloc) {
                if (out_bucket) *out_bucket = 1u;
                return dw_rgb_u8(0x32u, 0xC0u, 0xE8u);
            }
        }
    } else {
        uint64_t sub_alloc = dw_tree_subtree_alloc(tree, id);
        uint64_t sub_priv = dw_tree_subtree_private(tree, id);
        if (sub_alloc > 0u && sub_priv < sub_alloc && (sub_alloc - sub_priv) > sub_priv) {
            if (out_bucket) *out_bucket = 1u;
            return dw_rgb_u8(0x32u, 0xC0u, 0xE8u);
        }
    }
    if (out_bucket) *out_bucket = 5u;
    return dw_rgb_u8(0x55u, 0x55u, 0x5Eu);
}

/* Compute linear-RGB material color for node id (applying +/-4% sibling brightness jitter and spotlight dim). */
static DwRgbF dw_cushion_node_lin_color(const DwTree *tree,
                                        DwNodeId id,
                                        const DwCushionOptions *opts,
                                               bool apply_jitter,
                                        uint32_t *out_bucket,
                                        bool *out_dimmed) {
    uint32_t bucket = 0u;
    DwRgbF srgb;
    switch (opts->lens) {
    case DW_LENS_TYPE:
        bucket = dw_kinds_bucket(tree, id);
        srgb = dw_kinds_srgb_for_bucket(bucket);
        break;
    case DW_LENS_TIME:
        srgb = dw_time_srgb_color(tree, id, opts->use_growth_diff, &bucket);
        break;
    case DW_LENS_APFS:
        srgb = dw_apfs_srgb_color(tree, id, &bucket);
        break;
    case DW_LENS_SAFETY:
    default:
        srgb = dw_safety_srgb_color(tree, id, &bucket);
        break;
    }

    if (out_bucket != NULL) {
        *out_bucket = bucket;
    }

    /* Constant-hue +/-4% deterministic sibling brightness variation from stable (id, name) hash. */
    if (apply_jitter) {
        uint32_t h = dw_node_stable_hash(tree, id);
        float jitter = 0.96f + (float)(h & 0xFFu) * (0.08f / 255.0f);
        srgb.r = dw_clampf(srgb.r * jitter, 0.0f, 1.0f);
        srgb.g = dw_clampf(srgb.g * jitter, 0.0f, 1.0f);
        srgb.b = dw_clampf(srgb.b * jitter, 0.0f, 1.0f);
    }

    bool matches = true;
    if (opts->spotlight_tier >= 0 && opts->spotlight_tier < (int)DW_SAFETY_COUNT) {
        uint8_t tier = dw_tree_safety_tier(tree, id);
        if ((int)tier != opts->spotlight_tier) {
            matches = false;
        }
    }
    if (matches && opts->spotlight_ftype >= 0 && opts->spotlight_ftype < (int)DW_FTYPE_COUNT) {
        uint8_t ftype = dw_tree_dominant_type(tree, id);
        if ((int)ftype != opts->spotlight_ftype) {
            matches = false;
        }
    }
    if (matches && opts->age_window != DW_AGE_ALL) {
        if (!dw_tree_in_window(tree, id, opts->age_window)) {
            matches = false;
        }
    }

    if (out_dimmed != NULL) {
        *out_dimmed = !matches;
    }

    if (!matches) {
        /* Desaturate and dim non-matching tiles to ~22% sRGB brightness. */
        float gray = 0.2126f * srgb.r + 0.7152f * srgb.g + 0.0722f * srgb.b;
        srgb.r = dw_clampf((gray + 0.18f * (srgb.r - gray)) * 0.22f + 0.024f, 0.0f, 1.0f);
        srgb.g = dw_clampf((gray + 0.18f * (srgb.g - gray)) * 0.22f + 0.024f, 0.0f, 1.0f);
        srgb.b = dw_clampf((gray + 0.18f * (srgb.b - gray)) * 0.22f + 0.028f, 0.0f, 1.0f);
    }

    return dw_srgb_to_lin_rgb(srgb);
}

/* --------------------------------------------------------------------------
 * Physically calibrated linear-RGB lighting (key + opposing fill + pow-24 spec)
 * -------------------------------------------------------------------------- */

/* Key light L = normalize(-0.55, -0.60, 0.58) for broad diagonal dimensionality */
static const float DW_LIGHT_X = -0.550303f;
static const float DW_LIGHT_Y = -0.600330f;
static const float DW_LIGHT_Z =  0.580319f;

/* Opposing fill light F = normalize(0.65, 0.40, 0.64) */
static const float DW_FILL_X  =  0.652583f;
static const float DW_FILL_Y  =  0.401589f;
static const float DW_FILL_Z  =  0.642543f;

/* Half vector H = normalize(L + (0, 0, 1)) */
static const float DW_HALF_X  = -0.309538f;
static const float DW_HALF_Y  = -0.337678f;
static const float DW_HALF_Z  =  0.888909f;

/* Cap accumulated ancestor slope magnitude to 0.85f before adding leaf ridge. */
static const float DW_ANC_SLOPE_CAP    = 0.85f;
static const float DW_ANC_SLOPE_CAP_SQ = 0.7225f;

static inline int dw_round_px(float v, int max_dim) {
    int p = (int)floorf(v + 0.5f);
    if (p < 0) return 0;
    if (p > max_dim) return max_dim;
    return p;
}

static inline void dw_clamp_ancestor_slope(float *nx, float *ny) {
    float mag2 = (*nx) * (*nx) + (*ny) * (*ny);
    if (mag2 > DW_ANC_SLOPE_CAP_SQ) {
        float sc = DW_ANC_SLOPE_CAP / sqrtf(mag2);
        *nx *= sc;
        *ny *= sc;
    }
}

/*
 * Smooth 4-tier LOD leaf cushion rasterizer:
 *   >= 8x8:    full ancestor-clamped + leaf cushion + pow-24 specular + 0.84 crease
 *   4x4..7x7:  full diffuse + 60% specular, no crease
 *   2x2..3x3:  simplified diffuse (ancestor + leaf), no spec, no crease
 *   1px:       inherited ancestor shading only
 */
static void dw_rasterize_leaf_cushion(DwCushionBuffer *out,
                                      int ix0,
                                      int iy0,
                                      int ix1,
                                      int iy1,
                                      DwSurface anc_surf,
                                      float leaf_h,
                                      DwRgbF base_lin,
                                      bool dimmed,
                                      float ambient,
                                      DwNodeId hit_id) {
    if (ix0 >= ix1 || iy0 >= iy1) {
        return;
    }

    const int w = ix1 - ix0;
    const int h = iy1 - iy0;
    const int min_wh = (w < h) ? w : h;
    const size_t stride = (size_t)out->width;

    const float ia = ambient;
    const float key_w = 0.68f;
    const float fill_w = 0.10f;

    /* LOD 3 (1px strip): pure inherited ancestor shading. */
    if (min_wh <= 1) {
        const float anc_dnx = -2.0f * anc_surf.x2;
        const float anc_nx0 = -(2.0f * anc_surf.x2 * ((float)ix0 + 0.5f) + anc_surf.x1);
        for (int py = iy0; py < iy1; ++py) {
            float any = -(2.0f * anc_surf.y2 * ((float)py + 0.5f) + anc_surf.y1);
            size_t row_off = (size_t)(uint32_t)py * stride + (size_t)(uint32_t)ix0;
            uint32_t *pix = out->pixels_rgba + row_off;
            DwNodeId *hit = out->hit_map + row_off;
            float anx = anc_nx0;
            for (int i = 0; i < w; ++i) {
                float nx = anx;
                float ny = any;
                dw_clamp_ancestor_slope(&nx, &ny);
                float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + 1.0f);
                float ndotl = (nx * DW_LIGHT_X + ny * DW_LIGHT_Y + DW_LIGHT_Z) * inv_n;
                float ndotf = (nx * DW_FILL_X + ny * DW_FILL_Y + DW_FILL_Z) * inv_n;
                if (ndotl < 0.0f) ndotl = 0.0f;
                if (ndotf < 0.0f) ndotf = 0.0f;
                float diff = ia + key_w * ndotl + fill_w * ndotf;
                pix[i] = dw_pack_lin_rgb(base_lin.r * diff, base_lin.g * diff, base_lin.b * diff);
                hit[i] = hit_id;
                anx += anc_dnx;
            }
        }
        return;
    }

    /* Leaf own parabolic ridge (minimum leaf h = 0.42f, multiplier = 1.45f). */
    float eff_leaf_h = (leaf_h < 0.42f) ? 0.42f : leaf_h;
    DwSurface leaf_surf = { 0.0f, 0.0f, 0.0f, 0.0f };
    dw_surface_add_ridge(&leaf_surf, (float)ix0, (float)ix1, (float)iy0, (float)iy1,
                         eff_leaf_h * 1.45f);

    const float anc_dnx = -2.0f * anc_surf.x2;
    const float anc_nx0 = -(2.0f * anc_surf.x2 * ((float)ix0 + 0.5f) + anc_surf.x1);
    const float leaf_dnx = -2.0f * leaf_surf.x2;
    const float leaf_nx0 = -(2.0f * leaf_surf.x2 * ((float)ix0 + 0.5f) + leaf_surf.x1);

    /* LOD 2 (2x2..3x3): simplified diffuse, no specular, no crease. */
    if (min_wh < 4) {
        for (int py = iy0; py < iy1; ++py) {
            float any = -(2.0f * anc_surf.y2 * ((float)py + 0.5f) + anc_surf.y1);
            float lny = -(2.0f * leaf_surf.y2 * ((float)py + 0.5f) + leaf_surf.y1);
            size_t row_off = (size_t)(uint32_t)py * stride + (size_t)(uint32_t)ix0;
            uint32_t *pix = out->pixels_rgba + row_off;
            DwNodeId *hit = out->hit_map + row_off;
            float anx = anc_nx0;
            float lnx = leaf_nx0;
            for (int i = 0; i < w; ++i) {
                float cx = anx;
                float cy = any;
                dw_clamp_ancestor_slope(&cx, &cy);
                float nx = cx + lnx;
                float ny = cy + lny;
                float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + 1.0f);
                float ndotl = (nx * DW_LIGHT_X + ny * DW_LIGHT_Y + DW_LIGHT_Z) * inv_n;
                float ndotf = (nx * DW_FILL_X + ny * DW_FILL_Y + DW_FILL_Z) * inv_n;
                if (ndotl < 0.0f) ndotl = 0.0f;
                if (ndotf < 0.0f) ndotf = 0.0f;
                float diff = ia + key_w * ndotl + fill_w * ndotf;
                pix[i] = dw_pack_lin_rgb(base_lin.r * diff, base_lin.g * diff, base_lin.b * diff);
                hit[i] = hit_id;
                anx += anc_dnx;
                lnx += leaf_dnx;
            }
        }
        return;
    }

    /* LOD 0 (>=8x8) & LOD 1 (4x4..7x7): full key+fill diffuse + power-24 specular. */
    const bool use_crease = (min_wh >= 8);
    float spec_k = dimmed ? 0.038f : 0.153f;
    if (!use_crease) {
        spec_k *= 0.60f; /* 60% specular for 4x4..7x7 */
    }
    /* mix(1.0f, base_lin, 0.35f) = 0.65f + 0.35f * base_lin */
    const float spec_r = spec_k * (0.65f + 0.35f * base_lin.r);
    const float spec_g = spec_k * (0.65f + 0.35f * base_lin.g);
    const float spec_b = spec_k * (0.65f + 0.35f * base_lin.b);

    for (int py = iy0; py < iy1; ++py) {
        float any = -(2.0f * anc_surf.y2 * ((float)py + 0.5f) + anc_surf.y1);
        float lny = -(2.0f * leaf_surf.y2 * ((float)py + 0.5f) + leaf_surf.y1);

        size_t row_off = (size_t)(uint32_t)py * stride + (size_t)(uint32_t)ix0;
        uint32_t *pix = out->pixels_rgba + row_off;
        DwNodeId *hit = out->hit_map + row_off;
        const bool is_bot = use_crease && (py == iy1 - 1);

        float anx = anc_nx0;
        float lnx = leaf_nx0;
        for (int i = 0; i < w; ++i) {
            float cx = anx;
            float cy = any;
            dw_clamp_ancestor_slope(&cx, &cy);
            float nx = cx + lnx;
            float ny = cy + lny;
            float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + 1.0f);

            float ndotl = (nx * DW_LIGHT_X + ny * DW_LIGHT_Y + DW_LIGHT_Z) * inv_n;
            float ndotf = (nx * DW_FILL_X + ny * DW_FILL_Y + DW_FILL_Z) * inv_n;
            if (ndotl < 0.0f) ndotl = 0.0f;
            if (ndotf < 0.0f) ndotf = 0.0f;
            float diff = ia + key_w * ndotl + fill_w * ndotf;

            float ndoth = (nx * DW_HALF_X + ny * DW_HALF_Y + DW_HALF_Z) * inv_n;
            float spec_pow = 0.0f;
            if (ndoth > 0.0f) {
                /* Exact ndoth^24 in 5 multiplications */
                float s2 = ndoth * ndoth;
                float s4 = s2 * s2;
                float s8 = s4 * s4;
                spec_pow = s8 * s8 * s8;
            }

            float r_lin = base_lin.r * diff + spec_r * spec_pow;
            float g_lin = base_lin.g * diff + spec_g * spec_pow;
            float b_lin = base_lin.b * diff + spec_b * spec_pow;

            if (is_bot || (use_crease && i == w - 1)) {
                r_lin *= 0.84f;
                g_lin *= 0.84f;
                b_lin *= 0.84f;
            }

            pix[i] = dw_pack_lin_rgb(r_lin, g_lin, b_lin);
            hit[i] = hit_id;
            anx += anc_dnx;
            lnx += leaf_dnx;
        }
    }
}

/* --------------------------------------------------------------------------
 * Exact byte-weighted File Kind histogram & velvety woven-fabric micro-mosaic
 * -------------------------------------------------------------------------- */

typedef struct DwClusterHist {
    uint64_t bytes[DW_CUSHION_HIST_BUCKETS];
    double r_wsum[DW_CUSHION_HIST_BUCKETS];
    double g_wsum[DW_CUSHION_HIST_BUCKETS];
    double b_wsum[DW_CUSHION_HIST_BUCKETS];
    uint64_t total_bytes;
    bool all_dimmed;
} DwClusterHist;

static inline void dw_hist_init(DwClusterHist *h) {
    memset(h, 0, sizeof(*h));
    h->all_dimmed = true;
}

static inline void dw_hist_add(DwClusterHist *h,
                               uint32_t bucket,
                               uint64_t bytes,
                               DwRgbF lin_col,
                               bool dimmed) {
    if (bytes == 0u) {
        return;
    }
    if (bucket >= DW_CUSHION_HIST_BUCKETS) {
        bucket = 0u;
    }
    if (!dimmed) {
        h->all_dimmed = false;
    }
    if (UINT64_MAX - h->bytes[bucket] < bytes) {
        h->bytes[bucket] = UINT64_MAX;
    } else {
        h->bytes[bucket] += bytes;
    }
    if (UINT64_MAX - h->total_bytes < bytes) {
        h->total_bytes = UINT64_MAX;
    } else {
        h->total_bytes += bytes;
    }
    double w = (double)bytes;
    h->r_wsum[bucket] += (double)lin_col.r * w;
    h->g_wsum[bucket] += (double)lin_col.g * w;
    h->b_wsum[bucket] += (double)lin_col.b * w;
}

/*
 * Render aggregated sub-2px clusters as deterministic irregular 2-5 px woven
 * micro-cells sampled proportionally to the exact byte-weighted histogram,
 * with 25% reduced contrast and zero harsh borders so dense small-file clusters
 * shimmer like velvety woven fabric inside the sweeping parent cushion.
 */
static void dw_rasterize_woven_mosaic(DwCushionBuffer *out,
                                      int ix0,
                                      int iy0,
                                      int ix1,
                                      int iy1,
                                      DwSurface anc_surf,
                                      float cluster_h,
                                      const DwClusterHist *hist,
                                      float ambient,
                                      DwNodeId hit_id) {
    if (ix0 >= ix1 || iy0 >= iy1 || hist->total_bytes == 0u) {
        return;
    }

    /* Build per-bucket mean linear colors, global mean color, and 256-entry CDF LUT. */
    DwRgbF bucket_col[DW_CUSHION_HIST_BUCKETS];
    uint8_t cdf_lut[256];
    double mean_r = 0.0, mean_g = 0.0, mean_b = 0.0;
    double inv_total = 1.0 / (double)hist->total_bytes;

    for (uint32_t b = 0u; b < DW_CUSHION_HIST_BUCKETS; ++b) {
        if (hist->bytes[b] > 0u) {
            double inv_b = 1.0 / (double)hist->bytes[b];
            bucket_col[b].r = (float)(hist->r_wsum[b] * inv_b);
            bucket_col[b].g = (float)(hist->g_wsum[b] * inv_b);
            bucket_col[b].b = (float)(hist->b_wsum[b] * inv_b);
            mean_r += hist->r_wsum[b] * inv_total;
            mean_g += hist->g_wsum[b] * inv_total;
            mean_b += hist->b_wsum[b] * inv_total;
        } else {
            bucket_col[b].r = 0.0f;
            bucket_col[b].g = 0.0f;
            bucket_col[b].b = 0.0f;
        }
    }

    /* Reduce inter-cell contrast by 25% (blend 25% toward byte-weighted cluster mean). */
    DwRgbF mean_lin = { (float)mean_r, (float)mean_g, (float)mean_b };
    for (uint32_t b = 0u; b < DW_CUSHION_HIST_BUCKETS; ++b) {
        if (hist->bytes[b] > 0u) {
            bucket_col[b].r = mean_lin.r + 0.75f * (bucket_col[b].r - mean_lin.r);
            bucket_col[b].g = mean_lin.g + 0.75f * (bucket_col[b].g - mean_lin.g);
            bucket_col[b].b = mean_lin.b + 0.75f * (bucket_col[b].b - mean_lin.b);
        }
    }

    uint32_t lut_pos = 0u;
    uint32_t last_nonzero = 0u;
    double cum = 0.0;
    for (uint32_t b = 0u; b < DW_CUSHION_HIST_BUCKETS; ++b) {
        if (hist->bytes[b] == 0u) {
            continue;
        }
        last_nonzero = b;
        cum += (double)hist->bytes[b] * inv_total;
        uint32_t target = (uint32_t)(cum * 256.0 + 0.5);
        if (target > 256u) target = 256u;
        while (lut_pos < target) {
            cdf_lut[lut_pos++] = (uint8_t)b;
        }
    }
    while (lut_pos < 256u) {
        cdf_lut[lut_pos++] = (uint8_t)last_nonzero;
    }

    const int w = ix1 - ix0;
    const int h = iy1 - iy0;
    const int min_wh = (w < h) ? w : h;

    /* For tiny <= 3px strips, fall back cleanly to simplified LOD leaf shading. */
    if (min_wh < 4) {
        dw_rasterize_leaf_cushion(
            out, ix0, iy0, ix1, iy1, anc_surf, cluster_h,
            mean_lin, hist->all_dimmed, ambient, hit_id);
        return;
    }

    /* Broad parent ridge across the cluster so it sits seamlessly in its directory. */
    DwSurface cluster_surf = { 0.0f, 0.0f, 0.0f, 0.0f };
    dw_surface_add_ridge(&cluster_surf, (float)ix0, (float)ix1, (float)iy0, (float)iy1,
                         cluster_h * 0.58f);

    const float ia = ambient;
    const float key_w = 0.68f;
    const float fill_w = 0.10f;
    const float spec_k = hist->all_dimmed ? 0.021f : 0.0765f;
    /* Soft woven-fabric micro-pillow slope (25% reduced contrast, zero harsh borders). */
    const float micro_slope = 0.54f;

    const float anc_dnx = -2.0f * anc_surf.x2;
    const float anc_nx0 = -(2.0f * anc_surf.x2 * ((float)ix0 + 0.5f) + anc_surf.x1);
    const float cls_dnx = -2.0f * cluster_surf.x2;
    const float cls_nx0 = -(2.0f * cluster_surf.x2 * ((float)ix0 + 0.5f) + cluster_surf.x1);
    const size_t stride = (size_t)out->width;

    /* Walk irregular 2-5 px horizontal bands and irregular 2-5 px cells per band. */
    int local_y = 0;
    uint32_t band_idx = 0u;
    while (local_y < h) {
        uint32_t bh_hash = dw_hash_u32(band_idx * 19349663u ^ hit_id * 83492791u);
        int band_h = 2 + (int)(bh_hash & 3u); /* 2..5 px irregular band height */
        if (local_y + band_h > h) {
            band_h = h - local_y;
        }
        float inv_bh = 1.0f / (float)band_h;

        for (int my = 0; my < band_h; ++my) {
            int py = iy0 + local_y + my;
            float any = -(2.0f * anc_surf.y2 * ((float)py + 0.5f) + anc_surf.y1);
            float cny = -(2.0f * cluster_surf.y2 * ((float)py + 0.5f) + cluster_surf.y1);
            float v = ((float)my + 0.5f) * inv_bh;
            float micro_ny = micro_slope * (2.0f * v - 1.0f);

            size_t row_off = (size_t)(uint32_t)py * stride + (size_t)(uint32_t)ix0;
            uint32_t *pix = out->pixels_rgba + row_off;
            DwNodeId *hit = out->hit_map + row_off;

            float anx = anc_nx0;
            float cnx = cls_nx0;
            int local_x = 0;
            uint32_t cell_idx = 0u;

            while (local_x < w) {
                uint32_t ch = dw_hash_u32(
                    (cell_idx * 73856093u) ^ (band_idx * 19349663u) ^ (hit_id * 83492791u));
                int cell_w = 2 + (int)(ch & 3u); /* 2..5 px irregular cell width */
                if (local_x + cell_w > w) {
                    cell_w = w - local_x;
                }
                float inv_cw = 1.0f / (float)cell_w;

                uint8_t bkt = cdf_lut[(ch >> 8) & 0xFFu];
                DwRgbF bc = bucket_col[bkt];
                /* Subtle +/-3% woven fiber tone modulation */
                float fiber = 0.97f + (float)((ch >> 16) & 0x1Fu) * (0.06f / 31.0f);
                bc.r *= fiber;
                bc.g *= fiber;
                bc.b *= fiber;
                float spec_r = spec_k * (0.65f + 0.35f * bc.r);
                float spec_g = spec_k * (0.65f + 0.35f * bc.g);
                float spec_b = spec_k * (0.65f + 0.35f * bc.b);

                for (int mx = 0; mx < cell_w; ++mx) {
                    float u = ((float)mx + 0.5f) * inv_cw;
                    float cx = anx;
                    float cy = any;
                    dw_clamp_ancestor_slope(&cx, &cy);
                    float nx = cx + cnx + micro_slope * (2.0f * u - 1.0f);
                    float ny = cy + cny + micro_ny;
                    float inv_n = 1.0f / sqrtf(nx * nx + ny * ny + 1.0f);

                    float ndotl = (nx * DW_LIGHT_X + ny * DW_LIGHT_Y + DW_LIGHT_Z) * inv_n;
                    float ndotf = (nx * DW_FILL_X + ny * DW_FILL_Y + DW_FILL_Z) * inv_n;
                    if (ndotl < 0.0f) ndotl = 0.0f;
                    if (ndotf < 0.0f) ndotf = 0.0f;
                    float diff = ia + key_w * ndotl + fill_w * ndotf;

                    float ndoth = (nx * DW_HALF_X + ny * DW_HALF_Y + DW_HALF_Z) * inv_n;
                    float spec_pow = 0.0f;
                    if (ndoth > 0.0f) {
                        float s2 = ndoth * ndoth;
                        float s4 = s2 * s2;
                        float s8 = s4 * s4;
                        spec_pow = s8 * s8 * s8;
                    }

                    int idx_x = local_x + mx;
                    pix[idx_x] = dw_pack_lin_rgb(
                        bc.r * diff + spec_r * spec_pow,
                        bc.g * diff + spec_g * spec_pow,
                        bc.b * diff + spec_b * spec_pow);
                    hit[idx_x] = hit_id;
                    anx += anc_dnx;
                    cnx += cls_dnx;
                }

                local_x += cell_w;
                cell_idx++;
            }
        }

        local_y += band_h;
        band_idx++;
    }
}

/* Subtle 1px structural hairline around major Depth-0 directory blocks. */
static void dw_darken_frame_hairline(DwCushionBuffer *out,
                                     int ix0,
                                     int iy0,
                                     int ix1,
                                     int iy1) {
    if (ix1 - ix0 < 8 || iy1 - iy0 < 8) {
        return;
    }
    const size_t stride = (size_t)out->width;
    const int x_last = ix1 - 1;
    const int y_last = iy1 - 1;

    for (int x = ix0; x < ix1; ++x) {
        size_t top = (size_t)(uint32_t)iy0 * stride + (size_t)(uint32_t)x;
        size_t bot = (size_t)(uint32_t)y_last * stride + (size_t)(uint32_t)x;
        uint32_t pt = out->pixels_rgba[top];
        uint32_t pb = out->pixels_rgba[bot];
        out->pixels_rgba[top] = dw_pack_rgba(
            (uint8_t)(((pt & 0xFFu) * 165u) >> 8),
            (uint8_t)((((pt >> 8) & 0xFFu) * 165u) >> 8),
            (uint8_t)((((pt >> 16) & 0xFFu) * 165u) >> 8),
            0xFFu);
        out->pixels_rgba[bot] = dw_pack_rgba(
            (uint8_t)(((pb & 0xFFu) * 135u) >> 8),
            (uint8_t)((((pb >> 8) & 0xFFu) * 135u) >> 8),
            (uint8_t)((((pb >> 16) & 0xFFu) * 135u) >> 8),
            0xFFu);
    }
    for (int y = iy0 + 1; y < y_last; ++y) {
        size_t left = (size_t)(uint32_t)y * stride + (size_t)(uint32_t)ix0;
        size_t right = (size_t)(uint32_t)y * stride + (size_t)(uint32_t)x_last;
        uint32_t pl = out->pixels_rgba[left];
        uint32_t pr = out->pixels_rgba[right];
        out->pixels_rgba[left] = dw_pack_rgba(
            (uint8_t)(((pl & 0xFFu) * 165u) >> 8),
            (uint8_t)((((pl >> 8) & 0xFFu) * 165u) >> 8),
            (uint8_t)((((pl >> 16) & 0xFFu) * 165u) >> 8),
            0xFFu);
        out->pixels_rgba[right] = dw_pack_rgba(
            (uint8_t)(((pr & 0xFFu) * 135u) >> 8),
            (uint8_t)((((pr >> 8) & 0xFFu) * 135u) >> 8),
            (uint8_t)((((pr >> 16) & 0xFFu) * 135u) >> 8),
            0xFFu);
    }
}

/* --------------------------------------------------------------------------
 * Iterative squarified BFS layout and directory box collector
 * -------------------------------------------------------------------------- */

typedef struct DwCushionChild {
    DwNodeId id;
    uint64_t size;
} DwCushionChild;

typedef struct DwCushionJob {
    DwNodeId dir_id;
    float x0;
    float y0;
    float x1;
    float y1;
    DwSurface surf;
    float h_level;
    uint16_t depth;
} DwCushionJob;

static int dw_cushion_child_cmp_desc(const void *a, const void *b) {
    const DwCushionChild *ca = (const DwCushionChild *)a;
    const DwCushionChild *cb = (const DwCushionChild *)b;
    if (ca->size > cb->size) return -1;
    if (ca->size < cb->size) return 1;
    if (ca->id < cb->id) return -1;
    if (ca->id > cb->id) return 1;
    return 0;
}

static inline double dw_squarify_worst(double max_a,
                                       double min_a,
                                       double row_a,
                                       double side) {
    double s2 = side * side;
    double r2 = row_a * row_a;
    if (r2 <= 0.0 || s2 <= 0.0 || min_a <= 0.0) {
        return 1e30;
    }
    double w1 = (s2 * max_a) / r2;
    double w2 = r2 / (s2 * min_a);
    return (w1 > w2) ? w1 : w2;
}

static void dw_try_emit_dir_box(const DwTree *tree,
                                DwCushionBuffer *out,
                                DwNodeId dir_id,
                                float x0,
                                float y0,
                                float x1,
                                float y1,
                                uint16_t depth) {
    if (out->dir_box_count >= DW_CUSHION_MAX_DIR_BOXES || depth > 2u) {
        return;
    }
    float w = x1 - x0;
    float h = y1 - y0;
    bool qualify = false;
    if (depth == 0u) {
        qualify = (w >= 90.0f && h >= 44.0f);
    } else if (depth == 1u) {
        qualify = (w >= 120.0f && h >= 56.0f);
    } else {
        qualify = (w >= 170.0f && h >= 76.0f);
    }
    if (!qualify) {
        return;
    }

    if (out->dir_box_count == out->dir_box_cap) {
        uint32_t new_cap = DW_CUSHION_MAX_DIR_BOXES;
        DwCushionDirBox *nb = (DwCushionDirBox *)realloc(
            out->dir_boxes, (size_t)new_cap * sizeof(DwCushionDirBox));
        if (!nb) {
            return;
        }
        out->dir_boxes = nb;
        out->dir_box_cap = new_cap;
    }

    DwCushionDirBox *box = &out->dir_boxes[out->dir_box_count++];
    box->x = x0;
    box->y = y0;
    box->w = w;
    box->h = h;
    box->node_id = dir_id;
    box->depth = (uint8_t)depth;
    box->safety_tier = dw_tree_safety_tier(tree, dir_id);
}

/* --------------------------------------------------------------------------
 * Public API implementation
 * -------------------------------------------------------------------------- */

DwCushionOptions dw_cushion_options_default(void) {
    DwCushionOptions opts;
    opts.width = 0u;
    opts.height = 0u;
    opts.lens = DW_LENS_TYPE;
    opts.age_window = DW_AGE_ALL;
    opts.spotlight_tier = -1;
    opts.spotlight_ftype = -1;
    opts.cushion_height = 0.68f;
    opts.scale_factor = 0.72f;
    opts.ambient = 0.28f;
    opts.show_folder_frames = true;
    opts.use_growth_diff = false;
    return opts;
}

uint32_t dw_cushion_node_color(const DwTree *tree,
                               DwNodeId id,
                               const DwCushionOptions *opts,
                               bool *out_dimmed) {
    if (out_dimmed != NULL) {
        *out_dimmed = false;
    }
    if (tree == NULL || opts == NULL || id >= tree->count) {
        return dw_pack_rgba(0x4Au, 0x4Au, 0x52u, 0xFFu);
    }
    dw_ensure_color_luts();
    DwRgbF lin = dw_cushion_node_lin_color(tree, id, opts, false, NULL, out_dimmed);
    return dw_pack_lin_rgb(lin.r, lin.g, lin.b);
}

static uint32_t dw_pack_palette(DwRgbF srgb) {
    dw_ensure_color_luts();
    DwRgbF lin = dw_srgb_to_lin_rgb(srgb);
    return dw_pack_lin_rgb(lin.r, lin.g, lin.b);
}

uint32_t dw_cushion_age_color(int64_t age_sec) {
    return dw_pack_palette(dw_age_ramp_srgb(age_sec, NULL));
}

uint32_t dw_cushion_kind_color(uint32_t file_type) {
    return dw_pack_palette(dw_kinds_srgb_for_bucket(file_type));
}

uint32_t dw_cushion_tier_color(uint32_t safety_tier) {
    return dw_pack_palette(dw_tier_srgb(safety_tier));
}

void dw_cushion_buffer_init(DwCushionBuffer *buf) {
    if (!buf) {
        return;
    }
    buf->width = 0u;
    buf->height = 0u;
    buf->pixels_rgba = NULL;
    buf->hit_map = NULL;
    buf->dir_boxes = NULL;
    buf->dir_box_count = 0u;
    buf->dir_box_cap = 0u;
}

static void dw_free_canvas(DwCushionBuffer *buf) {
    const size_t pixel_count = (size_t)buf->width * (size_t)buf->height;
    dw_platform_free_pages(buf->pixels_rgba, pixel_count * sizeof(uint32_t));
    dw_platform_free_pages(buf->hit_map, pixel_count * sizeof(DwNodeId));
    buf->pixels_rgba = NULL;
    buf->hit_map = NULL;
}

void dw_cushion_buffer_destroy(DwCushionBuffer *buf) {
    if (!buf) {
        return;
    }
    dw_free_canvas(buf);
    free(buf->dir_boxes);
    dw_cushion_buffer_init(buf);
}

DwNodeId dw_cushion_hit_test(const DwCushionBuffer *buf, int px, int py) {
    if (!buf || !buf->hit_map || px < 0 || py < 0) {
        return DW_NODE_NONE;
    }
    uint32_t ux = (uint32_t)px;
    uint32_t uy = (uint32_t)py;
    if (ux >= buf->width || uy >= buf->height) {
        return DW_NODE_NONE;
    }
    return buf->hit_map[(size_t)uy * (size_t)buf->width + (size_t)ux];
}

DwError dw_cushion_render(const DwTree *tree,
                          DwNodeId root,
                          const DwCushionOptions *opts_in,
                          DwCushionBuffer *out) {
    if (!tree || !out) {
        return DW_ERR_INVALID_ARG;
    }

    dw_ensure_color_luts();

    DwCushionOptions opts = (opts_in != NULL) ? *opts_in : dw_cushion_options_default();
    out->dir_box_count = 0u;

    if (opts.width == 0u || opts.height == 0u) {
        return DW_OK;
    }
    if (opts.width > DW_CUSHION_MAX_DIM || opts.height > DW_CUSHION_MAX_DIM) {
        return DW_ERR_INVALID_ARG;
    }
    if (tree->count > 0u && root >= tree->count) {
        return DW_ERR_INVALID_ARG;
    }

    /* Ensure pixel and hit_map buffers match requested dimensions (reuse when unchanged). */
    size_t pixel_count = (size_t)opts.width * (size_t)opts.height;
    if (out->width != opts.width || out->height != opts.height ||
        out->pixels_rgba == NULL || out->hit_map == NULL) {
        uint32_t *new_px = (uint32_t *)dw_platform_alloc_pages(pixel_count * sizeof(uint32_t));
        DwNodeId *new_hit = (DwNodeId *)dw_platform_alloc_pages(pixel_count * sizeof(DwNodeId));
        if (!new_px || !new_hit) {
            dw_platform_free_pages(new_px, pixel_count * sizeof(uint32_t));
            dw_platform_free_pages(new_hit, pixel_count * sizeof(DwNodeId));
            return DW_ERR_OOM;
        }
        dw_free_canvas(out);
        out->pixels_rgba = new_px;
        out->hit_map = new_hit;
        out->width = opts.width;
        out->height = opts.height;
    }

    /* Clear canvas to deep basalt well (#0B0E14FF) and DW_NODE_NONE hit map. */
    const uint32_t bg_px = dw_pack_rgba(0x0Bu, 0x0Eu, 0x14u, 0xFFu);
    for (size_t i = 0u; i < pixel_count; ++i) {
        out->pixels_rgba[i] = bg_px;
        out->hit_map[i] = DW_NODE_NONE;
    }

    if (tree->count == 0u) {
        return DW_OK;
    }
    if (dw_tree_is_deleted(tree, root)) {
        return DW_OK;
    }

    const int W = (int)opts.width;
    const int H = (int)opts.height;
    const float h_init = (opts.cushion_height > 0.05f && opts.cushion_height <= 2.0f)
                             ? opts.cushion_height
                             : 0.68f;
    const float f_scale = (opts.scale_factor > 0.10f && opts.scale_factor <= 1.0f)
                              ? opts.scale_factor
                              : 0.72f;
    const float ambient = (opts.ambient > 0.02f && opts.ambient < 0.85f)
                              ? opts.ambient
                              : 0.28f;

    /* Single file or childless root renders as one full-canvas 3D cushion. */
    bool root_is_dir = dw_tree_is_dir(tree, root);
    bool root_has_kids = root_is_dir &&
                         (dw_tree_first_child(tree, root) != DW_NODE_NONE) &&
                         (dw_tree_first_child(tree, root) < tree->count);

    if (!root_has_kids) {
        if (dw_node_phys_size(tree, root) > 0u) {
            DwSurface s0 = { 0.0f, 0.0f, 0.0f, 0.0f };
            bool dimmed = false;
            DwRgbF col_lin = dw_cushion_node_lin_color(
                tree, root, &opts, true, NULL, &dimmed);
            dw_rasterize_leaf_cushion(
                out, 0, 0, W, H, s0, h_init, col_lin, dimmed, ambient, root);
        }
        return DW_OK;
    }

    /* Reusable scratch buffers: children array + explicit BFS work queue (no recursion). */
    DwCushionChild inline_children[512];
    DwCushionChild *children = inline_children;
    size_t children_cap = 512u;

    DwCushionJob inline_queue[512];
    DwCushionJob *queue = inline_queue;
    size_t queue_cap = 512u;
    size_t queue_head = 0u;
    size_t queue_tail = 0u;

    queue[queue_tail].dir_id = root;
    queue[queue_tail].x0 = 0.0f;
    queue[queue_tail].y0 = 0.0f;
    queue[queue_tail].x1 = (float)opts.width;
    queue[queue_tail].y1 = (float)opts.height;
    queue[queue_tail].surf.x1 = 0.0f;
    queue[queue_tail].surf.x2 = 0.0f;
    queue[queue_tail].surf.y1 = 0.0f;
    queue[queue_tail].surf.y2 = 0.0f;
    queue[queue_tail].h_level = h_init;
    queue[queue_tail].depth = 0u;
    queue_tail++;

    DwError err = DW_OK;

    while (queue_head < queue_tail) {
        DwCushionJob job = queue[queue_head++];
        float rw_f = job.x1 - job.x0;
        float rh_f = job.y1 - job.y0;
        double area_avail = (double)rw_f * (double)rh_f;
        int jx0 = dw_round_px(job.x0, W);
        int jy0 = dw_round_px(job.y0, H);
        int jx1 = dw_round_px(job.x1, W);
        int jy1 = dw_round_px(job.y1, H);
        if (jx0 >= jx1 || jy0 >= jy1) {
            continue;
        }

        /*
         * Gather positive-size children and build an exact byte-weighted File Kind
         * histogram for trailing sub-2px siblings. scanner.c's dw_tree_rollup()
         * sorts sibling lists descending by subtree_alloc, allowing O(visible)
         * early exit on 100k+ file directories while capturing accurate byte-weighted
         * histogram proportions across the first <= 512 tiny siblings.
         */
        uint64_t dir_hint = dw_node_phys_size(tree, job.dir_id);
        double est_scale = (dir_hint > 0u) ? (area_avail / (double)dir_hint) : 0.0;
        double thresh_sz = (est_scale > 0.0) ? ((DW_CUSHION_MIN_AREA / est_scale) * 0.5) : 0.0;

        uint64_t total_val = 0u;
        size_t kept_count = 0u;
        bool is_descending = true;
        uint64_t prev_sz = UINT64_MAX;
        DwNodeId prev_id = 0u;
        uint32_t consecutive_tiny = 0u;
        uint32_t steps = 0u;
        bool early_stopped = false;

        DwClusterHist tiny_hist;
        dw_hist_init(&tiny_hist);

        DwNodeId child = dw_tree_first_child(tree, job.dir_id);
        while (child != DW_NODE_NONE && child < tree->count && steps < tree->count) {
            uint64_t sz = dw_node_phys_size(tree, child);
            steps++;
            if (sz > 0u) {
                if (UINT64_MAX - total_val < sz) {
                    total_val = UINT64_MAX;
                } else {
                    total_val += sz;
                }
                if (steps > 1u && (sz > prev_sz || (sz == prev_sz && child < prev_id))) {
                    is_descending = false;
                }
                prev_sz = sz;
                prev_id = child;

                if (thresh_sz <= 0.0 || (double)sz >= thresh_sz) {
                    consecutive_tiny = 0u;
                    if (kept_count == children_cap) {
                        if (children_cap > (SIZE_MAX / 2u / sizeof(DwCushionChild))) {
                            err = DW_ERR_OOM;
                            break;
                        }
                        size_t new_cap = children_cap * 2u;
                        DwCushionChild *nc =
                            (children == inline_children)
                                ? (DwCushionChild *)malloc(new_cap * sizeof(DwCushionChild))
                                : (DwCushionChild *)realloc(children, new_cap * sizeof(DwCushionChild));
                        if (!nc) {
                            err = DW_ERR_OOM;
                            break;
                        }
                        if (children == inline_children) {
                            memcpy(nc, inline_children, kept_count * sizeof(DwCushionChild));
                        }
                        children = nc;
                        children_cap = new_cap;
                    }
                    children[kept_count].id = child;
                    children[kept_count].size = sz;
                    kept_count++;
                } else {
                    consecutive_tiny++;
                    uint32_t bkt = 0u;
                    bool td = false;
                    DwRgbF col_lin = dw_cushion_node_lin_color(
                        tree, child, &opts, false, &bkt, &td);
                    dw_hist_add(&tiny_hist, bkt, sz, col_lin, td);

                    if (dir_hint > 0u && is_descending &&
                        steps >= 512u && consecutive_tiny >= 256u &&
                        total_val <= dir_hint) {
                        total_val = dir_hint;
                        early_stopped = true;
                        break;
                    }
                }
            }
            child = dw_tree_next_sibling(tree, child);
        }

        if (err != DW_OK) {
            break;
        }

        /* Fallback re-gather if stale dir_hint overestimated total_val by > 2x. */
        if (!early_stopped && thresh_sz > 0.0 && total_val > 0u &&
            (double)total_val < (double)dir_hint * 0.5) {
            double exact_scale = area_avail / (double)total_val;
            kept_count = 0u;
            is_descending = true;
            prev_sz = UINT64_MAX;
            prev_id = 0u;
            steps = 0u;
            dw_hist_init(&tiny_hist);

            child = dw_tree_first_child(tree, job.dir_id);
            while (child != DW_NODE_NONE && child < tree->count && steps < tree->count) {
                uint64_t sz = dw_node_phys_size(tree, child);
                steps++;
                if (sz > 0u) {
                    if (((double)sz * exact_scale) >= DW_CUSHION_MIN_AREA) {
                        if (kept_count == children_cap) {
                            if (children_cap > (SIZE_MAX / 2u / sizeof(DwCushionChild))) {
                                err = DW_ERR_OOM;
                                break;
                            }
                            size_t new_cap = children_cap * 2u;
                            DwCushionChild *nc =
                                (children == inline_children)
                                    ? (DwCushionChild *)malloc(new_cap * sizeof(DwCushionChild))
                                    : (DwCushionChild *)realloc(children, new_cap * sizeof(DwCushionChild));
                            if (!nc) {
                                err = DW_ERR_OOM;
                                break;
                            }
                            if (children == inline_children) {
                                memcpy(nc, inline_children, kept_count * sizeof(DwCushionChild));
                            }
                            children = nc;
                            children_cap = new_cap;
                        }
                        if (kept_count > 0u && (sz > prev_sz || (sz == prev_sz && child < prev_id))) {
                            is_descending = false;
                        }
                        prev_sz = sz;
                        prev_id = child;
                        children[kept_count].id = child;
                        children[kept_count].size = sz;
                        kept_count++;
                    } else {
                        uint32_t bkt = 0u;
                        bool td = false;
                        DwRgbF col_lin = dw_cushion_node_lin_color(
                            tree, child, &opts, false, &bkt, &td);
                        dw_hist_add(&tiny_hist, bkt, sz, col_lin, td);
                    }
                }
                child = dw_tree_next_sibling(tree, child);
            }
            if (err != DW_OK) {
                break;
            }
        }

        if (total_val == 0u) {
            bool dimmed = false;
            DwRgbF col_lin = dw_cushion_node_lin_color(
                tree, job.dir_id, &opts, true, NULL, &dimmed);
            dw_rasterize_leaf_cushion(
                out, jx0, jy0, jx1, jy1, job.surf, job.h_level, col_lin, dimmed, ambient, job.dir_id);
            continue;
        }

        if (kept_count > 1u && !is_descending) {
            qsort(children, kept_count, sizeof(DwCushionChild), dw_cushion_child_cmp_desc);
        }

        /* Squarified layout (Bruls-Huizing-van Wijk) down to 2x2 px leaves. */
        double rx = (double)job.x0;
        double ry = (double)job.y0;
        double rw = (double)rw_f;
        double rh = (double)rh_f;
        uint64_t rem_val = total_val;
        size_t idx = 0u;
        float next_h = job.h_level * f_scale;

        while (idx < kept_count && rem_val > 0u) {
            if (rw < (double)DW_CUSHION_MIN_SIDE ||
                rh < (double)DW_CUSHION_MIN_SIDE ||
                (rw * rh) < DW_CUSHION_MIN_AREA) {
                break;
            }

            bool vertical_strip = (rw >= rh);
            double side = vertical_strip ? rh : rw;
            double area_scale = (rw * rh) / (double)rem_val;

            double first_area = (double)children[idx].size * area_scale;
            if (first_area < DW_CUSHION_MIN_AREA) {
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
                if (next_a < DW_CUSHION_MIN_AREA) {
                    break;
                }
                double new_area = row_area + next_a;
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
            if (strip_thick < (double)DW_CUSHION_MIN_SIDE) {
                break;
            }

            double cursor = vertical_strip ? ry : rx;
            double strip_end = vertical_strip ? (ry + rh) : (rx + rw);

            for (size_t k = row_start; k < row_end; ++k) {
                double frac = (row_val > 0u) ? ((double)children[k].size / (double)row_val) : 0.0;
                double span = side * frac;
                if (k + 1u == row_end) {
                    span = strip_end - cursor;
                    if (span < 0.0) span = 0.0;
                }

                float cx0, cy0, cx1, cy1;
                if (vertical_strip) {
                    cx0 = (float)rx;
                    cy0 = (float)cursor;
                    cx1 = (float)(rx + strip_thick);
                    cy1 = (float)(cursor + span);
                } else {
                    cx0 = (float)cursor;
                    cy0 = (float)ry;
                    cx1 = (float)(cursor + span);
                    cy1 = (float)(ry + strip_thick);
                }
                cursor += span;

                int ix0 = dw_round_px(cx0, W);
                int iy0 = dw_round_px(cy0, H);
                int ix1 = dw_round_px(cx1, W);
                int iy1 = dw_round_px(cy1, H);
                if (ix0 >= ix1 || iy0 >= iy1) {
                    continue;
                }

                DwNodeId cid = children[k].id;
                bool child_is_dir = dw_tree_is_dir(tree, cid);
                bool child_has_kids = child_is_dir &&
                                      (dw_tree_first_child(tree, cid) != DW_NODE_NONE) &&
                                      (dw_tree_first_child(tree, cid) < tree->count);

                float cw = cx1 - cx0;
                float ch = cy1 - cy0;

                if (child_is_dir && opts.show_folder_frames && job.depth <= 2u) {
                    dw_try_emit_dir_box(tree, out, cid, cx0, cy0, cx1, cy1, job.depth);
                }

                if (child_has_kids &&
                    job.depth < DW_CUSHION_MAX_DEPTH &&
                    cw >= DW_CUSHION_MIN_SIDE &&
                    ch >= DW_CUSHION_MIN_SIDE &&
                    ((double)cw * (double)ch) >= DW_CUSHION_MIN_AREA) {
                    /*
                     * Accumulate this directory's gentle parabolic ridge (0.52x multiplier;
                     * skip stacking duplicate ridges on >95% single-child wrappers).
                     */
                    DwSurface child_surf = job.surf;
                    bool is_wrapper = (job.depth > 0u) &&
                                      (((double)cw * (double)ch) > area_avail * 0.95);
                    if (!is_wrapper) {
                        dw_surface_add_ridge(&child_surf, cx0, cx1, cy0, cy1, job.h_level * 0.52f);
                    }

                    if (queue_tail == queue_cap) {
                        if (queue_head > 0u && queue_head >= (queue_cap / 2u)) {
                            size_t live = queue_tail - queue_head;
                            memmove(queue, queue + queue_head, live * sizeof(DwCushionJob));
                            queue_head = 0u;
                            queue_tail = live;
                        } else {
                            if (queue_cap > (SIZE_MAX / 2u / sizeof(DwCushionJob))) {
                                err = DW_ERR_OOM;
                                break;
                            }
                            size_t new_cap = queue_cap * 2u;
                            DwCushionJob *nq =
                                (queue == inline_queue)
                                    ? (DwCushionJob *)malloc(new_cap * sizeof(DwCushionJob))
                                    : (DwCushionJob *)realloc(queue, new_cap * sizeof(DwCushionJob));
                            if (!nq) {
                                err = DW_ERR_OOM;
                                break;
                            }
                            if (queue == inline_queue) {
                                memcpy(nq, inline_queue, queue_tail * sizeof(DwCushionJob));
                            }
                            queue = nq;
                            queue_cap = new_cap;
                        }
                    }

                    queue[queue_tail].dir_id = cid;
                    queue[queue_tail].x0 = cx0;
                    queue[queue_tail].y0 = cy0;
                    queue[queue_tail].x1 = cx1;
                    queue[queue_tail].y1 = cy1;
                    queue[queue_tail].surf = child_surf;
                    queue[queue_tail].h_level = next_h;
                    queue[queue_tail].depth = (uint16_t)(job.depth + 1u);
                    queue_tail++;
                } else {
                    bool dimmed = false;
                    DwRgbF col_lin = dw_cushion_node_lin_color(
                        tree, cid, &opts, true, NULL, &dimmed);
                    dw_rasterize_leaf_cushion(
                        out, ix0, iy0, ix1, iy1, job.surf, job.h_level,
                        col_lin, dimmed, ambient, cid);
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
         * Remainder micro-cluster: fold any remaining kept children into the exact
         * byte-weighted histogram and render a velvety irregular woven-fabric mosaic
         * nested inside the parent's sweeping 3D cushion surface.
         */
        int rx0 = dw_round_px((float)rx, W);
        int ry0 = dw_round_px((float)ry, H);
        int rx1 = dw_round_px((float)(rx + rw), W);
        int ry1 = dw_round_px((float)(ry + rh), H);
        if (rx0 < rx1 && ry0 < ry1) {
            while (idx < kept_count) {
                uint32_t bkt = 0u;
                bool td = false;
                DwRgbF col_lin = dw_cushion_node_lin_color(
                    tree, children[idx].id, &opts, false, &bkt, &td);
                dw_hist_add(&tiny_hist, bkt, children[idx].size, col_lin, td);
                idx++;
            }
            if (tiny_hist.total_bytes == 0u) {
                uint32_t bkt = 0u;
                bool pd = false;
                DwRgbF col_lin = dw_cushion_node_lin_color(
                    tree, job.dir_id, &opts, false, &bkt, &pd);
                dw_hist_add(&tiny_hist, bkt, (rem_val > 0u) ? rem_val : 1u, col_lin, pd);
            }

            dw_rasterize_woven_mosaic(
                out, rx0, ry0, rx1, ry1, job.surf, job.h_level,
                &tiny_hist, ambient, job.dir_id);
        }
    }

    /* Subtle 1px dark structural hairline around top-level Depth-0 directories. */
    if (err == DW_OK && opts.show_folder_frames) {
        for (uint32_t i = 0u; i < out->dir_box_count; ++i) {
            if (out->dir_boxes[i].depth == 0u) {
                int bx0 = dw_round_px(out->dir_boxes[i].x, W);
                int by0 = dw_round_px(out->dir_boxes[i].y, H);
                int bx1 = dw_round_px(out->dir_boxes[i].x + out->dir_boxes[i].w, W);
                int by1 = dw_round_px(out->dir_boxes[i].y + out->dir_boxes[i].h, H);
                dw_darken_frame_hairline(out, bx0, by0, bx1, by1);
            }
        }
    }

    if (children != inline_children) {
        free(children);
    }
    if (queue != inline_queue) {
        free(queue);
    }
    return err;
}
