/* HiFi4 power, reset and one-shot trial. Stock addresses are in Part 1 §1. */
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#ifndef DSP_HOST
#include <sched.h>
#include <nuttx/crc32.h>
#else
#if BSP_DSP_TRIAL
void sched_lock(void);
void sched_unlock(void);
#endif
uint32_t crc32part(const uint8_t *src, size_t len, uint32_t crc);
#endif

#include "audio_dsp.h"
#include "boot.h"
#if BSP_BTH
#include "bth.h"
#endif
#include "dsp.h"
#include "dsp_identity.h"
#include "dsp_link.h"
#include "dsp_port.h"
#include "dsp_windows.h"
#include "input.h"
#include "sleep.h"
#include "smf.h"
#include "sysfreq.h"
#if BSP_DSP_TRIAL
#include "bt.h"
#endif

#ifndef DSP_HOST
_Static_assert(DSP_COLD_PRIORITY == SCHED_PRIORITY_DEFAULT - 5 && CONFIG_RPTUN_PRIORITY < DSP_COLD_PRIORITY,
               "a cold start runs below the watchdog's feeders and above rptun");
#endif

enum { CMU = 0x40000000, AON = 0x40080000, PSC = 0x40085000 };
enum { DSP_WATCHDOG = 12, DSP_SLEEP = 78, DSP_WAKE = 7 };
enum { IOMUX_LOCK = AON + 0x100, AXI_LOCK = CMU + 0xc0 };
enum { AXI_DSP = 0x80, BANK_MASK = 0x07f8, BANK_RETENTION = 0x40004000, BANK_SLEEP = 1 << 4 };
enum { SLEEP_REQUEST = 0x212fffe9, SLEEP_DOORBELL = 0x800, WAKE_GRANT = 0x400 };
enum { SLEEP_STATUS = 0x900000, SLEEP_CLOCKS = 0x492, SLEEP_CONTROL = 0x20492 };
enum { SLEEP_STATUS_ERROR = -EPROTO, SLEEP_REQUEST_ERROR = -EILSEQ, WAKE_REQUEST_ERROR = -ENOMSG,
       SLEEP_LOCK_ERROR = -ENOLCK, WAKE_LOCK_ERROR = -EDEADLK, SLEEP_POWER_DOWN = -EHOSTDOWN };
enum sleep_action { SLEEP_NONE, SLEEP_RET, SLEEP_STOP };
enum { WATCHDOG_ERROR = -EINTR, CHECK_AGAIN = 1, NONE_SEEN = 2 };

#if BSP_DSP_TRIAL
static bool powered, released, held;
#else
static bool powered, released, started, held;
#endif
static volatile bool stopped;            /* fences the IRQ exchange as soon as the worker enters stop */
static bool banks_live;
static bool clock_held;
static volatile int peer_error;
static uint32_t began, image_crc;
static bool reusable, diagnostics;
static int stop_result;
#if BSP_DSP_TRIAL
static _Atomic(const char *) stop_fault; /* Also sampled by the stream thread during a trial stop. */
#else
static const char *stop_fault;           /* latched until the next AP boot: the codec stays with nobody */
#endif
static uint32_t reset_held, reset_seen[2];  /* AON+0xc8 & 0x400 just before the last release and just after it */
static bool reset_told;                      /* the two differed: a read of that bit says whether the CPU is held */
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
static uint32_t max_slice_us;
#endif

#if BSP_DSP_TRIAL
enum trial_state { WAITING, LADDER, UP, CAPTURE, STOP, DOWN, BANKS24, WFI, SERVE };
static const char *const trial_states[] = {"waiting", "ladder", "up", "capture", "stop", "down", "banks24", "wfi", "serve"};
static const char *const trial_commands[] = {"ladder", "stop", "capture", "banks24", "wfi", "serve"};
static const enum trial_state active_states[] = {LADDER, STOP, CAPTURE, BANKS24, WFI, SERVE};
static enum trial_state trial_state;
static struct dsp_trial_status trial;
static struct {
    enum dsp_trial_step step;
    enum trial_state previous;
    unsigned seconds, channels;
    uint32_t request;
    bool queued, skip_sysfreq, around;
} command;
static bool needs_stop;
static volatile bool no_wfi;
/* The M55's own SP805, VALUE, and (AON+0x50) the free-running slow tick the HiFi4 times its wake by: both read
 * only, both 16384 Hz. A value that stops moving while the lines' times go on is a gated clock. */
enum { M55_WDT_VALUE = 0x40082004 };
static bool hold_ran, streaming;
static uint32_t line_number;
static bool (*emit)(const struct dsp_trial_line *);
static void (*line_ready)(void);
static void (*wake_trial)(void);
struct sleep_sample { uint32_t ms, cmu1e0; uint8_t slp; enum sleep_action action; };
static struct sleep_sample sleep_samples[4], wake_samples[4];
static unsigned sleep_forwarded, wake_forwarded;
static uint32_t wakes;
static volatile bool sleep_failed;

bool dsp_trial_no_wfi(void) { return no_wfi; }

static void trial_set_no_wfi(bool enabled)
{
    if (no_wfi == enabled) return;
    no_wfi = enabled;
    dsp_log("no-wfi %s\n", enabled ? "on" : "off");
}

/* boot_write appends one character at a time, so a thread of higher priority can cut into another thread's
 * line: image 215's RAM log has the stream thread's takeover line inside one of the worker's steps lines. A line
 * of this module is written with the scheduler held: no other thread runs until it is out (about 2.4 ms for 225
 * characters at 921600 baud, and boot_write bounds a UART that does not send). Nobody waits on a lock, so a
 * thread of low priority cannot hold one of high priority up for longer than its own line, and interrupts are
 * served as before. sched_lock does nothing in an interrupt and before the first task runs. Never called with
 * dsp_lock held, as every log. */
static void log_write(const char *line)
{
    sched_lock();
    boot_write(line);
    sched_unlock();
}

void dsp_trial_init(bool (*queue_line)(const struct dsp_trial_line *line), void (*notify_line)(void), void (*wake)(void))
{
    emit = queue_line;
    line_ready = notify_line;
    wake_trial = wake;
}

static void trial_line(const char *text, bool last, bool unsolicited)
{
    bool queued = false;
    unsigned flags = dsp_lock();
    if (emit && (streaming || unsolicited)) {
        struct dsp_trial_line line = {++line_number, boot_time_ms(), {0}};
        size_t length = strcspn(text, "\r\n");
        if (length >= sizeof line.text) length = sizeof line.text - 1;
        memcpy(line.text, text, length);
        queued = emit(&line);
        if (!queued) trial.unsent++;
        if (last) streaming = false;
    }
    dsp_unlock(flags);
    if (queued) line_ready();
}

static void trial_sleep_lines(void)
{
    unsigned flags = dsp_lock();
    unsigned seen = trial.sleeps;
    unsigned woken = wakes;
    dsp_unlock(flags);
    static const char *const actions[] = {"none", "ret", "stop"};
    for (; sleep_forwarded < seen && sleep_forwarded < sizeof sleep_samples / sizeof *sleep_samples;
         sleep_forwarded++) {
        const struct sleep_sample *sample = &sleep_samples[sleep_forwarded];
        dsp_log("sleep irq n=%u ms=%lu cmu1e0=%08lx slp=%02x act=%s\n", sleep_forwarded + 1, (unsigned long)sample->ms,
                (unsigned long)sample->cmu1e0, (unsigned)sample->slp, actions[sample->action]);
    }
    for (; wake_forwarded < woken && wake_forwarded < sizeof wake_samples / sizeof *wake_samples;
         wake_forwarded++) {
        const struct sleep_sample *sample = &wake_samples[wake_forwarded];
        dsp_log("wake irq n=%u ms=%lu cmu1e0=%08lx slp=%02x\n", wake_forwarded + 1, (unsigned long)sample->ms,
                (unsigned long)sample->cmu1e0, (unsigned)sample->slp);
    }
}

void dsp_trial_unsent(void)
{
    unsigned flags = dsp_lock();
    trial.unsent++;
    dsp_unlock(flags);
}

void dsp_trial_status(struct dsp_trial_status *out)
{
    unsigned flags = dsp_lock();
    *out = trial;
    out->state = trial_states[trial_state];
    dsp_unlock(flags);
}

/* Trial only: true during a ladder or capture command with "sysfreq":0. */
bool dsp_trial_skip_sysfreq(void) { return command.skip_sysfreq; }

void dsp_trial_serve_part(unsigned part)
{
    unsigned flags = dsp_lock();
    if (trial_state == SERVE) trial.part = part;
    dsp_unlock(flags);
}

