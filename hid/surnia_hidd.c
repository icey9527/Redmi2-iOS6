/*
 * surnia_hidd: surnia's touchscreen and buttons, as iOS input events.
 *
 * The kernel's MSMTouch (kext/msmfb/ts.c) reads the Synaptics controller and
 * the buttons; its user client (tsuc.c) hands the latest state to this
 * daemon (struct mts_report, tsuser.h). iOS takes input from the HID event
 * system in backboardd, so each change becomes an IOHIDEvent dispatched to
 * it through an event system client, the design m0xnu uses on iOS 9
 * (touchd.c), here with iOS 6.1.3's API:
 *
 *   IOHIDEventSystemClientCreate(allocator)  (10B329: one argument)
 *   IOHIDEventSystemClientDispatchEvent(client, event)
 *
 * Touches: one "hand" digitizer event carrying a finger event per contact
 * that is down, or that just lifted, with x and y normalized to the 640x960
 * frame iOS draws. The panel shows columns crop-x .. crop-x + panel-width of
 * that frame (AppleCLCD's properties), so sensor x maps into that window.
 * backboardd (10B329) reads index, identity, event mask, range, touch,
 * pressure and major radius of these events (digitizer fields 5-10, 0x14).
 *
 * Buttons, as consumer-page keys (what backboardd takes from the iPhone's
 * own buttons): Power -> Power (0x30), Volume Up -> Volume Increment
 * (0xe9), Volume Down -> Volume Decrement (0xea), capacitive Home -> Menu,
 * i.e. Home (0x40). Capacitive Menu double-presses Home (app switcher);
 * capacitive Back short-press is intentionally a no-op (iOS 6 has no
 * global back key and a blind top-left tap opens Home-screen apps),
 * long-press takes a screenshot via the native Power+Home chord.
 *
 * Polls the user client every 8 ms (TODO(tsuc): a blocking read). Logs to
 * the console and to LOG_PATH on the root file system (the SD card).
 *
 * The listener (a second thread, a second event system client) shows what
 * becomes of those events. In IOKit 10B329 (_IOHIDEventSystemDispatchEvent,
 * 0x31d5cb74 in the shared cache) an event goes to the event filters, then to
 * the system's own callback (backboardd's handler: for an event without a
 * sender service it is always called), and only when that returns 0 to the
 * clients with an event callback, through their event queues. So events the
 * listener sees are ones backboardd's handler declined; events it does not
 * see were taken by backboardd. The callback is called as
 * (target, refcon, client event queue, event), and the client releases the
 * event after it returns (0x31d5dc1e).
 *
 * The events are sent through a second client that the listener thread
 * makes once the listener's own client has connected, scheduled on that
 * thread's run loop. Run 75: a client made while backboardd's event system
 * was still starting (its open waited 32 s) connected, but none of its
 * events arrived anywhere, while the listener's client, made a second
 * later, had its control key delivered in 14 ms. A scheduled client also
 * hears the system's "available" notification, so it can reconnect if
 * backboardd restarts.
 *
 * Built like surnia_keybag: the Mac's clang and ld against text stubs (the
 * .tbd files beside this one), for iOS 6 armv7.
 */
#include <stddef.h>
#include <stdint.h>

#include "../kext/msmfb/tsuser.h"
#include "hidcore.h"

typedef uint32_t mach_port_t;
typedef int kern_return_t;
typedef const void *CFTypeRef;
typedef const void *CFAllocatorRef;
typedef const void *CFStringRef;
typedef void *CFMutableDictionaryRef;
typedef const void *CFNumberRef;
typedef unsigned long CFTypeID;
typedef void *IOHIDEventRef;
typedef void *IOHIDEventSystemClientRef;
typedef float IOHIDFloat; /* 32-bit: float */
typedef unsigned char Boolean;
typedef uint64_t AbsoluteTime;
typedef void *CFRunLoopRef;
typedef void (*IOHIDEventSystemClientEventCallback)(void *target, void *refcon, void *queue, IOHIDEventRef e);
typedef void *pthread_t;

extern mach_port_t kIOMasterPortDefault;
extern mach_port_t mach_task_self_;
extern CFAllocatorRef kCFAllocatorDefault;
extern CFStringRef kCFRunLoopDefaultMode;

