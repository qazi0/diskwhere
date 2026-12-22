#include "ui_internal.h"

#include "dw_platform.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define DW_ATLAS_DIM        1024
#define DW_ATLAS_MAX_PAGES  4
#define DW_GLYPH_PAD        1
#define DW_GLYPH_INIT_CAP   2048u

static const float k_font_logical_pt[DW_FONT_SIZE_COUNT] = {
    11.0f, 12.0f, 13.0f, 14.0f, 15.0f, 16.0f, 10.0f, 9.0f
};

typedef struct DwAtlasPage {
    SDL_Texture *texture;
    uint8_t *pixels; /* DW_ATLAS_DIM * DW_ATLAS_DIM * 4 (RGBA32: white + alpha) */
    int shelf_x;
    int shelf_y;
    int shelf_h;
    int dirty_y0;
    int dirty_y1;
    bool dirty;
} DwAtlasPage;

typedef struct DwGlyphEntry {
    uint64_t key;
    bool occupied;
    uint8_t page;
    uint32_t glyph_index;
    int16_t bearing_x;
    int16_t bearing_y;
    uint16_t w;
    uint16_t h;
    float advance_phys;
    float u0;
    float v0;
    float u1;
    float v1;
} DwGlyphEntry;

typedef struct DwFontMetricsCache {
    bool valid;
    float ascent_log;
    float descent_log;
    float line_height_log;
    float cap_height_log;
} DwFontMetricsCache;

typedef struct DwGlyphBatch {
    SDL_Vertex *verts;
    int *indices;
    size_t quad_count;
    size_t quad_cap;
    int active_page;
} DwGlyphBatch;

struct DwFontManager {
    SDL_Renderer *renderer;
    FT_Library ft_lib;
    FT_Face faces[DW_FONT_STYLE_COUNT];
    bool face_has_kerning[DW_FONT_STYLE_COUNT];
    float display_scale;

    DwAtlasPage pages[DW_ATLAS_MAX_PAGES];
    int page_count;

    DwGlyphEntry *table;
    uint32_t table_cap;
    uint32_t table_count;

    DwFontMetricsCache metrics[DW_FONT_STYLE_COUNT][DW_FONT_SIZE_COUNT];

    DwGlyphBatch batch;
    bool batching;
};

static uint32_t dw_utf8_decode(const char **cursor) {
    const unsigned char *s = (const unsigned char *)(*cursor);
    if (s == NULL || s[0] == 0u) {
        return 0u;
    }
    unsigned char c0 = s[0];
    if (c0 < 0x80u) {
        *cursor += 1;
        return (uint32_t)c0;
    }
    if ((c0 & 0xE0u) == 0xC0u && (s[1] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(c0 & 0x1Fu) << 6) | (uint32_t)(s[1] & 0x3Fu);
        *cursor += 2;
        return (cp >= 0x80u) ? cp : 0xFFFDu;
    }
    if ((c0 & 0xF0u) == 0xE0u &&
        (s[1] & 0xC0u) == 0x80u &&
        (s[2] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(c0 & 0x0Fu) << 12) |
                      ((uint32_t)(s[1] & 0x3Fu) << 6) |
                      (uint32_t)(s[2] & 0x3Fu);
        *cursor += 3;
        return (cp >= 0x800u) ? cp : 0xFFFDu;
    }
    if ((c0 & 0xF8u) == 0xF0u &&
        (s[1] & 0xC0u) == 0x80u &&
        (s[2] & 0xC0u) == 0x80u &&
        (s[3] & 0xC0u) == 0x80u) {
        uint32_t cp = ((uint32_t)(c0 & 0x07u) << 18) |
                      ((uint32_t)(s[1] & 0x3Fu) << 12) |
                      ((uint32_t)(s[2] & 0x3Fu) << 6) |
                      (uint32_t)(s[3] & 0x3Fu);
        *cursor += 4;
        return (cp >= 0x10000u && cp <= 0x10FFFFu) ? cp : 0xFFFDu;
    }
    *cursor += 1;
    return 0xFFFDu;
}

static size_t dw_utf8_char_len(const char *s) {
    const unsigned char c = (unsigned char)s[0];
    if (c == 0u) {
        return 0u;
    }
    if (c < 0x80u) {
        return 1u;
    }
    if ((c & 0xE0u) == 0xC0u && s[1] != '\0') {
        return 2u;
    }
    if ((c & 0xF0u) == 0xE0u && s[1] != '\0' && s[2] != '\0') {
        return 3u;
    }
    if ((c & 0xF8u) == 0xF0u && s[1] != '\0' && s[2] != '\0' && s[3] != '\0') {
        return 4u;
    }
    return 1u;
}

static uint64_t dw_glyph_make_key(DwFontStyle style, DwFontSize size, uint32_t cp) {
    return ((uint64_t)(uint32_t)style << 40) |
           ((uint64_t)(uint32_t)size << 32) |
           (uint64_t)cp;
}

static uint64_t dw_hash_u64(uint64_t x) {
    x ^= x >> 30;
    x *= UINT64_C(0xBF58476D1CE4E5B9);
    x ^= x >> 27;
    x *= UINT64_C(0x94D049BB133111EB);
    x ^= x >> 31;
    return x;
}

static void dw_apply_var_weight(FT_Library lib, FT_Face face, float weight) {
    if (face == NULL || !FT_HAS_MULTIPLE_MASTERS(face)) {
        return;
    }
    FT_MM_Var *mm_var = NULL;
    if (FT_Get_MM_Var(face, &mm_var) != 0 || mm_var == NULL) {
        return;
    }
    FT_UInt axis_count = mm_var->num_axis;
    if (axis_count > 16u) {
        axis_count = 16u;
    }
    FT_Fixed coords[16];
    bool found_wght = false;
    for (FT_UInt i = 0; i < axis_count; ++i) {
        coords[i] = mm_var->axis[i].def;
        if (mm_var->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
            FT_Fixed desired = (FT_Fixed)llround((double)weight * 65536.0);
            if (desired < mm_var->axis[i].minimum) {
                desired = mm_var->axis[i].minimum;
            }
            if (desired > mm_var->axis[i].maximum) {
                desired = mm_var->axis[i].maximum;
            }
            coords[i] = desired;
            found_wght = true;
        }
    }
    if (found_wght) {
        (void)FT_Set_Var_Design_Coordinates(face, axis_count, coords);
    }
    (void)FT_Done_MM_Var(lib, mm_var);
}

