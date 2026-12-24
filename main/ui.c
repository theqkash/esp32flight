#include "ui.h"

#include <stdio.h>
#include <string.h>
#include "lvgl.h"
#include <ctype.h>
#include <math.h>
#include <time.h>
#include "airlines.h"
#include "faflight.h"
#include "fonts.h"
#include "lang.h"
#include "settings.h"
#include "clock_fmt.h"
#include "ui_photo.h"
#include "geo_math.h"
#include "logos.h"
#include "flags.h"
#include "esp_timer.h"
#include "runways.h"
#include "airports.h"
#include "flight_task.h"
#include "flight_data.h"
#include "regcountry.h"
#include "routes.h"
#include "metar.h"
#include "units.h"
#include "extras.h"
#include "sky.h"
#include "ships.h"
#include "airspace.h"
#include "dailystats.h"
#include "tilemap.h"
#include "rainviewer.h"
#include "trails.h"
#include "tz.h"
#include "weather.h"
#include "ui_map.h"
#include "ui_settings.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <assert.h>
#include "esp_heap_caps.h"
#include "lvgl_port.h"
#include "esp_log.h"
#include "waveshare_rgb_lcd_port.h"

#define LIST_W        UISX(310)
#define HEADER_H      UISY(48)
#define MAX_SHOWN     40

/* The panel is a fixed 800x480; the app build may register a larger LVGL
 * display (tablets), so structural sizes come from the live display. On the
 * device these evaluate to exactly 800/480. */
#define SCR_W  LV_HOR_RES
#define SCR_H  LV_VER_RES
/* Design height of the hand-composed right-panel blocks (detail/stats);
 * extra vertical space beyond it is distributed at runtime. */
#define DSN_H  UISY(432)
/* Inner content width of the right panel (16px side padding). Stretchable
 * elements (bars, grids, charts) span it; on the device it is 458. */
#define DTL_W  (SCR_W - LIST_W - UISX(32))
/* Vertical surplus of the right panel over the 432px design; the detail
 * sections spread it out evenly (all zero on the device). */
#define DTL_VEXT (SCR_H - HEADER_H - DSN_H)
#define DTL_Y1 (DTL_VEXT / 4)          /* route block */
#define DTL_Y2 (DTL_VEXT / 2)          /* progress block */
#define DTL_Y3 (DTL_VEXT * 3 / 4)      /* stats grid */

#include "theme.h"

static const char *TAG = "ui";

LV_IMG_DECLARE(img_plane);
LV_IMG_DECLARE(img_heli);
LV_IMG_DECLARE(img_mil_heli);
LV_IMG_DECLARE(img_small);
LV_IMG_DECLARE(img_mil);
LV_IMG_DECLARE(img_glider);
LV_IMG_DECLARE(img_balloon);
LV_IMG_DECLARE(img_drone);

/* map sprite per flight_sprite_t id */
static const lv_img_dsc_t *class_sprite(int spr)
{
    switch (spr) {
    case FSPR_SMALL:    return &img_small;
    case FSPR_HELI:     return &img_heli;
    case FSPR_MIL_HELI: return &img_mil_heli;
    case FSPR_MIL:      return &img_mil;
    case FSPR_GLIDER:   return &img_glider;
    case FSPR_BALLOON:  return &img_balloon;
    case FSPR_DRONE:    return &img_drone;
    default:            return &img_plane;
    }
}

#define COL_BG        (app_theme()->bg)
#define COL_PANEL     (app_theme()->panel)
#define COL_ROW       (app_theme()->row)
#define COL_ROW_SEL   (app_theme()->row_sel)
#define COL_ACCENT    (app_theme()->accent)
#define COL_TEXT      (app_theme()->text)
#define COL_DIM       (app_theme()->dim)
#define COL_SEL_PLANE lv_color_hex(0xff4d2e)   /* FR24-style red-orange for selected plane & trail */

typedef struct {
    aircraft_t   ac;
    route_info_t route;      /* route.callsign[0] == 0 -> no route snapshot */
    char         airline[NAME_LEN];
    char         iata[10];   /* commercial flight number, when known */
} shown_flight_t;

/* ~26 KB with routes and airline strings: no DMA/ISR involvement, so it
 * lives in PSRAM instead of the scarce internal .bss (allocated in
 * ui_init before anything renders). */
static shown_flight_t *s_shown;
static int  s_shown_count;
static int  s_selected = -1;
static char s_selected_hex[ICAO_HEX_LEN];

static lv_obj_t *s_status_label;
static lv_obj_t *s_weather_label;
static lv_obj_t *s_list_panel;
static lv_obj_t *s_list_rows[MAX_SHOWN];
static lv_obj_t *s_list_mode_btnm;
static uint8_t s_list_mode;      /* 0 planes, 1 ships, 2 both (session only) */
static int s_list_plane_rows;    /* rows currently showing aircraft */
static int s_row_plane_idx[MAX_SHOWN];   /* row -> s_shown index */
static ship_t *s_row_ships;                  /* PSRAM, ships behind list rows */
static int s_row_ship_count;
static ship_t *s_marker_ships;               /* PSRAM, ships behind map markers */
static lv_obj_t *s_ship_pop, *s_ship_pop_name, *s_ship_pop_sub, *s_ship_pop_info;
static lv_obj_t *s_ship_content, *s_ship_name, *s_ship_sub, *s_ship_vals[6];
static uint32_t s_sel_ship_mmsi;             /* 0 = no ship selected */

/* the list toggle also decides what the radar/map draws */
static bool view_shows_planes(void);
static bool view_shows_ships(void);

/* Right-panel view modes */
#define VIEW_DETAIL 0
#define VIEW_MAP    1
#define VIEW_RADAR  2
#define VIEW_STATS  3
#define VIEW_RETRO  4
#define VIEW_COUNT  5
/* The ambient map composes in the 800x480 design space and is zoomed by
 * LVGL on larger panels: full-resolution compose buffers (2x 1.2 MB on
 * the 7B) plus the LVGL framebuffers simply do not coexist in a 6.4 MB
 * PSRAM pool - the reason the 7B screensaver never came up. The zoom is
 * uniform (keyed to width) and the upscale also makes ambient renders
 * ~60% cheaper on big panels. 800x480 boards: identity, pixel-identical. */
#ifdef CONFIG_IDF_TARGET_ESP32P4
/* ESP32-P4 boards ship 32 MB PSRAM: render map canvases natively 1:1 for
 * crisp tiles/runways without LVGL upscale blur. */
#define AMB_RENDER_W SCR_W
#define AMB_RENDER_H SCR_H
#else
#define AMB_RENDER_W (SCR_W > 800 ? 800 : SCR_W)
#define AMB_RENDER_H (SCR_W > 800 ? 480 : SCR_H)
#endif
#define AMB_ZOOM_K   ((float)SCR_W / (float)AMB_RENDER_W)

#define EMB_MAP_W   (SCR_W - LIST_W)
#define EMB_MAP_H   (SCR_H - HEADER_H - UISY(187))   /* info bubble keeps its 169px strip */
/* Map bitmaps compose in the 800x480 design space on larger panels and
 * are zoomed by LVGL (see AMB_RENDER_*): full-res compose buffers for
 * three views do not fit next to the LVGL framebuffers on the 7B. Text
 * and widgets stay native-crisp; only the map bitmap scales. */
#ifdef CONFIG_IDF_TARGET_ESP32P4
#define EMB_RENDER_W EMB_MAP_W
#define EMB_RENDER_H EMB_MAP_H
#else
#define EMB_RENDER_W (SCR_W > 800 ? 800 - 310 : EMB_MAP_W)
#define EMB_RENDER_H (SCR_W > 800 ? (EMB_MAP_H * (800 - 310)) / EMB_MAP_W : EMB_MAP_H)
#endif
#define EMB_K        ((float)EMB_MAP_W / (float)EMB_RENDER_W)
/* Bundled world-map fallback image size (tiles replace it once rendered) */
#define EMB_BASE_W  490
#define EMB_BASE_H  245
#define CYCLE_MS      10000   /* auto-cycle interval on Radar */
#define CYCLE_MAP_MS  10000   /* dwell on zoomed Route Map after 5 s world preview (15 s total) */
#define EMB_WORLD_MS   5000   /* world-map overview duration before revealing zoomed route map */
#define CYCLE_HOLD_MS 30000   /* pause auto-cycle after any manual touch/selection */
static int        s_view_mode;
static lv_timer_t *s_cycle_timer;
static lv_timer_t *s_retro_timer;   /* 25 Hz sweep, paused when invisible */
static lv_obj_t *s_detail_panel;
static lv_obj_t *s_map_panel;
static lv_obj_t *s_emb_img;
static lv_obj_t *s_emb_line, *s_emb_orig, *s_emb_dest, *s_emb_plane, *s_emb_trail;
static lv_obj_t *s_emb_line2;
static lv_point_t s_emb_pts[33];
static lv_point_t s_emb_trail_pts[TRAIL_LEN];
static int16_t    s_emb_trail_alt[TRAIL_LEN];
static trail_gfx_t s_emb_trail_gfx;

/* Ambient map tile view (rendered by a worker task, CARTO tiles) */
static uint16_t     *s_emb_tiles;
static lv_img_dsc_t  s_emb_tiles_dsc;
static tile_view_t   s_emb_view;
static bool          s_emb_view_ok;
static char          s_emb_key[24];       /* key of the rendered view */
static int64_t       s_emb_partial_ms;     /* nonzero: rendered with missing tiles */
static int           s_emb_missing;
static char          s_emb_want_key[24];  /* key currently being rendered */
static volatile bool s_emb_busy;
static double        s_emb_bbox[4];       /* latmin, latmax, lonmin, lonmax */
static lv_timer_t   *s_emb_reveal_timer;  /* 5 s world-map preview -> zoomed route reveal */
static int64_t       s_emb_world_ms;      /* when current flight's world-map preview started */
static bool          s_emb_ready;         /* zoomed tiles rendered, awaiting reveal */
static tile_view_t   s_emb_pending_view;
static char          s_emb_pending_key[24];

/* Stats view */
/* Full-screen ambient screensaver (map + planes + clock + weather) */
static lv_obj_t *s_amb;
static lv_obj_t *s_amb_img;
static lv_obj_t *s_amb_trails[MAX_AIRCRAFT];
static lv_point_t (*s_amb_trail_pts)[TRAIL_LEN + 1];
static int16_t    (*s_amb_trail_alt)[TRAIL_LEN + 1];
static trail_gfx_t s_amb_trail_gfx[MAX_AIRCRAFT];
static uint8_t s_amb_trail_n[MAX_AIRCRAFT];
static lv_obj_t *s_amb_planes[MAX_AIRCRAFT];
static plane_gfx_t s_amb_plane_gfx[MAX_AIRCRAFT];
static lv_obj_t *s_amb_lbls[MAX_SHOWN];
static lv_obj_t *s_amb_clock, *s_amb_wx;
typedef struct {
    lv_obj_t *box;
    lv_obj_t *logo;
    lv_obj_t *title;
    lv_obj_t *route;
    lv_obj_t *bar;
    lv_obj_t *stats;
} flight_card_t;

#define MAX_MAP_AIRPORTS 16
#define APT_WX_CACHE_N    8
#define APT_WX_TTL_MS    (10 * 60 * 1000)

typedef struct {
    lv_obj_t *box;
    lv_obj_t *title;
    lv_obj_t *sub;
    lv_obj_t *rwys;
    lv_obj_t *metar;
    lv_obj_t *inbound;
    lv_obj_t *outbound;
} apt_card_t;

typedef struct {
    char   icao[5];
    char   iata[4];
    double lat, lon;
} map_apt_t;

typedef struct {
    char      icao[5];
    int64_t   fetched_ms;
    weather_t wx;
} apt_wx_entry_t;

static apt_wx_entry_t s_apt_wx[APT_WX_CACHE_N];
static char           s_apt_want_icao[5];
static double         s_apt_want_lat, s_apt_want_lon;
static volatile bool  s_apt_wx_busy;
static char           s_apt_tag_q[MAX_MAP_AIRPORTS][5];
static int            s_apt_tag_qn;
static volatile bool  s_apt_tag_busy;
static char           s_det_icao[5];
static airport_t      s_det_ap;
static char           s_det_rwy[160];

static lv_obj_t *s_amb_ring, *s_amb_home;
static lv_obj_t *s_amb_apts[MAX_MAP_AIRPORTS];
static map_apt_t s_amb_apt_list[MAX_MAP_AIRPORTS];
static int       s_amb_apt_count;
static bool      s_amb_apt_built;
static char      s_amb_apt_icao[5];
static flight_card_t s_amb_card;
static apt_card_t    s_amb_apt_card;
static bool s_amb_retro;          /* overlay currently hosts the retro panel */
static bool s_retro_was_hidden;
static char s_amb_sel_cs[9];   /* callsign picked by tapping its sprite */
typedef struct {
    char   hex[ICAO_HEX_LEN];
    char   callsign[9];
    char   type_icao[TYPE_ICAO_LEN];
    double lat, lon;
    float  track, gs_kts, track_rate_dps, seen_pos_s;
    float  dist_nm, dir_deg;
    int    alt_ft;
    bool   ground;
    uint8_t fcls;    /* flight_class_t for the marker sprite */
} amb_target_t;
static amb_target_t s_all[MAX_AIRCRAFT];
static int s_all_count;

/* Continuous velocity + damped error-blending motion estimator (active when
 * settings_get()->smooth_motion is enabled). Compensates incoming ADS-B fixes
 * by seen_pos_s and fetch-to-render delay, dead-reckons smoothly at real
 * gs_kts/track (with gentle coast-down past 20 s so a stale target stops),
 * and exponentially blends
 * out position/heading residuals without Hermite S-curve wobble or reversal. */
#define MOTION_TICK_MS        50      /* 20 Hz sub-pixel smooth glide */
/* Fixes arrive every 8 s nominally, but route lookups, slow or failing
 * aggregators stretch a cycle to 12-20 s; a shorter full-speed window made
 * planes slow down before each list update and then rush to catch up. */
#define MOTION_COAST_FULL_S   20.0f   /* full-speed dead-reckoning window */
#define MOTION_COAST_MAX_S    28.0f   /* smooth ease-out to stop by 28 s */
#define MOTION_DELIVERY_MAX_S 8.0f    /* cap on fetch-to-render delay compensation */
#define MOTION_ERR_TAU_S      3.0f    /* baseline position-error decay (s) */
#define MOTION_ERR_TAU_MAX_S  8.0f    /* max stretched tau to avoid backing up */
#define MOTION_TRK_TAU_S      1.8f    /* heading smoothing constant (s) */
#define MOTION_TURN_MAX_S     6.0f    /* cap turn-rate extrapolation */
#define MOTION_SNAP_DEG       0.25    /* ~28 km jump: snap instead of blend */

typedef struct {
    char    hex[ICAO_HEX_LEN];
    double  raw_lat, raw_lon;   /* last raw ADS-B fix (for unchanged check) */
    float   raw_trk;            /* last raw ADS-B track (deg) */
    double  ref_lat, ref_lon;   /* seen_pos-compensated fix at t0_ms */
    float   trk_ref;            /* target ADS-B track at t0_ms (deg) */
    float   gs_mps;             /* groundspeed (m/s) */
    float   omega_dps;          /* turn rate (deg/s), 0 on straight flights */
    double  err_lat, err_lon;   /* (cur_disp - ref) residual at t0_ms */
    float   err_tau;            /* decay constant for err_lat/err_lon (s) */
    float   err_trk;            /* (cur_trk - trk_ref) residual at t0_ms */
    int64_t t0_ms;              /* monotonic ms when this fix was ingested */
    double  disp_lat, disp_lon; /* latest rendered position */
    float   disp_track;         /* latest rendered heading */
    bool    valid;
} motion_state_t;

static motion_state_t s_mot[MAX_AIRCRAFT];
static int s_mot_count;

static float wrap_angle_180(float deg)
{
    while (deg > 180.0f) deg -= 360.0f;
    while (deg < -180.0f) deg += 360.0f;
    return deg;
}

static void obj_set_pos_if_changed(lv_obj_t *obj, lv_coord_t x, lv_coord_t y)
{
    if (lv_obj_get_style_x(obj, LV_PART_MAIN) != x ||
        lv_obj_get_style_y(obj, LV_PART_MAIN) != y) {
        lv_obj_set_pos(obj, x, y);
    }
}

static void img_set_angle_if_changed(lv_obj_t *obj, int16_t angle)
{
    /* Quantize to 1.0 deg (10 tenth-deg units): sub-degree steps are invisible
     * on 28x28 icons and only cause unnecessary rotated-blit repaints. */
    int a = ((angle + (angle >= 0 ? 5 : -5)) / 10) * 10;
    a %= 3600;
    if (a < 0) a += 3600;
    if (lv_img_get_angle(obj) != (uint16_t)a) {
        lv_img_set_angle(obj, (uint16_t)a);
    }
}

/* Evaluate continuous velocity + damped-error estimator at monotonic now_ms. */
static void motion_eval(motion_state_t *m, int64_t now_ms,
                        double *out_lat, double *out_lon, float *out_track)
{
    double dt = (double)(now_ms - m->t0_ms) * 0.001;
    if (dt < 0.0) {
        dt = 0.0;
    }

    double dt_eff = dt;
    if (dt > MOTION_COAST_FULL_S) {
        double r = dt - MOTION_COAST_FULL_S;
        double span = MOTION_COAST_MAX_S - MOTION_COAST_FULL_S;
        if (r >= span) {
            dt_eff = MOTION_COAST_FULL_S + 0.5 * span;
        } else {
            dt_eff = MOTION_COAST_FULL_S + r - (r * r) / (2.0 * span);
        }
    }

    double lat = m->ref_lat;
    double lon = m->ref_lon;
    double pred_trk = (double)m->trk_ref;
    if (m->gs_mps > 0.5f && dt_eff > 0.0) {
        double cos_lat = cos(m->ref_lat * (M_PI / 180.0));
        if (cos_lat < 0.05) cos_lat = 0.05;
        double dist_m = (double)m->gs_mps * dt_eff;
        if (fabsf(m->omega_dps) >= 0.2f) {
            double dt_turn = dt_eff < MOTION_TURN_MAX_S ? dt_eff : MOTION_TURN_MAX_S;
            double d_deg = (double)m->omega_dps * dt_turn;
            pred_trk += d_deg;
            double d1 = (double)m->gs_mps * dt_turn;
            double d2 = dist_m - d1;
            double r_mid = ((double)m->trk_ref + 0.5 * d_deg) * (M_PI / 180.0);
            double r_end = pred_trk * (M_PI / 180.0);
            lat += (d1 * cos(r_mid) + d2 * cos(r_end)) / 111320.0;
            lon += (d1 * sin(r_mid) + d2 * sin(r_end)) / (111320.0 * cos_lat);
        } else {
            double r = pred_trk * (M_PI / 180.0);
            lat += (dist_m * cos(r)) / 111320.0;
            lon += (dist_m * sin(r)) / (111320.0 * cos_lat);
        }
    }

    if (m->err_tau > 0.1f) {
        double decay = exp(-dt / (double)m->err_tau);
        lat += m->err_lat * decay;
        lon += m->err_lon * decay;
    }

    double trk = pred_trk + (double)m->err_trk * exp(-dt / (double)MOTION_TRK_TAU_S);
    trk = fmod(trk, 360.0);
    if (trk < 0.0) trk += 360.0;

    m->disp_lat = lat;
    m->disp_lon = lon;
    m->disp_track = (float)trk;
    *out_lat = lat;
    *out_lon = lon;
    *out_track = (float)trk;
}

static void motion_sync_from_all(int64_t fetched_at_ms)
{
    static motion_state_t prev[MAX_AIRCRAFT];
    int prev_n = s_mot_count;
    if (prev_n > 0) {
        memcpy(prev, s_mot, (size_t)prev_n * sizeof(motion_state_t));
    }

    int64_t now_ms = esp_timer_get_time() / 1000;
    bool smooth_on = settings_get()->smooth_motion;
    /* Time from parsing the reply to this render (union pass, filters). */
    float delivery_s = 0.0f;
    if (fetched_at_ms > 0 && now_ms > fetched_at_ms) {
        delivery_s = (float)(now_ms - fetched_at_ms) * 0.001f;
        if (delivery_s > MOTION_DELIVERY_MAX_S) {
            delivery_s = MOTION_DELIVERY_MAX_S;
        }
    }

    s_mot_count = s_all_count;
    for (int i = 0; i < s_all_count; i++) {
        const amb_target_t *t = &s_all[i];
        motion_state_t *m = &s_mot[i];

        const motion_state_t *old = NULL;
        if (t->hex[0] != '\0') {
            for (int j = 0; j < prev_n; j++) {
                if (prev[j].valid && strcmp(prev[j].hex, t->hex) == 0) {
                    old = &prev[j];
                    break;
                }
            }
        }

        /* Unchanged ADS-B fix: keep coasting on the current velocity state
         * without resetting t0_ms (ease-out stops it gently if truly stale). */
        if (old != NULL &&
            fabs(old->raw_lat - t->lat) < 1e-7 && fabs(old->raw_lon - t->lon) < 1e-7) {
            *m = *old;
            continue;
        }

        float gs_mps = t->gs_kts * 0.514444f;
        if (gs_mps < 0.0f || (t->ground && t->gs_kts < 15.0f)) {
            gs_mps = 0.0f;
        } else if (gs_mps > 350.0f) {
            gs_mps = 350.0f;
        }

        /* Compensate fix forward by seen_pos_s (capped to 4 s) plus the
         * fetch-to-render delay, so ref_lat/lon represents the aircraft's
         * current position at this render. */
        double cos_lat = cos(t->lat * (M_PI / 180.0));
        if (cos_lat < 0.05) cos_lat = 0.05;
        double ref_lat = t->lat;
        double ref_lon = t->lon;
        float age = t->seen_pos_s;
        if (age < 0.0f) age = 0.0f;
        if (age > 4.0f) age = 4.0f;
        age += delivery_s;
        if (smooth_on && gs_mps > 1.0f && age > 0.05f) {
            double r = (double)t->track * (M_PI / 180.0);
            double dist_m = (double)gs_mps * (double)age;
            ref_lat += (dist_m * cos(r)) / 111320.0;
            ref_lon += (dist_m * sin(r)) / (111320.0 * cos_lat);
        }

        /* Turn rate: deadband small jitter to 0 so straight flights stay dead straight. */
        float omega = 0.0f;
        if (smooth_on && !t->ground && gs_mps > 10.0f) {
            if (fabsf(t->track_rate_dps) >= 0.4f) {
                omega = t->track_rate_dps;
                if (omega > 6.0f) omega = 6.0f;
                if (omega < -6.0f) omega = -6.0f;
            } else if (old != NULL) {
                float dt_fix = (float)(now_ms - old->t0_ms) * 0.001f;
                if (dt_fix >= 2.0f && dt_fix <= 20.0f) {
                    float dtrk = wrap_angle_180(t->track - old->raw_trk);
                    if (fabsf(dtrk) >= 4.0f) {
                        omega = dtrk / dt_fix;
                        if (omega > 4.5f) omega = 4.5f;
                        if (omega < -4.5f) omega = -4.5f;
                    }
                }
            }
        }

        memset(m, 0, sizeof(*m));
        strlcpy(m->hex, t->hex, sizeof(m->hex));
        m->raw_lat = t->lat;
        m->raw_lon = t->lon;
        m->raw_trk = t->track;
        m->ref_lat = ref_lat;
        m->ref_lon = ref_lon;
        m->trk_ref = t->track;
        m->gs_mps = gs_mps;
        m->omega_dps = omega;
        m->t0_ms = now_ms;
        m->valid = true;

        if (old != NULL && smooth_on) {
            motion_state_t tmp = *old;
            double cur_lat, cur_lon;
            float cur_trk;
            motion_eval(&tmp, now_ms, &cur_lat, &cur_lon, &cur_trk);

            double elat = cur_lat - ref_lat;
            double elon = cur_lon - ref_lon;
            if (fabs(elat) < MOTION_SNAP_DEG && fabs(elon) < MOTION_SNAP_DEG) {
                m->err_lat = elat;
                m->err_lon = elon;
                m->err_tau = MOTION_ERR_TAU_S;
                /* If currently ahead of the new fix along track, stretch tau so
                 * decaying error never exceeds 55% of groundspeed (never backs up). */
                if (gs_mps > 2.0f) {
                    double r = (double)t->track * (M_PI / 180.0);
                    double ey_m = elat * 111320.0;
                    double ex_m = elon * 111320.0 * cos_lat;
                    double along_m = ex_m * sin(r) + ey_m * cos(r);
                    if (along_m > 0.0) {
                        float min_tau = (float)(along_m / (0.55 * (double)gs_mps));
                        if (min_tau > m->err_tau) {
                            m->err_tau = min_tau < MOTION_ERR_TAU_MAX_S
                                             ? min_tau : MOTION_ERR_TAU_MAX_S;
                        }
                    }
                }
                m->err_trk = wrap_angle_180(cur_trk - t->track);
                m->disp_lat = cur_lat;
                m->disp_lon = cur_lon;
                m->disp_track = cur_trk;
                continue;
            }
        }

        /* First sighting or large teleport jump: snap directly to fix. */
        m->disp_lat = ref_lat;
        m->disp_lon = ref_lon;
        m->disp_track = t->track;
    }
}

static void motion_get_pos(int idx, double *lat, double *lon, float *track)
{
    if (settings_get()->smooth_motion && idx >= 0 && idx < s_mot_count && s_mot[idx].valid) {
        motion_eval(&s_mot[idx], esp_timer_get_time() / 1000, lat, lon, track);
        return;
    }
    *lat = s_all[idx].lat;
    *lon = s_all[idx].lon;
    *track = s_all[idx].track;
}

static int motion_find_hex(const char *hex)
{
    if (hex == NULL || hex[0] == '\0') {
        return -1;
    }
    for (int i = 0; i < s_all_count; i++) {
        if (strcmp(s_all[i].hex, hex) == 0) {
            return i;
        }
    }
    return -1;
}

static uint16_t *s_amb_tiles;
static lv_img_dsc_t s_amb_tiles_dsc;
static tile_view_t s_amb_view;
static bool s_amb_view_ok;
static int  s_amb_missing;   /* tiles absent from the current ambient render */
static lv_obj_t *s_amb_note;  /* first-entry loading-map hint */
static volatile bool s_amb_busy;
static char s_amb_key[48];
static double s_amb_bbox[4];
static int64_t s_amb_last_try;
static float s_amb_scale = 1.0f;   /* upscale so the radius circle fills the height */
static int s_amb_px, s_amb_py;     /* scale pivot: home position in map pixels */
static char s_weather_txt[96];
static bool s_bl_off;
static bool s_bl_forced;   /* switched off by API/MQTT/button: stays dark until a tap or screen_on */
#define WAKE_IDLE_REARM_MS 30000U  /* re-arm Wake-up display after 30 s with no taps */
#define WAKE_GRACE_MS      18000   /* keep screen awake 18 s after last plane exits wake radius */
static lv_obj_t *s_wake_shield;      /* full-screen transparent touch catcher while dark */
static int64_t   s_wake_last_ac_ms;  /* last poll ms a filtered aircraft was within wake radius */
static bool      s_wake_ac_in_rad;   /* filtered aircraft currently within wake radius */
static bool      s_wake_asleep;      /* screen currently turned off by Wake-up display */

/* Re-assert the configured brightness after a full-on: bl_on() drives the
 * panel to maximum on every board. No-op at 100%% or on on/off-only
 * backlights (CH422G). Exposed for the settings slider and input actions. */
void ui_apply_brightness(void)
{
    const settings_t *c = settings_get();
    if (c->brightness_ctl && c->brightness < 100 && waveshare_rgb_lcd_bl_dimmable()) {
        waveshare_rgb_lcd_bl_pct(c->brightness);
    }
}

static lv_obj_t *s_stats_panel;
static lv_obj_t *s_sv_vals[4];
static lv_obj_t *s_sv_chart;
static lv_chart_series_t *s_sv_series;
static lv_obj_t *s_sv_top[8];
static lv_obj_t *s_sv_metar;
static lv_obj_t *s_sv_sky;
static lv_obj_t *s_sv_days;
static app_stats_t s_stats_snap;
static lv_obj_t *s_mb_logo, *s_mb_callsign, *s_mb_type, *s_mb_route, *s_mb_stats, *s_mb_bar;
static lv_obj_t *s_mode_btn_label;
static lv_obj_t *s_clock_label;
static lv_obj_t *s_gear_label;

/* Radar view */
static lv_obj_t *s_radar_panel;
static lv_obj_t *s_radar_dots[MAX_AIRCRAFT];
static plane_gfx_t s_radar_plane_gfx[MAX_AIRCRAFT];
static flight_card_t s_radar_card;
static apt_card_t    s_radar_apt_card;
static bool s_radar_bub_off = true;   /* hidden until user selects a plane on Radar */
static char s_radar_ext_hex[ICAO_HEX_LEN]; /* tapped Radar plane outside radius_nm */
static lv_obj_t *s_radar_apts[MAX_MAP_AIRPORTS];
static map_apt_t s_radar_apt_list[MAX_MAP_AIRPORTS];
static int       s_radar_apt_count;
static char      s_radar_apt_key[48];
static char      s_radar_apt_icao[5];
static lv_obj_t *s_radar_range;
static lv_obj_t *s_radar_img;
static lv_obj_t *s_radar_rings[3];
static lv_obj_t *s_radar_home;

/* Retro radar view: phosphor CRT with a rotating sweep and afterglow blips */
#define RETRO_TRAIL   10          /* beam trail segments */
#define RETRO_TICK_MS 40
#define RETRO_STEP    2.4f        /* deg per tick: full turn every 6 s */
#define RET_COL_BEAM  lv_color_hex(0x53ff8a)
#define RET_COL_DIM   lv_color_hex(0x1e7a44)
#define RET_COL_BG    lv_color_hex(0x03140a)
static lv_obj_t *s_retro_panel;
static lv_obj_t *s_retro_beam[RETRO_TRAIL];
static lv_point_t s_retro_beam_pts[RETRO_TRAIL][2];
static lv_obj_t *s_retro_blips[MAX_AIRCRAFT];
static lv_obj_t *s_retro_lbls[MAX_AIRCRAFT];
static lv_obj_t *s_retro_info;
static float s_retro_angle;
static float s_retro_bearing[MAX_AIRCRAFT];
static bool  s_retro_valid[MAX_AIRCRAFT];
/* optional precipitation echo under the sweep (RainViewer, rain-only) */
static lv_obj_t     *s_retro_rain_img;
static uint16_t     *s_retro_rain_buf;
static lv_img_dsc_t  s_retro_rain_dsc;
static volatile bool s_retro_rain_busy;
static int64_t       s_retro_rain_ms = -1;
static int           s_retro_rain_gen = -1;
/* optional phosphor-green map underlay (land/water from the radar tiles) */
static lv_obj_t     *s_retro_map_img;
static uint16_t     *s_retro_map_buf;
static lv_img_dsc_t  s_retro_map_dsc;
static char          s_retro_map_key[48];
#define RADAR_W  (SCR_W - LIST_W)
#define RADAR_H  (SCR_H - HEADER_H)
#ifdef CONFIG_IDF_TARGET_ESP32P4
#define RADAR_RENDER_W RADAR_W
#define RADAR_RENDER_H RADAR_H
#else
#define RADAR_RENDER_W (SCR_W > 800 ? 800 - 310 : RADAR_W)
#define RADAR_RENDER_H (SCR_W > 800 ? (RADAR_H * (800 - 310)) / RADAR_W : RADAR_H)
#endif
#define RADAR_K        ((float)RADAR_W / (float)RADAR_RENDER_W)
#define RADAR_CX (RADAR_W / 2)
#define RADAR_CY (RADAR_H / 2 - UISY(6))
#define RADAR_R  (LV_MIN(RADAR_CX, RADAR_CY) - UISY(25))

/* Radar map background (home-area tiles) */
static lv_obj_t     *s_radar_trails[MAX_AIRCRAFT];
static lv_point_t   (*s_radar_trail_pts)[TRAIL_LEN + 1];
static int16_t      (*s_radar_trail_alt)[TRAIL_LEN + 1];
static trail_gfx_t   s_radar_trail_gfx[MAX_AIRCRAFT];
static uint8_t       s_radar_trail_n[MAX_AIRCRAFT];
static uint16_t     *s_radar_tiles;
static lv_img_dsc_t  s_radar_tiles_dsc;
static tile_view_t   s_radar_view;
static double s_radar_zoom = 1.0;   /* window multiplier, <1 = closer */
static float  s_radar_scale = 1.0f; /* post-render upscale to fill the panel */
static int    s_radar_spx, s_radar_spy;
static bool          s_radar_view_ok;
static volatile bool s_radar_busy;
static char          s_radar_key[48];
static int64_t       s_radar_partial_ms;   /* nonzero: rendered with missing tiles */
static int64_t       s_radar_done_ms;      /* last render, for the rain recompose */
static int           s_radar_missing;
static char          s_radar_want[48];
static double        s_radar_bbox[4];
static double        s_home_lat, s_home_lon;
static bool          s_home_ok;

void ui_set_home(double lat, double lon)
{
    s_home_lat = lat;
    s_home_lon = lon;
    s_home_ok = true;
    ESP_LOGI("ui", "home set: %.4f, %.4f", lat, lon);
}

/* Detail widgets */
static lv_obj_t *s_logo_img;
static lv_obj_t *s_logo_fallback;
static lv_obj_t *s_callsign_label;
static lv_obj_t *s_airline_label;
static lv_obj_t *s_type_label;
/* Big-screen type tier for the detail view: on canvases much taller than
 * the 432px design (tablets) fonts and the logo scale up. The big fonts are
 * compiled only into the app build; the device always uses the small tier. */
static bool s_big;
static const lv_font_t *s_f_code;   /* callsign + airport codes */
static const lv_font_t *s_f_name;   /* airline, type, times */
static const lv_font_t *s_f_small;  /* cities, footers */
static const lv_font_t *s_f_val;    /* stat tile values */
static int s_city_y;                /* city row y (differs per tier) */
static int s_dcity_w;               /* dest city label width */

static lv_obj_t *s_orig_code, *s_orig_city;
static lv_obj_t *s_orig_flag, *s_dest_flag, *s_reg_flag;
static lv_obj_t *s_orig_time, *s_dest_time, *s_extra_label;
static lv_obj_t *s_dest_code, *s_dest_city;
static lv_obj_t *s_progress_bar;
static lv_obj_t *s_progress_label;
static lv_obj_t *s_look_label;
static lv_obj_t *s_stat_vals[6];
static lv_obj_t *s_detail_empty;
static lv_obj_t *s_detail_content;

static void render_detail(void);
static void render_list_selection(void);
static void fb_upscale(uint16_t *fb, int W, int H, int px, int py, float k);
static void render_map_panel(void);
static void render_radar_panel(void);
static void render_stats_panel(void);
static void render_retro_panel(void);
static void label_set_if_changed(lv_obj_t *l, const char *txt);

static void render_right(void)
{
    switch (s_view_mode) {
    case VIEW_MAP:
        render_map_panel();
        break;
    case VIEW_RADAR:
        render_radar_panel();
        break;
    case VIEW_STATS:
        render_stats_panel();
        break;
    case VIEW_RETRO:
        render_retro_panel();
        break;
    default:
        render_detail();
        break;
    }
}

/* Wall-clock time at the device's location: Open-Meteo home offset when
 * known, TZ env (Europe/Warsaw) otherwise */
static void home_localtime(time_t t, struct tm *tm)
{
    if (tz_home_known()) {
        time_t local = t + tz_home_offset();
        gmtime_r(&local, tm);
    } else {
        localtime_r(&t, tm);
    }
}

/* "14:32" local time at an airport, "" if timezone or clock unknown.
 * Shown only when the airport's zone differs from home: a domestic
 * flight duplicating the header clock next to both airports read as
 * bogus departure/arrival times to everyone who saw it (issue #7). */
static void airport_local_time(const airport_t *ap, char *dst, size_t n)
{
    dst[0] = '\0';
    time_t now = time(NULL);
    if (!ap->tz_known || now < 1600000000) {
        return;
    }
    if (tz_home_known() && ap->tz_offset_s == tz_home_offset()) {
        return;
    }
    time_t local = now + ap->tz_offset_s;
    struct tm tm;
    gmtime_r(&local, &tm);
    clock_fmt(dst, n, tm.tm_hour, tm.tm_min);
}

/* "~24 min (14:52)" when speed and (optionally) wall clock are available */
static void format_eta(char *dst, size_t n, double remaining_km, float gs_kts)
{
    dst[0] = '\0';
    if (gs_kts < 50 || remaining_km <= 0) {
        return;
    }
    int mins = (int)(remaining_km / (gs_kts * 1.852) * 60.0 + 0.5);
    time_t now = time(NULL);
    if (now > 1600000000) {
        struct tm tm;
        home_localtime(now + (time_t)mins * 60, &tm);
        snprintf(dst, n, "~%d min (%02d:%02d)", mins, tm.tm_hour, tm.tm_min);
    } else {
        snprintf(dst, n, "~%d min", mins);
    }
}

static void settings_click_cb(lv_event_t *e)
{
    ui_settings_open();
}

/* Airline ICAO: prefer the route's, else derive from the callsign prefix so
 * logos show up before the route lookup completes. */
static const char *airline_code(const aircraft_t *ac, const route_info_t *rt)
{
    if (rt != NULL && rt->callsign[0] && rt->valid && rt->airline_icao[0]) {
        return rt->airline_icao;
    }
    static char prefix[4];
    if (isalpha((unsigned char)ac->callsign[0]) &&
        isalpha((unsigned char)ac->callsign[1]) &&
        isalpha((unsigned char)ac->callsign[2])) {
        prefix[0] = toupper((unsigned char)ac->callsign[0]);
        prefix[1] = toupper((unsigned char)ac->callsign[1]);
        prefix[2] = toupper((unsigned char)ac->callsign[2]);
        prefix[3] = '\0';
        return prefix;
    }
    return NULL;
}

static void map_click_cb(lv_event_t *e)
{
    if (s_selected >= 0 && s_selected < s_shown_count) {
        const route_info_t *rt = s_shown[s_selected].route.callsign[0]
                                     ? &s_shown[s_selected].route : NULL;
        ui_map_open(&s_shown[s_selected].ac, rt);
    }
}

static void photo_click_cb(lv_event_t *e)
{
    if (s_selected >= 0 && s_selected < s_shown_count) {
        const aircraft_t *ac = &s_shown[s_selected].ac;
        ui_photo_open(ac->hex, ac->callsign[0] ? ac->callsign : ac->hex);
    }
}

static void render_list_rows(void);

/* Logos load asynchronously in a worker; repaint the affected panels as
 * soon as a batch lands instead of waiting for the next data cycle. */
static void logo_tick_cb(lv_timer_t *t)
{
    static uint32_t s_last_gen;
    uint32_t gen = logos_generation();
    if (gen == s_last_gen) {
        return;
    }
    s_last_gen = gen;
    if (s_amb != NULL) {
        return;   /* covered by the screensaver; amb_close re-renders */
    }
    render_list_rows();
    render_right();
}

static void clock_timer_cb(lv_timer_t *t)
{
    time_t now = time(NULL);
    if (now < 1600000000) {
        return;
    }
    struct tm tm;
    home_localtime(now, &tm);
    char hm[12];
    clock_fmt(hm, sizeof(hm), tm.tm_hour, tm.tm_min);
    label_set_if_changed(s_clock_label, hm);
    if (s_amb != NULL && s_amb_clock != NULL) {
        label_set_if_changed(s_amb_clock, hm);
    }
}

