#pragma once

#include <stdint.h>
#include "flight_model.h"

#define TRAIL_LEN 114   /* ~15 min at 8 s polling */

/* Record current positions and altitudes of all aircraft (call once per poll cycle). */
void trails_update(const aircraft_list_t *list);

/* Copy up to max points of a trail, oldest first. Returns point count. */
int trails_get(const char *hex, float *lat, float *lon, int max);

/* Same as trails_get(), also filling per-point altitude in 100 ft units
 * (-1 = on ground) when alt_hft is non-NULL. */
int trails_get_alt(const char *hex, float *lat, float *lon, int16_t *alt_hft, int max);