static FT_Face dw_try_load_face(FT_Library lib,
                                const char *path,
                                FT_Long face_index,
                                float weight) {
    if (path == NULL || path[0] == '\0') {
        return NULL;
    }
    FT_Face face = NULL;
    if (FT_New_Face(lib, path, face_index, &face) != 0 || face == NULL) {
        return NULL;
    }
    if (FT_HAS_MULTIPLE_MASTERS(face)) {
        dw_apply_var_weight(lib, face, weight);
    }
    return face;
}

static FT_Face dw_load_from_candidates(FT_Library lib,
                                       const char *primary_path,
                                       const char *const *fallbacks,
                                       size_t fallback_count,
                                       bool prefer_bold_subface,
                                       float weight) {
    const char *candidates[12];
    size_t n = 0;
    if (primary_path != NULL && primary_path[0] != '\0') {
        candidates[n++] = primary_path;
    }
    for (size_t i = 0; i < fallback_count && n < 12u; ++i) {
        candidates[n++] = fallbacks[i];
    }

    for (size_t i = 0; i < n; ++i) {
        const char *p = candidates[i];
        FT_Face probe = dw_try_load_face(lib, p, 0, weight);
        if (probe == NULL) {
            continue;
        }
        if (prefer_bold_subface && !FT_HAS_MULTIPLE_MASTERS(probe) && probe->num_faces > 1) {
            /* Check if subface 1 is a bold variant inside a .ttc collection. */
            FT_Face bold_face = dw_try_load_face(lib, p, 1, weight);
            if (bold_face != NULL) {
                if ((bold_face->style_flags & FT_STYLE_FLAG_BOLD) != 0) {
                    FT_Done_Face(probe);
                    return bold_face;
                }
                FT_Done_Face(bold_face);
            }
        }
        return probe;
    }
    return NULL;
}

static void dw_load_all_faces(DwFontManager *mgr) {
    DwFontPaths paths;
    memset(&paths, 0, sizeof(paths));
    (void)dw_platform_default_font_paths(&paths);

#if defined(__APPLE__)
    static const char *const k_sans_fallbacks[] = {
        "/System/Library/Fonts/SFNS.ttf",
        "/System/Library/Fonts/HelveticaNeue.ttc",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/Supplemental/Arial.ttf"
    };
    static const char *const k_mono_fallbacks[] = {
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "/System/Library/Fonts/Monaco.ttf"
    };
#elif defined(_WIN32)
    static const char *const k_sans_fallbacks[] = {
        "C:\\Windows\\Fonts\\segoeui.ttf",
        "C:\\Windows\\Fonts\\arial.ttf"
    };
    static const char *const k_mono_fallbacks[] = {
        "C:\\Windows\\Fonts\\CascadiaMono.ttf",
        "C:\\Windows\\Fonts\\consola.ttf"
    };
#else
    static const char *const k_sans_fallbacks[] = {
        "/usr/share/fonts/truetype/inter/Inter-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf"
    };
    static const char *const k_mono_fallbacks[] = {
        "/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf"
    };
#endif

    const size_t n_sans = sizeof(k_sans_fallbacks) / sizeof(k_sans_fallbacks[0]);
    const size_t n_mono = sizeof(k_mono_fallbacks) / sizeof(k_mono_fallbacks[0]);

    mgr->faces[DW_FONT_SANS_REGULAR] = dw_load_from_candidates(
        mgr->ft_lib, paths.sans_regular, k_sans_fallbacks, n_sans, false, 400.0f);

    mgr->faces[DW_FONT_SANS_MEDIUM] = dw_load_from_candidates(
        mgr->ft_lib, paths.sans_regular, k_sans_fallbacks, n_sans, false, 500.0f);

    const char *bold_primary = (paths.sans_bold[0] != '\0') ? paths.sans_bold : paths.sans_regular;
    /* Prefer variable weight 600 on SFNS.ttf if sans_regular is variable, else sans_bold. */
    if (mgr->faces[DW_FONT_SANS_REGULAR] != NULL &&
        FT_HAS_MULTIPLE_MASTERS(mgr->faces[DW_FONT_SANS_REGULAR])) {
        mgr->faces[DW_FONT_SANS_SEMIBOLD] = dw_load_from_candidates(
            mgr->ft_lib, paths.sans_regular, k_sans_fallbacks, n_sans, false, 600.0f);
    } else {
        mgr->faces[DW_FONT_SANS_SEMIBOLD] = dw_load_from_candidates(
            mgr->ft_lib, bold_primary, k_sans_fallbacks, n_sans, true, 600.0f);
    }

    mgr->faces[DW_FONT_MONO_REGULAR] = dw_load_from_candidates(
        mgr->ft_lib, paths.mono_regular, k_mono_fallbacks, n_mono, false, 400.0f);

    mgr->faces[DW_FONT_MONO_BOLD] = dw_load_from_candidates(
        mgr->ft_lib, paths.mono_regular, k_mono_fallbacks, n_mono, true, 600.0f);

    for (int i = 0; i < DW_FONT_STYLE_COUNT; ++i) {
        if (mgr->faces[i] != NULL) {
            mgr->face_has_kerning[i] = FT_HAS_KERNING(mgr->faces[i]) != 0;
        }
    }
}

static FT_Face dw_resolve_face(const DwFontManager *mgr, DwFontStyle style, DwFontStyle *out_actual) {
    if ((int)style >= 0 && style < DW_FONT_STYLE_COUNT && mgr->faces[style] != NULL) {
        if (out_actual != NULL) {
            *out_actual = style;
        }
        return mgr->faces[style];
    }
    if (mgr->faces[DW_FONT_SANS_REGULAR] != NULL) {
        if (out_actual != NULL) {
            *out_actual = DW_FONT_SANS_REGULAR;
        }
        return mgr->faces[DW_FONT_SANS_REGULAR];
    }
    for (int i = 0; i < DW_FONT_STYLE_COUNT; ++i) {
        if (mgr->faces[i] != NULL) {
            if (out_actual != NULL) {
                *out_actual = (DwFontStyle)i;
            }
            return mgr->faces[i];
        }
    }
    if (out_actual != NULL) {
        *out_actual = DW_FONT_SANS_REGULAR;
    }
    return NULL;
}

static FT_UInt dw_phys_pixel_size(const DwFontManager *mgr, DwFontSize size) {
    int idx = (int)size;
    if (idx < 0 || idx >= DW_FONT_SIZE_COUNT) {
        idx = (int)DW_FONT_12;
    }
    float px = roundf(k_font_logical_pt[idx] * mgr->display_scale);
    if (px < 8.0f) {
        px = 8.0f;
    }
    return (FT_UInt)px;
}

