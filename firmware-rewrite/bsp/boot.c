/* Board start, health and trial policy. See boot.h for the rules and docs/hw/boot.md for where each register comes from. */
#include "boot.h"
#include "boot_private.h"
#if BSP_DSP
#include "dsp_identity.h"
#endif

#define TEXT2(x) #x
#define TEXT(x) TEXT2(x)

_Static_assert(offsetof(struct boot_record, ipsr) == REC_IPSR, "entry.S");
_Static_assert(offsetof(struct boot_record, exc_return) == REC_EXC_RETURN, "entry.S");
_Static_assert(offsetof(struct boot_record, sp) == REC_SP, "entry.S");
_Static_assert(offsetof(struct boot_record, r4_r11) == REC_R4, "entry.S");
_Static_assert(BOOT_RECORD_BASE + 2 * sizeof(struct boot_record) <= BOOT_HOOK, "two records and two words in 4 KB");
_Static_assert(BOOT_TRIAL == 0 || (BOOT_TRIAL_SECONDS >= 10 && BOOT_TRIAL_SECONDS <= 3600), "length of a trial");
_Static_assert(BOOT_WATCHDOG_MS >= 1000 && BOOT_WATCHDOG_MS <= 30000, "watchdog period");
_Static_assert(BOOT_PARTS < 32, "one bit each");

_Static_assert(BOOT_NOTES <= sizeof ((struct boot_record *)0)->notes / 4, "notes");
_Static_assert(sizeof(struct boot_record) == 0x268 && offsetof(struct boot_record, analog) == 0x158, "tests/boot/emulate.py, test_boot.py");

#define NOW  BOOT_NOW
#define LAST ((volatile struct boot_record *)(BOOT_RECORD_BASE + sizeof(struct boot_record)))
#define ALL_PARTS ((1u << BOOT_PARTS) - 1)
#define VERSION 6

#if BOOT_TRIAL
#  define ENDS " " TEXT(BOOT_TRIAL_SECONDS) "S"
#else
#  define ENDS ""
#endif
#if STORAGE_WRITES
#  define NAND "+NAND-WRITES"
#else
#  define NAND ""
#endif
#if BOOT_ALLOW_CONFIRM
#  define CONFIRM "+CONFIRM"
#else
#  define CONFIRM ""
#endif
#if BOOT_ALLOW_RECOVERY
#  define RECOVERY "+RECOVERY"
#else
#  define RECOVERY ""
#endif
#if CHARGE_WRITES
#  define CHARGE "+CHARGE-WRITES"
#else
#  define CHARGE ""
#endif
#if POWER_OFF
#  define OFF "+POWER-OFF"
#else
#  define OFF ""
#endif
#if STORAGE_WRITES || BOOT_ALLOW_CONFIRM || BOOT_ALLOW_RECOVERY || CHARGE_WRITES || POWER_OFF
#  define PROFILE_TEXT NAND CONFIRM RECOVERY CHARGE OFF ENDS
#else
#  define PROFILE_TEXT "TRIAL" ENDS
#endif

#ifndef BUILD_NUMBER                    /* build_nuttx.py --ble-revision: also in the name the phone sees, KRIS-NUTTX/201 */
#  define BUILD_NUMBER 0
#endif
#ifndef BUILD_SOURCE                    /* the commit, or a word that says that it is not one: build_nuttx.py --release */
#  define BUILD_SOURCE TREE
#endif

__attribute__((section(".rayneo_build"), used))
const char boot_build_text[] = "\nCHIP=best1700\nKERNEL=NUTTX\nPROFILE=" PROFILE_TEXT
#if BOOT_TEST_HOOKS
  " TEST-HOOKS"
#endif
  "\nWATCHDOG=" TEXT(BOOT_WATCHDOG_MS) "MS"
#if BOOT_ANALOG
  "\nANALOG=" TEXT(ANALOG_VERSION)
#else
  "\nANALOG=0"
#endif
  "\nBUILD=" TEXT(BUILD_NUMBER)
  "\nSOURCE=" TEXT(BUILD_SOURCE)
#if BSP_DSP
  "\nDSP=1"
#if BSP_DSP_TRIAL
  "\nDSP_TRIAL=1"
#endif
  "\nDSP_HOLD=" TEXT(DSP_HOLD_SECONDS)
  "\nDSP_WAKEUP=" DSP_WAKEUP_TEXT
  "\nDSP_UP=" DSP_UP_TEXT
#endif
#if BSP_BTH                             /* build_nuttx.py --bth (needs --dsp): bsp/board.c */
  "\nBTH=1"
#endif
#if DEEP_SLEEP                          /* build_nuttx.py --deep-sleep: bsp/sleep.c; tests/boot/test_image.py lets SLEEPDEEP through only with it */
  "\nSLEEP=DEEP"
