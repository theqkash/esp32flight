#include "airspace.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "geo_math.h"
#include "http_util.h"
#include "settings.h"

static const char *TAG = "airspace";

#define RETRY_US       (30LL * 60 * 1000 * 1000)
/* openAIP vector tiles carry every airspace near a place, already
 * simplified for the zoom level. The country query of the REST API could
 * not cover big countries (the US alone is 6000+ zones, several MB per
 * page of 40) and the API refuses spatial filters. Only the "airspaces"
 * layer is kept; the download stops as soon as it has arrived. */
#define TILE_URL       "https://api.tiles.openaip.net/api/data/openaip/%d/%d/%d.pbf"
#define MAX_TILES      16
#if CONFIG_IDF_TARGET_ESP32P4 || defined(APKFLIGHT)
#define LAYER_BUF      (256 * 1024)
#else
#define LAYER_BUF      (128 * 1024)   /* S3: the 7B's PSRAM is tight (#35) */
#endif
#define RING_CAP       2048           /* vertices of one ring before thinning */
#define MAX_VALUES     4096

static airspace_t *s_asp;     /* PSRAM, MAX_AIRSPACES entries */
static int s_count;
static double s_try_lat = 999, s_try_lon = 999;
static int64_t s_last_try = -RETRY_US;
static char s_try_key[64];
static bool s_ok;             /* last fetch for s_try location and key succeeded */

/* ---------- which airspaces, and their labels ---------- */

typedef struct {
    const char *name;   /* tile "type" attribute */
    int         code;   /* openAIP numeric type, picks the colour */
    const char *tag;
} asp_kind_t;

static const asp_kind_t KINDS[] = {
    { "restricted", 1,  "R" },
    { "danger",     2,  "D" },
    { "warning",    2,  "W" },
    { "prohibited", 3,  "P" },
    { "ctr",        4,  "CTR" },
    { "tma",        7,  "TMA" },
    { "tra",        8,  "TRA" },
    { "tsa",        8,  "TSA" },
    { "atz",        13, "ATZ" },
    { "matz",       14, "MATZ" },
    { "cta",        26, "CTA" },
    { "mctr",       36, "MCTR" },
};

typedef struct { const uint8_t *p, *e; } pb_t;

static bool pb_eq(pb_t s, const char *lit)
{
    size_t n = strlen(lit);
    return (size_t)(s.e - s.p) == n && memcmp(s.p, lit, n) == 0;
}

/* Returns the kind or NULL when the airspace is not drawn. US class E
 * control areas (transition areas around every field) would bury the
 * map, so controlled areas need class A-D. */
static const asp_kind_t *kind_of(pb_t type, pb_t cls)
{
    for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); i++) {
        if (!pb_eq(type, KINDS[i].name)) {
            continue;
        }
        if (KINDS[i].code == 26 && !(pb_eq(cls, "a") || pb_eq(cls, "b") ||
                                     pb_eq(cls, "c") || pb_eq(cls, "d"))) {
            return NULL;
        }
        return &KINDS[i];
    }
    return NULL;
}

/* ---------- protobuf reading ---------- */

static bool pb_varint(pb_t *r, uint64_t *v)
{
    uint64_t x = 0;
    for (int s = 0; r->p < r->e && s < 64; s += 7) {
        uint8_t c = *r->p++;
        x |= (uint64_t)(c & 0x7f) << s;
        if (!(c & 0x80)) {
            *v = x;
            return true;
        }
    }
    return false;
}

/* next field; wire type 2 hands its bytes over in sub */
static bool pb_field(pb_t *r, uint32_t *field, uint64_t *v, pb_t *sub)
{
    uint64_t k;
    if (!pb_varint(r, &k)) {
        return false;
    }
    *field = (uint32_t)(k >> 3);
    switch (k & 7) {
    case 0:
        return pb_varint(r, v);
    case 1:
        if (r->e - r->p < 8) return false;
        r->p += 8;
        return true;
    case 5:
        if (r->e - r->p < 4) return false;
        r->p += 4;
        return true;
    case 2: {
        uint64_t l;
        if (!pb_varint(r, &l) || l > (uint64_t)(r->e - r->p)) {
            return false;
        }
        sub->p = r->p;
        sub->e = r->p + l;
        r->p += l;
        *v = l;
        return true;
    }
    default:
        return false;
    }
}