CFMutableDictionaryRef IOServiceMatching(const char *name);
mach_port_t IOServiceGetMatchingService(mach_port_t master, CFMutableDictionaryRef matching);
kern_return_t IOServiceOpen(mach_port_t service, mach_port_t task, uint32_t type, mach_port_t *conn);
kern_return_t IOObjectRelease(mach_port_t o);
kern_return_t IOConnectCallStructMethod(mach_port_t conn, uint32_t selector, const void *in, size_t in_size,
                                        void *out, size_t *out_size);
CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t entry, CFStringRef key, CFAllocatorRef a, uint32_t options);
CFStringRef __CFStringMakeConstantString(const char *s);
#define CFSTR(s) __CFStringMakeConstantString(s)
Boolean CFNumberGetValue(CFNumberRef n, long type, void *out);
CFTypeID CFGetTypeID(CFTypeRef o);
CFTypeID CFNumberGetTypeID(void);
void CFRelease(CFTypeRef o);
#define kCFNumberSInt32Type 3

kern_return_t IOPMAssertionCreateWithName(CFStringRef type, uint32_t level, CFStringRef name, uint32_t *id);
#define kIOPMAssertionLevelOn 255u

IOHIDEventSystemClientRef IOHIDEventSystemClientCreate(CFAllocatorRef a);
void IOHIDEventSystemClientDispatchEvent(IOHIDEventSystemClientRef c, IOHIDEventRef e);
void IOHIDEventSystemClientScheduleWithRunLoop(IOHIDEventSystemClientRef c, CFRunLoopRef rl, CFStringRef mode);
void IOHIDEventSystemClientRegisterEventCallback(IOHIDEventSystemClientRef c, IOHIDEventSystemClientEventCallback cb,
                                                 void *target, void *refcon);
uint32_t IOHIDEventGetType(IOHIDEventRef e);
long IOHIDEventGetIntegerValue(IOHIDEventRef e, uint32_t field);
AbsoluteTime IOHIDEventGetTimeStamp(IOHIDEventRef e);
CFRunLoopRef CFRunLoopGetCurrent(void);
void CFRunLoopRun(void);
int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg);
IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef a, AbsoluteTime t, uint32_t transducer, uint32_t index,
                                             uint32_t identity, uint32_t event_mask, uint32_t button_mask,
                                             IOHIDFloat x, IOHIDFloat y, IOHIDFloat z, IOHIDFloat tip_pressure,
                                             IOHIDFloat barrel_pressure, Boolean range, Boolean touch,
                                             uint32_t options);
IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef a, AbsoluteTime t, uint32_t index,
                                                   uint32_t identity, uint32_t event_mask, IOHIDFloat x,
                                                   IOHIDFloat y, IOHIDFloat z, IOHIDFloat tip_pressure,
                                                   IOHIDFloat twist, Boolean range, Boolean touch,
                                                   uint32_t options);
IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef a, AbsoluteTime t, uint32_t page, uint32_t usage,
                                            Boolean down, uint32_t flags);
void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child);
void IOHIDEventSetFloatValue(IOHIDEventRef e, uint32_t field, IOHIDFloat v);

uint64_t mach_absolute_time(void);
struct mach_timebase_info { uint32_t numer, denom; };
kern_return_t mach_timebase_info(struct mach_timebase_info *info);
mach_port_t mach_thread_self(void);
kern_return_t thread_policy_set(mach_port_t thread, uint32_t flavor, const int32_t *policy, uint32_t count);
#define THREAD_TIME_CONSTRAINT_POLICY 2u
int usleep(uint32_t us);
int open(const char *path, int flags, ...);
long write(int fd, const void *buf, size_t n);
int fsync(int fd);
int snprintf(char *buf, size_t n, const char *fmt, ...);

#define O_WRONLY 0x1
#define O_APPEND 0x8
#define O_CREAT 0x200
#define LOG_PATH "/private/var/surnia-hidd.txt"

/* IOHIDEventTypes.h (iOS 6): event types; a field is type << 16 | index */
#define EVENT_KEYBOARD 3u
#define EVENT_DIGITIZER 11u
#define FIELD_KEYBOARD_USAGE_PAGE 0x00030000u
#define FIELD_KEYBOARD_USAGE 0x00030001u
#define FIELD_KEYBOARD_DOWN 0x00030002u
#define FIELD_DIGITIZER_TYPE 0x000b0004u
#define FIELD_DIGITIZER_EVENT_MASK 0x000b0007u
#define FIELD_DIGITIZER_TOUCH 0x000b0009u
#define TRANSDUCER_HAND 3u
#define FIELD_DIGITIZER_MAJOR_RADIUS 0x000b0014u
#define PAGE_CONSUMER 0x0cu
#define PAGE_VENDOR_TEST 0xff00u /* the listener's control key */
#define USAGE_VENDOR_TEST 0x01u

