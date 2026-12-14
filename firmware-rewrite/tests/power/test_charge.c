/* Host tests of what writes: bsp/charge.c, and the switching off and the PMU interrupt of bsp/power.c. Built twice: as an
 * image that stays, with all switches, and as a trial image that is stuck. `run.py` builds and runs it.
 *
 * The model of the MAX17335 follows the datasheet (write protection, manual charging, the 1.4 s of AllowChgB). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "charge.h"
#include "i2c.h"
#include "input.h"
#include "power.h"

#if !CHARGE_ON || !POWER_OFF
#error build with POWER_OFF=1, and for an image that stays with CHARGE_WRITES=1 BOOT_ALLOW_CONFIRM=1
#endif

static int failures;
#define CHECK(x) ((x) ? (void)0 : (void)(failures++, printf("%s:%d: %s\n", __FILE__, __LINE__, #x)))
#define EQUAL(a, b) do { long long x_ = (a), y_ = (b); if (x_ != y_) { failures++; \
    printf("%s:%d: %s = %lld, wanted %s = %lld\n", __FILE__, __LINE__, #a, x_, #b, y_); } } while (0)

/* ---------------------------------------------------------- the board */

static uint32_t now_ms, lock_depth, delayed_us, cleared_line, masked_line;
static bool source_pin = true;                          /* low = voltage */
static struct chip {
    bool there, locked, shipped;
    uint16_t reg[256], before;                          /* value of the write to 0x61 right before this one */
    bool again;
    unsigned ignore61;                                  /* the next n pairs of writes to 0x61 do nothing */
    bool stuck61;                                       /* 0x61 never changes */
    uint32_t fed;
    bool allowed;
    unsigned permits, writes, refused, unknown, after;           /* after = transfers once it was told to disconnect */
} chip[2];
static unsigned fail_every, transfers;                  /* every n-th transfer fails */
static int garbage = -1;                                /* what a read of Config gives instead */
static uint16_t pmu[1024];
static bool pmu_there = true;
static char trace[4096];
static unsigned key_calls, key_starts;
static void (*line23)(void);

static void note(char kind, unsigned reg, unsigned value)
{
    size_t at = strlen(trace);
    if (at < sizeof trace - 16)
        snprintf(trace + at, sizeof trace - at, "%c%x=%x ", kind, reg, value);
}

volatile uint32_t *io_host_reg(uint32_t address)
{
    static uint32_t word;
    return address == 0xe000e280 ? &cleared_line : address == 0xe000e180 ? &masked_line : &word;
}
void io_lock(enum io_lock lock) { (void)lock; lock_depth++; }
void io_unlock(enum io_lock lock) { (void)lock; lock_depth--; }
uint32_t io_irq_save(void) { return lock_depth++; }
void io_irq_restore(uint32_t state) { lock_depth = state; }
void io_sleep_ms(uint32_t ms) { now_ms += ms; }
void io_delay_us(uint32_t us) { delayed_us += us; }
uint32_t io_ms(void) { return now_ms; }
void io_log(const char *format, ...) { (void)format; }
void io_pad(unsigned pin, unsigned function, enum io_pull pull) { (void)pin; (void)function; (void)pull; }
void io_output(unsigned pin, bool high) { (void)pin; (void)high; }
void io_input(unsigned pin) { (void)pin; }
bool io_read(unsigned pin) { return pin == 0x54 ? source_pin : true; }
void io_nvic_attach(unsigned line, void (*handler)(void)) { if (line == 23) line23 = handler; }
static struct boot_record last_run;
static bool stuck = BOOT_TRIAL;
bool boot_stuck(void) { return stuck; }
bool boot_may(bool on) { return on || (BOOT_TRIAL && stuck); }
bool gauges_lock(int timeout_ms) { (void)timeout_ms; return true; }
void gauges_unlock(void) { }
const struct boot_record *boot_last(void) { return last_run.magic ? &last_run : NULL; }
void input_power_key_irq(void) { key_calls++; pmu[0x5e] &= (uint16_t)~0x0c00; }
void input_power_key_interrupts(void) { key_starts++; }
int input_power_off(void) { note('o', 0, 0); return 0; }       /* input.c: sensor supply off, bus 0 low */
int io_pmu_read(unsigned reg, uint16_t *value) { *value = pmu[reg]; note('r', reg, *value); return pmu_there ? 0 : -ETIMEDOUT; }
int io_pmu_write(unsigned reg, uint16_t value)
{
    note('w', reg, value);
    if (!pmu_there)
        return -ETIMEDOUT;
    if (reg == 0x5e)                                    /* 1 clears */
        pmu[reg] &= (uint16_t)~value;
    else if (reg == 0x52)
        pmu[0x53] &= (uint16_t)~value;
    else
        pmu[reg] = value;
    return 0;
}

