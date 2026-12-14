/* See analog.h. The numbers after a step are the stock 1.0.4.12 function it was read from; tests/bt/analog.py runs both side by side.

   The stock's order, kept here: NOR and processor on the plain crystal, PSRAM's clock too, doublers and PLLs off, trims, the reset of the PSRAM
   interface and 5089, doublers on, processor back (hal_cmu_setup 0x10196384), then the supply, then PSRAM started from nothing and calibrated
   (hal_psram_init 0x10ada8). PSRAM is not put to sleep before: the stock does not either, and it is started from a reset afterwards.
   One thing differs: NOR gets its fast clock back after the supply, not before. If the calibration finds no window of delays, or PSRAM fails the
   test afterwards, everything goes back: BOOT2's trims, supply and 5089, PSRAM again started from nothing, with BOOT2's range and delays.

   Between the first write and the last, code, constants and data are in ITCM and DTCM: no function of another file, no const. Every wait ends. */
#include <stdbool.h>
#include <stddef.h>

#include "analog.h"
#include "boot.h"

#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define ITCM __attribute__((section(".itcm"), noinline, long_call, optimize("no-jump-tables", "no-tree-loop-distribute-patterns")))
#define INLINE static inline __attribute__((always_inline))
#define IN_RAM __attribute__((section(".data")))        /* a table that nobody writes would go to NOR otherwise */
#define BARRIER() __asm__ volatile("dsb sy" ::: "memory")

/* Set/clear pairs: ones written to the first address set bits, to the second clear them. Both read as the state. */
#define CMU     0x40000000u             /* 00/04 and 10/14 gates, 60/64 clock selection, 70 dividers, e4/e8 PLLs, 178/17c gates, 288 6 MHz timer */
#define AON     0x40080000u             /* 04/08 and 180/184 gates, 4c memory clock, 50 16 kHz timer */
#define BUS     0x4000a000u             /* SPI master to the analog registers */
#define NOR     0x40190000u             /* 0c bit 0 busy; 14 divider in bits 16-23, sample delay in 12-15; 380 */
#define MEMORY  0x40320000u             /* PSRAM controller. 04 command, 24 power-down by itself, e8 gates, 404 state */
#define PHY     0x40328000u             /* 50/58 DLL: take over, and the bits taken over */
#define PSC     0x40085000u             /* power domains: 17c and d0 of the memory, written with the key cafe in the upper half */

#define CLOCK           (CMU + 0x60)
#define CLOCK_CLEAR     (CMU + 0x64)
#define   CORE_BITS     0x02001f60u     /* processor and buses: hal_cmu_sys_set_freq 0x104120 */
#define   DOUBLER_BITS  0x0007e000u     /* 4000 + 2000 = crystal x 2, 10000 + 8000 = crystal x 4 */
#define   DOUBLERS_ON   0x0001e000u
#define   FLASH_BITS    0x0400001fu     /* NOR: 0 = crystal, 4 = x 2, 2 = x 4. hal_cmu_sys_flash0_set_freq 0x1142b8 */
#define MEMORY_CLOCK    0x67c00000u     /* in AON + 4c; 00c00000 = SYSPLL, 00400000 = crystal */

#define OWN_IMAGE       0x30190000u     /* past the cache */
#define PSRAM_START     0x38000000u     /* past the cache; as much of it as the AP has */
#if BSP_DSP
#  define PSRAM_END     (DSP_AP_PSRAM_END + DSP_PSRAM_ALIAS)
#else
#  define PSRAM_END     0x3b600000u
#endif
#ifndef TRIED
#define TRIED           0x4000u         /* what memory_good() tries: this much from PSRAM_MAIN and below PSRAM_END ... */
#define ROW             0x800u          /* ... and 32 bytes in every so many of all of it */
#define CHECKED         0x10000u        /* what analog_check() tries. tests/bt/analog.py takes less of each */
#endif
#define PSRAM_MAIN      0x3a100000u

/* Set and clear of the analog part, chip 2, after one another: pmu_rf_ana_init 0x10190ad0 without the USB PLL (2c0f again, 700d, chip 6); its last
   write, 5089 of the PSRAM PHY, follows in trims(). From BOOT2's state only the TRIMs change; the rest starts the PLLs' calibration again with them. */
enum { TRIM = 0x1000, KEEP = 0x2000, AGAIN = 0x4000 };  /* KEEP: remember what was written. AGAIN: work on that, not on the register */
struct step { uint16_t number, clear, set; };           /* number: register & 0xfff, 0 = wait one tick of the slow timer */
#define TICK {0, 0, 0}
static struct step steps[] IN_RAM =
{
    {0xc35, 0x0003, 0x0001}, {0xc2d, 0x4000, 0x0000}, {0xc0f, 0x00ff, 0x0011}, {TRIM | 0xc16, 0x3e00, 0x1000}, {0xc1b, 0x001f, 0x0007},
    {TRIM | 0xc18, 0xf380, 0x8200}, {TRIM | 0xc2b, 0x0fff, 0x0888}, {TRIM | 0xc2a, 0x01ff, 0x0124}, {TRIM | 0xc15, 0xf000, 0x8000},
    {TRIM | 0xc28, 0x0fff, 0x0888}, {0xc0c, 0x0018, 0x0000}, {0xc1a, 0xffc0, 0x08c0}, {0xc4c, 0xff0f, 0xaa0a}, {0xc4d, 0x00ff, 0x00aa},
    {0xc0d, 0x7000, 0x7000}, {0xc1f, 0xffff, 0x0000}, {0xc20, 0xffff, 0x4000}, {0xc21, 0xffff, 0x0100}, {0xc22, 0xffff, 0xf000},
    {0xc23, 0xffff, 0x083f}, {0xc24, 0xffff, 0x0000}, {0xc09, 0xffff, 0xf03f}, {0xc31, 0xffff, 0xf03f}, {0xc32, 0xffff, 0xffff},
    {0xc33, 0xffff, 0x0e00},
    /* A PLL's number is its frequency x 2^24 / 24 MHz, low half first. The stock gets the high half with lsrl, which listings for Armv8-M show as an orrs.
       BBPLL, 480 MHz: 1400 0000 in 2c49, 2c48 */
    {0xc56, 0x0070, 0x0010}, {0xc44, 0x0006, 0x0004}, {0xc57, 0x187f, 0x181e}, {0xc43, 0x00f0, 0x0000}, {0xc43, 0xffff, 0x0303},
    {KEEP | 0xc4a, 0x0006, 0x0006}, {0xc51, 0x00cf, 0x00cd}, {0xc40, 0x0300, 0x0300}, {0xc47, 0x07f9, 0x0000}, {0xc48, 0xffff, 0x0000},
    {0xc49, 0xffff, 0x1400}, {0xc4a, 0x0007, 0x0006}, {0xc47, 0x0ff9, 0x0800}, {0xc50, 0x1fff, 0x01f4}, {0xc4e, 0x0003, 0x0001}, TICK,
    {0xc4e, 0x0003, 0x0003}, TICK, {0xc4e, 0x0003, 0x0001}, {0xc46, 0x1c00, 0x1c00}, {0xc51, 0x00cf, 0x00cf}, {0xc40, 0x0300, 0x0100},
    {AGAIN | 0xc4a, 0x0006, 0x0000},
    /* SYSPLL, 2 x 393.216 MHz: 20c4 9ba6 in 2c6f, 2c6e */
    {0xc63, 0x0070, 0x0010}, {0xc69, 0x0002, 0x0000}, {0xc69, 0x0007, 0x0005}, {0xc60, 0x0800, 0x0000}, {0xc64, 0x0078, 0x0020},
    {0xc68, 0x000f, 0x0000}, {0xc68, 0xffff, 0x0000}, {0xc71, 0x00ff, 0x0028}, {KEEP | 0xc70, 0x0006, 0x0006}, {0xc76, 0x00cf, 0x00cd},
    {0xc65, 0x0300, 0x0300}, {0xc6e, 0xffff, 0x9ba6}, {0xc6f, 0xffff, 0x20c4}, {0xc70, 0x0007, 0x0006}, {0xc6d, 0x0800, 0x0800},
    {0xc75, 0xffff, 0x0199}, {0xc73, 0x0300, 0x0100}, TICK, {0xc73, 0x0300, 0x0300}, TICK, {0xc73, 0x0300, 0x0100}, {0xc6c, 0x0007, 0x0007},
    {0xc76, 0x00cf, 0x00cf}, {0xc65, 0x0300, 0x0100}, {AGAIN | 0xc70, 0x0006, 0x0002}, TICK, {AGAIN | 0xc70, 0x0006, 0x0000},
};
enum { STEPS = sizeof steps / sizeof *steps, TRIMS = 6 };

/* The same six as BOOT2 leaves them, in the order of the table (1.0.7.15 and 1.0.7.22 alike). */
static uint16_t boot2_trims[TRIMS] IN_RAM = {0x0800, 0x4000, 0x0444, 0x0000, 0x4000, 0x0444};