/* ---- log ---- */

static int log_fd = -1;
static unsigned logged;
static struct mach_timebase_info tb;

/* Milliseconds since boot (mach_absolute_time counts from boot). */
static unsigned uptime_ms(void)
{
    if (!tb.denom && (mach_timebase_info(&tb) || !tb.denom)) {
        tb.numer = 1;
        tb.denom = 1;
    }
    return (unsigned)(mach_absolute_time() * tb.numer / tb.denom / 1000000u);
}

#define RING 32768u                     /* a power of two: the counters wrap */
static char ring[RING];
static volatile uint32_t ring_reserved, ring_ready;

/* One line, prefixed with the time since boot, to the console and LOG_PATH
 * (by log_writer, within half a second). */
static void say(const char *s)
{
    char line[224];
    unsigned ms = uptime_ms();
    int n = snprintf(line, sizeof(line), "%u.%03u %s", ms / 1000u, ms % 1000u, s);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = sizeof(line) - 1;
    /* Into memory only: the writer thread puts it on the card. Writing (and
     * syncing) here held each touch back until the card was done, up to
     * about a second while an app was loading (run of 2026-12-22: six taps
     * went out in one burst). */
    uint32_t at = __sync_fetch_and_add(&ring_reserved, (uint32_t)n);
    for (int i = 0; i < n; i++)
        ring[(at + (uint32_t)i) % RING] = line[i];
    __sync_fetch_and_add(&ring_ready, (uint32_t)n);
}

/* An ordinary-priority thread: what say() left, to the console and LOG_PATH. */
static void *log_writer(void *arg)
{
    static char out[RING];
    uint32_t done = 0;
    (void)arg;
    for (;;) {
        usleep(500000);
        uint32_t end = __sync_fetch_and_add(&ring_ready, 0);
        if (end == done || end != __sync_fetch_and_add(&ring_reserved, 0))
            continue;                       /* nothing new, or a line half copied */
        if (end - done > RING)
            done = end - RING;              /* overrun: the oldest is gone */
        uint32_t n = end - done;
        for (uint32_t i = 0; i < n; i++)
            out[i] = ring[(done + i) % RING];
        done = end;
        write(2, out, n);
        if (log_fd >= 0) {
            write(log_fd, out, n);
            fsync(log_fd);
        }
    }
    return 0;
}

#define SAY(...)                                     \
    do {                                             \
        char line_[192];                             \
        snprintf(line_, sizeof(line_), __VA_ARGS__); \
        say(line_);                                  \
    } while (0)

/* Dispatch one event to backboardd, timing the call: the send blocks when
 * backboardd is not taking events off its port (its queue holds only a
 * few messages), which the log should show. */
static unsigned dispatched, slow, skipped, dispatch_ms;

static void dispatch(IOHIDEventSystemClientRef sys, IOHIDEventRef e, const char *what)
{
    unsigned t0 = uptime_ms();
    IOHIDEventSystemClientDispatchEvent(sys, e);
    unsigned dt = uptime_ms() - t0;
    dispatched++;
    dispatch_ms += dt;
    if (dispatched == 1)
        SAY("surnia_hidd: first event (%s) dispatched in %u ms\n", what, dt);
    if (dt >= 50 && slow < 40) {
        SAY("surnia_hidd: %s took %u ms to dispatch (backboardd not taking events)\n", what, dt);
        slow++;
    }
}

/* ---- geometry ---- */

/* WT88047 (Redmi 2, 720x1280) scales the whole 640-wide frame onto the
 * panel: columns 0-639. The old fallback {640, 540, 48} was surnia's crop
 * (540 columns from column 48); kept for the whole run when AppleCLCD was
 * not up yet at the one startup read, it compressed and shifted every
 * touch x, so taps near an input box's edge landed outside it. The
 * fallback is now the WT88047 geometry, and a failed read is retried
 * (retry_geometry) until AppleCLCD publishes all three properties, so a
 * late display kext self-heals instead of locking in a guess. */
