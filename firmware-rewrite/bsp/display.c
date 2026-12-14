/* See display.h for the interface and docs/hw/display.md for the study behind every step. */
#include "display.h"
#include "sysfreq.h"

#include <errno.h>
#include <math.h>
#include <string.h>

#include "input.h"
#include "sleep.h"

/* ========================================================================= pure logic */

unsigned display_index_level(unsigned index)
{
    static const uint8_t level[18] = { 2, 2, 3, 4, 5, 9, 13, 19, 27, 36, 46, 61, 77, 96, 127, 157, 192, 255 };
    return level[index > 17 ? 17 : index];
}

unsigned display_ramp(unsigned level, unsigned target)
{
    static const uint8_t steps[33] = { 1,  2,  3,  4,  5,  7,   9,   11,  13,  16,  19,  23,  27,  31,  36,  41, 46,
                                       54, 61, 69, 77, 86, 96, 107, 127, 142, 157, 167, 179, 192, 213, 234, 255 };
    if (level < target) {
        unsigned i = 0;
        while (i < 32 && steps[i] <= level)
            i++;
        return steps[i] < target ? steps[i] : target;
    }
    if (level > target) {
        unsigned i = 32;
        while (i > 0 && steps[i] >= level)
            i--;
        return steps[i] > target ? steps[i] : target;
    }
    return target;
}

/* Reads "-12.34567" rounded to `digits` decimals and scaled by 10^digits. Moves *s behind the number. */
static bool number(const char **s, unsigned digits, int32_t *out)
{
    const char *p = *s;
    int64_t value = 0;

    while (*p == ' ')
        p++;
    bool minus = *p == '-';
    if (*p == '-' || *p == '+')
        p++;
    if (*p < '0' || *p > '9')
        return false;
    for (; *p >= '0' && *p <= '9'; p++)
        if ((value = value * 10 + (*p - '0')) > INT32_MAX)
            return false;
    unsigned left = digits;
    if (*p == '.' && digits)
        for (p++; *p >= '0' && *p <= '9'; p++) {
            if (left) {
                value = value * 10 + (*p - '0');
                left--;
            } else {
                value += *p >= '5';
                while (p[1] >= '0' && p[1] <= '9')
                    p++;
            }
        }
    for (; left; left--)
        value *= 10;
    if (value > INT32_MAX)
        return false;
    *out = (int32_t)(minus ? -value : value);
    *s = p;
    return true;
}

static bool comma(const char **s)
{
    return **s == ',' && (*s)++;
}

/* A shift of -16..16 pixels: the panel does multiples of 4 up to 8, the start address the rest. */
static void split_shift(struct display_geometry *g, int eye, int total)
{
    int panel = total / 4 * 4;
    panel = panel > 8 ? 8 : panel < -8 ? -8 : panel;
    g->column[eye] = (uint8_t)(8 + panel);
    g->shift[eye] = (int8_t)(total - panel);
}

/* "Y,L,R,distance,L,R,distance,L,R,distance,version": near, middle, far. The stock starts with the middle one. */
static bool convergence_shifts(const char *s, int32_t out[2])
{
    int32_t value[9], version;

    if (*s++ != 'Y' || !comma(&s))
        return false;
    for (int i = 0; i < 9; i++) {
        bool distance = i % 3 == 2;
        if (!number(&s, distance ? 3 : 0, &value[i]) || !comma(&s))
            return false;
        if (!distance && (value[i] < -16 || value[i] > 16))
            return false;
    }
    if (!number(&s, 0, &version) || version <= 0 || (*s && *s != ','))
        return false;
    out[0] = value[3];
    out[1] = value[4];
    return true;
}

/* Older "L,R": both 100 + shift, or both a shift that the panel does alone; the right one counts the other way. */
static bool distance_shifts(struct display_geometry *g, int32_t left, int32_t right)
{
    if (left > 32 && right > 32) {
        if (left < 84 || left > 116 || right < 84 || right > 116)
            return false;
        split_shift(g, 0, left - 100);
        split_shift(g, 1, right - 100);
        return true;
    }
    if (left < -8 || left > 8 || left % 4 || right < -8 || right > 8 || right % 4)
        return false;
    g->column[0] = (uint8_t)(8 + left);
    g->column[1] = (uint8_t)(8 - right);
    return true;
}

void display_geometry(struct display_geometry *g, const char *convergence, const char *distance, const char *rows)
{
    const struct display_geometry normal = { { 8, 8 }, { 8, 8 }, { 0, 0 } };
    int32_t a, b, pair[2];
    const char *s;

    *g = normal;
    if (convergence_shifts(convergence, pair)) {
        split_shift(g, 0, pair[0]);
        split_shift(g, 1, pair[1]);
    } else {
        s = distance;
        if (number(&s, 0, &a) && comma(&s) && number(&s, 0, &b))
            distance_shifts(g, a, b);
    }
    s = rows;
    if (number(&s, 0, &a) && comma(&s) && number(&s, 0, &b) && a >= 0 && a <= 16 && a % 2 == 0 && b >= 0 && b <= 16 &&
        b % 2 == 0) {
        g->row[0] = (uint8_t)a;
        g->row[1] = (uint8_t)b;
    }
}

/* Luminance over current of one eye, in three pieces: a x^b up to 52, then two straight lines. */
struct curve {
    int32_t a, b, k1, c1, k2, c2;    /* times 10000 */
};

static int piece(int current)
{
    return current <= 52 ? 0 : current < 128 ? 1 : 2;
}

/* x^y for x >= 0 and y > 0, error below 2e-14 for results up to 1000. Not libm's: NuttX's logarithm gets there in steps
 * of 1 and needs tens to hundreds of rounds, and there are hundreds of calls at the first start. */
