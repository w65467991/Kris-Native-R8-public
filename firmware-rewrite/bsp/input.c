/* See input.h for the interface and docs/hw/input.md for the study behind the numbers. */
#include "input.h"

#include <errno.h>
#include <string.h>

#include "display.h"
#if defined(BSP_BTH) && BSP_BTH
#include "i2c.h"
#endif

/* ========================================================================= pure logic */

enum {
    PRESS_STABLE_MS = 60,      /* hal_key debounce: 0x3d5 ticks */
    RELEASE_STABLE_MS = 30,    /* 0x1ea ticks */
    CLICK_MAX_MS = 400,        /* longer = hold, not a click */
    CLICK_GAP_MS = 400,
    WHEEL_STEP = 375,          /* step threshold in the stock UI */
    WHEEL_NOISE = 7,
    WHEEL_GAP_MS = 200,
    WHEEL_COOLDOWN_MS = 120,
    LIGHT_PERIOD_MS = 300,
    LIGHT_SAME = 3,            /* equal scenes in a row before a change counts */
    LIGHT_SETTLE_MS = 1000,    /* and then it must last this long */
    RAMP_MS = 16,
};

void button_sample(struct button *b, uint32_t now, bool pressed, button_emit emit, void *arg)
{
    static const uint8_t holds[] = { 1, 3, 5, 8 };

    if (pressed != b->raw) {
        b->raw = pressed;
        b->raw_since = now;
    }
    uint32_t stable = now - b->raw_since;
    if (b->raw && !b->down && stable >= PRESS_STABLE_MS) {
        b->down = true;
        b->held = false;
        b->holds = 0;
        b->down_since = now;
        emit(arg, INPUT_PRESS, 0);
    } else if (!b->raw && b->down && stable >= RELEASE_STABLE_MS) {
        b->down = false;
        b->up_since = now;
        emit(arg, INPUT_RELEASE, 0);
        if (!b->held && b->clicks < 9)
            b->clicks++;
    }
    if (b->down) {
        uint32_t held = now - b->down_since;
        if (!b->held && held >= CLICK_MAX_MS) {
            b->held = true;
            if (b->clicks)
                emit(arg, INPUT_CLICK, b->clicks);
            b->clicks = 0;
        }
        while (b->holds < sizeof holds && held >= holds[b->holds] * 1000u)
            emit(arg, INPUT_HOLD, holds[b->holds++]);
    } else if (b->clicks && !b->raw && now - b->up_since >= CLICK_GAP_MS) {
        emit(arg, INPUT_CLICK, b->clicks);
        b->clicks = 0;
    }
}

bool button_busy(const struct button *b)
{
    return b->raw || b->down || b->clicks;
}

int wheel_motion(struct wheel *w, uint64_t now, int counts, int sign)
{
    if (counts == 0)
        return 0;
    if (!w->seen) {
        w->seen = true;
        w->last_us = now;
        return 0;
    }
    if ((uint32_t)((now - w->last_us) / 1000) > WHEEL_GAP_MS) {
        w->sum = 0;
        w->direction = 0;
    }
    if (counts >= -WHEEL_NOISE && counts <= WHEEL_NOISE)
        return 0;
    w->last_us = now;
    if (w->step_us && now >= w->step_us && (uint32_t)((now - w->step_us) / 1000) < WHEEL_COOLDOWN_MS) {
        w->sum = 0;
        w->direction = 0;
        return 0;
    }
    int direction = counts > 0 ? 1 : -1;
    if (w->direction && w->direction != direction)
        w->sum = 0;
    w->direction = (int8_t)direction;
    w->sum += counts;
    if (w->sum < WHEEL_STEP && w->sum > -WHEEL_STEP)
        return 0;
    w->sum = 0;
    w->direction = 0;
    w->step_us = now;
    return direction * sign;
}

float light_lux(const uint8_t d[4])
{
    static const uint8_t shift[16] = { 20, 18, 16, 15, 14, 13, 12, 11, 10, 8, 6, 4, 3, 2, 1, 0 };
    uint32_t visible = (uint32_t)((d[0] & 15) << 8 | d[1]) << shift[d[0] >> 4];
    uint32_t infrared = (uint32_t)((d[2] & 15) << 8 | d[3]) << shift[d[2] >> 4];
    bool sunlike = visible && infrared / visible >= 3;   /* integer ratio >= 2.5 in the stock */
    return (float)visible * (sunlike ? 0.00855f : 0.0113f);
}

unsigned brightness_scene(float lux)
{
    static const float edge[] = { 1, 3, 10, 300, 600, 1000, 4000, 5000 };
    unsigned scene = 0;
    while (scene < 8 && lux >= edge[scene])
        scene++;
    return scene;
}

static const uint8_t scene_index[9] = { 1, 3, 5, 7, 9, 11, 13, 16, 17 };

void brightness_auto_init(struct brightness_auto *b, unsigned index)
{
    memset(b, 0, sizeof *b);
    b->index = (uint8_t)index;
}

void brightness_auto_wake(struct brightness_auto *b)
{
    b->have_scene = b->pending = false;
    b->same = 0;
}

/* Scenes next to each other that are not worth a change of brightness. */
static bool near_scene(unsigned a, unsigned b)
{
    return a + b == 1 || (a + b == 9 && (a == 4 || a == 5));
}

void brightness_auto_light(struct brightness_auto *b, uint32_t now, float lux)
{
    uint8_t scene = (uint8_t)brightness_scene(lux);

    if (!b->have_scene) {
        b->have_scene = true;
        b->scene = b->filtered = scene;
        b->index = scene_index[scene];
        return;
    }
    if (scene == b->filtered) {
        b->same = 0;
        return;
    }
    if (b->same == 0 || scene != b->candidate) {
        b->candidate = scene;
        b->same = 1;
        return;
    }
    if (++b->same < LIGHT_SAME)
        return;
    b->same = 0;
    b->filtered = scene;
    if (scene == b->scene || near_scene(scene, b->scene)) {
        b->pending = false;
        return;
    }
    b->next_scene = scene;
    b->pending = true;
    b->pending_ms = now;
}

unsigned brightness_auto_tick(struct brightness_auto *b, uint32_t now)
{
    if (b->pending && now - b->pending_ms >= LIGHT_SETTLE_MS) {
        b->pending = false;
        b->scene = b->next_scene;
        b->index = scene_index[b->scene];
    }
    return b->manual ? b->manual_index : b->index;
}

void brightness_auto_manual(struct brightness_auto *b, unsigned index)
{
    b->manual = true;
    b->manual_index = (uint8_t)(index < 1 ? 1 : index > 17 ? 17 : index);
}

void brightness_auto_release(struct brightness_auto *b)
{
    b->manual = false;
}

/* ================================================================ pads and GPIO */

enum {
    CMU = 0x40000000,
    AON = 0x40080000,
    PSC = 0x40085000,
    IOMUX = 0x40086000,
};

static uint32_t gpio(unsigned pin)
{
    static const uint32_t bank[3] = { 0x40081000, 0x40089000, 0x4008a000 };
    return bank[pin >> 5];
}

static uint32_t bit(unsigned pin)
{
    return 1u << (pin & 31);
}

static void change(uint32_t address, uint32_t clear, uint32_t set)
{
    IO_REG(address) = (IO_REG(address) & ~clear) | set;
}

/* Hardware locks against the other processors, the stock's: reading 1 takes one, writing 1 gives it back. An owner keeps it
 * for a few register accesses with its interrupts off. The stock waits for ever; here 5 ms, then false: the owner is dead, the
 * lock stays his, and interrupts are as they were. With true they are off until the lock is given back. */
static uint32_t lock_misses;

static bool hardware_lock(uint32_t lock, uint32_t *state)
{
    uint32_t start = IO_REG(AON + 0x50);
    for (bool late = false;; late = (uint32_t)(IO_REG(AON + 0x50) - start) > 82) {
        *state = io_irq_save();
        if (IO_REG(lock) & 1)
            return true;
        io_irq_restore(*state);
        if (late) {                                 /* looked once more after the time was over: it may have passed elsewhere */
            lock_misses++;
#if defined(BSP_BTH) && BSP_BTH
            if (lock == AON + 0x100) {
                static bool logged;
                static uint32_t last_log;
                uint32_t irq = io_irq_save();
                uint32_t now = IO_REG(AON + 0x50);
                bool report = !logged || now - last_log >= 10u * 16384;
                if (report) {
                    logged = true;
                    last_log = now;
                }
                io_irq_restore(irq);
                if (report)
                    io_log("input: pad lock missed after %lu ticks\n", (unsigned long)(now - start));
            }
#endif
            return false;
        }
    }
}

#if BSP_BTH
/* board_bth_stopped(): the Bluetooth-host core is now held in reset. If it was stopped while it held the pad lock, nobody would give
 * the lock back, and every pad change for the rest of the run would wait out the bound. Free: take and give back at once. Taken
 * past the bound: the stopped core's, given back here (a processor stuck that long with it writes nothing in between). */
void input_pad_lock_after_bth(void)
{
    uint32_t state;
    if (hardware_lock(AON + 0x100, &state)) {
        IO_REG(AON + 0x100) = 1;
        io_irq_restore(state);
        io_log("board: BTH stopped, pad lock free\n");
    } else {
        IO_REG(AON + 0x100) = 1;
        io_log("board: BTH stopped holding the pad lock: given back\n");
    }
}
#endif

/* Without the lock the pads are changed all the same: a dead owner writes nothing in between, while a pad that stays as it was
 * could leave the panels with one supply and without the next. Only the lock itself is then not given back. */
static bool pads_lock(uint32_t *state)
{
    bool held = hardware_lock(AON + 0x100, state);
    if (!held)
        *state = io_irq_save();
    return held;
}

static void pads_unlock(bool held, uint32_t state)
{
    if (held)
        IO_REG(AON + 0x100) = 1;
    io_irq_restore(state);
}

