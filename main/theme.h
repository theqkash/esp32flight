#pragma once

#include "ui_scale.h"

#include "lvgl.h"

#define THEME_COUNT 7   /* Dark, Light, Black, Nord, Solarized, Purple, Forest */

typedef struct {
    lv_color_t bg;
    lv_color_t panel;
    lv_color_t row;
    lv_color_t row_sel;
    lv_color_t accent;
    lv_color_t text;
    lv_color_t dim;
} app_theme_t;

/* Active theme, resolved from settings_get()->theme. */
const app_theme_t *app_theme(void);

const char *theme_names_option_string(void);   /* "Dark\nLight\nBlack..." */

/* Smooth FR24-style altitude gradient: white (ground) -> yellow -> green ->
 * cyan -> blue -> purple -> magenta-red (42,000+ ft). */
lv_color_t alt_color(int alt_ft, bool on_ground);

/* Multi-color altitude-gradient trail widget drawn directly in LVGL's draw
 * pass so each segment preserves the altitude color it was recorded at,
 * with zero extra child widgets. */
typedef struct {
    lv_point_t *pts;       /* parent-local coordinates */
    int16_t    *alt_hft;   /* per-point altitude in 100 ft units (-1 = ground) */
    uint8_t     n;         /* point count */
    uint8_t     width;     /* line thickness in px (2 normal, 3 selected) */
    lv_opa_t    opa;       /* opacity (LV_OPA_60 normal, LV_OPA_COVER selected) */
} trail_gfx_t;

lv_obj_t *trail_gfx_create(lv_obj_t *parent, trail_gfx_t *g);
void trail_gfx_update(lv_obj_t *obj, trail_gfx_t *g, uint8_t n, uint8_t width, lv_opa_t opa);
/* Move only the live trail tip (pts[n-1]) and invalidate just the tiny last
 * segment area instead of repainting the entire trail bounding box. */
void trail_gfx_move_tip(lv_obj_t *obj, trail_gfx_t *g, lv_coord_t new_x, lv_coord_t new_y);

/* Sub-pixel bilinear-filtered aircraft sprite renderer. Renders any monochrome
 * LV_IMG_CF_TRUE_COLOR_ALPHA icon at exact floating-point (fx, fy) center and
 * angle so slow or shallow-angle planes glide without integer pixel pops. */
typedef struct {
    const lv_img_dsc_t *src;
    lv_color_t          color;
    float               fx, fy;       /* sub-pixel center in parent coords */
    float               angle_deg;    /* clockwise heading (deg) */
    float               scale;        /* 1.0 = native 28x28 */
} plane_gfx_t;

lv_obj_t *plane_gfx_create(lv_obj_t *parent, plane_gfx_t *g);
void plane_gfx_set(lv_obj_t *obj, plane_gfx_t *g, const lv_img_dsc_t *src,
                   lv_color_t color, float fx, float fy, float angle_deg, float scale);
void plane_gfx_move(lv_obj_t *obj, plane_gfx_t *g, float fx, float fy, float angle_deg);
