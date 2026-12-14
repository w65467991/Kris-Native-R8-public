/* Deep sleep of the processor, the stock's way: docs/hw/power.md section 6, "Deep sleep as the stock does it".
 *
 * Only in an image built with build_nuttx.py --deep-sleep (DEEP_SLEEP=1). The idle loop calls sleep_deep() with interrupts held; it
 * sleeps deeply when nobody holds it back and the next timer is far enough, otherwise it returns false and the idle loop waits with a
 * plain WFI as before. */
#ifndef BSP_SLEEP_H
#define BSP_SLEEP_H

#include <stdbool.h>
#include <stdint.h>

#ifndef DEEP_SLEEP
#  define DEEP_SLEEP 0
#endif
#ifndef DEEP_SLEEP_TEST
#  define DEEP_SLEEP_TEST 0             /* --sleep-test: the first deep sleep tests the backstops, below */
#endif

/* Who keeps the processor out of deep sleep while something of theirs runs on its clocks: a bit each. A plain WFI still happens. */
enum sleep_hold
{
    SLEEP_SCREEN = 1u << 0,             /* panel and its frame transfer: display_power() */
    SLEEP_AUDIO = 1u << 1,              /* microphones or the codec running */
    SLEEP_STORAGE = 1u << 2,            /* NAND controller and its DMA */
    SLEEP_OTHER = 1u << 3,              /* tests */
#if BSP_DSP
    SLEEP_DSP = 1u << 4,                /* D1 keeps the AP interface awake until the DSP is reset */
#endif
};
#if DEEP_SLEEP && !defined(BSP_HOST)
void sleep_hold(unsigned who, bool hold);       /* from threads; nests not: one bit is one owner */
#elif defined(BSP_TEST)
__attribute__((weak)) unsigned sleep_held;      /* host tests: who holds now (tests/audio/test_sound.c) */
static inline void sleep_hold(unsigned who, bool hold) { sleep_held = hold ? sleep_held | who : sleep_held & ~who; }
#else
static inline void sleep_hold(unsigned who, bool hold) { (void)who, (void)hold; }
#endif

enum sleep_refusal
{
    SLEEP_HELD,                         /* a bit of enum sleep_hold */
    SLEEP_RADIO,                        /* bt_idle(): something under way with the radio core */
    SLEEP_STARTING,                     /* before every part of the start reported */
    SLEEP_SOON,                         /* the next timer is too close */
    SLEEP_BUSY,                         /* the stock's checks: low-power clock switch, DMA, serial output, a pending interrupt */
    SLEEP_BUS,                          /* the PMU's bus was taken by another processor */
    SLEEP_PSRAM,                        /* its controller did not reach power-down: undone */
    SLEEP_OFF,                          /* switched off for this run, see struct sleep_status */
    SLEEP_REFUSALS
};

struct sleep_status
{
    uint32_t deep;                      /* deep sleeps */
    uint32_t refused[SLEEP_REFUSALS];
    uint64_t deep_us;                   /* time in them, by the slow counter */
    uint64_t lost_us;                   /* of that, what the 6 MHz counter did not see and boot_time_us() was given */
    uint32_t back;                      /* times the 6 MHz counter went back over a sleep: then the slow count alone */
    bool off;                           /* deep sleep switched off for this run: RAM or the PSRAM DLL did not come through */
    bool on;                            /* switched on (sleep_switch, or from the start in an image without --sleep-test) */
    uint32_t on_ms;                     /* boot_time_ms() when it was last switched on; deep, refused, deep_us and lost_us count from there */
    uint32_t psram_wake_us;             /* the last PSRAM wake-up: from the NOP command to the controller's done */
    uint32_t wake[4];                   /* the interrupt lines pending after the last wake-up */
    uint32_t test_wake[4];              /* the same of the test sleep (--sleep-test): bit 10 of [0] = watchdog, bit 27 of [1] = timer */
};
void sleep_status(struct sleep_status *out);

/* --sleep-test: the next deep sleep is the test of the backstops (below). 1 = armed, 0 = not a test image, or the test is done. From
 * the report's kind 7, which trial.py sends after it has met the image. */
int sleep_test_arm(void);

/* Deep sleep on (true) or off for the rest of the run; returns the state after the request. An image built with --sleep-test starts
 * with it off, and nothing in it switches it on by itself: only this, from the report's kind 7 {"deep_sleep":1}, and only after the
 * test sleep was woken by the watchdog (a backstop that counts). Other --deep-sleep images start with it on. Off is always granted.
 * Not after RAM or the PSRAM DLL failed to come through a deep sleep (sleep_status().off). */
bool sleep_switch(bool on);

/* From up_idle() only, interrupts held by PRIMASK. `left_us`: until the next alarm. True if it slept deeply; then the caller does
 * not wait any more. */
bool sleep_deep(uint32_t left_us);

/* ---- pure logic (host tests) ---- */

enum { SLEEP_MIN_US = 2000 };           /* less than this to the next timer: a plain WFI. The stock's limit is 124 us; its way back alone
                                           takes 1.3 ms (hal_cmu_lpu_sleep: 22 slow counts) */

/* Time the 6 MHz counter missed in a sleep: by the slow counter minus what the fast one saw (negative if it went back), never below 0.
 * `counters`: fast counts in 32 slow ones, as the record measures them at the start (nominal 11719); outside 11000..12500 the nominal. */
uint64_t sleep_lost_us(uint32_t slow_counts, int64_t fast_us, uint32_t counters);
bool sleep_dll_locked(uint16_t word);                   /* PSRAM PHY 0x5051: bits 0-5 count, 6 locked, 7 and 8 at an end */

/* An image built with --sleep-test tests the backstops once a run, with the first deep sleep after sleep_test_arm() (power.md, "First test
 * on the glasses"). The note it leaves in the record (boot_note(BOOT_NOTE_SLEEP_TEST)), also in the record report (kind 3): */
enum
{
    SLEEP_TEST_MS = 30000,
    SLEEP_TEST_ARMED = 0x53540000u,     /* 'ST' << 16: went to sleep with only the watchdog and the timer as wake-up. Still there after a reset:
                                           the watchdog's first expiry did not wake the core, its second one reset it */
    SLEEP_TEST_WOKEN = 0x53570000u,     /* 'SW' << 16 | seconds: woken, and the run goes on. About 8: by the watchdog's first expiry, which is then
                                           taken back (bit 15 set, wake[0] bit 10 in kind 5); about 30: by the timer, the watchdog stood still */
    SLEEP_TEST_BY_WATCHDOG = 0x8000u,
    /* BOOT_NOTE_SLEEP, the deep sleep of this run in one word that survives a reset (report kind 3 "sleep"): bits 31..24 the state,
       23..12 the seconds from the start to when it was last switched on, 11..0 the deep sleeps since then in sixteens (at most 4095),
       or for R and L what failed. 0 = never on. */
    SLEEP_NOTE_ON = 'O',                /* on */
    SLEEP_NOTE_OFF = 'F',               /* on, then off again by request */
    SLEEP_RAM_LOST = 'R',               /* low bits: which canary (bit 0 .bss, bit 1 the spare RAM at the record); off for the rest of the run */
    SLEEP_DLL_MOVED = 'L',              /* low bits: before << 6 | after, the PSRAM DLL's count; off for the rest of the run */
};
#endif
