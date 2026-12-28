/*
 * Host tests for kext/msmfb/tsprobe.c: FocalTech/Atmel
 * identification dispatch and report parsing, over a fake I2C bus.
 * No hardware: the fake answers exactly the registers the probe
 * reads, so a green run proves the dispatch logic, not a panel.
 */
#include <stdio.h>
#include <string.h>

#include "tsprobe.h"

static int checks, failures;

#define EQ(a, b)                                                                     \
    do {                                                                             \
        long long a_ = (long long)(a), b_ = (long long)(b);                          \
        checks++;                                                                    \
        if (a_ != b_) {                                                              \
            failures++;                                                              \
            fprintf(stderr, "%s:%d: %s = %lld, expected %lld\n", __FILE__, __LINE__, #a, a_, b_); \
        }                                                                            \
    } while (0)

/* Fake bus: one FT part and/or one maXTouch part, register files. */
struct fake {
    int have_ft, have_mxt, have_mxt_both;
    uint8_t ft_name[TS_FT_NAME_LEN];
    uint8_t ft_fw[2], ft_chip, ft_vendor, ft_report[3];
    uint8_t mxt_addr;       /* the one address the part answers */
    uint8_t mxt_info[7 + 6 * 8 + 3];
    unsigned mxt_info_len;
    uint8_t mxt_range[4];   /* range reply, x then y LE16 */
    uint8_t mxt_orient;     /* T9 orient byte (+9) */
    uint8_t mxt_cfg;        /* T100 CFG1 byte (+1) */
    uint8_t mxt_tchaux;     /* T100 TCHAUX byte (+3) */
    int mxt_fail_cfg;       /* touch-object config reads fail */
};

static int fake_i2c(void *ctx, uint8_t addr, const uint8_t *w, unsigned wlen,
                    uint8_t *r, unsigned rlen)
{
    struct fake *f = ctx;
    if (addr == TS_FT_ADDR && f->have_ft && wlen == 1) {
        if (w[0] == TS_FT_REG_NAME && rlen == TS_FT_NAME_LEN)
            memcpy(r, f->ft_name, rlen);
        else if (w[0] == TS_FT_REG_CHIP_ID && rlen == 1)
            r[0] = f->ft_chip;
        else if (w[0] == TS_FT_REG_FW_ID && rlen == 2)
            memcpy(r, f->ft_fw, rlen);
        else if (w[0] == TS_FT_REG_VENDOR && rlen == 1)
            r[0] = f->ft_vendor;
        else if (w[0] == TS_FT_REG_REPORT && rlen == 3)
            memcpy(r, f->ft_report, rlen);
        else
            return -1;
        return 0;
    }
    if (f->have_mxt && wlen == 2 &&
        (addr == f->mxt_addr || (f->have_mxt_both &&
                                 (addr == TS_MXT_ADDR_LO || addr == TS_MXT_ADDR_HI)))) {
        unsigned reg = w[0] | w[1] << 8;
        if (reg + rlen <= f->mxt_info_len) {
            memcpy(r, f->mxt_info + reg, rlen);
            return 0;
        }
        /* Touch object at 0x120 in the blocks built below. */
        unsigned off = reg - 0x120;
        if (f->mxt_fail_cfg)
            return -1;
        if (rlen == 4 && off == 18) {          /* T9 range */
            memcpy(r, f->mxt_range, 4);
            return 0;
        }
        if (rlen == 2 && off == 13) {          /* T100 xrange */
            memcpy(r, f->mxt_range, 2);
            return 0;
        }
        if (rlen == 2 && off == 24) {          /* T100 yrange */
            memcpy(r, f->mxt_range + 2, 2);
            return 0;
        }
        if (rlen == 1 && off == 9) {           /* T9 orient */
            r[0] = f->mxt_orient;
            return 0;
        }
        if (rlen == 1 && off == 1) {           /* T100 CFG1 */
            r[0] = f->mxt_cfg;
            return 0;
        }
        if (rlen == 1 && off == 3) {           /* T100 TCHAUX */
            r[0] = f->mxt_tchaux;
            return 0;
        }
        return -1;
    }
    return -1;   /* NACK */
}

/* Builds an info block: T5 (addr 0x100, size 10), T6 (0x110,
 * 6, 1 rid), T9 (0x120, 35, 10 rids). Report ids: T6 = 1,
 * T9 = 2..11. CRC24 appended. */
static void build_mxt(struct fake *f, uint8_t family, uint8_t variant)
{
    uint8_t *b = f->mxt_info;
    memset(b, 0, sizeof(f->mxt_info));
    b[0] = family; b[1] = variant; b[2] = 0x21; b[3] = 0x05;
    b[4] = 14; b[5] = 24; b[6] = 3;
    uint8_t objs[3][6] = {
        { 5, 0x00, 0x01, 9, 0, 0 },
        { 6, 0x10, 0x01, 5, 0, 1 },
        { 9, 0x20, 0x01, 34, 0, 10 },
    };
    memcpy(b + 7, objs, sizeof(objs));
    unsigned n = 7 + sizeof(objs);
    uint32_t crc = ts_mxt_crc24(b, n);
    b[n] = crc; b[n + 1] = crc >> 8; b[n + 2] = crc >> 16;
    f->mxt_info_len = n + 3;
    if (!f->mxt_addr)
        f->mxt_addr = TS_MXT_ADDR_LO;
    /* range 719 x 1279 */
    f->mxt_range[0] = 719 & 0xff; f->mxt_range[1] = 719 >> 8;
    f->mxt_range[2] = 1279 & 0xff; f->mxt_range[3] = 1279 >> 8;
}

/* Same block with a T100 (12 report ids: 2 reserved + 10 slots)
 * in place of the T9. */
static void build_mxt_t100(struct fake *f)
{
    build_mxt(f, 0xa2, 0x07);
    uint8_t *b = f->mxt_info;
    b[7 + 12] = 100;      /* third object type */
    b[7 + 12 + 5] = 12;   /* its report ids */
    unsigned n = 7 + 18;
    uint32_t crc = ts_mxt_crc24(b, n);
    b[n] = crc; b[n + 1] = crc >> 8; b[n + 2] = crc >> 16;
}

/* Recompute the info-block CRC after mutating an object byte, so
 * a rejection below is the validation under test, not the CRC. */
static void recrc(struct fake *f)
{
    uint8_t *b = f->mxt_info;
    unsigned n = 7 + 6 * b[6];
    uint32_t crc = ts_mxt_crc24(b, n);
    b[n] = crc; b[n + 1] = crc >> 8; b[n + 2] = crc >> 16;
}

static void test_probe_focaltech_generic(void)
{
    /* FT6436: chip id 0x36 at 0xa3, vendor id at 0xa8. Vendor
     * 0x11 and 0x59 are EDT M09/Evervision model values; on this
     * chip they must not select those families (or swap axes). */
    struct fake f = { .have_ft = 1, .ft_chip = 0x36, .ft_vendor = 0x11 };
    memcpy(f.ft_name, "\x00\x00" "FT6436", 8);
    f.ft_fw[0] = 0x12; f.ft_fw[1] = 0x34;
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.vendor, TS_VENDOR_FOCALTECH);
    EQ(id.i2c_addr, 0x38);
    EQ(id.ft_fw, TS_FT_GENERIC);
    EQ(id.ft_chip_id, 0x36);
    EQ(id.ft_vendor_id, 0x11);
    EQ(id.ft_fw_id[0], 0x12);
    EQ(id.slots, 10);
    EQ(id.max_x, 719);
    EQ(id.max_y, 1279);
    EQ(memcmp(id.ft_name, "..FT6436", 8), 0);
    EQ(ts_ft_report_len(TS_FT_GENERIC), 63);
    EQ(ts_ft_report_len(TS_FT_M09), 33);
    EQ(ts_ft_report_len(TS_FT_M06), 26);
    f.ft_vendor = 0x59;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.ft_fw, TS_FT_GENERIC);
    /* A non-FT6X36 chip still goes through the EDT model table. */
    f.ft_chip = 0x06;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.ft_fw, TS_FT_EV);
    EQ(id.slots, 10);
}

