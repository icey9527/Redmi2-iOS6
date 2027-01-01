#include <stdio.h>
#include <string.h>
#include "usbcore.h"
static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static enum usb_ep0_action setup(struct usb_dev *d, uint8_t type, uint8_t req,
                                 uint16_t value, uint16_t index, uint16_t length,
                                 const uint8_t **data, uint16_t *len)
{
    struct usb_setup s = { type, req, value, index, length };
    return usb_ep0_setup(d, &s, data, len);
}

int main(void)
{
    struct usb_dev d;
    memset(&d, 0, sizeof(d));
    strcpy(d.serial, "0123456789abcdef0123456789abcdef01234567");
    usb_dev_reset(&d);
    const uint8_t *data;
    uint16_t len;

    /* Device descriptor: composite, EP0 64, one configuration. */
    CHECK(setup(&d, 0x80, 6, 0x0100, 0, 64, &data, &len) == USB_EP0_DATA_IN);
    CHECK(len == 18 && data[0] == 18 && data[1] == 1 && data[7] == 64);
    CHECK(data[8] == (USB_ID_VENDOR & 0xff) && data[10] == (USB_ID_PRODUCT & 0xff));
    CHECK(data[17] == 1);
    /* Short read (Windows asks 8 first) truncates, does not stall. */
    CHECK(setup(&d, 0x80, 6, 0x0100, 0, 8, &data, &len) == USB_EP0_DATA_IN && len == 8);

    /* Config: value 3, mux is interface 1 FF/FE/02 bulk 04/85. */
    CHECK(setup(&d, 0x80, 6, 0x0200, 0, 255, &data, &len) == USB_EP0_DATA_IN);
    CHECK(len == 62 && data[1] == 2 && (data[2] | (data[3] << 8)) == 62);
    CHECK(data[4] == 2 && data[5] == USB_CONFIG_VALUE && data[7] == 0xc0);
    CHECK(data[9 + 30 + 2] == 1);                    /* IF1 number */
    CHECK(data[9 + 30 + 5] == 0xff && data[9 + 30 + 6] == 0xfe && data[9 + 30 + 7] == 0x02);
    CHECK(data[62 - 14 + 2] == USB_EP_MUX_OUT && data[62 - 7 + 2] == USB_EP_MUX_IN);
    CHECK(setup(&d, 0x80, 6, 0x0201, 0, 255, &data, &len) == USB_EP0_STALL);

    /* Strings: LANGID, manufacturer, serial = UDID. */
    CHECK(setup(&d, 0x80, 6, 0x0300, 0, 255, &data, &len) == USB_EP0_DATA_IN && len == 4);
    CHECK(setup(&d, 0x80, 6, 0x0303, 0, 255, &data, &len) == USB_EP0_DATA_IN);
    CHECK(len == 2 + 2 * 40 && data[2] == '0' && data[3] == 0);
    CHECK(setup(&d, 0x80, 6, 0x0309, 0, 255, &data, &len) == USB_EP0_STALL);

    /* SET_ADDRESS applies only after the status stage. */
    CHECK(setup(&d, 0x00, 5, 7, 0, 0, &data, &len) == USB_EP0_STATUS);
    CHECK(d.address == 0);
    usb_dev_status_done(&d);
    CHECK(d.address == 7);
    CHECK(setup(&d, 0x00, 5, 200, 0, 0, &data, &len) == USB_EP0_STALL);

    /* Configuration: only 0 and 3. */
    CHECK(setup(&d, 0x00, 9, 1, 0, 0, &data, &len) == USB_EP0_STALL);
    CHECK(setup(&d, 0x00, 9, USB_CONFIG_VALUE, 0, 0, &data, &len) == USB_EP0_STATUS);
    CHECK(setup(&d, 0x80, 8, 0, 0, 1, &data, &len) == USB_EP0_DATA_IN && data[0] == 3);

    /* Endpoint halt set/clear/status; unknown endpoint stalls. */
    CHECK(setup(&d, 0x02, 3, 0, USB_EP_MUX_IN, 0, &data, &len) == USB_EP0_STATUS);
    CHECK(setup(&d, 0x82, 0, 0, USB_EP_MUX_IN, 2, &data, &len) == USB_EP0_DATA_IN && data[0] == 1);
    CHECK(setup(&d, 0x02, 1, 0, USB_EP_MUX_IN, 0, &data, &len) == USB_EP0_STATUS);
    CHECK(setup(&d, 0x82, 0, 0, USB_EP_MUX_IN, 2, &data, &len) == USB_EP0_DATA_IN && data[0] == 0);
    CHECK(setup(&d, 0x82, 0, 0, 0x86, 2, &data, &len) == USB_EP0_STALL);

    /* Interface alt setting 0 only; class/vendor requests stall, never hang. */
    CHECK(setup(&d, 0x01, 11, 0, 1, 0, &data, &len) == USB_EP0_STATUS);
    CHECK(setup(&d, 0x01, 11, 1, 1, 0, &data, &len) == USB_EP0_STALL);
    CHECK(setup(&d, 0xa1, 0xfe, 0, 0, 1, &data, &len) == USB_EP0_STALL);
    CHECK(setup(&d, 0x40, 0x01, 0, 0, 0, &data, &len) == USB_EP0_STALL);

    /* Bus reset clears address/configuration, keeps the serial. */
    usb_dev_reset(&d);
    CHECK(d.address == 0 && d.configuration == 0 && d.serial[0] == '0');

    /* Setup packet parsing (little-endian on the wire). */
    {
        const uint8_t raw[8] = { 0x80, 6, 0x00, 0x02, 0, 0, 0xff, 0x00 };
        struct usb_setup s;
        usb_setup_parse(raw, &s);
        CHECK(s.bm_request_type == 0x80 && s.b_request == 6 &&
              s.w_value == 0x0200 && s.w_length == 255);
    }

    /* ENDPTCTRL construction preserves the other half, resets toggle. */
    {
        uint32_t c = ci_epctrl_enable(0, 0, CI_EP_TYPE_BULK);
        CHECK(c == (CI_EPCTRL_RXE | CI_EPCTRL_RXR | (2u << 2)));
        c = ci_epctrl_enable(c | CI_EPCTRL_TXS, 1, CI_EP_TYPE_INTR);
        CHECK((c & CI_EPCTRL_RXE) && (c & CI_EPCTRL_TXE) && !(c & CI_EPCTRL_TXS));
        CHECK(((c >> 18) & 3u) == CI_EP_TYPE_INTR);
        CHECK(CI_EP_BIT(4, 0) == (1u << 4) && CI_EP_BIT(5, 1) == (1u << 21));
    }

    /* dTD: token, page pointers with the first offset kept. */
    {
        struct ci_dtd dtd;
        ci_dtd_init(&dtd, 0x8d001234u, 8192);
        CHECK(dtd.next == CI_DTD_TERMINATE);
        CHECK(CI_DTD_BYTES(dtd.token) == 8192);
        CHECK(dtd.token & CI_DTD_ACTIVE && dtd.token & CI_DTD_IOC);
        CHECK(dtd.buf[0] == 0x8d001234u && dtd.buf[1] == 0x8d002000u &&
              dtd.buf[4] == 0x8d005000u);
        ci_dtd_init(&dtd, 0x8d000000u, 0);
        CHECK(CI_DTD_BYTES(dtd.token) == 0);
        CHECK(ci_dqh_cap(512, 0) == ((512u << 16) | (1u << 29)));
        CHECK(ci_dqh_cap(64, 1) == ((64u << 16) | (1u << 29) | (1u << 15)));
        struct ci_dqh qh;
        CHECK((char *)qh.setup - (char *)&qh == 40);   /* hw setup buffer */
        CHECK(sizeof(qh) == 64 && sizeof(struct ci_dtd) == 32);
    }

    /* Charge vs data: VBUS + ID high is the only gadget case. */
    CHECK(usb_mode_decide(0, 1) == USB_MODE_OFF);
    CHECK(usb_mode_decide(0, 0) == USB_MODE_OFF);
    CHECK(usb_mode_decide(1, 1) == USB_MODE_GADGET);
    CHECK(usb_mode_decide(1, 0) == USB_MODE_CHARGE_ONLY);

    /* usbmux v2 version packet round-trip (big-endian, magic, seqs). */
    {
        uint8_t buf[64];
        struct usbmux_hdr h = { .version = 2, .protocol = USBMUX_PROTO_VERSION,
                                .length = 28, .tx_seq = 0, .rx_seq = 0xffff,
                                .major = 2, .minor = 0 };
        CHECK(usbmux_hdr_build(buf, &h) == 28);
        CHECK(buf[0] == 0 && buf[7] == 28);             /* protocol, length BE */
        CHECK(buf[8] == 0xfe && buf[9] == 0xed);        /* magic BE */
        struct usbmux_hdr p;
        CHECK(usbmux_hdr_parse(buf, 28, 0, &p) == 0);
        CHECK(p.version == 2 && p.major == 2 && p.rx_seq == 0xffff &&
              p.hdr_len == 28);
        CHECK(usbmux_hdr_parse(buf, 10, 0, &p) == 1);   /* needs more */
        buf[8] = 0;
        CHECK(usbmux_hdr_parse(buf, 28, 2, &p) == -1);  /* bad magic */
    }

    /* usbmux TCP SYN to lockdownd, v1 and v2. */
    for (unsigned ver = 1; ver <= 2; ver++) {
        uint8_t buf[64];
        struct usbmux_hdr h = { .version = ver, .protocol = USBMUX_PROTO_TCP,
                                .sport = 40000, .dport = USBMUX_LOCKDOWN_PORT,
                                .seq = 1, .flags = USBMUX_SYN };
        h.length = (ver == 2 ? 36u : 28u);
        CHECK(usbmux_hdr_build(buf, &h) == h.length);
        struct usbmux_hdr p;
        CHECK(usbmux_hdr_parse(buf, h.length, ver, &p) == 0);
        CHECK(p.sport == 40000 && p.dport == 62078 && p.flags == USBMUX_SYN);
        CHECK(p.hdr_len == h.length);
    }

    printf("usbcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