static double power_of(double x, double y)
{
    const double ln2_high = 0x1.62e42feep-1, ln2_low = 0x1.a39ef35793c76p-33;
    uint64_t bits;

    if (!(x > 0) || !isfinite(x))
        return x;
    memcpy(&bits, &x, sizeof bits);
    int exponent = (int)(bits >> 52) - 1023;
    bits = (bits & 0x000fffffffffffff) | 0x3ff0000000000000;
    memcpy(&x, &bits, sizeof x);                          /* 1 <= x < 2 */
    if (x > 1.41421356) {
        x /= 2;
        exponent++;
    }
    double s = (x - 1) / (x + 1), z = s * s, sum = 0;
    for (int i = 23; i > 0; i -= 2)
        sum = sum * z + 1.0 / i;
    double power = y * (exponent * ln2_high + (2 * s * sum + exponent * ln2_low));

    if (power > 700)
        return __builtin_inf();
    if (power < -700)
        return 0;
    exponent = (int)(power * 1.4426950408889634 + (power < 0 ? -0.5 : 0.5));
    power = power - exponent * ln2_high - exponent * ln2_low;
    sum = 1;
    for (int i = 14; i > 0; i--)
        sum = 1 + sum * power / i;
    bits = (uint64_t)(1023 + exponent) << 52;
    memcpy(&x, &bits, sizeof x);
    return sum * x;
}

static double luminance(const struct curve *c, int where, double x)
{
    if (where == 0)
        return c->a / 10000.0 * power_of(x, c->b / 10000.0);
    return where == 1 ? x * (c->k1 / 10000.0) + c->c1 / 10000.0 : x * (c->k2 / 10000.0) + c->c2 / 10000.0;
}

/* Scales the first piece down where it would jump over the second. */
static double low_factor(const struct curve *c)
{
    double factor = luminance(c, 1, 52) / luminance(c, 0, 52);
    return factor > 0 && factor < 1 ? factor : 1;
}

/* Current of the other eye that looks like `level` on the reference eye. */
static uint8_t match_eye(const struct curve *ref, const struct curve *other, int level)
{
    int where = piece(level), current = level;
    double y = luminance(ref, where, level) * (where == 0 ? low_factor(ref) : 1);

    for (int i = 0; i < 4; i++) {
        double x;
        if (y < 0)
            return (uint8_t)level;
        if (where == 0)
            x = power_of(y / low_factor(other) / (other->a / 10000.0), 1 / (other->b / 10000.0));
        else if (where == 1)
            x = (y - other->c1 / 10000.0) / (other->k1 / 10000.0);
        else
            x = (y - other->c2 / 10000.0) / (other->k2 / 10000.0);
        if (!isfinite(x))
            return (uint8_t)level;
        int rounded = x <= 0 ? 0 : x >= 1000 ? 1000 : (int)(x + 0.5);
        current = rounded >= 255 ? 255 : rounded;
        int now = piece(rounded);
        if (now == where || i == 3 - 1)
            break;
        where = now;
    }
    return (uint8_t)current;
}

bool display_luminance(const char *s, uint8_t table[2][256])
{
    struct curve c[2];
    int32_t maximum;

    for (int i = 0; i < 256; i++)
        table[0][i] = table[1][i] = (uint8_t)i;
    /* "Y," + 6 numbers of the left eye + 6 of the right + L or R (the reference) + the highest luminance */
    if (*s++ != 'Y' || !comma(&s))
        return false;
    for (int i = 0; i < 12; i++) {
        int32_t *field[6] = { &c[i / 6].a, &c[i / 6].b, &c[i / 6].k1, &c[i / 6].c1, &c[i / 6].k2, &c[i / 6].c2 };
        if (!number(&s, 4, field[i % 6]) || !comma(&s))
            return false;
    }
    char reference = *s ? *s++ & 0x5f : 0;
    if ((reference != 'L' && reference != 'R') || !comma(&s) || !number(&s, 4, &maximum) || maximum <= 0 ||
        (*s && *s != ','))
        return false;
    for (int i = 0; i < 2; i++)
        if (c[i].a <= 0 || c[i].b <= 0 || c[i].k1 <= 0 || c[i].k2 <= 0)
            return false;
    int ref = reference == 'R';
    for (int i = 1; i < 256; i++)
        table[!ref][i] = match_eye(&c[ref], &c[!ref], i);
    return true;
}

/* ===================================================================== board */

enum {
    CMU = 0x40000000, PSC = 0x40085000, IOMUX = 0x40086000, LCDC = 0x401c0000, SPI = 0x40009000,
    LCDC_LINE = 27,

    PIN_1V8 = 0x2d, PIN_1V2 = 0x2c, PIN_PIXEL = 0x2b,   /* supplies, high = on */
    PIN_RESET_L = 0x4c, PIN_RESET_R = 0x4d,             /* high = running */
    PIN_CS_L = 0x30, PIN_CS_R = 0x37, PIN_CS_R_V0 = 0x58,   /* low = selected */
    PIN_QSPI = 0x31, PIN_QSPI_R_V0 = 0x59,                 /* clock, data 0..3 */

    LEFT = 1, RIGHT = 2, BOTH = 3,

    PANEL_ID = 0x87,
    ROWS = DISPLAY_PANEL_ROWS, MARGIN = 16, PITCH = MARGIN + DISPLAY_ROW_BYTES + MARGIN,    /* 302 */
    FACTORY = 0x30ff2000, FACTORY_MAGIC = 0x0135011b,
    TRIES = 3, FRAME_MS = 200,
};

/* Panel registers (command 0x18 writes, 0x19 reads). */
enum {
    R_FORMAT = 0x0b,       /* bits 0..2 = 4: 16 greys; bit 3 = 0: normal display */
    R_MIRROR_R = 0x17,     /* 2 on the right eye */
    R_ROW = 0x18,          /* row offset / 2 */
    R_ID = 0x34,
    R_COLUMN = 0x35,       /* column offset * 4 */
    R_MIRROR_L = 0x36,     /* 1 on the left eye */
    R_LIMIT = 0x3d,        /* 0x31 = the stock's "restrict pixel current" */
    R_CURRENT = 0x3e,      /* pixel current */
};

/* Two scan buffers with 16 spare bytes left and right of each row: a shift between the eyes moves the start
 * address. The LCDC reads system RAM through its own window, 0x01000000 above the processor's address. */
static uint8_t scan[2][ROWS * PITCH] __attribute__((aligned(32)));

static struct {
    enum display_state state;
    bool lcdc_ready, clocks_on, domain_on, soft_spi, loaded, factory, calibrated, wanted, pixel_fallback;
    volatile bool busy;
    volatile uint8_t scanning;        /* eyes of the frame on its way */
    uint8_t next, id, row, level, failures, limit[2], pixel_bus;
    uint8_t pixel_home;                 /* the bus the MAX77713 answered on once in this run; kept over screen-off */
    int error, version;
    struct display_geometry geometry;
    uint8_t current[2][256];
    volatile uint32_t frames, errors;
    uint32_t timeouts, repairs;
} d = { .row = DISPLAY_ROW, .level = 127, .version = -1 };

