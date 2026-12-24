#include "sky.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "cJSON.h"
#ifndef APKFLIGHT
#include "esp_attr.h"
#endif
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "http_util.h"
#include "notify.h"
#include "settings.h"
#include "sgp4.h"
#include "tz.h"
#include "ui.h"

static const char *TAG = "sky";

#define SAT_MAX          200
#define SAT_BUF          (160 * 1024)
#define SAT_REFRESH_S    (12 * 3600)       /* elements are fitted ~daily */
/* CelesTrak blocks an address that asks for the same data more often
 * than every two hours, and keeps blocking while the asking goes on */
#define SAT_RETRY_S      (2 * 3600)
#define SAT_SNAPSHOT_S   60
#define PASS_SCAN_S      (5 * 60)
#define PASS_WINDOW_S    (20 * 60)
#define PASS_STEP_S      20
#define PASS_MIN_EL      25.0f             /* worth a push */
#define VIS_MIN_EL       10.0f
#define DARK_SUN_EL      (-6.0)            /* civil twilight is over */
#define KP_BUF           (48 * 1024)
#define KP_REFRESH_S     (15 * 60)
#define AURORA_GAP_S     (6 * 3600)

/* Dipole north geomagnetic pole (IGRF-14, epoch 2025): good to a degree or
 * so for the next years, far below the fuzz of an aurora forecast. */
#define GM_POLE_LAT 80.8
#define GM_POLE_LON (-72.7)

typedef struct {
    char       name[24];
    bool       bright;      /* ISS, Tiangong, Hubble: pass pushes */
    sgp4_sat_t el;
} sat_t;

#ifndef EXT_RAM_NOINIT_ATTR
#define EXT_RAM_NOINIT_ATTR
#endif

/* The elements live in PSRAM that a software restart leaves alone: saving
 * settings restarts the device, and CelesTrak blocks addresses that fetch
 * the same data too often (a long settings session got a home network
 * a 403). Checked by magic, layout size and a checksum, so a cold boot or
 * a firmware with another layout simply downloads again. */
#define SAT_STORE_MAGIC 0x53415431u   /* "SAT1" */
typedef struct {
    uint32_t magic;
    uint32_t size;        /* sizeof(sat_t): catches a changed layout */
    int32_t  n;
    int64_t  loaded_at;   /* unix */
    uint32_t sum;
    sat_t    sats[SAT_MAX];
} sat_store_t;
EXT_RAM_NOINIT_ATTR static sat_store_t s_store;