static struct chip *at(unsigned bus, unsigned address)
{
    struct chip *c = bus == 0 && address == 0x36 ? &chip[0] : bus == 0 && address == 0x76 ? &chip[1] : NULL;
    if (fail_every && ++transfers % fail_every == 0)
        return NULL;
    if (c)
        c->after += c->shipped;
    return c && c->there ? c : NULL;
}
int io_i2c_read(unsigned bus, unsigned address, unsigned reg, uint8_t *data, size_t count, unsigned flags)
{
    (void)flags;
    struct chip *c = at(bus, address);
    if (!c || count != 2)
        return -EIO;
    uint16_t value = reg == 0x0b && garbage >= 0 ? (uint16_t)garbage : c->reg[reg];
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
    c->again = false;
    return 0;
}
int io_i2c_write(unsigned bus, unsigned address, unsigned reg, uint8_t value)
{
    (void)bus; (void)address; (void)reg; (void)value;
    CHECK(!"a write of one byte");
    return 0;
}

/* What the stock writes; compare.py records it from the stock's own functions. */
static bool in_the_set(const struct chip *c, unsigned reg, uint16_t value)
{
    switch (reg) {
    case 0x00: return value == 0xffdf;
    case 0x0b: return ((value ^ c->reg[0x0b]) & ~0x8000) == 0 || value == (c->reg[0x0b] | 0x80);
    case 0x28: return value == 0x039a || value == 0x0600;
    case 0x2a: return value == 0xe280 || value == 0xd700;
    case 0x61:                                          /* 1.0.7.22's max17335_set_wp 0x10675670: the protection bits, the rest kept, the off bits 0 */
        return ((value & 0xf9) == 0 || (value & 0xf9) == 0xf9) && !(value & 0x300) && (value & ~0x3f9) == (c->reg[0x61] & ~0x3f9);
    default: return false;
    }
}

int io_i2c_send(unsigned bus, unsigned address, unsigned reg, const uint8_t *data, unsigned count)
{
    struct chip *c = at(bus, address);
    if (!c)
        return -EIO;
    CHECK(count == 2);
    uint16_t value = (uint16_t)(data[0] | data[1] << 8);
    c->writes++;
    if (!in_the_set(c, reg, value)) {
        c->unknown++;
        printf("write %02x=%04x is not one of the stock's\n", reg, value);
    }
    if (reg == 0x61) {
        if (c->again && c->before == value && c->ignore61)
            c->ignore61--;
        else if (c->again && c->before == value && !c->stuck61) {
            c->locked = value & 1;
            c->reg[0x61] = value;
        }
        c->again = true;
        c->before = value;
        return 0;
    }
    c->again = false;
    if (c->locked) {
        c->refused++;
        return 0;                                       /* the chip takes the bytes and does nothing */
    }
    if (reg == 0x00) {
        if (!(value & 0x20))
            c->allowed = true, c->fed = now_ms, c->permits++;
    } else if (reg == 0x0b) {
        c->reg[reg] = value;
        c->shipped |= value >> 7 & 1;
    } else if (c->reg[0x0b] & 0x8000) {                 /* voltage and current are the host's in manual charging only */
        c->reg[reg] = value;
    }
    return 0;
}

static bool charging(const struct chip *c)
{
    return c->allowed && now_ms - c->fed <= 1400 && !source_pin;
}

static void warm(int i, double celsius) { chip[i].reg[0x1b] = (uint16_t)(int16_t)(celsius * 256); }