#  if DEEP_SLEEP_TEST
  "-TEST"                               /* --sleep-test */
#  endif
#endif
#ifdef LENS_MOTION                      /* what the lens page announces to the phone (app_motion.c) */
  "\nLENS=" TEXT(LENS_REVISION) "\nMOTION=" TEXT(LENS_MOTION)
#endif
  "\n";

static inline uint32_t irq_off(void)
{
  uint32_t state;
  __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(state)::"memory");
  return state;
}

static inline void irq_restore(uint32_t state) { __asm__ volatile("msr primask, %0" :: "r"(state) : "memory"); }
static inline void dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void isb(void) { __asm__ volatile("isb sy" ::: "memory"); }

/* ---- time -------------------------------------------------------------------------------------------- */

static uint64_t fast_counter(void)
{
  uint32_t high, low, again;
  do
    {
      high = REG(CMU_BASE + CMU_FAST_HIGH);
      low = REG(CMU_BASE + CMU_FAST_LOW);
      again = REG(CMU_BASE + CMU_FAST_HIGH);
    }
  while (high != again);
  return (uint64_t)high << 32 | low;
}

static uint64_t g_slept_us;                     /* boot_time_slept(); 0 without --deep-sleep */

uint64_t boot_time_us(void)                     /* signed, so that a counter that went back in a deep sleep can be made good by g_slept_us */
{
  return (uint64_t)((int64_t)(fast_counter() - ((uint64_t)NOW->entry_fast[1] << 32 | NOW->entry_fast[0])) / 6 + (int64_t)g_slept_us);
}

void boot_time_slept(uint64_t us)               /* with interrupts off */
{
  g_slept_us += us;
}

uint32_t boot_time_ms(void) { return (uint32_t)(boot_time_us() / 1000); }

void boot_delay_us(uint32_t microseconds)       /* hal_sys_timer_delay_us */
{
  while (microseconds)
    {
      uint32_t part = microseconds < 1000000 ? microseconds : 1000000, start = REG(CMU_BASE + CMU_FAST_LOW);
      while (REG(CMU_BASE + CMU_FAST_LOW) - start < part * 6 + 1) {}
      microseconds -= part;
    }
}

bool boot_stuck(void) { return NOW->stuck == BOOT_STUCK; }
bool boot_may(bool on) { return on || (BOOT_TRIAL && boot_stuck()); }

/* Either clock may end a trial; one of them standing still must not keep it alive. */
static bool trial_over(void)
{
#if BOOT_TRIAL
  return !boot_stuck() && (REG(AON_BASE + AON_SLOW) - NOW->entry_slow >= (uint32_t)BOOT_TRIAL_SECONDS * 16384u ||
                           boot_time_us() >= (uint64_t)BOOT_TRIAL_SECONDS * 1000000u);
#else
  return false;
#endif
}

unsigned boot_trial_left(void)
{
#if BOOT_TRIAL
  uint32_t seconds = boot_time_ms() / 1000;
  return !boot_stuck() && seconds < BOOT_TRIAL_SECONDS ? BOOT_TRIAL_SECONDS - seconds : 0;
#else
  return 0;
#endif
}

/* ---- health ------------------------------------------------------------------------------------------ */

/* The stock's feed is the same three writes (_wdt_load 0x105c13c0): a new LOAD restarts the count. */
static void count_from(uint32_t ticks)
{
  REG(WDT_BASE + WDT_LOCK) = WDT_UNLOCK;
  REG(WDT_BASE + WDT_LOAD) = ticks;
  REG(WDT_BASE + WDT_LOCK) = 1;
}

static void feed(void)
{
  if (trial_over()) return;             /* a trial that cannot reset itself ends here */
  count_from(WDT_TICKS);
  NOW->feeds++;
}

void boot_stage(enum boot_stage stage)
{
  uint32_t state = irq_off();
  if (stage > NOW->stage && stage <= BOOT_STAGE_HEALTHY)
    {
      NOW->stage = stage;
      feed();
    }
  irq_restore(state);
}

#if BOOT_TEST_HOOKS
static void hook(unsigned where, unsigned part);
#else
#  define hook(where, part) ((void)0)
#endif

void boot_alive(enum boot_part part)
{
  uint32_t state;
  if ((unsigned)part >= BOOT_PARTS) return;
  hook(1, part);
  state = irq_off();
  NOW->seen |= 1u << part;
  if (NOW->seen == ALL_PARTS)
    {
      NOW->seen = 0;
      NOW->stage = BOOT_STAGE_HEALTHY;
      feed();
    }
  irq_restore(state);
  if (trial_over()) boot_reset(BOOT_TRIAL_OVER);
}

void boot_tick(void)                            /* from the system tick */
{
  if (trial_over()) boot_reset(BOOT_TRIAL_OVER);
}