/* ---------- streaming: keep only the "airspaces" layer ---------- */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    int      st;          /* 0 tag, 1 length, 2 layer body, 3 skip */
    uint64_t acc;
    int      shift;
    uint32_t field;
    size_t   remain;      /* bytes left in the current top-level field */
    size_t   len;         /* its full length */
    size_t   got;         /* bytes of it held in buf */
    int      verdict;     /* -1 unknown, 0 other layer, 1 airspaces */
    bool     done;        /* airspaces layer complete in buf */
    bool     too_big;
} grab_t;

/* Look for the layer name (field 1) in what we hold so far. */
static int layer_verdict(const grab_t *g)
{
    pb_t r = { g->buf, g->buf + g->got };
    uint32_t f;
    uint64_t v;
    pb_t sub;
    while (r.p < r.e) {
        if (!pb_field(&r, &f, &v, &sub)) {
            return -1;   /* field not complete yet */
        }
        if (f == 1) {
            return pb_eq(sub, "airspaces") ? 1 : 0;
        }
    }
    return -1;
}

static bool grab_cb(const char *data, size_t n, void *ctx)
{
    grab_t *g = ctx;
    const uint8_t *p = (const uint8_t *)data;
    const uint8_t *e = p + n;
    while (p < e) {
        if (g->st == 0 || g->st == 1) {
            uint8_t c = *p++;
            g->acc |= (uint64_t)(c & 0x7f) << g->shift;
            g->shift += 7;
            if (c & 0x80) {
                if (g->shift > 63) return false;
                continue;
            }
            uint64_t val = g->acc;
            g->acc = 0;
            g->shift = 0;
            if (g->st == 0) {
                g->field = (uint32_t)(val >> 3);
                if ((val & 7) != 2) {
                    return false;    /* MVT top level is all layers */
                }
                g->st = 1;
            } else {
                g->remain = g->len = (size_t)val;
                g->got = 0;
                g->verdict = -1;
                g->st = (g->field == 3) ? 2 : 3;
                if (g->remain == 0) {
                    g->st = 0;
                }
            }
            continue;
        }
        size_t take = (size_t)(e - p);
        if (take > g->remain) {
            take = g->remain;
        }
        if (g->st == 2) {
            size_t room = g->cap - g->got;
            size_t keep = take < room ? take : room;
            memcpy(g->buf + g->got, p, keep);
            g->got += keep;
            if (g->verdict < 0) {
                g->verdict = layer_verdict(g);
                if (g->verdict == 1 && g->len > g->cap) {
                    g->too_big = true;
                    return false;
                }
                if (g->verdict == 0) {
                    g->st = 3;
                }
            }
        }
        p += take;
        g->remain -= take;
        if (g->remain == 0) {
            if (g->st == 2) {
                if (g->verdict < 0 && g->got == g->len) {
                    g->verdict = layer_verdict(g);
                }
                if (g->verdict == 1) {
                    g->done = true;
                    return false;    /* nothing after it is needed */
                }
            }
            g->st = 0;
        }
    }
    return true;
}

/* ---------- geometry: tile space -> clipped pieces -> candidates ---------- */

typedef struct {
    airspace_t asp;
    float      dist_km;
} asp_cand_t;

typedef struct {
    /* tile */
    int    z, tx, ty;
    float  ext;
    /* home and reach */
    double home_lat, home_lon, max_km;
    /* current feature */
    const asp_kind_t *kind;
    char   tag[8];
    uint32_t id;
    char   name[40];
    /* scratch */
    int32_t *rx, *ry;     /* ring, RING_CAP */
    int      rn, rstride, rskip;
    float   *px, *py;     /* piece being built, RING_CAP */
    int      pn;
    asp_cand_t *cands;
    int     *cand_n;
} geo_t;

static void tile_to_ll(const geo_t *g, float x, float y, float *lat, float *lon)
{
    double n = (double)(1 << g->z);
    double fx = (g->tx + x / g->ext) / n;
    double fy = (g->ty + y / g->ext) / n;
    *lon = (float)(fx * 360.0 - 180.0);
    *lat = (float)(atan(sinh(M_PI * (1.0 - 2.0 * fy))) * 180.0 / M_PI);
}

