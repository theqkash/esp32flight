#include "airports.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "http_util.h"

static const char *TAG = "airports";

/* Thread-safe RAM cache for online airport lookups (used when airports.tsv
 * is absent on an OTA-only device or lacks a station). */
#define APT_ONLINE_CACHE_N 32
#define APT_ONLINE_MISS_N  32
static airport_t    s_ocache[APT_ONLINE_CACHE_N];
static int          s_ocache_n;
static char         s_omiss[APT_ONLINE_MISS_N][5];
static int          s_omiss_n;
static portMUX_TYPE s_ocache_mux = portMUX_INITIALIZER_UNLOCKED;

/* Compact index in PSRAM; full records stay on flash and are read on
 * demand. The old approach kept the whole 550 KB TSV resident, which the
 * 7B cannot afford next to its LVGL framebuffers - and a float index
 * also makes the nearest-airport scan cheaper than text parsing did.
 * TSV: ICAO \t IATA \t CITY \t CC \t LAT \t LON \t NAME */
typedef struct {
    char     icao[4];   /* not NUL-terminated; padded with '\0' */
    char     iata[3];
    float    lat, lon;
    uint32_t off;       /* line start in airports.tsv */
} apt_idx_t;

static apt_idx_t *s_idx;
static int s_count;

void airports_init(void)
{
    FILE *f = fopen("/assets/airports.tsv", "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "airports.tsv missing; falling back to online lookups");
        return;
    }
    int cap = 9500;
    s_idx = heap_caps_malloc((size_t)cap * sizeof(apt_idx_t), MALLOC_CAP_SPIRAM);
    if (s_idx == NULL) {
        fclose(f);
        return;
    }
    char line[256];
    uint32_t off = 0;
    while (fgets(line, sizeof(line), f) != NULL && s_count < cap) {
        size_t ll = strlen(line);
        /* ICAO \t IATA \t CITY \t CC \t LAT \t LON \t NAME */
        const char *fields[7] = { line };
        int n = 1;
        for (char *c = line; *c != '\0' && n < 7; c++) {
            if (*c == '\t') {
                fields[n++] = c + 1;
            }
        }
        if (n == 7) {
            apt_idx_t *e = &s_idx[s_count];
            memset(e, 0, sizeof(*e));
            for (int i = 0; i < 4 && fields[0][i] != '\t'; i++) {
                e->icao[i] = fields[0][i];
            }
            for (int i = 0; i < 3 && fields[1][i] != '\t'; i++) {
                e->iata[i] = fields[1][i];
            }
            e->lat = (float)atof(fields[4]);
            e->lon = (float)atof(fields[5]);
            e->off = off;
            s_count++;
        }
        off += (uint32_t)ll;
    }
    fclose(f);
    ESP_LOGI(TAG, "%d airports indexed (%u KB; records stay on flash)",
             s_count, (unsigned)(s_count * sizeof(apt_idx_t) / 1024));
}

bool airports_nearest(double lat, double lon, char icao_out[5])
{
    if (s_idx == NULL) {
        return false;
    }
    double best = 1e18;
    int bi = -1;
    for (int i = 0; i < s_count; i++) {
        double dy = ((double)s_idx[i].lat - lat) * 110.57;
        double dx = ((double)s_idx[i].lon - lon) * 111.32 * 0.64; /* rough, fine for ranking */
        double d2 = dx * dx + dy * dy;
        if (d2 < best) {
            best = d2;
            bi = i;
        }
    }
    if (bi < 0) {
        return false;
    }
    memcpy(icao_out, s_idx[bi].icao, 4);
    icao_out[4] = '\0';
    return true;
}

/* Replace Unicode punctuation absent from font_pl_* (en/em dashes, curly
 * quotes, NBSP) with ASCII equivalents so names never render missing boxes. */