/* vana, the analog DC-DC: register 47 twice (active and low power), 75 once. About 3.6 mV a step. Both BOOT2 and the stock add a correction
   of this chip from the fuses, at most 15 either way, to their own number: so the stock's value is always BOOT2's + 2a, without the fuses. */
enum { VANA_STEP = 0xae - 0x84, VANA_LOW = 0x84 - 15, VANA_HIGH = 0x84 + 15 };

/* The PSRAM PHY, chip 5. Delays: chip select in bits 0-4 of 5005, clock in 5-9, data strobe out in 10-14; data strobe in, "receive", in bits 5-9 of
   5006. 5025 and 5026 are the same for the other half of the data. Everything once more 10 higher. */
#define PHY_TRIM        0x5089u         /* only the stock's AP writes it; meaning unknown */
#define   PHY_TRIM_BITS 0x1f00u
#define   PHY_TRIM_SET  0x0f00u
#define DLL_WORD        0x5051u         /* bits 0-5 count, 6 locked, 7 and 8 at an end */
#define DLL_RANGE       0x5052u         /* bits 11 and 12 */

enum
{
    DIAG_WAIT, DIAG_BUS, DIAG_READBACK, DIAG_ID, DIAG_CORE, DIAG_FLASH_CLOCK, DIAG_MEMORY_CLOCK, DIAG_CONTROLLER,
    DIAG_DLL, DIAG_TRIMS, DIAG_SUPPLY, DIAG_NOR, DIAG_PLL, DIAG_WINDOW, DIAG_MEMORY, DIAG_TIMER
};
enum { RANGE = 3, DELAYS = 8 };         /* the range up to 250 MHz, and the last there is: hal_psram_phy_get_init_range 0x10a0b0 */
static uint16_t delay_registers[DELAYS] IN_RAM = {0x5005, 0x5006, 0x5025, 0x5026, 0x5015, 0x5016, 0x5035, 0x5036};

static struct
{
    volatile struct analog_boot *out;
    uint32_t clock, dividers, flash_timing, flash_delay, flash_sum, memory_power, memory_gates, dll_count;
    uint16_t before[STEPS];             /* the registers of `steps` before all this */
    uint16_t delays[DELAYS], phy_trim, vana_75;
    uint8_t vana, range, entries;
    bool no_bus, flash_gate;
    uint32_t logged, log_count;
} now;

#if BOOT_TEST_HOOKS
uint32_t analog_act;
#define ACTED(what) (analog_act == (what))
#else
#define ACTED(what) false
#endif

/* ---- retained diagnostics ---------------------------------------------------------------------------- */

/* The boot console's retained RAM log, with every byte written from ITCM. */
ITCM static char *format_words(char *at, const char *format, const uint32_t *words)
{
    for (; *format; format++)
    {
        if (*format != '%') *at++ = *format;
        else
        {
            uint32_t value = *words++;
            for (unsigned i = 0; i < 8; i++, value <<= 4)
            {
                unsigned digit = value >> 28;
                *at++ = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
            }
        }
    }
    return at;
}

ITCM static void log_words(const char *format, const uint32_t *words)
{
    char text[128], *end = format_words(text, format, words);
    *end++ = '\r';
    *end++ = '\n';
    boot_log_append(text, (size_t)(end - text));
}

/* Keep the first failure of each kind per step, including the way back. */
ITCM static int failed(int error, unsigned kind, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    static char prefix[] IN_RAM = "analog: stage=% err=% ";
    static char errors[][48] IN_RAM = {
        [DIAG_WAIT] = "wait reg=% read=% mask=% want=%",
        [DIAG_BUS] = "bus reg=% read=% mask=% want=%",
        [DIAG_READBACK] = "read-back reg=% read=% mask=% want=%",
        [DIAG_ID] = "id reg=% read=% check=% want/read=%",
        [DIAG_CORE] = "core cmu60=% source=% cmu70=% doubler_mask=%",
        [DIAG_FLASH_CLOCK] = "flash-clock cmu60=% source=% nor14=% nor380=%",
        [DIAG_MEMORY_CLOCK] = "memory-clock aon4c=% aon184=% cmue4=% mask=%",
        [DIAG_CONTROLLER] = "controller mc24=% mce8=% mc404=% mca4=%",
        [DIAG_DLL] = "dll reg=% read=% mask=% want=%",
        [DIAG_TRIMS] = "trims reg=% read=% vana=% 5089=%",
        [DIAG_SUPPLY] = "supply 47=% 75=% reread75=% 5089=%",
        [DIAG_NOR] = "nor checksum=% want=% nor14=% nor380=%",
        [DIAG_PLL] = "pll reg=% read=% mask=% want=%",
        [DIAG_WINDOW] = "window dll=% stride=% side=% width=%",
        [DIAG_MEMORY] = "memory test=% wrong=% first=% mc404=%",
        [DIAG_TIMER] = "timer reg=% start=% end=% ticks=%",
    };
    char text[128], *end;
    uint32_t header[] = {now.out->stage, (uint32_t)error}, raw[] = {a, b, c, d};
    if (now.log_count >= 16 || (now.logged & 1u << kind)) return error;
    now.logged |= 1u << kind;
    now.log_count++;
    end = format_words(text, prefix, header);
    end = format_words(end, errors[kind], raw);
    *end++ = '\r';
    *end++ = '\n';
    boot_log_append(text, (size_t)(end - text));
    return error;
}

/* ---- waiting ----------------------------------------------------------------------------------------- */

/* By the timer, and by a count that cannot be shorter than that: 40 rounds of at least 4 cycles for a microsecond, at 104 MHz at most. */
ITCM static void wait_us(uint32_t us)                                   /* hal_sys_timer_delay_us 0x11492c */
{
    uint32_t start = REG(CMU + 0x288), end = start;
    for (uint32_t left = us * 40; left && (end = REG(CMU + 0x288)) - start < us * 6; left--) {}
    if (end - start < us * 6) failed(ANALOG_BUSY, DIAG_TIMER, CMU + 0x288, start, end, us * 6);
}

ITCM static void wait_ticks(uint32_t ticks)                             /* 61 us each: hal_sys_timer_delay 0x114918 */
{
    uint32_t start = REG(AON + 0x50), end = start;
    for (uint32_t left = ticks * 40 * 62; left && (end = REG(AON + 0x50)) - start < ticks; left--) {}
    if (end - start < ticks) failed(ANALOG_BUSY, DIAG_TIMER, AON + 0x50, start, end, ticks);
}

INLINE bool until(uint32_t address, uint32_t mask, uint32_t value)      /* 5 ms or more */
{
    uint32_t raw = 0;
    for (uint32_t left = 100000; left; left--)
    {
        raw = REG(address);
        if ((raw & mask) == value) return true;
    }
    bool bus = address == BUS + 0x0c;
    failed(bus ? (now.out->stage ? ANALOG_REFUSED : ANALOG_NO_BUS) : ANALOG_BUSY,
           bus ? DIAG_BUS : DIAG_WAIT, address, raw, mask, value);
    return false;
}

INLINE bool lock(uint32_t address)                                      /* reading takes it: hal_memsc_lock 0x1146c4 */
{
    for (uint32_t left = 100000; left; left--)
        if (REG(address)) return true;
    failed(now.out->stage ? ANALOG_REFUSED : ANALOG_NO_BUS, DIAG_BUS, address, 0, 0xffffffff, 1);
    return false;
}

INLINE void change(uint32_t address, uint32_t clear, uint32_t set) { REG(address) = (REG(address) & ~clear) | set; }

INLINE void stage(uint32_t number)
{
    now.logged = 0;
    now.out->stage = number;
    BARRIER();
}

/* ---- analog registers: as in bt.c, 29-bit frames only, and every wait ends ------------------------------ */

#define BUS_LOCK     (CMU + 0xc8)
#define BUS_LOCK_AON (AON + 0x108)

ITCM static void bus_frame(uint32_t frame)
{
    REG(BUS + 0x30) = 0;
    if (!until(BUS + 0x0c, 2, 2))
    {
        now.no_bus = true;                                              /* not sent: the one before may have been the page, and may not have arrived */
        return;
    }
    REG(BUS + 0x08) = frame;
    if (!until(BUS + 0x0c, 0x10, 0)) now.no_bus = true;
}

ITCM static bool bus_open(void)                                         /* hal_cmu_ispi_set_freq(0) 0x105dbc, hal_analogif_open 0x10196130 */
{
    if (!lock(BUS_LOCK)) return false;
    change(CMU + 0xa8, 0x44000000, 0);                                  /* from the plain crystal */
    REG(CMU + 0x10) = 0x2000;
    REG(CMU + 0x08) = 0x400;
    REG(CMU + 0x48) = 0x2000;
    REG(CMU + 0x40) = 0x400;
    (void)REG(CMU);
    REG(BUS + 0x00) = 0x1c0100;
    REG(BUS + 0x88) = 0;
    REG(BUS + 0x04) = 0x802;
    REG(BUS + 0x10) = 2;
    REG(BUS + 0x24) = 0;
    REG(BUS + 0x2c) = 0;
    REG(BUS_LOCK) = 1;
    return true;
}

