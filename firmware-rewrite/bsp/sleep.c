/* Deep sleep of the processor as StrixOS 1.0.4.12 does it, in its mode 1: docs/hw/power.md section 6. Addresses are the stock's.
 *
 * The stock's order (hal_sleep_proc 0x12eb38), and what of it is here:
 *   analog_sleep          codec's analog part, chip 1 register 0x22 bit 4 on                          yes
 *   hal_gpadc_sleep       only if its battery divider is on; ours never switches it on                    -
 *   pmu_sleep             chip 5 register 0x8b bit 6 off; PMU 0x84 and 0x164 by pmu_open's state        0x8b only, below
 *   hal_wdt_sleep         gates the watchdog's clock                                                    NO: it keeps running
 *   dma, uart, l2cache, cache, spi sleep                                                                  nothing in mode 1
 *   hal_psram_sleep       power-down command                                                           yes
 *   hal_norflash_sleep    deep power-down of the NOR                                                   NO: standby, see asleep()
 *   hal_fast_timer_sleep  6 MHz counter put right afterwards                                           in software instead
 *   hal_sleep_irq_pending, hal_cmu_lpu_sleep(1)                                                         yes, from ITCM
 *   and back in reverse order.
 * PMU 0x84 bit 5 and 0x164 bit 13 follow flags that the stock's pmu_open sets (0x20106f04, 0x2010421e), which our image does not run:
 * they stay as the second stage left them. The record of the register comparison is tests/power/sleep_compare.py. */
#include "sleep.h"
#include "sysfreq.h"

#include <errno.h>
#include <stddef.h>

/* ---- pure logic ---------------------------------------------------------------------------------------- */

uint64_t sleep_lost_us(uint32_t slow_counts, int64_t fast_us, uint32_t counters)
{
    if (counters < 11000 || counters > 12500) counters = 11719;         /* 6 MHz x 32 / 16384 */
    int64_t slow_us = (int64_t)(((uint64_t)slow_counts * counters + 96) / 192);     /* 32 slow counts = `counters` / 6 us */
    return slow_us > fast_us ? (uint64_t)(slow_us - fast_us) : 0;
}

bool sleep_dll_locked(uint16_t word) { return (word & 0x1c0) == 0x40; }

#if DEEP_SLEEP && !defined(BSP_HOST)

#include "boot.h"
#include "boot_private.h"
#include "bt.h"
#include "input.h"

#define ITCM __attribute__((section(".itcm"), noinline, long_call, optimize("no-jump-tables", "no-tree-loop-distribute-patterns")))
#define INLINE static inline __attribute__((always_inline))
#define R(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define DSB() __asm__ volatile("dsb sy" ::: "memory")

enum
{
    SYS = 0x40000000u,                  /* clock unit of the AP */
    AON_ = 0x40080000u,                 /* always-on clock unit */
    SPI = 0x4000a000u,                  /* the PMU's bus */
    MC = 0x40320000u,                   /* PSRAM controller */
    PSC = 0x40085000u,
    DMA = 0x401a0000u,
    SCR = 0xe000ed10u, ICSR = 0xe000ed04u, ISER = 0xe000e100u, ISPR = 0xe000e200u,
    LIMIT = 4000000u,                   /* polls: more than 10 ms at any clock */
    WATCHDOG_LINE = 10, ALARM_LINE = 59,
};

static volatile unsigned holds;
static struct sleep_status sleep_state;     /* unique name: tests/power/emulator.py reads it */

void sleep_hold(unsigned who, bool hold)
{
    uint32_t state;
    __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(state)::"memory");
    holds = hold ? holds | who : holds & ~who;
    __asm__ volatile("msr primask, %0" :: "r"(state) : "memory");
}

void sleep_status(struct sleep_status *out)
{
    uint32_t state;
    __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(state)::"memory");
    *out = sleep_state;
    __asm__ volatile("msr primask, %0" :: "r"(state) : "memory");
}

/* ---- while NOR sleeps: ITCM only, no calls out, no division ---------------------------------------------- */

INLINE uint32_t slow_now(void) { return R(AON_ + 0x50); }

INLINE void slow_wait(uint32_t counts)          /* hal_sys_timer_delay 0x114918 */
{
    uint32_t start = slow_now();
    for (uint32_t polls = LIMIT; slow_now() - start < counts && polls; polls--) {}
}

