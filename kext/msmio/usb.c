/*
 * USB device mode on the MSM8916 ChipIdea controller (usb@78d9000):
 * clocks, the 8x16 ULPI PHY, EP0 enumeration and the bulk endpoints the
 * usbmux interface needs. Polling thread, like the rest of this port
 * (no GIC SPI delivery to IOInterruptEventSource yet); 1 ms while a
 * cable is in, 250 ms while it is not. Enumeration timing tolerates
 * that easily; bulk throughput is capped by it until interrupts land.
 *
 * Charge vs data: VBUS is PM8916 0x1310 bit1 (usbin_valid, the only
 * authoritative bit -- see docs/USB-PLAN.md), the ID pin is TLMM
 * GPIO110 pulled up. VBUS + ID high runs the gadget (charge + data);
 * VBUS + ID low is an OTG cable asking for host mode, which is not
 * implemented, so the gadget stays off and the phone only charges;
 * no VBUS, everything off. Charging itself is the PMIC's business and
 * is untouched either way. Boot-args: msmusb=0 disables this driver,
 * msmusb=2 forces the gadget on (bench debug if VBUS/ID reads lie),
 * msmusbfs=1 forces full speed (EP0 debug only: the bulk descriptors
 * say 512, which a full-speed host will reject at SET_CONFIGURATION).
 *
 * What this does not do yet: the device-side usbmux bridge. Bulk OUT
 * bytes land in a ring (usb_mux_read) and bulk IN is fed from one
 * (usb_mux_write); the bridge daemon that answers the mux version
 * packet and forwards SYNs to lockdownd on 127.0.0.1:62078 still needs
 * a user client to reach those rings. Until then the first mux frame
 * is logged parsed, which is the proof the transport works.
 *
 * Register sequences follow mainline Linux: phy-qcom-8x16-usb.c (PHY),
 * phy-ulpi-viewport.c (ULPI access), chipidea udc.c (dQH/dTD/prime),
 * gcc-msm8916.c (clock offsets). Not device-verified yet; every stage
 * logs, so the first run says where it stopped.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "usbcore.h"
#include "usbuser.h"

/* GCC USB clock block (gcc-msm8916.c offsets from GCC_BASE). */
#define GCC_USB_HS_BCR          (GCC_BASE + 0x41000u)
#define GCC_USB_HS_SYSTEM_CBCR  (GCC_BASE + 0x41004u)
#define GCC_USB_HS_AHB_CBCR     (GCC_BASE + 0x41008u)
#define GCC_USB_HS_SYSTEM_CMD   (GCC_BASE + 0x41010u)
#define GCC_USB_HS_SYSTEM_CFG   (GCC_BASE + 0x41014u)
#define GCC_USB2A_PHY_BCR       (GCC_BASE + 0x41028u)
#define GCC_USB2A_PHY_SLEEP_CBCR (GCC_BASE + 0x4102cu)
#define GCC_USB_HS_PHY_CFG_CBCR (GCC_BASE + 0x41030u)
#define GCC_CBCR_ENABLE         (1u << 0)
#define GCC_CBCR_OFF            (1u << 31)

#define USB_ID_GPIO 110u

#define NEP 6                   /* EP0..EP5, both directions */
#define MUX_BUF 8192u
#define RING_SIZE 32768u
#define DMA_SIZE (128u * 1024u)

struct ep_state {
    struct ci_dtd *dtd;
    uint32_t dtd_phys;
    uint8_t *buf;
    uint32_t buf_phys;
    unsigned buf_cap;
    unsigned want;              /* bytes primed */
    int busy;
};

static volatile uint32_t *usb_regs;     /* 0x78d9000, 0x400 */
static volatile uint32_t *gcc_regs;     /* GCC_BASE+0x41000 */
static volatile uint32_t *tlmm_id;      /* GPIO110 config page */
static uint8_t *dma_va;
static uint32_t dma_phys;
static struct ci_dqh *dqh;              /* 2NEP entries, 2K aligned */
static struct ep_state eps[NEP][2];     /* [num][in] */
static struct usb_dev dev;
static int running;                     /* gadget is up (RUN set) */
static int bulk_on;                     /* SET_CONFIGURATION 3 seen */
static int force_mode;                  /* msmusb=2 */
static int force_fs;                    /* msmusbfs=1 */

static uint32_t n_reset, n_setup, n_stall, n_mux_rx, n_mux_tx, n_err;
static volatile int svc_up, uc_opens, uc_st, uc_rd, uc_wr;
static volatile uint32_t last_cfg;
static int mux_logged;
static uint32_t hb_cap, hb_portsc0, hb_tick, hb_vp, hb_phyc;
static int hb_r7, hb_r13, hb_vid, hb_pid, hb_func, hb_otg, hb_misc, hb_stage;

/* Bulk rings for the future usbmux bridge. Single producer/consumer
 * each (this thread vs the bridge), indices only move forward. */
static uint8_t rx_ring[RING_SIZE], tx_ring[RING_SIZE];
static volatile uint32_t rx_head, rx_tail, tx_head, tx_tail;
static void *mux_lock;
static int tx_need_zlp;

