/*
 * The Wi-Fi/Bluetooth processor's firmware, handed to TrustZone (docs/
 * WIFI-PLAN.md, step 3): only when the payload carries "wcnss.mdt" and its
 * "wcnss.bNN" segments (make bootimg ... WCNSS=fw/wcnss). PAS init_image,
 * mem_setup, then the segments into their reserved region. The kext (wcnss.c)
 * powers the radio and has TZ check and start it. Runs with the D-cache off.
 */
#include "hw.h"
#include "io.h"
#include "lib.h"
#include "log.h"
#include "payload.h"
#include "soc.h"
#include "smp.h"
#include "wcnsscore.h"

extern void dcache_flush_all(void);

#define SCM_PIL(cmd)     (0x02000200u | (cmd))   /* SMC32, SIP owner, service 2 */
#define CRYPTO_CMD       (GCC_BASE + 0x16004u)
#define CRYPTO_CFG       (GCC_BASE + 0x16008u)
#define CRYPTO_CBCR      (GCC_BASE + 0x1601cu)
#define CRYPTO_AXI_CBCR  (GCC_BASE + 0x16020u)
#define CRYPTO_AHB_CBCR  (GCC_BASE + 0x16024u)
#define CRYPTO_VOTE      (GCC_BASE + 0x45004u)   /* bits 0-2: ahb, axi, core */

/* Clean 4K-aligned staging area above payload (0x82000000..~0x82c00000), below FB (0x83200000). */
#define WCN_META_PHYS    0x82f00000u

static void pil_call_raw(uint32_t cmd, uint32_t arginfo, uint32_t a, uint32_t b, uint32_t c,
                         uint32_t *out_r0, uint32_t *out_r1)
{
    register uint32_t r0 __asm__("r0") = 0, r1 __asm__("r1") = 0, r2 __asm__("r2"), r3 __asm__("r3");
    register uint32_t r4 __asm__("r4"), r5 __asm__("r5"), r6 __asm__("r6") = 0;
    for (int t = 0; t < 1000; t++) {
        r0 = SCM_PIL(cmd);
        r1 = arginfo;
        r2 = a;
        r3 = b;
        r4 = c;
        r5 = 0;
        __asm__ volatile(".arch_extension sec\n\tdsb sy\n\tsmc #0"
                         : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6)
                         :: "ip", "lr", "memory", "cc");
        if (r0 != 1u && r0 != 0xfffffff4u)      /* interrupted (session in r6), or busy */
            break;
        if (r0 != 1u)
            r6 = 0;
    }
    *out_r0 = r0;
    *out_r1 = r1;
}

/* Also the modem's reset (modem.c). */
uint32_t pil_call(uint32_t cmd, uint32_t arginfo, uint32_t a, uint32_t b, uint32_t c)
{
    uint32_t r0 = 0, r1 = 0;
    pil_call_raw(cmd, arginfo, a, b, c, &r0, &r1);
    return r0 ? r0 : r1;    /* the call's own error, then the service's answer */
}

/* Legacy buffered SCM call (32-bit TZ.BF.2.2 fallback): SCM_SVC_PIL = 2 */
static uint32_t pil_legacy_call(uint32_t cmd, uint32_t a0, uint32_t a1, uint32_t a2, unsigned nargs,
                                uint32_t *out_r0, uint32_t *out_resp)
{
    static volatile uint32_t blk[12] __attribute__((aligned(64)));
    static volatile uint32_t ctx;
    uint32_t pay = nargs * 4u;
    uint32_t hdr = 16u;
    uint32_t resp_off = hdr + pay;
    blk[0] = resp_off + 12u;              /* total len */
    blk[1] = hdr;                         /* req buf_offset */
    blk[2] = resp_off;                    /* resp_hdr_offset */
    blk[3] = (2u << 10) | cmd;            /* SCM_SVC_PIL << 10 | cmd */
    blk[4] = a0;
    if (nargs >= 2) blk[5] = a1;
    if (nargs >= 3) blk[6] = a2;
    uint32_t ri = resp_off / 4u;
    blk[ri + 0] = 12u;
    blk[ri + 1] = 12u;
    blk[ri + 2] = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    dcache_flush_all();
    uint32_t r = 0;
    for (int t = 0; t < 100; t++) {
        r = smc_call4(1u, (uint32_t)(uintptr_t)&ctx, (uint32_t)(uintptr_t)blk, 0);
        if (r != 1u)
            break;
    }
    *out_r0 = r;
    if (r) {
        *out_resp = 0;
        return r;
    }
    uint64_t t0 = timer_us();
    while (!blk[ri + 2] && timer_us() - t0 < 100000u)
        ;
    __asm__ volatile("dsb sy" ::: "memory");
    *out_resp = blk[ri + 2];
    return blk[ri + 2] ? 0u : 0xffffff92u;
}

_Static_assert(WCN_STAGED == SMP_MBOX_PHYS + 0xb0u, "the kext reads it there");

