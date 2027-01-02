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
    4,                  /* bNumConfigurations (MUST be > 1 or AppleLowerFilter.sys sets &RESTORE_MODE!) */
};

/* Config 1/2: minimal PTP-only (never selected when AppleMobileDeviceService runs). */
static const uint8_t config_desc_ptp[] = {
    9, 2, LE16(39), 1, 1, 4, 0xc0, 250,
    9, 4, 0, 0, 3, 6, 1, 1, 0,
    7, 5, USB_EP_PTP_OUT, 2, LE16(USB_BULK_MAX_PACKET), 0,
    7, 5, USB_EP_PTP_IN, 2, LE16(USB_BULK_MAX_PACKET), 0,
    7, 5, USB_EP_PTP_INTR, 3, LE16(64), 1,
};
_Static_assert(sizeof(config_desc_ptp) == 39, "config_desc_ptp");

/* Config 3 (and 4): interface 0 PTP (dumb: endpoints exist, requests stall),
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

static uint16_t config_desc_idx(unsigned index, uint8_t *out, uint16_t cap)
{
    const uint8_t *src = (index < 2) ? config_desc_ptp : config_desc;
    uint16_t total = (index < 2) ? (uint16_t)sizeof(config_desc_ptp) : (uint16_t)sizeof(config_desc);
    uint16_t n = cap < total ? cap : total;
    for (uint16_t i = 0; i < n; i++)
        out[i] = src[i];
    if (n > 5)
        out[5] = (uint8_t)(index + 1u); /* bConfigurationValue = 1..4 */
    return total;
}

