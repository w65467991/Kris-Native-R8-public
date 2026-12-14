/* Boot of the RayNeo iO application processor (BEST1700, Cortex-M55): first instructions, watchdog, faults, reset,
   memory map, time, health and trial policy. Study, stock addresses and open points: docs/hw/boot.md.

   Rules this file exists for:
   - The watchdog runs before anything that can hang. Every fault, panic and timeout resets the chip.
   - What an image may do for good are five switches of the build, all off by default: write NAND, confirm itself, ask for
     recovery or rollback, charge, switch off. With all of them off it is a trial image.
   - A trial image that finds no way back to the old firmware is stuck. Then, and only then, it may also take a package and
     start the installer, and charge: boot_may().
   - An image that cannot confirm itself resets after BOOT_TRIAL_SECONDS. With the validation block at PEND, any reset
     brings the old firmware back. It does not trust that the block says so: if it does not, it asks for the old firmware
     before NuttX starts. That and taking the request back for an installation are the only NOR writes it can do. */
#ifndef RAYNEO_BSP_BOOT_H
#define RAYNEO_BSP_BOOT_H

/* ---- profile: set by build_nuttx.py, defaults here -------------------------------------------------- */

#ifndef STORAGE_WRITES
#  define STORAGE_WRITES 0              /* --nand-writes: bsp/storage.c can program and erase, for staging a package */
#endif
#ifndef BOOT_ALLOW_CONFIRM
#  define BOOT_ALLOW_CONFIRM 0          /* --confirm: boot_confirm() exists */
#endif
#ifndef BOOT_ALLOW_RECOVERY
#  define BOOT_ALLOW_RECOVERY 0         /* --recovery: boot_enter_installer() works, boot_request_rollback() exists */
#endif
#ifndef DEEP_SLEEP
#  define DEEP_SLEEP 0                  /* --deep-sleep: tickless, and the processor sleeps the stock's way (bsp/sleep.c) */
#endif
#ifndef DEEP_SLEEP_TEST
#  define DEEP_SLEEP_TEST 0             /* --sleep-test: the test of the backstops (bsp/sleep.h) */
#endif
#ifndef CHARGE_WRITES
#  define CHARGE_WRITES 0               /* --charge-writes: an image that stays charges the cells (bsp/charge.c). A trial needs no switch: it charges only when stuck */
#endif
#ifndef POWER_OFF
#  define POWER_OFF 0                   /* --power-off: power_off(), and the cells are cut off when empty */
#endif
#ifdef BOOT_TRIAL
#  error BOOT_TRIAL follows from the switches
#endif
#define BOOT_TRIAL (!BOOT_ALLOW_CONFIRM)        /* cannot stay: ends by itself, and a reset brings the old firmware back */
#if CHARGE_WRITES && BOOT_TRIAL
#  error --charge-writes needs --confirm: a trial image charges only when it is stuck, and without a switch
#endif
#define BOOT_CODE(on) ((on) || BOOT_TRIAL)      /* for #if: is the code behind a switch in this image? boot_may() decides whether it runs */
#ifndef BOOT_ANALOG
#  define BOOT_ANALOG 1                 /* 0 = --no-analog: analog supply and radio trims stay as the second stage made them, not as the stock has them */
#endif
#ifndef BOOT_TRIAL_SECONDS
#  define BOOT_TRIAL_SECONDS 300
#endif
#ifndef BOOT_WATCHDOG_MS
#  define BOOT_WATCHDOG_MS 8000         /* first expiry. The second one, the hardware's own reset, comes after twice this */
#endif
#ifndef BOOT_TEST_HOOKS
#  define BOOT_TEST_HOOKS 0             /* emulator builds that hang or fault on request; the package builder refuses them */
#endif

/* ---- memory map of the AP --------------------------------------------------------------------------- */