static struct hid_geom geom = { 640, 640, 0 };
static int geom_ready;
static unsigned geom_tries, geom_next_try_ms;

/* One AppleCLCD property as a non-negative number; 0 if absent or not a
 * number (crop-x is legitimately 0, so absence must not read as 0). */
static int clcd_prop(mach_port_t clcd, const char *key, uint32_t *out)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(clcd, CFSTR(key), kCFAllocatorDefault, 0);
    int32_t n = 0;
    int ok = v && CFGetTypeID(v) == CFNumberGetTypeID() &&
             CFNumberGetValue(v, kCFNumberSInt32Type, &n) && n >= 0;
    if (v)
        CFRelease(v);
    if (ok)
        *out = (uint32_t)n;
    return ok;
}

static int read_geometry(void)
{
    uint32_t disp_w = 0, panel_w = 0, crop_x = 0;
    mach_port_t clcd = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("AppleCLCD"));
    int ok = clcd && clcd_prop(clcd, "display-width", &disp_w) && clcd_prop(clcd, "panel-width", &panel_w) &&
             clcd_prop(clcd, "crop-x", &crop_x) && disp_w > 0 && panel_w > 0 && panel_w <= disp_w &&
             crop_x <= disp_w - panel_w;
    if (clcd)
        IOObjectRelease(clcd);
    if (!ok) {
        geom_tries++;
        if (geom_tries == 1 || geom_tries % 30 == 0)
            SAY("surnia_hidd: AppleCLCD geometry not ready (%s, try %u); assuming %u of %u columns shown from "
                "column %u, retrying\n",
                clcd ? "properties missing or implausible" : "no AppleCLCD", geom_tries, geom.panel_w, geom.disp_w,
                geom.crop_x);
        return 0;
    }
    geom.disp_w = disp_w;
    geom.panel_w = panel_w;
    geom.crop_x = crop_x;
    geom_ready = 1;
    SAY("surnia_hidd: frame %u wide, panel shows columns %u-%u\n", geom.disp_w, geom.crop_x,
        geom.crop_x + geom.panel_w - 1);
    return 1;
}

/* At most one attempt a second, from the main loop before dispatching a
 * report, so the first touch after AppleCLCD comes up already uses the
 * published geometry. Never blocks startup or input: until then the
 * WT88047 fallback above applies. */
static void retry_geometry(void)
{
    unsigned now;
    if (geom_ready)
        return;
    now = uptime_ms();
    if (geom_next_try_ms && now < geom_next_try_ms)
        return;
    geom_next_try_ms = now + 1000u;
    read_geometry();
}

/* ---- touches ---- */

static struct hid_state touch_state;

static void send_touches(IOHIDEventSystemClientRef sys, const struct mts_report *r)
{
    struct hid_finger f[HID_SLOTS];
    uint32_t hand_mask;
    int touching;
    unsigned n = hid_touches(&touch_state, &geom, r, f, &hand_mask, &touching);
    if (!n)
        return;
    AbsoluteTime now = mach_absolute_time();
    IOHIDEventRef hand = IOHIDEventCreateDigitizerEvent(kCFAllocatorDefault, now, TRANSDUCER_HAND, 0, 0, hand_mask,
                                                        0, 0, 0, 0, 0, 0, touching, touching, 0);
    if (!hand)
        return;
    for (unsigned i = 0; i < n; i++) {
        /* The finger's index starts at 1: SpringBoard's touch table takes 0
         * for "no finger", so with index 0 it saw each move as a new touch
         * and no distance, and never told apps that no system gesture was
         * coming (10 points of movement do): scroll views stood still until
         * the finger lifted. */
        IOHIDEventRef e = IOHIDEventCreateDigitizerFingerEvent(kCFAllocatorDefault, now, f[i].slot + 1u, f[i].slot + 2u,
                                                               f[i].mask, f[i].x, f[i].y, 0, f[i].pressure, 0,
                                                               f[i].touching, f[i].touching, 0);
        if (e) {
            if (f[i].touching)
                IOHIDEventSetFloatValue(e, FIELD_DIGITIZER_MAJOR_RADIUS, f[i].radius);
            IOHIDEventAppendEvent(hand, e);
            CFRelease(e);
        }
    }
    dispatch(sys, hand, "touch");
    CFRelease(hand);
    for (unsigned i = 0; i < n; i++) {
        if ((f[i].started || !f[i].touching) && logged < 200) {
            SAY("surnia_hidd: %s %u at %d,%d of 1000 (%u moves)\n", f[i].started ? "down" : "up", f[i].slot,
                (int)(f[i].x * 1000.0f), (int)(f[i].y * 1000.0f), f[i].moves);
            logged++;
        }
    }
}

