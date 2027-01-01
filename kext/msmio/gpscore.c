/* GPS fix handling: see gpscore.h. Integer only. */
#include "gpscore.h"

void gps_fix_clear(struct gps_fix *f, uint8_t source)
{
    uint8_t *p = (uint8_t *)f;
    for (unsigned i = 0; i < sizeof *f; i++)
        p[i] = 0;
    f->heading_cdeg = -1;
    f->source = source;
}

/* ---- small parsers ---- */

/* Unsigned decimal with optional fraction, scaled by 10^scale.
 * Empty field: returns 0 with *ok 0. Extra fraction digits truncate. */
static int64_t parse_dec(const char *s, uint32_t n, unsigned scale, int *ok)
{
    int64_t v = 0;
    unsigned frac = 0;
    int seen = 0, dot = 0, neg = 0;
    *ok = 0;
    for (uint32_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '-' && !seen && !dot) { neg = 1; continue; }
        if (c == '.') { if (dot) return 0; dot = 1; continue; }
        if (c < '0' || c > '9')
            return 0;
        seen = 1;
        if (!dot)
            v = v * 10 + (c - '0');
        else if (frac < scale) {
            v = v * 10 + (c - '0');
            frac++;
        }
    }
    if (!seen)
        return 0;
    while (frac < scale) {              /* no dot: frac is 0, same padding */
        v *= 10;
        frac++;
    }
    *ok = 1;
    return neg ? -v : v;
}

static int parse_uint(const char *s, uint32_t n, uint32_t *out)
{
    int ok;
    int64_t v = parse_dec(s, n, 0, &ok);
    if (!ok || v < 0 || v > 0xffffffffLL)
        return 0;
    *out = (uint32_t)v;
    return 1;
}

/* ddmm.mmmm / dddmm.mmmm + hemisphere to microdegrees. */
static int parse_coord(const char *s, uint32_t n, char hemi, int32_t *out)
{
    int ok;
    int64_t v = parse_dec(s, n, 6, &ok);        /* ddmm.mmmmmm */
    if (!ok || v < 0)
        return 0;
    int64_t deg = v / 100000000LL;              /* dd or ddd */
    int64_t min_micro = v - deg * 100000000LL;  /* mm.mmmmmm in micro-min */
    if (min_micro >= 60000000LL || deg > 180)
        return 0;
    int64_t udeg = deg * 1000000LL + min_micro / 60;
    if (hemi == 'S' || hemi == 'W')
        udeg = -udeg;
    else if (hemi != 'N' && hemi != 'E')
        return 0;
    *out = (int32_t)udeg;
    return 1;
}

/* hhmmss(.sss) to ms of day. */
static int parse_tod(const char *s, uint32_t n, uint64_t *out)
{
    int ok;
    int64_t v = parse_dec(s, n, 3, &ok);        /* hhmmss.mmm */
    if (!ok || v < 0)
        return 0;
    int64_t ms = v % 1000, sec = (v / 1000) % 100;
    int64_t min = (v / 100000) % 100, hr = v / 10000000;
    if (hr > 23 || min > 59 || sec > 60)
        return 0;
    *out = (uint64_t)((hr * 3600 + min * 60 + sec) * 1000 + ms);
    return 1;
}

/* Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm). */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/* ---- NMEA ---- */

#define NMEA_FIELDS 24u
struct field { const char *s; uint32_t n; };

static int split(const char *line, uint32_t len, struct field *f)
{
    unsigned n = 0;
    uint32_t start = 0;
    for (uint32_t i = 0; i <= len; i++) {
        if (i == len || line[i] == ',') {
            if (n >= NMEA_FIELDS)
                return -1;
            f[n].s = line + start;
            f[n].n = i - start;
            n++;
            start = i + 1;
        }
    }
    return (int)n;
}

static int tag_is(const struct field *f, const char *type)
{
    /* $GPGGA, $GNGGA, $GLGGA, $GAGGA...: talker varies, type is last 3. */
    return f->n == 6 && f->s[0] == '$' &&
           f->s[3] == type[0] && f->s[4] == type[1] && f->s[5] == type[2];
}

