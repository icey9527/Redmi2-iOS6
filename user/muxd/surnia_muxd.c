/*
 * surnia_muxd: minimal userland bridge between MSMUSB (ChipIdea bulk EP 04/85)
 * and iOS 6 localhost TCP services (lockdownd 127.0.0.1:62078 + StartService).
 * Reuses kext/msmio/usbcore.c usbmux_hdr_parse / usbmux_hdr_build.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "usbcore.h"
#include "usbuser.h"

/* Minimal IOKit declarations (matches gpu/toolchain/stubs/IOKit.tbd). */
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef const void *CFDictionaryRef;
typedef void *CFMutableDictionaryRef;

extern const mach_port_t kIOMasterPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t master, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t svc, task_port_t task, uint32_t type, io_connect_t *conn);
extern kern_return_t IOServiceClose(io_connect_t conn);
extern kern_return_t IOObjectRelease(io_object_t obj);
extern kern_return_t IOConnectCallMethod(io_connect_t conn, uint32_t selector,
                                         const uint64_t *in, uint32_t nin,
                                         const void *struct_in, size_t struct_in_size,
                                         uint64_t *out, uint32_t *nout,
                                         void *struct_out, size_t *struct_out_size);

#define MAX_CONNS ((int)USB_MUX_MAX_CONNS)
#define TCP_WIN   32768u
#define TX_CHUNK  3840u /* 3840 + 36 <= USB_MUX_MAX_IO (4096) */

static int g_logfd = -1;
static void mlog(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0)
        return;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    (void)write(2, buf, (size_t)n);
    if (g_logfd >= 0)
        (void)write(g_logfd, buf, (size_t)n);
}

struct mux_conn {
    int used, slot, connecting, fin_rx, fin_tx, need_ack;
    uint16_t sport, dport;
    uint32_t my_seq, peer_seq;
    uint8_t to_sock[TCP_WIN];
    size_t to_sock_len;
};

static io_connect_t g_conn;
static uint8_t g_rxbuf[70000];
static size_t g_rxlen;
static unsigned g_mux_ver;
static uint16_t g_dev_tx_seq, g_host_tx_seq;
static struct mux_conn g_conns[MAX_CONNS];

static int usb_connected(void)
{
    uint64_t out = 0;
    uint32_t nout = 1;
    if (IOConnectCallMethod(g_conn, USB_MUX_STATUS, NULL, 0, NULL, 0,
                            &out, &nout, NULL, NULL) != 0)
        return 0;
    return out != 0;
}

static int usb_read_once(uint8_t *dst, size_t cap)
{
    size_t sz = cap > USB_MUX_MAX_IO ? USB_MUX_MAX_IO : cap;
    if (IOConnectCallMethod(g_conn, USB_MUX_READ, NULL, 0, NULL, 0,
                            NULL, NULL, dst, &sz) != 0)
        return -1;
    return (int)sz;
}

static int usb_send_all(const uint8_t *data, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > USB_MUX_MAX_IO)
            chunk = USB_MUX_MAX_IO;
        uint64_t out = 0;
        uint32_t nout = 1;
        kern_return_t kr = IOConnectCallMethod(g_conn, USB_MUX_WRITE, NULL, 0,
                                               data + off, chunk, &out, &nout,
                                               NULL, NULL);
        if (kr != 0)
            return -1;
        if (out > 0) {
            off += (size_t)out;
            if ((size_t)out < chunk) {
                if (!usb_connected())
                    return -1;
                usleep(1000);
            }
        } else {
            if (!usb_connected())
                return -1;
            usleep(1000);
        }
    }
    return 0;
}

static int usb_send_frame(const struct usbmux_hdr *in, const void *payload, size_t plen)
{
    uint8_t pkt[USB_MUX_MAX_IO];
    struct usbmux_hdr h = *in;
    h.version = g_mux_ver ? g_mux_ver : 2u;
    h.tx_seq = g_dev_tx_seq++;
    h.rx_seq = g_host_tx_seq;
    unsigned base = (h.protocol == USBMUX_PROTO_VERSION || h.version < 2) ? 8u : 16u;
    unsigned hlen = (h.protocol == USBMUX_PROTO_VERSION) ? base + 12u :
                    (h.protocol == USBMUX_PROTO_TCP) ? base + 20u : base;
    if (hlen + plen > sizeof(pkt))
        return -1;
    h.length = (uint32_t)(hlen + plen);
    unsigned built = usbmux_hdr_build(pkt, &h);
    if (plen && payload)
        memcpy(pkt + built, payload, plen);
    return usb_send_all(pkt, built + plen);
}

