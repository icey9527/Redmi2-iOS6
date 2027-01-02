#ifndef USBUSER_H
#define USBUSER_H

#define USB_MUX_CLASS     "MSMUSB"
#define USB_MUX_MAX_IO    4096u  /* <= 4096 stays in IOUserClient inband struct buffers */
#define USB_MUX_MAX_CONNS 24u

enum {
    USB_MUX_STATUS    = 0, /* out[0]: 1 if usb_mux_connected(), else 0 */
    USB_MUX_READ      = 1, /* struct_out[0..USB_MUX_MAX_IO]: up to cap bytes from rx_ring */
    USB_MUX_WRITE     = 2, /* struct_in[0..USB_MUX_MAX_IO], out[0]: bytes queued to tx_ring */
    USB_MUX_TCP_OPEN  = 3, /* in[0]=dport, out[0]=slot (0..7) or 0xffffffff */
    USB_MUX_TCP_STATE = 4, /* in[0]=slot, out[0]: 0=opening 1=open 2=eof 3=err */
    USB_MUX_TCP_READ  = 5, /* in[0]=slot, struct_out[0..cap] -> bytes read */
    USB_MUX_TCP_WRITE = 6, /* in[0]=slot, struct_in[0..len], out[0]=queued */
    USB_MUX_TCP_CLOSE = 7, /* in[0]=slot */
    USB_MUX_TCP_FIN   = 8, /* in[0]=slot (half-close write side after tx drains) */
    USB_MUX_NSEL
};

#endif