static void change(uint32_t address, uint32_t clear, uint32_t set)
{
    IO_REG(address) = (IO_REG(address) & ~clear) | set;
}

static void change_shared(uint32_t address, uint32_t clear, uint32_t set)    /* clock registers with other users */
{
    uint32_t state = io_irq_save();
    change(address, clear, set);
    io_irq_restore(state);
}

static void select_eyes(unsigned eyes, bool selected)
{
    if (eyes & LEFT)
        io_write(PIN_CS_L, !selected);
    if (eyes & RIGHT)
        io_write(d.version == 0 ? PIN_CS_R_V0 : PIN_CS_R, !selected);
}

static void reset_pins(bool running)
{
    io_write(PIN_RESET_L, running);
    io_write(PIN_RESET_R, running);
}

/* ==================================================================== supplies */

enum {
    PIXEL = 0x70,                      /* MAX77713 */
    PIXEL_ENABLE = 0x0c, PIXEL_VOLTAGE = 0x10, PIXEL_LIMITS = 0x11, PIXEL_CLOCK = 0x12,
    PIXEL_1850_MV = 0x25,               /* 50 mV per step; the only value the stock ever writes */
};

static int pixel_access(unsigned bus, unsigned reg, uint8_t *value, bool write, unsigned tries)
{
    int error;
    for (unsigned i = 0; i < tries; i++) {
        if (i)
            io_sleep_ms(5);
        if (!write)
            *value = 0;
        struct io_i2c_fault fault;
        error = io_i2c_byte(bus, PIXEL, reg, value, write, &fault);
        if (!error)
            break;
        io_log("max77713: %c %02x err %d val %02x st %02lx raw %04lx abrt %08lx\n",
               write ? 'W' : 'R', reg, error, *value, (unsigned long)fault.status, (unsigned long)fault.raw, (unsigned long)fault.abort);
    }
    return error;
}

static int pixel_readback(unsigned bus, unsigned reg, uint8_t wanted, uint8_t *actual)
{
    uint8_t value = wanted;
    int error = pixel_access(bus, reg, &value, true, 3);
    if (!error)
        error = pixel_access(bus, reg, actual, false, 3);
    if (!error && *actual != wanted)
        io_log("max77713: R %02x err 0 val %02x want %02x\n", reg, *actual, wanted);
    return error;
}

/* Called only after register 0x0c answered on this bus in the current enable cycle. */
static int pixel_setup(unsigned bus, uint8_t enable)
{
    uint8_t limits = 0, clock = 0, voltage;
    int error;
    /* The stock sets 0x11 and 0x12 only for version > 0, whose chip is on bus 2 (max77713_driver_init_once). A chip that
       answers on bus 1 is on a board the stock reads as -1: leave them as they are there, too. */
    const bool full = d.version > 0 && bus == 2;
    if (full) {
        error = pixel_access(bus, PIXEL_LIMITS, &limits, false, 3);
        if (!error)
            error = pixel_access(bus, PIXEL_CLOCK, &clock, false, 3);
        if (error)
            return error;
        error = pixel_readback(bus, PIXEL_LIMITS, (limits & 0xe0) | 0x11, &limits);
        if (error || (limits & 0x1f) != 0x11)                /* stock checks both fields: 2 A limit, 0.4 A skip */
            return error ? error : -EIO;
        error = pixel_readback(bus, PIXEL_CLOCK, clock | 0x10, &clock);
        if (error || !(clock & 0x10))                        /* 1.5 MHz */
            return error ? error : -EIO;
    }
    error = pixel_access(bus, PIXEL_VOLTAGE, &voltage, false, 3);
    if (!error)
        error = pixel_readback(bus, PIXEL_VOLTAGE, PIXEL_1850_MV, &voltage);
    if (error || voltage > PIXEL_1850_MV)                    /* a higher setting could overdrive the panel */
        return error ? error : -EIO;
    error = pixel_readback(bus, PIXEL_ENABLE, enable | 1, &enable);
    if (error)
        return error;
    if (full)
        io_log("max77713: 0c=%02x 10=%02x 11=%02x 12=%02x\n", enable, voltage, limits, clock);
    else
        io_log("max77713: 0c=%02x 10=%02x\n", enable, voltage);
    return 0;
}

static int pixel_supply_on(void)
{
    const unsigned preferred = d.pixel_home ? d.pixel_home : d.version == -1 ? 1 : 2;
    int error = -EIO;
    for (int i = 0; i < 2 && error; i++) {
        io_pad(PIN_PIXEL, 0, IO_NONE);
        io_output(PIN_PIXEL, false);
        io_write(PIN_PIXEL, true);
        io_sleep_ms(10);
        unsigned bus = preferred;
        uint8_t enable;
        error = pixel_access(bus, PIXEL_ENABLE, &enable, false, 3);
        if (error && i == 1 && !d.pixel_bus && !d.pixel_fallback) {
            d.pixel_fallback = true;
            bus = 3 - preferred;
            error = pixel_access(bus, PIXEL_ENABLE, &enable, false, 1);
        }
        if (!error) {
            d.pixel_bus = d.pixel_home = (uint8_t)bus;
            error = pixel_setup(bus, enable);
        }
        if (error) {
            io_write(PIN_PIXEL, false);
            if (i == 0)
                io_sleep_ms(10);
        }
    }
    return error;
}

static void supplies_off(void (*wait)(uint32_t ms))
{
    io_write(PIN_PIXEL, false);
    wait(1);
    io_write(PIN_1V8, false);
    wait(1);
    io_write(PIN_1V2, false);
    wait(1);
    reset_pins(false);
    select_eyes(BOTH, true);            /* low: no current into an unpowered panel */
}

static void supplies_on(void)           /* panel logic only, not the pixels */
{
    reset_pins(true);
    io_sleep_ms(1);
    io_write(PIN_1V8, true);
    io_sleep_ms(1);
    io_write(PIN_1V2, true);
    io_sleep_ms(1);
    reset_pins(false);
    io_sleep_ms(5);
    reset_pins(true);
    io_sleep_ms(5);
}