/* ---- buttons ---- */

static const struct {
    uint8_t bit;
    uint16_t usage;
    const char *name;
} keys[] = {
    { MTS_BTN_POWER, 0x30, "power" },
    { MTS_BTN_VOLUP, 0xe9, "volume up" },
    { MTS_BTN_VOLDN, 0xea, "volume down" },
    { MTS_BTN_HOME,  0x40, "home" },
};

static void send_key(IOHIDEventSystemClientRef sys, uint16_t usage, Boolean down, const char *name)
{
    IOHIDEventRef e =
        IOHIDEventCreateKeyboardEvent(kCFAllocatorDefault, mach_absolute_time(), PAGE_CONSUMER, usage, down, 0);
    if (e) {
        dispatch(sys, e, name);
        CFRelease(e);
    }
}

/* Capacitive Menu/Back actions run on their own thread: a double-Home or
 * a 240 ms edge swipe must not stall the main loop, which is the only
 * reader of touch reports. One action at a time; a press during an
 * action is logged and dropped, not queued. */
#define ACTION_MENU 1     /* double Home (0x40): app switcher */
#define ACTION_BACK 2     /* left-edge right swipe */
#define ACTION_SNAPSHOT 3 /* consumer Snapshot (0x65) */
static IOHIDEventSystemClientRef action_sys;
static volatile int action_kind; /* 0 idle, else ACTION_* */

static void send_nav_back_tap(IOHIDEventSystemClientRef sys)
{
    /* iOS 6 has no system-wide left-edge pop gesture (added in iOS 7).
     * Tap the standard top-left UINavigationBar back button area instead. */
    const float x = 0.12f, y = 0.074f;
    SAY("surnia_hidd: back tap 120,74\n");
    AbsoluteTime now = mach_absolute_time();
    uint32_t mask = HID_RANGE | HID_TOUCH | HID_IDENTITY | HID_POSITION;
    IOHIDEventRef hand = IOHIDEventCreateDigitizerEvent(kCFAllocatorDefault, now, TRANSDUCER_HAND, 0, 0, mask,
                                                        0, 0, 0, 0, 0, 0, 1, 1, 0);
    if (!hand)
        return;
    IOHIDEventRef e = IOHIDEventCreateDigitizerFingerEvent(kCFAllocatorDefault, now, 32, 33, mask, x, y, 0,
                                                           0.5f, 0, 1, 1, 0);
    if (e) {
        IOHIDEventSetFloatValue(e, FIELD_DIGITIZER_MAJOR_RADIUS, 0.05f);
        IOHIDEventAppendEvent(hand, e);
        CFRelease(e);
    }
    dispatch(sys, hand, "back tap");
    CFRelease(hand);
    usleep(80000);
    now = mach_absolute_time();
    mask = HID_RANGE | HID_TOUCH | HID_IDENTITY;
    hand = IOHIDEventCreateDigitizerEvent(kCFAllocatorDefault, now, TRANSDUCER_HAND, 0, 0, mask, 0, 0,
                                          0, 0, 0, 0, 0, 0, 0);
    if (!hand)
        return;
    e = IOHIDEventCreateDigitizerFingerEvent(kCFAllocatorDefault, now, 32, 33, mask, x, y, 0,
                                             0, 0, 0, 0, 0);
    if (e) {
        IOHIDEventAppendEvent(hand, e);
        CFRelease(e);
    }
    dispatch(sys, hand, "back tap up");
    CFRelease(hand);
}

static unsigned last_action_ms;

