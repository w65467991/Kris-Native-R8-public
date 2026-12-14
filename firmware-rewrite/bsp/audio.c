/* Microphones: see audio.h and docs/hw/audio.md. Names and addresses in comments are functions of stock 1.0.4.12. */
#include "audio.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "input.h"
#include "sleep.h"
#if BSP_DSP
#include "audio_dsp.h"
#include "dsp.h"
#define audio_start audio_alone_start
#define audio_stop audio_alone_stop
#define audio_read audio_alone_read
#define audio_set_pickup audio_alone_pickup
#define audio_status(out) audio_alone_status(out)
#endif

/* ================================================================ the chip */

enum {
    CMU = 0x40000000,                   /* clock unit of this processor */
    AON = 0x40080000,                   /* always-on clock unit */
    PSC = 0x40085000,                   /* power domains */
    DMA = 0x401a0000,                   /* DMA0, this processor's own controller */
    ISPI = 0x4000a000,                  /* bus to the power chip and the analog parts */
    BTH = 0x50000000,                   /* clock unit of the block the codec sits in */
    CODEC = 0x50300000,
    SAMPLES = CODEC + 0x1c,             /* where the five channels come out, one after the other */
    FILTER = CODEC + 0x4000,
};

/* (old & ~clear) | set. ALL = write without reading. */
#define ALL 0xffffffffu
struct step {
    uint16_t offset, wait_us;
    uint32_t clear, set;
};
struct analog_step {
    uint16_t address, clear, set, wait_us;      /* address = slave << 12 | register */
};

/* Voltage of the microphone supply, 2.2 V: pmu_open 0x10193ac6, pmu_codec_mic_bias_set_volt 0x10fc18. Then
 * analog_open 0x105b0b54: common mode voltage, crystal buffer and the resting state of the analog parts. The stock does
 * this once at boot. */
static const struct analog_step analog_rest[] = {
    {0x003b, 0x0000, 0x001e}, {0x0074, 0x7e00, 0x4000}, {0x003c, 0x0000, 0x001e}, {0x0075, 0x7e00, 0x4000},
    {0x003b, 0x0c00, 0x1400}, {0x003c, 0x0c00, 0x1400},
    {0x1023, 0xf0f0, 0x2080}, {0x1004, 0xffff, 0x0001}, {0x1023, 0x0007, 0x0004}, {0x1006, 0xffff, 0x4000},
    {0x1007, 0xffff, 0x1440}, {0x1008, 0xffff, 0x801b}, {0x1009, 0xffff, 0x0003}, {0x100c, 0xffff, 0x0c48},
    {0x100d, 0xffff, 0x0c00}, {0x100e, 0xffff, 0x4e04}, {0x1011, 0xffff, 0x3801}, {0x101a, 0xffff, 0x8b20},
    {0x101d, 0xffff, 0x0080}, {0x101a, 0x0000, 0x0002}, {0x100a, 0x0000, 0x4000},
    {0x1024, 0x000f, 0x0007}, {0x1024, 0x0f00, 0x0700}, {0x1024, 0x00f0, 0x0070},
    {0x1022, 0x0040, 0x0000}, {0x1022, 0x0010, 0x0000}, {0x1022, 0x0000, 0x0020},
    /* Crystal to the codec: pmu_codec_clock_buf_config 0x10e274 (2) and pmu_usbpll_codec_clock_buf_config 0x10191270 (8). The
     * stock sets the second one when it starts its second PLL at boot. Nothing here runs from that PLL, and it stays off. */
    {0x2c0f, 0x0000, 0x000a},
    {0x1022, 0x0000, 0x0040}, {0x3005, 0x0fff, 0x0888}, {0x3007, 0xffff, 0x1080}, {0x3101, 0xffff, 0xf000},
};

/* Microphone supply (pmu_codec_mic_bias_noremap_enable 0x10fb28), then the power chip's own converter block, which the
 * stock starts with every recording although digital microphones do not pass through it (analogext_* 0x105af480..). */
static const struct analog_step analog_on[] = {
    {0x003b, 0x0000, 0x2000}, {0x0039, 0x0000, 0x0800, 1000}, {0x3018, 0x0000, 0x0040, 160},
};
static const struct analog_step converter[] = {                 /* three channels, 0x10 apart */
    {0x3121, 0xffff, 0x0020}, {0x3122, 0xffff, 0x3c78}, {0x3123, 0xffff, 0x082f}, {0x3124, 0xffff, 0xc888},
    {0x3125, 0xffff, 0x8888}, {0x3126, 0xffff, 0x0080}, {0x3128, 0xffff, 0x1003}, {0x3129, 0xffff, 0x0140},
    {0x312d, 0xffff, 0x2024}, {0x312e, 0xffff, 0x0408}, {0x312f, 0xffff, 0x01e0},
};
static const struct analog_step converter_link[] = {
    {0x3158, 0xf000, 0x4000}, {0x3159, 0x0f3c, 0x0410}, {0x310a, 0x0003, 0x0003}, {0x3111, 0xffff, 0x003f},
    {0x3112, 0xffff, 0x0000}, {0x3113, 0x0000, 0x7001}, {0x3114, 0x0000, 0x0040}, {0x3115, 0x0000, 0xcff0},
    {0x3116, 0xffff, 0x0209}, {0x3117, 0xffff, 0x2480}, {0x3118, 0x0000, 0xff88}, {0x3119, 0xffff, 0x0800},
    {0x3120, 0xffff, 0x1a00}, {0x3158, 0x03ff, 0x0000},
    {0x3005, 0x0000, 0x2000}, {0x3101, 0x0000, 0x0140}, {0x3107, 0x0000, 0x0500, 10},
};
static const struct analog_step analog_off[] = {
    {0x3005, 0x2000, 0}, {0x3107, 0x0500, 0}, {0x3101, 0x0140, 0}, {0x3018, 0x0040, 0}, {0x003b, 0x2000, 0}, {0x0039, 0x0800, 0, 1000},
    {0x100a, 0x8000, 0}, {0x1025, 0x000c, 0}, {0x1022, 0x0008, 0}, {0x1005, 0x0001, 0},         /* loudspeaker side: off, as it was */
};

/* hal_codec_open (from codec_int_open 0x105ab0e0), with hal_codec_ci2s_config, _low_delay and _clock_enable before it. Steps
 * of the stock that change several fields of one register one after the other are one step here. */
