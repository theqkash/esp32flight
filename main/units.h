#pragma once

#include <stddef.h>

/* Display-unit helpers honoring settings_get()->metric_units.
 * Each returns buf for easy inlining in printf-style callers. */

const char *units_alt(int ft, char *buf, size_t n);      /* 36000 ft | 10973 m  */
const char *units_speed(float kt, char *buf, size_t n);  /* 480 kt   | 889 km/h */
const char *units_vrate(int fpm, char *buf, size_t n);   /* +1472 fpm| +7.5 m/s */

/* Distances and wind follow the same switch (#82): aviation units mean
 * nautical miles and knots, metric means km and km/h. */
double      units_dist(double km);                        /* value to print */
const char *units_dist_unit(void);                        /* "nm" | "km"    */
double      units_wind(double kmh);                       /* value to print */
const char *units_wind_unit(void);                        /* "kt" | "km/h"  */