static void sanitize_font_text(char *s)
{
    if (s == NULL) {
        return;
    }
    unsigned char *r = (unsigned char *)s;
    unsigned char *w = (unsigned char *)s;
    while (*r != '\0') {
        if (r[0] == 0xE2 && r[1] == 0x80) {
            if (r[2] >= 0x90 && r[2] <= 0x95) {
                *w++ = '-';     /* hyphen / en-dash / em-dash */
                r += 3;
                continue;
            }
            if (r[2] == 0x98 || r[2] == 0x99) {
                *w++ = '\'';    /* curly single quotes */
                r += 3;
                continue;
            }
            if (r[2] == 0x9C || r[2] == 0x9D) {
                *w++ = '"';     /* curly double quotes */
                r += 3;
                continue;
            }
        } else if (r[0] == 0xC2 && r[1] == 0xA0) {
            *w++ = ' ';         /* NBSP */
            r += 2;
            continue;
        }
        *w++ = *r++;
    }
    *w = '\0';
}

/* Read one line off flash and fill the airport record. */
static bool load_record(const apt_idx_t *e, airport_t *ap)
{
    FILE *f = fopen("/assets/airports.tsv", "rb");
    if (f == NULL) {
        return false;
    }
    char line[256] = "";
    bool got = fseek(f, (long)e->off, SEEK_SET) == 0 &&
               fgets(line, sizeof(line), f) != NULL;
    fclose(f);
    if (!got) {
        return false;
    }

    const char *fields[7] = { line };
    int n = 1;
    for (const char *c = line; *c != '\0' && *c != '\n' && n < 7; c++) {
        if (*c == '\t') {
            fields[n++] = c + 1;
        }
    }
    if (n < 7) {
        return false;
    }
    size_t name_len = 0;
    {
        const char *e2 = fields[6];
        while (*e2 != '\0' && *e2 != '\n' && *e2 != '\r') {
            e2++;
        }
        name_len = (size_t)(e2 - fields[6]);
    }
    memset(ap, 0, sizeof(*ap));
    snprintf(ap->icao, sizeof(ap->icao), "%.4s", e->icao);
    size_t len;
    len = (size_t)(fields[2] - fields[1] - 1);
    snprintf(ap->iata, sizeof(ap->iata), "%.*s", (int)len, fields[1]);
    len = (size_t)(fields[3] - fields[2] - 1);
    snprintf(ap->city, sizeof(ap->city), "%.*s", (int)len, fields[2]);
    len = (size_t)(fields[4] - fields[3] - 1);
    snprintf(ap->country, sizeof(ap->country), "%.*s", (int)len, fields[3]);
    ap->lat = atof(fields[4]);
    ap->lon = atof(fields[5]);
    snprintf(ap->name, sizeof(ap->name), "%.*s", (int)name_len, fields[6]);
    sanitize_font_text(ap->name);
    sanitize_font_text(ap->city);
    return true;
}