static uint32_t rd(unsigned off) { return usb_regs[off / 4]; }
static void wr(unsigned off, uint32_t v)
{
    __asm__ volatile("dsb sy" ::: "memory");
    usb_regs[off / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
static uint32_t gcc_rd(uint32_t phys) { return gcc_regs[(phys - (GCC_BASE + 0x41000u)) / 4]; }
static void gcc_wr(uint32_t phys, uint32_t v)
{
    __asm__ volatile("dsb sy" ::: "memory");
    gcc_regs[(phys - (GCC_BASE + 0x41000u)) / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* IOMallocContiguous memory is cached; the controller is not coherent
 * with it. flush_dcache (kern.h) cleans and invalidates. */
static void dma_sync(void *va, unsigned len)
{
    flush_dcache((uint32_t)(uintptr_t)va, len, 0);
    __asm__ volatile("dsb sy" ::: "memory");
}

static int wait_mask(volatile uint32_t *r, uint32_t mask, uint32_t want,
                     unsigned us)
{
    for (unsigned i = 0; i < us; i++) {
        if ((*r & mask) == want)
            return 0;
        IODelay(1);
    }
    return -1;
}

/* ---- ULPI viewport ---- */

static int ulpi_wait(uint32_t mask)
{
    return wait_mask(&usb_regs[CI_ULPI_VIEWPORT / 4], mask, 0, 2000);
}
static int ulpi_read(unsigned reg)
{
    wr(CI_ULPI_VIEWPORT, CI_ULPI_WAKEUP);
    if (ulpi_wait(CI_ULPI_WAKEUP))
        return -1;
    wr(CI_ULPI_VIEWPORT, CI_ULPI_RUN | ((reg & 0xffu) << 16));
    if (ulpi_wait(CI_ULPI_RUN))
        return -1;
    uint32_t vp = rd(CI_ULPI_VIEWPORT);
    if (reg == 0)
        hb_vp = vp;
    return (int)((vp >> 8) & 0xffu);
}
static int ulpi_write(unsigned reg, unsigned val)
{
    wr(CI_ULPI_VIEWPORT, CI_ULPI_WAKEUP);
    if (ulpi_wait(CI_ULPI_WAKEUP))
        return -1;
    wr(CI_ULPI_VIEWPORT,
       CI_ULPI_RUN | CI_ULPI_WRITE | ((reg & 0xffu) << 16) | (val & 0xffu));
    return ulpi_wait(CI_ULPI_RUN);
}

/* ---- endpoint priming ---- */

static void ep_flush(unsigned num, int in)
{
    uint32_t bit = CI_EP_BIT(num, in);
    if (!(rd(CI_ENDPTSTAT) & bit))
        return;
    wr(CI_ENDPTFLUSH, bit);
    wait_mask(&usb_regs[CI_ENDPTFLUSH / 4], bit, 0, 10000);
    wait_mask(&usb_regs[CI_ENDPTSTAT / 4], bit, 0, 10000);
    eps[num][in].busy = 0;
}

static int ep_prime(unsigned num, int in, unsigned len)
{
    struct ep_state *e = &eps[num][in];
    if (!e->dtd || len > e->buf_cap)
        return -1;
    ci_dtd_init(e->dtd, e->buf_phys, len);
    struct ci_dqh *q = &dqh[num * 2 + in];
    q->next_dtd = e->dtd_phys;                  /* terminate bit clear */
    q->token &= ~(CI_DTD_ACTIVE | CI_DTD_HALTED);
    dma_sync(e->dtd, sizeof(*e->dtd));
    if (in && len)
        dma_sync(e->buf, len);
    dma_sync(q, sizeof(*q));
    e->want = len;
    e->busy = 1;
    wr(CI_ENDPTPRIME, CI_EP_BIT(num, in));
    if (wait_mask(&usb_regs[CI_ENDPTPRIME / 4], CI_EP_BIT(num, in), 0, 10000)) {
        IOLog("msmusb: prime EP%u%s stuck (stat %08x)\n", num, in ? "IN" : "OUT",
              rd(CI_ENDPTSTAT));
        e->busy = 0;
        return -1;
    }
    return 0;
}

/* Bytes actually moved by a completed dTD; -1 on a hardware error. */
static int ep_done_bytes(unsigned num, int in)
{
    struct ep_state *e = &eps[num][in];
    dma_sync(e->dtd, sizeof(*e->dtd));
    uint32_t token = e->dtd->token;
    e->busy = 0;
    if (token & (CI_DTD_HALTED | CI_DTD_DATA_ERR | CI_DTD_TRANS_ERR)) {
        n_err++;
        IOLog("msmusb: EP%u%s error token %08x\n", num, in ? "IN" : "OUT", token);
        return -1;
    }
    unsigned left = CI_DTD_BYTES(token);
    if (!in && e->want > left)
        dma_sync(e->buf, e->want - left);       /* invalidate before reading */
    return (int)(e->want - left);
}

/* ---- bulk rings (the usbmux bridge's side) ---- */

int usb_mux_read(uint8_t *dst, unsigned cap)
{
    if (mux_lock) lck_mtx_lock(mux_lock);
    unsigned n = 0;
    while (n < cap && rx_tail != rx_head) {
        dst[n++] = rx_ring[rx_tail % RING_SIZE];
        rx_tail++;
    }
    if (mux_lock) lck_mtx_unlock(mux_lock);
    return (int)n;
}
int usb_mux_write(const uint8_t *src, unsigned len)
{
    if (mux_lock) lck_mtx_lock(mux_lock);
    unsigned n = 0;
    while (n < len && tx_head - tx_tail < RING_SIZE) {
        tx_ring[tx_head % RING_SIZE] = src[n++];
        tx_head++;
    }
    if (mux_lock) lck_mtx_unlock(mux_lock);
    return (int)n;
}
int usb_mux_connected(void) { return running && bulk_on; }

static void mux_rx(const uint8_t *buf, unsigned len)
{
    n_mux_rx += len;
    if (mux_logged < 4 && len) {
        mux_logged++;
        struct usbmux_hdr h;
        int rc = usbmux_hdr_parse(buf, len, 0, &h);
        IOLog("msmusb: mux rx #%d %u B, parse %d", mux_logged, len, rc);
        if (!rc)
            IOLog(" proto %u len %u ver %u major %u minor %u sport %u dport %u flags %02x",
                  h.protocol, h.length, h.version, h.major, h.minor,
                  h.sport, h.dport, h.flags);
        IOLog("\n");
    }
    if (mux_lock) lck_mtx_lock(mux_lock);
    for (unsigned i = 0; i < len; i++) {
        if (rx_head - rx_tail >= RING_SIZE) {
            n_err++;                            /* bridge not draining yet */
            break;
        }
        rx_ring[rx_head % RING_SIZE] = buf[i];
        rx_head++;
    }
    if (mux_lock) lck_mtx_unlock(mux_lock);
}

static void mux_tx_pump(void)
{
    struct ep_state *e = &eps[5][1];
    if (!bulk_on || e->busy)
        return;
    if (mux_lock) lck_mtx_lock(mux_lock);
    unsigned avail = tx_head - tx_tail;
    if (avail == 0) {
        int zlp = tx_need_zlp;
        tx_need_zlp = 0;
        if (mux_lock) lck_mtx_unlock(mux_lock);
        if (zlp)
            ep_prime(5, 1, 0);
        return;
    }
    unsigned n = avail > MUX_BUF ? MUX_BUF : avail;
    for (unsigned i = 0; i < n; i++)
        e->buf[i] = tx_ring[(tx_tail + i) % RING_SIZE];
    int will_drain = (n == avail);
    static unsigned tx_logged;
    if (!ep_prime(5, 1, n)) {
        tx_tail += n;
        n_mux_tx += n;
        tx_need_zlp = (will_drain && (n % USB_BULK_MAX_PACKET) == 0);
        if (tx_logged < 4) {
            tx_logged++;
            IOLog("msmusb: mux tx prime #%u %u B zlp=%d\n", tx_logged, n, tx_need_zlp);
        }
    } else if (tx_logged < 4) {
        tx_logged++;
        IOLog("msmusb: mux tx prime #%u FAILED %u B\n", tx_logged, n);
    }
    if (mux_lock) lck_mtx_unlock(mux_lock);
}

/* ---- EP0 ---- */

enum ep0_state { EP0_IDLE, EP0_DATA_IN, EP0_ZLP, EP0_STATUS_IN, EP0_STATUS_OUT };
static enum ep0_state ep0_state;
static int ep0_need_zlp;
static struct usb_setup ep0_pending;    /* request whose status stage runs */

static void ep0_stall(void)
{
    uint32_t c = rd(CI_ENDPTCTRL(0));
    wr(CI_ENDPTCTRL(0), c | CI_EPCTRL_TXS | CI_EPCTRL_RXS);
    ep0_state = EP0_IDLE;
    n_stall++;
}

static void bulk_enable(int on)
{
    if (on == bulk_on)
        return;
    bulk_on = on;
    static const struct { unsigned num; int in; unsigned type; } bulk[] = {
        { 2, 0, CI_EP_TYPE_BULK }, { 1, 1, CI_EP_TYPE_BULK },
        { 3, 1, CI_EP_TYPE_INTR }, { 4, 0, CI_EP_TYPE_BULK },
        { 5, 1, CI_EP_TYPE_BULK },
    };
    for (unsigned i = 0; i < sizeof(bulk) / sizeof(bulk[0]); i++) {
        unsigned num = bulk[i].num;
        if (!on)
            ep_flush(num, bulk[i].in);
        uint32_t c = rd(CI_ENDPTCTRL(num));
        if (on)
            c = ci_epctrl_enable(c, bulk[i].in, bulk[i].type);
        else
            c &= bulk[i].in ? ~CI_EPCTRL_TXE : ~CI_EPCTRL_RXE;
        wr(CI_ENDPTCTRL(num), c);
    }
    if (on) {
        ep_prime(4, 0, MUX_BUF);        /* mux OUT: always listening */
        ep_prime(2, 0, 512);            /* PTP OUT: sink, never answered */
        IOLog("msmusb: configured, bulk endpoints live (mux 04/85)\n");
    } else {
        IOLog("msmusb: deconfigured\n");
    }
}

/* After a no-data control request's status stage: apply what it asked. */
static void ep0_apply(void)
{
    usb_dev_status_done(&dev);
    if (dev.address)
        wr(CI_DEVICEADDR, CI_DEVICEADDR_VALUE(dev.address));
    const struct usb_setup *s = &ep0_pending;
    if (s->b_request == 9) {                    /* SET_CONFIGURATION */
        last_cfg = dev.configuration;
        IOLog("msmusb: SET_CONFIG %u\n", (unsigned)dev.configuration);
        bulk_enable(dev.configuration >= USB_CONFIG_VALUE);
    }
    if ((s->b_request == 1 || s->b_request == 3) &&
        (s->bm_request_type & 0x1fu) == 2 && s->w_value == 0) {
        unsigned num = s->w_index & 0x0fu;      /* endpoint halt */
        int in = (s->w_index & 0x80u) != 0;
        if (num && num < NEP) {
            uint32_t c = rd(CI_ENDPTCTRL(num));
            if (s->b_request == 3)
                c |= in ? CI_EPCTRL_TXS : CI_EPCTRL_RXS;
            else
                c = ci_epctrl_enable(c, in,
                                     num == 3 ? CI_EP_TYPE_INTR : CI_EP_TYPE_BULK);
            wr(CI_ENDPTCTRL(num), c);
        }
    }
}

static void ep0_setup(void)
{
    /* Tripwire: copy the setup buffer without a second setup tearing it. */
    uint8_t raw[8];
    for (int tries = 0; tries < 100; tries++) {
        wr(CI_USBCMD, rd(CI_USBCMD) | CI_CMD_SUTW);
        dma_sync(&dqh[0], sizeof(dqh[0]));
        uint32_t w0 = dqh[0].setup[0], w1 = dqh[0].setup[1];
        if (rd(CI_USBCMD) & CI_CMD_SUTW) {
            raw[0] = w0; raw[1] = w0 >> 8; raw[2] = w0 >> 16; raw[3] = w0 >> 24;
            raw[4] = w1; raw[5] = w1 >> 8; raw[6] = w1 >> 16; raw[7] = w1 >> 24;
            break;
        }
        if (tries == 99)
            return;                             /* setup storm; next poll */
    }
    wr(CI_ENDPTSETUPSTAT, 1u);                  /* clear EP0 setup bit */
    wait_mask(&usb_regs[CI_ENDPTSETUPSTAT / 4], 1u, 0, 10000);
    wr(CI_USBCMD, rd(CI_USBCMD) & ~CI_CMD_SUTW);

    struct usb_setup s;
    usb_setup_parse(raw, &s);
    ep_flush(0, 0);
    ep_flush(0, 1);
    uint32_t c = rd(CI_ENDPTCTRL(0));
    wr(CI_ENDPTCTRL(0), c & ~(CI_EPCTRL_TXS | CI_EPCTRL_RXS));

    const uint8_t *data;
    uint16_t len;
    enum usb_ep0_action act = usb_ep0_setup(&dev, &s, &data, &len);
    n_setup++;
    if (n_setup <= 64)
        IOLog("msmusb: setup %02x/%02x v %04x i %04x l %u -> %s %u\n",
              s.bm_request_type, s.b_request, s.w_value, s.w_index, s.w_length,
              act == USB_EP0_DATA_IN ? "data" : act == USB_EP0_STATUS ? "status" : "stall",
              len);
    ep0_pending = s;
    if (act == USB_EP0_STALL) {
        ep0_stall();
    } else if (act == USB_EP0_DATA_IN) {
        if (len > eps[0][1].buf_cap)
            len = (uint16_t)eps[0][1].buf_cap;
        memcpy(eps[0][1].buf, data, len);
        ep0_need_zlp = len < s.w_length && len && !(len % USB_EP0_MAX_PACKET);
        ep0_state = EP0_DATA_IN;
        if (ep_prime(0, 1, len))
            ep0_stall();
    } else {
        ep0_state = EP0_STATUS_IN;
        if (ep_prime(0, 1, 0))
            ep0_stall();
    }
}

static void ep0_complete(int in)
{
    int moved = ep_done_bytes(0, in);
    if (moved < 0) {
        ep0_state = EP0_IDLE;
        return;
    }
    switch (ep0_state) {
    case EP0_DATA_IN:
        if (ep0_need_zlp) {
            ep0_state = EP0_ZLP;
            if (!ep_prime(0, 1, 0))
                return;
        }
        ep0_state = EP0_STATUS_OUT;
        if (ep_prime(0, 0, 0))
            ep0_state = EP0_IDLE;
        return;
    case EP0_ZLP:
        ep0_state = EP0_STATUS_OUT;
        if (ep_prime(0, 0, 0))
            ep0_state = EP0_IDLE;
        return;
    case EP0_STATUS_IN:
        ep0_state = EP0_IDLE;
        ep0_apply();
        return;
    default:
        ep0_state = EP0_IDLE;
        return;
    }
}

static void bus_reset(void)
{
    n_reset++;
    usb_dev_reset(&dev);
    bulk_on = 0;
    ep0_state = EP0_IDLE;
    if (mux_lock) lck_mtx_lock(mux_lock);
    rx_head = rx_tail = tx_head = tx_tail = 0;
    tx_need_zlp = 0;
    if (mux_lock) lck_mtx_unlock(mux_lock);
    wr(CI_DEVICEADDR, 0);
    for (unsigned num = 0; num < NEP; num++) {
        ep_flush(num, 0);
        ep_flush(num, 1);
        if (num)
            wr(CI_ENDPTCTRL(num), 0);
    }
    uint32_t c = ci_epctrl_enable(0, 0, CI_EP_TYPE_CONTROL) | CI_EPCTRL_RX_IOS;
    c = ci_epctrl_enable(c, 1, CI_EP_TYPE_CONTROL);
    wr(CI_ENDPTCTRL(0), c);
    uint32_t portsc = rd(CI_PORTSC);
    IOLog("msmusb: bus reset #%u, portsc %08x speed %u (%s)\n", n_reset, portsc,
          CI_PORTSC_PSPD(portsc),
          CI_PORTSC_PSPD(portsc) == 2 ? "high" :
          CI_PORTSC_PSPD(portsc) == 0 ? "full" : "low/other");
}

static void poll_hw(void)
{
    uint32_t sts = rd(CI_USBSTS);
    if (sts & CI_STS_URI) {
        wr(CI_USBSTS, sts);
        bus_reset();
        return;
    }
    if (rd(CI_ENDPTSETUPSTAT) & 1u)
        ep0_setup();
    uint32_t complete = rd(CI_ENDPTCOMPLETE);
    if (complete) {
        wr(CI_ENDPTCOMPLETE, complete);
        for (unsigned num = 0; num < NEP; num++)
            for (int in = 0; in < 2; in++) {
                if (!(complete & CI_EP_BIT(num, in)))
                    continue;
                if (num == 0) {
                    ep0_complete(in);
                } else if (num == 4 && !in) {
                    int moved = ep_done_bytes(4, 0);
                    if (moved > 0)
                        mux_rx(eps[4][0].buf, (unsigned)moved);
                } else if (num == 2 && !in) {
                    ep_done_bytes(2, 0);        /* PTP sink */
                    if (bulk_on)
                        ep_prime(2, 0, 512);
                } else {
                    ep_done_bytes(num, in);
                }
            }
    }
    if (sts & (CI_STS_UEI | CI_STS_SLI | CI_STS_PCI)) {
        if (n_err++ < 16)
            IOLog("msmusb: sts %08x portsc %08x stat %08x func %02x otg %02x misc %02x\n",
                  sts, rd(CI_PORTSC), rd(CI_ENDPTSTAT),
                  ulpi_read(ULPI_FUNC_CTRL), ulpi_read(ULPI_OTG_CTRL), ulpi_read(0x96));
        wr(CI_USBSTS, sts & (CI_STS_UEI | CI_STS_SLI | CI_STS_PCI));
    } else if (sts & CI_STS_UI) {
        wr(CI_USBSTS, CI_STS_UI);
    }
    /* Re-prime EP4 OUT only when ring has space for a full transfer (NAK backpressure). */
    if (bulk_on && !eps[4][0].busy) {
        if (mux_lock) lck_mtx_lock(mux_lock);
        unsigned used = rx_head - rx_tail;
        if (mux_lock) lck_mtx_unlock(mux_lock);
        if (RING_SIZE - used >= MUX_BUF)
            ep_prime(4, 0, MUX_BUF);
    }
    mux_tx_pump();
}

/* ---- bring-up / tear-down ---- */

static void log_gcc(const char *when)
{
    IOLog("msmusb: gcc %s:", when);
    for (unsigned i = 0; i < 16; i++)
        IOLog(" %08x", gcc_regs[i]);
    IOLog("\n");
}

static int clocks_on(void)
{
    static const uint32_t cbcr[] = {
        GCC_USB_HS_AHB_CBCR, GCC_USB_HS_SYSTEM_CBCR,
        GCC_USB2A_PHY_SLEEP_CBCR, GCC_USB_HS_PHY_CFG_CBCR,
    };
    for (unsigned i = 0; i < sizeof(cbcr) / sizeof(cbcr[0]); i++)
        gcc_wr(cbcr[i], gcc_rd(cbcr[i]) | GCC_CBCR_ENABLE);
    int bad = 0;
    for (unsigned i = 0; i < sizeof(cbcr) / sizeof(cbcr[0]); i++) {
        unsigned us;
        for (us = 0; us < 10000 && (gcc_rd(cbcr[i]) & GCC_CBCR_OFF); us++)
            IODelay(1);
        if (gcc_rd(cbcr[i]) & GCC_CBCR_OFF) {
            IOLog("msmusb: clock %08x stays off (%08x)%s\n", cbcr[i],
                  gcc_rd(cbcr[i]), i < 2 ? "" : " (not fatal)");
            if (i < 2)          /* AHB + system are the fatal pair */
                bad = 1;
        }
    }
    if (bad && (gcc_rd(GCC_USB_HS_SYSTEM_CBCR) & GCC_CBCR_OFF)) {
        /* The system RCG may be root-off (LK configured it for fastboot;
         * if the root was gated since, an update re-applies its CFG). */
        IOLog("msmusb: system RCG cmd %08x cfg %08x, trying update\n",
              gcc_rd(GCC_USB_HS_SYSTEM_CMD), gcc_rd(GCC_USB_HS_SYSTEM_CFG));
        gcc_wr(GCC_USB_HS_SYSTEM_CMD, gcc_rd(GCC_USB_HS_SYSTEM_CMD) | 1u);
        for (unsigned us = 0; us < 10000 && (gcc_rd(GCC_USB_HS_SYSTEM_CMD) & 1u); us++)
            IODelay(1);
        for (unsigned us = 0; us < 10000 &&
             (gcc_rd(GCC_USB_HS_SYSTEM_CBCR) & GCC_CBCR_OFF); us++)
            IODelay(1);
        bad = (gcc_rd(GCC_USB_HS_SYSTEM_CBCR) & GCC_CBCR_OFF) != 0;
    }
    return bad ? -1 : 0;
}

static int phy_init(void)
{
    /* phy-qcom-8x16-usb.c phy_8x16_init: vendor sequence, then GCC USB2A_PHY_BCR
     * (0x41028) reset pulse, then HSPHY POR pulse. */
    static const uint8_t seq[4] = { 0x44, 0x6b, 0x24, 0x13 };
    for (unsigned i = 0; i < 4; i++)
        if (ulpi_write(ULPI_EXT_VENDOR + i, seq[i]))
            return -1;
    gcc_wr(GCC_USB2A_PHY_BCR, 1);
    IODelay(100);
    gcc_wr(GCC_USB2A_PHY_BCR, 0);
    IODelay(100);
    wr(CI_HSPHY_CTRL, rd(CI_HSPHY_CTRL) | CI_HSPHY_POR_ASSERT);
    IODelay(20);
    wr(CI_HSPHY_CTRL, rd(CI_HSPHY_CTRL) & ~CI_HSPHY_POR_ASSERT);
    IODelay(20);
    /* Re-apply vendor init after PHY BCR reset (matches mainline). */
    for (unsigned i = 0; i < 4; i++)
        ulpi_write(ULPI_EXT_VENDOR + i, seq[i]);
    hb_phyc = rd(CI_HSPHY_CTRL);
    wr(CI_AHBBURST, 0);
    wr(CI_AHBMODE, 8);
    wr(CI_GENCONFIG, rd(CI_GENCONFIG) & ~CI_GENCONFIG_TXFIFO_IDLE_FORCE_DIS);
    wr(CI_GENCONFIG2, rd(CI_GENCONFIG2) | CI_GENCONFIG2_SESS_VLD_CTRL_EN);
    if (ulpi_write(ULPI_SET(0x88), 1))          /* OTG comparator off */
        return -1;
    /* VBUS valid, externally sensed (the PMIC already told us VBUS is
     * here): MISC_A bits, then the controller's session-valid control. */
    if (ulpi_write(ULPI_SET(0x96), 3))
        return -1;
    wr(CI_USBCMD, rd(CI_USBCMD) | CI_CMD_SESS_VLD);
    ulpi_write(ULPI_CLR(ULPI_OTG_CTRL),
               ULPI_OTG_DRV_VBUS | ULPI_OTG_DP_PULLDOWN | ULPI_OTG_DM_PULLDOWN);
    ulpi_write(ULPI_SET(ULPI_OTG_CTRL), ULPI_OTG_ID_PULLUP);
    int func = ulpi_read(ULPI_FUNC_CTRL);
    if (func < 0)
        return -1;
    func &= ~(ULPI_FUNC_OPMODE_MASK | ULPI_FUNC_XCVRSEL_MASK | ULPI_FUNC_TERMSELECT);
    func |= ULPI_FUNC_SUSPENDM;
    if (ulpi_write(ULPI_FUNC_CTRL, (unsigned)func))
        return -1;
    int vid = ulpi_read(0), pid = ulpi_read(2), otg = ulpi_read(ULPI_OTG_CTRL);
    func = ulpi_read(ULPI_FUNC_CTRL);
    hb_vid = vid; hb_pid = pid; hb_func = func; hb_otg = otg; hb_misc = ulpi_read(0x96);
    IOLog("msmusb: phy ulpi vid %02x pid %02x func %02x otg %02x ctrl %08x\n",
          vid, pid, func, otg, rd(CI_HSPHY_CTRL));
    return 0;
}

static int gadget_start(void)
{
    log_gcc("before");
    /* Supplies: L7 = v1p8, L13 = v3p3. L13 is already voted at
     * 3.075 V by mic.c (mic bias), inside the PHY's 3.05-3.3 V window,
     * so vote the same voltage with more current rather than raising
     * the mic bias to 3.3 V. vddcx is the CPU rail (pm8916_s1), on. */
    int r7 = rpm_ldo(7, 1800000u, 50u, 1);
    int r13 = rpm_ldo(13, 3075000u, 100u, 1);
    hb_r7 = r7; hb_r13 = r13; hb_stage = 1;
    IOLog("msmusb: rpm l7 %d l13 %d\n", r7, r13);
    if (clocks_on()) {
        hb_stage = -1;
        log_gcc("clocks failed");
        return -1;
    }
    hb_stage = 2;
    log_gcc("clocks on");
    hb_cap = rd(CI_CAPLENGTH);
    IOLog("msmusb: cap %08x hcs %08x dcc %08x cmd %08x sts %08x mode %08x portsc %08x\n",
          hb_cap, rd(CI_HCSPARAMS), rd(CI_DCCPARAMS), rd(CI_USBCMD),
          rd(CI_USBSTS), rd(CI_USBMODE), rd(CI_PORTSC));

    /* Controller reset: GCC BCR pulse, then the core's own reset. */
    gcc_wr(GCC_USB_HS_BCR, 1);
    IODelay(20);
    gcc_wr(GCC_USB_HS_BCR, 0);
    IODelay(20);
    wr(CI_USBCMD, rd(CI_USBCMD) & ~CI_CMD_RUN);
    wr(CI_USBCMD, CI_CMD_RESET);
    if (wait_mask(&usb_regs[CI_USBCMD / 4], CI_CMD_RESET, 0, 100000)) {
        IOLog("msmusb: controller reset never finished (cmd %08x)\n", rd(CI_USBCMD));
        return -1;
    }
    wr(CI_USBMODE, CI_MODE_DEVICE | CI_MODE_SLOM);
    /* Select ULPI PHY (PTS = 2, bits 31:30 = 10) before touching ULPI viewport. */
    wr(CI_PORTSC, (rd(CI_PORTSC) & ~0xc0000000u) | 0x80000000u);
    wr(CI_USBINTR, 0);                          /* polled */
    wr(CI_USBSTS, rd(CI_USBSTS));

    if (phy_init()) {
        IOLog("msmusb: PHY init failed (ulpi viewport timeout?)\n");
        return -1;
    }

    for (unsigned num = 0; num < NEP; num++)
        for (int in = 0; in < 2; in++) {
            struct ci_dqh *q = &dqh[num * 2 + in];
            unsigned maxp = num == 0 ? USB_EP0_MAX_PACKET :
                            num == 3 ? 64u : USB_BULK_MAX_PACKET;
            q->cap = ci_dqh_cap(maxp, num == 0 && !in);
            q->curr_dtd = 0;
            q->next_dtd = CI_DTD_TERMINATE;
            q->token = 0;
            q->setup[0] = q->setup[1] = 0;
            eps[num][in].busy = 0;
        }
    dma_sync(dqh, sizeof(*dqh) * 2 * NEP);
    wr(CI_ENDPTLISTADDR, dma_phys);             /* dQH list is at DMA base */
    wr(CI_DEVICEADDR, 0);
    usb_dev_reset(&dev);
    bulk_on = 0;
    ep0_state = EP0_IDLE;
    if (mux_lock) lck_mtx_lock(mux_lock);
    rx_head = rx_tail = tx_head = tx_tail = 0;
    tx_need_zlp = 0;
    if (mux_lock) lck_mtx_unlock(mux_lock);
    mux_logged = 0;
    if (mux_lock) lck_mtx_lock(mux_lock);
    rx_head = rx_tail = tx_head = tx_tail = 0;
    tx_need_zlp = 0;
    if (mux_lock) lck_mtx_unlock(mux_lock);
    uint32_t c = ci_epctrl_enable(0, 0, CI_EP_TYPE_CONTROL) | CI_EPCTRL_RX_IOS;
    c = ci_epctrl_enable(c, 1, CI_EP_TYPE_CONTROL);
    wr(CI_ENDPTCTRL(0), c);
    for (unsigned num = 1; num < NEP; num++)
        wr(CI_ENDPTCTRL(num), 0);
    if (force_fs)
        wr(CI_PORTSC, rd(CI_PORTSC) | CI_PORTSC_PFSC);
    wr(CI_USBCMD, rd(CI_USBCMD) | CI_CMD_RUN);
    running = 1;
    hb_stage = 4;
    hb_portsc0 = rd(CI_PORTSC);
    IOLog("msmusb: gadget up, waiting for host reset (cmd %08x portsc %08x)\n",
          rd(CI_USBCMD), hb_portsc0);
    return 0;
}

static void gadget_stop(const char *why)
{
    if (!running)
        return;
    running = 0;
    bulk_on = 0;
    wr(CI_USBCMD, rd(CI_USBCMD) & ~CI_CMD_RUN);
    ulpi_write(ULPI_CLR(0x96), 3);              /* session invalid again */
    wr(CI_USBCMD, rd(CI_USBCMD) & ~CI_CMD_SESS_VLD);
    IOLog("msmusb: gadget down (%s): resets %u setups %u stalls %u "
          "mux rx %u tx %u err %u addr %u config %u\n",
          why, n_reset, n_setup, n_stall, n_mux_rx, n_mux_tx, n_err,
          dev.address, dev.configuration);
}

/* ---- cable sensing ---- */

static int vbus_present(void)
{
    uint8_t u09 = 0, u10 = 0, u09b = 0, u10b = 0;
    if (spmi_read(0, 0x1310, &u10))
        return -1;
    spmi_read(0, 0x1309, &u09);
    IOSleep(10);
    if (spmi_read(0, 0x1310, &u10b))
        return -1;
    spmi_read(0, 0x1309, &u09b);
    int a = ((u10 & 2u) || ((u10 & 1u) && (u09 & 0x10u))) ? 1 : 0;
    int b = ((u10b & 2u) || ((u10b & 1u) && (u09b & 0x10u))) ? 1 : 0;
    return (a && b) ? 1 : 0;
}
static int id_high(void)
{
    return (int)(tlmm_id[1] & 1u);              /* IN_OUT, in_bit 0 */
}

static void serial_init(void)
{
    /* USB serial should match what lockdownd reports; the shim puts the
     * phone's serial in the device tree root, and unique-chip-id in
     * /chosen. Either is stable per phone, which is what enumeration
     * needs; matching lockdownd's UDID exactly is a bridge-stage item. */
    void *root = IORegistryEntry_fromPath("/", gIODTPlane, 0, 0, 0);
    const void *d = root ? OSMetaClassBase_safeMetaCast(
        IORegistryEntry_getProperty(root, "serial-number"), OSData_gMetaClass) : 0;
    if (d && OSData_getLength(d) > 1) {
        const uint8_t *b = OSData_getBytesNoCopy(d);
        unsigned n = OSData_getLength(d);
        if (n > sizeof(dev.serial))
            n = sizeof(dev.serial);
        unsigned i = 0;
        while (i + 1 < n && b[i] >= 0x20 && b[i] < 0x7f) {
            dev.serial[i] = (char)b[i];
            i++;
        }
        dev.serial[i] = 0;
    }
    if (root)
        os_release(root);
    if (!dev.serial[0]) {
        void *chosen = IORegistryEntry_fromPath("/chosen", gIODTPlane, 0, 0, 0);
        const void *cd = chosen ? OSMetaClassBase_safeMetaCast(
            IORegistryEntry_getProperty(chosen, "unique-chip-id"),
            OSData_gMetaClass) : 0;
        if (cd && OSData_getLength(cd) >= 8) {
            const uint8_t *b = OSData_getBytesNoCopy(cd);
            static const char hex[] = "0123456789abcdef";
            for (unsigned i = 0; i < 8; i++) {
                dev.serial[2 * i] = hex[b[i] >> 4];
                dev.serial[2 * i + 1] = hex[b[i] & 15];
            }
            dev.serial[16] = 0;
        }
        if (chosen)
            os_release(chosen);
    }
    unsigned n = 0;
    while (dev.serial[n])
        n++;
    IOLog("msmusb: usb serial %s (%u chars)\n", n ? "set" : "MISSING", n);
}

static int hw_map(void)
{
    usb_regs = (volatile uint32_t *)(uintptr_t)ml_io_map(CI_USB_BASE, 0x400);
    gcc_regs = (volatile uint32_t *)(uintptr_t)
        ml_io_map(GCC_BASE + 0x41000u, 0x1000);
    tlmm_id = (volatile uint32_t *)(uintptr_t)
        ml_io_map(TLMM_BASE + 0x1000u * USB_ID_GPIO, 0x1000);
    if (!usb_regs || !gcc_regs || !tlmm_id)
        return -1;
    /* ID pin: GPIO function, input, pull-up (wt88047 usb_id pinctrl). */
    uint32_t cfg = tlmm_id[0];
    IOLog("msmusb: gpio110 cfg %08x in %u\n", cfg, (unsigned)id_high());
    tlmm_id[0] = (cfg & ~0x23fu) | 3u;          /* func 0, OE 0, pull up */
    dma_va = IOMallocContiguous(DMA_SIZE, 2048, &dma_phys);
    if (!dma_va)
        return -1;
    bzero(dma_va, DMA_SIZE);
    dqh = (struct ci_dqh *)dma_va;
    unsigned off = 2048;                        /* dQH list, then dTDs */
    for (unsigned num = 0; num < NEP; num++)
        for (int in = 0; in < 2; in++) {
            eps[num][in].dtd = (struct ci_dtd *)(dma_va + off);
            eps[num][in].dtd_phys = dma_phys + off;
            off += 32;
        }
    off = (off + 4095u) & ~4095u;               /* buffers page-aligned */
    static const struct { unsigned num; int in; unsigned cap; } bufs[] = {
        { 0, 0, 256 }, { 0, 1, 256 }, { 2, 0, 512 },
        { 4, 0, MUX_BUF }, { 5, 1, MUX_BUF },
    };
    for (unsigned i = 0; i < sizeof(bufs) / sizeof(bufs[0]); i++) {
        struct ep_state *e = &eps[bufs[i].num][bufs[i].in];
        e->buf = dma_va + off;
        e->buf_phys = dma_phys + off;
        e->buf_cap = bufs[i].cap;
        off += (bufs[i].cap + 4095u) & ~4095u;
    }
    IOLog("msmusb: dma %u B at phys %08x (used %u)\n", DMA_SIZE, dma_phys, off);
    return off <= DMA_SIZE ? 0 : -1;
}

static void usb_thread(void *arg, int wait_result)
{
    (void)arg; (void)wait_result;
    if (hw_map()) {
        IOLog("msmusb: cannot map controller/DMA, USB device mode off\n");
        return;
    }
    serial_init();
    enum usb_mode last = USB_MODE_OFF;
    unsigned since_check = 0, retry = 0;
    for (;;) {
        if (running) {
            poll_hw();
            if (++since_check >= 100) {         /* cable check ~10x/s */
                since_check = 0;
                if (++hb_tick >= 100) {         /* heartbeat ~every 10 s */
                    hb_tick = 0;
                    IOLog("msmusb: hb stg=%d r=%d/%d cap=%08x id=%02x:%02x vp=%08x phyc=%08x f/o/m=%02x/%02x/%02x "
                          "p0=%08x p=%08x s=%08x c=%08x rst=%u set=%u err=%u svc=%d cfg=%u uc=%d/%d/%d/%d rx=%u tx=%u\n",
                          hb_stage, hb_r7, hb_r13, hb_cap, hb_vid & 0xff, hb_pid & 0xff,
                          hb_vp, hb_phyc, hb_func & 0xff, hb_otg & 0xff, hb_misc & 0xff,
                          hb_portsc0, rd(CI_PORTSC), rd(CI_USBSTS), rd(CI_USBCMD),
                          n_reset, n_setup, n_err,
                          svc_up, (unsigned)last_cfg, uc_opens, uc_st, uc_rd, uc_wr,
                          n_mux_rx, n_mux_tx);
                }
                if (!force_mode) {
                    int vbus = vbus_present();
                    if (vbus == 0 || !id_high()) {
                        gadget_stop(vbus == 0 ? "unplugged" : "ID low");
                        last = USB_MODE_OFF;
                    }
                }
            }
            IOSleep(1);
            continue;
        }
        int vbus = force_mode ? 1 : vbus_present();
        int id = force_mode ? 1 : id_high();
        enum usb_mode mode = usb_mode_decide(vbus > 0, id);
        if (mode != last) {
            uint8_t u09 = 0, u10 = 0;
            spmi_read(0, 0x1309, &u09);
            spmi_read(0, 0x1310, &u10);
            IOLog("msmusb: cable %s (u09 %02x u10 %02x id %d)\n",
                  mode == USB_MODE_GADGET ? "host/charger, gadget" :
                  mode == USB_MODE_CHARGE_ONLY ? "OTG ID low, charge only" :
                  "unplugged", u09, u10, id);
            last = mode;
        }
        if (mode == USB_MODE_GADGET) {
            if (gadget_start()) {
                IOLog("msmusb: start failed, retry in 5 s (attempt %u)\n", ++retry);
                IOSleep(5000);
            } else {
                retry = 0;
            }
        } else {
            IOSleep(250);
        }
    }
}

void usb_start(void)
{
    static int started;
    int on = 1;
    PE_parse_boot_argn("msmusb", &on, sizeof on);
    PE_parse_boot_argn("msmusbfs", &force_fs, sizeof force_fs);
    if (!on) {
        IOLog("msmusb: disabled by boot-arg msmusb=0\n");
        return;
    }
    force_mode = on == 2;
    if (started)
        return;
    if (!mux_lock)
        mux_lock = IOLockAlloc();
    started = 1;
    void *th;
    if (kernel_thread_start(usb_thread, 0, &th)) {
        IOLog("msmusb: cannot start thread\n");
        return;
    }
    thread_deallocate(th);
    IOLog("msmusb: USB device-mode thread up%s%s\n",
          force_mode ? " (forced)" : "", force_fs ? " (force FS)" : "");
}

/* ---- Kernel-thread TCP loopback relay (pid 0 for lockdownd peer_is_kernel) ---- */

int sock_socket(int domain, int type, int proto, void *upcall, void *cookie, void **so);
int sock_ioctl(void *so, uint32_t cmd, void *arg);
int sock_connect(void *so, const void *to, int flags);
int sock_send(void *so, const void *msg, int flags, uint32_t *sent);
int sock_receive(void *so, void *msg, int flags, uint32_t *got);
int sock_shutdown(void *so, int how);
int sock_isconnected(void *so);
void sock_close(void *so);

#define KTCP_MAX     USB_MUX_MAX_CONNS
#define KTCP_RING    8192u
#define KTCP_MASK    (KTCP_RING - 1u)
#define KTCP_FIONBIO 0x8004667eu
#define KTCP_DONTWAIT 0x80

enum { KTCP_FREE = 0, KTCP_OPENING = 1, KTCP_OPEN = 2, KTCP_CLOSING = 3 };

struct ktcp_slot {
    uint8_t state, user_owned, want_close, want_fin;
    uint8_t sent_fin, eof, err, _pad;
    uint16_t dport;
    uint16_t open_ticks;
    void *so;
    uint32_t tx_h, tx_t, rx_h, rx_t;
    uint8_t tx[KTCP_RING];
    uint8_t rx[KTCP_RING];
};

struct ktcp_ctx {
    struct ktcp_slot s[KTCP_MAX];
    uint8_t tmp[4096];
};

static struct ktcp_ctx *ktcp;
static void *ktcp_lock;
static uint32_t ktcp_logs;

static uint32_t ktcp_avail(uint32_t h, uint32_t t) { return (h - t) & KTCP_MASK; }
static uint32_t ktcp_free(uint32_t h, uint32_t t) { return (KTCP_RING - 1u) - ktcp_avail(h, t); }

static void ktcp_thread(void *arg, int wait_result)
{
    (void)arg; (void)wait_result;
    IOLog("msmusb: ktcp relay thread up (pid 0)\n");
    for (;;) {
        int busy = 0;
        for (uint32_t i = 0; i < KTCP_MAX; i++) {
            lck_mtx_lock(ktcp_lock);
            struct ktcp_slot *s = &ktcp->s[i];
            uint8_t st = s->state;
            uint8_t wclose = s->want_close;
            uint16_t dport = s->dport;
            void *so = s->so;
            lck_mtx_unlock(ktcp_lock);

            if (st == KTCP_FREE)
                continue;

            if (wclose) {
                if (so)
                    sock_close(so);
                lck_mtx_lock(ktcp_lock);
                bzero(s, sizeof(*s));
                lck_mtx_unlock(ktcp_lock);
                busy = 1;
                continue;
            }

            if (st == KTCP_OPENING) {
                if (!so) {
                    int rc = sock_socket(2, 1, 0, 0, 0, &so);
                    if (rc || !so) {
                        IOLog("msmusb: ktcp[%u] socket(%u) rc=%d\n", i, (unsigned)dport, rc);
                        lck_mtx_lock(ktcp_lock);
                        s->err = 1; s->state = KTCP_OPEN;
                        lck_mtx_unlock(ktcp_lock);
                        continue;
                    }
                    int one = 1;
                    sock_ioctl(so, KTCP_FIONBIO, &one);
                    struct { uint8_t len, fam; uint16_t port; uint32_t addr; uint8_t z[8]; } sa;
                    bzero(&sa, sizeof(sa));
                    sa.len = 16;
                    sa.fam = 2;
                    sa.port = (uint16_t)((dport >> 8) | (dport << 8));
                    sa.addr = 0x0100007fu; /* 127.0.0.1 */
                    rc = sock_connect(so, &sa, 0);
                    lck_mtx_lock(ktcp_lock);
                    s->so = so;
                    s->open_ticks = 0;
                    if (rc == 0) {
                        s->state = KTCP_OPEN;
                        if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] connect %u OK (imm)\n", i, (unsigned)dport); }
                    } else if (rc != 36 && rc != 35) {
                        s->err = 1; s->state = KTCP_OPEN;
                        if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] connect %u rc=%d\n", i, (unsigned)dport, rc); }
                    }
                    lck_mtx_unlock(ktcp_lock);
                    busy = 1;
                } else {
                    int conn = sock_isconnected(so);
                    lck_mtx_lock(ktcp_lock);
                    if (conn) {
                        s->state = KTCP_OPEN;
                        if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] connect %u OK\n", i, (unsigned)dport); }
                    } else if (++s->open_ticks > 4000u) {
                        s->err = 1; s->state = KTCP_OPEN;
                        if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] connect %u timeout\n", i, (unsigned)dport); }
                    }
                    lck_mtx_unlock(ktcp_lock);
                    if (conn) busy = 1;
                }
                continue;
            }

            if (st == KTCP_OPEN && so) {
                /* 1. TX ring -> socket */
                uint32_t tn = 0, wfin = 0;
                lck_mtx_lock(ktcp_lock);
                uint32_t avail = ktcp_avail(s->tx_h, s->tx_t);
                if (avail > 0 && !s->sent_fin && !s->err) {
                    tn = avail > sizeof(ktcp->tmp) ? sizeof(ktcp->tmp) : avail;
                    for (uint32_t k = 0; k < tn; k++)
                        ktcp->tmp[k] = s->tx[(s->tx_t + k) & KTCP_MASK];
                } else if (s->want_fin && avail == 0 && !s->sent_fin && !s->err) {
                    wfin = 1;
                }
                lck_mtx_unlock(ktcp_lock);

                if (tn > 0) {
                    uint32_t iov[2] = { (uint32_t)(uintptr_t)ktcp->tmp, tn };
                    uint32_t msg[7] = { 0, 0, (uint32_t)(uintptr_t)iov, 1, 0, 0, 0 };
                    uint32_t sent = 0;
                    int rc = sock_send(so, msg, KTCP_DONTWAIT, &sent);
                    if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] send %u rc=%d sent=%u\n", i, tn, rc, sent); }
                    lck_mtx_lock(ktcp_lock);
                    if (rc == 0 || rc == 35 || rc == 4) {
                        s->tx_t = (s->tx_t + sent) & KTCP_MASK;
                        if (sent > 0) busy = 1;
                    } else {
                        s->err = 1;
                    }
                    lck_mtx_unlock(ktcp_lock);
                } else if (wfin) {
                    sock_shutdown(so, 1);
                    lck_mtx_lock(ktcp_lock);
                    s->sent_fin = 1;
                    lck_mtx_unlock(ktcp_lock);
                    busy = 1;
                }

                /* 2. socket -> RX ring */
                lck_mtx_lock(ktcp_lock);
                uint32_t sp = (!s->eof && !s->err) ? ktcp_free(s->rx_h, s->rx_t) : 0;
                lck_mtx_unlock(ktcp_lock);
                if (sp > 0) {
                    uint32_t want = sp > sizeof(ktcp->tmp) ? sizeof(ktcp->tmp) : sp;
                    uint32_t iov[2] = { (uint32_t)(uintptr_t)ktcp->tmp, want };
                    uint32_t msg[7] = { 0, 0, (uint32_t)(uintptr_t)iov, 1, 0, 0, 0 };
                    uint32_t got = 0;
                    int rc = sock_receive(so, msg, KTCP_DONTWAIT, &got);
                    if (rc == 0) {
                        if (got > 0) {
                            if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] recv %u B\n", i, got); }
                            lck_mtx_lock(ktcp_lock);
                            for (uint32_t k = 0; k < got; k++)
                                s->rx[(s->rx_h + k) & KTCP_MASK] = ktcp->tmp[k];
                            s->rx_h = (s->rx_h + got) & KTCP_MASK;
                            lck_mtx_unlock(ktcp_lock);
                            busy = 1;
                        } else {
                            if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] recv EOF\n", i); }
                            lck_mtx_lock(ktcp_lock);
                            s->eof = 1;
                            lck_mtx_unlock(ktcp_lock);
                            busy = 1;
                        }
                    } else if (rc != 35 && rc != 4) {
                        if (ktcp_logs < 16) { ktcp_logs++; IOLog("msmusb: ktcp[%u] recv rc=%d\n", i, rc); }
                        lck_mtx_lock(ktcp_lock);
                        s->err = 1;
                        lck_mtx_unlock(ktcp_lock);
                    }
                }
            }
        }
        IOSleep(busy ? 1 : 2);
    }
}