static void fresh_chips(void)
{
    memset(chip, 0, sizeof chip);
    for (int i = 0; i < 2; i++) {
        chip[i].there = chip[i].locked = true;
        chip[i].reg[0x0b] = 0x7007;                     /* as after the stock's start */
        chip[i].reg[0x28] = 0x0bb8;                     /* automatic values of the chip's memory, made up */
        chip[i].reg[0x2a] = 0xe100;
        chip[i].reg[0x61] = 0x00f9;
        chip[i].reg[0x1a] = 3800 * 64 / 5;
        warm(i, 25);
    }
    fail_every = 0;
    garbage = -1;
}

/* Lets the thread run for a time. Returns the longest time in which chip `i` was not charging. */
static uint32_t run(uint32_t ms, int i)
{
    uint32_t end = now_ms + ms, worst = 0, since = now_ms;
    while ((int32_t)(end - now_ms) > 0) {
        int wait = charge_pass();
        EQUAL(lock_depth, 0);
        uint32_t next = wait < 0 || now_ms + (uint32_t)wait > end ? end : now_ms + (uint32_t)wait;
        for (; now_ms < next; now_ms++) {
            if (charging(&chip[i]))
                since = now_ms + 1;
            else if (now_ms + 1 - since > worst)
                worst = now_ms + 1 - since;
        }
    }
    return worst;
}

/* ------------------------------------------------------------ charging */

static void test_start(void)                            /* the first program after one that died while it charged */
{
    fresh_chips();
    chip[0].reg[0x0b] = 0xf007;
    chip[1].reg[0x61] = 0x02f9;
    source_pin = true;
    garbage = 0xffff;                                   /* Config cannot be read at first: nothing is written back */
    EQUAL(charge_pass(), 10000);
    EQUAL(chip[0].writes + chip[1].writes, 0);
    garbage = -1;
    EQUAL(charge_pass(), -1);
    EQUAL(chip[0].reg[0x0b], 0x7007);
    EQUAL(chip[1].writes, 0);                           /* nothing to change there */
    unsigned writes = chip[0].writes;
    EQUAL(charge_pass(), -1);
    EQUAL(chip[0].writes, writes);
    CHECK(chip[0].locked && chip[1].locked);
}

static void test_charging(void)
{
    struct charge_status s;

    source_pin = false;
    CHECK(run(100, 0) < 60);                            /* plugged in: charging at once */
    for (int i = 0; i < 2; i++) {
        EQUAL(chip[i].reg[0x0b], 0xf007);
        EQUAL(chip[i].reg[0x2a], 0xe280);
        EQUAL(chip[i].reg[0x28], 0x039a);
        EQUAL(chip[i].reg[0x61], 0x00f9);               /* a forced-off switch of the program before us is gone */
    }
    EQUAL(run(600000, 0), 0);                           /* ten minutes without a gap */
    charge_status(&s);
    CHECK(s.source && s.cell[0].step == CHARGE_NORMAL && s.cell[1].step == CHARGE_NORMAL);
    CHECK(s.cell[0].feeds >= 1180 && s.cell[0].feeds <= 1205 && s.cell[0].errors <= 1);

    for (int t = -30; t <= 80; t++) {                   /* every step, up and down, one cell */
        static const int order[] = { 0, 1 };
        for (unsigned k = 0; k < 2; k++) {
            int celsius = order[k] ? 50 - t : t;
            warm(1, celsius);
            run(3000, 1);
            bool wanted = celsius < 55 && celsius > -15;
            CHECK(charging(&chip[1]) == wanted);
            CHECK(charging(&chip[0]));
            EQUAL(chip[1].reg[0x2a], celsius >= 45 && celsius <= 60 ? 0xd700 : 0xe280);
            EQUAL(chip[1].reg[0x28], celsius >= 45 && celsius <= 60 ? 0x0600 : 0x039a);
            EQUAL(chip[0].reg[0x2a], 0xe280);
        }
    }
    warm(1, 25);
    run(3000, 0);

    source_pin = true;                                  /* a bad contact for a second is not an end */
    run(1000, 0);
    EQUAL(chip[0].reg[0x0b], 0xf007);
    source_pin = false;
    run(3000, 0);
    CHECK(charging(&chip[0]) && charging(&chip[1]));

    source_pin = true;
    run(1800, 0);
    EQUAL(chip[0].reg[0x0b], 0x7007);
    EQUAL(chip[1].reg[0x0b], 0x7007);
    unsigned writes = chip[0].writes + chip[1].writes;
    EQUAL(charge_pass(), -1);
    run(60000, 0);
    EQUAL(chip[0].writes + chip[1].writes, writes);     /* no source: no write at all */
    charge_status(&s);
    CHECK(!s.source && s.cell[0].step == CHARGE_NONE);

    source_pin = false;                                 /* the thread hangs for 20 s: the chip stops by itself, then goes on */
    run(5000, 0);
    now_ms += 20000;
    CHECK(!charging(&chip[0]));
    run(100, 0);
    CHECK(charging(&chip[0]) && charging(&chip[1]));
}