void io_pad(unsigned pin, unsigned function, enum io_pull pull)
{
#if defined(BSP_BTH) && BSP_BTH
    if (pin == 0x2e || pin == 0x2f)
        return;
#endif
    static const uint8_t up[3] = { 0x64, 0x68, 0x80 }, down[3] = { 0x6c, 0x70, 0x84 };
    uint32_t mux = pin < 0x48 ? 0x04 + (pin >> 3) * 4 : pin < 0x50 ? 0x4c : pin < 0x58 ? 0x74 : 0x7c;
    unsigned shift = (pin & 7) * 4;

    uint32_t state;
    bool held = pads_lock(&state);
    change(IOMUX + mux, 15u << shift, function << shift);
    if (pull != IO_UP)
        change(IOMUX + up[pin >> 5], bit(pin), 0);
    if (pull != IO_DOWN)
        change(IOMUX + down[pin >> 5], bit(pin), 0);
    if (pull == IO_UP)
        change(IOMUX + up[pin >> 5], 0, bit(pin));
    if (pull == IO_DOWN)
        change(IOMUX + down[pin >> 5], 0, bit(pin));
    pads_unlock(held, state);
}

void io_pad_drive(unsigned pin, unsigned strength)
{
    uint32_t address = IOMUX + (pin < 0x50 ? 0x50 + (pin >> 4) * 4 : 0x78);
    unsigned shift = (pin & 15) / 2 * 4;
    uint32_t state;
    bool held = pads_lock(&state);
    change(address, 15u << shift, strength << shift);
    pads_unlock(held, state);
}

void io_write(unsigned pin, bool level)
{
    IO_REG(gpio(pin) + (level ? 0x00 : 0x0c)) = bit(pin);
}

void io_output(unsigned pin, bool level)
{
    io_write(pin, level);
    IO_REG(gpio(pin) + 0x04) = bit(pin);
}

void io_input(unsigned pin)
{
    IO_REG(gpio(pin) + 0x10) = bit(pin);
}

bool io_read(unsigned pin)
{
    return (IO_REG(gpio(pin) + 0x50) & bit(pin)) != 0;
}

/* ------------------------------------------------------------ GPIO interrupts */

enum { GPIO_HANDLERS = 8, GPIO_LINE = 2 };

static struct {
    unsigned pin;
    io_handler handler;
    void *arg;
} handlers[GPIO_HANDLERS];
static unsigned handler_count;

static void gpio_irq(void)
{
    static const uint16_t status[3] = { 0x108, 0x1a8, 0x1cc };

    for (unsigned bank = 0; bank < 3; bank++) {
        uint32_t active = IO_REG(PSC + status[bank]);
        if (!active)
            continue;
        IO_REG(gpio(bank * 32) + 0x4c) = active;
        for (unsigned i = 0; i < handler_count; i++)
            if (handlers[i].pin >> 5 == bank && (active & bit(handlers[i].pin)))
                handlers[i].handler(handlers[i].arg);
    }
}

int io_irq_attach(unsigned pin, enum io_irq type, io_handler handler, void *arg)
{
    static const uint16_t wake[3] = { 0xfc, 0x1a4, 0x1c8 };
    uint32_t base = gpio(pin), mask = bit(pin), state = io_irq_save();
    unsigned i = 0;

    while (i < handler_count && handlers[i].pin != pin)
        i++;
    if (i == GPIO_HANDLERS) {
        io_irq_restore(state);
        return -ENOSPC;
    }
    IO_REG(base + 0x34) = mask;                                                       /* mask */
    IO_REG(base + (type == IO_RISING || type == IO_FALLING ? 0x38 : 0x20)) = mask;    /* edge / level */
    IO_REG(base + (type == IO_RISING || type == IO_HIGH ? 0x3c : 0x24)) = mask;       /* polarity */
    IO_REG(base + (type == IO_HIGH || type == IO_LOW ? 0x48 : 0x28)) = mask;          /* debounce on / off */
    handlers[i].pin = pin;
    handlers[i].handler = handler;
    handlers[i].arg = arg;
    bool first = handler_count == 0;
    if (i == handler_count)
        handler_count++;
    if (first)
        io_nvic_attach(GPIO_LINE, gpio_irq);
    change(PSC + wake[pin >> 5], 0, mask);
    IO_REG(base + 0x4c) = mask;                                                       /* forget old edges */
    IO_REG(base + 0x1c) = mask;                                                       /* unmask */
    IO_REG(base + 0x30) = mask;                                                       /* enable */
    io_irq_restore(state);
    return 0;
}

void io_irq_mask(unsigned pin, bool masked)
{
    IO_REG(gpio(pin) + (masked ? 0x34 : 0x1c)) = bit(pin);
}

/* ========================================================================= time */

static uint64_t io_slow_ticks(void)
{
    static uint32_t last;
    static uint64_t ticks;
    uint32_t state = io_irq_save();
    uint32_t now = IO_REG(AON + 0x50);      /* 16384 Hz, runs since reset */
    ticks += (uint32_t)(now - last);
    last = now;
    uint64_t total = ticks;
    io_irq_restore(state);
    return total;
}

uint32_t io_ms(void)
{
    return (uint32_t)(io_slow_ticks() * 1000 >> 14);
}

static uint64_t crown_us(void)
{
    return io_slow_ticks() * 1000000 >> 14;
}

__attribute__((noinline)) void io_delay_us(uint32_t us)       /* not inlined: the tests see each wait */
{
    /* 6 MHz counter. If it should stand still, the 16 kHz one ends the wait a little late. */
    uint32_t fast = IO_REG(CMU + 0x288), slow = IO_REG(AON + 0x50);
    while ((uint32_t)(IO_REG(CMU + 0x288) - fast) <= us * 6)
        if ((uint32_t)(IO_REG(AON + 0x50) - slow) > us / 61 + 2)
            break;
}

/* ========================================================================== I2C */

enum {
    I2C_CON = 0x00, I2C_TAR = 0x04, I2C_DATA = 0x10, I2C_HCNT = 0x1c, I2C_LCNT = 0x20, I2C_INTR_MASK = 0x30,
    I2C_RAW_INTR = 0x34, I2C_RX_TL = 0x38, I2C_TX_TL = 0x3c, I2C_CLR_INTR = 0x40, I2C_CLR_TX_ABRT = 0x54, I2C_ENABLE = 0x6c,
    I2C_STATUS = 0x70, I2C_TXFLR = 0x74, I2C_RXFLR = 0x78, I2C_SDA_HOLD = 0x7c, I2C_ABRT = 0x80,
    I2C_ENABLE_STATUS = 0x9c, I2C_SPKLEN = 0xa0, I2C_A8 = 0xa8,
    READ = 0x100, STOP = 0x200, RESTART = 0x400,
    NOT_FULL = 2, EMPTY = 4, NOT_EMPTY = 8, ACTIVE = 1, FIFO = 8,
    I2C2_BASE = 0x40075000, RX_UNDER = 1, RX_OVER = 2, TX_OVER = 8, TX_ABORT = 0x40,
    ABORT_START_NO_RESTART = 1 << 9,
    I2C2_CLOCK10 = 1u << 30, I2C2_CLOCK08 = 1u << 21,
};

static const struct {
    uint32_t base, clock10, clock08;
    uint8_t pins[2], function;
} i2c_bus[3] = {
    { 0x40006000, 0x200, 0x40, { 0x04, 0x05 }, 2 },
#if defined(BSP_BTH) && BSP_BTH
    { 0 },                                          /* bus 1 and its pads belong to BTH */
#else
    { 0x40007000, 0x400, 0x80, { 0x2e, 0x2f }, 2 },
#endif
    { I2C2_BASE, I2C2_CLOCK10, I2C2_CLOCK08, { 0x1e, 0x1f }, 4 },
};
static bool i2c_ready[3];
static uint32_t i2c_errors;
static bool i2c2_fault_logged;

#if defined(BSP_BTH) && BSP_BTH
bool io_i2c_bus_reserved(unsigned bus)
{
    if (bus != 1)
        return false;
    static bool logged;
    uint32_t state = io_irq_save();
    bool first = !logged;
    logged = true;
    io_irq_restore(state);
    if (first)
        io_log("i2c: bus 1 belongs to BTH\n");
    return true;
}
#endif

static void i2c_pads(unsigned bus)
{
    io_pad(i2c_bus[bus].pins[0], i2c_bus[bus].function, IO_UP);
    io_pad(i2c_bus[bus].pins[1], i2c_bus[bus].function, IO_UP);
}

static void i2c_cmu_write(unsigned bus, unsigned offset, uint32_t mask)
{
    IO_REG(CMU + offset) = mask;
    if (bus == 2) {
        (void)IO_REG(CMU);
#ifndef BSP_HOST
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    }
}

static void i2c_setup(unsigned bus)
{
    uint32_t base = i2c_bus[bus].base;

    i2c_pads(bus);
#if !defined(BSP_BTH) || !BSP_BTH
    if (bus == 1)
        change(IOMUX + 0x48, 0, 4);
#endif
    i2c_cmu_write(bus, 0x10, i2c_bus[bus].clock10);   /* clocks on, resets off */
    i2c_cmu_write(bus, 0x08, i2c_bus[bus].clock08);
    i2c_cmu_write(bus, 0x48, i2c_bus[bus].clock10);
    i2c_cmu_write(bus, 0x40, i2c_bus[bus].clock08);

    IO_REG(base + I2C_INTR_MASK) = 0;
    (void)IO_REG(base + I2C_CLR_INTR);
    change(base + I2C_ENABLE, 1, 0);
    IO_REG(base + I2C_CON) = 0;
    change(base + I2C_TAR, 0x13ff, 0x18);
    change(base + I2C_CON, 0, 0x40);
    change(base + I2C_CON, 0, 0x01);
    uint32_t state = io_irq_save();
    change(CMU + 0x74, 0x02000038, 0);              /* clock source and divider, common to all buses */
    io_irq_restore(state);
    change(base + I2C_A8, 0xc0, 0);
    IO_REG(base + I2C_SPKLEN) = 1;
    IO_REG(base + I2C_HCNT) = 0x14;                 /* 400 kHz */
    IO_REG(base + I2C_LCNT) = 0x1f;
    change(base + I2C_CON, bus == 2 ? 0x06 : 0, 0x04);   /* bus 2 replaces the speed field (stock 0x108a36) */
    IO_REG(base + I2C_SDA_HOLD) = 0x0f;
    IO_REG(base + I2C_RX_TL) = 0;
    IO_REG(base + I2C_TX_TL) = 1;
    change(base + I2C_CON, 0, 0x20);
    change(base + I2C_ENABLE, 0, 1);
    i2c_ready[bus] = true;
}

