/* Battery, charger, clock, switching off and the rule when the screen is on, for the RayNeo iO.
 *
 * Study with the stock function behind every step, and what must never be written: docs/hw/power.md.
 *
 * The two MAX17335 measure and protect the two cells by themselves. This file only reads them. What writes to them is in
 * charge.c, behind two switches of the build that are off by default; tests/power checks that nothing is written without.
 */
#ifndef BSP_POWER_H
#define BSP_POWER_H

#include <stdbool.h>
#include <stdint.h>

/* ----------------------------------------------------------------- battery */

struct power_cell {
    bool present;           /* answered at the last reading, with a believable voltage */
    bool manual;            /* the program before us left it in manual charging; see docs/hw/power.md section 4 */
    bool charge_off, discharge_off;     /* switched off by a command of the program before us */
    uint16_t level;         /* RepSOC, 1/256 % */
    uint16_t mv;
    int16_t ma;             /* > 0 = charging */
    int8_t celsius;
    uint16_t status, protection;        /* registers 0x00 and 0xd9, raw */
};

enum power_state {
    POWER_UNKNOWN,          /* no gauge answered. Not a reason to switch anything off */
    POWER_OK,
    POWER_LOW,              /* POWER_LOW_PERCENT or less, no charger: show it */
    POWER_END,              /* so low that the way back to the old firmware needs the rest: a trial ends after 30 s of it */
    POWER_EMPTY,            /* a cell at POWER_EMPTY_MV, no charger: an image that stays switches off after 30 s of it */
    POWER_TEMPERATURE,      /* the stock's own limits for switching off, 55 and -15 degrees: a trial ends, others switch off */
};

/* The stock switches off when one cell is at 2850 mV, on an interrupt of its gauge. We look every 10 s, so we do it earlier. */
enum { POWER_LOW_PERCENT = 20, POWER_END_PERCENT = 10, POWER_END_MV = 3300, POWER_EMPTY_MV = 3000, POWER_HOT = 55, POWER_COLD = -15 };

struct power_status {
    struct power_cell cell[2];          /* left, right */
    int percent;            /* as the stock shows it, 1..100; -1 = unknown */
    int mv, ma, celsius;    /* mean, sum, mean of the cells that answered */
    bool source;            /* voltage at the charging contacts */
    enum power_state state;
    uint32_t readings, errors;
};

/* Reads once and starts the thread that reads every 10 s and when a charger comes or goes, charges if the image may
 * (charge.h), and ends the run when it must. Takes interrupt line 23, the PMU's, and with it the power key. Returns 0, or
 * -ENODEV when no gauge answered: the thread runs then too and finds it later. */
int power_init(void);
void power_status(struct power_status *out);

/* For measuring: the two gauges at this moment, read in the caller's thread: six short transfers, longer while the power thread talks to
 * the chips, at most about 0.25 s. Not from an interrupt. It counts for nothing else: power_status() and the 30 s that end a run do not
 * see it. Returns 0, -ENODEV when no gauge answered, -EBUSY when the power thread kept them for 0.2 s. */
struct power_now {
    struct {
        bool present;           /* false: no answer, or no believable voltage; then the rest is 0 */
        uint16_t mv;
        int32_t ua;             /* register 0x1c, > 0 = charging, 78 uA a step. The chip renews it every 0.35 s */
        int32_t average_ua;     /* register 0x1d, the same through the chip's filter, 5.6 s unless its settings say otherwise */
    } cell[2];                  /* left, right. The glasses draw the sum */
    bool source;                /* voltage at the charging contacts */
};
int power_now(struct power_now *out);

/* ------------------------------------------------------------ switching off */

/* Exists with POWER_OFF=1 (charge.h). Panel off, then the PMU switches the processor's supplies off; the button or a charger
 * starts the glasses again. `empty`: the cells are cut off as well, then only a charger does. If the PMU does not do it, the
 * chip is reset half a second later. The caller has told the phone before. Never returns; with a trial image the next start
 * is the old firmware, as after any other end of a trial. */
void power_off(bool empty) __attribute__((noreturn));

/* ------------------------------------------------------------------- clock */

/* Seconds since 1970, UTC. From the calendar of the PMU at the first call, or at the next two if it did not answer; afterwards from
 * our own counter. Returns a negative errno while nobody knows the time (no calendar, or one that was never set). */
int clock_unix(int64_t *seconds);
/* The phone's time. `store` writes the calendar too, with the accesses of the stock (pmu_rtc_calendar_set). */
int clock_set_unix(int64_t seconds, bool store);

/* ------------------------------------------------ pure logic (host tests) */

int power_cell_mv(uint16_t raw);                                        /* 78.125 uV */
bool power_cell_plausible(int mv);                                      /* false: no chip there, or it talks nonsense */
int power_cell_ma(uint16_t raw);                                        /* 78.125 uA with the 20 mOhm of this board */
int32_t power_cell_ua(uint16_t raw);
int power_cell_celsius(uint16_t raw);
int power_percent(const struct power_cell cell[2]);                     /* -1 = none present */
/* `before` keeps a state until the value is clearly on the other side. */
enum power_state power_judge(const struct power_status *status, enum power_state before);

struct calendar { uint16_t year; uint8_t month, day, weekday, hour, minute, second; };  /* weekday 1 = Monday .. 7 */
bool calendar_valid(const struct calendar *c);
int64_t calendar_to_unix(const struct calendar *c);
void calendar_from_unix(struct calendar *c, int64_t seconds);

/* The rule for the screen. No hardware: feed it the events, do what idle_screen() says.
 *   on:  crown or button, raise to wake (if wanted), a message that wants to be seen
 *   off: `timeout_ms` after the last of these, folded temples at once, battery or temperature at once
 * Nothing switches the screen on while the temples are folded. There is no wear sensor: see docs/hw/motion.md. */
enum idle_event { IDLE_USE, IDLE_RAISE, IDLE_MESSAGE, IDLE_FOLDED, IDLE_OPEN, IDLE_POWER_BAD, IDLE_POWER_GOOD };
struct idle {
    bool on, folded, power_bad;
    bool raise;             /* the wearer wants raise to wake */
    bool keep;              /* something runs that must stay visible */
    uint32_t timeout_ms, since_ms;
};
void idle_init(struct idle *idle, uint32_t now_ms, uint32_t timeout_ms);
/* True when this event switched the screen on: the crown step or press that did so must do nothing else. */
bool idle_feed(struct idle *idle, uint32_t now_ms, enum idle_event event);
bool idle_screen(struct idle *idle, uint32_t now_ms);

/* What the readings lead to, asked after each of them by the thread. */
enum power_end {
    POWER_GO_ON,
    POWER_RETURN,           /* reset: the old firmware comes back */
    POWER_SWITCH_OFF,       /* too warm or too cold */
    POWER_CUT_OFF,          /* empty */
    POWER_NO_WAY_OUT,       /* one of these two, but the image cannot switch off */
};
enum power_end power_end(void);

/* The parts of power_init(), for the tests. */
void power_start_hardware(void);
int power_update(void);
void power_start_key(void);
int power_pmu_off(void);

#endif