INLINE void fast_wait_us(uint32_t us)           /* hal_sys_timer_delay_us 0x11492c */
{
    uint32_t start = R(SYS + 0x288);
    for (uint32_t polls = LIMIT; R(SYS + 0x288) - start < us * 6 && polls; polls--) {}
}

/* hal_memsc_aon_lock 0x1146e8 (lock 0), which iomux_lock 0x114330 waits for. The other processors take it for pads and clocks. */
INLINE bool pads_lock(void)
{
    for (uint32_t polls = LIMIT; polls; polls--)
        if (R(AON_ + 0x100) & 1) return true;
    return false;
}

/* hal_psc_core_ram_ret_sleep 0x12db0c with the masks hal_psc_core_init_ram_ret_mask 0x1019563a sets at the stock's start: 24 RAM
 * blocks of this core kept (hal_cmu_sys_ram_sleep_cfg 0x113cec), none of the other cores' and no shared one. Inside iomux_lock. */
INLINE void ram_kept(void)
{
    bool locked = pads_lock();
    R(AON_ + 0x88) = (R(AON_ + 0x88) & ~0xffff0000u) | 0x0000ffffu;
    R(AON_ + 0x90) = (R(AON_ + 0x90) & ~0x00ff0000u) | 0x000000ffu;
    R(PSC + 0x174) &= ~0x3fu;
    if (locked) R(AON_ + 0x100) = 1;
}

/* hal_cmu_lpu_sleep 0x12e588 in mode 1, statement by statement. `wake`: the four masks; the stock copies the NVIC's enable words. */
INLINE void lpu_sleep(const uint32_t wake[4])
{
    uint32_t aon_4c, aon_04, spi_04, spi_88, cmu_00, cmu_178, cmu_10, cmu_160, cmu_60, cmu_70, cmu_8c, cmu_150, cmu_e4, v;

    ram_kept();
    aon_4c = R(AON_ + 0x4c);
    aon_04 = R(AON_ + 0x04);
    spi_04 = R(SPI + 0x04);
    spi_88 = R(SPI + 0x88);
    R(SPI + 0x04) = R(SPI + 0x04) & ~0x180u;
    R(SPI + 0x80) = R(SPI + 0x80) | 1;
    R(SPI + 0x88) = R(SPI + 0x88) & ~2u;
    cmu_00 = R(SYS + 0x00);
    cmu_178 = R(SYS + 0x178);
    cmu_10 = R(SYS + 0x10);
    cmu_160 = R(SYS + 0x160);
    cmu_60 = R(SYS + 0x60);
    cmu_70 = R(SYS + 0x70);
    cmu_8c = R(SYS + 0x8c);
    R(SYS + 0x70) = R(SYS + 0x70) | 0x600000;
    cmu_150 = R(SYS + 0x150);
    R(SYS + 0x150) = 0;
    R(SYS + 0x14) = 0x00200002;
    R(SYS + 0x17c) = 0x08200200;
    R(SYS + 0x04) = 0x20040040;
    (void)R(SYS + 0x04);
    DSB();
    bool locked = pads_lock();
    R(SYS + 0x1e0) = R(SYS + 0x1e0) | 0x249;
    if (locked) R(AON_ + 0x100) = 1;
    R(SYS + 0x84) = wake[0];
    R(SYS + 0x88) = wake[1];
    R(SYS + 0x1d4) = wake[2];
    R(SYS + 0x21c) = wake[3];
    v = R(SYS + 0x58);
    v = cmu_8c & 0x60 ? (v & ~0x1e000000u) | 0x16000000u : (v & ~0x04000000u) | 0x1a000000u;
    R(SYS + 0x58) = v;
    R(SYS + 0x60) = 0x300;
    R(SYS + 0x64) = 0x02000c40;
    R(SYS + 0x64) = 0x1000;
    R(SYS + 0x64) = 0x20;
    DSB();
    cmu_e4 = R(SYS + 0xe4);
    R(SYS + 0xe8) = 0xf0;
    R(SYS + 0xe8) = 0x0f;
    DSB();
    if (!(cmu_8c & 0x20))
    {
        R(AON_ + 0x4c) = aon_4c & ~1u;
        (void)R(AON_ + 0x4c);
        R(SYS + 0x64) = 0x180;
        DSB();
    }
    R(SCR) = 4;                                 /* SLEEPDEEP: mode 1 */
    DSB();
    __asm__ volatile("wfi" ::: "memory");
    if (!(cmu_8c & 0x20))
    {
        slow_wait(0x16);
        R(SYS + 0x60) = 0x100;
        R(SYS + 0x64) = 0x40;
        (void)R(SYS + 0x60);
        R(AON_ + 0x4c) = aon_4c;
        (void)R(AON_ + 0x4c);
        DSB();
    }
    if (cmu_60 & 0x14000) R(SYS + 0x60) = cmu_60 & 0x14000;
    if (cmu_e4 & 0xf)
    {
        R(SYS + 0xe4) = cmu_e4 & 0xf;
        (void)R(SYS + 0xe4);
        DSB();
        uint32_t start = slow_now();
        for (uint32_t polls = LIMIT; slow_now() - start <= 3 && polls; polls--) {}
    }
    if (cmu_e4 & 0xf0)
    {
        R(SYS + 0xe4) = cmu_e4;
        (void)R(SYS + 0xe4);
        DSB();
    }
    if (!(cmu_e4 & 0xf) && (cmu_60 & 0x14000)) fast_wait_us(50);
    R(SYS + 0x60) = cmu_60 & 0x20;
    R(SYS + 0x60) = cmu_60 & 0x1000;
    R(SYS + 0x60) = cmu_60;
    R(SYS + 0x64) = ~cmu_60;
    R(SYS + 0x70) = cmu_70;
    (void)R(SYS + 0x70);
    DSB();
    R(SPI + 0x80) = R(SPI + 0x80) & ~1u;
    R(SPI + 0x04) = spi_04;
    R(SPI + 0x88) = spi_88;
    if (cmu_00 & 0x20040040)
    {
        R(SYS + 0x00) = cmu_00;
        R(SYS + 0x178) = cmu_178;
        R(SYS + 0x10) = cmu_10;
        R(SYS + 0x160) = cmu_160;
        (void)R(SYS + 0x10);
        DSB();
        fast_wait_us(2);
    }
    R(SYS + 0x150) = cmu_150;
    R(SCR) = 0;
    (void)aon_04;                               /* the stock writes it back only in modes other than 1 */
}