static int ktcp_open_slot(uint16_t dport)
{
    uint64_t in = dport, out = 0xffffffffu;
    uint32_t nout = 1;
    if (IOConnectCallMethod(g_conn, USB_MUX_TCP_OPEN, &in, 1, NULL, 0,
                            &out, &nout, NULL, NULL) != 0)
        return -1;
    return out < MAX_CONNS ? (int)out : -1;
}

static int ktcp_state_slot(int slot)
{
    uint64_t in = (uint64_t)slot, out = 3;
    uint32_t nout = 1;
    if (IOConnectCallMethod(g_conn, USB_MUX_TCP_STATE, &in, 1, NULL, 0,
                            &out, &nout, NULL, NULL) != 0)
        return 3;
    return (int)out;
}

static int ktcp_read_slot(int slot, uint8_t *dst, size_t cap)
{
    uint64_t in = (uint64_t)slot;
    size_t sz = cap > USB_MUX_MAX_IO ? USB_MUX_MAX_IO : cap;
    if (IOConnectCallMethod(g_conn, USB_MUX_TCP_READ, &in, 1, NULL, 0,
                            NULL, NULL, dst, &sz) != 0)
        return -1;
    return (int)sz;
}

static int ktcp_write_slot(int slot, const uint8_t *src, size_t len)
{
    uint64_t in = (uint64_t)slot, out = 0;
    uint32_t nout = 1;
    size_t chunk = len > USB_MUX_MAX_IO ? USB_MUX_MAX_IO : len;
    if (IOConnectCallMethod(g_conn, USB_MUX_TCP_WRITE, &in, 1, src, chunk,
                            &out, &nout, NULL, NULL) != 0)
        return -1;
    return (int)out;
}

static void ktcp_fin_slot(int slot)
{
    uint64_t in = (uint64_t)slot;
    (void)IOConnectCallMethod(g_conn, USB_MUX_TCP_FIN, &in, 1, NULL, 0,
                              NULL, NULL, NULL, NULL);
}

static void ktcp_close_slot(int slot)
{
    uint64_t in = (uint64_t)slot;
    (void)IOConnectCallMethod(g_conn, USB_MUX_TCP_CLOSE, &in, 1, NULL, 0,
                              NULL, NULL, NULL, NULL);
}

static void conn_close(struct mux_conn *c)
{
    if (!c->used)
        return;
    if (c->slot >= 0)
        ktcp_close_slot(c->slot);
    memset(c, 0, sizeof(*c));
    c->slot = -1;
}

static void close_all_conns(void)
{
    for (int i = 0; i < MAX_CONNS; i++)
        conn_close(&g_conns[i]);
}

static void send_tcp_raw(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                         uint8_t flags, const void *data, size_t len)
{
    struct usbmux_hdr h;
    memset(&h, 0, sizeof(h));
    h.protocol = USBMUX_PROTO_TCP;
    h.sport = sport;
    h.dport = dport;
    h.seq = seq;
    h.ack = ack;
    h.flags = flags;
    (void)usb_send_frame(&h, data, len);
}

static void send_tcp(struct mux_conn *c, uint8_t flags, const void *data, size_t len)
{
    send_tcp_raw(c->dport, c->sport, c->my_seq, c->peer_seq, flags, data, len);
    c->my_seq += (uint32_t)len;
    if (flags & (USBMUX_SYN | USBMUX_FIN))
        c->my_seq += 1u;
}

static struct mux_conn *find_conn(uint16_t sport, uint16_t dport)
{
    for (int i = 0; i < MAX_CONNS; i++)
        if (g_conns[i].used && g_conns[i].sport == sport && g_conns[i].dport == dport)
            return &g_conns[i];
    return NULL;
}

static struct mux_conn *alloc_conn(void)
{
    for (int i = 0; i < MAX_CONNS; i++)
        if (!g_conns[i].used) {
            memset(&g_conns[i], 0, sizeof(g_conns[i]));
            g_conns[i].used = 1;
            g_conns[i].slot = -1;
            return &g_conns[i];
        }
    return NULL;
}

