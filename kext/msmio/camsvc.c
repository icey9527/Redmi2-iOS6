/*
 * The cameras for programs: a service of class AppleH2CamIn, which is what makes
 * iOS's camera code load a capture plug-in of ours (docs/CAMERA-PLAN.md), and its
 * client (camuser.h). One client at a time has a camera. Included by cam.c.
 */
#include "../msmaudio/msmdrm.h"
#include "../msmaudio/gpusvc.h"
#include "camuser.h"

#define NBUF       4u
#ifndef kIOReturnExclusiveAccess
#define kIOReturnExclusiveAccess ((IOReturn)0xe00002c5)
#endif
#ifndef kIOReturnNotOpen
#define kIOReturnNotOpen ((IOReturn)0xe00002cd)
#endif
#ifndef kIOMapCopybackCache
#define kIOMapCopybackCache 0x300u
#endif
#define FULL_BYTES (3u * 3200u * 1920u + 65536u)        /* three large pictures, in the graphics pool */
#ifdef WT88047
#define HALF_BYTES (NBUF * ((2040u * 1224u + 4095u) & ~4095u))
#else
#define HALF_BYTES (NBUF * ((1600u * 960u + 4095u) & ~4095u))
#endif

static struct {
    void *lock;            /* everything but the frame loop's own state */
    void *owner;                /* the client whose camera runs */
    int cam, mode;
    /* kept once made. Small pictures lie in memory of iOS's own: programs read that
     * through the cache, the pool never (170 ms a picture instead of 20). */
    struct gbo *bo;
    void *half;
    uint32_t half_phys;
    uint32_t phys, bytes;       /* the one in use */
    uint8_t *va;
    uint32_t line, rows, step, nbuf;
    volatile int run, running;
    /* frame loop and CAM_WAIT, under `spin` */
    void *spin;
    uint32_t hw[2];             /* the buffers in the write master's two address registers */
    int latest, held;           /* newest whole picture; the client's; -1 none */
    volatile uint32_t seq;
    uint64_t when;
    uint32_t dropped;
    uint16_t id[2];
    volatile int ready;         /* cam_thread knows the sensors */
    uint8_t motor;              /* the focus motor's 7-bit address, 0 none */
    uint32_t lens;              /* where the motor was last sent */
} cs = { .latest = -1, .held = -1 };

static uint32_t buf_phys(uint32_t i) { return cs.phys + i * cs.step; }