static void start_action(IOHIDEventSystemClientRef sys, int kind, const char *name)
{
    /* Run synchronously on the main thread: avoids concurrent
     * IOHIDEventSystemClientDispatchEvent races with backboardd and
     * eliminates detached thread stack leaks. */
    unsigned now_ms = uptime_ms();
    if (last_action_ms && now_ms - last_action_ms < 300u) {
        SAY("surnia_hidd: %s dropped (cooldown %u ms)\n", name, now_ms - last_action_ms);
        return;
    }
    if (kind == ACTION_MENU) {
        for (int i = 0; i < 2; i++) {
            send_key(sys, 0x40, 1, "menu (home)");
            usleep(60000);
            send_key(sys, 0x40, 0, "menu (home)");
            if (i == 0)
                usleep(120000);
        }
    } else if (kind == ACTION_BACK) {
        send_nav_back_tap(sys);
    } else if (kind == ACTION_SNAPSHOT) {
        /* iOS 6 ignores consumer 0x65; use native Power+Home screenshot chord (<200 ms). */
        send_key(sys, 0x30, 1, "snapshot (power)");
        usleep(40000);
        send_key(sys, 0x40, 1, "snapshot (home)");
        usleep(80000);
        send_key(sys, 0x40, 0, "snapshot (home)");
        usleep(40000);
        send_key(sys, 0x30, 0, "snapshot (power)");
    }
    last_action_ms = uptime_ms();
    (void)action_sys;
    (void)action_kind;
}

static unsigned back_down_ms;

static void send_buttons(IOHIDEventSystemClientRef sys, uint8_t before, uint8_t now_b, unsigned fingers)
{
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!((before ^ now_b) & keys[i].bit))
            continue;
        Boolean down = (now_b & keys[i].bit) != 0;
        send_key(sys, keys[i].usage, down, keys[i].name);
        SAY("surnia_hidd: %s %s\n", keys[i].name, down ? "down" : "up");
    }
    /* Menu: act on the press, so holding it does not repeat. */
    if (!(before & MTS_BTN_MENU) && (now_b & MTS_BTN_MENU)) {
        SAY("surnia_hidd: menu down\n");
        start_action(sys, ACTION_MENU, "menu");
    }
    /* Back: short press is intentionally a no-op (iOS 6 has no global back key
     * and a blind top-left tap opens Home screen apps). Long press (>= 500 ms)
     * takes a screenshot via native Power+Home. */
    if (!(before & MTS_BTN_BACK) && (now_b & MTS_BTN_BACK)) {
        back_down_ms = uptime_ms();
        SAY("surnia_hidd: back down\n");
    }
    if ((before & MTS_BTN_BACK) && !(now_b & MTS_BTN_BACK)) {
        unsigned held = uptime_ms() - back_down_ms;
        SAY("surnia_hidd: back up after %u ms\n", held);
        if (held >= 500u)
            start_action(sys, ACTION_SNAPSHOT, "snapshot");
    }
    (void)fingers;
}

/* ---- scheduling ---- */

/* backboardd draws the screen on the CPU (there is no GPU driver), in a
 * priority-54 thread, and only one core runs: while the Lock Screen is
 * shown that thread takes all of it, and an ordinary-priority daemon does
 * not run at all (run 71: 71 kernel reports read late, none sent while the
 * screen was on). A time-constraint (real-time) thread, as iOS gives its
 * own HID and audio threads, preempts it: every 8 ms this one wants at
 * most 1 ms, so it costs drawing little. */
static void go_realtime(const char *who)
{
    if (!tb.denom)
        (void)uptime_ms(); /* reads the timebase */
    uint64_t ms = 1000000ull * tb.denom / tb.numer; /* mach time units per ms */
    int32_t policy[4] = {
        (int32_t)(8 * ms), /* period */
        (int32_t)(1 * ms), /* computation */
        (int32_t)(4 * ms), /* constraint */
        1,                 /* preemptible */
    };
    kern_return_t kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, policy, 4);
    SAY("surnia_hidd: %s: real-time scheduling %s (%d), %u time units per ms\n", who, kr ? "refused" : "on", kr,
        (unsigned)ms);
}

/* ---- listener ---- */

static IOHIDEventSystemClientRef open_events(void);

static volatile unsigned seen_total, seen_digitizer, seen_keyboard, seen_other;
static unsigned seen_logged;