static void ktcp_init(void)
{
    if (ktcp)
        return;
    ktcp_lock = IOLockAlloc();
    ktcp = OSObject_new(sizeof(*ktcp));
    if (!ktcp_lock || !ktcp) {
        IOLog("msmusb: ktcp alloc failed\n");
        ktcp = 0;
        return;
    }
    bzero(ktcp, sizeof(*ktcp));
    void *th;
    if (kernel_thread_start(ktcp_thread, 0, &th)) {
        IOLog("msmusb: ktcp thread failed\n");
        return;
    }
    thread_deallocate(th);
}

static void ktcp_close_all(void)
{
    if (!ktcp || !ktcp_lock)
        return;
    lck_mtx_lock(ktcp_lock);
    for (uint32_t i = 0; i < KTCP_MAX; i++)
        if (ktcp->s[i].state != KTCP_FREE) {
            ktcp->s[i].user_owned = 0;
            ktcp->s[i].want_close = 1;
        }
    lck_mtx_unlock(ktcp_lock);
}

/* ---- MSMUSB IOService + MSMUSBUserClient (for surnia_muxd) ---- */

struct usb_ext_args {
    uint32_t version, selector;
    ipc_port_t async_wake_port;
    void *async_reference;
    uint32_t async_reference_count;
    const uint64_t *scalar_in;
    uint32_t scalar_in_count;
    const void *struct_in;
    uint32_t struct_in_size;
    void *struct_in_desc;
    uint64_t *scalar_out;
    uint32_t scalar_out_count;
    void *struct_out;
    uint32_t struct_out_size;
    void *struct_out_desc;
};