static void frame_loop(void *arg, int wait_result)
{
    uint32_t idle = 0, first = 1;
    while (cs.run) {
        IOSleep(3);
        uint32_t s0 = rd(VFE(0x38)), s1 = rd(VFE(0x3c));
        wr(VFE(0x30), s0);
        wr(VFE(0x34), s1);
        wr(VFE(0x24), 1);
        if (!(s0 >> 8 & 1u)) {
            if (++idle == 500) {
                uint16_t on = 0, count = 0;
                if (cs.cam == CAM_REAR) {
                    sensor_read(REAR_ADDR, 0x0100, &on);
#ifdef WT88047
                    sensor_read(REAR_ADDR, 0x3018, &count);
                    IOLog("msmcam: rear sensor: on %04x, 3018 %04x\n", on, count);
#else
                    sensor_read(REAR_ADDR, 0x0005, &count);
                    IOLog("msmcam: rear sensor: on %04x, frames %04x\n", on, count);
#endif
                }
                IOLog("msmcam: no picture for 1.5s: VFE %08x %08x; ISPIF %08x; CSID %08x pkts=%u; PHY %08x\n", s0, s1,
                      rd(ISPIF(0x21c)), rd(CSID(0x68)), rd(CSID(0x90)), rd(PHY(0x18c)));
            }
            continue;
        }
        idle = 0;
        /* the register not in use now holds the picture just finished */
        uint32_t done = rd(VFE(0x268)) & 1u ? 0 : 1;
        lck_mtx_lock(cs.spin);
        uint32_t full = cs.hw[done], fresh = NBUF;
        for (uint32_t i = 0; i < cs.nbuf; i++)
            if (i != cs.hw[0] && i != cs.hw[1] && (int)i != cs.held && (int)i != cs.latest)
                fresh = i;
        if (fresh == NBUF && cs.latest >= 0 && cs.latest != cs.held) {
            fresh = (uint32_t)cs.latest;        /* nobody took it */
            cs.dropped++;
        }
        if (fresh < NBUF && !first) {
            wr(VFE(done ? 0x74 : 0x70), buf_phys(fresh));
            cs.hw[done] = fresh;
            /* the CPU's stale lines of it go; the memory has the picture */
            flush_dcache((uint32_t)(uintptr_t)cs.va + full * cs.step, cs.line * cs.rows, 0);
            cs.latest = (int)full;
            cs.when = mach_absolute_time();
            cs.seq++;
            if (cs.seq == 1 || cs.seq == 30) {
                const uint8_t *px = cs.va + full * cs.step;
                uint32_t total = cs.line * cs.rows, mn = 255, mx = 0, sum = 0, gt70 = 0;
                uint32_t stride = total > 64u ? total / 64u : 1u;
                for (uint32_t k = 0; k < 64u && k * stride < total; k++) {
                    uint8_t v = px[k * stride];
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                    if (v > 70u) gt70++;
                    sum += v;
                }
                /* Center 50% 2x2 Bayer quad averages (even/odd row x col). */
                uint32_t q[4] = { 0, 0, 0, 0 }, qn = 0, mmn = 255, mmx = 0;
                uint32_t w4 = (cs.line / 5u) & ~3u;
                for (uint32_t y = (cs.rows / 4u) & ~1u; y + 1u < cs.rows * 3u / 4u; y += 16u) {
                    const uint8_t *r0 = px + y * cs.line, *r1 = r0 + cs.line;
                    for (uint32_t x = (w4 / 4u) & ~3u; x + 4u < w4 * 3u / 4u; x += 28u) {
                        uint32_t o = (x / 4u) * 5u;
                        uint8_t v0 = r0[o], v1 = r0[o + 1], v2 = r1[o], v3 = r1[o + 1];
                        q[0] += v0; q[1] += v1; q[2] += v2; q[3] += v3; qn++;
                        if (v0 < mmn) mmn = v0;
                        if (v1 < mmn) mmn = v1;
                        if (v0 > mmx) mmx = v0;
                        if (v1 > mmx) mmx = v1;
                    }
                }
                if (!qn) qn = 1;
                IOLog("msmcam: frame %u done=%u px=%02x%02x%02x%02x %02x%02x%02x%02x min=%u max=%u avg=%u gt70=%u mid=%u..%u q=%u/%u/%u/%u\n",
                      cs.seq, done, px[0], px[1], px[2], px[3], px[4], px[5], px[6], px[7],
                      mn, mx, sum / 64u, gt70, mmn, mmx,
                      q[0] / qn, q[1] / qn, q[2] / qn, q[3] / qn);
            }
        }
        first = 0;
        lck_mtx_unlock(cs.spin);
    }
    cs.running = 0;
}

/* L10 is the cameras' alone. The focus motor's supply, L17, is also the screen's and the
 * sensor hub's (stock tree 13: always on) and is on when we start. NEVER switch it here:
 * the first image that did ran iOS on a black screen (2026-12-23). */