static void listen_event(void *target, void *refcon, void *queue, IOHIDEventRef e)
{
    (void)target;
    (void)refcon;
    (void)queue;
    uint32_t type = IOHIDEventGetType(e);
    seen_total++;
    if (type == EVENT_DIGITIZER)
        seen_digitizer++;
    else if (type == EVENT_KEYBOARD)
        seen_keyboard++;
    else
        seen_other++;
    if (seen_logged >= 40)
        return;
    seen_logged++;
    AbsoluteTime now = mach_absolute_time(), t = IOHIDEventGetTimeStamp(e);
    unsigned late = now > t ? (unsigned)((now - t) * tb.numer / tb.denom / 1000000u) : 0;
    if (type == EVENT_DIGITIZER)
        SAY("surnia_hidd: listener got a digitizer event (transducer %ld, mask %lx, touch %ld), %u ms after it was "
            "made: backboardd passed it on\n",
            IOHIDEventGetIntegerValue(e, FIELD_DIGITIZER_TYPE), IOHIDEventGetIntegerValue(e, FIELD_DIGITIZER_EVENT_MASK),
            IOHIDEventGetIntegerValue(e, FIELD_DIGITIZER_TOUCH), late);
    else if (type == EVENT_KEYBOARD)
        SAY("surnia_hidd: listener got key %lx/%lx %s, %u ms after it was made: backboardd passed it on\n",
            IOHIDEventGetIntegerValue(e, FIELD_KEYBOARD_USAGE_PAGE), IOHIDEventGetIntegerValue(e, FIELD_KEYBOARD_USAGE),
            IOHIDEventGetIntegerValue(e, FIELD_KEYBOARD_DOWN) ? "down" : "up", late);
    else
        SAY("surnia_hidd: listener got an event of type %u, %u ms after it was made\n", (unsigned)type, late);
}

static IOHIDEventSystemClientRef volatile sender;