static void render_list_rows(void);
static const char *ship_type_word(uint8_t t);
static bool radar_view_filter(double lat, double lon, float dist_km);

static int row_of_shown(int shown_idx)
{
    for (int r = 0; r < s_list_plane_rows; r++) {
        if (s_row_plane_idx[r] == shown_idx) {
            return r;
        }
    }
    return -1;
}
static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color);

static void ship_pop_close_cb(lv_event_t *e)
{
    lv_obj_add_flag(s_ship_pop, LV_OBJ_FLAG_HIDDEN);
}

static void ship_popup_show(const ship_t *sh)
{
    if (s_ship_pop == NULL) {
        s_ship_pop = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_ship_pop, UISX(430), UISY(210));
        lv_obj_center(s_ship_pop);
        lv_obj_set_style_bg_color(s_ship_pop, COL_ROW, 0);
        lv_obj_set_style_border_color(s_ship_pop, lv_color_hex(0x4fd1c5), 0);
        lv_obj_set_style_border_width(s_ship_pop, 2, 0);
        lv_obj_set_style_radius(s_ship_pop, UISY(14), 0);
        lv_obj_set_style_pad_all(s_ship_pop, UISY(18), 0);
        lv_obj_set_style_shadow_width(s_ship_pop, 24, 0);
        lv_obj_set_style_shadow_opa(s_ship_pop, LV_OPA_40, 0);
        lv_obj_clear_flag(s_ship_pop, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_ship_pop, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_ship_pop, ship_pop_close_cb, LV_EVENT_CLICKED, NULL);

        s_ship_pop_name = make_label(s_ship_pop, UIFONT(&lv_font_montserrat_28, &lv_font_montserrat_16), COL_TEXT);
        lv_obj_align(s_ship_pop_name, LV_ALIGN_TOP_LEFT, 0, -UISY(4));
        s_ship_pop_sub = make_label(s_ship_pop, UIFONT(&font_pl_16, &font_pl_10), lv_color_hex(0x4fd1c5));
        lv_obj_align(s_ship_pop_sub, LV_ALIGN_TOP_LEFT, 0, UISY(34));
        s_ship_pop_info = make_label(s_ship_pop, UIFONT(&font_pl_16, &font_pl_10), COL_DIM);
        lv_obj_align(s_ship_pop_info, LV_ALIGN_TOP_LEFT, 0, UISY(72));
    }
    char nm[28];
    if (sh->name[0]) {
        strlcpy(nm, sh->name, sizeof(nm));
    } else {
        snprintf(nm, sizeof(nm), "MMSI %lu", (unsigned long)sh->mmsi);
    }
    lv_label_set_text(s_ship_pop_name, nm);
    char sub[64];
    if (sh->dest[0]) {
        snprintf(sub, sizeof(sub), "%s  " LV_SYMBOL_RIGHT "  %s",
                 ship_type_word(sh->stype), sh->dest);
    } else {
        strlcpy(sub, ship_type_word(sh->stype), sizeof(sub));
    }
    lv_label_set_text(s_ship_pop_sub, sub);
    char info[160];
    snprintf(info, sizeof(info),
             "%.1f kt   %d\xC2\xB0 %s   %.1f %s\n"
             "MMSI %lu\n%.4f, %.4f",
             (double)sh->sog_kt, (int)sh->cog_deg, lang_compass((int)sh->cog_deg),
             units_dist(sh->dist_km), units_dist_unit(), (unsigned long)sh->mmsi, sh->lat, sh->lon);
    lv_label_set_text(s_ship_pop_info, info);
    lv_obj_clear_flag(s_ship_pop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_ship_pop);
}

static void ship_marker_cb(lv_event_t *e)
{
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (s_marker_ships != NULL && i >= 0 && i < 40) {
        ship_popup_show(&s_marker_ships[i]);
    }
}

static void list_mode_cb(lv_event_t *e)
{
    uint16_t id = lv_btnmatrix_get_selected_btn(lv_event_get_target(e));
    if (id > 2) {
        return;
    }
    s_list_mode = (uint8_t)id;
    if (s_list_mode == 0) {
        s_sel_ship_mmsi = 0;
    }
    render_list_rows();
    render_right();
}

static void row_click_cb(lv_event_t *e)
{
    intptr_t idx = (intptr_t)lv_event_get_user_data(e);
    if (idx >= s_list_plane_rows) {
        int si = (int)(idx - s_list_plane_rows);
        if (si < s_row_ship_count) {
            s_sel_ship_mmsi = s_row_ships[si].mmsi;
            s_radar_bub_off = true;
            s_radar_ext_hex[0] = '\0';
            s_radar_apt_icao[0] = '\0';
            render_list_selection();
            if (s_view_mode != VIEW_DETAIL) {
                lv_timer_reset(s_cycle_timer);
            }
            render_right();
        }
        return;
    }
    bool was_ship = s_sel_ship_mmsi != 0;
    s_sel_ship_mmsi = 0;
    if (idx >= 0 && idx < s_list_plane_rows) {
        int next = s_row_plane_idx[idx];
        if (s_view_mode == VIEW_RADAR) {
            if (!was_ship && s_radar_ext_hex[0] == '\0' && s_radar_apt_icao[0] == '\0' &&
                next == s_selected) {
                s_radar_bub_off = !s_radar_bub_off;
            } else {
                s_radar_bub_off = false;
            }
            s_radar_ext_hex[0] = '\0';
            s_radar_apt_icao[0] = '\0';
        }
        s_selected = next;
        strlcpy(s_selected_hex, s_shown[s_selected].ac.hex, sizeof(s_selected_hex));
        render_list_selection();
        if (s_view_mode != VIEW_DETAIL) {
            lv_timer_reset(s_cycle_timer);
        }
        render_right();
    }
}

static void cycle_timer_cb(lv_timer_t *t)
{
    if (s_shown_count == 0 || settings_get()->follow_mode ||
        settings_get()->pin_nearest ||
        (settings_get()->wake_display && s_wake_ac_in_rad)) {
        return;
    }
    if (s_view_mode == VIEW_MAP && (s_emb_busy || s_emb_ready)) {
        return;   /* never jump flights while route tiles load or during 5 s world preview */
    }
    if (lv_disp_get_inactive_time(NULL) < CYCLE_HOLD_MS - 500) {
        return;   /* hold for 30 s after any manual tap/selection */
    }
    s_radar_ext_hex[0] = '\0';
    s_selected = (s_selected + 1) % s_shown_count;
    strlcpy(s_selected_hex, s_shown[s_selected].ac.hex, sizeof(s_selected_hex));
    render_list_selection();
    render_right();
    /* keep the cycled aircraft visible in the list */
    int row = row_of_shown(s_selected);
    if (row >= 0) {
        lv_obj_scroll_to_view(s_list_rows[row], LV_ANIM_ON);
    }
}

static void emb_release(void);

static int view_step(int from, int dir);

static void apply_view(int mode)
{
    int prev = s_view_mode;
    s_view_mode = mode % VIEW_COUNT;
    if (prev == VIEW_MAP && s_view_mode != VIEW_MAP) {
        emb_release();
    }

    lv_obj_add_flag(s_detail_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_map_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_radar_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_stats_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN);
    if (s_retro_timer != NULL && (s_amb == NULL || !s_amb_retro)) {
        lv_timer_pause(s_retro_timer);   /* resumed below when retro shows */
    }

    switch (s_view_mode) {
    case VIEW_MAP:
        lv_obj_clear_flag(s_map_panel, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_mode_btn_label, LV_SYMBOL_GPS);   /* next: radar */
        lv_timer_set_period(s_cycle_timer, CYCLE_MAP_MS);
        lv_timer_resume(s_cycle_timer);
        lv_timer_reset(s_cycle_timer);
        break;
    case VIEW_RADAR:
        s_radar_bub_off = true;
        s_radar_ext_hex[0] = '\0';
        s_radar_apt_icao[0] = '\0';
        lv_obj_clear_flag(s_radar_panel, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_mode_btn_label, LV_SYMBOL_BARS);  /* next: stats */
        lv_timer_set_period(s_cycle_timer, CYCLE_MS);
        lv_timer_resume(s_cycle_timer);
        lv_timer_reset(s_cycle_timer);
        break;
    case VIEW_STATS:
        lv_obj_clear_flag(s_stats_panel, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_mode_btn_label, LV_SYMBOL_EYE_OPEN);  /* next: retro */
        lv_timer_pause(s_cycle_timer);
        break;
    case VIEW_RETRO:
        lv_obj_clear_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN);
        if (s_retro_timer != NULL) {
            lv_timer_resume(s_retro_timer);
        }
        lv_label_set_text(s_mode_btn_label, LV_SYMBOL_LIST);  /* next: detail */
        lv_timer_pause(s_cycle_timer);
        break;
    default:
        lv_obj_clear_flag(s_detail_panel, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_mode_btn_label, LV_SYMBOL_LOOP);  /* next: auto map */
        lv_timer_pause(s_cycle_timer);
        break;
    }
    /* the button shows where the next press goes, skipped views included */
    static const char *const k_view_icon[VIEW_COUNT] = {
        LV_SYMBOL_LIST, LV_SYMBOL_LOOP, LV_SYMBOL_GPS, LV_SYMBOL_BARS, LV_SYMBOL_EYE_OPEN
    };
    lv_label_set_text(s_mode_btn_label, k_view_icon[view_step(s_view_mode, 1)]);
    render_right();
}

/* #63: the header button (and next/prev_view) only visits the views
 * picked in settings; an empty pick means all of them. */
static bool view_in_cycle(int v)
{
    uint8_t m = settings_get()->view_mask & 0x1F;
    return m == 0 || (m & (1u << v));
}

static int view_step(int from, int dir)
{
    for (int i = 1; i <= VIEW_COUNT; i++) {
        int v = ((from + dir * i) % VIEW_COUNT + VIEW_COUNT) % VIEW_COUNT;
        if (view_in_cycle(v)) {
            return v;
        }
    }
    return from;
}

static void mode_click_cb(lv_event_t *e)
{
    apply_view(view_step(s_view_mode, 1));
}

void ui_set_list_mode(int mode)
{
    if (mode >= 0 && mode <= 2) {
        s_list_mode = (uint8_t)mode;
        if (s_list_mode_btnm != NULL) {
            lv_btnmatrix_set_btn_ctrl(s_list_mode_btnm, (uint16_t)mode,
                                      LV_BTNMATRIX_CTRL_CHECKED);
        }
        render_list_rows();
        render_right();
    }
}

static void emb_release(void)
{
    /* The route-map canvas is allocated once at boot and has to stay:
     * nothing reallocates it, so freeing it here left the route map
     * blank for the rest of the session after the first time the view
     * was left (#69). Only forget what it shows. */
    if (s_emb_reveal_timer != NULL) {
        lv_timer_pause(s_emb_reveal_timer);
    }
    s_emb_ready = false;
    if (!s_emb_busy) {
        s_emb_view_ok = false;
        s_emb_key[0] = '\0';
    }
}

void ui_set_view(int mode)
{
    /* 5 and 6 are screenshot helpers for the desktop build: overlays that
     * normally need a tap (route map / photo of the selected flight) */
    if (mode == 5 || mode == 6) {
        if (s_selected >= 0 && s_selected < s_shown_count) {
            const shown_flight_t *sf = &s_shown[s_selected];
            const route_info_t *rt =
                sf->route.callsign[0] && sf->route.valid ? &sf->route : NULL;
            if (mode == 5) {
                ui_map_open(&sf->ac, rt);
            } else {
                ui_photo_open(sf->ac.hex, sf->ac.callsign);
            }
        }
        return;
    }
    apply_view(mode);
}

/* skip the realloc + invalidate when a cyclic update rewrites the same text */
static void label_set_if_changed(lv_obj_t *l, const char *txt)
{
    if (strcmp(lv_label_get_text(l), txt) != 0) {
        lv_label_set_text(l, txt);
    }
}

/* LVGL 8 style writes and lv_img_set_src have no old-value compare, so an
 * unconditional call invalidates (and repaints) even when nothing changed.
 * Reading the current value back is far cheaper than a needless redraw. */
static void text_color_if_changed(lv_obj_t *o, lv_color_t c)
{
    if (lv_obj_get_style_text_color(o, 0).full != c.full) {
        lv_obj_set_style_text_color(o, c, 0);
    }
}

static void img_recolor_if_changed(lv_obj_t *o, lv_color_t c)
{
    if (lv_obj_get_style_img_recolor(o, 0).full != c.full) {
        lv_obj_set_style_img_recolor(o, c, 0);
    }
}

static void img_src_if_changed(lv_obj_t *o, const void *src)
{
    if (lv_img_get_src(o) != src) {
        lv_img_set_src(o, src);
    }
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, "");
    return l;
}

static lv_obj_t *make_panel(lv_obj_t *parent)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_style_bg_color(p, COL_PANEL, 0);
    lv_obj_set_style_border_width(p, 0, 0);
    lv_obj_set_style_radius(p, 0, 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    return p;
}

/* Basemap credit line; RainViewer joins it when the rain layer is on. */
static const char *map_attribution(void)
{
    static char buf[72];
    snprintf(buf, sizeof(buf), "%s%s", tilemap_source_credit(),
             settings_get()->rain_overlay ? " \xC2\xB7 \xC2\xA9 RainViewer" : "");
    return buf;
}

/* List marker color per aircraft class (liner keeps the accent). */
static lv_color_t class_color(flight_class_t fc)
{
    switch (fc) {
    case FCLS_MIL:   return lv_color_hex(0xff6b6b);
    case FCLS_HELI:  return lv_color_hex(0xffa94d);
    case FCLS_SMALL: return lv_color_hex(0x39d98a);
    case FCLS_OTHER: return COL_DIM;
    default:         return COL_ACCENT;
    }
}

static void amb_show(void);

static void clock_click_cb(lv_event_t *e)
{
    (void)e;
    amb_show();
}

