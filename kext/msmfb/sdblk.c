/*
 * MSMSDHC: the eMMC and the microSD card as IOBlockStorageDevices.
 *
 * Two personalities (tools/kextinject.py) start one instance per slot on
 * IOResources, told apart by their "msm-slot" property. Each instance
 * starts a kernel thread that brings up its controller and card
 * (sdhc.c) and, if that works, registers itself. IOStorageFamily then
 * does the rest: IOBlockStorageDriver matches "device-type" = "Generic"
 * (set by IOBlockStorageDevice::init), publishes an IOMedia, the GPT/MBR
 * schemes publish partitions, and IOMediaBSDClient makes /dev/diskN(sM).
 *
 * Reads and writes are queued to the same thread, which owns the
 * controller: requests complete on that thread, never inside
 * doAsyncReadWrite, so IOStorageFamily's chained requests do not recurse.
 *
 * IOBlockStorageDevice comes from IOStorageFamily, whose kext has no
 * symbol table: its metaclass and vtable addresses (10B329 N94) are passed
 * to the link (Makefile KEXT_EXTRA), and the vtable slots below were read
 * from its code and from DiskImages' subclass (see docs/MILESTONE-2.md,
 * run 53, "storage").
 *
 * The eMMC is reported write-protected and sdhc_write refuses it.
 */
#include "kern.h"
#include "msmfb.h"
#include "sdhc.h"

/* IOBlockStorageDevice (IOStorageFamily 1.8, 32-bit) vtable slots. */
enum {
    VT_INIT_DICT = 20,                 /* IOBlockStorageDevice::init sets device-type */
    VT_BSD_DOASYNC32 = 206,            /* doAsyncReadWrite(md, UInt32, UInt32, IOStorageCompletion) */
    VT_BSD_DOSYNC = 207,
    VT_BSD_EJECT = 208,
    VT_BSD_FORMAT = 209,
    VT_BSD_FORMATCAPS = 210,
    VT_BSD_LOCK = 211,
    VT_BSD_SYNCCACHE = 212,
    VT_BSD_VENDOR = 213,
    VT_BSD_PRODUCT = 214,
    VT_BSD_REVISION = 215,
    VT_BSD_INFO = 216,
    VT_BSD_BLOCKSIZE = 217,
    VT_BSD_EJECTABLE = 218,
    VT_BSD_LOCKABLE = 219,
    VT_BSD_MAXVALID = 222,
    VT_BSD_MEDIASTATE = 223,
    VT_BSD_POLL = 224,
    VT_BSD_REMOVABLE = 225,
    VT_BSD_WRITEPROT = 226,
    VT_BSD_DOASYNC64 = 227,            /* doAsyncReadWrite(md, UInt64, UInt64, IOStorageCompletion) */
    VT_BSD_DOASYNC = 230,              /* doAsyncReadWrite(md, UInt64, UInt64, attributes *, completion *) */
    VT_BSD_SLOTS = 234,
};
#define SIZEOF_IOBSD 84u

/*
 * IOStorageCompletion. The action takes (target, parameter, status,
 * UInt64 bytes); Darwin passes the UInt64 in r3 and [sp] (no even-pair
 * alignment), which is what two 32-bit arguments give under the AAPCS.
 */
typedef void (*storage_action)(void *target, void *parameter, IOReturn status, uint32_t bytes_lo,
                               uint32_t bytes_hi);
struct storage_completion {
    void *target;
    storage_action action;
    void *parameter;
};

struct sd_req {
    struct sd_req *next;
    void *md;
    uint64_t block;
    uint32_t count;
    struct storage_completion done;
};

struct sdblk_state {
    int slot;
    int ready;
    int media_reported;
    struct sdhc h;
    void *lock;
    struct sd_req *head, *tail;
    uint8_t *bounce;
    char vendor[16], product[16], revision[8], info[32];
};