int gps_nmea_parse(const char *line, uint32_t len, struct gps_fix *fx)
{
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        len--;
    if (len < 10 || line[0] != '$')
        return -1;
    /* Checksum: *hh at the end, XOR of everything between $ and *. */
    if (line[len - 3] != '*')
        return -1;
    unsigned want = 0;
    for (unsigned i = 0; i < 2; i++) {
        char c = line[len - 2 + i];
        want <<= 4;
        if (c >= '0' && c <= '9') want |= (unsigned)(c - '0');
        else if (c >= 'A' && c <= 'F') want |= (unsigned)(c - 'A' + 10);
        else if (c >= 'a' && c <= 'f') want |= (unsigned)(c - 'a' + 10);
        else return -1;
    }
    unsigned sum = 0;
    for (uint32_t i = 1; i < len - 3; i++)
        sum ^= (uint8_t)line[i];
    if (sum != want)
        return -1;

    struct field f[NMEA_FIELDS];
    int nf = split(line, len - 3, f);
    if (nf < 1)
        return -1;
    fx->source = GPS_SRC_NMEA;

    if (tag_is(&f[0], "GGA")) {
        if (nf < 15)
            return -1;
        uint64_t tod;
        if (parse_tod(f[1].s, f[1].n, &tod) && !(fx->valid & GPS_V_UTC)) {
            fx->utc_ms = tod;
            fx->valid |= GPS_V_TOD;
        }
        uint32_t q, sats;
        if (parse_uint(f[6].s, f[6].n, &q))
            fx->quality = (uint8_t)q;
        if (parse_uint(f[7].s, f[7].n, &sats)) {
            fx->sats_used = (uint8_t)sats;
            fx->valid |= GPS_V_SATS;
        }
        int ok;
        int64_t hdop = parse_dec(f[8].s, f[8].n, 1, &ok);
        if (ok && hdop >= 0) {
            fx->hdop_x10 = (uint16_t)hdop;
            fx->valid |= GPS_V_HDOP;
        }
        if (fx->quality) {
            int32_t lat, lon;
            if (f[3].n == 1 && f[5].n == 1 &&
                parse_coord(f[2].s, f[2].n, f[3].s[0], &lat) &&
                parse_coord(f[4].s, f[4].n, f[5].s[0], &lon)) {
                fx->lat_udeg = lat;
                fx->lon_udeg = lon;
                fx->valid |= GPS_V_LATLON;
            }
            int64_t alt = parse_dec(f[9].s, f[9].n, 2, &ok);   /* metres -> cm */
            if (ok) {
                fx->alt_cm = (int32_t)alt;
                fx->valid |= GPS_V_ALT;
            }
        }
        return 1;
    }
    if (tag_is(&f[0], "RMC")) {
        if (nf < 12)
            return -1;
        uint64_t tod;
        int have_tod = parse_tod(f[1].s, f[1].n, &tod);
        if (f[2].n == 1 && f[2].s[0] == 'A') {  /* active, not void */
            int32_t lat, lon;
            if (f[4].n == 1 && f[6].n == 1 &&
                parse_coord(f[3].s, f[3].n, f[4].s[0], &lat) &&
                parse_coord(f[5].s, f[5].n, f[6].s[0], &lon)) {
                fx->lat_udeg = lat;
                fx->lon_udeg = lon;
                fx->valid |= GPS_V_LATLON;
                if (!fx->quality)
                    fx->quality = 1;
            }
            int ok;
            int64_t kn = parse_dec(f[7].s, f[7].n, 3, &ok);    /* milli-knots */
            if (ok && kn >= 0) {
                fx->speed_cms = (uint32_t)(kn * 51444 / 1000000); /* 1 kn = 51.444 cm/s */
                fx->valid |= GPS_V_SPEED;
            }
            int64_t hdg = parse_dec(f[8].s, f[8].n, 2, &ok);   /* centidegrees */
            if (ok && hdg >= 0 && hdg < 36000) {
                fx->heading_cdeg = (int32_t)hdg;
                fx->valid |= GPS_V_HEADING;
            }
        }
        uint32_t date;                          /* ddmmyy */
        if (have_tod && parse_uint(f[9].s, f[9].n, &date) && f[9].n == 6) {
            unsigned d = date / 10000, m = date / 100 % 100, y = date % 100;
            if (d >= 1 && d <= 31 && m >= 1 && m <= 12) {
                int64_t days = days_from_civil((y >= 80 ? 1900 : 2000) + (int)y, m, d); /* yy pivot */
                fx->utc_ms = (uint64_t)(days * 86400000LL) + tod;
                fx->valid = (fx->valid & ~GPS_V_TOD) | GPS_V_UTC;
            }
        } else if (have_tod && !(fx->valid & GPS_V_UTC)) {
            fx->utc_ms = tod;
            fx->valid |= GPS_V_TOD;
        }
        return 1;
    }
    if (tag_is(&f[0], "GSA")) {
        if (nf < 18)
            return -1;
        unsigned used = 0;
        for (unsigned i = 3; i < 15; i++)
            if (f[i].n)
                used++;
        fx->sats_used = (uint8_t)used;
        fx->valid |= GPS_V_SATS;
        int ok;
        int64_t hdop = parse_dec(f[16].s, f[16].n, 1, &ok);
        if (ok && hdop >= 0) {
            fx->hdop_x10 = (uint16_t)hdop;
            fx->valid |= GPS_V_HDOP;
        }
        return 1;
    }
    if (tag_is(&f[0], "GSV")) {
        if (nf < 4)
            return -1;
        uint32_t seen;
        if (parse_uint(f[3].s, f[3].n, &seen)) {
            fx->sats_seen = (uint8_t)seen;
            fx->valid |= GPS_V_SATS;
        }
        return 1;
    }
    return 0;
}