/* One register: reads it, or writes `value` if that is not negative. */
ITCM static uint16_t analog(uint32_t address, int32_t value)
{
    uint32_t chip = address >> 12, page = address >> 10 & 3, number = address & 0x3ff, answer = 0;
    if (now.no_bus) return 0;
    if (chip == 2 && !lock(BUS_LOCK_AON)) now.no_bus = true;
    else if (!lock(BUS_LOCK))
    {
        now.no_bus = true;
        if (chip == 2) REG(BUS_LOCK_AON) = 1;
    }
    if (now.no_bus) return 0;
    change(BUS + 0x04, 0x780, chip << 7);
    if (page) bus_frame((0xa000 | page << 4) << 2);
    if (now.no_bus) {}                                                  /* who knows which page: the frame would reach another register */
    else if (value >= 0) bus_frame((number << 16 | (uint32_t)value) << 2);
    else
    {
        for (uint32_t left = 64; left && REG(BUS + 0x0c) & 4; left--) (void)REG(BUS + 0x08);
        REG(BUS + 0x20) = 0xffffffff;
        REG(BUS + 0x30) = 0;
        if (!until(BUS + 0x0c, 2, 2)) now.no_bus = true;
        REG(BUS + 0x08) = 1u << 28 | number << 18;
        if (!until(BUS + 0x0c, 4, 4)) now.no_bus = true;
        answer = REG(BUS + 0x08) >> 2;
        if (!until(BUS + 0x0c, 0x10, 0)) now.no_bus = true;
    }
    if (page) bus_frame(0xa000u << 2);
    REG(BUS_LOCK) = 1;
    if (chip == 2) REG(BUS_LOCK_AON) = 1;
    return (uint16_t)answer;
}
INLINE uint16_t analog_read(uint32_t address) { return analog(address, -1); }

ITCM static void note(uint32_t address, uint32_t old, uint32_t set, uint32_t read)      /* the first sixteen go into the record */
{
    volatile struct analog_boot *out = now.out;
    if (now.entries >= ANALOG_ENTRIES) return;
    out->entry[now.entries].address = (uint16_t)address;
    out->entry[now.entries].old = (uint16_t)old;
    out->entry[now.entries].set = (uint16_t)set;
    out->entry[now.entries].read = (uint16_t)read;
    now.entries++;
    BARRIER();
}

/* False if the bits named do not read back. */
ITCM static bool analog_set(uint32_t address, uint32_t old, uint32_t value, uint32_t mask, bool record)
{
    uint32_t read;
    analog(address, (int32_t)(value & 0xffff));
    read = analog_read(address);
    if (record) note(address, old, value, read);
    if (now.no_bus) return false;
    if (!((read ^ value) & mask)) return true;
    failed(ANALOG_REFUSED, DIAG_READBACK, address, read, mask, value);
    return false;
}

/* ---- NOR --------------------------------------------------------------------------------------------- */

ITCM static void flash_clock(uint32_t bits)                             /* hal_cmu_sys_flash0_set_freq 0x1142b8 */
{
    if (now.flash_gate)
    {
        REG(CMU + 0x14) = 2;
        REG(CMU + 0x04) = 0x40;
        (void)REG(CMU + 0x04);
        BARRIER();
    }
    REG(CLOCK) = bits;
    REG(CLOCK_CLEAR) = FLASH_BITS & ~bits;
    if (now.flash_gate)
    {
        REG(CMU + 0x00) = 0x40;
        REG(CMU + 0x10) = 2;
    }
    (void)REG(CLOCK);
    BARRIER();
}

ITCM static bool flash_slow(void)                                       /* hal_norflash_set_boot_freq(7) 0x101524: crystal / 8 */
{
    wait_ticks(4);
    if (REG(NOR + 0x0c) & 1) wait_ticks(4);
    if (!until(NOR + 0x0c, 1, 0)) return false;
    change(NOR + 0x14, 0xff0000, 0x80000);
    until(NOR + 0x0c, 1, 0);
    change(NOR + 0x14, 0xf000, 0x4000);
    REG(NOR + 0x380) |= 0xf;
    wait_us(2);
    flash_clock(0);
    return true;
}

ITCM static uint32_t flash_sum(void)                                    /* own vectors and first code, past the cache */
{
    uint32_t sum = 0;
    for (uint32_t at = OWN_IMAGE; at < OWN_IMAGE + 0x800; at += 4) sum = (sum << 5 | sum >> 27) ^ REG(at);
    return sum;
}

ITCM static bool flash_fast(void)                                       /* the clock first, then the timing: _norflash_open 0x100dd0 */
{
    uint32_t sum;
    flash_clock(now.clock & FLASH_BITS);
    until(NOR + 0x0c, 1, 0);
    REG(NOR + 0x14) = now.flash_timing;
    REG(NOR + 0x380) = now.flash_delay;
    wait_us(2);
    sum = flash_sum();
    if (sum == now.flash_sum) sum = flash_sum();
    if (sum == now.flash_sum) return true;
    failed(ANALOG_BAD_FLASH, DIAG_NOR, sum, now.flash_sum, now.flash_timing, now.flash_delay);
    return false;
}

/* ---- PSRAM: started from nothing, as psram_init 0x10b0c4 does it ------------------------------------------- */

INLINE bool memory_idle(void) { return until(MEMORY + 0x404, 0xf800, 0) && until(MEMORY + 0x404, 1, 0); }     /* reads only */

/* hal_cmu_mem_set_freq 0x104328: PSRAM's clock from the crystal or from SYSPLL at 200 MHz. Its gate is closed meanwhile if it was open; the PLL is
   started if PSRAM goes to it (hal_cmu_psram_select_pll 0x1042f8, hal_cmu_pll_enable 0x1141cc) and stopped if PSRAM leaves it
   (hal_cmu_pll_disable 0x104050): PSRAM is its only user here, as in the stock at this point. */
ITCM static void memory_clock(bool pll)
{
    const bool gate = REG(AON + 0x184) & 0x2000;
    uint32_t old;
    if (gate)
    {
        REG(CMU + 0x04) = 0x40000;
        REG(CMU + 0x17c) = 0x08200000;
        REG(AON + 0x184) = 0x2000;
        (void)REG(AON + 0x184);
        REG(AON + 0x08) = 0x10;
        BARRIER();
    }
    old = REG(AON + 0x4c);
    if (pll && !(old & 0x800000))
    {
        change(AON + 0x4c, 0, 0x400000);
        REG(CMU + 0xe4) = 2;
        wait_us(20);
        for (uint32_t start = REG(AON + 0x50), left = 6000; left && !(REG(CMU + 0xe4) & 0x20) && REG(AON + 0x50) - start <= 3; left--) {}
        uint32_t status = REG(CMU + 0xe4);
        if (!(status & 0x20)) failed(ANALOG_NO_LOCK, DIAG_PLL, CMU + 0xe4, status, 0x20, 0x20);
        REG(CMU + 0xe4) = 0x20;                                         /* goes on without a lock, as the stock */
    }
    change(AON + 0x4c, 0x67800000, pll ? 0x800000 : 0);
    (void)REG(AON + 0x4c);
    BARRIER();
    if (!pll && old & 0x800000)
    {
        REG(CMU + 0xe8) = 0x20;
        REG(CMU + 0xe8) = 2;
    }
    if (gate)
    {
        REG(AON + 0x180) = 0x2000;
        REG(CMU + 0x00) = 0x40000;
        REG(CMU + 0x178) = 0x08200000;
        REG(AON + 0x04) = 0x10;
    }
    BARRIER();
}

/* pmu_itn_reset_psram_itf 0x101948b2 around two changes of the memory's power domain. The stock does it at every start, at the end of
   pmu_rf_ana_init, as the first of its power domains goes on (hal_psc_usbpll_enable 0x1019526c; hal_psc_mem_enable 0x10195146 has the same). */
ITCM static void interface_reset(void)
{
    analog(0x700d, (int32_t)((analog_read(0x700d) & ~0x408u) | 0x400));
    REG(PSC + 0x17c) = (REG(PSC + 0x17c) & 0x3501fff7u) | 0xcafe0000u;
    __asm__ volatile("dmb sy" ::: "memory");
    (void)REG(PSC + 0x17c);
    (void)REG(PSC + 0x17c);
    __asm__ volatile("dmb sy" ::: "memory");
    analog(0x700d, (int32_t)((analog_read(0x700d) & ~0x408u) | 0x8));
    REG(PSC + 0x17c) = (REG(PSC + 0x17c) & 0x3501feffu) | 0xcafe0000u;
}