bool dsp_trial_queue(enum dsp_trial_step step, int seconds, uint32_t request, bool skip_sysfreq,
                     unsigned channels, bool around)
{
    unsigned flags = dsp_lock();
    int result = 0;
    bool serve = step == DSP_TRIAL_SERVE;
    bool no_hold = false;
    if (trial_state == LADDER || trial_state == CAPTURE || trial_state == STOP || trial_state == BANKS24 ||
        trial_state == WFI || trial_state == SERVE)
        result = -EBUSY;
    else if ((unsigned)step >= DSP_TRIAL_INVALID || (step == DSP_TRIAL_LADDER && seconds != 0) ||
             (step == DSP_TRIAL_CAPTURE && (seconds < 1 || seconds > 20)) ||
             (step == DSP_TRIAL_WFI && (seconds < 1 || seconds > 60)) ||
             (serve && (seconds < 1 || seconds > 120 || channels < 1 || channels > 2 || (channels == 1 && around))))
        result = -EINVAL;
    else if (step == DSP_TRIAL_LADDER && needs_stop) result = -EBUSY;
    else if (step == DSP_TRIAL_STOP && !needs_stop) result = -ENODEV;
    else if ((step == DSP_TRIAL_CAPTURE || serve) && !trial.up) result = -ENODEV;
    else if (step == DSP_TRIAL_CAPTURE || serve) {
        result = dsp_link_error();
        no_hold = serve && !result && !dsp_clock_held();
        if (no_hold) result = -EPERM;
    } else if (step == DSP_TRIAL_LADDER && stopped) result = stop_result;
    else if (step == DSP_TRIAL_BANKS24 && ((trial_state != WAITING && trial_state != DOWN) || needs_stop || stop_fault))
        result = -EBUSY;
    /* Also after a ladder that failed past the release: the HiFi4 is there, and it is what the step watches. */
    else if (step == DSP_TRIAL_WFI && !released) result = -ENODEV;
    trial.error = result;
    trial.request = request;
    if (!result) {
        command.step = step;
        command.previous = trial_state;
        command.seconds = seconds;
        command.channels = channels;
        command.request = request;
        command.skip_sysfreq = skip_sysfreq;
        command.around = around;
        command.queued = true;
        trial_state = active_states[step];
        if (serve) trial.part = 0;
    }
    dsp_unlock(flags);
    if (no_hold) dsp_log("D3 serve refused why=hold\n");
    if (result && step == DSP_TRIAL_WFI) {
        char line[64];
        snprintf(line, sizeof line, "wfi done result=refused errno=%d ms=0\n", result);
        log_write(line);
        trial_line(line, false, true);
    }
    return !result;
}
#endif

uint32_t dsp_slice_begin(void)
{
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
    return boot_time_us();
#else
    return 0;
#endif
}

void dsp_slice_pause(uint32_t slice)
{
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
    uint32_t elapsed = (uint32_t)boot_time_us() - slice;
    if (elapsed > max_slice_us) max_slice_us = elapsed;
#else
    (void)slice;
#endif
    io_sleep_ms(1);
}

uint32_t dsp_crc32(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint32_t crc = UINT32_MAX;
    for (size_t at = 0, bytes; at < size; at += bytes) {
        uint32_t slice = dsp_slice_begin();
        bytes = dsp_slice_size(size - at);
        crc = crc32part(p + at, bytes, crc);
        dsp_slice_pause(slice);
    }
    return ~crc;
}

void dsp_log(const char *format, ...)
{
    if (!diagnostics) {
        if (!strncmp(format, "D1 ", 3)) return;
        if (!strncmp(format, "D2 ", 3)) {
            const char *kind = format + 3;
            if (strncmp(kind, "sysfreq ", 8) && strncmp(kind, "first descriptor ", 17) &&
                strncmp(kind, "clock ", 6) && strncmp(kind, "pace ", 5) && strncmp(kind, "rounds ", 7) &&
                strncmp(kind, "steps ", 6))
                return;
        }
    }
#if BSP_DSP_TRIAL
    char line[DSP_TRIAL_LINE_SIZE + 1];    /* room for the board log's newline */
#else
    char line[160];
#endif
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
#if BSP_DSP_TRIAL
    log_write(line);
    trial_line(line, false, !strncmp(format, "D3 serve ", sizeof "D3 serve " - 1) ||
                            !strncmp(format, "D3 alone refused ", sizeof "D3 alone refused " - 1));
#else
    boot_write(line);
#endif
}

bool dsp_clock_held(void) { return clock_held; }

/* Start and stop run in thread context, outside the DSP lock and TCM sections. */
static int clock_hold(void)
{
    if (clock_held) return 0;
    dsp_log("D2 sysfreq hold request user=%u level=%u\n", SYSFREQ_USER_DSP, SYSFREQ_LEVEL_RECORDER);
#if BSP_DSP_TRIAL
    io_sleep_ms(300);
#endif
    int result = sysfreq_request(SYSFREQ_USER_DSP, SYSFREQ_LEVEL_RECORDER);
    clock_held = result == 0;
    dsp_log("D2 sysfreq hold result=%d level=%u cmu60=%08lx\n",
            result, sysfreq_level(), (unsigned long)sysfreq_cmu60());
    return result;
}

static void clock_release(const char *fault)
{
    if (!clock_held) return;
    if (fault) {
        dsp_log("D2 sysfreq hold kept fault=%s\n", fault);
        return;
    }
    int result = sysfreq_release(SYSFREQ_USER_DSP);
    if (!result) clock_held = false;
    dsp_log("D2 sysfreq hold release result=%d level=%u cmu60=%08lx\n",
            result, sysfreq_level(), (unsigned long)sysfreq_cmu60());
}

void dsp_peer_error(int result)
{
    unsigned flags = dsp_lock();
    if (!peer_error) peer_error = result;
    dsp_unlock(flags);
}

int dsp_link_error(void) { return peer_error; }

static void change(uint32_t address, uint32_t clear, uint32_t set)
{
    dsp_write(address, (dsp_read(address) & ~clear) | set);
}

static bool take(uint32_t address)
{
    /* The stock polls the semaphore with IRQs masked. Bound the masked
     * section independently of the slow timer.
     */
    for (unsigned elapsed = 0; elapsed < 100; elapsed += 2) {
        if (dsp_read(address)) return true;
        boot_delay_us(2);
    }
    return false;
}

static uint32_t tcm_denied[DSP_TCM_SITES];

void dsp_tcm_denied(enum dsp_tcm_site site)
{
    unsigned flags = dsp_lock();
    tcm_denied[site]++;
    dsp_unlock(flags);
}

uint32_t dsp_tcm_counts(uint32_t counts[DSP_TCM_SITES])
{
    uint32_t total = 0;
    unsigned flags = dsp_lock();
    for (unsigned i = 0; i < DSP_TCM_SITES; i++) total += counts[i] = tcm_denied[i];
    dsp_unlock(flags);
    return total;
}

bool dsp_is_tcm(uint32_t address, uint32_t size)
{
    uint64_t end = (uint64_t)address + size;
    return size && ((address < DSP_DRAM_END && end > DSP_DRAM_FIRST) ||
                    (address < DSP_BUS_DRAM_END && end > DSP_BUS_DRAM_FIRST) ||
                    (address < DSP_IRAM_END && end > DSP_IRAM_FIRST) ||
                    (address < 0x20d00000 && end > 0x20c80000));
}

bool dsp_tcm_begin(unsigned *flags)
{
    *flags = dsp_lock();
    if (take(IOMUX_LOCK)) {
        /* The peer posts its request byte, then must take this semaphore before it arms sleep, and zeroes the byte
         * only once it runs again after a wake (DSP +0xe65b2). The wake grant is not a condition: the peer retires
         * it right after that byte, and an IRQ 7 handler of ours that was preempted before its grant store sets it
         * afterwards, which leaves the bit set while the peer is awake until the next wake. */
        if (powered && released && !stopped &&
            !(dsp_read(CMU + 0x1e0) & (SLEEP_STATUS | SLEEP_CONTROL)) &&
            !dsp_read_byte(SLEEP_REQUEST))
            return true;
        dsp_write(IOMUX_LOCK, 1);
    }
    dsp_unlock(*flags);
    return false;
}

void dsp_tcm_end(unsigned flags)
{
    dsp_barrier();
    dsp_write(IOMUX_LOCK, 1);
    dsp_unlock(flags);
}

static bool slow_delay(void)
{
    uint32_t start = dsp_read(AON + 0x50);
    for (unsigned elapsed = 0; elapsed < 2000; elapsed += 4) {
        if (dsp_read(AON + 0x50) - start >= 16) return true;
        boot_delay_us(4);
    }
    return false;
}

/* hal_psc_init assigns HiFi4 system banks 32–39, all of group 4.
 * The active and sleep helpers (0x113b6c, 0x113cec) select their
 * two retention bits and their one sleep bit. The shared mask is zero.
 */