void io_i2c2_start(void)
{
    static const uint8_t supplies[] = { 0x1a, 0x1b, 0x0d };  /* board_later_pre_init 0x1087901c */

    io_lock(IO_LOCK_I2C2);
    for (unsigned i = 0; i < sizeof supplies; i++) {
        io_pad(supplies[i], 0, IO_UP);
        io_output(supplies[i], true);
    }
    io_sleep_ms(2);                                           /* board_late_initialize 0x1087953c */
    i2c_setup(2);
    io_unlock(IO_LOCK_I2C2);
}

static int i2c2_error(uint32_t raw)
{
    if (raw & RX_UNDER)
        return -EPIPE;
    if (raw & RX_OVER)
        return -EOVERFLOW;
    if (raw & TX_OVER)
        return -ENOBUFS;
    return raw & TX_ABORT ? -EIO : 0;
}

/* Bus 2 uses the stock's one-second polling limit. Buses 0/1 use the short polling loop. */
static int i2c_wait(uint32_t base, uint32_t mask, uint32_t value)
{
    const bool bus2 = base == I2C2_BASE;
    const uint32_t timeout = bus2 ? 16384 : 82;
    uint32_t start = IO_REG(AON + 0x50);
    for (bool late = false;; late = (uint32_t)(IO_REG(AON + 0x50) - start) > timeout) {
        bool ready = (IO_REG(base + I2C_STATUS) & mask) == value;
        if (!bus2 && ready)
            return 0;
        uint32_t raw = IO_REG(base + I2C_RAW_INTR);
        int error = bus2 ? i2c2_error(raw) : (raw & TX_ABORT ? -EIO : 0);
        if (error)
            return error;
        if (ready)
            return 0;
        if (late)                                   /* also after a look when the time was over: other threads may have had it */
            return -ETIMEDOUT;
        if (bus2)
            io_sleep_ms(1);
    }
}

static int i2c_put(uint32_t base, uint32_t word)
{
    int error = i2c_wait(base, NOT_FULL, NOT_FULL);
    if (!error)
        IO_REG(base + I2C_DATA) = word;
    return error;
}

static int i2c_idle(uint32_t base)
{
    int error = i2c_wait(base, EMPTY | ACTIVE, EMPTY);
    if (error)
        return error;
    uint32_t raw = IO_REG(base + I2C_RAW_INTR);
    return base == I2C2_BASE ? i2c2_error(raw) : (raw & TX_ABORT ? -EIO : 0);
}

static void i2c_clear_error(uint32_t base, uint32_t abort)
{
    if (base == I2C2_BASE) {
        (void)IO_REG(base + I2C_CLR_TX_ABRT);
        if (abort & ABORT_START_NO_RESTART) {
            /* The stock clears TX_ABRT again after repairing the START-byte mode (0x108826–0x108852). */
            change(base + I2C_CON, 0, 0x20);
            change(base + I2C_TAR, 0x800, 0);
            change(base + I2C_TAR, 0x400, 0);
            (void)IO_REG(base + I2C_CLR_TX_ABRT);
        }
    }
    (void)IO_REG(base + I2C_CLR_INTR);
}

static int i2c_begin(unsigned bus, unsigned address)
{
#if defined(BSP_BTH) && BSP_BTH
    if (io_i2c_bus_reserved(bus))
        return -EPERM;
#endif
    uint32_t base = i2c_bus[bus].base;
    io_lock(IO_LOCK_I2C0 + bus);
    if (!i2c_ready[bus])
        i2c_setup(bus);
    if (base == I2C2_BASE && i2c2_error(IO_REG(base + I2C_RAW_INTR)))
        i2c_clear_error(base, IO_REG(base + I2C_ABRT));
    if ((IO_REG(base + I2C_TAR) & 0x3ff) != address) {
        if (base == I2C2_BASE) {
            int error = i2c_idle(base);
            if (error)
                return error;
        }
        change(base + I2C_ENABLE, 1, 0);
        change(base + I2C_TAR, 0x3ff, address);
        change(base + I2C_ENABLE, 0, 1);
    }
    return 0;
}

void io_i2c_begin(unsigned bus, unsigned address)
{
    (void)i2c_begin(bus, address);
}

static void i2c2_log_first_fault(const struct io_i2c_fault *fault)
{
    uint32_t con = IO_REG(I2C2_BASE + I2C_CON), tar = IO_REG(I2C2_BASE + I2C_TAR);
    uint32_t enable = IO_REG(I2C2_BASE + I2C_ENABLE), enabled = IO_REG(I2C2_BASE + I2C_ENABLE_STATUS);
    /* Stock hal_cmu_clock_get_status and hal_cmu_reset_get_status read the disable and reset-set aliases. */
    bool clk5b = IO_REG(CMU + 0x14) & I2C2_CLOCK10, clk34 = IO_REG(CMU + 0x0c) & I2C2_CLOCK08;
    bool rst5b = IO_REG(CMU + 0x44) & I2C2_CLOCK10, rst34 = IO_REG(CMU + 0x3c) & I2C2_CLOCK08;
    uint32_t mux = IO_REG(IOMUX + 0x10) >> 24;
    uint32_t up = IO_REG(IOMUX + 0x64) >> 30, down = IO_REG(IOMUX + 0x6c) >> 30;
    uint32_t pins = IO_REG(gpio(0) + 0x50), pin2b = io_read(0x2b);

    io_log("i2c2: st %02lx raw %04lx abrt %08lx con %lx tar %lx en %lx ens %lx clk %d%d rst %d%d mux %02lx pu %lx pd %lx gpio %d%d%d%d%d%d\n",
           (unsigned long)fault->status, (unsigned long)fault->raw, (unsigned long)fault->abort,
           (unsigned long)con, (unsigned long)tar, (unsigned long)enable, (unsigned long)enabled, clk5b, clk34, rst5b, rst34,
           (unsigned long)mux, (unsigned long)up, (unsigned long)down,
           !!(pins & bit(0x1e)), !!(pins & bit(0x1f)), !!(pins & bit(0x1a)), !!(pins & bit(0x1b)), !!(pins & bit(0x0d)), (int)pin2b);
}

static int i2c_end(unsigned bus, int error, struct io_i2c_fault *fault)
{
#if defined(BSP_BTH) && BSP_BTH
    if (bus == 1) {
        if (fault)
            *fault = (struct io_i2c_fault){0};
        return -EPERM;
    }
#endif
    uint32_t base = i2c_bus[bus].base;
    if (error) {
        i2c_errors++;
        bool first = base == I2C2_BASE && !i2c2_fault_logged;
        struct io_i2c_fault snapshot;
        if (first || fault) {
            snapshot.status = IO_REG(base + I2C_STATUS);
            snapshot.raw = IO_REG(base + I2C_RAW_INTR);
        }
        snapshot.abort = IO_REG(base + I2C_ABRT);
        if (fault)
            *fault = snapshot;
        if (first) {
            i2c2_fault_logged = true;
            i2c2_log_first_fault(&snapshot);
        }
        i2c_clear_error(base, snapshot.abort);
        if (error == -ETIMEDOUT)
            i2c_ready[bus] = false;                 /* set the controller up again at the next use */
    }
    io_unlock(IO_LOCK_I2C0 + bus);
    return error;
}

int io_i2c_end(unsigned bus, int error)
{
    return i2c_end(bus, error, NULL);
}

static int i2c_read(uint32_t base, unsigned reg, uint8_t *data, size_t count, unsigned flags)
{
    int error = i2c_put(base, RESTART | (flags & IO_SPLIT ? STOP : 0) | reg);
    if (!error)
        error = flags & IO_SPLIT ? i2c_idle(base) : i2c_wait(base, EMPTY, EMPTY);
    if (error && base == I2C2_BASE)
        return error;
    for (unsigned i = 0; i < 2 * FIFO && IO_REG(base + I2C_RXFLR); i++)
        (void)IO_REG(base + I2C_DATA);              /* left by a read that failed: it would shift all that follows */
    /* The commands go ahead of the bytes, as many as fit: a byte may only come in when the next command is there. */
    for (size_t sent = 0, got = 0; got < count && !error;) {
        while (sent < count && IO_REG(base + I2C_TXFLR) + IO_REG(base + I2C_RXFLR) + 1 < FIFO &&
               (IO_REG(base + I2C_STATUS) & NOT_FULL)) {
            IO_REG(base + I2C_DATA) = READ | (sent == 0 ? RESTART : 0) | (sent + 1 == count ? STOP : 0);
            sent++;
        }
        error = i2c_wait(base, NOT_EMPTY, NOT_EMPTY);
        if (!error)
            data[got++] = (uint8_t)IO_REG(base + I2C_DATA);
    }
    if (!error)
        error = i2c_idle(base);
    return error;
}

static int i2c_write(uint32_t base, unsigned reg, uint8_t value)
{
    int error = i2c_put(base, RESTART | reg);
    if (!error)
        error = i2c_put(base, STOP | value);
    if (!error)
        error = i2c_idle(base);
    return error;
}

int io_i2c_read(unsigned bus, unsigned address, unsigned reg, uint8_t *data, size_t count, unsigned flags)
{
    int error = i2c_begin(bus, address);
    if (!error)
        error = i2c_read(i2c_bus[bus].base, reg, data, count, flags);
    return i2c_end(bus, error, NULL);
}

int io_i2c_write(unsigned bus, unsigned address, unsigned reg, uint8_t value)
{
    int error = i2c_begin(bus, address);
    if (!error)
        error = i2c_write(i2c_bus[bus].base, reg, value);
    return i2c_end(bus, error, NULL);
}

int io_i2c_byte(unsigned bus, unsigned address, unsigned reg, uint8_t *value, bool write, struct io_i2c_fault *fault)
{
    uint32_t base = i2c_bus[bus].base;
    int error = i2c_begin(bus, address);
    if (!error)
        error = write ? i2c_write(base, reg, *value) : i2c_read(base, reg, value, 1, IO_SPLIT);
    return i2c_end(bus, error, fault);
}

/* ============================================================== PMU registers */

enum { ISPI = 0x4000a000, ISPI_PMU = 0x802, MEMSC2 = CMU + 0xc8 };
static bool pmu_ready;

