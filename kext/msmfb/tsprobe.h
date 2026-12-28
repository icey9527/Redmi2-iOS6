/*
 * Multi-vendor touchscreen probing for the MSM8916 boards: the
 * hardware-free half, built for the host tests too
 * (tests/host/test_tsprobe.c). Not yet linked into the kext image
 * (see docs/REDMI2-TOUCH.md): ts.c still drives surnia's Synaptics
 * RMI4 part directly, and the prelinked kext slot is tight.
 *
 * Why: surnia (Moto E2) has one touch controller, a Synaptics RMI4
 * at 0x20 on BLSP1 QUP2 (ts.c/tscore.c). The Redmi 2 (wt86047 /
 * wt88047, same MSM8916) shipped with two suppliers on the same
 * pins: FocalTech (focaltech,5x06, FT6436 per the downstream DTB,
 * 0x38) and Atmel maXTouch (0x4a/0x4b). The board wiring is shared
 * -- BLSP1 QUP5 (i2c@78b9000), SDA GPIO 18 / SCL GPIO 19 function
 * 2, reset GPIO 12 and IRQ GPIO 13, both active low, VDD PM8916
 * L17 2.85 V, IOVCC L6 1.8 V, panel 720x1280 -- so the vendor can
 * only be told apart by reading a chip id at each candidate
 * address. That is what ts_probe() does, over a caller-supplied
 * I2C read (qup_xfer in the kext, a fake in the host tests):
 *
 *   0x38  FocalTech: reg 0xbb name (EDT "EP0..." markers select the
 *         M06/M12 report formats), else reg 0xa3 chip id + 0xa6
 *         firmware + 0xa8 vendor id. The Redmi 2 part is an FT6436:
 *         chip id 0x36 (FT6X36 family, downstream focaltech,5x06
 *         driver and wt88047 DT: family-id 0x36, num-max-touches
 *         10), and its 0xa8 is a panel vendor id, NOT an EDT model
 *         id -- classifying it by the edt-ft5x06.c model table
 *         would misread vendor 0x11 as M09 and 0x59 as Evervision
 *         (axis swap). Only a non-FT6X36 chip id falls through to
 *         that table. Pins/rails: icey9527/ios-redmi2-msm8916
 *         patches 0151-0165, 0311 for the real pins/rails.
 *   0x4a, 0x4b  Atmel maXTouch: the information block at register
 *         0x0000 (family/variant/version/build, matrix size, object
 *         table), accepted only if its CRC24 checks out and a T9
 *         or T100 touch object plus the T5 message object exist,
 *         as in Linux atmel_mxt_ts.c.
 *
 * Exactly one vendor must answer: none, or two, is an error, never
 * a guess. The identity carries everything the report parsers and
 * the HID path need (slot count, coordinate range), so the caller
 * dispatches on identity.vendor and then feeds raw reports to
 * ts_ft_contacts() / ts_mxt_message(), which produce the same
 * struct ts_contact list the RMI4 parser produces for tsuser.h.
 *
 * Interrupt model is the caller's, unchanged from ts.c: poll the
 * IRQ GPIO (falling edge, active low) in the touch thread; the
 * FocalTech part is read on IRQ low (and while a contact lasts,
 * so the final UP is not lost), the Atmel part is drained of T5
 * messages while its CHG line stays low.
 */
#ifndef MSMFB_TSPROBE_H
#define MSMFB_TSPROBE_H

#include <stdint.h>

#include "tscore.h"   /* struct ts_contact, TS_MAX_CONTACTS */

enum ts_vendor {
    TS_VENDOR_NONE = 0,
    TS_VENDOR_SYNAPTICS_RMI4,   /* surnia only; probed by ts.c, not here */
    TS_VENDOR_FOCALTECH,
    TS_VENDOR_ATMEL_MXT,
};

/* FocalTech firmware families (Linux edt-ft5x06.c enum edt_ver). */
enum ts_ft_fw {
    TS_FT_UNKNOWN = 0,
    TS_FT_GENERIC,   /* reg 0x00 report, 6-byte points */
    TS_FT_M06,       /* cmd 0xf9 report, 4-byte points, xor crc */
    TS_FT_M09,       /* generic report; model id in the M09 set */
    TS_FT_M12,       /* generic report; "EP0" name at offset 0 */
    TS_FT_EV,        /* Evervision: generic report, axes swapped */
};

