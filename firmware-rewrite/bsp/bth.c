/* D5 first rung. Register order is from the 1.0.4.12 AP, stock study Part 8 §§1–3
 * and Part 9b. The CPU and its subsystem have separate reset bits.
 */
#if BSP_BTH
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#ifndef DSP_HOST
#include <nuttx/crc32.h>
#include <nuttx/kthread.h>
#else
uint32_t crc32part(const uint8_t *src, size_t len, uint32_t crc);
#endif

#include "board.h"
#include "boot.h"
#include "bth.h"
#include "bth_windows.h"
#include "bth_kws.h"
#include "dsp.h"
#include "dsp_port.h"
#include "dsp_windows.h"
#include "input.h"
#include "smf.h"

enum { AON = 0x40080000, AON_SLOW = AON + 0x50, SET_RESET = AON + 0xc8, CLEAR_RESET = AON + 0xcc,
       PSC = 0x40085000, BTH_POWER = PSC + 0x44, CPU = 0x200, DOMAIN = 0x100 };
enum { FACTORY_WORD = 0x283ff000, FACTORY = 0x283fe000, MISC = 0x283bf000,
       STACK = 0x230dffe0, VECTOR = 0x230dff00, ENTRY = BTH_NOR_FIRST + 0x11 };
enum { HOOK_MS = 10000, FLASH_MS = 10, RESET_MS = 10, TABLE_MS = 10010, READY_MS = 1000,
       ENDPOINT_MS = 15000, END_MS = 1500, STOP_MARGIN_S = 8, SLICE = 4096 };
enum { MPU_CTRL = 0xe000ed94, MPU_RNR = 0xe000ed98, MPU_RBAR = 0xe000ed9c, MPU_RLAR = 0xe000eda0 };

static struct status {
    const char *state;
    unsigned step;
    int error, stop_error;
    bool gate, before, after, verified;
    uint32_t factory, image, crc[2], end_crc[2];
} state = {.state = "waiting"};
static bool attempted, dsp_started, operating, cancel;
static bool domain, ipc, released, ics;
static int peer_error;
static uint32_t began;
static uint8_t copy[SLICE];               /* release and stop share a single owner */

void bth_log(const char *format, ...)
{
    char line[192];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    boot_write(line);
}

void bth_peer_error(int error)
{
    unsigned flags = dsp_lock();
    if (!peer_error) peer_error = error;
    bth_link_quiet();
    dsp_unlock(flags);
}

int bth_link_error(void)
{
    unsigned flags = dsp_lock();
    int error = peer_error;
    dsp_unlock(flags);
    return error;
}

void bth_dsp_starting(void)
{
    unsigned flags = dsp_lock();
    dsp_started = true;
    dsp_unlock(flags);
}

static bool ending(void)
{
    unsigned flags = dsp_lock();
    bool end = cancel;
    dsp_unlock(flags);
#if BOOT_TRIAL
    uint32_t ticks = dsp_read(AON_SLOW) - boot_now()->entry_slow;
    end |= boot_trial_left() <= STOP_MARGIN_S || ticks >= (BOOT_TRIAL_SECONDS - STOP_MARGIN_S) * 16384u;
#endif
    return end;
}

static bool cpu_held(void)
{
    /* hal_cmu_reset_get_status reads the reset-set register for AON. */
    return (dsp_read(SET_RESET) & CPU) != 0;
}

static bool controller_access(bool open)
{
    unsigned flags = dsp_lock();
    uint32_t selected = dsp_read(MPU_RNR);
    bool correct = (dsp_read(MPU_CTRL) & 1u) != 0;
    if (correct) {
        correct = false;
        unsigned count = (dsp_read(0xe000ed90) >> 8) & 0xff;
        for (unsigned i = 0; i < count; i++) {
            dsp_write(MPU_RNR, i);
            uint32_t base = dsp_read(MPU_RBAR), limit = dsp_read(MPU_RLAR);
            if ((base & ~31u) != BTH_NOR_CONTROLLER) continue;
            correct = base == (BTH_NOR_CONTROLLER | (open ? 1u : 5u)) &&
                      limit == ((BTH_NOR_CTRL_END - 32) | 5u);  /* DEV index 2, enabled */
            break;
        }
        dsp_write(MPU_RNR, selected);
    }
    dsp_unlock(flags);
    return correct;
}