/* ---- QMI LOC ---- */

static const uint8_t *tlv_find(const uint8_t *p, uint32_t len, unsigned type,
                               uint32_t *vlen)
{
    for (uint32_t o = 0; o + 3u <= len;) {
        uint32_t n = (uint32_t)p[o + 1] | (uint32_t)p[o + 2] << 8;
        if (n > len - o - 3u)
            return 0;
        if (p[o] == type) {
            *vlen = n;
            return p + o + 3;
        }
        o += 3u + n;
    }
    return 0;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = v << 8 | p[i];
    return v;
}

/* IEEE754 double degrees -> microdegrees, integer only.
 * value = mant * 2^(exp-1075); udeg = value * 1e6. */
static int double_udeg(uint64_t bits, int32_t *out)
{
    int neg = (int)(bits >> 63);
    int exp = (int)(bits >> 52) & 0x7ff;
    uint64_t mant = bits & ((1ULL << 52) - 1);
    if (exp == 0x7ff)
        return 0;                               /* inf/nan */
    if (!exp && !mant) {
        *out = 0;
        return 1;
    }
    if (exp)
        mant |= 1ULL << 52;
    else
        exp = 1;
    /* udeg = mant * 1e6 * 2^(exp-1075). Scale mant down first so the
     * product fits: keep the top 40 bits, track the shift. */
    int shift = exp - 1075;
    while (mant >= (1ULL << 40)) {
        mant >>= 1;
        shift++;
    }
    uint64_t v = mant * 1000000ULL;             /* < 2^40 * 1e6 < 2^60 */
    if (shift >= 0) {
        if (shift > 10 || v > (uint64_t)400000000 << 10)
            return 0;                           /* beyond any coordinate */
        v <<= shift;
    } else {
        int s = -shift;
        if (s >= 64)
            v = 0;
        else
            v = (v + (s ? 1ULL << (s - 1) : 0)) >> s;  /* round to nearest */
    }
    if (v > 180000000ULL)
        return 0;
    *out = neg ? -(int32_t)v : (int32_t)v;
    return 1;
}