/* ---- console ----------------------------------------------------------------------------------------- */

#define LOG ((volatile uint32_t *)BOOT_LOG_BASE) /* magic, bytes ever written, then text */

size_t boot_log_read(uint32_t *from, char *out, size_t size)
{
  size_t count = 0;
  uint32_t state = irq_off(), end = LOG[0] == BOOT_LOG_MAGIC ? LOG[1] : 0;
  uint32_t oldest = end > BOOT_LOG_TEXT ? end - BOOT_LOG_TEXT : 0;
  if (*from < oldest) *from = oldest;
  if (*from > end) *from = end;
  for (; count < size && *from + count < end; count++)
    out[count] = *(volatile char *)(uintptr_t)(BOOT_LOG_BASE + 8 + (*from + count) % BOOT_LOG_TEXT);
  irq_restore(state);
  return count;
}

void boot_write(const char *text)
{
  bool sending = true;
  for (; *text; text++)
    {
      unsigned polls = 0;
      boot_log_append(text, 1);
      while (sending && REG(UART_BASE + 0x18) & 0x20)   /* transmit FIFO full: at 921600 baud a byte leaves in 11 us */
        sending = ++polls < 20000;                      /* no clock or a dead block: the log in RAM has it all */
      if (sending) REG(UART_BASE) = (uint8_t)*text;
    }
}

static void write_hex(const char *name, uint32_t value)
{
  char text[11];
  for (int i = 0; i < 8; i++, value <<= 4) text[i] = "0123456789abcdef"[value >> 28];
  text[8] = ' ';
  text[9] = 0;
  boot_write(name);
  boot_write(text);
}

/* Clock and reset of UART0 as hal_uart_open_internal 0x105beae0 gives them, in its order. The pads are left as the
   stage before us set them. Baud rate: 24 MHz / (16 * 1.625). */
static void console_init(void)
{
  REG(CMU_BASE + 0x10) = 0x4000;                /* module clock */
  (void)REG(CMU_BASE);
  dsb();
  REG(CMU_BASE + 0x08) = 0x800;                 /* bus clock */
  (void)REG(CMU_BASE);
  dsb();
  REG(CMU_BASE + 0x48) = 0x4000;                /* out of reset */
  (void)REG(CMU_BASE);
  dsb();
  REG(CMU_BASE + 0x40) = 0x800;
  (void)REG(CMU_BASE);
  dsb();
  REG(UART_BASE + 0x30) = 0;
  REG(UART_BASE + 0x38) = 0;
  REG(UART_BASE + 0x44) = 0xffffffff;
  REG(UART_BASE + 0x24) = 1;
  REG(UART_BASE + 0x28) = 0x28;
  REG(UART_BASE + 0x2c) = 0x70;                 /* 8 bits, FIFOs */
  REG(UART_BASE + 0x30) = 0x101;                /* transmitter only; the NuttX driver adds the receiver */
}

const char *boot_profile(void) { return PROFILE_TEXT; }
const char *boot_source(void) { return TEXT(BUILD_SOURCE); }

/* ---- record ------------------------------------------------------------------------------------------ */

const struct boot_record *boot_now(void) { return (const struct boot_record *)BOOT_RECORD_BASE; }

const struct boot_record *boot_last(void)
{
  return LAST->magic == BOOT_RECORD_MAGIC ? (const struct boot_record *)(uintptr_t)LAST : NULL;
}

static uint32_t crc32(const char *data, size_t size)
{
  uint32_t crc = 0xffffffff;
  while (size--)
    {
      crc ^= (uint8_t)*data++;
      for (int bit = 0; bit < 8; bit++) crc = crc >> 1 ^ (crc & 1 ? 0xedb88320u : 0);
    }
  return ~crc;
}

static void copy_text(volatile char *to, size_t size, const char *from)
{
  size_t i = 0;
  if (from)
    for (; i < size - 1 && from[i]; i++) to[i] = from[i];
  to[i] = 0;
}

/* How fast the slow clock and the processor really are. Bounded: if the slow clock stands still, so be it. */
static void clocks_measure(volatile uint32_t *counters, volatile uint32_t *cycles)
{
  uint32_t slow = REG(AON_BASE + AON_SLOW), fast, core;
  for (unsigned i = 0; i < 100000 && REG(AON_BASE + AON_SLOW) == slow; i++) {}
  slow = REG(AON_BASE + AON_SLOW);
  fast = REG(CMU_BASE + CMU_FAST_LOW);
  core = REG(0xe0001004);
  for (unsigned i = 0; i < 100000 && REG(AON_BASE + AON_SLOW) - slow < 32; i++) {}
  *counters = REG(CMU_BASE + CMU_FAST_LOW) - fast;
  *cycles = REG(0xe0001004) - core;
}