static void emit_piece(geo_t *g, bool closed)
{
    int n = g->pn;
    g->pn = 0;
    if (n < 2 || (closed && n < 3)) {
        return;
    }
    /* thin to MAX_ASP_POINTS, keeping both ends of an open piece */
    int m = n < MAX_ASP_POINTS ? n : MAX_ASP_POINTS;
    float lat[MAX_ASP_POINTS], lon[MAX_ASP_POINTS];
    float best = 1e9f;
    for (int j = 0; j < m; j++) {
        int i = (m == n) ? j
              : closed ? (int)((long)j * n / m)
                       : (int)((long)j * (n - 1) / (m - 1));
        tile_to_ll(g, g->px[i], g->py[i], &lat[j], &lon[j]);
        float d = (float)geo_haversine_km(g->home_lat, g->home_lon, lat[j], lon[j]);
        if (d < best) {
            best = d;
        }
    }
    if (best > g->max_km) {
        return;
    }
    /* keep the closest MAX_AIRSPACES pieces */
    int slot = -1;
    if (*g->cand_n < MAX_AIRSPACES) {
        slot = (*g->cand_n)++;
    } else {
        int worst = 0;
        for (int i = 1; i < MAX_AIRSPACES; i++) {
            if (g->cands[i].dist_km > g->cands[worst].dist_km) {
                worst = i;
            }
        }
        if (best < g->cands[worst].dist_km) {
            slot = worst;
        }
    }
    if (slot < 0) {
        return;
    }
    asp_cand_t *c = &g->cands[slot];
    airspace_t *a = &c->asp;
    memset(a, 0, sizeof(*a));
    c->dist_km = best;
    strlcpy(a->name, g->name, sizeof(a->name));
    strlcpy(a->tag, g->tag, sizeof(a->tag));
    a->type = g->kind->code;
    a->id = g->id;
    a->closed = closed;
    a->n_points = m;
    memcpy(a->lat, lat, sizeof(float) * m);
    memcpy(a->lon, lon, sizeof(float) * m);
}

static void piece_add(geo_t *g, float x, float y)
{
    if (g->pn < RING_CAP) {
        g->px[g->pn] = x;
        g->py[g->pn] = y;
        g->pn++;
    }
}

/* Liang-Barsky against the tile square [0, ext]: the tile's buffer band
 * holds the cut lines of airspaces clipped by the tile maker, which are
 * not real borders. Inside the square every border shows exactly once. */
static bool clip_seg(float e, float *x0, float *y0, float *x1, float *y1)
{
    float dx = *x1 - *x0, dy = *y1 - *y0;
    float p[4] = { -dx, dx, -dy, dy };
    float q[4] = { *x0, e - *x0, *y0, e - *y0 };
    float t0 = 0.0f, t1 = 1.0f;
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0.0f) {
            if (q[i] < 0.0f) return false;
            continue;
        }
        float t = q[i] / p[i];
        if (p[i] < 0.0f) {
            if (t > t1) return false;
            if (t > t0) t0 = t;
        } else {
            if (t < t0) return false;
            if (t < t1) t1 = t;
        }
    }
    float ax = *x0 + t0 * dx, ay = *y0 + t0 * dy;
    float bx = *x0 + t1 * dx, by = *y0 + t1 * dy;
    *x0 = ax; *y0 = ay; *x1 = bx; *y1 = by;
    return true;
}

static bool inside(const geo_t *g, int i)
{
    return g->rx[i] >= 0 && g->rx[i] <= (int32_t)g->ext &&
           g->ry[i] >= 0 && g->ry[i] <= (int32_t)g->ext;
}

static void finish_ring(geo_t *g, bool closed)
{
    int n = g->rn;
    g->rn = 0;
    g->rstride = 1;
    g->rskip = 0;
    if (n < 2 || g->kind == NULL) {
        return;
    }
    int out = -1;
    for (int i = 0; i < n; i++) {
        if (!inside(g, i)) {
            out = i;
            break;
        }
    }
    g->pn = 0;
    if (out < 0) {
        for (int i = 0; i < n; i++) {
            piece_add(g, (float)g->rx[i], (float)g->ry[i]);
        }
        emit_piece(g, closed);
        return;
    }
    /* start at a vertex outside the tile, so no piece wraps past the end */
    int start = closed ? out : 0;
    int segs = closed ? n : n - 1;
    for (int s = 0; s < segs; s++) {
        int i = (start + s) % n, j = (start + s + 1) % n;
        float x0 = (float)g->rx[i], y0 = (float)g->ry[i];
        float x1 = (float)g->rx[j], y1 = (float)g->ry[j];
        if (!clip_seg(g->ext, &x0, &y0, &x1, &y1)) {
            emit_piece(g, false);
            continue;
        }
        if (g->pn > 0 && fabsf(g->px[g->pn - 1] - x0) < 0.01f &&
            fabsf(g->py[g->pn - 1] - y0) < 0.01f) {
            piece_add(g, x1, y1);
        } else {
            emit_piece(g, false);
            piece_add(g, x0, y0);
            piece_add(g, x1, y1);
        }
    }
    emit_piece(g, false);
}