/* chip 0 = PMU; the others share the bus and the framing (hal_analogif_reg_read: chip select bits 7..10). */
static int pmu_begin(unsigned chip, uint32_t *state)
{
    if (!hardware_lock(MEMSC2, state))                                  /* somebody else's transfer may be on the bus */
        return -EAGAIN;
    if (!pmu_ready) {
        IO_REG(CMU + 0x10) = 0x2000;
        IO_REG(CMU + 0x08) = 0x400;
        IO_REG(CMU + 0x48) = 0x2000;
        IO_REG(CMU + 0x40) = 0x400;
        IO_REG(ISPI + 0x00) = 0x001c0100;                                /* 29-bit words */
        IO_REG(ISPI + 0x88) = 0;
        IO_REG(ISPI + 0x04) = ISPI_PMU;
        IO_REG(ISPI + 0x10) = 2;
        IO_REG(ISPI + 0x24) = 0;
        IO_REG(ISPI + 0x2c) = 0;
        change(CMU + 0xa8, 0x44000000, 0);
        pmu_ready = true;
    }
    IO_REG(ISPI + 0x04) = ISPI_PMU | chip << 7;                          /* chip select */
    return 0;
}

static int pmu_frame(uint32_t word, uint32_t *reply)
{
    int error = -ETIMEDOUT;
    for (unsigned i = 0; i < 16 && (IO_REG(ISPI + 0x0c) & 4); i++)       /* drop stale words */
        (void)IO_REG(ISPI + 0x08);
    if (reply)
        IO_REG(ISPI + 0x20) = 0xffffffff;
    IO_REG(ISPI + 0x30) = 0;
    IO_REG(ISPI + 0x08) = word;
    /* The old timeout allowed 20,000 polls. The busy path has seven instructions
     * (load, two bit tests and branches, decrement, branch). Use 52 MHz and one
     * cycle per instruction for its nominal budget, independent of AP level. */
    enum { FAST_LIMIT = (20000 * 7 * 6 + 51) / 52, SLOW_LIMIT = 46 };
    uint32_t fast = IO_REG(CMU + 0x288), slow = IO_REG(AON + 0x50);
    do {
        uint32_t status = IO_REG(ISPI + 0x0c);
        if ((status & 4) && !(status & 0x10)) {
            uint32_t value = IO_REG(ISPI + 0x08);
            if (reply)
                *reply = value;
            error = 0;
            break;
        }
    } while (IO_REG(CMU + 0x288) - fast < FAST_LIMIT && IO_REG(AON + 0x50) - slow < SLOW_LIMIT);
    return error;
}

static void pmu_end(uint32_t state)
{
    IO_REG(MEMSC2) = 1;
    io_irq_restore(state);
}

static int pmu_transfer(unsigned chip, uint32_t word, uint32_t *reply)
{
    uint32_t state;
    int error = pmu_begin(chip, &state);
    if (error) return error;
    error = pmu_frame(word, reply);
    pmu_end(state);
    return error;
}

int io_syspll_read(uint16_t words[4])
{
    /* Chip 2, page 3, with the AON lock before MEMSC 2 as in analog.c and bt.c. */
    const uint32_t lock = AON + 0x108;
    const unsigned regs[] = { 0x6e, 0x6f, 0x70, 0x68 };
    uint32_t state, bus;
    if (!hardware_lock(lock, &state)) return -EAGAIN;
    int error = pmu_begin(2, &bus);
    if (!error) {
        error = pmu_frame(0xa030u << 2, NULL);
        for (unsigned i = 0; !error && i < sizeof regs / sizeof *regs; i++) {
            uint32_t reply;
            error = pmu_frame(1u << 28 | regs[i] << 18, &reply);
            if (!error) words[i] = reply >> 2;
        }
        int restore = pmu_frame(0xa000u << 2, NULL);
        if (!error) error = restore;
        pmu_end(bus);
    }
    IO_REG(lock) = 1;
    io_irq_restore(state);
    return error;
}

int io_pmu_read(unsigned reg, uint16_t *value)
{
    uint32_t reply = 0;
    int error = pmu_transfer(0, 1u << 28 | reg << 18, &reply);
    *value = (uint16_t)(reply >> 2);
    return error;
}

int io_pmu_write(unsigned reg, uint16_t value)
{
    return pmu_transfer(0, reg << 18 | (uint32_t)value << 2, NULL);
}

/* Chips 1 and 5 only: they take the PMU's framing and need no lock but MEMSC 2. Chip 2 (the radio) needs AON lock 2 as well
 * (hal_analogif_reg_write 0x106d66), chips 0 and 3 another framing on other PMU types. */
static bool analog_chip(unsigned chip, unsigned reg) { return (chip == 1 || chip == 5) && reg <= 0x3ff; }

int io_analog_read(unsigned chip, unsigned reg, uint16_t *value)
{
    uint32_t reply = 0;
    int error = analog_chip(chip, reg) ? pmu_transfer(chip, 1u << 28 | reg << 18, &reply) : -EINVAL;
    *value = error ? 0 : (uint16_t)(reply >> 2);
    return error;
}

int io_analog_write(unsigned chip, unsigned reg, uint16_t value)
{
    return analog_chip(chip, reg) ? pmu_transfer(chip, reg << 18 | (uint32_t)value << 2, NULL) : -EINVAL;
}

static int pmu_change(unsigned reg, uint16_t clear, uint16_t set)
{
    uint16_t value;
    int error = io_pmu_read(reg, &value);
    return error ? error : io_pmu_write(reg, (uint16_t)((value & ~clear) | set));
}

/* PMU families by chip ID (read_hw_metal_id). Only 4..6 have the sensor supply at the same registers. */
static uint16_t pmu_id[2];

/* 6 or 7, or < 0. The stock knows more types, but they take shorter words (hal_analogif_open 0x10196130): what we read from
 * them is nonsense, and what we write would reach another register. They get no write from here and their key is not read. */
static int pmu_type(void)
{
    if (io_pmu_read(0, &pmu_id[0]) || io_pmu_read(1, &pmu_id[1]) || pmu_id[0] >> 4 != 0x18f)
        return -1;
    return pmu_id[1] == 0x0650 ? 6 : pmu_id[1] == 0x1050 ? 7 : -1;
}

int input_hold_reset(unsigned seconds)
{
    if (seconds > 60)
        return -EINVAL;
    if (pmu_type() < 0)
        return -ENOTSUP;
    int error = io_pmu_write(0x10a, 0x7ffe);
    return error ? error : pmu_change(0x10c, 0xfe00, seconds ? (uint16_t)(seconds << 10 | 0x200) : 0);
}

/* 3.3 V for the crown sensor: module 13, "vsensor". 4.7 mV per step. */
enum { VSENSOR_3V3 = 0x1bc, VSENSOR_STEP = 10, EFUSE = 0x4008e000, EFUSE_VSENSOR = 0x19 };

int io_fuse(unsigned word, uint16_t *value)                             /* hal_pmu_get_efuse 0x114174, twice */
{
    uint16_t seen[2];

    *value = 0;
    if (word > 0xff)                                                    /* the bits above are commands */
        return -EINVAL;
    io_lock(IO_LOCK_FUSE);
    for (int i = 0; i < 2; i++) {
        IO_REG(EFUSE + 4) = 0x40000;
        IO_REG(EFUSE + 4) = 0x60000;
        IO_REG(EFUSE + 4) = 0x60000 | word;
        io_delay_us(30);
        IO_REG(EFUSE + 4) = 0x70000 | word;
        io_delay_us(5);
        IO_REG(EFUSE + 4) = 0x60000 | word;
        io_delay_us(2);
        uint32_t both = IO_REG(EFUSE);                                  /* every word is there twice */
        seen[i] = (uint16_t)(both | both >> 16);
        IO_REG(EFUSE + 4) = 0x40000;
        io_delay_us(30);
        IO_REG(EFUSE + 4) = 0;
    }
    io_unlock(IO_LOCK_FUSE);
    if (seen[0] != seen[1])
        return -EIO;
    *value = seen[0];
    return 0;
}

/* Board ID: the same channel, calibration and open voltage ranges as adc_service_init. */
static int hardware_version = -1;

int board_version(void)
{
    return hardware_version;
}

int board_version_from_mv(unsigned mv)
{
    static const uint16_t bounds[][2] = {
        { 900 - 150, 900 + 150 }, { 600 - 150, 600 + 150 }, { 300 - 70, 300 + 70 },
        { 160 - 70, 160 + 70 }, { 17 - 17, 17 + 70 },
    };
    for (unsigned i = 0; i < sizeof bounds / sizeof bounds[0]; i++)
        if (bounds[i][0] < mv && mv < bounds[i][1])
            return (int)i;
    return -1;
}

struct adc_calibration {
    float split, low_slope, low_intercept, high_slope, high_intercept;
    uint16_t fuse[5];                       /* words 0x10, 0x11, 0x12, 3, 4 as read, for the log */
    char source;                            /* '3' three points, '2' words 3 and 4, 'd' the stock's defaults */
};

static struct adc_calibration board_adc_calibration(unsigned bits)
{
    uint16_t a, b, c, l, h;                  /* words 3 and 4 only when needed, as the stock: the log shows 0 then */
    io_fuse(0x10, &a);
    io_fuse(0x11, &b);
    io_fuse(0x12, &c);
    if (a && b && c && a != b && b != c) {
        return (struct adc_calibration){
            b, 500.0f / (b - a), (400.0f * b - 900.0f * a) / (b - a),
            500.0f / (c - b), (900.0f * c - 1400.0f * b) / (c - b), { a, b, c, 0, 0 }, '3',
        };
    }

    io_fuse(3, &l);
    io_fuse(4, &h);

    float low = l ? l : 428u << (bits - 10);
    float high = h ? h : 565u << (bits - 10);
    char source = l || h ? '2' : 'd';
    if (low == high) {                       /* unusable calibration pair */
        low = 428u << (bits - 10);
        high = 565u << (bits - 10);
        source = 'd';
    }
    return (struct adc_calibration){ 0, 250.0f / (high - low), (800.0f * high - 1050.0f * low) / (high - low), 0, 0,
                                     { a, b, c, l, h }, source };
}

static unsigned board_adc_mv(const struct adc_calibration *cal, unsigned raw)
{
    bool high = cal->split > 0 && raw > cal->split;
    float slope = high ? cal->high_slope : cal->low_slope;
    float intercept = high ? cal->high_intercept : cal->low_intercept;
    /* The stock uses VFMA.F32. Keep the product wide until rounding the result to float. */
    float mv = (float)((double)raw * slope + intercept);
    return mv > 0 ? (uint16_t)(uint32_t)mv : 0;
}