static void test_probe_focaltech_m06(void)
{
    struct fake f = { .have_ft = 1 };
    memcpy(f.ft_name, "\x01" "EP0570M06", 10);   /* marker at +1 */
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.ft_fw, TS_FT_M06);
    EQ(id.slots, 5);
    memcpy(f.ft_name, "EP0700M12", 9);        /* marker at +0 */
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.ft_fw, TS_FT_M12);
    EQ(id.slots, 5);
    EQ(ts_ft_classify_model(0x35), TS_FT_M09);
    EQ(ts_ft_classify_model(0x59), TS_FT_EV);
}

static void test_probe_atmel(void)
{
    struct fake f = { .have_mxt = 1 };
    build_mxt(&f, 0xa2, 0x07);
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.vendor, TS_VENDOR_ATMEL_MXT);
    EQ(id.i2c_addr, 0x4a);
    EQ(id.mxt_family, 0xa2);
    EQ(id.mxt_variant, 0x07);
    EQ(id.mxt_touch_obj, 9);
    EQ(id.mxt_t5_addr, 0x100);
    EQ(id.mxt_msg_size, 9);   /* size 10 minus CRC byte */
    EQ(id.mxt_rid_min, 2);
    EQ(id.mxt_rid_max, 11);
    EQ(id.slots, 10);
    EQ(id.max_x, 719);
    EQ(id.max_y, 1279);
    /* CRC24 pinned to a vector computed from atmel_mxt_ts.c, not
     * from ts_mxt_crc24 itself: the block above checksums to
     * 0x39fc16, stored little-endian. Odd length pads with 0. */
    EQ(ts_mxt_crc24(f.mxt_info, 7 + 18), 0x39fc16);
    EQ(f.mxt_info[25], 0x16);
    EQ(f.mxt_info[26], 0xfc);
    EQ(f.mxt_info[27], 0x39);
    EQ(ts_mxt_crc24((const uint8_t[]){ 1, 2, 3 }, 3), 0x401);
    /* Orient xy-switch: the device swaps axes, so the maxima
     * swap to match its reports. */
    f.mxt_orient = 1;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.mxt_xy_switch, 1);
    EQ(id.max_x, 1279);
    EQ(id.max_y, 719);
    f.mxt_orient = 0;
    /* Corrupt one object byte: CRC must reject it. */
    f.mxt_info[10] ^= 0xff;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), -1);
}