/* hal_psc_mem_enable 0x10195130 the first time after that: the steps of its power domain that are not done yet. */
ITCM static void domain_on(void)
{
    const uint32_t state = REG(PSC + 0xd0);
    if (state & 8)
    {
        REG(PSC + 0xd0) = 0xcafe03f7;
        (void)REG(PSC);
        BARRIER();
        wait_ticks(16);
    }
    if (state & 0x100)
    {
        REG(PSC + 0xd0) = 0xcafe02f7;
        (void)REG(PSC);
        BARRIER();
        wait_ticks(16);
    }
    if (state & 4) REG(PSC + 0xd0) = 0xcafe02f3;
    if (state & 2) REG(PSC + 0xd0) = 0xcafe02f1;
    if (state & 1) REG(PSC + 0xd0) = 0xcafe02f0;
    (void)REG(PSC);
    BARRIER();
}

/* One delay for both halves of the data: hal_psram_anaphy_set_dly 0x10a17a, and 10 higher hal_psram_anaphy_set_dly_1 0x10a210. Five bits each. */
ITCM static void delay(uint32_t address, uint32_t shift, uint32_t value)
{
    for (uint32_t end = address + 0x40; address < end; address += 0x20)
    {
        uint32_t old = analog_read(address);
        analog(address, (int32_t)((old & ~(0x1fu << shift)) | (value & 0x1f) << shift));
    }
}

/* hal_psram_phy_dll_set_range 0x10a0d0 and hal_psram_anaphy_dll_range_init 0x10a3b0: the same steps. The wait for the lock is
   psramphy_dll_wait_lock(2 ms) 0x105b1720: 32 ticks of the slow timer, and a count in case it stands. Locked or not, it goes on. */
ITCM static uint16_t dll_start(uint32_t range)
{
    uint16_t word = 0;
    change(PHY + 0x50, 0, 0x10000000);
    change(PHY + 0x58, 0x80000, 0);
    change(PHY + 0x50, 0, 0x20000000);
    change(PHY + 0x58, 0x10000, 0);
    word = analog_read(DLL_RANGE);
    analog(DLL_RANGE, (word & ~0x1800) | (int32_t)range << 11);
    change(PHY + 0x50, 0, 0x20000000);
    change(PHY + 0x58, 0, 0x10000);
    change(PHY + 0x50, 0, 0x10000000);
    change(PHY + 0x58, 0, 0x80000);
    for (uint32_t start = REG(AON + 0x50), left = 4000; left && !now.no_bus; left--)
    {
        word = analog_read(DLL_WORD);
        if (word & 0x40 || REG(AON + 0x50) - start >= 32) break;
    }
    change(PHY + 0x50, 0x20000000, 0);
    change(PHY + 0x50, 0x10000000, 0);
    return word;
}

/* What psram_init writes to registers as constants, or changes in some bits, in its order; and its waits. */
enum { WRITE, CHANGE, READ, UNTIL, BUSY, MICROSECONDS, ANALOG, END };
struct op { uint32_t kind, address, clear, set; };
#define W(a, v)        {WRITE, a, 0, v}
#define C(a, c, v)     {CHANGE, a, c, v}
#define R(a)           {READ, a, 0, 0}
#define U(a, m, v)     {UNTIL, a, m, v}
#define B              {BUSY, 0, 0, 0}
#define US(n)          {MICROSECONDS, 0, 0, n}
#define A(a, c, v)     {ANALOG, a, c, v}
#define STOP           {END, 0, 0, 0}
#define TIMING(m, b, c, d, e, f, g, h, i, j, k, l, n, o, p, q) \
    W(m + 0x4c, 0), W(m + 0x50, b), W(m + 0x54, 0), W(m + 0x58, c), W(m + 0x5c, d), W(m + 0x60, e), W(m + 0x64, f), W(m + 0x68, g), W(m + 0x6c, h), \
    W(m + 0x70, i), W(m + 0x74, j), W(m + 0x78, k), W(m + 0x7c, l), W(m + 0x80, n), W(m + 0x84, o), W(m + 0x88, p), W(m + 0x8c, 0), W(m + 0x90, 0), \
    W(m + 0x94, 0), W(m + 0x98, 0), W(PHY + 0x08, 0), C(PHY + 0x48, 0xffff0000, q)
#define MODE(a, v)     B, W(MEMORY + 0x1c, 3), B, W(MEMORY + 0x14, v), W(MEMORY + 0x10, 0xfffe), W(MEMORY + 0x08, a), W(MEMORY + 0x04, 5), B, \
                       U(MEMORY + 0x404, 0x780, 0x400), B, US(10)

/* hal_cmu_psram_clock_enable 0x10420c, hal_psram_mc_clock_gate_disable 0x10a3ec */
static struct op clock_on[] IN_RAM =
{
    W(AON + 0x004, 0x30), W(AON + 0x180, 0x2000), R(AON + 0x180), W(CMU + 0x000, 0x40000), W(CMU + 0x178, 0x08200000), R(CMU + 0x178),
    W(AON + 0x194, 0x2000), R(AON + 0x194), W(CMU + 0x038, 0x10040000), W(CMU + 0x18c, 0x08200000), R(CMU + 0x18c), C(AON + 0x188, 0x2000, 0),
    C(CMU + 0x180, 0x200000, 0), W(MEMORY + 0xe8, 0x1f), STOP
};

/* hal_cmu_psram_phy_init(1) 0x104484, psramphy_ana_bypass_bg_config 0x105b0ec8, 1 ms (psram_open 0x10afd8) */
static struct op phy_on[] IN_RAM =
{
    W(AON + 0x150, 0x100), C(AON + 0x150, 0, 0x2000), W(AON + 0x1a8, 0x190), C(AON + 0x1a8, 0, 0x3000),
    A(0x5001, 0x43, 0), A(0x5002, 7, 6), A(0x5004, 0x1ff0, 0x920), A(0x5020, 3, 2), A(0x5021, 0x43, 0), A(0x5022, 7, 6), A(0x5024, 0x1ff0, 0x920),
    A(0x5040, 3, 2), A(0x5053, 3, 0), US(1000), STOP
};

/* The rest of psram_open: hal_psram_phy_init 0x10a2a8, hal_psram_mc_init 0x10a8b4 with hal_psram_mc_set_mgr_ch 0x10a434,
   hal_psram_mc_set_default_param 0x10a53c, hal_psram_mc_set_timing 0x10a604 for 24 MHz, the chip's reset 0x10a0a0 to 0x10a48c,
   its mode registers psram_xopi_mr_set 0x10b320 (8 = 43, 0 = 1c, 4 = 98: 200 MHz), the timing for 200 MHz, hal_psram_mc_enable_dyn_freq 0x10adcc.
   The values are the stock's tables for this PSRAM (xccela, 200 MHz); tests/bt/analog.py compares every write. */
static struct op controller[] IN_RAM =
{
    W(PHY + 0x50, 0xc0000000), W(PHY + 0x40, 0xbd40), U(PHY + 0x44, 0x1e000000, 0x06000000), W(PHY + 0x20, 0x200ae), W(PHY + 0x04, 0x3a0),
    W(MEMORY + 0x38, 0), W(MEMORY + 0x48, 1), W(MEMORY + 0x00, 0x701e14), W(MEMORY + 0x140, 0xc0408000), W(MEMORY + 0x150, 0xff000000),
    W(MEMORY + 0x160, 0), W(MEMORY + 0x20, 0x201e00d), W(MEMORY + 0x30, 0), W(MEMORY + 0x34, 0xb), W(MEMORY + 0x40, 0), W(MEMORY + 0x44, 0),
    W(MEMORY + 0xe0, 0x1f), W(MEMORY + 0x9c, 0x400), W(MEMORY + 0xa0, 3), W(MEMORY + 0x0c, 0x2301), W(MEMORY + 0x10, 0xfffe),
    C(MEMORY + 0x0c, 0x6000, 0x6000),
    W(MEMORY + 0x28, 0x30c), W(MEMORY + 0x2c, 0x140b), W(MEMORY + 0x224, 0x140b030c), C(MEMORY + 0x9c, 0xff0000, 0), C(MEMORY + 0x20, 0x7c000000, 0x0c000000),
    TIMING(MEMORY, 2, 1, 1, 1, 1, 1, 0x14, 0x60, 0x30, 2, 2, 0xe10, 3, 0x12c0, 0x600000), W(PHY + 0x4c, 0x54000c), C(PHY + 0x50, 0xffff, 0x4d),
    W(MEMORY + 0x400, 1), W(MEMORY + 0x04, 0x20), B, W(MEMORY + 0x04, 0x40), B, US(5), W(MEMORY + 0x04, 0x80), B, W(MEMORY + 0x04, 0xff), B,
    MODE(8, 0x43), MODE(0, 0x1c), MODE(4, 0x98),
    W(MEMORY + 0x28, 0x30e), W(MEMORY + 0x2c, 0x190d), W(MEMORY + 0x224, 0x190d030e), C(MEMORY + 0x9c, 0xff0000, 0x0c0000), C(MEMORY + 0x20, 0x7c000000, 0x0c000000),
    TIMING(MEMORY, 0xc, 6, 6, 6, 6, 6, 0x14, 0x320, 0x190, 0xc, 0xc, 0x7530, 0xc, 0x9c40, 0x3200000), W(PHY + 0x4c, 0x2bc0064), C(PHY + 0x50, 0xffff, 0xa0),
    W(MEMORY + 0x200, 0xe), W(MEMORY + 0x204, 0x40008), W(MEMORY + 0x20c, 0x981c43),
    W(MEMORY + 0x224, 0x1009030a), W(MEMORY + 0x228, 6), W(MEMORY + 0x22c, 0), W(MEMORY + 0x230, 3), W(MEMORY + 0x234, 0), W(MEMORY + 0x238, 1),
    W(MEMORY + 0x23c, 1), W(MEMORY + 0x240, 1), W(MEMORY + 0x244, 1), W(MEMORY + 0x248, 1), W(MEMORY + 0x24c, 0x14), W(MEMORY + 0x250, 0xc0),
    W(MEMORY + 0x254, 0x60), W(MEMORY + 0x258, 3), W(MEMORY + 0x25c, 3), W(MEMORY + 0x260, 0x1c20), W(MEMORY + 0x264, 3), W(MEMORY + 0x268, 0x2580),
    W(MEMORY + 0x26c, 0), W(MEMORY + 0x270, 0), W(MEMORY + 0x274, 0), W(MEMORY + 0x278, 0),
    W(MEMORY + 0x214, 0x40008), W(MEMORY + 0x21c, 0xb80c43), STOP
};

