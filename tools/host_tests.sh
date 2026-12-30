#!/bin/sh
# Host-side unit tests for the pure logic that has bitten us before:
# geo math (corridors, antimeridian, sun times), the HH:MM parser and the
# METAR decoder.
# Run before a release; no ESP toolchain needed.
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# ---- geo_math suite: links the real source file ----
cat > "$tmp/geo_tests.c" <<'EOF'
#include <math.h>
#include <stdio.h>
#include "geo_math.h"

static int fails;

static void ok(int cond, const char *name)
{
    if (!cond) {
        printf("FAIL %s\n", name);
        fails++;
    }
}

int main(void)
{
    /* longitude unwrap around the antimeridian */
    ok(fabs(geo_lon_unwrap(170.0, -170.0) - 190.0) < 1e-9, "unwrap +");
    ok(fabs(geo_lon_unwrap(-170.0, 170.0) - (-190.0)) < 1e-9, "unwrap -");
    ok(fabs(geo_lon_unwrap(10.0, 20.0) - 20.0) < 1e-9, "unwrap noop");
    ok(fabs(geo_lon_unwrap(-122.4, 114.2) - (-245.8)) < 0.01, "unwrap SFO-HKG");

    /* great-circle endpoints */
    double la, lo;
    geo_gc_point(50.0, 10.0, 60.0, 20.0, 0.0, &la, &lo);
    ok(fabs(la - 50.0) < 1e-6 && fabs(lo - 10.0) < 1e-6, "gc t=0");
    geo_gc_point(50.0, 10.0, 60.0, 20.0, 1.0, &la, &lo);
    ok(fabs(la - 60.0) < 1e-6 && fabs(lo - 20.0) < 1e-6, "gc t=1");

    /* route corridor: WAW-GDN flight near Lodz is plausible,
       the same callsign near Lisbon is not */
    ok(geo_route_plausible(52.17, 20.97, 54.38, 18.47, 52.2, 19.5), "corridor in");
    ok(!geo_route_plausible(52.17, 20.97, 54.38, 18.47, 38.7, -9.1), "corridor out");

    /* haversine sanity: Warsaw-Gdansk ~283 km */
    double d = geo_haversine_km(52.23, 21.01, 54.35, 18.65);
    ok(d > 270 && d < 300, "haversine WAW-GDN");

    /* sun times, Gdansk in late July (UTC+2): rise ~4:30-5:15, set ~20:45-21:30 */
    int rise = 0, set = 0;
    ok(geo_sun_times(54.35, 18.65, 1785300000LL, 7200, &rise, &set), "sun returns");
    ok(rise > 4 * 60 && rise < 5 * 60 + 20, "sunrise plausible");
    ok(set > 20 * 60 + 30 && set < 21 * 60 + 40, "sunset plausible");

    /* polar night: Longyearbyen in January has no sunrise */
    ok(!geo_sun_times(78.2, 15.6, 1767225600LL, 3600, &rise, &set), "polar night");

    if (fails == 0) {
        printf("geo_math: all ok\n");
    }
    return fails;
}
EOF
cc -I main -o "$tmp/geo_tests" "$tmp/geo_tests.c" main/geo_math.c -lm
"$tmp/geo_tests"

# ---- HH:MM parser (extracted from ui_settings.c) ----
cat > "$tmp/hhmm_tests.c" <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int parse_hhmm(const char *txt, int fallback);
int main(void)
{
    struct { const char *in; int want; } t[] = {
        {"21:00",1260},{"21.00",1260},{"2100",1260},{"830",510},{"06:30",390},
        {"0630",390},{"21",1260},{"",-1},{"25:00",-1},{"12:75",-1},
        {"abc",-1},{"12345",-1},{" 930 ",570},{"0",0},{"23:59",1439},{"2359",1439}
    };
    int fails = 0;
    for (unsigned i = 0; i < sizeof(t)/sizeof(t[0]); i++) {
        int got = parse_hhmm(t[i].in, -1);
        if (got != t[i].want) {
            printf("FAIL hhmm '%s': got %d want %d\n", t[i].in, got, t[i].want);
            fails++;
        }
    }
    if (fails == 0) {
        printf("parse_hhmm: all ok\n");
    }
    return fails;
}
EOF
sed -n '/^static int parse_hhmm/,/^}/p' main/ui_settings.c >> "$tmp/hhmm_tests.c"
cc -o "$tmp/hhmm_tests" "$tmp/hhmm_tests.c"
"$tmp/hhmm_tests"

