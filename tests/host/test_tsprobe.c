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
    int have_ft, have_mxt;
    uint8_t ft_name[TS_FT_NAME_LEN];
    uint8_t ft_fw[2], ft_model, ft_report[3];
    uint8_t mxt_info[7 + 6 * 8 + 3];
    unsigned mxt_info_len;
    uint8_t mxt_range[4];   /* T9 range reply */
};

static int fake_i2c(void *ctx, uint8_t addr, const uint8_t *w, unsigned wlen,
                    uint8_t *r, unsigned rlen)
{
    struct fake *f = ctx;
    if (addr == TS_FT_ADDR && f->have_ft && wlen == 1) {
        if (w[0] == TS_FT_REG_NAME && rlen == TS_FT_NAME_LEN)
            memcpy(r, f->ft_name, rlen);
        else if (w[0] == TS_FT_REG_FW_ID && rlen == 2)
            memcpy(r, f->ft_fw, rlen);
        else if (w[0] == TS_FT_REG_MODEL && rlen == 1)
            r[0] = f->ft_model;
        else if (w[0] == TS_FT_REG_REPORT && rlen == 3)
            memcpy(r, f->ft_report, rlen);
        else
            return -1;
        return 0;
    }
    if ((addr == TS_MXT_ADDR_LO || addr == TS_MXT_ADDR_HI) && f->have_mxt && wlen == 2) {
        unsigned reg = w[0] | w[1] << 8;
        if (reg + rlen <= f->mxt_info_len) {
            memcpy(r, f->mxt_info + reg, rlen);
            return 0;
        }
        if (rlen == 4) {   /* T9 range */
            memcpy(r, f->mxt_range, 4);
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
    /* range 719 x 1279 */
    f->mxt_range[0] = 719 & 0xff; f->mxt_range[1] = 719 >> 8;
    f->mxt_range[2] = 1279 & 0xff; f->mxt_range[3] = 1279 >> 8;
}

static void test_probe_focaltech_generic(void)
{
    struct fake f = { .have_ft = 1, .ft_model = 0x64 };
    memcpy(f.ft_name, "\x00\x00FT6436", 8);
    f.ft_fw[0] = 0x12; f.ft_fw[1] = 0x34;
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.vendor, TS_VENDOR_FOCALTECH);
    EQ(id.i2c_addr, 0x38);
    EQ(id.ft_fw, TS_FT_GENERIC);
    EQ(id.ft_model, 0x64);
    EQ(id.ft_fw_id[0], 0x12);
    EQ(id.slots, 5);
    EQ(id.max_x, 719);
    EQ(id.max_y, 1279);
}

static void test_probe_focaltech_m06(void)
{
    struct fake f = { .have_ft = 1 };
    memcpy(f.ft_name, "\x01" "EP0570M06", 10);   /* marker at +1 */
    struct ts_identity id;
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.ft_fw, TS_FT_M06);
    memcpy(f.ft_name, "EP0700M12", 9);        /* marker at +0 */
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), 0);
    EQ(id.ft_fw, TS_FT_M12);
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
    f.have_mxt = 1;
    build_mxt(&f, 0xa2, 0x07);
    EQ(ts_probe(fake_i2c, &f, &ts_board_redmi2, &id), -2);
    /* FT ACKs but report count is impossible: not trusted. */
    struct fake g = { .have_ft = 1, .ft_model = 0x64 };
    g.ft_report[2] = 9;
    EQ(ts_probe(fake_i2c, &g, &ts_board_redmi2, &id), -1);
}

static void test_ft_contacts(void)
{
    uint8_t buf[TS_FT_REPORT_LEN] = { 0 };
    buf[2] = 2;
    /* slot 0 contact at 100,200; slot 1 down at 300,400 */
    buf[3] = (2 << 6) | (100 >> 8); buf[4] = 100 & 0xff;
    buf[5] = (0 << 4) | (200 >> 8); buf[6] = 200 & 0xff;
    buf[7] = 80; buf[8] = 5 << 4;
    buf[9] = (0 << 6) | (300 >> 8); buf[10] = 300 & 0xff;
    buf[11] = (1 << 4) | (400 >> 8); buf[12] = 400 & 0xff;
    /* slot 2 up: not emitted; slots 3-4 unused (reserved) */
    buf[15] = 1 << 6; buf[17] = 2 << 4;
    buf[21] = 3 << 6; buf[27] = 3 << 6;
    struct ts_contact c[TS_MAX_CONTACTS];
    EQ(ts_ft_contacts(TS_FT_GENERIC, buf, sizeof(buf), c, TS_MAX_CONTACTS), 2);
    EQ(c[0].slot, 0); EQ(c[0].x, 100); EQ(c[0].y, 200); EQ(c[0].z, 80); EQ(c[0].w, 5);
    EQ(c[1].slot, 1); EQ(c[1].x, 300); EQ(c[1].y, 400);
    buf[2] = 6;
    EQ(ts_ft_contacts(TS_FT_GENERIC, buf, sizeof(buf), c, TS_MAX_CONTACTS), -1);
    /* Evervision swaps axes. */
    buf[2] = 1;
    EQ(ts_ft_contacts(TS_FT_EV, buf, sizeof(buf), c, TS_MAX_CONTACTS), 2);
    EQ(c[0].x, 200); EQ(c[0].y, 100);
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
    EQ(ts_ft_contacts(TS_FT_M06, buf, sizeof(buf), c, TS_MAX_CONTACTS), 1);
    EQ(c[0].slot, 3); EQ(c[0].x, 50); EQ(c[0].y, 60);
    buf[6] ^= 1;
    EQ(ts_ft_contacts(TS_FT_M06, buf, sizeof(buf), c, TS_MAX_CONTACTS), -1);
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
    /* Same again: no change. Release: clears. Other rid: ignored. */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 0);
    msg[1] = 0xa0;   /* DETECT|RELEASE */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 1);
    EQ(down[0], 0);
    msg[0] = 1;      /* T6 */
    EQ(ts_mxt_message(&id, msg, sizeof(msg), slots, 10, down), 0);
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
    if (failures) {
        fprintf(stderr, "test_tsprobe: %d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("test_tsprobe: %d checks ok\n", checks);
    return 0;
}