static void test_probe_none_and_both(void)
{
    struct fake f = { 0 };
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), -1);
    f.have_ft = 1;
    f.ft_chip = 0x36;
    f.have_mxt = 1;
    build_mxt(&f, 0xa2, 0x07);
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), -2);
    /* A blank FT responder (chip id 0) is not identification: alone
     * it is "none", and next to a real Atmel it is not "both". */
    struct fake blank = { .have_ft = 1 };
    EQ(ts_probe(fake_i2c, &blank, &ts_board_redmi2, &id), -1);
    blank.have_mxt = 1;
    build_mxt(&blank, 0xa2, 0x07);
    EQ(ts_probe(fake_i2c, &blank, &ts_board_redmi2, &id), 0);
    EQ(id.vendor, TS_VENDOR_ATMEL_MXT);
    /* Identified but unconfigured/unreadable Atmel: -3, not ready
     * and not "none". */
    struct fake unconf = { .have_mxt = 1 };
    build_mxt(&unconf, 0xa2, 0x07);
    memset(unconf.mxt_range, 0, sizeof(unconf.mxt_range));
    EQ(ts_probe(fake_i2c, &unconf, &ts_board_redmi2, &id), -3);
    struct fake cfgfail = { .have_mxt = 1, .mxt_fail_cfg = 1 };
    build_mxt(&cfgfail, 0xa2, 0x07);
    EQ(ts_probe(fake_i2c, &cfgfail, &ts_board_redmi2, &id), -3);
    /* CRC-valid but impossible object tables are rejected: T100
     * too small for its yrange, T5 with two instances, T5 payload
     * shorter than a T9 message. */
    struct fake small = { .have_mxt = 1 };
    build_mxt_t100(&small);
    small.mxt_info[7 + 12 + 3] = 22;   /* T100 size 23 < 26 */
    recrc(&small);
    EQ(ts_probe(fake_i2c, &small, &ts_board_redmi2, &id), -1);
    struct fake t5x2 = { .have_mxt = 1 };
    build_mxt(&t5x2, 0xa2, 0x07);
    t5x2.mxt_info[7 + 4] = 1;          /* T5 instances 2 */
    recrc(&t5x2);
    EQ(ts_probe(fake_i2c, &t5x2, &ts_board_redmi2, &id), -1);
    struct fake t5short = { .have_mxt = 1 };
    build_mxt(&t5short, 0xa2, 0x07);
    t5short.mxt_info[7 + 3] = 6;       /* T5 size 7, payload 6 < 7 */
    recrc(&t5short);
    EQ(ts_probe(fake_i2c, &t5short, &ts_board_redmi2, &id), -1);
    /* FT ACKs but report count is impossible: not trusted. */
    struct fake g = { .have_ft = 1, .ft_chip = 0x36, .ft_vendor = 0x64 };
    g.ft_report[2] = 11;
    EQ(ts_probe(fake_i2c, &g, &ts_board_redmi2, &id), -1);
    /* Atmel answering at both addresses is also "both". */
    struct fake h = { .have_mxt = 1, .have_mxt_both = 1 };
    build_mxt(&h, 0xa2, 0x07);
    EQ(ts_probe(fake_i2c, &h, &ts_board_redmi2, &id), -2);
    /* ...while the high address alone is a valid Atmel unit. */
    h.have_mxt_both = 0;
    h.mxt_addr = TS_MXT_ADDR_HI;
    EQ(ts_probe(fake_i2c, &h, &ts_board_redmi2, &id), 0);
    EQ(id.i2c_addr, 0x4b);
}

