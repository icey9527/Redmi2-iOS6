/*
 * ChipIdea (MSM8916 usb@78d9000) USB device mode: the parts with no
 * hardware dependency -- descriptors, EP0 standard-request handling,
 * dQH/dTD/ENDPTCTRL construction, charge-vs-data mode decision and the
 * usbmux frame header -- host-tested in tests/host/test_usbcore.c.
 * The hardware half (clocks, PHY, priming, polling) is usb.c, linked
 * into msmio; docs/USB-PLAN.md says what is and is not device-verified.
 * Skeleton from feat/power-usb-modem-20270101 (fc83ebb).
 *
 * Descriptor layout follows the iPhone 4S config 3 the host drivers match
 * (PTP on interface 0, the usbmux interface 1: class FF/FE/02, bulk
 * 0x04 OUT / 0x85 IN), because Windows' Apple driver binds MI_01 of that
 * composite. VID/PID are compile-time macros for local interop testing
 * only; do not distribute firmware carrying another vendor's identifiers.
 */
#ifndef SURNIA_USBCORE_H
#define SURNIA_USBCORE_H

#include <stdint.h>

#ifndef USB_ID_VENDOR
#define USB_ID_VENDOR   0x05acu
#endif
#ifndef USB_ID_PRODUCT
#define USB_ID_PRODUCT  0x12a0u
#endif

#define USB_EP0_MAX_PACKET 64u
#define USB_BULK_MAX_PACKET 512u
#define USB_CONFIG_VALUE 3u          /* the only configuration offered */
#define USB_NUM_INTERFACES 2u

/* Endpoint addresses (direction bit included), as in the descriptors. */
#define USB_EP_PTP_OUT  0x02u
#define USB_EP_PTP_IN   0x81u
#define USB_EP_PTP_INTR 0x83u
#define USB_EP_MUX_OUT  0x04u
#define USB_EP_MUX_IN   0x85u

/* ChipIdea register offsets from the controller base (0x078d9000 on
 * MSM8916; the operational registers start at +0x140, caplength 0x40).
 * Names follow the EHCI/ChipIdea UDC register map (Linux chipidea udc.c). */
#define CI_USB_BASE        0x078d9000u
#define CI_CAPLENGTH       0x100u    /* byte: operational offset / 1 */
#define CI_HCSPARAMS       0x104u
#define CI_HCCPARAMS       0x108u
#define CI_DCCPARAMS       0x124u
#define CI_USBCMD          0x140u
#define CI_USBSTS          0x144u
#define CI_USBINTR         0x148u
#define CI_DEVICEADDR      0x154u
#define CI_ENDPTLISTADDR   0x158u
#define CI_PORTSC          0x184u
#define CI_USBMODE         0x1a8u
#define CI_ENDPTSETUPSTAT  0x1acu
#define CI_ENDPTPRIME      0x1b0u
#define CI_ENDPTFLUSH      0x1b4u
#define CI_ENDPTSTAT       0x1b8u
#define CI_ENDPTCOMPLETE   0x1bcu
#define CI_ENDPTCTRL(n)    (0x1c0u + 4u * (n))

#define CI_CMD_RUN         (1u << 0)
#define CI_CMD_RESET       (1u << 1)
#define CI_CMD_SUTW        (1u << 13)  /* setup tripwire */
#define CI_CMD_ATDTW       (1u << 14)  /* add-dTD tripwire (append flow) */
#define CI_CMD_SESS_VLD    (1u << 25)  /* HSPHY_SESS_VLD_CTRL (8x16 PHY) */
#define CI_STS_UI          (1u << 0)   /* transfer complete */
#define CI_STS_UEI         (1u << 1)   /* error */
#define CI_STS_PCI         (1u << 2)   /* port change */
#define CI_STS_SLI         (1u << 8)   /* suspend */
#define CI_STS_URI         (1u << 6)   /* USB reset */
#define CI_MODE_DEVICE     2u          /* USBMODE CM field */
#define CI_MODE_SLOM       (1u << 3)   /* setup lockout off */
#define CI_PORTSC_CCS      (1u << 0)
#define CI_PORTSC_PFSC     (1u << 24)  /* force full speed (debug only) */
#define CI_PORTSC_PSPD(v)  (((v) >> 26) & 3u)  /* 0 full, 1 low, 2 high */
#define CI_DEVICEADDR_VALUE(a)   ((uint32_t)(a) << 25)

/* MSM wrapper / 8x16 PHY registers (Linux phy-qcom-8x16-usb.c, same base). */
#define CI_AHBBURST        0x090u
#define CI_AHBMODE         0x098u
#define CI_GENCONFIG       0x09cu
#define CI_GENCONFIG2      0x0a0u
#define CI_ULPI_VIEWPORT   0x170u
#define CI_OTGSC           0x1a4u
#define CI_HSPHY_CTRL      0x240u      /* second reg region (0x78d9200) */
#define CI_GENCONFIG_TXFIFO_IDLE_FORCE_DIS (1u << 4)
#define CI_GENCONFIG2_SESS_VLD_CTRL_EN     (1u << 7)
#define CI_HSPHY_POR_ASSERT                (1u << 0)