struct usbuc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOUSERCLIENT - sizeof(vfn *)];
    void *owner;
};
struct usbsvc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)];
};

static struct usbuc *active_uc;
static struct { vfn *vptr; uint32_t fields[5]; } usbsvc_meta, usbuc_meta;
static vfn usbsvc_meta_vt[VT_META_SLOTS], usbuc_meta_vt[VT_META_SLOTS];
static vfn usbsvc_vt[VT_IOSERVICE_SLOTS], usbuc_vt[VT_IOUSERCLIENT_SLOTS];

static const void *usbuc_getMeta(const void *self) { (void)self; return &usbuc_meta; }
static const void *usbsvc_getMeta(const void *self) { (void)self; return &usbsvc_meta; }

static IOReturn usbuc_extMethod(struct usbuc *u, uint32_t sel, struct usb_ext_args *a,
                                void *disp, void *target, void *ref)
{
    (void)disp; (void)target; (void)ref;
    if (!u->owner)
        return kIOReturnNotReady;
    if (sel >= USB_MUX_NSEL || a->struct_in_size > USB_MUX_MAX_IO ||
        a->struct_out_size > USB_MUX_MAX_IO)
        return kIOReturnBadArgument;
    if (sel == USB_MUX_STATUS) {
        if (!a->scalar_out || a->scalar_out_count < 1)
            return kIOReturnBadArgument;
        uc_st++;
        a->scalar_out[0] = usb_mux_connected() ? 1u : 0u;
        a->scalar_out_count = 1;
        static int st_logged;
        if (!st_logged) {
            st_logged = 1;
            IOLog("msmusb: uc first STATUS -> %u\n", (unsigned)a->scalar_out[0]);
        }
        return kIOReturnSuccess;
    }
    if (sel == USB_MUX_READ) {
        if (!a->struct_out)
            return kIOReturnBadArgument;
        uc_rd++;
        int n = usb_mux_read(a->struct_out, a->struct_out_size);
        a->struct_out_size = (uint32_t)(n > 0 ? n : 0);
        a->scalar_out_count = 0;
        static int rd_logged;
        if (n > 0 && rd_logged < 4) {
            rd_logged++;
            IOLog("msmusb: uc READ #%d -> %d B\n", rd_logged, n);
        }
        return kIOReturnSuccess;
    }
    if (sel == USB_MUX_WRITE) {
        if (!a->struct_in || !a->scalar_out || a->scalar_out_count < 1)
            return kIOReturnBadArgument;
        uc_wr++;
        int n = usb_mux_write(a->struct_in, a->struct_in_size);
        a->scalar_out[0] = (uint64_t)(n > 0 ? n : 0);
        a->scalar_out_count = 1;
        static int wr_logged;
        if (wr_logged < 4) {
            wr_logged++;
            IOLog("msmusb: uc WRITE #%d in=%u queued=%d\n",
                  wr_logged, a->struct_in_size, n);
        }
        return kIOReturnSuccess;
    }
    if (!ktcp || !ktcp_lock)
        return kIOReturnNotReady;
    if (sel == USB_MUX_TCP_OPEN) {
        if (!a->scalar_in || a->scalar_in_count < 1 || !a->scalar_out || a->scalar_out_count < 1)
            return kIOReturnBadArgument;
        uint16_t dport = (uint16_t)a->scalar_in[0];
        uint32_t slot = 0xffffffffu;
        lck_mtx_lock(ktcp_lock);
        for (uint32_t i = 0; i < KTCP_MAX; i++) {
            if (ktcp->s[i].state == KTCP_FREE) {
                bzero(&ktcp->s[i], sizeof(ktcp->s[i]));
                ktcp->s[i].state = KTCP_OPENING;
                ktcp->s[i].user_owned = 1;
                ktcp->s[i].dport = dport;
                slot = i;
                break;
            }
        }
        lck_mtx_unlock(ktcp_lock);
        a->scalar_out[0] = slot;
        a->scalar_out_count = 1;
        return kIOReturnSuccess;
    }
    if (!a->scalar_in || a->scalar_in_count < 1 || a->scalar_in[0] >= KTCP_MAX)
        return kIOReturnBadArgument;
    uint32_t idx = (uint32_t)a->scalar_in[0];
    if (sel == USB_MUX_TCP_STATE) {
        if (!a->scalar_out || a->scalar_out_count < 1)
            return kIOReturnBadArgument;
        uint32_t st = 3u;
        lck_mtx_lock(ktcp_lock);
        struct ktcp_slot *s = &ktcp->s[idx];
        if (s->user_owned && !s->want_close) {
            uint32_t rxa = ktcp_avail(s->rx_h, s->rx_t);
            if (s->state == KTCP_OPENING) st = 0u;
            else if (s->state == KTCP_OPEN) {
                if (s->err && rxa == 0) st = 3u;
                else if (s->eof && rxa == 0) st = 2u;
                else st = 1u;
            }
        }
        lck_mtx_unlock(ktcp_lock);
        a->scalar_out[0] = st;
        a->scalar_out_count = 1;
        return kIOReturnSuccess;
    }
    if (sel == USB_MUX_TCP_READ) {
        if (!a->struct_out)
            return kIOReturnBadArgument;
        uint8_t *dst = a->struct_out;
        uint32_t cap = a->struct_out_size, n = 0;
        lck_mtx_lock(ktcp_lock);
        struct ktcp_slot *s = &ktcp->s[idx];
        if (s->user_owned && !s->want_close) {
            uint32_t av = ktcp_avail(s->rx_h, s->rx_t);
            n = av > cap ? cap : av;
            for (uint32_t k = 0; k < n; k++)
                dst[k] = s->rx[(s->rx_t + k) & KTCP_MASK];
            s->rx_t = (s->rx_t + n) & KTCP_MASK;
        }
        lck_mtx_unlock(ktcp_lock);
        a->struct_out_size = n;
        a->scalar_out_count = 0;
        return kIOReturnSuccess;
    }
    if (sel == USB_MUX_TCP_WRITE) {
        if (!a->struct_in || !a->scalar_out || a->scalar_out_count < 1)
            return kIOReturnBadArgument;
        const uint8_t *src = a->struct_in;
        uint32_t len = a->struct_in_size, n = 0;
        lck_mtx_lock(ktcp_lock);
        struct ktcp_slot *s = &ktcp->s[idx];
        if (s->user_owned && !s->want_close && !s->want_fin && !s->err) {
            uint32_t sp = ktcp_free(s->tx_h, s->tx_t);
            n = len > sp ? sp : len;
            for (uint32_t k = 0; k < n; k++)
                s->tx[(s->tx_h + k) & KTCP_MASK] = src[k];
            s->tx_h = (s->tx_h + n) & KTCP_MASK;
        }
        lck_mtx_unlock(ktcp_lock);
        a->scalar_out[0] = n;
        a->scalar_out_count = 1;
        return kIOReturnSuccess;
    }
    if (sel == USB_MUX_TCP_FIN) {
        lck_mtx_lock(ktcp_lock);
        if (ktcp->s[idx].user_owned)
            ktcp->s[idx].want_fin = 1;
        lck_mtx_unlock(ktcp_lock);
        a->scalar_out_count = 0;
        return kIOReturnSuccess;
    }
    if (sel == USB_MUX_TCP_CLOSE) {
        lck_mtx_lock(ktcp_lock);
        if (ktcp->s[idx].user_owned) {
            ktcp->s[idx].user_owned = 0;
            ktcp->s[idx].want_close = 1;
        }
        lck_mtx_unlock(ktcp_lock);
        a->scalar_out_count = 0;
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

static int usbuc_initWithTask(struct usbuc *u, task_t task, void *sec, uint32_t type)
{
    IOReturn pr = IOUserClient_clientHasPrivilege(sec, "root");
    if (pr != kIOReturnSuccess) {
        IOLog("msmusb: uc clientHasPrivilege root failed: %#x\n", pr);
        return 0;
    }
    return IOUserClient_initWithTask(u, task, sec, type);
}

static int usbuc_start(struct usbuc *u, void *provider)
{
    if (!IOService_start(u, provider))
        return 0;
    u->owner = provider;
    if (mux_lock) lck_mtx_lock(mux_lock);
    active_uc = u;
    if (mux_lock) lck_mtx_unlock(mux_lock);
    uc_opens++;
    IOLog("msmusb: uc started (client attached)\n");
    return 1;
}

static IOReturn usbuc_clientClose(struct usbuc *u)
{
    if (mux_lock) lck_mtx_lock(mux_lock);
    if (active_uc == u)
        active_uc = 0;
    u->owner = 0;
    if (mux_lock) lck_mtx_unlock(mux_lock);
    ktcp_close_all();
    IOService_terminate(u, 0);
    return kIOReturnSuccess;
}

static struct usbuc *usbuc_d1(struct usbuc *u) { IOUserClient_dtor(u); return u; }
static void usbuc_d0(struct usbuc *u) { IOUserClient_dtor(u); OSObject_delete(u, sizeof(*u)); }
static void *usbuc_alloc(const void *meta)
{
    (void)meta;
    struct usbuc *u = OSObject_new(sizeof(*u));
    if (!u) return 0;
    bzero(u, sizeof(*u));
    IOUserClient_ctor(u, &usbuc_meta);
    u->vptr = usbuc_vt;
    OSMetaClass_instanceConstructed(&usbuc_meta);
    return u;
}

static int usbsvc_start(struct usbsvc *s, void *provider)
{
    if (!IOService_start(s, provider))
        return 0;
    ktcp_init();
    usb_start();
    IOService_registerService(s, 0);
    svc_up = 1;
    IOLog("msmusb: MSMUSB service registered\n");
    return 1;
}

static IOReturn usbsvc_newUC(struct usbsvc *s, task_t task, void *sec, uint32_t type, void **out)
{
    (void)s;
    if (!mux_lock)
        mux_lock = IOLockAlloc();
    lck_mtx_lock(mux_lock);
    int busy = (active_uc != 0);
    lck_mtx_unlock(mux_lock);
    if (busy) {
        IOLog("msmusb: newUC rejected (busy)\n");
        return (IOReturn)0xe00002c5u; /* kIOReturnBusy / Exclusive */
    }
    struct usbuc *u = usbuc_alloc(&usbuc_meta);
    if (!u)
        return kIOReturnNoMemory;
    if (!usbuc_initWithTask(u, task, sec, type) || !IOService_attach(u, s)) {
        IOLog("msmusb: newUC init/attach failed\n");
        os_release(u);
        return kIOReturnError;
    }
    if (!usbuc_start(u, s)) {
        IOLog("msmusb: newUC start failed\n");
        IOService_detach(u, s);
        os_release(u);
        return kIOReturnError;
    }
    *out = u;
    return kIOReturnSuccess;
}

static struct usbsvc *usbsvc_d1(struct usbsvc *s) { IOService_dtor(s); return s; }
static void usbsvc_d0(struct usbsvc *s) { IOService_dtor(s); OSObject_delete(s, sizeof(*s)); }
static void *usbsvc_alloc(const void *meta)
{
    (void)meta;
    struct usbsvc *s = OSObject_new(sizeof(*s));
    if (!s) return 0;
    bzero(s, sizeof(*s));
    IOService_ctor(s, &usbsvc_meta);
    s->vptr = usbsvc_vt;
    OSMetaClass_instanceConstructed(&usbsvc_meta);
    return s;
}

void usb_meta_init(void)
{
    vfn *b = VT_SLOTS(IOUserClient_vtable);
    for (int i = 0; i < VT_IOUSERCLIENT_SLOTS; i++) usbuc_vt[i] = b[i];
    usbuc_vt[VT_D1] = (vfn)usbuc_d1;
    usbuc_vt[VT_D0] = (vfn)usbuc_d0;
    usbuc_vt[VT_GETMETACLASS] = (vfn)usbuc_getMeta;
    usbuc_vt[VT_START] = (vfn)usbuc_start;
    usbuc_vt[VT_INITWITHTASK3] = (vfn)usbuc_initWithTask;
    usbuc_vt[VT_CLIENTCLOSE] = (vfn)usbuc_clientClose;
    usbuc_vt[VT_EXTERNALMETHOD] = (vfn)usbuc_extMethod;
    vfn *m = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++) usbuc_meta_vt[i] = m[i];
    usbuc_meta_vt[VT_META_ALLOC] = (vfn)usbuc_alloc;
    OSMetaClass_ctor(&usbuc_meta, "MSMUSBUserClient", IOUserClient_gMetaClass, sizeof(struct usbuc));
    usbuc_meta.vptr = usbuc_meta_vt;

    vfn *sb = VT_SLOTS(IOService_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++) usbsvc_vt[i] = sb[i];
    usbsvc_vt[VT_D1] = (vfn)usbsvc_d1;
    usbsvc_vt[VT_D0] = (vfn)usbsvc_d0;
    usbsvc_vt[VT_GETMETACLASS] = (vfn)usbsvc_getMeta;
    usbsvc_vt[VT_START] = (vfn)usbsvc_start;
    usbsvc_vt[VT_NEWUSERCLIENT4] = (vfn)usbsvc_newUC;
    for (int i = 0; i < VT_META_SLOTS; i++) usbsvc_meta_vt[i] = m[i];
    usbsvc_meta_vt[VT_META_ALLOC] = (vfn)usbsvc_alloc;
    OSMetaClass_ctor(&usbsvc_meta, USB_MUX_CLASS, IOService_gMetaClass, sizeof(struct usbsvc));
    usbsvc_meta.vptr = usbsvc_meta_vt;
}

void usb_meta_fini(void)
{
    OSMetaClass_dtor(&usbsvc_meta);
    OSMetaClass_dtor(&usbuc_meta);
}