static void banks(bool on)
{
    if (on) change(PSC + 0x16c, BANK_RETENTION, 0);
    change(AON + 0x148, BANK_MASK | BANK_MASK << 16, on ? 0 : BANK_MASK << 16);
    if (!on) change(PSC + 0x16c, 0, BANK_RETENTION);
    change(AON + 0x144, BANK_MASK, BANK_MASK << 16);
    change(PSC + 0x174, 0, BANK_SLEEP);
}

#if BSP_DSP_TRIAL
static bool sleep_ram_accessible(uint32_t aon148, uint32_t psc180)
{
    return banks_live && !(aon148 & (BANK_MASK | BANK_MASK << 16)) && (psc180 & 0xa) == 8;
}
#endif

static int sleep_register(void);

/* hal_psc_sys_dsp_enable and hal_cmu_dsp_reset_clear. */
static int power_up(void)
{
    static const uint16_t steps[] = {0x03f7, 0x02f7, 0x02f3, 0x02f1, 0x02f0};
    static const uint8_t bits[] = {3, 8, 2, 1, 0};
    unsigned flags = dsp_lock();
    if (!take(IOMUX_LOCK)) {
        dsp_unlock(flags);
        return -EBUSY;
    }
    powered = true;
    banks(true);
    dsp_write(IOMUX_LOCK, 1);
    dsp_unlock(flags);

    uint32_t state = dsp_read(PSC + 0xa8);
    for (unsigned i = 0; i < sizeof bits; i++) {
        if (!(state & (1u << bits[i]))) continue;
        dsp_write(PSC + 0xa8, 0xcafe0000 | steps[i]);
        if (i < 2) {
            (void)dsp_read(PSC);
            dsp_barrier();
            if (!slow_delay()) return -ETIMEDOUT;
        }
    }
    (void)dsp_read(PSC);
    dsp_barrier();
    flags = dsp_lock();
    change(PSC + 0x180, 0xa, 8);
    banks_live = true;
    dsp_unlock(flags);

    (void)dsp_read(AON);                  /* hal_cmu_dsp_clock_enable, then reset clear */
    (void)dsp_read(AON);
    flags = dsp_lock();
    change(CMU + 0x20, 0, 0x0c000000);
    dsp_unlock(flags);
    dsp_write(CMU + 0x10, 0x0c000000);
    dsp_write(CMU + 0x48, 0x0c000000);
    dsp_write(CMU + 0x160, 0x00080000);
    dsp_write(CMU + 0x10, 0x00000080);
    dsp_write(CMU + 0x08, 0x10000010);
    dsp_write(CMU + 0x174, 0x00080000);
    dsp_write(CMU + 0x48, 0x00000080);
    dsp_write(CMU + 0x40, 0x10000010);
    dsp_barrier();
    (void)dsp_read(AON);
    flags = dsp_lock();
    change(CMU + 0x20, 0x0c000000, 0);
    dsp_unlock(flags);
    return sleep_register();
}

static void watchdog(void)
{
    /* dsp_wdt_handler masks and clears the line. The ladder owns teardown. */
    dsp_irq_disable(DSP_WATCHDOG);
    dsp_peer_error(WATCHDOG_ERROR);
}

static void wake_irq(void);

/* The stock IOMUX spin masks interrupts. The slow counter backs up the 6 MHz deadline. */
static bool sleep_take_iomux(void)
{
    uint32_t start = dsp_read(CMU + 0x288), slow = dsp_read(AON + 0x50);
    while (dsp_read(CMU + 0x288) - start < 6000 && dsp_read(AON + 0x50) - slow < 18)
        if (dsp_read(IOMUX_LOCK)) return true;
    return false;
}

static bool sleep_retain(void)
{
    unsigned flags = dsp_lock();
    bool locked = sleep_take_iomux();
    if (locked) {
        /* hal_cmu_sys_ram_sleep_cfg stores the AON pairs first, then
         * the PSC group. HiFi4 owns only group 4.
         */
        change(AON + 0x144, BANK_MASK << 16, BANK_MASK);
        change(PSC + 0x174, BANK_SLEEP, 0);
        dsp_write(IOMUX_LOCK, 1);
    }
    dsp_unlock(flags);
    return locked;
}

#if !BSP_DSP_TRIAL
static volatile uint32_t sleep_requests, wakes;
#endif

void dsp_sleep_counts(uint32_t *sleeps, uint32_t *wake_count)
{
    unsigned flags = dsp_lock();
#if BSP_DSP_TRIAL
    *sleeps = trial.sleeps;
#else
    *sleeps = sleep_requests;
#endif
    *wake_count = wakes;
    dsp_unlock(flags);
}

static void sleep_event(bool waking, uint32_t cmu1e0, uint8_t request, enum sleep_action action, int fault)
{
    if (fault) dsp_peer_error(fault);
#if BSP_DSP_TRIAL
    if (fault) sleep_failed = true;
    unsigned at = waking ? wakes++ : trial.sleeps++;
    struct sleep_sample *samples = waking ? wake_samples : sleep_samples;
    bool sampled = at < sizeof sleep_samples / sizeof *sleep_samples;
    if (sampled) samples[at] = (struct sleep_sample){boot_time_ms(), cmu1e0, request, action};
    if ((sampled || fault) && wake_trial) wake_trial();
#else
    if (waking) wakes++;
    else sleep_requests++;
    (void)cmu1e0;
    (void)request;
    (void)action;
#endif
}

/* hifi4_sleep_handler, 0x104c14 / 0x104d1c. The AP keeps its DSP
 * deep-sleep hold, including while HiFi4 is parked.
 */
static void sleep_irq(void)
{
    if (!(dsp_read(AON + 0xcc) & 0x400) || stopped) {
        dsp_irq_mask(DSP_SLEEP);
        return;
    }
    if (!(dsp_read(CMU + 0x90) & SLEEP_DOORBELL)) return;
    dsp_write(CMU + 0x94, SLEEP_DOORBELL);
    uint32_t cmu1e0 = dsp_read(CMU + 0x1e0);
    uint32_t status = cmu1e0 & SLEEP_STATUS;
    uint8_t request = 0;
    enum sleep_action action = SLEEP_NONE;
    int fault = 0;
    if (status != 0) {
        dsp_irq_mask(DSP_SLEEP);
        if (status != SLEEP_STATUS) {
            fault = SLEEP_STATUS_ERROR;
        } else {
            request = dsp_read_byte(SLEEP_REQUEST);
            if (!(request & 0x80)) fault = SLEEP_REQUEST_ERROR;
            else if (!sleep_retain()) fault = SLEEP_LOCK_ERROR;
            else if (request & 0x7e) {
                dsp_irq_mask(DSP_WAKE);
                action = SLEEP_STOP;
                fault = SLEEP_POWER_DOWN;
            } else {
                dsp_irq_arm(DSP_WAKE, wake_irq);
                action = SLEEP_RET;
            }
        }
    }
    sleep_event(false, cmu1e0, request, action, fault);
}

/* hifi4_wakeup_handler, 0x104acc / 0x104bd4. Both clock-control stores
 * come from one read and precede the grant; the peer retires the grant.
 */
static void wake_irq(void)
{
    if (stopped) {
        dsp_irq_mask(DSP_WAKE);
        return;
    }
    uint8_t request = dsp_read_byte(SLEEP_REQUEST);
    dsp_irq_mask(DSP_WAKE);
    if (!request || !(request & 0x80)) {
        sleep_event(true, dsp_read(CMU + 0x1e0), request, SLEEP_NONE, request ? WAKE_REQUEST_ERROR : 0);
        return;
    }
    dsp_irq_arm(DSP_SLEEP, sleep_irq);
    unsigned flags = dsp_lock();
    bool locked = sleep_take_iomux();
    uint32_t cmu1e0 = dsp_read(CMU + 0x1e0);
    if (locked) {
        dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CLOCKS);
        dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);
        dsp_write(IOMUX_LOCK, 1);
    }
    dsp_unlock(flags);
    if (!locked) {
        dsp_irq_mask(DSP_SLEEP);
    } else {
        flags = dsp_lock();
        change(CMU + 0x194, 0, WAKE_GRANT);
        dsp_unlock(flags);
    }
    sleep_event(true, cmu1e0, request, SLEEP_NONE, locked ? 0 : WAKE_LOCK_ERROR);
}

static int sleep_register(void)
{
    dsp_write(CMU + 0x94, SLEEP_DOORBELL);
    unsigned flags = dsp_lock();
    if (!take(IOMUX_LOCK)) {
        dsp_unlock(flags);
        return -EBUSY;
    }
    change(CMU + 0x194, WAKE_GRANT, 0);
    /* A HiFi4 stopped in its sleep leaves its sleep controls armed: the stock's stop stores nothing there and the
     * reset does not clear them (image 210 on the glasses). The stock opens its DSP once per boot, from a field of
     * zero; where it does let a HiFi4 run again in the same boot (hifi4_wakeup_handler, mode 4, 1.0.7.22) it makes
     * these two stores from one read (0x104c44, 0x104c48) before it resets and releases the CPU (0x104c56-0x104c8e).
     * Ours makes them here, before the release of a second start: island on, CPU in reset, IOMUX held. A first
     * start finds the field clear and stores nothing. */
    uint32_t armed = dsp_read(CMU + 0x1e0);
    if (armed & SLEEP_CONTROL) {
        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CLOCKS);
        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CONTROL);
    }
    dsp_write(IOMUX_LOCK, 1);
    dsp_unlock(flags);
    dsp_irq_arm(DSP_SLEEP, sleep_irq);
    dsp_irq_mask(DSP_WAKE);
    return 0;
}

