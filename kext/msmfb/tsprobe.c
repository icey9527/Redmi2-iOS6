/*
 * Multi-vendor touchscreen probing and report parsing: see
 * tsprobe.h. Protocol references: Linux edt-ft5x06.c (FocalTech
 * identification and reports), Linux atmel_mxt_ts.c (maXTouch
 * information block, CRC24, T9/T100 messages), the wt86047 driver
 * in icey9527/ios-redmi2-msm8916 xnu/patches 0151-0165 + 0311
 * (Redmi 2 pins, rails, FT identify/report as run on that port),
 * mainline msm8916-wingtech-wt88047.dts (touchscreen@38, IRQ 13,
 * reset 12, L17/L6, 720x1280) and gcc-msm8916.c (QUP5 clocks).
 */
#include "tsprobe.h"

/* GCC offsets are from GCC_BASE 0x01800000 (shim/include/soc.h). */
#define GCC_BASE 0x01800000u

const struct ts_board ts_board_surnia = {
    "surnia", 0x078B6000u, GCC_BASE + 0x03000u, GCC_BASE + 0x03010u,
    6, 7, 3, 20, 21, 16, 3100000u, 0, 0, 540, 960, 10, 200,
};

/* QUP5: cmd_rcgr 0x06000, branch 0x06020 (gcc-msm8916.c
 * blsp1_qup5_i2c_apps_clk_src / gcc_blsp1_qup5_i2c_apps_clk).
 * Reset/boot: downstream focaltech,hard-reset-delay-ms 20 and
 * soft-reset-delay-ms 200; the wt86047 port waits 300 ms after
 * reset release before the first access. Keep the longer wait
 * until a real unit says otherwise. */
const struct ts_board ts_board_redmi2 = {
    "redmi2", 0x078B9000u, GCC_BASE + 0x06000u, GCC_BASE + 0x06020u,
    18, 19, 2, 12, 13, 17, 2850000u, 6, 1800000u, 720, 1280, 20, 300,
};

static void zero(void *p, unsigned n)
{
    uint8_t *b = p;
    for (unsigned i = 0; i < n; i++)
        b[i] = 0;
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | p[1] << 8);
}

/* ---- FocalTech ---- */

static int ft_ep0(const uint8_t *p)
{
    return (p[0] | 0x20u) == 'e' && (p[1] | 0x20u) == 'p' && p[2] == '0';
}

enum ts_ft_fw ts_ft_classify_name(const uint8_t name[TS_FT_NAME_LEN])
{
    if (ft_ep0(name + 1))
        return TS_FT_M06;
    if (ft_ep0(name))
        return TS_FT_M12;
    return TS_FT_UNKNOWN;
}

enum ts_ft_fw ts_ft_classify_model(uint8_t model)
{
    switch (model) {
    case 0x11: case 0x35: case 0x43: case 0x50:
    case 0x57: case 0x70: case 0xa1:
        return TS_FT_M09;
    case 0x59:
        return TS_FT_EV;
    default:
        return TS_FT_GENERIC;
    }
}