static void record_begin(uint32_t sp, uint32_t control, uint32_t vtor, uint32_t gate)
{
  uint32_t boots = 0, rescues = 0, pending = 0;
  uint64_t start = fast_counter();
  bool known = NOW->magic == BOOT_RECORD_MAGIC && NOW->version == VERSION;
  if (known)
    {
      boots = NOW->boots;
      rescues = NOW->rescues;
      pending = NOW->pending;
      for (size_t i = 0; i < sizeof(struct boot_record) / 4; i++) ((volatile uint32_t *)LAST)[i] = ((volatile uint32_t *)NOW)[i];
    }
  else LAST->magic = 0;
  for (size_t i = 0; i < sizeof(struct boot_record) / 4; i++) ((volatile uint32_t *)NOW)[i] = 0;
  NOW->magic = BOOT_RECORD_MAGIC;
  NOW->version = VERSION;
  NOW->boots = boots + 1;
  NOW->rescues = rescues;
  NOW->pending = pending;
  NOW->build = crc32(boot_build_text, sizeof boot_build_text - 1);
  NOW->entry_slow = REG(AON_BASE + AON_SLOW);
  NOW->entry_fast[0] = (uint32_t)start;
  NOW->entry_fast[1] = (uint32_t)(start >> 32);
  NOW->entry_sp = sp;
  NOW->entry_control = control;
  NOW->entry_vtor = vtor;
  NOW->entry_gate = gate;
  NOW->entry_ccr = REG(0xe000ed14);
  for (int i = 0; i < 3; i++) NOW->entry_pins[i] = REG(BOOT_PINS + 4 * i);
  NOW->entry_cpuid = REG(0xe000ed00);
  NOW->entry_mpu = REG(0xe000ed90);
  NOW->entry_mode = REG(AON_BASE + AON_BOOTMODE);
  {
    uint32_t remap = 0x401900b0;                /* only read, as the stock 1.0.7.22 reads it at every start (its 0x113890): is the remap ever on when we get the chip? */
    __asm__("" : "+r"(remap));                  /* the whole address in one register: no base of the NOR controller for other code (test_image.py test_nor) */
    NOW->notes[BOOT_NOTE_NOR_REMAP] = REG(remap);
  }
  NOW->flag_magic = REG(OTA_FLAG + FLAG_MAGIC);
  NOW->flag_state = REG(OTA_FLAG + FLAG_STATE);
  NOW->flag_attempts = REG(OTA_FLAG + FLAG_ATTEMPTS);
  NOW->tcm[0] = REG(AON_BASE + 0xdc);
  NOW->tcm[1] = REG(AON_BASE + 0xe0);
  NOW->tcm[2] = REG(AON_BASE + 0x17c);
  NOW->tcm[3] = REG(AON_BASE + 0x198);
  REG(0xe000edfc) |= 1u << 24;                  /* DEMCR.TRCENA, then the cycle counter */
  REG(0xe0001000) |= 1;
  clocks_measure(&NOW->counters, &NOW->core);
}

static const char *reason_text(uint32_t reason)
{
  static const char *const text[] = {"no word", "restart", "trial over", "watchdog", "fault", "panic", "recovery", "rollback"};
  return reason < sizeof text / sizeof *text ? text[reason] : "?";
}

static void report(void)
{
  boot_write("\r\nR8-BOOT: ");
  boot_write(boot_profile());
  boot_write(", ");
  boot_write(boot_source());
#if BOOT_TEST_HOOKS
  boot_write(" TEST-HOOKS");
#endif
  write_hex(" boot ", NOW->boots);
  write_hex("state ", NOW->flag_state);
  write_hex("attempts ", NOW->flag_attempts);
  write_hex("mode ", NOW->entry_mode);
  write_hex("clock ", NOW->counters);
  write_hex("core ", NOW->core);
  boot_write("pins ");
  for (int i = 0; i < 3; i++) write_hex("", NOW->entry_pins[i]);
  boot_write("\r\n");
  if (LAST->magic != BOOT_RECORD_MAGIC) return;
  boot_write("R8-BOOT: last run ended with: ");
  boot_write(reason_text(LAST->reason));
  write_hex(", stage ", LAST->stage);
  write_hex("missing ", ~LAST->seen & ALL_PARTS);
  if (LAST->reason == BOOT_FAULT || LAST->reason == BOOT_WATCHDOG)
    {
      write_hex("exception ", LAST->ipsr);
      write_hex("pc ", LAST->frame[6]);
      write_hex("lr ", LAST->frame[5]);
      write_hex("cfsr ", LAST->cfsr);
      write_hex("address ", LAST->cfsr & 0x8000 ? LAST->bfar : LAST->mmfar);
    }
  if (LAST->reason == BOOT_PANIC)
    {
      char text[49];
      for (size_t i = 0; i < sizeof text - 1; i++) text[i] = LAST->text[i];
      text[sizeof text - 1] = 0;
      boot_write(text);
      write_hex(" caller ", LAST->caller);
    }
  boot_write("\r\n");
}