static bool dw_atlas_add_page(DwFontManager *mgr) {
    if (mgr->page_count >= DW_ATLAS_MAX_PAGES) {
        return false;
    }
    DwAtlasPage *page = &mgr->pages[mgr->page_count];
    memset(page, 0, sizeof(*page));

    page->pixels = (uint8_t *)calloc((size_t)DW_ATLAS_DIM * (size_t)DW_ATLAS_DIM * 4u, 1u);
    if (page->pixels == NULL) {
        return false;
    }
    page->texture = SDL_CreateTexture(mgr->renderer,
                                      SDL_PIXELFORMAT_RGBA32,
                                      SDL_TEXTUREACCESS_STATIC,
                                      DW_ATLAS_DIM,
                                      DW_ATLAS_DIM);
    if (page->texture == NULL) {
        free(page->pixels);
        page->pixels = NULL;
        return false;
    }
    (void)SDL_SetTextureBlendMode(page->texture, SDL_BLENDMODE_BLEND);
    (void)SDL_SetTextureScaleMode(page->texture, SDL_SCALEMODE_NEAREST);

    page->shelf_x = DW_GLYPH_PAD;
    page->shelf_y = DW_GLYPH_PAD;
    page->shelf_h = 0;
    page->dirty_y0 = 0;
    page->dirty_y1 = DW_ATLAS_DIM;
    page->dirty = true;

    mgr->page_count += 1;
    return true;
}

static void dw_atlas_destroy_pages(DwFontManager *mgr) {
    for (int i = 0; i < mgr->page_count; ++i) {
        if (mgr->pages[i].texture != NULL) {
            SDL_DestroyTexture(mgr->pages[i].texture);
            mgr->pages[i].texture = NULL;
        }
        free(mgr->pages[i].pixels);
        mgr->pages[i].pixels = NULL;
    }
    mgr->page_count = 0;
}

static void dw_atlas_upload_dirty(DwFontManager *mgr, int page_idx) {
    if (page_idx < 0 || page_idx >= mgr->page_count) {
        return;
    }
    DwAtlasPage *page = &mgr->pages[page_idx];
    if (!page->dirty || page->texture == NULL || page->pixels == NULL) {
        return;
    }
    int y0 = page->dirty_y0;
    int y1 = page->dirty_y1;
    if (y0 < 0) {
        y0 = 0;
    }
    if (y1 > DW_ATLAS_DIM) {
        y1 = DW_ATLAS_DIM;
    }
    if (y1 > y0) {
        SDL_Rect rect;
        rect.x = 0;
        rect.y = y0;
        rect.w = DW_ATLAS_DIM;
        rect.h = y1 - y0;
        const size_t pitch = (size_t)DW_ATLAS_DIM * 4u;
        const uint8_t *src = page->pixels + (size_t)y0 * pitch;
        (void)SDL_UpdateTexture(page->texture, &rect, src, (int)pitch);
    }
    page->dirty = false;
    page->dirty_y0 = DW_ATLAS_DIM;
    page->dirty_y1 = 0;
}

static bool dw_glyph_table_grow(DwFontManager *mgr) {
    uint32_t new_cap = (mgr->table_cap == 0u) ? DW_GLYPH_INIT_CAP : (mgr->table_cap * 2u);
    DwGlyphEntry *new_tbl = (DwGlyphEntry *)calloc((size_t)new_cap, sizeof(DwGlyphEntry));
    if (new_tbl == NULL) {
        return false;
    }
    uint32_t mask = new_cap - 1u;
    for (uint32_t i = 0; i < mgr->table_cap; ++i) {
        if (!mgr->table[i].occupied) {
            continue;
        }
        uint32_t slot = (uint32_t)(dw_hash_u64(mgr->table[i].key) & (uint64_t)mask);
        while (new_tbl[slot].occupied) {
            slot = (slot + 1u) & mask;
        }
        new_tbl[slot] = mgr->table[i];
    }
    free(mgr->table);
    mgr->table = new_tbl;
    mgr->table_cap = new_cap;
    return true;
}

static DwGlyphEntry *dw_glyph_lookup(const DwFontManager *mgr, uint64_t key) {
    if (mgr->table == NULL || mgr->table_cap == 0u) {
        return NULL;
    }
    uint32_t mask = mgr->table_cap - 1u;
    uint32_t slot = (uint32_t)(dw_hash_u64(key) & (uint64_t)mask);
    for (uint32_t probe = 0; probe < mgr->table_cap; ++probe) {
        DwGlyphEntry *e = &mgr->table[slot];
        if (!e->occupied) {
            return NULL;
        }
        if (e->key == key) {
            return e;
        }
        slot = (slot + 1u) & mask;
    }
    return NULL;
}

static DwGlyphEntry *dw_glyph_insert(DwFontManager *mgr, const DwGlyphEntry *entry) {
    if (mgr->table_cap == 0u || (mgr->table_count + 1u) * 10u >= mgr->table_cap * 7u) {
        if (!dw_glyph_table_grow(mgr)) {
            return NULL;
        }
    }
    uint32_t mask = mgr->table_cap - 1u;
    uint32_t slot = (uint32_t)(dw_hash_u64(entry->key) & (uint64_t)mask);
    while (mgr->table[slot].occupied) {
        if (mgr->table[slot].key == entry->key) {
            mgr->table[slot] = *entry;
            return &mgr->table[slot];
        }
        slot = (slot + 1u) & mask;
    }
    mgr->table[slot] = *entry;
    mgr->table[slot].occupied = true;
    mgr->table_count += 1u;
    return &mgr->table[slot];
}