/* The write protection as 1.0.7.22 sets it: read back, three tries, then nothing more to that gauge (charge.c protect()). */
static void test_protection(void)
{
    struct charge_status s;

    fresh_chips();
    source_pin = false;
    chip[0].reg[0x61] = 0x04ff;                         /* bits 1, 2 and 10 are not the protection's: kept */
    chip[0].ignore61 = 2;                               /* the first two tries do nothing */
    run(1000, 0);
    EQUAL(chip[0].reg[0x61], 0x04ff);
    CHECK(charging(&chip[0]) && charging(&chip[1]));
    charge_status(&s);
    CHECK(s.protection_retries >= 2 && s.locked_out == 0);
    EQUAL(chip[0].unknown + chip[1].unknown, 0);

    chip[1].stuck61 = true;                             /* the right one never opens */
    unsigned before = chip[1].writes;
    run(3000, 0);
    charge_status(&s);
    EQUAL(s.locked_out, 2);
    EQUAL(chip[1].writes, before + 6);                  /* three tries of two writes each, then nothing */
    CHECK(charging(&chip[0]) || BOOT_TRIAL);            /* an image that stays goes on with the other cell */
    CHECK(!charging(&chip[1]));
    before = chip[1].writes;
    run(60000, 0);
    EQUAL(chip[1].writes, before);
    CHECK(!BOOT_TRIAL || !charging(&chip[0]));          /* a stuck trial image stops both cells when one gives no good answer */
    fresh_chips();
}

static void test_failures(void)
{
    struct charge_status s;

    static const uint16_t nonsense[] = { 0x0000, 0xffff, 2000 * 64 / 5, 5001 * 64 / 5 };
    for (unsigned k = 0; k <= sizeof nonsense / sizeof nonsense[0]; k++) {      /* one chip gone, or with a voltage that cannot be */
        if (k)
            chip[1].reg[0x1a] = nonsense[k - 1];
        else
            chip[1].there = false;
        unsigned before = chip[0].permits, its = chip[1].permits;
        uint32_t gap = run(20000, 0);
        EQUAL(chip[1].permits, its);                    /* not one more permission, from the next turn on */
        if (BOOT_TRIAL)
            CHECK(chip[0].permits == before && !charging(&chip[0]));            /* a stuck trial stops both */
        else
            EQUAL(gap, 0);                              /* an image that stays: the other one goes on without a gap, like the stock */
        chip[1].there = true;
        chip[1].reg[0x1a] = 3800 * 64 / 5;
        run(2000, 1);
        CHECK(charging(&chip[0]) && charging(&chip[1]));
    }

    memcpy(&chip[1].reg[0x0b], &(uint16_t){ 0x7007 }, 2);       /* a chip that started again by itself: set up again */
    chip[1].reg[0x2a] = 0xe100;
    run(2000, 1);
    CHECK(chip[1].reg[0x0b] == 0xf007 && chip[1].reg[0x2a] == 0xe280);

    garbage = 0xffff;                                   /* Config unreadable: never written back, and no longer fed */
    unsigned feeds = (charge_status(&s), s.cell[0].feeds);
    run(5000, 0);
    charge_status(&s);
    CHECK(s.cell[0].feeds == feeds && !charging(&chip[0]));
    EQUAL(chip[0].reg[0x0b], 0xf007);
    garbage = -1;
    run(2000, 0);
    CHECK(charging(&chip[0]));

    for (unsigned n = 2; n < 60; n++) {                 /* every n-th transfer fails */
        fail_every = n;
        run(5000, 0);
        CHECK(!chip[0].shipped && !chip[1].shipped);
        source_pin = !source_pin;
        run(5000, 1);
        source_pin = !source_pin;
    }
    fail_every = 0;
    source_pin = false;
    run(3000, 0);
    CHECK(charging(&chip[0]) && charging(&chip[1]) && chip[0].locked && chip[1].locked);
    source_pin = true;
    run(15000, 0);
    CHECK(chip[0].reg[0x0b] == 0x7007 && chip[1].reg[0x0b] == 0x7007);

    srand(17335);                                       /* three hours of everything at once */
    for (uint32_t end = now_ms + 86400000u / 8; now_ms < end;) {
        if (rand() % 4 == 0) source_pin = rand() % 2;
        if (rand() % 4 == 0) warm(rand() % 2, rand() % 100 - 25);
        if (rand() % 8 == 0) chip[rand() % 2].there = rand() % 4 != 0;
        fail_every = rand() % 3 ? 0 : 2 + (unsigned)rand() % 40;
        garbage = rand() % 10 ? -1 : rand() & 0xffff;
        if (garbage >= 0 && !(garbage & 0x0910)) garbage |= 0x0100;      /* what the check can see */
        run((uint32_t)rand() % 8000 + 1, rand() % 2);
    }
    chip[0].there = chip[1].there = true;
    EQUAL(chip[0].unknown + chip[1].unknown, 0);
    EQUAL(chip[0].refused + chip[1].refused, 0);        /* never writes past the lock */
    CHECK(!chip[0].shipped && !chip[1].shipped);
}