static const struct step codec_open[] = {
    {0x7f0, 0, 0xf0003c1e, 1}, {0x7f0, 2, 0, 0x040}, {0x7f0, 0, 0x040, 0}, {0x7f0, 2, 0, 0x080}, {0x7f0, 0, 0x080, 0},
    {0x7f0, 2, 0, 0x100}, {0x7f0, 0, 0x100, 0}, {0x7f0, 2, 0, 0x200}, {0x7f0, 0, 0x200, 0},
    {0x7f4, 0, 0x07ef8000, 0x19207ff0}, {0x7f8, 0, 0x00affdf0, 0x00500208}, {0x7f8, 0, 0, 1},
    {0x0c4, 0, 0, 0x180000}, {0x0a8, 0, 0, 0xfc0}, {0x760, 0, 0x2c0000, 0xe000}, {0x760, 2, 0, 0x2c0000},
    {0x060, 0, 0, 0x00fc7fff}, {0x064, 0, 0, 0x1fffffff}, {0x07c, 0, 0, 0x1ff},
    {0x000, 0, ALL, 0}, {0x04c, 0, 1, 0}, {0x004, 2, ALL, ALL}, {0x004, 0, ALL, 0}, {0x000, 0, 0, 1},
    {0x054, 0, 0, 0x04000000}, {0x748, 0, 0, 0x10000000}, {0x748, 0, 0, 0x20000000}, {0x074, 0, 0x10000000, 0},
    {0x0d4, 0, 0, 0x04001000}, {0x0d8, 0, 0, 0x04001000},
    {0x084, 0, 0, 0x200}, {0x088, 0, 0, 0x200}, {0x08c, 0, 0, 0x200}, {0x090, 0, 0, 0x200}, {0x094, 0, 0, 0x200}, {0x098, 0, 0, 0x200},
    {0x350, 0, ALL, 0}, {0x354, 0, ALL, 0x04000000}, {0x1b8, 0, ALL, 0}, {0x358, 0, ALL, 0},
    {0x35c, 0, ALL, 0}, {0x360, 0, ALL, 0x04000000}, {0x1bc, 0, ALL, 0}, {0x364, 0, ALL, 0},
    {0x09c, 0, 0x3fbffe00, 0x00400000}, {0x0a0, 0, 0x3fbffe00, 0x00400000},
    {0x0b4, 2, 0x30000000, 0}, {0x0b4, 2, 0, 0x30000000}, {0x1b8, 0, 0, 0x00080001},
    {0x154, 0, ALL, 0x1001}, {0x158, 0, ALL, 0x1001}, {0x790, 0, ALL, 0x1001}, {0x794, 0, ALL, 0x1001},
    {0x7a8, 0, ALL, 0x1001}, {0x7ac, 0, ALL, 0x1001},
    {0x0b4, 2, 0x00200000, 0}, {0x0b4, 0, 0x000fffff, 0}, {0x0b8, 0, 0x000fffff, 0}, {0x0b4, 0, 0, 0x00200000},
    {0x0bc, 0, 0, 0x10}, {0x0b0, 0, 0x378, 0x480}, {0x0e4, 0, 0x311, 0}, {0x7c0, 0, 0x111111, 0},
    {0x608, 0, 0x10000000, 0x20000000}, {0x60c, 0, 0x60000000, 0x10000000}, {0x054, 0, 0, 0x00020000},
};

/* hal_codec_setup_stream: converter channel i listens to digital microphone 0, 2, 3, 4, 5; 96 kHz inside, 16 kHz out. */
static const struct step codec_stream[] = {
    {0x0c8, 0, 0x7fff, 0 | 2 << 3 | 3 << 6 | 4 << 9 | 5 << 12}, {0x0c4, 0, 0, 0x1f << 11},
    {0x040, 2, 0x7, 1}, {0x0f0, 2, ALL, 0x3e800000},    /* 24.000 MHz crystal, not 24.576: ratio in Q30 */
    {0x0e4, 0, 0x60, 0x280}, {0x0e8, 0, ALL, 0x00043210}, {0x0e4, 0, 0, 0x400},
    {0x084, 0, 0x190, 0x060}, {0x088, 0, 0x190, 0x060}, {0x08c, 0, 0x190, 0x060}, {0x090, 0, 0x190, 0x060}, {0x094, 0, 0x190, 0x060},
    {0x070, 0, 0xec000000, 0x20000000}, {0x608, 0, 1, 0},
};
static const struct step codec_filter_on[] = { {0x608, 0, 0x4e, 0x1b0}, {0x608, 0, 0x08000000, 0x06000000} };

/* hal_codec_start_interface up to the pads: clocks, then the microphones' clock lines. */
static const struct step codec_clocks[] = {
    {0x074, 0, 0x00018000, 0x00060000}, {0x060, 0, 0, 0x00010000}, {0x064, 2, 0, 0x00010000}, {0x0e4, 0, 0, 0x10},
    {0x0c8, 0, 0x3ffc0000, 0x2aa80000}, {0x0c4, 0, 0x7fc, 0x248}, {0x0c4, 0, 0, 1},
};
/* The rest of it: the sample queue is emptied before the first sample, so that channel 0 comes first. */
static const struct step codec_run[] = {
    {0x608, 0, 0, 0x003e0001}, {0x004, 2, 0, 0xff}, {0x004, 0, 0xff, 0}, {0x008, 0, 0xf, 4}, {0x000, 0, 0, 0x800}, {0x000, 0, 0, 2},
    {0x080, 0, 0, 1},
};

/* hal_codec_stop_interface, hal_codec_stop_stream, hal_codec_close. */
static const struct step codec_halt[] = {
    {0x000, 0, 0x87e, 0}, {0x080, 0, 0x3e, 0}, {0x608, 0, 0x01fe0001, 0}, {0x070, 0, 0x20000000, 0x40000000},
    {0x064, 0, 0x00400000, 0}, {0x060, 0, 0x00400000, 0}, {0x0c4, 0, 1, 0},
};
static const struct step codec_close[] = {
    {0x0e4, 0, 0x10, 0}, {0x064, 0, 0x00010000, 0}, {0x060, 10, 0x00010000, 0}, {0x004, 2, 0, 0xff}, {0x004, 0, 0xff, 0},
    {0x054, 0, 0xc0, 0}, {0x044, 0, 0xc0, 0}, {0x080, 0, 1, 0},
};
static const struct step codec_off[] = {
    {0x054, 0, 0x04000000, 0}, {0x748, 0, 0x10000000, 0}, {0x000, 0, ALL, 0}, {0x064, 0, ALL, 0}, {0x060, 0, ALL, 0},
    {0x760, 2, 0x2c0000, 0},            /* the stock writes this one after the power is off; here it still counts */
};

/* Low pass 96 -> 16 kHz, 216 symmetric taps, sum 2^19: the first half. Our own curve, tests/audio/fir.py makes and checks it. */
enum { FILTER_HALF = 108 };
static const int32_t filter_half[FILTER_HALF] = {
    -9, -17, -23, -25, -20, -9, 9, 30, 49, 60, 59, 43, 12, -29, -72, -106, -122, -112, -73, -9, 69, 145, 199, 216,
    185, 106, -11, -143, -263, -339, -348, -279, -135, 59, 267, 441, 538, 525, 391, 151, -153, -459, -699, -809, -749,
    -514, -136, 315, 746, 1057, 1165, 1024, 638, 69, -576, -1159, -1544, -1624, -1350, -748, 82, 976, 1742, 2197,
    2208, 1729, 820, -362, -1578, -2564, -3077, -2957, -2169, -822, 843, 2486, 3743, 4296, 3951, 2691, 700, -1660,
    -3907, -5531, -6105, -5380, -3365, -349, 3126, 6351, 8582, 9187, 7799, 4417, -533, -6233, -11569, -15305, -16283,
    -13640, -6983, 3497, 17007, 32229, 47486, 60980, 71052, 76431,
};

#ifdef BSP_HOST
static void barrier(void) { }
#else
static void barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
#endif

static void change(uint32_t address, uint32_t clear, uint32_t set)
{
    uint32_t value = clear == ALL ? 0 : IO_REG(address);
    IO_REG(address) = (value & ~clear) | set;
}

static void codec_steps(const struct step *step, size_t count)
{
    for (; count--; step++) {
        change(CODEC + step->offset, step->clear, step->set);
        if (step->wait_us) {
            barrier();
            io_delay_us(step->wait_us);
        }
    }
}
#define CODEC_STEPS(table) codec_steps(table, sizeof table / sizeof *table)

/* Reads a register that may be in a block without power. A refused read would end in the fault handler, that is in a
 * reset of the glasses; with FAULTMASK and BFHFNMIGN set it only leaves a mark in the fault status. */
