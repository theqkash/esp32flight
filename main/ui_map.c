#include "ui_map.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "fonts.h"
#include "geo_math.h"
#include <math.h>
#include "flight_data.h"
#include "lang.h"
#include "units.h"
#include "lvgl_port.h"
#include "settings.h"
#include "tilemap.h"
#include "trails.h"

#include "esp_heap_caps.h"
#include "extra/libs/png/lodepng.h"

#include "theme.h"

LV_IMG_DECLARE(img_plane);
LV_IMG_DECLARE(img_heli);
LV_IMG_DECLARE(img_small);
LV_IMG_DECLARE(img_mil);
LV_IMG_DECLARE(img_glider);
LV_IMG_DECLARE(img_balloon);
LV_IMG_DECLARE(img_drone);

#define COL_BG     (app_theme()->bg)
#define COL_PANEL  (app_theme()->panel)
#define COL_ACCENT (app_theme()->accent)
#define COL_TEXT   (app_theme()->text)
#define COL_DIM    (app_theme()->dim)
#define COL_ORIG   lv_color_hex(0x39d98a)
#define COL_DEST   lv_color_hex(0xff6b6b)
#define COL_PLANE  lv_color_hex(0xffd166)

/* Map fills the canvas minus the 56px header and 24px footer strip; on the
 * 800x480 device this is the original 800x400. */
#define MAP_W      LV_HOR_RES
#define MAP_H      (LV_VER_RES - UISY(80))
#define MAP_Y      UISY(56)
/* Bundled world.png fallback keeps its native size, centered */
#define WORLD_W    800
#define WORLD_H    400
#define PATH_PTS   33

static lv_obj_t *s_overlay;
static lv_obj_t *s_trail_obj;
static lv_obj_t *s_plane_obj;
static lv_obj_t *s_plane_lbl;
static lv_obj_t *s_footer_lbl;
static lv_point_t s_path[PATH_PTS];
static lv_point_t s_trail_pts[TRAIL_LEN];
static int16_t    s_trail_alt[TRAIL_LEN];
static uint8_t    s_trail_n;
static trail_gfx_t s_trail_gfx;
static lv_img_dsc_t s_map_dsc, s_map_small_dsc;
static uint8_t *s_map_data, *s_map_small_data;

/* Snapshot of what the overlay shows (worker task rebuilds from these) */
static aircraft_t   s_ac;
static route_info_t s_rt;
static bool         s_have_route;

/* Tile view for the full-screen map */
static uint16_t     *s_tiles;
static lv_img_dsc_t  s_tiles_dsc;
static tile_view_t   s_view;
static bool          s_view_ok;
static volatile bool s_tiles_busy;
static int           s_generation;   /* bumped each open/close */

/* manual pan/zoom state (reset on each open) */
static double s_zoom_mul = 1.0;
static double s_pan_dlat, s_pan_dlon;
static double s_base_clat, s_base_clon;   /* route-box center before pan */
static double s_half_lat, s_half_lon;   /* current view half-spans */

static void close_cb(lv_event_t *e)
{
    if (s_overlay != NULL) {
        lv_obj_del(s_overlay);
        s_overlay = NULL;
        s_trail_obj = NULL;
        s_plane_obj = NULL;
        s_plane_lbl = NULL;
        s_footer_lbl = NULL;
        s_trail_n = 0;
        s_generation++;
        /* give the 768 KB tile canvas back unless a worker still paints */
        if (!s_tiles_busy && s_tiles != NULL) {
            free(s_tiles);
            s_tiles = NULL;
            s_view_ok = false;
        }
        /* and the ~1 MB decoded world fallback; the small one stays */
        free(s_map_data);
        s_map_data = NULL;
    }
}

/* Decode a bundled PNG once into a persistent RGB565 buffer. Draw-time PNG
 * decoding needs a 1.3 MB contiguous block per frame; under memory pressure
 * LVGL silently falls back to its built-in decoder, which renders the raw
 * file bytes as pixels (colorful noise). Pre-decoding removes that failure
 * mode entirely. */
