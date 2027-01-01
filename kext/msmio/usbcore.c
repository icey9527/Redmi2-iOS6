/* Descriptors + EP0 standard requests; see usbcore.h. No hardware here. */
#include "usbcore.h"

#define LE16(v) ((uint8_t)((v) & 0xffu)), ((uint8_t)(((v) >> 8) & 0xffu))

const uint8_t usb_device_descriptor[18] = {
    18, 1,              /* bLength, DEVICE */
    LE16(0x0200),       /* bcdUSB 2.00 */
    0, 0, 0,            /* class/sub/protocol: per-interface */
    USB_EP0_MAX_PACKET,
    LE16(USB_ID_VENDOR), LE16(USB_ID_PRODUCT),
    LE16(0x0001),       /* bcdDevice */
    1, 2, 3,            /* iManufacturer, iProduct, iSerial */
    1,                  /* bNumConfigurations (the one is value 3) */
};

/* Config 3: interface 0 PTP (dumb: endpoints exist, requests stall),
 * interface 1 usbmux. 9 + (9+3*7) + (9+2*7) = 62 bytes. */
static const uint8_t config_desc[] = {
    9, 2, LE16(62), USB_NUM_INTERFACES, USB_CONFIG_VALUE, 4, 0xc0, 250,
    /* IF0: PTP still-image class 6/1/1 */
    9, 4, 0, 0, 3, 6, 1, 1, 0,
    7, 5, USB_EP_PTP_OUT, 2, LE16(USB_BULK_MAX_PACKET), 0,
    7, 5, USB_EP_PTP_IN, 2, LE16(USB_BULK_MAX_PACKET), 0,
    7, 5, USB_EP_PTP_INTR, 3, LE16(64), 1,
    /* IF1: usbmux vendor class FF/FE/02 -- must stay interface 1 (MI_01) */
    9, 4, 1, 0, 2, 0xff, 0xfe, 0x02, 0,
    7, 5, USB_EP_MUX_OUT, 2, LE16(USB_BULK_MAX_PACKET), 0,
    7, 5, USB_EP_MUX_IN, 2, LE16(USB_BULK_MAX_PACKET), 0,
};
_Static_assert(sizeof(config_desc) == 62, "config_desc");

uint16_t usb_config_descriptor(uint8_t *out, uint16_t cap)
{
    uint16_t n = cap < sizeof(config_desc) ? cap : (uint16_t)sizeof(config_desc);
    for (uint16_t i = 0; i < n; i++)
        out[i] = config_desc[i];
    return (uint16_t)sizeof(config_desc);
}

static const char *const strings[] = {
    0, "Apple Inc.", "iPhone", 0, "PTP + Apple Mobile Device",
};

uint16_t usb_string_descriptor(unsigned index, const char *serial,
                               uint8_t *out, uint16_t cap)
{
    if (index == 0) {                       /* LANGID: en-US */
        if (cap >= 4) {
            out[0] = 4; out[1] = 3; out[2] = 0x09; out[3] = 0x04;
        }
        return 4;
    }
    const char *s = index == 3 ? serial
                    : index < sizeof(strings) / sizeof(strings[0]) ? strings[index] : 0;
    if (!s || !s[0])
        return 0;
    unsigned len = 0;
    while (s[len] && len < 126)
        len++;
    uint16_t total = (uint16_t)(2 + 2 * len);
    if (cap >= 2) {
        out[0] = (uint8_t)total;
        out[1] = 3;
        for (unsigned i = 0; i < len && 2 + 2 * i + 1 < cap; i++) {
            out[2 + 2 * i] = (uint8_t)s[i];     /* UTF-16LE, ASCII only */
            out[3 + 2 * i] = 0;
        }
    }
    return total;
}

void usb_dev_reset(struct usb_dev *d)
{
    d->address = 0;
    d->pending_address = 0;
    d->configuration = 0;
    d->alt_setting[0] = d->alt_setting[1] = 0;
    d->halted = 0;
    /* serial survives a bus reset */
}

void usb_dev_status_done(struct usb_dev *d)
{
    if (d->pending_address) {
        d->address = d->pending_address;
        d->pending_address = 0;
    }
}

static unsigned ep_bit(uint8_t ep)
{
    return (ep & 0x0fu) + ((ep & 0x80u) ? 8u : 0u);
}

static int ep_known(uint8_t ep)
{
    switch (ep) {
    case 0x00: case 0x80:
    case USB_EP_PTP_OUT: case USB_EP_PTP_IN: case USB_EP_PTP_INTR:
    case USB_EP_MUX_OUT: case USB_EP_MUX_IN:
        return 1;
    default:
        return 0;
    }
}