static bool answers(uint32_t address)
{
#ifdef BSP_HOST
    (void)IO_REG(address);
    return true;
#else
    volatile uint32_t *const ccr = (uint32_t *)0xe000ed14, *const cfsr = (uint32_t *)0xe000ed28;
    uint32_t mask, before = *ccr, refused;
    __asm__ volatile("mrs %0, faultmask\n cpsid f" : "=r"(mask));
    *cfsr = 0xff00;                     /* bus fault marks, cleared by writing ones */
    *ccr = before | 0x100;
    __asm__ volatile("dsb sy\n isb sy" ::: "memory");
    (void)IO_REG(address);
    __asm__ volatile("dsb sy\n isb sy" ::: "memory");
    refused = *cfsr & 0xff00;
    *cfsr = 0xff00;
    *ccr = before;
    __asm__ volatile("dsb sy\n isb sy\n msr faultmask, %0" :: "r"(mask) : "memory");
    return !refused;
#endif
}

/* ---- the bus to the power chip and the analog parts: hal_analogif_reg_read 0x106c1c, _write 0x106d30 ------------------ */

/* io_pmu_read() and _write() reach slave 0, registers 0..0x3ff, only. Here: address = slave << 12 | page << 10 | register.
 * Both set the slave before every transfer, so they do not disturb each other; hardware locks keep the radio core out. */
enum { BUS_LOCK = CMU + 0xc8, BUS_LOCK_RADIO = AON + 0x108 };

/* Both polls below allowed 20,000 reads. Kept as time, as input.c's pmu_frame does: seven instructions a poll at 52 MHz is
 * about 2.7 ms, so a faster system clock (sysfreq.c raises it to 0x13 while the HiFi4 runs) does not shorten them. The slow
 * ticks end the wait if the 6 MHz counter stopped. */
enum { POLL_FAST = (20000 * 7 * 6 + 51) / 52, POLL_SLOW = 46 };

static bool polls_left(uint32_t fast, uint32_t slow)
{
    return IO_REG(CMU + 0x288) - fast < POLL_FAST && IO_REG(AON + 0x50) - slow < POLL_SLOW;
}

static bool take(uint32_t lock)
{
    uint32_t fast = IO_REG(CMU + 0x288), slow = IO_REG(AON + 0x50);
    do
        if (IO_REG(lock) & 1)
            return true;
    while (polls_left(fast, slow));
    return false;
}

static bool frame(uint32_t word, uint16_t *reply)
{
    for (unsigned i = 0; i < 16 && (IO_REG(ISPI + 0x0c) & 4); i++)      /* drop stale words */
        (void)IO_REG(ISPI + 0x08);
    IO_REG(ISPI + 0x20) = 0xffffffff;
    IO_REG(ISPI + 0x30) = 0;
    IO_REG(ISPI + 0x08) = word;
    uint32_t fast = IO_REG(CMU + 0x288), slow = IO_REG(AON + 0x50);
    do
        if ((IO_REG(ISPI + 0x0c) & 0x14) == 4) {                        /* a word is there, nothing under way */
            uint32_t value = IO_REG(ISPI + 0x08);
            if (reply)
                *reply = (uint16_t)(value >> 2);
            return true;
        }
    while (polls_left(fast, slow));
    return false;
}

static bool analog(unsigned address, const uint16_t *write, uint16_t *read)
{
    unsigned slave = address >> 12, page = address >> 10 & 3, reg = address & 0x3ff;
    bool radio = slave == 2, done = false;
    uint32_t state = io_irq_save();

    if (!radio || take(BUS_LOCK_RADIO)) {
        if (take(BUS_LOCK)) {
            IO_REG(ISPI + 0x04) = 0x802 | slave << 7;
            done = !page || frame((0xa000 | page << 4) << 2, NULL);
            if (done)
                done = write ? frame(reg << 18 | (uint32_t)*write << 2, NULL) : frame(1u << 28 | reg << 18, read);
            if (page && !frame(0xa000 << 2, NULL))      /* page 0 again, also after a failure: the others expect it */
                done = false;
            IO_REG(BUS_LOCK) = 1;
        }
        if (radio)
            IO_REG(BUS_LOCK_RADIO) = 1;
    }
    io_irq_restore(state);
    return done;
}

static bool analog_steps(const struct analog_step *step, size_t count, unsigned shift)
{
    unsigned failed = 0;
    for (; count-- && failed < 3; step++) {             /* a dead bus costs some milliseconds for each try */
        uint16_t value = 0;
        if (step->clear != 0xffff && !analog(step->address + shift, NULL, &value)) {
            failed++;                   /* never write what was not read */
            continue;
        }
        value = (uint16_t)((value & ~step->clear) | step->set);
        failed += !analog(step->address + shift, &value, NULL);
        if (step->wait_us)
            io_delay_us(step->wait_us);
    }
    return !failed;
}
#define ANALOG_STEPS(table, shift) analog_steps(table, sizeof table / sizeof *table, shift)
static const struct analog_step crystal_on[] = {{0x1006, 0, 0x0140}}, crystal_off[] = {{0x1006, 0x0140, 0}};   /* analog1700_aud_osc_clk_enable 0x105b0038 */

/* ---- power ------------------------------------------------------------------------------------------------------- */

/* hal_psc_codec_enable 0x10194ef0, hal_psc_bth_enable 0x10194e38: only the steps still open. A wait is 16 slow ticks. */
static void domain_on(uint32_t address)
{
    static const struct { uint16_t bit, value; } steps[] = {{0x008, 0x3f7}, {0x100, 0x2f7}, {0x004, 0x2f3}, {0x002, 0x2f1}, {0x001, 0x2f0}};
    uint32_t before = IO_REG(address);
    for (unsigned i = 0; i < 5; i++)
        if (before & steps[i].bit) {
            IO_REG(address) = 0xcafe0000 | steps[i].value;
            if (i < 2) {
                (void)IO_REG(PSC);
                barrier();
                io_delay_us(977);
            }
        }
    (void)IO_REG(PSC);
    barrier();
}

/* The codec sits in the block of the Bluetooth host processor. The boot path has switched the block on (hal_cmu_main_module_init
 * 0x10195dd0); these are the same steps again, for the case that it did not. The processor in it is not started. */
static bool block_on(void)
{
    static const uint8_t memories[] = {0x41, 0x51, 0x43, 0x45, 0x47, 0x49, 0x4b, 0x4d, 0x4f, 0x53};
    domain_on(PSC + 0x44);
    IO_REG(AON + 0x04) = 0x80;                  /* hal_cmu_bth_clock_enable 0x101958e4 */
    IO_REG(AON + 0xa0) = 0x11000;
    (void)IO_REG(AON);
    IO_REG(AON + 0xcc) = 0x100;                 /* hal_cmu_bth_reset_clear 0x10195944 */
    (void)IO_REG(AON);
    barrier();
    if (!answers(BTH))
        return false;
    for (unsigned i = 0; i < sizeof memories; i++) {
        uint32_t address = BTH + ((uint32_t)memories[i] << 12);
        if (!answers(address))
            return false;
        if (!(IO_REG(address) & 0x200))
            change(address, 0, 0x200);
    }
    barrier();
    return true;
}

/* hal_psc_codec_disable 0x10194f64, which is called only for a domain that is on. Here it may be off, and then the first of these
 * steps would switch it on for a moment: only the steps still open. */
#if !defined(BSP_BTH) || !BSP_BTH
static void domain_off(uint32_t address)
{
    static const struct { uint16_t bit, value; } steps[] = {{0x001, 0x2f1}, {0x002, 0x2f3}, {0x004, 0x2f7}, {0x100, 0x3f7}, {0x008, 0x3ff}};
    uint32_t before = IO_REG(address);
    for (unsigned i = 0; i < 5; i++)
        if (!(before & steps[i].bit))
            IO_REG(address) = 0xcafe0000 | steps[i].value;
    (void)IO_REG(PSC);
    barrier();
}
#endif