static void pins_off(void)              /* first start: everything defined and off */
{
    unsigned right = d.version == 0 ? PIN_CS_R_V0 : PIN_CS_R;
    io_output(PIN_PIXEL, false);
    io_pad(PIN_PIXEL, 0, IO_NONE);
    if (d.version == 0) {
        io_pad(PIN_CS_R_V0, 0, IO_UP);
        for (unsigned pin = PIN_QSPI_R_V0; pin < PIN_QSPI_R_V0 + 5; pin++)
            io_pad(pin, 0, IO_DOWN);
        for (unsigned pin = PIN_CS_R_V0; pin < PIN_QSPI_R_V0 + 5; pin++)
            io_input(pin);
        for (unsigned pin = PIN_CS_R_V0; pin < PIN_QSPI_R_V0 + 5; pin++)
            io_pad_drive(pin, 15);
    }
    io_pad(PIN_CS_L, 0, IO_UP);
    for (unsigned i = 0; i < 5; i++)
        io_pad(PIN_QSPI + i, 0, IO_DOWN);
    for (unsigned i = 0; i < 6; i++)
        io_input(PIN_CS_L + i);
    for (unsigned i = 0; i < 6; i++)
        io_pad_drive(PIN_CS_L + i, 15);
    io_sleep_ms(100);
    static const uint8_t low[] = { PIN_1V8, PIN_1V2, PIN_RESET_L, PIN_RESET_R };
    for (unsigned i = 0; i < sizeof low; i++) {
        io_pad(low[i], 0, IO_NONE);
        io_output(low[i], false);
    }
    io_pad(PIN_CS_L, 0, IO_UP);
    io_pad(right, 0, IO_UP);
    io_output(PIN_CS_L, true);
    io_output(right, true);
    io_sleep_ms(1);
}

/* ====================================================================== clocks */

static int pll_on(unsigned user)
{
    return sysfreq_pll_take(user);       /* LCDC retains its SYSPLL users across clock gating. */
}

static int pixel_clock(void)            /* SYSPLL divided by 17 */
{
    int error = pll_on(SYSFREQ_PLL_PIXEL);
    if (error) return error;
    change_shared(CMU + 0x10c, 0, 0x0f000000);
    IO_REG(CMU + 0x100) = 0x900;
    IO_REG(CMU + 0x104) = 0x1600;
    return 0;
}

static void bus_clock_frame(void)       /* 48 MHz */
{
    IO_REG(CMU + 0x100) = 0x8000;
    IO_REG(CMU + 0x104) = 0x36000;
}

static int bus_clock_command(void)      /* "16 MHz" */
{
    int error = pll_on(SYSFREQ_PLL_QSPI);
    if (error) return error;
    change_shared(CMU + 0x10c, 0, 0x000c0000);
    IO_REG(CMU + 0x100) = 0x12000;
    IO_REG(CMU + 0x104) = 0x2c000;
    return 0;
}

static void domain_on(void)             /* power domain of the display block: off after reset */
{
    const uint32_t gate = PSC + 0xbc, key = 0xcafe0000;
    uint32_t was = IO_REG(gate);

    if (was & 0x008) {
        IO_REG(gate) = key | 0x3f7;
        io_sleep_ms(1);
    }
    if (was & 0x100) {
        IO_REG(gate) = key | 0x2f7;
        io_sleep_ms(1);
    }
    if (was & 0x001)
        IO_REG(gate) = key | 0x2f6;
    IO_REG(CMU + 0x000) = 0x1000;
    IO_REG(CMU + 0x178) = 0x4;
    IO_REG(CMU + 0x010) = 0x10000000;
    io_delay_us(5);
    IO_REG(CMU + 0x17c) = 0x4;
    IO_REG(CMU + 0x014) = 0x10000000;
    if (was & 0x004)
        IO_REG(gate) = key | 0x2f2;
    if (was & 0x002)
        IO_REG(gate) = key | 0x2f0;
    IO_REG(CMU + 0x004) = 0x1000;
    d.domain_on = true;
}

static void pulse(uint32_t assert, uint32_t release, uint32_t bits)
{
    IO_REG(CMU + assert) = bits;
    io_delay_us(61);
    IO_REG(CMU + release) = bits;
}

static int clocks_on(void)
{
    bool first = !d.domain_on;

    if (d.clocks_on)
        return 0;
    int error = pixel_clock();
    if (error) return error;
    if (first)
        domain_on();
    IO_REG(CMU + 0x000) = 0x4000;
    IO_REG(CMU + 0x038) = 0x4000;
    IO_REG(CMU + 0x178) = 0x80;
    IO_REG(CMU + 0x18c) = 0x80;
    IO_REG(CMU + 0x000) = 0x8000;
    IO_REG(CMU + 0x178) = 0x40;
    IO_REG(CMU + 0x160) = 0x40;
    IO_REG(CMU + 0x160) = 0x80;
    if (first) {
        pulse(0x034, 0x038, 0x2000);
        pulse(0x034, 0x038, 0x8000);
        pulse(0x188, 0x18c, 0x40);
        IO_REG(CMU + 0x170) = 0x40;
        IO_REG(CMU + 0x170) = 0x80;
        io_delay_us(61);
        IO_REG(CMU + 0x174) = 0x40;
        IO_REG(CMU + 0x174) = 0x80;
    }
    bus_clock_frame();
    IO_REG(CMU + 0x160) = 0x100;
    IO_REG(CMU + 0x160) = 0x400;
    if (first) {
        IO_REG(CMU + 0x174) = 0x100;
        IO_REG(CMU + 0x174) = 0x400;
    }
    io_delay_us(100);
    d.clocks_on = true;
    return 0;
}

static void clocks_off(void)            /* also from the frame interrupt */
{
    if (!d.clocks_on)
        return;
    d.clocks_on = false;
    IO_REG(CMU + 0x164) = 0x100;
    IO_REG(CMU + 0x164) = 0x400;
    IO_REG(CMU + 0x104) = 0x3e000;
    IO_REG(CMU + 0x034) = 0x4000;
    IO_REG(CMU + 0x004) = 0x4000;
    IO_REG(CMU + 0x188) = 0x80;
    IO_REG(CMU + 0x17c) = 0x80;
    IO_REG(CMU + 0x004) = 0x8000;
    IO_REG(CMU + 0x17c) = 0x40;
    IO_REG(CMU + 0x164) = 0x40;
    IO_REG(CMU + 0x164) = 0x80;
    IO_REG(CMU + 0x104) = 0x1f00;
}

/* ======================================================================== LCDC */