static bool dw_atlas_alloc_rect(DwFontManager *mgr, int w, int h, int *out_page, int *out_x, int *out_y) {
    if (w <= 0 || h <= 0 || w + DW_GLYPH_PAD * 2 > DW_ATLAS_DIM || h + DW_GLYPH_PAD * 2 > DW_ATLAS_DIM) {
        return false;
    }
    if (mgr->page_count == 0) {
        if (!dw_atlas_add_page(mgr)) {
            return false;
        }
    }
    for (;;) {
        int p_idx = mgr->page_count - 1;
        DwAtlasPage *page = &mgr->pages[p_idx];
        if (page->shelf_x + w + DW_GLYPH_PAD <= DW_ATLAS_DIM &&
            page->shelf_y + h + DW_GLYPH_PAD <= DW_ATLAS_DIM) {
            *out_page = p_idx;
            *out_x = page->shelf_x;
            *out_y = page->shelf_y;
            page->shelf_x += w + DW_GLYPH_PAD;
            if (h > page->shelf_h) {
                page->shelf_h = h;
            }
            return true;
        }
        /* Advance to next shelf on current page. */
        int next_y = page->shelf_y + page->shelf_h + DW_GLYPH_PAD;
        if (next_y + h + DW_GLYPH_PAD <= DW_ATLAS_DIM) {
            page->shelf_x = DW_GLYPH_PAD;
            page->shelf_y = next_y;
            page->shelf_h = h;
            *out_page = p_idx;
            *out_x = page->shelf_x;
            *out_y = page->shelf_y;
            page->shelf_x += w + DW_GLYPH_PAD;
            return true;
        }
        /* Page full: allocate another page if under cap. */
        if (!dw_atlas_add_page(mgr)) {
            return false;
        }
    }
}

static const DwGlyphEntry *dw_get_or_rasterize_glyph(DwFontManager *mgr,
                                                     DwFontStyle style,
                                                     DwFontSize size,
                                                     uint32_t cp) {
    DwFontStyle actual_style = style;
    FT_Face face = dw_resolve_face(mgr, style, &actual_style);
    if (face == NULL) {
        return NULL;
    }
    uint64_t key = dw_glyph_make_key(actual_style, size, cp);
    DwGlyphEntry *found = dw_glyph_lookup(mgr, key);
    if (found != NULL) {
        return found;
    }

    FT_UInt phys_px = dw_phys_pixel_size(mgr, size);
    if (FT_Set_Pixel_Sizes(face, 0u, phys_px) != 0) {
        return NULL;
    }

    FT_UInt glyph_idx = FT_Get_Char_Index(face, (FT_ULong)cp);
    if (glyph_idx == 0u && cp != (uint32_t)'?') {
        FT_UInt q_idx = FT_Get_Char_Index(face, (FT_ULong)'?');
        if (q_idx != 0u) {
            glyph_idx = q_idx;
        }
    }

    if (FT_Load_Glyph(face, glyph_idx, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) != 0) {
        return NULL;
    }

    FT_GlyphSlot slot = face->glyph;
    const FT_Bitmap *bmp = &slot->bitmap;

    DwGlyphEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.key = key;
    entry.occupied = true;
    entry.glyph_index = (uint32_t)glyph_idx;
    entry.bearing_x = (int16_t)slot->bitmap_left;
    entry.bearing_y = (int16_t)slot->bitmap_top;
    entry.w = (uint16_t)bmp->width;
    entry.h = (uint16_t)bmp->rows;
    entry.advance_phys = (float)slot->advance.x / 64.0f;

    if (bmp->width > 0u && bmp->rows > 0u && bmp->buffer != NULL) {
        int page_idx = 0;
        int ax = 0;
        int ay = 0;
        if (dw_atlas_alloc_rect(mgr, (int)bmp->width, (int)bmp->rows, &page_idx, &ax, &ay)) {
            DwAtlasPage *page = &mgr->pages[page_idx];
            int pitch = bmp->pitch;
            for (unsigned int row = 0; row < bmp->rows; ++row) {
                const uint8_t *src_row = (pitch >= 0)
                    ? (bmp->buffer + (size_t)row * (size_t)pitch)
                    : (bmp->buffer + (size_t)(bmp->rows - 1u - row) * (size_t)(-pitch));
                uint8_t *dst_row = page->pixels +
                    ((size_t)(ay + (int)row) * (size_t)DW_ATLAS_DIM + (size_t)ax) * 4u;
                for (unsigned int col = 0; col < bmp->width; ++col) {
                    uint8_t alpha = 0u;
                    if (bmp->pixel_mode == FT_PIXEL_MODE_GRAY) {
                        alpha = src_row[col];
                    } else if (bmp->pixel_mode == FT_PIXEL_MODE_MONO) {
                        uint8_t byte_val = src_row[col >> 3];
                        alpha = ((byte_val & (uint8_t)(0x80u >> (col & 7u))) != 0u) ? 255u : 0u;
                    }
                    dst_row[col * 4u + 0u] = 255u;
                    dst_row[col * 4u + 1u] = 255u;
                    dst_row[col * 4u + 2u] = 255u;
                    dst_row[col * 4u + 3u] = alpha;
                }
            }
            if (!page->dirty || ay < page->dirty_y0) {
                page->dirty_y0 = ay;
            }
            if (!page->dirty || (ay + (int)bmp->rows) > page->dirty_y1) {
                page->dirty_y1 = ay + (int)bmp->rows;
            }
            page->dirty = true;

            const float inv_dim = 1.0f / (float)DW_ATLAS_DIM;
            entry.page = (uint8_t)page_idx;
            entry.u0 = (float)ax * inv_dim;
            entry.v0 = (float)ay * inv_dim;
            entry.u1 = (float)(ax + (int)bmp->width) * inv_dim;
            entry.v1 = (float)(ay + (int)bmp->rows) * inv_dim;
        } else {
            entry.w = 0u;
            entry.h = 0u;
        }
    }

    return dw_glyph_insert(mgr, &entry);
}

static void dw_ensure_metrics(DwFontManager *mgr, DwFontStyle style, DwFontSize size) {
    int si = (int)style;
    int zi = (int)size;
    if (si < 0 || si >= DW_FONT_STYLE_COUNT) {
        si = 0;
    }
    if (zi < 0 || zi >= DW_FONT_SIZE_COUNT) {
        zi = (int)DW_FONT_12;
    }
    DwFontMetricsCache *mc = &mgr->metrics[si][zi];
    if (mc->valid) {
        return;
    }
    DwFontStyle actual_style = (DwFontStyle)si;
    FT_Face face = dw_resolve_face(mgr, (DwFontStyle)si, &actual_style);
    if (face == NULL) {
        float pt = k_font_logical_pt[zi];
        mc->ascent_log = pt * 0.80f;
        mc->descent_log = pt * 0.22f;
        mc->line_height_log = pt * 1.33f;
        mc->cap_height_log = pt * 0.70f;
        mc->valid = true;
        return;
    }
    FT_UInt phys_px = dw_phys_pixel_size(mgr, (DwFontSize)zi);
    (void)FT_Set_Pixel_Sizes(face, 0u, phys_px);
    float inv_scale = 1.0f / mgr->display_scale;
    mc->ascent_log = ((float)face->size->metrics.ascender / 64.0f) * inv_scale;
    mc->descent_log = (-(float)face->size->metrics.descender / 64.0f) * inv_scale;
    mc->line_height_log = ((float)face->size->metrics.height / 64.0f) * inv_scale;
    if (mc->line_height_log < k_font_logical_pt[zi] * 1.15f) {
        mc->line_height_log = k_font_logical_pt[zi] * 1.30f;
    }

    const DwGlyphEntry *cap_h = dw_get_or_rasterize_glyph(mgr, actual_style, (DwFontSize)zi, (uint32_t)'H');
    if (cap_h != NULL && cap_h->bearing_y > 0) {
        mc->cap_height_log = (float)cap_h->bearing_y * inv_scale;
    } else {
        mc->cap_height_log = mc->ascent_log * 0.72f;
    }
    mc->valid = true;
}

