#include "runways.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "geo_math.h"
#include "esp_log.h"

static const char *TAG = "runways";

typedef struct {
    char  icao[5];
    float le_lat, le_lon, he_lat, he_lon;
} runway_t;

static runway_t *s_rw;
static int s_count = -1;    /* -1 = not loaded yet */

static void load(void)
{
    s_count = 0;
    FILE *f = fopen("/assets/runways.tsv", "r");
    if (f == NULL) {
        ESP_LOGW(TAG, "no runway database");
        return;
    }
    int cap = 5000;
    s_rw = heap_caps_malloc(cap * sizeof(runway_t), MALLOC_CAP_SPIRAM);
    if (s_rw == NULL) {
        fclose(f);
        return;
    }
    char line[128];
    while (s_count < cap && fgets(line, sizeof(line), f) != NULL) {
        char icao[8];
        runway_t r;
        if (sscanf(line, "%7s\t%f\t%f\t%f\t%f",
                   icao, &r.le_lat, &r.le_lon, &r.he_lat, &r.he_lon) == 5) {
            strlcpy(r.icao, icao, sizeof(r.icao));
            s_rw[s_count++] = r;
        }
    }
    fclose(f);
    ESP_LOGI(TAG, "loaded %d runways", s_count);
}

#define RW_COLOR 0x4E19   /* muted teal, readable on the dark map */

static inline void put_px(uint16_t *fb, int w, int h, int x, int y)
{
    if (x >= 0 && x < w && y >= 0 && y < h) {
        fb[(size_t)y * w + x] = RW_COLOR;
    }
}

