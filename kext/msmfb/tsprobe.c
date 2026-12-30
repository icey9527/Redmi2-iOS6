/*
 * Multi-vendor touchscreen probing and report parsing: see
 * tsprobe.h. Protocol references: Linux edt-ft5x06.c (EDT identification and
 * reports), the downstream ft5x06_ts.c focaltech,5x06 driver and
 * msm8916-wt88047.dts (FT6436: reg 0xa3 chip id 0x36, 0xa6
 * firmware, 0xa8 vendor id, num-max-touches 10, display/panel
 * coords 720x1280, gen-vkeys button strip to y 1400), Linux
 * atmel_mxt_ts.c (maXTouch information block, CRC24, T9/T100
 * messages, orient/cfg xy-switch, T100 TCHAUX), the wt86047
 * driver in icey9527/ios-redmi2-msm8916 xnu/patches 0151-0165 +
 * 0311 (Redmi 2 pins/rails), mainline
 * msm8916-wingtech-wt88047.dts (touchscreen@38, IRQ 13, reset 12,
 * L17/L6, 720x1280) and gcc-msm8916.c (QUP5 clocks).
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

/* Report slots per firmware family: the M06 frame and the EDT
 * M09/M12 panels carry five points; the generic report on this
 * board (FT6436, downstream num-max-touches, mainline
 * edt-ft5506) carries ten. */
static unsigned ft_slots(enum ts_ft_fw fw)
{
    return fw == TS_FT_M06 || fw == TS_FT_M09 || fw == TS_FT_M12
               ? TS_FT_M06_POINTS
               : TS_FT_MAX_POINTS;
}

unsigned ts_ft_report_len(enum ts_ft_fw fw)
{
    return fw == TS_FT_M06 ? TS_FT_M06_LEN : 3u + ft_slots(fw) * 6u;
}

int ts_ft_contacts(enum ts_ft_fw fw, const uint8_t *buf, unsigned len,
                   uint16_t max_x, uint16_t max_y,
                   struct ts_contact *out, unsigned max)
{
    int m06 = fw == TS_FT_M06;
    unsigned points = ft_slots(fw);
    if (!buf || !out || fw == TS_FT_UNKNOWN ||
        len < (m06 ? TS_FT_M06_LEN : 3u + points * 6u))
        return -1;
    if (m06) {
        if (buf[0] != 0xaa || buf[1] != 0xaa || buf[2] != TS_FT_M06_LEN)
            return -1;
        uint8_t crc = 0;
        for (unsigned i = 0; i < TS_FT_M06_LEN - 1; i++)
            crc ^= buf[i];
        if (crc != buf[TS_FT_M06_LEN - 1])
            return -1;
    } else if ((buf[2] & 0x0fu) > points) {
        return -1;
    } else if (!(buf[2] & 0x0fu)) {
        return 0;   /* TD_STATUS 0: no fingers, whatever stale slots say */
    }
    /* TD_STATUS bounds the active set: at most that many distinct
     * down/contact ids are believed, in slot order, so a stale
     * CONTACT trailing the real fingers cannot phantom. The M06
     * frame carries no count the parser trusts; its five slots
     * are the bound. */
    unsigned active_cap = m06 ? points : (buf[2] & 0x0fu);
    /* Every slot is examined, not just buf[2] of them: UP slots
     * trail the active count, and a lift must not be missed.
     * Events: 0 down, 1 up, 2 contact/move, 3 reserved. Unused
     * slots are marked reserved (or carry an id past the slot
     * count) by the firmwares this follows; an all-zero generic
     * slot is also skipped, as reading past the points a part
     * implements can return zeroes that would otherwise read as
     * a phantom finger 0 at 0,0. Duplicate ids keep the first.
     * M06 down carries bogus coordinates (edt-ft5x06.c), so it is
     * skipped and the contact starts at its first contact/move
     * report. */
    unsigned n = 0, active = 0;
    uint16_t seen = 0;
    for (unsigned i = 0; i < points && n < max; i++) {
        const uint8_t *p = buf + (m06 ? 5 + i * 4 : 3 + i * 6);
        unsigned ev = p[0] >> 6, id = p[2] >> 4;
        if (ev == 3 || ev == 1 || (m06 && ev == 0) || id >= points ||
            (seen & (uint16_t)(1u << id)))
            continue;
        if (!m06 && !p[0] && !p[1] && !p[2] && !p[3] && !p[4] && !p[5])
            continue;
        if (active >= active_cap)
            continue;   /* past TD_STATUS: stale, not a finger */
        active++;
        /* The id is consumed before the panel filter: a button-strip
         * record for id k must not let a stale in-panel record for
         * the same id through as a finger. */
        seen = (uint16_t)(seen | (uint16_t)(1u << id));
        unsigned x = ((p[0] & 0x0fu) << 8) | p[1];
        unsigned y = ((p[2] & 0x0fu) << 8) | p[3];
        if (fw == TS_FT_EV) {   /* Evervision reports y first */
            unsigned t = x;
            x = y;
            y = t;
        }
        if ((max_x && x > max_x) || (max_y && y > max_y))
            continue;   /* button strip / off-panel */
        struct ts_contact *ct = &out[n++];
        zero(ct, sizeof(*ct));
        ct->slot = (uint8_t)id;
        ct->type = TS_FINGER;
        ct->x = (uint16_t)x;
        ct->y = (uint16_t)y;
        if (!m06) {
            ct->z = p[4];        /* weight */
            ct->w = p[5] >> 4;   /* area */
        }
    }
    return (int)n;
}