/* very long rings: keep every 2nd, 4th ... vertex rather than truncate */
static void ring_add(geo_t *g, int32_t x, int32_t y)
{
    if (g->rskip++ % g->rstride != 0) {
        return;
    }
    if (g->rn == RING_CAP) {
        for (int i = 0; i < RING_CAP / 2; i++) {
            g->rx[i] = g->rx[2 * i];
            g->ry[i] = g->ry[2 * i];
        }
        g->rn = RING_CAP / 2;
        g->rstride *= 2;
    }
    g->rx[g->rn] = x;
    g->ry[g->rn] = y;
    g->rn++;
}

static void decode_geometry(geo_t *g, pb_t geom, bool polygon)
{
    int32_t x = 0, y = 0;
    g->rn = 0;
    g->rstride = 1;
    g->rskip = 0;
    while (geom.p < geom.e) {
        uint64_t ci;
        if (!pb_varint(&geom, &ci)) {
            break;
        }
        uint32_t cmd = ci & 7, cnt = (uint32_t)(ci >> 3);
        if (cmd == 7) {                 /* ClosePath */
            finish_ring(g, true);
            continue;
        }
        if (cmd != 1 && cmd != 2) {
            break;
        }
        if (cmd == 1 && g->rn > 0) {    /* MoveTo ends an open line */
            finish_ring(g, false);
        }
        for (uint32_t k = 0; k < cnt; k++) {
            uint64_t zx, zy;
            if (!pb_varint(&geom, &zx) || !pb_varint(&geom, &zy)) {
                return;
            }
            x += (int32_t)((zx >> 1) ^ (~(zx & 1) + 1));
            y += (int32_t)((zy >> 1) ^ (~(zy & 1) + 1));
            ring_add(g, x, y);
        }
    }
    if (g->rn > 0) {
        finish_ring(g, polygon);
    }
}

static uint32_t fnv1a(pb_t s)
{
    uint32_t h = 2166136261u;
    for (const uint8_t *p = s.p; p < s.e; p++) {
        h = (h ^ *p) * 16777619u;
    }
    return h;
}

/* Parse the airspaces layer of one tile into the candidate list. */
static void parse_layer(geo_t *g, const uint8_t *buf, size_t len, pb_t *vals)
{
    int k_type = -1, k_cls = -1, k_name = -1, k_id = -1;
    int nkeys = 0, nvals = 0;
    g->ext = 4096.0f;
    pb_t r = { buf, buf + len }, sub;
    uint32_t f;
    uint64_t v;
    while (r.p < r.e && pb_field(&r, &f, &v, &sub)) {
        if (f == 3) {
            if (pb_eq(sub, "type")) k_type = nkeys;
            else if (pb_eq(sub, "icao_class")) k_cls = nkeys;
            else if (pb_eq(sub, "name")) k_name = nkeys;
            else if (pb_eq(sub, "source_id")) k_id = nkeys;
            nkeys++;
        } else if (f == 4) {
            if (nvals < MAX_VALUES) {
                pb_t vr = sub, s = { NULL, NULL };
                uint32_t vf;
                uint64_t vv;
                pb_t vsub;
                while (vr.p < vr.e && pb_field(&vr, &vf, &vv, &vsub)) {
                    if (vf == 1) {
                        s = vsub;   /* string_value */
                    }
                }
                vals[nvals] = s;
            }
            nvals++;
        } else if (f == 5 && v > 0) {
            g->ext = (float)v;
        }
    }
    if (k_type < 0 || nvals > MAX_VALUES) {
        ESP_LOGW(TAG, "tile %d/%d/%d: layer not understood", g->z, g->tx, g->ty);
        return;
    }

    r.p = buf;
    while (r.p < r.e && pb_field(&r, &f, &v, &sub)) {
        if (f != 2) {
            continue;
        }
        pb_t tags = { NULL, NULL }, geom = { NULL, NULL };
        uint64_t gtype = 0;
        pb_t fr = sub, fsub;
        uint32_t ff;
        uint64_t fv;
        while (fr.p < fr.e && pb_field(&fr, &ff, &fv, &fsub)) {
            if (ff == 2) tags = fsub;
            else if (ff == 3) gtype = fv;
            else if (ff == 4) geom = fsub;
        }
        if (geom.p == NULL || (gtype != 2 && gtype != 3)) {
            continue;
        }
        pb_t ty = { NULL, NULL }, cls = { NULL, NULL }, nm = { NULL, NULL }, id = { NULL, NULL };
        while (tags.p < tags.e) {
            uint64_t ki, vi;
            if (!pb_varint(&tags, &ki) || !pb_varint(&tags, &vi) || vi >= (uint64_t)nvals) {
                break;
            }
            if ((int)ki == k_type) ty = vals[vi];
            else if ((int)ki == k_cls) cls = vals[vi];
            else if ((int)ki == k_name) nm = vals[vi];
            else if ((int)ki == k_id) id = vals[vi];
        }
        g->kind = kind_of(ty, cls);
        if (g->kind == NULL) {
            continue;
        }
        g->id = fnv1a(id.p != NULL ? id : nm);
        /* controlled airspace shows its class: "CTR D", US Class B "CTR B" */
        int code = g->kind->code;
        if ((code == 4 || code == 7 || code == 26) && cls.e - cls.p == 1 &&
            *cls.p >= 'a' && *cls.p <= 'e') {
            snprintf(g->tag, sizeof(g->tag), "%s %c", g->kind->tag, *cls.p - 'a' + 'A');
        } else {
            strlcpy(g->tag, g->kind->tag, sizeof(g->tag));
        }
        size_t nl = nm.p ? (size_t)(nm.e - nm.p) : 0;
        if (nl >= sizeof(g->name)) {
            nl = sizeof(g->name) - 1;
        }
        memcpy(g->name, nm.p ? (const char *)nm.p : "", nl);
        g->name[nl] = '\0';
        decode_geometry(g, geom, gtype == 3);
    }
}