static const lv_img_dsc_t *load_png(const char *path, uint8_t **data, lv_img_dsc_t *dsc)
{
    if (*data != NULL) {
        return dsc;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *raw = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    if (raw == NULL) {
        fclose(f);
        return NULL;
    }
    if (fread(raw, 1, size, f) != (size_t)size) {
        free(raw);
        fclose(f);
        return NULL;
    }
    fclose(f);

    unsigned char *rgba = NULL;
    unsigned w = 0, h = 0;
    unsigned rc = lodepng_decode32(&rgba, &w, &h, raw, size);
    free(raw);
    if (rc != 0 || rgba == NULL) {
        return NULL;
    }
    uint16_t *px = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM);
    if (px == NULL) {
        free(rgba);
        return NULL;
    }
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const unsigned char *p = rgba + i * 4;
        px[i] = ((p[0] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[2] >> 3);
    }
    free(rgba);

    *data = (uint8_t *)px;
    dsc->header.always_zero = 0;
    dsc->header.cf = LV_IMG_CF_TRUE_COLOR;
    dsc->header.w = w;
    dsc->header.h = h;
    dsc->data = *data;
    dsc->data_size = (size_t)w * h * 2;
    return dsc;
}

const lv_img_dsc_t *ui_map_get_image(void)
{
    return load_png("/assets/map/world.png", &s_map_data, &s_map_dsc);
}

const lv_img_dsc_t *ui_map_get_image_small(void)
{
    return load_png("/assets/map/world_small.png", &s_map_small_data, &s_map_small_dsc);
}

/* Bundled world.png is authored for 800x400; zoomed up to fill larger panels
   (exactly 1.0 on the 800x480 boards). */
static float world_scale(void)
{
    float kx = (float)MAP_W / WORLD_W;
    float ky = (float)MAP_H / WORLD_H;
    return kx < ky ? kx : ky;
}

static void project(double lat, double lon, lv_coord_t *x, lv_coord_t *y)
{
    if (s_view_ok) {
        int xx, yy;
        tilemap_project(&s_view, lat, lon, &xx, &yy);
        *x = (lv_coord_t)xx;
        *y = (lv_coord_t)(yy + MAP_Y);
        return;
    }
    float k = world_scale();
    *x = (lv_coord_t)(MAP_W / 2 + ((lon + 180.0) / 360.0 - 0.5) * WORLD_W * k);
    *y = (lv_coord_t)(MAP_Y + MAP_H / 2 + ((90.0 - lat) / 180.0 - 0.5) * WORLD_H * k);
}

