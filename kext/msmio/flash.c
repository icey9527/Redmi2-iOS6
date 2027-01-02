/*
 * WT88047 camera flash / torch: OCP8110 on GPIO31 (EN) + GPIO32 (FLASH),
 * pure GPIO, no I2C (flashcore.h has the truth table and the pulse cap).
 *
 * Entry points: CAM_FLASH on the camera service (camsvc.c, from
 * user/h2isp when Celestial sets a Torch/Flash property), and the
 * boot-arg self-test msmflash=1 (torch for 10 s after boot) /
 * msmflash=2 (one 200 ms pulse), for first light on the bench before
 * any UI path is trusted. A watchdog thread enforces the pulse cap in
 * the kernel: userland dying mid-pulse cannot leave the LED lit.
 *
 * Surnia's flash wiring is different and unverified here, so off
 * WT88047 this is a stub that only logs.
 */
#include "kern.h"
#include "soc.h"
#include "msmio.h"
#include "flashcore.h"

#define LOG(fmt, ...) IOLog("msmflash: " fmt "\n", ##__VA_ARGS__)

#ifdef WT88047
static volatile uint32_t *gpio_en;      /* TLMM GPIO31: cfg, then in/out */
static volatile uint32_t *gpio_flash;   /* TLMM GPIO32 */
static struct flash_state state;
static void *lock;
static int ready;

/* mach_absolute_time is 19.2 MHz on this port (h2isp divides by 19200). */
static uint32_t now_ms(void) { return (uint32_t)(mach_absolute_time() / 19200u); }

static void apply_locked(void)
{
    int en, fl;
    int prev_en = (gpio_en[1] & 2u) != 0;
    flash_levels(state.mode, &en, &fl);
    /* FLASH first when turning off, EN first when turning on: never
     * present EN=0 with FLASH=1, and let the charge pump soft-start
     * in torch mode before a pulse raises FLASH. */
    if (!fl)
        gpio_flash[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    gpio_en[1] = en ? 2u : 0;           /* IN_OUT bit1 = output level */
    __asm__ volatile("dsb sy" ::: "memory");
    if (fl) {
        if (!prev_en)
            IODelay(2500);              /* OCP8110 charge-pump soft-start before FLASH */
        gpio_flash[1] = 2u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void watchdog(void *arg, int wait_result)
{
    (void)arg;
    (void)wait_result;
    int test = 0;
    PE_parse_boot_argn("msmflash", &test, sizeof test);
    if (test == 1) {
        IOSleep(3000);
        LOG("boot-arg test: torch on for 10 s");
        flash_set(FLASH_TORCH, 0);
        IOSleep(10000);
        flash_set(FLASH_OFF, 0);
        LOG("boot-arg test: torch off");
    } else if (test == 2) {
        IOSleep(3000);
        LOG("boot-arg test: one 200 ms flash pulse");
        flash_set(FLASH_PULSE, 200);
    }
    for (;;) {
        IOSleep(5);
        lck_mtx_lock(lock);
        if (flash_tick(&state, now_ms())) {
            apply_locked();
            IODelay(10);
            LOG("pulse expired, mode %d (en=%08x/%08x fl=%08x/%08x)", (int)state.mode,
                (unsigned)gpio_en[0], (unsigned)gpio_en[1],
                (unsigned)gpio_flash[0], (unsigned)gpio_flash[1]);
        }
        lck_mtx_unlock(lock);
    }
}

int flash_set(int mode, uint32_t ms)
{
    if (!ready)
        return -1;
    lck_mtx_lock(lock);
    uint32_t used = 0;
    if (mode == FLASH_PULSE)
        used = flash_pulse(&state, now_ms(), ms);
    else if (mode == FLASH_TORCH)
        flash_set_torch(&state, 1);
    else if (mode == FLASH_OFF)
        flash_off(&state);
    else {
        lck_mtx_unlock(lock);
        return -2;
    }
    apply_locked();
    LOG("mode %d%s%u ms (en=%08x/%08x fl=%08x/%08x)", (int)state.mode,
        mode == FLASH_PULSE ? " pulse " : " ", used,
        (unsigned)gpio_en[0], (unsigned)gpio_en[1],
        (unsigned)gpio_flash[0], (unsigned)gpio_flash[1]);
    lck_mtx_unlock(lock);
    return (int)state.mode;
}

void flash_start(void)
{
    if (ready)
        return;
    gpio_en = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(31u), 0x1000u);
    gpio_flash = (volatile uint32_t *)ml_io_map(TLMM_GPIO_CFG(32u), 0x1000u);
    lock = IOLockAlloc();
    if (!gpio_en || !gpio_flash || !lock) {
        LOG("map/lock failed, flash unavailable");
        return;
    }
    /* Outputs low before OE, drive-strength 2 mA (bits 8:6 = 0), pull-down (bits 1:0 = 1),
     * function 0: exact stock DTB ocp8110_pins/en_default state. */
    gpio_flash[1] = 0;
    gpio_en[1] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    gpio_en[0] = (1u << 9) | 1u;
    gpio_flash[0] = (1u << 9) | 1u;
    __asm__ volatile("dsb sy" ::: "memory");
    flash_off(&state);
    ready = 1;
    void *th;
    if (kernel_thread_start(watchdog, 0, &th) == 0)
        thread_deallocate(th);
    LOG("OCP8110 ready: GPIO31 EN, GPIO32 FLASH, both low; msmflash=1 torch test, =2 pulse test");
}
#else
int flash_set(int mode, uint32_t ms)
{
    (void)ms;
    LOG("mode %d requested, no flash driver on this board", mode);
    return -1;
}
void flash_start(void) {}
#endif