/* hal_psram_mc_priority_config 0x10a86c, then the end of hal_psram_init 0x10ada8: power-down by itself, and the clock gates open */
static struct op finish[] IN_RAM =
{
    W(MEMORY + 0xb0, 8), W(MEMORY + 0x288, 0xfac688), W(MEMORY + 0x290, 0x1f58d1), W(MEMORY + 0x298, 0x1f58d1), W(MEMORY + 0x2a0, 3),
    W(MEMORY + 0x24, 0xa), W(MEMORY + 0xa4, 0x7d0), C(MEMORY + 0xe8, 0x1f, 0), STOP
};

/* False if a wait did not end or the analog bus failed. */
ITCM static bool run(const struct op *op)
{
    for (; op->kind != END; op++)
        switch (op->kind)
        {
            case WRITE: REG(op->address) = op->set; break;
            case CHANGE: change(op->address, op->clear, op->set); break;
            case READ: (void)REG(op->address); break;
            case UNTIL: if (!until(op->address, op->clear, op->set)) return false; break;
            case BUSY: if (!until(MEMORY + 0x404, 1, 0)) return false; break;
            case MICROSECONDS: wait_us(op->set); break;
            default: analog(op->address, (int32_t)((analog_read(op->address) & ~op->clear) | op->set)); break;
        }
    BARRIER();
    return !now.no_bus;
}

/* psram_init up to its calibration. hal_psram_mc_set_freq 0x10a3e6 is hal_cmu_mem_set_freq; 24 MHz is the crystal's. */
ITCM static bool memory_start(void)
{
    uint32_t count;
    domain_on();
    if (!run(clock_on)) return false;
    memory_clock(false);
    if (!run(phy_on)) return false;
    now.dll_count = dll_start(RANGE);                                   /* psram_anaphy_get_init_range 0x10a384: 3 below 150 MHz */
    if (!now.no_bus && !(now.dll_count & 0x40))
        failed(ANALOG_NO_LOCK, DIAG_DLL, DLL_WORD, now.dll_count, 0x40, 0x40);  /* 24 MHz: the stock still uses the count */
    count = analog_read(DLL_WORD) & 0x3f;                               /* psram_dll_dly_init 0x10aef2, psram_xopi_set_dly 0x10b39a */
    count = count >= 62 ? 31 : count >> 1;
    delay(0x5005, 0, count);
    delay(0x5005, 5, count);
    delay(0x5005, 10, 0);
    delay(0x5006, 5, count);
    if (!run(controller)) return false;
    memory_clock(true);
    return !now.no_bus;
}

/* ---- PSRAM: what it keeps ---------------------------------------------------------------------------- */

INLINE uint32_t halves(uint32_t value) { return (value & 0xffff) | ~value << 16; }

/* Blocks of `size` bytes, one in every `step` from `at` to `end`. Writes them, or counts the words that are wrong; *first becomes the address of the
   first one if it is ANALOG_NOT_TRIED. Rounds 0 and 1: pairs of words are opposite in every bit. 2 and 3: the two halves of each word are, so every line
   of the 16-bit bus changes with every transfer. The odd ones are the even ones with all bits turned round. The address is in it, so one that reaches
   another place is found. Even rounds write bursts of 16 bytes and read words, odd ones the other way round. */
ITCM static uint32_t blocks(uint32_t at, uint32_t end, uint32_t step, uint32_t size, uint32_t round, bool write, uint32_t *first)
{
    const uint32_t turn = round & 1 ? 0xffffffffu : 0, seed = (round >> 2) * 0x5bd1e995u;
    uint32_t wrong = 0;
    for (; at < end; at += step)
        for (uint32_t line = at; line < at + size; line += 16)
        {
            uint32_t base = (line + seed) * 0x9e3779b1u, want0, want1, want2, want3;
            base ^= base >> 16;
            if (round & 2) want0 = halves(base), want1 = halves(base >> 16), want2 = halves(base >> 4), want3 = halves(base >> 8);
            else want0 = base, want1 = ~base, want2 = base << 13 | base >> 19, want3 = ~want2;
            register uint32_t a __asm__("r2") = want0 ^ turn;
            register uint32_t b __asm__("r3") = want1 ^ turn;
            register uint32_t c __asm__("r4") = want2 ^ turn;
            register uint32_t d __asm__("r5") = want3 ^ turn;
            if (write && !turn) __asm__ volatile("stmia %0, {r2-r5}" :: "r"(line), "r"(a), "r"(b), "r"(c), "r"(d) : "memory");
            else if (write) REG(line) = a, REG(line + 4) = b, REG(line + 8) = c, REG(line + 12) = d;
            else
            {
                want0 = a, want1 = b, want2 = c, want3 = d;
                if (turn) __asm__ volatile("ldmia %4, {r2-r5}" : "=r"(a), "=r"(b), "=r"(c), "=r"(d) : "r"(line) : "memory");
                else a = REG(line), b = REG(line + 4), c = REG(line + 8), d = REG(line + 12);
                a ^= want0, b ^= want1, c ^= want2, d ^= want3;
                if (a | b | c | d)
                {
                    wrong += (a != 0) + (b != 0) + (c != 0) + (d != 0);
                    if (*first == ANALOG_NOT_TRIED) *first = line + (a ? 0 : b ? 4 : c ? 8 : 12);
                }
            }
        }
    BARRIER();
    return wrong;
}

/* The first 16 KB of the part the linker fills and the last 16 KB, four patterns; with `all` also 32 bytes of every 2 KB there are, two patterns.
   All is written before any of it is read. Every address from bit 11 up is in it: any row and bank, however the chips divide them. `which` = place in the record. */
ITCM static bool memory_good(uint32_t which, bool all)
{
    uint32_t wrong = 0, first = ANALOG_NOT_TRIED;
    for (uint32_t round = 0; round < 4; round++)
        for (int write = 1; write >= 0; write--)
        {
            wrong += blocks(PSRAM_MAIN, PSRAM_MAIN + TRIED, TRIED, TRIED, round, write, &first);
            wrong += blocks(PSRAM_END - TRIED, PSRAM_END, TRIED, TRIED, round, write, &first);
            if (all && (round == 0 || round == 3)) wrong += blocks(PSRAM_START, PSRAM_END, ROW, 32, round, write, &first);
        }
    if (which && ACTED(ANALOG_ACT_BAD_MEMORY)) wrong++;
    now.out->wrong_at[which] = first;
    now.out->wrong[which] = wrong;
    if (wrong) failed(ANALOG_BAD_MEMORY, DIAG_MEMORY, which, wrong, first, REG(MEMORY + 0x404));
    BARRIER();
    return !wrong;
}

/* ---- PSRAM: its delays ------------------------------------------------------------------------------- */

ITCM static void delays(uint32_t set, uint32_t clock, uint32_t receive)         /* set = 0 or 10 */
{
    delay(0x5005 + set, 0, clock > 4 ? clock - 4 : clock);
    delay(0x5005 + set, 5, clock);
    delay(0x5006 + set, 5, receive);
}