enum {
    BOARD_ID_ENABLE = 0x4f, BOARD_ADC_BIT = 1 << 3, DCDC_CLOCK = 1 << 9,
    ADC_CHANNELS = 0x24, ADC_STATUS_MASK = 0x27, ADC_STATUS = 0x52, ADC_DATA = 0x59, ADC_START = 0x4f,
    ADC_MASK_STEP = 2, ADC_CHANNEL_STEP = 5, ADC_START_STEP = 6,
};

/* The stock's blocking conversion, with the shared PMU settings put back after each sample. */
static int board_adc_sample(unsigned mask, unsigned *raw)
{
    const uint32_t gpio_base = gpio(BOARD_ID_ENABLE);
    const uint32_t pin = bit(BOARD_ID_ENABLE);
    static const struct {
        uint8_t reg;
        uint16_t clear, set;
    } setup[] = {
        { 0x03, 0, 0x00f0 }, { 0x50, 0, 0x3000 },
        { ADC_STATUS_MASK, 0, BOARD_ADC_BIT }, { 0x1f, 0, 0x1000 }, { 0x23, 0xffff, 0x7a },
        { ADC_CHANNELS, 0, BOARD_ADC_BIT }, { ADC_START, 0, 0x20 },
    };
    uint16_t saved[sizeof setup / sizeof setup[0]], status;
    for (unsigned i = 0; i < sizeof setup / sizeof setup[0]; i++) {
        int error = io_pmu_read(setup[i].reg, &saved[i]);
        if (error)
            return error;
    }
    int error = io_pmu_read(ADC_STATUS, &status);
    if (error)
        return error;
    if ((saved[ADC_CHANNEL_STEP] & 0xff) || (saved[ADC_START_STEP] & 0x30) || (status & BOARD_ADC_BIT))
        return -EAGAIN;

    const bool output = IO_REG(gpio_base + 0x04) & pin, level = IO_REG(gpio_base) & pin;
    const bool clock_on = IO_REG(AON + 0x04) & DCDC_CLOCK;
    io_output(BOARD_ID_ENABLE, true);
    io_sleep_ms(50);
    io_delay_us(1000);                     /* the AP's VREF enable is a stub, its settling delay still runs */
    unsigned changed = 0;
    for (unsigned i = 0; i < sizeof setup / sizeof setup[0] && !error; i++) {
        if (i == ADC_MASK_STEP) {
            io_delay_us(200);              /* big bandgap before the DCDC clock */
            if (!clock_on)
                IO_REG(AON + 0x04) = DCDC_CLOCK;
        }
        changed = i + 1;                   /* restore even if a write completed without a reply */
        error = io_pmu_write(setup[i].reg, (saved[i] & ~setup[i].clear) | setup[i].set);
        if (!error && i == ADC_MASK_STEP)
            error = io_pmu_write(ADC_STATUS, BOARD_ADC_BIT);
    }
    if (!error) {
        io_delay_us(200);
        uint32_t start = IO_REG(CMU + 0x288), slow = IO_REG(AON + 0x50);
        do {
            error = io_pmu_read(ADC_STATUS, &status);
        } while (!error && !(status & BOARD_ADC_BIT) && IO_REG(CMU + 0x288) - start < 12000 &&
                 IO_REG(AON + 0x50) - slow < 35);
        if (!error && !(status & BOARD_ADC_BIT))
            error = -ETIMEDOUT;
        if (!error)
            error = io_pmu_write(ADC_STATUS, BOARD_ADC_BIT);
        if (!error) {
            error = io_pmu_read(ADC_DATA, &status);
            if (!error)
                *raw = status & mask;
        }
    }
    bool started = changed > ADC_START_STEP;
    while (changed) {
        unsigned i = --changed;
        int restore = io_pmu_write(setup[i].reg, saved[i]);
        if (!error)
            error = restore;
        if (i == ADC_MASK_STEP) {
            if (started) {
                uint16_t reset;
                int stop = io_pmu_read(0x1e, &reset);
                if (!stop) {
                    stop = io_pmu_write(0x1e, (reset & ~0xc00) | 0x800);
                    restore = io_pmu_write(0x1e, reset);
                    if (!stop)
                        stop = restore;
                }
                restore = io_pmu_write(ADC_STATUS, BOARD_ADC_BIT);
                if (!error)
                    error = stop ? stop : restore;
            }
            if (!clock_on)
                IO_REG(AON + 0x08) = DCDC_CLOCK;
        }
    }
    /* As adc_service_init and adc_service_read leave it: an output, low (the divider off). */
    (void)output;
    (void)level;
    io_output(BOARD_ID_ENABLE, false);
    return error;
}

#if defined(BSP_BTH) && BSP_BTH
static bool version_read, probes_done;

bool board_version_read(void) { return __atomic_load_n(&version_read, __ATOMIC_ACQUIRE); }
bool input_probes_done(void) { return __atomic_load_n(&probes_done, __ATOMIC_ACQUIRE); }
#endif

void board_version_init(void)
{
#if defined(BSP_BTH) && BSP_BTH
    __atomic_store_n(&version_read, false, __ATOMIC_RELEASE);
#endif
    int type = pmu_type(), raw = -1, mv = -1, error = -ENOTSUP;
    unsigned count = 0, raw_count = 0, raw_sum = 0, mv_sum = 0, measured_sum = 0;
    struct adc_calibration cal = { 0 };
    if (type >= 0) {
        unsigned bits = type == 7 ? 15 : 12;
        cal = board_adc_calibration(bits);
        for (unsigned i = 0; i < 2; i++) {
            unsigned sample = 0;
            error = board_adc_sample((1u << bits) - 1, &sample);
            if (!error) {
                unsigned voltage = board_adc_mv(&cal, sample);
                raw_sum += sample;
                raw_count++;
                measured_sum += voltage;
                if (voltage > 10) {        /* the ADC lower half drops samples at or below 10 mV */
                    mv_sum += voltage;
                    count++;
                }
            }
        }
    }
    if (raw_count) {
        raw = (int)(raw_sum / raw_count);
        mv = (int)(count ? mv_sum / count : measured_sum / raw_count);
    }
    hardware_version = count ? board_version_from_mv((unsigned)mv) : -1;
    io_log("board: ADC raw %d, %d mV, version %d (%s), samples %u/2, err %d, cal %c %04x %04x %04x %04x %04x\n",
           raw, mv, hardware_version, hardware_version < 0 ? "default" : "table", count, error,
           cal.source ? cal.source : '-', cal.fuse[0], cal.fuse[1], cal.fuse[2], cal.fuse[3], cal.fuse[4]);
#if defined(BSP_BTH) && BSP_BTH
    if (raw_count)
        __atomic_store_n(&version_read, true, __ATOMIC_RELEASE);
#endif
}

/* This chip's own correction of the supply, in steps: bits 0..4 = how much, bit 5 = down. At most 31 steps, 0.15 V. */
static int vsensor_trim(void)
{
    uint16_t word;
    int error = io_fuse(EFUSE_VSENSOR, &word), steps = word & 0x20 ? -(word & 0x1f) : word & 0x1f;      /* 0 after an error */
    io_log("input: sensor supply corrected by %d steps, fuse %04x, error %d\n", steps, word, error);
    return steps;
}

static int vsensor(bool on)
{
    uint16_t active, low;

    if (pmu_type() != 6)                 /* for type 7 the stock has no bits for this supply: it never switches it on */
        return -ENOTSUP;
    if (!on) {
        pmu_change(0x08, 0x1200, 0);
        io_delay_us(1000);
        return pmu_change(0x08, 0, 0x100);
    }
    static uint16_t target;
    if (!target)
        target = (uint16_t)(VSENSOR_3V3 + vsensor_trim());
    int error = io_pmu_read(0x85, &active);
    if (!error)
        error = io_pmu_read(0x86, &low);
    unsigned level = active & 0x1ff;
    while (!error && (level != target || (low & 0x1ff) != target)) {    /* up in steps of 10, down at once, like the stock */
        level = level + VSENSOR_STEP < target ? level + VSENSOR_STEP : target;
        low = target;
        error = pmu_change(0x85, 0x1ff, (uint16_t)level);               /* active */
        if (!error)
            error = pmu_change(0x86, 0x1ff, target);                    /* low power */
        if (!error)
            error = pmu_change(0x87, 0x1ff, (uint16_t)level);
    }
    if (!error)
        error = pmu_change(0x08, 0x100, 0);
    if (!error)
        error = pmu_change(0x08, 0, 0x3e00);
    io_sleep_ms(2);
    return error;
}

/* ================================================================= board wiring */

enum {
    PIN_FOLD = 0x00,          /* hall switch, high = folded */
    PIN_BUTTON = 0x01,        /* low = pressed; the stock pulls it down, so the board drives it high */
    PIN_CROWN_IRQ = 0x4e,     /* low = motion */
    PIN_CROWN_RESET = 0x51,   /* high = running */
    CROWN = 0x74, LIGHT = 0x48,
    BOOST_BUS = 2, BOOST = 0x75, BOOST_VOLTAGE = 2,
    FACTORY = 0x30ff2000, FACTORY_MAGIC = 0x0135011b,
};

static struct input_status status = { .lux = -1, .boost = -ENODEV };
static int8_t wheel_sign = 1;
static volatile uint32_t crown_irqs;

static void wake(void *arg)
{
    (void)arg;
    io_sem_post(IO_SEM_INPUT);
}

static void wake_once(void *arg)      /* level interrupts: quiet until the thread arms them again */
{
    io_irq_mask((unsigned)(uintptr_t)arg, true);
    io_sem_post(IO_SEM_INPUT);
}

/* ========================================================== crown rotation sensor */

enum { CROWN_BATCH_US = 20000, CROWN_READ_US = 17000, CROWN_LOG_MS = 1000, CROWN_LOG_LIMIT = 60 };

static struct {
    struct wheel wheel;
    uint64_t batch_us, sample_us, read_us, report_us;
    uint32_t irq_seen;
    int batch_x, report_x;
    uint8_t errors;
    bool retry, pending, published;
} rotation;

static struct {
    uint32_t since, reports;
    int x, y, error;
    uint8_t motion, lines, step_count;
    bool pending;
    char steps[CROWN_LOG_MS / WHEEL_COOLDOWN_MS + 3];  /* room for a batch that finished late */
} crown_log;

