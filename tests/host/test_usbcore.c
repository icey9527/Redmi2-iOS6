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

    printf("usbcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