/* ---------- tiles around home ---------- */

static void ll_to_tile(double lat, double lon, int z, double *fx, double *fy)
{
    double n = (double)(1 << z);
    if (lat > 85.0) lat = 85.0;
    if (lat < -85.0) lat = -85.0;
    *fx = (lon + 180.0) / 360.0 * n;
    double la = lat * M_PI / 180.0;
    *fy = (1.0 - asinh(tan(la)) / M_PI) / 2.0 * n;
}

/* nearest point of a tile to home, in km (0 when home is inside) */
static double tile_dist_km(int z, int tx, int ty, double lat, double lon)
{
    double n = (double)(1 << z);
    double lon0 = tx / n * 360.0 - 180.0, lon1 = (tx + 1) / n * 360.0 - 180.0;
    double lat0 = atan(sinh(M_PI * (1.0 - 2.0 * (ty + 1) / n))) * 180.0 / M_PI;
    double lat1 = atan(sinh(M_PI * (1.0 - 2.0 * ty / n))) * 180.0 / M_PI;
    double cl = lat < lat0 ? lat0 : lat > lat1 ? lat1 : lat;
    double co = lon < lon0 ? lon0 : lon > lon1 ? lon1 : lon;
    return geo_haversine_km(lat, lon, cl, co);
}

typedef struct { int16_t x, y; } tile_xy_t;

static int tiles_for(double lat, double lon, double max_km, int z, tile_xy_t *out, int cap)
{
    double dlat = max_km / 111.0;
    double dlon = max_km / (111.0 * fmax(cos(lat * M_PI / 180.0), 0.05));
    double x0, y0, x1, y1;
    ll_to_tile(lat + dlat, lon - dlon, z, &x0, &y0);
    ll_to_tile(lat - dlat, lon + dlon, z, &x1, &y1);
    int n = 0;
    for (int ty = (int)floor(y0); ty <= (int)floor(y1); ty++) {
        if (ty < 0 || ty >= (1 << z)) {
            continue;
        }
        for (int tx = (int)floor(x0); tx <= (int)floor(x1); tx++) {
            int wx = ((tx % (1 << z)) + (1 << z)) % (1 << z);
            if (tile_dist_km(z, wx, ty, lat, lon) > max_km) {
                continue;
            }
            if (n >= cap) {
                return cap + 1;
            }
            out[n].x = (int16_t)wx;
            out[n].y = (int16_t)ty;
            n++;
        }
    }
    return n;
}