static void handle_frame(const struct usbmux_hdr *h, const uint8_t *payload, size_t plen)
{
    if (h->version >= 2)
        g_host_tx_seq = h->tx_seq;

    if (h->protocol == USBMUX_PROTO_VERSION) {
        close_all_conns();
        g_mux_ver = (h->major >= 2u) ? 2u : 1u;
        g_dev_tx_seq = 0;
        struct usbmux_hdr reply;
        memset(&reply, 0, sizeof(reply));
        reply.protocol = USBMUX_PROTO_VERSION;
        reply.major = g_mux_ver;
        reply.minor = 0;
        int sret = usb_send_frame(&reply, NULL, 0);
        mlog("surnia_muxd: version %u handshake (host major=%u minor=%u) send=%d\n",
             g_mux_ver, h->major, h->minor, sret);
        return;
    }

    if (h->protocol != USBMUX_PROTO_TCP)
        return;

    struct mux_conn *c = find_conn(h->sport, h->dport);
    if (h->flags & USBMUX_RST) {
        if (c)
            conn_close(c);
        return;
    }

    if (!c) {
        if (!(h->flags & USBMUX_SYN)) {
            send_tcp_raw(h->dport, h->sport, h->ack, h->seq + (uint32_t)plen,
                         USBMUX_RST, NULL, 0);
            return;
        }
        c = alloc_conn();
        if (!c) {
            send_tcp_raw(h->dport, h->sport, 0, h->seq + 1u, USBMUX_RST, NULL, 0);
            return;
        }
        int slot = ktcp_open_slot(h->dport);
        mlog("surnia_muxd: SYN %u->%u ktcp slot=%d\n",
             (unsigned)h->sport, (unsigned)h->dport, slot);
        if (slot < 0) {
            conn_close(c);
            send_tcp_raw(h->dport, h->sport, 0, h->seq + 1u, USBMUX_RST, NULL, 0);
            return;
        }
        c->slot = slot;
        c->sport = h->sport;
        c->dport = h->dport;
        c->peer_seq = h->seq + 1u;
        c->my_seq = 0;
        c->connecting = 1;
        return;
    }

    if (plen > 0) {
        if (h->seq == c->peer_seq && (TCP_WIN - c->to_sock_len) >= plen) {
            memcpy(c->to_sock + c->to_sock_len, payload, plen);
            c->to_sock_len += plen;
            c->peer_seq += (uint32_t)plen;
            if (c->to_sock_len <= TCP_WIN / 2) {
                c->need_ack = 0;
                send_tcp(c, USBMUX_ACK, NULL, 0);
            } else {
                c->need_ack = 1;
            }
        } else if ((int32_t)(h->seq - c->peer_seq) < 0) {
            send_tcp(c, USBMUX_ACK, NULL, 0);
        } else {
            mlog("surnia_muxd: seq mis got=%u want=%u plen=%zu\n",
                 h->seq, c->peer_seq, plen);
        }
    }

    if ((h->flags & USBMUX_FIN) && !c->fin_rx && h->seq + (uint32_t)plen == c->peer_seq) {
        c->fin_rx = 1;
        c->peer_seq += 1u;
        if (c->to_sock_len == 0 && !c->connecting)
            ktcp_fin_slot(c->slot);
        send_tcp(c, USBMUX_ACK, NULL, 0);
    }
}

