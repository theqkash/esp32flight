#pragma once

#include <stddef.h>

#include <stdbool.h>

/* Fetch the raw METAR for a station (aviationweather.gov). Blocking. */
bool metar_fetch(const char *icao);

/* Latest raw METAR string ("" when none fetched yet). */
const char *metar_get(void);
const char *metar_home_icao(void);

/* TAF, fetched separately (settings taf_enabled). Raw one-line form. */
bool taf_fetch(const char *icao);
const char *taf_get(void);

/* On-demand per-station METAR / TAF fetch into caller buffers (does not
 * overwrite the home station cache). Blocking. */
bool metar_fetch_for(const char *icao, char *out, size_t n);
bool taf_fetch_for(const char *icao, char *out, size_t n);

/* Human-readable one-liner built from a raw METAR (localized, unit-aware). */
const char *metar_decoded(char *out, size_t n);
const char *metar_decode_raw(const char *raw, char *out, size_t n);