#if defined(BSP_BTH) && BSP_BTH
static unsigned codec_gate_refs;

void codec_gate_get(void)
{
    uint32_t state = io_irq_save();
    if (codec_gate_refs++ == 0) {
        IO_REG(BTH + 0x00) = 0x8000;
        IO_REG(BTH + 0x38) = 0x8000;
    }
    io_irq_restore(state);
}

void codec_gate_put(void)
{
    uint32_t state = io_irq_save();
    if (codec_gate_refs && --codec_gate_refs == 0) {
        IO_REG(BTH + 0x34) = 0x8000;
        IO_REG(BTH + 0x04) = 0x8000;
    }
    io_irq_restore(state);
}

int audio_codec2_start(uint32_t rate, unsigned bits, unsigned channels, uint32_t map)
{
    if (rate != 16000 || bits != 16 || channels != 2 || map != 0x00030000u) return -EINVAL;
    io_log("audio: codec2 start refused, not built yet\n");
    return -ENOSYS;
}

void audio_codec2_stop(void) {}
#endif

static bool codec_power_on(void)
{
    uint32_t state;
#if defined(BSP_BTH) && BSP_BTH
    codec_gate_get();
#else
    IO_REG(BTH + 0x00) = 0x8000;                /* hal_cmu_codec_bth_clock_enable */
    IO_REG(BTH + 0x38) = 0x8000;                /* hal_cmu_codec_bth_clock_reset_clr */
#endif
    if (!ANALOG_STEPS(crystal_on, 0))
        return false;
#if defined(BSP_BTH) && BSP_BTH
    /* The AP can bring up a cold domain before BTH starts. Leave it powered at close. */
#endif
    domain_on(PSC + 0x6c);
    state = io_irq_save();                      /* AON + 0x58 is shared */
    change(AON + 0x58, 0x200000, 0);            /* hal_cmu_codec_clock_enable 0x1039f0 */
    IO_REG(CMU + 0x178) = 0x400;
    IO_REG(CMU + 0x18c) = 0x400;
    change(AON + 0x58, 0, 0x200000);
    change(AON + 0x58, 0, 0x3f000);             /* who takes the samples: this side, see hal_cmu_codec_dma_ack_select 0x1039b4 */
    change(AON + 0x58, 0x2000, 0);
    io_irq_restore(state);
    IO_REG(AON + 0xa0) = 0x0e;
    IO_REG(CMU + 0x178) = 0x400;
    (void)IO_REG(CMU);
    barrier();                                  /* the stock's read and dsb sy at 0x104de2 / 0x104eea, before the reset store */
    IO_REG(AON + 0xcc) = 0x02;                  /* hal_cmu_codec_reset_clear */
    IO_REG(CMU + 0x18c) = 0x400;
    (void)IO_REG(CMU);
    barrier();                                  /* and at 0x105158 / 0x105260, before the AON read */
    (void)IO_REG(AON);
    barrier();
    return true;
}

static void codec_power_off(void)
{
    barrier();
    IO_REG(CMU + 0x188) = 0x400;                /* hal_cmu_codec_reset_set 0x103a7c */
    IO_REG(AON + 0xc8) = 0x02;
    IO_REG(CMU + 0x17c) = 0x400;                /* hal_cmu_codec_clock_disable 0x103a58 */
    IO_REG(AON + 0xa4) = 0x0e;
#if !defined(BSP_BTH) || !BSP_BTH
    domain_off(PSC + 0x6c);
#endif
    ANALOG_STEPS(crystal_off, 0);
#if defined(BSP_BTH) && BSP_BTH
    codec_gate_put();
#else
    IO_REG(BTH + 0x34) = 0x8000;
    IO_REG(BTH + 0x04) = 0x8000;
#endif
}

/* ---- DMA0: from the codec's sample register into a ring ---------------------------------------------------------- */

enum {
    BLOCKS = 16,                        /* 160 ms */
    BLOCK = AUDIO_FRAME * AUDIO_CHANNELS * 2,
    RING = BLOCKS * BLOCK,
    BYTES_PER_MS = AUDIO_RATE / 1000 * AUDIO_CHANNELS * 2,
    /* Requests reach the controller through a switch. Line 8 belongs to the second UART, which nobody uses; it is lent
     * to the codec, whose request is number 0 (hal_cmu_sys_periph_dma_cfg3_req_init 0x10195aac). */
    LINE = 8, LINE_SELECT = CMU + 0x270, LINE_SHIFT = 18,
    DEVICE_VIEW = 0x01000000,           /* SRAM as the DMA sees it: addr_remap_cpu_to_dev_internal 0x12e4f0 */
};

struct descriptor { uint32_t from, to, next, control; };
static struct descriptor chain[BLOCKS] __attribute__((aligned(16)));
static int16_t ring[RING / 2] __attribute__((aligned(16)));

static uint32_t device(const void *memory) { return (uint32_t)(uintptr_t)memory + DEVICE_VIEW; }
static uint32_t channel_base(int channel) { return DMA + 0x100 + 0x20 * (uint32_t)channel; }

/* hal_dma_open 0x105b78c8, hal_dma_get_chan 0x105b74cc, hal_dma_init_desc 0x105b6f10, hal_dma_sg_2d_start 0x105b7060. Burst
 * sizes as DmaCtrl.cpp of the Bluetooth host processor sets them for the codec. Returns the channel or -1. */
static int dma_start(uint32_t *line_before)
{
    uint32_t base, state;
    int channel;

    /* Halfwords from one address to rising ones; no interrupt. */
    for (unsigned i = 0; i < BLOCKS; i++)
        chain[i] = (struct descriptor){SAMPLES, device(ring) + i * BLOCK, device(&chain[(i + 1) % BLOCKS]),
                                       BLOCK / 2 | 1u << 15 | 1u << 18 | 1u << 21 | 1u << 27};
    barrier();
    state = io_irq_save();
    for (channel = 5; channel >= 0; channel--)          /* 6 and 7: the stock never gives them to this processor */
        if (!(IO_REG(DMA + 0x1c) & 1u << channel) && !(IO_REG(DMA + 0x30) & 0x1000u << channel))
            break;
    if (channel >= 0)
        change(DMA + 0x30, 0, 0x1000u << channel | 9);
    io_irq_restore(state);
    if (channel < 0)
        return -1;

    base = channel_base(channel);
    IO_REG(base + 0x10) = 0;
    IO_REG(DMA + 0x08) = 1u << channel;
    IO_REG(DMA + 0x10) = 1u << channel;
    change(base + 0x110, 3, 0);                 /* no rectangles */
    IO_REG(base + 0x00) = chain[0].from;
    IO_REG(base + 0x04) = chain[0].to;
    IO_REG(base + 0x08) = chain[0].next;
    IO_REG(base + 0x0c) = chain[0].control;
    state = io_irq_save();
    *line_before = IO_REG(LINE_SELECT) >> LINE_SHIFT & 0x3f;
    change(LINE_SELECT, 0x3fu << LINE_SHIFT, 0);
    io_irq_restore(state);
    IO_REG(base + 0x10) = LINE << 1 | 2u << 11 | 1u << 19;
    change(base + 0x10, 0, 1);
    barrier();
    return channel;
}

static void dma_stop(int channel, uint32_t line_before)
{
    uint32_t base = channel_base(channel), state;
    change(base + 0x10, 0, 1u << 18);           /* no new requests, then wait for the one under way */
    for (unsigned i = 0; i < 20 && (IO_REG(base + 0x10) & 1u << 17); i++)
        io_delay_us(1);
    IO_REG(base + 0x10) = 0;
    IO_REG(DMA + 0x08) = 1u << channel;
    IO_REG(DMA + 0x10) = 1u << channel;
    state = io_irq_save();
    change(LINE_SELECT, 0x3fu << LINE_SHIFT, line_before << LINE_SHIFT);
    change(DMA + 0x30, 0x1000u << channel, 0);
    io_irq_restore(state);
}