static void dw_batch_flush(DwFontManager *mgr) {
    if (mgr->batch.quad_count == 0u || mgr->batch.active_page < 0 ||
        mgr->batch.active_page >= mgr->page_count) {
        mgr->batch.quad_count = 0u;
        return;
    }
    dw_atlas_upload_dirty(mgr, mgr->batch.active_page);
    SDL_Texture *tex = mgr->pages[mgr->batch.active_page].texture;
    if (tex != NULL) {
        (void)SDL_RenderGeometry(mgr->renderer,
                                 tex,
                                 mgr->batch.verts,
                                 (int)(mgr->batch.quad_count * 4u),
                                 mgr->batch.indices,
                                 (int)(mgr->batch.quad_count * 6u));
    }
    mgr->batch.quad_count = 0u;
}

static bool dw_batch_reserve_quad(DwFontManager *mgr) {
    if (mgr->batch.quad_count < mgr->batch.quad_cap) {
        return true;
    }
    size_t new_cap = (mgr->batch.quad_cap == 0u) ? 512u : (mgr->batch.quad_cap * 2u);
    SDL_Vertex *new_v = (SDL_Vertex *)realloc(mgr->batch.verts, new_cap * 4u * sizeof(SDL_Vertex));
    if (new_v == NULL) {
        return false;
    }
    mgr->batch.verts = new_v;
    int *new_i = (int *)realloc(mgr->batch.indices, new_cap * 6u * sizeof(int));
    if (new_i == NULL) {
        return false;
    }
    mgr->batch.indices = new_i;
    for (size_t q = mgr->batch.quad_cap; q < new_cap; ++q) {
        int base = (int)(q * 4u);
        mgr->batch.indices[q * 6u + 0u] = base + 0;
        mgr->batch.indices[q * 6u + 1u] = base + 1;
        mgr->batch.indices[q * 6u + 2u] = base + 2;
        mgr->batch.indices[q * 6u + 3u] = base + 0;
        mgr->batch.indices[q * 6u + 4u] = base + 2;
        mgr->batch.indices[q * 6u + 5u] = base + 3;
    }
    mgr->batch.quad_cap = new_cap;
    return true;
}

DwFontManager *dw_font_manager_create(SDL_Renderer *renderer, float display_scale) {
    if (renderer == NULL) {
        return NULL;
    }
    if (display_scale < 1.0f || display_scale > 4.0f) {
        display_scale = 1.0f;
    }
    DwFontManager *mgr = (DwFontManager *)calloc(1u, sizeof(DwFontManager));
    if (mgr == NULL) {
        return NULL;
    }
    mgr->renderer = renderer;
    mgr->display_scale = display_scale;
    mgr->batch.active_page = -1;

    if (FT_Init_FreeType(&mgr->ft_lib) != 0) {
        free(mgr);
        return NULL;
    }
    dw_load_all_faces(mgr);
    (void)dw_atlas_add_page(mgr);
    return mgr;
}

void dw_font_manager_destroy(DwFontManager *mgr) {
    if (mgr == NULL) {
        return;
    }
    dw_atlas_destroy_pages(mgr);
    free(mgr->table);
    free(mgr->batch.verts);
    free(mgr->batch.indices);
    for (int i = 0; i < DW_FONT_STYLE_COUNT; ++i) {
        if (mgr->faces[i] != NULL) {
            FT_Done_Face(mgr->faces[i]);
            mgr->faces[i] = NULL;
        }
    }
    if (mgr->ft_lib != NULL) {
        FT_Done_FreeType(mgr->ft_lib);
        mgr->ft_lib = NULL;
    }
    free(mgr);
}

bool dw_font_manager_set_scale(DwFontManager *mgr, float display_scale) {
    if (mgr == NULL) {
        return false;
    }
    if (display_scale < 1.0f || display_scale > 4.0f) {
        display_scale = 1.0f;
    }
    if (fabsf(display_scale - mgr->display_scale) < 0.01f) {
        return false;
    }
    dw_batch_flush(mgr);
    dw_atlas_destroy_pages(mgr);
    if (mgr->table != NULL && mgr->table_cap > 0u) {
        memset(mgr->table, 0, (size_t)mgr->table_cap * sizeof(DwGlyphEntry));
    }
    mgr->table_count = 0u;
    memset(mgr->metrics, 0, sizeof(mgr->metrics));
    mgr->display_scale = display_scale;
    mgr->batch.active_page = -1;
    (void)dw_atlas_add_page(mgr);
    return true;
}

float dw_font_manager_scale(const DwFontManager *mgr) {
    return (mgr != NULL) ? mgr->display_scale : 1.0f;
}

static inline DwFontStyle dw_clamp_style(DwFontStyle style) {
    if ((int)style < 0 || style >= DW_FONT_STYLE_COUNT) {
        return DW_FONT_SANS_REGULAR;
    }
    return style;
}

static inline DwFontSize dw_clamp_size(DwFontSize size) {
    if ((int)size < 0 || size >= DW_FONT_SIZE_COUNT) {
        return DW_FONT_12;
    }
    return size;
}