# ---- METAR decoder (extracted from metar.c and lang.c) ----
echo 'typedef int esp_err_t;' > "$tmp/esp_err.h"
cat > "$tmp/metar_tests.c" <<'EOF'
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "lang.h"
#include "metar.h"
#include "settings.h"

static settings_t s_cfg;
settings_t *settings_get(void) { return &s_cfg; }

static const lang_t k_test = {
    .mtr_wind = "wind", .mtr_gust = "gusts", .mtr_calm = "calm",
    .mtr_vis = "vis", .mtr_cavok = "vis >10 km, no clouds",
};
const lang_t *L(void) { return &k_test; }

int main(void)
{
    struct { const char *in, *want; } t[] = {
        /* statute miles, from real reports */
        {"METAR KJFK 300551Z 02010KT 10SM OVC038 04/M02 A2975",
         "wind N 10 kt · vis >10 km · 4°/-2° · 8/8 3800 ft"},
        {"SPECI KEAT 300620Z AUTO 00000KT 1 1/2SM -SN BR BKN010 OVC014 00/00 A2935",
         "wind calm · vis 2.4 km · -snow · mist · 0°/0° · 8/8 1400 ft"},
        {"METAR KGPC 300615Z AUTO 00000KT 2 1/2SM BR CLR M04/M04 A3018",
         "wind calm · vis 4.0 km · mist · -4°/-4°"},
        {"METAR KRRL 300615Z AUTO 00000KT 1/4SM FZFG OVC002 M04/M05 A3019",
         "wind calm · vis 0.4 km · freezing fog · -4°/-5° · 8/8 200 ft"},
        {"METAR KGLY 300615Z AUTO 00000KT M1/4SM FZFG OVC002 M04/M04 A3019",
         "wind calm · vis <0.4 km · freezing fog · -4°/-4° · 8/8 200 ft"},
        /* metres stay as they were */
        {"METAR EPWA 300600Z 22006KT 9999 SCT023 06/03 Q1011 NOSIG",
         "wind SW 6 kt · vis >10 km · 6°/3° · 1011 hPa · 3-4/8 2300 ft"},
        {"METAR VADU 300600Z 05014KT 3000 HZ NSC 25/15 Q1017 NOSIG",
         "wind NE 14 kt · vis 3.0 km · haze · 25°/15° · 1017 hPa"},
        /* an unknown unit is skipped, not cut down to its digits */
        {"METAR NCAT 300600Z AUTO 12003KT 20KM ////// 25/21 Q1012",
         "wind SE 3 kt · 25°/21° · 1012 hPa"},
    };
    int fails = 0;
    for (unsigned i = 0; i < sizeof(t)/sizeof(t[0]); i++) {
        char got[200];
        metar_decode_raw(t[i].in, got, sizeof(got));
        if (strcmp(got, t[i].want) != 0) {
            printf("FAIL metar '%s'\n  got  %s\n  want %s\n", t[i].in, got, t[i].want);
            fails++;
        }
    }
    if (fails == 0) {
        printf("metar_decode_raw: all ok\n");
    }
    return fails;
}
EOF
sed -n '/^const char \*metar_decode_raw/,/^}/p' main/metar.c >> "$tmp/metar_tests.c"
sed -n '/^const char \*lang_compass/,/^}/p;/^const char \*lang_metar_wx/,/^}/p' main/lang.c >> "$tmp/metar_tests.c"
cc -I "$tmp" -I main -o "$tmp/metar_tests" "$tmp/metar_tests.c"
"$tmp/metar_tests"

echo "host tests passed"