#define BOOT_FLASH_BASE    0x10190000   /* cached XIP. 0x20000000 higher = uncached */
#define BOOT_FLASH_SIZE    0x009f0000   /* partition "ap" */
#define BOOT_RAM_BASE      0x20100000   /* DTCM the AP owns: 2 MB, no wait states, never cached */
#define BOOT_RAM_END       0x20300000
#define BOOT_HANDOVER      0x20100400   /* 256 bytes written by the loaders: keep */
#define BOOT_RAM_FIRST     0x20100500   /* .data, .bss, idle stack, heap from here ... */
#define BOOT_RAM_LAST      0x202e0000   /* ... to here */
#define BOOT_RECORD_BASE   0x202e0000   /* survives a reset: struct boot_record now, last */
#define BOOT_FAULT_STACK   0x202e1000   /* 4 KB, used by the fault handler only */
#define BOOT_LOG_BASE      0x202e2000   /* survives a reset: 16 KB of console text */
#define BOOT_LOG_SIZE      0x4000
#define BOOT_RAM_SPARE     0x202e6000   /* up to 0x202f0000: free. Above: the stack of the stage before us */
#define BOOT_ITCM_BASE     0x00100000   /* 1 MB; code that must run while NOR does not answer */
#define BOOT_ITCM_SIZE     0x00100000
#define BOOT_PSRAM_BASE    0x18000000   /* cached write-through: the AP's writes are in PSRAM after a DSB */
#if BSP_DSP
#  include "dsp_windows.h"
#  define BOOT_PSRAM_AP_END DSP_AP_PSRAM_END
#else
#  define BOOT_PSRAM_AP_END 0x1b600000
#endif
#define BOOT_PSRAM_UNCACHED 0x38000000  /* the same cells past the cache: use this for what another master writes */

#ifndef __ASSEMBLER__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "analog.h"

/* ---- health ------------------------------------------------------------------------------------------ */

/* Each of these threads says that it got through one round of its work. The watchdog is fed when all of them have
   done so since the last time, and from nowhere else: no timer, no idle loop. So one of them hanging, dying or
   starving resets the chip after BOOT_WATCHDOG_MS. Call it at least once a second, and never from a helper. */
enum boot_part
{
  BOOT_PART_UI,                         /* the loop that draws */
  BOOT_PART_INPUT,                      /* the loop that takes crown events */
  BOOT_PART_LINK,                       /* the Bluetooth receive loop, also while the radio is not up */
  BOOT_PARTS
};
void boot_alive(enum boot_part part);
void boot_tick(void);                   /* for the system tick only: ends a trial in time. Feeds nothing */

/* Start-up steps in order. Each one feeds the watchdog once, going back or repeating does not. */
enum boot_stage
{
  BOOT_STAGE_ENTRY = 1,                 /* first C code */
  BOOT_STAGE_MEMORY,                    /* caches, MPU */
  BOOT_STAGE_KERNEL,                    /* .data, .bss ready, NuttX starts */
  BOOT_STAGE_MAIN,                      /* our first thread */
  BOOT_STAGE_BOARD,                     /* board drivers up */
  BOOT_STAGE_DISPLAY,                   /* first picture sent */
  BOOT_STAGE_LINK,                      /* radio up or given up */
  BOOT_STAGE_HEALTHY                    /* every boot_part seen once; set by boot_alive */
};
void boot_stage(enum boot_stage stage);

/* ---- end of a run ------------------------------------------------------------------------------------ */

enum boot_reason
{
  BOOT_RAN = 0,                         /* no word: power cut, hardware watchdog, or it is still running */
  BOOT_RESTART,                         /* boot_reset() from outside this file */
  BOOT_TRIAL_OVER,
  BOOT_WATCHDOG,                        /* first expiry of the watchdog, taken as an interrupt */
  BOOT_FAULT,
  BOOT_PANIC,                           /* NuttX assertion */
  BOOT_RECOVERY,                        /* boot_commit.c */
  BOOT_ROLLBACK
};

/* Records the reason and resets the chip the way the stock does. Never writes NOR or NAND. */
void boot_reset(enum boot_reason reason) __attribute__((noreturn));
#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
/* From an accepted phone request. The Bluetooth thread watches for 90 s of silence. */
void trial_link_watch_arm(void);
#endif
void boot_panic(const char *file, int line, const char *text, uintptr_t caller) __attribute__((noreturn));

/* Is PSRAM still good, now that the glasses are warm? analog.c has set it up cold, and at another supply than the second stage. Takes some ms; call it from one
   thread below all others. If it is not, the run ends: on trial that is the way back to the old firmware, and an image that stays leaves the set-up out next time. */
void boot_memory_check(void);

/* What is left in RAM about a run. Lives at BOOT_RECORD_BASE, the one before at +sizeof. Survives a chip reset and the
   recovery image (the recovery uses SRAM up to 0x201b7ae4 and its stack; LIKELY on the glasses, seen in the emulator). */