static uint32_t store_sum(void)
{
    uint32_t h = 2166136261u;
    const uint8_t *p = (const uint8_t *)s_store.sats;
    size_t len = (size_t)s_store.n * sizeof(sat_t);
    for (size_t i = 0; i < len; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    h ^= (uint32_t)s_store.n ^ (uint32_t)s_store.loaded_at;
    return h;
}

static SemaphoreHandle_t s_mux;
static sky_state_t s_st;
static sat_t *s_sats = s_store.sats;
static int s_nsat;
static int64_t s_sat_loaded_at;     /* unix */
static int64_t s_sat_next_try;      /* unix */
static int64_t s_snap_at, s_scan_at, s_kp_at;
static int64_t s_aurora_sent_at;
static char s_pass_sent_key[40];

static void lock(void)
{
    if (s_mux == NULL) {
        s_mux = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_mux, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mux);
}

static const char *compass_en(float az)
{
    static const char *n[16] = { "N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE",
                                 "S", "SSW", "SW", "WSW", "W", "WNW", "NW", "NNW" };
    int i = (int)floorf((az + 11.25f) / 22.5f) & 15;
    return n[i];
}

const char *sky_short_name(const char *name, char *buf, size_t n)
{
    if (strncmp(name, "ISS", 3) == 0) {
        snprintf(buf, n, "ISS");
    } else if (strncmp(name, "CSS", 3) == 0) {
        snprintf(buf, n, "Tiangong");
    } else if (strcmp(name, "HST") == 0) {
        snprintf(buf, n, "Hubble");
    } else {
        snprintf(buf, n, "%s", name);
        char *p = strstr(buf, " (");
        if (p != NULL) {
            *p = '\0';
        }
    }
    return buf;
}

/* "2026-12-09T14:16:05.301984" (UTC) -> unix seconds */
static bool parse_epoch(const char *s, double *out)
{
    int Y, M, D, h, m;
    double sec;
    if (sscanf(s, "%d-%d-%dT%d:%d:%lf", &Y, &M, &D, &h, &m, &sec) != 6) {
        return false;
    }
    /* days from civil (H. Hinnant) */
    Y -= M <= 2;
    int era = (Y >= 0 ? Y : Y - 399) / 400;
    unsigned yoe = (unsigned)(Y - era * 400);
    unsigned doy = (153 * (M + (M > 2 ? -3 : 9)) + 2) / 5 + D - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = (long)era * 146097 + (long)doe - 719468;
    *out = (double)days * 86400.0 + h * 3600.0 + m * 60.0 + sec;
    return true;
}

static double jnum(const cJSON *o, const char *k)
{
    const cJSON *j = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(j) ? j->valuedouble : NAN;
}

bool sky_omm_init(const void *omm_json, sgp4_sat_t *out, char *name, size_t name_n)
{
    const cJSON *o = omm_json;
    const cJSON *jn = cJSON_GetObjectItem(o, "OBJECT_NAME");
    const cJSON *je = cJSON_GetObjectItem(o, "EPOCH");
    double ep;
    if (!cJSON_IsString(jn) || !cJSON_IsString(je) || !parse_epoch(je->valuestring, &ep)) {
        return false;
    }
    if (!sgp4_init(out, ep, jnum(o, "MEAN_MOTION"), jnum(o, "ECCENTRICITY"),
                   jnum(o, "INCLINATION"), jnum(o, "RA_OF_ASC_NODE"),
                   jnum(o, "ARG_OF_PERICENTER"), jnum(o, "MEAN_ANOMALY"), jnum(o, "BSTAR"))) {
        return false;
    }
    if (name != NULL) {
        strlcpy(name, jn->valuestring, name_n);
    }
    return true;
}

static void load_elements(int64_t now)
{
    char *buf = heap_caps_malloc(SAT_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        s_sat_next_try = now + SAT_RETRY_S;
        return;
    }
    esp_err_t err = http_get_to_buffer_t(
        "https://celestrak.org/NORAD/elements/gp.php?GROUP=visual&FORMAT=json",
        buf, SAT_BUF, NULL, 15000);
    cJSON *root = err == ESP_OK ? cJSON_Parse(buf) : NULL;
    free(buf);
    if (root == NULL || !cJSON_IsArray(root)) {
        ESP_LOGW(TAG, "satellite elements: fetch/parse failed (%s)", esp_err_to_name(err));
        cJSON_Delete(root);
        s_sat_next_try = now + SAT_RETRY_S;
        return;
    }
    int n = 0;
    const cJSON *o;
    lock();
    s_store.magic = 0;   /* a restart mid-rewrite must not trust half a set */
    cJSON_ArrayForEach(o, root) {
        if (n >= SAT_MAX) {
            break;
        }
        sat_t *s = &s_sats[n];
        if (!sky_omm_init(o, &s->el, s->name, sizeof(s->name))) {
            continue;
        }
        s->bright = strncmp(s->name, "ISS", 3) == 0 || strncmp(s->name, "CSS", 3) == 0 ||
                    strcmp(s->name, "HST") == 0;
        n++;
    }
    s_nsat = n;
    s_store.n = n;
    s_store.loaded_at = now;
    s_store.size = sizeof(sat_t);
    s_store.sum = store_sum();
    s_store.magic = SAT_STORE_MAGIC;
    unlock();
    cJSON_Delete(root);
    s_sat_loaded_at = now;
    s_sat_next_try = now + SAT_REFRESH_S;
    ESP_LOGI(TAG, "%d satellites loaded", n);
}

static int cmp_el(const void *a, const void *b)
{
    float d = ((const sky_sat_t *)b)->el - ((const sky_sat_t *)a)->el;
    return d > 0 ? 1 : (d < 0 ? -1 : 0);
}

static void snapshot(double now, double lat, double lon)
{
    double sun[3];
    sgp4_sun_dir(now, sun);
    bool dark = sgp4_sun_elevation(now, lat, lon) < DARK_SUN_EL;
    sky_sat_t vis[SKY_MAX_VIS + 1];
    int nv = 0, total = 0;
    if (dark) {
        for (int i = 0; i < s_nsat; i++) {
            double r[3], el, az;
            if (!sgp4_propagate(&s_sats[i].el, now, r)) {
                continue;
            }
            sgp4_look(r, now, lat, lon, 0.0, &el, &az, NULL);
            if (el < VIS_MIN_EL || !sgp4_sunlit(r, sun)) {
                continue;
            }
            total++;
            sky_sat_t v;
            sky_short_name(s_sats[i].name, v.name, sizeof(v.name));
            v.el = (float)el;
            v.az = (float)az;
            /* keep the highest SKY_MAX_VIS */
            if (nv < SKY_MAX_VIS + 1) {
                vis[nv++] = v;
            } else {
                vis[SKY_MAX_VIS] = v;
            }
            qsort(vis, nv, sizeof(vis[0]), cmp_el);
            if (nv > SKY_MAX_VIS) {
                nv = SKY_MAX_VIS;
            }
        }
    }
    lock();
    s_st.dark = dark;
    s_st.n_vis = total;
    memcpy(s_st.vis, vis, sizeof(sky_sat_t) * (nv < SKY_MAX_VIS ? nv : SKY_MAX_VIS));
    for (int i = nv; i < SKY_MAX_VIS; i++) {
        s_st.vis[i].name[0] = '\0';
    }
    unlock();
}

static void local_hhmm(int64_t t, char *buf, size_t n)
{
    time_t l = (time_t)t + (tz_home_known() ? tz_home_offset() : 0);
    struct tm tm;
    gmtime_r(&l, &tm);
    if (settings_get()->clock_12h) {
        int h = tm.tm_hour % 12;
        snprintf(buf, n, "%d:%02d %s", h == 0 ? 12 : h, tm.tm_min, tm.tm_hour < 12 ? "AM" : "PM");
    } else {
        snprintf(buf, n, "%02d:%02d", tm.tm_hour, tm.tm_min);
    }
}

/* Next visible pass of the bright stations in the coming 20 minutes. */
static void scan_passes(double now, double lat, double lon)
{
    bool found = false;
    char best_name[24] = "";
    double best_start = 0;
    float best_max = 0, best_az_rise = 0, best_az_max = 0;
    for (int i = 0; i < s_nsat; i++) {
        if (!s_sats[i].bright) {
            continue;
        }
        bool in = false;
        double start = 0;
        float mx = 0, az_rise = 0, az_max = 0;
        for (double t = now; t <= now + PASS_WINDOW_S; t += PASS_STEP_S) {
            double r[3], el, az, sun[3];
            if (!sgp4_propagate(&s_sats[i].el, t, r)) {
                break;
            }
            sgp4_look(r, t, lat, lon, 0.0, &el, &az, NULL);
            bool vis = false;
            if (el >= VIS_MIN_EL) {
                sgp4_sun_dir(t, sun);
                vis = sgp4_sunlit(r, sun) && sgp4_sun_elevation(t, lat, lon) < DARK_SUN_EL;
            }
            if (vis) {
                if (!in) {
                    in = true;
                    start = t;
                    az_rise = (float)az;
                }
                if (el > mx) {
                    mx = (float)el;
                    az_max = (float)az;
                }
            } else if (in) {
                break;   /* first visible arc only */
            }
        }
        if (in && mx >= PASS_MIN_EL && (!found || start < best_start)) {
            found = true;
            sky_short_name(s_sats[i].name, best_name, sizeof(best_name));
            best_start = start;
            best_max = mx;
            best_az_rise = az_rise;
            best_az_max = az_max;
        }
    }
    lock();
    s_st.pass_valid = found;
    if (found) {
        strlcpy(s_st.pass_name, best_name, sizeof(s_st.pass_name));
        s_st.pass_start = (int64_t)best_start;
        s_st.pass_max_el = best_max;
        s_st.pass_az_rise = best_az_rise;
        s_st.pass_az_max = best_az_max;
    }
    unlock();

    /* One push per pass, up to 10 minutes ahead (scans run every 5). */
    if (found && best_start - now <= 10 * 60) {
        char key[40];
        snprintf(key, sizeof(key), "%s@%lld", best_name, (long long)(best_start / 600));
        if (strcmp(key, s_pass_sent_key) != 0) {
            strlcpy(s_pass_sent_key, key, sizeof(s_pass_sent_key));
            char hhmm[12], title[64], msg[160];
            local_hhmm((int64_t)best_start, hhmm, sizeof(hhmm));
            int mins = (int)((best_start - now) / 60);
            if (mins > 0) {
                snprintf(title, sizeof(title), "esp32flight: %s pass in %d min", best_name, mins);
            } else {
                snprintf(title, sizeof(title), "esp32flight: %s pass now", best_name);
            }
            snprintf(msg, sizeof(msg), "%s visible from %s: appears in the %s, highest %d\xC2\xB0 in the %s.",
                     best_name, hhmm, compass_en(best_az_rise), (int)best_max,
                     compass_en(best_az_max));
            ESP_LOGI(TAG, "pass push: %s", msg);
            notify_send(title, msg);
            ui_notice(msg);
        }
    }
}

static float geomag_lat(double lat, double lon)
{
    const double d = M_PI / 180.0;
    double s = sin(lat * d) * sin(GM_POLE_LAT * d) +
               cos(lat * d) * cos(GM_POLE_LAT * d) * cos((lon - GM_POLE_LON) * d);
    return (float)(asin(s) / d);
}

/* Kp at which the auroral oval reaches the horizon at this geomagnetic
 * latitude: the usual NOAA table (Kp 5 ~ 56.3, Kp 9 ~ 48.1 degrees). */
static float kp_needed_here(double lat, double lon)
{
    float k = (66.5f - fabsf(geomag_lat(lat, lon))) / 2.05f;
    return k < 0 ? 0 : k;
}

static void fetch_kp(double now, double lat, double lon)
{
    char *buf = heap_caps_malloc(KP_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return;
    }
    esp_err_t err = http_get_to_buffer_t("https://services.swpc.noaa.gov/json/planetary_k_index_1m.json",
                                         buf, KP_BUF, NULL, 10000);
    cJSON *root = err == ESP_OK ? cJSON_Parse(buf) : NULL;
    free(buf);
    int n = cJSON_IsArray(root) ? cJSON_GetArraySize(root) : 0;
    if (n == 0) {
        cJSON_Delete(root);
        ESP_LOGW(TAG, "Kp fetch failed (%s)", esp_err_to_name(err));
        return;
    }
    double kp = jnum(cJSON_GetArrayItem(root, n - 1), "estimated_kp");
    cJSON_Delete(root);
    if (isnan(kp)) {
        return;
    }
    float need = kp_needed_here(lat, lon);
    lock();
    s_st.kp_valid = true;
    s_st.kp = (float)kp;
    s_st.kp_needed = need;
    unlock();

    if (need <= 9.0f && kp >= need && sgp4_sun_elevation(now, lat, lon) < -12.0 &&
        now - s_aurora_sent_at >= AURORA_GAP_S) {
        s_aurora_sent_at = (int64_t)now;
        char msg[160];
        snprintf(msg, sizeof(msg), "Aurora possible: Kp %.1f, your latitude needs about %.0f. Look %s, away from city lights.",
                 kp, (double)need, lat >= 0 ? "north" : "south");
        ESP_LOGI(TAG, "aurora push: %s", msg);
        notify_send("esp32flight: aurora alert", msg);
        ui_notice(msg);
    }
}

void sky_set_wind(float kmh, int dir_deg)
{
    lock();
    s_st.wind_valid = true;
    s_st.wind_kt = (int)lroundf(kmh / 1.852f);
    s_st.wind_dir = dir_deg;
    unlock();
}

void sky_poll(double lat, double lon)
{
    const settings_t *cfg = settings_get();
    time_t tnow = time(NULL);
    if (tnow < 1600000000) {
        return;   /* no wall clock yet */
    }
    int64_t now = (int64_t)tnow;

    if (cfg->sat_enabled) {
        static bool restored;
        if (!restored) {
            restored = true;
            if (s_store.magic == SAT_STORE_MAGIC && s_store.size == sizeof(sat_t) &&
                s_store.n > 0 && s_store.n <= SAT_MAX && store_sum() == s_store.sum &&
                now >= s_store.loaded_at && now - s_store.loaded_at < SAT_REFRESH_S) {
                lock();
                s_nsat = s_store.n;
                unlock();
                s_sat_loaded_at = s_store.loaded_at;
                s_sat_next_try = s_store.loaded_at + SAT_REFRESH_S;
                ESP_LOGI(TAG, "%d satellites kept from before the restart (%d min old)",
                         s_nsat, (int)((now - s_store.loaded_at) / 60));
            }
        }
        if (now >= s_sat_next_try) {
            load_elements(now);
        }
        if (s_nsat > 0) {
            if (now - s_snap_at >= SAT_SNAPSHOT_S) {
                s_snap_at = now;
                int64_t t0 = esp_timer_get_time();
                snapshot((double)now, lat, lon);
                static bool s_timed;
                if (!s_timed && s_st.dark) {
                    s_timed = true;   /* once, for the log: cost on this chip */
                    ESP_LOGI(TAG, "snapshot of %d satellites took %lld ms", s_nsat,
                             (long long)((esp_timer_get_time() - t0) / 1000));
                }
            }
            if (now - s_scan_at >= PASS_SCAN_S) {
                s_scan_at = now;
                scan_passes((double)now, lat, lon);
            }
        }
        lock();
        s_st.sats_on = s_nsat > 0;
        unlock();
    } else if (s_st.sats_on) {
        lock();
        s_st.sats_on = false;
        s_st.n_vis = 0;
        s_st.pass_valid = false;
        unlock();
    }

    if (cfg->aurora_enabled) {
        if (now - s_kp_at >= KP_REFRESH_S) {
            s_kp_at = now;
            fetch_kp((double)now, lat, lon);
        }
    } else if (s_st.kp_valid) {
        lock();
        s_st.kp_valid = false;
        unlock();
    }
}

bool sky_get(sky_state_t *out)
{
    lock();
    *out = s_st;
    unlock();
    return out->wind_valid || out->kp_valid || out->sats_on;
}

bool sky_iss_elements(sgp4_sat_t *out)
{
    bool ok = false;
    lock();
    for (int i = 0; i < s_nsat; i++) {
        if (strncmp(s_sats[i].name, "ISS", 3) == 0) {
            *out = s_sats[i].el;
            ok = true;
            break;
        }
    }
    unlock();
    return ok;
}