static int release_cpu(void)
{
    /* hal_cmu_dsp_cpu_reset_clear, osDelay(2), hal_cmu_dsp_start_cpu. */
    const uint32_t *header = dsp_memory(DSP_IMAGE_UNCACHED);
    (void)dsp_read(AON + 0x164);
    dsp_write(AON + 0x164, header[4]);
    unsigned flags = dsp_lock();
    change(AON + 0x1a4, 0, 4);
    change(AON + 0x160, 0, 2);
    dsp_unlock(flags);
    /* The stock never reads the reset register back, so what a read shows is learned here: the bit held in reset just
     * before this release and once released. If the two differ, a stop is verified against the first (dsp_stop). If
     * they do not, a read of that bit says nothing on this chip, and no guess about it may block or pass a stop: the
     * stop is then verified by the isolation, bank and retention read-backs alone, which is what keeps a DSP from
     * running whatever its reset line does. The log says which it was, so one trial settles it. */
    reset_seen[0] = dsp_read(AON + 0xc8) & 0x400;
    dsp_write(AON + 0xcc, 0x400);
    (void)dsp_read(AON);
    reset_seen[1] = dsp_read(AON + 0xc8) & 0x400;
    reset_told = reset_seen[0] != reset_seen[1];
    reset_held = reset_seen[0];
    dsp_log("D1 reset bit %lx before release, %lx after: %s\n", (unsigned long)reset_seen[0],
            (unsigned long)reset_seen[1], reset_told ? "read back at stop" : "says nothing, stop verified by banks");
    io_sleep_ms(2);
    dsp_irq_disable(DSP_WATCHDOG);
    flags = dsp_lock();
    change(AON + 0x160, 1, 0);
    change(AON + 0x1a4, 4, 0);
    released = true;
    io_nvic_attach(DSP_WATCHDOG, watchdog);
    dsp_unlock(flags);
    return 0;
}

/* hal_cmu_dsp_reset_set forces the AXI port idle before asserting reset. */
static const char *axi_idle(void)
{
    unsigned flags = dsp_lock();
    bool locked = take(AXI_LOCK);
    if (locked) {
        change(CMU + 0x1a0, 0, AXI_DSP);
        dsp_write(AXI_LOCK, 1);
    }
    dsp_unlock(flags);
    if (!locked) return "axi-semaphore";
    uint32_t at = boot_time_ms();
    do {
        if (dsp_read(CMU + 0x1ac) & AXI_DSP) return NULL;
        io_sleep_ms(1);
    } while (boot_time_ms() - at < 10);
    return "axi-idle";
}

/* Finding 7: verify isolation, HiFi4 bank and retention state, and CPU
 * reset when its register distinguished held from released on startup.
 * CMU+0x1e0 is not part of it: the stock's stop stores nothing there, and on the glasses (image 210) a HiFi4 stopped
 * in its sleep keeps its controls 0x20492 through the reset and reads its status 0x900000 again with the island off. */
static bool reset_and_banks_off(void)
{
    for (unsigned ms = 0; ms <= 10; ms++) {
        if ((!released || !reset_told || (dsp_read(AON + 0xc8) & 0x400) == reset_held) &&
            !(dsp_read(PSC + 0x180) & 0xa) &&
            (dsp_read(AON + 0x148) & (BANK_MASK | BANK_MASK << 16)) == BANK_MASK << 16 &&
            (dsp_read(AON + 0x144) & (BANK_MASK | BANK_MASK << 16)) == BANK_MASK << 16 &&
            (dsp_read(PSC + 0x16c) & BANK_RETENTION) == BANK_RETENTION &&
            (dsp_read(PSC + 0x174) & BANK_SLEEP))
            return true;
        if (ms < 10) io_sleep_ms(1);
    }
    return false;
}

const char *dsp_stop_fault(void) { return stop_fault; }

struct shutdown { int result; const char *fault; };

static struct shutdown stop_ipc(void)
{
    int result = dsp_link_stop();        /* IPC closes before dsp_close */
    dsp_irq_detach(DSP_WATCHDOG);
    const char *fault = released ? axi_idle() : NULL;
    return (struct shutdown){result, fault};
}

/* hal_cmu_dsp_reset_set (0x103df4–0x103e24). Keep the reset store's
 * immediate value visible to the linked-image audit. */
static __attribute__((noinline)) void stop_reset(void)
{
    dsp_write(AON + 0xc8, 0x400);
    unsigned flags = dsp_lock();
    change(CMU + 0x20, 0, 0x0c000000);
    dsp_unlock(flags);
    dsp_write(CMU + 0x44, 0x0c000000);
    dsp_write(CMU + 0x14, 0x0c000000);
    dsp_write(CMU + 0x170, 0x00080000);
    dsp_write(CMU + 0x44, 0x00000080);
    dsp_write(CMU + 0x3c, 0x10000010);
    dsp_write(CMU + 0x164, 0x00080000);
    dsp_write(CMU + 0x14, 0x00000080);
    dsp_write(CMU + 0x0c, 0x10000010);

}

/* hal_cmu_hifi4_sleep_deregister (0x10613c / 0x10627c).
 * The request lives at the AP DTCM bus alias. Reset precedes this step.
 */
static const char *stop_sleep(void)
{
    dsp_irq_disarm(DSP_SLEEP);
    dsp_irq_disarm(DSP_WAKE);
    dsp_write_byte(SLEEP_REQUEST, 0);
    dsp_barrier();
    unsigned flags = dsp_lock();
    bool locked = take(IOMUX_LOCK);
    if (locked) {
        change(CMU + 0x194, WAKE_GRANT, 0);
        dsp_write(IOMUX_LOCK, 1);
    }
    dsp_unlock(flags);
    return locked ? NULL : "iomux-semaphore";
}

/* hal_cmu_axi_bus_port_auto_lp (0x103b68). The CPU is already held in
 * reset, so the forced-idle request can be released before isolation and read-back. */
static const char *stop_axi_release(void)
{
    if (!released) return NULL;
    unsigned flags = dsp_lock();
    bool locked = take(AXI_LOCK);
    if (locked) {
        change(CMU + 0x1a0, AXI_DSP, 0);
        dsp_write(AXI_LOCK, 1);
    }
    dsp_unlock(flags);
    return locked ? NULL : "axi-semaphore";
}

static void stop_doorbells(void)
{
    dsp_write(CMU + 0x94, 0xfc0);
    dsp_write(CMU + 0x1e8, 0xfc0);
    dsp_write(CMU + 0x9c, 0x00300030);

}

/* hal_psc_sys_dsp_disable (0x10195400) locks the +180 RMW locally,
 * issues the keyed PSC steps, then takes IOMUX for bank retention. */
static const char *stop_island(void)
{
    unsigned flags = dsp_lock();
    banks_live = false;
    change(PSC + 0x180, 0xa, 0);
    dsp_unlock(flags);
    uint32_t state = dsp_read(PSC + 0xa8);
    static const uint16_t steps[] = {0x02f1, 0x02f3, 0x02f7, 0x03f7, 0x03ff};
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; i++)
        dsp_write(PSC + 0xa8, state | 0xcafe0000 | steps[i]);
    flags = dsp_lock();
    bool locked = take(IOMUX_LOCK);
    if (locked) {
        banks(false);
        dsp_write(IOMUX_LOCK, 1);
        dsp_barrier();
    }
    dsp_unlock(flags);
    return locked ? NULL : "iomux-semaphore";
}

static int stop_errno(const char *fault)
{
    if (!fault) return 0;
    return !strcmp(fault, "stop-readback") ? -EIO : -ETIMEDOUT;
}

static int stop_finish(struct shutdown close)
{
    const char *fault = close.fault;
    stop_result = fault ? stop_errno(fault) : close.result;
    if (fault) {
        stop_fault = fault;
        dsp_log("D3 stop reason=%s errno=%d codec=blocked reset=%08lx/%lx/%lx banks=%08lx/%08lx/%08lx axi=%s\n", fault,
                stop_result, (unsigned long)dsp_read(AON + 0xc8), (unsigned long)reset_seen[0],
                (unsigned long)reset_seen[1], (unsigned long)dsp_read(AON + 0x144), (unsigned long)dsp_read(AON + 0x148),
                (unsigned long)dsp_read(PSC + 0x16c), dsp_read(CMU + 0x1a0) & AXI_DSP ? "forced-idle" : "free");
    } else if (held) {
        sleep_hold(SLEEP_DSP, false);
        held = false;
    }
    return stop_result;
}