int ts_ft_contacts(enum ts_ft_fw fw, const uint8_t *buf, unsigned len,
                   struct ts_contact *out, unsigned max)
{
    int m06 = fw == TS_FT_M06;
    if (!buf || !out || len < (m06 ? TS_FT_M06_LEN : TS_FT_REPORT_LEN))
        return -1;
    if (m06) {
        if (buf[0] != 0xaa || buf[1] != 0xaa || buf[2] != TS_FT_M06_LEN)
            return -1;
        uint8_t crc = 0;
        for (unsigned i = 0; i < TS_FT_M06_LEN - 1; i++)
            crc ^= buf[i];
        if (crc != buf[TS_FT_M06_LEN - 1])
            return -1;
    } else if ((buf[2] & 0x0fu) > TS_FT_MAX_POINTS) {
        return -1;
    }
    /* Every slot is examined, not just buf[2] of them: UP slots
     * trail the active count, and a lift must not be missed.
     * Events: 0 down, 1 up, 2 contact/move, 3 reserved (unused
     * slots are assumed marked reserved; verify on hardware).
     * M06 down
     * carries bogus coordinates (edt-ft5x06.c), so it is skipped
     * and the contact starts at its first contact/move report. */
    unsigned n = 0;
    for (unsigned i = 0; i < TS_FT_MAX_POINTS && n < max; i++) {
        const uint8_t *p = buf + (m06 ? 5 + i * 4 : 3 + i * 6);
        unsigned ev = p[0] >> 6, id = p[2] >> 4;
        if (ev == 3 || ev == 1 || (m06 && ev == 0) || id >= TS_FT_MAX_POINTS)
            continue;
        unsigned x = ((p[0] & 0x0fu) << 8) | p[1];
        unsigned y = ((p[2] & 0x0fu) << 8) | p[3];
        struct ts_contact *c = &out[n++];
        zero(c, sizeof(*c));
        c->slot = (uint8_t)id;
        c->type = TS_FINGER;
        c->x = (uint16_t)(fw == TS_FT_EV ? y : x);
        c->y = (uint16_t)(fw == TS_FT_EV ? x : y);
        if (!m06) {
            c->z = p[4];        /* weight */
            c->w = p[5] >> 4;   /* area */
        }
    }
    return (int)n;
}

static int ft_read(ts_i2c_fn i2c, void *ctx, uint8_t reg, uint8_t *buf, unsigned len)
{
    return i2c(ctx, TS_FT_ADDR, &reg, 1, buf, len);
}

/* 0: a FocalTech part answered and identified; -1: NACK or the
 * answers do not parse as one (not this vendor). */
static int probe_focaltech(ts_i2c_fn i2c, void *ctx, const struct ts_board *board,
                           struct ts_identity *id)
{
    uint8_t name[TS_FT_NAME_LEN];
    if (ft_read(i2c, ctx, TS_FT_REG_NAME, name, sizeof(name)))
        return -1;
    zero(id, sizeof(*id));
    id->vendor = TS_VENDOR_FOCALTECH;
    id->i2c_addr = TS_FT_ADDR;
    for (unsigned i = 0; i < TS_FT_NAME_LEN; i++)
        id->ft_name[i] = name[i] >= 0x20 && name[i] < 0x7f ? (char)name[i] : '.';
    id->ft_fw = ts_ft_classify_name(name);
    if (id->ft_fw == TS_FT_UNKNOWN) {
        if (ft_read(i2c, ctx, TS_FT_REG_FW_ID, id->ft_fw_id, 2) ||
            ft_read(i2c, ctx, TS_FT_REG_MODEL, &id->ft_model, 1))
            return -1;
        id->ft_fw = ts_ft_classify_model(id->ft_model);
        /* A part that ACKs 0xbb/0xa6/0xa8 but returns a report
         * header that cannot be a touch count is not trusted. */
        uint8_t hdr[3];
        if (ft_read(i2c, ctx, TS_FT_REG_REPORT, hdr, sizeof(hdr)) ||
            (hdr[2] & 0x0fu) > TS_FT_MAX_POINTS)
            return -1;
    }
    id->slots = TS_FT_MAX_POINTS;
    /* The controller reports in panel coordinates on this board
     * (touchscreen-size-x/y); hidcore maps 0..max to 0..1, and
     * tsuser.h ranges are inclusive, hence -1. If a unit reports
     * a different range, that shows up as a constant scale error
     * and is recorded per docs/REDMI2-TOUCH.md, not guessed here. */
    id->max_x = (uint16_t)(board->panel_w - 1);
    id->max_y = (uint16_t)(board->panel_h - 1);
    return 0;
}

/* ---- Atmel maXTouch ---- */