static void sensor_power(int cam, int on)
{
    if (!on) {
        all_off();
        clocks_off();
#ifdef WT88047
        rpm_ldo(2, 1200000u, 0, 0);
        rpm_ldo(10, 2800000u, 0, 0);
#else
        rpm_ldo(10, 1800000u, 0, 0);
#endif
        return;
    }
#ifdef WT88047
    if (cam == CAM_FRONT) {
        /* Silence rear + VCM + MCLK0 so shared 0x10 CCI address never collides. */
        out(P_REAR_PWDN, 0, 0);
        out(P_REAR_RESET, 0, 0);
        if (af_pwdm) {
            wr(af_pwdm + 1, 0u);
            wr(af_pwdm, 1u << 9);
        }
        branch(0x52018, 0);
        rpm_ldo(6, 1800000u, 100u, 1);
        rpm_ldo(2, 1200000u, 100u, 1);
        IOSleep(5);
        rpm_ldo(17, 2850000u, 150u, 1);
        IOSleep(5);
        clocks_on();
        wr(PIN(P_MCLK1, 0), 1u << 2);
        out(P_FRONT_STANDBY, 0, 5);
        out(P_FRONT_STANDBY, 1, 10);
        out(P_FRONT_RESET, 0, 5);
        out(P_FRONT_RESET, 1, 10);
        front_mclk_xo = rcg(0x53000, 1, 1, 3, 100) != 0;
        if (front_mclk_xo)
            rcg(0x53000, 0, 0, 0, 0);
        branch(0x53018, 1);
        IOSleep(10);
        return;
    }
    /* Isolate front before touching rear (shared 0x10). */
    out(P_FRONT_STANDBY, 0, 0);
    out(P_FRONT_RESET, 0, 0);
    branch(0x53018, 0);
    out(P_REAR_RESET, 0, 1);
    rpm_ldo(6, 1800000u, 100u, 1);      /* dovdd 1.8V (shared: never turn off) */
    rpm_ldo(17, 2850000u, 150u, 1);     /* avdd 2.85V (never turn off; active NPM) */
    rpm_ldo(2, 1200000u, 100u, 1);      /* dvdd 1.2V (active NPM) */
    rpm_ldo(10, 2800000u, 100u, 1);     /* vaf 2.8V (active NPM) */
    clocks_on();
    if (rcg(0x52000, 1, 1, 3, 100))     /* MCLK0: GPLL0 800M * 3 / 100 = 24.0 MHz */
        rcg(0x52000, 0, 0, 0, 0);
    branch(0x52018, 1);
    if (af_pwdm) {
        wr(af_pwdm + 1, 2u);
        wr(af_pwdm, 1u << 9);
    }
    out(P_REAR_PWDN, 1, 5);
    out(P_REAR_RESET, 0, 5);
    out(P_REAR_RESET, 1, 10);
#else
    rpm_ldo(10, 1800000u, 100u, 1);     /* both sensors' digital supply */
    clocks_on();
    if (cam == CAM_REAR) {
        out(P_REAR_RESET, 0, 1);
        out(P_VANA, 1, 5);
        rcg(0x52000, 1, 1, 2, 67);
        branch(0x52018, 1);
        IOSleep(10);
        out(P_REAR_RESET, 1, 20);
    } else {
        out(P_VANA, 0, 0);
        out(P_FRONT_STANDBY, 0, 1);
        out(P_FRONT_STANDBY, 1, 1);
        out(P_FRONT_RESET, 0, 1);
        out(P_FRONT_RESET, 1, 10);
        out(P_VANA, 1, 6);
        out(P_FRONT_RESET, 0, 10);
        rcg(0x53000, 1, 1, 2, 67);
        branch(0x53018, 1);
        IOSleep(50);
        out(P_FRONT_RESET, 1, 1);
        out(P_FRONT_STANDBY, 0, 10);
    }
#endif
}

/* Under cs.lock. */
static void cam_stop(void)
{
    if (!cs.owner)
        return;
    wr(ISPIF(0x248), 0xfffffcffu);      /* stop at the frame's end */
    IOSleep(80);
    cs.run = 0;
    for (int i = 0; cs.running && i < 100; i++)
        IOSleep(5);
    wr(VFE(0x6c), 0);
    wr(VFE(0x4c), 1);
    IOSleep(40);
    if (cs.cam == CAM_REAR) {
        motor_off();
        sensor_write8(REAR_ADDR, 0x0100, 0);
    }
#ifdef WT88047
    else if (cs.cam == CAM_FRONT) {
        sensor_write8(FRONT_ADDR, 0x0100, 0);
    }
#endif
    cap_power(0);
    sensor_power(cs.cam, 0);
    STEP("off after %u pictures (%u not taken)", cs.seq, cs.dropped);
    cs.owner = 0;
}

