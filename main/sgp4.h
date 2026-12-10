#pragma once

#include <stdbool.h>

/* Near-earth SGP4 orbit propagator (orbital periods under 225 min), written
 * from the published model in Spacetrack Report #3 and Vallado et al.,
 * "Revisiting Spacetrack Report #3" (2006). WGS-72 constants, as the mean
 * elements published by CelesTrak are fitted with them. Deep-space objects
 * are rejected by sgp4_init. */

typedef struct {
    double epoch_unix;     /* element epoch, seconds since 1970 UTC */
    double bstar;
    double inclo, nodeo, ecco, argpo, mo, no_unkozai;
    /* derived at init */
    int    isimp;
    double aycof, con41, cc1, cc4, cc5, d2, d3, d4, delmo, eta, argpdot, omgcof,
           sinmao, t2cof, t3cof, t4cof, t5cof, x1mth2, x7thm1, mdot, nodedot,
           xlcof, xmcof, nodecf;
} sgp4_sat_t;

/* Mean elements as published in OMM/GP data: mean motion in revolutions per
 * day, angles in degrees. Returns false for deep-space or invalid elements. */
bool sgp4_init(sgp4_sat_t *s, double epoch_unix, double mean_motion_rev_day,
               double ecc, double incl_deg, double raan_deg, double argp_deg,
               double mean_anom_deg, double bstar);

/* Position in the TEME frame (km) at a UTC unix time. False if the orbit
 * has decayed or the solution diverged. */
bool sgp4_propagate(const sgp4_sat_t *s, double unix_time, double r_km[3]);

/* Greenwich mean sidereal time (radians) for a UTC unix time. */
double sgp4_gmst(double unix_time);

/* Look angles from an observer (geodetic degrees, height km) to a TEME
 * position: elevation and azimuth in degrees, range km. */
void sgp4_look(const double r_teme[3], double unix_time, double lat_deg,
               double lon_deg, double h_km, double *el_deg, double *az_deg,
               double *range_km);

/* Point on the ground under a TEME position: geodetic degrees, height km. */
void sgp4_subpoint(const double r_teme[3], double unix_time, double *lat_deg,
                   double *lon_deg, double *alt_km);

/* Unit vector to the Sun in an inertial frame aligned with TEME (good to a
 * fraction of a degree, plenty for shadow and twilight tests). */
void sgp4_sun_dir(double unix_time, double s[3]);

/* True when a TEME position is lit by the Sun (cylindrical Earth shadow). */
bool sgp4_sunlit(const double r_teme[3], const double sun[3]);

/* Elevation of the Sun (degrees) seen from an observer. */
double sgp4_sun_elevation(double unix_time, double lat_deg, double lon_deg);