/* Byte in the ring that is written next. */
static uint32_t dma_position(int channel)
{
    return (IO_REG(channel_base(channel) + 0x04) - device(ring)) % RING;
}

/* =============================================================== the sound */

/* These loops run all the time a stream is open, on a processor that runs at 52 MHz (LIKELY). */
#if defined __GNUC__ && !defined __clang__
#pragma GCC push_options
#pragma GCC optimize("O2")
#endif

static int32_t limit16(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }
static inline int32_t high_word(int32_t a, int32_t b) { return (int32_t)((int64_t)a * b >> 32); }

/* Second order Butterworth at 100 Hz: offset of the PDM microphones, wind, steps. Coefficients Q30, state Q12. */
static inline int32_t high_pass(struct audio_high_pass *f, int32_t sample)
{
    enum { B0 = 1044336220, A1 = 2087866988, A2 = -1015736076 };
    int32_t x = sample * 4096;
    int32_t y = (high_word(B0, x - 2 * f->x[0] + f->x[1]) + high_word(A1, f->y[0]) + high_word(A2, f->y[1])) * 4;
    f->x[1] = f->x[0];
    f->x[0] = x;
    f->y[1] = f->y[0];
    f->y[0] = y;
    return (y + 2048) >> 12;
}

int32_t audio_high_pass(struct audio_high_pass *f, int32_t sample) { return high_pass(f, sample); }

static uint32_t mean_square(const int16_t *samples)
{
    uint64_t sum = 0;
    for (unsigned i = 0; i < AUDIO_FRAME; i++)
        sum += (uint32_t)(samples[i] * samples[i]);
    return (uint32_t)(sum / AUDIO_FRAME);
}

static uint32_t follow(uint32_t old, uint32_t now, unsigned shift)
{
    return now > old ? old + ((now - old) >> shift) : old - ((old - now) >> shift);
}

/* Wide: one microphone at a time, the loudest for 100 ms by 2 dB; changed over 10 ms. Adding them up instead would take
 * away those pitches of a voice from the side that arrive at the two temples in opposite phase. */
static void around(struct audio_mixer *m, int16_t in[3][AUDIO_FRAME], int16_t *out)
{
    unsigned loudest = 0, old = m->best;
    for (unsigned i = 0; i < 3; i++) {
        m->loud[i] = follow(m->loud[i], mean_square(in[i]), 3);
        if (m->loud[i] > m->loud[loudest])
            loudest = i;
    }
    m->hold = loudest != old && m->loud[loudest] / 8 > m->loud[old] / 5 ? m->hold + 1 : 0;
    if (m->hold < 10) {
        memcpy(out, in[old], AUDIO_FRAME * 2);
        return;
    }
    m->best = (uint8_t)loudest;
    m->hold = 0;
    for (int i = 0; i < AUDIO_FRAME; i++)
        out[i] = (int16_t)((in[old][i] * (AUDIO_FRAME - i) + in[loudest][i] * i) / AUDIO_FRAME);
}

/* Focused: left + right keeps what is in front (it reaches both temples at the same time, as does the wearer's mouth);
 * left - right holds everything else and nothing of that. A filter that learns while the sides are loud makes out of the
 * second what is left of the sides in the first, and takes it away. (Griffiths and Jim 1982; normalised LMS.) */
static void ahead(struct audio_mixer *m, const int16_t *left, const int16_t *right, int16_t *out)
{
    enum { TAPS = AUDIO_FOCUS_TAPS, WAIT = AUDIO_FOCUS_WAIT };
    int32_t side[TAPS + AUDIO_FRAME], sum[WAIT + AUDIO_FRAME], lesson[TAPS + AUDIO_FRAME];
    uint64_t side_square = 0, sum_square = 0;
    int32_t pace = 0;

    memcpy(side, m->side, sizeof m->side);
    memcpy(sum, m->sum, sizeof m->sum);
    for (unsigned i = 0; i < AUDIO_FRAME; i++) {
        int32_t a = (left[i] + right[i]) >> 1, b = (left[i] - right[i]) >> 1;
        sum[WAIT + i] = a;
        side[TAPS + i] = b;
        sum_square += (uint32_t)(a * a);
        side_square += (uint32_t)(b * b);
    }
    /* Learns only while the sides have at least a quarter of the energy of the front: two microphones that differ a
     * little leave some of the voice in front in the difference, and that must not teach it to remove the voice. */
    if (side_square > AUDIO_FRAME * 1000 && side_square * 4 > sum_square) {
        /* Of two frames: the filter looks back into the one before, which may have been much louder. */
        uint64_t power = (side_square + m->side_square) * TAPS / AUDIO_FRAME;
        uint64_t step = ((uint64_t)1 << 60) / power / 16;       /* 1/16 of the step that would jump to the solution, Q60 */
        int up = -4;                                            /* weights are Q24: 60 - 32 - 24 */
        for (; step >= 1 << 14; up++)                           /* 14 bits of it; the others go to the samples */
            step >>= 1;
        pace = (int32_t)step;
        for (unsigned i = 0; i < TAPS + AUDIO_FRAME; i++)
            lesson[i] = up < 0 ? side[i] >> -up : side[i] >= 1 << (30 - up) ? INT32_MAX : side[i] <= -(1 << (30 - up)) ? -INT32_MAX : side[i] * (1 << up);
    }
    for (unsigned i = 0; i < AUDIO_FRAME; i++) {
        const int32_t *x = &side[TAPS + i];
        int32_t *w = m->weight, error;
        int64_t estimate = 0;
        for (int k = 0; k < TAPS; k += 4, x -= 4, w += 4)
            estimate += (int64_t)w[0] * x[0] + (int64_t)w[1] * x[-1] + (int64_t)w[2] * x[-2] + (int64_t)w[3] * x[-3];
        error = limit16(sum[i] - (int32_t)(estimate >> 24));
        out[i] = (int16_t)error;
        if (pace && !(i & 1)) {                                 /* every second sample, twice as far */
            int32_t push = error * pace * 2;
            for (x = &lesson[TAPS + i], w = m->weight; w < m->weight + TAPS; w += 4, x -= 4) {
                w[0] += high_word(push, x[0]);
                w[1] += high_word(push, x[-1]);
                w[2] += high_word(push, x[-2]);
                w[3] += high_word(push, x[-3]);
            }
        }
    }
    m->side_square = side_square;
    for (int k = 0; k < TAPS; k++)      /* forgets in some seconds what is no longer true */
        m->weight[k] -= m->weight[k] / 512;
    memcpy(m->side, &side[AUDIO_FRAME], sizeof m->side);
    memcpy(m->sum, &sum[AUDIO_FRAME], sizeof m->sum);
}

static void pick(struct audio_mixer *m, enum audio_pickup pickup, int16_t air[3][AUDIO_FRAME], int16_t *out)
{
    if (pickup == AUDIO_AHEAD)
        ahead(m, air[0], air[1], out);
    else
        around(m, air, out);
}

