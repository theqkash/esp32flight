#include "sgp4.h"

#include <math.h>
#include <stddef.h>

/* WGS-72 */
#define RE_KM    6378.135
#define MU       398600.8
#define J2       0.001082616
#define J3       (-0.00000253881)
#define J4       (-0.00000165597)
#define J3OJ2    (J3 / J2)
#define TWO_PI   6.283185307179586
#define DEG2RAD  0.017453292519943295
#define X2O3     (2.0 / 3.0)

static double xke(void)
{
    return 60.0 / sqrt(RE_KM * RE_KM * RE_KM / MU);
}

bool sgp4_init(sgp4_sat_t *s, double epoch_unix, double mean_motion_rev_day,
               double ecc, double incl_deg, double raan_deg, double argp_deg,
               double mean_anom_deg, double bstar)
{
    if (mean_motion_rev_day <= 0.0 || ecc < 0.0 || ecc >= 1.0) {
        return false;
    }
    const double XKE = xke();
    s->epoch_unix = epoch_unix;
    s->bstar = bstar;
    s->ecco = ecc;
    s->inclo = incl_deg * DEG2RAD;
    s->nodeo = raan_deg * DEG2RAD;
    s->argpo = argp_deg * DEG2RAD;
    s->mo = mean_anom_deg * DEG2RAD;
    double no_kozai = mean_motion_rev_day * TWO_PI / 1440.0;   /* rad/min */

    /* recover the original mean motion (un-Kozai) and semi-major axis */
    double eccsq = ecc * ecc;
    double omeosq = 1.0 - eccsq;
    double rteosq = sqrt(omeosq);
    double cosio = cos(s->inclo);
    double cosio2 = cosio * cosio;
    double ak = pow(XKE / no_kozai, X2O3);
    double d1 = 0.75 * J2 * (3.0 * cosio2 - 1.0) / (rteosq * omeosq);
    double del = d1 / (ak * ak);
    double adel = ak * (1.0 - del * del - del * (1.0 / 3.0 + 134.0 * del * del / 81.0));
    del = d1 / (adel * adel);
    s->no_unkozai = no_kozai / (1.0 + del);

    if (TWO_PI / s->no_unkozai >= 225.0) {
        return false;   /* deep space: not handled */
    }

    double ao = pow(XKE / s->no_unkozai, X2O3);
    double sinio = sin(s->inclo);
    double po = ao * omeosq;
    double con42 = 1.0 - 5.0 * cosio2;
    s->con41 = -con42 - cosio2 - cosio2;
    double posq = po * po;
    double rp = ao * (1.0 - ecc);

    double ss = 78.0 / RE_KM + 1.0;
    double qzms2t = pow((120.0 - 78.0) / RE_KM, 4);
    s->isimp = rp < (220.0 / RE_KM + 1.0);
    double sfour = ss;
    double qzms24 = qzms2t;
    double perige = (rp - 1.0) * RE_KM;
    if (perige < 156.0) {
        sfour = perige - 78.0;
        if (perige < 98.0) {
            sfour = 20.0;
        }
        qzms24 = pow((120.0 - sfour) / RE_KM, 4);
        sfour = sfour / RE_KM + 1.0;
    }
    double pinvsq = 1.0 / posq;
    double tsi = 1.0 / (ao - sfour);
    s->eta = ao * ecc * tsi;
    double etasq = s->eta * s->eta;
    double eeta = ecc * s->eta;
    double psisq = fabs(1.0 - etasq);
    double coef = qzms24 * pow(tsi, 4);
    double coef1 = coef / pow(psisq, 3.5);
    double cc2 = coef1 * s->no_unkozai *
                 (ao * (1.0 + 1.5 * etasq + eeta * (4.0 + etasq)) +
                  0.375 * J2 * tsi / psisq * s->con41 * (8.0 + 3.0 * etasq * (8.0 + etasq)));
    s->cc1 = bstar * cc2;
    double cc3 = 0.0;
    if (ecc > 1.0e-4) {
        cc3 = -2.0 * coef * tsi * J3OJ2 * s->no_unkozai * sinio / ecc;
    }
    s->x1mth2 = 1.0 - cosio2;
    s->cc4 = 2.0 * s->no_unkozai * coef1 * ao * omeosq *
             (s->eta * (2.0 + 0.5 * etasq) + ecc * (0.5 + 2.0 * etasq) -
              J2 * tsi / (ao * psisq) *
                  (-3.0 * s->con41 * (1.0 - 2.0 * eeta + etasq * (1.5 - 0.5 * eeta)) +
                   0.75 * s->x1mth2 * (2.0 * etasq - eeta * (1.0 + etasq)) * cos(2.0 * s->argpo)));
    s->cc5 = 2.0 * coef1 * ao * omeosq * (1.0 + 2.75 * (etasq + eeta) + eeta * etasq);
    double cosio4 = cosio2 * cosio2;
    double temp1 = 1.5 * J2 * pinvsq * s->no_unkozai;
    double temp2 = 0.5 * temp1 * J2 * pinvsq;
    double temp3 = -0.46875 * J4 * pinvsq * pinvsq * s->no_unkozai;
    s->mdot = s->no_unkozai + 0.5 * temp1 * rteosq * s->con41 +
              0.0625 * temp2 * rteosq * (13.0 - 78.0 * cosio2 + 137.0 * cosio4);
    s->argpdot = -0.5 * temp1 * con42 + 0.0625 * temp2 * (7.0 - 114.0 * cosio2 + 395.0 * cosio4) +
                 temp3 * (3.0 - 36.0 * cosio2 + 49.0 * cosio4);
    double xhdot1 = -temp1 * cosio;
    s->nodedot = xhdot1 + (0.5 * temp2 * (4.0 - 19.0 * cosio2) + 2.0 * temp3 * (3.0 - 7.0 * cosio2)) * cosio;
    s->omgcof = bstar * cc3 * cos(s->argpo);
    s->xmcof = 0.0;
    if (ecc > 1.0e-4) {
        s->xmcof = -X2O3 * coef * bstar / eeta;
    }
    s->nodecf = 3.5 * omeosq * xhdot1 * s->cc1;
    s->t2cof = 1.5 * s->cc1;
    if (fabs(cosio + 1.0) > 1.5e-12) {
        s->xlcof = -0.25 * J3OJ2 * sinio * (3.0 + 5.0 * cosio) / (1.0 + cosio);
    } else {
        s->xlcof = -0.25 * J3OJ2 * sinio * (3.0 + 5.0 * cosio) / 1.5e-12;
    }
    s->aycof = -0.5 * J3OJ2 * sinio;
    s->delmo = pow(1.0 + s->eta * cos(s->mo), 3);
    s->sinmao = sin(s->mo);
    s->x7thm1 = 7.0 * cosio2 - 1.0;

    s->d2 = s->d3 = s->d4 = s->t3cof = s->t4cof = s->t5cof = 0.0;
    if (!s->isimp) {
        double cc1sq = s->cc1 * s->cc1;
        s->d2 = 4.0 * ao * tsi * cc1sq;
        double temp = s->d2 * tsi * s->cc1 / 3.0;
        s->d3 = (17.0 * ao + sfour) * temp;
        s->d4 = 0.5 * temp * ao * tsi * (221.0 * ao + 31.0 * sfour) * s->cc1;
        s->t3cof = s->d2 + 2.0 * cc1sq;
        s->t4cof = 0.25 * (3.0 * s->d3 + s->cc1 * (12.0 * s->d2 + 10.0 * cc1sq));
        s->t5cof = 0.2 * (3.0 * s->d4 + 12.0 * s->cc1 * s->d3 + 6.0 * s->d2 * s->d2 +
                          15.0 * cc1sq * (2.0 * s->d2 + cc1sq));
    }
    return true;
}