static bool ocache_lookup(const char *icao, airport_t *ap)
{
    bool hit = false;
    portENTER_CRITICAL(&s_ocache_mux);
    for (int i = 0; i < s_ocache_n; i++) {
        if (strcasecmp(s_ocache[i].icao, icao) == 0) {
            if (ap != NULL) {
                *ap = s_ocache[i];
            }
            hit = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_ocache_mux);
    return hit;
}

static bool omiss_has(const char *icao)
{
    bool hit = false;
    portENTER_CRITICAL(&s_ocache_mux);
    for (int i = 0; i < s_omiss_n; i++) {
        if (strcasecmp(s_omiss[i], icao) == 0) {
            hit = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_ocache_mux);
    return hit;
}

static void omiss_add(const char *icao)
{
    portENTER_CRITICAL(&s_ocache_mux);
    bool dup = false;
    for (int i = 0; i < s_omiss_n; i++) {
        if (strcasecmp(s_omiss[i], icao) == 0) {
            dup = true;
            break;
        }
    }
    if (!dup && s_omiss_n < APT_ONLINE_MISS_N) {
        strlcpy(s_omiss[s_omiss_n++], icao, sizeof(s_omiss[0]));
    }
    portEXIT_CRITICAL(&s_ocache_mux);
}

static void ocache_store(const airport_t *ap)
{
    airport_t clean = *ap;
    sanitize_font_text(clean.name);
    sanitize_font_text(clean.city);
    portENTER_CRITICAL(&s_ocache_mux);
    int slot = -1;
    for (int i = 0; i < s_ocache_n; i++) {
        if (strcasecmp(s_ocache[i].icao, clean.icao) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (s_ocache_n < APT_ONLINE_CACHE_N) {
            slot = s_ocache_n++;
        } else {
            slot = APT_ONLINE_CACHE_N - 1;
            memmove(&s_ocache[0], &s_ocache[1],
                    (APT_ONLINE_CACHE_N - 1) * sizeof(airport_t));
        }
    }
    s_ocache[slot] = clean;
    portEXIT_CRITICAL(&s_ocache_mux);
}

bool airports_lookup(const char *icao, airport_t *ap)
{
    if (icao == NULL || strlen(icao) != 4) {
        return false;
    }
    if (s_idx != NULL) {
        for (int i = 0; i < s_count; i++) {
            if (memcmp(s_idx[i].icao, icao, 4) == 0) {
                return load_record(&s_idx[i], ap);
            }
        }
    }
    return ocache_lookup(icao, ap);
}

bool airports_lookup_any(const char *code, airport_t *ap)
{
    if (code == NULL) {
        return false;
    }
    size_t cl = strlen(code);
    if (cl == 4) {
        return airports_lookup(code, ap);
    }
    if (cl != 3) {
        return false;
    }
    if (s_idx != NULL) {
        for (int i = 0; i < s_count; i++) {
            if (strncasecmp(s_idx[i].iata, code, 3) == 0) {
                return load_record(&s_idx[i], ap);
            }
        }
    }
    bool hit = false;
    portENTER_CRITICAL(&s_ocache_mux);
    for (int i = 0; i < s_ocache_n; i++) {
        if (strncasecmp(s_ocache[i].iata, code, 3) == 0) {
            if (ap != NULL) {
                *ap = s_ocache[i];
            }
            hit = true;
            break;
        }
    }
    portEXIT_CRITICAL(&s_ocache_mux);
    return hit;
}

void airports_cache_put(const airport_t *ap)
{
    if (ap == NULL || strlen(ap->icao) != 4) {
        return;
    }
    ocache_store(ap);
}

/* Derive a clean city name from an airport name when no separate city field
 * was provided (e.g. "Zurich International Airport" -> "Zurich"). */
static void derive_city_from_name(const char *name, char *city, size_t n)
{
    if (name == NULL || name[0] == '\0' || city[0] != '\0') {
        return;
    }
    strlcpy(city, name, n);
    static const char *k_suf[] = {
        " International Airport",
        " Intl Airport",
        " Regional Airport",
        " Municipal Airport",
        " Metropolitan Airport",
        " Airport",
        " Intl",
        " Aerodrome",
        " Airfield",
        " Airpark",
        " Field",
    };
    for (size_t i = 0; i < sizeof(k_suf) / sizeof(k_suf[0]); i++) {
        size_t sl = strlen(k_suf[i]);
        size_t cl = strlen(city);
        if (cl > sl && strcasecmp(city + cl - sl, k_suf[i]) == 0) {
            city[cl - sl] = '\0';
            break;
        }
    }
    /* Trim trailing slash/separator qualifier like "Zurich/Kloten" -> "Zurich" */
    char *slash = strchr(city, '/');
    if (slash != NULL && slash > city + 2) {
        *slash = '\0';
    }
}

static bool parse_awc_airport_obj(const cJSON *ja, airport_t *res)
{
    if (!cJSON_IsObject(ja)) {
        return false;
    }
    const cJSON *f;
    const char *id = NULL;
    if ((f = cJSON_GetObjectItem(ja, "icaoId")) && cJSON_IsString(f) && strlen(f->valuestring) == 4) {
        id = f->valuestring;
    } else if ((f = cJSON_GetObjectItem(ja, "id")) && cJSON_IsString(f) && strlen(f->valuestring) == 4) {
        id = f->valuestring;
    }
    if (id == NULL) {
        return false;
    }
    memset(res, 0, sizeof(*res));
    strlcpy(res->icao, id, sizeof(res->icao));
    if ((f = cJSON_GetObjectItem(ja, "iataId")) && cJSON_IsString(f) && f->valuestring[0]) {
        strlcpy(res->iata, f->valuestring, sizeof(res->iata));
    }
    if ((f = cJSON_GetObjectItem(ja, "name")) && cJSON_IsString(f) && f->valuestring[0]) {
        strlcpy(res->name, f->valuestring, sizeof(res->name));
    }
    if ((f = cJSON_GetObjectItem(ja, "country")) && cJSON_IsString(f) && f->valuestring[0]) {
        strlcpy(res->country, f->valuestring, sizeof(res->country));
    }
    if ((f = cJSON_GetObjectItem(ja, "lat")) && cJSON_IsNumber(f)) {
        res->lat = f->valuedouble;
    }
    if ((f = cJSON_GetObjectItem(ja, "lon")) && cJSON_IsNumber(f)) {
        res->lon = f->valuedouble;
    }
    derive_city_from_name(res->name, res->city, sizeof(res->city));
    return res->iata[0] != '\0' || res->name[0] != '\0';
}

int airports_fetch_batch(const char (*icaos)[5], int n)
{
    if (icaos == NULL || n <= 0) {
        return 0;
    }
    char ids[128] = "";
    size_t io = 0;
    int queued = 0;
    for (int i = 0; i < n && queued < 16; i++) {
        if (strlen(icaos[i]) != 4) {
            continue;
        }
        airport_t tmp;
        if (airports_lookup(icaos[i], &tmp) && tmp.iata[0]) {
            continue;
        }
        if (omiss_has(icaos[i])) {
            continue;
        }
        if (io + 6 >= sizeof(ids)) {
            break;
        }
        io += (size_t)snprintf(ids + io, sizeof(ids) - io, "%s%.4s",
                               queued > 0 ? "," : "", icaos[i]);
        queued++;
    }
    if (queued == 0) {
        return 0;
    }
    char *buf = heap_caps_malloc(16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        return 0;
    }
    char url[192];
    snprintf(url, sizeof(url),
             "https://aviationweather.gov/api/data/airport?ids=%s&format=json", ids);
    int resolved = 0;
    if (http_get_to_buffer_t(url, buf, 16384, NULL, 6000) == ESP_OK) {
        cJSON *root = cJSON_Parse(buf);
        if (cJSON_IsArray(root)) {
            int sz = cJSON_GetArraySize(root);
            for (int i = 0; i < sz; i++) {
                airport_t res;
                if (parse_awc_airport_obj(cJSON_GetArrayItem(root, i), &res)) {
                    /* Preserve any richer existing cached fields (e.g. full name/city) */
                    airport_t prev;
                    if (ocache_lookup(res.icao, &prev)) {
                        if (prev.name[0] && strlen(prev.name) > strlen(res.name)) {
                            strlcpy(res.name, prev.name, sizeof(res.name));
                        }
                        if (prev.city[0]) {
                            strlcpy(res.city, prev.city, sizeof(res.city));
                        }
                        if (!res.iata[0] && prev.iata[0]) {
                            strlcpy(res.iata, prev.iata, sizeof(res.iata));
                        }
                    }
                    ocache_store(&res);
                    resolved++;
                }
            }
        }
        cJSON_Delete(root);
    }
    free(buf);
    if (resolved > 0) {
        ESP_LOGI(TAG, "batch lookup (%s): %d/%d resolved", ids, resolved, queued);
    }
    return resolved;
}

bool airports_fetch_online(const char *icao, airport_t *ap)
{
    if (icao == NULL || strlen(icao) != 4) {
        return false;
    }
    airport_t res;
    memset(&res, 0, sizeof(res));
    bool had_local = airports_lookup(icao, &res);
    if (had_local && res.iata[0] && res.name[0] && res.city[0] && res.country[0]) {
        if (ap != NULL) {
            *ap = res;
        }
        return true;
    }
    if (!had_local && omiss_has(icao)) {
        return false;
    }
    strlcpy(res.icao, icao, sizeof(res.icao));

    char *buf = heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        if (had_local && ap != NULL) {
            *ap = res;
        }
        return had_local;
    }
    bool ok = had_local;
    bool awc_answered = false, hexdb_answered = false;

    /* 1. aviationweather.gov (same host as METAR; gives IATA, name, country) */
    if (!res.iata[0] || !res.country[0] || !res.name[0]) {
        char url[128];
        snprintf(url, sizeof(url),
                 "https://aviationweather.gov/api/data/airport?ids=%s&format=json", icao);
        esp_err_t err = http_get_to_buffer_t(url, buf, 4096, NULL, 5000);
        if (err == ESP_OK) {
            awc_answered = true;
            cJSON *root = cJSON_Parse(buf);
            const cJSON *ja = cJSON_IsArray(root) ? cJSON_GetArrayItem(root, 0) : root;
            airport_t awc;
            if (parse_awc_airport_obj(ja, &awc)) {
                if (!res.iata[0] && awc.iata[0]) strlcpy(res.iata, awc.iata, sizeof(res.iata));
                if (!res.name[0] && awc.name[0]) strlcpy(res.name, awc.name, sizeof(res.name));
                if (!res.city[0] && awc.city[0]) strlcpy(res.city, awc.city, sizeof(res.city));
                if (!res.country[0] && awc.country[0]) strlcpy(res.country, awc.country, sizeof(res.country));
                if (res.lat == 0 && awc.lat != 0) {
                    res.lat = awc.lat;
                    res.lon = awc.lon;
                }
                ok = true;
            }
            cJSON_Delete(root);
        } else if (err >= ESP_ERR_HTTP_BASE + 400 && err < ESP_ERR_HTTP_BASE + 500) {
            awc_answered = true;
        }
    }

    /* 2. hexdb.io for richer official airport name (e.g. "Zurich Airport") and
     * region/city when still missing or abbreviated. */
    bool need_rich = !res.name[0] || !res.iata[0] || !res.country[0] ||
                     (strstr(res.name, "Airport") == NULL &&
                      strstr(res.name, "Intl") == NULL &&
                      strstr(res.name, "Aerodrome") == NULL);
    if (need_rich) {
        char url[96];
        snprintf(url, sizeof(url), "https://hexdb.io/api/v1/airport/icao/%s", icao);
        esp_err_t err = http_get_to_buffer_t(url, buf, 4096, NULL, 5000);
        if (err == ESP_OK) {
            hexdb_answered = true;
            cJSON *root = cJSON_Parse(buf);
            if (cJSON_IsObject(root)) {
                const cJSON *f;
                if ((f = cJSON_GetObjectItem(root, "iata")) && cJSON_IsString(f) &&
                    f->valuestring[0] && !res.iata[0]) {
                    strlcpy(res.iata, f->valuestring, sizeof(res.iata));
                }
                if ((f = cJSON_GetObjectItem(root, "airport")) && cJSON_IsString(f) &&
                    f->valuestring[0] && strlen(f->valuestring) > strlen(res.name)) {
                    strlcpy(res.name, f->valuestring, sizeof(res.name));
                }
                if ((f = cJSON_GetObjectItem(root, "region_name")) && cJSON_IsString(f) &&
                    f->valuestring[0] && !res.city[0]) {
                    strlcpy(res.city, f->valuestring, sizeof(res.city));
                }
                if ((f = cJSON_GetObjectItem(root, "country_code")) && cJSON_IsString(f) &&
                    f->valuestring[0] && !res.country[0]) {
                    strlcpy(res.country, f->valuestring, sizeof(res.country));
                }
                if ((f = cJSON_GetObjectItem(root, "latitude")) && cJSON_IsNumber(f) && res.lat == 0) {
                    res.lat = f->valuedouble;
                }
                if ((f = cJSON_GetObjectItem(root, "longitude")) && cJSON_IsNumber(f) && res.lon == 0) {
                    res.lon = f->valuedouble;
                }
                if (res.name[0] || res.iata[0]) {
                    ok = true;
                }
            }
            cJSON_Delete(root);
        } else if (err >= ESP_ERR_HTTP_BASE + 400 && err < ESP_ERR_HTTP_BASE + 500) {
            hexdb_answered = true;
        }
    }
    free(buf);

    derive_city_from_name(res.name, res.city, sizeof(res.city));
    sanitize_font_text(res.name);
    sanitize_font_text(res.city);

    if (ok) {
        ocache_store(&res);
        if (ap != NULL) {
            *ap = res;
        }
        ESP_LOGI(TAG, "online lookup %s -> %s '%s' (%s, %s)",
                 res.icao, res.iata, res.name, res.city, res.country);
        return true;
    }
    if (awc_answered && hexdb_answered) {
        omiss_add(icao);
    }
    return false;
}

const char *airports_country_name(const char *iso)
{
    if (iso == NULL || iso[0] == '\0') {
        return "";
    }
    static const struct {
        const char *cc;
        const char *name;
    } k_cc[] = {
        { "AD", "Andorra" },       { "AE", "UAE" },            { "AF", "Afghanistan" },
        { "AG", "Antigua" },       { "AL", "Albania" },        { "AM", "Armenia" },
        { "AO", "Angola" },        { "AR", "Argentina" },      { "AT", "Austria" },
        { "AU", "Australia" },     { "AW", "Aruba" },          { "AZ", "Azerbaijan" },
        { "BA", "Bosnia" },        { "BB", "Barbados" },       { "BD", "Bangladesh" },
        { "BE", "Belgium" },       { "BG", "Bulgaria" },       { "BH", "Bahrain" },
        { "BM", "Bermuda" },       { "BN", "Brunei" },         { "BO", "Bolivia" },
        { "BR", "Brazil" },        { "BS", "Bahamas" },        { "BY", "Belarus" },
        { "BZ", "Belize" },        { "CA", "Canada" },         { "CD", "DR Congo" },
        { "CH", "Switzerland" },   { "CI", "Ivory Coast" },    { "CL", "Chile" },
        { "CM", "Cameroon" },      { "CN", "China" },          { "CO", "Colombia" },
        { "CR", "Costa Rica" },    { "CU", "Cuba" },           { "CV", "Cape Verde" },
        { "CW", "Curacao" },       { "CY", "Cyprus" },         { "CZ", "Czechia" },
        { "DE", "Germany" },       { "DK", "Denmark" },        { "DO", "Dominican Rep." },
        { "DZ", "Algeria" },       { "EC", "Ecuador" },        { "EE", "Estonia" },
        { "EG", "Egypt" },         { "ES", "Spain" },          { "ET", "Ethiopia" },
        { "FI", "Finland" },       { "FJ", "Fiji" },           { "FO", "Faroe Islands" },
        { "FR", "France" },        { "GA", "Gabon" },          { "GB", "United Kingdom" },
        { "GE", "Georgia" },       { "GH", "Ghana" },          { "GI", "Gibraltar" },
        { "GL", "Greenland" },     { "GM", "Gambia" },         { "GP", "Guadeloupe" },
        { "GR", "Greece" },        { "GT", "Guatemala" },      { "GY", "Guyana" },
        { "HK", "Hong Kong" },     { "HN", "Honduras" },       { "HR", "Croatia" },
        { "HT", "Haiti" },         { "HU", "Hungary" },        { "ID", "Indonesia" },
        { "IE", "Ireland" },       { "IL", "Israel" },         { "IM", "Isle of Man" },
        { "IN", "India" },         { "IQ", "Iraq" },           { "IR", "Iran" },
        { "IS", "Iceland" },       { "IT", "Italy" },          { "JE", "Jersey" },
        { "JM", "Jamaica" },       { "JO", "Jordan" },         { "JP", "Japan" },
        { "KE", "Kenya" },         { "KG", "Kyrgyzstan" },     { "KH", "Cambodia" },
        { "KR", "South Korea" },   { "KW", "Kuwait" },         { "KY", "Cayman Islands" },
        { "KZ", "Kazakhstan" },    { "LA", "Laos" },           { "LB", "Lebanon" },
        { "LC", "Saint Lucia" },   { "LI", "Liechtenstein" },  { "LK", "Sri Lanka" },
        { "LT", "Lithuania" },     { "LU", "Luxembourg" },     { "LV", "Latvia" },
        { "LY", "Libya" },         { "MA", "Morocco" },        { "MC", "Monaco" },
        { "MD", "Moldova" },       { "ME", "Montenegro" },     { "MG", "Madagascar" },
        { "MK", "North Macedonia" },{ "ML", "Mali" },          { "MM", "Myanmar" },
        { "MN", "Mongolia" },      { "MO", "Macau" },          { "MQ", "Martinique" },
        { "MT", "Malta" },         { "MU", "Mauritius" },      { "MV", "Maldives" },
        { "MX", "Mexico" },        { "MY", "Malaysia" },       { "MZ", "Mozambique" },
        { "NA", "Namibia" },       { "NC", "New Caledonia" },  { "NG", "Nigeria" },
        { "NI", "Nicaragua" },     { "NL", "Netherlands" },    { "NO", "Norway" },
        { "NP", "Nepal" },         { "NZ", "New Zealand" },    { "OM", "Oman" },
        { "PA", "Panama" },        { "PE", "Peru" },           { "PF", "French Polynesia" },
        { "PG", "Papua New Guinea"},{ "PH", "Philippines" },   { "PK", "Pakistan" },
        { "PL", "Poland" },        { "PR", "Puerto Rico" },    { "PS", "Palestine" },
        { "PT", "Portugal" },      { "PY", "Paraguay" },       { "QA", "Qatar" },
        { "RE", "Reunion" },       { "RO", "Romania" },        { "RS", "Serbia" },
        { "RU", "Russia" },        { "RW", "Rwanda" },         { "SA", "Saudi Arabia" },
        { "SC", "Seychelles" },    { "SD", "Sudan" },          { "SE", "Sweden" },
        { "SG", "Singapore" },     { "SI", "Slovenia" },       { "SK", "Slovakia" },
        { "SN", "Senegal" },       { "SV", "El Salvador" },    { "SX", "Sint Maarten" },
        { "SY", "Syria" },         { "TC", "Turks & Caicos" }, { "TH", "Thailand" },
        { "TJ", "Tajikistan" },    { "TM", "Turkmenistan" },   { "TN", "Tunisia" },
        { "TR", "Turkey" },        { "TT", "Trinidad" },       { "TW", "Taiwan" },
        { "TZ", "Tanzania" },      { "UA", "Ukraine" },        { "UG", "Uganda" },
        { "US", "United States" }, { "UY", "Uruguay" },        { "UZ", "Uzbekistan" },
        { "VE", "Venezuela" },     { "VN", "Vietnam" },        { "XK", "Kosovo" },
        { "YE", "Yemen" },         { "ZA", "South Africa" },   { "ZM", "Zambia" },
        { "ZW", "Zimbabwe" },
    };
    for (size_t i = 0; i < sizeof(k_cc) / sizeof(k_cc[0]); i++) {
        if (strcasecmp(k_cc[i].cc, iso) == 0) {
            return k_cc[i].name;
        }
    }
    return iso;
}