static void *listener(void *arg)
{
    (void)arg;
    go_realtime("listener");
    IOHIDEventSystemClientRef c = open_events();
    IOHIDEventSystemClientRef d = open_events();
    IOHIDEventSystemClientScheduleWithRunLoop(c, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDEventSystemClientScheduleWithRunLoop(d, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    sender = d;
    IOHIDEventSystemClientRegisterEventCallback(c, listen_event, 0, 0);
    say("surnia_hidd: listener ready: it sees only the events backboardd's handler does not take\n");
    /* Control: a key on a vendor page (nothing in iOS uses it) sent by the
     * listener's own client takes the same path, so it should come back
     * here as "key ff00/1". If it does not, the listener's queue does not
     * work and its count of touches says nothing. */
    for (int down = 1; down >= 0; down--) {
        IOHIDEventRef e = IOHIDEventCreateKeyboardEvent(kCFAllocatorDefault, mach_absolute_time(), PAGE_VENDOR_TEST,
                                                        USAGE_VENDOR_TEST, (Boolean)down, 0);
        if (e) {
            IOHIDEventSystemClientDispatchEvent(c, e);
            CFRelease(e);
        }
    }
    say("surnia_hidd: listener sent its control key (ff00/1 down, up)\n");
    say("surnia_hidd: events now go out through a client made after the event system was up\n");
    CFRunLoopRun();
    say("surnia_hidd: listener's run loop returned\n");
    return 0;
}

/* Every 10 s while events are being sent: how many went out and how many
 * came back through the listener (at most 60 lines). */
static void report_counts(void)
{
    static unsigned next_ms, last_dispatched, lines;
    unsigned now = uptime_ms();
    if (now < next_ms || dispatched == last_dispatched || lines >= 60)
        return;
    next_ms = now + 10000u;
    last_dispatched = dispatched;
    lines++;
    SAY("surnia_hidd: sent %u events (%u ms dispatching), %u stale moves skipped; listener saw %u (digitizer %u, "
        "keyboard %u, other %u)\n", dispatched, dispatch_ms, skipped, seen_total, seen_digitizer, seen_keyboard,
        seen_other);
}

/* ---- main ---- */

static mach_port_t open_touch(void)
{
    for (unsigned tries = 0;; tries++) {
        mach_port_t svc = IOServiceGetMatchingService(kIOMasterPortDefault, IOServiceMatching("MSMTouch"));
        mach_port_t conn = 0;
        kern_return_t kr = svc ? IOServiceOpen(svc, mach_task_self_, 0, &conn) : -1;
        if (svc)
            IOObjectRelease(svc);
        if (!kr)
            return conn;
        if (tries == 0 || tries == 30)
            SAY("surnia_hidd: MSMTouch %s (%x); retrying every second\n", svc ? "will not open" : "not found",
                (unsigned)kr);
        usleep(1000000);
    }
}

static IOHIDEventSystemClientRef open_events(void)
{
    for (unsigned tries = 0;; tries++) {
        IOHIDEventSystemClientRef c = IOHIDEventSystemClientCreate(kCFAllocatorDefault);
        if (c)
            return c;
        if (tries == 0 || tries == 30)
            SAY("surnia_hidd: no HID event system yet (backboardd); retrying every second\n");
        usleep(1000000);
    }
}

/*
 * Keeps iOS from system sleep. On battery, iOS sleeps the machine soon after
 * the display goes off; the port has no wake-up path (run of 2026-12-22: lock
 * screen, auto-lock after 9 s, and 13 s later the kernel stopped for good,
 * with buttons dead). The display still turns off. powerd takes the request
 * only once it runs, hence the retries, on a thread of their own.
 */
static void *stay_awake(void *arg)
{
    (void)arg;
    for (unsigned n = 1;; n++) {
        uint32_t id = 0;
        kern_return_t kr = IOPMAssertionCreateWithName(CFSTR("NoIdleSleepAssertion"), kIOPMAssertionLevelOn,
                                                       CFSTR("org.surnia.hidd"), &id);
        if (!kr) {
            SAY("surnia_hidd: system sleep is held off (assertion %x, try %u)\n", (unsigned)id, n);
            return 0;           /* held until this process exits */
        }
        if (n <= 3 || n % 30 == 0)
            SAY("surnia_hidd: powerd did not take the no-sleep request (%x, try %u)\n", (unsigned)kr, n);
        usleep(1000000);
    }
}

int main(void)
{
    log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
    pthread_t wt;
    pthread_create(&wt, 0, log_writer, 0);  /* before go_realtime: it stays ordinary */
    say("surnia_hidd: start\n");
    pthread_t at;
    pthread_create(&at, 0, stay_awake, 0);  /* also before: an ordinary thread */
    go_realtime("main");
    mach_port_t conn = open_touch();
    retry_geometry(); /* once now; the loop below keeps retrying if AppleCLCD is late */
    pthread_t lt;
    if (pthread_create(&lt, 0, listener, 0)) {
        say("surnia_hidd: no listener thread; stopping\n");
        usleep(1000000); /* the log thread writes the reason */
        return 1; /* launchd restarts it (KeepAlive) */
    }
    while (!sender)
        usleep(10000);
    IOHIDEventSystemClientRef sys = sender;
    say("surnia_hidd: dispatching touches and buttons\n");

    struct mts_report r, last;
    last.seq = 0;
    last.buttons = 0;
    int have = 0, ready = 0;
    unsigned missed = 0;
    for (;;) {
        size_t size = sizeof(r);
        kern_return_t kr = IOConnectCallStructMethod(conn, MTS_SEL_READ, 0, 0, &r, &size);
        if (kr || size < sizeof(r) || r.version != MTS_REPORT_VERSION) {
            SAY("surnia_hidd: read failed (%x, %u bytes, version %u); stopping\n", (unsigned)kr, (unsigned)size,
                r.version);
            usleep(1000000); /* the log thread writes the reason */
            return 1; /* launchd restarts it (KeepAlive) */
        }
        if (have && r.seq - last.seq > 1u && missed < 20) {
            SAY("surnia_hidd: %u kernel reports went by unread\n", (unsigned)(r.seq - last.seq - 1u));
            missed++;
        }
        if (r.ready && !ready) {
            SAY("surnia_hidd: touchscreen %ux%u\n", r.max_x, r.max_y);
            ready = 1;
        }
        /* Behind (more reports queued): a report that only moves the same
         * fingers is skipped for the newer one; downs, ups and buttons
         * always go out. backboardd and the app get fewer, fresher moves. */
        if (have && r.pending && r.n == last.n && r.buttons == last.buttons) {
            int same = 1;
            for (unsigned i = 0; i < r.n && i < MTS_MAX_CONTACTS; i++)
                same &= r.c[i].slot == last.c[i].slot;
            if (same) {
                skipped++;
                last.seq = r.seq;
                continue;
            }
        }
        if (!have || r.seq != last.seq) {
            retry_geometry(); /* self-heal a late AppleCLCD before mapping this report */
            if (have)
                send_buttons(sys, last.buttons, r.buttons, r.n);
            if (ready && r.max_x && r.max_y)
                send_touches(sys, &r);
            last = r;
            have = 1;
        }
        report_counts();
        /* the read waits in the kernel for the next report (version 2) */
    }
}