/* Always part of flash_wake: the image check lists the functions that hold the BTH NOR controller's address,
 * and this helper is not one of its own (it was inlined by choice of the compiler until its loop grew). */
static inline __attribute__((always_inline)) int flash_idle(unsigned *polls, uint32_t *last)
{
    uint32_t start = dsp_read(0x40000288), slow = dsp_read(AON_SLOW);
    do {
        (*polls)++;
        *last = dsp_read(BTH_NOR_CONTROLLER + 0xc);
        if (!(*last & 1u)) return 0;
    } while (dsp_read(0x40000288) - start < FLASH_MS * 6000 &&
             dsp_read(AON_SLOW) - slow < (FLASH_MS * 16384 + 999) / 1000 + 1);
    return -ETIMEDOUT;
}

static int flash_wake(void)
{
    if (!cpu_held() || !controller_access(false)) {
        bth_log("D5 wake reason=reset-or-mpu errno=%d\n", -EPERM);
        return -EPERM;
    }
    /* hal_norflash_force_wakeup / norflash_force_wakeup. Closing the MPU
     * window takes the same path after both busy-wait failures.
     */
    unsigned pre = 0, post = 0;
    uint32_t last = 0;
    boot_bth_nor_open(true);
    int result = controller_access(true) ? flash_idle(&pre, &last) : -EACCES;
    const char *wait = pre ? "before" : "mpu";
    if (!result) {
        uint32_t mode = dsp_read(BTH_NOR_CONTROLLER + 4);
        dsp_write(BTH_NOR_CONTROLLER + 4, mode & ~1u);
        dsp_write(BTH_NOR_CONTROLLER, 0xab);
        wait = "after";
        result = flash_idle(&post, &last);
    }
    boot_bth_nor_open(false);
    if (!controller_access(false)) {
        wait = "close";
        result = -EACCES;
    }
    bth_log("D5 wake %s errno=%d pre=%u post=%u busy=%08lx\n",
            result ? wait : "done", result, pre, post, (unsigned long)last);
    return result;
}

#if defined(DSP_HOST)
int bth_host_wake(void) { return flash_wake(); }
#endif

static bool slow_delay(void)
{
    uint32_t first = dsp_read(AON_SLOW);
    uint32_t start = dsp_read(0x40000288);
    do {
        if (dsp_read(AON_SLOW) - first >= 16) return true;
    } while (dsp_read(0x40000288) - start < 12000);
    return false;
}

static int domain_on(void)
{
    if (!cpu_held()) return -EBUSY;
    domain = true;
    /* hal_psc_bth_enable, hal_cmu_bth_clock_enable, hal_cmu_bth_reset_clear. */
    static const uint8_t bits[] = {3, 8, 2, 1, 0};
    static const uint16_t on[] = {0x03f7, 0x02f7, 0x02f3, 0x02f1, 0x02f0};
    uint32_t original = dsp_read(BTH_POWER);
    for (unsigned i = 0; i < sizeof bits; i++) {
        if (!(original & (1u << bits[i]))) continue;
        dsp_write(BTH_POWER, 0xcafe0000u | on[i]);
        if (i < 2) {
            (void)dsp_read(PSC);
            dsp_barrier();
            if (!slow_delay()) return -ETIMEDOUT;
        }
    }
    (void)dsp_read(PSC);
    dsp_barrier();
    uint32_t power = dsp_read(BTH_POWER);
    bth_log("D5 domain psc=%08lx/%08lx\n", (unsigned long)original, (unsigned long)power);
    if (power & 0x10f) return -EIO;
    dsp_write(AON + 4, 0x80);
    dsp_write(AON + 0xa0, 0x11000);
    (void)dsp_read(AON);
    dsp_write(CLEAR_RESET, DOMAIN);
    (void)dsp_read(AON);
    static const uint32_t clocks[] = {
        0x50041000, 0x50051000, 0x50043000, 0x50045000, 0x50047000,
        0x50049000, 0x5004b000, 0x5004d000, 0x5004f000, 0x50053000
    };
    for (unsigned i = 0; i < sizeof clocks / sizeof *clocks; i++)
        dsp_write(clocks[i], dsp_read(clocks[i]) | 0x200);
    dsp_barrier();
    io_sleep_ms(2);
    /* hal_cmu_bth_ram_cfg assigns selectors 6 through 12 to BTH. */
    dsp_write(AON + 0x98, dsp_read(AON + 0x98) & ~0x03fff000u);
    dsp_barrier();
    uint32_t ram = dsp_read(AON + 0x98), reset = dsp_read(SET_RESET);
    bth_log("D5 domain reset=%08lx ram=%08lx\n", (unsigned long)reset, (unsigned long)ram);
    return (ram & 0x03fff000u) || (reset & (DOMAIN | CPU)) != CPU ? -EIO : 0;
}