static void test_ft_contacts(void)
{
    uint8_t buf[TS_FT_REPORT_LEN] = { 0 };
    buf[2] = 3;
    /* slot 0 contact at 100,200; slot 1 down at 300,400 */
    buf[3] = (2 << 6) | (100 >> 8); buf[4] = 100 & 0xff;
    buf[5] = (0 << 4) | (200 >> 8); buf[6] = 200 & 0xff;
    buf[7] = 80; buf[8] = 5 << 4;
    buf[9] = (0 << 6) | (300 >> 8); buf[10] = 300 & 0xff;
    buf[11] = (1 << 4) | (400 >> 8); buf[12] = 400 & 0xff;
    /* slot 2 up: not emitted. Slots 3-8 unused: half marked
     * reserved, half left all-zero; neither may phantom. Slot 9
     * contact at 700,1200: the generic report carries ten. */
    buf[15] = 1 << 6; buf[17] = 2 << 4;
    for (unsigned k = 3; k < 6; k++)
        buf[3 + k * 6] = 3 << 6;
    buf[3 + 9 * 6] = (2 << 6) | (700 >> 8); buf[3 + 9 * 6 + 1] = 700 & 0xff;
    buf[3 + 9 * 6 + 2] = (9 << 4) | (1200 >> 8); buf[3 + 9 * 6 + 3] = 1200 & 0xff;
    struct ts_contact c[TS_MAX_CONTACTS];
    EQ(ts_ft_contacts(TS_FT_GENERIC, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), 3);
    EQ(c[0].slot, 0); EQ(c[0].x, 100); EQ(c[0].y, 200); EQ(c[0].z, 80); EQ(c[0].w, 5);
    EQ(c[1].slot, 1); EQ(c[1].x, 300); EQ(c[1].y, 400);
    EQ(c[2].slot, 9); EQ(c[2].x, 700); EQ(c[2].y, 1200);
    /* Button strip below the panel (y to 1400) is not a finger. */
    buf[3 + 9 * 6 + 2] = (9 << 4) | (1350 >> 8); buf[3 + 9 * 6 + 3] = 1350 & 0xff;
    EQ(ts_ft_contacts(TS_FT_GENERIC, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), 2);
    buf[2] = 11;
    EQ(ts_ft_contacts(TS_FT_GENERIC, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), -1);
    buf[2] = 0;
    EQ(ts_ft_contacts(TS_FT_GENERIC, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), 0);
    EQ(ts_ft_contacts(TS_FT_UNKNOWN, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), -1);
    /* Evervision swaps axes. */
    buf[2] = 2;
    EQ(ts_ft_contacts(TS_FT_EV, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), 2);
    EQ(c[0].x, 200); EQ(c[0].y, 100);
    /* TD_STATUS bounds the active set: count 1 with a second stale
     * CONTACT is one finger, and a button-strip record consumes
     * its id so a stale in-panel record for it cannot phantom. */
    uint8_t cap[TS_FT_REPORT_LEN] = { 0 };
    cap[2] = 1;
    cap[3] = 2 << 6; cap[4] = 100; cap[6] = 100;
    cap[9] = 2 << 6; cap[10] = 50; cap[11] = 1 << 4; cap[12] = 60;
    EQ(ts_ft_contacts(TS_FT_GENERIC, cap, sizeof(cap), 719, 1279, c, TS_MAX_CONTACTS), 1);
    cap[2] = 2;
    cap[3] = 2 << 6; cap[4] = 100;
    cap[5] = (3 << 4) | (1350 >> 8); cap[6] = 1350 & 0xff;
    cap[9] = 2 << 6; cap[10] = 50; cap[11] = 3 << 4; cap[12] = 60;
    EQ(ts_ft_contacts(TS_FT_GENERIC, cap, sizeof(cap), 719, 1279, c, TS_MAX_CONTACTS), 0);
}