static void drain_usb(int *got_any)
{
    for (;;) {
        if (sizeof(g_rxbuf) - g_rxlen < USB_MUX_MAX_IO)
            break;
        int n = usb_read_once(g_rxbuf + g_rxlen, USB_MUX_MAX_IO);
        if (n <= 0)
            break;
        g_rxlen += (size_t)n;
        *got_any = 1;
    }

    while (g_rxlen > 0) {
        struct usbmux_hdr h;
        int rc = usbmux_hdr_parse(g_rxbuf, (unsigned)g_rxlen, g_mux_ver, &h);
        if (rc == 1)
            break;
        if (rc < 0 || h.length > sizeof(g_rxbuf)) {
            mlog("surnia_muxd: bad hdr rc=%d proto=%u len=%u rxlen=%zu\n",
                 rc, h.protocol, h.length, g_rxlen);
            g_rxlen = 0;
            break;
        }
        if (g_rxlen < h.length)
            break;
        handle_frame(&h, g_rxbuf + h.hdr_len, (size_t)(h.length - h.hdr_len));
        size_t rem = g_rxlen - h.length;
        if (rem)
            memmove(g_rxbuf, g_rxbuf + h.length, rem);
        g_rxlen = rem;
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    g_logfd = open("/private/var/surnia-muxd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    mlog("surnia_muxd: v7 ktcp start pid=%d uid=%d\n", (int)getpid(), (int)getuid());
    for (int i = 0; i < MAX_CONNS; i++)
        g_conns[i].slot = -1;

    int tries = 0;
    while (!g_conn) {
        io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault,
                                                       IOServiceMatching(USB_MUX_CLASS));
        if (svc) {
            kern_return_t kr = IOServiceOpen(svc, mach_task_self_, 0, &g_conn);
            IOObjectRelease(svc);
            if (kr != 0) {
                if (tries < 5)
                    mlog("surnia_muxd: IOServiceOpen failed kr=%#x\n", (unsigned)kr);
                g_conn = 0;
            }
        } else if (tries == 0 || tries == 10 || tries == 30) {
            mlog("surnia_muxd: MSMUSB not found (try %d)\n", tries);
        }
        tries++;
        if (!g_conn)
            usleep(500000);
    }
    mlog("surnia_muxd: attached to %s conn=%u (tries=%d)\n", USB_MUX_CLASS, (unsigned)g_conn, tries);

    for (;;) {
        if (!usb_connected()) {
            close_all_conns();
            g_rxlen = 0;
            g_mux_ver = 0;
            g_dev_tx_seq = g_host_tx_seq = 0;
            usleep(200000);
            continue;
        }

        int got_usb = 0, did_work = 0;
        drain_usb(&got_usb);

        for (int i = 0; i < MAX_CONNS; i++) {
            struct mux_conn *c = &g_conns[i];
            if (!c->used || c->slot < 0)
                continue;

            int st = ktcp_state_slot(c->slot);
            if (c->connecting) {
                if (st == 0)
                    continue;
                if (st == 3) {
                    mlog("surnia_muxd: conn %u ktcp err\n", (unsigned)c->dport);
                    send_tcp(c, USBMUX_RST, NULL, 0);
                    conn_close(c);
                    continue;
                }
                mlog("surnia_muxd: conn %u ktcp connected st=%d\n", (unsigned)c->dport, st);
                c->connecting = 0;
                send_tcp(c, USBMUX_SYN | USBMUX_ACK, NULL, 0);
                if (c->fin_rx && c->to_sock_len == 0)
                    ktcp_fin_slot(c->slot);
                did_work = 1;
            }

            if (c->to_sock_len > 0) {
                int s = ktcp_write_slot(c->slot, c->to_sock, c->to_sock_len);
                if (s > 0) {
                    static unsigned tx_logs;
                    if (c->dport == USBMUX_LOCKDOWN_PORT && tx_logs < 12) {
                        tx_logs++;
                        mlog("surnia_muxd: send %u len=%zu rc=%d\n",
                             (unsigned)c->dport, c->to_sock_len, s);
                    }
                    size_t rem = c->to_sock_len - (size_t)s;
                    if (rem)
                        memmove(c->to_sock, c->to_sock + s, rem);
                    c->to_sock_len = rem;
                    if (c->need_ack && rem <= TCP_WIN / 2) {
                        c->need_ack = 0;
                        send_tcp(c, USBMUX_ACK, NULL, 0);
                    }
                    if (rem == 0 && c->fin_rx)
                        ktcp_fin_slot(c->slot);
                    did_work = 1;
                } else if (s < 0) {
                    send_tcp(c, USBMUX_RST, NULL, 0);
                    conn_close(c);
                    continue;
                }
            }

            if (!c->fin_tx) {
                uint8_t buf[TX_CHUNK];
                int r = ktcp_read_slot(c->slot, buf, sizeof(buf));
                if (r > 0) {
                    static unsigned rx_logs;
                    if (c->dport == USBMUX_LOCKDOWN_PORT && rx_logs < 12) {
                        rx_logs++;
                        mlog("surnia_muxd: recv %u rc=%d\n", (unsigned)c->dport, r);
                    }
                    send_tcp(c, USBMUX_ACK, buf, (size_t)r);
                    did_work = 1;
                } else if (r < 0) {
                    send_tcp(c, USBMUX_RST, NULL, 0);
                    conn_close(c);
                    continue;
                } else if (st == 2) {
                    mlog("surnia_muxd: recv %u EOF\n", (unsigned)c->dport);
                    c->fin_tx = 1;
                    send_tcp(c, USBMUX_FIN | USBMUX_ACK, NULL, 0);
                    did_work = 1;
                } else if (st == 3) {
                    mlog("surnia_muxd: recv %u ERR\n", (unsigned)c->dport);
                    send_tcp(c, USBMUX_RST, NULL, 0);
                    conn_close(c);
                    continue;
                }
            }

            if (c->used && c->fin_rx && c->fin_tx && c->to_sock_len == 0)
                conn_close(c);
        }

        if (!got_usb && !did_work)
            usleep(2000);
    }
}