uint16_t usb_config_descriptor(uint8_t *out, uint16_t cap)
{
    return config_desc_idx(2u, out, cap);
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
    if (type == 0x40u && recip == 0) {
        /* AppleLowerFilter.sys preferred-configuration query (0xC0/0x45 -> 3) */
        if (in && s->b_request == 0x45u && s->w_value == 0 && s->w_index == 0 && s->w_length >= 1) {
            scratch[0] = USB_CONFIG_VALUE;
            *len = 1;
            return USB_EP0_DATA_IN;
        }
        /* Apple USB charging-current request (0x40/0x40, wLength=0): accept cleanly */
        if (!in && s->b_request == 0x40u && s->w_length == 0)
            return USB_EP0_STATUS;
        return USB_EP0_STALL;
    }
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
        } else if (kind == 2 && index < 4u) {
            total = config_desc_idx(index, scratch, sizeof(scratch));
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
        if (s->w_value > 4u)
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

/* ---- ChipIdea construction helpers ---- */

uint32_t ci_epctrl_enable(uint32_t cur, int in, unsigned type)
{
    if (in) {
        cur &= ~((3u << 18) | CI_EPCTRL_TXS);
        cur |= (type << 18) | CI_EPCTRL_TXE | CI_EPCTRL_TXR;
    } else {
        cur &= ~((3u << 2) | CI_EPCTRL_RXS);
        cur |= (type << 2) | CI_EPCTRL_RXE | CI_EPCTRL_RXR;
    }
    return cur;
}

void ci_dtd_init(struct ci_dtd *dtd, uint32_t buf_phys, uint32_t len)
{
    dtd->next = CI_DTD_TERMINATE;
    dtd->token = (len << 16) | CI_DTD_IOC | CI_DTD_ACTIVE;
    for (unsigned i = 0; i < 5; i++)
        dtd->buf[i] = (buf_phys & ~0xfffu) + i * 0x1000u;
    dtd->buf[0] = buf_phys;         /* keep the page offset in the first */
    dtd->pad = 0;
}

uint32_t ci_dqh_cap(unsigned max_packet, int interrupt_on_setup)
{
    return (max_packet << 16) | (1u << 29) |
           (interrupt_on_setup ? (1u << 15) : 0u);
}

void usb_setup_parse(const uint8_t raw[8], struct usb_setup *s)
{
    s->bm_request_type = raw[0];
    s->b_request = raw[1];
    s->w_value = (uint16_t)(raw[2] | (raw[3] << 8));
    s->w_index = (uint16_t)(raw[4] | (raw[5] << 8));
    s->w_length = (uint16_t)(raw[6] | (raw[7] << 8));
}

enum usb_mode usb_mode_decide(int vbus, int id_high)
{
    if (!vbus)
        return USB_MODE_OFF;
    return id_high ? USB_MODE_GADGET : USB_MODE_CHARGE_ONLY;
}

/* ---- usbmux frame header (all big-endian on the wire) ---- */

static uint16_t rd16be(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}
static void wr16be(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static void wr32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

int usbmux_hdr_parse(const uint8_t *buf, unsigned len, unsigned version_hint,
                     struct usbmux_hdr *h)
{
    if (len < 8)
        return 1;
    h->protocol = rd32be(buf);
    h->length = rd32be(buf + 4);
    h->tx_seq = h->rx_seq = 0;
    h->major = h->minor = 0;
    h->sport = h->dport = 0;
    h->seq = h->ack = 0;
    h->flags = 0;
    if (h->length < 8 || h->length > 0x100000u)
        return -1;
    /* USBMUX_PROTO_VERSION is ALWAYS 20 bytes (8-byte base, no 0xfeedface magic) even in v2. */
    if (h->protocol == USBMUX_PROTO_VERSION) {
        if (len < 20u)
            return 1;
        h->version = 1u;
        h->major = rd32be(buf + 8);
        h->minor = rd32be(buf + 12);
        h->hdr_len = 20u;
        return h->length < h->hdr_len ? -1 : 0;
    }
    unsigned version = version_hint;
    if (!version) {
        if (len < 12)
            return 1;
        version = rd32be(buf + 8) == USBMUX_MAGIC ? 2u : 1u;
    }
    h->version = version;
    unsigned base = version >= 2 ? 16u : 8u;
    if (len < base)
        return 1;
    if (version >= 2) {
        if (rd32be(buf + 8) != USBMUX_MAGIC)
            return -1;
        h->tx_seq = rd16be(buf + 12);
        h->rx_seq = rd16be(buf + 14);
    }
    if (h->protocol == USBMUX_PROTO_TCP) {
        if (len < base + 20)
            return 1;
        const uint8_t *t = buf + base;
        h->sport = rd16be(t);
        h->dport = rd16be(t + 2);
        h->seq = rd32be(t + 4);
        h->ack = rd32be(t + 8);
        unsigned doff = (unsigned)(t[12] >> 4) * 4u;
        if (doff < 20)
            return -1;
        h->flags = t[13];
        h->hdr_len = base + doff;
    } else {
        h->hdr_len = base;          /* control/setup: payload follows */
    }
    return h->length < h->hdr_len ? -1 : 0;
}

unsigned usbmux_hdr_build(uint8_t *buf, const struct usbmux_hdr *h)
{
    if (h->protocol == USBMUX_PROTO_VERSION) {
        wr32be(buf, h->protocol);
        wr32be(buf + 4, 20u);
        wr32be(buf + 8, h->major);
        wr32be(buf + 12, h->minor);
        wr32be(buf + 16, 0);
        return 20u;
    }
    unsigned base = h->version >= 2 ? 16u : 8u;
    wr32be(buf, h->protocol);
    wr32be(buf + 4, h->length);
    if (h->version >= 2) {
        wr32be(buf + 8, USBMUX_MAGIC);
        wr16be(buf + 12, h->tx_seq);
        wr16be(buf + 14, h->rx_seq);
    }
    if (h->protocol == USBMUX_PROTO_TCP) {
        uint8_t *t = buf + base;
        wr16be(t, h->sport);
        wr16be(t + 2, h->dport);
        wr32be(t + 4, h->seq);
        wr32be(t + 8, h->ack);
        t[12] = 5u << 4;            /* 20-byte TCP-like header */
        t[13] = h->flags;
        t[14] = 0xff; t[15] = 0xff; /* window */
        t[16] = t[17] = t[18] = t[19] = 0;
        return base + 20;
    }
    return base;
}
