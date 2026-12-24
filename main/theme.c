#include "theme.h"
#include "settings.h"
#include "draw/sw/lv_draw_sw.h"
#include <math.h>
#include <string.h>

static const struct {
    uint32_t bg, panel, row, row_sel, accent, text, dim;
} k_themes[THEME_COUNT] = {
    /* Dark      */ { 0x0b0f1a, 0x141b2d, 0x1a2338, 0x24457a, 0x4da3ff, 0xe8edf5, 0x8794ad },
    /* Light     */ { 0xf1f4f9, 0xffffff, 0xe3e9f2, 0xb9d3f5, 0x1f6fd6, 0x18202e, 0x5c6a84 },
    /* Black     */ { 0x000000, 0x0c0c10, 0x17171d, 0x1f3a66, 0x4da3ff, 0xededed, 0x8a8a94 },
    /* Nord      */ { 0x2e3440, 0x3b4252, 0x434c5e, 0x5e81ac, 0x88c0d0, 0xeceff4, 0x9aa5b8 },
    /* Solarized */ { 0x002b36, 0x073642, 0x0a4250, 0x1c6ea4, 0x2aa198, 0xfdf6e3, 0x839496 },
    /* Purple    */ { 0x12081f, 0x1d1130, 0x2a1a44, 0x5b2d91, 0xb388ff, 0xefe9f7, 0x8f7fae },
    /* Forest    */ { 0x0c1510, 0x15241b, 0x1d3226, 0x2e6b45, 0x5dd39e, 0xe8f5ee, 0x7fa38f },
};

const app_theme_t *app_theme(void)
{
    static app_theme_t t;
    static int loaded_idx = -1;

    int idx = settings_get()->theme;
    if (idx < 0 || idx >= THEME_COUNT) {
        idx = 0;
    }
    if (idx != loaded_idx) {
        t.bg = lv_color_hex(k_themes[idx].bg);
        t.panel = lv_color_hex(k_themes[idx].panel);
        t.row = lv_color_hex(k_themes[idx].row);
        t.row_sel = lv_color_hex(k_themes[idx].row_sel);
        t.accent = lv_color_hex(k_themes[idx].accent);
        t.text = lv_color_hex(k_themes[idx].text);
        t.dim = lv_color_hex(k_themes[idx].dim);
        loaded_idx = idx;
    }
    return &t;
}

const char *theme_names_option_string(void)
{
    return "Dark\nLight\nBlack\nNord\nSolarized\nPurple\nForest";
}

lv_color_t alt_color(int alt_ft, bool on_ground)
{
    if (on_ground || alt_ft <= 300) {
        /* Crisp FR24 white on dark maps; muted slate on the Light theme */
        return settings_get()->theme == 1 ? lv_color_hex(0x64748b)
                                          : lv_color_hex(0xf0f4f8);
    }
    /* Official Flightradar24 altitude spectrum (300 ft -> 42,000 ft) */
    static const struct {
        int     alt;
        uint8_t r, g, b;
    } k_stops[] = {
        {   300, 255, 239,   0 },   /* yellow       (~100 m) */
        {  3000, 128, 255,   0 },   /* lime-green   (~900 m) */
        {  6000,   0, 230,  57 },   /* green       (~1,800 m) */
        { 10000,   0, 217, 255 },   /* cyan        (~3,000 m) */
        { 18000,   0, 119, 255 },   /* medium blue (~5,500 m) */
        { 26000,  59,  40, 255 },   /* deep blue   (~8,000 m) */
        { 34000, 157,   0, 255 },   /* purple     (~10,400 m) */
        { 42000, 255,   0, 102 },   /* mag-red    (~12,800 m) */
    };
    const int n = (int)(sizeof(k_stops) / sizeof(k_stops[0]));
    if (alt_ft >= k_stops[n - 1].alt) {
        return lv_color_make(k_stops[n - 1].r, k_stops[n - 1].g, k_stops[n - 1].b);
    }
    for (int i = 0; i < n - 1; i++) {
        if (alt_ft <= k_stops[i + 1].alt) {
            int span = k_stops[i + 1].alt - k_stops[i].alt;
            int pos = alt_ft - k_stops[i].alt;
            uint8_t r = (uint8_t)(k_stops[i].r + (k_stops[i + 1].r - k_stops[i].r) * pos / span);
            uint8_t g = (uint8_t)(k_stops[i].g + (k_stops[i + 1].g - k_stops[i].g) * pos / span);
            uint8_t b = (uint8_t)(k_stops[i].b + (k_stops[i + 1].b - k_stops[i].b) * pos / span);
            return lv_color_make(r, g, b);
        }
    }
    return lv_color_make(255, 0, 102);
}