static void test_ft_m06(void)
{
    uint8_t buf[TS_FT_M06_LEN] = { 0xaa, 0xaa, TS_FT_M06_LEN };
    buf[5] = (2 << 6) | (50 >> 8); buf[6] = 50;
    buf[7] = (3 << 4) | (60 >> 8); buf[8] = 60;
    buf[9] = 0 << 6; buf[11] = 4 << 4;   /* M06 down: skipped */
    uint8_t crc = 0;
    for (unsigned i = 0; i < TS_FT_M06_LEN - 1; i++)
        crc ^= buf[i];
    buf[TS_FT_M06_LEN - 1] = crc;
    struct ts_contact c[TS_MAX_CONTACTS];
    EQ(ts_ft_contacts(TS_FT_M06, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), 1);
    EQ(c[0].slot, 3); EQ(c[0].x, 50); EQ(c[0].y, 60);
    buf[6] ^= 1;
    EQ(ts_ft_contacts(TS_FT_M06, buf, sizeof(buf), 719, 1279, c, TS_MAX_CONTACTS), -1);
}

static void test_mxt_message(void)
{
    struct fake f = { .have_mxt = 1 };
    build_mxt(&f, 0xa2, 0x07);
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    struct ts_contact slots[10] = { { 0 } };
    uint8_t down[10] = { 0 };
    /* T9 rid 2 = slot 0, DETECT|PRESS, x=719 y=1279 (12-bit) */
    uint8_t msg[9] = { 2, 0xc0, 0, 0, 0, 7, 90, 0, 0 };
    /* The parser rebuilds 12-bit then shifts when range < 1024
     * only for x here (719); y range 1279 keeps 12 bits. Encode
     * accordingly: x12 = 719 << 2, y12 = 1279. */
    msg[2] = (719 << 2) >> 4; msg[3] = 1279 >> 4;
    msg[4] = (((719 << 2) & 0xf) << 4) | (1279 & 0xf);
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(down[0], 1); EQ(slots[0].x, 719); EQ(slots[0].y, 1279);
    EQ(slots[0].w, 7); EQ(slots[0].z, 90);
    /* Same again: no change. An amplitude-only change is a
     * change. DETECT|RELEASE|PRESS is a merged
     * release-then-repress: still down, reported as a restart
     * (2). A release message clears DETECT. Other rid: ignored. */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 0);
    msg[6] = 91;
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(slots[0].z, 91);
    msg[1] = 0xe0;
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 2);
    EQ(down[0], 1);
    msg[1] = 0x20;   /* RELEASE, no DETECT */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(down[0], 0);
    msg[0] = 1;      /* T6 */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 0);
}