/* The clocks off until a line in `wake` calls, and back; from ITCM, because the NOR controller's clock changes with them. Returns false
 * if an interrupt was already pending: then the stock, too, goes straight back (hal_sleep_proc 0x12ef58).
 * The stock puts the NOR into deep power-down around this (hal_norflash_sleep 0x1014ac, 0xb9; 0xab after it). Ours leaves it in standby:
 * a reset in that window, by the watchdog or the key, must find a NOR the boot ROM can read, and nobody has read the ROM. power.md. */
ITCM static bool asleep(const uint32_t wake[4])
{
    if (R(ICSR) & 0x1ff000u) return false;
    lpu_sleep(wake);
    __asm__ volatile("dsb sy\n\tisb sy" ::: "memory");
    return true;
}

/* ---- around it: from NOR ---------------------------------------------------------------------------------- */

static bool mc_until(uint32_t mask, uint32_t value)
{
    for (uint32_t start = R(AON_ + 0x50), polls = LIMIT; polls && R(AON_ + 0x50) - start <= 33; polls--)     /* 2 ms by the slow counter */
        if ((R(MC + 0x404) & mask) == value) return true;
    return false;
}

/* hal_psram_sleep 0x10ae04. The stock waits for ever; we give up after 2 ms each and undo it, see psram_on(). */
static uint32_t psram_down_at;
static bool psram_off(void)
{
    if ((R(MC + 0x404) & 0xf0000) == 0x20000)
    {
        psram_down_at = R(AON_ + 0x50);
        return true;
    }
    if (!mc_until(0xf800, 0) || !mc_until(1, 0)) return false;
    R(MC + 0xe8) = 0x1f;
    R(MC + 0x24) = 8;                           /* hal_psram_mc_auto_lowpower_disable 0x10a898 */
    if (!mc_until(0xf0000, 0x40000)) return false;
    R(MC + 0x04) = 0x10;                        /* hal_psram_mc_set_cmd_pd 0x10a44c */
    if (!mc_until(1, 0) || !mc_until(0xf0000, 0x20000)) return false;
    uint32_t start = R(SYS + 0x288);
    while (R(SYS + 0x288) - start < 60) {}      /* 10 us */
    psram_down_at = R(AON_ + 0x50);             /* 0x20106cc0 in the stock */
    return true;
}