static int ft_read(ts_i2c_fn i2c, void *ctx, uint8_t reg, uint8_t *buf, unsigned len)
{
    return i2c(ctx, TS_FT_ADDR, &reg, 1, buf, len);
}

/* 0: a FocalTech part answered and identified; -1: NACK on the
 * first read, or the answers do not parse as one (not this
 * vendor); -3: it ACKed the name read but a later transfer
 * failed, so exclusivity is unproven (ts_probe propagates it). */
static int probe_focaltech(ts_i2c_fn i2c, void *ctx, const struct ts_board *board,
                           struct ts_identity *id)
{
    uint8_t name[TS_FT_NAME_LEN];
    if (!board->panel_w || !board->panel_h)
        return -1;
    zero(id, sizeof(*id));
    id->vendor = TS_VENDOR_FOCALTECH;
    id->i2c_addr = TS_FT_ADDR;
    /* Non-EDT FocalTech parts (e.g. FT6436) may NACK reg 0xbb; fall
     * through to reg 0xa3 chip id instead of giving up immediately. */
    int have_name = !ft_read(i2c, ctx, TS_FT_REG_NAME, name, sizeof(name));
    if (have_name) {
        for (unsigned i = 0; i < TS_FT_NAME_LEN; i++)
            id->ft_name[i] = name[i] >= 0x20 && name[i] < 0x7f ? (char)name[i] : '.';
        id->ft_fw = ts_ft_classify_name(name);
    } else {
        id->ft_fw = TS_FT_UNKNOWN;
    }
    if (id->ft_fw == TS_FT_UNKNOWN) {
        if (ft_read(i2c, ctx, TS_FT_REG_CHIP_ID, &id->ft_chip_id, 1))
            return have_name ? -3 : -1;
        if (ft_read(i2c, ctx, TS_FT_REG_FW_ID, id->ft_fw_id, 2) ||
            ft_read(i2c, ctx, TS_FT_REG_VENDOR, &id->ft_vendor_id, 1))
            return -3;
        /* A wholly blank identity (chip id 0) is a stuck or foreign
         * responder, not a FocalTech part: ACK alone is not
         * identification, and counting it would fake a dual-vendor
         * board next to a real Atmel. */
        if (!id->ft_chip_id)
            return -1;
        /* FT6436 (chip id 0x36): 0xa8 is a vendor id, not an EDT
         * model id, so the M09/Evervision table must not see it.
         * The generic report format is the same either way; what
         * the table would get wrong is the identity, the slot
         * count and, for vendor 0x59, the axis order. */
        id->ft_fw = id->ft_chip_id == TS_FT_CHIP_FT6X36
                        ? TS_FT_GENERIC
                        : ts_ft_classify_model(id->ft_vendor_id);
        /* A part that ACKs the id registers but returns a report
         * header that cannot be a touch count is not trusted. */
        uint8_t hdr[3];
        if (ft_read(i2c, ctx, TS_FT_REG_REPORT, hdr, sizeof(hdr)))
            return -3;
        if ((hdr[2] & 0x0fu) > ft_slots(id->ft_fw))
            return -1;
    }
    id->slots = ft_slots(id->ft_fw);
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
     * taking num_report_ids * instances ids (atmel_mxt_ts.c).
     * Report ids are one byte (0xff is the no-message id), a real
     * part has exactly one T5 and one touch object, and T100 has
     * one instance: anything else is a corrupt or foreign block
     * that happened to pass CRC, not a part to dispatch on. */
    unsigned rid = 1;
    unsigned t44_addr = 0, t5_size = 0, touch_size = 0;
    unsigned info_end = 7 + 6 * objects + 3;
    int seen_t5 = 0, seen_touch = 0, seen_t44 = 0;
    for (unsigned i = 0; i < objects; i++) {
        const uint8_t *o = buf + 7 + 6 * i;
        unsigned type = o[0], addr = le16(o + 1);
        unsigned size = o[3] + 1u, instances = o[4] + 1u, nrid = o[5];
        unsigned min_id = nrid ? rid : 0;
        rid += nrid * instances;
        if (rid > 255u)   /* 0xff is the no-message id */
            return -1;
        unsigned max_id = nrid ? rid - 1 : 0;
        if (type == 44u) {   /* SPT_MESSAGECOUNT: one byte, one instance */
            if (seen_t44 || instances != 1u || size != 1u)
                return -1;
            seen_t44 = 1;
            t44_addr = addr;
        }
        if (type == TS_MXT_T5) {
            if (seen_t5 || instances != 1u)
                return -1;
            seen_t5 = 1;
            t5_size = size;
            out.mxt_t5_addr = (uint16_t)addr;
            /* Last byte is a CRC the host does not enable, except
             * mXT224 (family 0x80) firmware before 2.0. */
            out.mxt_msg_size = (uint8_t)(out.mxt_family == 0x80 && out.mxt_version < 0x20
                                             ? size : size - 1);
        } else if (type == TS_MXT_T9 || type == TS_MXT_T100) {
            if (seen_touch || (type == TS_MXT_T100 && instances != 1u))
                return -1;
            seen_touch = 1;
            touch_size = size;
            out.mxt_touch_obj = (uint8_t)type;
            out.mxt_touch_addr = (uint16_t)addr;
            out.mxt_rid_min = (uint8_t)min_id;
            /* T9: only the first instance's ids are fingers. */
            out.mxt_rid_max = (uint8_t)(type == TS_MXT_T9 ? min_id + nrid - 1 : max_id);
            /* T100's first two report ids are reserved. */
            out.slots = type == TS_MXT_T100 ? (nrid >= 2 ? nrid - 2 : 0) : nrid;
        }
    }
    /* With T44, T5 must sit directly after it (atmel_mxt_ts.c). */
    if (seen_t44 && out.mxt_t5_addr != t44_addr + 1u)
        return -1;
    if (!out.mxt_t5_addr || !out.mxt_msg_size || !out.mxt_touch_obj || !out.slots ||
        out.slots > TS_MAX_CONTACTS)
        return -1;
    /* A CRC proves the table was copied intact, not that the
     * objects it describes can be read: the T5 and touch spans
     * must lie past the info block, inside the 16-bit register
     * space, clear of each other, and cover every byte the probe
     * and parsers touch (T9 range ends at +21, T100 yrange at
     * +25; a T5 payload shorter than a finger message can never
     * deliver one). */
    if (out.mxt_t5_addr < info_end || out.mxt_touch_addr < info_end ||
        (unsigned)out.mxt_t5_addr + t5_size > 0x10000u ||
        (unsigned)out.mxt_touch_addr + touch_size > 0x10000u ||
        touch_size < (out.mxt_touch_obj == TS_MXT_T9 ? 22u : 26u) ||
        out.mxt_msg_size < (out.mxt_touch_obj == TS_MXT_T9 ? 7u : 6u) ||
        ((unsigned)out.mxt_t5_addr < (unsigned)out.mxt_touch_addr + touch_size &&
         (unsigned)out.mxt_touch_addr < (unsigned)out.mxt_t5_addr + t5_size))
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

/* 0 identified and configured; -1 absent or fully read but not a
 * maXTouch; -3 ACKed/identified but a later transfer or the
 * configuration failed, so the board is inconclusive, not
 * "exactly one vendor" (ts_probe propagates it). */
static int probe_atmel_at(ts_i2c_fn i2c, void *ctx, uint8_t addr, struct ts_identity *id)
{
    uint8_t buf[7 + 6 * TS_MXT_MAX_OBJECTS + 3];
    if (mxt_read(i2c, ctx, addr, 0, buf, 7))
        return -1;
    unsigned objects = buf[6];
    if (!objects || objects > TS_MXT_MAX_OBJECTS)
        return -1;
    unsigned rest = 6 * objects + 3;
    if (mxt_read(i2c, ctx, addr, 7, buf + 7, rest))
        return -3;
    if (ts_mxt_parse_info(buf, 7 + rest, id))
        return -1;
    id->i2c_addr = addr;
    /* Coordinate range from the touch object: T9 range at +18
     * (x,y LE16), T100 xrange at +13 and yrange at +24. Every
     * configuration read is required: a failed orient/cfg read
     * would leave the maxima unswapped, a failed TCHAUX read
     * would invent "no aux bytes", and a zero range means the
     * part was never configured for this panel (max 0 reads as
     * unbounded in ts_mxt_message, so it must not be published
     * as ready). All of those are -3, identified but unusable,
     * never a silently half-configured identity. The orient/cfg
     * xy-switch bit (T9 +9 bit 0, T100 CFG1 +1 bit 5) makes the
     * device report swapped axes, so the range maxima swap to
     * match the reports (atmel_mxt_ts.c swaps max_x/max_y the
     * same way; invert bits are applied by the device itself).
     * T100 TCHAUX at +3 says which aux bytes follow the
     * coordinates in a message, in vect/ampl/area order; the
     * declared T5 payload must cover them. */
    if (id->mxt_touch_obj == TS_MXT_T9) {
        uint8_t r[4], orient;
        if (mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 18), r, 4) ||
            mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 9), &orient, 1))
            return -3;
        id->max_x = le16(r);
        id->max_y = le16(r + 2);
        id->mxt_xy_switch = orient & 1u;
    } else {
        uint8_t rx[2], ry[2], cfg, tchaux;
        if (mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 13), rx, 2) ||
            mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 24), ry, 2) ||
            mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 1), &cfg, 1) ||
            mxt_read(i2c, ctx, addr, (uint16_t)(id->mxt_touch_addr + 3), &tchaux, 1))
            return -3;
        id->max_x = le16(rx);
        id->max_y = le16(ry);
        id->mxt_xy_switch = (cfg >> 5) & 1u;
        unsigned aux = 6;
        if (tchaux & 1u)
            aux++;              /* vect: not carried */
        if (tchaux & 2u)
            id->mxt_aux_ampl = (uint8_t)aux++;
        if (tchaux & 4u)
            id->mxt_aux_area = (uint8_t)aux++;
        if (aux > id->mxt_msg_size)
            return -3;          /* T5 too short for its own aux bytes */
    }
    if (!id->max_x || !id->max_y)
        return -3;
    if (id->mxt_xy_switch) {
        uint16_t t = id->max_x;
        id->max_x = id->max_y;
        id->max_y = t;
    }
    return 0;
}

