/* GPS NMEA/QMI-LOC decoding and dead reckoning (kext/msmio/gpscore.c). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "gpscore.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
static int near(int32_t a, int32_t b, int32_t tol) { int32_t d = a - b; return d >= -tol && d <= tol; }

static uint32_t put_tlv(uint8_t *p, uint32_t at, unsigned type, const void *v, uint32_t n)
{
    p[at] = (uint8_t)type;
    p[at + 1] = (uint8_t)n;
    p[at + 2] = (uint8_t)(n >> 8);
    memcpy(p + at + 3, v, n);
    return at + 3 + n;
}

int main(void)
{
    struct gps_fix f;

    /* The canonical NMEA example sentences. */
    const char *gga = "$GPGGA,123519,4807.038,N,01131.000,E,1,08,0.9,545.4,M,46.9,M,,*47";
    gps_fix_clear(&f, GPS_SRC_NONE);
    CHECK(gps_nmea_parse(gga, strlen(gga), &f) == 1);
    CHECK(f.valid & GPS_V_LATLON);
    CHECK(f.lat_udeg == 48117300);              /* 48 + 7.038/60 */
    CHECK(f.lon_udeg == 11516666);              /* 11 + 31/60, truncated */
    CHECK(f.sats_used == 8 && f.quality == 1 && f.hdop_x10 == 9);
    CHECK(f.alt_cm == 54540);
    CHECK(f.valid & GPS_V_TOD);
    CHECK(f.utc_ms == (12u * 3600 + 35 * 60 + 19) * 1000u);

    const char *rmc = "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A";
    CHECK(gps_nmea_parse(rmc, strlen(rmc), &f) == 1);
    CHECK(f.speed_cms == 1152);                 /* 22.4 kn = 11.52 m/s */
    CHECK(f.heading_cdeg == 8440);
    CHECK(f.valid & GPS_V_UTC);                 /* date present: 1994-03-23 */
    CHECK(f.utc_ms > 764000000000ULL && f.utc_ms < 765000000000ULL);

    /* Southern/western hemispheres, GN talker, CRLF. */
    char buf[128];
    const char *body = "GNGGA,000000,3345.000,S,15112.000,W,1,05,1.0,10.0,M,,M,,";
    unsigned sum = 0;
    for (const char *p = body; *p; p++) sum ^= (uint8_t)*p;
    snprintf(buf, sizeof buf, "$%s*%02X\r\n", body, sum);
    gps_fix_clear(&f, GPS_SRC_NONE);
    CHECK(gps_nmea_parse(buf, strlen(buf), &f) == 1);
    CHECK(f.lat_udeg == -33750000 && f.lon_udeg == -151200000);

    /* Quality 0: no position, but sats/time still land. Bad checksum: -1. */
    const char *g0 = "GPGGA,123519,,,,,0,00,,,M,,M,,";
    sum = 0;
    for (const char *p = g0; *p; p++) sum ^= (uint8_t)*p;
    snprintf(buf, sizeof buf, "$%s*%02X", g0, sum);
    gps_fix_clear(&f, GPS_SRC_NONE);
    CHECK(gps_nmea_parse(buf, strlen(buf), &f) == 1);
    CHECK(!(f.valid & GPS_V_LATLON) && f.quality == 0);
    snprintf(buf, sizeof buf, "$%s*%02X", g0, sum ^ 1);
    CHECK(gps_nmea_parse(buf, strlen(buf), &f) == -1);
    CHECK(gps_nmea_parse("$GPXXX,1,2,3*53", 15, &f) == 0); /* unknown, valid sum */

    /* GSA used-count + GSV seen-count merge into the same fix. */
    const char *gsa = "GPGSA,A,3,04,05,,09,12,,,,,,,,1.8,1.0,1.5";
    sum = 0;
    for (const char *p = gsa; *p; p++) sum ^= (uint8_t)*p;
    snprintf(buf, sizeof buf, "$%s*%02X", gsa, sum);
    gps_fix_clear(&f, GPS_SRC_NONE);
    CHECK(gps_nmea_parse(buf, strlen(buf), &f) == 1);
    CHECK(f.sats_used == 4 && f.hdop_x10 == 10);
    const char *gsv = "GPGSV,2,1,08,01,40,083,46";
    sum = 0;
    for (const char *p = gsv; *p; p++) sum ^= (uint8_t)*p;
    snprintf(buf, sizeof buf, "$%s*%02X", gsv, sum);
    CHECK(gps_nmea_parse(buf, strlen(buf), &f) == 1 && f.sats_seen == 8);

    /* QMI LOC position report built to the documented TLV layout. */
    uint8_t t[256];
    uint32_t at = 0, zero = 0;
    double lat = 31.2304, lon = 121.4737;
    float hacc = 5.5f, speed = 2.5f, alt = 12.0f, hdg = 90.0f;
    uint64_t utc = 1767225600000ULL;
    at = put_tlv(t, at, 0x01, &zero, 4);
    at = put_tlv(t, at, 0x10, &lat, 8);
    at = put_tlv(t, at, 0x11, &lon, 8);
    at = put_tlv(t, at, 0x12, &hacc, 4);
    at = put_tlv(t, at, 0x15, &speed, 4);
    at = put_tlv(t, at, 0x18, &alt, 4);
    at = put_tlv(t, at, 0x1c, &hdg, 4);
    at = put_tlv(t, at, 0x21, &utc, 8);
    CHECK(gps_qmi_loc_position(t, at, &f) == 1);
    CHECK(near(f.lat_udeg, 31230400, 2) && near(f.lon_udeg, 121473700, 2));
    CHECK(f.hacc_cm == 550 && f.speed_cms == 250 && f.alt_cm == 1200);
    CHECK(f.heading_cdeg == 9000 && f.utc_ms == utc && f.source == GPS_SRC_QMI_LOC);

    /* Negative coordinates, in-progress status, truncated TLV. */
    lat = -33.75; lon = -151.2;
    at = 0;
    at = put_tlv(t, at, 0x01, &zero, 4);
    at = put_tlv(t, at, 0x10, &lat, 8);
    at = put_tlv(t, at, 0x11, &lon, 8);
    CHECK(gps_qmi_loc_position(t, at, &f) == 1);
    CHECK(near(f.lat_udeg, -33750000, 2) && near(f.lon_udeg, -151200000, 2));
    uint32_t one = 1;
    at = 0;
    at = put_tlv(t, at, 0x01, &one, 4);         /* in progress: no fix */
    at = put_tlv(t, at, 0x10, &lat, 8);
    at = put_tlv(t, at, 0x11, &lon, 8);
    CHECK(gps_qmi_loc_position(t, at, &f) == 0 && !(f.valid & GPS_V_LATLON));
    CHECK(gps_qmi_loc_position(t, at - 3, &f) == 0);   /* cut short */

    /* Satellite report. */
    uint8_t cnt = 0;
    at = put_tlv(t, 0, 0x10, "\x09\x00", 2);
    CHECK(gps_qmi_loc_sats(t, at, &cnt) == 1 && cnt == 9);
    CHECK(gps_qmi_loc_sats(t, 2, &cnt) == 0);

    /* Dead reckoning: due east at 10 m/s for 10 s from the equator
     * is 100 m, about 899 microdegrees of longitude. */
    gps_fix_clear(&f, GPS_SRC_QMI_LOC);
    f.lat_udeg = 0; f.lon_udeg = 0;
    f.heading_cdeg = 9000; f.speed_cms = 1000; f.hacc_cm = 500;
    f.valid = GPS_V_LATLON | GPS_V_HEADING | GPS_V_SPEED | GPS_V_HACC | GPS_V_UTC;
    f.utc_ms = 1000000;
    struct gps_fix out;
    CHECK(gps_dead_reckon(&f, 10000, &out) == 1);
    CHECK(out.lat_udeg == 0 && near(out.lon_udeg, 899, 5));
    CHECK(out.estimated && out.source == GPS_SRC_ESTIMATE);
    CHECK(out.hacc_cm > 500 && out.utc_ms == 1010000);
    CHECK(gps_dead_reckon(&f, 120001, &out) == 0);     /* too stale */
    f.valid &= ~GPS_V_HEADING;
    CHECK(gps_dead_reckon(&f, 1000, &out) == 0);       /* no heading */
    f.valid |= GPS_V_HEADING;

    /* Fusion placeholder: still holds, moving reckons, stale refuses. */
    struct gps_fusion g;
    gps_fusion_init(&g);
    CHECK(gps_fusion_now(&g, 1000000, NULL, &out) == 0);
    gps_fusion_fix(&g, &f);
    const int32_t still[3] = { 0, 0, 65536 };           /* 1 g on z */
    CHECK(gps_fusion_now(&g, 1030000, still, &out) == 1);
    CHECK(out.lon_udeg == 0 && out.estimated);          /* held, not drifted */
    const int32_t moving[3] = { 65536, 65536, 65536 };  /* ~1.73 g */
    CHECK(gps_fusion_now(&g, 1010000, moving, &out) == 1);
    CHECK(near(out.lon_udeg, 899, 5));
    CHECK(gps_fusion_now(&g, 1000000 + 200000, moving, &out) == 0);

    /* Usability gate. */
    CHECK(gps_fix_usable(&f, 1005000, 10000, 1000) == 1);
    CHECK(gps_fix_usable(&f, 1020000, 10000, 1000) == 0);   /* stale */
    CHECK(gps_fix_usable(&f, 1005000, 10000, 100) == 0);    /* too vague */

    printf("test_gpscore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
