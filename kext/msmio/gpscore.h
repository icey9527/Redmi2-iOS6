/*
 * GPS fix handling without a kernel or hardware dependency
 * (tests/host/test_gpscore.c): NMEA sentences, the QMI LOC position
 * report, and a dead-reckoning placeholder. Integer only -- the kext
 * is soft-float and a fix is a few numbers, not a math library.
 *
 * Honest state (2027-01-01): GPS itself runs on the modem, so every
 * real fix depends on feat/modem-20270101 bringing the modem up and
 * QMI service 16 (LOC) answering. Nothing here has run on the phone.
 * This file is the part that can be built and tested without the
 * modem: once LOC indications arrive, kext/msmio/modem.c decodes them
 * through gps_qmi_loc_position() and logs counts/accuracy buckets
 * only -- never coordinates. Getting a fix into locationd/
 * CoreLocation is still open (docs/GPS-PLAN.md).
 */
#ifndef SURNIA_GPSCORE_H
#define SURNIA_GPSCORE_H

#include <stdint.h>

enum { GPS_SRC_NONE = 0, GPS_SRC_NMEA, GPS_SRC_QMI_LOC, GPS_SRC_ESTIMATE };

enum {
    GPS_V_LATLON  = 1u << 0,
    GPS_V_ALT     = 1u << 1,
    GPS_V_HACC    = 1u << 2,    /* horizontal accuracy, cm */
    GPS_V_SPEED   = 1u << 3,
    GPS_V_HEADING = 1u << 4,
    GPS_V_UTC     = 1u << 5,    /* full UTC epoch ms */
    GPS_V_TOD     = 1u << 6,    /* time of day only, ms (GGA) */
    GPS_V_SATS    = 1u << 7,
    GPS_V_HDOP    = 1u << 8,
};

struct gps_fix {
    int32_t lat_udeg;           /* microdegrees, +N */
    int32_t lon_udeg;           /* microdegrees, +E */
    int32_t alt_cm;             /* above mean sea level */
    uint32_t hacc_cm;
    uint32_t speed_cms;
    int32_t heading_cdeg;       /* centidegrees true, -1 unknown */
    uint64_t utc_ms;            /* epoch ms, or ms of day with GPS_V_TOD */
    uint16_t hdop_x10;
    uint8_t sats_used;
    uint8_t sats_seen;
    uint8_t quality;            /* NMEA GGA quality; 0 = no fix */
    uint8_t source;             /* GPS_SRC_* */
    uint8_t estimated;          /* dead-reckoned, not measured */
    uint32_t valid;             /* GPS_V_* */
};

void gps_fix_clear(struct gps_fix *f, uint8_t source);

/* One NMEA sentence ($GPGGA/$GNRMC/$GPGSA/$GPGSV and friends, checksum
 * required). Returns 1 if the sentence was understood and f updated
 * (a quality-0 GGA updates sats/time but sets no GPS_V_LATLON), 0 for
 * a sentence we do not use, -1 for bad checksum/format. f is merged
 * into, not cleared, so GGA+RMC+GSA can build one fix; clear it first
 * for a fresh epoch. */
int gps_nmea_parse(const char *line, uint32_t len, struct gps_fix *f);

/* QMI LOC position-report indication payload (the TLVs after the QMI
 * header). TLV 0x01 session status (0 = success) and 0x10 latitude
 * (double, degrees) are the pair kext/msmio/modem.c already keyed on;
 * the rest follow the standard QMI LOC layout (0x11 longitude double,
 * 0x12 horizontal uncertainty float metres, 0x15 speed float m/s,
 * 0x17 altitude WGS84 float, 0x18 altitude MSL float, 0x1c heading
 * float degrees, 0x21 UTC timestamp u64 ms). UNVERIFIED on this
 * modem: a field is only taken when its TLV length matches exactly,
 * unknown TLVs are ignored, and a non-zero session status yields no
 * fix. Returns 1 with GPS_V_LATLON set, else 0. */
int gps_qmi_loc_position(const uint8_t *tlv, uint32_t len, struct gps_fix *f);

/* QMI LOC satellite-report indication: TLV 0x10, first byte the count
 * (as modem.c already read it). 1 and *count set, else 0. */
int gps_qmi_loc_sats(const uint8_t *tlv, uint32_t len, uint8_t *count);

/* Dead reckoning placeholder: extrapolate last by heading/speed for
 * dt_ms. Refuses past 120 s, without lat/lon, or without a heading
 * and speed to go on. The result is marked estimated and its
 * accuracy is grown, never shrunk. This is not sensor fusion: there
 * is no gyro/compass heading source wired in yet (docs/GPS-PLAN.md),
 * only the accelerometer (sens_accel, g in 16.16). */
int gps_dead_reckon(const struct gps_fix *last, uint32_t dt_ms,
                    struct gps_fix *out);

/* Fusion placeholder state: the last measured fix plus a still/moving
 * gate from the accelerometer. While still (|a| near 1 g) a stale fix
 * is held as-is instead of drifting; while moving, gps_dead_reckon
 * carries it for at most 120 s. A real filter replaces this once a
 * heading source exists; the interface is the point. */
struct gps_fusion {
    struct gps_fix last;        /* last measured fix */
    uint64_t last_utc_ms;
    uint8_t have_fix;
    uint8_t still;
};

void gps_fusion_init(struct gps_fusion *g);
void gps_fusion_fix(struct gps_fusion *g, const struct gps_fix *fix);
/* accel_g16: g in 16.16 per axis (sens_accel's units), or NULL.
 * Writes the best current estimate to out; 1 if there is one. */
int gps_fusion_now(struct gps_fusion *g, uint64_t now_utc_ms,
                   const int32_t accel_g16[3], struct gps_fix *out);

/* A fix a location consumer may use: measured or estimated, fresh
 * enough, accurate enough. max_hacc_cm 0 = no accuracy limit. */
int gps_fix_usable(const struct gps_fix *f, uint64_t now_utc_ms,
                   uint32_t max_age_ms, uint32_t max_hacc_cm);

#endif