struct sdblk {
    vfn *vptr;
    uint8_t base[SIZEOF_IOBSD - sizeof(vfn *)];
    struct sdblk_state s;
};

#define BOUNCE_BLOCKS 128u
#define BOUNCE_BYTES (BOUNCE_BLOCKS * 512u)

#define LOG(b, fmt, ...) IOLog("msmsd%d: " fmt "\n", (b)->s.slot, ##__VA_ARGS__)

static void complete(struct storage_completion *c, IOReturn status, uint64_t bytes)
{
    if (c->action)
        c->action(c->target, c->parameter, status, (uint32_t)bytes, (uint32_t)(bytes >> 32));
}

/* ---- the worker ---- */

/* For the heartbeat line in ramoops (kext/msmaudio/gpu.c): is a stall the card's? Requests
 * asked for and done, 512-byte blocks read and written, the time spent on them (256
 * timer ticks each), and the timer when the one in hand began (0: none). This kext's
 * slot is full, so the other one does the arithmetic. */
extern uint32_t sd_emmc_wmin;
volatile uint32_t sd_stats[6];

#define EMMC_VOFF 2048u
#define EMMC_LOG_REL (8388608u + 2048u) /* 4 GiB + 1 MiB past p30 start */
#define EMMC_LOG_SECS BOUNCE_BLOCKS     /* 128 sectors = 64 KiB */
#define EMMC_KMSGBUF ((const volatile uint32_t *)0x802e8ef8u)

static volatile int emmc_log_due;
static uint32_t emmc_log_seq, emmc_log_last_w;

static void emmc_log_timer(void *arg, int wait_result)
{
    struct sdblk *b = arg;
    (void)wait_result;
    for (;;) {
        IOSleep(2000);
        if (!b->s.ready)
            continue;
        lck_mtx_lock(b->s.lock);
        emmc_log_due = 1;
        lck_mtx_unlock(b->s.lock);
        IOLockWakeup(b->s.lock, &b->s.head, 1);
    }
}

static int emmc_virt(const struct sdblk *b)
{
    return b->s.slot == SDHC_SLOT_EMMC && sd_emmc_wmin != 0 &&
           b->s.h.sectors > (uint64_t)sd_emmc_wmin + 34u;
}

static uint64_t emmc_slice_sectors(const struct sdblk *b)
{
    return b->s.h.sectors - 34u - sd_emmc_wmin;
}