static IOReturn cam_go(void *owner, int cam, int mode)
{
    IOLog("msmcam: go cam=%d mode=%d\n", cam, mode);
    if (cs.owner && cs.owner != owner)
        return kIOReturnExclusiveAccess;
#ifdef WT88047
    if (mode)
        return kIOReturnUnsupported;
#endif
    cam_stop();
#ifndef WT88047
    if (cam == CAM_REAR && mode) {
        if (!cs.bo && !(cs.bo = gpu_bo_new(FULL_BYTES, MSM_BO_WC)))
            return kIOReturnNoMemory;
        cs.phys = cs.bo->phys;
        cs.va = (uint8_t *)cs.bo->va;
        cs.bytes = cs.bo->size;
    } else
#endif
    {
        if (!cs.half)
            return kIOReturnNoMemory;
        cs.phys = cs.half_phys;
        cs.va = cs.half;
        cs.bytes = HALF_BYTES;
    }
    cs.cam = cam;
    cs.mode = cam == CAM_REAR ? mode : 0;
#ifdef WT88047
    cs.line = cam == CAM_FRONT ? 1000u : 2040u;
    cs.rows = cam == CAM_FRONT ? 600u : 1224u;
#else
    cs.line = cam == CAM_FRONT ? 1280u : mode ? 3200u : 1600u;
    cs.rows = cam == CAM_FRONT ? 480u : mode ? 1920u : 960u;
#endif
    cs.step = (cs.line * cs.rows + 4095u) & ~4095u;
    cs.nbuf = cam == CAM_REAR && mode ? 3u : NBUF;
    cs.hw[0] = 0;
    cs.hw[1] = 1;
    cs.latest = cs.held = -1;
    cs.seq = cs.dropped = 0;
    sensor_power(cam, 1);
    cap_unit = cam == CAM_FRONT;
    cs.owner = owner;           /* from here on cam_stop undoes it all */
    uint16_t id = 0;
    const char *step = "cci";
    int bad = cci_reset(
#ifdef WT88047
        0
#else
        cam == CAM_FRONT
#endif
    );
    if (!bad) {
        step = "id";
        bad = sensor_read(cam == CAM_FRONT ? FRONT_ADDR : REAR_ADDR, cam == CAM_FRONT ? FRONT_ID_REG : REAR_ID_REG, &id);
    }
    if (!bad) {
        step = "cap_pwr";
        bad = cap_power(1);
    }
    if (!bad) {
        cap_receiver();
        cap_writer(cs.line, cs.rows, buf_phys(0), buf_phys(1));
        step = "sensor_cfg";
        bad = cam == CAM_FRONT ? front_configure() : rear_configure(mode);
    }
    if (!bad) {
        step = "stream_on";
#ifdef WT88047
        bad = sensor_write8(cam == CAM_FRONT ? FRONT_ADDR : REAR_ADDR, 0x0100, 1);
#else
        bad = cam == CAM_FRONT ? sensor_write(FRONT_ADDR, 0x3400, 0x7a24) : sensor_write8(REAR_ADDR, 0x0100, 1);
#endif
    }
    if (bad) {
        IOLog("msmcam: start failed at %s cam=%d id=%04x status=%08x\n", step, cam, id, last_status);
        cam_stop();
        return kIOReturnIOError;
    }
    if (cam == CAM_REAR && motor_on())
        IOLog("msmcam: motor_on failed status=%08x\n", last_status);
    /* The write master only counts lines: let whole frames come before the
     * router opens, or every picture is shifted. */
    IOSleep(cam == CAM_FRONT ? 300 : 100);
    cs.run = cs.running = 1;
    void *th;
    if (kernel_thread_start(frame_loop, 0, &th)) {
        cs.run = cs.running = 0;
        cam_stop();
        return kIOReturnNoResources;
    }
    thread_deallocate(th);
    wr(ISPIF(0x248), 0xfffffdffu);      /* raw 0, channel 0: on at the next frame */
    IOLog("msmcam: started cam=%d mode=%d id=%04x buffers=%08x %ux%u\n", cam, mode, id, cs.phys, cs.line, cs.rows);
#ifdef WT88047
    if (cam == CAM_REAR) {
        uint16_t r0100 = 0, r3018 = 0, r3500 = 0, r3501 = 0, r3502 = 0, r3508 = 0, r3509 = 0, r380e = 0, r380f = 0;
        sensor_read(REAR_ADDR, 0x0100, &r0100);
        sensor_read(REAR_ADDR, 0x3018, &r3018);
        sensor_read(REAR_ADDR, 0x3500, &r3500);
        sensor_read(REAR_ADDR, 0x3501, &r3501);
        sensor_read(REAR_ADDR, 0x3502, &r3502);
        sensor_read(REAR_ADDR, 0x3508, &r3508);
        sensor_read(REAR_ADDR, 0x3509, &r3509);
        sensor_read(REAR_ADDR, 0x380e, &r380e);
        sensor_read(REAR_ADDR, 0x380f, &r380f);
        IOLog("msmcam: ov8865 on=%02x mipi=%02x exp=%02x%02x%02x gain=%02x%02x vts=%02x%02x\n",
              r0100 >> 8, r3018 >> 8, r3500 >> 8, r3501 >> 8, r3502 >> 8,
              r3508 >> 8, r3509 >> 8, r380e >> 8, r380f >> 8);
    }
#endif
    return kIOReturnSuccess;
}