static void crown_irq(void *arg)
{
    crown_irqs++;
    wake(arg);
}

static int crown_get(unsigned reg, uint8_t *value)
{
    return io_i2c_read(status.crown_bus, CROWN, reg, value, 1, 0);
}

static int crown_set(unsigned reg, uint8_t value)
{
    return io_i2c_write(status.crown_bus, CROWN, reg, value);
}

static uint8_t crown_resolution(void)
{
    uint32_t value = IO_REG(FACTORY + 0x1ffc) == FACTORY_MAGIC
                         ? IO_REG(FACTORY + 0x140) >> 8 | IO_REG(FACTORY + 0x144) << 24 : 0;
    return value >= 1 && value <= 254 ? (uint8_t)value : 0x20;
}

static int crown_direction(void)
{
    /* Stock preference ID 0x24, in the newer valid copy of NOR user data. */
    const uint32_t secondary = 0x30fee000, primary = 0x30ff0000;
    const uint32_t magic = 0x013500c2, entry = 12 + 8 * 0x24;
    uint32_t sector = primary;
    if (IO_REG(secondary + 0x1ef4) == magic &&
        (IO_REG(primary + 0x1ef4) != magic || IO_REG(secondary + 0x1ef0) > IO_REG(primary + 0x1eec)))
        sector = secondary;
    /* Validate the user-data magic and the v4 preference header. */
    if (IO_REG(sector + 0x1ef4) == magic && IO_REG(sector) == 0x000407e9) {
        uint32_t totals = IO_REG(sector + 4), types = IO_REG(sector + 8);
        uint32_t used = totals & 0xffff, integers = types & 0xffff, strings = types >> 16;
        uint32_t record = IO_REG(sector + entry);
        if (used <= 500 && integers <= 300 && strings <= 200 && used >= integers + strings &&
            (record & 0xff) && (record >> 16) == 0x24)
            return IO_REG(sector + entry + 4) == 0 ? -1 : 1;
    }
    return 1;                /* no stored preference: the stock's default 1, positive X is next (getCrownDirection 0x106e1818) */
}

static bool crown_known_id(uint8_t id)
{
    return id == 0xa1 || id == 0xb1 || id == 0xc1;
}

#if defined(BSP_BTH) && BSP_BTH
enum { INPUT_I2C_BUSES = 1 };
#else
enum { INPUT_I2C_BUSES = 2 };
#endif

/* On bus 0 or 1, depending on the board revision. */
static int crown_find(uint8_t *id)
{
    for (status.crown_bus = 0; status.crown_bus < INPUT_I2C_BUSES; status.crown_bus++)
        for (int i = 0; i < 3; i++)
            if (crown_get(0x1b, id) == 0 && crown_known_id(*id))
                return 0;
    status.crown_bus = 0;
    return -ENODEV;
}

struct crown_config {
    uint8_t config, mode, resolution, bank, wanted, readback;
};

static int crown_config_read(unsigned reg, uint8_t *value, struct crown_config *cfg, unsigned bit)
{
    int error = crown_get(reg, value);
    if (!error)
        cfg->readback |= bit;
    return error;
}

static int crown_clear(void)
{
    uint8_t state;
    int first = crown_get(0x02, &state);
    int second = crown_get(0x02, &state);
    return first ? first : second;
}

/* The newer stock retries the full setup and checks the live configuration before accepting it. */
static int crown_configure(struct crown_config *cfg)
{
    uint8_t value, check[2];

    if (crown_set(0x09, 0xa5) || crown_get(0x06, &value) || crown_set(0x06, value | 0x80))   /* unlock, reset */
        return -EIO;
    io_sleep_ms(10);
    if (crown_set(0x09, 0x5a) || crown_set(0x3c, 0xac) || crown_set(0x09, 0xa5) || crown_set(0x6d, 0x39) ||
        crown_get(0x00, &check[0]) || crown_get(0x01, &check[1]))
        return -EIO;
    if (check[0] != 0x58 || check[1] != 0x5b)
        return -ENODEV;
    if (crown_config_read(0x06, &cfg->config, cfg, 1) || (cfg->config & 0x88))
        return -EIO;
    static const uint8_t table[][2] = {
        { 0x19, 0x04 }, { 0x3e, 0x73 }, { 0x48, 0x2f }, { 0x1f, 0xfe }, { 0x73, 0x08 },
        { 0x68, 0x67 }, { 0x7d, 0x60 }, { 0x60, 0x00 }, { 0x0d, 0x20 },
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (crown_set(table[i][0], table[i][1]))
            return -EIO;
    if (crown_set(0x0e, cfg->wanted) ||
        crown_config_read(0x0e, &cfg->resolution, cfg, 4) || cfg->resolution != cfg->wanted ||
        crown_config_read(0x19, &cfg->bank, cfg, 8) || cfg->bank != 0x04 ||
        crown_config_read(0x0d, &cfg->mode, cfg, 2) || cfg->mode != 0x20)
        return -EIO;
    return crown_clear();
}

static int crown_setup(struct crown_config *cfg)
{
    uint8_t id;
    uint8_t resolution = crown_resolution();
    *cfg = (struct crown_config){ .wanted = resolution };
    int error = crown_find(&id);
    if (error)
        return error;
    status.crown_id = id;
    if (crown_get(0x1b, &id) || !crown_known_id(id))
        return -EIO;
    status.crown_id = id;
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        *cfg = (struct crown_config){ .wanted = resolution };
        error = crown_configure(cfg);
        if (!error)
            break;
        if (attempt < 2)
            io_sleep_ms(10);
    }
    return error;
}

static void crown_hard_reset(void)
{
    status.crown_resets++;
    vsensor(false);
    io_sleep_ms(2);
    io_write(PIN_CROWN_RESET, false);
    io_sleep_ms(150);
    io_write(PIN_CROWN_RESET, true);
    io_sleep_ms(3);
    status.vsensor = vsensor(true) == 0;
    io_sleep_ms(3);
}

/* At every start, as 1.0.7.22 and 1.0.7.15 do it first thing in board_late_initialize (0x10925628), before any I2C bus is opened: both
 * lines of bus 0 and the sensor's reset low for 150 ms, the reset high, 150 ms, then the lines back to the bus. 1.0.4.12 only set
 * the reset high. LIKELY a fix: a sensor that a warm restart left hanging, or that holds the bus, starts clean, and nothing feeds it
 * through the lines meanwhile (1.0.7.22 also drives them low before it switches off). The battery gauges share the bus: its lock. */
static void crown_start_reset(void)
{
    const uint8_t *pins = i2c_bus[0].pins;

    io_lock(IO_LOCK_I2C0);
    io_write(pins[0], false);
    io_write(pins[1], false);
    io_write(PIN_CROWN_RESET, false);
    for (int i = 0; i < 2; i++) {
        io_pad(pins[i], 0, IO_NONE);
        io_output(pins[i], false);
    }
    io_pad(PIN_CROWN_RESET, 0, IO_NONE);
    io_output(PIN_CROWN_RESET, false);
    io_sleep_ms(150);
    io_write(PIN_CROWN_RESET, true);
    io_sleep_ms(150);
    i2c_pads(0);
    i2c_ready[0] = false;                   /* the controller is set up again at its next use */
    io_unlock(IO_LOCK_I2C0);
}

/* 1.0.7.22 before it switches off (pmu_sys_ctrl 0x112c90, at 0x112fa2..0x112fb2): the sensor supply off (0x112c3c), then both lines of
 * I2C bus 0 low as GPIO outputs (0x106b50), so that nothing feeds the crown sensor through them. The caller holds the interrupts, so
 * nothing here may wait for a mutex, and no thread can open the bus again afterwards. Locks that are not free cost 5 ms each. */
int input_power_off(void)
{
    uint32_t state = io_irq_save();
    int error = 0;

    /* The type as read at the start. 1.0.7.22 does this for types 4 to 7. 4 and 5 take another frame, which we cannot send; for 7
       its table has no bits for this supply, so we never switched it on and do not know what bit 8 of 0x08 is there. */
    if ((pmu_id[0] ? pmu_id[0] >> 4 == 0x18f && pmu_id[1] == 0x0650 : pmu_type() == 6)) {
        error = pmu_change(0x08, 0x1a00, 0x2400);                       /* pmu_module_config(13 "vsensor", 1, 0, 1, 0), its bits */
        io_delay_us(1000);
        int second = pmu_change(0x08, 0, 0x100);
        error = error ? error : second;
        io_delay_us(2075);                                              /* 0x22 ticks of the slow counter */
        status.vsensor = false;
    }
    for (int i = 0; i < 2; i++) {
        io_pad(i2c_bus[0].pins[i], 0, IO_NONE);
        io_output(i2c_bus[0].pins[i], false);
    }
    i2c_ready[0] = false;
    io_irq_restore(state);
    return error;
}

static int sign12(unsigned value)
{
    return value & 0x800 ? (int)value - 0x1000 : (int)value;
}

static void crown_log_activity(uint32_t now)
{
    if (!crown_log.pending && crown_log.lines < CROWN_LOG_LIMIT) {
        crown_log.pending = true;
        crown_log.since = now;
    }
}

static void crown_log_flush(uint32_t now)
{
    if (!crown_log.pending || now - crown_log.since < CROWN_LOG_MS)
        return;
    io_log("crown: irq=%lu pin=%u st=%02x n=%lu xy=%d/%d sum=%ld acc=%d steps=%s err=%d\n",
           (unsigned long)crown_irqs, io_read(PIN_CROWN_IRQ), crown_log.motion,
           (unsigned long)crown_log.reports, crown_log.x, crown_log.y, (long)status.counts,
           rotation.wheel.sum, crown_log.step_count ? crown_log.steps : ".", crown_log.error);
    crown_log.pending = false;
    crown_log.lines++;
    crown_log.reports = 0;
    crown_log.x = crown_log.y = crown_log.error = crown_log.motion = crown_log.step_count = 0;
}