static lv_obj_t *marker(lv_obj_t *parent, lv_coord_t x, lv_coord_t y, int d, lv_color_t color)
{
    lv_obj_t *m = lv_obj_create(parent);
    lv_obj_set_size(m, d, d);
    lv_obj_set_pos(m, x - d / 2, y - d / 2);
    lv_obj_set_style_radius(m, d / 2, 0);
    lv_obj_set_style_bg_color(m, color, 0);
    lv_obj_set_style_border_width(m, 2, 0);
    lv_obj_set_style_border_color(m, COL_BG, 0);
    lv_obj_clear_flag(m, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return m;
}

static lv_obj_t *code_label(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                            const char *text, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, UIFONT(&font_pl_14, &font_pl_8), 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_set_style_bg_color(l, COL_BG, 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_70, 0);
    lv_obj_set_style_pad_hor(l, UISX(4), 0);
    lv_label_set_text(l, text);
    /* keep on screen */
    if (x > MAP_W - 70) {
        x = MAP_W - 70;
    }
    if (x < 0) {
        x = 0;
    }
    if (y < MAP_Y) {
        y = MAP_Y;
    }
    if (y > MAP_Y + MAP_H - 22) {
        y = MAP_Y + MAP_H - 22;
    }
    lv_obj_set_pos(l, x, y);
    return l;
}

static void refresh_trail(void)
{
    s_trail_n = 0;
    if (s_trail_obj == NULL) {
        return;
    }
    static float tlat[TRAIL_LEN], tlon[TRAIL_LEN];
    int tn = trails_get_alt(s_ac.hex, tlat, tlon, s_trail_alt, TRAIL_LEN);
    int n = 0;
    if (tn >= 2) {
        lv_coord_t x, y;
        for (int k = 0; k < tn; k++) {
            project(tlat[k], tlon[k], &x, &y);
            if (n > 0 && abs(x - s_trail_pts[n - 1].x) > MAP_W / 2) {
                n = 0;
            }
            s_trail_pts[n].x = x;
            s_trail_pts[n].y = y;
            s_trail_alt[n] = s_trail_alt[k];
            n++;
        }
    }
    s_trail_n = (uint8_t)n;
    s_trail_gfx.pts = s_trail_pts;
    s_trail_gfx.alt_hft = s_trail_alt;
    trail_gfx_update(s_trail_obj, &s_trail_gfx, s_trail_n, 3, LV_OPA_COVER);
}

static void refresh_plane_pos(double lat, double lon, float trk, bool update_style)
{
    if (s_plane_obj == NULL || !s_ac.has_pos) {
        return;
    }
    lv_coord_t x, y;
    project(lat, lon, &x, &y);
    bool visible = (x >= -14 && x <= MAP_W + 14 && y >= MAP_Y && y <= MAP_Y + MAP_H);
    if (!visible) {
        lv_obj_add_flag(s_plane_obj, LV_OBJ_FLAG_HIDDEN);
        if (s_plane_lbl != NULL) {
            lv_obj_add_flag(s_plane_lbl, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (update_style) {
        switch (flight_sprite(&s_ac)) {
        case FSPR_HELI:    lv_img_set_src(s_plane_obj, &img_heli); break;
        case FSPR_SMALL:   lv_img_set_src(s_plane_obj, &img_small); break;
        case FSPR_MIL:     lv_img_set_src(s_plane_obj, &img_mil); break;
        case FSPR_GLIDER:  lv_img_set_src(s_plane_obj, &img_glider); break;
        case FSPR_BALLOON: lv_img_set_src(s_plane_obj, &img_balloon); break;
        case FSPR_DRONE:   lv_img_set_src(s_plane_obj, &img_drone); break;
        default:           lv_img_set_src(s_plane_obj, &img_plane); break;
        }
        lv_obj_set_style_img_recolor(s_plane_obj,
                                     alt_color(s_ac.alt_baro_ft, s_ac.on_ground), 0);
        lv_obj_set_style_img_recolor_opa(s_plane_obj, LV_OPA_COVER, 0);
    }
    flight_sprite_t spr = flight_sprite(&s_ac);
    int16_t ang = (spr == FSPR_BALLOON || spr == FSPR_DRONE) ? 0 : (int16_t)(trk * 10);
    lv_img_set_angle(s_plane_obj, ang);
    lv_obj_set_pos(s_plane_obj, x - 14, y - 14);   /* UIZOOM keeps the 28px box */
    lv_obj_clear_flag(s_plane_obj, LV_OBJ_FLAG_HIDDEN);

    if (s_plane_lbl != NULL) {
        lv_coord_t lx = x + 8, ly = y - 24;
        if (lx > MAP_W - 70) lx = MAP_W - 70;
        if (lx < 0) lx = 0;
        if (ly < MAP_Y) ly = MAP_Y;
        if (ly > MAP_Y + MAP_H - 22) ly = MAP_Y + MAP_H - 22;
        lv_obj_set_pos(s_plane_lbl, lx, ly);
        lv_obj_clear_flag(s_plane_lbl, LV_OBJ_FLAG_HIDDEN);
    }
}

static void refresh_footer(void)
{
    if (s_footer_lbl == NULL) {
        return;
    }
    const aircraft_t *ac = &s_ac;
    const route_info_t *rt = &s_rt;
    char foot[200];
    if (s_have_route) {
        double prog = geo_progress(rt->origin.lat, rt->origin.lon,
                                   rt->destination.lat, rt->destination.lon,
                                   ac->lat, ac->lon);
        double remaining = geo_haversine_km(ac->lat, ac->lon,
                                            rt->destination.lat, rt->destination.lon);
        char tail[64];
        snprintf(tail, sizeof(tail), L()->km_to_go_fmt, (int)(prog * 100.0), remaining, "", "");
        snprintf(foot, sizeof(foot), "%.28s " LV_SYMBOL_RIGHT " %.28s   -   %.60s",
                 rt->origin.city[0] ? rt->origin.city : rt->origin.name,
                 rt->destination.city[0] ? rt->destination.city : rt->destination.name,
                 tail);
    } else {
        char ua[20], us[20];
        snprintf(foot, sizeof(foot), "%s   %s   %s",
                 units_alt(ac->alt_baro_ft, ua, sizeof(ua)),
                 units_speed(ac->gs_kts, us, sizeof(us)), L()->route_unknown);
    }
    lv_label_set_text(s_footer_lbl, foot);
}

static void map_tiles_job(void);

static void spawn_tiles(void)
{
    if (!s_tiles_busy) {
        s_tiles_busy = true;
        if (!tilemap_worker_submit(map_tiles_job)) {
            s_tiles_busy = false;
        }
    }
}

static void zoom_cb(lv_event_t *e)
{
    double mul = (double)(intptr_t)lv_event_get_user_data(e) > 0 ? 0.5 : 2.0;
    double next = s_zoom_mul * mul;
    if (next < 0.05) next = 0.05;
    if (next > 8.0) next = 8.0;
    s_zoom_mul = next;
    /* zooming means "show me the plane", not the route midpoint (#8) */
    if (s_ac.has_pos) {
        s_pan_dlat = s_ac.lat - s_base_clat;
        s_pan_dlon = s_ac.lon - s_base_clon;
    }
    spawn_tiles();
}

static void pan_gesture_cb(lv_event_t *e)
{
    lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_get_act());
    double step_lat = s_half_lat > 0 ? s_half_lat * 0.6 : 1.0;
    double step_lon = s_half_lon > 0 ? s_half_lon * 0.6 : 2.0;
    switch (dir) {
    case LV_DIR_LEFT:
        s_pan_dlon += step_lon;
        break;
    case LV_DIR_RIGHT:
        s_pan_dlon -= step_lon;
        break;
    case LV_DIR_TOP:
        s_pan_dlat -= step_lat;
        break;
    case LV_DIR_BOTTOM:
        s_pan_dlat += step_lat;
        break;
    default:
        return;
    }
    spawn_tiles();
}

static void build_content(void)
{
    const aircraft_t *ac = &s_ac;
    const route_info_t *rt = &s_rt;
    bool have_route = s_have_route;

    s_trail_obj = NULL;
    s_plane_obj = NULL;
    s_plane_lbl = NULL;
    s_footer_lbl = NULL;
    s_trail_n = 0;

    /* Header */
    char title[200];
    if (have_route) {
        snprintf(title, sizeof(title), "%.8s   %.4s " LV_SYMBOL_RIGHT " %.4s",
                 ac->callsign[0] ? ac->callsign : ac->hex,
                 rt->origin.iata[0] ? rt->origin.iata : rt->origin.icao,
                 rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao);
    } else {
        snprintf(title, sizeof(title), "%.8s   (%.60s)",
                 ac->callsign[0] ? ac->callsign : ac->hex, L()->route_unknown);
    }
    lv_obj_t *tl = lv_label_create(s_overlay);
    lv_obj_set_style_text_font(tl, UIFONT(&lv_font_montserrat_24, &lv_font_montserrat_14), 0);
    lv_obj_set_style_text_color(tl, COL_TEXT, 0);
    lv_label_set_text(tl, title);
    lv_obj_set_pos(tl, UISX(16), UISY(12));

    lv_obj_t *btn_close = lv_btn_create(s_overlay);
    lv_obj_set_size(btn_close, UISX(52), UISY(40));
    lv_obj_align(btn_close, LV_ALIGN_TOP_RIGHT, -UISX(12), UISY(8));
    lv_obj_set_style_bg_color(btn_close, COL_PANEL, 0);
    lv_obj_add_event_cb(btn_close, close_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *xl = lv_label_create(btn_close);
    lv_obj_set_style_text_font(xl, UIFONT(&lv_font_montserrat_16, &lv_font_montserrat_10), 0);
    lv_label_set_text(xl, LV_SYMBOL_CLOSE);
    lv_obj_center(xl);

    /* Map: tile view when rendered, bundled world map otherwise */
    const lv_img_dsc_t *map = s_view_ok ? &s_tiles_dsc : ui_map_get_image();
    if (map != NULL) {
        lv_obj_t *img = lv_img_create(s_overlay);
        lv_img_set_src(img, map);
        if (s_view_ok) {
            lv_obj_set_pos(img, 0, MAP_Y);
        } else {
            lv_img_set_zoom(img, (uint16_t)(world_scale() * 256.0f + 0.5f));
            lv_obj_set_pos(img, (MAP_W - WORLD_W) / 2,
                                MAP_Y + (MAP_H - WORLD_H) / 2);
        }
    }

    lv_coord_t x, y;

    /* breadcrumb trail colored by recorded FR24 altitude gradient */
    s_trail_gfx.pts = s_trail_pts;
    s_trail_gfx.alt_hft = s_trail_alt;
    s_trail_obj = trail_gfx_create(s_overlay, &s_trail_gfx);
    refresh_trail();

    if (have_route) {
        /* Great-circle path, split where it crosses the antimeridian */
        double prev_lon = 0;
        int split = PATH_PTS;
        for (int i = 0; i < PATH_PTS; i++) {
            double lat, lon;
            geo_gc_point(rt->origin.lat, rt->origin.lon,
                         rt->destination.lat, rt->destination.lon,
                         (double)i / (PATH_PTS - 1), &lat, &lon);
            if (i > 0 && split == PATH_PTS && fabs(lon - prev_lon) > 180.0) {
                split = i;
            }
            prev_lon = lon;
            project(lat, lon, &x, &y);
            s_path[i].x = x;
            s_path[i].y = y;
        }
        lv_obj_t *line = lv_line_create(s_overlay);
        lv_line_set_points(line, s_path, split);
        if (split < PATH_PTS) {
            lv_obj_t *line2 = lv_line_create(s_overlay);
            lv_line_set_points(line2, &s_path[split], PATH_PTS - split);
            lv_obj_set_style_line_width(line2, 3, 0);
            lv_obj_set_style_line_color(line2, COL_ACCENT, 0);
            lv_obj_set_style_line_rounded(line2, true, 0);
        }
        lv_obj_set_style_line_width(line, 3, 0);
        lv_obj_set_style_line_color(line, COL_ACCENT, 0);
        lv_obj_set_style_line_rounded(line, true, 0);

        /* Markers + labels */
        project(rt->origin.lat, rt->origin.lon, &x, &y);
        marker(s_overlay, x, y, 12, COL_ORIG);
        code_label(s_overlay, x + 8, y - 24,
                   rt->origin.iata[0] ? rt->origin.iata : rt->origin.icao, COL_ORIG);

        project(rt->destination.lat, rt->destination.lon, &x, &y);
        marker(s_overlay, x, y, 12, COL_DEST);
        code_label(s_overlay, x + 8, y - 24,
                   rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao, COL_DEST);
    }

    if (ac->has_pos) {
        s_plane_obj = lv_img_create(s_overlay);
        lv_img_set_zoom(s_plane_obj, UIZOOM(256));
        if (!have_route) {
            s_plane_lbl = code_label(s_overlay, 0, MAP_Y,
                                     ac->callsign[0] ? ac->callsign : ac->hex, COL_PLANE);
        }
        refresh_plane_pos(ac->lat, ac->lon, ac->track_deg, true);
    }

    /* Footer */
    s_footer_lbl = lv_label_create(s_overlay);
    lv_obj_set_style_text_font(s_footer_lbl, UIFONT(&font_pl_16, &font_pl_10), 0);
    lv_obj_set_style_text_color(s_footer_lbl, COL_DIM, 0);
    lv_obj_align(s_footer_lbl, LV_ALIGN_BOTTOM_LEFT, UISX(16), -UISY(6));
    refresh_footer();

    /* on-map controls last, so nothing paints over them */
    static const char *zsym[2] = { LV_SYMBOL_PLUS, LV_SYMBOL_MINUS };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *zb = lv_btn_create(s_overlay);
        lv_obj_set_size(zb, UISX(56), UISY(48));
        lv_obj_align(zb, LV_ALIGN_BOTTOM_RIGHT, -UISX(12), -UISY(92) + i * UISY(56));
        lv_obj_set_style_bg_color(zb, COL_ACCENT, 0);
        lv_obj_set_style_bg_opa(zb, LV_OPA_90, 0);
        lv_obj_set_style_shadow_width(zb, 12, 0);
        lv_obj_set_style_shadow_opa(zb, LV_OPA_40, 0);
        lv_obj_add_event_cb(zb, zoom_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)(i == 0 ? 1 : -1));
        lv_obj_t *zl = lv_label_create(zb);
        lv_obj_set_style_text_color(zl, COL_BG, 0);
        lv_label_set_text(zl, zsym[i]);
        lv_obj_center(zl);
    }

    lv_obj_t *attr = lv_label_create(s_overlay);
    lv_obj_set_style_text_font(attr, UIFONT(&font_pl_14, &font_pl_8), 0);
    lv_obj_set_style_text_color(attr, lv_color_hex(0x9a9a9a), 0);
    lv_label_set_text(attr, settings_get()->rain_overlay
        ? "\xC2\xA9 OSM contributors \xC2\xB7 \xC2\xA9 RainViewer"
        : "\xC2\xA9 OSM contributors");
    lv_obj_align(attr, LV_ALIGN_BOTTOM_RIGHT, -UISX(12), -UISY(4));
}

static void map_tiles_job(void)
{
    int gen = s_generation;   /* snapshot; a reopen bumps it and re-queues */

    double latmin, latmax, lonmin, lonmax;
    if (s_have_route) {
        latmin = latmax = s_rt.origin.lat;
        lonmin = lonmax = s_rt.origin.lon;
        double lats[2] = { s_rt.destination.lat, s_ac.has_pos ? s_ac.lat : s_rt.destination.lat };
        double lons[2] = { s_rt.destination.lon, s_ac.has_pos ? s_ac.lon : s_rt.destination.lon };
        for (int i = 0; i < 2; i++) {
            lons[i] = geo_lon_unwrap(s_rt.origin.lon, lons[i]);
            if (lats[i] < latmin) latmin = lats[i];
            if (lats[i] > latmax) latmax = lats[i];
            if (lons[i] < lonmin) lonmin = lons[i];
            if (lons[i] > lonmax) lonmax = lons[i];
        }
    } else if (s_ac.has_pos) {
        latmin = s_ac.lat - 1.0;
        latmax = s_ac.lat + 1.0;
        lonmin = s_ac.lon - 2.0;
        lonmax = s_ac.lon + 2.0;
    } else {
        s_tiles_busy = false;
        return;
    }
    double mlat = (latmax - latmin) * 0.15 + 0.4;
    double mlon = (lonmax - lonmin) * 0.15 + 0.8;

    /* manual pan/zoom on top of the automatic route view */
    {
        s_base_clat = (latmin + latmax) / 2.0;
        s_base_clon = (lonmin + lonmax) / 2.0;
        double clat = s_base_clat + s_pan_dlat;
        double clon = s_base_clon + s_pan_dlon;
        double hlat = ((latmax - latmin) / 2.0 + mlat) * s_zoom_mul;
        double hlon = ((lonmax - lonmin) / 2.0 + mlon) * s_zoom_mul;
        if (hlat < 0.05) hlat = 0.05;
        if (hlon < 0.08) hlon = 0.08;
        latmin = clat - hlat;
        latmax = clat + hlat;
        lonmin = clon - hlon;
        lonmax = clon + hlon;
        mlat = 0;
        mlon = 0;
        s_half_lat = hlat;
        s_half_lon = hlon;
    }

    if (s_tiles == NULL) {
        s_tiles = heap_caps_malloc(MAP_W * MAP_H * 2, MALLOC_CAP_SPIRAM);
    }
    tile_view_t view;
    bool ok = s_tiles != NULL &&
              tilemap_render(s_tiles, MAP_W, MAP_H,
                             latmin - mlat, latmax + mlat,
                             lonmin - mlon, lonmax + mlon, &view);

    if (lvgl_port_lock(-1)) {
        if (ok && s_overlay != NULL && gen == s_generation) {
            s_view = view;
            s_view_ok = true;
            s_tiles_dsc.header.always_zero = 0;
            s_tiles_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
            s_tiles_dsc.header.w = MAP_W;
            s_tiles_dsc.header.h = MAP_H;
            s_tiles_dsc.data = (const uint8_t *)s_tiles;
            s_tiles_dsc.data_size = MAP_W * MAP_H * 2;
            lv_obj_clean(s_overlay);
            build_content();
        }
        lvgl_port_unlock();
    }
    /* if the overlay was reopened for another flight while we rendered,
     * render again for the current one */
    if (s_overlay != NULL && gen != s_generation) {
        if (!tilemap_worker_submit(map_tiles_job)) {
            s_tiles_busy = false;
        }
    } else {
        s_tiles_busy = false;
    }
}

void ui_map_open(const aircraft_t *ac, const route_info_t *rt)
{
    if (s_overlay != NULL) {
        return;
    }
    s_ac = *ac;
    s_have_route = rt != NULL && rt->valid;
    if (s_have_route) {
        s_rt = *rt;
    } else {
        memset(&s_rt, 0, sizeof(s_rt));
    }
    s_view_ok = false;
    s_zoom_mul = 1.0;
    s_pan_dlat = 0;
    s_pan_dlon = 0;
    s_generation++;

    s_overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_overlay, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_style_bg_color(s_overlay, COL_BG, 0);
    lv_obj_set_style_border_width(s_overlay, 0, 0);
    lv_obj_set_style_radius(s_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_overlay, 0, 0);
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_SCROLLABLE);
    /* gestures are delivered to the first object WITHOUT the bubble flag;
       with the default flags they bubble past everyone into the void, so
       swipe-pan never fired anywhere (found via the desktop test build) */
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_GESTURE_BUBBLE);

    lv_obj_add_event_cb(s_overlay, pan_gesture_cb, LV_EVENT_GESTURE, NULL);

    build_content();

    /* a still-running worker will respawn itself for this generation */
    spawn_tiles();
}