enum {
    L_STATUS = LCDC + 0x1c4, L_ENABLE = LCDC + 0x1c0,
    FRAME_A = 0x00100000, FRAME_B = 0xcc004c00, FRAME_CLEAR = 0xcc704c00, ERRORS = 0x2201a200, COMMAND_DONE = 0x00040000,
};

struct step {
    uint16_t offset;
    uint32_t clear, set;      /* clear = ~0: written without reading */
};
#define PUT(offset, value) { offset, 0xffffffff, value }
#define SET(offset, bits) { offset, 0, bits }
#define CLR(offset, bits) { offset, bits, 0 }

static void run(const struct step *s, size_t count)
{
    for (; count--; s++) {
        if (s->clear == 0xffffffff)
            IO_REG(LCDC + s->offset) = s->set;
        else
            change(LCDC + s->offset, s->clear, s->set);
    }
}
#define RUN(table) run(table, sizeof table / sizeof table[0])

static void lcdc_irq(void)
{
    uint32_t status = IO_REG(L_STATUS);

    if (status & ERRORS) {
        IO_REG(L_STATUS) = IO_REG(L_STATUS) & ~(uint32_t)ERRORS;
        d.errors++;
    }
    if ((status & FRAME_A) && (status & FRAME_B)) {
        IO_REG(L_STATUS) = IO_REG(L_STATUS) & ~(uint32_t)FRAME_CLEAR;
        if (!d.busy)
            return;
        select_eyes(d.scanning, false);
        if (d.scanning & RIGHT) {       /* the left eye alone is the first half of a frame */
            clocks_off();
            d.frames++;
        }
        d.busy = false;
        io_sem_post(IO_SEM_FRAME);
    }
}

static void lcdc_setup(void)
{
    const uint32_t size = ROWS << 16 | 90;                /* 90 = 270 bytes as 24-bit words */
    static const struct step start[] = {
        PUT(0x2a8, 0x4702), PUT(0x1a8, 1), PUT(0x1f8, 0x43), PUT(0x180, 0x02001789), SET(0x2a8, 0x10000000),
        PUT(0x22c, 0x16002c00), PUT(0x194, 0x81), SET(0x188, 0x2000),
    };
    const struct step setup[] = {
        SET(0x210, 0x20000000), SET(0x188, 1), PUT(0x118, size), PUT(0x058, size), PUT(0x124, 0), PUT(0x064, 0),
        CLR(0x188, 0xf10), SET(0x188, 0x300), PUT(0x2c4, 1), SET(0x2c4, 0xc0), SET(0x194, 0x80000000),
        CLR(0x214, 0xffff), SET(0x214, 5), CLR(0x214, 0x03ff0000), CLR(0x188, 0xc000), SET(0x188, 0x4000),
        CLR(0x210, 0x00ffc000), { 0x1dc, 0xff00, 0x5500 }, { 0x63c, 0x0c, 0x04 }, CLR(0x054, 0x10000000),
        { 0x200, 0x1f00, 0x400 }, { 0x20c, 0x00200000, 0x00100000 }, SET(0x1ec, 0x202), CLR(0x1ec, 0x7171),
        CLR(0x1f8, 2), SET(0x260, 0x08000000), SET(0x264, 0x8000), SET(0x264, 0xffff0000), SET(0x210, 2),
        SET(0x210, 1), { 0x2c0, 0x11c00000, 0x01c00000 }, SET(0x2c8, 0x0c000000), SET(0x720, 0x1f),
    };
    RUN(start);
    pulse(0x170, 0x174, 0x40);
    pulse(0x188, 0x18c, 0x40);
    pulse(0x170, 0x174, 0x80);
    RUN(setup);
    io_sleep_ms(100);
}

static void lcdc_layer(void)            /* 4-bit layer with 302 bytes per row, then the interrupt */
{
    const uint32_t size = ROWS << 16 | 90;
    const struct step layer[] = {
        { 0x190, 0x0e, 0x02 }, { 0x0e0, 0xffff, PITCH }, PUT(0x0ec, size), SET(0x26c, 0x02000000),
        { 0x724, 0x003f0000, 0x00200000 }, { 0x190, 0xf12, 0x200 }, PUT(0x0e8, 0x80000000), CLR(0x1bc, 0x2000),
        PUT(0x0f0, size), SET(0x194, 0x10000), SET(0x190, 1), PUT(0x1c0, 0),
    };
    RUN(layer);
    io_nvic_attach(LCDC_LINE, lcdc_irq);
    IO_REG(L_ENABLE) = ERRORS | FRAME_A;
}

/* One command over the serial link; clocks on, eyes selected by the caller. */
static int command(uint8_t code, const uint8_t *data, unsigned count)
{
    uint32_t words[2] = { 0, 0 };
    int error;

    for (unsigned i = 0; i < count; i++)
        words[i / 4] |= (uint32_t)data[i] << (24 - 8 * (i % 4));
    error = bus_clock_command();
    if (error) return error;
    error = -ETIMEDOUT;
    change(L_STATUS, COMMAND_DONE, 0);
    IO_REG(LCDC + 0x284) = code;
    for (unsigned i = 0; i < (count + 3) / 4; i++)
        IO_REG(LCDC + 0x288 + 4 * i) = words[i];
    IO_REG(LCDC + 0x280) = ((count << 7) - 0x10) | 3;
    for (uint32_t start = io_ms(); io_ms() - start < 6;)
        if (IO_REG(L_STATUS) & COMMAND_DONE) {
            error = 0;
            break;
        }
    change(L_STATUS, COMMAND_DONE, 0);
    io_delay_us(122);
    bus_clock_frame();
    return error;
}

/* ============================================================= panel registers */

static void qspi_route(unsigned eyes)
{
    if (d.version == 0)
        IO_REG(LCDC + 0x2a8) = eyes == RIGHT ? 0x4701 : 0x4702;
}

static int panel_command(unsigned eyes, uint8_t code, const uint8_t *data, unsigned count)
{
    qspi_route(eyes);
    select_eyes(eyes, true);
    int error = command(code, data, count);
    select_eyes(eyes, false);
    return error;
}