bool sgp4_propagate(const sgp4_sat_t *s, double unix_time, double r_km[3])
{
    const double XKE = xke();
    double t = (unix_time - s->epoch_unix) / 60.0;   /* minutes since epoch */

    double xmdf = s->mo + s->mdot * t;
    double argpdf = s->argpo + s->argpdot * t;
    double nodedf = s->nodeo + s->nodedot * t;
    double argpm = argpdf;
    double mm = xmdf;
    double t2 = t * t;
    double nodem = nodedf + s->nodecf * t2;
    double tempa = 1.0 - s->cc1 * t;
    double tempe = s->bstar * s->cc4 * t;
    double templ = s->t2cof * t2;

    if (!s->isimp) {
        double delomg = s->omgcof * t;
        double delmtemp = 1.0 + s->eta * cos(xmdf);
        double delm = s->xmcof * (delmtemp * delmtemp * delmtemp - s->delmo);
        double temp = delomg + delm;
        mm = xmdf + temp;
        argpm = argpdf - temp;
        double t3 = t2 * t;
        double t4 = t3 * t;
        tempa = tempa - s->d2 * t2 - s->d3 * t3 - s->d4 * t4;
        tempe = tempe + s->bstar * s->cc5 * (sin(mm) - s->sinmao);
        templ = templ + s->t3cof * t3 + t4 * (s->t4cof + t * s->t5cof);
    }

    double nm = s->no_unkozai;
    double em = s->ecco;
    double inclm = s->inclo;
    if (nm <= 0.0) {
        return false;
    }
    double am = pow(XKE / nm, X2O3) * tempa * tempa;
    nm = XKE / pow(am, 1.5);
    em = em - tempe;
    if (em >= 1.0 || em < -0.001) {
        return false;
    }
    if (em < 1.0e-6) {
        em = 1.0e-6;
    }
    mm = mm + s->no_unkozai * templ;
    double xlm = mm + argpm + nodem;
    nodem = fmod(nodem, TWO_PI);
    argpm = fmod(argpm, TWO_PI);
    xlm = fmod(xlm, TWO_PI);
    mm = fmod(xlm - argpm - nodem, TWO_PI);

    double sinip = sin(inclm);
    double cosip = cos(inclm);

    /* long-period periodics */
    double axnl = em * cos(argpm);
    double temp = 1.0 / (am * (1.0 - em * em));
    double aynl = em * sin(argpm) + temp * s->aycof;
    double xl = mm + argpm + nodem + temp * s->xlcof * axnl;

    /* Kepler's equation */
    double u = fmod(xl - nodem, TWO_PI);
    double eo1 = u;
    double tem5 = 9999.9;
    double sineo1 = 0.0, coseo1 = 0.0;
    for (int ktr = 1; fabs(tem5) >= 1.0e-12 && ktr <= 10; ktr++) {
        sineo1 = sin(eo1);
        coseo1 = cos(eo1);
        tem5 = 1.0 - coseo1 * axnl - sineo1 * aynl;
        tem5 = (u - aynl * coseo1 + axnl * sineo1 - eo1) / tem5;
        if (fabs(tem5) >= 0.95) {
            tem5 = tem5 > 0.0 ? 0.95 : -0.95;
        }
        eo1 = eo1 + tem5;
    }

    /* short-period periodics */
    double ecose = axnl * coseo1 + aynl * sineo1;
    double esine = axnl * sineo1 - aynl * coseo1;
    double el2 = axnl * axnl + aynl * aynl;
    double pl = am * (1.0 - el2);
    if (pl < 0.0) {
        return false;
    }
    double rl = am * (1.0 - ecose);
    double betal = sqrt(1.0 - el2);
    temp = esine / (1.0 + betal);
    double sinu = am / rl * (sineo1 - aynl - axnl * temp);
    double cosu = am / rl * (coseo1 - axnl + aynl * temp);
    double su = atan2(sinu, cosu);
    double sin2u = (cosu + cosu) * sinu;
    double cos2u = 1.0 - 2.0 * sinu * sinu;
    temp = 1.0 / pl;
    double temp1 = 0.5 * J2 * temp;
    double temp2 = temp1 * temp;

    double mrt = rl * (1.0 - 1.5 * temp2 * betal * s->con41) + 0.5 * temp1 * s->x1mth2 * cos2u;
    su = su - 0.25 * temp2 * s->x7thm1 * sin2u;
    double xnode = nodem + 1.5 * temp2 * cosip * sin2u;
    double xinc = inclm + 1.5 * temp2 * cosip * sinip * cos2u;

    double sinsu = sin(su), cossu = cos(su);
    double snod = sin(xnode), cnod = cos(xnode);
    double sini = sin(xinc), cosi = cos(xinc);
    double xmx = -snod * cosi;
    double xmy = cnod * cosi;
    double ux = xmx * sinsu + cnod * cossu;
    double uy = xmy * sinsu + snod * cossu;
    double uz = sini * sinsu;

    if (mrt < 1.0) {
        return false;   /* decayed */
    }
    r_km[0] = mrt * ux * RE_KM;
    r_km[1] = mrt * uy * RE_KM;
    r_km[2] = mrt * uz * RE_KM;
    return true;
}