/* ULPI viewport (phy-ulpi-viewport.c) and the ULPI registers we touch.
 * Set/clear aliases are at +1/+2 (ULPI 1.1), not +0x40. */
#define CI_ULPI_WAKEUP     (1u << 31)
#define CI_ULPI_RUN        (1u << 30)
#define CI_ULPI_WRITE      (1u << 29)
#define ULPI_FUNC_CTRL     0x04u
#define ULPI_OTG_CTRL      0x0au
#define ULPI_EXT_VENDOR    0x80u
#define ULPI_SET(r)        ((r) + 1u)
#define ULPI_CLR(r)        ((r) + 2u)
#define ULPI_FUNC_XCVRSEL_MASK  0x03u
#define ULPI_FUNC_TERMSELECT    (1u << 2)
#define ULPI_FUNC_OPMODE_MASK   (3u << 3)
#define ULPI_FUNC_SUSPENDM      (1u << 6)
#define ULPI_OTG_ID_PULLUP      (1u << 0)
#define ULPI_OTG_DP_PULLDOWN    (1u << 1)
#define ULPI_OTG_DM_PULLDOWN    (1u << 2)
#define ULPI_OTG_DRV_VBUS       (1u << 5)

/* ENDPTCTRL per-endpoint fields (OUT in the low half, IN in the high).
 * Type fields: RX bits 3:2, TX bits 19:18; IOS (interrupt on setup) is
 * RX bit 15, used on EP0 OUT. */
#define CI_EPCTRL_TXE      (1u << 23)
#define CI_EPCTRL_RXE      (1u << 7)
#define CI_EPCTRL_TXR      (1u << 22)  /* data toggle reset */
#define CI_EPCTRL_RXR      (1u << 6)
#define CI_EPCTRL_TXS      (1u << 16)  /* stall */
#define CI_EPCTRL_RXS      (1u << 0)
#define CI_EPCTRL_RX_IOS   (1u << 15)
#define CI_EP_TYPE_CONTROL 0u
#define CI_EP_TYPE_BULK    2u
#define CI_EP_TYPE_INTR    3u

/* ENDPTPRIME/FLUSH/STAT/COMPLETE bit for an endpoint direction. */
#define CI_EP_BIT(num, in) (1u << ((num) + ((in) ? 16u : 0u)))

/* dQH: 64 bytes, 2K-aligned list, one per endpoint direction (EP0 OUT,
 * EP0 IN, EP1 OUT, EP1 IN, ...). Only the fields the skeleton fills. */
struct ci_dqh {
    uint32_t cap;          /* max packet << 16 | ZLT << 29 | IOS << 15 */
    uint32_t curr_dtd;
    uint32_t next_dtd;     /* terminate bit 0 */
    uint32_t token;        /* overlay: status/bytes as in a dTD */
    uint32_t buf[5];
    uint32_t reserved;
    uint32_t setup[2];     /* offset 40: hardware writes setup packets here */
    uint32_t pad[4];
};
_Static_assert(sizeof(struct ci_dqh) == 64, "ci_dqh");

/* dTD: 32-byte aligned; token: bytes << 16 | IOC << 15 | status bits. */
struct ci_dtd {
    uint32_t next;         /* terminate bit 0 */
    uint32_t token;
    uint32_t buf[5];
    uint32_t pad;
};
_Static_assert(sizeof(struct ci_dtd) == 32, "ci_dtd");
#define CI_DTD_TERMINATE 1u
#define CI_DTD_ACTIVE    (1u << 7)
#define CI_DTD_HALTED    (1u << 6)
#define CI_DTD_DATA_ERR  (1u << 5)
#define CI_DTD_TRANS_ERR (1u << 3)
#define CI_DTD_IOC       (1u << 15)
#define CI_DTD_BYTES(token) (((token) >> 16) & 0x7fffu)

/* ENDPTCTRL value enabling one direction (toggle reset included; the
 * caller preserves the other half). type is CI_EP_TYPE_*. */
uint32_t ci_epctrl_enable(uint32_t cur, int in, unsigned type);
/* Fill a dTD for one transfer of len bytes at buf_phys (len <= 0x4000,
 * the five page pointers). IOC always set: completion is polled. */
void ci_dtd_init(struct ci_dtd *dtd, uint32_t buf_phys, uint32_t len);
/* dQH capability word: max packet, ZLT set (hardware appends no ZLP;
 * the EP0 code primes one itself when control-transfer rules need it),
 * IOS for EP0 OUT. */
uint32_t ci_dqh_cap(unsigned max_packet, int interrupt_on_setup);

/* ---- EP0 state machine (pure logic) ---- */