/* The only writer of panel registers. Anything outside what the stock writes is refused. */
static int panel_set(unsigned eyes, uint8_t reg, uint8_t value)
{
    bool allowed;
    switch (reg) {
    case R_MIRROR_L: allowed = eyes == LEFT && value == 1; break;
    case R_MIRROR_R: allowed = eyes == RIGHT && value == 2; break;
    case R_FORMAT:   allowed = (value & 15) == 4; break;
    case R_COLUMN:   allowed = value <= 0x40 && (value & 15) == 0; break;
    case R_ROW:      allowed = value <= 8; break;
    case R_LIMIT:    allowed = value == 0x31; break;
    case R_CURRENT:  allowed = true; break;      /* 0..255, the calibrated range */
    default:         allowed = false; break;
    }
    if (!allowed)
        return -EPERM;
    const uint8_t data[2] = { reg, value };
    if (eyes == BOTH && d.version == 0) {
        int error = panel_command(LEFT, 0x18, data, 2);
        return error ? error : panel_command(RIGHT, 0x18, data, 2);
    }
    return panel_command(eyes, 0x18, data, 2);
}

static int panel_set_pair(uint8_t reg, uint8_t left, uint8_t right)
{
    if (left == right)
        return panel_set(BOTH, reg, left);
    int error = panel_set(LEFT, reg, left);
    return error ? error : panel_set(RIGHT, reg, right);
}

static void bus_pads(unsigned clock, bool qspi)
{
    for (unsigned i = 0; i < 5; i++)
        io_pad(clock + i, qspi ? 2 : 0, IO_NONE);
    if (!qspi)
        for (unsigned i = 0; i < 5; i++)
            io_input(clock + i);
}

static void spi_setup(void)             /* 6 MHz, 8 bits: the only way to read the panel on current boards */
{
    IO_REG(CMU + 0x10) = 0x1000;
    IO_REG(CMU + 0x08) = 0x200;
    IO_REG(CMU + 0x48) = 0x1000;
    IO_REG(CMU + 0x40) = 0x200;
    IO_REG(SPI + 0x00) = 0x00070100;
    IO_REG(SPI + 0x88) = 0;
    IO_REG(SPI + 0x04) = 2;
    IO_REG(SPI + 0x10) = 2;
    IO_REG(SPI + 0x24) = 0;
    IO_REG(SPI + 0x2c) = 0;
    change_shared(CMU + 0xa8, 0x23800000, 0);
}

static int spi_wait(uint32_t mask, uint32_t value)
{
    for (uint32_t start = io_ms(); io_ms() - start < 4;)
        if ((IO_REG(SPI + 0x0c) & mask) == value)
            return 0;
    return -ETIMEDOUT;
}

static int spi_get(uint8_t reg, uint8_t *value)
{
    IO_REG(SPI + 0x30) = 0;
    int error = spi_wait(2, 2);
    IO_REG(SPI + 0x08) = 0x19;
    if (!error)
        error = spi_wait(2, 2);
    IO_REG(SPI + 0x08) = reg;
    if (!error)
        error = spi_wait(0x11, 0x01);                     /* sent */
    io_delay_us(10);
    for (int i = 0; i < 16 && (IO_REG(SPI + 0x0c) & 4); i++)
        (void)IO_REG(SPI + 0x08);                         /* what came in meanwhile */
    IO_REG(SPI + 0x20) = 0xffffffff;
    IO_REG(SPI + 0x30) = 0;
    IO_REG(SPI + 0x08) = 0xffffffff;
    if (!error)
        error = spi_wait(4, 4);
    *value = (uint8_t)IO_REG(SPI + 0x08);
    return error;
}

static uint8_t soft_byte(unsigned clock, uint8_t out, bool receive)
{
    uint8_t in = 0;
    for (int i = 7; i >= 0; i--) {
        if (!receive)
            io_write(clock + 1, out >> i & 1);
        io_delay_us(200);
        io_write(clock, true);
        io_delay_us(200);
        in = (uint8_t)(in << 1 | io_read(clock + 2));
        io_write(clock, false);
        io_delay_us(200);
    }
    return in;
}

static int panel_get(unsigned eye, uint8_t reg, uint8_t *value)
{
    static const uint8_t pins[3] = { 0x3c, 0x3f, 0x3e };
    unsigned clock = d.version == 0 && eye == RIGHT ? PIN_QSPI_R_V0 : PIN_QSPI;
    int error = 0;

    bus_pads(clock, false);
    if (d.soft_spi) {
        io_pad(clock + 2, 0, IO_DOWN);
        io_output(clock, false);
        io_output(clock + 1, false);
        select_eyes(eye, true);
        io_delay_us(200);
        soft_byte(clock, 0x19, false);
        soft_byte(clock, reg, false);
        *value = soft_byte(clock, 0, true);
        select_eyes(eye, false);
        io_input(clock);
        io_input(clock + 1);
    } else {
        for (int i = 0; i < 3; i++)
            io_pad(pins[i], 2, IO_NONE);
        change_shared(IOMUX + 0x9c, 2, 0);
        select_eyes(eye, true);
        error = spi_get(reg, value);
        select_eyes(eye, false);
        for (int i = 0; i < 3; i++)
            io_pad(pins[i], 0, IO_NONE);
        for (int i = 0; i < 3; i++)
            io_input(pins[i]);
    }
    bus_pads(clock, true);
    return error;
}

static bool panel_is(unsigned eye, uint8_t reg, uint8_t mask, uint8_t expected)
{
    uint8_t value = 0;
    return panel_get(eye, reg, &value) == 0 && (value & mask) == expected;
}

static int panel_current(void)
{
    return panel_set_pair(R_CURRENT, d.current[0][d.level], d.current[1][d.level]);
}

/* Mode, position and current. Everything is read back before the pixels get their supply. */
static int panel_setup(void)
{
    const struct display_geometry *g = &d.geometry;
    uint8_t format;

    if (panel_set(LEFT, R_MIRROR_L, 1) || panel_set(RIGHT, R_MIRROR_R, 2))
        return -EIO;
    if (panel_get(LEFT, R_FORMAT, &format) || panel_set(BOTH, R_FORMAT, (uint8_t)((format & 0xf0) | 4)))
        return -EIO;
    if (panel_set_pair(R_COLUMN, (uint8_t)(g->column[0] << 2 & 0xf0), (uint8_t)(g->column[1] << 2 & 0xf0)) ||
        panel_set_pair(R_ROW, g->row[0] / 2, g->row[1] / 2) || panel_set(BOTH, R_LIMIT, 0x31) || panel_current())
        return -EIO;
    io_sleep_ms(1);
    if (!panel_is(LEFT, R_MIRROR_L, 0xff, 1) || !panel_is(RIGHT, R_MIRROR_R, 0xff, 2) ||
        !panel_is(LEFT, R_FORMAT, 0x0f, 4) || !panel_is(RIGHT, R_FORMAT, 0x0f, 4))
        return -EIO;
    for (int eye = 0; eye < 2; eye++)
        if (!panel_is(1u << eye, R_COLUMN, 0xff, (uint8_t)(g->column[eye] << 2 & 0xf0)) ||
            !panel_is(1u << eye, R_ROW, 0xff, g->row[eye] / 2))
            d.errors++;                                   /* picture off by a few pixels: not worth a black screen */
    /* Only for the log: whether this register can be read is not known, so it must not decide about a black screen. */
    if (panel_get(LEFT, R_LIMIT, &d.limit[0]) || panel_get(RIGHT, R_LIMIT, &d.limit[1]))
        d.errors++;
    return panel_set(BOTH, R_LIMIT, 0x31);
}