void audio_mix(struct audio_mixer *m, const int16_t *raw, enum audio_pickup pickup, int16_t *bone, int16_t *array)
{
    static const uint8_t place[AUDIO_CHANNELS] = {[AUDIO_LEFT] = 0, [AUDIO_RIGHT] = 1, [AUDIO_FRONT] = 2};
    int16_t air[3][AUDIO_FRAME], unused[AUDIO_FRAME];

    for (unsigned c = 0; c < AUDIO_CHANNELS; c++) {
        int16_t *to = c != AUDIO_VPU ? air[place[c]] : bone ? bone : unused;
        const int16_t *from = raw + c;
        int32_t high = 0, low = 0;
        uint64_t sum = 0;
        if (c == AUDIO_RIGHT2) {        /* only measured (our choice); here without its mean, which costs less */
            int32_t mean = 0;
            high = low = *from;
            for (unsigned i = 0; i < AUDIO_FRAME; i++, from += AUDIO_CHANNELS) {
                mean += *from;
                sum += (uint32_t)(*from * *from);
                high = *from > high ? *from : high;
                low = *from < low ? *from : low;
            }
            sum -= (uint64_t)((int64_t)mean * mean / AUDIO_FRAME);
            mean /= AUDIO_FRAME;
            high -= mean;
            low -= mean;
        } else {
            struct audio_high_pass f = m->high_pass[c];
            for (unsigned i = 0; i < AUDIO_FRAME; i++, from += AUDIO_CHANNELS) {
                int32_t v = limit16(high_pass(&f, *from));
                to[i] = (int16_t)v;
                sum += (uint32_t)(v * v);
                high = v > high ? v : high;
                low = v < low ? v : low;
            }
            m->high_pass[c] = f;
        }
        m->square[c] += sum;
        high = high > -low ? high : -low;
        m->peak[c] = high > m->peak[c] ? high : m->peak[c];
    }
    if (!array)
        return;
    pick(m, m->pickup, air, array);
    if (pickup != m->pickup) {          /* the new one begins with what it knew when it was left; faded over 10 ms */
        int16_t other[AUDIO_FRAME];
        pick(m, pickup, air, other);
        for (int i = 0; i < AUDIO_FRAME; i++)
            array[i] = (int16_t)((array[i] * (AUDIO_FRAME - i) + other[i] * i) / AUDIO_FRAME);
        m->pickup = pickup;
    }
}

/* Louder than the quietest of the last seconds by 9 dB for 30 ms: a voice (or any other sound that begins and ends). The
 * floor falls at once and rises 3 dB in 1.8 s. Stays true 300 ms after the last loud frame. */
bool audio_voice(struct audio_voice *v, const int16_t *samples, uint32_t least)
{
    uint32_t now = mean_square(samples);
    if (!v->floor || now < v->floor)
        v->floor = v->floor ? follow(v->floor, now, 2) : now < least ? now + 1 : least;
    else
        v->floor += v->floor / 256 + 1;
    v->level = follow(v->level, now, 1);
    v->frames = v->level > least && v->level / 8 > v->floor ? v->frames + (v->frames < 3) : 0;
    if (v->frames == 3)
        v->hold = 30;
    else if (v->hold)
        v->hold--;
    return v->hold != 0;
}

#if defined __GNUC__ && !defined __clang__
#pragma GCC pop_options
#endif

/* 10 * log10(square / 256 / 2^30), in tenths. */
int audio_decibel(uint64_t square_q8)
{
    int32_t bits = 0;                   /* log2 in Q10 */
    if (!square_q8)
        return -999;
    while (square_q8 >> 32)
        square_q8 >>= 1, bits += 1024;
    while (!(square_q8 >> 31))
        square_q8 <<= 1, bits -= 1024;
    for (int step = 512; step; step >>= 1) {            /* 1 <= x < 2 as Q31; the next bit of its logarithm */
        square_q8 = square_q8 * square_q8 >> 31;
        if (square_q8 >> 32)
            square_q8 >>= 1, bits += step;
    }
    bits += (31 - 38) * 1024;
    bits = bits * 30103 / 1024 / 1000;
    return bits < -998 ? -998 : bits;
}

/* ============================================================== the driver */

enum {
    SETTLE = 5,                         /* frames given as silence after the start: the microphones wake up */
    LEAST_BONE = 1074, LEAST_ARRAY = 1074,      /* -60 dBFS */
    SLOWEST = AUDIO_RATE / 10 * 9, FASTEST = AUDIO_RATE / 10 * 11,      /* samples a second that count as the right pace */
};

static struct {
    bool on;
    enum audio_source source;
    int channel;                        /* of DMA0 */
    uint32_t line_before;
    uint32_t position, polled_ms, moved_ms;
    uint64_t written, taken;            /* bytes in the ring since the start; bytes taken out */
    /* What came in how long, until it is about a second. By the 6 MHz counter: it comes from the crystal, as the codec's clock, and
     * NuttX's time is made from it. What rate the counter behind io_ms() really has is not known. */
    uint32_t counter, pace_ticks, pace_bytes;
    struct audio_mixer mixer;
    struct audio_voice bone, array;
    int16_t first[AUDIO_CHANNELS];
    uint32_t second;                    /* frames in the running second */
    struct audio_status status;
} audio;
static volatile enum audio_pickup wanted;       /* not in there: another thread may change it while the microphones are started again */

static const uint8_t pads[] = {0x42, 0x44, 0x46, 0x43, 0x45, 0x47};     /* hal_iomux_set_dig_mic: three clocks, three data lines */

/* How far a start came, for the way back. */
enum stage { STAGE_NONE, STAGE_BLOCK, STAGE_POWER, STAGE_CODEC, STAGE_SUPPLY, STAGE_PADS };

#if BSP_DSP
enum codec_owner { CODEC_FREE, CODEC_ALONE, CODEC_HIFI4 };
static enum codec_owner owner;

#if defined(BSP_BTH) && BSP_BTH
bool audio_codec_capture_open(void)
{
    uint32_t state = io_irq_save();
    bool open = owner != CODEC_FREE;
    io_irq_restore(state);
    return open;
}
#endif

/* The one place the codec changes hands. After a DSP stop that could not be verified nobody gets it until the next AP
 * boot: the DSP may still be running and reach it (dsp_stop, review finding 7). */
static bool claim_codec(enum codec_owner next)
{
    uint32_t state = io_irq_save();
    bool free = owner == CODEC_FREE && !dsp_stop_fault();
    if (free) owner = next;
    io_irq_restore(state);
    return free;
}

static void release_codec(void)
{
    uint32_t state = io_irq_save();
    owner = CODEC_FREE;
    io_irq_restore(state);
}
#endif

static void switch_off(enum stage stage)
{
    if (stage >= STAGE_PADS) {
        CODEC_STEPS(codec_halt);
        for (unsigned i = 0; i < sizeof pads; i++)
            io_pad(pads[i], 0, IO_UP);
        CODEC_STEPS(codec_close);
    }
    if (audio.channel >= 0)
        dma_stop(audio.channel, audio.line_before);
    audio.channel = -1;
    if (stage >= STAGE_SUPPLY)
        ANALOG_STEPS(analog_off, 0);
    if (stage >= STAGE_CODEC)
        CODEC_STEPS(codec_off);
    if (stage >= STAGE_POWER)
        codec_power_off();
}

