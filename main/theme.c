#include "theme.h"
#include "settings.h"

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
    min_x -= pad;
    min_y -= pad;
    max_x += pad;
    max_y += pad;
    lv_obj_set_pos(obj, min_x, min_y);
    lv_obj_set_size(obj, max_x - min_x + 1, max_y - min_y + 1);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(obj);
}