void airspace_poll(double home_lat, double home_lon)
{
    const settings_t *cfg = settings_get();
    if (!cfg->airspace_enabled || cfg->openaip_key[0] == '\0') {
        s_count = 0;
        return;
    }
    bool moved = geo_haversine_km(s_try_lat, s_try_lon, home_lat, home_lon) > 25.0;
    bool rekeyed = strcmp(s_try_key, cfg->openaip_key) != 0;
    if (s_ok && !moved && !rekeyed) {
        return;
    }
    /* after a failed attempt wait out the retry window, even for a new key:
       hammering the API every poll cycle trips its rate limit */
    int64_t now = esp_timer_get_time();
    if (now - s_last_try < RETRY_US) {
        return;
    }
    s_last_try = now;
    s_try_lat = home_lat;
    s_try_lon = home_lon;
    strlcpy(s_try_key, cfg->openaip_key, sizeof(s_try_key));

    double max_km = (double)cfg->radius_nm * 1.852 * 1.5;
    if (max_km < 80.0) {
        max_km = 80.0;
    }
    if (max_km > 250.0) {
        max_km = 250.0;
    }

    /* finest zoom that covers the area in at most MAX_TILES tiles */
    tile_xy_t tiles[MAX_TILES];
    int z = 9, nt = 0;
    for (; z >= 7; z--) {
        nt = tiles_for(home_lat, home_lon, max_km, z, tiles, MAX_TILES);
        if (nt <= MAX_TILES) {
            break;
        }
    }
    if (nt > MAX_TILES) {
        z = 7;
        nt = MAX_TILES;   /* far north with a huge radius: the first ones */
    }

    if (s_asp == NULL) {
        s_asp = heap_caps_calloc(MAX_AIRSPACES, sizeof(airspace_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_asp == NULL) {
            return;
        }
    }
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    uint8_t *buf = heap_caps_malloc(LAYER_BUF, caps);
    asp_cand_t *cands = heap_caps_calloc(MAX_AIRSPACES, sizeof(asp_cand_t), caps);
    pb_t *vals = heap_caps_malloc(MAX_VALUES * sizeof(pb_t), caps);
    int32_t *ring = heap_caps_malloc(RING_CAP * 2 * sizeof(int32_t), caps);
    float *piece = heap_caps_malloc(RING_CAP * 2 * sizeof(float), caps);
    int cand_n = 0, tiles_ok = 0;
    if (buf == NULL || cands == NULL || vals == NULL || ring == NULL || piece == NULL) {
        ESP_LOGW(TAG, "no memory for airspace tiles");
        goto out;
    }

    geo_t g = {
        .z = z, .home_lat = home_lat, .home_lon = home_lon, .max_km = max_km,
        .rx = ring, .ry = ring + RING_CAP, .px = piece, .py = piece + RING_CAP,
        .rstride = 1, .cands = cands, .cand_n = &cand_n,
    };
    for (int i = 0; i < nt; i++) {
        char url[128];
        snprintf(url, sizeof(url), TILE_URL, z, tiles[i].x, tiles[i].y);
        grab_t gr = { .buf = buf, .cap = LAYER_BUF };
        esp_err_t err = http_get_stream(url, "x-openaip-api-key", cfg->openaip_key,
                                        grab_cb, &gr, 15000);
        if (gr.too_big) {
            ESP_LOGW(TAG, "tile %d/%d/%d: airspace layer over %u KB, skipped",
                     z, tiles[i].x, tiles[i].y, (unsigned)(LAYER_BUF / 1024));
            tiles_ok++;   /* a place, not a fault: do not retry for it */
            continue;
        }
        if (err != ESP_OK) {
            continue;
        }
        tiles_ok++;
        if (gr.done) {
            g.tx = tiles[i].x;
            g.ty = tiles[i].y;
            parse_layer(&g, buf, gr.len, vals);
        }
    }

    if (tiles_ok > 0) {
        s_count = 0;   /* renderer reads from another task; hide during rewrite */
        for (int i = 0; i < cand_n; i++) {
            s_asp[i] = cands[i].asp;
        }
        s_count = cand_n;
        ESP_LOGI(TAG, "%d airspace outlines from %d/%d tiles (z%d, within %.0f km)",
                 cand_n, tiles_ok, nt, z, max_km);
    } else {
        ESP_LOGW(TAG, "airspace tiles failed (bad key or offline), retry in 30 min");
    }
    /* a partial result shows, and is redone after the retry window */
    s_ok = tiles_ok == nt;

out:
    heap_caps_free(buf);
    heap_caps_free(cands);
    heap_caps_free(vals);
    heap_caps_free(ring);
    heap_caps_free(piece);
}

int airspace_count(void)
{
    return s_count;
}

const airspace_t *airspace_get(int idx)
{
    return (idx >= 0 && idx < s_count) ? &s_asp[idx] : NULL;
}