/* ---- end of a run ------------------------------------------------------------------------------------ */

void boot_end(enum boot_reason reason)
{
  if (NOW->reason == BOOT_RAN)
    {
      NOW->reason = reason;
      NOW->end_slow = REG(AON_BASE + AON_SLOW);
      dsb();
    }
  boot_write("R8-BOOT: reset: ");
  boot_write(reason_text(reason));
  boot_write("\r\n");
}

/* hal_sw_bootmode_set / _clear: each write also clears the low four bits. */
void boot_mode_set(uint32_t set, uint32_t clear)
{
  if (set) REG(AON_BASE + AON_BOOTMODE) = (REG(AON_BASE + AON_BOOTMODE) | set) & ~0xfu;
  if (clear) REG(AON_BASE + AON_BOOTMODE) = REG(AON_BASE + AON_BOOTMODE) & ~clear & ~0xfu;
}

/* The pixel supply must not stay on while nobody drives the panel (bsp/display.h). display_emergency_off() is register writes and
   three waits of 1 ms that end by either of two clocks; it takes no lock and needs no display that was started. All the same it is the
   last thing that may go wrong: a fault in it goes straight to the reset, and the watchdog gives it 1/4 s per expiry. */
void display_emergency_off(void) __attribute__((weak));
#if DEEP_SLEEP_TEST
bool boot_sleep_test_watchdog(void)
{
  if (!(REG(WDT_BASE + 0x10) & 1)) return false;        /* RIS: not expired */
  REG(WDT_BASE + WDT_LOCK) = WDT_UNLOCK;
  REG(WDT_BASE + WDT_INTCLR) = 1;                       /* also reloads it */
  REG(WDT_BASE + WDT_LOCK) = 1;
  REG(0xe000e280) = 1u << WDT_IRQ;                      /* NVIC: no longer pending */
  dsb();
  count_from(WDT_TICKS);
  return true;
}
#endif

void boot_quiet(void)
{
  REG(BOOT_BUSY) = 1;
  count_from(WDT_HZ / 4);
  if (display_emergency_off) display_emergency_off();
}

void boot_note(enum boot_note which, uint32_t value)
{
  if (which < BOOT_NOTES) NOW->notes[which] = value;
}

static void __attribute__((noreturn)) restart(void)     /* system_reset 0x105c1d50 without the PMU part */
{
  boot_mode_set(BOOTMODE_REBOOT, NOW->pending ? 0 : BOOTMODE_RECOVERY);       /* set by boot_guard(), where the second stage would start us again */
  REG(BOOT_HANDOVER) = 0;                       /* reboot_param[0] */
  boot_reset_chip();
}

void boot_reset(enum boot_reason reason)
{
  (void)irq_off();
  boot_end(reason);
  boot_quiet();
  restart();
}

void boot_panic(const char *file, int line, const char *text, uintptr_t caller)
{
  (void)irq_off();
  if (NOW->reason == BOOT_RAN)
    {
      NOW->line = (uint32_t)line;
      NOW->caller = caller;
      copy_text(NOW->file, sizeof NOW->file, file);
      copy_text(NOW->text, sizeof NOW->text, text);
    }
  boot_reset(BOOT_PANIC);
}

/* From entry.S, on the fault stack, with r4-r11, IPSR, EXC_RETURN and the old stack pointer in the record. */
__attribute__((used, noreturn)) void boot_exception_record(void)
{
  uint32_t sp = NOW->sp;
  bool watchdog = NOW->ipsr == 2 || NOW->ipsr == 16 + WDT_IRQ;
  NOW->cfsr = REG(0xe000ed28);
  NOW->hfsr = REG(0xe000ed2c);
  NOW->mmfar = REG(0xe000ed34);
  NOW->bfar = REG(0xe000ed38);
  if ((sp & 3) == 0 && sp >= BOOT_RAM_FIRST && sp <= BOOT_RAM_END - 32)
    for (int i = 0; i < 8; i++) NOW->frame[i] = REG(sp + 4 * i);
  hook(2, 0);
  write_hex(watchdog ? "\r\nR8-BOOT: watchdog, pc " : "\r\nR8-BOOT: fault, pc ", NOW->frame[6]);
  write_hex("lr ", NOW->frame[5]);
  write_hex("exception ", NOW->ipsr);
  write_hex("cfsr ", NOW->cfsr);
  write_hex("missing ", ~NOW->seen & ALL_PARTS);
  boot_write("\r\n");
  boot_reset(watchdog ? BOOT_WATCHDOG : BOOT_FAULT);
}