/* IEEE754 float, scaled by `scale` (100 for m->cm, 100 for deg->cdeg). */
static int float_scaled(const uint8_t *p, int32_t scale, int32_t *out)
{
    uint32_t bits = (uint32_t)p[0] | (uint32_t)p[1] << 8 |
                    (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
    int neg = (int)(bits >> 31);
    int exp = (int)(bits >> 23) & 0xff;
    uint32_t mant = bits & 0x7fffffu;
    if (exp == 0xff)
        return 0;
    if (!exp && !mant) {
        *out = 0;
        return 1;
    }
    if (exp)
        mant |= 1u << 23;
    else
        exp = 1;
    int shift = exp - 150;                      /* value = mant * 2^(exp-150) */
    uint64_t v = (uint64_t)mant * (uint32_t)scale;
    if (shift >= 0) {
        if (shift > 20)
            return 0;
        v <<= shift;
    } else {
        int s = -shift;
        v = s >= 64 ? 0 : (v + (1ULL << (s - 1))) >> s;
    }
    if (v > 0x7fffffffULL)
        return 0;
    *out = neg ? -(int32_t)v : (int32_t)v;
    return 1;
}

int gps_qmi_loc_position(const uint8_t *tlv, uint32_t len, struct gps_fix *fx)
{
    uint32_t n;
    const uint8_t *v;
    gps_fix_clear(fx, GPS_SRC_QMI_LOC);
    v = tlv_find(tlv, len, 0x01, &n);           /* session status */
    if (!v || n != 4 || (v[0] | v[1] << 8 | v[2] << 16 | (uint32_t)v[3] << 24))
        return 0;                               /* not a success report */
    int32_t lat, lon;
    v = tlv_find(tlv, len, 0x10, &n);
    if (!v || n != 8 || !double_udeg(get64(v), &lat) || lat > 90000000 || lat < -90000000)
        return 0;
    v = tlv_find(tlv, len, 0x11, &n);
    if (!v || n != 8 || !double_udeg(get64(v), &lon))
        return 0;
    fx->lat_udeg = lat;
    fx->lon_udeg = lon;
    fx->valid |= GPS_V_LATLON;
    fx->quality = 1;

    int32_t x;
    if ((v = tlv_find(tlv, len, 0x12, &n)) && n == 4 && float_scaled(v, 100, &x) && x >= 0) {
        fx->hacc_cm = (uint32_t)x;
        fx->valid |= GPS_V_HACC;
    }
    if ((v = tlv_find(tlv, len, 0x15, &n)) && n == 4 && float_scaled(v, 100, &x) && x >= 0) {
        fx->speed_cms = (uint32_t)x;
        fx->valid |= GPS_V_SPEED;
    }
    /* MSL altitude (0x18) preferred; WGS84 ellipsoid (0x17) as fallback. */
    if (((v = tlv_find(tlv, len, 0x18, &n)) && n == 4 && float_scaled(v, 100, &x)) ||
        ((v = tlv_find(tlv, len, 0x17, &n)) && n == 4 && float_scaled(v, 100, &x))) {
        fx->alt_cm = x;
        fx->valid |= GPS_V_ALT;
    }
    if ((v = tlv_find(tlv, len, 0x1c, &n)) && n == 4 && float_scaled(v, 100, &x) &&
        x >= 0 && x < 36000) {
        fx->heading_cdeg = x;
        fx->valid |= GPS_V_HEADING;
    }
    if ((v = tlv_find(tlv, len, 0x21, &n)) && n == 8) {
        fx->utc_ms = get64(v);
        fx->valid |= GPS_V_UTC;
    }
    return 1;
}

int gps_qmi_loc_sats(const uint8_t *tlv, uint32_t len, uint8_t *count)
{
    uint32_t n;
    const uint8_t *v = tlv_find(tlv, len, 0x10, &n);
    if (!v || !n)
        return 0;
    *count = v[0];
    return 1;
}

/* ---- dead reckoning / fusion placeholder ---- */

/* sin of 0..90 degrees in 5-degree steps, x10000. */
static const int16_t sin_tab[19] = {
    0, 872, 1736, 2588, 3420, 4226, 5000, 5736, 6428, 7071,
    7660, 8192, 8660, 9063, 9397, 9659, 9848, 9962, 10000
};

static int32_t sin_cdeg(int32_t cdeg)           /* x10000, any heading */
{
    int32_t a = cdeg % 36000;
    if (a < 0)
        a += 36000;
    int quad = a / 9000, r = a % 9000;
    if (quad == 1 || quad == 3)
        r = 9000 - r;
    if (r >= 9000)
        return quad >= 2 ? -10000 : 10000;
    int i = r / 500, frac = r % 500;
    int32_t v = sin_tab[i] + (sin_tab[i + 1] - sin_tab[i]) * frac / 500;
    return quad >= 2 ? -v : v;
}

static int32_t cos_cdeg(int32_t cdeg) { return sin_cdeg(cdeg + 9000); }

int gps_dead_reckon(const struct gps_fix *last, uint32_t dt_ms,
                    struct gps_fix *out)
{
    if (!(last->valid & GPS_V_LATLON) || !(last->valid & GPS_V_HEADING) ||
        !(last->valid & GPS_V_SPEED) || dt_ms > 120000u)
        return 0;
    int64_t dist_cm = (int64_t)last->speed_cms * dt_ms / 1000;
    int64_t north_cm = dist_cm * cos_cdeg(last->heading_cdeg) / 10000;
    int64_t east_cm = dist_cm * sin_cdeg(last->heading_cdeg) / 10000;
    /* 1 microdegree of latitude is about 11.119 cm. */
    int64_t dlat = north_cm * 1000 / 11119;
    int32_t coslat = cos_cdeg(last->lat_udeg / 10000);  /* udeg -> cdeg */
    if (coslat < 1000)
        coslat = 1000;                          /* near a pole: clamp, don't explode */
    int64_t dlon = east_cm * 1000 * 10000 / (11119LL * coslat);

    *out = *last;
    out->lat_udeg += (int32_t)dlat;
    out->lon_udeg += (int32_t)dlon;
    if (out->lon_udeg > 180000000)
        out->lon_udeg -= 360000000;
    if (out->lon_udeg < -180000000)
        out->lon_udeg += 360000000;
    out->source = GPS_SRC_ESTIMATE;
    out->estimated = 1;
    if (out->valid & GPS_V_UTC)
        out->utc_ms += dt_ms;
    /* Accuracy only ever grows: a tenth of the distance travelled,
     * plus a metre a second of coasting. */
    uint32_t grow = (uint32_t)(dist_cm / 10) + dt_ms / 10;
    out->hacc_cm = (out->valid & GPS_V_HACC ? out->hacc_cm : 1000) + grow;
    out->valid |= GPS_V_HACC;
    return 1;
}

void gps_fusion_init(struct gps_fusion *g)
{
    gps_fix_clear(&g->last, GPS_SRC_NONE);
    g->last_utc_ms = 0;
    g->have_fix = 0;
    g->still = 0;
}

void gps_fusion_fix(struct gps_fusion *g, const struct gps_fix *fix)
{
    if (!(fix->valid & GPS_V_LATLON) || fix->estimated)
        return;
    g->last = *fix;
    g->last_utc_ms = fix->valid & GPS_V_UTC ? fix->utc_ms : g->last_utc_ms;
    g->have_fix = 1;
}

int gps_fusion_now(struct gps_fusion *g, uint64_t now_utc_ms,
                   const int32_t accel_g16[3], struct gps_fix *out)
{
    if (!g->have_fix)
        return 0;
    if (accel_g16) {
        /* |a| near 1 g (16.16) means still, to placeholder accuracy.
         * Squared magnitude in g^2, x100: still within 0.85..1.15 g. */
        int64_t m2 = 0;
        for (unsigned i = 0; i < 3; i++) {
            int64_t a = accel_g16[i] >> 8;      /* 8.8, squares fit easily */
            m2 += a * a;
        }
        int64_t g2 = 256LL * 256;              /* 1 g in 8.8, squared */
        g->still = m2 > g2 * 72 / 100 && m2 < g2 * 132 / 100;
    }
    uint64_t dt = now_utc_ms > g->last_utc_ms ? now_utc_ms - g->last_utc_ms : 0;
    if (!dt || g->still) {
        *out = g->last;                         /* held, not drifted */
        if (g->still && dt)
            out->estimated = 1;
        return 1;
    }
    if (dt > 120000u)
        return 0;                               /* too stale to estimate */
    return gps_dead_reckon(&g->last, (uint32_t)dt, out);
}

int gps_fix_usable(const struct gps_fix *f, uint64_t now_utc_ms,
                   uint32_t max_age_ms, uint32_t max_hacc_cm)
{
    if (!(f->valid & GPS_V_LATLON))
        return 0;
    if ((f->valid & GPS_V_UTC) && now_utc_ms > f->utc_ms &&
        now_utc_ms - f->utc_ms > max_age_ms)
        return 0;
    if (max_hacc_cm && (f->valid & GPS_V_HACC) && f->hacc_cm > max_hacc_cm)
        return 0;
    return 1;
}