/* 0: staged; the first word of the shim's wcnss mailbox says so to the kext. */
int wcnss_stage(uint32_t payload_base, uint32_t payload_size)
{
    struct payload pl;
    struct payload_entry e;
    struct wcn_plan p;
    writel(0, WCN_STAGED);
    /* The CRCs were checked by load_payload, with the cache on. */
    if (!payload_size || payload_open(&pl, (const void *)(uintptr_t)payload_base, payload_size) ||
        payload_lookup(&pl, "wcnss.mdt", &e))
        return -1;
    int rc = e.size <= 8192u ? wcn_plan(e.data, e.size, WCN_MEM_BASE, WCN_MEM_SIZE, &p) : WCN_EROOM;
    if (rc) {
        klog(CON_BAD, "wcnss: bad .mdt (%d)\n", rc);
        return rc;
    }
    uint8_t *meta = (uint8_t *)(uintptr_t)WCN_META_PHYS;
    k_memset(meta, 0, 8192u);
    k_memcpy(meta, e.data, e.size);

    writel((readl(CRYPTO_CFG) & ~0x71fu) | 0x113u, CRYPTO_CFG);      /* GPLL0 / 10 = 80 MHz */
    writel(readl(CRYPTO_CMD) | 1u, CRYPTO_CMD);
    for (int i = 0; i < 500 && (readl(CRYPTO_CMD) & 1u); i++)
        udelay(1);
    writel(readl(CRYPTO_VOTE) | 7u, CRYPTO_VOTE);
    for (int i = 0; i < 500; i++) {
        if (!((readl(CRYPTO_CBCR) | readl(CRYPTO_AXI_CBCR) | readl(CRYPTO_AHB_CBCR)) >> 31))
            break;
        udelay(1);
    }
    dcache_flush_all();

    uint32_t r0 = 0, r1 = 0, sr0 = 0, sr1 = 0;
    pil_call_raw(7, 1u, WCN_PAS_ID, 0, 0, &sr0, &sr1);
    klog(CON_NORMAL, "wcnss: clk=%08x/%08x/%08x sup=%x:%x\n",
         readl(CRYPTO_CBCR), readl(CRYPTO_AXI_CBCR), readl(CRYPTO_AHB_CBCR), sr0, sr1);

    int mode = 0; /* 1=smccc 0x82, 2=smccc 0x42, 3=legacy */
    pil_call_raw(1, 0x82u, WCN_PAS_ID, WCN_META_PHYS, 0, &r0, &r1);
    klog((r0 || r1) ? CON_WARN : CON_GOOD, "wcnss: init82=%x:%x\n", r0, r1);
    if (!r0 && !r1) {
        mode = 1;
    } else {
        uint32_t rr0 = 0, rr1 = 0;
        pil_call_raw(1, 0x42u, WCN_PAS_ID, WCN_META_PHYS, 0, &rr0, &rr1);
        klog((rr0 || rr1) ? CON_WARN : CON_GOOD, "wcnss: init42=%x:%x\n", rr0, rr1);
        if (!rr0 && !rr1) {
            mode = 2;
        } else {
            uint32_t lr0 = 0, lresp = 0;
            uint32_t lr = pil_legacy_call(1u, WCN_PAS_ID, WCN_META_PHYS, 0, 2u, &lr0, &lresp);
            klog(lr ? CON_BAD : CON_GOOD, "wcnss: init_leg=%x r0=%x resp=%x\n", lr, lr0, lresp);
            if (!lr)
                mode = 3;
        }
    }
    if (!mode)
        return -10;

    uint32_t mr0 = 0, mr1 = 0, mfail;
    if (mode == 3) {
        mfail = pil_legacy_call(2u, WCN_PAS_ID, WCN_MEM_BASE, p.size, 3u, &mr0, &mr1);
    } else {
        pil_call_raw(2, 3u, WCN_PAS_ID, WCN_MEM_BASE, p.size, &mr0, &mr1);
        mfail = mr0 ? mr0 : mr1;
    }
    klog(mfail ? CON_BAD : CON_GOOD, "wcnss: mem_setup(m%d)=%x:%x base=%08x sz=%x\n",
         mode, mr0, mr1, WCN_MEM_BASE, p.size);
    if (mfail)
        return -11;

    for (unsigned i = 0; i < p.n; i++) {
        const struct wcn_seg *s = &p.seg[i];
        char name[] = "wcnss.b00";
        name[7] = (char)('0' + s->index / 10u);
        name[8] = (char)('0' + s->index % 10u);
        if (s->file && (payload_lookup(&pl, name, &e) || e.size != s->file)) {
            klog(CON_BAD, "wcnss: %s missing or damaged\n", name);
            return -12;
        }
        k_memset((void *)(uintptr_t)s->phys, 0, s->mem);
        if (s->file)
            k_memcpy((void *)(uintptr_t)s->phys, e.data, s->file);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    writel(0, WCN_NV);
    if (!payload_lookup(&pl, "wcnss.nv", &e) && e.size <= WCN_NV_MAX - 4u) {
        k_memcpy((void *)(uintptr_t)(WCN_NV + 4u), e.data, e.size);
        writel(e.size, WCN_NV);
    }
    writel(0, WCN_NET);
    if (!payload_lookup(&pl, "wcnss.net", &e) && e.size == WCN_NET_LEN)
        k_memcpy((void *)(uintptr_t)WCN_NET, e.data, e.size);
    writel(WCN_STAGED_MAGIC, WCN_STAGED);
    klog(CON_GOOD, "wcnss: %u segs staged @%08x entry %08x\n", p.n, WCN_MEM_BASE, p.entry);
    return 0;
}