uint32_t ts_mxt_crc24(const uint8_t *buf, unsigned len)
{
    uint32_t crc = 0;
    unsigned i = 0;
    for (; i + 1 < len; i += 2) {
        uint32_t result = (crc << 1) ^ (uint32_t)(buf[i] | buf[i + 1] << 8);
        if (result & 0x1000000u)
            result ^= 0x80001bu;
        crc = result;
    }
    if (i < len) {
        uint32_t result = (crc << 1) ^ buf[i];
        if (result & 0x1000000u)
            result ^= 0x80001bu;
        crc = result;
    }
    return crc & 0xffffffu;
}

int ts_mxt_parse_info(const uint8_t *buf, unsigned len, struct ts_identity *id)
{
    if (!buf || !id || len < 7 + 3)
        return -1;
    unsigned objects = buf[6];
    if (!objects || objects > TS_MXT_MAX_OBJECTS || len < 7 + 6 * objects + 3)
        return -1;
    const uint8_t *crcp = buf + 7 + 6 * objects;
    uint32_t stored = (uint32_t)crcp[0] | (uint32_t)crcp[1] << 8 | (uint32_t)crcp[2] << 16;
    if (!stored || stored != ts_mxt_crc24(buf, 7 + 6 * objects))
        return -1;
    struct ts_identity out;
    zero(&out, sizeof(out));
    out.vendor = TS_VENDOR_ATMEL_MXT;
    out.mxt_family = buf[0];
    out.mxt_variant = buf[1];
    out.mxt_version = buf[2];
    out.mxt_build = buf[3];
    out.mxt_matrix_x = buf[4];
    out.mxt_matrix_y = buf[5];
    out.mxt_objects = (uint8_t)objects;
    /* Report ids count from 1, in object-table order, each object
     * taking num_report_ids * instances ids (atmel_mxt_ts.c). */
    unsigned rid = 1;
    for (unsigned i = 0; i < objects; i++) {
        const uint8_t *o = buf + 7 + 6 * i;
        unsigned type = o[0], addr = le16(o + 1);
        unsigned size = o[3] + 1u, instances = o[4] + 1u, nrid = o[5];
        unsigned min_id = nrid ? rid : 0;
        rid += nrid * instances;
        unsigned max_id = nrid ? rid - 1 : 0;
        if (type == TS_MXT_T5) {
            out.mxt_t5_addr = (uint16_t)addr;
            /* Last byte is a CRC the host does not enable, except
             * mXT224 (family 0x80) firmware before 2.0. */
            out.mxt_msg_size = (uint8_t)(out.mxt_family == 0x80 && out.mxt_version < 0x20
                                             ? size : size - 1);
        } else if (type == TS_MXT_T9 || type == TS_MXT_T100) {
            out.mxt_touch_obj = (uint8_t)type;
            out.mxt_touch_addr = (uint16_t)addr;
            out.mxt_rid_min = (uint8_t)min_id;
            /* T9: only the first instance's ids are fingers. */
            out.mxt_rid_max = (uint8_t)(type == TS_MXT_T9 ? min_id + nrid - 1 : max_id);
            /* T100's first two report ids are reserved. */
            out.slots = type == TS_MXT_T100 ? (nrid >= 2 ? nrid - 2 : 0) : nrid;
        }
    }
    if (!out.mxt_t5_addr || !out.mxt_msg_size || !out.mxt_touch_obj || !out.slots ||
        out.slots > TS_MAX_CONTACTS)
        return -1;
    *id = out;
    return 0;
}

static int mxt_read(ts_i2c_fn i2c, void *ctx, uint8_t addr, uint16_t reg,
                    uint8_t *buf, unsigned len)
{
    const uint8_t w[2] = { (uint8_t)reg, (uint8_t)(reg >> 8) };
    return i2c(ctx, addr, w, 2, buf, len);
}

