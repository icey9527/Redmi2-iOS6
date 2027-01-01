/*
 * ChipIdea (MSM8916 usb@78d9000) USB device-mode skeleton: the parts with
 * no hardware dependency -- descriptors and EP0 standard-request handling --
 * host-tested in tests/host/test_usbcore.c. Not linked into a kext yet:
 * PHY/clock bring-up, dQH/dTD priming and the interrupt path still have to
 * be written and device-verified (docs/USB-PLAN.md). Nothing here claims
 * the phone enumerates today; today it only charges.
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
#define CI_STS_UI          (1u << 0)   /* transfer complete */
#define CI_STS_UEI         (1u << 1)   /* error */
#define CI_STS_PCI         (1u << 2)   /* port change */
#define CI_STS_SLI         (1u << 8)   /* suspend */
#define CI_STS_URI         (1u << 6)   /* USB reset */
#define CI_MODE_DEVICE     2u          /* USBMODE CM field */
#define CI_MODE_SLOM       (1u << 3)   /* setup lockout off */
#define CI_PORTSC_CCS      (1u << 0)
#define CI_PORTSC_PFSC     (1u << 24)  /* force full speed (debug only) */

/* ENDPTCTRL per-endpoint fields (OUT in the low half, IN in the high). */
#define CI_EPCTRL_TXE      (1u << 23)
#define CI_EPCTRL_RXE      (1u << 7)
#define CI_EPCTRL_TXR      (1u << 22)  /* data toggle reset */
#define CI_EPCTRL_RXR      (1u << 6)
#define CI_EPCTRL_TXS      (1u << 16)  /* stall */
#define CI_EPCTRL_RXS      (1u << 0)
#define CI_EP_TYPE_BULK    2u
#define CI_EP_TYPE_INTR    3u

/* dQH: 64 bytes, 2K-aligned list, one per endpoint direction (EP0 OUT,
 * EP0 IN, EP1 OUT, EP1 IN, ...). Only the fields the skeleton fills. */
struct ci_dqh {
    uint32_t cap;          /* max packet << 16 | ZLT << 29 | IOS << 15 */
    uint32_t curr_dtd;
    uint32_t next_dtd;     /* terminate bit 0 */
    uint32_t token;        /* overlay: status/bytes as in a dTD */
    uint32_t buf[5];
    uint32_t setup[2];
    uint32_t pad[5];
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
#define CI_DTD_IOC       (1u << 15)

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

#endif