#define BOOT_RECORD_MAGIC 0x52384252u   /* 'R8BR' */
struct boot_record
{
  uint32_t magic, version, boots;
  uint32_t build;                       /* CRC-32 of the build text */
  uint32_t stage, reason;
  uint32_t entry_slow, end_slow;        /* slow counter, 16384 Hz */
  uint32_t seen;                        /* boot_part bits since the last feed: who was missing */
  uint32_t feeds;
  /* state found at the first instruction */
  uint32_t entry_sp, entry_control, entry_vtor, entry_ccr, entry_mode, entry_gate, entry_cpuid, entry_mpu;
  uint32_t flag_magic, flag_state, flag_attempts;       /* validation block in NOR */
  uint32_t tcm[4];                                      /* RAM bank assignment, 0x400800dc, e0, 17c, 198 */
  uint32_t counters;                    /* ticks of the fast counter in 32 slow ticks: about 11719 */
  uint32_t mpu_missing;                 /* regions the MPU had no room for */
  /* fault */
  uint32_t ipsr, exc_return, sp, frame[8], r4_r11[8];
  uint32_t cfsr, hfsr, mmfar, bfar;
  /* panic */
  uint32_t line, caller;
  char file[32], text[48];
  uint32_t entry_fast[2];               /* fast counter at entry */
  uint32_t core;                        /* processor cycles in the same time as `counters`: core clock = 6 MHz * core / counters */
  uint32_t rescues;                     /* requests for the rollback in a row, because this was no trial */
  uint32_t rescue_result;               /* of the last one: 0 or a negative errno */
  uint32_t stuck;                       /* see boot_stuck() */
  uint32_t notes[4];                    /* boot_note() */
  uint32_t entry_pins[3];               /* registers 0x40089000, 0x40089004, 0x40086018 at entry: did the reset leave the pixel supply on? (pin 0x2b) */
  uint32_t pending;                     /* starts in a row on a trial that the second stage does not count as we know it: boot_guard() */
  struct analog_boot analog;            /* what analog_boot() found and set */
  uint32_t analog_skipped;              /* starts in a row that left it out, because it had not ended well; `analog` is of the last one with it */
  uint32_t analog_counters, analog_core;        /* `counters` and `core` once more, behind it */
  uint32_t memory_checks, memory_wrong, memory_at;      /* boot_memory_check(): how often, how many words of PSRAM were not what had been written, the first one's address */
};

/* In which state the analog side was in that run. Nobody may judge the radio by a run that does not say "stock". */
static inline const char *boot_analog_state(const struct boot_record *r)
{
  if (r->analog_skipped) return "skipped";              /* the run before it had not got through it */
  if (!r->analog.result && !r->analog.stage && !r->analog.intact) return "none";        /* --no-analog, or the run ended before it */
  if (!r->analog.result || r->analog.result == ANALOG_WARM) return "stock";
  return r->analog.result == ANALOG_RUNNING ? "running" : r->analog.intact ? "undone" : "broken";        /* as the second stage left it, or in between */
}
const struct boot_record *boot_last(void);      /* the previous run, or NULL */
const struct boot_record *boot_now(void);

/* Facts about the hardware that should be there after a reset, in the record. */
enum boot_note
{
  BOOT_NOTE_PMU,                        /* registers 0 and 1 of the PMU: 18f0 << 16 | 0650 */
  BOOT_NOTE_NOR_REMAP,                  /* 0x401900B0 at the entry: bit 1 = NOR address remap of the recovery slots, which the stock 1.0.7.22 switches off (stock-1.0.7.22-diff.md item 2) */
  BOOT_NOTE_SLEEP_TEST,                 /* --sleep-test: the test of the backstops, bsp/sleep.h */
  BOOT_NOTE_SLEEP,                      /* --deep-sleep: on or not, since when, how many deep sleeps; or RAM lost or the PSRAM DLL moved,
                                           which stops it for the run (bsp/sleep.h). One word: notes[] has room for four */
  BOOT_NOTES
};
void boot_note(enum boot_note which, uint32_t value);

/* ---- trial ------------------------------------------------------------------------------------------- */

const char *boot_source(void);                  /* the commit this was built from, or TREE, ALTERED */
const char *boot_profile(void);                 /* "TRIAL 300S", or "+NAND-WRITES+CONFIRM+RECOVERY": the switches that are on */
unsigned boot_trial_left(void);                 /* seconds until the trial ends; 0 if this image may stay */