const char *ui_map_hex(void)
{
    return (s_overlay != NULL && s_ac.hex[0] != '\0') ? s_ac.hex : NULL;
}

void ui_map_update(const aircraft_t *ac, const route_info_t *rt)
{
    if (s_overlay == NULL || ac == NULL || strcmp(ac->hex, s_ac.hex) != 0) {
        return;
    }
    bool gained_route = !s_have_route && rt != NULL && rt->valid;
    bool gained_pos = !s_ac.has_pos && ac->has_pos;
    s_ac = *ac;
    if (gained_route) {
        s_rt = *rt;
        s_have_route = true;
        lv_obj_clean(s_overlay);
        build_content();
        spawn_tiles();
        return;
    }
    if (gained_pos) {
        lv_obj_clean(s_overlay);
        build_content();
        spawn_tiles();
        return;
    }
    refresh_trail();
    refresh_plane_pos(s_ac.lat, s_ac.lon, s_ac.track_deg, true);
    refresh_footer();
}

void ui_map_set_pos(double lat, double lon, float trk)
{
    if (s_overlay == NULL || s_plane_obj == NULL || !s_ac.has_pos) {
        return;
    }
    refresh_plane_pos(lat, lon, trk, false);
    if (s_trail_n >= 2 && s_trail_obj != NULL) {
        lv_coord_t x, y;
        project(lat, lon, &x, &y);
        lv_point_t *tip = &s_trail_pts[s_trail_n - 1];
        if (abs(x - tip->x) + abs(y - tip->y) >= 2 &&
            abs(x - s_trail_pts[s_trail_n - 2].x) <= MAP_W / 2) {
            tip->x = x;
            tip->y = y;
            trail_gfx_update(s_trail_obj, &s_trail_gfx, s_trail_n, 3, LV_OPA_COVER);
        }
    }
}