/* --------------------------------------------------------- switching off */

static void test_cut_off(void)
{
    fresh_chips();
    EQUAL(charge_cut_off(), 2);
    CHECK(chip[0].shipped && chip[1].shipped);
    EQUAL(chip[0].reg[0x0b], 0x7087);
    EQUAL(chip[0].after + chip[1].after, 0);            /* not one transfer to a chip after its command */
    fresh_chips();
    chip[0].there = false;
    EQUAL(charge_cut_off(), 1);                         /* the other one is cut off in any case */
    CHECK(chip[1].shipped);
    fresh_chips();
    garbage = 0xffff;
    EQUAL(charge_cut_off(), 0);
    EQUAL(chip[0].writes + chip[1].writes, 0);
    fresh_chips();
    fail_every = 9;                                     /* one transfer of it fails: the second try does it */
    transfers = 0;
    EQUAL(charge_cut_off(), 2);
    EQUAL(chip[0].unknown + chip[1].unknown, 0);
}

static enum power_end after(int readings, int mv, int celsius)
{
    enum power_end end = POWER_GO_ON;
    for (int i = 0; i < 2; i++) {
        chip[i].reg[0x06] = 50 * 256;
        chip[i].reg[0x1a] = (uint16_t)(3900 * 64 / 5);
        warm(i, 25);
    }
    chip[1].reg[0x1a] = (uint16_t)(mv * 64 / 5);
    warm(1, celsius);
    while (readings-- && end == POWER_GO_ON) {
        EQUAL(power_update(), 0);
        end = power_end();
    }
    return end;
}