/* hal_psram_wakeup 0x10ae68. In mode 1 the stock lets the next access wake PSRAM; these glasses only ever take its mode 4, which wakes the
 * chip with a NOP command and 200 us (0x10ae7c..0x10aea6), after clearing 0x80 if it slept more than 3 slow counts. That is done here
 * (hardware review, coordinator): the controller keeps its power in mode 1, so its full new start (psram_wakeup_init) is not needed. A
 * controller that does not finish the command: reset, rather than running on with PSRAM that may not answer. */
static void psram_on(bool asleep)
{
    if (asleep)
    {
        uint32_t keep = R(MC + 0x80);
        if (R(AON_ + 0x50) - psram_down_at > 3) R(MC + 0x80) = 0;
        uint32_t start = R(SYS + 0x288);
        R(MC + 0x04) = 0x20;                    /* hal_psram_mc_set_cmd_nop 0x10a45c */
        if (!mc_until(1, 0)) boot_panic(__FILE__, __LINE__, "PSRAM did not finish the wake-up command", R(MC + 0x404));
        uint32_t took = (R(SYS + 0x288) - start) / 6;
        R(MC + 0x80) = keep;
        start = R(SYS + 0x288);
        while (R(SYS + 0x288) - start < 1200) {}        /* 200 us */
        sleep_state.psram_wake_us = took;
    }
    R(MC + 0x24) = 0xa;
    R(MC + 0xa4) = 0x7d0;
    R(MC + 0xe8) &= ~0x1fu;                     /* hal_psram_mc_clock_gate_enable 0x10a3fc: bits 0..4 cleared */
}

/* The stock's checks before it goes deep (hal_sleep_proc 0x12ee64..0x12eea8): low-power clock switch, DMA, serial output. */
static bool busy(void)
{
    if ((R(SYS + 0x8c) & 0xa0) == 0x20) return true;    /* hal_cmu_sys_lpu_busy 0x103f84 */
    if (R(DMA + 0x1c) & 0x3f) return true;              /* hal_dma_busy 0x105b781c */
    if (R(UART_BASE + 0x18) & 8) return true;           /* PL011 busy: hal_trace_busy 0x10ba2c waits for its output */
    return false;
}

void board_alarm_arm_us(uint32_t us);                   /* board/chip/best1700_chip.c */
void board_alarm_again(void);

static bool refuse(enum sleep_refusal why)
{
    sleep_state.refused[why]++;
    return false;
}

/* Canaries in two places of our RAM, for the reviewer's question whether mode 1 keeps all of it: .bss low in DTCM, and the spare RAM
 * behind the records (boot.h, BOOT_RAM_SPARE). */
static volatile uint32_t canary_low;
#define CANARY_HIGH (*(volatile uint32_t *)(uintptr_t)(BOOT_RAM_SPARE + 0x100))
static uint16_t dll_first;                              /* the PSRAM DLL word before the first deep sleep */

static uint32_t note_since;                             /* bits 23..12 of the note: seconds to the last switch-on */

static void note(uint32_t state, uint32_t low)
{
    boot_note(BOOT_NOTE_SLEEP, state << 24 | note_since << 12 | (low & 0xfff));
}

static void switch_off(uint32_t state, uint32_t low)
{
    note(state, low);
    sleep_state.on = false;
    sleep_state.off = true;
}


/* One word of PSRAM, written through the cache before the sleep, read past it after (boot.c's MPU table: 0x18.. cached, 0x38.. not). */
static volatile uint32_t psram_word __attribute__((section(".psram")));
#define PSRAM_PAST_CACHE(p) (*(volatile uint32_t *)((uintptr_t)(p) + 0x20000000u))

/* After a wake-up, before anything else uses PSRAM: the stock's mode 1 trusts the PSRAM's DLL to lock again by itself (it starts the
 * PHY anew only in mode 4, psram_wakeup_init 0x12d6d4). Not locked: reset, as with any PSRAM that does not answer. Moved: noted, and no
 * more deep sleep in this run. */