static void trail_gfx_draw_cb(lv_event_t *e)
{
    const trail_gfx_t *g = lv_event_get_user_data(e);
    if (g == NULL || g->pts == NULL || g->alt_hft == NULL || g->n < 2) {
        return;
    }
    lv_obj_t *obj = lv_event_get_target(e);
    lv_obj_t *parent = lv_obj_get_parent(obj);
    if (parent == NULL) {
        return;
    }
    lv_draw_ctx_t *draw_ctx = lv_event_get_draw_ctx(e);
    lv_area_t pc;
    lv_obj_get_content_coords(parent, &pc);

    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.width = g->width;
    dsc.opa = g->opa;
    dsc.round_start = 1;
    dsc.round_end = 1;

    for (int k = 0; k < (int)g->n - 1; k++) {
        lv_point_t p1 = { (lv_coord_t)(pc.x1 + g->pts[k].x),
                          (lv_coord_t)(pc.y1 + g->pts[k].y) };
        lv_point_t p2 = { (lv_coord_t)(pc.x1 + g->pts[k + 1].x),
                          (lv_coord_t)(pc.y1 + g->pts[k + 1].y) };
        int16_t a0 = g->alt_hft[k];
        int16_t a1 = g->alt_hft[k + 1];
        bool ground = (a0 < 0 && a1 < 0);
        int alt_ft = ground ? 0 : ((a0 >= 0 && a1 >= 0) ? ((a0 + a1) * 50)
                                                        : ((a1 >= 0 ? a1 : a0) * 100));
        dsc.color = alt_color(alt_ft, ground);
        lv_draw_line(draw_ctx, &dsc, &p1, &p2);
    }
}

lv_obj_t *trail_gfx_create(lv_obj_t *parent, trail_gfx_t *g)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(obj, trail_gfx_draw_cb, LV_EVENT_DRAW_MAIN, g);
    return obj;
}