typedef void (*stop_hook)(unsigned part, bool begin, int result, const char *fault);

static int stop_sequence(stop_hook hook)
{
    if (stopped) return stop_result;
    stopped = true;
    struct shutdown close = {0};
    for (unsigned part = 1; part <= 6; part++) {
        if (hook) hook(part, true, 0, NULL);
        int result = 0;
        switch (part) {
        case 1:
            close = stop_ipc();
            result = close.result;
            break;
        case 2:
            stop_reset();
            close.fault = stop_sleep();
            break;
        case 3:
            close.fault = stop_axi_release();
            break;
        case 4:
            stop_doorbells();
            break;
        case 5:
            close.fault = stop_island();
            if (!close.fault) {
                if (!close.result) dsp_link_clear();
                smf_finish();
            }
            break;
        case 6:
            if (!reset_and_banks_off()) close.fault = "stop-readback";
            break;
        }
        if (part == 6 || close.fault) result = stop_finish(close);
        if (hook) hook(part, false, result, close.fault);
        if (close.fault) break;
    }
    clock_release(close.fault);
    return stop_result;
}

#if !BSP_DSP_TRIAL
int dsp_stop(void) { return stop_sequence(NULL); }
#endif

static bool windows_fit(void)
{
    return boot_memory_is(DSP_IMAGE_FIRST, DSP_IMAGE_SIZE, BOOT_WRITE_THROUGH) &&
           boot_memory_is(DSP_IMAGE_UNCACHED, DSP_IMAGE_SIZE, BOOT_UNCACHED) &&
           boot_memory_is(DSP_LIB_FIRST, DSP_LIB_END - DSP_LIB_FIRST, BOOT_WRITE_THROUGH) &&
           boot_memory_is(DSP_LIB_UNCACHED - DSP_GUARD_SIZE, DSP_LIB_END - DSP_LIB_FIRST + DSP_GUARD_SIZE, BOOT_UNCACHED) &&
           boot_memory_is(DSP_IRAM_FIRST, DSP_IRAM_END - DSP_IRAM_FIRST, BOOT_UNCACHED) &&
           boot_memory_is(DSP_DRAM_FIRST, DSP_DRAM_END - DSP_DRAM_FIRST, BOOT_UNCACHED) &&
           boot_memory_is(DSP_BUS_DRAM_FIRST, DSP_BUS_DRAM_END - DSP_BUS_DRAM_FIRST, BOOT_UNCACHED) &&
           boot_memory_is(DSP_CONTROL_FIRST, DSP_CONTROL_SIZE, BOOT_UNCACHED) &&
           boot_memory_is(DSP_TUNNEL_FIRST, DSP_TUNNEL_END - DSP_TUNNEL_FIRST, BOOT_UNCACHED) &&
           boot_memory_is(DSP_ICS_FIRST, DSP_ICS_SIZE, BOOT_UNCACHED);
}

static int guards(bool write)
{
    static const uint32_t lines[] = {
        DSP_LIB_UNCACHED - DSP_GUARD_SIZE, DSP_LIB_END + DSP_PSRAM_ALIAS,
        DSP_IMAGE_UNCACHED - DSP_GUARD_SIZE,
    };
    for (unsigned i = 0; i < sizeof lines / sizeof *lines; i++) {
        volatile uint32_t *p = dsp_memory(lines[i]);
        for (unsigned j = 0; j < DSP_GUARD_SIZE / 4; j++) {
            uint32_t expected = (lines[i] + j * 4) * 0x9e3779b1u;
            if (write) p[j] = expected;
            else if (p[j] != expected) {
                dsp_log("D1 guard addr=%08lx got=%08lx want=%08lx\n",
                        (unsigned long)(lines[i] + j * 4), (unsigned long)p[j], (unsigned long)expected);
                return -EIO;
            }
        }
    }
    dsp_barrier();
    return 0;
}

static int check_image(void)
{
    const uint32_t *header = dsp_memory(DSP_IMAGE_NOR);
    uint32_t crc = dsp_crc32(header + 1, DSP_IMAGE_FILE_SIZE - 4);
    dsp_log("D1 image size=%u crc=%08lx want=%08lx entry=%08lx\n", DSP_IMAGE_FILE_SIZE,
            (unsigned long)crc, (unsigned long)DSP_IMAGE_FILE_CRC, (unsigned long)header[4]);
    if (crc != DSP_IMAGE_FILE_CRC || (header[0] != 0xbe57ec1c && header[0] != UINT32_MAX) ||
        (header[1] >> 16) != 5 ||
        header[4] != DSP_IMAGE_FIRST + 0x460 || header[5] != DSP_IRAM_FIRST ||
        header[6] != DSP_IRAM_END || header[7] != DSP_DRAM_FIRST || header[8] != DSP_DRAM_END ||
        header[11] != DSP_IMAGE_FIRST || header[12] != DSP_IMAGE_END)
        return -ENOEXEC;
    return 0;
}

static bool image_matches(uint32_t expected, uint32_t *actual, size_t *dirty)
{
    const uint8_t *copy = dsp_memory(DSP_IMAGE_UNCACHED);
    *actual = dsp_crc32(copy, DSP_IMAGE_NOR_SIZE);
    *dirty = 0;
    for (size_t i = DSP_IMAGE_NOR_SIZE, bytes; i < DSP_IMAGE_SIZE; i += bytes) {
        uint32_t slice = dsp_slice_begin();
        bytes = dsp_slice_size(DSP_IMAGE_SIZE - i);
        for (size_t j = 0; j < bytes; j++) *dirty += copy[i + j] != 0;
        dsp_slice_pause(slice);
    }
    return *actual == expected && !*dirty;
}

static int copy_image(bool reuse)
{
    /* dsp_open, hal_cache_sync. A write-through store and DSB reach
     * PSRAM. Read the physical cells through the uncached alias.
     */
    uint32_t actual, at = boot_time_ms();
    size_t dirty;
    if (reuse && reusable && image_matches(image_crc, &actual, &dirty)) {
        dsp_log("D3 image=reused check_ms=%lu\n", (unsigned long)(boot_time_ms() - at));
        return 0;
    }
    uint32_t write_at = boot_time_ms();
    const uint8_t *source = dsp_memory(DSP_IMAGE_NOR);
    uint8_t *cached = dsp_memory(DSP_IMAGE_FIRST);
    for (size_t offset = 0, bytes; offset < DSP_IMAGE_NOR_SIZE; offset += bytes) {
        uint32_t slice = dsp_slice_begin();
        bytes = dsp_slice_size(DSP_IMAGE_NOR_SIZE - offset);
        memcpy(cached + offset, source + offset, bytes);       /* never past the end of NOR */
        dsp_slice_pause(slice);
    }
    for (size_t offset = DSP_IMAGE_NOR_SIZE, bytes; offset < DSP_IMAGE_SIZE; offset += bytes) {
        uint32_t slice = dsp_slice_begin();
        bytes = dsp_slice_size(DSP_IMAGE_SIZE - offset);
        memset(cached + offset, 0, bytes);
        dsp_slice_pause(slice);
    }
    dsp_barrier();
    uint32_t verify_at = boot_time_ms();
    uint32_t from = dsp_crc32(source, DSP_IMAGE_NOR_SIZE);
    reusable = image_matches(from, &actual, &dirty);
    if (reuse && from != image_crc) reusable = false;
    if (!reuse) image_crc = from;
    dsp_log("D1 copy size=%u nor=%08lx psram=%08lx cleared=%u dirty=%u\n", DSP_IMAGE_NOR_SIZE, (unsigned long)from,
            (unsigned long)actual, DSP_IMAGE_SIZE - DSP_IMAGE_NOR_SIZE, (unsigned)dirty);
    dsp_log("D3 image=copied reuse_ms=%lu write_ms=%lu check_ms=%lu\n", (unsigned long)(write_at - at),
            (unsigned long)(verify_at - write_at), (unsigned long)(boot_time_ms() - verify_at));
    return reusable ? 0 : -EIO;
}

static int wait_for(int (*check)(void), uint32_t limit, uint32_t interval)
{
    uint32_t start = boot_time_ms();
    do {
#if BSP_DSP_TRIAL
        trial_sleep_lines();
#endif
        int result = dsp_link_error();
        if (result) return result;
        result = check();
        if (result != CHECK_AGAIN) return result;
        io_sleep_ms(interval);
    } while (boot_time_ms() - start < limit);
    return dsp_link_error() ? dsp_link_error() : -ETIMEDOUT;
}