static void after_wake(uint32_t canary)
{
    uint16_t dll = 0;
    uint32_t lost = (canary_low != canary) | (CANARY_HIGH != canary) << 1;
    if (lost) switch_off(SLEEP_RAM_LOST, lost);
    /* The DLL first: up to 2 ms to lock again, as the stock allows one (psramphy_dll_wait_lock 0x105b1720: 32 slow counts). Only then PSRAM. */
    for (uint32_t start = R(AON_ + 0x50), read = 0;;)
    {
        read += io_analog_read(5, 0x51, &dll) == 0;
        if (read && sleep_dll_locked(dll)) break;
        if (R(AON_ + 0x50) - start > 32)
        {
            if (!read) boot_panic(__FILE__, __LINE__, "PMU bus never free to check the PSRAM DLL", 0);
            boot_panic(__FILE__, __LINE__, "PSRAM DLL not locked after deep sleep", dll);
        }
    }
    if ((dll & 0x3f) != (dll_first & 0x3f)) switch_off(SLEEP_DLL_MOVED, (dll_first & 0x3fu) << 6 | (dll & 0x3fu));
    if (PSRAM_PAST_CACHE(&psram_word) != canary) boot_panic(__FILE__, __LINE__, "PSRAM lost a word over deep sleep", PSRAM_PAST_CACHE(&psram_word));
}

static volatile bool test_armed;

int sleep_test_arm(void)
{
    if (!DEEP_SLEEP_TEST || boot_now()->notes[BOOT_NOTE_SLEEP_TEST] != 0) return 0;
    test_armed = true;
    return 1;
}

static bool switched_on;                                /* set at the first idle pass of an image without --sleep-test */

bool sleep_switch(bool on)
{
    uint32_t test = boot_now()->notes[BOOT_NOTE_SLEEP_TEST], state;
    bool backstop = !DEEP_SLEEP_TEST || (test >> 16 == SLEEP_TEST_WOKEN >> 16 && (test & SLEEP_TEST_BY_WATCHDOG));
    __asm__ volatile("mrs %0, primask\n\tcpsid i" : "=r"(state)::"memory");
    switched_on = true;
    if (on && !sleep_state.on && backstop && !sleep_state.off)
    {
        uint32_t now = boot_time_ms();
        struct sleep_status keep = sleep_state;
        sleep_state = (struct sleep_status){.on = true, .on_ms = now, .back = keep.back, .psram_wake_us = keep.psram_wake_us};
        for (unsigned i = 0; i < 4; i++) sleep_state.test_wake[i] = keep.test_wake[i];
        note_since = now / 1000 > 0xfff ? 0xfff : now / 1000;
        note(SLEEP_NOTE_ON, 0);
    }
    else if (!on && sleep_state.on)
    {
        sleep_state.on = false;
        note(SLEEP_NOTE_OFF, sleep_state.deep / 16 > 0xfff ? 0xfff : sleep_state.deep / 16);
    }
    bool now_on = sleep_state.on;
    __asm__ volatile("msr primask, %0" :: "r"(state) : "memory");
    return now_on;
}

