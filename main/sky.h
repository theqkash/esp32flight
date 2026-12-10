#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Sky extras beyond aircraft: winds aloft (from the Open-Meteo call the
 * header weather already makes), the planetary K index with an aurora
 * alert (NOAA SWPC), and naked-eye satellites propagated on the device from
 * CelesTrak's "visual" element set (SGP4, see sgp4.c). */

#define SKY_MAX_VIS 6

typedef struct {
    char  name[24];
    float el, az;
} sky_sat_t;

typedef struct {
    bool  wind_valid;
    int   wind_kt;          /* 250 hPa (~FL340) wind speed */
    int   wind_dir;         /* direction it blows from, degrees */

    bool  kp_valid;
    float kp;               /* latest estimated planetary K index */
    float kp_needed;        /* Kp that puts aurora on the horizon here, >9 = never */

    bool  sats_on;          /* elements loaded and the feature enabled */
    bool  dark;             /* Sun below -6 degrees at home */
    int   n_vis;            /* sunlit satellites above 10 degrees now */
    sky_sat_t vis[SKY_MAX_VIS];   /* highest first */

    bool  pass_valid;       /* next bright pass (ISS, Tiangong, Hubble) */
    char  pass_name[24];
    int64_t pass_start;     /* unix time it rises above 10 degrees in view */
    float pass_max_el;
    float pass_az_rise, pass_az_max;
} sky_state_t;

/* Call from the poll loop; does whatever is enabled and due. */
void sky_poll(double home_lat, double home_lon);

/* Winds aloft from the weather fetch (speed km/h as Open-Meteo returns it). */
void sky_set_wind(float kmh, int dir_deg);

bool sky_get(sky_state_t *out);

/* Mean elements from one CelesTrak GP/OMM JSON object (cJSON *). */
#include "sgp4.h"
bool sky_omm_init(const void *omm_json, sgp4_sat_t *out, char *name, size_t name_n);

/* ISS elements from the loaded satellite set; false until it is loaded. */
bool sky_iss_elements(sgp4_sat_t *out);

/* Display name for a CelesTrak object name ("ISS (ZARYA)" -> "ISS"). */
const char *sky_short_name(const char *name, char *buf, size_t n);