const char *dsp_reason(int result)
{
    switch (result) {
    case 0: return "ok";
    case WATCHDOG_ERROR: return "watchdog";
    case SLEEP_STATUS_ERROR: return "sleep-status";
    case SLEEP_REQUEST_ERROR: return "sleep-request";
    case WAKE_REQUEST_ERROR: return "wake-request";
    case SLEEP_LOCK_ERROR: return "sleep-lock";
    case WAKE_LOCK_ERROR: return "wake-lock";
    case SLEEP_POWER_DOWN: return "sleep-mode";
    case DSP_TCM_ASLEEP: return "tcm-asleep";
    case NONE_SEEN: return "none";
    case -ETIMEDOUT: return "timeout";
    case -ENOEXEC: return "image";
    case -EBADMSG: return "layout";
    case -ENODATA: return "script";
    case -EBUSY: return "busy";
    case -EIO: return "readback";
    case -ECONNRESET: return "peer";
    case -EACCES: return "refused";
    case -EOVERFLOW: return "overrun";
    case -ENOTSUP: return "unsupported";
    default: return "error";
    }
}

static int launch(void)
{
    int result = smf_prepare();
    if (!result) result = dsp_link_prepare();
    if (!result) result = release_cpu();
    return result ? result : dsp_link_kick();
}

static void begin(void)
{
#if BSP_BTH
    bth_dsp_starting();
#endif
    powered = released = stopped = banks_live = false;
    peer_error = 0;
#if BSP_DSP_TRIAL
    sleep_failed = false;
#endif
    sleep_hold(SLEEP_DSP, true);
    held = true;
}

/* An on-demand start copies and checks megabytes. It runs below the three threads that feed the watchdog (UI, input,
 * link at SCHED_PRIORITY_DEFAULT) whatever priority its caller has, and gives the processor back between slices
 * (finding 6). */
int dsp_start(void)
{
    if (stop_fault) return stop_result;
    uint32_t at = boot_time_ms();
    int priority = dsp_priority(DSP_COLD_PRIORITY);
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
    uint32_t feeds = boot_now()->feeds;
    max_slice_us = 0;
#endif
    int result = clock_hold();
    if (!result) {
        begin();
        result = guards(false);
    } else {
        stopped = true;                 /* the caller's stop has no DSP work to undo */
    }
    if (!result) result = copy_image(true);
    if (!result) result = audio_dsp_stage();
    if (!result) result = power_up();
    if (!result) result = launch();
    if (!result) result = wait_for(dsp_link_resource, 10010, 10);
    if (!result) result = dsp_link_start();
    if (!result) result = wait_for(smf_bound, 1000, 5);
    if (!result) result = wait_for(smf_ready, 1000, 5);
    if (!result) result = dsp_link_error();
    dsp_log("D3 start result=%s errno=%d ms=%lu\n", dsp_reason(result), result, (unsigned long)(boot_time_ms() - at));
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
    dsp_log("D3 cold-start feeds=%lu ms=%lu priority=%d/%d slice_bytes=%u max_slice_us=%lu\n",
            (unsigned long)(boot_now()->feeds - feeds), (unsigned long)(boot_time_ms() - at), priority,
            DSP_COLD_PRIORITY, DSP_SLICE_BYTES, (unsigned long)max_slice_us);
#endif
    dsp_priority_restore(priority);
    return result;
}

#if !BSP_DSP_TRIAL
static void rung(unsigned step, int result)
{
    dsp_log("D1 rung=%02u result=%s errno=%d ms=%lu\n", step, dsp_reason(result), result == NONE_SEEN ? 0 : result,
            (unsigned long)(boot_time_ms() - began));
}
#endif

static void capture_rung(unsigned step, int result)
{
    dsp_log("D2 rung=%02u result=%s errno=%d ms=%lu\n", step, dsp_reason(result), result,
            (unsigned long)(boot_time_ms() - began));
}

static void dump(unsigned step, uint32_t address, unsigned count)
{
    static const char hex[] = "0123456789abcdef";
    char data[65];
    for (unsigned offset = 0; offset < count; offset += 32) {
        unsigned n = count - offset < 32 ? count - offset : 32;
        uint32_t at = address + offset;
        bool tcm = dsp_is_tcm(at, n);
        unsigned flags;
        if (tcm && !dsp_tcm_begin(&flags)) {
            dsp_tcm_denied(DSP_TCM_DIAG);
            dsp_log("D1 dump=%02u addr=%08lx unavailable=asleep\n", step, (unsigned long)at);
            continue;
        }
        const volatile uint8_t *p = dsp_memory(at);
        for (unsigned i = 0; i < n; i++) {
            uint8_t byte = p[i];
            data[2 * i] = hex[byte >> 4];
            data[2 * i + 1] = hex[byte & 15];
        }
        if (tcm) dsp_tcm_end(flags);
        data[2 * n] = 0;
        dsp_log("D1 dump=%02u addr=%08lx hex=%s\n", step, (unsigned long)at, data);
    }
}

static void snapshot(unsigned step)
{
    dump(step, DSP_TUNNEL_SLOT, DSP_TUNNEL_SLOT_SIZE);
    dump(step, DSP_CONTROL_FIRST, DSP_CONTROL_SIZE);
    dump(step, DSP_ICS_FIRST, 0x200);
}

#if !BSP_DSP_TRIAL
void dsp_boot_ladder(int (*alone)(void))
{
    if (started) return;
    started = true;
    if (boot_stuck()) {
        stopped = true;                 /* no DSP hardware was started in the stuck image */
        audio_dsp_qualify(-EPERM);
        return;
    }
    diagnostics = true;
    began = boot_time_ms();
    int result = clock_hold();
    if (result) {
        stopped = true;
        rung(0, result);
        diagnostics = false;
        audio_dsp_qualify(result);
        return;
    }
    begin();

    unsigned step = 1;
    bool guarded = false;
    int capture_result = 0;
    result = windows_fit() ? guards(true) : -EBADMSG;
    if (!result) result = guards(false);
    guarded = !result;

    int seen = 0;       /* how the rung that has just ended is logged: ok, or NONE_SEEN for rung 10 */
    while (!result && step <= 10) {
        rung(step++, seen);
        seen = 0;
        switch (step) {
        case 2: result = check_image(); break;
        case 3: result = copy_image(false); break;
        case 4:
            capture_result = audio_dsp_stage();
            capture_rung(0, capture_result);
            if (!capture_result) result = power_up();
            break;
        case 5: result = launch(); break;
        case 6: result = wait_for(dsp_link_resource, 10010, 10); break;
        case 7: result = dsp_link_start(); break;
        case 8: result = wait_for(smf_bound, 1000, 5); break;
        case 9: result = wait_for(smf_ready, 1000, 5); break;
        case 10:
            /* An observation, not a condition. The readings prove the private SMF messages (ICS pointer, connect);
             * they do not say that the DSP sends an ordinary message before the AP has asked for anything. A DSP
             * that waits to be spoken to is logged as "none" and the ladder goes on: the first answer we need is
             * the one to our own Add. A link error or the DSP's watchdog still ends the ladder here. */
            result = wait_for(smf_message, 1000, 5);
            if (result == -ETIMEDOUT) {
                result = 0;
                seen = NONE_SEEN;
            }
            break;
        default: break;
        }
        if (capture_result) break;
        if (!result) result = dsp_link_error();
        if (!result && (step == 6 || step == 9)) snapshot(step);
    }
    if (result) {
        rung(step, result);
        if (released) snapshot(step);
        else dsp_log("D1 dump=%02u unavailable=cpu-held\n", step);
    }

    bool capturing = step == 11 && !result && !capture_result;
    if (capturing) capture_result = audio_dsp_trial(capture_rung);
    int capture_stop = capture_result || result ? 0 : audio_dsp_quiesce();
    if (capturing) capture_rung(20, capture_stop);
    if (capturing && !capture_result && !capture_stop) capture_result = audio_dsp_trial_stereo();
    int stop = dsp_stop();
    audio_dsp_release();
    if (capturing) capture_rung(21, stop ? stop : capture_result ? 0 : dsp_link_error());
    if (!result) result = dsp_link_error();
    if (powered) dsp_log("D1 stop psc=%08lx banks=%08lx/%08lx retention=%08lx/%08lx\n",
                        (unsigned long)dsp_read(PSC + 0xa8), (unsigned long)dsp_read(AON + 0x144),
                        (unsigned long)dsp_read(AON + 0x148), (unsigned long)dsp_read(PSC + 0x16c),
                        (unsigned long)dsp_read(PSC + 0x174));
    rung(11, stop ? stop : step == 11 ? result : 0);
    int pattern = guarded ? guards(false) : 0;
    int capture = stop_fault ? stop : alone ? alone() : -ENODEV;     /* no Alone after an unverified stop */
    dsp_log("D1 fallback guards=%d alone=%d samples=%u\n", pattern, capture, capture ? 0 : 160);
    if (step == 11 && !result && !stop) rung(12, pattern ? pattern : capture);
    if (capturing || capture_result) capture_rung(22, pattern ? pattern : capture);
    diagnostics = false;
    int failure = result ? result : capture_result ? capture_result : capture_stop ? capture_stop :
                  stop ? stop : pattern ? pattern : capture;
    audio_dsp_qualify(failure);
}
#else
static void trial_words_b(void)
{
    uint32_t aon148 = dsp_read(AON + 0x148), psc180 = dsp_read(PSC + 0x180), da[2];
    char slp[3] = "--", rsc[18] = "--";
    if (sleep_ram_accessible(aon148, psc180))
        snprintf(slp, sizeof slp, "%02x", (unsigned)dsp_read_byte(SLEEP_REQUEST));
    if (dsp_link_trial_das(da))
        snprintf(rsc, sizeof rsc, "%08lx/%08lx", (unsigned long)da[0], (unsigned long)da[1]);
    dsp_log("words b cmu1b8=%08lx cmu1bc=%08lx cmu1c0=%08lx cmu284=%08lx aonc8=%08lx"
            " aon90=%08lx aon94=%08lx aon148=%08lx psca8=%08lx psc180=%08lx psc16c=%08lx psc174=%08lx slp=%s rsc=%s\n",
            (unsigned long)dsp_read(CMU + 0x1b8), (unsigned long)dsp_read(CMU + 0x1bc),
            (unsigned long)dsp_read(CMU + 0x1c0), (unsigned long)dsp_read(CMU + 0x284),
            (unsigned long)dsp_read(AON + 0xc8), (unsigned long)dsp_read(AON + 0x90),
            (unsigned long)dsp_read(AON + 0x94), (unsigned long)aon148, (unsigned long)dsp_read(PSC + 0xa8),
            (unsigned long)psc180, (unsigned long)dsp_read(PSC + 0x16c), (unsigned long)dsp_read(PSC + 0x174), slp, rsc);
}