/* Gate and checksum reads use the board's uncached NOR map. Calculate the
 * all-FF check over the same bytes that contributed to the second CRC.
 */
static uint32_t crc(uint32_t first, uint32_t end, bool *blank)
{
    uint32_t result = UINT32_MAX;
    for (uint32_t at = first; at < end; at += sizeof copy) {
        const volatile uint8_t *nor = dsp_memory(at);
        for (size_t i = 0; i < sizeof copy; i++) {
            copy[i] = nor[i];
            if (copy[i] != 0xff) *blank = false;
        }
        result = crc32part(copy, sizeof copy, result);
        io_sleep_ms(1);
    }
    return ~result;
}

static int checksum(bool after)
{
    if (!cpu_held() || !controller_access(false)) return -EPERM;
    bool blank = true;
    uint32_t factory = crc(FACTORY, BTH_NOR_END, &blank);
    uint32_t misc = crc(MISC, FACTORY_WORD, &blank);
    unsigned flags = dsp_lock();
    uint32_t *out = after ? state.end_crc : state.crc;
    out[0] = factory;
    out[1] = misc;
    if (after) state.after = !blank;
    else state.before = true;
    dsp_unlock(flags);
    if (after && blank) bth_log("D5 NOR not readable after stop\n");
    bth_log("D5 crc phase=%s factory_len=8192 misc_len=262144 before=%08lx/%08lx after=%08lx/%08lx status=%s\n",
            after ? "stop" : "start", (unsigned long)state.crc[0], (unsigned long)state.crc[1],
            (unsigned long)state.end_crc[0], (unsigned long)state.end_crc[1],
            !after ? "read" : blank ? "unreadable" :
            factory == state.crc[0] && misc == state.crc[1] ? "match" : "changed");
    return after && blank ? -ENODATA : 0;
}

static int release_cpu(void)
{
    /* hal_cmu_bth_start_cpu. Keep the MPU read-back and the release in the same critical section. */
    unsigned flags = dsp_lock();
    bool closed = controller_access(false), held = cpu_held(), ordered = !dsp_started;
    int result = !closed ? -EACCES : !held || !ordered ? -EBUSY : cancel ? -ECANCELED : 0;
    uint32_t before = dsp_read(SET_RESET), after = before;
    if (!result) {
        dsp_write(AON + 0xb8, VECTOR | (dsp_read(AON + 0xb8) & 0x7f));
        dsp_write(VECTOR, STACK);
        dsp_write(VECTOR + 4, ENTRY);
        dsp_barrier();
        dsp_write(CLEAR_RESET, CPU);
        released = true;                /* a store was issued, even if the read-back fails */
        (void)dsp_read(AON);
        after = dsp_read(SET_RESET);
        if (after & (DOMAIN | CPU)) result = -EIO;
        else result = bth_link_kick();
    }
    dsp_unlock(flags);
    bth_log("D5 release mpu=%s held=%u order=%s reset=%08lx/%08lx vector=%08x msp=%08x entry=%08x\n",
            closed ? "closed" : "open", held, ordered ? "ok" : "out-of-order",
            (unsigned long)before, (unsigned long)after, VECTOR, STACK, ENTRY);
    return result;
}