static double julian_date(double unix_time)
{
    return unix_time / 86400.0 + 2440587.5;
}

double sgp4_gmst(double unix_time)
{
    double tut1 = (julian_date(unix_time) - 2451545.0) / 36525.0;
    double temp = -6.2e-6 * tut1 * tut1 * tut1 + 0.093104 * tut1 * tut1 +
                  (876600.0 * 3600.0 + 8640184.812866) * tut1 + 67310.54841;   /* s */
    temp = fmod(temp * DEG2RAD / 240.0, TWO_PI);
    if (temp < 0.0) {
        temp += TWO_PI;
    }
    return temp;
}

/* inertial vector -> earth-fixed by the sidereal rotation */
static void to_ecef(const double r[3], double gmst, double out[3])
{
    double c = cos(gmst), s = sin(gmst);
    out[0] = c * r[0] + s * r[1];
    out[1] = -s * r[0] + c * r[1];
    out[2] = r[2];
}

static void observer_ecef(double lat_deg, double lon_deg, double h_km, double o[3])
{
    /* WGS-84 ellipsoid for the observer */
    const double a = 6378.137, f = 1.0 / 298.257223563;
    double e2 = f * (2.0 - f);
    double lat = lat_deg * DEG2RAD, lon = lon_deg * DEG2RAD;
    double sl = sin(lat);
    double n = a / sqrt(1.0 - e2 * sl * sl);
    o[0] = (n + h_km) * cos(lat) * cos(lon);
    o[1] = (n + h_km) * cos(lat) * sin(lon);
    o[2] = (n * (1.0 - e2) + h_km) * sl;
}