/* Does PSRAM keep something with the delays as they are? 1 = yes, 0 = no, negative = the controller stands. psram_check_wr_valid 0x105aa660. */
ITCM static int pair_works(void)
{
    uint32_t at, value;
    BARRIER();
    for (at = PSRAM_START, value = 0; at < PSRAM_START + 0x400; at += 4, value += 0x01010101)
    {
        REG(at) = value ^ 0xff00ff00;
        REG(at + 0x100000) = value ^ 0x00ffff00;
    }
    BARRIER();
    if (!until(MEMORY + 0x404, 0xf800, 0) || !until(MEMORY + 0x404, 1, 0)) return -1;
    for (at = PSRAM_START, value = 0; at < PSRAM_START + 0x400; at += 4, value += 0x01010101)
    {
        uint32_t here = REG(at), there = REG(at + 0x100000);
        if (here != (value ^ 0xff00ff00) || there != (value ^ 0x00ffff00)) return 0;
    }
    return 1;
}

ITCM static bool full(uint32_t row, uint32_t column, uint32_t rows, uint32_t columns)   /* did all pairs of this rectangle work? */
{
    const uint32_t mask = ((1u << columns) - 1) << column;
    if (row + rows > ANALOG_SIDE) return false;
    while (rows--)
        if ((now.out->works[row + rows] & mask) != mask) return false;
    return true;
}

/* The largest square of pairs that worked, made longer in the direction in which it can become longer; of equal ones the first.
   Returns the square's side. find_the_largest_window_of_2d_array 0x105aa6e0. */
ITCM static uint32_t window(uint32_t side)
{
    uint32_t best = 1, longest = 1;
    for (uint32_t row = 0; row < side; row++)
        for (uint32_t column = 0; column < side; column++)
        {
            uint32_t square = 0, rows, columns;
            while (full(row, column, square + 1, square + 1)) square++;
            if (square < best) continue;
            for (rows = square; full(row, column, rows + 1, square); rows++) {}
            for (columns = square; full(row, column, square, columns + 1); columns++) {}
            if (rows > columns) columns = square;
            else rows = square;
            if (square == best && (rows > columns ? rows : columns) <= longest) continue;
            best = square;
            longest = rows > columns ? rows : columns;
            now.out->window[0][0] = (uint8_t)row;
            now.out->window[0][1] = (uint8_t)(row + rows - 1);
            now.out->window[1][0] = (uint8_t)column;
            now.out->window[1][1] = (uint8_t)(column + columns - 1);
        }
    return best;
}

/* psram_xopi_calib 0x10b3d4: the DLL in its range for 200 MHz (hal_psram_phy_dll_range_dyn_config 0x10a108: 3, the last, so no other is tried),
   then all pairs of clock delay and receive delay up to one clock's length, in strides of an eighth of it, and the middle of the largest window. */
ITCM static int search(void)
{
    volatile struct analog_boot *out = now.out;
    uint32_t count, stride, side, clock, receive;
    bool good = true;

    out->dll[1] = dll_start(RANGE);
    out->range[1] = RANGE;
    if (now.no_bus) return ANALOG_REFUSED;
    if (!(out->dll[1] & 0x40))                                         /* the stock stops there */
        return failed(ANALOG_NO_LOCK, DIAG_DLL, DLL_WORD, out->dll[1], 0x40, 0x40);
    count = analog_read(DLL_WORD) & 0x3f;                               /* psramphy_dll_dly_in_get 0x105b1786 */
    if (count > 31) count = 31;                                         /* a delay has five bits: hal_psram_phy_dll_range_dyn_config 0x10a108 */
    stride = count > 7 ? count >> 3 : 1;
    side = count / stride + 1;
    out->stride = (uint8_t)stride;
    out->side = (uint8_t)side;
    delay(0x5005, 10, 0);
    for (uint32_t i = 0; i < side; i++)
        for (uint32_t j = 0; j < side; j++)
        {
            int works;
            delays(0, i * stride, j * stride);
            if (now.no_bus) return ANALOG_REFUSED;
            works = pair_works();
            if (works < 0) return ANALOG_BUSY;
            if (works) out->works[i] = (uint16_t)(out->works[i] | 1u << j);
        }
    uint32_t width = window(side);
    if (width < 3 || ACTED(ANALOG_ACT_NO_WINDOW))
        return failed(ANALOG_NO_WINDOW, DIAG_WINDOW, out->dll[1], stride, side, width);

    clock = (uint32_t)(out->window[0][0] + out->window[0][1]) * stride / 2;
    receive = (uint32_t)(out->window[1][0] + out->window[1][1]) * stride / 2;
    delays(0, clock, receive);
    delay(0x5015, 10, 0);
    delays(0x10, clock, receive);
    for (uint32_t i = 0; i < DELAYS; i++)
    {
        uint32_t read = analog_read(delay_registers[i]), bits = i & 1 ? 0x03e0 : 0x7fff;
        uint32_t wanted = i & 1 ? receive << 5 : (clock > 4 ? clock - 4 : clock) | clock << 5;
        if ((read & bits) != wanted)
        {
            failed(ANALOG_REFUSED, DIAG_READBACK, delay_registers[i], read, bits, wanted);
            good = false;
        }
        if (i < 4) out->delay[i][1] = (uint16_t)read;
    }
    return good && !now.no_bus ? 0 : ANALOG_REFUSED;
}

ITCM static bool delays_back(void)                                     /* BOOT2's range and delays instead of a search */
{
    bool good = true;
    now.out->dll_back = dll_start(now.range);
    if (!(now.out->dll_back & 0x40) && !now.no_bus)
        failed(ANALOG_NO_LOCK, DIAG_DLL, DLL_WORD, now.out->dll_back, 0x40, 0x40);
    if (!(now.out->dll_back & 0x40)) good = false;                      /* BOOT2's calibration stops there */
    for (uint32_t i = 0; i < DELAYS; i++)
        if (!analog_set(delay_registers[i], 0, now.delays[i], 0xffff, false)) good = false;
    return good;
}

/* ---- the change -------------------------------------------------------------------------------------- */

ITCM static void clocks_down(void)                                      /* hal_cmu_sys_set_freq(7) 0x104120, hal_cmu_sys_module_init 0x10195b72 */
{
    memory_clock(false);
    change(CMU + 0x70, 0x600000, 0x600000);
    REG(CLOCK) = 0x300;
    REG(CLOCK_CLEAR) = 0x02000c40;
    REG(CLOCK_CLEAR) = 0x1000;
    REG(CLOCK_CLEAR) = 0x20;
    REG(CLOCK_CLEAR) = DOUBLER_BITS;
    (void)REG(CLOCK);
    BARRIER();
}

ITCM static void clocks_up(void)                                        /* hal_cmu_osc_x2_enable 0x10196052, ..._x4_ 0x1019606c, then the processor as it was */
{
    REG(CLOCK) = 0x4000;
    wait_us(50);
    REG(CLOCK) = 0x2000;
    REG(CLOCK) = 0x10000;
    REG(CLOCK) = 0x8000;
    REG(CMU + 0x70) = now.dividers;
    REG(CLOCK) = now.clock & CORE_BITS;
    REG(CLOCK_CLEAR) = CORE_BITS & ~now.clock;
    (void)REG(CLOCK);
    BARRIER();
}

ITCM static bool trims(bool back)
{
    uint32_t trim = 0, kept = 0, phy;
    bool good = true;
    for (uint32_t i = 0; i < STEPS; i++)
    {
        uint32_t address = 0x2000 | (steps[i].number & 0xfff), set = steps[i].set, old, value;
        if (!steps[i].number)
        {
            wait_ticks(1);
            continue;
        }
        if (steps[i].number & TRIM && back) set = boot2_trims[trim];
        old = steps[i].number & AGAIN ? kept : analog_read(address);
        value = (old & ~(uint32_t)steps[i].clear) | set;
        if (steps[i].number & KEEP) kept = value;
        if (!(steps[i].number & TRIM)) analog(address, (int32_t)value);
        else if (!analog_set(address, old, value, steps[i].clear, !back)) good = false;
        if (steps[i].number & TRIM) trim++;
    }
    interface_reset();
    phy = analog_read(PHY_TRIM);
    if (!analog_set(PHY_TRIM, phy, back ? now.phy_trim : (phy & ~PHY_TRIM_BITS) | PHY_TRIM_SET, PHY_TRIM_BITS, !back)) good = false;
    return good && !now.no_bus;
}

/* A register of the table outside the trims, at its first step `i`: the bits the table changes in it and what it makes of them in the end.
   0 = not such a register, or not its first step. */