enum usb_ep0_action usb_ep0_setup(struct usb_dev *d, const struct usb_setup *s,
                                  const uint8_t **data, uint16_t *len)
{
    static uint8_t scratch[128];
    *data = scratch;
    *len = 0;
    unsigned type = s->bm_request_type & 0x60u;   /* 0 standard */
    unsigned recip = s->bm_request_type & 0x1fu;  /* 0 dev, 1 if, 2 ep */
    int in = (s->bm_request_type & 0x80u) != 0;
    if (type != 0)
        return USB_EP0_STALL;   /* class/vendor: PTP etc. not implemented */

    switch (s->b_request) {
    case 6: {                   /* GET_DESCRIPTOR */
        if (!in || recip != 0)
            return USB_EP0_STALL;
        unsigned kind = s->w_value >> 8, index = s->w_value & 0xffu;
        uint16_t total;
        if (kind == 1) {
            for (unsigned i = 0; i < sizeof(usb_device_descriptor); i++)
                scratch[i] = usb_device_descriptor[i];
            total = sizeof(usb_device_descriptor);
        } else if (kind == 2 && index == 0) {
            total = usb_config_descriptor(scratch, sizeof(scratch));
        } else if (kind == 3) {
            total = usb_string_descriptor(index, d->serial, scratch, sizeof(scratch));
            if (!total)
                return USB_EP0_STALL;
        } else {
            return USB_EP0_STALL;
        }
        *len = total < s->w_length ? total : s->w_length;
        return USB_EP0_DATA_IN;
    }
    case 5:                     /* SET_ADDRESS (deferred to status stage) */
        if (in || recip != 0 || s->w_value > 127 || s->w_length)
            return USB_EP0_STALL;
        d->pending_address = (uint8_t)s->w_value;
        return USB_EP0_STATUS;
    case 9:                     /* SET_CONFIGURATION */
        if (in || recip != 0 || s->w_length)
            return USB_EP0_STALL;
        if (s->w_value != 0 && s->w_value != USB_CONFIG_VALUE)
            return USB_EP0_STALL;
        d->configuration = (uint8_t)s->w_value;
        d->halted = 0;
        d->alt_setting[0] = d->alt_setting[1] = 0;
        return USB_EP0_STATUS;
    case 8:                     /* GET_CONFIGURATION */
        if (!in || recip != 0)
            return USB_EP0_STALL;
        scratch[0] = d->configuration;
        *len = s->w_length < 1 ? s->w_length : 1;
        return USB_EP0_DATA_IN;
    case 11:                    /* SET_INTERFACE */
        if (in || recip != 1 || s->w_index >= USB_NUM_INTERFACES || s->w_value != 0)
            return USB_EP0_STALL;
        d->alt_setting[s->w_index] = 0;
        return USB_EP0_STATUS;
    case 10:                    /* GET_INTERFACE */
        if (!in || recip != 1 || s->w_index >= USB_NUM_INTERFACES)
            return USB_EP0_STALL;
        scratch[0] = d->alt_setting[s->w_index];
        *len = s->w_length < 1 ? s->w_length : 1;
        return USB_EP0_DATA_IN;
    case 0: {                   /* GET_STATUS */
        if (!in)
            return USB_EP0_STALL;
        uint16_t st = 0;
        if (recip == 0)
            st = 1;             /* self-powered, as bmAttributes says */
        else if (recip == 2) {
            if (!ep_known((uint8_t)s->w_index))
                return USB_EP0_STALL;
            st = (d->halted >> ep_bit((uint8_t)s->w_index)) & 1u;
        } else if (recip != 1 || s->w_index >= USB_NUM_INTERFACES) {
            return USB_EP0_STALL;
        }
        scratch[0] = (uint8_t)st;
        scratch[1] = (uint8_t)(st >> 8);
        *len = s->w_length < 2 ? s->w_length : 2;
        return USB_EP0_DATA_IN;
    }
    case 1:                     /* CLEAR_FEATURE */
    case 3:                     /* SET_FEATURE */
        if (in || s->w_length)
            return USB_EP0_STALL;
        if (recip == 2 && s->w_value == 0) {        /* ENDPOINT_HALT */
            if (!ep_known((uint8_t)s->w_index))
                return USB_EP0_STALL;
            unsigned bit = ep_bit((uint8_t)s->w_index);
            if (s->b_request == 3)
                d->halted |= (uint16_t)(1u << bit);
            else
                d->halted &= (uint16_t)~(1u << bit);
            return USB_EP0_STATUS;
        }
        if (recip == 0 && s->w_value == 1)          /* DEVICE_REMOTE_WAKEUP: accept, ignore */
            return USB_EP0_STATUS;
        return USB_EP0_STALL;
    default:
        return USB_EP0_STALL;
    }
}