/* ---- caches and MPU ---------------------------------------------------------------------------------- */

#define MAIR(a, b, c, d) ((uint32_t)(a) | (b) << 8 | (c) << 16 | (uint32_t)(d) << 24)
enum { WT = 0, NC = 1, DEV = 2, TCM = 3 };      /* indices into MAIR0 */
#define NOR_CONTROLLER 0x40190000
#define RO 4                                    /* privileged read only */
#define XN 1

/* Disjoint on purpose: Armv8-M faults on an access two regions claim. Outside of them the architecture's default map
   holds (PRIVDEFENA). The RAM the other cores share with us, the uncached windows and the radio's range lie where that
   map says "cached", so they are listed. */
static const struct { uint32_t base, last; uint8_t attribute, access; } regions[] =
{
  {0x10000000, 0x17ffffff, WT, RO},             /* NOR through the cache: code and constants */
#if BSP_DSP
  {BOOT_PSRAM_BASE, DSP_IMAGE_END - 1, WT, XN},  /* the DSP copy is written through, then checked through its NC alias */
#else
  {0x18000000, 0x1bffffff, WT, XN},             /* PSRAM */
#endif
  {0x20100000, 0x202fffff, TCM, XN},            /* our RAM */
  {0x20400000, 0x23ffffff, NC, XN},             /* RAM of the other cores, mailboxes at 0x23c00000 */
  {0x34000000, 0x37ffffff, NC, XN},             /* NAND page window */
#if BSP_DSP
  {BOOT_PSRAM_UNCACHED, DSP_IMAGE_END + DSP_PSRAM_ALIAS - 1, NC, XN},
#else
  {0x38000000, 0x3bffffff, NC, XN},             /* PSRAM past the cache */
#endif
  {0x60000000, 0x6cffffff, NC, XN},             /* the radio core's memory */
  {0x6d000000, 0x6fffffff, DEV, XN},            /* its registers */
#if BSP_DSP
  {DSP_IRAM_FIRST, DSP_IRAM_END - 1, NC, RO | XN}, /* the AP never writes DSP instructions in TCM */
#else
  {0x70000000, 0x7fffffff, NC, XN},
#endif
  {0x30000000, 0x33ffffff, NC, RO | XN},        /* NOR past the cache */
  {0x28000000, 0x2fffffff, NC, RO | XN},        /* NOR of the BTH core */
  {NOR_CONTROLLER, 0x40197fff, DEV, RO | XN},   /* a write to it is a fault, so a reset. boot_commit.c opens it for its one write */
  {0x50140000, 0x50147fff, DEV, RO | XN},       /* the same for the BTH core's NOR, which nobody writes */
  {0x00000000, 0x000fffff, NC, RO | XN},        /* null pointers */
  {0x20000000, 0x200fffff, NC, RO | XN},        /* not ours. The emulator has RAM there, the silicon may not */
  {0x20300000, 0x203fffff, NC, RO | XN},
};
#define REGIONS (sizeof regions / sizeof *regions)
_Static_assert(REGIONS <= 16, "the Cortex-M55 has at most 16");

bool boot_memory_is(uintptr_t start, size_t size, enum boot_memory kind)
{
  static const uint8_t wanted[] = {[BOOT_UNCACHED] = NC, [BOOT_DEVICE] = DEV, [BOOT_WRITE_THROUGH] = WT};
  for (size_t i = 0; i < REGIONS - NOW->mpu_missing; i++)
    if (start >= regions[i].base && start <= regions[i].last)
      return size && size - 1 <= regions[i].last - start && regions[i].attribute == wanted[kind];
  /* the default map has device memory from 0x40000000 to 0x5fffffff */
  return kind == BOOT_DEVICE && start >= 0x40000000 && start < 0x60000000 && size <= 0x60000000 - start;
}

void boot_nor_open(bool open)
{
  for (uint32_t i = 0; i < REGIONS; i++)
    if (regions[i].base == NOR_CONTROLLER)
      {
        REG(0xe000ed98) = i;
        REG(0xe000ed9c) = NOR_CONTROLLER | (open ? XN : RO | XN);
      }
  dsb();
  isb();
}

#if BSP_BTH
void boot_bth_nor_open(bool open)
{
  uint32_t flags = irq_off(), selected = REG(0xe000ed98);
  for (uint32_t i = 0; i < REGIONS; i++)
    if (regions[i].base == 0x50140000)
      {
        REG(0xe000ed98) = i;
        REG(0xe000ed9c) = regions[i].base | (open ? XN : RO | XN);
      }
  REG(0xe000ed98) = selected;
  dsb();
  isb();
  irq_restore(flags);
}
#endif