static bool reset_cpu(void)
{
    /* bt_host_close / hal_cmu_bth_reset_set. Keep the clock on for the
     * controller wake after verification. The CPU reset bit is a mandatory
     * acknowledgement, since a second NOR master could still be running.
     */
    if (dsp_read(CLEAR_RESET) & DOMAIN) {
        dsp_write(SET_RESET, 0x1200);
        (void)dsp_read(SET_RESET);
        dsp_barrier();
        dsp_write(0x50000138, UINT32_MAX);
    }
    dsp_write(SET_RESET, 0x1300);
    dsp_barrier();
    for (unsigned ms = 0; ms <= RESET_MS; ms++) {
        if ((dsp_read(SET_RESET) & (CPU | DOMAIN)) == (CPU | DOMAIN)) return true;
        if (ms < RESET_MS) io_sleep_ms(1);
    }
    return false;
}

static void power_off(void)
{
    /* hal_cmu_bth_clock_disable and hal_psc_bth_disable. */
    dsp_write(AON + 0xa4, 0x11000);
    dsp_write(AON + 0x08, 0x80);
    uint32_t original = dsp_read(BTH_POWER);
    static const uint16_t off[] = {0x02f1, 0x02f3, 0x02f7, 0x03f7, 0x03ff};
    for (unsigned i = 0; i < sizeof off / sizeof *off; i++)
        dsp_write(BTH_POWER, original | 0xcafe0000u | off[i]);
    (void)dsp_read(PSC);
    dsp_barrier();
}

/* The release thread or its successor monitor owns the hardware. Phone
 * callbacks ask that owner to stop and wait with a bound.
 */
static int stop(void)
{
    if (!domain) return 0;
    int fence = ipc ? bth_link_stop() : 0;
    bool verified = reset_cpu();
    unsigned flags = dsp_lock();
    state.verified = verified;
    dsp_unlock(flags);
    bth_log("D5 stop verified=%u fence=%d reset=%08lx ms=%lu\n",
            verified, fence, (unsigned long)dsp_read(SET_RESET), (unsigned long)(boot_time_ms() - began));
    domain = ipc = false;
    if (!verified) {
        board_bth_stop_ended(false);
        return -EIO;
    }
    board_bth_stopped();
    int result = 0;
    if (state.before) {
        result = flash_wake();
        if (!result) result = checksum(true);
    }
    if (ics) smf_ics_bth_stopped();
    power_off();
    board_bth_stop_ended(true);
    return result ? result : fence;
}

static int wait(int (*check)(void), unsigned ms, unsigned interval)
{
    uint32_t at = boot_time_ms();
    for (unsigned elapsed = 0; elapsed < ms; elapsed += interval) {
        if (ending()) return -ECANCELED;
        if (elapsed && boot_time_ms() - at >= ms) break;
        int result = bth_link_error();
        if (!result) result = check();
        if (result <= 0) return result;
        io_sleep_ms(interval);
    }
    return -ETIMEDOUT;
}

static int ready(void)
{
#if BOOT_TEST_HOOKS && defined(D5_EMULATOR_READY) && D5_EMULATOR_READY
    return 0;
#elif BOOT_TEST_HOOKS && defined(D5_EMULATOR_WAITING) && D5_EMULATOR_WAITING
    return 1;                           /* the refusal in the emulator, where the board's own hook says yes */
#else
    return board_ready_for_bth() ? 0 : 1;
#endif
}

static int ready_bit(void)
{
    bth_endpoints_tick();               /* issue bind requests while the BTH publishes its ready bit */
    if (dsp_read(DSP_ICS_FIRST) != 0xbe5be5be) return -EBADMSG;
    const volatile uint8_t *block = dsp_memory(DSP_ICS_FIRST);
    if (!(block[0xf] & 0x40)) return 1;
    bth_log("D5 ics power=%02x ready=%02x\n", block[0xe], block[0xf]);
    return 0;
}

