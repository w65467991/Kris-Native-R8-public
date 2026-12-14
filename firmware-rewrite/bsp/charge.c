/* Charging. Study: docs/hw/power.md section 4. Addresses are of StrixOS 1.0.4.12, register names of the maker's datasheet. */
#include "charge.h"

#include <errno.h>

#include "i2c.h"
#include "input.h"
#include "power.h"

#if CHARGE_ON || POWER_OFF

enum {
    BUS = 0,
    REG_STATUS = 0x00, REG_CONFIG = 0x0b, REG_CELL = 0x1a, REG_TEMPERATURE = 0x1b, REG_CURRENT = 0x28, REG_VOLTAGE = 0x2a, REG_LOCK = 0x61,
    SOURCE_THERE = 0xffdf,          /* clears AllowChgB and leaves every other bit: the datasheet's own value for this */
    MANUAL = 0x8000, SHIP = 0x0080, CONFIG_ZERO = 0x0910,       /* bits that are always 0 in Config */
    PROTECTION = 0x00f9,            /* the write protection bits of CommStat: 0 = open, all set = closed */
    OFF_BITS = 0x0300,              /* CommStat's two off switches: never written as 1 */
    TRIES = 3,
};
static const uint8_t address[2] = { 0x36, 0x76 };               /* max17335_register 0x10746398 */

static int get(unsigned cell, unsigned reg, uint16_t *value)
{
    uint8_t data[2] = { 0, 0 };
    int error = io_i2c_read(BUS, address[cell], reg, data, sizeof data, 0);
    *value = (uint16_t)(data[0] | data[1] << 8);
    return error;
}

bool charge_allowed(void)
{
    return boot_may(!BOOT_TRIAL);       /* an image that stays holds this file only with a switch: CHARGE_WRITES or POWER_OFF */
}

static uint8_t locked_out;          /* a bit per gauge whose protection never read back right: nothing more is written to it */
static uint32_t protection_retries;

