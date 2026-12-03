#pragma once

#include <stdbool.h>
#include "flight_model.h"

/* Local airport database (OurAirports dataset in SPIFFS). Call after the
 * assets partition is mounted. */
void airports_init(void);

/* Fill iata/city/country/name/coordinates for an ICAO code from the local
 * database. Returns false if the airport is unknown. */
bool airports_lookup(const char *icao, airport_t *ap);

/* Nearest airport (ICAO) to a point; false when the database is missing. */
bool airports_nearest(double lat, double lon, char icao_out[5]);

/* Like airports_lookup, but also accepts a 3-letter IATA code. */
bool airports_lookup_any(const char *code, airport_t *ap);

/* Online fallback when airports.tsv is absent or lacks the station; caches
 * results in RAM so later airports_lookup() calls succeed offline. Blocking. */
bool airports_fetch_online(const char *icao, airport_t *ap);

/* Batch-resolve multiple ICAOs in a single HTTP request (aviationweather.gov)
 * and cache results in RAM. Returns count of newly cached stations. Blocking. */
int airports_fetch_batch(const char (*icaos)[5], int n);

/* Seed the in-RAM fallback cache from an already-known airport record (e.g.
 * from a cached flight route). Thread-safe, non-blocking. */
void airports_cache_put(const airport_t *ap);

/* Full English country name for a 2-letter ISO code (falls back to iso). */
const char *airports_country_name(const char *iso);