static int endpoints(void)
{
    bth_endpoints_tick();
    return bth_endpoints_ready() ? 0 : 1;
}

static int start_link(void)
{
    int result = wait(bth_link_resource, TABLE_MS, 10);
    if (result) {
        bth_log("D5 link phase=resource errno=%d\n", result);
        return result;
    }
    result = bth_link_start();
    if (!result) result = wait(ready_bit, READY_MS, 5);
    if (result) {
        bth_log("D5 link phase=ready errno=%d\n", result);
        return result;
    }
    result = wait(endpoints, ENDPOINT_MS, 10);
    if (result) bth_log("D5 link phase=endpoints errno=%d\n", result);
    return result;
}

static int step(unsigned n)
{
    switch (n) {
    case 0: {                            /* R8 board hook, then stock bt_host_open order */
        if (dsp_started) {
            bth_log("D5 no release reason=out-of-order\n");
            return -EBUSY;
        }
        int result = wait(ready, HOOK_MS, 10);
        if (result) bth_log("D5 no release reason=board-hook errno=%d waited_ms=%lu\n",
                            result, (unsigned long)(boot_time_ms() - began));
        return result;
    }
    case 1: return domain_on();
    case 2:
#if BOOT_TEST_HOOKS && defined(D5_EMULATOR_MPU_PROBE) && D5_EMULATOR_MPU_PROBE
        bth_log("D5 MPU probe begin closed=%u\n", controller_access(false));
        dsp_write(BTH_NOR_CONTROLLER + 0xffc, 0);    /* reserved offset, no flash command */
        bth_log("D5 MPU probe store returned\n");
#endif
        return flash_wake();
    case 3: {                           /* subsys_check_boot_struct and the factory_init gate word */
        if (!cpu_held() || !controller_access(false)) return -EPERM;
        uint32_t factory = dsp_read(FACTORY_WORD), image = dsp_read(BTH_NOR_FIRST);
        unsigned flags = dsp_lock();
        state.factory = factory;
        state.image = image;
        state.gate = true;
        dsp_unlock(flags);
        bth_log("D5 gate factory=%08lx boot=%08lx\n", (unsigned long)factory, (unsigned long)image);
        return 0;
    }
    case 4: return state.factory == 0x0002ba80 && state.image == 0xbe57ec1c ? 0 : -ENOEXEC;
    case 5: return checksum(false);
    case 6: {                           /* up_rptun_init_ap2bth, hal_rmt_ipc_open/start_recv */
        smf_ics_prepare();
        ics = true;
        int result = bth_link_prepare();
        if (result) return result;
        ipc = true;
        result = bth_link_open();
        bth_log("D5 tunnel id=1 rx=96 tx=94 errno=%d\n", result);
        return result;
    }
    case 7: return release_cpu();
    case 8: return start_link();
    }
    return -EINVAL;
}

static int finish(int error)
{
    int priority = dsp_priority(DSP_COLD_PRIORITY);
    int result = stop();
    dsp_priority_restore(priority);
    unsigned flags = dsp_lock();
    state.stop_error = result;
    if (error && !state.error) state.error = error;
    state.state = state.error || result ? "failed" : "stopped";
    operating = false;
    dsp_unlock(flags);
    return result;
}

int bth_stop(void)
{
    unsigned flags = dsp_lock();
    if (operating) {
        dsp_unlock(flags);
        return -EINPROGRESS;
    }
    if (!domain) {
        int result = state.stop_error;
        dsp_unlock(flags);
        return result;
    }
    operating = true;
    state.state = "stopping";
    dsp_unlock(flags);
    int error = bth_link_error();
    if (error == -ECONNRESET) bth_log("D5 panic token=ffffff40\n");
    else if (error) bth_log("D5 link fault errno=%d\n", error);
    bth_kws_disarm();
    return finish(error ? error : bth_link_error());
}

