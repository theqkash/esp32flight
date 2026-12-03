#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "tilemap.h"

/* Draw runway strips of scheduled-service airports into an RGB565 map
 * buffer rendered with the given view. Cheap enough to call after every
 * tilemap_render; does nothing when the runway database is absent. */
void runways_draw(uint16_t *fb, int w, int h, const tile_view_t *view);

/* True when the aircraft looks like it is on approach: low, descending and
 * aligned with a runway it is flying toward. Returns the airport ICAO and
 * a rough ETA in minutes. */
bool runways_approach(double lat, double lon, float track_deg, int alt_ft,
                      int vs_fpm, float gs_kts, char *icao_out, size_t icao_len,
                      int *eta_min);

typedef struct {
    char   icao[5];
    double lat, lon;
} runway_apt_t;

/* List unique scheduled-service airports (from runways.tsv) inside a lat/lon
 * bounding box, averaging their runway midpoints as the airport position. */
int runways_list_in_bbox(double lat_s, double lat_n, double lon_w, double lon_e,
                         runway_apt_t *out, int max);

/* Format an airport's runways as e.g. "RWY 16/34 (3700m) · 14/32 (3300m)".
 * Returns the number of runways found. */
int runways_format_summary(const char *icao, char *out, size_t n);