/* ====================================================================== frames */

static void clean_cache(const void *start, size_t bytes)
{
#ifndef BSP_HOST
    for (uintptr_t p = (uintptr_t)start & ~31u; p < (uintptr_t)start + bytes; p += 32)
        IO_REG(0xe000ef68) = (uint32_t)p;                 /* DCCMVAC */
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)start;
    (void)bytes;
#endif
}

static uint32_t scan_address(const uint8_t *rows, int shift)
{
    return (uint32_t)((uintptr_t)rows + MARGIN - (shift >> 1)) + 0x01000000;
}

static void frame_start(unsigned eyes, const uint8_t *rows)
{
    qspi_route(eyes);
    IO_REG(LCDC + 0x0c0) = scan_address(rows, d.geometry.shift[eyes == RIGHT]);
    select_eyes(eyes, true);
    d.scanning = (uint8_t)eyes;
    d.busy = true;
    IO_REG(LCDC + 0x224) = 1;
}

static void shut_down(void)
{
    uint32_t state = io_irq_save();
    d.busy = false;
    d.scanning = 0;
    io_irq_restore(state);
    supplies_off(io_sleep_ms);
    if (d.clocks_on) {
        IO_REG(L_ENABLE) = 0;
        clocks_off();
    }
}

/* The controller did not do what it was told. Everything off; display_check() starts again from zero. */
static int fault(int error)
{
    d.timeouts++;
    d.error = error;
    shut_down();
    d.lcdc_ready = false;
    d.state = DISPLAY_FAULT;
    return error;
}

static int frame_wait(void)
{
    for (uint32_t start = io_ms(); d.busy;)
        if (io_sem_wait(IO_SEM_FRAME, FRAME_MS) && io_ms() - start >= FRAME_MS && d.busy)
            return fault(-ETIMEDOUT);
    return 0;
}

/* Sends `count` panel rows from `rows` (302 bytes each, already clean in the cache). */
static int frame_send(const uint8_t *rows, unsigned first, unsigned count)
{
    const uint32_t size = count << 16 | 90;
    const unsigned last = first + count - 1;
    const uint8_t window[7] = { 0, 0x2a, 0, (uint8_t)(first >> 8), (uint8_t)first, (uint8_t)(last >> 8), (uint8_t)last };
    bool dual = d.version == 0;
    bool together = !dual && d.geometry.shift[0] >> 1 == d.geometry.shift[1] >> 1;

    int error = clocks_on();
    if (error) return fault(error);
    IO_REG(LCDC + 0x118) = size;
    IO_REG(LCDC + 0x058) = size;
    IO_REG(LCDC + 0x0ec) = size;
    IO_REG(LCDC + 0x0f0) = size;
    error = panel_command(dual ? LEFT : BOTH, 0x02, window, sizeof window);
    if (!error && dual)
        error = panel_command(RIGHT, 0x02, window, sizeof window);
    if (error)
        return fault(error);
    io_delay_us(2);
    io_sem_drain(IO_SEM_FRAME);
    if (together) {
        frame_start(BOTH, rows);
        return 0;
    }
    frame_start(LEFT, rows);
    error = frame_wait();
    if (error)
        return error;
    io_delay_us(100);
    frame_start(RIGHT, rows);
    return 0;
}

static int clear(void)                  /* all 280 rows black; no frame on its way */
{
    uint8_t *to = scan[d.next];
    memset(to, 0, sizeof scan[0]);
    clean_cache(to, sizeof scan[0]);
    d.next ^= 1;
    return frame_send(to, 0, ROWS);
}

/* =================================================================== interface */

static void load_factory(void)
{
    char text[3][32] = { "", "", "" }, convergence[128] = "", calibration[128] = "";
    const volatile uint8_t *f = (const volatile uint8_t *)(uintptr_t)FACTORY;

    d.loaded = true;
#ifndef BSP_HOST
    d.factory = IO_REG(FACTORY + 0x1ffc) == FACTORY_MAGIC;
    if (d.factory)
        for (int i = 0; i < 127; i++) {
            if (i < 31) {
                text[0][i] = (char)f[0x101 + i];
                text[1][i] = (char)f[0x265 + i];
            }
            convergence[i] = (char)f[0x325 + i];
            calibration[i] = (char)f[0x2a5 + i];
        }
#else
    (void)f;
#endif
    display_geometry(&d.geometry, convergence, text[0], text[1]);
    d.calibrated = display_luminance(calibration, d.current);
}

static int start(void)
{
    int error;
    d.version = board_version();
    d.soft_spi = d.version <= 2;
    d.pixel_bus = 0;
    if (!d.loaded)
        load_factory();
    if (!d.lcdc_ready)
        pins_off();
    else {
        error = clocks_on();
        if (error) return error;
        select_eyes(BOTH, false);
    }
    supplies_on();
    if (!d.lcdc_ready && !d.soft_spi)
        spi_setup();
    io_sleep_ms(160);

    uint8_t id = 0;
    if (panel_get(LEFT, R_ID, &id))
        id = 0;
    d.id = id;
    if (id != PANEL_ID)
        return -ENODEV;

    if (!d.lcdc_ready) {
        error = clocks_on();
        if (error) return error;
        lcdc_setup();
        if (d.version == 0) {
            change_shared(CMU + 0x74, 0, 0x18000000);
            bus_pads(PIN_QSPI_R_V0, true);
        }
    }
    error = panel_setup();
    if (error)
        return error;

    /* From here on the panel is known to be the right one and set up: the pixels may have their supply. */
    int pixels = pixel_supply_on();
    io_sleep_ms(2);
    if (!d.lcdc_ready) {
        lcdc_layer();
        d.lcdc_ready = true;
    } else {
        IO_REG(L_ENABLE) = ERRORS | FRAME_A;
    }
    error = clear();
    if (!error)
        error = frame_wait();
    if (error)
        return error;
    d.state = pixels ? DISPLAY_DARK : DISPLAY_ON;
    return pixels;
}