#define TS_FT_ADDR        0x38u
#define TS_FT_REG_REPORT  0x00u
#define TS_FT_CMD_M06     0xf9u
#define TS_FT_REG_CHIP_ID 0xa3u   /* family id; FT6X36 (FT6436) = 0x36 */
#define TS_FT_CHIP_FT6X36 0x36u
#define TS_FT_REG_FW_ID   0xa6u   /* firmware version; 2 bytes read (EDT string) */
#define TS_FT_REG_VENDOR  0xa8u   /* vendor id (EDT: model id), 1 byte */
#define TS_FT_REG_NAME    0xbbu   /* 22 bytes read */
#define TS_FT_NAME_LEN    22u
#define TS_FT_MAX_POINTS  10u     /* generic report slots (wt88047 DT) */
#define TS_FT_M06_POINTS  5u
#define TS_FT_REPORT_LEN  63u     /* max generic report: 3 + 10 * 6 */
#define TS_FT_M06_LEN     26u     /* aa aa 1a, 2, 5 * 4, crc */

#define TS_MXT_ADDR_LO    0x4au
#define TS_MXT_ADDR_HI    0x4bu
#define TS_MXT_MAX_OBJECTS 64u
#define TS_MXT_T5         5u      /* GEN_MESSAGE */
#define TS_MXT_T9         9u      /* TOUCH_MULTI */
#define TS_MXT_T100       100u    /* TOUCH_MULTITOUCHSCREEN */

/* One board's touch wiring. Voltages are what to ask the RPM for
 * (rpm_ldo_on); the caller owns power, pins, reset timing and the
 * QUP clocks, exactly as ts_bringup() does for surnia. */
struct ts_board {
    const char *name;
    uint32_t qup_base;        /* BLSP1 QUP registers */
    uint32_t cmd_rcgr, cbcr;  /* its I2C core clock (gcc-msm8916.c) */
    uint8_t sda_gpio, scl_gpio, i2c_func;
    uint8_t reset_gpio, irq_gpio;   /* both active low */
    uint8_t vdd_ldo;          /* PM8916 LDO number, 0: none/always on */
    uint32_t vdd_uv;
    uint8_t iovcc_ldo;
    uint32_t iovcc_uv;
    uint16_t panel_w, panel_h;
    uint16_t reset_ms;        /* reset pulse low time */
    uint16_t boot_ms;         /* reset release to first I2C access */
};

extern const struct ts_board ts_board_surnia;   /* Synaptics RMI4, QUP2 */
extern const struct ts_board ts_board_redmi2;   /* FT/Atmel, QUP5 */

/* What ts_probe() found. Raw id bytes are kept verbatim: the exact
 * FT6436 model byte and the Atmel family/variant of a given Redmi 2
 * unit are not known until read on hardware (docs/REDMI2-TOUCH.md
 * lists what to record), so nothing here whitelists them. */
struct ts_identity {
    enum ts_vendor vendor;
    uint8_t i2c_addr;
    uint16_t max_x, max_y;    /* sensor range, 0..max (tsuser.h) */
    unsigned slots;           /* finger slots */
    /* FocalTech */
    enum ts_ft_fw ft_fw;
    uint8_t ft_chip_id;       /* reg 0xa3 (0 on the EDT name path) */
    uint8_t ft_vendor_id;     /* reg 0xa8 (EDT model id) */
    uint8_t ft_fw_id[2];      /* reg 0xa6, then 0xa7 */
    char ft_name[TS_FT_NAME_LEN + 1];   /* reg 0xbb, sanitised */
    /* Atmel maXTouch information block */
    uint8_t mxt_family, mxt_variant, mxt_version, mxt_build;
    uint8_t mxt_matrix_x, mxt_matrix_y, mxt_objects;
    uint16_t mxt_t5_addr;     /* T5 message object address */
    uint8_t mxt_msg_size;     /* T5 message bytes to read (no CRC) */
    uint8_t mxt_touch_obj;    /* TS_MXT_T9 or TS_MXT_T100 */
    uint8_t mxt_rid_min, mxt_rid_max;   /* its report id range */
    uint16_t mxt_touch_addr;  /* T9/T100 object address (range regs) */
    uint8_t mxt_xy_switch;    /* device swaps axes: max_x/max_y swapped */
    uint8_t mxt_aux_ampl;     /* T100 aux byte offsets in a T5 message, */
    uint8_t mxt_aux_area;     /* 0 when the config has no such byte */
};