/* The only function that writes to a gauge. Not inlined: tests/boot/test_image.py looks for it. max17335_write_reg 0x107466d4 */
__attribute__((noinline)) static int gauge_write(unsigned cell, unsigned reg, uint16_t value)
{
    if (!charge_allowed())
        return -EPERM;
    if (locked_out >> cell & 1)
        return -EIO;
    const uint8_t data[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
    return io_i2c_send(BUS, address[cell], reg, data, sizeof data);
}

/* Opens or closes the write protection as 1.0.7.22's max17335_set_wp 0x10675670 does: CommStat read, its protection bits set to 0 or
 * 0xf9 and the rest kept, written twice (max17335_write_reg_twice 0x10678124 sends it twice in one transfer, ours in two), read back
 * and compared under 0xf9; at most three tries. 1.0.4.12 (max17335_unlock_wp 0x10744210, _lock_wp 0x10744280) read nothing back.
 * One difference to both: the two off bits are always written as 0, the value after the stock's max17335_check_and_clear_chgoff
 * 0x10745c64 and max17335_set_disoff(0) 0x107444a0. A gauge that never reads back right is written to no more (gauge_write). The
 * caller holds the gauges' lock (power.c), as 1.0.7.22 holds its per-gauge mutex. */
static int protect(unsigned cell, bool closed)
{
    const uint16_t wanted = closed ? PROTECTION : 0;
    int error = 0;
    bool wrong = false;

    if (locked_out >> cell & 1)
        return -EIO;

    for (unsigned attempt = 1; attempt <= TRIES; attempt++) {
        uint16_t now, back;
        error = get(cell, REG_LOCK, &now);
        if (!error) {
            uint16_t value = (uint16_t)((now & ~(PROTECTION | OFF_BITS)) | wanted);
            error = gauge_write(cell, REG_LOCK, value);
            if (!error)
                error = gauge_write(cell, REG_LOCK, value);
        }
        if (!error)
            error = get(cell, REG_LOCK, &back);
        if (!error && (back & PROTECTION) == wanted) {
            protection_retries += attempt - 1;      /* the stock's "WP recovered" */
            return 0;
        }
        if (!error) {
            error = -EIO;
            wrong = true;
        }
        if (error == -EPERM)
            return error;
    }
    if (wrong) {                                    /* the stock's "WP failed"; it goes on writing, we do not */
        locked_out |= (uint8_t)(1u << cell);
        io_log("charge: gauge %u keeps its protection wrong after %u tries: nothing more is written to it\n", cell, TRIES);
    }
    return error;
}

#ifdef BSP_TEST
int protect_for_test(unsigned cell, bool closed) { return protect(cell, closed); }     /* tests/power/wp_compare.py */
#endif

/* Config holds the bit that disconnects the cell. What is written back is therefore read twice. */
static int config(unsigned cell, uint16_t *value)
{
    uint16_t again;
    int error = get(cell, REG_CONFIG, value);
    if (!error)
        error = get(cell, REG_CONFIG, &again);
    return error ? error : *value != again || (*value & CONFIG_ZERO) ? -EIO : 0;
}

#endif

#if POWER_OFF

/* Nothing is sent to a chip after this command, not even the lock: traffic on the bus wakes it (datasheet, table 10), and the
 * stock marks it as gone for the same reason. */
int charge_cut_off(void)
{
    int done = 0;

    for (unsigned i = 0; i < 2; i++) {
        uint16_t now;
        for (int tries = 0; tries < 2; tries++)
            if (!config(i, &now) && !protect(i, false) && !gauge_write(i, REG_CONFIG, (uint16_t)(now | SHIP))) {
                io_sleep_ms(10);
                done++;
                break;
            }
    }
    return done;
}

#endif

#if CHARGE_ON

enum {
    PIN_SOURCE = 0x54,              /* low = voltage at the contacts */
    GONE_MS = 1200,                 /* cb_vbus_detect_venus_*: in at once, out after this time */
    FEED_MS = 500,                  /* max17335_charge_feed_worker 0x1081f40c. The chip waits 1.4 s */
    WARM_FROM = 45, WARM_TO = 60,
};

/* max17335_charge_configure_manual_limits 0x1081f030, with the values its two callers give it. 78.125 uV; 78.125 uA. */
static const struct { uint16_t voltage, current; } limits[] = {
    [CHARGE_NORMAL] = { 0xe280, 0x039a },
    [CHARGE_WARM] = { 0xd700, 0x0600 },
};

static struct charge_status status;
static bool known, leaving;
static uint32_t gone_ms, feed_ms;

static int change(unsigned cell, unsigned reg, uint16_t value)         /* the lock is closed again in any case */
{
    int error = protect(cell, false);
    if (!error)
        error = gauge_write(cell, reg, value);
    if (!error && reg == REG_CONFIG)
        io_sleep_ms(10);                                        /* max17335_set_manual_charge 0x10744410 */
    int last = protect(cell, true);
    return error ? error : last;
}

static int set_manual(unsigned cell, bool on)                   /* max17335_charge_set_manual_mode_if_needed 0x1081eea4 */
{
    uint16_t now, wanted;
    int error = config(cell, &now);
    if (error)
        return error;
    wanted = (uint16_t)(on ? now | MANUAL : now & ~MANUAL);
    return now == wanted ? 0 : change(cell, REG_CONFIG, wanted);
}

static int set_limits(unsigned cell, enum charge_step step)     /* voltage first; a value that stands there is not written */
{
    uint16_t voltage, current;
    int error = get(cell, REG_VOLTAGE, &voltage);
    if (!error && voltage != limits[step].voltage)
        error = change(cell, REG_VOLTAGE, limits[step].voltage);
    if (!error)
        error = get(cell, REG_CURRENT, &current);
    if (!error && current != limits[step].current)
        error = change(cell, REG_CURRENT, limits[step].current);
    return error;
}

/* The chip answers, the answer can be true, and it stands in manual mode with the limits for its temperature. (The stock looks at the
 * temperature every 1, 6, 10 or 20 s.) */
static bool look(unsigned cell)
{
    struct charge_cell *c = &status.cell[cell];
    uint16_t voltage, warmth;
    int error = locked_out >> cell & 1 ? -EIO : get(cell, REG_CELL, &voltage);      /* a locked-out gauge gives no good answer */

    if (!error)
        error = get(cell, REG_TEMPERATURE, &warmth);
    if (!error && !power_cell_plausible(power_cell_mv(voltage)))
        error = -EIO;
    if (!error) {
        c->celsius = (int8_t)power_cell_celsius(warmth);
        enum charge_step step = c->celsius >= WARM_FROM && c->celsius <= WARM_TO ? CHARGE_WARM : CHARGE_NORMAL;
        error = set_manual(cell, true);
        if (!error)
            error = set_limits(cell, step);
        c->step = step;
    }
    if (error) {
        c->step = CHARGE_NONE;
        c->errors++;
    }
    return !error;
}

/* A cell that is too warm or too cold is not fed: its chip ends charging 1.4 s later by itself. The stock has no such rule,
 * because it switches the glasses off at these two temperatures. */
static void feed(unsigned cell)                                 /* max17335_battery_feed_watchdog 0x1074438c */
{
    struct charge_cell *c = &status.cell[cell];

    if (c->celsius >= POWER_HOT || c->celsius <= POWER_COLD)
        return;
    if (change(cell, REG_STATUS, SOURCE_THERE))
        c->errors++;
    else
        c->feeds++;
}

int charge_pass(void)
{
    uint32_t now = io_ms();
    bool voltage = !io_read(PIN_SOURCE);

    if (!charge_allowed())
        return -1;
    if (voltage && (!known || !status.source)) {                /* charger_set_charge_source_present(1) 0x1081fbbc, then type 1 */
        known = status.source = true;
        feed_ms = now - FEED_MS;
    }
    if (voltage)
        leaving = false;
    else if (status.source && !leaving) {
        leaving = true;
        gone_ms = now;
    }
    if (!known || (status.source && leaving && now - gone_ms >= GONE_MS)) {     /* ..._present(0): manual charging off */
        status.source = leaving = false;
        known = true;
        for (unsigned i = 0; i < 2; i++) {
            status.cell[i].step = CHARGE_NONE;
            if (set_manual(i, false)) {
                status.cell[i].errors++;
                known = false;                                  /* once again at the next turn */
            }
        }
        return known ? -1 : 10000;
    }
    if (!status.source)
        return -1;

    /* No permission without a good answer in the same turn. A stuck trial image stops both cells when one gauge gives none; an image that
     * stays goes on with the other cell, as the stock does. */
    if (now - feed_ms >= FEED_MS) {
        feed_ms = now;
        bool left = look(0), right = look(1);
        if (left && (right || !BOOT_TRIAL))
            feed(0);
        if (right && (left || !BOOT_TRIAL))
            feed(1);
    }
    uint32_t passed = io_ms() - feed_ms;
    return passed < FEED_MS ? (int)(FEED_MS - passed) : 1;
}

void charge_status(struct charge_status *out)
{
    uint32_t lock = io_irq_save();
    *out = status;
    out->locked_out = locked_out;
    out->protection_retries = protection_retries;
    io_irq_restore(lock);
}

#endif