int ts_mxt_message(const struct ts_identity *id, const uint8_t *msg, unsigned len,
                   struct ts_contact *slots, unsigned nslots, uint8_t *down)
{
    if (!id || !msg || !slots || !down || !len ||
        (id->mxt_touch_obj != TS_MXT_T9 && id->mxt_touch_obj != TS_MXT_T100))
        return -1;
    unsigned rid = msg[0];
    if (rid < id->mxt_rid_min || rid > id->mxt_rid_max)
        return 0;   /* T6 status, keys, ...: not a finger */
    /* The declared T5 payload is the message: a shorter read is
     * truncated (its aux bytes, and maybe its release, are
     * missing) and must not mutate the contact set. */
    if (len < (id->mxt_touch_obj == TS_MXT_T9 ? 7u : 6u) ||
        (id->mxt_msg_size && len < id->mxt_msg_size) ||
        (id->mxt_aux_ampl && len <= id->mxt_aux_ampl) ||
        (id->mxt_aux_area && len <= id->mxt_aux_area))
        return -1;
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
    int touching, restart = 0;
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
        /* DETECT alone decides (atmel_mxt_ts.c): a release
         * message clears DETECT, and DETECT|RELEASE together
         * means release-then-repress merged by a slow host, so
         * the finger is down at these coordinates -- but it is a
         * new contact, reported as a restart (return 2) when the
         * slot was already down, so the consumer can end the old
         * one instead of seeing one uninterrupted touch. */
        touching = (status & 0x80u) != 0;
        restart = touching && (status & 0x20u) && down[slot];
    } else {
        unsigned status = msg[1];
        c.x = le16(msg + 2);
        c.y = le16(msg + 4);
        if (id->mxt_aux_ampl)
            c.z = msg[id->mxt_aux_ampl];
        if (id->mxt_aux_area)
            c.w = msg[id->mxt_aux_area];
        /* Type (status bits 6..4): 1 finger, 2 passive stylus,
         * 5 glove touch; 4 is hovering (not a touch) and 6 a
         * suppressed large touch; anything else is not a state
         * change at all (atmel_mxt_ts.c ignores it). */
        unsigned type = (status >> 4) & 7u;
        if ((status & 0x80u) && type != 1u && type != 2u && type != 4u &&
            type != 5u && type != 6u)
            return 0;
        touching = (status & 0x80u) && (type == 1u || type == 2u || type == 5u);
        if (type == 2u)
            c.type = TS_STYLUS;
    }
    if (touching && ((id->max_x && c.x > id->max_x) ||
                     (id->max_y && c.y > id->max_y)))
        touching = 0;   /* button strip / off-panel */
    int changed = restart || down[slot] != (uint8_t)touching ||
                  (touching && (slots[slot].x != c.x || slots[slot].y != c.y ||
                                slots[slot].z != c.z || slots[slot].w != c.w ||
                                slots[slot].type != c.type));
    slots[slot] = c;
    down[slot] = (uint8_t)touching;
    return restart && touching ? 2 : changed;
}

/* ---- dispatch ---- */

int ts_probe(ts_i2c_fn i2c, void *ctx, const struct ts_board *board, struct ts_identity *id)
{
    if (!i2c || !board || !id)
        return -1;
    struct ts_identity ft, mxt_lo, mxt_hi;
    int r_ft = probe_focaltech(i2c, ctx, board, &ft);
    int r_lo = probe_atmel_at(i2c, ctx, TS_MXT_ADDR_LO, &mxt_lo);
    int r_hi = probe_atmel_at(i2c, ctx, TS_MXT_ADDR_HI, &mxt_hi);
    int have_ft = !r_ft, have_lo = !r_lo, have_hi = !r_hi;
    int have_mxt = have_lo || have_hi;
    if ((have_ft && have_mxt) || (have_lo && have_hi))
        return -2;
    /* A candidate that ACKed but could not be read to a verdict
     * leaves exclusivity unproven: never resolve it by guessing
     * the other vendor, and never report it as "none". */
    if (r_ft == -3 || r_lo == -3 || r_hi == -3)
        return -3;
    if (!have_ft && !have_mxt)
        return -1;
    *id = have_ft ? ft : have_lo ? mxt_lo : mxt_hi;
    return 0;
}