static int probe_atmel_at(ts_i2c_fn i2c, void *ctx, uint8_t addr, struct ts_identity *id)
{
    uint8_t buf[7 + 6 * TS_MXT_MAX_OBJECTS + 3];
    if (mxt_read(i2c, ctx, addr, 0, buf, 7))
        return -1;
    unsigned objects = buf[6];
    if (!objects || objects > TS_MXT_MAX_OBJECTS)
        return -1;
    unsigned rest = 6 * objects + 3;
    if (mxt_read(i2c, ctx, addr, 7, buf + 7, rest) ||
        ts_mxt_parse_info(buf, 7 + rest, id))
        return -1;
    id->i2c_addr = addr;
    /* Coordinate range from the touch object: T9 range at +18
     * (x,y LE16), T100 xrange at +13 and yrange at +24. A zero
     * range means the part was never configured for this panel:
     * still identified, but max stays 0 and the caller must not
     * report touches until a config is known. */
    if (id->mxt_touch_obj == TS_MXT_T9) {
        uint8_t r[4];
        if (!mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 18), r, 4)) {
            id->max_x = le16(r);
            id->max_y = le16(r + 2);
        }
    } else {
        uint8_t r[2];
        if (!mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 13), r, 2))
            id->max_x = le16(r);
        if (!mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 24), r, 2))
            id->max_y = le16(r);
    }
    return 0;
}

int ts_mxt_message(const struct ts_identity *id, const uint8_t *msg, unsigned len,
                   struct ts_contact *slots, unsigned nslots, uint8_t *down)
{
    if (!id || !msg || !slots || !down || len < 7)
        return -1;
    unsigned rid = msg[0];
    if (rid < id->mxt_rid_min || rid > id->mxt_rid_max)
        return 0;   /* T6 status, keys, ...: not a finger */
    unsigned slot = rid - id->mxt_rid_min;
    if (id->mxt_touch_obj == TS_MXT_T100) {
        if (slot < 2)
            return 0;   /* SCRSTATUS */
        slot -= 2;
    }
    if (slot >= nslots)
        return -1;
    struct ts_contact c;
    zero(&c, sizeof(c));
    c.slot = (uint8_t)slot;
    c.type = TS_FINGER;
    int touching;
    if (id->mxt_touch_obj == TS_MXT_T9) {
        unsigned status = msg[1];
        unsigned x = (msg[2] << 4) | (msg[4] >> 4);
        unsigned y = (msg[3] << 4) | (msg[4] & 0x0fu);
        /* 12-bit reports, scaled to the configured range. */
        if (id->max_x && id->max_x < 1024)
            x >>= 2;
        if (id->max_y && id->max_y < 1024)
            y >>= 2;
        c.x = (uint16_t)x;
        c.y = (uint16_t)y;
        c.w = msg[5];   /* area */
        c.z = msg[6];   /* amplitude */
        touching = (status & 0x80u) && !(status & 0x20u);   /* DETECT, not RELEASE */
    } else {
        unsigned status = msg[1];
        c.x = le16(msg + 2);
        c.y = le16(msg + 4);
        /* Aux bytes (area/amplitude/vector) sit at config-defined
         * offsets (T100 TCHAUX); until a real config is read,
         * pressure/width stay 0 rather than guessed. */
        touching = (status & 0x80u) != 0;   /* DETECT */
        if (touching && ((status >> 4) & 7u) == 6u)
            touching = 0;   /* large touch: suppressed */
    }
    int changed = down[slot] != (uint8_t)touching ||
                  (touching && (slots[slot].x != c.x || slots[slot].y != c.y));
    slots[slot] = c;
    down[slot] = (uint8_t)touching;
    return changed;
}

/* ---- dispatch ---- */

int ts_probe(ts_i2c_fn i2c, void *ctx, const struct ts_board *board, struct ts_identity *id)
{
    if (!i2c || !board || !id)
        return -1;
    struct ts_identity ft, mxt;
    int have_ft = !probe_focaltech(i2c, ctx, board, &ft);
    int have_mxt = !probe_atmel_at(i2c, ctx, TS_MXT_ADDR_LO, &mxt) ||
                   !probe_atmel_at(i2c, ctx, TS_MXT_ADDR_HI, &mxt);
    if (have_ft && have_mxt)
        return -2;
    if (!have_ft && !have_mxt)
        return -1;
    *id = have_ft ? ft : mxt;
    return 0;
}