static int power(bool on)
{
    int error = 0;

    if (d.state == (on ? DISPLAY_ON : DISPLAY_OFF))
        return 0;
    if (!on) {
        if (d.state != DISPLAY_FAULT && frame_wait() == 0)
            shut_down();
        d.state = DISPLAY_OFF;
        return 0;
    }
    if (d.state == DISPLAY_DARK) {
        shut_down();
        d.state = DISPLAY_OFF;
    }
    d.pixel_fallback = false;
    for (int i = 0; i < TRIES; i++) {
        if (i)
            io_sleep_ms(20);
        error = start();
        if (!error || d.state == DISPLAY_DARK)
            break;
        shut_down();
        d.lcdc_ready = false;
    }
    if (error && d.state != DISPLAY_DARK)
        d.state = DISPLAY_FAULT;
    d.error = error;
    const char *bus = d.pixel_bus == 1 ? "1" : d.pixel_bus == 2 ? "2" : "none";
    const char *path = d.version == 0 ? "dual QSPI/gpio" : d.soft_spi ? "gpio" : "spi";
    io_log("display: %s, id %02x (%s), max bus %s%s, level %u, columns %u/%u, shifts %d/%d, rows %u/%u, limit %02x/%02x, error %d\n",
           d.state == DISPLAY_ON ? "on" : d.state == DISPLAY_DARK ? "no pixel supply" : "FAULT", d.id, path, bus,
           d.pixel_fallback ? " (fallback)" : "", d.level, d.geometry.column[0], d.geometry.column[1], d.geometry.shift[0],
           d.geometry.shift[1], d.geometry.row[0], d.geometry.row[1], d.limit[0], d.limit[1], error);
    return error;
}

int display_power(bool on)
{
    io_lock(IO_LOCK_DISPLAY);
    if (on)
        sleep_hold(SLEEP_SCREEN, true);         /* clocks of the panel's bus and frames: no deep sleep while it is wanted on (bsp/sleep.h) */
    int error = power(on);
    if (!on)
        sleep_hold(SLEEP_SCREEN, false);
    bool changed = d.wanted != on;
    d.wanted = on;
    d.failures = 0;
    io_unlock(IO_LOCK_DISPLAY);
    if (changed)
        brightness_screen(on);
    return error;
}

static bool running(void)
{
    return d.state == DISPLAY_ON || d.state == DISPLAY_DARK;
}

int display_present(const void *pixels, size_t pitch, unsigned y, unsigned rows)
{
    if (!rows || y >= DISPLAY_HEIGHT || rows > DISPLAY_HEIGHT - y || pitch < DISPLAY_ROW_BYTES)
        return -EINVAL;
    io_lock(IO_LOCK_DISPLAY);
    int error = running() ? 0 : -EPERM;
    if (!error) {
        /* The buffer that is not on its way; the frame before may still be running from the other one. */
        uint8_t *to = scan[d.next];
        const uint8_t *from = pixels;
        for (unsigned i = 0; i < rows; i++, from += pitch)
            memcpy(to + i * PITCH + MARGIN, from, DISPLAY_ROW_BYTES);
        clean_cache(to, rows * PITCH);
        error = frame_wait();
        if (!error)
            error = frame_send(to, d.row + y, rows);
        if (!error)
            d.next ^= 1;
    }
    io_unlock(IO_LOCK_DISPLAY);
    return error;
}

int display_wait(unsigned timeout_ms)
{
    uint32_t start = io_ms();
    while (d.busy) {
        if (io_ms() - start >= timeout_ms)
            return -ETIMEDOUT;
        io_sleep_ms(1);
    }
    return 0;
}

int display_brightness(unsigned level)
{
    int error = 0;
    if (level < 1 || level > 255)
        return -EINVAL;
    io_lock(IO_LOCK_DISPLAY);
    d.level = (uint8_t)level;
    if (running() && (error = frame_wait()) == 0) {
        error = clocks_on();
        if (!error) error = panel_current();
        clocks_off();
    }
    io_unlock(IO_LOCK_DISPLAY);
    return error;
}

unsigned display_level(void)
{
    return d.level;
}

int display_set_row(unsigned row)
{
    if (row > ROWS - DISPLAY_HEIGHT)
        return -EINVAL;
    int error = 0;
    io_lock(IO_LOCK_DISPLAY);
    if (row != d.row) {
        d.row = (uint8_t)row;
        if (running() && (error = frame_wait()) == 0)
            error = clear();
    }
    io_unlock(IO_LOCK_DISPLAY);
    return error;
}

int display_check(void)
{
    int error = 0;
    io_lock(IO_LOCK_DISPLAY);
    if (d.wanted && d.state == DISPLAY_FAULT && d.failures < TRIES) {
        error = power(true);
        d.failures = error ? d.failures + 1 : 0;
        d.repairs += !error;
    } else if (running() && (error = frame_wait()) == 0) {
        bool good = false;
        error = clocks_on();
        for (int i = 0; !error && i < 2 && !good; i++) {
            if (i)
                io_sleep_ms(33);
            good = panel_is(LEFT, R_MIRROR_L, 0xff, 1) && panel_is(RIGHT, R_MIRROR_R, 0xff, 2);
        }
        clocks_off();
        if (!good) {
            d.repairs++;
            power(false);
            io_sleep_ms(20);
            error = power(true);
        }
    }
    io_unlock(IO_LOCK_DISPLAY);
    return error;
}

static void busy_ms(uint32_t ms)
{
    io_delay_us(ms * 1000);
}

void display_emergency_off(void)
{
    supplies_off(busy_ms);
}

void display_status(struct display_status *out)
{
    *out = (struct display_status){
        .state = d.state, .error = d.error, .id = d.id, .soft_spi = d.soft_spi, .factory = d.factory,
        .calibrated = d.calibrated, .frames = d.frames, .errors = d.errors, .timeouts = d.timeouts, .repairs = d.repairs,
    };
}