static uint64_t logical_sectors(const struct sdblk *b)
{
    return emmc_virt(b) ? (EMMC_VOFF + emmc_slice_sectors(b)) : b->s.h.sectors;
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void emmc_log_flush(struct sdblk *b)
{
    if (!emmc_virt(b) ||
        b->s.h.sectors <= (uint64_t)sd_emmc_wmin + EMMC_LOG_REL + EMMC_LOG_SECS + 34u)
        return;
    uint32_t magic = EMMC_KMSGBUF[0], sz = EMMC_KMSGBUF[1], w = EMMC_KMSGBUF[2];
    const volatile uint8_t *ring = (const volatile uint8_t *)(uintptr_t)EMMC_KMSGBUF[4];
    if (magic != 0x063061u || sz < 256u || sz > 0x400000u || w >= sz || !ring)
        return;
    if (emmc_log_seq != 0 && w == emmc_log_last_w)
        return;

    const uint32_t cap = BOUNCE_BYTES - 512u;
    uint32_t want = sz < cap ? sz : cap;
    uint32_t start = w >= want ? (w - want) : (sz - (want - w));
    uint8_t *out = b->s.bounce;
    bzero(out, BOUNCE_BYTES);
    uint32_t n = 0;
    uint32_t idx = start;
    for (uint32_t i = 0; i < want; i++) {
        uint8_t c = ring[idx];
        if (++idx >= sz)
            idx = 0;
        if (c)
            out[512u + n++] = c;
    }

    uint32_t up_ms = (uint32_t)(mach_absolute_time() / 19200u);
    emmc_log_seq++;
    emmc_log_last_w = w;
    out[0] = 'I'; out[1] = '6'; out[2] = 'L'; out[3] = 'G';
    put_le32(out + 4, 1u);
    put_le32(out + 8, emmc_log_seq);
    put_le32(out + 12, sz);
    put_le32(out + 16, w);
    put_le32(out + 20, n);
    put_le32(out + 24, up_ms);
    put_le32(out + 28, sz > cap ? 1u : 0u);
    sdhc_write(&b->s.h, (uint64_t)sd_emmc_wmin + EMMC_LOG_REL, EMMC_LOG_SECS, out);
    /* Also keep the last 32 snapshots (8 KiB each, 256 KiB total) right after
     * the primary slot so boot-time lines survive iOS 6's 4 KiB kmsgbuf wrap. */
    uint64_t hist_lba = (uint64_t)sd_emmc_wmin + EMMC_LOG_REL + EMMC_LOG_SECS +
                        (uint64_t)((emmc_log_seq - 1u) & 31u) * 16u;
    sdhc_write(&b->s.h, hist_lba, 16u, out);
    /* Preserve two permanent boot snapshots (at ~15s and ~45s) right after the
     * 32-slot rolling ring so boot diagnostics survive long runs. */
    static uint8_t boot_saved;
    uint64_t boot_base = (uint64_t)sd_emmc_wmin + EMMC_LOG_REL + EMMC_LOG_SECS + 512u;
    if (!(boot_saved & 1u) && up_ms >= 15000u) {
        boot_saved |= 1u;
        sdhc_write(&b->s.h, boot_base, 16u, out);
    }
    if (!(boot_saved & 2u) && up_ms >= 45000u) {
        boot_saved |= 2u;
        sdhc_write(&b->s.h, boot_base + 16u, 16u, out);
    }
}

static IOReturn run(struct sdblk *b, struct sd_req *r, int write)
{
    void *md = r->md;
    uint32_t len = VCALL(md, VT_MD_GETLENGTH, uint32_t (*)(void *))(md);
    if ((uint64_t)r->count * 512u > len)
        return kIOReturnBadArgument;
    IOReturn pr = VCALL(md, VT_MD_PREPARE, IOReturn (*)(void *, uint32_t))(md, 0);
    if (pr != kIOReturnSuccess)
        return pr;
    int virt = emmc_virt(b);
    IOReturn rc = kIOReturnSuccess;
    for (uint32_t done = 0; done < r->count && rc == kIOReturnSuccess;) {
        uint64_t vlba = r->block + done;
        uint32_t n = r->count - done < BOUNCE_BLOCKS ? r->count - done : BOUNCE_BLOCKS;
        if (virt && vlba < EMMC_VOFF && vlba + n > EMMC_VOFF)
            n = (uint32_t)(EMMC_VOFF - vlba);
        uint32_t off = done * 512u, bytes = n * 512u;
        if (write) {
            if (virt && vlba < EMMC_VOFF) {
                rc = kIOReturnNotWritable;
            } else {
                uint64_t plba = virt ? ((uint64_t)sd_emmc_wmin + (vlba - EMMC_VOFF)) : vlba;
                if (IOMemoryDescriptor_readBytes(md, off, b->s.bounce, bytes) != bytes ||
                    sdhc_write(&b->s.h, plba, n, b->s.bounce))
                    rc = kIOReturnIOError;
            }
        } else {
            if (virt && vlba < EMMC_VOFF) {
                bzero(b->s.bounce, bytes);
                if (vlba == 0) {
                    uint8_t *e = b->s.bounce + 446u;
                    e[1] = 0xFEu; e[2] = 0xFFu; e[3] = 0xFFu;
                    e[4] = 0xAFu; /* Apple_HFS */
                    e[5] = 0xFEu; e[6] = 0xFFu; e[7] = 0xFFu;
                    put_le32(e + 8, EMMC_VOFF);
                    put_le32(e + 12, (uint32_t)emmc_slice_sectors(b));
                    b->s.bounce[510] = 0x55u;
                    b->s.bounce[511] = 0xAAu;
                }
                if (IOMemoryDescriptor_writeBytes(md, off, b->s.bounce, bytes) != bytes)
                    rc = kIOReturnIOError;
            } else {
                uint64_t plba = virt ? ((uint64_t)sd_emmc_wmin + (vlba - EMMC_VOFF)) : vlba;
                if (sdhc_read(&b->s.h, plba, n, b->s.bounce) ||
                    IOMemoryDescriptor_writeBytes(md, off, b->s.bounce, bytes) != bytes)
                    rc = kIOReturnIOError;
            }
        }
        done += n;
    }
    VCALL(md, VT_MD_COMPLETE, IOReturn (*)(void *, uint32_t))(md, 0);
    return rc;
}

static void set_strings(struct sdblk *b)
{
    const struct sdhc *h = &b->s.h;
    snprintf(b->s.vendor, sizeof(b->s.vendor), "%s", h->mmc ? "eMMC" : "SD");
    snprintf(b->s.product, sizeof(b->s.product), "%s", h->id.name);
    snprintf(b->s.revision, sizeof(b->s.revision), "%s", h->id.rev);
    snprintf(b->s.info, sizeof(b->s.info), "MSM8916 sdhc_%d, mid %02x", b->s.slot, h->id.mid);
}

#ifdef SDTEST
/* Reads only (make SDTEST=1): the same 32 MB four times, 25 and 50 MHz, by hand and by
 * DMA. The sums must agree. */
static void sd_test(struct sdblk *b)
{
    for (int pass = 0; pass < 6; pass++) {
        struct sdhc *h = &b->s.h;
        uint32_t phys = h->dma_phys, sum = 0, bad = 0;
        if (pass & 1)
            h->dma_phys = 0;                           /* by hand */
        uint64_t t0 = mach_absolute_time();
        for (uint32_t at = 0; at < 65536u; at += BOUNCE_BLOCKS) {
            if (sdhc_read(h, 4096u + at, BOUNCE_BLOCKS, b->s.bounce))
                bad++;
            for (uint32_t i = 0; i < BOUNCE_BYTES / 4u; i++)
                sum = (sum << 1 | sum >> 31) ^ ((uint32_t *)(void *)b->s.bounce)[i];
        }
        uint32_t ms = (uint32_t)((mach_absolute_time() - t0) / 19200u);
        h->dma_phys = phys;
        LOG(b, "TEST %s %u kHz: 32 MB in %u ms, sum %08x, %u failed", pass & 1 ? "PIO" : "DMA", h->clock / 1000u, ms, sum, bad);
    }
    /* Writes, in the gap between the card's MBR and its partition (which begins at
     * block 2048): blocks 1024-1151, put back at the end. Every length matters little;
     * the ways of writing and reading must agree. */
    struct sdhc *h = &b->s.h;
    uint32_t phys = h->dma_phys, *w = (uint32_t *)(void *)b->s.bounce, bad = 0, err = 0;
    uint32_t *old = IOMalloc(BOUNCE_BYTES);
    if (!old || sdhc_read(h, 1024u, BOUNCE_BLOCKS, w))
        return;
    for (uint32_t i = 0; i < BOUNCE_BYTES / 4u; i++)
        old[i] = w[i];
    uint64_t t0 = mach_absolute_time();
    for (uint32_t pass = 0; pass < 64u; pass++) {
        uint32_t n = pass & 4u ? 1u + pass : BOUNCE_BLOCKS;
        for (uint32_t i = 0; i < n * 128u; i++)
            w[i] = (i * 2654435761u) ^ (pass * 0x01010101u);
        h->dma_phys = pass & 1u ? 0 : phys;
        err += sdhc_write(h, 1024u, n, w) != 0;
        for (uint32_t i = 0; i < n * 128u; i++)
            w[i] = 0x55555555u;
        h->dma_phys = pass & 2u ? 0 : phys;
        err += sdhc_read(h, 1024u, n, w) != 0;
        for (uint32_t i = 0; i < n * 128u; i++)
            bad += w[i] != ((i * 2654435761u) ^ (pass * 0x01010101u));
    }
    uint32_t ms = (uint32_t)((mach_absolute_time() - t0) / 19200u);
    h->dma_phys = phys;
    for (uint32_t i = 0; i < BOUNCE_BYTES / 4u; i++)
        w[i] = old[i];
    err += sdhc_write(h, 1024u, BOUNCE_BLOCKS, w) != 0;
    err += sdhc_read(h, 1024u, BOUNCE_BLOCKS, w) != 0;
    uint32_t back = 0;
    for (uint32_t i = 0; i < BOUNCE_BYTES / 4u; i++)
        back += w[i] != old[i];
    LOG(b, "TEST writes: 64 in %u ms, %u errors, %u wrong words; put back with %u wrong", ms, err, bad, back);
}
#endif

static void worker(void *arg, int wait_result)
{
    struct sdblk *b = arg;
    /*
     * After a warm reset (holding Power) the card keeps its power, and its
     * state from the last boot; it can then stop answering partway through
     * bring-up (runs 55, 56). sdhc_init power-cycles L11/L12 through the RPM
     * first (they are the RPM's: the arbiter refuses this processor's
     * writes), on every attempt; the retries stay for a card that is slow.
     * This runs before the card is published, never while it is in use.
     */
    int fail = sdhc_init(&b->s.h, b->s.slot);
    for (int i = 1; fail && b->s.slot == SDHC_SLOT_SD && i <= 6; i++) {
        IOSleep(250);
        LOG(b, "retry %d of 6", i);
        fail = sdhc_init(&b->s.h, b->s.slot);
    }
    if (fail) {
        LOG(b, "%s not available", b->s.slot == SDHC_SLOT_EMMC ? "eMMC" : "microSD card");
        /* Print cd state again later so it stays visible after Still waiting for root device. */
        if (b->s.slot == SDHC_SLOT_SD) {
            IOSleep(15000);
            LOG(b, "still no card (re-probe)");
            fail = sdhc_init(&b->s.h, b->s.slot);
            if (!fail)
                goto card_ready;
        }
        /* The service stays unregistered: nothing above it will match. */
        thread_terminate(current_thread());
        return;
    }
card_ready:
#ifdef SDTEST
    sd_test(b);                                        /* never published: nothing can be mounted or written */
    return;
#endif
    set_strings(b);
    IORegistryEntry_setPropertyNum(b, "msm-sectors", b->s.h.sectors, 64);
    IORegistryEntry_setPropertyNum(b, "msm-bus-width", b->s.h.bus_width, 32);
    b->s.ready = 1;
    IOService_registerService(b, 0);
    if (emmc_virt(b)) {
        void *lth = 0;
        if (kernel_thread_start(emmc_log_timer, b, &lth) == 0)
            thread_deallocate(lth);
        emmc_log_due = 1;
    }

    for (;;) {
        lck_mtx_lock(b->s.lock);
        while (!b->s.head && !(emmc_log_due && emmc_virt(b)))
            IOLockSleep(b->s.lock, &b->s.head, THREAD_UNINT);
        struct sd_req *r = b->s.head;
        if (r) {
            b->s.head = r->next;
            if (!b->s.head)
                b->s.tail = 0;
        }
        int do_log = emmc_log_due && emmc_virt(b);
        if (do_log)
            emmc_log_due = 0;
        lck_mtx_unlock(b->s.lock);

        if (r) {
            int write = r->count & 0x80000000u ? 1 : 0;
            r->count &= 0x7FFFFFFFu;
            uint32_t t0 = (uint32_t)mach_absolute_time() | 1u;
            sd_stats[5] = t0;
            IOReturn rc = run(b, r, write);
            sd_stats[5] = 0;
            sd_stats[4] += ((uint32_t)mach_absolute_time() - t0) >> 8;
            sd_stats[2 + write] += r->count;
            sd_stats[1]++;
            struct storage_completion c = r->done;
            uint64_t bytes = rc == kIOReturnSuccess ? (uint64_t)r->count * 512u : 0;
            IOFree(r, sizeof(*r));
            complete(&c, rc, bytes);
        }
        if (do_log)
            emmc_log_flush(b);
    }
}

/* ---- I/O entry points ---- */

static IOReturn queue(struct sdblk *b, void *md, uint64_t block, uint64_t count,
                      const struct storage_completion *done)
{
    if (!b->s.ready)
        return kIOReturnNotReady;
    if (!md || !count || count > 0x7FFFFFFFu || block + count > logical_sectors(b))
        return kIOReturnBadArgument;
    uint32_t dir = VCALL(md, VT_MD_GETDIRECTION, uint32_t (*)(void *))(md);
    int write = (dir & kIODirectionOut) && !(dir & kIODirectionIn);
    if (write && b->s.slot == SDHC_SLOT_EMMC &&
        (emmc_virt(b) ? (block < EMMC_VOFF) : (!sd_emmc_wmin || block < sd_emmc_wmin)))
        return kIOReturnNotWritable;
    struct sd_req *r = IOMalloc(sizeof(*r));
    if (!r)
        return kIOReturnNoMemory;
    r->next = 0;
    r->md = md;
    r->block = block;
    r->count = (uint32_t)count | (write ? 0x80000000u : 0);
    r->done = *done;
    lck_mtx_lock(b->s.lock);
    sd_stats[0]++;
    if (b->s.tail)
        b->s.tail->next = r;
    else
        b->s.head = r;
    b->s.tail = r;
    IOLockWakeup(b->s.lock, &b->s.head, 0);
    lck_mtx_unlock(b->s.lock);
    return kIOReturnSuccess;
}

/* slot 230: the call IOBlockStorageDriver makes */
static IOReturn sd_doAsync(struct sdblk *b, void *md, uint64_t block, uint64_t count, void *attributes,
                           struct storage_completion *done)
{
    if (!done)
        return kIOReturnBadArgument;
    return queue(b, md, block, count, done);
}

/* slot 227: the older form, completion by value */
static IOReturn sd_doAsync64(struct sdblk *b, void *md, uint64_t block, uint64_t count,
                             struct storage_completion done)
{
    return queue(b, md, block, count, &done);
}

/* slot 206: the 32-bit form */
static IOReturn sd_doAsync32(struct sdblk *b, void *md, uint32_t block, uint32_t count,
                             struct storage_completion done)
{
    return queue(b, md, block, count, &done);
}

/* ---- the rest of IOBlockStorageDevice ---- */

static IOReturn sd_unsupported(struct sdblk *b) { return kIOReturnUnsupported; }
static IOReturn sd_success(struct sdblk *b) { return kIOReturnSuccess; }

static uint32_t sd_formatCaps(const struct sdblk *b, uint64_t *caps, uint32_t max)
{
    if (caps && max)
        caps[0] = logical_sectors(b) * 512u;
    return 1;
}

static char *sd_vendor(struct sdblk *b) { return b->s.vendor; }
static char *sd_product(struct sdblk *b) { return b->s.product; }
static char *sd_revision(struct sdblk *b) { return b->s.revision; }
static char *sd_info(struct sdblk *b) { return b->s.info; }

static IOReturn sd_blockSize(struct sdblk *b, uint64_t *v)
{
    *v = 512u;
    return kIOReturnSuccess;
}

static IOReturn sd_false(struct sdblk *b, uint8_t *v)
{
    *v = 0;
    return kIOReturnSuccess;
}

static IOReturn sd_maxValid(struct sdblk *b, uint64_t *v)
{
    *v = logical_sectors(b) - 1u;
    return kIOReturnSuccess;
}

static IOReturn sd_mediaState(struct sdblk *b, uint8_t *present, uint8_t *changed)
{
    uint8_t now = (uint8_t)b->s.ready;
    if (present)
        *present = now;
    if (changed)
        *changed = (uint8_t)(now != b->s.media_reported);
    b->s.media_reported = now;
    return kIOReturnSuccess;
}

static IOReturn sd_poll(struct sdblk *b, uint8_t *required, uint8_t *expensive)
{
    if (required)
        *required = 0;
    if (expensive)
        *expensive = 0;
    return kIOReturnSuccess;
}

static IOReturn sd_writeProtect(struct sdblk *b, uint8_t *v)
{
    *v = b->s.slot == SDHC_SLOT_EMMC && !sd_emmc_wmin;
    return kIOReturnSuccess;
}

/* ---- IOService ---- */

static int g_vt_bad;

static int sd_start(struct sdblk *b, void *provider)
{
    if (g_vt_bad || !IOService_start(b, provider))
        return 0;
    void *num = OSMetaClassBase_safeMetaCast(IORegistryEntry_getProperty(b, "msm-slot"), OSNumber_gMetaClass);
    b->s.slot = num ? (int)OSNumber_unsigned32BitValue(num) : 0;
    uint32_t mask = 3;
    PE_parse_boot_argn("msmsd", &mask, sizeof(mask));
    PE_parse_boot_argn("msmsd_emmc_wmin", &sd_emmc_wmin, sizeof(sd_emmc_wmin));
    if ((b->s.slot != SDHC_SLOT_EMMC && b->s.slot != SDHC_SLOT_SD) || !(mask & (1u << (b->s.slot - 1)))) {
        IOLog("msmsd: slot %d off (boot-arg msmsd=%u)\n", b->s.slot, mask);
        IOService_stop(b, provider);
        return 0;
    }
    b->s.lock = IOLockAlloc();
    b->s.bounce = IOMallocContiguous(BOUNCE_BYTES + 4096u, 4096u, &b->s.h.dma_phys);
    if (b->s.bounce) {
        b->s.h.dma_va = b->s.bounce;
        b->s.h.desc = (uint32_t *)(void *)(b->s.bounce + BOUNCE_BYTES);
        b->s.h.desc_phys = b->s.h.dma_phys + BOUNCE_BYTES;
    }
    void *thread = 0;
    if (!b->s.lock || !b->s.bounce || kernel_thread_start(worker, b, &thread) != 0) {
        LOG(b, "cannot start the worker thread");
        IOService_stop(b, provider);
        return 0;
    }
    os_retain(b);                                      /* held by the worker, which never ends once up */
    thread_deallocate(thread);
    return 1;
}

/* ---- class plumbing ---- */

static struct { vfn *vptr; uint32_t fields[5]; } sd_meta;
static vfn sd_meta_vt[VT_META_SLOTS];
static vfn *sd_vt;   /* VT_BSD_SLOTS slots, kmod_vt_alloc */

static const void *sd_getMetaClass(const void *self) { return &sd_meta; }

static struct sdblk *sd_d1(struct sdblk *b)
{
    IOService_dtor(b);
    return b;
}

static void sd_d0(struct sdblk *b)
{
    IOService_dtor(b);
    OSObject_delete(b, sizeof(*b));
}

static void sd_free(struct sdblk *b)
{
    /* Reached only when start failed: a started worker holds a reference. */
    if (b->s.bounce)
        IOFreeContiguous(b->s.bounce, BOUNCE_BYTES + 4096u);
    if (b->s.lock)
        IOLockFree(b->s.lock);
    IOService_free(b);
}

static void *sd_alloc(const void *meta)
{
    struct sdblk *b = OSObject_new(sizeof(*b));
    if (!b)
        return 0;
    bzero(b, sizeof(*b));
    IOService_ctor(b, &sd_meta);
    b->vptr = sd_vt;
    OSMetaClass_instanceConstructed(&sd_meta);
    return b;
}

void sd_meta_init(void)
{
    vfn *base = VT_SLOTS(IOBlockStorageDevice_vtable);
    sd_vt = kmod_vt_alloc(VT_BSD_SLOTS);
    for (int i = 0; i < VT_BSD_SLOTS; i++)
        sd_vt[i] = base[i];
    sd_vt[VT_D1] = (vfn)sd_d1;
    sd_vt[VT_D0] = (vfn)sd_d0;
    sd_vt[VT_GETMETACLASS] = (vfn)sd_getMetaClass;
    sd_vt[VT_FREE] = (vfn)sd_free;
    sd_vt[VT_START] = (vfn)sd_start;
    sd_vt[VT_BSD_DOASYNC32] = (vfn)sd_doAsync32;
    sd_vt[VT_BSD_DOSYNC] = (vfn)sd_unsupported;
    sd_vt[VT_BSD_EJECT] = (vfn)sd_unsupported;
    sd_vt[VT_BSD_FORMAT] = (vfn)sd_unsupported;
    sd_vt[VT_BSD_FORMATCAPS] = (vfn)sd_formatCaps;
    sd_vt[VT_BSD_LOCK] = (vfn)sd_unsupported;
    sd_vt[VT_BSD_SYNCCACHE] = (vfn)sd_success;
    sd_vt[VT_BSD_VENDOR] = (vfn)sd_vendor;
    sd_vt[VT_BSD_PRODUCT] = (vfn)sd_product;
    sd_vt[VT_BSD_REVISION] = (vfn)sd_revision;
    sd_vt[VT_BSD_INFO] = (vfn)sd_info;
    sd_vt[VT_BSD_BLOCKSIZE] = (vfn)sd_blockSize;
    sd_vt[VT_BSD_EJECTABLE] = (vfn)sd_false;
    sd_vt[VT_BSD_LOCKABLE] = (vfn)sd_false;
    sd_vt[VT_BSD_MAXVALID] = (vfn)sd_maxValid;
    sd_vt[VT_BSD_MEDIASTATE] = (vfn)sd_mediaState;
    sd_vt[VT_BSD_POLL] = (vfn)sd_poll;
    sd_vt[VT_BSD_REMOVABLE] = (vfn)sd_false;
    sd_vt[VT_BSD_WRITEPROT] = (vfn)sd_writeProtect;
    sd_vt[VT_BSD_DOASYNC64] = (vfn)sd_doAsync64;
    sd_vt[VT_BSD_DOASYNC] = (vfn)sd_doAsync;
    for (int i = 0; i < VT_BSD_SLOTS; i++)
        if (sd_vt[i] == (vfn)cxa_pure_virtual) {
            /* The slot map is wrong for this IOStorageFamily: keep the
             * display running and leave the storage class unused. */
            IOLog("msmsd: IOBlockStorageDevice slot %d is pure here; SD/eMMC disabled\n", i);
            g_vt_bad = 1;
        }

    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        sd_meta_vt[i] = mvt[i];
    sd_meta_vt[VT_META_ALLOC] = (vfn)sd_alloc;
    OSMetaClass_ctor(&sd_meta, "MSMSDHC", IOBlockStorageDevice_gMetaClass, sizeof(struct sdblk));
    sd_meta.vptr = sd_meta_vt;
}

void sd_meta_fini(void)
{
    OSMetaClass_dtor(&sd_meta);
}
