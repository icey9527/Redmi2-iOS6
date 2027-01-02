#ifndef USBUSER_H
#define USBUSER_H

#define USB_MUX_CLASS  "MSMUSB"
#define USB_MUX_MAX_IO 4096u  /* <= 4096 stays in IOUserClient inband struct buffers */

enum {
    USB_MUX_STATUS = 0, /* out[0]: 1 if usb_mux_connected(), else 0 */
    USB_MUX_READ   = 1, /* struct_out[0..USB_MUX_MAX_IO]: up to cap bytes from rx_ring */
    USB_MUX_WRITE  = 2, /* struct_in[0..USB_MUX_MAX_IO], out[0]: bytes queued to tx_ring */
    USB_MUX_NSEL
};

#endif