bool sleep_deep(uint32_t left_us)
{
    uint32_t wake[4];
    uint16_t codec, other;
    bool test = DEEP_SLEEP_TEST && test_armed && boot_now()->notes[BOOT_NOTE_SLEEP_TEST] == 0;

    if (!DEEP_SLEEP_TEST && !switched_on) sleep_switch(true);       /* an image without the test: on from the start */
    if (!test && !sleep_state.on) return false;         /* off: a plain WFI, nothing counted */
    if (sleep_state.off) return refuse(SLEEP_OFF);
    if (holds || sysfreq_sleep_blocked()) return refuse(SLEEP_HELD);
    if (boot_now()->stage < BOOT_STAGE_HEALTHY) return refuse(SLEEP_STARTING);
    if (!bt_idle()) return refuse(SLEEP_RADIO);
    if (!test && left_us < SLEEP_MIN_US) return refuse(SLEEP_SOON);
    if (busy() || (R(ICSR) & 0x1ff000u)) return refuse(SLEEP_BUSY);

    if (!dll_first)                                     /* the first time: the DLL as the start left it */
    {
        if (io_analog_read(5, 0x51, &dll_first)) return refuse(SLEEP_BUS);
        if (!sleep_dll_locked(dll_first))
        {
            switch_off(SLEEP_DLL_MOVED, (dll_first & 0x3fu) << 6 | (dll_first & 0x3fu));
            return refuse(SLEEP_OFF);
        }
    }

    /* analog_sleep 0x105b09f8 -> analog_codec_lp_vcm(1) 0x105b09b4; pmu_sleep 0x10f9fc, its last part */
    if (io_analog_read(1, 0x22, &codec)) return refuse(SLEEP_BUS);
    if (io_analog_write(1, 0x22, (uint16_t)(codec | 0x10))) return refuse(SLEEP_BUS);
    if (io_analog_read(5, 0x8b, &other) || io_analog_write(5, 0x8b, (uint16_t)(other & ~0x40)))
    {
        (void)io_analog_write(1, 0x22, codec);
        (void)io_analog_write(5, 0x8b, other);
        return refuse(SLEEP_BUS);
    }

    bool slept = false, powered_down = false;
    uint32_t canary = R(AON_ + 0x50) ^ 0x5a5aa5a5u;
    psram_word = canary;                                /* write-through: in PSRAM before it powers down */
    __asm__ volatile("dsb sy" ::: "memory");
    if (psram_off())
    {
        for (unsigned i = 0; i < 4; i++) wake[i] = R(ISER + 4 * i);
#ifdef SLEEP_LEAVE_OUT                                  /* tests/power/emulator.py backstop: a line left out of the masks on purpose */
        wake[SLEEP_LEAVE_OUT / 32] &= ~(1u << SLEEP_LEAVE_OUT % 32);
#endif
        if (test)
        {
            boot_note(BOOT_NOTE_SLEEP_TEST, SLEEP_TEST_ARMED);
            board_alarm_arm_us(SLEEP_TEST_MS * 1000u);
            wake[0] = 1u << WATCHDOG_LINE;
            wake[1] = 1u << (ALARM_LINE - 32);
            wake[2] = wake[3] = 0;
        }
        uint32_t slow = R(AON_ + 0x50);
        canary_low = canary;
        CANARY_HIGH = canary;
        uint64_t fast = boot_time_us();
        slept = asleep(wake);
        uint32_t pending[4];                            /* now, before anything can take a line: PRIMASK is still set */
        for (unsigned i = 0; i < 4; i++) pending[i] = R(ISPR + 4 * i);
        uint32_t counts = R(AON_ + 0x50) - slow;
        int64_t seen = (int64_t)(boot_time_us() - fast);
        uint64_t lost = sleep_lost_us(counts, seen, boot_now()->counters);
        sleep_state.back += seen < 0;
        boot_time_slept(lost);
        psram_on(true);
        powered_down = true;
        if (slept)
        {
            sleep_state.deep++;
            if (sleep_state.on && sleep_state.deep % 16 == 0 && sleep_state.deep / 16 <= 0xfff) note(SLEEP_NOTE_ON, sleep_state.deep / 16);
            sleep_state.deep_us += (uint64_t)counts * 1000000u / 16384u;
            sleep_state.lost_us += lost;
            for (unsigned i = 0; i < 4; i++) sleep_state.wake[i] = pending[i];
            if (test)
                for (unsigned i = 0; i < 4; i++) sleep_state.test_wake[i] = pending[i];
        }
        else
            sleep_state.refused[SLEEP_BUSY]++;
#if DEEP_SLEEP_TEST
        if (test)
        {
            bool watchdog = boot_sleep_test_watchdog();      /* after sleep_state.wake took the pending lines */
            board_alarm_again();                            /* else the next sleep waits for the test's 30 s alarm */
            boot_note(BOOT_NOTE_SLEEP_TEST, SLEEP_TEST_WOKEN | (watchdog ? SLEEP_TEST_BY_WATCHDOG : 0) | (counts / 16384u & 0x7fff));
            test_armed = false;
        }
#endif
    }
    else
    {
        psram_on(false);
        sleep_state.refused[SLEEP_PSRAM]++;
    }

    /* pmu_wakeup 0x10fa60, its last part; analog_wakeup -> analog_codec_lp_vcm(0). Read again, as the stock does */
    if (!io_analog_read(5, 0x8b, &other)) (void)io_analog_write(5, 0x8b, (uint16_t)(other | 0x40));
    if (!io_analog_read(1, 0x22, &codec)) (void)io_analog_write(1, 0x22, (uint16_t)(codec & ~0x10));
    if (powered_down) after_wake(canary);               /* after chip 5's 0x8b: the PSRAM's PHY is back as in the stock's order */
    if (slept) bt_resume();
    return slept;
}

#endif
