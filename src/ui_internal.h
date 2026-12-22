#ifndef DW_UI_INTERNAL_H
#define DW_UI_INTERNAL_H

#include "dw_types.h"

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Private internal interface shared exclusively between src/ui_font.c and
 * src/ui_app.c. Never included by any public header in include/.
 */

typedef enum DwFontStyle {
    DW_FONT_SANS_REGULAR  = 0,
    DW_FONT_SANS_MEDIUM   = 1,
    DW_FONT_SANS_SEMIBOLD = 2,
    DW_FONT_MONO_REGULAR  = 3,
    DW_FONT_MONO_BOLD     = 4,
    DW_FONT_STYLE_COUNT   = 5
} DwFontStyle;

typedef enum DwFontSize {
    DW_FONT_11 = 0,
    DW_FONT_12 = 1,
    DW_FONT_13 = 2,
    DW_FONT_14 = 3,
    DW_FONT_15 = 4,
    DW_FONT_16 = 5,
    DW_FONT_10 = 6, /* Only for long names that would not fit otherwise */
    DW_FONT_9  = 7,
    DW_FONT_SIZE_COUNT = 8
} DwFontSize;

typedef struct DwFontManager DwFontManager;

/* Create and destroy the FreeType2 HiDPI glyph atlas manager. */
DwFontManager *dw_font_manager_create(SDL_Renderer *renderer, float display_scale);
void dw_font_manager_destroy(DwFontManager *mgr);

/* Update native display scale (e.g. 1.0f -> 2.0f Retina); rebuilds atlas if changed. */
bool dw_font_manager_set_scale(DwFontManager *mgr, float display_scale);
float dw_font_manager_scale(const DwFontManager *mgr);

/* Logical-point typography metrics for the given style and size. */
float dw_font_line_height(DwFontManager *mgr, DwFontStyle style, DwFontSize size);
float dw_font_ascent(DwFontManager *mgr, DwFontStyle style, DwFontSize size);
float dw_font_cap_height(DwFontManager *mgr, DwFontStyle style, DwFontSize size);

/* Exact UTF-8 text width measurement in logical points (with kerning). */
float dw_font_measure_width(DwFontManager *mgr,
                            DwFontStyle style,
                            DwFontSize size,
                            const char *utf8_text);

/* Right-ellipsis truncation ("prefix...") on clean UTF-8 codepoint boundaries. */
void dw_font_truncate_right(DwFontManager *mgr,
                            DwFontStyle style,
                            DwFontSize size,
                            const char *utf8_text,
                            float max_width_log,
                            char *out_buf,
                            size_t out_cap);

/*
 * Smart middle-truncation for long file paths (keeps root prefix + "/.../" +
 * final path segments, preserving filename extension when very narrow).
 */
void dw_font_truncate_path_middle(DwFontManager *mgr,
                                  DwFontStyle style,
                                  DwFontSize size,
                                  const char *path,
                                  float max_width_log,
                                  char *out_buf,
                                  size_t out_cap);

/* Optional batching around many consecutive text draws sharing the same clip rect. */
void dw_font_begin_batch(DwFontManager *mgr);
void dw_font_end_batch(DwFontManager *mgr);

/*
 * Draw UTF-8 text positioned by top-left logical coordinate (x_log, top_y_log).
 * Returns advance width in logical points.
 */
float dw_font_draw_text(DwFontManager *mgr,
                        DwFontStyle style,
                        DwFontSize size,
                        float x_log,
                        float top_y_log,
                        const char *utf8_text,
                        SDL_FColor color);

/* Draw UTF-8 text optically centered vertically inside [rect_y, rect_y + rect_h]. */
float dw_font_draw_text_vcenter(DwFontManager *mgr,
                                DwFontStyle style,
                                DwFontSize size,
                                float x_log,
                                float rect_y_log,
                                float rect_h_log,
                                const char *utf8_text,
                                SDL_FColor color);

/* Draw UTF-8 text with a 1px crisp dark contrast shadow behind it (for dark treemap tiles). */
float dw_font_draw_text_shadow(DwFontManager *mgr,
                               DwFontStyle style,
                               DwFontSize size,
                               float x_log,
                               float top_y_log,
                               const char *utf8_text,
                               SDL_FColor color,
                               SDL_FColor shadow_color);

#endif /* DW_UI_INTERNAL_H */