/* ---- the client ---- */

struct camargs {                /* IOExternalMethodArguments */
    uint32_t version, selector;
    uint32_t async_wake_port;
    void *async_reference;
    uint32_t async_reference_count;
    const uint64_t *in;
    uint32_t nin;
    const void *struct_in;
    uint32_t struct_in_size;
    void *struct_in_desc;
    uint64_t *out;
    uint32_t nout;
    void *struct_out;
    uint32_t struct_out_size;
    void *struct_out_desc;
};

struct camuc {
    vfn *vptr;
    uint8_t base[SIZEOF_IOUSERCLIENT - sizeof(vfn *)];
    void *owner;
};

static IOReturn uc_method(struct camuc *u, uint32_t sel, struct camargs *a, void *dispatch, void *target, void *ref)
{
    static const uint8_t nin[CAM_NSEL] = { 2, 0, 2, 3, 1, 0, 2, 1 }, nout[CAM_NSEL] = { 4, 0, 4, 0, 0, 3, 1, 0 };
    if (!u->owner)
        return kIOReturnNotReady;
    if (sel >= CAM_NSEL || a->nin < nin[sel] || a->nout < nout[sel])
        return kIOReturnBadArgument;
    IOReturn rc = kIOReturnSuccess;
    const uint64_t *in = a->in;
    uint64_t *o = a->out;
    a->nout = nout[sel];
    if (sel == CAM_WAIT) {
        uint32_t last = (uint32_t)in[0], ms = in[1] > 2000 ? 2000u : (uint32_t)in[1];
        lck_mtx_lock(cs.spin);
        if (cs.owner == u)
            cs.held = -1;
        lck_mtx_unlock(cs.spin);
        for (uint32_t t = 0;; t += 3) {
            if (cs.owner != u || !cs.run)
                return kIOReturnNotOpen;
            lck_mtx_lock(cs.spin);
            int got = cs.latest >= 0 && cs.seq != last;
            if (got) {
                cs.held = cs.latest;
                o[0] = (uint32_t)cs.held;
                o[1] = cs.seq;
                o[2] = (uint32_t)cs.when;
                o[3] = (uint32_t)(cs.when >> 32);
            }
            lck_mtx_unlock(cs.spin);
            if (got)
                return kIOReturnSuccess;
            if (t >= ms)
                return kIOReturnTimeout;
            IOSleep(3);
        }
    }
    for (int i = 0; !cs.ready; i++) {
        if (i == 200)
            return kIOReturnNotReady;
        IOSleep(100);
    }
    lck_mtx_lock(cs.lock);
    switch (sel) {
    case CAM_START:
        rc = in[0] > 1 || in[1] > 1 ? kIOReturnBadArgument : cam_go(u, (int)in[0], (int)in[1]);
#ifdef WT88047
        o[0] = cs.cam == CAM_FRONT ? 800u : 1632u;
#else
        o[0] = cs.cam == CAM_FRONT ? 640u : cs.mode ? 2560u : 1280u;
#endif
        o[1] = cs.rows;
        o[2] = cs.line;
        o[3] = cs.step;
        break;
    case CAM_STOP:
        if (cs.owner == u) {
            cam_stop();
            flash_set(0, 0);            /* never leave the LED lit past the camera */
        }
        break;
    case CAM_EXPOSE:
#ifdef WT88047
        rc = cs.owner != u || in[1] < 32 || in[1] > 512 || in[2] > 0xffff || in[0] + 13 > in[2] || !in[0]
                 ? kIOReturnBadArgument
                 : (cs.cam == CAM_FRONT ? front_exposure((uint32_t)in[0], (uint32_t)in[1], (uint32_t)in[2])
                                        : rear_exposure((uint32_t)in[0], (uint32_t)in[1], (uint32_t)in[2]))
                     ? kIOReturnIOError : kIOReturnSuccess;
#else
        rc = cs.owner != u || cs.cam != CAM_REAR || in[1] < 32 || in[1] > 512 || in[2] > 0xffff || in[0] + 13 > in[2] || !in[0]
                 ? kIOReturnBadArgument
                 : rear_exposure((uint32_t)in[0], (uint32_t)in[1], (uint32_t)in[2]) ? kIOReturnIOError : kIOReturnSuccess;
#endif
        break;
    case CAM_FOCUS:
        rc = cs.owner != u || cs.cam != CAM_REAR || !cs.motor || in[0] > 1023 ? kIOReturnUnsupported
                 : motor_to((uint32_t)in[0]) ? kIOReturnIOError : kIOReturnSuccess;
        break;
    case CAM_FLASH:
        rc = in[0] > 2 ? kIOReturnBadArgument : flash_set((int)in[0], (uint32_t)in[1]) < 0
                 ? kIOReturnUnsupported : kIOReturnSuccess;
        IOLog("msmcam: CAM_FLASH mode=%u ms=%u rc=%#x\n", (unsigned)in[0], (unsigned)in[1], (unsigned)rc);
        o[0] = in[0];
        break;
    case CAM_PATTERN:
        rc = cs.owner != u || cs.cam != CAM_REAR || in[0] > 4 ? kIOReturnBadArgument
#ifdef WT88047
                 : sensor_write8(REAR_ADDR, 0x5e00, in[0] ? 0x80u : 0u) ? kIOReturnIOError
#else
                 : sensor_write8(REAR_ADDR, 0x0600, 0) || sensor_write8(REAR_ADDR, 0x0601, (uint8_t)in[0]) ? kIOReturnIOError
#endif
                 : kIOReturnSuccess;
        break;
    case CAM_INFO:
        o[0] = cs.id[0];
        o[1] = cs.id[1];
        o[2] = cs.motor;
        break;
    }
    lck_mtx_unlock(cs.lock);
    return rc;
}