static void trial_words_c(void)
{
    char bt[DSP_TRIAL_LINE_SIZE - sizeof "words c " + 1];
    size_t length = bt_trial_words(bt, sizeof bt);
    if (length >= sizeof bt) length = sizeof bt - 1;
    dsp_log("words c %.*s\n", (int)length, bt);
}

static void trial_watch(void)
{
    unsigned flags = dsp_lock();
    uint32_t sleeps = trial.sleeps;
    uint32_t woken = wakes;
    uint32_t elapsed = sleeps ? boot_time_ms() - sleep_samples[0].ms : 0;
    dsp_unlock(flags);
    dsp_log("watch t=%lu cmu1e0=%08lx cmu194=%08lx cmu90=%08lx psca8=%08lx psc168=%08lx"
            " psc16c=%08lx psc174=%08lx aon148=%08lx wdt=%08lx tick=%08lx p7=%u p12=%u p78=%u n78=%lu n7=%lu\n",
            (unsigned long)elapsed, (unsigned long)dsp_read(CMU + 0x1e0),
            (unsigned long)dsp_read(CMU + 0x194), (unsigned long)dsp_read(CMU + 0x90),
            (unsigned long)dsp_read(PSC + 0xa8), (unsigned long)dsp_read(PSC + 0x168),
            (unsigned long)dsp_read(PSC + 0x16c), (unsigned long)dsp_read(PSC + 0x174),
            (unsigned long)dsp_read(AON + 0x148), (unsigned long)dsp_read(M55_WDT_VALUE),
            (unsigned long)dsp_read(AON + 0x50),
            (unsigned)dsp_irq_pending(DSP_WAKE),
            (unsigned)dsp_irq_pending(DSP_WATCHDOG), (unsigned)dsp_irq_pending(DSP_SLEEP), (unsigned long)sleeps,
            (unsigned long)woken);
    trial_words_c();
}

static void trial_watch_for(unsigned seconds)
{
    for (unsigned sample = 0; sample < seconds * 2; sample++) {
        io_sleep_ms(500);
        trial_sleep_lines();
        trial_watch();
    }
}

static void trial_hold_and_probes(void)
{
    static const struct { const char *name; uint32_t address; } probes[] = {
        {"slp", SLEEP_REQUEST}, {"tunnel", DSP_TUNNEL_SLOT}, {"control", DSP_CONTROL_FIRST},
        {"dram", DSP_BUS_DRAM_FIRST}, {"ics", DSP_ICS_FIRST},
    };  /* the guarded two before ICS: ICS is read as the stock reads it, unguarded, and is unproven in this state */

    /* What the HiFi4 registered as its wake sources before WAITI (stock DSP image, +0xe6525..+0xe6540). */
    dsp_log("dsp wake masks m0=%08lx m1=%08lx m2=%08lx m3=%08lx\n", (unsigned long)dsp_read(CMU + 0x154),
            (unsigned long)dsp_read(CMU + 0x158), (unsigned long)dsp_read(CMU + 0x15c),
            (unsigned long)dsp_read(CMU + 0x220));
    dsp_log("hold begin seconds=15\n");
    trial_watch_for(15);
    dsp_log("hold end\n");
    for (unsigned i = 0; i < sizeof probes / sizeof *probes; i++) {
        uint32_t address = probes[i].address;
        bool byte = address == SLEEP_REQUEST;
        if (byte && !sleep_ram_accessible(dsp_read(AON + 0x148), dsp_read(PSC + 0x180))) {
            dsp_log("probe slp skipped\n");
            continue;
        }
        if (address == DSP_ICS_FIRST) {
            uint32_t cmu = dsp_read(CMU + 0x1e0);
            uint8_t slp = dsp_read_byte(SLEEP_REQUEST);
            dsp_log("probe ics addr=23c1d000 begin cmu1e0=%08lx slp=%02x\n", (unsigned long)cmu, slp);
        } else {
            dsp_log("probe %s addr=%08lx begin\n", probes[i].name, (unsigned long)address);
        }
        io_sleep_ms(300);
        bool tcm = dsp_is_tcm(address, 4);
        unsigned flags;
        if (tcm && !dsp_tcm_begin(&flags)) {
            dsp_tcm_denied(DSP_TCM_DIAG);
            dsp_log("probe %s asleep\n", probes[i].name);
            continue;
        }
        uint32_t value, cmu = 0;
        uint8_t slp = 0;
        if (address == DSP_ICS_FIRST) {
            /* The HiFi4's state at the load itself, so that a load that returns says in which state it returned.
             * With our interrupts masked a HiFi4 that sleeps here stays asleep until after the load: its clock
             * controls are cleared only by our IRQ 7 handler. */
            flags = dsp_lock();
            cmu = dsp_read(CMU + 0x1e0);
            slp = dsp_read_byte(SLEEP_REQUEST);
            value = *(const volatile uint32_t *)dsp_memory(address);
            dsp_unlock(flags);
        } else {
            value = byte ? dsp_read_byte(address) : *(const volatile uint32_t *)dsp_memory(address);
            if (tcm) dsp_tcm_end(flags);
        }
        dsp_log("probe %s ok value=%0*lx\n", probes[i].name, byte ? 2 : 8, (unsigned long)value);
        if (address == DSP_ICS_FIRST)
            dsp_log("probe ics state cmu1e0=%08lx slp=%02x\n", (unsigned long)cmu, slp);
    }
    dsp_log("probes end\n");
}

static void trial_words_d(void)
{
    uint32_t counts[DSP_TCM_SITES];
    uint32_t total = dsp_tcm_counts(counts);
    dsp_log("words d tcm denied=%lu rx=%lu ret=%lu launch=%lu fifo=%lu diag=%lu\n",
            (unsigned long)total, (unsigned long)counts[DSP_TCM_RX], (unsigned long)counts[DSP_TCM_RETURN],
            (unsigned long)counts[DSP_TCM_LAUNCH], (unsigned long)counts[DSP_TCM_FIFO],
            (unsigned long)counts[DSP_TCM_DIAG]);
}

static void trial_words(void)
{
    unsigned flags = dsp_lock();
    uint32_t sleeps = trial.sleeps;
    dsp_unlock(flags);
    dsp_log("words a cmu20=%08lx cmu90=%08lx cmu94=%08lx cmu9c=%08lx cmu1e0=%08lx cmu1e8=%08lx cmu194=%08lx cmu1a0=%08lx cmu1ac=%08lx irq78=%lu\n",
            (unsigned long)dsp_read(CMU + 0x20), (unsigned long)dsp_read(CMU + 0x90),
            (unsigned long)dsp_read(CMU + 0x94), (unsigned long)dsp_read(CMU + 0x9c),
            (unsigned long)dsp_read(CMU + 0x1e0), (unsigned long)dsp_read(CMU + 0x1e8),
            (unsigned long)dsp_read(CMU + 0x194), (unsigned long)dsp_read(CMU + 0x1a0),
            (unsigned long)dsp_read(CMU + 0x1ac), (unsigned long)sleeps);
    trial_words_b();
    trial_words_c();
    trial_words_d();
}