static void data_cache_empty(void)              /* clean and invalidate by set and way */
{
  uint32_t size, sets, ways, way_shift;
  REG(0xe000ed84) = 0;                          /* CSSELR: level 1, data */
  dsb();
  size = REG(0xe000ed80);                       /* CCSIDR */
  sets = (size >> 13 & 0x7fff) + 1;
  ways = (size >> 3 & 0x3ff) + 1;
  way_shift = ways > 1 ? (uint32_t)__builtin_clz(ways - 1) : 31;
  for (uint32_t set = 0; set < sets; set++)
    for (uint32_t way = 0; way < ways; way++) REG(0xe000ef74) = way << way_shift | set << ((size & 7) + 4);
  dsb();
  isb();
}

static void memory_init(void)
{
  uint32_t room = REG(0xe000ed90) >> 8 & 0xff, used = room < REGIONS ? room : REGIONS;

  /* The caches are on when we arrive, and the attributes are about to change under them. */
  dsb();
  REG(0xe000ed14) &= ~(1u << 16);               /* CCR.DC */
  dsb();
  isb();
  data_cache_empty();
  REG(0xe000ed14) &= ~(1u << 17);               /* CCR.IC */
  dsb();
  isb();
  REG(0xe000ef50) = 0;                          /* ICIALLU */
  dsb();
  isb();

  REG(0xe000ed94) = 0;                          /* MPU off */
  dsb();
  REG(0xe000edc0) = MAIR(0xaa, 0x44, 0x04, 0x44);
  for (uint32_t i = 0; i < room; i++)
    {
      REG(0xe000ed98) = i;
      if (i < used)
        {
          REG(0xe000ed9c) = regions[i].base | regions[i].access;        /* RO is AP[2:1] = 10, XN bit 0 */
          REG(0xe000eda0) = (regions[i].last & ~31u) | (uint32_t)regions[i].attribute << 1 | 1;
        }
      else REG(0xe000eda0) = 0;
    }
  REG(0xe000ed94) = used ? 5 : 0;               /* on, with the default map behind it, off in HardFault and NMI */
  dsb();
  isb();
  NOW->mpu_missing = REGIONS - used;

  data_cache_empty();
  REG(0xe000ed14) = (REG(0xe000ed14) & ~(1u << 3 | 1u << 4 | 1u << 8)) | 1u << 16 | 1u << 17;
  dsb();                                        /* no unaligned or divide-by-zero traps, bus faults count in handlers */
  isb();
}

/* ---- analog supply, radio trims ----------------------------------------------------------------------- */

#if BOOT_ANALOG
/* analog.c makes them as the stock's AP has them; the second stage leaves others. Meanwhile PSRAM sleeps and the processor runs at 26 MHz: so here,
   before anybody uses PSRAM, and behind the guard. The watchdog's interrupt stays on: its handler only needs NOR, and a hang in there ends with its
   address in the record. If it did not end well in the last run of this image, it is left out. On trial there is no such second run, a reset
   brings the old firmware back. */
static void analog(void)
{
  volatile struct analog_boot *now = &NOW->analog;
  int result;
  if (LAST->magic == BOOT_RECORD_MAGIC && LAST->build == NOW->build && LAST->analog.result)
    {
      for (size_t i = 0; i < sizeof *now / 4; i++) ((volatile uint32_t *)now)[i] = ((volatile uint32_t *)&LAST->analog)[i];
      NOW->analog_skipped = LAST->analog_skipped + 1;
      write_hex("R8-BOOT: analog skipped, the last one ended with ", (uint32_t)now->result);
      write_hex("at stage ", now->stage);
      boot_write("\r\n");
      return;
    }
  now->result = ANALOG_RUNNING;
  dsb();
  hook(3, 0);
  boot_nor_open(true);                          /* for the clock of its reads */
  result = analog_boot(now);
  now->result = result;
  memory_init();                                /* once more: closes that again, and what the processor has read ahead meanwhile is worth nothing */
  clocks_measure(&NOW->analog_counters, &NOW->analog_core);
  boot_write("R8-BOOT: analog ");
  boot_write(boot_analog_state((const struct boot_record *)NOW));
  write_hex(" ", (uint32_t)result);
  write_hex("stage ", now->stage);
  write_hex("clock ", NOW->analog_counters);
  write_hex("core ", NOW->analog_core);
  boot_write("\r\n");
  if (result && !now->intact) boot_panic("analog.c", (int)now->stage, "PSRAM has not come back", (uintptr_t)result);
}