static void build_header(lv_obj_t *scr)
{
    lv_obj_t *hdr = make_panel(scr);
    lv_obj_set_size(hdr, SCR_W, HEADER_H);
    lv_obj_set_pos(hdr, 0, 0);

    s_weather_label = make_label(hdr, UIFONT(&font_pl_20, &font_pl_12), COL_ACCENT);
    lv_obj_set_width(s_weather_label, UISX(340));
    lv_label_set_long_mode(s_weather_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_weather_label, LV_SYMBOL_GPS " esp32flight");
    lv_obj_align(s_weather_label, LV_ALIGN_LEFT_MID, UISX(14), 0);

    s_clock_label = make_label(hdr, UIFONT(&font_pl_20, &font_pl_12), COL_TEXT);
    /* dead center: offset +60 collided with the status label on busy
     * headers (#33, clock painted over the city name) */
    lv_obj_align(s_clock_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(s_clock_label, "");
    /* tap the clock to start the screensaver right away */
    lv_obj_add_flag(s_clock_label, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_clock_label, UISY(14));
    lv_obj_add_event_cb(s_clock_label, clock_click_cb, LV_EVENT_CLICKED, NULL);

    s_status_label = make_label(hdr, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_obj_set_width(s_status_label, UISX(230));
    lv_label_set_long_mode(s_status_label, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_status_label, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(s_status_label, LV_ALIGN_RIGHT_MID, -UISX(122), 0);
    lv_label_set_text(s_status_label, "...");

    lv_obj_t *gear = lv_btn_create(hdr);
    lv_obj_set_size(gear, UISX(46), UISY(36));
    lv_obj_align(gear, LV_ALIGN_RIGHT_MID, -UISX(10), 0);
    lv_obj_set_style_bg_color(gear, COL_ROW, 0);
    lv_obj_add_event_cb(gear, settings_click_cb, LV_EVENT_CLICKED, NULL);
    s_gear_label = make_label(gear, UIFONT(&lv_font_montserrat_16, &lv_font_montserrat_10), COL_TEXT);
    lv_label_set_text(s_gear_label, LV_SYMBOL_SETTINGS);
    lv_obj_center(s_gear_label);

    lv_obj_t *mode = lv_btn_create(hdr);
    lv_obj_set_size(mode, UISX(46), UISY(36));
    lv_obj_align(mode, LV_ALIGN_RIGHT_MID, -UISX(62), 0);
    lv_obj_set_style_bg_color(mode, COL_ROW, 0);
    lv_obj_add_event_cb(mode, mode_click_cb, LV_EVENT_CLICKED, NULL);
    s_mode_btn_label = make_label(mode, UIFONT(&lv_font_montserrat_16, &lv_font_montserrat_10), COL_TEXT);
    lv_label_set_text(s_mode_btn_label, LV_SYMBOL_LOOP);
    lv_obj_center(s_mode_btn_label);
}

static void build_list(lv_obj_t *scr)
{
    s_list_panel = make_panel(scr);
    lv_obj_set_size(s_list_panel, LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(s_list_panel, 0, HEADER_H);
    lv_obj_set_style_bg_color(s_list_panel, COL_BG, 0);
    lv_obj_set_style_pad_all(s_list_panel, UISY(8), 0);
    lv_obj_set_style_pad_row(s_list_panel, UISY(6), 0);
    lv_obj_set_flex_flow(s_list_panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_add_flag(s_list_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_list_panel, LV_DIR_VER);

    static const char *lm_map[4];
    lm_map[0] = L()->lm_planes;
    lm_map[1] = L()->lm_ships;
    lm_map[2] = L()->lm_all;
    lm_map[3] = "";
    s_list_mode_btnm = lv_btnmatrix_create(s_list_panel);
    lv_btnmatrix_set_map(s_list_mode_btnm, lm_map);
    lv_btnmatrix_set_one_checked(s_list_mode_btnm, true);
    lv_btnmatrix_set_btn_ctrl_all(s_list_mode_btnm, LV_BTNMATRIX_CTRL_CHECKABLE);
    lv_btnmatrix_set_btn_ctrl(s_list_mode_btnm, 0, LV_BTNMATRIX_CTRL_CHECKED);
    lv_obj_set_size(s_list_mode_btnm, LIST_W - UISX(16) - UISX(8), UISY(40));
    lv_obj_set_style_bg_opa(s_list_mode_btnm, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_list_mode_btnm, 0, 0);
    lv_obj_set_style_pad_all(s_list_mode_btnm, 0, 0);
    lv_obj_set_style_pad_gap(s_list_mode_btnm, UISY(4), 0);
    lv_obj_set_style_bg_color(s_list_mode_btnm, COL_ROW, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_list_mode_btnm, COL_DIM, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_list_mode_btnm, COL_ACCENT,
                              LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(s_list_mode_btnm, COL_BG,
                                LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_radius(s_list_mode_btnm, UISY(8), LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_list_mode_btnm, UIFONT(&font_pl_14, &font_pl_8), LV_PART_ITEMS);
    lv_obj_add_event_cb(s_list_mode_btnm, list_mode_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_flag(s_list_mode_btnm, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < MAX_SHOWN; i++) {
        lv_obj_t *row = lv_obj_create(s_list_panel);
        lv_obj_set_size(row, LIST_W - UISX(16) - UISX(8), UISY(68));
        lv_obj_set_style_bg_color(row, COL_ROW, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, UISY(8), 0);
        lv_obj_set_style_pad_all(row, UISY(8), 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *cs = make_label(row, UIFONT(&lv_font_montserrat_20, &lv_font_montserrat_12), COL_TEXT);
        lv_obj_align(cs, LV_ALIGN_TOP_LEFT, UISX(48), -2);
        lv_obj_t *type = make_label(row, UIFONT(&lv_font_montserrat_14, &lv_font_montserrat_8), COL_ACCENT);
        lv_obj_align(type, LV_ALIGN_TOP_RIGHT, 0, -2);
        lv_obj_t *info = make_label(row, UIFONT(&lv_font_montserrat_12, &lv_font_montserrat_8), COL_DIM);
        lv_obj_align(info, LV_ALIGN_BOTTOM_LEFT, UISX(48), 2);

        lv_obj_t *route = make_label(row, UIFONT(&lv_font_montserrat_12, &lv_font_montserrat_8), COL_DIM);
        lv_obj_align(route, LV_ALIGN_TOP_RIGHT, 0, UISY(17));

        /* chip border and rounded corners are baked into the PNG assets */
        lv_obj_t *logo = lv_img_create(row);
        lv_img_set_pivot(logo, 0, 0);
        lv_img_set_zoom(logo, 256 * UISY(40) / 90);
        lv_img_set_size_mode(logo, LV_IMG_SIZE_MODE_REAL);
        lv_obj_align(logo, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_add_flag(logo, LV_OBJ_FLAG_HIDDEN);

        lv_obj_add_flag(row, LV_OBJ_FLAG_HIDDEN);
        s_list_rows[i] = row;
    }
}

static lv_obj_t *make_stat(lv_obj_t *parent, int col, int row, const char *name, lv_obj_t **val_out)
{
    lv_obj_t *box = lv_obj_create(parent);
    int cw = (DTL_W + 10) / 3;         /* 156 on the device */
    lv_obj_set_size(box, cw - UISX(10), s_big ? UISY(76) : UISY(56));
    lv_obj_set_pos(box, col * cw, row * (s_big ? UISY(88) : UISY(64)));
    lv_obj_set_style_bg_color(box, COL_ROW, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_radius(box, UISY(8), 0);
    lv_obj_set_style_pad_all(box, UISY(8), 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *n = make_label(box, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_label_set_text(n, name);
    lv_obj_align(n, LV_ALIGN_TOP_LEFT, 0, -UISY(4));

    *val_out = make_label(box, s_f_val, COL_TEXT);
    lv_obj_align(*val_out, LV_ALIGN_BOTTOM_LEFT, 0, 2);
    return box;
}

/* The bundled world map is authored for the 800x480 boards; on larger panels
   it is zoomed up to fill the map area (exactly 1.0 on the original boards). */
static float emb_world_scale(void)
{
    float kx = (float)EMB_MAP_W / EMB_BASE_W;
    float ky = (float)EMB_MAP_H / EMB_BASE_H;
    return kx < ky ? kx : ky;
}

static void project_emb(double lat, double lon, lv_coord_t *x, lv_coord_t *y)
{
    if (s_emb_view_ok) {
        int xx, yy;
        tilemap_project(&s_emb_view, lat, lon, &xx, &yy);
        /* render space -> panel space (identity on 800x480) */
        *x = (lv_coord_t)(EMB_MAP_W / 2 + (xx - EMB_RENDER_W / 2) * EMB_K);
        *y = (lv_coord_t)(EMB_MAP_H / 2 + (yy - EMB_RENDER_H / 2) * EMB_K);
        return;
    }
    float k = emb_world_scale();
    *x = (lv_coord_t)(EMB_MAP_W / 2 + ((lon + 180.0) / 360.0 - 0.5) * EMB_BASE_W * k);
    *y = (lv_coord_t)(EMB_MAP_H / 2 + ((90.0 - lat) / 180.0 - 0.5) * EMB_BASE_H * k);
}

/* Cross-canvas compose instead of a dedicated scratch buffer: the radar
 * and the ambient screensaver are never visible at the same time, so
 * whichever is hidden lends its canvas as the compose target and the
 * finished frame is copied under the LVGL lock. When the borrowed canvas
 * is the ambient's, its kept frame is invalidated first (the next
 * screensaver entry re-renders from the flash tile cache in a moment).
 * This freed a full-screen buffer - the difference between the 7B
 * fitting its memory budget and not. Renders already serialize on the
 * tilemap mutex, so one borrow at a time is guaranteed. */
static bool s_amb_lent;   /* the full-screen route map shows from it */

static uint16_t *amb_canvas_borrow(void)
{
    if (s_amb != NULL || s_amb_tiles == NULL || s_amb_lent) {
        return NULL;   /* screensaver on screen, no canvas, or lent out */
    }
    s_amb_view_ok = false;   /* kept frame is about to be scribbled over */
    s_amb_key[0] = '\0';
    return s_amb_tiles;
}

/* Longer loan for the full-screen route map, which displays straight
 * from the canvas while it is open. It used to malloc its own 640 KB
 * (1 MB on the 7B) next to a decoded 640 KB world map: on 0.4.9 S3
 * boards neither fit any more and the route map stayed blank. Called
 * from the tile worker (no other render can hold a borrow then) with
 * the LVGL lock held. ESP32-P4 boards have the room for their own. */
uint16_t *ui_amb_canvas_lend(size_t bytes)
{
#ifdef CONFIG_IDF_TARGET_ESP32P4
    (void)bytes;
    return NULL;
#else
    if (bytes > (size_t)AMB_RENDER_W * AMB_RENDER_H * 2 || s_amb_busy) {
        return NULL;
    }
    uint16_t *buf = amb_canvas_borrow();
    if (buf != NULL) {
        s_amb_lent = true;
    }
    return buf;
#endif
}

void ui_amb_canvas_return(void)
{
    s_amb_lent = false;
}

static void emb_reveal_apply(void)
{
    if (!s_emb_ready || s_emb_tiles == NULL) {
        return;
    }
    s_emb_ready = false;
    if (s_emb_reveal_timer != NULL) {
        lv_timer_pause(s_emb_reveal_timer);
    }
    if (strcmp(s_emb_pending_key, s_emb_want_key) != 0) {
        return;
    }
    s_emb_view = s_emb_pending_view;
    s_emb_view_ok = true;
    strlcpy(s_emb_key, s_emb_pending_key, sizeof(s_emb_key));
    /* partial render (offline blip): keep it, retry in 20 s */
    s_emb_missing = s_emb_view.missing;
    s_emb_partial_ms = s_emb_view.missing > 0 ? esp_timer_get_time() / 1000 : 0;
    s_emb_tiles_dsc.header.always_zero = 0;
    s_emb_tiles_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_emb_tiles_dsc.header.w = EMB_RENDER_W;
    s_emb_tiles_dsc.header.h = EMB_RENDER_H;
    s_emb_tiles_dsc.data = (const uint8_t *)s_emb_tiles;
    s_emb_tiles_dsc.data_size = (size_t)EMB_RENDER_W * EMB_RENDER_H * 2;
    lv_img_set_src(s_emb_img, &s_emb_tiles_dsc);
    if (EMB_MAP_W > EMB_RENDER_W) {
        lv_img_set_zoom(s_emb_img, (uint16_t)(EMB_K * 256.0f + 0.5f));
        lv_obj_set_pos(s_emb_img, EMB_MAP_W / 2 - EMB_RENDER_W / 2,
                       EMB_MAP_H / 2 - EMB_RENDER_H / 2);
    } else {
        lv_img_set_zoom(s_emb_img, LV_IMG_ZOOM_NONE);
        lv_obj_set_pos(s_emb_img, 0, 0);
    }
    lv_obj_invalidate(s_emb_img);
    if (s_view_mode == VIEW_MAP) {
        if (s_cycle_timer != NULL) {
            /* 10 s dwell on the zoomed route/rain map starts once revealed */
            lv_timer_reset(s_cycle_timer);
        }
        render_map_panel();
    }
}

static void emb_reveal_cb(lv_timer_t *t)
{
    lv_timer_pause(t);
    if (s_view_mode == VIEW_MAP) {
        emb_reveal_apply();
    }
}

static void emb_tiles_job(void)
{
    char key[24];
    double b[4];
    uint16_t *scratch = NULL;
    bool in_place = false;
    if (lvgl_port_lock(-1)) {
        strlcpy(key, s_emb_want_key, sizeof(key));
        memcpy(b, s_emb_bbox, sizeof(b));
        scratch = amb_canvas_borrow();
        in_place = scratch == NULL;
        if (in_place) {
            scratch = s_emb_tiles;
        }
        lvgl_port_unlock();
    } else {
        s_emb_busy = false;
        return;
    }

    tile_view_t view;
    bool ok = scratch != NULL &&
              tilemap_render(scratch, EMB_RENDER_W, EMB_RENDER_H,
                             b[0], b[1], b[2], b[3], &view);

    if (lvgl_port_lock(-1)) {
        bool stale = strcmp(key, s_emb_want_key) != 0;
        if (ok && !stale) {
            if (s_emb_view_ok && strcmp(key, s_emb_key) == 0 &&
                view.missing > s_emb_missing) {
                s_emb_partial_ms = esp_timer_get_time() / 1000;   /* retry later */
                ok = false;   /* keep the more complete frame on screen */
            }
            ok = ok && s_emb_tiles != NULL;   /* boot-allocated */
        } else {
            ok = false;
        }
        if (!ok && in_place) {
            s_emb_view_ok = false;   /* canvas already overwritten: re-render */
            s_emb_key[0] = '\0';
        }
        if (ok) {
            if (!in_place) {
                memcpy(s_emb_tiles, scratch, (size_t)EMB_RENDER_W * EMB_RENDER_H * 2);
            }
            s_emb_pending_view = view;
            strlcpy(s_emb_pending_key, key, sizeof(s_emb_pending_key));
            s_emb_ready = true;
        }
        s_emb_busy = false;
        if (s_view_mode == VIEW_MAP) {
            if (ok) {
                int64_t elapsed = esp_timer_get_time() / 1000 - s_emb_world_ms;
                if (elapsed >= EMB_WORLD_MS || s_emb_reveal_timer == NULL) {
                    emb_reveal_apply();
                } else {
                    lv_timer_set_period(s_emb_reveal_timer, (uint32_t)(EMB_WORLD_MS - elapsed));
                    lv_timer_reset(s_emb_reveal_timer);
                    lv_timer_resume(s_emb_reveal_timer);
                }
            } else if (stale) {
                render_map_panel();
            }
        }
        lvgl_port_unlock();
    } else {
        s_emb_busy = false;
    }
}

/* Kick off (or keep) the tile view for the currently selected flight. */
static void emb_tiles_want(const aircraft_t *ac, const route_info_t *rt)
{
    char key[24];
    if (rt != NULL) {
        snprintf(key, sizeof(key), "%s-%s", rt->origin.icao, rt->destination.icao);
    } else {
        snprintf(key, sizeof(key), "@%s", ac->hex);
    }
    bool emb_stale = s_emb_partial_ms != 0 &&
                     esp_timer_get_time() / 1000 - s_emb_partial_ms > 20000;
    if (!s_emb_busy && s_emb_view_ok && strcmp(key, s_emb_key) == 0 && !emb_stale) {
        return;
    }
    if ((s_emb_busy || s_emb_ready) && strcmp(key, s_emb_want_key) == 0) {
        return;
    }

    /* show bundled world map for 5 s while zoomed route/rain tiles load */
    if (s_emb_reveal_timer != NULL) {
        lv_timer_pause(s_emb_reveal_timer);
    }
    s_emb_ready = false;
    s_emb_view_ok = false;
    s_emb_world_ms = esp_timer_get_time() / 1000;
    const lv_img_dsc_t *fallback = ui_map_get_image_small();
    if (fallback != NULL) {
        lv_img_set_src(s_emb_img, fallback);
        lv_img_set_zoom(s_emb_img, (uint16_t)(emb_world_scale() * 256.0f + 0.5f));
        lv_obj_set_pos(s_emb_img, (EMB_MAP_W - EMB_BASE_W) / 2,
                                 (EMB_MAP_H - EMB_BASE_H) / 2);
    }

    double latmin, latmax, lonmin, lonmax;
    if (rt != NULL) {
        latmin = latmax = rt->origin.lat;
        lonmin = lonmax = rt->origin.lon;
        double lats[2] = { rt->destination.lat, ac->has_pos ? ac->lat : rt->destination.lat };
        double lons[2] = { rt->destination.lon, ac->has_pos ? ac->lon : rt->destination.lon };
        for (int i = 0; i < 2; i++) {
            /* Pacific routes: keep longitudes on one continuous axis */
            lons[i] = geo_lon_unwrap(rt->origin.lon, lons[i]);
            if (lats[i] < latmin) latmin = lats[i];
            if (lats[i] > latmax) latmax = lats[i];
            if (lons[i] < lonmin) lonmin = lons[i];
            if (lons[i] > lonmax) lonmax = lons[i];
        }
    } else if (ac->has_pos) {
        latmin = ac->lat - 1.0;
        latmax = ac->lat + 1.0;
        lonmin = ac->lon - 2.0;
        lonmax = ac->lon + 2.0;
    } else {
        return;
    }
    double mlat = (latmax - latmin) * 0.2 + 0.4;
    double mlon = (lonmax - lonmin) * 0.2 + 0.8;
    s_emb_bbox[0] = latmin - mlat;
    s_emb_bbox[1] = latmax + mlat;
    s_emb_bbox[2] = lonmin - mlon;
    s_emb_bbox[3] = lonmax + mlon;

    strlcpy(s_emb_want_key, key, sizeof(s_emb_want_key));
    if (!s_emb_busy) {
        s_emb_busy = true;
        if (!tilemap_worker_submit(emb_tiles_job)) {
            ESP_LOGE(TAG, "emb tiles: worker queue full");
            s_emb_busy = false;
        }
    }
}

/* Rotatable plane sprite, tinted by altitude at render time */
static lv_obj_t *plane_img(lv_obj_t *parent)
{
    lv_obj_t *im = lv_img_create(parent);
    lv_img_set_src(im, &img_plane);
    lv_img_set_zoom(im, UIZOOM(256));
    lv_obj_set_style_img_recolor_opa(im, LV_OPA_COVER, 0);
    lv_obj_clear_flag(im, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(im, LV_OBJ_FLAG_HIDDEN);
    return im;
}

static lv_obj_t *emb_marker(lv_obj_t *parent, int d, lv_color_t color)
{
    lv_obj_t *m = lv_obj_create(parent);
    lv_obj_set_size(m, d, d);
    lv_obj_set_style_radius(m, d / 2, 0);
    lv_obj_set_style_bg_color(m, color, 0);
    lv_obj_set_style_border_width(m, 1, 0);
    lv_obj_set_style_border_color(m, COL_BG, 0);
    lv_obj_clear_flag(m, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(m, LV_OBJ_FLAG_HIDDEN);
    return m;
}

static void build_map_panel(lv_obj_t *scr)
{
    s_map_panel = make_panel(scr);
    lv_obj_set_size(s_map_panel, SCR_W - LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(s_map_panel, LIST_W, HEADER_H);
    lv_obj_add_flag(s_map_panel, LV_OBJ_FLAG_HIDDEN);

    /* Bundled 490x245 world map as the instant/offline base; a worker task
     * upgrades it to a CARTO tile view zoomed to the route. */
    s_emb_img = lv_img_create(s_map_panel);
    const lv_img_dsc_t *map = ui_map_get_image_small();
    if (map != NULL) {
        lv_img_set_src(s_emb_img, map);
        lv_img_set_zoom(s_emb_img, (uint16_t)(emb_world_scale() * 256.0f + 0.5f));
    }
    lv_obj_set_pos(s_emb_img, (EMB_MAP_W - EMB_BASE_W) / 2,
                             (EMB_MAP_H - EMB_BASE_H) / 2);

    s_emb_trail_gfx.pts = s_emb_trail_pts;
    s_emb_trail_gfx.alt_hft = s_emb_trail_alt;
    s_emb_trail = trail_gfx_create(s_map_panel, &s_emb_trail_gfx);

    s_emb_line = lv_line_create(s_map_panel);
    lv_obj_set_style_line_width(s_emb_line, 2, 0);
    lv_obj_set_style_line_color(s_emb_line, COL_ACCENT, 0);
    lv_obj_set_style_line_rounded(s_emb_line, true, 0);
    lv_obj_add_flag(s_emb_line, LV_OBJ_FLAG_HIDDEN);

    s_emb_line2 = lv_line_create(s_map_panel);
    lv_obj_set_style_line_width(s_emb_line2, 2, 0);
    lv_obj_set_style_line_color(s_emb_line2, COL_ACCENT, 0);
    lv_obj_set_style_line_rounded(s_emb_line2, true, 0);
    lv_obj_add_flag(s_emb_line2, LV_OBJ_FLAG_HIDDEN);

    s_emb_orig = emb_marker(s_map_panel, 10, lv_color_hex(0x39d98a));
    s_emb_dest = emb_marker(s_map_panel, 10, lv_color_hex(0xff6b6b));
    s_emb_plane = plane_img(s_map_panel);

    /* tap the map to open the full-screen route map */
    lv_obj_t *tap = lv_obj_create(s_map_panel);
    lv_obj_set_size(tap, EMB_MAP_W, EMB_MAP_H);
    lv_obj_set_pos(tap, 0, 0);
    lv_obj_set_style_bg_opa(tap, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(tap, 0, 0);
    lv_obj_clear_flag(tap, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(tap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(tap, map_click_cb, LV_EVENT_CLICKED, NULL);

    /* Info bubble under the map */
    lv_obj_t *bubble = lv_obj_create(s_map_panel);
    lv_obj_set_size(bubble, SCR_W - LIST_W - UISX(20), SCR_H - HEADER_H - EMB_MAP_H - UISY(18));
    lv_obj_set_pos(bubble, UISX(10), EMB_MAP_H + UISY(8));
    lv_obj_set_style_bg_color(bubble, COL_ROW, 0);
    lv_obj_set_style_border_width(bubble, 0, 0);
    lv_obj_set_style_radius(bubble, UISY(12), 0);
    lv_obj_set_style_pad_all(bubble, UISY(12), 0);
    lv_obj_clear_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

    s_mb_logo = lv_img_create(bubble);
    lv_img_set_pivot(s_mb_logo, 0, 0);
    lv_img_set_zoom(s_mb_logo, 256 * UISY(48) / 90);
    lv_img_set_size_mode(s_mb_logo, LV_IMG_SIZE_MODE_REAL);
    lv_obj_set_pos(s_mb_logo, 0, 0);
    lv_obj_add_flag(s_mb_logo, LV_OBJ_FLAG_HIDDEN);

    s_mb_callsign = make_label(bubble, UIFONT(&lv_font_montserrat_24, &lv_font_montserrat_14), COL_TEXT);
    lv_obj_set_pos(s_mb_callsign, UISX(60), 0);
    s_mb_type = make_label(bubble, UIFONT(&font_pl_14, &font_pl_8), COL_ACCENT);
    lv_obj_set_pos(s_mb_type, UISX(60), UISY(30));

    s_mb_route = make_label(bubble, UIFONT(&font_pl_16, &font_pl_10), COL_TEXT);
    lv_obj_set_pos(s_mb_route, 0, UISY(58));
    lv_obj_set_width(s_mb_route, SCR_W - LIST_W - UISX(20) - UISX(24));
    lv_label_set_long_mode(s_mb_route, LV_LABEL_LONG_DOT);

    s_mb_bar = lv_bar_create(bubble);
    lv_obj_set_size(s_mb_bar, SCR_W - LIST_W - UISX(20) - UISX(24), UISY(8));
    lv_obj_set_pos(s_mb_bar, 0, UISY(90));
    lv_bar_set_range(s_mb_bar, 0, 100);
    lv_obj_set_style_bg_color(s_mb_bar, COL_PANEL, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_mb_bar, COL_ACCENT, LV_PART_INDICATOR);

    s_mb_stats = make_label(bubble, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_obj_set_pos(s_mb_stats, 0, UISY(106));
}

static void render_map_panel(void)
{
    if (s_selected < 0 || s_selected >= s_shown_count) {
        lv_obj_add_flag(s_emb_line, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_emb_orig, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_emb_dest, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_emb_plane, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_mb_logo, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_mb_callsign, "");
        lv_label_set_text(s_mb_type, "");
        lv_label_set_text(s_mb_route, L()->waiting_aircraft);
        lv_label_set_text(s_mb_stats, "");
        lv_bar_set_value(s_mb_bar, 0, LV_ANIM_OFF);
        return;
    }

    const aircraft_t *ac = &s_shown[s_selected].ac;
    const route_info_t *rt = s_shown[s_selected].route.callsign[0] && s_shown[s_selected].route.valid
                                 ? &s_shown[s_selected].route : NULL;
    lv_coord_t x, y;

    emb_tiles_want(ac, rt);

    /* breadcrumb trail of the selected aircraft (FR24 altitude gradient) */
    static float tlat[TRAIL_LEN], tlon[TRAIL_LEN];
    int tn = trails_get_alt(ac->hex, tlat, tlon, s_emb_trail_alt, TRAIL_LEN);
    int en = 0;
    for (int k = 0; k < tn; k++) {
        project_emb(tlat[k], tlon[k], &x, &y);
        if (en > 0 && abs(x - s_emb_trail_pts[en - 1].x) > EMB_MAP_W / 2) {
            en = 0;
        }
        s_emb_trail_pts[en].x = x;
        s_emb_trail_pts[en].y = y;
        s_emb_trail_alt[en] = s_emb_trail_alt[k];
        en++;
    }
    trail_gfx_update(s_emb_trail, &s_emb_trail_gfx, (uint8_t)en, 3, LV_OPA_COVER);

    if (rt != NULL) {
        double glat[33], glon[33];
        int split = 33;
        for (int i = 0; i < 33; i++) {
            geo_gc_point(rt->origin.lat, rt->origin.lon,
                         rt->destination.lat, rt->destination.lon,
                         (double)i / 32.0, &glat[i], &glon[i]);
            if (i > 0 && split == 33 && fabs(glon[i] - glon[i - 1]) > 180.0) {
                split = i;   /* the path crosses the antimeridian here */
            }
            project_emb(glat[i], glon[i], &x, &y);
            s_emb_pts[i].x = x;
            s_emb_pts[i].y = y;
        }
        lv_line_set_points(s_emb_line, s_emb_pts, split);
        lv_obj_clear_flag(s_emb_line, LV_OBJ_FLAG_HIDDEN);
        if (split < 33) {
            lv_line_set_points(s_emb_line2, &s_emb_pts[split], 33 - split);
            lv_obj_clear_flag(s_emb_line2, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_emb_line2, LV_OBJ_FLAG_HIDDEN);
        }

        project_emb(rt->origin.lat, rt->origin.lon, &x, &y);
        lv_obj_set_pos(s_emb_orig, x - UISX(5), y - UISY(5));
        lv_obj_clear_flag(s_emb_orig, LV_OBJ_FLAG_HIDDEN);
        project_emb(rt->destination.lat, rt->destination.lon, &x, &y);
        lv_obj_set_pos(s_emb_dest, x - UISX(5), y - UISY(5));
        lv_obj_clear_flag(s_emb_dest, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_emb_line, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_emb_orig, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_emb_dest, LV_OBJ_FLAG_HIDDEN);
    }

    if (ac->has_pos) {
        double plat = ac->lat, plon = ac->lon;
        float ptrk = ac->track_deg;
        int mi = motion_find_hex(ac->hex);
        if (mi >= 0) {
            motion_get_pos(mi, &plat, &plon, &ptrk);
        }
        project_emb(plat, plon, &x, &y);
        obj_set_pos_if_changed(s_emb_plane, x - 14, y - 14);   /* UIZOOM keeps the 28px box */
        lv_img_set_src(s_emb_plane, class_sprite(flight_sprite(ac)));
        img_set_angle_if_changed(s_emb_plane, (int16_t)(ptrk * 10));
        img_recolor_if_changed(s_emb_plane,
                               alt_color(ac->alt_baro_ft, ac->on_ground));
        lv_obj_clear_flag(s_emb_plane, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_emb_plane, LV_OBJ_FLAG_HIDDEN);
    }

    lv_label_set_text(s_mb_callsign, ac->callsign[0] ? ac->callsign : ac->hex);
    const char *airline = s_shown[s_selected].airline;
    if (airline[0]) {
        lv_label_set_text_fmt(s_mb_type, "%s  -  %s", airline,
                              ac->type_desc[0] ? ac->type_desc : ac->type_icao);
    } else {
        lv_label_set_text(s_mb_type, ac->type_desc[0] ? ac->type_desc : ac->type_icao);
    }

    const char *code = airline_code(ac, rt);
    const lv_img_dsc_t *logo = code ? logos_get(code) : NULL;
    if (logo != NULL) {
        lv_img_set_src(s_mb_logo, logo);
        lv_obj_clear_flag(s_mb_logo, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_mb_logo, LV_OBJ_FLAG_HIDDEN);
    }

    char buf[128];
    if (rt != NULL) {
        double prog = geo_progress(rt->origin.lat, rt->origin.lon,
                                   rt->destination.lat, rt->destination.lon,
                                   ac->lat, ac->lon);
        snprintf(buf, sizeof(buf), "%s (%s) " LV_SYMBOL_RIGHT " %s (%s)",
                 rt->origin.city[0] ? rt->origin.city : rt->origin.icao,
                 rt->origin.iata[0] ? rt->origin.iata : rt->origin.icao,
                 rt->destination.city[0] ? rt->destination.city : rt->destination.icao,
                 rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao);
        lv_label_set_text(s_mb_route, buf);
        lv_bar_set_value(s_mb_bar, (int)(prog * 100.0), LV_ANIM_OFF);
        double remaining = geo_haversine_km(ac->lat, ac->lon,
                                            rt->destination.lat, rt->destination.lon);
        char eta[40];
        format_eta(eta, sizeof(eta), remaining, ac->gs_kts);
        char ua[20], us[20];
        snprintf(buf, sizeof(buf), "%s   %s   %d%%, %.0f %s to go   %s",
                 units_alt(ac->alt_baro_ft, ua, sizeof(ua)),
                 units_speed(ac->gs_kts, us, sizeof(us)),
                 (int)(prog * 100.0), units_dist(remaining), units_dist_unit(), eta);
        lv_label_set_text(s_mb_stats, buf);
    } else {
        lv_label_set_text(s_mb_route, L()->route_unknown);
        lv_bar_set_value(s_mb_bar, 0, LV_ANIM_OFF);
        char ua[20], us[20];
        snprintf(buf, sizeof(buf), "%s   %s   %.1f %s away",
                 units_alt(ac->alt_baro_ft, ua, sizeof(ua)),
                 units_speed(ac->gs_kts, us, sizeof(us)),
                 units_dist(ac->dist_nm >= 0 ? ac->dist_nm * 1.852 : 0.0), units_dist_unit());
        lv_label_set_text(s_mb_stats, buf);
    }
}

static void radar_tiles_job(void)
{
    char key[48];
    double b[4];
    strlcpy(key, s_radar_want, sizeof(key));
    memcpy(b, s_radar_bbox, sizeof(b));

    /* ambient hidden -> borrow its canvas (flicker-free swap below);
     * ambient covering the screen -> the radar panel is invisible, so
     * composing straight into the radar canvas cannot be seen */
    uint16_t *scratch = amb_canvas_borrow();
    bool in_place = scratch == NULL;
    if (in_place) {
        scratch = s_radar_tiles;
    }
    tile_view_t view;
    bool ok = scratch != NULL &&
              tilemap_render(scratch, RADAR_RENDER_W, RADAR_RENDER_H,
                             b[0], b[1], b[2], b[3], &view);
    if (ok) {
        runways_draw(scratch, RADAR_RENDER_W, RADAR_RENDER_H, &view);
    }
    /* integer tile zooms leave dead margin around the range ring; upscale
       so the ring (divided by the user zoom) fills most of the height */
    float scale = 1.0f;
    int shx = 0, shy = 0;
    if (ok) {
        int ex, ey;
        tilemap_project(&view, s_home_lat, s_home_lon, &shx, &shy);
        tilemap_project(&view, s_home_lat, b[3], &ex, &ey);
        float r = (float)(ex - shx);
        float target = 0.92f * (RADAR_RENDER_H / 2) / (float)s_radar_zoom;
        if (r > 16.0f && target / r > 1.05f) {
            scale = target / r;
            if (scale > 2.6f) {
                scale = 2.6f;
            }
            fb_upscale(scratch, RADAR_RENDER_W, RADAR_RENDER_H, shx, shy, scale);
        }
    }

    if (lvgl_port_lock(-1)) {
        if (ok && strcmp(key, s_radar_want) == 0) {
            if (s_radar_view_ok && strcmp(key, s_radar_key) == 0 &&
                view.missing > s_radar_missing) {
                s_radar_partial_ms = esp_timer_get_time() / 1000;   /* retry later */
                ok = false;   /* keep the more complete frame on screen */
            }
            ok = ok && s_radar_tiles != NULL;   /* boot-allocated */
        } else {
            ok = false;
        }
        /* A failed in-place render (screensaver up, decode out of memory
         * on the 7B) has already scribbled over the displayed canvas. The
         * view key used to stay, so the map was never rendered again and
         * stayed black until a reboot (Discord report, 7B). Forget it so
         * the next pass renders afresh. */
        if (!ok && in_place) {
            s_radar_view_ok = false;
            s_radar_key[0] = '\0';
        }
        if (ok) {
            if (!in_place) {
                memcpy(s_radar_tiles, scratch, (size_t)RADAR_RENDER_W * RADAR_RENDER_H * 2);
            }
            s_radar_view = view;
            s_radar_view_ok = true;
            s_radar_scale = scale;
            s_radar_spx = shx;
            s_radar_spy = shy;
            strlcpy(s_radar_key, key, sizeof(s_radar_key));
            /* partial render (offline blip): keep it, retry in 20 s */
            s_radar_missing = view.missing;
            s_radar_partial_ms = view.missing > 0 ? esp_timer_get_time() / 1000 : 0;
            s_radar_done_ms = esp_timer_get_time() / 1000;
            s_radar_tiles_dsc.header.always_zero = 0;
            s_radar_tiles_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
            s_radar_tiles_dsc.header.w = RADAR_RENDER_W;
            s_radar_tiles_dsc.header.h = RADAR_RENDER_H;
            s_radar_tiles_dsc.data = (const uint8_t *)s_radar_tiles;
            s_radar_tiles_dsc.data_size = (size_t)RADAR_RENDER_W * RADAR_RENDER_H * 2;
            lv_img_set_src(s_radar_img, &s_radar_tiles_dsc);
            if (RADAR_W > RADAR_RENDER_W) {
                lv_img_set_zoom(s_radar_img, (uint16_t)(RADAR_K * 256.0f + 0.5f));
                lv_obj_set_pos(s_radar_img, RADAR_W / 2 - RADAR_RENDER_W / 2,
                               RADAR_H / 2 - RADAR_RENDER_H / 2);
            }
            lv_obj_invalidate(s_radar_img);
            if (s_view_mode == VIEW_RADAR) {
                render_radar_panel();
                render_list_rows();
            }
        }
        lvgl_port_unlock();
    }
    s_radar_busy = false;
}

static void radar_tiles_want(void)
{
    if (!s_home_ok || s_radar_busy) {
        return;
    }
    int radius_nm = settings_get()->radius_nm;
    char key[48];
    snprintf(key, sizeof(key), "%.3f,%.3f,%d,%.2f", s_home_lat, s_home_lon,
             radius_nm, s_radar_zoom);
    int64_t now_ms = esp_timer_get_time() / 1000;
    bool radar_stale = s_radar_partial_ms != 0 && now_ms - s_radar_partial_ms > 20000;
    /* The rain frame is baked into the rendered tiles, so an unchanged
     * view kept the weather of its first render forever (#46). Recompose
     * every 10 minutes while the overlay is on, like the screensaver. */
    bool rain_stale = settings_get()->rain_overlay && s_radar_view_ok &&
                      s_radar_done_ms != 0 && now_ms - s_radar_done_ms > 10 * 60 * 1000;
    if (strcmp(key, s_radar_key) == 0 && !radar_stale && !rain_stale) {
        return;
    }
    double rkm = radius_nm * 1.852 * s_radar_zoom;
    if (rkm < 2.0) {
        rkm = 2.0;
    }
    double dlat = rkm / 111.0;
    double dlon = rkm / (111.0 * cos(s_home_lat * M_PI / 180.0));
    s_radar_bbox[0] = s_home_lat - dlat;
    s_radar_bbox[1] = s_home_lat + dlat;
    s_radar_bbox[2] = s_home_lon - dlon;
    s_radar_bbox[3] = s_home_lon + dlon;
    LV_LOG_USER("radar bbox %.3f..%.3f / %.3f..%.3f (home %.3f,%.3f r=%d)",
                s_radar_bbox[0], s_radar_bbox[1], s_radar_bbox[2], s_radar_bbox[3],
                s_home_lat, s_home_lon, radius_nm);
    strlcpy(s_radar_want, key, sizeof(s_radar_want));
    s_radar_busy = true;
    ESP_LOGI(TAG, "radar tiles: spawn for %s", key);
    if (!tilemap_worker_submit(radar_tiles_job)) {
        ESP_LOGE(TAG, "radar tiles: worker queue full");
        s_radar_busy = false;
    }
}

static void radar_zoom_cb(lv_event_t *e)
{
    int dir = (int)(intptr_t)lv_event_get_user_data(e);
    double z = s_radar_zoom * (dir > 0 ? 1.0 / 1.5 : 1.5);
    if (z < 0.18) {
        z = 0.18;
    }
    if (z > 3.4) {
        z = 3.4;
    }
    if (z > 0.95 && z < 1.06) {
        z = 1.0;   /* snap back to the exact radius fit */
    }
    s_radar_zoom = z;
    radar_tiles_want();
    if (s_cycle_timer != NULL) {
        lv_timer_reset(s_cycle_timer);
    }
}

static void radar_dot_cb(lv_event_t *e)
{
    if (s_cycle_timer != NULL) {
        lv_timer_reset(s_cycle_timer);
    }
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_all_count) {
        return;
    }
    for (int j = 0; j < s_shown_count; j++) {
        if ((s_all[i].hex[0] && strcmp(s_shown[j].ac.hex, s_all[i].hex) == 0) ||
            (s_all[i].callsign[0] && strcmp(s_shown[j].ac.callsign, s_all[i].callsign) == 0)) {
            if (j == s_selected && s_sel_ship_mmsi == 0 &&
                s_radar_ext_hex[0] == '\0' && s_radar_apt_icao[0] == '\0') {
                /* second tap on the selected plane toggles the info card away */
                s_radar_bub_off = !s_radar_bub_off;
                render_radar_panel();
                return;
            }
            s_radar_ext_hex[0] = '\0';
            s_radar_apt_icao[0] = '\0';
            s_radar_bub_off = false;
            s_sel_ship_mmsi = 0;
            s_selected = j;
            strlcpy(s_selected_hex, s_shown[j].ac.hex, sizeof(s_selected_hex));
            render_list_selection();
            int row = row_of_shown(j);
            if (row >= 0) {
                lv_obj_scroll_to_view(s_list_rows[row], LV_ANIM_ON);
            }
            render_radar_panel();
            return;
        }
    }
    /* Tapped a visible plane outside radius_nm (not in s_shown): inspect it on Radar. */
    if (s_all[i].hex[0] == '\0') {
        return;
    }
    if (strcmp(s_radar_ext_hex, s_all[i].hex) == 0 && s_radar_apt_icao[0] == '\0') {
        s_radar_bub_off = !s_radar_bub_off;
    } else {
        s_radar_apt_icao[0] = '\0';
        strlcpy(s_radar_ext_hex, s_all[i].hex, sizeof(s_radar_ext_hex));
        s_radar_bub_off = false;
    }
    render_radar_panel();
}

static void radar_apt_cb(lv_event_t *e)
{
    if (s_cycle_timer != NULL) {
        lv_timer_reset(s_cycle_timer);
    }
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i < 0 || i >= s_radar_apt_count || s_radar_apt_list[i].icao[0] == '\0') {
        return;
    }
    if (strcmp(s_radar_apt_icao, s_radar_apt_list[i].icao) == 0) {
        s_radar_apt_icao[0] = '\0';
    } else {
        strlcpy(s_radar_apt_icao, s_radar_apt_list[i].icao, sizeof(s_radar_apt_icao));
        s_radar_bub_off = true;
    }
    render_radar_panel();
}

/* Format airport as "London LHR (GB)" with graceful fallbacks. */
static void format_airport_full(const airport_t *ap, char *dst, size_t n)
{
    const char *code = ap->iata[0] ? ap->iata : ap->icao;
    if (ap->city[0] && code[0] && ap->country[0]) {
        snprintf(dst, n, "%s %s (%s)", ap->city, code, ap->country);
    } else if (ap->city[0] && code[0]) {
        snprintf(dst, n, "%s %s", ap->city, code);
    } else if (code[0] && ap->country[0]) {
        snprintf(dst, n, "%s (%s)", code, ap->country);
    } else if (ap->city[0]) {
        strlcpy(dst, ap->city, n);
    } else {
        strlcpy(dst, code[0] ? code : "?", n);
    }
}

/* Static bottom flight info card shared by Radar and Ambient Sky Map. */
static void flight_card_create(flight_card_t *c, lv_obj_t *parent, int width, bool dark_overlay)
{
    memset(c, 0, sizeof(*c));
    c->box = lv_obj_create(parent);
    lv_obj_set_size(c->box, width, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(c->box, dark_overlay ? lv_color_hex(0x0b0f1a) : COL_PANEL, 0);
    lv_obj_set_style_bg_opa(c->box, LV_OPA_80, 0);
    lv_obj_set_style_border_width(c->box, 1, 0);
    lv_obj_set_style_border_color(c->box, dark_overlay ? COL_ACCENT : COL_ROW_SEL, 0);
    lv_obj_set_style_radius(c->box, UISY(8), 0);
    lv_obj_set_style_pad_hor(c->box, UISX(10), 0);
    lv_obj_set_style_pad_ver(c->box, UISY(8), 0);
    lv_obj_set_style_pad_row(c->box, UISY(4), 0);
    lv_obj_set_flex_flow(c->box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c->box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(c->box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(c->box, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *hdr = lv_obj_create(c->box);
    lv_obj_set_width(hdr, LV_PCT(100));
    lv_obj_set_height(hdr, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_set_style_pad_column(hdr, UISX(8), 0);
    lv_obj_set_flex_flow(hdr, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hdr, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    c->logo = lv_img_create(hdr);
    lv_img_set_pivot(c->logo, 0, 0);
    lv_img_set_zoom(c->logo, 256 * UISY(28) / 90);
    lv_img_set_size_mode(c->logo, LV_IMG_SIZE_MODE_REAL);
    lv_obj_add_flag(c->logo, LV_OBJ_FLAG_HIDDEN);

    c->title = make_label(hdr, UIFONT(&font_pl_16, &font_pl_10),
                          dark_overlay ? lv_color_hex(0xffffff) : COL_TEXT);
    lv_obj_set_flex_grow(c->title, 1);
    lv_label_set_long_mode(c->title, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->title, "");

    c->route = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8), COL_ACCENT);
    lv_obj_set_width(c->route, LV_PCT(100));
    lv_label_set_long_mode(c->route, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->route, "");
    lv_obj_add_flag(c->route, LV_OBJ_FLAG_HIDDEN);

    c->bar = lv_bar_create(c->box);
    lv_obj_set_size(c->bar, LV_PCT(100), UISY(6));
    lv_bar_set_range(c->bar, 0, 100);
    lv_obj_set_style_bg_color(c->bar, dark_overlay ? lv_color_hex(0x222c42) : COL_ROW, LV_PART_MAIN);
    lv_obj_set_style_bg_color(c->bar, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_add_flag(c->bar, LV_OBJ_FLAG_HIDDEN);

    c->stats = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8),
                          dark_overlay ? lv_color_hex(0xc4cfdf) : COL_DIM);
    lv_obj_set_width(c->stats, LV_PCT(100));
    lv_label_set_long_mode(c->stats, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->stats, "");
}

static void flight_card_update(flight_card_t *c, const char *callsign,
                               const char *airline, const char *type_str,
                               const char *logo_code, const route_info_t *rt,
                               double lat, double lon, bool has_pos,
                               int alt_ft, bool on_ground, float gs_kts, float dist_nm)
{
    if (c == NULL || c->box == NULL) {
        return;
    }
    const lv_img_dsc_t *ldsc = (logo_code && logo_code[0]) ? logos_get(logo_code) : NULL;
    if (ldsc != NULL) {
        img_src_if_changed(c->logo, ldsc);
        lv_obj_clear_flag(c->logo, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(c->logo, LV_OBJ_FLAG_HIDDEN);
    }

    char tbuf[128];
    if (airline != NULL && airline[0] && type_str != NULL && type_str[0]) {
        snprintf(tbuf, sizeof(tbuf), "%s  -  %s (%s)", callsign, airline, type_str);
    } else if (airline != NULL && airline[0]) {
        snprintf(tbuf, sizeof(tbuf), "%s  -  %s", callsign, airline);
    } else if (type_str != NULL && type_str[0]) {
        snprintf(tbuf, sizeof(tbuf), "%s  -  %s", callsign, type_str);
    } else {
        strlcpy(tbuf, callsign, sizeof(tbuf));
    }
    label_set_if_changed(c->title, tbuf);

    char ua[20], us[20], sbuf[144];
    if (rt != NULL && rt->valid) {
        char orig[64], dest[64], rbuf[144];
        format_airport_full(&rt->origin, orig, sizeof(orig));
        format_airport_full(&rt->destination, dest, sizeof(dest));
        snprintf(rbuf, sizeof(rbuf), "%s  " LV_SYMBOL_RIGHT "  %s", orig, dest);
        label_set_if_changed(c->route, rbuf);
        lv_obj_clear_flag(c->route, LV_OBJ_FLAG_HIDDEN);

        if (has_pos) {
            double prog = geo_progress(rt->origin.lat, rt->origin.lon,
                                       rt->destination.lat, rt->destination.lon,
                                       lat, lon);
            int pct = (int)(prog * 100.0 + 0.5);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            double remaining = geo_haversine_km(lat, lon,
                                                rt->destination.lat, rt->destination.lon);
            lv_bar_set_value(c->bar, pct, LV_ANIM_OFF);
            lv_obj_clear_flag(c->bar, LV_OBJ_FLAG_HIDDEN);

            char eta[40];
            format_eta(eta, sizeof(eta), remaining, gs_kts);
            if (on_ground) {
                snprintf(sbuf, sizeof(sbuf), "%s   %d%%, %.0f %s to go%s%s",
                         L()->ground, pct, units_dist(remaining), units_dist_unit(),
                         eta[0] ? "   " : "", eta);
            } else {
                snprintf(sbuf, sizeof(sbuf), "%s   %s   %d%%, %.0f %s to go%s%s",
                         units_alt(alt_ft, ua, sizeof(ua)),
                         units_speed(gs_kts, us, sizeof(us)),
                         pct, units_dist(remaining), units_dist_unit(),
                         eta[0] ? "   " : "", eta);
            }
        } else {
            lv_obj_add_flag(c->bar, LV_OBJ_FLAG_HIDDEN);
            snprintf(sbuf, sizeof(sbuf), "%s",
                     on_ground ? L()->ground : units_alt(alt_ft, ua, sizeof(ua)));
        }
    } else {
        lv_obj_add_flag(c->route, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(c->bar, LV_OBJ_FLAG_HIDDEN);
        if (on_ground) {
            snprintf(sbuf, sizeof(sbuf), "%s   %.1f %s", L()->ground,
                     units_dist(dist_nm * 1.852), units_dist_unit());
        } else {
            snprintf(sbuf, sizeof(sbuf), "%s   %s   %.1f %s",
                     units_alt(alt_ft, ua, sizeof(ua)),
                     units_speed(gs_kts, us, sizeof(us)),
                     units_dist(dist_nm * 1.852), units_dist_unit());
        }
    }
    label_set_if_changed(c->stats, sbuf);
}

static void render_ambient(void);

static lv_obj_t *make_apt_tag(lv_obj_t *parent, bool clickable, lv_event_cb_t cb, int idx)
{
    lv_obj_t *l = make_label(parent, UIFONT(&lv_font_montserrat_12, &font_pl_8),
                             lv_color_hex(0x5eead4));
    lv_obj_set_style_bg_color(l, lv_color_hex(0x0b0f1a), 0);
    lv_obj_set_style_bg_opa(l, LV_OPA_60, 0);
    lv_obj_set_style_border_width(l, 1, 0);
    lv_obj_set_style_border_color(l, lv_color_hex(0x2d6a62), 0);
    lv_obj_set_style_border_opa(l, LV_OPA_70, 0);
    lv_obj_set_style_radius(l, UISY(4), 0);
    lv_obj_set_style_pad_hor(l, UISX(4), 0);
    lv_obj_set_style_pad_ver(l, UISY(1), 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    if (clickable) {
        lv_obj_add_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(l, 10);
        lv_obj_add_event_cb(l, cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
    }
    return l;
}

static void apt_resolve_tags_job(void)
{
    char todo[MAX_MAP_AIRPORTS][5];
    int ntodo = 0;
    if (lvgl_port_lock(-1)) {
        ntodo = s_apt_tag_qn;
        if (ntodo > MAX_MAP_AIRPORTS) {
            ntodo = MAX_MAP_AIRPORTS;
        }
        for (int i = 0; i < ntodo; i++) {
            strlcpy(todo[i], s_apt_tag_q[i], sizeof(todo[i]));
        }
        s_apt_tag_qn = 0;
        lvgl_port_unlock();
    } else {
        s_apt_tag_busy = false;
        return;
    }

    /* Resolve all visible map airports in a single batch HTTP request first */
    airports_fetch_batch(todo, ntodo);

    bool any = false;
    for (int i = 0; i < ntodo; i++) {
        airport_t ap;
        if (!airports_lookup(todo[i], &ap) || ap.iata[0] == '\0') {
            airports_fetch_online(todo[i], &ap);
        }
        if (airports_lookup(todo[i], &ap) && (ap.iata[0] || ap.name[0])) {
            any = true;
            if (lvgl_port_lock(-1)) {
                if (ap.iata[0]) {
                    for (int j = 0; j < s_radar_apt_count; j++) {
                        if (strcmp(s_radar_apt_list[j].icao, todo[i]) == 0) {
                            strlcpy(s_radar_apt_list[j].iata, ap.iata,
                                    sizeof(s_radar_apt_list[j].iata));
                        }
                    }
                    for (int j = 0; j < s_amb_apt_count; j++) {
                        if (strcmp(s_amb_apt_list[j].icao, todo[i]) == 0) {
                            strlcpy(s_amb_apt_list[j].iata, ap.iata,
                                    sizeof(s_amb_apt_list[j].iata));
                        }
                    }
                }
                if (strcmp(s_det_icao, todo[i]) == 0) {
                    s_det_icao[0] = '\0';
                }
                lvgl_port_unlock();
            }
        }
    }

    if (lvgl_port_lock(-1)) {
        s_apt_tag_busy = false;
        if (any) {
            if (s_amb != NULL) {
                render_ambient();
            }
            if (s_view_mode == VIEW_RADAR) {
                render_radar_panel();
            }
        }
        lvgl_port_unlock();
    } else {
        s_apt_tag_busy = false;
    }
}

/* Refresh the list of runway-backed airports visible in a tile view (runs only
 * when the map projection changes, so normal 8 s ticks do zero flash reads). */
static void map_apts_refresh(const tile_view_t *view, float scale, int px, int py,
                             map_apt_t *list, int *count)
{
    double s = scale > 1.0f ? (double)scale : 1.0;
    double min_px = view->px0 + px - px / s;
    double max_px = view->px0 + px + (view->w - px) / s;
    double min_py = view->py0 + py - py / s;
    double max_py = view->py0 + py + (view->h - py) / s;
    double world = 256.0 * (double)(1 << view->z);
    double lon_w = min_px / world * 360.0 - 180.0;
    double lon_e = max_px / world * 360.0 - 180.0;
    double lat_n = atan(sinh(M_PI * (1.0 - 2.0 * min_py / world))) * 180.0 / M_PI;
    double lat_s = atan(sinh(M_PI * (1.0 - 2.0 * max_py / world))) * 180.0 / M_PI;
    runway_apt_t rwa[MAX_MAP_AIRPORTS];
    int n = runways_list_in_bbox(lat_s, lat_n, lon_w, lon_e, rwa, MAX_MAP_AIRPORTS);
    int out_n = 0;
    int missing = 0;
    char miss_icao[MAX_MAP_AIRPORTS][5];
    for (int i = 0; i < n; i++) {
        airport_t ap;
        memset(&ap, 0, sizeof(ap));
        airports_lookup(rwa[i].icao, &ap);
        strlcpy(list[out_n].icao, rwa[i].icao, sizeof(list[out_n].icao));
        strlcpy(list[out_n].iata, ap.iata, sizeof(list[out_n].iata));
        list[out_n].lat = rwa[i].lat;
        list[out_n].lon = rwa[i].lon;
        if (ap.iata[0] == '\0' && missing < MAX_MAP_AIRPORTS) {
            strlcpy(miss_icao[missing++], rwa[i].icao, sizeof(miss_icao[0]));
        }
        out_n++;
    }
    *count = out_n;
    if (missing > 0 && !s_apt_tag_busy) {
        s_apt_tag_qn = missing;
        for (int i = 0; i < missing; i++) {
            strlcpy(s_apt_tag_q[i], miss_icao[i], sizeof(s_apt_tag_q[0]));
        }
        s_apt_tag_busy = true;
        if (!tilemap_worker_submit(apt_resolve_tags_job)) {
            s_apt_tag_busy = false;
            s_apt_tag_qn = 0;
        }
    }
}

static apt_wx_entry_t *apt_wx_find(const char *icao)
{
    for (int i = 0; i < APT_WX_CACHE_N; i++) {
        if (s_apt_wx[i].icao[0] && strcasecmp(s_apt_wx[i].icao, icao) == 0) {
            return &s_apt_wx[i];
        }
    }
    return NULL;
}

static void apt_info_job(void)
{
    char icao[5];
    double lat, lon;
    if (lvgl_port_lock(-1)) {
        strlcpy(icao, s_apt_want_icao, sizeof(icao));
        lat = s_apt_want_lat;
        lon = s_apt_want_lon;
        lvgl_port_unlock();
    } else {
        s_apt_wx_busy = false;
        return;
    }

    /* Ensure full airport metadata (real name, city, country, IATA) is known
     * even if airports.tsv is absent on flash. */
    airport_t ap;
    bool got_ap = airports_fetch_online(icao, &ap);
    if (got_ap && (ap.lat != 0 || ap.lon != 0)) {
        lat = ap.lat;
        lon = ap.lon;
    }

    /* Open-Meteo gives temperature, human weather condition, wind, elevation
     * in meters, and exact local timezone offset in a single request. */
    weather_t w;
    memset(&w, 0, sizeof(w));
    weather_fetch(lat, lon, &w);
    if (!w.has_offset) {
        bool is_home = metar_home_icao()[0] && strcasecmp(icao, metar_home_icao()) == 0;
        if (is_home && tz_home_known()) {
            w.utc_offset_s = tz_home_offset();
            w.has_offset = true;
        } else {
            w.has_offset = tz_offset_for(icao, lat, lon, &w.utc_offset_s);
        }
    }

    if (lvgl_port_lock(-1)) {
        if (got_ap && ap.iata[0]) {
            for (int j = 0; j < s_radar_apt_count; j++) {
                if (strcmp(s_radar_apt_list[j].icao, icao) == 0) {
                    strlcpy(s_radar_apt_list[j].iata, ap.iata,
                            sizeof(s_radar_apt_list[j].iata));
                }
            }
            for (int j = 0; j < s_amb_apt_count; j++) {
                if (strcmp(s_amb_apt_list[j].icao, icao) == 0) {
                    strlcpy(s_amb_apt_list[j].iata, ap.iata,
                            sizeof(s_amb_apt_list[j].iata));
                }
            }
        }
        if (got_ap && strcmp(s_det_icao, icao) == 0) {
            s_det_icao[0] = '\0';   /* reload full metadata into card */
        }
        apt_wx_entry_t *slot = apt_wx_find(icao);
        if (slot == NULL) {
            slot = &s_apt_wx[0];
            for (int i = 1; i < APT_WX_CACHE_N; i++) {
                if (s_apt_wx[i].icao[0] == '\0' || s_apt_wx[i].fetched_ms < slot->fetched_ms) {
                    slot = &s_apt_wx[i];
                }
            }
        }
        strlcpy(slot->icao, icao, sizeof(slot->icao));
        slot->wx = w;
        slot->fetched_ms = esp_timer_get_time() / 1000;
        s_apt_wx_busy = false;
        if (s_amb != NULL && s_amb_apt_icao[0]) {
            render_ambient();
        }
        if (s_view_mode == VIEW_RADAR && s_radar_apt_icao[0]) {
            render_radar_panel();
        }
        lvgl_port_unlock();
    } else {
        s_apt_wx_busy = false;
    }
}

static void apt_wx_request(const char *icao, double lat, double lon)
{
    int64_t now_ms = esp_timer_get_time() / 1000;
    apt_wx_entry_t *e = apt_wx_find(icao);
    if (e != NULL && (now_ms - e->fetched_ms) < APT_WX_TTL_MS) {
        return;
    }
    if (s_apt_wx_busy) {
        return;
    }
    strlcpy(s_apt_want_icao, icao, sizeof(s_apt_want_icao));
    s_apt_want_lat = lat;
    s_apt_want_lon = lon;
    s_apt_wx_busy = true;
    if (!tilemap_worker_submit(apt_info_job)) {
        s_apt_wx_busy = false;
    }
}

static void apt_card_create(apt_card_t *c, lv_obj_t *parent, int width, bool dark_overlay)
{
    memset(c, 0, sizeof(*c));
    c->box = lv_obj_create(parent);
    lv_obj_set_size(c->box, width, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_color(c->box, dark_overlay ? lv_color_hex(0x0b0f1a) : COL_PANEL, 0);
    lv_obj_set_style_bg_opa(c->box, LV_OPA_80, 0);
    lv_obj_set_style_border_width(c->box, 1, 0);
    lv_obj_set_style_border_color(c->box, lv_color_hex(0x5eead4), 0);
    lv_obj_set_style_radius(c->box, UISY(8), 0);
    lv_obj_set_style_pad_hor(c->box, UISX(10), 0);
    lv_obj_set_style_pad_ver(c->box, UISY(8), 0);
    lv_obj_set_style_pad_row(c->box, UISY(3), 0);
    lv_obj_set_flex_flow(c->box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(c->box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_clear_flag(c->box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(c->box, LV_OBJ_FLAG_HIDDEN);

    c->title = make_label(c->box, UIFONT(&font_pl_16, &font_pl_10),
                          dark_overlay ? lv_color_hex(0xffffff) : COL_TEXT);
    lv_obj_set_width(c->title, LV_PCT(100));
    lv_label_set_long_mode(c->title, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->title, "");

    c->sub = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8),
                        dark_overlay ? lv_color_hex(0xcbd5e1) : COL_DIM);
    lv_obj_set_width(c->sub, LV_PCT(100));
    lv_label_set_long_mode(c->sub, LV_LABEL_LONG_DOT);
    lv_label_set_text(c->sub, "");

    c->rwys = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8), lv_color_hex(0x5eead4));
    lv_obj_set_width(c->rwys, LV_PCT(100));
    lv_label_set_long_mode(c->rwys, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->rwys, "");

    c->metar = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8),
                          dark_overlay ? lv_color_hex(0xe2e8f0) : COL_TEXT);
    lv_obj_set_width(c->metar, LV_PCT(100));
    lv_label_set_long_mode(c->metar, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->metar, "");

    c->inbound = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8), lv_color_hex(0x39d98a));
    lv_obj_set_width(c->inbound, LV_PCT(100));
    lv_label_set_long_mode(c->inbound, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->inbound, "");

    c->outbound = make_label(c->box, UIFONT(&font_pl_14, &font_pl_8), lv_color_hex(0x7dd3fc));
    lv_obj_set_width(c->outbound, LV_PCT(100));
    lv_label_set_long_mode(c->outbound, LV_LABEL_LONG_WRAP);
    lv_label_set_text(c->outbound, "");
    lv_obj_add_flag(c->outbound, LV_OBJ_FLAG_HIDDEN);
}

static const char *apt_wx_desc(int code)
{
    if (code == 0) return "Clear weather";
    if (code <= 2) return "Partly cloudy";
    if (code == 3) return "Overcast";
    if (code == 45 || code == 48) return "Foggy";
    if (code >= 51 && code <= 57) return "Light drizzle";
    if (code >= 61 && code <= 67) return "Rain";
    if (code >= 71 && code <= 77) return "Snow";
    if (code >= 80 && code <= 82) return "Rain showers";
    if (code == 85 || code == 86) return "Snow showers";
    if (code >= 95) return "Thunderstorm";
    return "";
}

static bool apt_seed_from_routes(const char *icao, airport_t *out)
{
    for (int i = 0; i < s_all_count; i++) {
        if (s_all[i].callsign[0] == '\0') {
            continue;
        }
        const route_info_t *rt = routes_get_cached(s_all[i].callsign);
        if (rt == NULL || !rt->valid) {
            continue;
        }
        const airport_t *cand = NULL;
        if (strcasecmp(rt->origin.icao, icao) == 0 &&
            (rt->origin.name[0] || rt->origin.iata[0])) {
            cand = &rt->origin;
        } else if (strcasecmp(rt->destination.icao, icao) == 0 &&
                   (rt->destination.name[0] || rt->destination.iata[0])) {
            cand = &rt->destination;
        }
        if (cand != NULL) {
            *out = *cand;
            airports_cache_put(out);
            airports_lookup(icao, out);   /* read back sanitized strings */
            return true;
        }
    }
    return false;
}

static bool apt_endpoint_matches(const airport_t *ep, const char *icao, const char *iata)
{
    if (ep == NULL) {
        return false;
    }
    if (ep->icao[0] && icao[0] && strcasecmp(ep->icao, icao) == 0) {
        return true;
    }
    if (ep->iata[0] && iata[0] && strcasecmp(ep->iata, iata) == 0) {
        return true;
    }
    return false;
}

static void format_route_apt(const airport_t *ep, char *dst, size_t n)
{
    airport_t loc;
    const char *city = ep->city;
    const char *cc = ep->country;
    const char *code = ep->iata[0] ? ep->iata : ep->icao;
    if ((!city[0] || !cc[0] || !ep->iata[0]) && ep->icao[0] && airports_lookup(ep->icao, &loc)) {
        if (!city[0]) city = loc.city;
        if (!cc[0]) cc = loc.country;
        if (!ep->iata[0] && loc.iata[0]) code = loc.iata;
    }
    const char *cname = airports_country_name(cc);
    if (city[0] && cname[0] && strcasecmp(city, cname) != 0) {
        snprintf(dst, n, "%.28s, %.20s (%.4s)", city, cname, code[0] ? code : "?");
    } else if (city[0]) {
        snprintf(dst, n, "%.32s (%.4s)", city, code[0] ? code : "?");
    } else if (cname[0]) {
        snprintf(dst, n, "%.24s (%.4s)", cname, code[0] ? code : "?");
    } else {
        snprintf(dst, n, "%.4s", code[0] ? code : "?");
    }
}

typedef struct {
    char key[5];
    char label[72];
    int  cnt;
} apt_trf_item_t;

static void apt_trf_add(apt_trf_item_t *arr, int *n, int cap, const airport_t *ep)
{
    const char *k = ep->iata[0] ? ep->iata : ep->icao;
    if (k[0] == '\0') {
        return;
    }
    for (int i = 0; i < *n; i++) {
        if (strcasecmp(arr[i].key, k) == 0) {
            arr[i].cnt++;
            return;
        }
    }
    if (*n < cap) {
        strlcpy(arr[*n].key, k, sizeof(arr[*n].key));
        format_route_apt(ep, arr[*n].label, sizeof(arr[*n].label));
        arr[*n].cnt = 1;
        (*n)++;
    }
}

static void apt_trf_format(const char *prefix, int total,
                           const apt_trf_item_t *arr, int uniq,
                           char *out, size_t n)
{
    size_t o = (size_t)snprintf(out, n, "%s (%d): ", prefix, total);
    int show = uniq < 4 ? uniq : 4;
    for (int i = 0; i < show; i++) {
        if (i > 0 && o + 4 < n) {
            o += (size_t)snprintf(out + o, n - o, " \xC2\xB7 ");
        }
        if (arr[i].cnt > 1) {
            o += (size_t)snprintf(out + o, n - o, "%s x%d", arr[i].label, arr[i].cnt);
        } else {
            o += (size_t)snprintf(out + o, n - o, "%s", arr[i].label);
        }
        if (o >= n) {
            o = n - 1;
            break;
        }
    }
    if (uniq > show && o + 14 < n) {
        snprintf(out + o, n - o, " \xC2\xB7 +%d more", uniq - show);
    }
}

static void apt_card_update(apt_card_t *c, const char *icao, double fallback_lat, double fallback_lon)
{
    if (c == NULL || c->box == NULL || icao == NULL || icao[0] == '\0') {
        return;
    }
    /* Cache the flash/online record + runway summary for the active airport so
     * 8 s ticks don't re-read airports.tsv on SPIFFS. Also re-check when name
     * is still empty in case routes or online lookup just filled it. */
    if (strcmp(s_det_icao, icao) != 0 || s_det_ap.name[0] == '\0') {
        memset(&s_det_ap, 0, sizeof(s_det_ap));
        if (!airports_lookup(icao, &s_det_ap) && !apt_seed_from_routes(icao, &s_det_ap)) {
            strlcpy(s_det_ap.icao, icao, sizeof(s_det_ap.icao));
            s_det_ap.lat = fallback_lat;
            s_det_ap.lon = fallback_lon;
        } else if (s_det_ap.lat == 0 && s_det_ap.lon == 0) {
            s_det_ap.lat = fallback_lat;
            s_det_ap.lon = fallback_lon;
        }
        if (strcmp(s_det_icao, icao) != 0) {
            runways_format_summary(icao, s_det_rwy, sizeof(s_det_rwy));
            strlcpy(s_det_icao, icao, sizeof(s_det_icao));
        }
    }

    apt_wx_request(icao, s_det_ap.lat, s_det_ap.lon);
    apt_wx_entry_t *wx = apt_wx_find(icao);
    bool is_home = metar_home_icao()[0] && strcasecmp(icao, metar_home_icao()) == 0;
    bool loading = wx == NULL && s_apt_wx_busy;

    /* Local time at the airport */
    char tstr[16] = "";
    int tz_s = 0;
    bool tz_ok = false;
    if (wx != NULL && wx->wx.has_offset) {
        tz_s = wx->wx.utc_offset_s;
        tz_ok = true;
    } else if (is_home && tz_home_known()) {
        tz_s = tz_home_offset();
        tz_ok = true;
    }
    if (tz_ok) {
        time_t now = time(NULL);
        if (now > 1600000000) {
            time_t loc = now + tz_s;
            struct tm tm;
            gmtime_r(&loc, &tm);
            clock_fmt(tstr, sizeof(tstr), tm.tm_hour, tm.tm_min);
        }
    }

    /* Row 1: Real airport name (IATA) · City, Country */
    const char *common = s_det_ap.iata[0] ? s_det_ap.iata : s_det_ap.icao;
    const char *cname = airports_country_name(s_det_ap.country);
    char loc[80] = "";
    if (s_det_ap.city[0] && cname[0] && strcasecmp(s_det_ap.city, cname) != 0 &&
        strcasecmp(s_det_ap.city, s_det_ap.name) != 0) {
        snprintf(loc, sizeof(loc), "%.32s, %.24s", s_det_ap.city, cname);
    } else if (cname[0]) {
        snprintf(loc, sizeof(loc), "%.24s", cname);
    } else if (s_det_ap.city[0] && strcasecmp(s_det_ap.city, s_det_ap.name) != 0) {
        snprintf(loc, sizeof(loc), "%.32s", s_det_ap.city);
    }
    char hdr[160];
    if (s_det_ap.name[0] && loc[0]) {
        snprintf(hdr, sizeof(hdr), "%.56s (%.4s) \xC2\xB7 %s", s_det_ap.name, common, loc);
    } else if (s_det_ap.name[0]) {
        snprintf(hdr, sizeof(hdr), "%.56s (%.4s)", s_det_ap.name, common);
    } else if (s_det_ap.iata[0] && loc[0]) {
        snprintf(hdr, sizeof(hdr), "%.4s \xC2\xB7 %s", s_det_ap.iata, loc);
    } else if (s_det_ap.iata[0]) {
        snprintf(hdr, sizeof(hdr), "%.4s (%.4s)", s_det_ap.iata, s_det_ap.icao);
    } else if (loading) {
        snprintf(hdr, sizeof(hdr), "%.4s (loading...)", s_det_ap.icao);
    } else {
        snprintf(hdr, sizeof(hdr), "%.4s", s_det_ap.icao);
    }
    label_set_if_changed(c->title, hdr);

    /* Row 2: Distance · Elevation · Local time */
    char sub[96] = "";
    size_t so = 0;
    if (s_home_ok) {
        double km = geo_haversine_km(s_home_lat, s_home_lon, s_det_ap.lat, s_det_ap.lon);
        so += (size_t)snprintf(sub + so, sizeof(sub) - so, "%.0f %s",
                               units_dist(km), units_dist_unit());
    }
    if (wx != NULL && wx->wx.has_elev) {
        so += (size_t)snprintf(sub + so, sizeof(sub) - so, "%sElevation %d m",
                               so > 0 ? " \xC2\xB7 " : "", wx->wx.elev_m);
    }
    if (tstr[0]) {
        so += (size_t)snprintf(sub + so, sizeof(sub) - so, "%s%s",
                               so > 0 ? " \xC2\xB7 " : "", tstr);
    }
    if (sub[0]) {
        label_set_if_changed(c->sub, sub);
        lv_obj_clear_flag(c->sub, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(c->sub, LV_OBJ_FLAG_HIDDEN);
    }

    /* Row 3: Human-readable runways (number + length) */
    if (s_det_rwy[0]) {
        label_set_if_changed(c->rwys, s_det_rwy);
        lv_obj_clear_flag(c->rwys, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(c->rwys, LV_OBJ_FLAG_HIDDEN);
    }

    /* Row 4: Clean human weather (temperature, condition, wind) */
    char mbuf[128];
    if (wx != NULL && wx->wx.valid) {
        const char *icon = weather_icon_str(wx->wx.code);
        const char *desc = apt_wx_desc(wx->wx.code);
        size_t mo = (size_t)snprintf(mbuf, sizeof(mbuf), "Weather: %s %.0f\xC2\xB0""C",
                                     icon, (double)wx->wx.temp_c);
        if (desc[0] && mo + 24 < sizeof(mbuf)) {
            mo += (size_t)snprintf(mbuf + mo, sizeof(mbuf) - mo, " \xC2\xB7 %s", desc);
        }
        if (wx->wx.wind_kmh >= 1.0f && mo + 28 < sizeof(mbuf)) {
            if (wx->wx.wind_dir_deg >= 0) {
                snprintf(mbuf + mo, sizeof(mbuf) - mo, " \xC2\xB7 Wind %.0f %s %s",
                         units_wind(wx->wx.wind_kmh), units_wind_unit(),
                         lang_compass(wx->wx.wind_dir_deg));
            } else {
                snprintf(mbuf + mo, sizeof(mbuf) - mo, " \xC2\xB7 Wind %.0f %s",
                         units_wind(wx->wx.wind_kmh), units_wind_unit());
            }
        }
    } else if (loading) {
        strlcpy(mbuf, "Weather: loading...", sizeof(mbuf));
    } else {
        strlcpy(mbuf, "Weather: unavailable", sizeof(mbuf));
    }
    label_set_if_changed(c->metar, mbuf);

    /* Rows 5 & 6: Live inbound (from) and outbound (to) lists */
    apt_trf_item_t in_list[12], out_list[12];
    int in_uniq = 0, out_uniq = 0;
    int in_total = 0, out_total = 0;
    for (int i = 0; i < s_all_count; i++) {
        if (s_all[i].callsign[0] == '\0') {
            continue;
        }
        const route_info_t *rt = NULL;
        for (int j = 0; j < s_shown_count; j++) {
            if (s_shown[j].route.callsign[0] && s_shown[j].route.valid &&
                strcmp(s_shown[j].ac.callsign, s_all[i].callsign) == 0) {
                rt = &s_shown[j].route;
                break;
            }
        }
        if (rt == NULL) {
            rt = routes_get_cached(s_all[i].callsign);
        }
        if (rt == NULL || !rt->valid) {
            continue;
        }
        if (apt_endpoint_matches(&rt->destination, icao, s_det_ap.iata)) {
            in_total++;
            apt_trf_add(in_list, &in_uniq, 12, &rt->origin);
        }
        if (apt_endpoint_matches(&rt->origin, icao, s_det_ap.iata)) {
            out_total++;
            apt_trf_add(out_list, &out_uniq, 12, &rt->destination);
        }
    }
    if (in_total == 0 && out_total == 0) {
        text_color_if_changed(c->inbound, COL_DIM);
        label_set_if_changed(c->inbound, "Live traffic: no tracked routes");
        lv_obj_clear_flag(c->inbound, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(c->outbound, LV_OBJ_FLAG_HIDDEN);
    } else {
        char tbuf[320];
        if (in_total > 0) {
            apt_trf_format("Inbound", in_total, in_list, in_uniq, tbuf, sizeof(tbuf));
            text_color_if_changed(c->inbound, lv_color_hex(0x39d98a));
            label_set_if_changed(c->inbound, tbuf);
            lv_obj_clear_flag(c->inbound, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(c->inbound, LV_OBJ_FLAG_HIDDEN);
        }
        if (out_total > 0) {
            apt_trf_format("Outbound", out_total, out_list, out_uniq, tbuf, sizeof(tbuf));
            label_set_if_changed(c->outbound, tbuf);
            lv_obj_clear_flag(c->outbound, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(c->outbound, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void radar_apt_card_cb(lv_event_t *e)
{
    (void)e;
    s_radar_apt_icao[0] = '\0';
    render_radar_panel();
}

static void build_radar_panel(lv_obj_t *scr)
{
    s_radar_panel = make_panel(scr);
    lv_obj_set_size(s_radar_panel, RADAR_W, RADAR_H);
    lv_obj_set_pos(s_radar_panel, LIST_W, HEADER_H);
    lv_obj_set_style_bg_color(s_radar_panel, COL_BG, 0);
    lv_obj_add_flag(s_radar_panel, LV_OBJ_FLAG_HIDDEN);

    /* home-area tile map in the background (falls back to plain rings) */
    s_radar_img = lv_img_create(s_radar_panel);
    lv_obj_set_pos(s_radar_img, 0, 0);
    lv_obj_add_flag(s_radar_img, LV_OBJ_FLAG_HIDDEN);

    for (int i = 1; i <= 3; i++) {
        int r = RADAR_R * i / 3;
        lv_obj_t *ring = lv_obj_create(s_radar_panel);
        lv_obj_set_size(ring, r * 2, r * 2);
        lv_obj_set_pos(ring, RADAR_CX - r, RADAR_CY - r);
        lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ring, 1, 0);
        lv_obj_set_style_border_color(ring, COL_ROW_SEL, 0);
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        s_radar_rings[i - 1] = ring;
    }

    lv_obj_t *home = lv_obj_create(s_radar_panel);
    lv_obj_set_size(home, UISX(10), UISY(10));
    lv_obj_set_pos(home, RADAR_CX - UISX(5), RADAR_CY - UISY(5));
    lv_obj_set_style_radius(home, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(home, COL_ACCENT, 0);
    lv_obj_set_style_border_width(home, 0, 0);
    lv_obj_clear_flag(home, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    s_radar_home = home;

    for (int i = 0; i < MAX_MAP_AIRPORTS; i++) {
        s_radar_apts[i] = make_apt_tag(s_radar_panel, true, radar_apt_cb, i);
    }

    if (s_radar_trail_pts == NULL) {
        s_radar_trail_pts = heap_caps_calloc(MAX_AIRCRAFT, sizeof(*s_radar_trail_pts),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_radar_trail_alt == NULL) {
        s_radar_trail_alt = heap_caps_calloc(MAX_AIRCRAFT, sizeof(*s_radar_trail_alt),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_radar_trail_gfx[i].pts = s_radar_trail_pts ? s_radar_trail_pts[i] : NULL;
        s_radar_trail_gfx[i].alt_hft = s_radar_trail_alt ? s_radar_trail_alt[i] : NULL;
        s_radar_trails[i] = trail_gfx_create(s_radar_panel, &s_radar_trail_gfx[i]);
    }
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_radar_dots[i] = plane_gfx_create(s_radar_panel, &s_radar_plane_gfx[i]);
        lv_obj_add_flag(s_radar_dots[i], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_radar_dots[i], radar_dot_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)i);
    }

    flight_card_create(&s_radar_card, s_radar_panel, RADAR_W - UISX(80), false);
    lv_obj_align(s_radar_card.box, LV_ALIGN_BOTTOM_LEFT, UISX(10), -UISY(18));
    apt_card_create(&s_radar_apt_card, s_radar_panel, RADAR_W - UISX(80), false);
    lv_obj_align(s_radar_apt_card.box, LV_ALIGN_BOTTOM_LEFT, UISX(10), -UISY(18));
    lv_obj_add_flag(s_radar_apt_card.box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_radar_apt_card.box, radar_apt_card_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *rattr = make_label(s_radar_panel, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_label_set_text(rattr, map_attribution());
    lv_obj_align(rattr, LV_ALIGN_BOTTOM_LEFT, UISX(6), -2);

    static const char *rzsym[2] = { LV_SYMBOL_PLUS, LV_SYMBOL_MINUS };
    for (int zi = 0; zi < 2; zi++) {
        lv_obj_t *zb = lv_btn_create(s_radar_panel);
        lv_obj_set_size(zb, UISX(52), UISY(44));
        lv_obj_align(zb, LV_ALIGN_BOTTOM_RIGHT, -UISX(10), -UISY(78) + zi * UISY(52));
        lv_obj_set_style_bg_color(zb, COL_ACCENT, 0);
        lv_obj_set_style_bg_opa(zb, LV_OPA_90, 0);
        lv_obj_set_style_shadow_width(zb, 12, 0);
        lv_obj_set_style_shadow_opa(zb, LV_OPA_40, 0);
        lv_obj_add_event_cb(zb, radar_zoom_cb, LV_EVENT_CLICKED,
                            (void *)(intptr_t)(zi == 0 ? 1 : -1));
        lv_obj_t *zl = lv_label_create(zb);
        lv_obj_set_style_text_color(zl, COL_BG, 0);
        lv_label_set_text(zl, rzsym[zi]);
        lv_obj_center(zl);
    }

    s_radar_range = make_label(s_radar_panel, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_obj_align(s_radar_range, LV_ALIGN_BOTTOM_RIGHT, -UISX(10), -UISY(6));
    lv_label_set_text(s_radar_range, "");
}

/* ---------- optional extra objects: ISS, radiosondes, AIS ships ---------- */

#define MAX_SHIP_MARKERS 40

static lv_obj_t *s_x_iss_dot, *s_x_iss_lbl, *s_x_iss_status;
static lv_obj_t *s_x_sat_status;
static lv_obj_t *s_x_sonde_dot[MAX_SONDES], *s_x_sonde_lbl[MAX_SONDES];
static lv_obj_t *s_x_ship_dot[MAX_SHIP_MARKERS], *s_x_ship_lbl[MAX_SHIP_MARKERS];

/* overlapping ship labels collapse into count badges with a tap-list */
#define MAX_SHIP_GROUPS 8
#define GRP_MEMBERS     48
#define CLUSTER_PX      UISX(46)
static lv_obj_t *s_x_grp[MAX_SHIP_GROUPS];
static ship_t (*s_grp_ships)[GRP_MEMBERS];   /* PSRAM, MAX_SHIP_GROUPS rows */
static int s_grp_count[MAX_SHIP_GROUPS];
static lv_obj_t *s_grp_pop;
static ship_t *s_pop_ships;                  /* PSRAM */
static int s_pop_count;

static bool view_shows_planes(void)
{
    return !(settings_get()->ships_enabled && s_list_mode == 1);
}

static bool view_shows_ships(void)
{
    return settings_get()->ships_enabled && s_list_mode != 0;
}

/* 64-slot ship array is too big for a task stack; both users of this
   buffer run in the LVGL task, so one shared PSRAM block is enough */
static ship_t *ui_ship_buf(void)
{
    static ship_t *buf;
    if (buf == NULL) {
        buf = heap_caps_malloc(MAX_SHIPS * sizeof(ship_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    return buf;
}

static lv_obj_t *extra_dot(lv_color_t color, int size, int radius)
{
    lv_obj_t *d = lv_obj_create(s_radar_panel);
    lv_obj_set_size(d, size, size);
    lv_obj_set_style_radius(d, radius, 0);
    lv_obj_set_style_bg_color(d, color, 0);
    lv_obj_set_style_border_width(d, 1, 0);
    lv_obj_set_style_border_color(d, lv_color_white(), 0);
    lv_obj_clear_flag(d, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(d, LV_OBJ_FLAG_HIDDEN);
    return d;
}

static lv_obj_t *extra_lbl(lv_color_t color)
{
    lv_obj_t *l = lv_label_create(s_radar_panel);
    lv_obj_set_style_text_font(l, UIFONT(&font_pl_14, &font_pl_8), 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return l;
}

/* tilemap projection plus the fill-the-panel upscale (floating-point) */
static void radar_project_f(double lat, double lon, double *x, double *y)
{
    double fx, fy;
    tilemap_project_f(&s_radar_view, lat, lon, &fx, &fy);
    if (s_radar_scale != 1.0f) {
        fx = s_radar_spx + (fx - s_radar_spx) * (double)s_radar_scale;
        fy = s_radar_spy + (fy - s_radar_spy) * (double)s_radar_scale;
    }
    /* render space -> panel space (identity on 800x480) */
    *x = RADAR_W / 2.0 + (fx - RADAR_RENDER_W / 2.0) * (double)RADAR_K;
    *y = RADAR_H / 2.0 + (fy - RADAR_RENDER_H / 2.0) * (double)RADAR_K;
}

static void radar_project(double lat, double lon, int *x, int *y)
{
    double fx, fy;
    radar_project_f(lat, lon, &fx, &fy);
    *x = (int)lround(fx);
    *y = (int)lround(fy);
}

/* place a lat/lon at dist_km from home onto the radar; false = outside */
static bool radar_place(double lat, double lon, float dist_km,
                        bool map_mode, int radius_nm, int *x, int *y)
{
    if (map_mode) {
        radar_project(lat, lon, x, y);
        return *x >= -10 && *x <= RADAR_W + 10 && *y >= -10 && *y <= RADAR_H + 10;
    }
    float frac = dist_km / (radius_nm * 1.852f);
    if (frac > 1.0f) {
        return false;
    }
    float rad = (float)geo_bearing_deg(s_home_lat, s_home_lon, lat, lon) *
                (float)M_PI / 180.0f;
    *x = RADAR_CX + (int)(sinf(rad) * frac * RADAR_R);
    *y = RADAR_CY - (int)(cosf(rad) * frac * RADAR_R);
    return true;
}

/* airspace outlines, drawn the same way on the radar and the screensaver */
typedef struct {
    lv_obj_t   *line[MAX_AIRSPACES];
    lv_obj_t   *lbl[MAX_AIRSPACES];
    lv_point_t (*pts)[MAX_ASP_POINTS + 1];
} asp_layer_t;

static asp_layer_t s_asp_radar, s_asp_amb;

static lv_color_t airspace_color(int type)
{
    switch (type) {
    case 4: case 36:          return lv_color_hex(0xe06666);  /* CTR/MCTR */
    case 7: case 26: case 13: case 14:
        return lv_color_hex(0x6fa8dc);                        /* TMA/CTA/ATZ/MATZ */
    default:                  return lv_color_hex(0xe6b34d);  /* R/D/P/TRA */
    }
}

static void asp_layer_hide(asp_layer_t *ly)
{
    for (int i = 0; i < MAX_AIRSPACES; i++) {
        if (ly->line[i] != NULL) {
            lv_obj_add_flag(ly->line[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(ly->lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

/* parent: panel to draw on; base: its map image, outlines sit right above
 * it so planes and labels stay on top; proj: lat/lon -> parent pixels */
static void asp_layer_draw(asp_layer_t *ly, lv_obj_t *parent, lv_obj_t *base,
                           void (*proj)(double, double, int *, int *), int w, int h)
{
    int n = airspace_count();
    if (n == 0) {
        asp_layer_hide(ly);
        return;
    }
    if (ly->pts == NULL) {
        ly->pts = heap_caps_calloc(MAX_AIRSPACES, sizeof(*ly->pts),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ly->pts == NULL) {
            return;
        }
    }
    uint32_t labelled[MAX_AIRSPACES];   /* one label per airspace, not per piece */
    int n_labelled = 0;
    for (int i = 0; i < MAX_AIRSPACES; i++) {
        const airspace_t *a = i < n ? airspace_get(i) : NULL;
        if (a == NULL) {
            if (ly->line[i] != NULL) {
                lv_obj_add_flag(ly->line[i], LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(ly->lbl[i], LV_OBJ_FLAG_HIDDEN);
            }
            continue;
        }
        if (ly->line[i] == NULL) {
            ly->line[i] = lv_line_create(parent);
            lv_obj_set_style_line_width(ly->line[i], 1, 0);
            lv_obj_set_style_line_dash_width(ly->line[i], 4, 0);
            lv_obj_set_style_line_dash_gap(ly->line[i], 4, 0);
            lv_obj_set_style_line_opa(ly->line[i], LV_OPA_70, 0);
            lv_obj_clear_flag(ly->line[i], LV_OBJ_FLAG_CLICKABLE);
            ly->lbl[i] = lv_label_create(parent);
            lv_obj_set_style_text_font(ly->lbl[i], UIFONT(&font_pl_14, &font_pl_8), 0);
            lv_obj_clear_flag(ly->lbl[i], LV_OBJ_FLAG_CLICKABLE);
            if (base != NULL) {
                int32_t at = (int32_t)lv_obj_get_index(base) + 1;
                lv_obj_move_to_index(ly->lbl[i], at);
                lv_obj_move_to_index(ly->line[i], at);
            }
        }
        lv_color_t col = airspace_color(a->type);
        lv_obj_set_style_line_color(ly->line[i], col, 0);
        lv_obj_set_style_text_color(ly->lbl[i], col, 0);
        int m = 0, lx = 0, ly0 = 0;
        for (int k = 0; k < a->n_points; k++) {
            int x, y;
            proj(a->lat[k], a->lon[k], &x, &y);
            /* keep coordinates sane for lvgl even when far off screen */
            if (x < -2000) x = -2000;
            if (x > 2000) x = 2000;
            if (y < -2000) y = -2000;
            if (y > 2000) y = 2000;
            ly->pts[i][m].x = (lv_coord_t)x;
            ly->pts[i][m].y = (lv_coord_t)y;
            if (m == 0) {
                lx = x;
                ly0 = y;
            }
            m++;
        }
        if (a->closed) {
            ly->pts[i][m] = ly->pts[i][0];
            m++;
        }
        lv_line_set_points(ly->line[i], ly->pts[i], m);
        lv_obj_clear_flag(ly->line[i], LV_OBJ_FLAG_HIDDEN);
        bool seen = false;
        for (int k = 0; k < n_labelled; k++) {
            seen |= labelled[k] == a->id;
        }
        if (!seen && lx >= 0 && lx <= w - 40 && ly0 >= 8 && ly0 <= h - 20) {
            labelled[n_labelled++] = a->id;
            lv_label_set_text(ly->lbl[i], a->tag);
            lv_obj_set_pos(ly->lbl[i], lx + UISX(3), ly0 - UISY(16));
            lv_obj_clear_flag(ly->lbl[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(ly->lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void render_airspaces(bool map_mode)
{
    if (!map_mode) {
        asp_layer_hide(&s_asp_radar);
        return;
    }
    asp_layer_draw(&s_asp_radar, s_radar_panel, s_radar_img, radar_project,
                   RADAR_W, RADAR_H);
}

static void grp_pop_close_cb(lv_event_t *e)
{
    lv_obj_add_flag(s_grp_pop, LV_OBJ_FLAG_HIDDEN);
}

static void grp_row_cb(lv_event_t *e)
{
    int k = (int)(intptr_t)lv_event_get_user_data(e);
    lv_obj_add_flag(s_grp_pop, LV_OBJ_FLAG_HIDDEN);
    if (k >= 0 && k < s_pop_count) {
        ship_popup_show(&s_pop_ships[k]);
    }
}

static void ship_group_cb(lv_event_t *e)
{
    int g = (int)(intptr_t)lv_event_get_user_data(e);
    if (g < 0 || g >= MAX_SHIP_GROUPS || s_grp_count[g] == 0) {
        return;
    }
    if (s_pop_ships == NULL) {
        return;
    }
    s_pop_count = s_grp_count[g] < GRP_MEMBERS ? s_grp_count[g] : GRP_MEMBERS;
    memcpy(s_pop_ships, s_grp_ships[g], s_pop_count * sizeof(ship_t));
    for (int i = 1; i < s_pop_count; i++) {
        ship_t tmp = s_pop_ships[i];
        int j = i - 1;
        while (j >= 0 && s_pop_ships[j].dist_km > tmp.dist_km) {
            s_pop_ships[j + 1] = s_pop_ships[j];
            j--;
        }
        s_pop_ships[j + 1] = tmp;
    }

    if (s_grp_pop == NULL) {
        s_grp_pop = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_grp_pop, UISX(470), UISY(330));
        lv_obj_center(s_grp_pop);
        lv_obj_set_style_bg_color(s_grp_pop, COL_ROW, 0);
        lv_obj_set_style_border_color(s_grp_pop, lv_color_hex(0x4fd1c5), 0);
        lv_obj_set_style_border_width(s_grp_pop, 2, 0);
        lv_obj_set_style_radius(s_grp_pop, UISY(14), 0);
        lv_obj_set_style_pad_all(s_grp_pop, UISY(12), 0);
        lv_obj_set_style_pad_row(s_grp_pop, UISY(4), 0);
        lv_obj_set_flex_flow(s_grp_pop, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_scroll_dir(s_grp_pop, LV_DIR_VER);
        lv_obj_add_event_cb(s_grp_pop, grp_pop_close_cb, LV_EVENT_CLICKED, NULL);
    }
    lv_obj_clean(s_grp_pop);
    lv_obj_t *title = make_label(s_grp_pop, UIFONT(&font_pl_16, &font_pl_10), lv_color_hex(0x4fd1c5));
    lv_label_set_text_fmt(title, "%s \xC2\xB7 %d", L()->lm_ships, s_pop_count);
    for (int k = 0; k < s_pop_count; k++) {
        lv_obj_t *row = lv_obj_create(s_grp_pop);
        lv_obj_set_size(row, LV_PCT(100), UISY(44));
        lv_obj_set_style_bg_color(row, COL_PANEL, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, UISY(8), 0);
        lv_obj_set_style_pad_all(row, UISY(8), 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, grp_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)k);
        lv_obj_t *nm = make_label(row, UIFONT(&font_pl_16, &font_pl_10), COL_TEXT);
        char nb[26];
        if (s_pop_ships[k].name[0]) {
            strlcpy(nb, s_pop_ships[k].name, sizeof(nb));
        } else {
            snprintf(nb, sizeof(nb), "%lu", (unsigned long)s_pop_ships[k].mmsi);
        }
        lv_label_set_text(nm, nb);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_t *inf = make_label(row, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
        char ib[52], us[20];
        snprintf(ib, sizeof(ib), "%s  %s  %.1f %s",
                 ship_type_word(s_pop_ships[k].stype),
                 units_speed(s_pop_ships[k].sog_kt, us, sizeof(us)),
                 units_dist(s_pop_ships[k].dist_km), units_dist_unit());
        lv_label_set_text(inf, ib);
        lv_obj_align(inf, LV_ALIGN_RIGHT_MID, 0, 0);
    }
    lv_obj_clear_flag(s_grp_pop, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_grp_pop);
}

static void render_radar_extras(bool map_mode, int radius_nm)
{
    if (s_x_iss_dot == NULL) {
        s_x_iss_dot = extra_dot(lv_color_hex(0x9be8ff), 12, LV_RADIUS_CIRCLE);
        s_x_iss_lbl = extra_lbl(lv_color_hex(0x9be8ff));
        s_x_iss_status = extra_lbl(lv_color_hex(0x9be8ff));
        lv_obj_align(s_x_iss_status, LV_ALIGN_TOP_RIGHT, -UISX(8), UISY(6));
        s_x_sat_status = extra_lbl(lv_color_hex(0xd8c8ff));
        for (int i = 0; i < MAX_SONDES; i++) {
            s_x_sonde_dot[i] = extra_dot(lv_color_hex(0xffb347), 10, LV_RADIUS_CIRCLE);
            s_x_sonde_lbl[i] = extra_lbl(lv_color_hex(0xffb347));
        }
        for (int g = 0; g < MAX_SHIP_GROUPS; g++) {
            lv_obj_t *b = lv_obj_create(s_radar_panel);
            lv_obj_set_size(b, LV_SIZE_CONTENT, UISY(30));
            lv_obj_set_style_bg_color(b, lv_color_hex(0x123a36), 0);
            lv_obj_set_style_border_color(b, lv_color_hex(0x4fd1c5), 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_radius(b, UISY(15), 0);
            lv_obj_set_style_pad_hor(b, UISX(10), 0);
            lv_obj_set_style_pad_ver(b, UISY(4), 0);
            lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(b, ship_group_cb, LV_EVENT_CLICKED,
                                (void *)(intptr_t)g);
            lv_obj_t *bl = make_label(b, UIFONT(&font_pl_14, &font_pl_8), lv_color_hex(0x4fd1c5));
            lv_obj_center(bl);
            lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
            s_x_grp[g] = b;
        }
        for (int i = 0; i < MAX_SHIP_MARKERS; i++) {
            s_x_ship_dot[i] = extra_dot(lv_color_hex(0x4fd1c5), 9, 2);
            lv_obj_add_flag(s_x_ship_dot[i], LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_ext_click_area(s_x_ship_dot[i], 10);
            lv_obj_add_event_cb(s_x_ship_dot[i], ship_marker_cb, LV_EVENT_CLICKED,
                                (void *)(intptr_t)i);
            s_x_ship_lbl[i] = extra_lbl(lv_color_hex(0x4fd1c5));
        }
    }

    int x, y;
    iss_state_t iss;
    bool iss_shown = false, iss_status = false;
    if (extras_get_iss(&iss)) {
        if (radar_place(iss.lat, iss.lon, iss.dist_km, map_mode, radius_nm, &x, &y)) {
            lv_obj_set_pos(s_x_iss_dot, x - UISX(6), y - UISY(6));
            lv_label_set_text(s_x_iss_lbl, "ISS");
            lv_obj_set_pos(s_x_iss_lbl, x + UISX(9), y - UISY(8));
            iss_shown = true;
        } else if (iss.elev_deg > 0) {
            lv_label_set_text_fmt(s_x_iss_status, "ISS %d\xC2\xB0 %s",
                                  (int)iss.elev_deg, lang_compass((int)iss.az_deg));
            iss_status = true;
        }
    }
    lv_obj_add_flag(s_x_iss_dot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_x_iss_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_x_iss_status, LV_OBJ_FLAG_HIDDEN);
    if (iss_shown) {
        lv_obj_clear_flag(s_x_iss_dot, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_x_iss_lbl, LV_OBJ_FLAG_HIDDEN);
    } else if (iss_status) {
        lv_obj_clear_flag(s_x_iss_status, LV_OBJ_FLAG_HIDDEN);
    }

    /* naked-eye satellites up right now (dark sky, sunlit, above 10 deg) */
    sky_state_t sky;
    int top = 0, n_vis = 0;
    if (sky_get(&sky) && sky.sats_on) {
        n_vis = sky.n_vis;
        /* the ISS layer already shows the station: do not name it twice */
        if ((iss_shown || iss_status) && n_vis > 0 && strcmp(sky.vis[0].name, "ISS") == 0) {
            top = 1;
            n_vis--;
        } else if ((iss_shown || iss_status) && n_vis > 0) {
            for (int i = 1; i < SKY_MAX_VIS && sky.vis[i].name[0]; i++) {
                if (strcmp(sky.vis[i].name, "ISS") == 0) {
                    n_vis--;
                    break;
                }
            }
        }
    }
    if (n_vis > 0 && top < SKY_MAX_VIS && sky.vis[top].name[0]) {
        /* catalog names say "SL-14 R/B" for a spent rocket stage: spell it out */
        char nm[48];
        strlcpy(nm, sky.vis[top].name, sizeof(nm));
        size_t nl = strlen(nm);
        if (nl > 4 && strcmp(nm + nl - 4, " R/B") == 0) {
            nm[nl - 4] = '\0';
            snprintf(nm + nl - 4, sizeof(nm) - (nl - 4), " (%s)", L()->rocket_stage);
        }
        if (n_vis > 1) {
            lv_label_set_text_fmt(s_x_sat_status, "%s: %s %d\xC2\xB0 %s  +%d %s", L()->sat_prefix, nm,
                                  (int)sky.vis[top].el, lang_compass((int)sky.vis[top].az),
                                  n_vis - 1, L()->sat_more);
        } else {
            lv_label_set_text_fmt(s_x_sat_status, "%s: %s %d\xC2\xB0 %s", L()->sat_prefix, nm,
                                  (int)sky.vis[top].el, lang_compass((int)sky.vis[top].az));
        }
        lv_obj_align(s_x_sat_status, LV_ALIGN_TOP_RIGHT, -UISX(8),
                     iss_status ? UISY(28) : UISY(6));
        lv_obj_clear_flag(s_x_sat_status, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_x_sat_status, LV_OBJ_FLAG_HIDDEN);
    }

    sonde_t sondes[MAX_SONDES];
    int ns = extras_get_sondes(sondes, MAX_SONDES);
    for (int i = 0; i < MAX_SONDES; i++) {
        bool show = i < ns &&
                    radar_place(sondes[i].lat, sondes[i].lon, sondes[i].dist_km,
                                map_mode, radius_nm, &x, &y);
        if (show) {
            lv_obj_set_pos(s_x_sonde_dot[i], x - UISX(5), y - UISY(5));
            char slbl[48];
            snprintf(slbl, sizeof(slbl), "%s %s%.1f km",
                     sondes[i].type[0] ? sondes[i].type : "sonde",
                     sondes[i].vel_v >= 0 ? LV_SYMBOL_UP " " : LV_SYMBOL_DOWN " ",
                     (double)(sondes[i].alt_m / 1000.0f));
            lv_label_set_text(s_x_sonde_lbl[i], slbl);
            lv_obj_set_pos(s_x_sonde_lbl[i], x + UISX(8), y - UISY(8));
            lv_obj_clear_flag(s_x_sonde_dot[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_clear_flag(s_x_sonde_lbl[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_x_sonde_dot[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_x_sonde_lbl[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    ship_t *shp = ui_ship_buf();
    int nsh = (shp != NULL && view_shows_ships()) ? ships_get(shp, MAX_SHIPS) : 0;

    /* place everything first, then collapse overlaps into count badges */
    static int px[MAX_SHIPS], py[MAX_SHIPS];
    static bool used[MAX_SHIPS];
    int placed_idx[MAX_SHIPS];
    int placed = 0;
    for (int i = 0; i < nsh; i++) {
        if (radar_place(shp[i].lat, shp[i].lon, shp[i].dist_km,
                        map_mode, radius_nm, &x, &y)) {
            px[placed] = x;
            py[placed] = y;
            placed_idx[placed] = i;
            used[placed] = false;
            placed++;
        }
    }
    if (s_grp_ships == NULL) {
        s_grp_ships = heap_caps_malloc(MAX_SHIP_GROUPS * sizeof(*s_grp_ships),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    /* pass 1: proximity groups; pass 2: merge groups whose badges
       would overlap; then emit singles + badges */
    static int gid[MAX_SHIPS];
    static long gx[MAX_SHIPS], gy[MAX_SHIPS];
    static int gcnt[MAX_SHIPS];
    int ng = 0;
    for (int i = 0; i < placed; i++) {
        gid[i] = -1;
    }
    for (int i = 0; i < placed; i++) {
        if (gid[i] >= 0) {
            continue;
        }
        gid[i] = ng;
        gx[ng] = px[i];
        gy[ng] = py[i];
        gcnt[ng] = 1;
        for (int j = i + 1; j < placed; j++) {
            if (gid[j] < 0 &&
                abs(px[j] - (int)(gx[ng] / gcnt[ng])) < CLUSTER_PX &&
                abs(py[j] - (int)(gy[ng] / gcnt[ng])) < CLUSTER_PX) {
                gid[j] = ng;
                gx[ng] += px[j];
                gy[ng] += py[j];
                gcnt[ng]++;
            }
        }
        ng++;
    }
    /* merge until no two multi-ship badges overlap (badge ~120x40 px) */
    bool merged = true;
    while (merged) {
        merged = false;
        for (int a = 0; a < ng && !merged; a++) {
            if (gcnt[a] < 2) {
                continue;
            }
            for (int b = a + 1; b < ng; b++) {
                if (gcnt[b] < 1 || (gcnt[b] == 1 && gcnt[a] == 1)) {
                    continue;
                }
                if (gcnt[b] >= 2 || gcnt[a] >= 2) {
                    int ax = (int)(gx[a] / gcnt[a]), ay = (int)(gy[a] / gcnt[a]);
                    int bx = (int)(gx[b] / gcnt[b]), by = (int)(gy[b] / gcnt[b]);
                    if (abs(ax - bx) < 124 && abs(ay - by) < 42) {
                        for (int i = 0; i < placed; i++) {
                            if (gid[i] == b) {
                                gid[i] = a;
                            }
                        }
                        gx[a] += gx[b];
                        gy[a] += gy[b];
                        gcnt[a] += gcnt[b];
                        gcnt[b] = 0;
                        merged = true;
                        break;
                    }
                }
            }
        }
    }
    int drawn = 0, groups = 0;
    for (int g = 0; g < ng; g++) {
        if (gcnt[g] == 0) {
            continue;
        }
        if (gcnt[g] == 1) {
            for (int i = 0; i < placed && drawn < MAX_SHIP_MARKERS; i++) {
                if (gid[i] != g) {
                    continue;
                }
                const ship_t *sh1 = &shp[placed_idx[i]];
                if (s_marker_ships == NULL) {
                    break;
                }
                lv_obj_set_pos(s_x_ship_dot[drawn], px[i] - UISX(4), py[i] - UISY(4));
                s_marker_ships[drawn] = *sh1;
                lv_label_set_text(s_x_ship_lbl[drawn],
                                  sh1->name[0] ? sh1->name : "ship");
                lv_obj_set_pos(s_x_ship_lbl[drawn], px[i] + UISX(8), py[i] - UISY(8));
                lv_obj_clear_flag(s_x_ship_dot[drawn], LV_OBJ_FLAG_HIDDEN);
                lv_obj_clear_flag(s_x_ship_lbl[drawn], LV_OBJ_FLAG_HIDDEN);
                drawn++;
                break;
            }
            continue;
        }
        if (groups >= MAX_SHIP_GROUPS || s_grp_ships == NULL) {
            continue;
        }
        int m = 0;
        for (int i = 0; i < placed; i++) {
            if (gid[i] == g && m < GRP_MEMBERS) {
                s_grp_ships[groups][m++] = shp[placed_idx[i]];
            }
        }
        s_grp_count[groups] = m;
        lv_obj_t *bl = lv_obj_get_child(s_x_grp[groups], 0);
        lv_label_set_text_fmt(bl, "%s \xC2\xB7 %d", L()->lm_ships, gcnt[g]);
        lv_obj_update_layout(s_x_grp[groups]);
        lv_obj_set_pos(s_x_grp[groups],
                       (int)(gx[g] / gcnt[g]) - lv_obj_get_width(s_x_grp[groups]) / 2,
                       (int)(gy[g] / gcnt[g]) - UISY(15));
        lv_obj_clear_flag(s_x_grp[groups], LV_OBJ_FLAG_HIDDEN);
        groups++;
    }
    for (int i = drawn; i < MAX_SHIP_MARKERS; i++) {
        lv_obj_add_flag(s_x_ship_dot[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_x_ship_lbl[i], LV_OBJ_FLAG_HIDDEN);
    }
    for (int g = groups; g < MAX_SHIP_GROUPS; g++) {
        lv_obj_add_flag(s_x_grp[g], LV_OBJ_FLAG_HIDDEN);
        s_grp_count[g] = 0;
    }
}

static void render_radar_panel(void)
{
    radar_tiles_want();

    int radius_nm = settings_get()->radius_nm;
    bool map_mode = s_radar_view_ok;
    int hx = RADAR_CX, hy = RADAR_CY;
    int rpx = RADAR_R;

    if (map_mode) {
        radar_project(s_home_lat, s_home_lon, &hx, &hy);
        int ex, ey;
        radar_project(s_home_lat, s_radar_bbox[3], &ex, &ey);
        rpx = ex - hx;
        if (rpx < 20) {
            rpx = 20;
        }
        lv_obj_clear_flag(s_radar_img, LV_OBJ_FLAG_HIDDEN);
        /* single range ring on the map */
        lv_obj_clear_flag(s_radar_rings[2], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_radar_rings[2], rpx * 2, rpx * 2);
        lv_obj_set_pos(s_radar_rings[2], hx - rpx, hy - rpx);
        lv_obj_add_flag(s_radar_rings[0], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_radar_rings[1], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_radar_home, hx - UISX(5), hy - UISY(5));
        lv_label_set_text_fmt(s_radar_range, "%d %s",
                              (int)(units_dist(radius_nm * 1.852) + 0.5), units_dist_unit());
    } else {
        lv_obj_add_flag(s_radar_img, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < 3; i++) {
            int r = RADAR_R * (i + 1) / 3;
            lv_obj_clear_flag(s_radar_rings[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(s_radar_rings[i], r * 2, r * 2);
            lv_obj_set_pos(s_radar_rings[i], RADAR_CX - r, RADAR_CY - r);
        }
        lv_obj_set_pos(s_radar_home, RADAR_CX - UISX(5), RADAR_CY - UISY(5));
        lv_label_set_text_fmt(s_radar_range, L()->ring_fmt, (int)(radius_nm * 1.852 / 3));
    }

    /* Clickable 3-letter airport tags over runway-backed airports on map mode */
    if (map_mode) {
        if (strcmp(s_radar_apt_key, s_radar_key) != 0) {
            map_apts_refresh(&s_radar_view, s_radar_scale, s_radar_spx, s_radar_spy,
                             s_radar_apt_list, &s_radar_apt_count);
            strlcpy(s_radar_apt_key, s_radar_key, sizeof(s_radar_apt_key));
        }
        for (int i = 0; i < MAX_MAP_AIRPORTS; i++) {
            if (s_radar_apts[i] == NULL) {
                continue;
            }
            if (i >= s_radar_apt_count || !settings_get()->map_airports) {
                lv_obj_add_flag(s_radar_apts[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            int ax, ay;
            radar_project(s_radar_apt_list[i].lat, s_radar_apt_list[i].lon, &ax, &ay);
            if (ax < 8 || ax > RADAR_W - 34 || ay < 8 || ay > RADAR_H - 30) {
                lv_obj_add_flag(s_radar_apts[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            const char *tag = s_radar_apt_list[i].iata[0] ? s_radar_apt_list[i].iata
                                                          : s_radar_apt_list[i].icao;
            bool asel = s_radar_apt_icao[0] &&
                        strcmp(s_radar_apt_icao, s_radar_apt_list[i].icao) == 0;
            label_set_if_changed(s_radar_apts[i], tag);
            text_color_if_changed(s_radar_apts[i],
                                  asel ? COL_SEL_PLANE : lv_color_hex(0x5eead4));
            lv_obj_set_style_border_color(s_radar_apts[i],
                                          asel ? COL_SEL_PLANE : lv_color_hex(0x2d6a62), 0);
            obj_set_pos_if_changed(s_radar_apts[i], ax - UISX(14), ay + UISY(12));
            lv_obj_clear_flag(s_radar_apts[i], LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        for (int i = 0; i < MAX_MAP_AIRPORTS; i++) {
            if (s_radar_apts[i] != NULL) {
                lv_obj_add_flag(s_radar_apts[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    const aircraft_t *selac = (s_selected >= 0 && s_selected < s_shown_count)
                                  ? &s_shown[s_selected].ac : NULL;
    const amb_target_t *ext_ac = NULL;
    if (s_radar_ext_hex[0]) {
        for (int i = 0; i < s_all_count; i++) {
            if (strcmp(s_all[i].hex, s_radar_ext_hex) == 0) {
                ext_ac = &s_all[i];
                break;
            }
        }
        if (ext_ac == NULL) {
            s_radar_ext_hex[0] = '\0';
        }
    }
    bool planes_on = view_shows_planes();
    bool trails_on = settings_get()->show_trails && s_radar_trail_pts != NULL && s_radar_trail_alt != NULL;
    bool smooth_on = settings_get()->smooth_motion;
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_radar_trail_n[i] = 0;
        if (!planes_on || i >= s_all_count || s_all[i].dist_nm < 0) {
            lv_obj_add_flag(s_radar_dots[i], LV_OBJ_FLAG_HIDDEN);
            if (s_radar_trails[i] != NULL) {
                lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
            }
            continue;
        }
        const amb_target_t *t = &s_all[i];
        double plat, plon;
        float ptrk;
        motion_get_pos(i, &plat, &plon, &ptrk);
        double fx, fy;
        if (map_mode) {
            radar_project_f(plat, plon, &fx, &fy);
            if (fx < -14.0 || fx > RADAR_W + 14.0 || fy < -14.0 || fy > RADAR_H + 14.0) {
                lv_obj_add_flag(s_radar_dots[i], LV_OBJ_FLAG_HIDDEN);
                if (s_radar_trails[i] != NULL) {
                    lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
                }
                continue;
            }
        } else {
            float dnm = t->dist_nm;
            float bdeg = t->dir_deg;
            if (smooth_on && s_home_ok) {
                dnm = (float)(geo_haversine_km(s_home_lat, s_home_lon, plat, plon) / 1.852);
                bdeg = (float)geo_bearing_deg(s_home_lat, s_home_lon, plat, plon);
            }
            if (dnm > (float)radius_nm) {
                lv_obj_add_flag(s_radar_dots[i], LV_OBJ_FLAG_HIDDEN);
                if (s_radar_trails[i] != NULL) {
                    lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
                }
                continue;
            }
            double frac = (double)dnm / (double)radius_nm;
            double rad = (double)bdeg * (M_PI / 180.0);
            fx = RADAR_CX + sin(rad) * frac * RADAR_R;
            fy = RADAR_CY - cos(rad) * frac * RADAR_R;
        }
        int x = (int)lround(fx);
        int y = (int)lround(fy);
        bool sel = ext_ac != NULL
                       ? (t == ext_ac)
                       : (selac != NULL &&
                          ((selac->hex[0] && strcmp(t->hex, selac->hex) == 0) ||
                           (selac->callsign[0] && strcmp(t->callsign, selac->callsign) == 0)));
        lv_color_t pcol = sel ? COL_SEL_PLANE : alt_color(t->alt_ft, t->ground);
        uint32_t bub_idx = s_radar_card.box != NULL ? lv_obj_get_index(s_radar_card.box) : 0;
        if (trails_on && s_radar_trails[i] != NULL) {
            static float tlat[TRAIL_LEN], tlon[TRAIL_LEN];
            static int16_t talt[TRAIL_LEN];
            int tn = trails_get_alt(t->hex, tlat, tlon, talt, TRAIL_LEN);
            bool add_tip = smooth_on && i < s_mot_count && s_mot[i].valid;
            lv_point_t *pts = s_radar_trail_pts[i];
            int16_t *alts = s_radar_trail_alt[i];
            int n = 0;
            for (int k = 0; k < tn; k++) {
                int px, py;
                if (map_mode) {
                    radar_project(tlat[k], tlon[k], &px, &py);
                } else if (s_home_ok) {
                    float dnm = (float)(geo_haversine_km(s_home_lat, s_home_lon, tlat[k], tlon[k]) / 1.852);
                    float bdeg = (float)geo_bearing_deg(s_home_lat, s_home_lon, tlat[k], tlon[k]);
                    float frac = dnm / (float)radius_nm;
                    if (frac > 1.0f) frac = 1.0f;
                    float rad = bdeg * (float)M_PI / 180.0f;
                    px = RADAR_CX + (int)lroundf(sinf(rad) * frac * RADAR_R);
                    py = RADAR_CY - (int)lroundf(cosf(rad) * frac * RADAR_R);
                } else {
                    break;
                }
                if (n > 0 && abs(px - pts[n - 1].x) > RADAR_W / 2) {
                    n = 0;   /* antimeridian wrap: restart segment */
                }
                pts[n].x = (lv_coord_t)px;
                pts[n].y = (lv_coord_t)py;
                alts[n] = talt[k];
                n++;
            }
            if (add_tip && n > 0 && n <= TRAIL_LEN) {
                pts[n].x = (lv_coord_t)x;
                pts[n].y = (lv_coord_t)y;
                alts[n] = t->ground ? -1 : (int16_t)(t->alt_ft > 0 ? t->alt_ft / 100 : 0);
                n++;
            }
            if (n >= 2) {
                s_radar_trail_n[i] = (uint8_t)n;
                trail_gfx_update(s_radar_trails[i], &s_radar_trail_gfx[i],
                                 (uint8_t)n, sel ? 3 : 2,
                                 sel ? LV_OPA_COVER : LV_OPA_60);
                if (sel && bub_idx >= 2 * MAX_AIRCRAFT) {
                    uint32_t top = bub_idx - MAX_AIRCRAFT - 1;
                    if (lv_obj_get_index(s_radar_trails[i]) != top) {
                        lv_obj_move_to_index(s_radar_trails[i], (int32_t)top);
                    }
                }
            } else {
                s_radar_trail_gfx[i].n = 0;
                lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
            }
        } else if (s_radar_trails[i] != NULL) {
            s_radar_trail_gfx[i].n = 0;
            lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
        }
        float rang = (t->fcls == FSPR_BALLOON || t->fcls == FSPR_DRONE) ? 0.0f : ptrk;
        plane_gfx_set(s_radar_dots[i], &s_radar_plane_gfx[i],
                      class_sprite(t->fcls), pcol, (float)fx, (float)fy,
                      rang, (float)UIZOOM(232) / 256.0f);
        if (sel && bub_idx >= 1) {
            uint32_t top = bub_idx - 1;
            if (lv_obj_get_index(s_radar_dots[i]) != top) {
                lv_obj_move_to_index(s_radar_dots[i], (int32_t)top);
            }
        }
    }
    if (map_mode && s_radar_apt_icao[0] && s_radar_apt_card.box != NULL) {
        double alat = s_home_lat, alon = s_home_lon;
        for (int i = 0; i < s_radar_apt_count; i++) {
            if (strcmp(s_radar_apt_list[i].icao, s_radar_apt_icao) == 0) {
                alat = s_radar_apt_list[i].lat;
                alon = s_radar_apt_list[i].lon;
                break;
            }
        }
        apt_card_update(&s_radar_apt_card, s_radar_apt_icao, alat, alon);
        lv_obj_clear_flag(s_radar_apt_card.box, LV_OBJ_FLAG_HIDDEN);
        if (s_radar_card.box != NULL) {
            lv_obj_add_flag(s_radar_card.box, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        if (s_radar_apt_card.box != NULL) {
            lv_obj_add_flag(s_radar_apt_card.box, LV_OBJ_FLAG_HIDDEN);
        }
        if (planes_on && ext_ac != NULL && !s_radar_bub_off && s_radar_card.box != NULL) {
            const route_info_t *ert = routes_get_cached(ext_ac->callsign);
            if (ert != NULL && !ert->valid) {
                ert = NULL;
            }
            const char *airline = (ert != NULL && ert->airline_name[0]) ? ert->airline_name : "";
            const char *lcode = NULL;
            char prefix[4] = {0};
            if (ert != NULL && ert->airline_icao[0]) {
                lcode = ert->airline_icao;
            } else if (isalpha((unsigned char)ext_ac->callsign[0]) &&
                       isalpha((unsigned char)ext_ac->callsign[1]) &&
                       isalpha((unsigned char)ext_ac->callsign[2])) {
                memcpy(prefix, ext_ac->callsign, 3);
                lcode = prefix;
            }
            if (!airline[0] && lcode != NULL) {
                const char *an = airlines_get_cached(lcode);
                if (an != NULL) {
                    airline = an;
                }
            }
            flight_card_update(&s_radar_card,
                               ext_ac->callsign[0] ? ext_ac->callsign : ext_ac->hex,
                               airline, ext_ac->type_icao, lcode, ert,
                               ext_ac->lat, ext_ac->lon, true,
                               ext_ac->alt_ft, ext_ac->ground,
                               ext_ac->gs_kts, ext_ac->dist_nm);
            lv_obj_clear_flag(s_radar_card.box, LV_OBJ_FLAG_HIDDEN);
        } else if (planes_on && selac != NULL && !s_radar_bub_off && s_radar_card.box != NULL) {
            const route_info_t *srt = s_shown[s_selected].route.callsign[0] &&
                                      s_shown[s_selected].route.valid
                                          ? &s_shown[s_selected].route : NULL;
            const char *lcode = airline_code(selac, &s_shown[s_selected].route);
            const char *tstr = selac->type_desc[0] ? selac->type_desc : selac->type_icao;
            flight_card_update(&s_radar_card,
                               selac->callsign[0] ? selac->callsign : selac->hex,
                               s_shown[s_selected].airline, tstr, lcode, srt,
                               selac->lat, selac->lon, selac->has_pos,
                               selac->alt_baro_ft, selac->on_ground,
                               selac->gs_kts, selac->dist_nm);
            lv_obj_clear_flag(s_radar_card.box, LV_OBJ_FLAG_HIDDEN);
        } else if (s_radar_card.box != NULL) {
            lv_obj_add_flag(s_radar_card.box, LV_OBJ_FLAG_HIDDEN);
        }
    }
    render_radar_extras(map_mode, radius_nm);
    render_airspaces(map_mode);
}

/* ---------- full-screen ambient screensaver ---------- */

static void render_ambient(void);

/* Upscale the rendered map in place around (px,py) so the observation
 * circle spans the full screen height. One-time cost in the worker task;
 * the displayed image stays a plain untransformed bitmap. */
static void fb_upscale_row(const uint16_t *fb, uint16_t *out, int W, int H,
                           int px, int py, float k, int y)
{
    float sy = py + (y - py) / k;
    int y0 = (int)sy;
    float fy = sy - y0;
    if (y0 < 0) { y0 = 0; fy = 0; }
    if (y0 > H - 2) { y0 = H - 2; fy = 1; }
    for (int x = 0; x < W; x++) {
        float sx = px + (x - px) / k;
        int x0 = (int)sx;
        float fx = sx - x0;
        if (x0 < 0) { x0 = 0; fx = 0; }
        if (x0 > W - 2) { x0 = W - 2; fx = 1; }
        uint16_t c00 = fb[y0 * W + x0], c01 = fb[y0 * W + x0 + 1];
        uint16_t c10 = fb[(y0 + 1) * W + x0], c11 = fb[(y0 + 1) * W + x0 + 1];
        float w00 = (1 - fx) * (1 - fy), w01 = fx * (1 - fy);
        float w10 = (1 - fx) * fy, w11 = fx * fy;
        int r = (int)((c00 >> 11) * w00 + (c01 >> 11) * w01 +
                      (c10 >> 11) * w10 + (c11 >> 11) * w11);
        int g = (int)(((c00 >> 5) & 0x3F) * w00 + ((c01 >> 5) & 0x3F) * w01 +
                      ((c10 >> 5) & 0x3F) * w10 + ((c11 >> 5) & 0x3F) * w11);
        int b = (int)((c00 & 0x1F) * w00 + (c01 & 0x1F) * w01 +
                      (c10 & 0x1F) * w10 + (c11 & 0x1F) * w11);
        out[x] = (uint16_t)((r << 11) | (g << 5) | b);
    }
}

/* Magnify the frame by k >= 1 around (px,py), in place with one row of
 * scratch. A row above py only reads rows at or below itself (its source
 * lies between it and py), so rows are done top-down to py; rows below py
 * read at or above themselves, so bottom-up. A full scratch frame (768 KB)
 * used to be allocated here: on a tight S3 it either took PSRAM down to a
 * few KB or failed, and then the map silently kept its native framing
 * while planes were placed for the stretched one. Every caller's buffer
 * is off screen or frozen while this runs. */
static void fb_upscale(uint16_t *fb, int W, int H, int px, int py, float k)
{
    if (k < 1.0f) {
        return;
    }
    uint16_t *row = heap_caps_malloc((size_t)W * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (row == NULL) {
        return;
    }
    if (py < 0) py = 0;
    if (py > H - 1) py = H - 1;
    int n = 0;
    for (int y = 0; y < py; y++, n++) {
        if ((n & 63) == 63) {
            vTaskDelay(1);      /* let IDLE0 feed the task watchdog */
        }
        fb_upscale_row(fb, row, W, H, px, py, k, y);
        memcpy(fb + (size_t)y * W, row, (size_t)W * 2);
    }
    for (int y = H - 1; y >= py; y--, n++) {
        if ((n & 63) == 63) {
            vTaskDelay(1);
        }
        fb_upscale_row(fb, row, W, H, px, py, k, y);
        memcpy(fb + (size_t)y * W, row, (size_t)W * 2);
    }
    free(row);
}

static void amb_img_fit(void);

/* In-place recompose freeze: when the ambient map has to be rebuilt in
 * its own displayed canvas (no PSRAM for an off-screen copy), LVGL would
 * show the half-built frame - a black screen with map patches around the
 * moving planes for 10-15 s every 10 minutes. Pausing the display refresh
 * keeps the last finished frame on the panel instead; touch input still
 * works, and a timer thaws it if a render ever hangs. LVGL lock held. */
static bool s_amb_frozen;
static int64_t s_amb_frozen_at;
static lv_timer_t *s_amb_thaw_timer;

static void amb_thaw(void)
{
    if (!s_amb_frozen) {
        return;
    }
    s_amb_frozen = false;
    ESP_LOGI("ui", "ambient map refreshed in place, screen held %d ms",
             (int)((esp_timer_get_time() - s_amb_frozen_at) / 1000));
    if (s_amb_thaw_timer != NULL) {
        lv_timer_del(s_amb_thaw_timer);
        s_amb_thaw_timer = NULL;
    }
    lv_disp_t *d = lv_disp_get_default();
    if (d != NULL && d->refr_timer != NULL) {
        lv_timer_resume(d->refr_timer);
    }
    lv_obj_invalidate(lv_scr_act());
    lv_obj_invalidate(lv_layer_top());
}

static void amb_thaw_cb(lv_timer_t *t)
{
    (void)t;
    s_amb_thaw_timer = NULL;   /* one-shot: LVGL frees it after this call */
    amb_thaw();
}

static void amb_freeze(void)
{
    lv_disp_t *d = lv_disp_get_default();
    if (s_amb_frozen || d == NULL || d->refr_timer == NULL) {
        return;
    }
    lv_timer_pause(d->refr_timer);
    s_amb_frozen = true;
    s_amb_frozen_at = esp_timer_get_time();
    s_amb_thaw_timer = lv_timer_create(amb_thaw_cb, 30000, NULL);
    lv_timer_set_repeat_count(s_amb_thaw_timer, 1);
}

static void amb_tiles_job(void)
{
    char key[48];
    double b[4];
    strlcpy(key, s_amb_key, sizeof(key));
    memcpy(b, s_amb_bbox, sizeof(b));

    /* Composes in its own canvas: with the flash tile cache a render is
     * fast and nearly always complete, and skipping the background flood
     * on same-area re-renders (tilemap TM_NO_FLOOD) means a visible retry
     * morphs into the fresh frame instead of flashing dark. */
    uint16_t *scratch = s_amb_tiles;
    /* Refreshing a view already on screen (10-minute rain recompose,
     * partial retry): compose off screen when PSRAM has room to spare.
     * Rewriting the displayed canvas let every LVGL redraw of the range
     * ring's box show the half-built frame, a blank band across the map
     * several times an hour (#48). The margin keeps tile decoding (which
     * also needs big blocks, and the 7B is tight) from starving; without
     * it the old in-place path remains. */
    const size_t amb_bytes = (size_t)AMB_RENDER_W * AMB_RENDER_H * 2;
    uint16_t *offscreen = NULL;
    if (s_amb_view_ok &&
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) > amb_bytes + 1024 * 1024) {
        offscreen = heap_caps_malloc(amb_bytes, MALLOC_CAP_SPIRAM);
    }
    if (offscreen != NULL) {
        scratch = offscreen;
    } else if (lvgl_port_lock(1000)) {
        if (s_amb != NULL && s_amb_view_ok) {
            /* refresh of a finished frame on screen: keep showing it (a
             * first render has nothing worth keeping, so no freeze) */
            amb_freeze();
        }
        s_amb_view_ok = false;   /* canvas is being rewritten */
        lvgl_port_unlock();
    }
    tile_view_t view;
    bool ok = scratch != NULL &&
              tilemap_render(scratch, AMB_RENDER_W, AMB_RENDER_H, b[0], b[1], b[2], b[3], &view);
    if (ok && offscreen == NULL && view.missing > 0) {
        /* in place the old frame is gone already: one more pass right
         * away (the tiles that did arrive now come from RAM) beats
         * unfreezing onto dark holes until the 20 s retry */
        tile_view_t again;
        if (tilemap_render(scratch, AMB_RENDER_W, AMB_RENDER_H, b[0], b[1], b[2], b[3], &again)) {
            view = again;
        }
    }
    if (ok) {
        runways_draw(scratch, AMB_RENDER_W, AMB_RENDER_H, &view);
    }

        float scale = 1.0f;
        int hx = AMB_RENDER_W / 2, hy = AMB_RENDER_H / 2;
        if (ok) {
            /* Integer tile zooms rarely land exactly; pre-stretch the map
             * once so the observation circle spans the full height. */
            int ex, ey;
            tilemap_project(&view, s_home_lat, s_home_lon, &hx, &hy);
            double rkm = settings_get()->radius_nm * 1.852;
            tilemap_project(&view, s_home_lat + rkm / 111.0, s_home_lon, &ex, &ey);
            float r = (float)(hy - ey);
            float half = (float)(AMB_RENDER_H / 2);
            if (r > 20.0f && r < half) {
                scale = half / r;
                if (scale > 2.5f) {
                    scale = 2.5f;
                }
            }
            if (scale > 1.05f) {
                fb_upscale(scratch, AMB_RENDER_W, AMB_RENDER_H, hx, hy, scale);
            } else {
                scale = 1.0f;
            }
        }

        if (lvgl_port_lock(-1)) {
        ok = ok && s_amb_tiles != NULL;   /* boot-allocated */
        if (ok && offscreen != NULL && view.missing > s_amb_missing) {
            ok = false;   /* keep the more complete frame already shown */
        }
        if (ok && offscreen != NULL) {
            memcpy(s_amb_tiles, offscreen, amb_bytes);
        }
        if (ok) {
            s_amb_view = view;
            s_amb_view_ok = true;
            s_amb_apt_built = false;
            s_amb_missing = view.missing;
            s_amb_scale = scale;
            s_amb_px = hx;
            s_amb_py = hy;
            s_amb_tiles_dsc.header.always_zero = 0;
            s_amb_tiles_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
            s_amb_tiles_dsc.header.w = AMB_RENDER_W;
            s_amb_tiles_dsc.header.h = AMB_RENDER_H;
            s_amb_tiles_dsc.data = (const uint8_t *)s_amb_tiles;
            s_amb_tiles_dsc.data_size = (size_t)AMB_RENDER_W * AMB_RENDER_H * 2;
            if (s_amb != NULL && s_amb_img != NULL) {
                lv_img_set_src(s_amb_img, &s_amb_tiles_dsc);
                amb_img_fit();
                if (s_amb_note != NULL) {
                    lv_obj_add_flag(s_amb_note, LV_OBJ_FLAG_HIDDEN);
                }
                render_ambient();
            }
        }
        amb_thaw();
        lvgl_port_unlock();
    }
    bool was_off = offscreen != NULL;
    free(offscreen);
    ESP_LOGI("ui", "ambient tiles: %s (scale %.2f%s)", ok ? "ok" : "FAILED",
             (double)scale, was_off ? ", off screen" : "");
    s_amb_busy = false;
}

/* Bundled 800x400 world.png zoomed to fill the ambient screen (1.0 on the
   800x480 boards, which keeps the historical layout pixel-identical). */
static float amb_world_scale(void)
{
    float kx = (float)SCR_W / 800.0f;
    float ky = (float)(SCR_H - 80) / 400.0f;
    return kx < ky ? kx : ky;
}

/* Attach geometry for the (possibly design-space) ambient canvas: LVGL
 * zooms around the widget center, so position the nominal box centered
 * and let the uniform zoom fill the panel. Identity on 800x480. */
static void amb_img_fit(void)
{
    if (SCR_W > AMB_RENDER_W) {
        lv_img_set_zoom(s_amb_img, (uint16_t)(AMB_ZOOM_K * 256.0f + 0.5f));
        lv_obj_set_pos(s_amb_img, SCR_W / 2 - AMB_RENDER_W / 2,
                       SCR_H / 2 - AMB_RENDER_H / 2);
    } else {
        lv_img_set_zoom(s_amb_img, LV_IMG_ZOOM_NONE);
        lv_obj_set_pos(s_amb_img, 0, 0);
    }
}

static void amb_proj_f(double lat, double lon, double *x, double *y)
{
    if (s_amb_view_ok) {
        double fx, fy;
        tilemap_project_f(&s_amb_view, lat, lon, &fx, &fy);
        if (s_amb_scale != 1.0f) {
            fx = s_amb_px + (fx - s_amb_px) * (double)s_amb_scale;
            fy = s_amb_py + (fy - s_amb_py) * (double)s_amb_scale;
        }
        /* render space -> screen space (identity on 800x480 panels) */
        *x = SCR_W / 2.0 + (fx - AMB_RENDER_W / 2.0) * (double)AMB_ZOOM_K;
        *y = SCR_H / 2.0 + (fy - AMB_RENDER_H / 2.0) * (double)AMB_ZOOM_K;
        return;
    }
    float k = amb_world_scale();
    *x = SCR_W / 2.0 + ((lon + 180.0) / 360.0 - 0.5) * 800.0 * k;
    *y = 40.0 + (SCR_H - 80) / 2.0 +
         ((90.0 - lat) / 180.0 - 0.5) * 400.0 * k;
}

static void amb_proj(double lat, double lon, lv_coord_t *x, lv_coord_t *y)
{
    double fx, fy;
    amb_proj_f(lat, lon, &fx, &fy);
    *x = (lv_coord_t)lround(fx);
    *y = (lv_coord_t)lround(fy);
}

static void amb_proj_i(double lat, double lon, int *x, int *y)
{
    lv_coord_t xx, yy;
    amb_proj(lat, lon, &xx, &yy);
    *x = xx;
    *y = yy;
}

static void amb_spawn_tiles(void)
{
    if (!s_home_ok || s_amb_busy || s_amb_lent) {
        return;
    }
    int radius_nm = settings_get()->radius_nm;
    double rkm = radius_nm * 1.852;
    double dlat = rkm / 111.0;
    double dlon = rkm / (111.0 * cos(s_home_lat * M_PI / 180.0));
    s_amb_bbox[0] = s_home_lat - dlat;
    s_amb_bbox[1] = s_home_lat + dlat;
    s_amb_bbox[2] = s_home_lon - dlon;
    s_amb_bbox[3] = s_home_lon + dlon;
    snprintf(s_amb_key, sizeof(s_amb_key), "amb");
    s_amb_last_try = esp_timer_get_time() / 1000;
    ESP_LOGI("ui", "ambient tiles: spawning worker");
    s_amb_busy = true;
    if (!tilemap_worker_submit(amb_tiles_job)) {
        ESP_LOGE("ui", "ambient tiles: worker queue full");
        s_amb_busy = false;
    }
}

/* Fetch and persist the screensaver's map right after boot, while PSRAM
 * still has room for TLS and tile decoding: the flash tile cache then
 * serves every later ambient render offline, so the screensaver works
 * no matter how tight memory is by the time it first engages. */
void ui_prewarm_ambient(void)
{
    if (!s_amb_view_ok) {
        amb_spawn_tiles();
    }
}

static void render_ambient(void)
{
    if (s_amb == NULL) {
        return;
    }
    if (s_amb_retro) {
        render_retro_panel();
        return;
    }
    /* tile fetch failed or was partial (offline blip): retry every 20 s
     * until the view is complete. With the rain overlay on, a complete
     * view also recomposes every 10 minutes (the retro scope's cadence):
     * the radar frame is baked into the tiles, so without this the
     * screensaver kept the weather from whenever it was opened, frozen
     * all night (#21). Base tiles come from the flash cache and
     * TM_NO_FLOOD morphs the visible frame, so the refresh is cheap
     * and easy on the eyes. */
    int64_t now_ms = esp_timer_get_time() / 1000;
    bool rain_stale = settings_get()->rain_overlay && s_amb_view_ok &&
                      s_amb_missing == 0 &&
                      now_ms - s_amb_last_try > 10 * 60 * 1000;
    if ((!s_amb_view_ok || s_amb_missing > 0 || rain_stale) &&
        !s_amb_busy && s_home_ok && now_ms - s_amb_last_try > 20000) {
        amb_spawn_tiles();
    }
    /* observation circle: everything outside it is simply not queried */
    if (s_amb_ring != NULL && s_amb_view_ok && s_home_ok) {
        lv_coord_t hx, hy, ex, ey;
        amb_proj(s_home_lat, s_home_lon, &hx, &hy);
        double rkm = settings_get()->radius_nm * 1.852;
        amb_proj(s_home_lat + rkm / 111.0, s_home_lon, &ex, &ey);
        lv_coord_t r = hy - ey;
        if (r > 10) {
            lv_obj_set_size(s_amb_ring, r * 2, r * 2);
            lv_obj_set_pos(s_amb_ring, hx - r, hy - r);
            lv_obj_clear_flag(s_amb_ring, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(s_amb_home, hx - UISX(4), hy - UISY(4));
            lv_obj_clear_flag(s_amb_home, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_amb_view_ok && settings_get()->airspace_amb) {
        asp_layer_draw(&s_asp_amb, s_amb, s_amb_img, amb_proj_i, SCR_W, SCR_H);
    } else {
        asp_layer_hide(&s_asp_amb);
    }
    /* Clickable 3-letter airport tags over runway-backed airports */
    if (s_amb_view_ok && s_home_ok) {
        if (!s_amb_apt_built) {
            map_apts_refresh(&s_amb_view, s_amb_scale, s_amb_px, s_amb_py,
                             s_amb_apt_list, &s_amb_apt_count);
            s_amb_apt_built = true;
        }
        for (int i = 0; i < MAX_MAP_AIRPORTS; i++) {
            if (s_amb_apts[i] == NULL) {
                continue;
            }
            if (i >= s_amb_apt_count || !settings_get()->map_airports) {
                lv_obj_add_flag(s_amb_apts[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_coord_t ax, ay;
            amb_proj(s_amb_apt_list[i].lat, s_amb_apt_list[i].lon, &ax, &ay);
            if (ax < 8 || ax > SCR_W - 36 || ay < 8 || ay > SCR_H - 30) {
                lv_obj_add_flag(s_amb_apts[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            const char *tag = s_amb_apt_list[i].iata[0] ? s_amb_apt_list[i].iata
                                                        : s_amb_apt_list[i].icao;
            bool asel = s_amb_apt_icao[0] &&
                        strcmp(s_amb_apt_icao, s_amb_apt_list[i].icao) == 0;
            label_set_if_changed(s_amb_apts[i], tag);
            text_color_if_changed(s_amb_apts[i],
                                  asel ? COL_SEL_PLANE : lv_color_hex(0x5eead4));
            lv_obj_set_style_border_color(s_amb_apts[i],
                                          asel ? COL_SEL_PLANE : lv_color_hex(0x2d6a62), 0);
            obj_set_pos_if_changed(s_amb_apts[i], ax - UISX(14), ay + UISY(12));
            lv_obj_clear_flag(s_amb_apts[i], LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        for (int i = 0; i < MAX_MAP_AIRPORTS; i++) {
            if (s_amb_apts[i] != NULL) {
                lv_obj_add_flag(s_amb_apts[i], LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    /* Local view without a tile projection (alloc or fetch failed, retried
     * above): the world-map fallback math would collapse every aircraft in
     * a 30 nm radius into one false blob (issue #12), so draw none. The
     * world projection stays for the pre-location boot state only. */
    bool proj_usable = s_amb_view_ok || !s_home_ok;
    /* every aircraft in range gets a sprite (and optional trail underneath) */
    bool amb_trails_on = settings_get()->show_trails && s_amb_trail_pts != NULL && s_amb_trail_alt != NULL;
    bool amb_smooth_on = settings_get()->smooth_motion;
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_amb_trail_n[i] = 0;
        if (i >= s_all_count || !proj_usable) {
            lv_obj_add_flag(s_amb_planes[i], LV_OBJ_FLAG_HIDDEN);
            if (s_amb_trails[i] != NULL) {
                s_amb_trail_gfx[i].n = 0;
                lv_obj_add_flag(s_amb_trails[i], LV_OBJ_FLAG_HIDDEN);
            }
            continue;
        }
        double plat, plon;
        float ptrk;
        motion_get_pos(i, &plat, &plon, &ptrk);
        double fx, fy;
        amb_proj_f(plat, plon, &fx, &fy);
        if (fx < -14.0 || fx > SCR_W + 14.0 || fy < -14.0 || fy > SCR_H + 14.0) {
            lv_obj_add_flag(s_amb_planes[i], LV_OBJ_FLAG_HIDDEN);
            if (s_amb_trails[i] != NULL) {
                s_amb_trail_gfx[i].n = 0;
                lv_obj_add_flag(s_amb_trails[i], LV_OBJ_FLAG_HIDDEN);
            }
            continue;
        }
        lv_coord_t x = (lv_coord_t)lround(fx);
        lv_coord_t y = (lv_coord_t)lround(fy);
        bool sel = s_amb_sel_cs[0] && strcmp(s_all[i].callsign, s_amb_sel_cs) == 0;
        lv_color_t pcol = sel ? COL_SEL_PLANE : alt_color(s_all[i].alt_ft, s_all[i].ground);
        uint32_t lbl0_idx = s_amb_lbls[0] != NULL ? lv_obj_get_index(s_amb_lbls[0]) : 0;
        if (amb_trails_on && s_amb_trails[i] != NULL) {
            static float tlat[TRAIL_LEN], tlon[TRAIL_LEN];
            static int16_t talt[TRAIL_LEN];
            int tn = trails_get_alt(s_all[i].hex, tlat, tlon, talt, TRAIL_LEN);
            bool add_tip = amb_smooth_on && i < s_mot_count && s_mot[i].valid;
            lv_point_t *pts = s_amb_trail_pts[i];
            int16_t *alts = s_amb_trail_alt[i];
            int n = 0;
            for (int k = 0; k < tn; k++) {
                lv_coord_t px, py;
                amb_proj(tlat[k], tlon[k], &px, &py);
                if (n > 0 && abs(px - pts[n - 1].x) > SCR_W / 2) {
                    n = 0;
                }
                pts[n].x = px;
                pts[n].y = py;
                alts[n] = talt[k];
                n++;
            }
            if (add_tip && n > 0 && n <= TRAIL_LEN) {
                pts[n].x = x;
                pts[n].y = y;
                alts[n] = s_all[i].ground ? -1
                                          : (int16_t)(s_all[i].alt_ft > 0 ? s_all[i].alt_ft / 100 : 0);
                n++;
            }
            if (n >= 2) {
                s_amb_trail_n[i] = (uint8_t)n;
                trail_gfx_update(s_amb_trails[i], &s_amb_trail_gfx[i],
                                 (uint8_t)n, sel ? 3 : 2,
                                 sel ? LV_OPA_COVER : LV_OPA_60);
                if (sel && lbl0_idx >= 2 * MAX_AIRCRAFT) {
                    uint32_t top = lbl0_idx - MAX_AIRCRAFT - 1;
                    if (lv_obj_get_index(s_amb_trails[i]) != top) {
                        lv_obj_move_to_index(s_amb_trails[i], (int32_t)top);
                    }
                }
            } else {
                s_amb_trail_gfx[i].n = 0;
                lv_obj_add_flag(s_amb_trails[i], LV_OBJ_FLAG_HIDDEN);
            }
        } else if (s_amb_trails[i] != NULL) {
            s_amb_trail_gfx[i].n = 0;
            lv_obj_add_flag(s_amb_trails[i], LV_OBJ_FLAG_HIDDEN);
        }
        float aang = (s_all[i].fcls == FSPR_BALLOON || s_all[i].fcls == FSPR_DRONE) ? 0.0f : ptrk;
        plane_gfx_set(s_amb_planes[i], &s_amb_plane_gfx[i],
                      class_sprite(s_all[i].fcls), pcol, (float)fx, (float)fy,
                      aang, (float)UIZOOM(256) / 256.0f);
        if (sel && lbl0_idx >= 1) {
            uint32_t top = lbl0_idx - 1;
            if (lv_obj_get_index(s_amb_planes[i]) != top) {
                lv_obj_move_to_index(s_amb_planes[i], (int32_t)top);
            }
        }
    }

    /* static bottom-left info card: airport card OR tapped aircraft card */
    if (s_amb_view_ok && s_amb_apt_icao[0] && s_amb_apt_card.box != NULL) {
        double alat = s_home_lat, alon = s_home_lon;
        for (int i = 0; i < s_amb_apt_count; i++) {
            if (strcmp(s_amb_apt_list[i].icao, s_amb_apt_icao) == 0) {
                alat = s_amb_apt_list[i].lat;
                alon = s_amb_apt_list[i].lon;
                break;
            }
        }
        apt_card_update(&s_amb_apt_card, s_amb_apt_icao, alat, alon);
        lv_obj_clear_flag(s_amb_apt_card.box, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_amb_apt_card.box);
        if (s_amb_card.box != NULL) {
            lv_obj_add_flag(s_amb_card.box, LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        if (s_amb_apt_card.box != NULL) {
            lv_obj_add_flag(s_amb_apt_card.box, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_amb_card.box != NULL) {
            int sel = -1;
            for (int i = 0; proj_usable && s_amb_sel_cs[0] && i < s_all_count; i++) {
                if (strcmp(s_all[i].callsign, s_amb_sel_cs) == 0) {
                    sel = i;
                    break;
                }
            }
            if (sel >= 0) {
                const amb_target_t *at = &s_all[sel];
                const shown_flight_t *sf = NULL;
                for (int j = 0; j < s_shown_count; j++) {
                    if ((at->hex[0] && strcmp(s_shown[j].ac.hex, at->hex) == 0) ||
                        (at->callsign[0] && strcmp(s_shown[j].ac.callsign, at->callsign) == 0)) {
                        sf = &s_shown[j];
                        break;
                    }
                }
                const route_info_t *rt = (sf != NULL && sf->route.callsign[0] && sf->route.valid)
                                             ? &sf->route : routes_get_cached(at->callsign);
                if (rt != NULL && !rt->valid) {
                    rt = NULL;
                }
                const char *airline = (sf != NULL && sf->airline[0]) ? sf->airline
                                      : (rt != NULL ? rt->airline_name : "");
                const char *tstr = sf != NULL
                                       ? (sf->ac.type_desc[0] ? sf->ac.type_desc : sf->ac.type_icao)
                                       : at->type_icao;
                const char *lcode = NULL;
                char prefix[4] = {0};
                if (sf != NULL) {
                    lcode = airline_code(&sf->ac, &sf->route);
                } else if (rt != NULL && rt->airline_icao[0]) {
                    lcode = rt->airline_icao;
                } else if (isalpha((unsigned char)at->callsign[0]) &&
                           isalpha((unsigned char)at->callsign[1]) &&
                           isalpha((unsigned char)at->callsign[2])) {
                    memcpy(prefix, at->callsign, 3);
                    lcode = prefix;
                }
                if (!airline[0] && lcode != NULL) {
                    const char *an = airlines_get_cached(lcode);
                    if (an != NULL) {
                        airline = an;
                    }
                }
                flight_card_update(&s_amb_card,
                                   at->callsign[0] ? at->callsign : at->hex,
                                   airline, tstr, lcode, rt,
                                   at->lat, at->lon, true,
                                   at->alt_ft, at->ground, at->gs_kts, at->dist_nm);
                lv_obj_clear_flag(s_amb_card.box, LV_OBJ_FLAG_HIDDEN);
                lv_obj_move_foreground(s_amb_card.box);
            } else {
                lv_obj_add_flag(s_amb_card.box, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }

    /* info bubbles only for the nearest ones, to keep the map readable */
    lv_area_t placed[MAX_SHOWN];
    int nplaced = 0;
    for (int i = 0; i < MAX_SHOWN; i++) {
        if (i >= s_shown_count || !s_shown[i].ac.has_pos) {
            lv_obj_add_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        const aircraft_t *ac = &s_shown[i].ac;
        double alat = ac->lat, alon = ac->lon;
        float atrk = ac->track_deg;
        int mi = motion_find_hex(ac->hex);
        if (mi >= 0) {
            motion_get_pos(mi, &alat, &alon, &atrk);
        }
        lv_coord_t x, y;
        amb_proj(alat, alon, &x, &y);
        if (x < -14 || x > SCR_W + 14 || y < -14 || y > SCR_H + 14) {
            lv_obj_add_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }

        const route_info_t *rt = s_shown[i].route.callsign[0] && s_shown[i].route.valid
                                     ? &s_shown[i].route : NULL;
        char txt[64];
        if (rt != NULL) {
            snprintf(txt, sizeof(txt), "%s\n%s " LV_SYMBOL_RIGHT " %s",
                     ac->callsign[0] ? ac->callsign : ac->hex,
                     rt->origin.iata[0] ? rt->origin.iata : rt->origin.icao,
                     rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao);
        } else {
            snprintf(txt, sizeof(txt), "%s",
                     ac->callsign[0] ? ac->callsign : ac->hex);
        }
        if (settings_get()->amb_no_labels) {
            /* #58: just the map and the planes; a tap still shows the bubble */
            lv_obj_add_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        lv_label_set_text(s_amb_lbls[i], txt);
        int lx = x + 16, ly = y - 8;
        if (lx > SCR_W - 110) {
            lx = x - 110;
        }
        if (ly < 0) {
            ly = 0;
        }
        if (ly > SCR_H - 40) {
            ly = SCR_H - 40;
        }
        /* skip bubbles that would overlap one already on screen */
        lv_area_t box = { lx, ly, lx + 112, ly + (rt != NULL ? 38 : 20) };
        bool clash = false;
        for (int p = 0; p < nplaced; p++) {
            if (box.x1 < placed[p].x2 && box.x2 > placed[p].x1 &&
                box.y1 < placed[p].y2 && box.y2 > placed[p].y1) {
                clash = true;
                break;
            }
        }
        if (clash) {
            lv_obj_add_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        placed[nplaced++] = box;
        lv_obj_set_pos(s_amb_lbls[i], lx, ly);
        lv_obj_clear_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void amb_restore_retro(void)
{
    if (!s_amb_retro || s_retro_panel == NULL) {
        return;
    }
    lv_obj_set_parent(s_retro_panel, lv_scr_act());
    lv_obj_set_pos(s_retro_panel, LIST_W, HEADER_H);
    if (s_retro_was_hidden) {
        lv_obj_add_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN);
        if (s_retro_timer != NULL) {
            lv_timer_pause(s_retro_timer);   /* sweep idles with the scope */
        }
    }
    s_amb_retro = false;
}

static void amb_close(void)
{
    amb_thaw();   /* a wake during an in-place recompose must not stay frozen */
    if (s_amb != NULL) {
        amb_restore_retro();   /* rescue the adopted retro panel first */
        lv_obj_del(s_amb);
        s_amb = NULL;
        /* children died with the parent: drop every pointer into them, or
           the next periodic update writes into freed memory (field crash
           found on the 7B: weather tick after an ambient cycle) */
        s_amb_clock = NULL;
        s_amb_wx = NULL;
        s_amb_note = NULL;
        memset(&s_amb_card, 0, sizeof(s_amb_card));
        memset(&s_amb_apt_card, 0, sizeof(s_amb_apt_card));
        memset(s_amb_apts, 0, sizeof(s_amb_apts));
        memset(s_amb_trails, 0, sizeof(s_amb_trails));
        memset(s_amb_trail_gfx, 0, sizeof(s_amb_trail_gfx));
        memset(s_amb_trail_n, 0, sizeof(s_amb_trail_n));
        memset(s_asp_amb.line, 0, sizeof(s_asp_amb.line));
        memset(s_asp_amb.lbl, 0, sizeof(s_asp_amb.lbl));
        /* The canvas is boot-allocated and permanent: freeing it under
         * pressure used to guarantee the re-allocation would fail later
         * in a fragmented PSRAM (the 7B's forever-dark screensaver). */
        s_amb_scale = 1.0f;
        s_amb_sel_cs[0] = '\0';
        s_amb_apt_icao[0] = '\0';
        /* ui_update skipped list/right renders while the overlay covered
         * them; bring the underlying panels back up to date now */
        render_list_rows();
        render_list_selection();
        render_right();
    }
}

static void amb_click_cb(lv_event_t *e)
{
    if (s_bl_off) {
        waveshare_rgb_lcd_bl_on();
        ui_apply_brightness();
        s_bl_off = false;
        s_bl_forced = false;
        return;     /* first tap only wakes the screen */
    }
    /* tap on (near) a plane or airport opens its bottom card;
     * tap on empty map dismisses any open card, then closes screensaver */
    lv_indev_t *indev = lv_indev_get_act();
    lv_point_t pt;
    if (indev != NULL) {
        lv_indev_get_point(indev, &pt);
        /* no sprites on screen (no tile projection) -> nothing to pick */
        bool pickable = s_amb_view_ok || !s_home_ok;
        bool smooth_on = settings_get()->smooth_motion;
        int best = -1, best_d2 = 48 * 48;
        for (int i = 0; pickable && i < s_all_count; i++) {
            double lat = s_all[i].lat, lon = s_all[i].lon;
            if (smooth_on && i < s_mot_count && s_mot[i].valid) {
                lat = s_mot[i].disp_lat;
                lon = s_mot[i].disp_lon;
            }
            lv_coord_t x, y;
            amb_proj(lat, lon, &x, &y);
            int dx = pt.x - x, dy = pt.y - y;
            int d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                best = i;
            }
        }
        if (best >= 0) {
            s_amb_apt_icao[0] = '\0';
            strlcpy(s_amb_sel_cs, s_all[best].callsign, sizeof(s_amb_sel_cs));
            render_ambient();
            return;
        }
        if (s_amb_view_ok && s_home_ok) {
            int best_a = -1, best_ad2 = INT32_MAX;
            const lv_coord_t pad = 12;
            for (int i = 0; i < s_amb_apt_count; i++) {
                if (s_amb_apts[i] == NULL ||
                    lv_obj_has_flag(s_amb_apts[i], LV_OBJ_FLAG_HIDDEN)) {
                    continue;
                }
                lv_area_t a;
                lv_obj_get_coords(s_amb_apts[i], &a);
                if (pt.x < a.x1 - pad || pt.x > a.x2 + pad ||
                    pt.y < a.y1 - pad || pt.y > a.y2 + pad) {
                    continue;
                }
                int cx = (a.x1 + a.x2) / 2, cy = (a.y1 + a.y2) / 2;
                int dx = pt.x - cx, dy = pt.y - cy;
                int d2 = dx * dx + dy * dy;
                if (d2 < best_ad2) {
                    best_ad2 = d2;
                    best_a = i;
                }
            }
            if (best_a >= 0) {
                if (strcmp(s_amb_apt_icao, s_amb_apt_list[best_a].icao) == 0) {
                    s_amb_apt_icao[0] = '\0';
                } else {
                    strlcpy(s_amb_apt_icao, s_amb_apt_list[best_a].icao,
                            sizeof(s_amb_apt_icao));
                    s_amb_sel_cs[0] = '\0';
                }
                render_ambient();
                return;
            }
        }
        if (s_amb_sel_cs[0] || s_amb_apt_icao[0]) { /* deselect first, close on next tap */
            s_amb_sel_cs[0] = '\0';
            s_amb_apt_icao[0] = '\0';
            render_ambient();
            return;
        }
    }
    amb_close();
}

static void amb_show(void)
{
    if (s_amb != NULL) {
        return;
    }
    if (s_amb_lent) {
        /* the route map shows from the screensaver's canvas: close it,
         * the canvas comes back for the map render (now or once the
         * route map's render in flight has finished) */
        ui_map_close();
    }
    s_amb_retro = settings_get()->amb_style == 1 && s_retro_panel != NULL;
    if (s_amb_retro) {
        /* CRT bezel: black screen, the retro scope centered on it */
        s_amb = lv_obj_create(lv_layer_top());
        lv_obj_set_size(s_amb, SCR_W, SCR_H);
        lv_obj_set_pos(s_amb, 0, 0);
        lv_obj_set_style_bg_color(s_amb, lv_color_black(), 0);
        lv_obj_set_style_border_width(s_amb, 0, 0);
        lv_obj_set_style_radius(s_amb, 0, 0);
        lv_obj_set_style_pad_all(s_amb, 0, 0);
        lv_obj_clear_flag(s_amb, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(s_amb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_amb, amb_click_cb, LV_EVENT_CLICKED, NULL);
        s_retro_was_hidden = lv_obj_has_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN);
        if (s_retro_timer != NULL) {
            lv_timer_resume(s_retro_timer);
        }
        lv_obj_set_parent(s_retro_panel, s_amb);
        lv_obj_set_pos(s_retro_panel, (SCR_W - RADAR_W) / 2, (SCR_H - RADAR_H) / 2);
        lv_obj_clear_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN);
        render_retro_panel();
        return;
    }
    s_amb = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_amb, SCR_W, SCR_H);
    lv_obj_set_pos(s_amb, 0, 0);
    lv_obj_set_style_bg_color(s_amb, lv_color_hex(0x06090f), 0);
    lv_obj_set_style_border_width(s_amb, 0, 0);
    lv_obj_set_style_radius(s_amb, 0, 0);
    lv_obj_set_style_pad_all(s_amb, 0, 0);
    lv_obj_clear_flag(s_amb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_amb, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_amb, amb_click_cb, LV_EVENT_CLICKED, NULL);

    s_amb_img = lv_img_create(s_amb);
    lv_obj_set_pos(s_amb_img, 0, 0);
    /* No world-map placeholder (in a local screensaver it read as a bug):
     * re-entries show the last rendered frame instantly, a true first
     * entry gets a quiet note until tiles land. */
    if (s_amb_view_ok && s_amb_tiles != NULL) {
        lv_img_set_src(s_amb_img, &s_amb_tiles_dsc);
        amb_img_fit();
    } else {
        s_amb_note = make_label(s_amb, UIFONT(&font_pl_16, &font_pl_10),
                                lv_color_hex(0x66707a));
        lv_label_set_text(s_amb_note, L()->amb_loading);
        lv_obj_align(s_amb_note, LV_ALIGN_CENTER, 0, 0);
    }

    s_amb_ring = lv_obj_create(s_amb);
    lv_obj_set_style_bg_opa(s_amb_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_amb_ring, 2, 0);
    lv_obj_set_style_border_color(s_amb_ring, COL_ACCENT, 0);
    lv_obj_set_style_border_opa(s_amb_ring, LV_OPA_60, 0);
    lv_obj_set_style_radius(s_amb_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(s_amb_ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_amb_ring, LV_OBJ_FLAG_HIDDEN);

    s_amb_home = lv_obj_create(s_amb);
    lv_obj_set_size(s_amb_home, UISX(8), UISY(8));
    lv_obj_set_style_bg_color(s_amb_home, COL_ACCENT, 0);
    lv_obj_set_style_border_width(s_amb_home, 0, 0);
    lv_obj_set_style_radius(s_amb_home, LV_RADIUS_CIRCLE, 0);
    lv_obj_clear_flag(s_amb_home, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_amb_home, LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < MAX_MAP_AIRPORTS; i++) {
        s_amb_apts[i] = make_apt_tag(s_amb, false, NULL, i);
    }

    if (s_amb_trail_pts == NULL) {
        s_amb_trail_pts = heap_caps_calloc(MAX_AIRCRAFT, sizeof(*s_amb_trail_pts),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_amb_trail_alt == NULL) {
        s_amb_trail_alt = heap_caps_calloc(MAX_AIRCRAFT, sizeof(*s_amb_trail_alt),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_amb_trail_gfx[i].pts = s_amb_trail_pts ? s_amb_trail_pts[i] : NULL;
        s_amb_trail_gfx[i].alt_hft = s_amb_trail_alt ? s_amb_trail_alt[i] : NULL;
        s_amb_trails[i] = trail_gfx_create(s_amb, &s_amb_trail_gfx[i]);
    }
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_amb_planes[i] = plane_gfx_create(s_amb, &s_amb_plane_gfx[i]);
    }
    for (int i = 0; i < MAX_SHOWN; i++) {
        s_amb_lbls[i] = make_label(s_amb, UIFONT(&font_pl_14, &font_pl_8), COL_TEXT);
        lv_obj_set_style_bg_color(s_amb_lbls[i], lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(s_amb_lbls[i], LV_OPA_50, 0);
        lv_obj_set_style_pad_hor(s_amb_lbls[i], UISX(4), 0);
        lv_obj_add_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN);
    }

    int cw = SCR_W - UISX(24);
    if (cw > UISX(580)) {
        cw = UISX(580);
    }
    flight_card_create(&s_amb_card, s_amb, cw, true);
    lv_obj_align(s_amb_card.box, LV_ALIGN_BOTTOM_LEFT, UISX(12), -UISY(12));
    apt_card_create(&s_amb_apt_card, s_amb, cw, true);
    lv_obj_align(s_amb_apt_card.box, LV_ALIGN_BOTTOM_LEFT, UISX(12), -UISY(12));

    s_amb_clock = make_label(s_amb, UIFONT(&lv_font_montserrat_32, &lv_font_montserrat_20), lv_color_hex(0xffffff));
    lv_obj_set_style_bg_color(s_amb_clock, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_amb_clock, LV_OPA_40, 0);
    lv_obj_set_style_pad_all(s_amb_clock, UISY(8), 0);
    lv_obj_align(s_amb_clock, LV_ALIGN_TOP_LEFT, UISX(10), UISY(8));
    lv_label_set_text(s_amb_clock, "");

    lv_obj_t *attr = make_label(s_amb, UIFONT(&font_pl_14, &font_pl_8), lv_color_hex(0x777777));
    lv_label_set_text(attr, map_attribution());
    lv_obj_align(attr, LV_ALIGN_BOTTOM_RIGHT, -UISX(8), -UISY(4));

    s_amb_wx = make_label(s_amb, UIFONT(&font_pl_16, &font_pl_10), lv_color_hex(0xdddddd));
    lv_obj_set_style_bg_color(s_amb_wx, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_amb_wx, LV_OPA_40, 0);
    lv_obj_set_style_pad_all(s_amb_wx, UISY(6), 0);
    lv_obj_align(s_amb_wx, LV_ALIGN_TOP_RIGHT, -UISX(10), UISY(12));
    lv_label_set_text(s_amb_wx, s_weather_txt);

    /* home-area tiles for the whole screen */
    amb_spawn_tiles();
    render_ambient();
}

void ui_ambient_dismiss(void)
{
    if (s_amb != NULL) {
        amb_close();
    }
}

void ui_selected_hex(char *out, size_t n)
{
    strlcpy(out, s_selected_hex, n);
}

bool ui_screen_dark(void)
{
#ifdef APKFLIGHT
    extern volatile bool g_app_background;
    return s_bl_off || g_app_background;
#else
    return s_bl_off;
#endif
}

static void wake_shield_show(bool show);

static void wake_shield_cb(lv_event_t *e)
{
    (void)e;
    wake_shield_show(false);
    s_wake_asleep = false;
    s_bl_forced = false;
    if (s_bl_off) {
        waveshare_rgb_lcd_bl_on();
        ui_apply_brightness();
        s_bl_off = false;
    }
    lv_disp_trig_activity(NULL);
}

static void wake_shield_show(bool show)
{
    if (show) {
        if (s_wake_shield == NULL) {
            s_wake_shield = lv_obj_create(lv_layer_top());
            lv_obj_set_size(s_wake_shield, SCR_W, SCR_H);
            lv_obj_set_pos(s_wake_shield, 0, 0);
            lv_obj_set_style_bg_opa(s_wake_shield, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(s_wake_shield, 0, 0);
            lv_obj_set_style_pad_all(s_wake_shield, 0, 0);
            lv_obj_clear_flag(s_wake_shield, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(s_wake_shield, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(s_wake_shield, wake_shield_cb, LV_EVENT_CLICKED, NULL);
        }
        lv_obj_clear_flag(s_wake_shield, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_wake_shield);
    } else if (s_wake_shield != NULL) {
        lv_obj_add_flag(s_wake_shield, LV_OBJ_FLAG_HIDDEN);
    }
}

/* Wake-up display mode: keeps the screen off until a filtered plane enters
 * wake_radius_nm, wakes directly onto Radar focused on that closest plane with
 * its bottom info card open, and sleeps again after an 18 s exit grace once
 * the plane leaves. Tapping while dark wakes the screen for normal use and
 * automatically re-arms after 30 s of inactivity when no plane is in range. */
static void wake_display_eval(bool from_poll)
{
    const settings_t *cfg = settings_get();
    if (!cfg->wake_display) {
        if (s_wake_asleep) {
            wake_shield_show(false);
            s_wake_asleep = false;
            if (s_bl_off && !s_bl_forced) {
                waveshare_rgb_lcd_bl_on();
                ui_apply_brightness();
                s_bl_off = false;
            }
        }
        s_wake_ac_in_rad = false;
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000;
    int wrad = cfg->wake_radius_nm >= 1 ? cfg->wake_radius_nm : 5;
    bool in_rad = s_shown_count > 0 &&
                  s_shown[0].ac.dist_nm >= 0.0f &&
                  s_shown[0].ac.dist_nm <= (float)wrad;
    s_wake_ac_in_rad = in_rad;
    if (in_rad) {
        s_wake_last_ac_ms = now_ms;
    }
    bool grace_active = s_wake_last_ac_ms != 0 &&
                        (now_ms - s_wake_last_ac_ms) < WAKE_GRACE_MS;
    uint32_t idle_ms = lv_disp_get_inactive_time(NULL);

    if (in_rad) {
        if (s_amb != NULL) {
            amb_close();
        }
        bool need_focus = s_wake_asleep || s_bl_off ||
                          (from_poll && idle_ms >= WAKE_IDLE_REARM_MS && !ui_settings_is_open());
        if (need_focus) {
            if (s_view_mode != VIEW_RADAR) {
                apply_view(VIEW_RADAR);
            }
            s_sel_ship_mmsi = 0;
            s_radar_ext_hex[0] = '\0';
            s_radar_apt_icao[0] = '\0';
            s_selected = 0;
            strlcpy(s_selected_hex, s_shown[0].ac.hex, sizeof(s_selected_hex));
            s_radar_bub_off = false;
            render_list_selection();
            render_right();
            int row = row_of_shown(0);
            if (row >= 0) {
                lv_obj_scroll_to_view(s_list_rows[row], LV_ANIM_OFF);
            }
        }
        if (s_wake_asleep || s_bl_off) {
            wake_shield_show(false);
            waveshare_rgb_lcd_bl_on();
            ui_apply_brightness();
            s_bl_off = false;
            s_bl_forced = false;
            s_wake_asleep = false;
        }
        return;
    }

    /* No plane inside wake radius: sleep once the exit grace and 30 s idle hold pass. */
    if (!grace_active && !s_bl_off && !s_bl_forced && !ui_settings_is_open() &&
        idle_ms >= WAKE_IDLE_REARM_MS) {
        if (s_amb != NULL) {
            amb_close();
        }
        if (s_view_mode != VIEW_RADAR) {
            apply_view(VIEW_RADAR);
        }
        s_radar_apt_icao[0] = '\0';
        s_radar_bub_off = true;
        render_right();
        waveshare_rgb_lcd_bl_off();
        s_bl_off = true;
        s_wake_asleep = true;
        wake_shield_show(true);
    }
}

static void wake_timer_cb(lv_timer_t *t)
{
    (void)t;
    wake_display_eval(false);
}

/* idle watcher: screensaver + night backlight */
static void idle_timer_cb(lv_timer_t *t)
{
    const settings_t *cfg = settings_get();
    if (cfg->wake_display) {
        /* Wake-up display owns screen power and Radar view (including night hours). */
        return;
    }
    uint32_t idle_ms = lv_disp_get_inactive_time(NULL);

    /* #43: optional time window for the screensaver. Outside it the
     * radar stays up; when the window closes a running screensaver ends
     * too (unless the night schedule has the panel dark). No clock yet
     * means no window check. */
    bool amb_window = true;
    /* Track mode: the point is to watch that one flight, so no screensaver
     * (a running one closes) while it is on. */
    if (cfg->track_on && cfg->track_id[0]) {
        amb_window = false;
    } else if (cfg->amb_sched) {
        time_t now = time(NULL);
        if (now > 1600000000) {
            time_t l = now + (tz_home_known() ? tz_home_offset() : 0);
            struct tm tm;
            gmtime_r(&l, &tm);
            int m = tm.tm_hour * 60 + tm.tm_min;
            int a = cfg->amb_from_min, b = cfg->amb_to_min;
            amb_window = a == b || (a < b ? (m >= a && m < b) : (m >= a || m < b));
        }
    }
    if (cfg->ambient_idle_min > 0 && s_amb == NULL && amb_window &&
        idle_ms > (uint32_t)cfg->ambient_idle_min * 60000U) {
        amb_show();
    } else if (!amb_window && s_amb != NULL && !s_bl_off) {
        amb_close();
    }

    if (cfg->night_enabled) {
        time_t now = time(NULL);
        if (now > 1600000000) {
            time_t l = now + (tz_home_known() ? tz_home_offset() : 0);
            struct tm tm;
            gmtime_r(&l, &tm);
            int m = tm.tm_hour * 60 + tm.tm_min;
            int a = cfg->night_start_min, b = cfg->night_end_min;
            if (cfg->night_auto && s_home_ok) {
                int rise, set;
                if (geo_sun_times(s_home_lat, s_home_lon, (long long)now,
                                  tz_home_known() ? tz_home_offset() : 0,
                                  &rise, &set)) {
                    a = set;    /* dark from sunset... */
                    b = rise;   /* ...to sunrise */
                }
            }
            bool night = a <= b ? (m >= a && m < b) : (m >= a || m < b);
            if (night && !s_bl_off && s_amb != NULL &&
                idle_ms > (uint32_t)(cfg->ambient_idle_min + 5) * 60000U) {
                waveshare_rgb_lcd_bl_off();
                s_bl_off = true;
            } else if (!night && s_bl_off && !s_bl_forced) {
                /* Morning restore must NOT require the screensaver to still
                 * be up: a tap in the dark can close it invisibly, and the
                 * old gate then kept the panel black past sunrise (7B
                 * owner report) until a reboot. */
                waveshare_rgb_lcd_bl_on();
                ui_apply_brightness();
                s_bl_off = false;
            }
        }
    }

    /* Safety net alongside the screensaver's tap-to-wake: any recent input
     * while dark relights the panel (this timer runs every 10 s), and so
     * does disabling night mode from the web panel while dark. */
    if (s_bl_off && (idle_ms < 11000U || (!cfg->night_enabled && !s_bl_forced))) {
        waveshare_rgb_lcd_bl_on();
        ui_apply_brightness();
        s_bl_off = false;
        s_bl_forced = false;
    }
}


/* ---- Retro radar: phosphor CRT sweep over the same targets ---- */

static void retro_rain_job(void)
{
    int w = RADAR_W, h = RADAR_H;
    if (s_retro_rain_buf == NULL) {
        s_retro_rain_buf = heap_caps_malloc((size_t)w * h * 2, MALLOC_CAP_SPIRAM);
    }
    double rkm = settings_get()->radius_nm * 1.852;
    double dlat = rkm / 111.0;
    double dlon = rkm / (111.0 * cos(s_home_lat * M_PI / 180.0));
    tile_view_t view;
    bool ok = s_retro_rain_buf != NULL &&
              tilemap_render_rain(s_retro_rain_buf, w, h,
                                  s_home_lat - dlat, s_home_lat + dlat,
                                  s_home_lon - dlon, s_home_lon + dlon, &view);
    if (lvgl_port_lock(-1)) {
        if (ok && s_retro_rain_img != NULL) {
            s_retro_rain_dsc.header.always_zero = 0;
            s_retro_rain_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
            s_retro_rain_dsc.header.w = w;
            s_retro_rain_dsc.header.h = h;
            s_retro_rain_dsc.data = (const uint8_t *)s_retro_rain_buf;
            s_retro_rain_dsc.data_size = (size_t)w * h * 2;
            lv_img_set_src(s_retro_rain_img, &s_retro_rain_dsc);
            lv_obj_clear_flag(s_retro_rain_img, LV_OBJ_FLAG_HIDDEN);
        }
        lvgl_port_unlock();
    }
    s_retro_rain_ms = esp_timer_get_time() / 1000;
    s_retro_rain_gen = rainviewer_generation();
    s_retro_rain_busy = false;
}

static void retro_rain_want(void)
{
    if (!settings_get()->rain_overlay) {
        if (s_retro_rain_img != NULL) {
            lv_obj_add_flag(s_retro_rain_img, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (!s_home_ok || s_retro_rain_busy) {
        return;
    }
    int64_t now = esp_timer_get_time() / 1000;
    if (s_retro_rain_ms >= 0 && now - s_retro_rain_ms < 10 * 60 * 1000) {
        return;
    }
    s_retro_rain_busy = true;
    if (!tilemap_worker_submit(retro_rain_job)) {
        s_retro_rain_busy = false;
    }
}

/* The scope's map underlay and rain layer are two panel-sized frames
 * (~420 KB each on 800x480). They stayed allocated for good after one
 * visit, and on a 16 MB S3 that left the screensaver too little PSRAM to
 * decode a single tile: its map vanished until a reboot. Released once
 * the scope is off screen (not while a rain job still writes into its
 * buffer); both rebuild on the next visit. LVGL lock held. */
static void retro_release(void)
{
    if (s_retro_rain_buf != NULL && !s_retro_rain_busy) {
        if (s_retro_rain_img != NULL) {
            lv_obj_add_flag(s_retro_rain_img, LV_OBJ_FLAG_HIDDEN);
        }
        free(s_retro_rain_buf);
        s_retro_rain_buf = NULL;
        s_retro_rain_ms = -1;
    }
    if (s_retro_map_buf != NULL) {
        if (s_retro_map_img != NULL) {
            lv_obj_add_flag(s_retro_map_img, LV_OBJ_FLAG_HIDDEN);
        }
        free(s_retro_map_buf);
        s_retro_map_buf = NULL;
        s_retro_map_key[0] = '\0';
    }
}

static void retro_timer_cb(lv_timer_t *t)
{
    if (s_retro_panel == NULL || lv_obj_has_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN)) {
        retro_release();
        return;
    }
    s_retro_angle += RETRO_STEP;
    if (s_retro_angle >= 360.0f) {
        s_retro_angle -= 360.0f;
    }

    int cx = RADAR_CX, cy = RADAR_CY, r = RADAR_R;
    for (int k = 0; k < RETRO_TRAIL; k++) {
        float a = (s_retro_angle - k * 2.0f) * (float)M_PI / 180.0f;
        s_retro_beam_pts[k][0].x = cx;
        s_retro_beam_pts[k][0].y = cy;
        s_retro_beam_pts[k][1].x = cx + (lv_coord_t)(sinf(a) * r);
        s_retro_beam_pts[k][1].y = cy - (lv_coord_t)(cosf(a) * r);
        lv_line_set_points(s_retro_beam[k], s_retro_beam_pts[k], 2);
    }

    /* blips glow when the beam passes and decay until the next sweep */
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        if (!s_retro_valid[i]) {
            continue;
        }
        float delta = s_retro_angle - s_retro_bearing[i];
        while (delta < 0) {
            delta += 360.0f;
        }
        int opa = (int)(255.0f * (1.0f - delta / 320.0f));
        if (opa < 25) {
            opa = 25;
        }
        lv_obj_set_style_bg_opa(s_retro_blips[i], opa, 0);
        lv_obj_set_style_text_opa(s_retro_lbls[i], opa > 60 ? opa : 0, 0);
    }
}

/* see retro_map_update: grayscale-band classifier, lift-aware */
static inline int retro_cls(uint16_t c, bool unlift)
{
    int r5 = (c >> 11) & 31, g6 = (c >> 5) & 63, b5 = c & 31;
    if (r5 * 2 - g6 > 3 || g6 - r5 * 2 > 3 ||
        b5 * 2 - g6 > 3 || g6 - b5 * 2 > 3) {
        return 3;               /* colored: rain overlay, markers */
    }
    int l8 = g6 * 4;
    if (unlift) {
        /* invert v' = v + (255-v)*77/256 */
        l8 = (l8 * 256 - 77 * 255) / 179;
        if (l8 < 0) {
            l8 = 0;
        }
    }
    if (l8 < 15) {
        return 0;               /* land */
    }
    if (l8 < 30) {
        return 2;               /* roads, minor features */
    }
    if (l8 <= 130) {
        return 1;               /* water */
    }
    return 3;                   /* labels */
}

static void retro_map_update(void)
{
    if (!settings_get()->retro_map || !s_radar_view_ok) {
        if (s_retro_map_img != NULL) {
            lv_obj_add_flag(s_retro_map_img, LV_OBJ_FLAG_HIDDEN);
        }
        s_retro_map_key[0] = '\0';
        return;
    }
    if (strcmp(s_retro_map_key, s_radar_key) == 0) {
        lv_obj_clear_flag(s_retro_map_img, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (s_retro_map_buf == NULL) {
        s_retro_map_buf = heap_caps_malloc((size_t)RADAR_W * RADAR_H * 2,
                                           MALLOC_CAP_SPIRAM);
    }
    if (s_retro_map_buf == NULL || s_radar_tiles == NULL) {
        return;
    }
    int hx, hy, ex, ey;
    radar_project(s_home_lat, s_home_lon, &hx, &hy);
    double rkm = settings_get()->radius_nm * 1.852;
    radar_project(s_home_lat + rkm / 111.0, s_home_lon, &ex, &ey);
    float radius_px = (float)(hy - ey);
    if (radius_px < 10.0f) {
        return;
    }
    float k = radius_px / (float)RADAR_R;   /* panel px per scope px */
    /* Land/water classification (CARTO dark_all is grayscale: land
     * #090909, roads mid grays, water #262626). "Brighter map tiles"
     * lifts v += 30% of headroom at decode - undo it first, or the
     * classes collapse into 5 quantization steps. Tuned offline against
     * the real tiles. Classes: 0 land, 1 water, 2 road, 3 other. */
    const bool unlift = settings_get()->map_light;
    /* The classifier is tuned for CARTO's grayscale dark tiles. Since
     * 0.4.6 the default is OpenStreetMap (colour, darkened on device) or
     * any custom server, where land/water bands mean nothing and the
     * underlay came out empty. There the scope gets a phosphor rendering
     * of the tile's own brightness instead: same map, green CRT look,
     * clipped to the scope circle, dim enough for blips to stay on top. */
    const settings_t *rcfg = settings_get();
    const bool phosphor = rcfg->tile_url[0] != '\0' || rcfg->carto_key[0] == '\0';
    const int r2 = RADAR_R * RADAR_R;
    for (int y = 0; phosphor && y < RADAR_H; y++) {
        uint16_t *dst = &s_retro_map_buf[y * RADAR_W];
        float sy = hy + (y - RADAR_CY) * k;
        int dy = y - RADAR_CY;
        for (int x = 0; x < RADAR_W; x++) {
            int dx = x - RADAR_CX;
            uint16_t out = 0;
            float sx = hx + (x - RADAR_CX) * k;
            int isx = (int)(RADAR_RENDER_W / 2 + (sx - RADAR_W / 2) / RADAR_K);
            int isy = (int)(RADAR_RENDER_H / 2 + (sy - RADAR_H / 2) / RADAR_K);
            if (dx * dx + dy * dy <= r2 &&
                isx >= 0 && isx < RADAR_RENDER_W && isy >= 0 && isy < RADAR_RENDER_H) {
                uint16_t c = s_radar_tiles[isy * RADAR_RENDER_W + isx];
                /* luma 0..63 from RGB565 */
                int l = (((c >> 11) & 31) * 2 * 77 + ((c >> 5) & 63) * 150 +
                         (c & 31) * 2 * 29) >> 8;
                int g = l * 5 / 8 + 2;          /* phosphor green, ~60 % */
                if (g > 40) {
                    g = 40;
                }
                out = (uint16_t)(((g / 6) << 11) | (g << 5) | (g / 6));
            }
            dst[x] = out;
        }
    }
    for (int y = 0; !phosphor && y < RADAR_H; y++) {
        uint16_t *dst = &s_retro_map_buf[y * RADAR_W];
        float sy = hy + (y - RADAR_CY) * k;
        for (int x = 0; x < RADAR_W; x++) {
            float sx = hx + (x - RADAR_CX) * k;
            uint16_t out = 0;
            /* panel space -> tile render space (identity when RADAR_K is 1) */
            int isx = (int)(RADAR_RENDER_W / 2 + (sx - RADAR_W / 2) / RADAR_K);
            int isy = (int)(RADAR_RENDER_H / 2 + (sy - RADAR_H / 2) / RADAR_K);
            if (isx >= 1 && isx < RADAR_RENDER_W - 1 &&
                isy >= 1 && isy < RADAR_RENDER_H - 1) {
                const uint16_t *src = &s_radar_tiles[isy * RADAR_RENDER_W + isx];
                int c0 = retro_cls(src[0], unlift);
                /* two-sided boundary with diagonals: a solid ~2 px stroke
                 * instead of a resample-thinned 1 px thread */
                int other = c0 == 1 ? 0 : c0 == 0 ? 1 : -1;
                bool coast = false;
                if (other >= 0) {
                    static const int nx[8] = { -1, 1, 0, 0, -1, 1, -1, 1 };
                    static const int ny[8] = { 0, 0, -1, 1, -1, -1, 1, 1 };
                    for (int n = 0; n < 8 && !coast; n++) {
                        coast = retro_cls(src[ny[n] * RADAR_RENDER_W + nx[n]],
                                          unlift) == other;
                    }
                }
                if (coast) {
                    out = (uint16_t)((12 << 11) | (63 << 5) | 12);   /* mint-hot */
                } else if (c0 == 1) {
                    out = (uint16_t)((1 << 11) | (11 << 5) | 1);
                } else if (c0 == 2) {
                    out = (uint16_t)((2 << 11) | (17 << 5) | 2);
                } else if (c0 == 3) {
                    out = (uint16_t)((1 << 11) | (7 << 5) | 1);
                }
            }
            dst[x] = out;
        }
    }
    s_retro_map_dsc.header.always_zero = 0;
    s_retro_map_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_retro_map_dsc.header.w = RADAR_W;
    s_retro_map_dsc.header.h = RADAR_H;
    s_retro_map_dsc.data = (const uint8_t *)s_retro_map_buf;
    s_retro_map_dsc.data_size = (size_t)RADAR_W * RADAR_H * 2;
    lv_img_set_src(s_retro_map_img, &s_retro_map_dsc);
    lv_obj_clear_flag(s_retro_map_img, LV_OBJ_FLAG_HIDDEN);
    strlcpy(s_retro_map_key, s_radar_key, sizeof(s_retro_map_key));
    ESP_LOGI(TAG, "retro map underlay rebuilt");
}

static void render_retro_panel(void)
{
    int cx = RADAR_CX, cy = RADAR_CY, r = RADAR_R;
    int radius_nm = settings_get()->radius_nm;
    if (settings_get()->retro_map) {
        radar_tiles_want();   /* scope wants the canvas even if radar view never opened */
    }
    retro_map_update();
    lv_area_t lbl_box[24];
    int nlbl = 0;

    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        if (i >= s_all_count || s_all[i].dist_nm < 0 ||
            s_all[i].dist_nm > radius_nm * 1.02f) {
            s_retro_valid[i] = false;
            lv_obj_add_flag(s_retro_blips[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_retro_lbls[i], LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        float frac = s_all[i].dist_nm / (float)radius_nm;
        float rad = s_all[i].dir_deg * (float)M_PI / 180.0f;
        int x = cx + (int)(sinf(rad) * frac * r);
        int y = cy - (int)(cosf(rad) * frac * r);
        lv_obj_set_pos(s_retro_blips[i], x - UISX(3), y - UISY(3));
        lv_obj_set_pos(s_retro_lbls[i], x + UISX(8), y - UISY(7));
        lv_label_set_text(s_retro_lbls[i], s_all[i].callsign);
        lv_obj_clear_flag(s_retro_blips[i], LV_OBJ_FLAG_HIDDEN);
        s_retro_bearing[i] = s_all[i].dir_deg;
        s_retro_valid[i] = true;

        /* labels declutter like the screensaver: first come, first labeled */
        bool clash = nlbl >= 24;
        for (int p2 = 0; p2 < nlbl && !clash; p2++) {
            if (x + 8 < lbl_box[p2].x2 && x + 8 + 78 > lbl_box[p2].x1 &&
                y - 7 < lbl_box[p2].y2 && y - 7 + 16 > lbl_box[p2].y1) {
                clash = true;
            }
        }
        if (clash) {
            lv_obj_add_flag(s_retro_lbls[i], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_retro_lbls[i], LV_OBJ_FLAG_HIDDEN);
            lbl_box[nlbl].x1 = x + 8;
            lbl_box[nlbl].y1 = y - 7;
            lbl_box[nlbl].x2 = x + 8 + 78;
            lbl_box[nlbl].y2 = y - 7 + 16;
            nlbl++;
        }
    }

    retro_rain_want();

    char info[64];
    if (s_home_ok) {
        snprintf(info, sizeof(info), "%.4f%c %.4f%c  R%dkm",
                 fabs(s_home_lat), s_home_lat >= 0 ? 'N' : 'S',
                 fabs(s_home_lon), s_home_lon >= 0 ? 'E' : 'W',
                 (int)(radius_nm * 1.852));
    } else {
        snprintf(info, sizeof(info), "R%dkm", (int)(radius_nm * 1.852));
    }
    lv_label_set_text(s_retro_info, info);
}

static void build_retro_panel(lv_obj_t *scr)
{
    s_retro_panel = make_panel(scr);
    lv_obj_set_size(s_retro_panel, RADAR_W, RADAR_H);
    lv_obj_set_pos(s_retro_panel, LIST_W, HEADER_H);
    lv_obj_set_style_bg_color(s_retro_panel, RET_COL_BG, 0);
    lv_obj_add_flag(s_retro_panel, LV_OBJ_FLAG_HIDDEN);

    int cx = RADAR_CX, cy = RADAR_CY, r = RADAR_R;

    s_retro_map_img = lv_img_create(s_retro_panel);
    lv_obj_set_pos(s_retro_map_img, 0, 0);
    lv_obj_add_flag(s_retro_map_img, LV_OBJ_FLAG_HIDDEN);

    s_retro_rain_img = lv_img_create(s_retro_panel);
    lv_obj_set_pos(s_retro_rain_img, 0, 0);
    lv_obj_set_style_img_opa(s_retro_rain_img, 140, 0);
    lv_obj_add_flag(s_retro_rain_img, LV_OBJ_FLAG_HIDDEN);

    /* range rings + crosshair */
    for (int i = 1; i <= 3; i++) {
        int rr = r * i / 3;
        lv_obj_t *ring = lv_obj_create(s_retro_panel);
        lv_obj_set_size(ring, rr * 2, rr * 2);
        lv_obj_set_pos(ring, cx - rr, cy - rr);
        lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ring, 1, 0);
        lv_obj_set_style_border_color(ring, RET_COL_DIM, 0);
        lv_obj_set_style_border_opa(ring, i == 3 ? 200 : 110, 0);
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    }
    static lv_point_t xh[2][2];
    for (int i = 0; i < 2; i++) {
        lv_obj_t *ln = lv_line_create(s_retro_panel);
        if (i == 0) {
            xh[i][0].x = cx - r; xh[i][0].y = cy;
            xh[i][1].x = cx + r; xh[i][1].y = cy;
        } else {
            xh[i][0].x = cx; xh[i][0].y = cy - r;
            xh[i][1].x = cx; xh[i][1].y = cy + r;
        }
        lv_line_set_points(ln, xh[i], 2);
        lv_obj_set_style_line_width(ln, 1, 0);
        lv_obj_set_style_line_color(ln, RET_COL_DIM, 0);
        lv_obj_set_style_line_opa(ln, 70, 0);
    }

    /* compass letters */
    static const char *dirs[4] = { "N", "E", "S", "W" };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *l = make_label(s_retro_panel, UIFONT(&lv_font_montserrat_16, &lv_font_montserrat_10), RET_COL_DIM);
        lv_label_set_text(l, dirs[i]);
        int dx = (i == 1) ? r + 8 : (i == 3) ? -r - 18 : -5;
        int dy = (i == 0) ? -r - 20 : (i == 2) ? r + 4 : -10;
        lv_obj_set_pos(l, cx + dx, cy + dy);
    }

    /* rotating beam: leading edge bright, trail fading out */
    for (int k = RETRO_TRAIL - 1; k >= 0; k--) {
        s_retro_beam[k] = lv_line_create(s_retro_panel);
        lv_obj_set_style_line_width(s_retro_beam[k], k == 0 ? 2 : 3, 0);
        lv_obj_set_style_line_color(s_retro_beam[k], RET_COL_BEAM, 0);
        lv_obj_set_style_line_opa(s_retro_beam[k],
                                  k == 0 ? 255 : 150 - k * 14, 0);
    }

    /* home dot */
    lv_obj_t *home = lv_obj_create(s_retro_panel);
    lv_obj_set_size(home, UISX(6), UISY(6));
    lv_obj_set_pos(home, cx - UISX(3), cy - UISY(3));
    lv_obj_set_style_radius(home, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(home, RET_COL_BEAM, 0);
    lv_obj_set_style_border_width(home, 0, 0);
    lv_obj_clear_flag(home, LV_OBJ_FLAG_SCROLLABLE);

    /* blips + callsign ghosts */
    for (int i = 0; i < MAX_AIRCRAFT; i++) {
        s_retro_blips[i] = lv_obj_create(s_retro_panel);
        lv_obj_set_size(s_retro_blips[i], UISX(7), UISY(7));
        lv_obj_set_style_radius(s_retro_blips[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_retro_blips[i], RET_COL_BEAM, 0);
        lv_obj_set_style_border_width(s_retro_blips[i], 0, 0);
        lv_obj_clear_flag(s_retro_blips[i], LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(s_retro_blips[i], LV_OBJ_FLAG_HIDDEN);
        s_retro_lbls[i] = make_label(s_retro_panel, UIFONT(&font_pl_14, &font_pl_8), RET_COL_BEAM);
        lv_obj_add_flag(s_retro_lbls[i], LV_OBJ_FLAG_HIDDEN);
    }

    s_retro_info = make_label(s_retro_panel, UIFONT(&font_pl_14, &font_pl_8), RET_COL_DIM);
    lv_obj_align(s_retro_info, LV_ALIGN_TOP_RIGHT, -UISX(10), UISY(6));

    s_retro_timer = lv_timer_create(retro_timer_cb, RETRO_TICK_MS, NULL);
    lv_timer_pause(s_retro_timer);   /* runs only while a retro scope is visible */
}

static void build_stats_panel(lv_obj_t *scr)
{
    s_stats_panel = make_panel(scr);
    lv_obj_set_size(s_stats_panel, SCR_W - LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(s_stats_panel, LIST_W, HEADER_H);
    lv_obj_add_flag(s_stats_panel, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *c = lv_obj_create(s_stats_panel);
    lv_obj_set_size(c, SCR_W - LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(c, 0, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, UISY(16), 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    /* extra height beyond the 432px design goes into the hourly chart */
    int vext = SCR_H - HEADER_H - DSN_H;

    lv_obj_t *title = make_label(c, UIFONT(&font_pl_20, &font_pl_12), COL_ACCENT);
    lv_label_set_text(title, L()->stats_title);
    lv_obj_set_pos(title, 0, 0);

    const int tile_sp = (DTL_W + 6) / 4;    /* 116 on the device */
    const int tile_w = tile_sp - 6;
    const char *names[4] = { L()->st_unique, L()->st_highest, L()->st_fastest, L()->st_farthest };
    for (int i = 0; i < 4; i++) {
        lv_obj_t *box = lv_obj_create(c);
        lv_obj_set_size(box, tile_w, UISY(62));
        lv_obj_set_pos(box, i * tile_sp, UISY(36));
        lv_obj_set_style_bg_color(box, COL_ROW, 0);
        lv_obj_set_style_border_width(box, 0, 0);
        lv_obj_set_style_radius(box, UISY(8), 0);
        lv_obj_set_style_pad_all(box, UISY(8), 0);
        lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *n = make_label(box, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
        lv_label_set_text(n, names[i]);
        lv_label_set_long_mode(n, LV_LABEL_LONG_DOT);
        lv_obj_set_size(n, tile_w - UISX(16), UISY(18));
        lv_obj_align(n, LV_ALIGN_TOP_LEFT, 0, -UISY(4));
        s_sv_vals[i] = make_label(box, UIFONT(&font_pl_16, &font_pl_10), COL_TEXT);
        lv_obj_align(s_sv_vals[i], LV_ALIGN_BOTTOM_LEFT, 0, UISY(4));
    }

    lv_obj_t *ch = make_label(c, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_label_set_text(ch, L()->st_hourly);
    lv_obj_set_pos(ch, 0, UISY(112));

    s_sv_chart = lv_chart_create(c);
    lv_obj_set_size(s_sv_chart, DTL_W, UISY(120) + vext);
    lv_obj_set_pos(s_sv_chart, 0, UISY(134));
    lv_chart_set_type(s_sv_chart, LV_CHART_TYPE_BAR);
    lv_chart_set_point_count(s_sv_chart, 24);
    lv_chart_set_div_line_count(s_sv_chart, 3, 0);
    lv_obj_set_style_bg_color(s_sv_chart, COL_ROW, 0);
    lv_obj_set_style_border_width(s_sv_chart, 0, 0);
    lv_obj_set_style_pad_column(s_sv_chart, 2, LV_PART_ITEMS);
    s_sv_series = lv_chart_add_series(s_sv_chart, COL_ACCENT, LV_CHART_AXIS_PRIMARY_Y);

    /* winds aloft and Kp share the chart caption row, right-aligned */
    s_sv_sky = make_label(c, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    {
        /* whatever the caption leaves free; small panels cut it with dots */
        lv_point_t csz;
        lv_txt_get_size(&csz, L()->st_hourly, UIFONT(&font_pl_14, &font_pl_8), 0, 0,
                        LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        int sky_w = DTL_W - csz.x - UISX(16);
        lv_obj_set_width(s_sv_sky, sky_w > UISX(40) ? sky_w : UISX(40));
        lv_label_set_long_mode(s_sv_sky, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(s_sv_sky, LV_TEXT_ALIGN_RIGHT, 0);
    }
    lv_obj_align(s_sv_sky, LV_ALIGN_TOP_RIGHT, 0, UISY(112));
    lv_label_set_text(s_sv_sky, "");

    lv_obj_t *th = make_label(c, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_label_set_text(th, L()->st_top_airlines);
    lv_obj_set_pos(th, 0, UISY(272) + vext);

    for (int i = 0; i < 8; i++) {
        s_sv_top[i] = make_label(c, UIFONT(&font_pl_16, &font_pl_10), COL_TEXT);
        lv_obj_set_pos(s_sv_top[i], (i % 2) * (DTL_W / 2 + UISX(7)), UISY(298) + vext + (i / 2) * UISY(26));
        /* a long airline name must not run into the right column */
        lv_obj_set_width(s_sv_top[i], DTL_W / 2 - UISX(7));
        lv_label_set_long_mode(s_sv_top[i], LV_LABEL_LONG_DOT);
        lv_label_set_text(s_sv_top[i], "");
        if (i >= 6) {
            lv_obj_add_flag(s_sv_top[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    s_sv_days = make_label(c, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_obj_align(s_sv_days, LV_ALIGN_TOP_RIGHT, 0, UISY(6));
    lv_label_set_text(s_sv_days, "");

    s_sv_metar = make_label(c, UIFONT(&font_pl_14, &font_pl_8), COL_DIM);
    lv_obj_set_pos(s_sv_metar, 0, UISY(378) + vext);
    lv_obj_set_size(s_sv_metar, DTL_W, UISY(18));
    lv_label_set_long_mode(s_sv_metar, LV_LABEL_LONG_DOT);
    lv_label_set_text(s_sv_metar, "");
}

static void render_stats_panel(void)
{
    /* Hourly counters move once per new aircraft at most: skip the whole
     * chart + label rewrite (a full-panel invalidation) when the stats
     * snapshot, METAR and language are unchanged since the last pass. */
    static app_stats_t s_sv_last;
    static uint32_t s_sv_last_sig;
    static bool s_sv_valid;   /* zeroed stats equal the zeroed snapshot */
    uint32_t sig = (uint32_t)settings_get()->metar_decoded |
                   ((uint32_t)settings_get()->metric_units << 1) |
                   ((uint32_t)settings_get()->lang << 2) |
                   ((uint32_t)(metar_get()[0]) << 8) |
                   ((uint32_t)strlen(metar_get()) << 16);
    {
        sky_state_t sk;
        sky_get(&sk);
        sig ^= ((uint32_t)sk.wind_kt * 2654435761u) ^ ((uint32_t)sk.wind_dir << 20) ^
               ((uint32_t)(sk.kp * 100.0f) << 4) ^ ((uint32_t)sk.kp_valid << 31);
    }
    if (s_sv_valid &&
        memcmp(&s_stats_snap, &s_sv_last, sizeof(s_sv_last)) == 0 &&
        sig == s_sv_last_sig) {
        return;
    }
    s_sv_valid = true;
    s_sv_last = s_stats_snap;
    s_sv_last_sig = sig;

    char buf[48];
    snprintf(buf, sizeof(buf), "%d", s_stats_snap.unique);
    lv_label_set_text(s_sv_vals[0], buf);
    units_alt(s_stats_snap.max_alt_ft, buf, sizeof(buf));
    lv_label_set_text(s_sv_vals[1], buf);
    units_speed(s_stats_snap.max_gs_kt, buf, sizeof(buf));
    lv_label_set_text(s_sv_vals[2], buf);
    snprintf(buf, sizeof(buf), "%.0f %s", units_dist(s_stats_snap.max_dist_km),
             units_dist_unit());
    lv_label_set_text(s_sv_vals[3], buf);

    uint16_t maxv = 1;
    for (int i = 0; i < 24; i++) {
        if (s_stats_snap.hours[i] > maxv) {
            maxv = s_stats_snap.hours[i];
        }
    }
    lv_chart_set_range(s_sv_chart, LV_CHART_AXIS_PRIMARY_Y, 0, maxv);
    for (int i = 0; i < 24; i++) {
        lv_chart_set_value_by_id(s_sv_chart, s_sv_series, i, s_stats_snap.hours[i]);
    }
    lv_chart_refresh(s_sv_chart);

    char daysum[64];
    dailystats_summary(daysum, sizeof(daysum), L()->avg_word, L()->best_word);
    lv_label_set_text(s_sv_days, daysum);
    char mt[200];
    if (settings_get()->metar_decoded) {
        metar_decoded(mt, sizeof(mt));
    } else {
        strlcpy(mt, metar_get(), sizeof(mt));
        char *rmk = strstr(mt, " RMK");
        if (rmk != NULL) {
            *rmk = '\0';    /* remarks are noise on a one-line display */
        }
    }
    lv_label_set_text(s_sv_metar, mt);

    char skyl[96];
    size_t sl = 0;
    skyl[0] = '\0';
    sky_state_t sky;
    sky_get(&sky);
    if (sky.wind_valid) {
        sl += snprintf(skyl, sizeof(skyl), L()->wind_aloft_fmt, sky.wind_dir, sky.wind_kt);
    }
    if (sky.kp_valid && sl < sizeof(skyl)) {
        snprintf(skyl + sl, sizeof(skyl) - sl, "%sKp %.1f", sl ? " \xC2\xB7 " : "", (double)sky.kp);
    }
    lv_label_set_text(s_sv_sky, skyl);

    for (int i = 0; i < 8; i++) {
        if (i < s_stats_snap.top_n) {
            const char *name = airlines_get_cached(s_stats_snap.top[i].code);
            char row[64];
            snprintf(row, sizeof(row), "%s  %.18s  \xC3\x97%d",
                     s_stats_snap.top[i].code,
                     name != NULL && name[0] ? name : "",
                     s_stats_snap.top[i].n);
            lv_label_set_text(s_sv_top[i], row);
        } else {
            lv_label_set_text(s_sv_top[i], "");
        }
    }
}

static void build_detail(lv_obj_t *scr)
{
    lv_obj_t *panel = make_panel(scr);
    lv_obj_set_size(panel, SCR_W - LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(panel, LIST_W, HEADER_H);
    s_detail_panel = panel;

    s_detail_empty = make_label(panel, UIFONT(&font_pl_20, &font_pl_12), COL_DIM);
    lv_label_set_text(s_detail_empty, L()->waiting_aircraft);
    lv_obj_center(s_detail_empty);

    s_detail_content = lv_obj_create(panel);
    lv_obj_set_size(s_detail_content, SCR_W - LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(s_detail_content, 0, 0);
    lv_obj_set_style_bg_opa(s_detail_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_detail_content, 0, 0);
    lv_obj_set_style_pad_all(s_detail_content, UISY(16), 0);
    lv_obj_clear_flag(s_detail_content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_detail_content, LV_OBJ_FLAG_HIDDEN);

/* The app build, the P4 boards (1280x720/1280x800) and the 7B (1024x600,
 * #50) get the big type tier; the big fonts are only compiled for those. */
#if defined(APKFLIGHT) || defined(CONFIG_IDF_TARGET_ESP32P4) || \
    defined(CONFIG_CANFLIGHT_BOARD_WAVESHARE_7B)
    /* The 7B's 600 px leave only 120 px of vertical slack below the
     * 432 px design block, short of the 160 the P4 panels clear, but the
     * big tier fits it fine (#57, verified on hardware by bteskera). */
#if defined(CONFIG_CANFLIGHT_BOARD_WAVESHARE_7B)
    s_big = true;
#else
    s_big = DTL_VEXT >= 160;
#endif
    s_f_code = s_big ? UIFONT(&lv_font_montserrat_44, &lv_font_montserrat_28) : UIFONT(&lv_font_montserrat_32, &lv_font_montserrat_20);
    s_f_val = s_big ? UIFONT(&lv_font_montserrat_28, &lv_font_montserrat_16) : UIFONT(&lv_font_montserrat_20, &lv_font_montserrat_12);
    s_f_name = s_big ? UIFONT(&font_pl_20, &font_pl_12) : UIFONT(&font_pl_16, &font_pl_10);
    s_f_small = s_big ? UIFONT(&font_pl_16, &font_pl_10) : UIFONT(&font_pl_14, &font_pl_8);
#else
    s_big = false;
    s_f_code = UIFONT(&lv_font_montserrat_32, &lv_font_montserrat_20);
    s_f_val = UIFONT(&lv_font_montserrat_20, &lv_font_montserrat_12);
    s_f_name = UIFONT(&font_pl_16, &font_pl_10);
    s_f_small = UIFONT(&font_pl_14, &font_pl_8);
#endif
    s_city_y = (s_big ? UISY(176) : UISY(152)) + DTL_Y1;
    s_dcity_w = s_big ? UISX(260) : UISX(200);
    int logo_d = s_big ? UISY(128) : UISY(90);

    /* Top: logo + names */
    s_logo_fallback = lv_obj_create(s_detail_content);
    lv_obj_set_size(s_logo_fallback, logo_d, logo_d);
    lv_obj_set_pos(s_logo_fallback, 0, 0);
    lv_obj_set_style_bg_color(s_logo_fallback, COL_ROW_SEL, 0);
    lv_obj_set_style_radius(s_logo_fallback, logo_d / 2, 0);
    lv_obj_set_style_border_width(s_logo_fallback, 0, 0);
    lv_obj_clear_flag(s_logo_fallback, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *fb_label = make_label(s_logo_fallback, UIFONT(&lv_font_montserrat_24, &lv_font_montserrat_14), COL_TEXT);
    lv_obj_center(fb_label);

    s_logo_img = lv_img_create(s_detail_content);
    lv_obj_set_pos(s_logo_img, 0, 0);
    lv_obj_set_style_radius(s_logo_img, UISY(12), 0);
    lv_obj_set_style_clip_corner(s_logo_img, true, 0);
    if (logo_d != 90) {   /* logos are ~90px sources; scale to the tier */
        lv_img_set_zoom(s_logo_img, 256 * logo_d / 90);
        lv_img_set_pivot(s_logo_img, 0, 0);
        lv_img_set_size_mode(s_logo_img, LV_IMG_SIZE_MODE_REAL);
    }
    lv_obj_add_flag(s_logo_img, LV_OBJ_FLAG_HIDDEN);

    int name_x = logo_d + 16;
    s_callsign_label = make_label(s_detail_content, s_f_code, COL_TEXT);
    lv_obj_set_pos(s_callsign_label, name_x, 0);
    s_airline_label = make_label(s_detail_content, s_f_name, COL_DIM);
    lv_obj_set_pos(s_airline_label, name_x, s_big ? UISY(56) : UISY(38));
    s_type_label = make_label(s_detail_content, s_f_name, COL_ACCENT);
    lv_obj_set_pos(s_type_label, name_x, s_big ? UISY(88) : UISY(62));

    lv_obj_t *btn_map = lv_btn_create(s_detail_content);
    lv_obj_set_size(btn_map, s_big ? UISX(118) : UISX(96), s_big ? UISY(48) : UISY(40));
    lv_obj_align(btn_map, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(btn_map, COL_ROW, 0);
    lv_obj_add_event_cb(btn_map, map_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *ml = make_label(btn_map, s_f_name, COL_TEXT);
    lv_label_set_text_fmt(ml, LV_SYMBOL_GPS " %s", L()->map_btn);
    lv_obj_center(ml);

    lv_obj_t *btn_photo = lv_btn_create(s_detail_content);
    lv_obj_set_size(btn_photo, s_big ? UISX(72) : UISX(60), s_big ? UISY(48) : UISY(40));
    lv_obj_align(btn_photo, LV_ALIGN_TOP_RIGHT, s_big ? -UISX(128) : -UISX(104), 0);
    lv_obj_set_style_bg_color(btn_photo, COL_ROW, 0);
    lv_obj_add_event_cb(btn_photo, photo_click_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *pl = make_label(btn_photo, s_f_name, COL_TEXT);
    lv_label_set_text(pl, LV_SYMBOL_IMAGE);
    lv_obj_center(pl);

    /* Route: ORIG -> DEST */
    s_orig_code = make_label(s_detail_content, s_f_code, COL_TEXT);
    lv_obj_set_pos(s_orig_code, 0, UISY(116) + DTL_Y1);
    s_orig_city = make_label(s_detail_content, s_f_small, COL_DIM);
    lv_obj_set_pos(s_orig_city, 0, s_city_y);
    s_orig_flag = lv_img_create(s_detail_content);
    lv_obj_set_pos(s_orig_flag, 0, s_city_y - 2);
    lv_obj_add_flag(s_orig_flag, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *arrow = make_label(s_detail_content,
                                 s_big ? UIFONT(&lv_font_montserrat_32, &lv_font_montserrat_20) : UIFONT(&lv_font_montserrat_24, &lv_font_montserrat_14),
                                 COL_ACCENT);
    lv_label_set_text(arrow, LV_SYMBOL_RIGHT);
    lv_obj_set_pos(arrow, DTL_W / 2 - (s_big ? UISX(10) : UISX(7)), (s_big ? UISY(128) : UISY(122)) + DTL_Y1);

    s_orig_time = make_label(s_detail_content, s_f_name, COL_DIM);
    lv_obj_add_flag(s_orig_time, LV_OBJ_FLAG_HIDDEN);

    s_dest_code = make_label(s_detail_content, s_f_code, COL_TEXT);
    lv_obj_set_pos(s_dest_code, DTL_W - UISX(138), UISY(116) + DTL_Y1);   /* render right-aligns it */

    s_dest_time = make_label(s_detail_content, s_f_name, COL_DIM);
    lv_obj_add_flag(s_dest_time, LV_OBJ_FLAG_HIDDEN);
    s_dest_city = make_label(s_detail_content, s_f_small, COL_DIM);
    lv_obj_set_style_text_align(s_dest_city, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_pos(s_dest_city, DTL_W - s_dcity_w, s_city_y);
    lv_obj_set_width(s_dest_city, s_dcity_w);
    s_dest_flag = lv_img_create(s_detail_content);
    lv_obj_set_pos(s_dest_flag, DTL_W - UISX(30), s_city_y - 2);
    lv_obj_add_flag(s_dest_flag, LV_OBJ_FLAG_HIDDEN);

    s_progress_bar = lv_bar_create(s_detail_content);
    lv_obj_set_size(s_progress_bar, DTL_W, s_big ? UISY(16) : UISY(12));
    lv_obj_set_pos(s_progress_bar, 0, UISY(180) + DTL_Y2);
    lv_bar_set_range(s_progress_bar, 0, 100);
    lv_obj_set_style_bg_color(s_progress_bar, COL_ROW, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_progress_bar, COL_ACCENT, LV_PART_INDICATOR);

    s_progress_label = make_label(s_detail_content, s_f_small, COL_DIM);
    lv_obj_set_pos(s_progress_label, 0, (s_big ? UISY(206) : UISY(200)) + DTL_Y2);

    s_look_label = make_label(s_detail_content, s_f_small, COL_ACCENT);
    lv_obj_set_pos(s_look_label, 0, (s_big ? UISY(231) : UISY(219)) + DTL_Y2);
    lv_obj_set_width(s_look_label, DTL_W);
    lv_label_set_long_mode(s_look_label, LV_LABEL_LONG_DOT);

    /* Stats grid */
    lv_obj_t *grid = lv_obj_create(s_detail_content);
    lv_obj_set_size(grid, DTL_W + UISX(10), s_big ? UISY(172) : UISY(130));
    /* the big tier on the 7B's short slack: the grid moves up into the
     * gap above it, so the squawk line below still fits (#81) */
    const lv_coord_t grid_y = (s_big ? UISY(252) - (DTL_VEXT < 160 ? UISY(16) : 0)
                                     : UISY(238)) + DTL_Y3;
    lv_obj_set_pos(grid, 0, grid_y);
    lv_obj_set_style_bg_opa(grid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(grid, 0, 0);
    lv_obj_set_style_pad_all(grid, 0, 0);
    lv_obj_clear_flag(grid, LV_OBJ_FLAG_SCROLLABLE);

    s_extra_label = make_label(s_detail_content, s_f_small, COL_DIM);
    /* the big tier's taller grid reaches past the design line: on the
     * 7B (120 px of slack) the squawk line sat on the second row of
     * boxes (#81). Below the grid instead. */
    lv_obj_set_pos(s_extra_label, 0,
                   s_big ? grid_y + UISY(172) + UISY(2) : UISY(378) + DTL_VEXT);
    lv_obj_set_width(s_extra_label, DTL_W);
    lv_label_set_long_mode(s_extra_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_speed(s_extra_label, 12, 0);

    make_stat(grid, 0, 0, L()->st_alt, &s_stat_vals[0]);
    make_stat(grid, 1, 0, L()->st_speed, &s_stat_vals[1]);
    make_stat(grid, 2, 0, L()->st_vrate, &s_stat_vals[2]);
    make_stat(grid, 0, 1, L()->st_dist, &s_stat_vals[3]);
    make_stat(grid, 1, 1, L()->st_track, &s_stat_vals[4]);
    lv_obj_t *regbox = make_stat(grid, 2, 1, L()->st_reg, &s_stat_vals[5]);
    s_reg_flag = lv_img_create(regbox);
    lv_obj_align(s_reg_flag, LV_ALIGN_TOP_RIGHT, 0, -2);
    lv_obj_add_flag(s_reg_flag, LV_OBJ_FLAG_HIDDEN);

    /* ship detail: same panel, own content shown when a ship is selected */
    s_ship_content = lv_obj_create(panel);
    lv_obj_set_size(s_ship_content, SCR_W - LIST_W, SCR_H - HEADER_H);
    lv_obj_set_pos(s_ship_content, 0, 0);
    lv_obj_set_style_bg_opa(s_ship_content, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ship_content, 0, 0);
    lv_obj_set_style_pad_all(s_ship_content, UISY(16), 0);
    lv_obj_clear_flag(s_ship_content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_ship_content, LV_OBJ_FLAG_HIDDEN);

    s_ship_name = make_label(s_ship_content, s_f_code, COL_TEXT);
    lv_obj_set_pos(s_ship_name, 0, 0);
    lv_obj_set_width(s_ship_name, DTL_W);
    lv_label_set_long_mode(s_ship_name, LV_LABEL_LONG_DOT);
    s_ship_sub = make_label(s_ship_content, s_f_name, lv_color_hex(0x4fd1c5));
    lv_obj_set_pos(s_ship_sub, 0, s_big ? UISY(62) : UISY(48));

    lv_obj_t *sgrid = lv_obj_create(s_ship_content);
    lv_obj_set_size(sgrid, DTL_W + UISX(10), s_big ? UISY(172) : UISY(130));
    lv_obj_set_pos(sgrid, 0, s_big ? UISY(130) : UISY(104));
    lv_obj_set_style_bg_opa(sgrid, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sgrid, 0, 0);
    lv_obj_set_style_pad_all(sgrid, 0, 0);
    lv_obj_clear_flag(sgrid, LV_OBJ_FLAG_SCROLLABLE);
    make_stat(sgrid, 0, 0, L()->st_speed, &s_ship_vals[0]);
    make_stat(sgrid, 1, 0, L()->st_track, &s_ship_vals[1]);
    make_stat(sgrid, 2, 0, L()->st_dist, &s_ship_vals[2]);
    make_stat(sgrid, 0, 1, L()->ship_dest, &s_ship_vals[3]);
    make_stat(sgrid, 1, 1, "MMSI", &s_ship_vals[4]);
    make_stat(sgrid, 2, 1, L()->ship_pos, &s_ship_vals[5]);
}

static void motion_tick_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!settings_get()->smooth_motion || s_bl_off || s_all_count == 0) {
        return;
    }

    int64_t now_ms = esp_timer_get_time() / 1000;

    /* 0) Full-screen route map overlay */
    const char *mhex = ui_map_hex();
    if (mhex != NULL) {
        int mi = motion_find_hex(mhex);
        if (mi >= 0 && s_mot[mi].valid) {
            double lat, lon;
            float trk;
            motion_eval(&s_mot[mi], now_ms, &lat, &lon, &trk);
            ui_map_set_pos(lat, lon, trk);
        }
        return;
    }

    /* 1) Ambient map overlay */
    if (s_amb != NULL) {
        if (s_amb_retro || (!s_amb_view_ok && s_home_ok)) {
            return;
        }
        for (int i = 0; i < s_all_count && i < MAX_AIRCRAFT; i++) {
            if (!s_mot[i].valid) {
                continue;
            }
            double lat, lon;
            float trk;
            motion_eval(&s_mot[i], now_ms, &lat, &lon, &trk);
            double fx, fy;
            amb_proj_f(lat, lon, &fx, &fy);
            if (fx < -14.0 || fx > SCR_W + 14.0 || fy < -14.0 || fy > SCR_H + 14.0) {
                lv_obj_add_flag(s_amb_planes[i], LV_OBJ_FLAG_HIDDEN);
                if (s_amb_trails[i] != NULL) {
                    lv_obj_add_flag(s_amb_trails[i], LV_OBJ_FLAG_HIDDEN);
                }
                continue;
            }
            float aang = (s_all[i].fcls == FSPR_BALLOON || s_all[i].fcls == FSPR_DRONE) ? 0.0f : trk;
            plane_gfx_move(s_amb_planes[i], &s_amb_plane_gfx[i], (float)fx, (float)fy, aang);
            lv_coord_t x = (lv_coord_t)lround(fx);
            lv_coord_t y = (lv_coord_t)lround(fy);

            if (s_amb_trail_n[i] >= 2 && s_amb_trails[i] != NULL && s_amb_trail_pts != NULL) {
                lv_point_t *tip = &s_amb_trail_pts[i][s_amb_trail_n[i] - 1];
                if (abs(x - tip->x) + abs(y - tip->y) >= 2 &&
                    abs(x - s_amb_trail_pts[i][s_amb_trail_n[i] - 2].x) <= SCR_W / 2) {
                    trail_gfx_move_tip(s_amb_trails[i], &s_amb_trail_gfx[i], x, y);
                }
            }
        }
        for (int i = 0; i < s_shown_count && i < MAX_SHOWN; i++) {
            if (lv_obj_has_flag(s_amb_lbls[i], LV_OBJ_FLAG_HIDDEN)) {
                continue;
            }
            int mi = motion_find_hex(s_shown[i].ac.hex);
            if (mi < 0 || !s_mot[mi].valid) {
                continue;
            }
            lv_coord_t x, y;
            amb_proj(s_mot[mi].disp_lat, s_mot[mi].disp_lon, &x, &y);
            int lx = x + 16, ly = y - 8;
            if (lx > SCR_W - 110) lx = x - 110;
            if (ly < 0) ly = 0;
            if (ly > SCR_H - 40) ly = SCR_H - 40;
            obj_set_pos_if_changed(s_amb_lbls[i], lx, ly);
        }
        return;
    }

    /* 2) Radar view (map mode or polar rings) */
    if (s_view_mode == VIEW_RADAR) {
        if (!view_shows_planes()) {
            return;
        }
        bool map_mode = s_radar_view_ok && s_home_ok;
        int radius_nm = settings_get()->radius_nm;
        if (radius_nm < 1) radius_nm = 1;
        for (int i = 0; i < s_all_count && i < MAX_AIRCRAFT; i++) {
            if (s_all[i].dist_nm < 0 || !s_mot[i].valid) {
                continue;
            }
            double lat, lon;
            float trk;
            motion_eval(&s_mot[i], now_ms, &lat, &lon, &trk);
            double fx, fy;
            if (map_mode) {
                radar_project_f(lat, lon, &fx, &fy);
                if (fx < -14.0 || fx > RADAR_W + 14.0 || fy < -14.0 || fy > RADAR_H + 14.0) {
                    lv_obj_add_flag(s_radar_dots[i], LV_OBJ_FLAG_HIDDEN);
                    if (s_radar_trails[i] != NULL) {
                        lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
                    }
                    continue;
                }
            } else {
                float dnm = s_all[i].dist_nm;
                float bdeg = s_all[i].dir_deg;
                if (s_home_ok) {
                    dnm = (float)(geo_haversine_km(s_home_lat, s_home_lon, lat, lon) / 1.852);
                    bdeg = (float)geo_bearing_deg(s_home_lat, s_home_lon, lat, lon);
                }
                if (dnm > (float)radius_nm) {
                    lv_obj_add_flag(s_radar_dots[i], LV_OBJ_FLAG_HIDDEN);
                    if (s_radar_trails[i] != NULL) {
                        lv_obj_add_flag(s_radar_trails[i], LV_OBJ_FLAG_HIDDEN);
                    }
                    continue;
                }
                double frac = (double)dnm / (double)radius_nm;
                double rad = (double)bdeg * (M_PI / 180.0);
                fx = RADAR_CX + sin(rad) * frac * RADAR_R;
                fy = RADAR_CY - cos(rad) * frac * RADAR_R;
            }
            float rang = (s_all[i].fcls == FSPR_BALLOON || s_all[i].fcls == FSPR_DRONE) ? 0.0f : trk;
            plane_gfx_move(s_radar_dots[i], &s_radar_plane_gfx[i], (float)fx, (float)fy, rang);
            int x = (int)lround(fx);
            int y = (int)lround(fy);

            if (s_radar_trail_n[i] >= 2 && s_radar_trails[i] != NULL && s_radar_trail_pts != NULL) {
                lv_point_t *tip = &s_radar_trail_pts[i][s_radar_trail_n[i] - 1];
                if (abs(x - tip->x) + abs(y - tip->y) >= 2 &&
                    abs(x - s_radar_trail_pts[i][s_radar_trail_n[i] - 2].x) <= RADAR_W / 2) {
                    trail_gfx_move_tip(s_radar_trails[i], &s_radar_trail_gfx[i],
                                       (lv_coord_t)x, (lv_coord_t)y);
                }
            }
        }
        return;
    }

    /* 3) Embedded detail map view */
    if (s_view_mode == VIEW_MAP && s_selected >= 0 && s_selected < s_shown_count &&
        s_shown[s_selected].ac.has_pos) {
        int mi = motion_find_hex(s_shown[s_selected].ac.hex);
        if (mi >= 0 && s_mot[mi].valid) {
            double lat, lon;
            float trk;
            motion_eval(&s_mot[mi], now_ms, &lat, &lon, &trk);
            lv_coord_t x, y;
            project_emb(lat, lon, &x, &y);
            obj_set_pos_if_changed(s_emb_plane, x - 14, y - 14);
            img_set_angle_if_changed(s_emb_plane, (int16_t)(trk * 10));
        }
    }
}

void ui_init(void)
{
    s_shown = heap_caps_calloc(MAX_SHOWN, sizeof(*s_shown), MALLOC_CAP_SPIRAM);
    assert(s_shown != NULL);
    /* ship bookkeeping is bulky; keep it out of internal RAM */
    s_row_ships = heap_caps_calloc(MAX_SHOWN, sizeof(ship_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_marker_ships = heap_caps_calloc(40, sizeof(ship_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_pop_ships = heap_caps_calloc(GRP_MEMBERS, sizeof(ship_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, COL_BG, 0);

    build_header(scr);
    build_list(scr);
    build_detail(scr);
    build_map_panel(scr);
    build_radar_panel(scr);
    build_stats_panel(scr);
    build_retro_panel(scr);

    /* All big tile framebuffers are session-persistent once used, so they
     * are allocated HERE, while PSRAM is one unfragmented block. Lazy
     * allocation used to fail on the 7B (1.2 MB each): after an hour of
     * caches and TLS churn no contiguous block that size was left, and
     * the ambient map never came up (issue #12, second act). Boot-time
     * allocation costs nothing extra in steady state - every buffer ends
     * up allocated anyway once each view has been visited. */
    s_amb_tiles = heap_caps_malloc((size_t)AMB_RENDER_W * AMB_RENDER_H * 2, MALLOC_CAP_SPIRAM);
    s_radar_tiles = heap_caps_malloc((size_t)RADAR_RENDER_W * RADAR_RENDER_H * 2, MALLOC_CAP_SPIRAM);
    s_emb_tiles = heap_caps_malloc((size_t)EMB_RENDER_W * EMB_RENDER_H * 2, MALLOC_CAP_SPIRAM);
    if (s_amb_tiles == NULL || s_radar_tiles == NULL || s_emb_tiles == NULL) {
        ESP_LOGE(TAG, "tile framebuffer alloc FAILED at boot (amb %d radar %d emb %d)",
                 s_amb_tiles != NULL, s_radar_tiles != NULL, s_emb_tiles != NULL);
    }
    s_cycle_timer = lv_timer_create(cycle_timer_cb, CYCLE_MS, NULL);
    lv_timer_pause(s_cycle_timer);
    s_emb_reveal_timer = lv_timer_create(emb_reveal_cb, EMB_WORLD_MS, NULL);
    lv_timer_pause(s_emb_reveal_timer);
    lv_timer_create(clock_timer_cb, 5000, NULL);
    lv_timer_create(logo_tick_cb, 500, NULL);
    lv_timer_create(idle_timer_cb, 10000, NULL);
    lv_timer_create(wake_timer_cb, 2000, NULL);
    lv_timer_create(motion_tick_cb, MOTION_TICK_MS, NULL);
    if (settings_get()->wake_display) {
        apply_view(VIEW_RADAR);
    }
}

static bool s_update_avail;
static char s_update_tag[16];
static lv_timer_t *s_gear_blink;

static void gear_blink_cb(lv_timer_t *t)
{
    static bool on;
    on = !on;
    if (s_gear_label != NULL) {
        lv_obj_set_style_text_color(s_gear_label,
                                    on ? lv_color_hex(0xffd166) : COL_TEXT, 0);
    }
}

void ui_set_update_available(bool available, const char *tag)
{
    s_update_avail = available;
    if (tag != NULL) {
        strlcpy(s_update_tag, tag, sizeof(s_update_tag));
    }
    if (available && s_gear_blink == NULL) {
        s_gear_blink = lv_timer_create(gear_blink_cb, 600, NULL);
    } else if (!available && s_gear_blink != NULL) {
        lv_timer_del(s_gear_blink);
        s_gear_blink = NULL;
        if (s_gear_label != NULL) {
            lv_obj_set_style_text_color(s_gear_label, COL_TEXT, 0);
        }
    }
}

bool ui_update_available(void)
{
    return s_update_avail;
}

const char *ui_update_tag(void)
{
    return s_update_tag;
}

static lv_obj_t *s_flyover_banner;

static void flyover_banner_close(lv_timer_t *t)
{
    if (s_flyover_banner != NULL) {
        lv_obj_del(s_flyover_banner);
        s_flyover_banner = NULL;
    }
}

static void flyover_banner_click(lv_event_t *e)
{
    if (s_flyover_banner != NULL) {
        lv_obj_del(s_flyover_banner);
        s_flyover_banner = NULL;
    }
}

void ui_flyover_banner(const char *callsign, int eta_min, double cpa_km)
{
    if (!lvgl_port_lock(200 / portTICK_PERIOD_MS)) {
        return;
    }
    if (s_flyover_banner != NULL) {
        lv_obj_del(s_flyover_banner);
        s_flyover_banner = NULL;
    }
    s_flyover_banner = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_flyover_banner, UISX(460), UISY(56));
    lv_obj_align(s_flyover_banner, LV_ALIGN_TOP_MID, 0, UISY(54));
    lv_obj_set_style_bg_color(s_flyover_banner, lv_color_hex(0xb8860b), 0);
    lv_obj_set_style_border_width(s_flyover_banner, 0, 0);
    lv_obj_set_style_radius(s_flyover_banner, UISY(10), 0);
    lv_obj_set_style_shadow_width(s_flyover_banner, 16, 0);
    lv_obj_set_style_shadow_opa(s_flyover_banner, LV_OPA_50, 0);
    lv_obj_clear_flag(s_flyover_banner, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_flyover_banner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_flyover_banner, flyover_banner_click, LV_EVENT_CLICKED, NULL);

    lv_obj_t *l = make_label(s_flyover_banner, UIFONT(&font_pl_16, &font_pl_10), lv_color_hex(0xffffff));
    char cpa[64], txt[96];
    snprintf(cpa, sizeof(cpa), L()->cpa_fmt, eta_min, units_dist(cpa_km), units_dist_unit());
    snprintf(txt, sizeof(txt), LV_SYMBOL_EYE_OPEN "  %s  \xC2\xB7  %s", callsign, cpa);
    lv_label_set_text(l, txt);
    lv_obj_center(l);

    lv_timer_t *t = lv_timer_create(flyover_banner_close, 20000, NULL);
    lv_timer_set_repeat_count(t, 1);
    lvgl_port_unlock();
}

void ui_set_status_alert(bool alert)
{
    if (s_status_label != NULL) {
        lv_obj_set_style_text_color(s_status_label,
                                    alert ? lv_color_hex(0xff5252) : COL_DIM, 0);
        lv_obj_set_style_text_font(s_status_label,
                                   alert ? UIFONT(&font_pl_20, &font_pl_12) : UIFONT(&font_pl_14, &font_pl_8), 0);
    }
}

void ui_set_status(const char *text)
{
    if (s_status_label != NULL) {
        lv_label_set_text(s_status_label, text);
    }
}

void ui_set_weather(const char *text)
{
    strlcpy(s_weather_txt, text, sizeof(s_weather_txt));
    if (s_weather_label != NULL) {
        lv_label_set_text(s_weather_label, text);
    }
    if (s_amb != NULL && s_amb_wx != NULL) {
        lv_label_set_text(s_amb_wx, text);
    }
}

static void render_list_selection(void)
{
    /* LVGL style writes have no old-value compare: an unconditional write
     * invalidates the row even when nothing changed, which used to repaint
     * the whole list column every refresh. Shadow the last state per row
     * (3 = never written; theme changes bump s_theme_gen to force a pass). */
    static uint8_t s_row_sel_shadow[MAX_SHOWN];
    static uint8_t s_row_sel_theme = 0xFF;
    if (s_row_sel_theme != (uint8_t)settings_get()->theme) {
        s_row_sel_theme = (uint8_t)settings_get()->theme;
        memset(s_row_sel_shadow, 3, sizeof(s_row_sel_shadow));
    }
    for (int i = 0; i < MAX_SHOWN; i++) {
        bool sel;
        if (i < s_list_plane_rows) {
            sel = s_row_plane_idx[i] == s_selected && s_sel_ship_mmsi == 0;
        } else {
            int si = i - s_list_plane_rows;
            sel = si < s_row_ship_count && s_sel_ship_mmsi != 0 &&
                  s_row_ships[si].mmsi == s_sel_ship_mmsi;
        }
        if (s_row_sel_shadow[i] == (uint8_t)sel) {
            continue;
        }
        s_row_sel_shadow[i] = (uint8_t)sel;
        lv_obj_set_style_bg_color(s_list_rows[i], sel ? COL_ROW_SEL : COL_ROW, 0);
        /* the dim sub-line drowns in the selection color on some themes
           (#11): brighten it towards the text color while selected */
        lv_obj_t *info = lv_obj_get_child(s_list_rows[i], 2);
        if (info != NULL) {
            lv_obj_set_style_text_color(info,
                sel ? lv_color_mix(COL_TEXT, COL_DIM, 170) : COL_DIM, 0);
        }
    }
}

/* fresh data for the selected ship; clears the selection when it is gone */
static bool sel_ship_get(ship_t *out)
{
    if (s_sel_ship_mmsi == 0) {
        return false;
    }
    for (int i = 0; i < s_row_ship_count; i++) {
        if (s_row_ships[i].mmsi == s_sel_ship_mmsi) {
            *out = s_row_ships[i];
            return true;
        }
    }
    s_sel_ship_mmsi = 0;
    return false;
}

static void render_detail(void)
{
    ship_t sh;
    static ship_t s_ship_snap;
    static bool s_ship_snap_ok;
    if (sel_ship_get(&sh)) {
        lv_obj_add_flag(s_detail_content, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_detail_empty, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_ship_content, LV_OBJ_FLAG_HIDDEN);
        if (s_ship_snap_ok && memcmp(&sh, &s_ship_snap, sizeof(sh)) == 0) {
            return;   /* AIS updates arrive every few seconds at most */
        }
        s_ship_snap = sh;
        s_ship_snap_ok = true;
        char nm[28];
        if (sh.name[0]) {
            strlcpy(nm, sh.name, sizeof(nm));
        } else {
            snprintf(nm, sizeof(nm), "MMSI %lu", (unsigned long)sh.mmsi);
        }
        lv_label_set_text(s_ship_name, nm);
        lv_label_set_text(s_ship_sub, ship_type_word(sh.stype));
        char v[40];
        if (settings_get()->metric_units) {
            snprintf(v, sizeof(v), "%.0f km/h", (double)(sh.sog_kt * 1.852f));
        } else {
            snprintf(v, sizeof(v), "%.1f kt", (double)sh.sog_kt);
        }
        lv_label_set_text(s_ship_vals[0], v);
        snprintf(v, sizeof(v), "%d\xC2\xB0 %s", (int)sh.cog_deg,
                 lang_compass((int)sh.cog_deg));
        lv_label_set_text(s_ship_vals[1], v);
        snprintf(v, sizeof(v), "%.1f %s", units_dist(sh.dist_km), units_dist_unit());
        lv_label_set_text(s_ship_vals[2], v);
        lv_label_set_text(s_ship_vals[3], sh.dest[0] ? sh.dest : "-");
        snprintf(v, sizeof(v), "%lu", (unsigned long)sh.mmsi);
        lv_label_set_text(s_ship_vals[4], v);
        snprintf(v, sizeof(v), "%.3f %.3f", sh.lat, sh.lon);
        lv_label_set_text(s_ship_vals[5], v);
        return;
    }
    if (s_ship_content != NULL) {
        lv_obj_add_flag(s_ship_content, LV_OBJ_FLAG_HIDDEN);
    }
    s_ship_snap_ok = false;   /* re-render the ship card on the next select */
    if (s_selected < 0 || s_selected >= s_shown_count) {
        lv_obj_add_flag(s_detail_content, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_detail_empty, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(s_detail_content, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_detail_empty, LV_OBJ_FLAG_HIDDEN);

    /* The card rewrites ~25 labels; skip all of it (and the invalidations)
     * when the selected flight's data is bit-identical to the last render.
     * The clock minute joins the signature for the airport local times,
     * and a missing logo keeps re-rendering so it can pop in when fetched. */
    static shown_flight_t s_det_snap;
    static int s_det_minute = -1;
    static uint8_t s_det_cfg = 0xFF;
    static bool s_det_had_logo;
    const settings_t *dcfg = settings_get();
    uint8_t cfgsig = (uint8_t)((dcfg->theme << 4) |
                               (dcfg->metric_units << 2) | (dcfg->lang & 3));
    int minute = (int)(time(NULL) / 60);
    if (minute == s_det_minute && cfgsig == s_det_cfg && s_det_had_logo &&
        memcmp(&s_shown[s_selected], &s_det_snap, sizeof(s_det_snap)) == 0) {
        return;
    }
    s_det_snap = s_shown[s_selected];
    s_det_minute = minute;
    s_det_cfg = cfgsig;

    const aircraft_t *ac = &s_shown[s_selected].ac;
    const route_info_t *rt = s_shown[s_selected].route.callsign[0] ? &s_shown[s_selected].route : NULL;

    lv_label_set_text(s_callsign_label, ac->callsign[0] ? ac->callsign : ac->hex);

    if (s_shown[s_selected].iata[0]) {
        lv_label_set_text_fmt(s_airline_label, "%s%s%s",
                              s_shown[s_selected].airline,
                              s_shown[s_selected].airline[0] ? "  \xC2\xB7  " : "",
                              s_shown[s_selected].iata);
    } else {
        lv_label_set_text(s_airline_label, s_shown[s_selected].airline);
    }

    if (ac->type_desc[0]) {
        lv_label_set_text(s_type_label, ac->type_desc);
    } else {
        lv_label_set_text(s_type_label, ac->type_icao);
    }

    /* Logo or fallback badge with airline ICAO */
    const char *code = airline_code(ac, rt);
    const lv_img_dsc_t *logo = code ? logos_get(code) : NULL;
    s_det_had_logo = logo != NULL;
    if (logo != NULL) {
        lv_img_set_src(s_logo_img, logo);
        lv_obj_clear_flag(s_logo_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_logo_fallback, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_logo_img, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(s_logo_fallback, LV_OBJ_FLAG_HIDDEN);
        lv_obj_t *fb_label = lv_obj_get_child(s_logo_fallback, 0);
        char badge[8];
        if (code != NULL) {
            strlcpy(badge, code, sizeof(badge));
        } else if (ac->callsign[0]) {
            strlcpy(badge, ac->callsign, 4);
        } else {
            strlcpy(badge, "?", sizeof(badge));
        }
        lv_label_set_text(fb_label, badge);
    }

    char buf[96];
    if (rt != NULL && rt->valid) {
        char lt[8];
        lv_label_set_text(s_orig_code,
                          rt->origin.iata[0] ? rt->origin.iata : rt->origin.icao);
        airport_local_time(&rt->origin, lt, sizeof(lt));
        const lv_img_dsc_t *ofl = flags_get(rt->origin.country);
        if (ofl != NULL) {
            lv_img_set_src(s_orig_flag, ofl);
            lv_obj_clear_flag(s_orig_flag, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(s_orig_city, flags_width(ofl) + UISX(8), s_city_y);
        } else {
            lv_obj_add_flag(s_orig_flag, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(s_orig_city, 0, s_city_y);
        }
        lv_label_set_text_fmt(s_orig_city, "%s%s%s%s",
                              rt->origin.city,
                              rt->origin.country[0] ? " (" : "",
                              rt->origin.country,
                              rt->origin.country[0] ? ")" : "");
        lv_label_set_text(s_orig_time, lt);
        if (lt[0]) {
            lv_obj_clear_flag(s_orig_time, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_orig_time, LV_OBJ_FLAG_HIDDEN);
        }
        lv_label_set_text(s_dest_code,
                          rt->destination.iata[0] ? rt->destination.iata : rt->destination.icao);
        airport_local_time(&rt->destination, lt, sizeof(lt));
        const lv_img_dsc_t *dfl = flags_get(rt->destination.country);
        if (dfl != NULL) {
            lv_img_set_src(s_dest_flag, dfl);
            lv_obj_clear_flag(s_dest_flag, LV_OBJ_FLAG_HIDDEN);
            int dfw = flags_width(dfl);
            lv_obj_set_pos(s_dest_flag, DTL_W - dfw, s_city_y - 2);
            lv_obj_set_width(s_dest_city, s_dcity_w - dfw - UISX(8));
        } else {
            lv_obj_add_flag(s_dest_flag, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_width(s_dest_city, s_dcity_w);
        }
        lv_label_set_text_fmt(s_dest_city, "%s%s%s%s",
                              rt->destination.city,
                              rt->destination.country[0] ? " (" : "",
                              rt->destination.country,
                              rt->destination.country[0] ? ")" : "");
        lv_label_set_text(s_dest_time, lt);
        if (lt[0]) {
            lv_obj_clear_flag(s_dest_time, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_dest_time, LV_OBJ_FLAG_HIDDEN);
        }

        double prog = geo_progress(rt->origin.lat, rt->origin.lon,
                                   rt->destination.lat, rt->destination.lon,
                                   ac->lat, ac->lon);
        lv_bar_set_value(s_progress_bar, (int)(prog * 100.0), LV_ANIM_OFF);
        double remaining = geo_haversine_km(ac->lat, ac->lon,
                                            rt->destination.lat, rt->destination.lon);
        char eta[40];
        format_eta(eta, sizeof(eta), remaining, ac->gs_kts);
        snprintf(buf, sizeof(buf), L()->km_to_go_fmt,
                 (int)(prog * 100.0), units_dist(remaining), units_dist_unit(),
                 eta[0] ? "  -  " : "", eta);
        lv_label_set_text(s_progress_label, buf);
    } else {
        lv_label_set_text(s_orig_code, "----");
        lv_label_set_text(s_orig_city, L()->route_unknown);
        lv_obj_set_pos(s_orig_city, 0, s_city_y);
        lv_label_set_text(s_dest_code, "----");
        lv_label_set_text(s_dest_city, "");
        lv_obj_add_flag(s_orig_flag, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_dest_flag, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_orig_time, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_dest_time, LV_OBJ_FLAG_HIDDEN);
        lv_bar_set_value(s_progress_bar, 0, LV_ANIM_OFF);
        lv_label_set_text(s_progress_label, "");
    }

    /* Right-align the destination code and snap the local times to the
     * airport codes (the code labels are content-sized). */
    lv_obj_update_layout(s_detail_content);
    lv_obj_set_x(s_dest_code, DTL_W - lv_obj_get_width(s_dest_code));
    lv_obj_align_to(s_orig_time, s_orig_code, LV_ALIGN_OUT_RIGHT_BOTTOM, UISX(10), -UISY(6));
    lv_obj_align_to(s_dest_time, s_dest_code, LV_ALIGN_OUT_LEFT_BOTTOM, -UISX(10), -UISY(6));

    if (ac->on_ground) {
        lv_label_set_text(s_stat_vals[0], L()->ground);
    } else {
        units_alt(ac->alt_baro_ft, buf, sizeof(buf));
        lv_label_set_text(s_stat_vals[0], buf);
    }
    units_speed(ac->gs_kts, buf, sizeof(buf));
    lv_label_set_text(s_stat_vals[1], buf);
    units_vrate(ac->baro_rate_fpm, buf, sizeof(buf));
    lv_label_set_text(s_stat_vals[2], buf);
    snprintf(buf, sizeof(buf), "%.1f %s",
             units_dist(ac->dist_nm >= 0 ? ac->dist_nm * 1.852 : 0.0), units_dist_unit());
    lv_label_set_text(s_stat_vals[3], buf);
    snprintf(buf, sizeof(buf), "%.0f\xC2\xB0", (double)ac->track_deg);
    lv_label_set_text(s_stat_vals[4], buf);
    char extra[128];
    size_t el = 0;
    extra[0] = '\0';
    if (ac->squawk[0]) {
        el += snprintf(extra + el, sizeof(extra) - el, "Squawk %s", ac->squawk);
    }
    if (ac->category[0]) {
        el += snprintf(extra + el, sizeof(extra) - el, "%s%s %s",
                       el ? "  \xC2\xB7  " : "", L()->cat_word, ac->category);
    }
    flight_class_t fc = flight_class(ac);
    if (fc != FCLS_LINER) {
        el += snprintf(extra + el, sizeof(extra) - el, "%s%s",
                       el ? "  \xC2\xB7  " : "", L()->cls_names[fc]);
    }
    if (rt != NULL && rt->valid && !ac->on_ground && ac->gs_kts > 80 &&
        rt->destination.tz_known) {
        time_t now = time(NULL);
        if (now > 1600000000) {
            double rem_km = geo_haversine_km(ac->lat, ac->lon,
                                             rt->destination.lat, rt->destination.lon);
            time_t arr = now + (time_t)(rem_km / (ac->gs_kts * 1.852) * 3600.0)
                             + rt->destination.tz_offset_s;
            struct tm tm;
            gmtime_r(&arr, &tm);
            char hh[12], af[64];
            clock_fmt(hh, sizeof(hh), tm.tm_hour, tm.tm_min);
            snprintf(af, sizeof(af), L()->arr_fmt, hh);
            el += snprintf(extra + el, sizeof(extra) - el, "%s%s",
                           el ? "  \xC2\xB7  " : "", af);
        }
    }
    char apt[8];
    int eta_min;
    if (ac->has_pos &&
        runways_approach(ac->lat, ac->lon, ac->track_deg, ac->alt_baro_ft,
                         ac->baro_rate_fpm, ac->gs_kts, apt, sizeof(apt),
                         &eta_min)) {
        airport_t ai;
        const char *where = airports_lookup(apt, &ai) && ai.city[0] ? ai.city : apt;
        char ap[64];
        snprintf(ap, sizeof(ap), L()->apr_fmt, where, eta_min);
        el += snprintf(extra + el, sizeof(extra) - el, "%s%s",
                       el ? "  \xC2\xB7  " : "", ap);
    }
    lv_label_set_text(s_extra_label, extra);

    const char *cc = reg_country(ac->reg);
    const lv_img_dsc_t *rfl = ac->reg[0] && cc != NULL ? flags_get(cc) : NULL;
    if (rfl != NULL) {
        lv_img_set_src(s_reg_flag, rfl);
        lv_obj_clear_flag(s_reg_flag, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_reg_flag, LV_OBJ_FLAG_HIDDEN);
    }
    if (ac->reg[0] && cc != NULL) {
        /* ASCII only: this tile uses the built-in Montserrat font */
        snprintf(buf, sizeof(buf), "%s (%s)", ac->reg, cc);
        lv_label_set_text(s_stat_vals[5], buf);
    } else {
        lv_label_set_text(s_stat_vals[5], ac->reg[0] ? ac->reg : "-");
    }

    /* spotter line: where to look + flyover prediction */
    char look[128] = "";
    /* below ~1 degree the aircraft is behind the horizon (a tracked flight
     * hundreds of km away): no "look there" hint */
    if (ac->has_pos && !ac->on_ground && ac->dist_nm >= 0 && s_home_ok &&
        geo_elevation_deg(ac->dist_nm * 1.852, ac->alt_baro_ft) >= 1.0) {
        double t_s, cpa_km;
        bool cpa_ok = geo_cpa(s_home_lat, s_home_lon, ac->lat, ac->lon,
                              ac->track_deg, ac->gs_kts, &t_s, &cpa_km) &&
                      cpa_km < 25.0 && t_s < 30 * 60;
        /* the compact variant leaves room for the flyover prediction */
        int n = snprintf(look, sizeof(look),
                         cpa_ok ? L()->look_short_fmt : L()->look_fmt,
                         lang_compass((int)ac->dir_deg),
                         (int)geo_elevation_deg(ac->dist_nm * 1.852, ac->alt_baro_ft));
        if (cpa_ok && n > 0 && (size_t)n < sizeof(look) - 8) {
            snprintf(look + n, sizeof(look) - n, "  \xC2\xB7  ");
            n = strlen(look);
            snprintf(look + n, sizeof(look) - n, L()->cpa_fmt, (int)(t_s / 60),
                     units_dist(cpa_km), units_dist_unit());
        }
    }
    lv_label_set_text(s_look_label, look);
}

void ui_update(const aircraft_list_t *list)
{
    /* Snapshot aircraft + routes so touch callbacks never race the fetcher. */
    flight_stats_get(&s_stats_snap);
    s_all_count = 0;
    for (int i = 0; i < list->count && i < MAX_AIRCRAFT; i++) {
        if (!list->ac[i].has_pos) {
            continue;
        }
        amb_target_t *t = &s_all[s_all_count++];
        strlcpy(t->hex, list->ac[i].hex, sizeof(t->hex));
        strlcpy(t->callsign, list->ac[i].callsign, sizeof(t->callsign));
        strlcpy(t->type_icao, list->ac[i].type_icao, sizeof(t->type_icao));
        t->lat = list->ac[i].lat;
        t->lon = list->ac[i].lon;
        t->track = list->ac[i].track_deg;
        t->gs_kts = list->ac[i].gs_kts;
        t->track_rate_dps = list->ac[i].track_rate_dps;
        t->seen_pos_s = list->ac[i].seen_pos_s;
        t->dist_nm = list->ac[i].dist_nm;
        t->dir_deg = list->ac[i].dir_deg;
        t->alt_ft = list->ac[i].alt_baro_ft;
        t->ground = list->ac[i].on_ground;
        t->fcls = (uint8_t)flight_sprite(&list->ac[i]);
    }
    motion_sync_from_all(list->fetched_at_ms);
    /* Left list / Detail / Route Map / Auto-cycle stay scoped to radius_nm
     * (except Track mode, which follows a single flight at any distance). */
    const settings_t *ucfg = settings_get();
    bool track_single = ucfg->track_on && ucfg->track_id[0] && list->count == 1;
    int scoped = 0;
    for (int i = 0; i < list->count && scoped < MAX_SHOWN; i++) {
        if (!track_single && list->ac[i].dist_nm > (float)ucfg->radius_nm) {
            break;
        }
        scoped++;
    }
    s_shown_count = scoped;
    for (int i = 0; i < s_shown_count; i++) {
        s_shown[i].ac = list->ac[i];
        const route_info_t *rt = routes_get_cached(list->ac[i].callsign);
        if (rt != NULL && rt->valid && list->ac[i].has_pos &&
            !geo_route_plausible_dir(rt->origin.lat, rt->origin.lon,
                                     rt->destination.lat, rt->destination.lon,
                                     list->ac[i].lat, list->ac[i].lon,
                                     list->ac[i].track_deg, list->ac[i].gs_kts,
                                     list->ac[i].baro_rate_fpm)) {
            /* Stale/reused callsign in the route DB - don't show nonsense. */
            rt = NULL;
        }
        if (rt != NULL) {
            s_shown[i].route = *rt;
        } else {
            memset(&s_shown[i].route, 0, sizeof(route_info_t));
        }

        s_shown[i].iata[0] = '\0';
        const char *fa = faflight_get_cached(list->ac[i].callsign);
        if (fa != NULL && fa[0]) {
            strlcpy(s_shown[i].iata, fa, sizeof(s_shown[i].iata));
        }

        /* Airline display name: route DB first, adsbdb airline lookup second */
        s_shown[i].airline[0] = '\0';
        if (rt != NULL && rt->valid && rt->airline_name[0]) {
            strlcpy(s_shown[i].airline, rt->airline_name, sizeof(s_shown[i].airline));
        } else {
            const char *code = airline_code(&s_shown[i].ac, rt);
            const char *name = code ? airlines_get_cached(code) : NULL;
            if (name != NULL) {
                strlcpy(s_shown[i].airline, name, sizeof(s_shown[i].airline));
            }
        }
    }

    /* Keep selection pinned to the same aircraft across refreshes. */
    s_selected = -1;
    for (int i = 0; i < s_shown_count; i++) {
        if (s_selected_hex[0] && strcmp(s_shown[i].ac.hex, s_selected_hex) == 0) {
            s_selected = i;
            break;
        }
    }
    if (s_selected < 0 && s_shown_count > 0) {
        s_selected = 0;
        strlcpy(s_selected_hex, s_shown[0].ac.hex, sizeof(s_selected_hex));
    }
    /* #44: the detail view sticks to the nearest aircraft (the list is
     * sorted by distance). A tap on another one keeps it for 30 s. */
    if (settings_get()->pin_nearest && s_shown_count > 0 && s_selected != 0 &&
        lv_disp_get_inactive_time(NULL) > 30000U) {
        s_selected = 0;
        strlcpy(s_selected_hex, s_shown[0].ac.hex, sizeof(s_selected_hex));
    }

    /* The ambient overlay is opaque and full-screen: rendering the list
     * and right panel under it would invalidate large areas and repaint
     * the covering map image for nothing. amb_close() re-renders once. */
    if (s_amb == NULL) {
        render_list_rows();
        render_list_selection();
        render_right();
    }
    render_ambient();
    const char *mhex = ui_map_hex();
    if (mhex != NULL) {
        for (int i = 0; i < list->count; i++) {
            if (strcmp(list->ac[i].hex, mhex) == 0) {
                const route_info_t *rt = routes_get_cached(list->ac[i].callsign);
                if (rt != NULL && rt->valid && list->ac[i].has_pos &&
                    !geo_route_plausible_dir(rt->origin.lat, rt->origin.lon,
                                             rt->destination.lat, rt->destination.lon,
                                             list->ac[i].lat, list->ac[i].lon,
                                             list->ac[i].track_deg, list->ac[i].gs_kts,
                                             list->ac[i].baro_rate_fpm)) {
                    rt = NULL;
                }
                ui_map_update(&list->ac[i], rt);
                break;
            }
        }
    }
    wake_display_eval(true);
}

static const char *ship_type_word(uint8_t t)
{
    if (t == 30) return "FISHING";
    if (t == 31 || t == 32 || t == 52) return "TUG";
    if (t == 35) return "MILITARY";
    if (t == 36) return "SAIL";
    if (t == 37) return "PLEASURE";
    if (t >= 60 && t <= 69) return "PASSENGER";
    if (t >= 70 && t <= 79) return "CARGO";
    if (t >= 80 && t <= 89) return "TANKER";
    return "SHIP";
}

/* on the radar map view the list mirrors the visible frame */
static bool radar_view_filter(double lat, double lon, float dist_km)
{
    if (s_view_mode != VIEW_RADAR || !s_radar_view_ok) {
        return true;
    }
    int x, y;
    return radar_place(lat, lon, dist_km, true,
                       settings_get()->radius_nm, &x, &y);
}

static void render_list_rows(void)
{
    bool ships_on = settings_get()->ships_enabled;
    if (s_list_mode_btnm != NULL) {
        if (ships_on) {
            lv_obj_clear_flag(s_list_mode_btnm, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(s_list_mode_btnm, LV_OBJ_FLAG_HIDDEN);
        }
    }
    uint8_t mode = ships_on ? s_list_mode : 0;

    ship_t *ships = ui_ship_buf();
    int n_ships = 0;
    if (mode != 0 && ships != NULL) {
        n_ships = ships_get(ships, MAX_SHIPS);
        /* nearest first */
        for (int i = 1; i < n_ships; i++) {
            ship_t tmp = ships[i];
            int j = i - 1;
            while (j >= 0 && ships[j].dist_km > tmp.dist_km) {
                ships[j + 1] = ships[j];
                j--;
            }
            ships[j + 1] = tmp;
        }
    }
    int n_planes = 0;
    if (mode != 1) {
        for (int i = 0; i < s_shown_count && n_planes < MAX_SHOWN; i++) {
            if (radar_view_filter(s_shown[i].ac.lat, s_shown[i].ac.lon,
                                  (float)(s_shown[i].ac.dist_nm * 1.852))) {
                s_row_plane_idx[n_planes++] = i;
            }
        }
    }
    s_list_plane_rows = n_planes;
    s_row_ship_count = 0;
    for (int i = 0; s_row_ships != NULL && i < n_ships && s_row_ship_count < MAX_SHOWN; i++) {
        if (radar_view_filter(ships[i].lat, ships[i].lon, ships[i].dist_km)) {
            s_row_ships[s_row_ship_count++] = ships[i];
        }
    }

    for (int i = 0; i < MAX_SHOWN; i++) {
        if (i >= n_planes && i - n_planes < n_ships) {
            const ship_t *sh = &ships[i - n_planes];
            lv_obj_t *row = s_list_rows[i];
            lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);
            lv_obj_t *cs_label = lv_obj_get_child(row, 0);
            char nm[24];
            if (sh->name[0]) {
                strlcpy(nm, sh->name, sizeof(nm));
            } else {
                snprintf(nm, sizeof(nm), "%lu", (unsigned long)sh->mmsi);
            }
            label_set_if_changed(cs_label, nm);
            text_color_if_changed(cs_label, lv_color_hex(0x4fd1c5));
            lv_obj_t *typechip = lv_obj_get_child(row, 1);
            label_set_if_changed(typechip, sh->dest[0] ? sh->dest : ship_type_word(sh->stype));
            text_color_if_changed(typechip, lv_color_hex(0x4fd1c5));
            char info[64];
            char us[20];
            snprintf(info, sizeof(info), "%s  %s  %.1f %s",
                     ship_type_word(sh->stype),
                     units_speed(sh->sog_kt, us, sizeof(us)),
                     units_dist(sh->dist_km), units_dist_unit());
            label_set_if_changed(lv_obj_get_child(row, 2), info);
            lv_obj_add_flag(lv_obj_get_child(row, 3), LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(lv_obj_get_child(row, 4), LV_OBJ_FLAG_HIDDEN);
            continue;
        }
        if (i < n_planes) {
            const aircraft_t *ac = &s_shown[s_row_plane_idx[i]].ac;
            lv_obj_t *row = s_list_rows[i];
            lv_obj_clear_flag(row, LV_OBJ_FLAG_HIDDEN);

            lv_obj_t *cs_label = lv_obj_get_child(row, 0);
            label_set_if_changed(cs_label, ac->callsign[0] ? ac->callsign : ac->hex);
            /* gold for military / heavies / watchlist hits */
            bool interesting = flight_is_interesting(ac, settings_get()->watch_regs);
            text_color_if_changed(cs_label,
                                  interesting ? lv_color_hex(0xffd166) : COL_TEXT);
            lv_obj_t *typechip = lv_obj_get_child(row, 1);
            label_set_if_changed(typechip, ac->type_icao[0] ? ac->type_icao : "?");
            text_color_if_changed(typechip, class_color(flight_class(ac)));

            char info[64];
            if (ac->on_ground) {
                snprintf(info, sizeof(info), "%s  -  %.1f %s", L()->ground,
                         units_dist(ac->dist_nm * 1.852), units_dist_unit());
            } else {
                const char *trend = "";
                if (ac->baro_rate_fpm > 300) {
                    trend = LV_SYMBOL_UP " ";
                } else if (ac->baro_rate_fpm < -300) {
                    trend = LV_SYMBOL_DOWN " ";
                }
                char ua[20], us[20];
                snprintf(info, sizeof(info), "%s%s  %s  %.1f %s",
                         trend, units_alt(ac->alt_baro_ft, ua, sizeof(ua)),
                         units_speed(ac->gs_kts, us, sizeof(us)),
                         units_dist(ac->dist_nm * 1.852), units_dist_unit());
            }
            label_set_if_changed(lv_obj_get_child(row, 2), info);

            /* origin/destination codes on the right of the info line (#28) */
            lv_obj_t *route_lbl = lv_obj_get_child(row, 3);
            const route_info_t *rrt = &s_shown[s_row_plane_idx[i]].route;
            if (settings_get()->show_route && rrt->callsign[0] && rrt->valid) {
                char rtxt[16];
                snprintf(rtxt, sizeof(rtxt), "%s " LV_SYMBOL_RIGHT " %s",
                         rrt->origin.iata[0] ? rrt->origin.iata : rrt->origin.icao,
                         rrt->destination.iata[0] ? rrt->destination.iata
                                                  : rrt->destination.icao);
                label_set_if_changed(route_lbl, rtxt);
                lv_obj_clear_flag(route_lbl, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(route_lbl, LV_OBJ_FLAG_HIDDEN);
            }

            lv_obj_t *logo_img = lv_obj_get_child(row, 4);
            const char *code = airline_code(ac, &s_shown[s_row_plane_idx[i]].route);
            const lv_img_dsc_t *logo = code ? logos_get(code) : NULL;
            if (logo != NULL) {
                lv_img_set_src(logo_img, logo);
                lv_obj_clear_flag(logo_img, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(logo_img, LV_OBJ_FLAG_HIDDEN);
            }
        } else {
            lv_obj_add_flag(s_list_rows[i], LV_OBJ_FLAG_HIDDEN);
        }
    }
}


/* ---------- toast + physical input actions (#13) ---------- */

static lv_obj_t *s_toast;
static lv_timer_t *s_toast_timer;

static void toast_close(lv_timer_t *t)
{
    (void)t;
    s_toast_timer = NULL;   /* one-shot: LVGL frees it after this call */
    if (lvgl_port_lock(200 / portTICK_PERIOD_MS)) {
        if (s_toast != NULL) {
            lv_obj_del(s_toast);
            s_toast = NULL;
        }
        lvgl_port_unlock();
    }
}

static void toast_click_cb(lv_event_t *e)
{
    (void)e;
    if (s_toast_timer != NULL) {
        lv_timer_del(s_toast_timer);
        s_toast_timer = NULL;
    }
    if (s_toast != NULL) {
        lv_obj_del_async(s_toast);
        s_toast = NULL;
    }
}

static void toast_show(const char *text, uint32_t ms, bool notice)
{
    if (!lvgl_port_lock(200 / portTICK_PERIOD_MS)) {
        return;
    }
    if (s_toast_timer != NULL) {   /* an older toast's timer must not close this one */
        lv_timer_del(s_toast_timer);
        s_toast_timer = NULL;
    }
    if (s_toast != NULL) {
        lv_obj_del(s_toast);
        s_toast = NULL;
    }
    s_toast = lv_obj_create(lv_layer_top());
    lv_obj_set_size(s_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -UISY(24));
    lv_obj_set_style_bg_color(s_toast, COL_PANEL, 0);
    lv_obj_set_style_border_width(s_toast, notice ? 2 : 1, 0);
    lv_obj_set_style_border_color(s_toast, COL_ACCENT, 0);
    lv_obj_set_style_radius(s_toast, UISY(10), 0);
    lv_obj_set_style_pad_all(s_toast, UISY(notice ? 14 : 10), 0);
    lv_obj_clear_flag(s_toast, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *l = make_label(s_toast, UIFONT(&font_pl_16, &font_pl_10), COL_TEXT);
    if (notice) {
        /* long alerts wrap instead of running off the screen; a tap closes */
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(l, SCR_W * 3 / 4);
        lv_obj_add_flag(s_toast, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_toast, toast_click_cb, LV_EVENT_CLICKED, NULL);
    }
    lv_label_set_text(l, text);
    s_toast_timer = lv_timer_create(toast_close, ms, NULL);
    lv_timer_set_repeat_count(s_toast_timer, 1);
    lvgl_port_unlock();
}

void ui_toast(const char *text)
{
    toast_show(text, 2200, false);
}

void ui_notice(const char *text)
{
    toast_show(text, 20000, true);
}

/* UI-side actions for input_ctl. MUST be called while holding the LVGL
 * lock. Returns false for names it does not own. */
bool ui_input_action(const char *a)
{
    /* A button press or API call is user activity: without this the idle
     * watcher reopened the screensaver seconds after a "wake". The
     * actions that darken the screen on purpose must not count. */
    if (strcmp(a, "screensaver") != 0 && strcmp(a, "screen_off") != 0 &&
        !(strcmp(a, "screen_toggle") == 0 && !s_bl_off)) {
        lv_disp_trig_activity(NULL);
    }
    if (strcmp(a, "next_view") == 0 || strcmp(a, "prev_view") == 0) {
        apply_view(view_step(s_view_mode, a[0] == 'n' ? 1 : -1));
        return true;
    }
    if (strcmp(a, "next_ac") == 0 || strcmp(a, "prev_ac") == 0) {
        if (s_shown_count == 0) {
            return true;
        }
        int d = a[0] == 'n' ? 1 : s_shown_count - 1;
        s_selected = s_selected < 0 ? 0 : (s_selected + d) % s_shown_count;
        strlcpy(s_selected_hex, s_shown[s_selected].ac.hex, sizeof(s_selected_hex));
        s_sel_ship_mmsi = 0;
        render_list_selection();
        render_right();
        int row = row_of_shown(s_selected);
        if (row >= 0) {
            lv_obj_scroll_to_view(s_list_rows[row], LV_ANIM_ON);
        }
        if (s_cycle_timer != NULL) {
            lv_timer_reset(s_cycle_timer);
        }
        return true;
    }
    if (strcmp(a, "zoom_in") == 0 || strcmp(a, "zoom_out") == 0) {
        double z = s_radar_zoom * (strcmp(a, "zoom_in") == 0 ? 1.0 / 1.5 : 1.5);
        if (z < 0.18) z = 0.18;
        if (z > 3.4) z = 3.4;
        if (z > 0.95 && z < 1.06) z = 1.0;
        s_radar_zoom = z;
        radar_tiles_want();
        return true;
    }
    /* Screen control for HTTP (/api/input), MQTT and physical buttons */
    if (strcmp(a, "screensaver") == 0) {
        if (s_amb == NULL) {
            amb_show();
        }
        return true;
    }
    if (strcmp(a, "screen_off") == 0 ||
        (strcmp(a, "screen_toggle") == 0 && !s_bl_off)) {
        waveshare_rgb_lcd_bl_off();
        s_bl_off = true;
        s_bl_forced = true;
        return true;
    }
    if (strcmp(a, "screen_on") == 0 || strcmp(a, "screen_toggle") == 0) {
        if (s_bl_off) {
            waveshare_rgb_lcd_bl_on();
            ui_apply_brightness();
            s_bl_off = false;
        }
        s_bl_forced = false;
        s_wake_asleep = false;
        wake_shield_show(false);
        return true;
    }
    if (strcmp(a, "wake") == 0) {
        s_bl_forced = false;
        s_wake_asleep = false;
        wake_shield_show(false);
        if (s_bl_off) {
            waveshare_rgb_lcd_bl_on();
            ui_apply_brightness();
            s_bl_off = false;
        }
        if (s_amb != NULL) {
            amb_close();
        }
        return true;
    }
    if (strcmp(a, "list_planes") == 0) { ui_set_list_mode(0); return true; }
    if (strcmp(a, "list_ships") == 0)  { ui_set_list_mode(1); return true; }
    if (strcmp(a, "list_all") == 0)    { ui_set_list_mode(2); return true; }
    return false;
}