/* This image cannot confirm itself, was not on trial when it started, and its requests for the rollback led nowhere. It stays up
   and does not end by itself: show that, and keep Bluetooth reachable. */
bool boot_stuck(void);

/* The one gate at run time. `on` is the switch of the build for what the caller wants to do; a stuck image may do it without. Asked by
   whoever lifts the NAND's write protection, stages a package or charges. */
bool boot_may(bool on);

/* bsp/boot_commit.c. The end of an update: resets into the recovery, which installs what is staged in nand_data. A stuck image takes
   back its request for the rollback before, which the recovery would prefer. Returns only if this image may not. */
void boot_enter_installer(void);

/* bsp/boot_commit.c. Without its switch a function does not exist: the linker script refuses an image that holds it and
   tests/boot/test_image.py looks for them, and for what they do, in the linked bytes. */
#if BOOT_ALLOW_CONFIRM
int boot_confirm(void);                                 /* state = idle. 0 or a negative errno. Interrupts off for ~0.3 s */
#endif
#if BOOT_ALLOW_RECOVERY
int boot_request_rollback(void);                        /* state = RBK!, then reset. Returns only on failure */
#endif

/* ---- time -------------------------------------------------------------------------------------------- */

/* From the 6 MHz counter, so right whatever the slow clock's true rate is. Safe from interrupts and before NuttX. */
uint64_t boot_time_us(void);
uint32_t boot_time_ms(void);
void boot_time_slept(uint64_t us);              /* deep sleep (bsp/sleep.c): time the 6 MHz counter did not see, from the slow one */
#if DEEP_SLEEP_TEST
bool boot_sleep_test_watchdog(void);            /* --sleep-test only, from the test sleep with interrupts held: the watchdog's first expiry
                                                   woke it. Takes that expiry back and starts the count anew, so that the run goes on and
                                                   tells it over the link (bsp/sleep.c). False if it had not expired */
#endif
void boot_delay_us(uint32_t microseconds);
uint32_t boot_idle_ms(uint32_t *wakes);         /* how long the processor has slept since NuttX started, and how often it woke (board/chip) */

/* ---- memory attributes ------------------------------------------------------------------------------- */

/* The MPU map is fixed (boot.c). This asks whether a range already has the attribute a driver needs.
   RAM: normal memory, never cached. DEVICE: registers, in order, no speculation. */
enum boot_memory { BOOT_UNCACHED, BOOT_DEVICE, BOOT_WRITE_THROUGH };
bool boot_memory_is(uintptr_t start, size_t size, enum boot_memory kind);

/* ---- console ----------------------------------------------------------------------------------------- */

#define BOOT_LOG_MAGIC 0x52384c47u       /* 'R8LG' */
#define BOOT_LOG_TEXT (BOOT_LOG_SIZE - 8)

/* Also used in ITCM while NOR is changing clocks. The console sends the same text to UART0. */
static inline __attribute__((always_inline)) void boot_log_append(const char *text, size_t size)
{
  volatile uint32_t *log = (volatile uint32_t *)BOOT_LOG_BASE;
  uint32_t state;
#if defined(__arm__)
  __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(state) :: "memory");
#else
  state = 0;                            /* host tests: one thread, no interrupts */
#endif
  if (log[0] != BOOT_LOG_MAGIC)
    {
      log[0] = BOOT_LOG_MAGIC;
      log[1] = 0;
      for (unsigned i = 2; i < BOOT_LOG_SIZE / 4; i++) log[i] = 0;
    }
  for (size_t i = 0; i < size; i++)
    {
      uint32_t at = log[1]++;
      *(volatile char *)(uintptr_t)(BOOT_LOG_BASE + 8 + at % BOOT_LOG_TEXT) = text[i];
    }
#if defined(__arm__)
  __asm__ volatile("msr primask, %0" :: "r"(state) : "memory");
#else
  (void)state;
#endif
}

/* To UART0 and to the log in RAM that survives a reset. Never blocks for longer than a FIFO drains. */
void boot_write(const char *text);

/* The log in RAM, with what is left of earlier runs. *from counts the bytes ever written; it is moved up to the oldest one that is still
   there. Returns how many bytes were copied, 0 at the end. */
size_t boot_log_read(uint32_t *from, char *out, size_t size);

#endif /* __ASSEMBLER__ */
#endif