static void test_end(void)                              /* an image that stays: nothing below the old firmware's own limits */
{
    fresh_chips();
    source_pin = true;
    EQUAL(after(100, 3100, 25), POWER_GO_ON);           /* low: goes on, unlike a trial */
    EQUAL(after(2, 2950, 25), POWER_GO_ON);
    EQUAL(after(1, 2950, 25), POWER_CUT_OFF);
    EQUAL(after(1, 3900, 25), POWER_GO_ON);
    EQUAL(after(3, 3900, 55), POWER_SWITCH_OFF);
    EQUAL(after(1, 3900, 25), POWER_GO_ON);
    EQUAL(after(3, 3900, -15), POWER_SWITCH_OFF);
    EQUAL(after(1, 3900, 25), POWER_GO_ON);
    source_pin = false;
    EQUAL(after(100, 2950, 25), POWER_GO_ON);           /* on the charger an empty cell is no reason */
    EQUAL(after(3, 3900, 55), POWER_SWITCH_OFF);        /* a hot one is */
    source_pin = true;
    EQUAL(after(1, 3900, 25), POWER_GO_ON);
    last_run = (struct boot_record){ .magic = BOOT_RECORD_MAGIC, .reason = BOOT_RESTART };
    EQUAL(after(59, 2950, 25), POWER_GO_ON);            /* it did not go off and the reset led here: ten minutes, not 30 s */
    EQUAL(after(1, 2950, 25), POWER_CUT_OFF);
    last_run.reason = BOOT_WATCHDOG;
    EQUAL(after(1, 3900, 25), POWER_GO_ON);
    EQUAL(after(3, 2950, 25), POWER_CUT_OFF);
    last_run.magic = 0;
    EQUAL(chip[0].writes + chip[1].writes, 0);
}

static void test_pmu_off(void)
{
    memset(pmu, 0, sizeof pmu);
    for (int type = 0; type < 4; type++) {              /* a PMU we do not know: not one write */
        static const uint16_t id[4][2] = { { 0x1890, 0 }, { 0x18a0, 0x0650 }, { 0x18f0, 0x0000 }, { 0, 0 } };
        pmu[0] = id[type][0], pmu[1] = id[type][1];
        trace[0] = 0;
        EQUAL(power_pmu_off(), -ENODEV);
        CHECK(!strchr(trace, 'w'));
    }
    pmu[0] = 0x18f0, pmu[1] = 0x0650;
    pmu[0x10c] = 0x2b80, pmu[5] = 0x1234, pmu[0x44] = 0x0098, pmu[0x4f] = 0xa040;
    trace[0] = 0, delayed_us = 0;
    EQUAL(power_pmu_off(), -EIO);                       /* the model stays on */
    const char *wanted = "r0=18f0 r1=650 r10c=2b80 w10c=2a00 r5=1234 w5=1334 r44=98 w44=18 o0=0 r4f=a040 w4f=a041 w4f=a041 ";   /* o: input_power_off() */
    CHECK(!strncmp(trace, wanted, strlen(wanted)));
    EQUAL(delayed_us, 494400);
    EQUAL(pmu[0x4f], 0xa041);
    pmu_there = false;                                  /* the bus hangs: an error at once, not 100 tries */
    delayed_us = 0;
    EQUAL(power_pmu_off(), -ENODEV);
    EQUAL(delayed_us, 0);
    pmu_there = true;
}

static void test_line_23(void)
{
    pmu[0] = 0x18a0;
    power_start_key();
    CHECK(!line23 && !key_starts);                      /* unknown PMU: the key stays with the polling of input.c */
    pmu[0] = 0x18f0, pmu[1] = 0x0650;
    power_start_key();
    CHECK(line23 && key_starts == 1 && cleared_line == 1u << 23);
    pmu[0x5e] = 0x0400;
    line23();
    EQUAL(key_calls, 1);
    EQUAL(pmu[0x5e], 0);
    pmu[0x5e] = 0x0808;                                 /* key and calendar together */
    line23();
    EQUAL(key_calls, 2);
    EQUAL(pmu[0x5e], 0);
    pmu[0x53] = 0x2001;                                 /* something of the stage before us: cleared */
    line23();
    EQUAL(pmu[0x53], 0);
    EQUAL(key_calls, 2);
    for (int i = 0; i < 31; i++)
        line23();
    pmu[0x5e] = 0x0400;
    line23();                                           /* a real one in between starts the count again */
    EQUAL(masked_line, 0);
    for (int i = 0; i < 32; i++)
        line23();
    EQUAL(masked_line, 1u << 23);                       /* calls for nothing: off, not a hang */
}

int main(void)
{
    test_start();
    test_charging();
    test_failures();
    test_cut_off();
    test_end();
    test_pmu_off();
    test_line_23();
    test_protection();                                  /* last: a gauge it locks out stays so for the run */
    printf(failures ? "FAIL: %d\n" : "PASS: host tests of charging and switching off\n", failures);
    return failures != 0;
}