static void trial_begin(const char *kind, unsigned width, unsigned step, unsigned *last)
{
    unsigned flags = dsp_lock();
    *last = step;
    dsp_unlock(flags);
    dsp_log("%s=%0*u begin\n", kind, width, step);
    io_sleep_ms(300);
}

static void trial_end(const char *kind, unsigned width, unsigned step, int result, const char *reason)
{
    dsp_log("%s=%0*u result=%s errno=%d ms=%lu\n", kind, width, step, reason ? reason : dsp_reason(result),
            result == NONE_SEEN ? 0 : result, (unsigned long)(boot_time_ms() - began));
    trial_words();
    io_sleep_ms(2000);
    dsp_log("beat\n");
    trial_sleep_lines();
}

static int ladder_rung(unsigned step)
{
    int result;
    switch (step) {
    case 1:
        if (boot_stuck()) return -EPERM;
        begin();
        needs_stop = true;
        result = windows_fit() ? guards(true) : -EBADMSG;
        return result ? result : guards(false);
    case 2: return check_image();
    case 3: return copy_image(reusable);
    case 4:
        result = audio_dsp_stage();
        capture_rung(0, result);
        return result ? result : power_up();
    case 5: return launch();
    case 6: return wait_for(dsp_link_resource, 10010, 10);
    case 7: return dsp_link_start();
    case 8: return wait_for(smf_bound, 1000, 5);
    case 9: return wait_for(smf_ready, 1000, 5);
    case 10:
        result = wait_for(smf_message, 1000, 5);
        return result == -ETIMEDOUT ? NONE_SEEN : result;
    default: return -EINVAL;
    }
}

static int trial_ladder(void)
{
    int result = 0;
    if (dsp_trial_skip_sysfreq()) dsp_log("D2 sysfreq hold skipped\n");
    else result = clock_hold();
    if (result) return result;

    trial_set_no_wfi(true);
    trial_words();
    for (unsigned step = 1; step <= 10; step++) {
        if (step == 5) trial_words_b();
        trial_begin("rung", 2, step, &trial.rung);
        result = dsp_link_error();
        if (!result || step == 1) result = ladder_rung(step);
        if (result >= 0 && dsp_link_error()) result = dsp_link_error();
        if (released && (result < 0 || step == 6 || step == 9)) snapshot(step);
        trial_end("rung", 2, step, result, NULL);
        unsigned flags = dsp_lock();
        bool seen_sleep = trial.sleeps != 0;
        dsp_unlock(flags);
        if (seen_sleep && !hold_ran) {
            hold_ran = true;
            trial_hold_and_probes();
        }
        if (result < 0) break;
    }
    if (!hold_ran) dsp_log("hold skipped no sleep irq\n");
    if (result >= 0) result = dsp_link_error();
    /* The worker stops on a failed sleep exchange. Other ladder failures stay available for diagnosis. */
    if (result && !(sleep_failed && !stopped))
        clock_release(needs_stop && powered ? dsp_reason(result) : NULL);
    return result;
}

static void trial_stop_part(unsigned part, bool begin, int result, const char *fault)
{
    if (begin) trial_begin("stop", 1, part, &trial.part);
    else trial_end("stop", 1, part, result, fault);
}

int dsp_stop(void) { return stop_sequence(trial_stop_part); }

/* Keep the APC1 writes identifiable in the linked-image audit. */
static __attribute__((noinline)) int trial_banks24(void)
{
    dsp_log("banks24 begin\n");
    io_sleep_ms(300);
    /* Firmware 207's banks(false), restricted to the APC1 group. */
    const uint32_t lower = 0x0000ff00;
    unsigned flags = dsp_lock();
    bool locked = take(IOMUX_LOCK);
    if (locked) {
        change(AON + 0x94, lower | lower << 16, lower << 16);
        change(PSC + 0x16c, 0, 0x20002000);
        change(AON + 0x90, lower, lower << 16);
        change(PSC + 0x174, 0, 1u << 3);
        dsp_write(IOMUX_LOCK, 1);
        dsp_barrier();
    }
    dsp_unlock(flags);

    int result = locked ? 0 : -ETIMEDOUT;
    dsp_log("banks24 result=%s errno=%d ms=%lu\n", locked ? "ok" : "iomux-semaphore", result,
            (unsigned long)(boot_time_ms() - began));
    trial_words();
    for (unsigned beat = 0; beat < 5; beat++) {
        io_sleep_ms(2000);
        if (beat) trial_words_c();
        dsp_log("beat\n");
    }
    return result;
}

static int trial_wfi(unsigned seconds)
{
    dsp_log("wfi begin seconds=%u\n", seconds);
    trial_set_no_wfi(false);
    trial_watch_for(seconds);
    trial_set_no_wfi(true);
    return 0;
}

static void trial_sleep_stop(int fault)
{
    dsp_log("sleep exchange fault=%s errno=%d\n", dsp_reason(fault), fault);
    stop_sequence(NULL);
    if (!dsp_stop_fault()) {
        audio_dsp_trial_stopped();
        released = false;
    }
}

void dsp_trial_run(void)
{
    unsigned flags = dsp_lock();
    streaming = true;
    if (!command.queued) {
        bool close = sleep_failed && !stopped;
        if (close) trial_state = STOP;
        dsp_unlock(flags);
        int priority = dsp_priority(DSP_COLD_PRIORITY);
        trial_sleep_lines();
        int fault = dsp_link_error();
        if (close) trial_sleep_stop(fault);
        dsp_priority_restore(priority);
        flags = dsp_lock();
        if (close) {
            needs_stop = trial.up = false;
            trial.error = fault;
            trial_state = DOWN;
        }
        streaming = false;
        dsp_unlock(flags);
        return;
    }
    enum dsp_trial_step step = command.step;
    enum trial_state previous = command.previous;
    unsigned seconds = command.seconds;
    unsigned channels = command.channels;
    enum audio_pickup pickup = command.around ? AUDIO_AROUND : AUDIO_AHEAD;
    uint32_t request = command.request;
    command.queued = false;
    if (step == DSP_TRIAL_LADDER) trial.rung = trial.part = 0;
    dsp_unlock(flags);

    int priority = dsp_priority(DSP_COLD_PRIORITY);
    began = boot_time_ms();
    diagnostics = true;
    int result;
    switch (step) {
    case DSP_TRIAL_LADDER: result = trial_ladder(); break;
    case DSP_TRIAL_STOP: result = dsp_stop(); break;
    case DSP_TRIAL_CAPTURE: result = audio_dsp_capture_trial(seconds, capture_rung); break;
    case DSP_TRIAL_BANKS24: result = trial_banks24(); break;
    case DSP_TRIAL_WFI: result = trial_wfi(seconds); break;
    case DSP_TRIAL_SERVE: result = audio_dsp_serve_trial(seconds, channels, pickup, capture_rung); break;
    default: result = -EINVAL; break;
    }
    bool closed_on_sleep = sleep_failed && !stopped;
    if (closed_on_sleep) {
        int fault = dsp_link_error();
        if (step != DSP_TRIAL_SERVE || !result) {
            result = fault;
            if (step == DSP_TRIAL_SERVE) audio_dsp_serve_error(result);
        }
        trial_sleep_stop(fault);
    }
    if (step == DSP_TRIAL_STOP && !dsp_stop_fault()) {
        audio_dsp_trial_stopped();
        released = false;
    }
    const char *name = trial_commands[step];
    const char *count_name = step == DSP_TRIAL_LADDER ? " rungs=" : step == DSP_TRIAL_STOP ? " parts=" : "";
    unsigned count = step == DSP_TRIAL_LADDER ? trial.rung : trial.part;
    const char *reason = dsp_reason(result);
    if (step == DSP_TRIAL_STOP && dsp_stop_fault()) reason = dsp_stop_fault();
    if (step == DSP_TRIAL_BANKS24 && result) reason = "iomux-semaphore";
    char line[DSP_TRIAL_LINE_SIZE];
    int length = snprintf(line, sizeof line, "%s done result=%s errno=%d ms=%lu", name, reason, result,
                          (unsigned long)(boot_time_ms() - began));
    if (*count_name) snprintf(line + length, sizeof line - length, "%s%u\n", count_name, count);
    else snprintf(line + length, sizeof line - length, "\n");
    trial_sleep_lines();
    if (step == DSP_TRIAL_LADDER) trial_words_d();
    log_write(line);
    trial_line(line, true, false);
    diagnostics = false;

    flags = dsp_lock();
    if (step == DSP_TRIAL_STOP || closed_on_sleep) {
        needs_stop = trial.up = false;
    } else if (step == DSP_TRIAL_LADDER) {
        trial.up = !result;
    }
    trial_state = step == DSP_TRIAL_BANKS24 ? previous : trial.up ? UP : DOWN;
    trial.request = request;
    trial.error = result;
    command.skip_sysfreq = false;
    dsp_unlock(flags);
    dsp_priority_restore(priority);
}
#endif