static enum audio_error switch_on(enum stage *stage
#if BSP_DSP
                                 , bool hifi4
#endif
                                 )
{
    uint16_t id = 0, revision = 0;
    uint32_t began;
    bool good;

    if (io_pmu_read(0, &id) || io_pmu_read(1, &revision))
        return AUDIO_NO_PMU;
    audio.status.pmu = (uint32_t)revision << 16 | id;
    if (id >> 4 != 0x18f || revision != 0x0650)
        return AUDIO_OTHER_PMU;
    if (!block_on())
        return AUDIO_NO_DOMAIN;
    *stage = STAGE_BLOCK;
    if (!ANALOG_STEPS(analog_rest, 0))
        return AUDIO_NO_PMU;

    *stage = STAGE_POWER;
#if defined(BSP_BTH) && BSP_BTH
    io_log("audio: skipping codec power cycle for BTH\n");
#else
    /* The codec may still be as another firmware left it: hal_codec_open only clears its reset, hal_codec_close before it has set it.
     * So the end of that close first. */
    codec_power_off();
#endif
    if (!codec_power_on())
        return AUDIO_NO_PMU;
    if (!answers(CODEC))
        return AUDIO_NO_CODEC;
    *stage = STAGE_CODEC;
    CODEC_STEPS(codec_open);
    CODEC_STEPS(codec_stream);
    /* The stock writes the divider only for a PLL (hal_codec_adc_set_div 0x105b3100); on the crystal it takes what is there after the
     * reset. So does this; if it is another value than the stock finds, the pace is wrong and the report says both. */
    audio.status.divider = IO_REG(CODEC + 0x70) >> 20 & 15;
    for (unsigned i = 0; i < FILTER_HALF; i++) {
        IO_REG(FILTER + 4 * i) = (uint32_t)filter_half[i];
        IO_REG(FILTER + 4 * (2 * FILTER_HALF - 1 - i)) = (uint32_t)filter_half[i];
    }
    CODEC_STEPS(codec_filter_on);
    for (unsigned i = 0; i < AUDIO_CHANNELS; i++) {     /* hal_codec_set_adc_gain_value: 12 dB, as the stock */
        change(CODEC + 0x84 + 4 * i, 0x3ffffc00, 0x3fb2 << 10);
        change(CODEC + 0xb4, 1u << (22 + i), 0);
        io_delay_us(2);
        change(CODEC + 0xb4, 0, 1u << (22 + i));
    }
    if ((IO_REG(CODEC) & 1) != 1 || (IO_REG(CODEC + 0xc8) & 0x7fff) != 0x58d0)
        return AUDIO_NO_CODEC;

    *stage = STAGE_SUPPLY;
    good = ANALOG_STEPS(analog_on, 0);
    for (unsigned i = 0; i < 3; i++)
        good = ANALOG_STEPS(converter, i * 0x10) && good;
    if (!ANALOG_STEPS(converter_link, 0) || !good)
        return AUDIO_NO_PMU;
#if BSP_DSP
    if (!hifi4)
#endif
    {
        audio.channel = dma_start(&audio.line_before);
        if (audio.channel < 0 || IO_REG(channel_base(audio.channel) + 0x08) != chain[0].next)
            return AUDIO_NO_DMA;
    }

    *stage = STAGE_PADS;
    CODEC_STEPS(codec_clocks);
    for (unsigned i = 0; i < sizeof pads; i++)
        io_pad(pads[i], 1, IO_NONE);
    for (unsigned i = 0; i < AUDIO_CHANNELS; i++) {
        change(CODEC + 0xac, 0, 0x10u << i);
        io_delay_us(2);
        change(CODEC + 0xac, 0x10u << i, 0);
        change(CODEC + 0x80, 0, 2u << i);
        change(CODEC + 0x00, 0, 4u << i);
    }
    CODEC_STEPS(codec_run);

#if BSP_DSP
    if (hifi4) return AUDIO_OK;         /* smf_device_start_intcodec: the peer's src-dma reads the FIFO */
#endif
    began = io_ms();
    do {
        io_sleep_ms(1);
        if (dma_position(audio.channel) >= 2 * AUDIO_CHANNELS * 4)
            return AUDIO_OK;
    } while (io_ms() - began < 50);
    return AUDIO_NO_SAMPLES;
}

#if BSP_DSP
int audio_codec_dsp_start(void)
{
    enum stage stage = STAGE_NONE;
    if (!claim_codec(CODEC_HIFI4)) return -EBUSY;
    sleep_hold(SLEEP_AUDIO, true);      /* codec clocks can outlive the DSP's sleep hold during teardown */
    audio.channel = -1;
    audio.status.frames = 0;
    audio.status.error = switch_on(&stage, true);
    if (!audio.status.error) return 0;
    switch_off(stage);
    sleep_hold(SLEEP_AUDIO, false);
    release_codec();
    return -EIO;
}

void audio_codec_dsp_stop(void)
{
    uint32_t state = io_irq_save();
    bool owns_codec = owner == CODEC_HIFI4;
    io_irq_restore(state);
    if (!owns_codec) return;            /* DSP start and stop are serialized by the services thread */
    switch_off(STAGE_PADS);
    sleep_hold(SLEEP_AUDIO, false);
    release_codec();
}
#endif

static int begin(enum audio_source source, uint32_t hz_wrong)
{
    enum stage stage = STAGE_NONE;

    sleep_hold(SLEEP_AUDIO, true);              /* codec and its DMA run on the clocks deep sleep stops (bsp/sleep.h); also for start_again() */
    memset(&audio, 0, sizeof audio);
    audio.channel = -1;
    audio.source = source;
    audio.mixer.pickup = wanted;
    audio.status.hz_wrong = hz_wrong;
#if BSP_DSP
    audio.status.error = switch_on(&stage, false);
#else
    audio.status.error = switch_on(&stage);
#endif
    if (audio.status.error) {
        switch_off(stage);
        sleep_hold(SLEEP_AUDIO, false);
#if BSP_DSP
        release_codec();
#endif
        io_log("audio: start failed, error %d at step %d, power chip %08lx\n", audio.status.error, stage, (unsigned long)audio.status.pmu);
        return -EIO;
    }
    for (unsigned c = 0; c < AUDIO_CHANNELS; c++)
        audio.status.rms[c] = audio.status.peak[c] = -999;
    audio.moved_ms = audio.polled_ms = io_ms();
    audio.counter = IO_REG(CMU + 0x288);
    audio.position = dma_position(audio.channel);
    audio.written = audio.position;
    audio.status.running = audio.on = true;
    return 0;
}

int audio_start(enum audio_source source, enum audio_pickup pickup)
{
    if (source < AUDIO_BONE || source > AUDIO_BOTH || pickup > AUDIO_AROUND)
        return -EINVAL;
#if BSP_DSP
    if (dsp_stop_fault()) return -EIO;
    if (!claim_codec(CODEC_ALONE))
#else
    if (audio.on)
#endif
        return -EBUSY;
    wanted = pickup;
    return begin(source, 0);
}

#if BSP_DSP
static void stop_alone(void)
#else
void audio_stop(void)
#endif
{
    if (!audio.on)
        return;
    audio.on = audio.status.running = audio.status.wearer = audio.status.someone = false;
    switch_off(STAGE_PADS);
    sleep_hold(SLEEP_AUDIO, false);
}

#if BSP_DSP
void audio_stop(void)
{
    if (!audio.on) return;
    stop_alone();
    release_codec();
}
#endif

void audio_set_pickup(enum audio_pickup pickup) { wanted = pickup; }

/* Brings audio.written up to date. The ring may have gone round more than once since the last look. */
static void look(void)
{
    uint32_t position = dma_position(audio.channel), now = io_ms(), counter = IO_REG(CMU + 0x288);
    uint32_t moved = (position - audio.position + RING) % RING;
    uint64_t expected = (uint64_t)(now - audio.polled_ms) * BYTES_PER_MS;

    if (expected < RING / 2) {          /* not even at the double pace has the ring gone round; longer gaps do not count for the pace */
        audio.pace_ticks += counter - audio.counter;
        audio.pace_bytes += moved;
    }
    if (moved) {
        audio.moved_ms = now;
        if (expected > moved + RING / 2)
            moved += (uint32_t)((expected - moved + RING / 2) / RING * RING);
    } else if (now - audio.polled_ms >= 140) {
        audio.moved_ms += now - audio.polled_ms;        /* may have gone round exactly once: no proof that it stands still */
    }
    audio.written += moved;
    audio.position = position;
    audio.polled_ms = now;
    audio.counter = counter;
}