void trail_gfx_update(lv_obj_t *obj, trail_gfx_t *g, uint8_t n, uint8_t width, lv_opa_t opa)
{
    if (obj == NULL || g == NULL) {
        return;
    }
    g->n = n;
    g->width = width;
    g->opa = opa;
    if (n < 2 || g->pts == NULL || g->alt_hft == NULL) {
        lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_coord_t min_x = g->pts[0].x, max_x = g->pts[0].x;
    lv_coord_t min_y = g->pts[0].y, max_y = g->pts[0].y;
    for (int k = 1; k < n; k++) {
        if (g->pts[k].x < min_x) min_x = g->pts[k].x;
        if (g->pts[k].x > max_x) max_x = g->pts[k].x;
        if (g->pts[k].y < min_y) min_y = g->pts[k].y;
        if (g->pts[k].y > max_y) max_y = g->pts[k].y;
    }
    lv_coord_t pad = (lv_coord_t)(width + 2);
    /* Leave headroom around the live head point so smooth tip motion stays
     * inside the widget bounds without resizing or repainting the full trail. */
    lv_coord_t hx = g->pts[n - 1].x, hy = g->pts[n - 1].y;
    lv_coord_t hpad = (lv_coord_t)(pad + 24);
    if (hx - hpad < min_x) min_x = hx - hpad;
    if (hx + hpad > max_x) max_x = hx + hpad;
    if (hy - hpad < min_y) min_y = hy - hpad;
    if (hy + hpad > max_y) max_y = hy + hpad;
    min_x -= pad;
    min_y -= pad;
    max_x += pad;
    max_y += pad;
    lv_obj_set_pos(obj, min_x, min_y);
    lv_obj_set_size(obj, max_x - min_x + 1, max_y - min_y + 1);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(obj);
}

void trail_gfx_move_tip(lv_obj_t *obj, trail_gfx_t *g, lv_coord_t new_x, lv_coord_t new_y)
{
    if (obj == NULL || g == NULL || g->n < 2 || g->pts == NULL) {
        return;
    }
    lv_point_t *prev = &g->pts[g->n - 2];
    lv_point_t *tip = &g->pts[g->n - 1];
    lv_coord_t old_x = tip->x, old_y = tip->y;
    if (old_x == new_x && old_y == new_y) {
        return;
    }
    tip->x = new_x;
    tip->y = new_y;

    lv_obj_t *parent = lv_obj_get_parent(obj);
    if (parent == NULL) {
        return;
    }
    lv_area_t pc, oc;
    lv_obj_get_content_coords(parent, &pc);
    lv_obj_get_coords(obj, &oc);

    lv_coord_t pad = (lv_coord_t)(g->width + 2);
    lv_coord_t sx = pc.x1 + new_x;
    lv_coord_t sy = pc.y1 + new_y;
    if (sx - pad < oc.x1 || sx + pad > oc.x2 || sy - pad < oc.y1 || sy + pad > oc.y2) {
        /* Tip moved past current headroom: expand bounds once with +32 px cushion */
        lv_coord_t min_x = oc.x1 - pc.x1;
        lv_coord_t min_y = oc.y1 - pc.y1;
        lv_coord_t max_x = oc.x2 - pc.x1;
        lv_coord_t max_y = oc.y2 - pc.y1;
        lv_coord_t grow = (lv_coord_t)(pad + 32);
        if (new_x - pad < min_x) min_x = new_x - grow;
        if (new_y - pad < min_y) min_y = new_y - grow;
        if (new_x + pad > max_x) max_x = new_x + grow;
        if (new_y + pad > max_y) max_y = new_y + grow;
        lv_obj_set_pos(obj, min_x, min_y);
        lv_obj_set_size(obj, max_x - min_x + 1, max_y - min_y + 1);
    }

    lv_coord_t x1 = prev->x, x2 = prev->x;
    lv_coord_t y1 = prev->y, y2 = prev->y;
    if (old_x < x1) x1 = old_x;
    if (old_x > x2) x2 = old_x;
    if (new_x < x1) x1 = new_x;
    if (new_x > x2) x2 = new_x;
    if (old_y < y1) y1 = old_y;
    if (old_y > y2) y2 = old_y;
    if (new_y < y1) y1 = new_y;
    if (new_y > y2) y2 = new_y;

    lv_area_t dirty;
    dirty.x1 = pc.x1 + x1 - pad;
    dirty.y1 = pc.y1 + y1 - pad;
    dirty.x2 = pc.x1 + x2 + pad;
    dirty.y2 = pc.y1 + y2 + pad;
    lv_obj_invalidate_area(obj, &dirty);
}

#define PLANE_GFX_HALF 22
#define PLANE_GFX_BOX  (PLANE_GFX_HALF * 2)

static void plane_gfx_draw_cb(lv_event_t *e)
{
    const plane_gfx_t *g = lv_event_get_user_data(e);
    if (g == NULL || g->src == NULL || g->src->data == NULL || g->scale <= 0.05f) {
        return;
    }
    lv_obj_t *obj = lv_event_get_target(e);
    lv_obj_t *parent = lv_obj_get_parent(obj);
    if (parent == NULL) {
        return;
    }
    lv_draw_ctx_t *draw_ctx = lv_event_get_draw_ctx(e);
    lv_area_t draw_area;
    if (!_lv_area_intersect(&draw_area, &obj->coords, draw_ctx->clip_area)) {
        return;
    }

    int out_w = (int)(draw_area.x2 - draw_area.x1 + 1);
    if (out_w <= 0) {
        return;
    }
    if (out_w > 64) {
        out_w = 64;
        draw_area.x2 = draw_area.x1 + 63;
    }

    lv_area_t pc;
    lv_obj_get_content_coords(parent, &pc);

    const uint8_t *data = g->src->data;
    int sw = (int)g->src->header.w;
    int sh = (int)g->src->header.h;
    if (sw <= 0 || sh <= 0) {
        return;
    }

    float cx = (float)pc.x1 + g->fx;
    float cy = (float)pc.y1 + g->fy;
    float rad = g->angle_deg * (float)(M_PI / 180.0);
    float inv_s = 1.0f / g->scale;
    float cf = cosf(rad) * inv_s;
    float sf = sinf(rad) * inv_s;

    int32_t ca = (int32_t)lroundf(cf * 4096.0f);
    int32_t sa = (int32_t)lroundf(sf * 4096.0f);
    float scx = (float)(sw - 1) * 0.5f;
    float scy = (float)(sh - 1) * 0.5f;

    lv_opa_t row_mask[64];
    lv_draw_sw_blend_dsc_t dsc;
    memset(&dsc, 0, sizeof(dsc));
    dsc.color = g->color;
    dsc.opa = LV_OPA_COVER;
    dsc.blend_mode = LV_BLEND_MODE_NORMAL;
    dsc.mask_res = LV_DRAW_MASK_RES_CHANGED;

    for (lv_coord_t y = draw_area.y1; y <= draw_area.y2; y++) {
        float dy = (float)y - cy;
        float dx0 = (float)draw_area.x1 - cx;
        int32_t sx_q = (int32_t)lroundf((dx0 * cf + dy * sf + scx) * 4096.0f);
        int32_t sy_q = (int32_t)lroundf((-dx0 * sf + dy * cf + scy) * 4096.0f);

        int first = -1, last = -1;
        for (int xi = 0; xi < out_w; xi++) {
            int ix = sx_q >> 12;
            int iy = sy_q >> 12;
            uint8_t a = 0;
            if (ix >= -1 && ix < sw && iy >= -1 && iy < sh) {
                int fx_q = (sx_q & 4095) >> 4;
                int fy_q = (sy_q & 4095) >> 4;
                int a00 = (ix >= 0 && iy >= 0) ? data[(iy * sw + ix) * 3 + 2] : 0;
                int a10 = (ix + 1 < sw && iy >= 0) ? data[(iy * sw + ix + 1) * 3 + 2] : 0;
                int a01 = (ix >= 0 && iy + 1 < sh) ? data[((iy + 1) * sw + ix) * 3 + 2] : 0;
                int a11 = (ix + 1 < sw && iy + 1 < sh) ? data[((iy + 1) * sw + ix + 1) * 3 + 2] : 0;
                int top = a00 + (((a10 - a00) * fx_q) >> 8);
                int bot = a01 + (((a11 - a01) * fx_q) >> 8);
                a = (uint8_t)(top + (((bot - top) * fy_q) >> 8));
            }
            row_mask[xi] = a;
            if (a != 0) {
                if (first < 0) first = xi;
                last = xi;
            }
            sx_q += ca;
            sy_q -= sa;
        }
        if (first >= 0) {
            lv_area_t rarea;
            rarea.x1 = draw_area.x1 + first;
            rarea.x2 = draw_area.x1 + last;
            rarea.y1 = y;
            rarea.y2 = y;
            dsc.blend_area = &rarea;
            dsc.mask_area = &rarea;
            dsc.mask_buf = &row_mask[first];
            lv_draw_sw_blend(draw_ctx, &dsc);
        }
    }
}

lv_obj_t *plane_gfx_create(lv_obj_t *parent, plane_gfx_t *g)
{
    memset(g, 0, sizeof(*g));
    g->scale = 1.0f;
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_size(obj, PLANE_GFX_BOX, PLANE_GFX_BOX);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(obj, plane_gfx_draw_cb, LV_EVENT_DRAW_MAIN, g);
    return obj;
}

static float plane_wrap_180(float d)
{
    while (d > 180.0f) d -= 360.0f;
    while (d < -180.0f) d += 360.0f;
    return d;
}

static void plane_gfx_sync_box(lv_obj_t *obj, const plane_gfx_t *g, bool force_inv)
{
    lv_coord_t bx = (lv_coord_t)((int)floorf(g->fx) - PLANE_GFX_HALF + 1);
    lv_coord_t by = (lv_coord_t)((int)floorf(g->fy) - PLANE_GFX_HALF + 1);
    bool moved = (lv_obj_get_style_x(obj, LV_PART_MAIN) != bx ||
                  lv_obj_get_style_y(obj, LV_PART_MAIN) != by);
    if (moved) {
        lv_obj_set_pos(obj, bx, by);
    } else if (force_inv) {
        lv_obj_invalidate(obj);
    }
}

void plane_gfx_set(lv_obj_t *obj, plane_gfx_t *g, const lv_img_dsc_t *src,
                   lv_color_t color, float fx, float fy, float angle_deg, float scale)
{
    if (obj == NULL || g == NULL) {
        return;
    }
    bool was_hidden = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    bool changed = was_hidden ||
                   g->src != src ||
                   g->color.full != color.full ||
                   fabsf(g->scale - scale) > 0.005f ||
                   fabsf(g->fx - fx) >= 0.10f ||
                   fabsf(g->fy - fy) >= 0.10f ||
                   fabsf(plane_wrap_180(angle_deg - g->angle_deg)) >= 0.6f;
    if (!changed) {
        return;
    }
    g->src = src;
    g->color = color;
    g->fx = fx;
    g->fy = fy;
    g->angle_deg = angle_deg;
    g->scale = scale;
    plane_gfx_sync_box(obj, g, true);
    if (was_hidden) {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}

void plane_gfx_move(lv_obj_t *obj, plane_gfx_t *g, float fx, float fy, float angle_deg)
{
    if (obj == NULL || g == NULL) {
        return;
    }
    bool was_hidden = lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN);
    bool changed = was_hidden ||
                   fabsf(g->fx - fx) >= 0.10f ||
                   fabsf(g->fy - fy) >= 0.10f ||
                   fabsf(plane_wrap_180(angle_deg - g->angle_deg)) >= 0.6f;
    if (!changed) {
        return;
    }
    g->fx = fx;
    g->fy = fy;
    g->angle_deg = angle_deg;
    plane_gfx_sync_box(obj, g, true);
    if (was_hidden) {
        lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    }
}