static void enu_angles(const double d[3], double lat_deg, double lon_deg,
                       double *el_deg, double *az_deg, double *range)
{
    double lat = lat_deg * DEG2RAD, lon = lon_deg * DEG2RAD;
    double sl = sin(lat), cl = cos(lat), so = sin(lon), co = cos(lon);
    double e = -so * d[0] + co * d[1];
    double n = -sl * co * d[0] - sl * so * d[1] + cl * d[2];
    double u = cl * co * d[0] + cl * so * d[1] + sl * d[2];
    double rg = sqrt(e * e + n * n + u * u);
    if (range != NULL) {
        *range = rg;
    }
    *el_deg = asin(u / rg) / DEG2RAD;
    double az = atan2(e, n) / DEG2RAD;
    *az_deg = az < 0.0 ? az + 360.0 : az;
}

void sgp4_look(const double r_teme[3], double unix_time, double lat_deg,
               double lon_deg, double h_km, double *el_deg, double *az_deg,
               double *range_km)
{
    double r[3], o[3], d[3];
    to_ecef(r_teme, sgp4_gmst(unix_time), r);
    observer_ecef(lat_deg, lon_deg, h_km, o);
    for (int i = 0; i < 3; i++) {
        d[i] = r[i] - o[i];
    }
    enu_angles(d, lat_deg, lon_deg, el_deg, az_deg, range_km);
}

void sgp4_subpoint(const double r_teme[3], double unix_time, double *lat_deg,
                   double *lon_deg, double *alt_km)
{
    const double a = 6378.137, f = 1.0 / 298.257223563;
    double e2 = f * (2.0 - f);
    double r[3];
    to_ecef(r_teme, sgp4_gmst(unix_time), r);
    double p = sqrt(r[0] * r[0] + r[1] * r[1]);
    double lat = atan2(r[2], p * (1.0 - e2));
    double n = a;
    for (int i = 0; i < 5; i++) {
        double sl = sin(lat);
        n = a / sqrt(1.0 - e2 * sl * sl);
        lat = atan2(r[2] + e2 * n * sl, p);
    }
    *lat_deg = lat / DEG2RAD;
    *lon_deg = atan2(r[1], r[0]) / DEG2RAD;
    *alt_km = p / cos(lat) - n;
}

void sgp4_sun_dir(double unix_time, double s[3])
{
    double n = julian_date(unix_time) - 2451545.0;
    double L = fmod(280.460 + 0.9856474 * n, 360.0);
    double g = fmod(357.528 + 0.9856003 * n, 360.0) * DEG2RAD;
    double lam = (L + 1.915 * sin(g) + 0.020 * sin(2.0 * g)) * DEG2RAD;
    double eps = (23.439 - 0.0000004 * n) * DEG2RAD;
    s[0] = cos(lam);
    s[1] = cos(eps) * sin(lam);
    s[2] = sin(eps) * sin(lam);
}

bool sgp4_sunlit(const double r[3], const double sun[3])
{
    double dot = r[0] * sun[0] + r[1] * sun[1] + r[2] * sun[2];
    if (dot >= 0.0) {
        return true;   /* on the day side of the terminator plane */
    }
    double px = r[0] - dot * sun[0];
    double py = r[1] - dot * sun[1];
    double pz = r[2] - dot * sun[2];
    return sqrt(px * px + py * py + pz * pz) > RE_KM;
}

double sgp4_sun_elevation(double unix_time, double lat_deg, double lon_deg)
{
    double s[3], e[3], el, az;
    sgp4_sun_dir(unix_time, s);
    to_ecef(s, sgp4_gmst(unix_time), e);
    /* the Sun is far enough that the observer offset is irrelevant */
    enu_angles(e, lat_deg, lon_deg, &el, &az, NULL);
    return el;
}
