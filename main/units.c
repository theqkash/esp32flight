#include "units.h"

#include <stdio.h>
#include "settings.h"

const char *units_alt(int ft, char *buf, size_t n)
{
    if (settings_get()->metric_units) {
        snprintf(buf, n, "%d m", (int)(ft * 0.3048 + 0.5));
    } else {
        snprintf(buf, n, "%d ft", ft);
    }
    return buf;
}

const char *units_speed(float kt, char *buf, size_t n)
{
    if (settings_get()->metric_units) {
        snprintf(buf, n, "%.0f km/h", (double)(kt * 1.852f));
    } else {
        snprintf(buf, n, "%.0f kt", (double)kt);
    }
    return buf;
}

const char *units_vrate(int fpm, char *buf, size_t n)
{
    if (settings_get()->metric_units) {
        snprintf(buf, n, "%+.1f m/s", fpm * 0.00508);
    } else {
        snprintf(buf, n, "%+d fpm", fpm);
    }
    return buf;
}

/* nautical: aviation units with the nm option (#82); otherwise km and
 * km/h as before, also in aviation mode */
static bool nautical(void)
{
    const settings_t *c = settings_get();
    return !c->metric_units && c->dist_nm;
}

double units_dist(double km)
{
    return nautical() ? km / 1.852 : km;
}

const char *units_dist_unit(void)
{
    return nautical() ? "nm" : "km";
}

double units_wind(double kmh)
{
    return nautical() ? kmh / 1.852 : kmh;
}

const char *units_wind_unit(void)
{
    return nautical() ? "kt" : "km/h";
}