/* Once in about a second. False: it was the first one since the start, and it was out of bounds. */
static bool pace_is_right(void)
{
    struct audio_status *s = &audio.status;
    uint32_t hz = audio.pace_bytes * (1000 / (2 * AUDIO_CHANNELS)) / (audio.pace_ticks / 6000);
    bool first = !s->hz_most;

    audio.pace_ticks = audio.pace_bytes = 0;
    s->hz = hz;
    s->hz_least = first || hz < s->hz_least ? hz : s->hz_least;
    s->hz_most = hz > s->hz_most ? hz : s->hz_most;
    return !first || (hz >= SLOWEST && hz <= FASTEST);
}

/* As a close and an open. Not a second time: then they stay off. */
static int start_again(void)
{
    io_log("audio: %lu samples a second, divider %d\n", (unsigned long)audio.status.hz, audio.status.divider);
#if BSP_DSP
    stop_alone();                       /* keep the codec through the restart */
#else
    audio_stop();
#endif
#if defined(BSP_BTH) && BSP_BTH
    io_log("audio: skipping codec power-cycle retry for BTH\n");
#else
    if (!audio.status.hz_wrong)
        return begin(audio.source, audio.status.hz);
#endif
#if BSP_DSP
    release_codec();
#endif
    audio.status.error = AUDIO_WRONG_PACE;
    return -EIO;
}

static void measure(const int16_t *raw)
{
    uint8_t alive = audio.status.alive;
    if (!audio.status.frames)
        memcpy(audio.first, raw, sizeof audio.first);
    for (unsigned c = 0; c < AUDIO_CHANNELS; c++)
        for (unsigned i = 0; i < AUDIO_FRAME && !(alive & 1u << c); i++)
            if (raw[i * AUDIO_CHANNELS + c] != audio.first[c])
                alive |= 1u << c;
    audio.status.alive = alive;

    if (audio.status.frames < SETTLE) {                 /* their switching on is not a level */
        memset(audio.mixer.square, 0, sizeof audio.mixer.square);
        memset(audio.mixer.peak, 0, sizeof audio.mixer.peak);
    } else if (++audio.second == AUDIO_RATE / AUDIO_FRAME) {
        for (unsigned c = 0; c < AUDIO_CHANNELS; c++) {
            uint64_t peak = (uint32_t)audio.mixer.peak[c];
            audio.status.rms[c] = (int16_t)audio_decibel(audio.mixer.square[c] * 256 / AUDIO_RATE);
            audio.status.peak[c] = (int16_t)audio_decibel(peak * peak * 256);
            audio.mixer.square[c] = 0;
            audio.mixer.peak[c] = 0;
        }
        audio.second = 0;
    }
}

int audio_read(int16_t *samples, int timeout_ms)
{
    const int16_t *raw;
    int16_t bone[AUDIO_FRAME], array[AUDIO_FRAME];
    uint32_t began = io_ms(), ticks;

    if (!audio.on)
        return -EPIPE;
    for (;;) {
        look();
        if (audio.pace_ticks >= 6000000 && !pace_is_right()) {
            int error = start_again();
            if (error)
                return error;
        }
        if (audio.written - audio.taken >= BLOCK)
            break;
        if (audio.polled_ms - audio.moved_ms >= 100) {
            audio_stop();
            audio.status.error = AUDIO_STALLED;
            io_log("audio: the samples stopped after %lu frames\n", (unsigned long)audio.status.frames);
            return -EIO;
        }
        if ((int32_t)(audio.polled_ms - began) >= timeout_ms)
            return -ETIMEDOUT;
        audio.status.waits++;
        io_sleep_ms(1 + (BLOCK - (uint32_t)(audio.written - audio.taken)) / BYTES_PER_MS);     /* until the rest of the block is there */
    }
    if (audio.written - audio.taken > RING - 2 * BLOCK) {       /* the oldest is being written over: go on near the newest */
        uint64_t newest = audio.written / BLOCK - 4;
        audio.status.lost += (uint32_t)(newest - audio.taken / BLOCK);
        audio.taken = newest * BLOCK;
    }

    raw = &ring[audio.taken % RING / 2];
    ticks = IO_REG(CMU + 0x288);                                /* 6 MHz */
    audio_mix(&audio.mixer, raw, wanted, bone, audio.source & AUDIO_ARRAY ? array : NULL);
    measure(raw);
    audio.status.load = (IO_REG(CMU + 0x288) - ticks) / 60;     /* 10 ms are 60,000 of them */
    audio.taken += BLOCK;
    if (audio.status.frames++ < SETTLE) {
        memset(bone, 0, sizeof bone);
        memset(array, 0, sizeof array);
    } else {
        audio.status.wearer = audio_voice(&audio.bone, bone, LEAST_BONE);
        if (audio.source & AUDIO_ARRAY)
            audio.status.someone = audio_voice(&audio.array, array, LEAST_ARRAY);
    }
    for (unsigned i = 0; i < AUDIO_FRAME; i++) {
        if (audio.source & AUDIO_BONE)
            *samples++ = bone[i];
        if (audio.source & AUDIO_ARRAY)
            *samples++ = array[i];
    }
    return 0;
}

void audio_status(struct audio_status *out)
{
    uint32_t state = io_irq_save();
    *out = audio.status;
    io_irq_restore(state);
}

size_t audio_report(char *out, size_t size)
{
    struct audio_status s;
    int n;
#if BSP_DSP
#undef audio_status
    audio_alone_status(&s);
    audio_dsp_status(&s);
#else
    audio_status(&s);
#endif
    n = snprintf(out, size, "{\"on\":%d,\"error\":%d,\"pmu\":\"%08lx\",\"frames\":%lu,\"lost\":%lu,\"load\":%lu,\"hz\":[%lu,%lu,%lu],\"wrong\":%lu,\"div\":%d,"
                 "\"alive\":%d,\"wearer\":%d,\"someone\":%d,\"rms\":[%d,%d,%d,%d,%d],\"peak\":[%d,%d,%d,%d,%d]"
#if BSP_DSP
                 ",\"path\":\"%s\",\"dsp\":{\"up\":%d,\"stage\":\"%s\",\"error\":%d,\"licence\":%ld,\"frames\":%lu,"
                 "\"bytes\":%lu,\"gaps\":%lu,\"late\":%lu,\"square\":[%lu,%lu],\"seconds\":%lu}"
#endif
                 "}", s.running, s.error,
                 (unsigned long)s.pmu, (unsigned long)s.frames, (unsigned long)s.lost, (unsigned long)s.load, (unsigned long)s.hz,
                 (unsigned long)s.hz_least, (unsigned long)s.hz_most, (unsigned long)s.hz_wrong, s.divider, s.alive, s.wearer, s.someone, s.rms[0],
                 s.rms[1], s.rms[2], s.rms[3], s.rms[4], s.peak[0], s.peak[1], s.peak[2], s.peak[3], s.peak[4]
#if BSP_DSP
                 , s.error == AUDIO_DSP_STOP ? "Error" : s.dsp ? "DSP" : "Alone",
                 s.dsp_up, s.dsp_stage, s.dsp_error, (long)(int32_t)s.dsp_licence,
                 (unsigned long)s.dsp_frames, (unsigned long)s.dsp_bytes, (unsigned long)s.dsp_gaps, (unsigned long)s.dsp_late,
                 (unsigned long)s.dsp_square[0], (unsigned long)s.dsp_square[1], (unsigned long)s.dsp_seconds
#endif
                 );
    return n < 0 || (size_t)n >= size ? 0 : (size_t)n;
}