/* Stock 1.0.7.22 sums a 20 ms batch before the UI applies its noise filter. */
static void crown_sample(uint64_t now)
{
    uint64_t due = rotation.batch_us + CROWN_BATCH_US;
    if (rotation.pending && now >= due) {
        if (!rotation.published && rotation.read_us < due) {
            uint64_t elapsed = due - rotation.read_us;
            rotation.read_us += (elapsed + CROWN_READ_US - 1) / CROWN_READ_US * CROWN_READ_US;
        }
        rotation.pending = false;
        rotation.published = true;
        rotation.report_x += rotation.batch_x;
        rotation.report_us = rotation.sample_us;
    }
    if (!rotation.published || now < rotation.read_us)
        return;

    /* Read all published batches together at the 17 ms input poll. Skip empty polls while idle. */
    rotation.read_us = now + CROWN_READ_US - (now - rotation.read_us) % CROWN_READ_US;
    rotation.published = false;
    int step = wheel_motion(&rotation.wheel, rotation.report_us, rotation.report_x, wheel_sign);
    rotation.report_x = 0;
    if (!step)
        return;
    bool posted = input_post(INPUT_WHEEL, step);
    uint32_t ms = io_ms();
    crown_log_flush(ms);
    crown_log_activity(ms);
    if (crown_log.pending && crown_log.step_count < sizeof crown_log.steps - 1) {
        crown_log.steps[crown_log.step_count++] = posted ? (step > 0 ? '+' : '-') : (step > 0 ? 'F' : 'B');
        crown_log.steps[crown_log.step_count] = '\0';
    }
}

static int crown_motion_read(unsigned reg, uint8_t *value)
{
    int error = crown_get(reg, value);
    if (!error)
        return 0;
#if !defined(BSP_BTH) || !BSP_BTH
    if (status.crown_bus == 1) {
        io_lock(IO_LOCK_I2C1);
        i2c_pads(1);
        io_unlock(IO_LOCK_I2C1);
    }
#endif
    return crown_get(reg, value);
}

/* Drain reports indicated by status bit 7. A full batch of reads asks the thread to come back. */
static int crown_drain(void)
{
    uint8_t state, high, low[2];
    for (int i = 0; i < 32; i++) {
        int error = crown_motion_read(0x02, &state);
        if (error)
            return error;
        if ((state & 0x80) || !crown_log.reports)
            crown_log.motion = state;
        if (!(state & 0x80)) {
            return crown_clear();
        }
        error = crown_motion_read(0x12, &high);
        if (!error)
            error = io_i2c_read(status.crown_bus, CROWN, 0x03, low, sizeof low, 0);
        if (error)
            return error;
        int x = sign12((unsigned)(high & 0xf0) << 4 | low[0]);
        int y = sign12((unsigned)(high & 0x0f) << 8 | low[1]);
        uint64_t sample = crown_us();
        uint32_t now = io_ms();
        crown_sample(sample);
        crown_log_flush(now);
        crown_log_activity(now);
        if (crown_log.pending) {
            crown_log.motion = state;
            crown_log.reports++;
            crown_log.x = x;
            crown_log.y = y;
        }
        status.counts = (int32_t)((uint32_t)status.counts + (uint32_t)x);
        if (!rotation.pending) {
            rotation.pending = true;
            rotation.batch_us = sample;
            rotation.batch_x = 0;
        }
        rotation.sample_us = sample;
        rotation.batch_x += x;
        if (x == 0x7ff || x == -0x7ff || y == 0x7ff || y == -0x7ff) {
            error = crown_clear();
            if (error)
                return error;
        }
    }
    return 1;
}

void input_wheel_direction(int sign)
{
    wheel_sign = sign < 0 ? -1 : 1;
}

/* =================================================================== light sensor */

static int light_setup(void)
{
    static const uint8_t table[][2] = {
        { 0x6d, 0x0a }, { 0x6e, 0x00 }, { 0x6f, 0x0f }, { 0x07, 0x00 }, { 0x08, 0x00 }, { 0x6a, 0xc0 }, { 0x6c, 0x08 },
        { 0xa4, 0x07 }, { 0x17, 0xaa }, { 0x6b, 0x00 }, { 0xa1, 0x03 }, { 0x3d, 0x00 }, { 0x00, 0x02 },
    };
    uint8_t id = 0;
    unsigned bus = status.light_bus;

    io_i2c_write(bus, LIGHT, 0x80, 0x01);                   /* soft reset */
    io_sleep_ms(5);
    int error = io_i2c_read(bus, LIGHT, 0x3e, &id, 1, 0);
    if (!error && id != 0xe6)
        error = -ENODEV;
    for (size_t i = 0; i < sizeof table / sizeof table[0] && !error; i++)
        error = io_i2c_write(bus, LIGHT, table[i][0], table[i][1]);
    return error;
}

static void light_probe(void)
{
    for (unsigned bus = 0; bus < INPUT_I2C_BUSES && !status.light; bus++) {
        uint8_t id = 0;
        status.light = io_i2c_read(bus, LIGHT, 0x3e, &id, 1, 0) == 0 && id == 0xe6;
        status.light_bus = (uint8_t)bus;
    }
}

static int light_read(float *lux)
{
    uint8_t ready, data[5];
    int error = io_i2c_read(status.light_bus, LIGHT, 0x10, &ready, 1, 0);
    if (error)
        return error;
    if (!(ready & 0x80))
        return -EAGAIN;
    error = io_i2c_read(status.light_bus, LIGHT, 0x13, data, sizeof data, 0);
    if (!error)
        *lux = light_lux(data);
    return error;
}

/* ===================================================================== brightness */

static struct brightness_auto brightness = { .index = 14 };     /* 14 = level 127, the stock's default */
static struct {
    volatile bool on, changed;
    bool running;
    uint32_t read_ms, ramp_ms, check_ms;
} screen;

int brightness_set_manual(unsigned index)
{
    if (index < 1 || index > 17)
        return -EINVAL;
    io_lock(IO_LOCK_BRIGHTNESS);
    brightness_auto_manual(&brightness, index);
    io_unlock(IO_LOCK_BRIGHTNESS);
    wake(NULL);
    return 0;
}

void brightness_set_auto(void)
{
    io_lock(IO_LOCK_BRIGHTNESS);
    brightness_auto_release(&brightness);
    io_unlock(IO_LOCK_BRIGHTNESS);
    wake(NULL);
}

bool brightness_is_auto(void)
{
    return !brightness.manual;
}

unsigned brightness_index(void)
{
    return brightness.manual ? brightness.manual_index : brightness.index;
}

void brightness_screen(bool on)
{
    screen.on = on;
    screen.changed = true;
    wake(NULL);
}

/* Returns the time until it wants to run again. */
static int brightness_run(uint32_t now)
{
    if (screen.changed) {
        screen.changed = false;
        if (status.light && screen.on) {
            io_lock(IO_LOCK_BRIGHTNESS);
            brightness_auto_wake(&brightness);
            io_unlock(IO_LOCK_BRIGHTNESS);
            screen.running = light_setup() == 0;
            screen.read_ms = now;
        } else if (screen.running) {
            io_i2c_write(status.light_bus, LIGHT, 0x00, 0x00);      /* sensor off with the screen */
            screen.running = false;
        }
        screen.ramp_ms = now - RAMP_MS;
        screen.check_ms = now;
    }
    if (!screen.on)
        return -1;
    if (screen.running && now - screen.read_ms >= (brightness.have_scene ? LIGHT_PERIOD_MS : 50)) {
        float lux;
        screen.read_ms = now;
        if (light_read(&lux) == 0) {
            status.lux = lux;
            io_lock(IO_LOCK_BRIGHTNESS);
            brightness_auto_light(&brightness, now, lux);
            io_unlock(IO_LOCK_BRIGHTNESS);
        }
    }
    if (now - screen.check_ms >= 1000) {
        screen.check_ms = now;
        display_check();
    }
    io_lock(IO_LOCK_BRIGHTNESS);
    unsigned target = display_index_level(brightness_auto_tick(&brightness, now));
    io_unlock(IO_LOCK_BRIGHTNESS);
    unsigned level = display_level();
    if (level != target && now - screen.ramp_ms >= RAMP_MS) {
        screen.ramp_ms = now;
        display_brightness(display_ramp(level, target));
    }
    if (level != target)
        return RAMP_MS;

    /* Until the next thing that is due. All of it was handled above if it was overdue, so no difference is below 1.
       A step set by hand and the screen wake the thread. */
    uint32_t wait = 1000 - (now - screen.check_ms);
    if (screen.running) {
        uint32_t light = (brightness.have_scene ? LIGHT_PERIOD_MS : 50) - (now - screen.read_ms);
        if (light < wait)
            wait = light;
        if (brightness.pending && LIGHT_SETTLE_MS - (now - brightness.pending_ms) < wait)
            wait = LIGHT_SETTLE_MS - (now - brightness.pending_ms);
    }
    return (int)wait;
}

/* ================================================================ events and thread */

static struct input_event queue[32];
static volatile unsigned queue_in, queue_out;

bool input_post(enum input_type type, int value)
{
    uint32_t now = io_ms(), state = io_irq_save();
    bool room = queue_in - queue_out < sizeof queue / sizeof queue[0];
    if (room)
        queue[queue_in++ % 32] = (struct input_event){ (uint8_t)type, (int8_t)value, now };
    else
        status.lost_events++;
    io_irq_restore(state);
    if (room)
        io_sem_post(IO_SEM_EVENT);
    return room;
}

#if defined(BSP_BTH) && BSP_BTH
void input_head_event(bool up)
{
    input_post(up ? INPUT_HEAD_UP : INPUT_HEAD_DOWN, up ? 1 : 0);
}
#endif

int input_read(struct input_event *event, int timeout_ms)
{
    while (queue_in == queue_out)
        if (io_sem_wait(IO_SEM_EVENT, timeout_ms))
            return -ETIMEDOUT;
    *event = queue[queue_out % 32];
    queue_out++;
    return 0;
}

static void emit(void *arg, enum input_type type, int value)
{
    (void)arg;
    input_post(type, value);
}

enum { KEY_POLL_MS = 40, BUTTON_MS = 10, FOLD_STABLE_MS = 164, ERROR_LIMIT = 5 };

static volatile bool key_interrupts, key_active;

void input_power_key_interrupts(void)
{
    if (pmu_type() < 0)
        return;
    io_pmu_write(0x5e, 0x0c00);             /* forget old ones */
    pmu_change(0x44, 0, 0x18);              /* press and release */
    key_interrupts = true;
}

void input_power_key_irq(void)
{
    io_pmu_write(0x5e, 0x0c00);
    key_active = true;
    io_sem_post(IO_SEM_INPUT);
}