static IOReturn uc_memory(struct camuc *u, uint32_t type, IOOptionBits *options, void **memory)
{
    if (!u->owner || type || cs.owner != u)
        return kIOReturnNotFound;
    void *md = IOMemoryDescriptor_withPhysicalAddress(cs.phys, cs.bytes, kIODirectionInOut);
    if (!md)
        return kIOReturnNoMemory;
    *options = kIOMapCopybackCache;     /* read by the CPU: frame_loop drops the stale lines */
    *memory = md;
    return kIOReturnSuccess;
}

static void uc_done(struct camuc *u)
{
    if (!cs.lock)
        return;
    lck_mtx_lock(cs.lock);
    if (cs.owner == u) {
        cam_stop();
        flash_set(0, 0);                /* never leave LED lit if client dies */
    }
    lck_mtx_unlock(cs.lock);
}

static IOReturn uc_close(struct camuc *u)
{
    uc_done(u);
    u->owner = 0;
    IOService_terminate(u, 0);
    return kIOReturnSuccess;
}

static int uc_start(struct camuc *u, void *provider)
{
    if (!IOService_start(u, provider))
        return 0;
    u->owner = provider;
    return 1;
}

static void uc_free(struct camuc *u)
{
    uc_done(u);
    IOUserClient_free(u);
}

/* ---- class plumbing (as kext/msmaudio/gpusvc.c) ---- */

struct camsvc { vfn *vptr; uint8_t base[SIZEOF_IOSERVICE - sizeof(vfn *)]; };
static struct { vfn *vptr; uint32_t fields[5]; } svc_meta, uc_meta;
static vfn svc_meta_vt[VT_META_SLOTS], uc_meta_vt[VT_META_SLOTS], svc_vt[VT_IOSERVICE_SLOTS], uc_vt[VT_IOUSERCLIENT_SLOTS];

static const void *svc_getMetaClass(const void *self) { return &svc_meta; }
static const void *uc_getMetaClass(const void *self) { return &uc_meta; }
static void *svc_d1(void *s) { IOService_dtor(s); return s; }
static void svc_d0(void *s) { IOService_dtor(s); OSObject_delete(s, sizeof(struct camsvc)); }
static void *uc_d1(void *s) { IOUserClient_dtor(s); return s; }
static void uc_d0(void *s) { IOUserClient_dtor(s); OSObject_delete(s, sizeof(struct camuc)); }

static void *svc_alloc(const void *meta)
{
    struct camsvc *s = OSObject_new(sizeof *s);
    if (!s)
        return 0;
    bzero(s, sizeof *s);
    IOService_ctor(s, &svc_meta);
    s->vptr = svc_vt;
    OSMetaClass_instanceConstructed(&svc_meta);
    return s;
}