/* 2 px thick Bresenham segment */
static void draw_line(uint16_t *fb, int w, int h, int x0, int y0, int x1, int y1)
{
    int dx = abs(x1 - x0), dy = -abs(y1 - y0);
    int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        put_px(fb, w, h, x0, y0);
        put_px(fb, w, h, x0 + 1, y0);
        put_px(fb, w, h, x0, y0 + 1);
        if (x0 == x1 && y0 == y1) {
            break;
        }
        int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

void runways_draw(uint16_t *fb, int w, int h, const tile_view_t *view)
{
    if (s_count < 0) {
        load();
    }
    /* Projecting all 4000+ runways cost enough on every radar and
     * screensaver render to show up in task-watchdog backtraces (#35).
     * Cull by the view's lat/lon box first (one inverse Mercator per
     * edge, 0.5 degree margin), project only what can be visible. */
    double world = 256.0 * (double)(1 << view->z);
    double lon_w = view->px0 / world * 360.0 - 180.0;
    double lon_e = (view->px0 + view->w) / world * 360.0 - 180.0;
    double lat_n = atan(sinh(M_PI * (1.0 - 2.0 * view->py0 / world))) * 180.0 / M_PI;
    double lat_s = atan(sinh(M_PI * (1.0 - 2.0 * (view->py0 + view->h) / world))) * 180.0 / M_PI;
    bool lon_cull = lon_w >= -180.0 && lon_e <= 180.0;   /* skip near the antimeridian */
    for (int i = 0; i < s_count; i++) {
        float mlat = s_rw[i].le_lat, mlon = s_rw[i].le_lon;
        if (mlat < lat_s - 0.5 || mlat > lat_n + 0.5 ||
            (lon_cull && (mlon < lon_w - 0.5 || mlon > lon_e + 0.5))) {
            continue;
        }
        int x0, y0, x1, y1;
        tilemap_project(view, s_rw[i].le_lat, s_rw[i].le_lon, &x0, &y0);
        tilemap_project(view, s_rw[i].he_lat, s_rw[i].he_lon, &x1, &y1);
        /* skip strips fully off screen or degenerate at this zoom */
        if ((x0 < 0 && x1 < 0) || (x0 >= w && x1 >= w) ||
            (y0 < 0 && y1 < 0) || (y0 >= h && y1 >= h)) {
            continue;
        }
        if (abs(x1 - x0) < 2 && abs(y1 - y0) < 2) {
            continue;
        }
        draw_line(fb, w, h, x0, y0, x1, y1);
    }
}

static float ang_diff(float a, float b)
{
    float d = fmodf(a - b + 540.0f, 360.0f) - 180.0f;
    return d < 0 ? -d : d;
}

bool runways_approach(double lat, double lon, float track_deg, int alt_ft,
                      int vs_fpm, float gs_kts, char *icao_out, size_t icao_len,
                      int *eta_min)
{
    if (alt_ft <= 0 || alt_ft > 10000 || vs_fpm > -200 || gs_kts < 60) {
        return false;
    }
    if (s_count < 0) {
        load();
    }
    double best_km = 35.0;
    int best = -1;
    for (int i = 0; i < s_count; i++) {
        double mlat = (s_rw[i].le_lat + s_rw[i].he_lat) / 2.0;
        double mlon = (s_rw[i].le_lon + s_rw[i].he_lon) / 2.0;
        double d = geo_haversine_km(lat, lon, mlat, mlon);
        if (d >= best_km) {
            continue;
        }
        float rwb = (float)geo_bearing_deg(s_rw[i].le_lat, s_rw[i].le_lon,
                                           s_rw[i].he_lat, s_rw[i].he_lon);
        float a = ang_diff(track_deg, rwb);
        if (a > 20.0f && a < 160.0f) {
            continue;       /* not aligned with the runway axis */
        }
        float to_rw = (float)geo_bearing_deg(lat, lon, mlat, mlon);
        if (ang_diff(track_deg, to_rw) > 30.0f) {
            continue;       /* aligned but flying away */
        }
        best_km = d;
        best = i;
    }
    if (best < 0) {
        return false;
    }
    strlcpy(icao_out, s_rw[best].icao, icao_len);
    *eta_min = (int)(best_km / (gs_kts * 1.852) * 60.0 + 0.5);
    return true;
}

int runways_list_in_bbox(double lat_s, double lat_n, double lon_w, double lon_e,
                         runway_apt_t *out, int max)
{
    if (s_count < 0) {
        load();
    }
    if (s_rw == NULL || out == NULL || max <= 0) {
        return 0;
    }
    int n = 0;
    int cnt[32];
    if (max > 32) {
        max = 32;
    }
    for (int i = 0; i < s_count; i++) {
        double mlat = (s_rw[i].le_lat + s_rw[i].he_lat) * 0.5;
        double mlon = (s_rw[i].le_lon + s_rw[i].he_lon) * 0.5;
        if (mlat < lat_s || mlat > lat_n || mlon < lon_w || mlon > lon_e) {
            continue;
        }
        int found = -1;
        for (int j = 0; j < n; j++) {
            if (strcmp(out[j].icao, s_rw[i].icao) == 0) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            out[found].lat += mlat;
            out[found].lon += mlon;
            cnt[found]++;
        } else if (n < max) {
            strlcpy(out[n].icao, s_rw[i].icao, sizeof(out[n].icao));
            out[n].lat = mlat;
            out[n].lon = mlon;
            cnt[n] = 1;
            n++;
        }
    }
    for (int j = 0; j < n; j++) {
        if (cnt[j] > 1) {
            out[j].lat /= cnt[j];
            out[j].lon /= cnt[j];
        }
    }
    return n;
}

int runways_format_summary(const char *icao, char *out, size_t n)
{
    if (out == NULL || n == 0) {
        return 0;
    }
    out[0] = '\0';
    if (icao == NULL || icao[0] == '\0') {
        return 0;
    }
    if (s_count < 0) {
        load();
    }
    struct {
        int d1, d2, len_m;
    } rw[16];
    int n_rw = 0;
    int max_len = 0;
    for (int i = 0; i < s_count && n_rw < 16; i++) {
        if (strcmp(s_rw[i].icao, icao) != 0) {
            continue;
        }
        double b = geo_bearing_deg(s_rw[i].le_lat, s_rw[i].le_lon,
                                   s_rw[i].he_lat, s_rw[i].he_lon);
        int d1 = (int)((b + 5.0) / 10.0) % 36;
        if (d1 == 0) {
            d1 = 36;
        }
        int d2 = (d1 + 18) % 36;
        if (d2 == 0) {
            d2 = 36;
        }
        if (d1 > d2) {
            int tmp = d1;
            d1 = d2;
            d2 = tmp;
        }
        int len_m = (int)(geo_haversine_km(s_rw[i].le_lat, s_rw[i].le_lon,
                                           s_rw[i].he_lat, s_rw[i].he_lon) * 1000.0 + 0.5);
        len_m = ((len_m + 5) / 10) * 10;   /* round to nearest 10 m */
        rw[n_rw].d1 = d1;
        rw[n_rw].d2 = d2;
        rw[n_rw].len_m = len_m;
        if (len_m > max_len) {
            max_len = len_m;
        }
        n_rw++;
    }
    if (n_rw == 0) {
        return 0;
    }
    /* Sort longest runway first so main runways always appear first. */
    for (int i = 1; i < n_rw; i++) {
        int d1 = rw[i].d1, d2 = rw[i].d2, len_m = rw[i].len_m;
        int j = i - 1;
        while (j >= 0 && rw[j].len_m < len_m) {
            rw[j + 1] = rw[j];
            j--;
        }
        rw[j + 1].d1 = d1;
        rw[j + 1].d2 = d2;
        rw[j + 1].len_m = len_m;
    }
    /* Count kept runways (skip tiny <500 m strips when real runways exist). */
    int kept = 0;
    for (int i = 0; i < n_rw && kept < 4; i++) {
        if (max_len >= 800 && rw[i].len_m < 500) {
            continue;
        }
        kept++;
    }
    size_t o = (size_t)snprintf(out, n, kept == 1 ? "Runway: " : "Runways: ");
    int shown = 0;
    for (int i = 0; i < n_rw && shown < 4; i++) {
        if (max_len >= 800 && rw[i].len_m < 500) {
            continue;
        }
        if (shown > 0 && o + 4 < n) {
            o += (size_t)snprintf(out + o, n - o, " \xC2\xB7 ");
        }
        if (o + 20 < n) {
            int lm = rw[i].len_m;
            if (lm >= 1000) {
                o += (size_t)snprintf(out + o, n - o, "%02d/%02d (%d,%03d m)",
                                      rw[i].d1, rw[i].d2, lm / 1000, lm % 1000);
            } else {
                o += (size_t)snprintf(out + o, n - o, "%02d/%02d (%d m)",
                                      rw[i].d1, rw[i].d2, lm);
            }
        }
        shown++;
    }
    return shown;
}