static bool key_pressed(void)
{
    uint16_t value;
    return pmu_id[0] >> 4 == 0x18f && io_pmu_read(0x5e, &value) == 0 && (value & 0x200);
}

static struct {
    struct button button;
    uint32_t key_ms, fold_ms;
    bool key, ignore, fold_raw, fold_known;
} in;

static int crown_service(uint32_t now, int sleep)
{
    /* An edge can be latched even if the pin is high by the time the thread runs. */
    uint32_t irqs = crown_irqs;
    bool edge = irqs != rotation.irq_seen;
    rotation.irq_seen = irqs;
    crown_log_flush(now);

    if (status.crown && (edge || rotation.retry || !io_read(PIN_CROWN_IRQ))) {
        if (edge)
            crown_log_activity(now);
        int result = crown_drain();
        rotation.retry = result != 0;
        if (result >= 0) {
            rotation.errors = 0;
        } else {
            crown_log_activity(io_ms());
            crown_log.error = result;
            if (++rotation.errors >= ERROR_LIMIT) {
                struct crown_config cfg = {0};
                rotation.errors = 0;
                rotation.pending = rotation.retry = false;
                crown_hard_reset();
                status.crown = crown_setup(&cfg) == 0;
            }
        }
        if (status.crown && (rotation.retry || !io_read(PIN_CROWN_IRQ)) &&
            (sleep < 0 || sleep > BUTTON_MS))
            sleep = BUTTON_MS;
    }

    if (rotation.pending || rotation.published) {
        uint64_t sample = crown_us();
        crown_sample(sample);
        if (rotation.pending) {
            int wait = (rotation.batch_us + CROWN_BATCH_US - sample + 999) / 1000;
            if (sleep < 0 || sleep > wait)
                sleep = wait;
        }
        if (rotation.published) {
            int wait = (rotation.read_us - sample + 999) / 1000;
            if (sleep < 0 || sleep > wait)
                sleep = wait;
        }
    }
    now = io_ms();
    crown_log_flush(now);
    if (crown_log.pending) {
        int wait = CROWN_LOG_MS - (int)(now - crown_log.since);
        if (sleep < 0 || sleep > wait)
            sleep = wait;
    }
    return sleep;
}

/* One pass of the input thread. Returns how long it may sleep, in ms; < 0 = until an interrupt. */
int input_pass(void)
{
    uint32_t now = io_ms();
    int sleep = crown_service(now, brightness_run(now));

    now = io_ms();
    if (!key_interrupts || key_active || in.key) {
        if (now - in.key_ms >= (button_busy(&in.button) ? BUTTON_MS : KEY_POLL_MS) || key_active) {
            in.key_ms = now;
            in.key = key_pressed();
            key_active = false;
        }
    }
    bool pin = !io_read(PIN_BUTTON);
    bool pressed = pin || in.key;
    if (in.ignore)                           /* held since before the start: this press switched us on */
        in.ignore = pressed;
    else
        button_sample(&in.button, now, pressed, emit, NULL);
    status.pressed = in.button.down;
    if (button_busy(&in.button) || in.ignore) {
        if (sleep < 0 || sleep > BUTTON_MS)
            sleep = BUTTON_MS;
    } else {
        if (!pin)
            io_irq_mask(PIN_BUTTON, false);  /* level interrupt: armed only while the button is up */
        if (!key_interrupts && (sleep < 0 || sleep > KEY_POLL_MS))
            sleep = KEY_POLL_MS;
    }

    bool fold = io_read(PIN_FOLD);
    if (fold != in.fold_raw) {
        in.fold_raw = fold;
        in.fold_ms = now;
    }
    if (fold != status.folded || !in.fold_known) {
        if (now - in.fold_ms >= FOLD_STABLE_MS) {
            in.fold_known = true;
            status.folded = fold;
            input_post(INPUT_FOLD, fold);
            io_irq_attach(PIN_FOLD, fold ? IO_LOW : IO_HIGH, wake_once, (void *)(uintptr_t)PIN_FOLD);
        } else if (sleep < 0 || sleep > BUTTON_MS) {
            sleep = BUTTON_MS;
        }
    } else {
        io_irq_mask(PIN_FOLD, false);
    }
    return sleep;
}

int input_start_hardware(void)
{
#if defined(BSP_BTH) && BSP_BTH
    __atomic_store_n(&probes_done, false, __ATOMIC_RELEASE);
#endif
    crown_start_reset();
    status.vsensor = vsensor(true) == 0;

    io_pad(PIN_BUTTON, 0, IO_DOWN);
    io_input(PIN_BUTTON);
    io_pad(PIN_FOLD, 0, IO_NONE);
    io_input(PIN_FOLD);
    in.fold_raw = io_read(PIN_FOLD);
    in.fold_ms = io_ms();

    struct crown_config cfg = {0};
    int crown_error = crown_setup(&cfg);
    for (int i = 0; i < 2 && crown_error; i++) {
        crown_hard_reset();
        crown_error = crown_setup(&cfg);
    }
    status.crown = crown_error == 0;
    light_probe();

    wheel_sign = crown_direction();
    rotation.read_us = crown_us() + CROWN_READ_US;
    if (status.crown)
        crown_error = io_irq_attach(PIN_CROWN_IRQ, IO_FALLING, crown_irq, NULL);
    io_log("crown: cfg 06/0d/0e/19=%02x/%02x/%02x/%02x read=%x want=%02x pin=%u mux=%x dir=%u rc=%d\n",
           cfg.config, cfg.mode, cfg.resolution, cfg.bank, cfg.readback, cfg.wanted, io_read(PIN_CROWN_IRQ),
           (unsigned)(IO_REG(IOMUX + 0x4c) >> 24 & 15),
           (IO_REG(gpio(PIN_CROWN_IRQ) + 0x04) & bit(PIN_CROWN_IRQ)) != 0, crown_error);
    in.ignore = !io_read(PIN_BUTTON) || key_pressed();
    io_irq_attach(PIN_BUTTON, IO_LOW, wake_once, (void *)(uintptr_t)PIN_BUTTON);
#if defined(BSP_BTH) && BSP_BTH
    __atomic_store_n(&probes_done, true, __ATOMIC_RELEASE);
#endif
    return 0;
}

void input_probe_boost(void)
{
    uint8_t boost = 0;
    struct io_i2c_fault fault;
    int error = io_i2c_byte(BOOST_BUS, BOOST, BOOST_VOLTAGE, &boost, false, &fault); /* only read, see input.h */
    status.boost = (int16_t)(error ? error : boost);
    if (error)
        io_log("sc8315: R 02 err %d val %02x st %02lx raw %04lx abrt %08lx\n", error, boost,
               (unsigned long)fault.status, (unsigned long)fault.raw, (unsigned long)fault.abort);
    else
        io_log("sc8315: 02=%02x\n", boost);
}

void input_status(struct input_status *out)
{
    uint32_t state = io_irq_save();
    status.i2c_errors = i2c_errors;
    status.lock_misses = lock_misses;
    *out = status;
    io_irq_restore(state);
}

/* =================================================================== NuttX glue */

#ifndef BSP_TEST

#include <nuttx/config.h>
#include <nuttx/arch.h>
#include <nuttx/clock.h>
#include <nuttx/irq.h>
#include <nuttx/kthread.h>
#include <nuttx/mutex.h>
#include <nuttx/semaphore.h>
#include <nuttx/signal.h>

#include <stdarg.h>
#include <syslog.h>

enum { NVIC_FIRST = 16, PRIORITY = 0xa0 };

static mutex_t locks[IO_LOCKS] = { [0 ... IO_LOCKS - 1] = NXMUTEX_INITIALIZER };
static sem_t sems[IO_SEMS] = { SEM_INITIALIZER(0), SEM_INITIALIZER(0), SEM_INITIALIZER(0) };

void io_lock(enum io_lock lock) { nxmutex_lock(&locks[lock]); }
void io_unlock(enum io_lock lock) { nxmutex_unlock(&locks[lock]); }
uint32_t io_irq_save(void) { return up_irq_save(); }
void io_irq_restore(uint32_t state) { up_irq_restore(state); }

int io_sem_wait(enum io_sem sem, int timeout_ms)
{
    if (timeout_ms < 0)
        return nxsem_wait_uninterruptible(&sems[sem]);
    return nxsem_tickwait_uninterruptible(&sems[sem], MSEC2TICK(timeout_ms) + 1) ? -ETIMEDOUT : 0;
}

void io_sem_post(enum io_sem sem)
{
    int value;
    if (sem == IO_SEM_EVENT || nxsem_get_value(&sems[sem], &value) < 0 || value < 1)   /* the others only wake */
        nxsem_post(&sems[sem]);
}

void io_sem_drain(enum io_sem sem)
{
    while (nxsem_trywait(&sems[sem]) == 0) { }
}

void io_sleep_ms(uint32_t ms)
{
    if (ms)
        nxsig_usleep(ms * 1000);
}

static int dispatch(int irq, void *context, void *arg)
{
    (void)irq;
    (void)context;
    ((void (*)(void))arg)();
    return 0;
}

void io_nvic_attach(unsigned line, void (*handler)(void))
{
    irq_attach(NVIC_FIRST + (int)line, dispatch, (void *)handler);
#ifdef CONFIG_ARCH_IRQPRIO
    up_prioritize_irq(NVIC_FIRST + (int)line, PRIORITY);
#endif
    up_enable_irq(NVIC_FIRST + (int)line);
}

void io_log(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsyslog(LOG_INFO, format, args);
    va_end(args);
}

static int input_thread(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    for (;;)
        io_sem_wait(IO_SEM_INPUT, input_pass());
    return 0;
}

int input_init(void)
{
    static bool started;
    if (started)
        return 0;
    started = true;
    int error = input_start_hardware();
    io_log("input: crown %s (id %02x, i2c%u), light %s (i2c%u), vsensor %s, pmu %04x/%04x, locks missed %lu\n",
           status.crown ? "ok" : "MISSING", status.crown_id, status.crown_bus, status.light ? "ok" : "MISSING", status.light_bus,
           status.vsensor ? "on" : "NOT DRIVEN", pmu_id[0], pmu_id[1], (unsigned long)lock_misses);
    if (!error) {
        int pid = kthread_create("bsp_input", 120, 3072, input_thread, NULL);
        error = pid < 0 ? pid : 0;
    }
    return error;
}

#endif