ITCM static uint32_t whole(uint32_t i, uint32_t *end)
{
    uint32_t bits = 0, kept = 0, value = now.before[i];
    if (!steps[i].number || steps[i].number & TRIM) return 0;
    for (uint32_t j = 0; j < STEPS; j++)
        if ((steps[j].number & 0xfff) == (steps[i].number & 0xfff))
        {
            if (j < i) return 0;
            bits |= steps[j].clear;
            value = ((steps[j].number & AGAIN ? kept : value) & ~(uint32_t)steps[j].clear) | steps[j].set;
            if (steps[j].number & KEEP) kept = value;
        }
    *end = value;
    return bits;
}

/* Before the first write: BOOT2 has run these steps with the same numbers, so outside the trims they must end where they begin. If not, this is
   another BOOT2 or the table is wrong, and a PLL would change its frequency. The record says which; `read` is what is there, nothing was written. */
ITCM static bool same_steps(void)
{
    bool same = true;
    for (uint32_t i = 0; i < STEPS; i++)
    {
        uint32_t end, bits = whole(i, &end);
        if (!bits || end == now.before[i] || steps[i].number == 0xc4e || steps[i].number == 0xc73) continue;    /* those two are pulses: may end by themselves */
        same = false;
        note(0x2000 | (steps[i].number & 0xfff), now.before[i], end, now.before[i]);
        failed(ANALOG_OTHER_VALUES, DIAG_READBACK, 0x2000 | (steps[i].number & 0xfff), now.before[i], bits, end);
    }
    return same;
}

/* After them: for the record, if one reads other than before all the same (the pulses, or a state that shows there). On the way back all get the old bits. */
ITCM static void others(bool back)
{
    for (uint32_t i = 0; i < STEPS; i++)
    {
        uint32_t end, value, bits = whole(i, &end);
        if (!bits) continue;
        value = analog_read(0x2000 | (steps[i].number & 0xfff));
        if (!((value ^ now.before[i]) & bits)) continue;
        if (back) analog(0x2000 | (steps[i].number & 0xfff), (int32_t)((value & ~bits) | (now.before[i] & bits)));
        else if (now.entries < ANALOG_ENTRIES - 2) note(0x2000 | (steps[i].number & 0xfff), now.before[i], end, value);        /* the supply needs two */
    }
}

/* One write for each register, up and, on the way back, down: pmu_dcdc_ana_set_volt 0x10c804. Then time to settle. The other half of 75 is the
   level of another supply (microphones): it stays what look() has read and agreed with. */
ITCM static bool supply(uint32_t level, bool back)
{
    bool good = analog_set(0x47, analog_read(0x47), level << 8 | level, 0xffff, !back);
    good = analog_set(0x75, analog_read(0x75), (now.vana_75 & 0xff00u) | level, 0xffff, !back) && good;
    wait_us(2000);
    return good;
}

/* Everything once, forward or back. Nothing is cut short after the first clock: the clocks have to come back in any case. The supply goes up after the
   trims and down before them: the new trims at the old level are a state every start of the stock goes through, the old ones at the new level are not. */
ITCM static int go(bool back)
{
    uint32_t extra = back ? ANALOG_BACK : 0;
    int result = 0;

    stage(ANALOG_MEMORY_IDLE | extra);
    if (!back && !memory_idle()) return ANALOG_BUSY;                    /* nothing written yet */
    stage(ANALOG_FLASH_SLOW | extra);
    if (!flash_slow() && !back) return ANALOG_BUSY;
    stage(ANALOG_CLOCKS_DOWN | extra);
    clocks_down();
    if (back)
    {
        stage(ANALOG_SUPPLY | extra);
        if (!supply(now.vana, true)) result = ANALOG_REFUSED;
    }
    stage(ANALOG_TRIMS | extra);
    if (!trims(back)) result = ANALOG_REFUSED;
    others(back);
    stage(ANALOG_CLOCKS_UP | extra);
    clocks_up();
    if (!back)
    {
        stage(ANALOG_SUPPLY);
        if (!result && !supply(now.vana + VANA_STEP, false)) result = ANALOG_REFUSED;
    }
    stage(ANALOG_FLASH_FAST | extra);
    if (!flash_fast())
    {
        if (!result) result = ANALOG_BAD_FLASH;
        flash_slow();                                                   /* so that the caller can be read at all */
    }
    stage(ANALOG_MEMORY_START | extra);
    if (!memory_start() && !result) result = now.no_bus ? ANALOG_REFUSED : ANALOG_BUSY;
    if (!back) now.out->dll_slow = (uint16_t)now.dll_count;
    stage(ANALOG_SEARCH | extra);
    if (back) result = delays_back() || result ? result : ANALOG_REFUSED;
    else if (!result) result = search();
    stage(ANALOG_MEMORY_UP | extra);
    if (!run(finish) && !result) result = ANALOG_BUSY;
    if (!result && !memory_good(back ? 2 : 1, true)) result = ANALOG_BAD_MEMORY;
    now.out->clock[1] = REG(CLOCK);
    return result;
}

/* The NOR0 and PSRAM controller and PHY words as BOOT2 leaves them, read once at every boot: R8 keeps them while the system clock is
   raised to 0x13 (sysfreq.c), so these lines are what to compare with the stock's live words at 0x13. Configuration and state
   registers only, no command, FIFO or clear register: reading them changes nothing. The two NOR words come from look()'s own reads
   (now.flash_timing, now.flash_delay): only the functions that own NOR0 hold its addresses (tests/boot/test_image.py test_nor). */
static struct { char format[64]; uint32_t at[8]; } memory_words[] IN_RAM = {
    { "analog: entry nor14/380=%/% mc00/0c/20/24/28/2c=%/%/%/%/%/%",
      { 0, 0, MEMORY + 0x00, MEMORY + 0x0c, MEMORY + 0x20, MEMORY + 0x24, MEMORY + 0x28, MEMORY + 0x2c } },
    { "analog: entry mc34/48/9c/a0/a4/e8/140=%/%/%/%/%/%/%",
      { MEMORY + 0x34, MEMORY + 0x48, MEMORY + 0x9c, MEMORY + 0xa0, MEMORY + 0xa4, MEMORY + 0xe8, MEMORY + 0x140 } },
    { "analog: entry mc50-6c=%/%/%/%/%/%/%/%",
      { MEMORY + 0x50, MEMORY + 0x54, MEMORY + 0x58, MEMORY + 0x5c, MEMORY + 0x60, MEMORY + 0x64, MEMORY + 0x68, MEMORY + 0x6c } },
    { "analog: entry mc70-8c=%/%/%/%/%/%/%/%",
      { MEMORY + 0x70, MEMORY + 0x74, MEMORY + 0x78, MEMORY + 0x7c, MEMORY + 0x80, MEMORY + 0x84, MEMORY + 0x88, MEMORY + 0x8c } },
    { "analog: entry mc200/204/20c/400/404=%/%/%/%/%",
      { MEMORY + 0x200, MEMORY + 0x204, MEMORY + 0x20c, MEMORY + 0x400, MEMORY + 0x404 } },
    { "analog: entry mc224-240=%/%/%/%/%/%/%/%",
      { MEMORY + 0x224, MEMORY + 0x228, MEMORY + 0x22c, MEMORY + 0x230, MEMORY + 0x234, MEMORY + 0x238, MEMORY + 0x23c, MEMORY + 0x240 } },
    { "analog: entry mc244-260=%/%/%/%/%/%/%/%",
      { MEMORY + 0x244, MEMORY + 0x248, MEMORY + 0x24c, MEMORY + 0x250, MEMORY + 0x254, MEMORY + 0x258, MEMORY + 0x25c, MEMORY + 0x260 } },
    { "analog: entry mc264-278=%/%/%/%/%/%",
      { MEMORY + 0x264, MEMORY + 0x268, MEMORY + 0x26c, MEMORY + 0x270, MEMORY + 0x274, MEMORY + 0x278 } },
    { "analog: entry phy04/20/40/44/48/4c=%/%/%/%/%/%",
      { PHY + 0x04, PHY + 0x20, PHY + 0x40, PHY + 0x44, PHY + 0x48, PHY + 0x4c } },
};

ITCM static void log_memory(void)
{
    for (unsigned line = 0; line < sizeof memory_words / sizeof *memory_words; line++) {
        uint32_t words[8];
        for (unsigned i = 0; i < 8; i++)
            words[i] = memory_words[line].at[i] ? REG(memory_words[line].at[i]) : 0;
        if (!line) {
            words[0] = now.flash_timing;
            words[1] = now.flash_delay;
        }
        log_words(memory_words[line].format, words);
    }
}