static bool service(void)
{
    if (ending() || bth_link_error()) {
        bth_stop();
        return false;
    }
    bth_endpoints_tick();
#ifdef DSP_HOST
    extern bool bth_host_kws_enabled(void);
    if (!bth_host_kws_enabled()) return true;
#endif
    int result = bth_kws_service();
    if (result) {
        bth_peer_error(result);
        bth_stop();
        return false;
    }
    return true;
}

#ifdef DSP_HOST
bool bth_host_service(void) { return service(); }
#else
static int monitor(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    while (service()) io_sleep_ms(20);
    return 0;
}
#endif

void bth_start(void)
{
    unsigned flags = dsp_lock();
    if (attempted || cancel) {
        dsp_unlock(flags);
        return;
    }
    attempted = operating = true;
    dsp_unlock(flags);
    began = boot_time_ms();
    int priority = dsp_priority(DSP_COLD_PRIORITY);
    int result = 0;
    for (unsigned n = 0; n <= 8; n++) {
        flags = dsp_lock();
        state.step = n;
        dsp_unlock(flags);
        result = ending() ? -ECANCELED : step(n);
        bth_log("D5 step=%u result=%s errno=%d ms=%lu\n", n, !result ? "ok" : released ? "stop" : "no-release",
                result, (unsigned long)(boot_time_ms() - began));
        if (result) break;
    }
    if (result) {
        if (bth_link_error() == -ECONNRESET) bth_log("D5 panic token=ffffff40\n");
        finish(result);
    } else {
        flags = dsp_lock();
        state.state = "up";
        operating = false;
        dsp_unlock(flags);
#ifndef DSP_HOST
        result = kthread_create("bth-monitor", DSP_COLD_PRIORITY, 8192, monitor, NULL);
        if (result < 0) {
            bth_log("D5 monitor errno=%d\n", result);
            bth_peer_error(result);
            bth_stop();
        }
#endif
    }
    dsp_priority_restore(priority);
}

int bth_end_trial(void)
{
    unsigned flags = dsp_lock();
    cancel = true;
    dsp_unlock(flags);
    for (unsigned ms = 0; ms <= END_MS; ms += 10) {
        flags = dsp_lock();
        bool busy = operating || domain;
        int result = state.stop_error;
        dsp_unlock(flags);
        if (!busy) return result;
        if (ms < END_MS) io_sleep_ms(10);
    }
    bth_log("D5 stop request timeout ms=%u\n", END_MS);
    return -ETIMEDOUT;
}

int bth_report(char *out, size_t size)
{
    unsigned flags = dsp_lock();
    struct status s = state;
    struct bth_endpoint_status e = bth_endpoints_status();
    dsp_unlock(flags);
    int used = snprintf(out, size, "{\"state\":\"%s\",\"step\":%u,\"error\":%d,\"stop_error\":%d,"
                    "\"gate\":%u,\"words\":[\"%08lx\",\"%08lx\"],\"before\":%u,\"after\":%u,"
                    "\"crc\":[\"%08lx\",\"%08lx\"],\"end_crc\":[\"%08lx\",\"%08lx\"],\"verified\":%u,"
                    "\"head\":[%lu,%lu],\"hall\":[%lu,%lu],\"sensor\":%lu,\"kws\":",
                    s.state, s.step, s.error, s.stop_error, s.gate, (unsigned long)s.factory, (unsigned long)s.image,
                    s.before, s.after, (unsigned long)s.crc[0], (unsigned long)s.crc[1],
                    (unsigned long)s.end_crc[0], (unsigned long)s.end_crc[1], s.verified,
                    (unsigned long)e.up, (unsigned long)e.down, (unsigned long)e.hall, (unsigned long)e.hall_replied,
                    (unsigned long)e.sensor);
    if (used < 0 || (size_t)used >= size) return used;
    int kws = bth_kws_report(out + used, size - used);
    if (kws < 0) return kws;
    used += kws;
    if ((size_t)used < size) return used + snprintf(out + used, size - used, "}");
    return used + 1;
}
#endif