void boot_memory_check(void)
{
  uint32_t first = 0, wrong = analog_check(&first);
  NOW->memory_checks++;
  if (!wrong) return;
  if (!NOW->memory_wrong) NOW->memory_at = first;
  NOW->memory_wrong += wrong;
  write_hex("R8-BOOT: wrong words in PSRAM ", wrong);
  write_hex("the first at ", first);
  boot_write("\r\n");
  if (boot_stuck() || (!BOOT_TRIAL && NOW->analog.result)) return;      /* it would come back to the same: better some wrong words than no way out over the phone */
  if (!NOW->analog.result) NOW->analog.result = ANALOG_WARM;
  boot_panic("analog.c", (int)wrong, "PSRAM does not keep its content", NOW->memory_checks);
}
#endif

/* ---- start ------------------------------------------------------------------------------------------- */

extern uint32_t _sdata[], _edata[], _sbss[], _ebss[];
extern const uint32_t _eronly[];
extern uint32_t _sitcm[], _eitcm[];             /* boot_commit.c's flash code */
extern const uint32_t _itcm_load[];
void nx_start(void) __attribute__((noreturn));

__attribute__((used, noreturn)) void boot_main(uint32_t sp, uint32_t control, uint32_t vtor, uint32_t gate)
{
  const uint32_t *from = _eronly;

  record_begin(sp, control, vtor, gate);
  boot_stage(BOOT_STAGE_ENTRY);
  hook(0, 0);
  REG(0xe000ed10) &= ~6u;                       /* SCR: no deep sleep, no sleep on exit */
  memory_init();
  boot_stage(BOOT_STAGE_MEMORY);
  for (volatile uint32_t *to = _sdata; to < _edata;) *to++ = *from++;
  for (volatile uint32_t *to = _sbss; to < _ebss;) *to++ = 0;
  from = _itcm_load;
  for (volatile uint32_t *to = _sitcm; to < _eitcm;) *to++ = *from++;
  dsb();
  isb();
  console_init();
  report();
#if BOOT_TRIAL
  boot_guard();
#endif
#if BOOT_ANALOG
  analog();
#endif
  boot_stage(BOOT_STAGE_KERNEL);
  nx_start();
}

/* ---- failures on request, for the emulator ----------------------------------------------------------- */

#if BOOT_TEST_HOOKS
#pragma GCC diagnostic ignored "-Winfinite-recursion"
static __attribute__((noinline)) int overflow(volatile int *above)
{
  volatile int block[64];
  block[0] = *above + 1;
  return overflow(block) + block[1];
}

static void hook(unsigned where, unsigned part)
{
  static uint32_t fired;
  uint32_t number = REG(BOOT_HOOK) - BOOT_HOOK_MAGIC;
  volatile int zero = 0;
  volatile uintptr_t null = 0;
  if (number > 99) return;
  if ((where == 3) != (number >= 6 && number <= 9)) return;
  if (where == 0 && number >= 10) return;
  if (where == 1 && (number < 10 || number >= 30 || boot_time_ms() < 3000 || part != (number == 11 ? BOOT_PART_LINK :
      number == 12 ? BOOT_PART_INPUT : BOOT_PART_UI))) return;
  if (where == 2 && number != 3 && number != 30) return;
  if (where == 1 && fired++) return;
  boot_write("R8-BOOT: acting out a failure\r\n");
  switch (number)
    {
      case 1: for (;;) {}                       /* early hang */
      case 2: __asm__ volatile("cpsid i"); for (;;) {}
      case 3: REG(BOOT_HOOK) = BOOT_HOOK_MAGIC + 30; __asm__ volatile("udf #0"); break; /* a fault, then one in its handler */
      case 4: __asm__ volatile("udf #0"); break;
      case 5: REG(BOOT_HOOK) = BOOT_HOOK_MAGIC + 30; __asm__ volatile("cpsid i\n\tudf #0"); break;       /* the same as 3 with interrupts off */
      case 6: for (;;) {}                       /* hang in the analog set-up */
#if BOOT_ANALOG
      case 7: analog_act = ANALOG_ACT_BAD_MEMORY; break;            /* PSRAM is bad after it, and after the way back */
      case 8: analog_act = ANALOG_ACT_NO_WINDOW; break;            /* no good window of delays: the way back, and on */
      case 9: analog_act = ANALOG_ACT_WARM; break;            /* boot_memory_check() finds a wrong word */
#endif
      case 10: case 11: case 12: for (;;) {}    /* one thread spins */
      case 13: REG(0x40190000) = 0x06; break;   /* NOR write enable */
      case 14: REG(null + 0x1c) = 1; break;     /* null pointer */
      case 15: zero = overflow(&zero); break;
      case 16: ((void (*)(void))(BOOT_PSRAM_BASE + 1))(); break;        /* run from data */
      case 17: (void)irq_off(); for (;;) {}
      case 18: boot_reset(BOOT_RESTART);
      case 30: REG(BOOT_HOOK) = 0; __asm__ volatile("udf #0"); break;
      default: break;
    }
}
#endif