float dw_font_line_height(DwFontManager *mgr, DwFontStyle style, DwFontSize size) {
    if (mgr == NULL) {
        return 16.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    dw_ensure_metrics(mgr, style, size);
    return mgr->metrics[style][size].line_height_log;
}

float dw_font_ascent(DwFontManager *mgr, DwFontStyle style, DwFontSize size) {
    if (mgr == NULL) {
        return 11.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    dw_ensure_metrics(mgr, style, size);
    return mgr->metrics[style][size].ascent_log;
}

float dw_font_cap_height(DwFontManager *mgr, DwFontStyle style, DwFontSize size) {
    if (mgr == NULL) {
        return 9.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    dw_ensure_metrics(mgr, style, size);
    return mgr->metrics[style][size].cap_height_log;
}

static float dw_kerning_phys(DwFontManager *mgr,
                             DwFontStyle actual_style,
                             DwFontSize size,
                             uint32_t prev_glyph,
                             uint32_t cur_glyph) {
    if (prev_glyph == 0u || cur_glyph == 0u || !mgr->face_has_kerning[actual_style]) {
        return 0.0f;
    }
    FT_Face face = mgr->faces[actual_style];
    if (face == NULL) {
        return 0.0f;
    }
    FT_UInt phys_px = dw_phys_pixel_size(mgr, size);
    (void)FT_Set_Pixel_Sizes(face, 0u, phys_px);
    FT_Vector delta;
    if (FT_Get_Kerning(face, (FT_UInt)prev_glyph, (FT_UInt)cur_glyph, FT_KERNING_DEFAULT, &delta) == 0) {
        return (float)delta.x / 64.0f;
    }
    return 0.0f;
}

float dw_font_measure_width(DwFontManager *mgr,
                            DwFontStyle style,
                            DwFontSize size,
                            const char *utf8_text) {
    if (mgr == NULL || utf8_text == NULL || utf8_text[0] == '\0') {
        return 0.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    DwFontStyle actual_style = style;
    FT_Face face = dw_resolve_face(mgr, style, &actual_style);
    if (face == NULL) {
        return (float)strlen(utf8_text) * k_font_logical_pt[size] * 0.55f;
    }

    float width_phys = 0.0f;
    uint32_t prev_glyph = 0u;
    const char *p = utf8_text;
    while (*p != '\0') {
        uint32_t cp = dw_utf8_decode(&p);
        if (cp == 0u) {
            break;
        }
        const DwGlyphEntry *g = dw_get_or_rasterize_glyph(mgr, actual_style, size, cp);
        if (g == NULL) {
            continue;
        }
        if (prev_glyph != 0u) {
            width_phys += dw_kerning_phys(mgr, actual_style, size, prev_glyph, g->glyph_index);
        }
        width_phys += g->advance_phys;
        prev_glyph = g->glyph_index;
    }
    return width_phys / mgr->display_scale;
}

void dw_font_truncate_right(DwFontManager *mgr,
                            DwFontStyle style,
                            DwFontSize size,
                            const char *utf8_text,
                            float max_width_log,
                            char *out_buf,
                            size_t out_cap) {
    if (out_buf == NULL || out_cap == 0u) {
        return;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    out_buf[0] = '\0';
    if (utf8_text == NULL || utf8_text[0] == '\0' || max_width_log <= 0.0f) {
        return;
    }
    if (mgr == NULL) {
        size_t n = strlen(utf8_text);
        if (n >= out_cap) {
            n = out_cap - 1u;
        }
        memcpy(out_buf, utf8_text, n);
        out_buf[n] = '\0';
        return;
    }

    if (dw_font_measure_width(mgr, style, size, utf8_text) <= max_width_log) {
        size_t n = strlen(utf8_text);
        if (n >= out_cap) {
            n = out_cap - 1u;
        }
        memcpy(out_buf, utf8_text, n);
        out_buf[n] = '\0';
        return;
    }

    const char *ell = "...";
    float ell_w = dw_font_measure_width(mgr, style, size, ell);
    if (max_width_log <= ell_w || out_cap <= 4u) {
        if (out_cap >= 2u && max_width_log >= ell_w * 0.35f) {
            out_buf[0] = '.';
            out_buf[1] = '\0';
        }
        return;
    }

    DwFontStyle actual_style = style;
    (void)dw_resolve_face(mgr, style, &actual_style);

    float budget_phys = (max_width_log - ell_w) * mgr->display_scale;
    float acc_phys = 0.0f;
    uint32_t prev_glyph = 0u;
    const char *p = utf8_text;
    const char *best_end = utf8_text;

    while (*p != '\0') {
        const char *char_start = p;
        uint32_t cp = dw_utf8_decode(&p);
        if (cp == 0u) {
            break;
        }
        const DwGlyphEntry *g = dw_get_or_rasterize_glyph(mgr, actual_style, size, cp);
        if (g == NULL) {
            continue;
        }
        float step = g->advance_phys;
        if (prev_glyph != 0u) {
            step += dw_kerning_phys(mgr, actual_style, size, prev_glyph, g->glyph_index);
        }
        if (acc_phys + step > budget_phys) {
            break;
        }
        if ((size_t)(p - utf8_text) + 3u >= out_cap) {
            best_end = char_start;
            break;
        }
        acc_phys += step;
        best_end = p;
        prev_glyph = g->glyph_index;
    }

    size_t keep_len = (size_t)(best_end - utf8_text);
    if (keep_len + 4u > out_cap) {
        keep_len = (out_cap > 4u) ? (out_cap - 4u) : 0u;
    }
    if (keep_len > 0u) {
        memcpy(out_buf, utf8_text, keep_len);
    }
    memcpy(out_buf + keep_len, "...", 4u);
}

static bool dw_try_candidate_fit(DwFontManager *mgr,
                                 DwFontStyle style,
                                 DwFontSize size,
                                 const char *candidate,
                                 float max_width_log,
                                 char *out_buf,
                                 size_t out_cap) {
    if (dw_font_measure_width(mgr, style, size, candidate) <= max_width_log) {
        size_t len = strlen(candidate);
        if (len >= out_cap) {
            len = out_cap - 1u;
        }
        memcpy(out_buf, candidate, len);
        out_buf[len] = '\0';
        return true;
    }
    return false;
}

void dw_font_truncate_path_middle(DwFontManager *mgr,
                                  DwFontStyle style,
                                  DwFontSize size,
                                  const char *path,
                                  float max_width_log,
                                  char *out_buf,
                                  size_t out_cap) {
    if (out_buf == NULL || out_cap == 0u) {
        return;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    out_buf[0] = '\0';
    if (path == NULL || path[0] == '\0' || max_width_log <= 0.0f) {
        return;
    }
    if (mgr == NULL || dw_font_measure_width(mgr, style, size, path) <= max_width_log) {
        size_t n = strlen(path);
        if (n >= out_cap) {
            n = out_cap - 1u;
        }
        memcpy(out_buf, path, n);
        out_buf[n] = '\0';
        return;
    }

    /* Detect separator style ('/' or '\\'). */
    char sep = '/';
#if defined(_WIN32)
    if (strchr(path, '/') == NULL && strchr(path, '\\') != NULL) {
        sep = '\\';
    }

#endif
    /* Locate segment boundaries. */
    const char *seg_starts[128];
    size_t seg_lens[128];
    size_t seg_count = 0u;
    bool leading_sep = (path[0] == sep);

    const char *p = path;
    while (*p != '\0' && seg_count < 128u) {
        while (*p == sep) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p != '\0' && *p != sep) {
            p++;
        }
        seg_starts[seg_count] = start;
        seg_lens[seg_count] = (size_t)(p - start);
        seg_count += 1u;
    }

    char cand[DW_PATH_MAX];
    char mid[8];
    mid[0] = sep;
    mid[1] = '.';
    mid[2] = '.';
    mid[3] = '.';
    mid[4] = sep;
    mid[5] = '\0';

    if (seg_count >= 4u) {
        /* Try: prefix(2) + /.../ + tail(2) */
        size_t pref2_end = (size_t)((seg_starts[1] + seg_lens[1]) - path);
        const char *tail2 = seg_starts[seg_count - 2u];
        size_t tail2_len = strlen(tail2);
        if (pref2_end + 5u + tail2_len < sizeof(cand)) {
            memcpy(cand, path, pref2_end);
            memcpy(cand + pref2_end, mid, 5u);
            memcpy(cand + pref2_end + 5u, tail2, tail2_len + 1u);
            if (dw_try_candidate_fit(mgr, style, size, cand, max_width_log, out_buf, out_cap)) {
                return;
            }
        }
    }

    if (seg_count >= 3u) {
        /* Try: prefix(1) + /.../ + tail(2) */
        size_t pref1_end = (size_t)((seg_starts[0] + seg_lens[0]) - path);
        const char *tail2 = seg_starts[seg_count - 2u];
        size_t tail2_len = strlen(tail2);
        if (pref1_end + 5u + tail2_len < sizeof(cand)) {
            memcpy(cand, path, pref1_end);
            memcpy(cand + pref1_end, mid, 5u);
            memcpy(cand + pref1_end + 5u, tail2, tail2_len + 1u);
            if (dw_try_candidate_fit(mgr, style, size, cand, max_width_log, out_buf, out_cap)) {
                return;
            }
        }
    }

    if (seg_count >= 3u) {
        /* Try: prefix(2) + /.../ + tail(1) */
        size_t pref2_end = (size_t)((seg_starts[1] + seg_lens[1]) - path);
        const char *tail1 = seg_starts[seg_count - 1u];
        size_t tail1_len = seg_lens[seg_count - 1u];
        if (pref2_end + 5u + tail1_len < sizeof(cand)) {
            memcpy(cand, path, pref2_end);
            memcpy(cand + pref2_end, mid, 5u);
            memcpy(cand + pref2_end + 5u, tail1, tail1_len);
            cand[pref2_end + 5u + tail1_len] = '\0';
            if (dw_try_candidate_fit(mgr, style, size, cand, max_width_log, out_buf, out_cap)) {
                return;
            }
        }
    }

    if (seg_count >= 2u) {
        /* Try: prefix(1) + /.../ + tail(1) */
        size_t pref1_end = (size_t)((seg_starts[0] + seg_lens[0]) - path);
        const char *tail1 = seg_starts[seg_count - 1u];
        size_t tail1_len = seg_lens[seg_count - 1u];
        if (pref1_end + 5u + tail1_len < sizeof(cand)) {
            memcpy(cand, path, pref1_end);
            memcpy(cand + pref1_end, mid, 5u);
            memcpy(cand + pref1_end + 5u, tail1, tail1_len);
            cand[pref1_end + 5u + tail1_len] = '\0';
            if (dw_try_candidate_fit(mgr, style, size, cand, max_width_log, out_buf, out_cap)) {
                return;
            }
        }
    }

    if (seg_count >= 1u) {
        /* Try: .../ + tail(1) */
        const char *tail1 = seg_starts[seg_count - 1u];
        size_t tail1_len = seg_lens[seg_count - 1u];
        char short_pref[8];
        size_t sp_len = 0u;
        if (leading_sep && seg_count > 1u) {
            short_pref[0] = '.';
            short_pref[1] = '.';
            short_pref[2] = '.';
            short_pref[3] = sep;
            short_pref[4] = '\0';
            sp_len = 4u;
        } else {
            short_pref[0] = '\0';
            sp_len = 0u;
        }
        if (sp_len + tail1_len < sizeof(cand)) {
            if (sp_len > 0u) {
                memcpy(cand, short_pref, sp_len);
            }
            memcpy(cand + sp_len, tail1, tail1_len);
            cand[sp_len + tail1_len] = '\0';
            if (dw_try_candidate_fit(mgr, style, size, cand, max_width_log, out_buf, out_cap)) {
                return;
            }
        }

        /* Middle-truncate the final filename while preserving its extension. */
        const char *dot = NULL;
        for (size_t i = tail1_len; i > 0u; --i) {
            if (tail1[i - 1u] == '.') {
                if (i > 1u && (tail1_len - (i - 1u)) <= 12u) {
                    dot = tail1 + (i - 1u);
                }
                break;
            }
        }
        const char *ext = (dot != NULL) ? dot : (tail1 + tail1_len);
        size_t ext_len = (size_t)((tail1 + tail1_len) - ext);
        size_t stem_len = (size_t)(ext - tail1);

        if (ext_len > 0u && stem_len > 4u) {
            /* Binary/iterative grow of head chars before "...<ext>". */
            size_t best_head = 0u;
            size_t pos = 0u;
            while (pos < stem_len) {
                size_t clen = dw_utf8_char_len(tail1 + pos);
                if (clen == 0u || pos + clen > stem_len) {
                    break;
                }
                size_t next_pos = pos + clen;
                if (sp_len + next_pos + 3u + ext_len >= sizeof(cand)) {
                    break;
                }
                if (sp_len > 0u) {
                    memcpy(cand, short_pref, sp_len);
                }
                memcpy(cand + sp_len, tail1, next_pos);
                memcpy(cand + sp_len + next_pos, "...", 3u);
                memcpy(cand + sp_len + next_pos + 3u, ext, ext_len);
                cand[sp_len + next_pos + 3u + ext_len] = '\0';
                if (dw_font_measure_width(mgr, style, size, cand) > max_width_log) {
                    break;
                }
                best_head = next_pos;
                pos = next_pos;
            }
            if (best_head > 0u) {
                size_t total = sp_len + best_head + 3u + ext_len;
                if (total < out_cap) {
                    if (sp_len > 0u) {
                        memcpy(out_buf, short_pref, sp_len);
                    }
                    memcpy(out_buf + sp_len, tail1, best_head);
                    memcpy(out_buf + sp_len + best_head, "...", 3u);
                    memcpy(out_buf + sp_len + best_head + 3u, ext, ext_len);
                    out_buf[total] = '\0';
                    return;
                }
            }
        }
    }

    dw_font_truncate_right(mgr, style, size, path, max_width_log, out_buf, out_cap);
}

void dw_font_begin_batch(DwFontManager *mgr) {
    if (mgr == NULL) {
        return;
    }
    mgr->batching = true;
}

void dw_font_end_batch(DwFontManager *mgr) {
    if (mgr == NULL) {
        return;
    }
    dw_batch_flush(mgr);
    mgr->batching = false;
}

static float dw_draw_at_baseline(DwFontManager *mgr,
                                 DwFontStyle style,
                                 DwFontSize size,
                                 float x_log,
                                 float baseline_y_phys,
                                 const char *utf8_text,
                                 SDL_FColor color) {
    if (mgr == NULL || utf8_text == NULL || utf8_text[0] == '\0') {
        return 0.0f;
    }
    DwFontStyle actual_style = style;
    FT_Face face = dw_resolve_face(mgr, style, &actual_style);
    if (face == NULL) {
        return 0.0f;
    }

    float start_x_phys = floorf(x_log * mgr->display_scale + 0.5f);
    float pen_x_phys = start_x_phys;
    uint32_t prev_glyph = 0u;
    const char *p = utf8_text;

    while (*p != '\0') {
        uint32_t cp = dw_utf8_decode(&p);
        if (cp == 0u) {
            break;
        }
        const DwGlyphEntry *g = dw_get_or_rasterize_glyph(mgr, actual_style, size, cp);
        if (g == NULL) {
            continue;
        }
        if (prev_glyph != 0u) {
            pen_x_phys += dw_kerning_phys(mgr, actual_style, size, prev_glyph, g->glyph_index);
        }
        if (g->w > 0u && g->h > 0u) {
            int page = (int)g->page;
            if (mgr->batch.quad_count > 0u && mgr->batch.active_page != page) {
                dw_batch_flush(mgr);
            }
            mgr->batch.active_page = page;

            if (dw_batch_reserve_quad(mgr)) {
                float gx = floorf(pen_x_phys + 0.5f) + (float)g->bearing_x;
                float gy = baseline_y_phys - (float)g->bearing_y;
                float gw = (float)g->w;
                float gh = (float)g->h;

                SDL_Vertex *v = mgr->batch.verts + mgr->batch.quad_count * 4u;
                v[0].position.x = gx;
                v[0].position.y = gy;
                v[0].color = color;
                v[0].tex_coord.x = g->u0;
                v[0].tex_coord.y = g->v0;

                v[1].position.x = gx + gw;
                v[1].position.y = gy;
                v[1].color = color;
                v[1].tex_coord.x = g->u1;
                v[1].tex_coord.y = g->v0;

                v[2].position.x = gx + gw;
                v[2].position.y = gy + gh;
                v[2].color = color;
                v[2].tex_coord.x = g->u1;
                v[2].tex_coord.y = g->v1;

                v[3].position.x = gx;
                v[3].position.y = gy + gh;
                v[3].color = color;
                v[3].tex_coord.x = g->u0;
                v[3].tex_coord.y = g->v1;

                mgr->batch.quad_count += 1u;
            }
        }
        pen_x_phys += g->advance_phys;
        prev_glyph = g->glyph_index;
    }

    if (!mgr->batching) {
        dw_batch_flush(mgr);
    }
    return (pen_x_phys - start_x_phys) / mgr->display_scale;
}

float dw_font_draw_text(DwFontManager *mgr,
                        DwFontStyle style,
                        DwFontSize size,
                        float x_log,
                        float top_y_log,
                        const char *utf8_text,
                        SDL_FColor color) {
    if (mgr == NULL || utf8_text == NULL || utf8_text[0] == '\0') {
        return 0.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    dw_ensure_metrics(mgr, style, size);
    float ascent = mgr->metrics[style][size].ascent_log;
    float baseline_y_phys = floorf((top_y_log + ascent) * mgr->display_scale + 0.5f);
    return dw_draw_at_baseline(mgr, style, size, x_log, baseline_y_phys, utf8_text, color);
}

float dw_font_draw_text_vcenter(DwFontManager *mgr,
                                DwFontStyle style,
                                DwFontSize size,
                                float x_log,
                                float rect_y_log,
                                float rect_h_log,
                                const char *utf8_text,
                                SDL_FColor color) {
    if (mgr == NULL || utf8_text == NULL || utf8_text[0] == '\0') {
        return 0.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    dw_ensure_metrics(mgr, style, size);
    float cap_h = mgr->metrics[style][size].cap_height_log;
    float baseline_y_log = rect_y_log + (rect_h_log + cap_h) * 0.5f;
    float baseline_y_phys = floorf(baseline_y_log * mgr->display_scale + 0.5f);
    return dw_draw_at_baseline(mgr, style, size, x_log, baseline_y_phys, utf8_text, color);
}

float dw_font_draw_text_shadow(DwFontManager *mgr,
                               DwFontStyle style,
                               DwFontSize size,
                               float x_log,
                               float top_y_log,
                               const char *utf8_text,
                               SDL_FColor color,
                               SDL_FColor shadow_color) {
    if (mgr == NULL || utf8_text == NULL || utf8_text[0] == '\0') {
        return 0.0f;
    }
    style = dw_clamp_style(style);
    size = dw_clamp_size(size);
    dw_ensure_metrics(mgr, style, size);
    float ascent = mgr->metrics[style][size].ascent_log;
    float baseline_y_phys = floorf((top_y_log + ascent) * mgr->display_scale + 0.5f);
    float offset_log = 1.0f / mgr->display_scale;
    if (offset_log < 0.75f) {
        offset_log = 0.75f;
    }
    (void)dw_draw_at_baseline(mgr,
                              style,
                              size,
                              x_log + offset_log,
                              baseline_y_phys + floorf(offset_log * mgr->display_scale + 0.5f),
                              utf8_text,
                              shadow_color);
    return dw_draw_at_baseline(mgr, style, size, x_log, baseline_y_phys, utf8_text, color);
}
