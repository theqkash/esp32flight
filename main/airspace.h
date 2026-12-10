#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Optional airspace outlines (CTR/TMA/danger/restricted) from openAIP
 * vector tiles around home. Needs the user's free openAIP API key.
 * Fetched once per location.
 *
 * Each entry is one outline piece: an airspace that crosses tile edges
 * arrives as several open pieces sharing the same id. */

#define MAX_AIRSPACES     96
#define MAX_ASP_POINTS    48

typedef struct {
    char     name[40];
    char     tag[8];      /* on-screen label: "CTR D", "TMA", "R" ... */
    int      type;        /* openAIP numeric type (colour group) */
    uint32_t id;          /* hash of the openAIP id, shared by pieces */
    bool     closed;      /* whole ring: close it when drawing */
    int      n_points;
    float    lat[MAX_ASP_POINTS];
    float    lon[MAX_ASP_POINTS];
} airspace_t;

/* Show the stored outlines right after start, before the first poll. */
void airspace_preload(double home_lat, double home_lon);

/* Fetch when enabled, keyed and due (moved / never fetched). Rate-limited. */
void airspace_poll(double home_lat, double home_lon);

int  airspace_count(void);
/* bumps whenever a new set of outlines is stored (web panel refetch) */
int  airspace_version(void);
const airspace_t *airspace_get(int idx);
