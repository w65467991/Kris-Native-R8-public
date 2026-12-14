/* Host tests of bsp/power.c and bsp/motion.c: formulas, rules, missing and failing chips. `run.py` builds and runs it.
 * Built without any switch, as a trial image: nothing may be written to a gauge. What writes is tested in test_charge.c.
 * With the argument "replay" it reads samples from stdin and prints what the head-up rule does, for compare.py. */
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "boot.h"
#include "charge.h"
#include "i2c.h"
#include "input.h"
#include "motion.h"
#include "power.h"
#include "sleep.h"

static int failures;
#define CHECK(x) ((x) ? (void)0 : (void)(failures++, printf("%s:%d: %s\n", __FILE__, __LINE__, #x)))
#define EQUAL(a, b) do { long long x_ = (a), y_ = (b); if (x_ != y_) { failures++; \
    printf("%s:%d: %s = %lld, wanted %s = %lld\n", __FILE__, __LINE__, #a, x_, #b, y_); } } while (0)

/* ---------------------------------------------------------- the board */

static uint32_t now_ms, lock_depth;
static uint16_t gauge[2][256], pmu[1024];
static bool gauge_there[2] = { true, true }, pmu_there = true, level[128] = { [0x54] = true }, folded;
static uint8_t icm[256], st[256];
static bool icm_there, st_there;
static unsigned gauge_writes, reads, posts, pmu_writes;
static uint32_t words[4096];

volatile uint32_t *io_host_reg(uint32_t address)
{
    static uint32_t idle = 6;                   /* I2C status: room, empty, not busy */
    if (address == 0x40080050)
        words[0]++;
    if (address == 0x40006070 || address == 0x40007070)
        return &idle;
    if (address == 0x40006010)
        gauge_writes++;
    return address == 0x40080050 ? &words[0] : &words[1 + (address >> 2) % 4095];
}
void io_lock(enum io_lock lock) { (void)lock; lock_depth++; }
void io_unlock(enum io_lock lock) { (void)lock; lock_depth--; }
uint32_t io_irq_save(void) { return lock_depth++; }
void io_irq_restore(uint32_t state) { lock_depth = state; }
void io_sleep_ms(uint32_t ms) { now_ms += ms; }
void io_delay_us(uint32_t us) { (void)us; }
uint32_t io_ms(void) { return now_ms; }
void io_log(const char *format, ...) { (void)format; }
void io_pad(unsigned pin, unsigned function, enum io_pull pull) { (void)pin; (void)function; (void)pull; }
void io_output(unsigned pin, bool high) { level[pin] = high; }
void io_input(unsigned pin) { (void)pin; }
void io_nvic_attach(unsigned line, void (*handler)(void)) { (void)line; (void)handler; }
static bool stuck;
static struct boot_record last_run;
bool boot_stuck(void) { return stuck; }
bool boot_may(bool on) { return on || (BOOT_TRIAL && stuck); }
static bool gauges_held, gauges_busy;
static unsigned gauges_free_reads;                      /* reads of a gauge without the lock */
bool gauges_lock(int timeout_ms)
{
    CHECK(!gauges_held);
    CHECK(!gauges_busy || timeout_ms >= 0);             /* somebody who keeps it must not stop the caller */
    return gauges_busy ? false : (gauges_held = true);
}
void gauges_unlock(void) { CHECK(gauges_held), gauges_held = false; }
const struct boot_record *boot_last(void) { return last_run.magic ? &last_run : NULL; }
void input_power_key_irq(void) { }
void input_power_key_interrupts(void) { }
int input_power_off(void) { return 0; }
bool io_read(unsigned pin) { return level[pin]; }
void input_status(struct input_status *out) { *out = (struct input_status){ .folded = folded }; }
bool input_post(enum input_type type, int value) { posts += type == INPUT_HEAD_UP && value == 1; return true; }

int io_i2c_read(unsigned bus, unsigned address, unsigned reg, uint8_t *data, size_t count, unsigned flags)
{
    (void)flags;
    reads++;
    for (unsigned i = 0; i < 2; i++)
        if (bus == 0 && address == (i ? 0x76 : 0x36) && gauge_there[i] && count == 2) {
            gauges_free_reads += !gauges_held;
            data[0] = (uint8_t)gauge[i][reg];
            data[1] = (uint8_t)(gauge[i][reg] >> 8);
            return 0;
        }
    if (bus == 1 && ((address == 0x68 && icm_there) || (address == 0x6a && st_there))) {
        memcpy(data, (address == 0x68 ? icm : st) + reg, count);
        return 0;
    }
    return -EIO;
}
void io_i2c_begin(unsigned bus, unsigned address) { (void)address; io_lock(IO_LOCK_I2C0 + bus); }
int io_i2c_end(unsigned bus, int error) { io_unlock(IO_LOCK_I2C0 + bus); return error; }
int io_i2c_write(unsigned bus, unsigned address, unsigned reg, uint8_t value)
{
    if (bus == 0)
        gauge_writes++;
    if (bus != 1 || !((address == 0x68 && icm_there) || (address == 0x6a && st_there)))
        return -EIO;
    (address == 0x68 ? icm : st)[reg] = value;
    if (address == 0x68 && reg == 0x7f)
        icm[0x19] = 0x80;
    return 0;
}
static unsigned pmu_reads, pmu_fail_at;                 /* the read with this number finds the bus taken */
int io_pmu_read(unsigned reg, uint16_t *value)
{
    if (++pmu_reads == pmu_fail_at) {
        *value = 0;
        return -EAGAIN;
    }
    *value = pmu[reg];
    return pmu_there ? 0 : -ETIMEDOUT;
}
int io_pmu_write(unsigned reg, uint16_t value)
{
    pmu_writes++;
    pmu[reg] = value;
    if (reg == 0x178 && (value & 1))
        memcpy(&pmu[0x17d], &pmu[0x179], 8);
    return pmu_there ? 0 : -ETIMEDOUT;
}

/* ------------------------------------------------------------ battery */

static void set_gauge(int i, double percent, int mv, double ma, double celsius)
{
    gauge[i][0x06] = (uint16_t)(percent * 256);
    gauge[i][0x1a] = (uint16_t)(mv / 0.078125);
    gauge[i][0x1c] = (uint16_t)(int16_t)lround(ma / 0.078125);
    gauge[i][0x1b] = (uint16_t)(int16_t)lround(celsius * 256);
}

static void test_formulas(void)
{
    EQUAL(power_cell_mv(51200), 4000);
    EQUAL(power_cell_mv(0xffff), 5120);
    EQUAL(power_cell_ma(0), 0);
    for (int raw = -32768; raw < 32768; raw++) {
        EQUAL(power_cell_ma((uint16_t)raw), lround(raw * 0.078125));
        EQUAL(power_cell_celsius((uint16_t)raw), lround(raw / 256.0));
        if (failures > 5)
            return;
    }
    struct power_cell c[2] = { { .present = true, .level = 82 << 8 }, { .present = true, .level = 82 << 8 } };
    EQUAL(power_percent(c), 86);                /* 82 % in the chip: the stock shows 86 */
    c[0].level = 0x5f00, c[1].level = 0x5f00;
    EQUAL(power_percent(c), 100);
    c[1].level = 0x5eff;
    EQUAL(power_percent(c), 99);
    c[0].level = c[1].level = 0;
    EQUAL(power_percent(c), 1);
    c[0].level = 100 << 8;
    EQUAL(power_percent(c), 53);                /* mean of full and empty */
    c[0].present = false;
    EQUAL(power_percent(c), 1);
    c[1].present = false;
    EQUAL(power_percent(c), -1);
}

static struct power_status read_power(void)
{
    struct power_status s;
    power_update();
    power_status(&s);
    return s;
}

static void test_battery(void)
{
    power_start_hardware();
    CHECK(!level[0x1a] && !level[0x1b] && !level[0x0d] && !level[0x23]);

    set_gauge(0, 80, 4000, -30, 25);
    set_gauge(1, 60, 3900, -20, 27);
    struct power_status s = read_power();
    CHECK(s.cell[0].present && s.cell[1].present && !s.source);
    EQUAL(s.percent, 73);
    EQUAL(s.mv, 3950);
    EQUAL(s.ma, -50);
    EQUAL(s.celsius, 26);
    EQUAL(s.state, POWER_OK);

    gauge[1][0x0b] = 0x8000;
    gauge[1][0x61] = 0x0200;
    s = read_power();
    CHECK(!s.cell[0].manual && s.cell[1].manual && s.cell[1].discharge_off && !s.cell[1].charge_off);
    gauge[1][0x0b] = gauge[1][0x61] = 0;

    gauge_there[1] = false;                     /* one chip gone: go on with the other, like the stock */
    EQUAL(power_update(), 0);
    s = read_power();
    CHECK(s.cell[0].present && !s.cell[1].present);
    EQUAL(s.percent, 84);
    EQUAL(s.mv, 4000);
    EQUAL(s.errors, 2);
    gauge_there[0] = false;
    reads = 0;
    EQUAL(power_update(), -ENODEV);
    CHECK(reads <= 4);                          /* gives up at the first register */
    s = read_power();
    EQUAL(s.percent, -1);
    EQUAL(s.state, POWER_UNKNOWN);
    gauge_there[0] = gauge_there[1] = true;

    set_gauge(0, 0, 0, 0, 0);                   /* answers, but nonsense */
    set_gauge(1, 50, 3800, 0, 25);
    s = read_power();
    CHECK(!s.cell[0].present && s.cell[1].present);

    set_gauge(0, 18, 3600, 0, 25), set_gauge(1, 18, 3600, 0, 25);
    EQUAL(read_power().state, POWER_LOW);
    set_gauge(0, 5, 3500, 0, 25), set_gauge(1, 5, 3500, 0, 25);
    EQUAL(read_power().state, POWER_END);
    set_gauge(0, 11, 3500, 0, 25), set_gauge(1, 11, 3500, 0, 25);
    EQUAL(read_power().state, POWER_END);       /* shows 12: stays until 13 is passed */
    set_gauge(0, 14, 3500, 0, 25), set_gauge(1, 14, 3500, 0, 25);
    EQUAL(read_power().state, POWER_LOW);
    set_gauge(0, 60, 3290, 0, 25);              /* a gauge that is wrong about its level */
    EQUAL(read_power().state, POWER_END);
    set_gauge(0, 60, 3001, 0, 25);
    EQUAL(read_power().state, POWER_END);
    set_gauge(0, 60, 2999, 0, 25);              /* one cell is enough, like the stock */
    EQUAL(read_power().state, POWER_EMPTY);
    set_gauge(0, 60, 3050, 0, 25);
    EQUAL(read_power().state, POWER_EMPTY);
    set_gauge(0, 60, 3070, 0, 25);
    EQUAL(read_power().state, POWER_END);
    set_gauge(0, 60, 2900, 0, 25);
    level[0x54] = false;                        /* charger */
    s = read_power();
    CHECK(s.source);
    EQUAL(s.state, POWER_OK);
    set_gauge(0, 60, 3800, 0, 55);
    EQUAL(read_power().state, POWER_TEMPERATURE);       /* also with a charger */
    set_gauge(0, 60, 3800, 0, 53);
    EQUAL(read_power().state, POWER_TEMPERATURE);
    set_gauge(0, 60, 3800, 0, 51);
    EQUAL(read_power().state, POWER_OK);
    set_gauge(1, 60, 3800, 0, -15);
    EQUAL(read_power().state, POWER_TEMPERATURE);
    level[0x54] = true;
    EQUAL(gauge_writes, 0);                     /* the rule of this file */
    EQUAL(lock_depth, 0);
}

/* This file is built as a trial. An image that stays is in test_charge.c. */
static enum power_end after(int readings)
{
    enum power_end end = POWER_GO_ON;
    while (readings-- && end == POWER_GO_ON) {
        power_update();
        end = power_end();
    }
    return end;
}

static void test_end(void)
{
    enum power_end off = POWER_OFF ? POWER_SWITCH_OFF : POWER_NO_WAY_OUT, cut = POWER_OFF ? POWER_CUT_OFF : POWER_NO_WAY_OUT;

    CHECK(BOOT_TRIAL);
    level[0x54] = true;
    set_gauge(0, 80, 3900, 0, 25), set_gauge(1, 80, 3900, 0, 25);
    EQUAL(after(100), POWER_GO_ON);
    set_gauge(0, 5, 3500, 0, 25), set_gauge(1, 5, 3500, 0, 25);         /* low: back to the old firmware while there is enough left */
    EQUAL(after(2), POWER_GO_ON);
    set_gauge(0, 80, 3900, 0, 25), set_gauge(1, 80, 3900, 0, 25);       /* a good one in between */
    EQUAL(after(1), POWER_GO_ON);
    set_gauge(0, 5, 3500, 0, 25), set_gauge(1, 5, 3500, 0, 25);
    EQUAL(after(2), POWER_GO_ON);
    EQUAL(after(1), POWER_RETURN);
    level[0x54] = false;                                                /* a charger: no reason to end */
    EQUAL(after(50), POWER_GO_ON);
    set_gauge(0, 80, 3900, 0, 56);
    EQUAL(after(3), POWER_RETURN);
    level[0x54] = true;

    stuck = true;                                                       /* a reset would lead back here: never again */
    set_gauge(0, 5, 3500, 0, 25);
    EQUAL(after(8640), POWER_GO_ON);                                    /* a day of "low" */
    set_gauge(0, 1, 2990, 0, 25);
    EQUAL(after(2), POWER_GO_ON);
    EQUAL(after(1), cut);
    EQUAL(after(1), cut);                                               /* and goes on saying so */
    set_gauge(0, 80, 3900, 0, 56);
    EQUAL(after(3), off);
    set_gauge(0, 80, 3900, 0, 25);
    EQUAL(after(3), POWER_GO_ON);

    last_run = (struct boot_record){ .magic = BOOT_RECORD_MAGIC, .reason = BOOT_RESTART };
    set_gauge(0, 1, 2990, 0, 25);                                       /* it did not switch off, the reset led here */
    EQUAL(after(59), POWER_GO_ON);
    EQUAL(after(1), cut);
    stuck = false;                                                      /* a trial does not wait, whatever was before */
    set_gauge(0, 80, 3900, 0, 25), after(1);
    set_gauge(0, 5, 3500, 0, 25), set_gauge(1, 5, 3500, 0, 25);
    EQUAL(after(3), POWER_RETURN);
    last_run.magic = 0;
    set_gauge(0, 80, 3900, 0, 25), set_gauge(1, 80, 3900, 0, 25), after(1);
    EQUAL(gauge_writes, 0);
}

/* bsp/sleep.c: the time a deep sleep took from the 6 MHz counter, by the slow one. Either counter may have run. */
static void test_sleep_time(void)
{
    EQUAL(sleep_lost_us(16384, 0, 11719), 1000021);         /* the fast one stood still for a second, by the measured ratio */
    EQUAL(sleep_lost_us(16384, 0, 0), 1000021);             /* no measurement: the nominal 11719 */
    EQUAL(sleep_lost_us(16384, 0, 99999), 1000021);         /* nonsense: the nominal */
    EQUAL(sleep_lost_us(16384, 0, 12000), 1024000);         /* a slow clock 2.4 % slow against the crystal, as the emulator's 16000 Hz */
    EQUAL(sleep_lost_us(16384, 1000021, 11719), 0);         /* it ran: nothing to add */
    EQUAL(sleep_lost_us(16384, 1024000, 11719), 0);         /* it ran faster than the slow one says: never less than nothing */
    EQUAL(sleep_lost_us(16384, 400000, 11719), 600021);
    EQUAL(sleep_lost_us(16384, -5000000, 11719), 6000021);  /* it went back 5 s: all of it is made good */
    EQUAL(sleep_lost_us(0, 5, 11719), 0);
    EQUAL(sleep_lost_us(1, 0, 11719), 61);                  /* 61.04 us, rounded */
    EQUAL(sleep_lost_us(0xffffffffu, 0, 12500), 279620266602u);     /* 72 hours: no overflow */
    CHECK(sleep_dll_locked(0x0052) && !sleep_dll_locked(0x0012) && !sleep_dll_locked(0x00d2) && !sleep_dll_locked(0x0152));
}

/* A reading on request: exact, only reads, under the lock, and nobody else sees it. */
static void test_now(void)
{
    struct power_status before, after;
    struct power_now now;

    set_gauge(0, 60, 3900, 0, 25), set_gauge(1, 60, 3900, 0, 25);
    EQUAL(power_update(), 0);
    power_status(&before);
    unsigned writes = gauge_writes;
    gauges_free_reads = 0;
    set_gauge(0, 5, 2900, 0, 60), set_gauge(1, 5, 3400, 0, 60);         /* empty and hot: would end a run */
    gauge[0][0x1c] = (uint16_t)-40, gauge[0][0x1d] = (uint16_t)-128;
    gauge[1][0x1c] = 0x7fff, gauge[1][0x1d] = 0x8000;
    level[0x54] = false;
    for (int i = 0; i < 20; i++) {
        EQUAL(power_now(&now), 0);
        EQUAL(power_end(), POWER_GO_ON);
    }
    CHECK(now.source && now.cell[0].present && now.cell[1].present);
    EQUAL(now.cell[0].mv, 2900);
    EQUAL(now.cell[0].ua, -3125);
    EQUAL(now.cell[0].average_ua, -10000);
    EQUAL(now.cell[1].ua, 2559921);                                     /* the ends of the register */
    EQUAL(now.cell[1].average_ua, -2560000);
    level[0x54] = true;

    gauge_there[0] = false;                                             /* one missing, then one that talks nonsense as well */
    EQUAL(power_now(&now), 0);
    CHECK(!now.source && !now.cell[0].present && !now.cell[0].mv && !now.cell[0].ua && now.cell[1].present);
    gauge[1][0x1a] = 0xffff;
    EQUAL(power_now(&now), -ENODEV);
    CHECK(!now.cell[1].present && !now.cell[1].ua && !now.cell[1].average_ua);
    gauge_there[0] = true;

    unsigned before_busy = reads;
    gauges_busy = true;
    EQUAL(power_now(&now), -EBUSY);
    EQUAL(reads, before_busy);
    CHECK(!now.cell[0].present && !now.cell[1].present);
    gauges_busy = false;

    power_status(&after);
    CHECK(!memcmp(&before, &after, sizeof before));
    EQUAL(gauge_writes, writes);
    EQUAL(gauges_free_reads, 0);
    CHECK(!gauges_held);
}

/* The gate of charge.c: a trial that still has its way back writes nothing, whoever asks. gauge_writes counts at the controller, and the
 * second half shows that it counts. */
static void test_gate(void)
{
    struct charge_status s;

    CHECK(BOOT_TRIAL && !stuck);
    set_gauge(0, 5, 3500, 0, 25), set_gauge(1, 5, 3500, 0, 25);
    gauge[0][0x0b] = gauge[1][0x0b] = 0xf007;                           /* left in manual charging: also stays */
    for (int i = 0; i < 3000; i++) {                                    /* charger in and out, 25 minutes */
        level[0x54] = i / 100 % 2;
        EQUAL(charge_pass(), -1);
        now_ms += 500;
    }
#if POWER_OFF
    EQUAL(charge_cut_off(), 0);
#endif
    EQUAL(gauge_writes, 0);
    charge_status(&s);
    CHECK(!s.source && !s.cell[0].feeds && !s.cell[1].feeds);

    stuck = true;                                                       /* nobody else will charge */
    level[0x54] = false;
    charge_pass();
    CHECK(gauge_writes > 20);
    unsigned before = gauge_writes;
    stuck = false;                                                      /* does not happen, but the gate is asked at every write */
    for (int i = 0; i < 100; i++, now_ms += 500)
        EQUAL(charge_pass(), -1);
    EQUAL(gauge_writes, before);
    gauge_writes = 0;
    level[0x54] = true;
    gauge[0][0x0b] = gauge[1][0x0b] = 0;
    EQUAL(lock_depth, 0);
}

/* --------------------------------------------------------------- clock */

static void test_clock(void)
{
    struct calendar c;
    int64_t t;

    for (t = 1704067200; t < 4102444800; t += 86400 * 3 + 12345) {
        calendar_from_unix(&c, t);
        CHECK(calendar_valid(&c));
        EQUAL(calendar_to_unix(&c), t);
        EQUAL(c.weekday, (t / 86400 + 3) % 7 + 1);
        if (failures > 5)
            return;
    }
    calendar_from_unix(&c, 1796756400);
    CHECK(c.year == 2026 && c.month == 12 && c.day == 8 && c.weekday == 2 && c.hour == 19 && c.minute == 0 && c.second == 0);

    pmu[0] = 0x18f0, pmu[1] = 0x0650;
    pmu[0x180] = 0x26, pmu[0x17f] = 2 << 13 | 0x1208, pmu[0x17e] = 0x19, pmu[0x17d] = 0x5958;
    pmu_fail_at = pmu_reads + 1;
    EQUAL(clock_unix(&t), -ENODATA);            /* busy while the type is asked, then in the middle of the calendar */
    pmu_fail_at = pmu_reads + 4;
    EQUAL(clock_unix(&t), -ENODATA);
    EQUAL(clock_unix(&t), 0);
    EQUAL(t, 1796756400 + 59 * 60 + 58);
    now_ms += 2500;
    unsigned asked = pmu_reads;
    EQUAL(clock_unix(&t), 0);
    EQUAL(t, 1796756400 + 3600);
    EQUAL(pmu_reads, asked);                    /* from now on our own counter */
    EQUAL(pmu_writes, 0);                       /* reading writes nothing */

    uint32_t days = 100;
    for (uint32_t i = 0; i < days * 24; i++) {  /* past the wrap of the millisecond counter */
        now_ms += 3600000;
        clock_unix(&t);
    }
    EQUAL(t, 1796756400 + 3600 + days * 86400);

    EQUAL(clock_set_unix(1800000000, false), 0);
    EQUAL(pmu_writes, 0);
    pmu[0x17a] = 0xffc0, pmu[0x179] = 0x8080, pmu[0x17c] = 0xab00;
    EQUAL(clock_set_unix(1800000000, true), 0);         /* 2027-01-15 08:00:00, a Friday */
    EQUAL(pmu[0x180], 0xab27);                  /* bits that are not ours stay */
    EQUAL(pmu[0x17f], 5 << 13 | 0x0115);
    EQUAL(pmu[0x17e], 0xffc8);
    EQUAL(pmu[0x17d], 0x8080);
    EQUAL(clock_set_unix(5, true), -EINVAL);
    pmu[0] = 0x1880;
    EQUAL(clock_set_unix(1800000000, true), -ENODEV);   /* unknown PMU: our own clock only */
    pmu[0] = 0x18f0;
    pmu_there = false;
    EQUAL(clock_set_unix(1800000100, true), -ENODEV);
    EQUAL(clock_unix(&t), 0);
    EQUAL(t, 1800000100);
    pmu_there = true;
    c = (struct calendar){ 2026, 2, 29, 1, 0, 0, 0 };
    CHECK(!calendar_valid(&c));
    c = (struct calendar){ 2028, 2, 29, 1, 0, 0, 0 };
    CHECK(calendar_valid(&c));
    c = (struct calendar){ 2000, 1, 1, 6, 0, 0, 0 };    /* a calendar that was never set */
    CHECK(!calendar_valid(&c));
}

/* -------------------------------------------------------------- screen */

static void test_idle(void)
{
    struct idle i;
    uint32_t t = 0xffffff00;                    /* over the wrap of the counter */

    idle_init(&i, t, 15000);
    CHECK(idle_screen(&i, t + 14999));
    CHECK(!idle_screen(&i, t + 15000));
    CHECK(idle_feed(&i, t += 20000, IDLE_USE));         /* woke: the caller drops this crown step */
    CHECK(!idle_feed(&i, t += 14000, IDLE_USE));        /* an ordinary one */
    CHECK(idle_screen(&i, t + 14999));
    CHECK(!idle_feed(&i, t += 14000, IDLE_RAISE));      /* a lit screen: no longer time for a raised head */
    CHECK(!idle_screen(&i, t += 1000));
    CHECK(idle_feed(&i, t, IDLE_RAISE));
    CHECK(idle_screen(&i, t));
    idle_feed(&i, t += 10, IDLE_FOLDED);
    CHECK(!idle_screen(&i, t));
    CHECK(!idle_feed(&i, t, IDLE_USE) && !idle_feed(&i, t, IDLE_RAISE) && !idle_feed(&i, t, IDLE_MESSAGE));
    CHECK(!idle_screen(&i, t));
    idle_feed(&i, t, IDLE_OPEN);
    CHECK(!idle_screen(&i, t));
    CHECK(idle_feed(&i, t, IDLE_MESSAGE));
    i.keep = true;
    CHECK(idle_screen(&i, t += 60000));
    idle_feed(&i, t, IDLE_POWER_BAD);
    CHECK(!idle_screen(&i, t));
    CHECK(!idle_feed(&i, t, IDLE_USE));
    idle_feed(&i, t, IDLE_POWER_GOOD);
    i.keep = false;
    i.raise = false;
    CHECK(!idle_feed(&i, t, IDLE_RAISE) && !idle_screen(&i, t));
    CHECK(idle_feed(&i, t, IDLE_USE));
}

/* ------------------------------------------------------- raise to wake */

static const float stock_mount[3] = { 101, -65, -65 };

/* Sensor values for a head that is `pitch` degrees up, leaning `side`, and turns with the given rates (head axes). */
static enum headup_result head(struct headup *h, uint32_t ms, float pitch, float side, float wx, float wy, float wz)
{
    const float d = 3.14159265f / 180, w[3] = { wx, wy, wz };
    const float g[3] = { -sinf(side * d), cosf(side * d) * sinf(pitch * d), cosf(side * d) * cosf(pitch * d) };
    float a[3], r[3];
    for (int i = 0; i < 3; i++) {
        a[i] = h->matrix[i] * g[0] + h->matrix[i + 3] * g[1] + h->matrix[i + 6] * g[2];
        r[i] = h->matrix[i] * w[0] + h->matrix[i + 3] * w[1] + h->matrix[i + 6] * w[2];
    }
    return headup_sample(h, ms, a, r);
}

static void test_direction(void)                        /* the angle, against the C library, with the sensor in head axes */
{
    const float level[3] = { 0, 0, 0 }, still[3] = { 0, 0, 0 };
    struct headup h;
    double worst = 0;

    headup_init(&h, level, 15);
    for (int y = -20000; y <= 20000; y += 97)
        for (int z = -20000; z <= 20000; z += 83) {
            const float a[3] = { 1000, (float)y, (float)z };
            headup_sample(&h, 0, a, still);
            double off = fabs(h.angle - atan2(y, z) * 180 / M_PI);
            worst = fmax(worst, fmin(off, 360 - off));
            worst = fmax(worst, fabs(h.tilt - atan2(-1000, hypot(y, z)) * 180 / M_PI));
        }
    CHECK(worst < 5e-5);
    for (int i = 0; i < 9; i++) {                       /* axes and nothing at all: no division by zero */
        const float a[3] = { 0, (float)(i % 3 - 1), (float)(i / 3 - 1) };
        headup_sample(&h, 0, a, still);
        CHECK(fabs(h.angle - atan2(a[1], a[2]) * 180 / M_PI) < 5e-5);
    }
    printf("  angle: worst error %.1e degrees\n", worst);
}

static void test_headup(void)
{
    struct headup h;
    headup_init(&h, stock_mount, 15);
    uint32_t t = 1000;

#define SAMPLE(pitch, side, wx, wy, wz) head(&h, t += 200, pitch, side, wx, wy, wz)
    EQUAL(SAMPLE(0, 0, 0, 0, 0), HEADUP_NOTHING);
    CHECK(fabsf(h.angle) < 0.01f && fabsf(h.tilt) < 0.01f);
    EQUAL(SAMPLE(8, 0, .6f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(14.9f, 0, .6f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(15.1f, 0, .5f, 0, 0), HEADUP_UP);      /* the first sample above the angle, rising */
    CHECK(fabsf(h.angle - 15.1f) < 0.01f);
    EQUAL(SAMPLE(20, 0, .5f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(14, 0, -.5f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(14, 0, 0, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(16, 0, 0, 0, 0), HEADUP_NOTHING);      /* not a nod: no turn, and head-up is still out */
    EQUAL(SAMPLE(3, 0, -.5f, 0, 0), HEADUP_DOWN);       /* the stock does not start the count again for a sample above */
    EQUAL(SAMPLE(10, 0, .6f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(17, 0, .6f, 0, 0), HEADUP_NOTHING);    /* less than 2 s after the last one */
    t += 2000;
    EQUAL(SAMPLE(19, 0, .6f, 0, 0), HEADUP_UP);

    headup_init(&h, stock_mount, 15);                   /* slowly: the angle is there, the turn is not */
    for (float p = 0; p < 40; p += .4f)
        EQUAL(SAMPLE(p, 0, .035f, 0, 0), HEADUP_NOTHING);
    headup_init(&h, stock_mount, 15);                   /* turning sideways while going up */
    for (float p = 0; p < 40; p += 6)
        EQUAL(SAMPLE(p, 0, .5f, 0, .6f), HEADUP_NOTHING);
    headup_init(&h, stock_mount, 15);                   /* lying on the side */
    for (float p = 0; p < 40; p += 6)
        EQUAL(SAMPLE(p, 25, .5f, 0, 0), HEADUP_NOTHING);
    headup_init(&h, stock_mount, 15);                   /* already up at the start, resting */
    for (int i = 0; i < 20; i++)
        EQUAL(SAMPLE(30, 0, 0, 0, 0), HEADUP_NOTHING);
    headup_init(&h, stock_mount, 15);                   /* up, but two samples are not enough to judge */
    EQUAL(SAMPLE(16, 0, .5f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(20, 0, .5f, 0, 0), HEADUP_NOTHING);
    EQUAL(SAMPLE(24, 0, .5f, 0, 0), HEADUP_UP);
    float zero[3] = { 0, 0, 0 };
    EQUAL(headup_sample(&h, t, zero, zero), HEADUP_NOTHING);        /* no division by nothing */
    CHECK(h.angle == h.angle);

    /* what another session read from worn glasses: +x up, tilted 26 degrees toward +y */
    headup_init(&h, stock_mount, 15);
    float worn[3] = { cosf(26 * 3.14159265f / 180), sinf(26 * 3.14159265f / 180), 0 };
    headup_sample(&h, t, worn, zero);
    printf("  worn glasses of the compass notes, with the default mount: angle %.1f, tilt %.1f\n", h.angle, h.tilt);
}

static void test_mount(void)
{
    float m[3];
    CHECK(motion_mount("103.5,-66.25,-60", 64, m) && m[0] == 103.5f && m[1] == -66.25f && m[2] == -60);
    CHECK(motion_mount("101.12345678,-65.000001,-65.9", 64, m) && fabsf(m[0] - 101.12346f) < 1e-4f && fabsf(m[2] + 65.9f) < 1e-4f);
    CHECK(motion_mount("116,-80,-50", 11, m) && m[2] == -50);
    CHECK(!motion_mount("116.1,-65,-65", 64, m) && m[0] == 101 && m[1] == -65 && m[2] == -65);
    CHECK(!motion_mount("101,-65", 64, m) && m[2] == -65);
    CHECK(!motion_mount("", 64, m) && !motion_mount(NULL, 0, m) && !motion_mount("\xff\xff\xff\xff", 4, m));
    CHECK(!motion_mount("nan,nan,nan", 64, m) && !motion_mount("0,0,0", 64, m));
    CHECK(!motion_mount("101,-65,-65", 9, m));                      /* cut off inside the last number: -6 */
}

static void put(uint8_t *at, int value) { at[0] = (uint8_t)value; at[1] = (uint8_t)(value >> 8); }

static void test_sensor(void)
{
    struct motion_status s;
    float a[3], w[3];

    EQUAL(motion_pass(), 10000);                /* nothing there: look again later, no hang */
    motion_status(&s);
    CHECK(s.chip == MOTION_NONE && !s.running && !s.factory && s.mount[0] == 101);
    EQUAL(motion_read(a, w), -ENODEV);

    icm_there = true;
    icm[0x72] = 0x44;                           /* something else at this address */
    EQUAL(motion_pass(), 10000);
    icm[0x72] = 0x81;
    EQUAL(motion_pass(), 100);
    motion_status(&s);
    CHECK(s.chip == MOTION_ICM45608 && s.running && s.id == 0x81);
    EQUAL(icm[0x1b], 0x4b);
    EQUAL(icm[0x1c], 0x2b);
    EQUAL(icm[0x10], 0x0a);
    put(icm, 16384), put(icm + 2, -8192), put(icm + 4, 0);
    put(icm + 6, 3280), put(icm + 8, 0), put(icm + 10, -32);
    EQUAL(motion_read(a, w), 0);
    CHECK(a[0] == 1 && a[1] == -.5f && a[2] == 0 && fabsf(w[0] - 1.745329f) < 1e-5f && w[1] == 0 && w[2] < 0);

    motion_raise(true, 15);
    for (int i = 0; i < 5; i++) {
        now_ms += (uint32_t)motion_pass();
        motion_status(&s);
    }
    CHECK(s.samples == 5 && s.threshold == 15);
    uint32_t before = now_ms;
    for (int i = 0; i < 50; i++)
        now_ms += (uint32_t)motion_pass();
    EQUAL(now_ms - before, 50 * 200);

    folded = true;                              /* folded: the sensor sleeps */
    motion_pass();
    EQUAL(icm[0x10], 0);
    folded = false;
    motion_pass();
    EQUAL(icm[0x10], 0x0a);
    folded = true;
    EQUAL(motion_pass(), 500);                  /* nobody tells this thread about the fold: it looks */
    folded = false;
    motion_pass();
    motion_raise(false, 15);
    EQUAL(motion_pass(), -1);                   /* not wanted: waits until it is */
    EQUAL(icm[0x10], 0);
    EQUAL(motion_pass(), -1);
    motion_raise(true, 1000);                   /* a senseless angle changes nothing */
    motion_pass();
    now_ms += (uint32_t)motion_pass();
    motion_status(&s);
    CHECK(s.running && s.threshold == 15);

    icm_there = false;                          /* drops off the bus */
    for (int i = 0; i < 11; i++)
        now_ms += (uint32_t)motion_pass();
    motion_status(&s);
    CHECK(!s.running && s.errors == 10);
    EQUAL(motion_pass(), 10000);

    st_there = true;
    st[0x0f] = 0x6b;
    EQUAL(motion_pass(), 100);
    motion_status(&s);
    CHECK(s.chip == MOTION_LSM6DS && s.running);
    EQUAL(st[0x10], 0x20);
    EQUAL(st[0x11], 0x28);
    EQUAL(st[0x12], 0x44);
    put(st + 0x28, 16393), put(st + 0x22, 1000);
    EQUAL(motion_read(a, w), 0);
    CHECK(fabsf(a[0] - 1) < .001f && fabsf(w[0] - .6108652f) < 1e-5f);

    /* the whole way: a raised head ends as one event */
    struct headup h;
    headup_init(&h, stock_mount, 15);
    posts = 0;
    for (int i = 0; i < 30; i++) {
        float pitch = i < 5 ? 0 : i < 10 ? (i - 4) * 6 : 30, rate = i >= 5 && i < 10 ? .5f : 0, d = 3.14159265f / 180;
        for (int k = 0; k < 3; k++) {
            put(st + 0x28 + 2 * k, (int)((h.matrix[k + 3] * sinf(pitch * d) + h.matrix[k + 6] * cosf(pitch * d)) / 0.061e-3f));
            put(st + 0x22 + 2 * k, (int)(h.matrix[k] * rate / d / 35e-3f));
        }
        now_ms += (uint32_t)motion_pass();
    }
    EQUAL(posts, 1);
    EQUAL(lock_depth, 0);
}

static int replay(void)
{
    struct headup h;
    float m[3], threshold, v[6];
    unsigned ms;

    if (scanf("%f %f %f %f", &m[0], &m[1], &m[2], &threshold) != 4)
        return 1;
    headup_init(&h, m, threshold);
    while (scanf("%u %f %f %f %f %f %f", &ms, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 7)
        printf("%d %.4f %.4f\n", (int)headup_sample(&h, ms, v, v + 3), h.angle, h.tilt);
    return 0;
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1)
        return replay();
    test_formulas();
    test_battery();
    test_end();
    test_now();
    test_sleep_time();
    test_gate();
    test_clock();
    test_idle();
    test_direction();
    test_headup();
    test_mount();
    test_sensor();
    printf(failures ? "FAIL: %d\n" : "PASS: host tests of power and motion\n", failures);
    return failures != 0;
}