struct usb_setup {
    uint8_t bm_request_type;
    uint8_t b_request;
    uint16_t w_value;
    uint16_t w_index;
    uint16_t w_length;
};

enum usb_ep0_action {
    USB_EP0_STALL = 0,     /* unknown/unsupported: stall EP0, never hang */
    USB_EP0_DATA_IN,       /* send data[0..len) (len <= w_length) */
    USB_EP0_STATUS,        /* zero-length status stage, apply state change */
};

struct usb_dev {
    uint8_t address;       /* 0 until SET_ADDRESS takes effect */
    uint8_t pending_address;
    uint8_t configuration; /* 0 or USB_CONFIG_VALUE */
    uint8_t alt_setting[USB_NUM_INTERFACES];
    uint16_t halted;       /* bit per endpoint address low nibble+dir */
    char serial[41];       /* UDID hex, NUL-terminated; "" = none */
};

void usb_dev_reset(struct usb_dev *d);   /* bus reset: address/config 0 */

/* Handle one setup packet. On DATA_IN, data/len describe a static or
 * scratch buffer valid until the next call. SET_ADDRESS is deferred:
 * call usb_dev_status_done() after the status stage to apply it. */
enum usb_ep0_action usb_ep0_setup(struct usb_dev *d, const struct usb_setup *s,
                                  const uint8_t **data, uint16_t *len);
void usb_dev_status_done(struct usb_dev *d);

/* Descriptor blobs (also used by the host test to pin the layout). */
extern const uint8_t usb_device_descriptor[18];
uint16_t usb_config_descriptor(uint8_t *out, uint16_t cap); /* returns full size */
uint16_t usb_string_descriptor(unsigned index, const char *serial,
                               uint8_t *out, uint16_t cap);

/* Parse the 8 setup bytes from a dQH setup buffer (little-endian). */
void usb_setup_parse(const uint8_t raw[8], struct usb_setup *s);

/* ---- charge vs data ----
 * VBUS is PM8916 0x1310 bit1 (usbin_valid, the only authoritative bit);
 * the ID pin is TLMM GPIO110, pulled up: high = peripheral (a host or a
 * charger is on the other end), low = an OTG cable asks us to be host.
 * Gadget runs only for VBUS + ID high. VBUS + ID low is charge-only from
 * this driver's point of view (host mode is not implemented; never run
 * the gadget into an OTG cable). No VBUS: off, whatever ID says. */
enum usb_mode {
    USB_MODE_OFF = 0,       /* no VBUS */
    USB_MODE_CHARGE_ONLY,   /* VBUS, ID low: OTG/host request, no gadget */
    USB_MODE_GADGET,        /* VBUS, ID high: enumerate, charge + data */
};
enum usb_mode usb_mode_decide(int vbus, int id_high);

/* ---- usbmux frame header (the bulk 0x04/0x85 payload) ----
 * Wire format (host usbmuxd's device.c, all big-endian): mux_header
 * {protocol, length} and, at protocol version 2, {magic 0xfeedface,
 * tx_seq, rx_seq} -- 8 or 16 bytes. Protocol 0 carries a version_header
 * {major, minor, padding}; protocol 6 (TCP) carries a TCP-like header
 * whose dport is the on-device port (62078 = lockdownd). The device-side
 * bridge (userland, not yet written) answers the version packet, then
 * turns a SYN to a port into connect(127.0.0.1, port) and forwards.
 * This parser/builder is the shared, host-tested half of that bridge. */
#define USBMUX_MAGIC 0xfeedfaceu
#define USBMUX_LOCKDOWN_PORT 62078u
enum usbmux_proto {
    USBMUX_PROTO_VERSION = 0, USBMUX_PROTO_CONTROL = 1,
    USBMUX_PROTO_SETUP = 2, USBMUX_PROTO_TCP = 6,
};
enum usbmux_flags {
    USBMUX_SYN = 0x02, USBMUX_RST = 0x04, USBMUX_ACK = 0x10, USBMUX_FIN = 0x01,
};
struct usbmux_hdr {
    unsigned version;       /* mux protocol version: 1 or 2 */
    uint32_t protocol;      /* enum usbmux_proto */
    uint32_t length;        /* whole frame, headers included */
    uint16_t tx_seq, rx_seq;/* v2 only */
    uint32_t major, minor;  /* PROTO_VERSION only */
    uint16_t sport, dport;  /* PROTO_TCP only, host byte order here */
    uint32_t seq, ack;
    uint8_t flags;
    unsigned hdr_len;       /* bytes before the payload */
};
/* version_hint: negotiated version (1/2), or 0 to detect v2 by magic.
 * 0 on success, 1 if more bytes are needed, -1 if invalid. */
int usbmux_hdr_parse(const uint8_t *buf, unsigned len, unsigned version_hint,
                     struct usbmux_hdr *h);
/* Build the header(s) for h (length already includes payload);
 * returns hdr_len. */
unsigned usbmux_hdr_build(uint8_t *buf, const struct usbmux_hdr *h);

#endif
