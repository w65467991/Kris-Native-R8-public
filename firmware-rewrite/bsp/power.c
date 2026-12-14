/* Battery, charger, clock, switching off and the rule for the screen. Study: docs/hw/power.md. Addresses are of StrixOS 1.0.4.12. */
#include "power.h"

#include <errno.h>
#include <stddef.h>

#include "boot.h"
#include "charge.h"
#include "input.h"

/* ================================================================ pure logic */

static int rounded(int value, int divisor)      /* halves away from zero, like lroundf */
{
    return value < 0 ? -((-value + divisor / 2) / divisor) : (value + divisor / 2) / divisor;
}

/* max17335_battery_get_vcell_mv: 0x1a, 78.125 uV */
int power_cell_mv(uint16_t raw) { return (raw * 5 + 32) >> 6; }

bool power_cell_plausible(int mv) { return mv > 2000 && mv < 5000; }

/* 0x1c, 1.5625 uV over the 20 mOhm given at max17335_register 0x10746398 */
int power_cell_ma(uint16_t raw) { return rounded((int16_t)raw * 5, 64); }

int32_t power_cell_ua(uint16_t raw) { return (int16_t)raw * 625 / 8; }

int power_cell_celsius(uint16_t raw) { return rounded((int16_t)raw, 256); }

/* max17335_batt_report_publish 0x1081e8c0: the mean of both cells, 95 % already counts as full */
int power_percent(const struct power_cell cell[2])
{
    unsigned raw;

    if (cell[0].present && cell[1].present)
        raw = (cell[0].level + cell[1].level) >> 1;
    else if (cell[0].present || cell[1].present)
        raw = cell[cell[0].present ? 0 : 1].level;
    else
        return -1;
    return raw >= 0x5f00 ? 100 : (int)(raw * 99 / 0x5f00 + 1);
}

enum power_state power_judge(const struct power_status *s, enum power_state before)
{
    int margin = before == POWER_TEMPERATURE ? 3 : 0;
    int spare = before == POWER_END || before == POWER_EMPTY ? 3 : 0;
    bool empty = false, end = false, hot = false, any = false;

    for (int i = 0; i < 2; i++) {
        if (!s->cell[i].present)
            continue;
        any = true;
        if (s->cell[i].celsius >= POWER_HOT - margin || s->cell[i].celsius <= POWER_COLD + margin)
            hot = true;
        if (s->cell[i].mv <= POWER_EMPTY_MV + (before == POWER_EMPTY ? 60 : 0))
            empty = true;
        if (s->cell[i].mv <= POWER_END_MV + spare * 20)
            end = true;
    }
    if (!any)
        return POWER_UNKNOWN;
    if (hot)
        return POWER_TEMPERATURE;
    if (s->source)
        return POWER_OK;
    if (empty)
        return POWER_EMPTY;
    if (end || s->percent <= POWER_END_PERCENT + spare)
        return POWER_END;
    return s->percent <= POWER_LOW_PERCENT + (before == POWER_LOW ? 2 : 0) ? POWER_LOW : POWER_OK;
}