/* One I2C transaction to a 7-bit address: write wlen bytes (the
 * register address), then read rlen bytes, as qup_xfer() does with
 * a STOP between. 0 on ACK + success, -1 on NACK/failure. Either
 * half may be empty (w or r null). */
typedef int (*ts_i2c_fn)(void *ctx, uint8_t addr, const uint8_t *w, unsigned wlen,
                         uint8_t *r, unsigned rlen);

/* Probes the FocalTech and Atmel candidate addresses for `board`
 * (power/reset/clocks already done by the caller). 0 and *id filled
 * when exactly one vendor answers and is configured; -1 when none
 * does, -2 when both do (wiring or address assumption wrong: stop,
 * do not guess), -3 when a candidate ACKed but a transfer or its
 * configuration failed, so neither "exactly one" nor "none" is
 * proven (retry the probe; do not dispatch on a guess). */
int ts_probe(ts_i2c_fn i2c, void *ctx, const struct ts_board *board, struct ts_identity *id);

/* FocalTech classification from the reg 0xbb name bytes alone:
 * TS_FT_M06 / TS_FT_M12, or TS_FT_UNKNOWN for the generic path. */
enum ts_ft_fw ts_ft_classify_name(const uint8_t name[TS_FT_NAME_LEN]);
/* Generic-path classification from the reg 0xa8 byte, EDT parts
 * only: never apply this to an FT6X36, whose 0xa8 is a vendor id
 * that can collide with the M09/Evervision model values. */
enum ts_ft_fw ts_ft_classify_model(uint8_t model);

/* Parses one FocalTech report (`len` bytes read from reg 0x00, or
 * from cmd 0xf9 for TS_FT_M06) into contacts. A slot is emitted
 * iff its event is down/contact, so a lift is a slot that
 * disappears, matching tscore.c. Contacts outside max_x/max_y
 * (either 0: unbounded) are dropped: on the Redmi 2 the strip
 * below the panel (y 1280..1399, gen-vkeys panel-maxy 1400) is
 * the capacitive buttons, not fingers. Returns the contact
 * count, or -1 for a malformed report (bad M06 header/crc,
 * generic count > TS_FT_MAX_POINTS, TS_FT_UNKNOWN). */
/* Bytes to read for one report of this family: 26 from cmd 0xf9
 * for M06, else 3 + 6 * slots from reg 0x00 (33 for M09/M12, 63
 * for the generic/FT6436 report). */
unsigned ts_ft_report_len(enum ts_ft_fw fw);

int ts_ft_contacts(enum ts_ft_fw fw, const uint8_t *buf, unsigned len,
                   uint16_t max_x, uint16_t max_y,
                   struct ts_contact *out, unsigned max);

/* Atmel information block: validates the CRC24 over the first
 * 7 + 6 * object_num bytes against the 3 checksum bytes after
 * them and extracts the T5/T9/T100 objects. `buf` is the whole
 * block read from register 0. 0 or -1. */
int ts_mxt_parse_info(const uint8_t *buf, unsigned len, struct ts_identity *id);
uint32_t ts_mxt_crc24(const uint8_t *buf, unsigned len);

/* One T5 message (mxt_msg_size bytes, report id first) applied to
 * the caller's contact set: T9/T100 finger messages update their
 * slot, releases clear it; other report ids are ignored. A read
 * shorter than mxt_msg_size is malformed and changes nothing.
 * Returns 1 if the contact set changed, 2 if a T9 DETECT|RELEASE
 * restarted a live slot (end the old contact, start the new
 * one), 0 if not, -1 if malformed. The caller keeps `nslots`
 * entries plus a down[] byte each and must emit after every
 * message while draining, not only the final set: a press and
 * release queued in one drain are a tap, not nothing. */
int ts_mxt_message(const struct ts_identity *id, const uint8_t *msg, unsigned len,
                   struct ts_contact *slots, unsigned nslots, uint8_t *down);

#endif