/* Reads only, but for the PSRAM test and the bus's own registers. 0 = to do, 1 = the stock's values are there already. */
ITCM static int look(void)
{
    static char clock_line[] IN_RAM = "analog: entry cmu60=% cmu64=% cmu70=% e4=% aon4c=% aon184=%";
    static char phy_line[] IN_RAM = "analog: entry 5051=% 5052=% phy50=% phy58=%";
    static char delay_line[] IN_RAM = "analog: entry 5005/06/25/26=%/%/%/% 5015/16/35/36=%/%/%/%";
    volatile struct analog_boot *out = now.out;
    uint32_t trim = 0, is_old = 0, is_new = 0, level, chip, pmu, type, supply_again;
    uint32_t trim_address = 0, trim_value = 0;
    uint32_t clocks[6], phy[4], delays_at_entry[DELAYS];

    now.clock = out->clock[0] = out->clock[1] = REG(CLOCK);
    now.dividers = REG(CMU + 0x70);
    now.flash_timing = REG(NOR + 0x14);
    now.flash_delay = REG(NOR + 0x380);
    now.flash_gate = REG(CMU + 0x14) & 2;
    now.memory_power = REG(MEMORY + 0x24);
    now.memory_gates = REG(MEMORY + 0xe8);
    now.flash_sum = flash_sum();

    clocks[0] = now.clock;
    clocks[1] = REG(CLOCK_CLEAR);
    clocks[2] = now.dividers;
    clocks[3] = REG(CMU + 0xe4);
    clocks[4] = REG(AON + 0x4c);
    clocks[5] = REG(AON + 0x184);
    log_words(clock_line, clocks);
    log_memory();

    if (!bus_open()) return ANALOG_NO_BUS;
    chip = analog_read(0x7000);
    if (now.no_bus) return ANALOG_NO_BUS;
    if (chip >> 4 != 0x170)
        return failed(ANALOG_NO_BUS, DIAG_ID, 0x7000, chip, 0xfff0, 0x1700);
    /* bits 0-3: the power chip's metal revision, as with the stock's read_hw_metal_id 0x101912c0; it changes nothing written here */
    pmu = analog_read(0x0000);
    type = pmu >> 4 == 0x18f ? analog_read(0x0001) : 0;
    if (now.no_bus) return ANALOG_NO_BUS;
    if (pmu >> 4 != 0x18f || type != 0x0650)
        return failed(ANALOG_OTHER_PMU, DIAG_ID, 0, pmu, 1, type);

    level = now.clock & CORE_BITS & ~0x40u;                             /* crystal, x 2 (BOOT2's) or x 4, no PLL; the divider is in CMU + 70 */
    if ((level != 0x300 && level != 0x700 && level != 0x500) || (now.clock & DOUBLER_BITS) != DOUBLERS_ON)
        return failed(ANALOG_OTHER_CLOCKS, DIAG_CORE, now.clock, level, now.dividers, DOUBLER_BITS);
    level = now.clock & FLASH_BITS;
    if (level != 0 && level != 2 && level != 4)
        return failed(ANALOG_OTHER_CLOCKS, DIAG_FLASH_CLOCK, now.clock, level, now.flash_timing, now.flash_delay);
    if ((clocks[4] & MEMORY_CLOCK) != 0x00c00000 || !(clocks[5] & 0x2000) || (clocks[3] & 7) != 2)
        return failed(ANALOG_OTHER_CLOCKS, DIAG_MEMORY_CLOCK, clocks[4], clocks[5], clocks[3], MEMORY_CLOCK);
    if (now.memory_power != 0xa || now.memory_gates & 0x1f)             /* else the next access may not wake it */
        return failed(ANALOG_OTHER_CLOCKS, DIAG_CONTROLLER, now.memory_power, now.memory_gates, REG(MEMORY + 0x404), REG(MEMORY + 0xa4));
    out->dll[0] = out->dll[1] = analog_read(DLL_WORD);
    phy[0] = out->dll[0];
    phy[1] = analog_read(DLL_RANGE);
    phy[2] = REG(PHY + 0x50);
    phy[3] = REG(PHY + 0x58);
    log_words(phy_line, phy);
    now.range = phy[1] >> 11 & 3;
    out->range[0] = out->range[1] = now.range;
    for (uint32_t i = 0; i < DELAYS; i++)
    {
        now.delays[i] = analog_read(delay_registers[i]);
        delays_at_entry[i] = now.delays[i];
        if (i < 4) out->delay[i][0] = out->delay[i][1] = now.delays[i];
    }
    log_words(delay_line, delays_at_entry);
    if (now.no_bus) return ANALOG_NO_BUS;
    /* BOOT2 releases the overrides after calibration. The code does not tell us what 5051 then reads on silicon. */
    if (!(out->dll[0] & 0x40))
        return failed(ANALOG_OTHER_CLOCKS, DIAG_DLL, DLL_WORD, out->dll[0], 0x40, 0x40);

    for (uint32_t i = 0; i < STEPS; i++)
    {
        if (!steps[i].number) continue;
        now.before[i] = analog_read(0x2000 | (steps[i].number & 0xfff));
        if (!(steps[i].number & TRIM)) continue;
        if ((now.before[i] & steps[i].clear) == boot2_trims[trim]) is_old++;
        else if (!trim_address)
        {
            trim_address = 0x2000 | (steps[i].number & 0xfff);
            trim_value = now.before[i];
        }
        if ((now.before[i] & steps[i].clear) == steps[i].set) is_new++;
        trim++;
    }
    now.phy_trim = analog_read(PHY_TRIM);
    if ((now.phy_trim & PHY_TRIM_BITS) == PHY_TRIM_SET) is_new++;       /* BOOT2 leaves this one alone, whatever is in it */
    level = analog_read(0x47);
    now.vana_75 = analog_read(0x75);
    supply_again = now.vana_75;
    if (level >> 8 == (level & 0xff) && (now.vana_75 & 0xff) == (level & 0xff)) supply_again = analog_read(0x75);
    if (now.no_bus) return ANALOG_NO_BUS;
    if (level >> 8 != (level & 0xff) || (now.vana_75 & 0xff) != (level & 0xff) || supply_again != now.vana_75)
        return failed(ANALOG_OTHER_VALUES, DIAG_SUPPLY, level, now.vana_75, supply_again, now.phy_trim);
    level &= 0xff;
    if (is_new == TRIMS + 1 && level >= VANA_LOW + VANA_STEP && level <= VANA_HIGH + VANA_STEP) return 1;
    if (is_old != TRIMS || level < VANA_LOW || level > VANA_HIGH)
        return failed(ANALOG_OTHER_VALUES, DIAG_TRIMS, trim_address, trim_value, level, now.phy_trim);
    if (!same_steps()) return ANALOG_OTHER_VALUES;
    now.vana = (uint8_t)level;
    return 0;
}

ITCM static int boot(volatile struct analog_boot *out)
{
    int result;
    if (!memory_good(0, false)) return ANALOG_BAD_MEMORY;               /* before anything was done: not ours to repair */
    result = look();
    if (result)
    {
        out->intact = 1;
        return result < 0 ? result : 0;
    }
    result = go(false);
    if (!result) stage(ANALOG_DONE);
    else if (result == ANALOG_BUSY && out->stage < ANALOG_CLOCKS_DOWN) out->intact = memory_good(2, false);       /* nothing has changed yet */
    else
    {
        now.no_bus = false;
        out->intact = go(true) == 0;
    }
    return result;
}

ITCM int analog_boot(volatile struct analog_boot *out)
{
    uint32_t start = REG(AON + 0x50);
    int result;
    now.out = out;
    now.entries = 0;
    now.no_bus = false;
    now.logged = now.log_count = 0;
    for (uint32_t i = 1; i < sizeof *out / 4; i++) ((volatile uint32_t *)out)[i] = 0;           /* `result` is the caller's */
    for (uint32_t i = 0; i < 3; i++) out->wrong[i] = out->wrong_at[i] = ANALOG_NOT_TRIED;
    BARRIER();
    result = boot(out);
    out->us = (REG(AON + 0x50) - start) * 61;
    BARRIER();
    return result;
}

/* ---- later ------------------------------------------------------------------------------------------- */

static uint32_t own_block[CHECKED / 4] __attribute__((section(".psram"), aligned(32)));      /* nobody touches it through the cache */

ITCM uint32_t analog_check(uint32_t *first)
{
    static uint32_t round;
    uint32_t at = (uint32_t)(uintptr_t)own_block + 0x20000000, end = at + sizeof own_block, wrong = 0, bad = ANALOG_NOT_TRIED;
#if BSP_DSP
    if (end > PSRAM_END)                   /* the linker also keeps this block below the DSP guard */
    {
        if (first) *first = at;
        return 1;
    }
#endif
    if (round) wrong = blocks(at, end, sizeof own_block, sizeof own_block, round, false, &bad);        /* from the last time: has it been refreshed all the while? */
    for (uint32_t i = 0; i < 2; i++)
    {
        round++;
        blocks(at, end, sizeof own_block, sizeof own_block, round, true, &bad);
        wrong += blocks(at, end, sizeof own_block, sizeof own_block, round, false, &bad);
    }
    if (ACTED(ANALOG_ACT_WARM) && !wrong++) bad = at;
    if (wrong && first) *first = bad;
    return wrong;
}