static const uint8_t month_days[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

static unsigned days_in(unsigned year, unsigned month)
{
    return month == 2 && year % 4 == 0 ? 29 : month_days[month - 1];    /* right for 2000..2099, all the chip can hold */
}

bool calendar_valid(const struct calendar *c)
{
    return c->year >= 2024 && c->year <= 2099 && c->month >= 1 && c->month <= 12 && c->day >= 1 &&
           c->day <= days_in(c->year, c->month) && c->hour < 24 && c->minute < 60 && c->second < 60;
}

int64_t calendar_to_unix(const struct calendar *c)
{
    unsigned years = c->year - 2000u;
    unsigned days = years * 365 + (years + 3) / 4 + c->day - 1;
    for (unsigned m = 1; m < c->month; m++)
        days += days_in(c->year, m);
    return 946684800 + (int64_t)days * 86400 + c->hour * 3600 + c->minute * 60 + c->second;
}

void calendar_from_unix(struct calendar *c, int64_t seconds)
{
    uint32_t since = (uint32_t)(seconds - 946684800), days = since / 86400, rest = since % 86400;

    c->hour = (uint8_t)(rest / 3600);
    c->minute = (uint8_t)(rest / 60 % 60);
    c->second = (uint8_t)(rest % 60);
    c->weekday = (uint8_t)((days + 5) % 7 + 1);         /* 1 January 2000 was a Saturday */
    c->year = 2000;
    while (days >= (c->year % 4 == 0 ? 366u : 365u))
        days -= c->year++ % 4 == 0 ? 366 : 365;
    c->month = 1;
    while (days >= days_in(c->year, c->month))
        days -= days_in(c->year, c->month++);
    c->day = (uint8_t)(days + 1);
}

void idle_init(struct idle *idle, uint32_t now_ms, uint32_t timeout_ms)
{
    *idle = (struct idle){ .on = true, .raise = true, .timeout_ms = timeout_ms, .since_ms = now_ms };
}

bool idle_feed(struct idle *idle, uint32_t now_ms, enum idle_event event)
{
    bool was_on = idle_screen(idle, now_ms);

    switch (event) {
    case IDLE_FOLDED: idle->folded = true; break;
    case IDLE_OPEN: idle->folded = false; break;                /* does not wake, like the stock */
    case IDLE_POWER_BAD: idle->power_bad = true; break;
    case IDLE_POWER_GOOD: idle->power_bad = false; break;
    case IDLE_RAISE:
        if (!idle->raise || was_on)                             /* headupScreenOn 0x106dc530: a lit screen is left alone */
            return false;
        /* fall through */
    case IDLE_USE:
    case IDLE_MESSAGE:
        if (idle->folded || idle->power_bad)
            return false;
        idle->on = true;
        idle->since_ms = now_ms;
        return !was_on;
    }
    idle_screen(idle, now_ms);
    return false;
}

bool idle_screen(struct idle *idle, uint32_t now_ms)
{
    if (idle->folded || idle->power_bad)
        idle->on = false;
    else if (idle->on && idle->keep)
        idle->since_ms = now_ms;
    else if (idle->on && now_ms - idle->since_ms >= idle->timeout_ms)
        idle->on = false;
    return idle->on;
}

/* =================================================================== gauges */

enum {
    GAUGE_BUS = 0,
    REG_STATUS = 0x00, REG_LEVEL = 0x06, REG_CONFIG = 0x0b, REG_VOLTAGE = 0x1a, REG_TEMPERATURE = 0x1b,
    REG_CURRENT = 0x1c, REG_AVERAGE = 0x1d, REG_COMMAND = 0x61, REG_PROTECTION = 0xd9,
    PIN_SOURCE = 0x54,          /* low = voltage at the contacts */
    PIN_CONTACTS = 0x23,        /* low = contacts charge, high = they talk to the case */
    PERIOD_MS = 10000,
};
static const uint8_t gauge_address[2] = { 0x36, 0x76 };     /* left, right: max17335_register 0x10746398 */
static struct power_status status;

/* charge.c opens the write lock of a gauge with two writes in a row; nobody else may talk to the chip between them. So the thread holds
 * this while it charges and reads, and so does power_now(). `timeout_ms` < 0 = for ever. */
#ifdef BSP_TEST
bool gauges_lock(int timeout_ms);
void gauges_unlock(void);
#else
#include <nuttx/mutex.h>
static mutex_t gauges = NXMUTEX_INITIALIZER;
static bool gauges_lock(int timeout_ms) { return !(timeout_ms < 0 ? nxmutex_lock(&gauges) : nxmutex_timedlock(&gauges, (unsigned)timeout_ms)); }
static void gauges_unlock(void) { nxmutex_unlock(&gauges); }
#endif

static int gauge_read(unsigned which, unsigned reg, uint16_t *value)
{
    uint8_t data[2];
    int error = io_i2c_read(GAUGE_BUS, gauge_address[which], reg, data, sizeof data, 0);
    *value = (uint16_t)(data[0] | data[1] << 8);
    return error;
}

static bool cell_read(unsigned which, struct power_cell *cell)
{
    uint16_t level, voltage, current, temperature, config, command;

    *cell = (struct power_cell){ 0 };
    if (gauge_read(which, REG_LEVEL, &level) || gauge_read(which, REG_VOLTAGE, &voltage) ||
        gauge_read(which, REG_CURRENT, &current) || gauge_read(which, REG_TEMPERATURE, &temperature) ||
        gauge_read(which, REG_STATUS, &cell->status) || gauge_read(which, REG_PROTECTION, &cell->protection) ||
        gauge_read(which, REG_CONFIG, &config) || gauge_read(which, REG_COMMAND, &command))
        return false;
    cell->level = level;
    cell->mv = (uint16_t)power_cell_mv(voltage);
    cell->ma = (int16_t)power_cell_ma(current);
    cell->celsius = (int8_t)power_cell_celsius(temperature);
    cell->manual = config >> 15 & 1;
    cell->charge_off = command >> 8 & 1;
    cell->discharge_off = command >> 9 & 1;
    cell->present = power_cell_plausible(cell->mv);
    return cell->present;
}

int power_update(void)
{
    struct power_status now = { 0 };
    int count = 0, ma = 0, mv = 0, celsius = 0;

    for (unsigned i = 0; i < 2; i++) {
        if (!cell_read(i, &now.cell[i]) && !cell_read(i, &now.cell[i])) {       /* once again, then it counts as missing */
            now.errors++;
            continue;
        }
        count++;
        mv += now.cell[i].mv;
        ma += now.cell[i].ma;
        celsius += now.cell[i].celsius;
    }
    now.source = !io_read(PIN_SOURCE);
    now.percent = power_percent(now.cell);
    if (count) {
        now.mv = mv / count;
        now.ma = ma;
        now.celsius = celsius / count;
    }
    now.state = power_judge(&now, status.state);

    uint32_t lock = io_irq_save();
    now.readings = status.readings + 1;
    now.errors += status.errors;
    status = now;
    io_irq_restore(lock);
    return count ? 0 : -ENODEV;
}

void power_status(struct power_status *out)
{
    uint32_t lock = io_irq_save();
    *out = status;
    io_irq_restore(lock);
}

/* 0x1d is in the stock's own dump of the chip: max17335_debug_dump_registers 0x108204b0, table 0x182d89f0. */
int power_now(struct power_now *out)
{
    int count = 0;

    *out = (struct power_now){ .source = !io_read(PIN_SOURCE) };
    if (!gauges_lock(200))
        return -EBUSY;
    for (unsigned i = 0; i < 2; i++) {
        uint16_t voltage, current, average;
        if (gauge_read(i, REG_VOLTAGE, &voltage) || gauge_read(i, REG_CURRENT, &current) || gauge_read(i, REG_AVERAGE, &average) ||
            !power_cell_plausible(power_cell_mv(voltage)))
            continue;
        out->cell[i].present = true;
        out->cell[i].mv = (uint16_t)power_cell_mv(voltage);
        out->cell[i].ua = power_cell_ua(current);
        out->cell[i].average_ua = power_cell_ua(average);
        count++;
    }
    gauges_unlock();
    return count ? 0 : -ENODEV;
}

void power_start_hardware(void)
{
    io_pad(PIN_CONTACTS, 0, IO_NONE);
    io_output(PIN_CONTACTS, false);                             /* switch_to_charge_mode 0x1082b670, at cb_service_init */
    io_pad(PIN_SOURCE, 0, IO_NONE);
    io_input(PIN_SOURCE);                                       /* cb_vbus_detect_venus_init 0x1082da98 */
}

/* ==================================================================== clock */

enum { RTC_CONTROL = 0x178, RTC_LOAD = 0x179, RTC_NOW = 0x17d };     /* minute+second, hour, date, year in each group */
static int64_t clock_base;              /* seconds at io_ms() == clock_ms; 0 = unknown */
static uint32_t clock_ms;
static unsigned clock_tries = 3;        /* to ask the calendar: its bus may be busy at one moment */

/* The calendar sits in the PMU and runs on through a reset. Types 6 and 7 hold it at these registers. The others take shorter
 * words (hal_analogif_open 0x10196130): there nothing here reads or writes, and we keep only our own clock. */
static bool pmu_here(void)
{
    uint16_t id, second;
    if (io_pmu_read(0, &id) || io_pmu_read(1, &second))
        return false;
    return id >> 4 == 0x18f && (second == 0x0650 || second == 0x1050);
}

static int calendar_read(struct calendar *c)            /* pmu_rtc_calendar_get 0x10dff0 */
{
    uint16_t again, v[4];

    for (int tries = 0; tries < 3; tries++) {
        for (int i = 3; i >= 0; i--)
            if (io_pmu_read(RTC_NOW + (unsigned)i, &v[i]))
                return -EIO;
        if (io_pmu_read(RTC_NOW, &again))
            return -EIO;
        if (again != v[0])                              /* a second passed between the registers */
            continue;
        c->second = (uint8_t)((v[0] >> 4 & 7) * 10 + (v[0] & 15));
        c->minute = (uint8_t)((v[0] >> 12 & 7) * 10 + (v[0] >> 8 & 15));
        c->hour = (uint8_t)((v[1] >> 4 & 3) * 10 + (v[1] & 15));
        c->day = (uint8_t)((v[2] >> 4 & 3) * 10 + (v[2] & 15));
        c->month = (uint8_t)((v[2] >> 12 & 1) * 10 + (v[2] >> 8 & 15));
        c->weekday = (uint8_t)(v[2] >> 13);
        c->year = (uint16_t)(2000 + (v[3] >> 4 & 15) * 10 + (v[3] & 15));
        return calendar_valid(c) ? 0 : -ENODATA;
    }
    return -EIO;
}

static int pmu_change(unsigned reg, uint16_t mask, unsigned value)
{
    uint16_t now;
    int error = io_pmu_read(reg, &now);
    return error ? error : io_pmu_write(reg, (uint16_t)((now & ~mask) | value));
}

static int calendar_write(const struct calendar *c)     /* pmu_rtc_calendar_set 0x10dcec */
{
#define BCD(x) ((unsigned)(x) / 10 << 4 | (unsigned)(x) % 10)
    int error = pmu_change(RTC_LOAD + 3, 0xff, BCD(c->year - 2000));
    if (!error)
        error = pmu_change(RTC_LOAD + 2, 0xff3f, (unsigned)c->weekday << 13 | BCD(c->month) << 8 | BCD(c->day));
    if (!error)
        error = pmu_change(RTC_LOAD + 1, 0x3f, BCD(c->hour));
    if (!error)
        error = pmu_change(RTC_LOAD, 0x7f7f, BCD(c->minute) << 8 | BCD(c->second));
    if (!error)
        error = pmu_change(RTC_CONTROL, 0, 1);     /* take it over; clears itself */
    io_delay_us(100);
    return error;
#undef BCD
}

int clock_unix(int64_t *seconds)
{
    if (clock_tries) {
        struct calendar c;
        int error = pmu_here() ? calendar_read(&c) : -ENODEV;
        uint32_t lock = io_irq_save();
        if (clock_tries && !error) {
            clock_base = calendar_to_unix(&c);
            clock_ms = io_ms();
            clock_tries = 0;
        } else if (clock_tries) {
            clock_tries--;
        }
        io_irq_restore(lock);
    }
    uint32_t lock = io_irq_save();
    uint32_t passed = (io_ms() - clock_ms) / 1000;
    if (clock_base && passed > 86400) {                 /* long before the millisecond counter wraps */
        clock_base += passed;
        clock_ms += passed * 1000;
        passed = 0;
    }
    int64_t now = clock_base ? clock_base + passed : 0;
    io_irq_restore(lock);
    *seconds = now;
    return now ? 0 : -ENODATA;
}

int clock_set_unix(int64_t seconds, bool store)
{
    struct calendar c;

    if (seconds < 1704067200 || seconds >= 4102444800)          /* 2024 .. 2099 */
        return -EINVAL;
    uint32_t lock = io_irq_save();
    clock_base = seconds;
    clock_ms = io_ms();
    clock_tries = 0;
    io_irq_restore(lock);
    if (!store)
        return 0;
    if (!pmu_here())
        return -ENODEV;
    calendar_from_unix(&c, seconds);
    return calendar_write(&c);
}

/* ========================================================== the PMU's interrupt */

enum { PMU_LINE = 23, PMU_EVENTS = 0x5e, PMU_KEY = 0x0c00, PMU_CALENDAR = 0x0018, PMU_OTHER = 0x53, PMU_OTHER_CLEAR = 0x52, IDLE_LIMIT = 32 };

/* pmu_general_irq_handler 0x0010c9bc. We switch on the key only. The stage before us may have left others on, so those that
 * can be cleared are, and a line that calls again and again for nothing is switched off: the key is the button of pin 1 too,
 * which has its own interrupt. */
static void pmu_interrupt(void)
{
    static unsigned idle;
    uint16_t events, other;

    if (!io_pmu_read(PMU_EVENTS, &events) && (events & (PMU_KEY | PMU_CALENDAR))) {
        idle = 0;
        if (events & PMU_CALENDAR)
            io_pmu_write(PMU_EVENTS, events & PMU_CALENDAR);
        if (events & PMU_KEY)
            input_power_key_irq();
    } else if (!io_pmu_read(PMU_OTHER, &other) && (other & 0x7fff)) {
        idle = 0;
        io_pmu_write(PMU_OTHER_CLEAR, other);
    } else if (++idle == IDLE_LIMIT) {
        IO_REG(0xe000e180) = 1u << PMU_LINE;
        io_log("power: the PMU calls for nothing, line %d off\n", PMU_LINE);
    }
}

void power_start_key(void)                              /* pmu_set_irq_unified_handler 0x0010ff4c */
{
    if (!pmu_here())
        return;                                         /* input.c goes on asking every 40 ms, or cannot ask at all */
    IO_REG(0xe000e280) = 1u << PMU_LINE;                /* forget an old one */
    io_nvic_attach(PMU_LINE, pmu_interrupt);
    input_power_key_interrupts();
}

/* ============================================================== switching off */

#if POWER_OFF

/* The end of pmu_sys_ctrl 0x00112188, from 0x001123fe on. What the stock does before it brings the regulators of the PMU to the
 * values they have after a reset and resets the PMU's registers, for a restart as well as for switching off. That is left
 * out: docs/hw/power.md section 9. Returns only when the glasses are still on. */
int power_pmu_off(void)
{
    uint16_t last;

    if (!pmu_here())
        return -ENODEV;
    int error = pmu_change(0x10c, 0x0180, 0);           /* pmu_wdt_stop 0x00113b20: the PMU must not start us again */
    if (!error)
        error = pmu_change(0x05, 0, 0x0100);            /* 0x00112450 */
    if (!error)
        error = pmu_change(0x44, 0x0080, 0);            /* 0x0011246c */
    if (!error)                                         /* 1.0.7.22 and 1.0.7.15 (pmu_sys_ctrl 0x112c90 at 0x112fa2..0x112fb2): the crown
                                                           sensor's supply off, bus 0's lines low. Its error does not stop us */
        (void)input_power_off();
    if (!error)
        error = io_pmu_read(0x4f, &last);
    for (int i = 0; i < 100 && !error; i++) {           /* 0x001124e8: the same value 100 times, 81 ticks apart */
        error = io_pmu_write(0x4f, last | 1);
        io_delay_us(4944);
    }
    return error ? error : -EIO;
}

#endif

/* ===================================================================== the end */

/* Three bad readings, 30 s. A trial ends in the old firmware, which is copied back from a file. That needs a battery that
 * lasts, so it happens early; the old firmware switches the glasses off by itself when it must.
 *
 * A stuck trial has no old firmware to go to: a reset would start it again, and again after 30 s, until the cells are flat. It
 * goes on as an image that stays does: off if it can, otherwise with the screen off and Bluetooth on (struct idle).
 *
 * If switching off failed, the reset behind it leads back here. Then the next try comes after ten minutes, not after 30 s. */
enum power_end power_end(void)
{
    static unsigned bad;
    const struct boot_record *last = boot_last();
    bool returns = BOOT_TRIAL && !boot_stuck();
    bool off = status.state == POWER_EMPTY || status.state == POWER_TEMPERATURE;
    unsigned limit = !returns && last && last->reason == BOOT_RESTART ? 60 : 3;

    bad = off || (returns && status.state == POWER_END) ? bad + 1 : 0;
    if (bad < limit)
        return POWER_GO_ON;
    if (returns)
        return POWER_RETURN;
    return !POWER_OFF ? POWER_NO_WAY_OUT : status.state == POWER_EMPTY ? POWER_CUT_OFF : POWER_SWITCH_OFF;
}

/* =================================================================== thread */

#ifndef BSP_TEST

#include <nuttx/config.h>
#include <nuttx/clock.h>
#include <nuttx/kthread.h>
#include <nuttx/semaphore.h>

#include "display.h"
#if BSP_BTH
#include "bth.h"
#endif

static sem_t changed = SEM_INITIALIZER(0);

static void source_changed(void *arg)                   /* a level: quiet until the thread arms it for the other one */
{
    (void)arg;
    io_irq_mask(PIN_SOURCE, true);
    nxsem_post(&changed);
}

#if POWER_OFF
void power_off(bool empty)
{
#if BSP_BTH
    bth_end_trial();
#endif
    io_log("power: switching off%s, %d %%, %d mV, %d C\n", empty ? " for good" : "", status.percent, status.mv, status.celsius);
    display_emergency_off();
    if (empty) {                                        /* max17335_reboot_notifier_handler 0x10744c14: before the PMU */
        gauges_lock(500);                               /* for good: a chip that is cut off wakes up when somebody reads it */
        io_log("power: %d cells cut off\n", charge_cut_off());
    }
    uint32_t lock = io_irq_save();
    int error = power_pmu_off();
    io_irq_restore(lock);
    io_log("power: STILL ON (%d)\n", error);
    boot_reset(BOOT_RESTART);                           /* pmu_sys_ctrl 0x00112504 does the same */
}
#endif

static void judge(void)
{
    static enum power_end before;
    enum power_end end = power_end();

    if (end != before)
        io_log("power: end %d\n", end);
    before = end;
    if (end == POWER_RETURN)
#if BSP_BTH
    {
        bth_end_trial();
        boot_reset(BOOT_RESTART);
    }
#else
        boot_reset(BOOT_RESTART);
#endif
#if POWER_OFF
    if (end == POWER_SWITCH_OFF || end == POWER_CUT_OFF)
        power_off(end == POWER_CUT_OFF);
#endif
}

static int power_thread(int argc, char **argv)
{
    enum power_state before = POWER_UNKNOWN;
    uint32_t read_ms = io_ms();

    (void)argc;
    (void)argv;
    for (;;) {
        int wait = PERIOD_MS;
#if CHARGE_ON
        gauges_lock(-1);
        wait = charge_pass();
        gauges_unlock();
#endif
        uint32_t passed = io_ms() - read_ms;
        int left = passed < PERIOD_MS ? (int)(PERIOD_MS - passed) : 0;
        if (wait < 0 || wait > left)
            wait = left;
        bool source = !io_read(PIN_SOURCE);
        io_irq_attach(PIN_SOURCE, source ? IO_HIGH : IO_LOW, source_changed, NULL);
        if (wait && source == status.source)
            nxsem_tickwait_uninterruptible(&changed, MSEC2TICK(wait) + 1);
        io_irq_mask(PIN_SOURCE, true);
        bool due = io_ms() - read_ms >= PERIOD_MS;
        if (!io_read(PIN_SOURCE) != status.source)
            io_sleep_ms(20);                            /* the contacts bounce */
        else if (!due)
            continue;
        gauges_lock(-1);
        power_update();
        gauges_unlock();
        if (status.state != before) {
            before = status.state;
            io_log("power: state %d, %d %%, %d mV, %d mA, %d C, %s\n", before, status.percent, status.mv, status.ma,
                   status.celsius, status.source ? "charger" : "no charger");
        }
        if (due) {
            read_ms = io_ms();
            judge();
        }
    }
    return 0;
}

int power_init(void)
{
    static bool started;
    if (started)
        return status.percent < 0 ? -ENODEV : 0;
    started = true;
    power_start_hardware();
    int error = power_update();
#if CHARGE_ON
    bool charging = charge_allowed();
#else
    bool charging = false;
#endif
    io_log("power: left %s %u mV, right %s %u mV, %d %%, %d C, %s%s; charging %s, switching off %s\n",
           status.cell[0].present ? "ok" : "MISSING", status.cell[0].mv, status.cell[1].present ? "ok" : "MISSING", status.cell[1].mv,
           status.percent, status.celsius, status.source ? "charger" : "no charger",
           status.cell[0].manual || status.cell[1].manual ? ", left in manual charging" : "", charging ? "on" : "OFF",
           BOOT_TRIAL && !boot_stuck() ? "ends the trial" : POWER_OFF ? "on" : "MISSING");
    power_start_key();
    int pid = kthread_create("bsp_power", 60, 3072, power_thread, NULL);
    return error ? error : pid < 0 ? pid : 0;
}

#endif