static void test_mxt_t100(void)
{
    struct fake f = { .have_mxt = 1, .mxt_tchaux = 0x06 };  /* ampl+area */
    build_mxt_t100(&f);
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.mxt_touch_obj, 100);
    EQ(id.mxt_rid_min, 2);
    EQ(id.mxt_rid_max, 13);
    EQ(id.slots, 10);
    EQ(id.max_x, 719);
    EQ(id.max_y, 1279);
    EQ(id.mxt_aux_ampl, 6);
    EQ(id.mxt_aux_area, 7);
    struct ts_contact slots[10] = { { 0 } };
    uint8_t down[10] = { 0 };
    /* rid 4 = first finger (2 reserved), DETECT|finger, aux bytes */
    uint8_t msg[9] = { 4, 0x90, 100, 0, 200, 0, 55, 9, 0 };
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(down[0], 1); EQ(slots[0].x, 100); EQ(slots[0].y, 200);
    EQ(slots[0].z, 55); EQ(slots[0].w, 9);
    EQ(slots[0].type, TS_FINGER);
    /* Passive stylus is its own type, and the change shows. */
    msg[1] = 0xa0;
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(slots[0].type, TS_STYLUS);
    msg[1] = 0x90;
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    /* Unknown type: ignored, state kept. Hover: not a touch. */
    msg[1] = 0xb0;
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 0);
    EQ(down[0], 1);
    msg[1] = 0xc0;   /* DETECT|hovering */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(down[0], 0);
    /* SCRSTATUS rid: ignored. A read shorter than the declared
     * T5 payload (9) is truncated: malformed, state untouched. */
    msg[0] = 2; msg[1] = 0x90;
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 0);
    msg[0] = 4;
    EQ(ts_mxt_message(&id, msg, 6, slots, 10, down), -1);
    EQ(down[0], 0);
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(down[0], 1);
}

static void test_boards(void)
{
    EQ(ts_board_redmi2.qup_base, 0x078B9000);
    EQ(ts_board_redmi2.sda_gpio, 18);
    EQ(ts_board_redmi2.scl_gpio, 19);
    EQ(ts_board_redmi2.i2c_func, 2);
    EQ(ts_board_redmi2.reset_gpio, 12);
    EQ(ts_board_redmi2.irq_gpio, 13);
    EQ(ts_board_redmi2.vdd_ldo, 17);
    EQ(ts_board_redmi2.iovcc_ldo, 6);
    EQ(ts_board_surnia.qup_base, 0x078B6000);
    EQ(ts_board_surnia.reset_gpio, 20);
    EQ(ts_board_surnia.irq_gpio, 21);
}

int main(void)
{
    test_boards();
    test_probe_focaltech_generic();
    test_probe_focaltech_m06();
    test_probe_atmel();
    test_probe_none_and_both();
    test_ft_contacts();
    test_ft_m06();
    test_mxt_message();
    test_mxt_t100();
    if (failures) {
        fprintf(stderr, "test_tsprobe: %d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("test_tsprobe: %d checks ok\n", checks);
    return 0;
}