static void *uc_alloc(const void *meta)
{
    struct camuc *u = OSObject_new(sizeof *u);
    if (!u)
        return 0;
    bzero(u, sizeof *u);
    IOUserClient_ctor(u, &uc_meta);
    u->vptr = uc_vt;
    OSMetaClass_instanceConstructed(&uc_meta);
    return u;
}

static int svc_start(void *s, void *provider)
{
    if (cs.lock || !IOService_start(s, provider))
        return 0;
    cs.spin = IOLockAlloc();
    cs.lock = IOLockAlloc();
    cs.half = IOMallocContiguous(HALF_BYTES, 4096, &cs.half_phys);      /* now: later there may be no such piece */
    IOLog("msmcam: %u picture buffers of %u bytes at %08x%s\n", NBUF, HALF_BYTES / NBUF, cs.half_phys,
          cs.half ? "" : " FAILED: no preview until this fits");
    if (cs.half) {
        bzero(cs.half, HALF_BYTES);
        flush_dcache((uint32_t)(uintptr_t)cs.half, HALF_BYTES, 0);
    }
    cam_start();
    IOService_registerService(s, 0);
    return 1;
}

static IOReturn svc_newUserClient(void *s, task_t task, void *security, uint32_t type, void **handler)
{
    void *u = uc_alloc(0);
    if (!u)
        return kIOReturnNoMemory;
    if (!VCALL(u, VT_INITWITHTASK3, int (*)(void *, task_t, void *, uint32_t))(u, task, security, type) ||
        !IOService_attach(u, s)) {
        os_release(u);
        return kIOReturnError;
    }
    if (!VCALL(u, VT_START, int (*)(void *, void *))(u, s)) {
        IOService_detach(u, s);
        os_release(u);
        return kIOReturnError;
    }
    *handler = u;
    return kIOReturnSuccess;
}

static void meta(void *m, vfn *vt, const char *name, const void *super, uint32_t size, void *alloc)
{
    vfn *mvt = VT_SLOTS(OSMetaClass_vtable);
    for (int i = 0; i < VT_META_SLOTS; i++)
        vt[i] = mvt[i];
    vt[VT_META_ALLOC] = (vfn)alloc;
    OSMetaClass_ctor(m, name, super, size);
    *(vfn **)m = vt;
}

void cam_meta_init(void)
{
    vfn *b = VT_SLOTS(IOService_vtable), *c = VT_SLOTS(IOUserClient_vtable);
    for (int i = 0; i < VT_IOSERVICE_SLOTS; i++)
        svc_vt[i] = b[i];
    svc_vt[VT_D1] = (vfn)svc_d1;
    svc_vt[VT_D0] = (vfn)svc_d0;
    svc_vt[VT_GETMETACLASS] = (vfn)svc_getMetaClass;
    svc_vt[VT_START] = (vfn)svc_start;
    svc_vt[VT_NEWUSERCLIENT4] = (vfn)svc_newUserClient;
    for (int i = 0; i < VT_IOUSERCLIENT_SLOTS; i++)
        uc_vt[i] = c[i];
    uc_vt[VT_D1] = (vfn)uc_d1;
    uc_vt[VT_D0] = (vfn)uc_d0;
    uc_vt[VT_GETMETACLASS] = (vfn)uc_getMetaClass;
    uc_vt[VT_FREE] = (vfn)uc_free;
    uc_vt[VT_START] = (vfn)uc_start;
    uc_vt[VT_EXTERNALMETHOD] = (vfn)uc_method;
    uc_vt[VT_CLIENTCLOSE] = (vfn)uc_close;
    uc_vt[VT_CLIENTMEMORYFORTYPE] = (vfn)uc_memory;
    meta(&svc_meta, svc_meta_vt, CAM_CLASS, IOService_gMetaClass, sizeof(struct camsvc), svc_alloc);
    meta(&uc_meta, uc_meta_vt, "AppleH2CamInUserClient", IOUserClient_gMetaClass, sizeof(struct camuc), uc_alloc);
}

void cam_meta_fini(void)
{
    OSMetaClass_dtor(&uc_meta);
    OSMetaClass_dtor(&svc_meta);
}
