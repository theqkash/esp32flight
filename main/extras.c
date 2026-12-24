#include "extras.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "geo_math.h"
#include "esp_http_client.h"
#include "http_util.h"
#include "settings.h"
#include "sgp4.h"
#include "sky.h"
#include <time.h>
#ifndef APKFLIGHT
#include "esp_attr.h"
#endif
#ifndef EXT_RAM_NOINIT_ATTR
#define EXT_RAM_NOINIT_ATTR
#endif

static const char *TAG = "extras";

#define ISS_PERIOD_US   (30LL * 1000 * 1000)
/* SondeHub asks clients not to poll /sondes (live data belongs on its
 * MQTT feed) and blocks addresses that do it often: every 20 min here,
 * a radiosonde climbs for about two hours */
#define SONDE_PERIOD_US (20LL * 60 * 1000 * 1000)
#define SONDE_RANGE_M   250000
#define EARTH_R_KM      6371.0

static SemaphoreHandle_t s_mux;
static iss_state_t s_iss;
static sonde_t s_sondes[MAX_SONDES];
static int s_sonde_count;
static int64_t s_iss_last = -ISS_PERIOD_US;
static int64_t s_sonde_last = -SONDE_PERIOD_US;
static int64_t s_sonde_hold_until;   /* after a 403/429 */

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

/* Elevation of a satellite at altitude alt_km whose ground track is
 * dist_km away: spherical-earth geometry. */
static float sat_elevation_deg(float dist_km, float alt_km)
{
    double c = dist_km / EARTH_R_KM; /* central angle */
    double e = atan2(cos(c) - EARTH_R_KM / (EARTH_R_KM + alt_km), sin(c));
    return (float)(e * 180.0 / M_PI);
}

/* The ISS is computed on the device from CelesTrak mean elements (SGP4),
 * refreshed twice a day; wheretheiss.at, which went silent in late 2026,
 * is only the fallback while no elements are loaded. */
static sgp4_sat_t s_iss_el;
static bool s_iss_el_ok;

/* The ISS elements survive a soft restart (as the satellite set does):
 * every reboot used to ask CelesTrak again, and CelesTrak blocks an
 * address that asks for the same data more often than every two hours. */
#define ISS_KEEP_MAGIC 0x49535331u   /* "ISS1" */
typedef struct {
    uint32_t   magic;
    uint32_t   size;
    int64_t    loaded_at;
    sgp4_sat_t el;
    uint32_t   sum;
} iss_keep_t;
EXT_RAM_NOINIT_ATTR static iss_keep_t s_iss_keep;

static uint32_t iss_keep_sum(const iss_keep_t *k)
{
    const uint8_t *p = (const uint8_t *)&k->el;
    uint32_t h = 2166136261u ^ (uint32_t)k->loaded_at;
    for (size_t i = 0; i < sizeof(k->el); i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}
static int64_t s_iss_el_next;   /* unix */

static void iss_elements_refresh(int64_t now)
{
    char *buf = malloc(2048);
    if (buf == NULL) {
        return;
    }
    bool ok = false;
    if (http_get_to_buffer_t("https://celestrak.org/NORAD/elements/gp.php?CATNR=25544&FORMAT=json",
                             buf, 2048, NULL, 8000) == ESP_OK) {
        cJSON *root = cJSON_Parse(buf);
        const cJSON *o = cJSON_IsArray(root) ? cJSON_GetArrayItem(root, 0) : NULL;
        sgp4_sat_t el;
        if (o != NULL && sky_omm_init(o, &el, NULL, 0)) {
            s_iss_el = el;
            s_iss_el_ok = true;
            ok = true;
            s_iss_keep.el = el;
            s_iss_keep.loaded_at = now;
            s_iss_keep.size = sizeof(s_iss_keep);
            s_iss_keep.sum = iss_keep_sum(&s_iss_keep);
            s_iss_keep.magic = ISS_KEEP_MAGIC;
        }
        cJSON_Delete(root);
    }
    free(buf);
    s_iss_el_next = now + (ok ? 12 * 3600 : 2 * 3600);
    ESP_LOGI(TAG, "ISS elements %s", ok ? "loaded" : "unavailable, retry in 2 h");
}

static bool iss_from_elements(double home_lat, double home_lon, iss_state_t *st)
{
    time_t now = time(NULL);
    if (now < 1600000000) {
        return false;
    }
    /* the satellite layer already downloads the ISS with the rest of the
     * bright ones: one CelesTrak request instead of two */
    if (settings_get()->sat_enabled) {
        if (sky_iss_elements(&s_iss_el)) {
            s_iss_el_ok = true;
        }
    } else {
        if (!s_iss_el_ok && s_iss_keep.magic == ISS_KEEP_MAGIC &&
            s_iss_keep.size == sizeof(s_iss_keep) &&
            s_iss_keep.sum == iss_keep_sum(&s_iss_keep) &&
            now - s_iss_keep.loaded_at >= 0 && now - s_iss_keep.loaded_at < 12 * 3600) {
            s_iss_el = s_iss_keep.el;
            s_iss_el_ok = true;
            s_iss_el_next = s_iss_keep.loaded_at + 12 * 3600;
            ESP_LOGI(TAG, "ISS elements kept from before the restart");
        }
        if (now >= s_iss_el_next) {
            iss_elements_refresh((int64_t)now);
        }
    }
    double r[3], el, az, lat, lon, alt;
    if (!s_iss_el_ok || !sgp4_propagate(&s_iss_el, (double)now, r)) {
        return false;
    }
    sgp4_look(r, (double)now, home_lat, home_lon, 0.0, &el, &az, NULL);
    sgp4_subpoint(r, (double)now, &lat, &lon, &alt);
    st->valid = true;
    st->lat = lat;
    st->lon = lon;
    st->alt_km = (float)alt;
    st->dist_km = (float)geo_haversine_km(home_lat, home_lon, lat, lon);
    st->az_deg = (float)az;
    st->elev_deg = (float)el;
    return true;
}

static void fetch_iss(double home_lat, double home_lon)
{
    iss_state_t own = { 0 };
    if (iss_from_elements(home_lat, home_lon, &own)) {
        lock();
        s_iss = own;
        unlock();
        return;
    }
    /* the fallback host is often down: after a miss leave it alone for
     * 30 min instead of waiting out its connect timeout every cycle */
    static int64_t fb_off_until;
    int64_t now_us = esp_timer_get_time();
    if (now_us < fb_off_until) {
        return;
    }
    char *buf = malloc(1024);
    if (buf == NULL) {
        return;
    }
    iss_state_t st = { 0 };
    esp_err_t fb = http_get_to_buffer_t("https://api.wheretheiss.at/v1/satellites/25544",
                                        buf, 1024, NULL, 5000);
    if (fb != ESP_OK) {
        fb_off_until = now_us + 30LL * 60 * 1000 * 1000;
    }
    if (fb == ESP_OK) {
        cJSON *root = cJSON_Parse(buf);
        const cJSON *la = cJSON_GetObjectItem(root, "latitude");
        const cJSON *lo = cJSON_GetObjectItem(root, "longitude");
        const cJSON *al = cJSON_GetObjectItem(root, "altitude");
        if (cJSON_IsNumber(la) && cJSON_IsNumber(lo) && cJSON_IsNumber(al)) {
            st.valid = true;
            st.lat = la->valuedouble;
            st.lon = lo->valuedouble;
            st.alt_km = (float)al->valuedouble;
            st.dist_km = (float)geo_haversine_km(home_lat, home_lon, st.lat, st.lon);
            st.az_deg = (float)geo_bearing_deg(home_lat, home_lon, st.lat, st.lon);
            st.elev_deg = sat_elevation_deg(st.dist_km, st.alt_km);
        }
        if (root != NULL) {
            cJSON_Delete(root);
        }
    }
    free(buf);
    lock();
    s_iss = st;
    unlock();
    if (st.valid && st.elev_deg > 0) {
        ESP_LOGI(TAG, "ISS above horizon: elev %.0f az %.0f dist %.0f km",
                 st.elev_deg, st.az_deg, st.dist_km);
    }
}

static void fetch_sondes(double home_lat, double home_lon)
{
    char url[160];
    snprintf(url, sizeof(url),
             "https://api.v2.sondehub.org/sondes?lat=%.4f&lon=%.4f&distance=%d&last=7200",
             home_lat, home_lon, SONDE_RANGE_M);
    char *buf = malloc(24 * 1024);
    if (buf == NULL) {
        return;
    }
    sonde_t found[MAX_SONDES];
    int n = 0;
    esp_err_t err = http_get_to_buffer_t(url, buf, 24 * 1024, NULL, 5000);
    if (err == ESP_ERR_HTTP_BASE + 403 || err == ESP_ERR_HTTP_BASE + 429) {
        /* SondeHub rate-limits (429) and blocks abusive addresses (403):
         * asking on regardless only keeps the block going */
        int64_t hold = err == ESP_ERR_HTTP_BASE + 403 ? 6LL * 3600 : 30LL * 60;
        s_sonde_hold_until = esp_timer_get_time() + hold * 1000 * 1000;
        ESP_LOGW(TAG, "SondeHub refused (HTTP %d): next try in %d min",
                 (int)(err - ESP_ERR_HTTP_BASE), (int)(hold / 60));
    }
    if (err == ESP_OK) {
        cJSON *root = cJSON_Parse(buf);
        for (cJSON *e = root != NULL ? root->child : NULL;
             e != NULL && n < MAX_SONDES; e = e->next) {
            const cJSON *la = cJSON_GetObjectItem(e, "lat");
            const cJSON *lo = cJSON_GetObjectItem(e, "lon");
            const cJSON *al = cJSON_GetObjectItem(e, "alt");
            if (!cJSON_IsNumber(la) || !cJSON_IsNumber(lo) || !cJSON_IsNumber(al)) {
                continue;
            }
            sonde_t *s = &found[n];
            memset(s, 0, sizeof(*s));
            strlcpy(s->serial, e->string != NULL ? e->string : "?", sizeof(s->serial));
            const cJSON *ty = cJSON_GetObjectItem(e, "subtype");
            if (!cJSON_IsString(ty)) {
                ty = cJSON_GetObjectItem(e, "type");
            }
            if (cJSON_IsString(ty)) {
                strlcpy(s->type, ty->valuestring, sizeof(s->type));
            }
            s->lat = la->valuedouble;
            s->lon = lo->valuedouble;
            s->alt_m = (float)al->valuedouble;
            const cJSON *vv = cJSON_GetObjectItem(e, "vel_v");
            s->vel_v = cJSON_IsNumber(vv) ? (float)vv->valuedouble : 0;
            s->dist_km = (float)geo_haversine_km(home_lat, home_lon, s->lat, s->lon);
            n++;
        }
        if (root != NULL) {
            cJSON_Delete(root);
        }
    }
    free(buf);
    lock();
    memcpy(s_sondes, found, sizeof(found));
    s_sonde_count = n;
    unlock();
    if (n > 0) {
        ESP_LOGI(TAG, "%d radiosonde(s) in range, nearest %.0f km", n, found[0].dist_km);
    }
}

void extras_poll(double home_lat, double home_lon)
{
    const settings_t *cfg = settings_get();
    int64_t now = esp_timer_get_time();

    if (cfg->iss_enabled) {
        int64_t period = ISS_PERIOD_US;
        if (s_iss.valid && s_iss.elev_deg < -20.0f) {
            period = 4 * ISS_PERIOD_US;   /* deep below the horizon: relax */
        }
        if (now - s_iss_last >= period) {
            s_iss_last = now;
            fetch_iss(home_lat, home_lon);
        }
    } else if (s_iss.valid) {
        lock();
        s_iss.valid = false;
        unlock();
    }

    if (cfg->sonde_enabled) {
        if (now - s_sonde_last >= SONDE_PERIOD_US && now >= s_sonde_hold_until) {
            s_sonde_last = now;
            fetch_sondes(home_lat, home_lon);
        }
    } else if (s_sonde_count > 0) {
        lock();
        s_sonde_count = 0;
        unlock();
    }
}

bool extras_get_iss(iss_state_t *out)
{
    lock();
    *out = s_iss;
    unlock();
    return out->valid;
}

int extras_get_sondes(sonde_t *out, int max)
{
    lock();
    int n = s_sonde_count < max ? s_sonde_count : max;
    memcpy(out, s_sondes, n * sizeof(sonde_t));
    unlock();
    return n;
}
