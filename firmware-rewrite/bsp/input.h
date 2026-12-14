/* Crown, button, fold sensor, light sensor and automatic brightness of the RayNeo iO,
 * and the pad / GPIO / I2C helpers that the display shares with them.
 *
 * Study with the stock function behind every step: docs/hw/input.md.
 */
#ifndef BSP_INPUT_H
#define BSP_INPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ events */

enum input_type {
    INPUT_WHEEL = 1,   /* value +1 = forward (next), -1 = back; at least 120 ms between steps */
    INPUT_PRESS,       /* button down, debounced */
    INPUT_RELEASE,     /* button up, debounced */
    INPUT_CLICK,       /* value = number of clicks, 400 ms after the last release; not sent after a hold */
    INPUT_HOLD,        /* value = 1, 3, 5, 8 seconds, once each while the button stays down */
    INPUT_FOLD,        /* value 1 = temple folded, 0 = open; sent once at start */
    /* Sensors that the stock reads on the Bluetooth host processor. */
    INPUT_WEAR,        /* value 1 = on the head; nobody sends it yet */
    INPUT_HEAD_UP,     /* raise to wake, from motion.c through input_post() */
#if defined(BSP_BTH) && BSP_BTH
    INPUT_HEAD_DOWN,
#endif
};

struct input_event {
    uint8_t type;      /* enum input_type */
    int8_t value;
    uint32_t time_ms;  /* io_ms() */
};

/* Starts the pads, the crown sensor, the light sensor and the input thread. Returns 0 when the button
 * works; a missing crown or light sensor is reported by input_status(), not as a failure. */
int input_init(void);

/* Next event. timeout_ms < 0 waits for ever. Returns 0, or -ETIMEDOUT. One reader. */
int input_read(struct input_event *event, int timeout_ms);

/* For the owners of other event sources. Safe in an interrupt. False when the queue is full. */
bool input_post(enum input_type type, int value);
#if BSP_BTH
/* Head up / head down from the Bluetooth-host core's neck endpoint, which owns the motion sensor under --bth (motion.c is not
 * started then): INPUT_HEAD_UP as motion.c's raise to wake, INPUT_HEAD_DOWN which the UI ignores. */
void input_head_event(bool up);
/* For board_ready_for_bth(): the board version has been read, and crown and light have been probed (on bus 0). */
bool board_version_read(void);
bool input_probes_done(void);
/* For board_bth_stopped(): give the pad lock back if the stopped core left it taken. */
void input_pad_lock_after_bth(void);
#endif

struct input_status {
    bool crown;         /* rotation sensor answered with a known ID */
    bool light;         /* light sensor answered with its ID */
    bool vsensor;       /* the PMU is of a known type and the 3.3 V sensor supply is on */
    bool pressed, folded;
    uint8_t crown_id, crown_bus;
    uint8_t light_bus;  /* 0 or 1 */
    uint32_t crown_resets, i2c_errors, lost_events;
    float lux;          /* last reading, < 0 before the first one */
    int32_t counts;     /* signed sum of all raw X counts since the start, before noise, steps and direction */
    int16_t boost;      /* register 2 of the SC8315 converter as found at the start, 2850 + 50 * boost mV; < 0: no answer. The stock
                           writes 0x0c = 3450 mV at every start, we write nothing: what it feeds is not known */
    uint32_t lock_misses;   /* a hardware lock shared with the other processors was not free for 5 ms */
};
void input_status(struct input_status *out);
/* Read SC8315 register 2 once at boot, after the first display start (if built). */
void input_probe_boost(void);

/* Read BOARD_ID once during board startup, before the display and PMU interrupt users. */
void board_version_init(void);
int board_version(void);
int board_version_from_mv(unsigned mv);

/* Crown sense: +1 = the stock's default, -1 = reversed. */
void input_wheel_direction(int sign);

/* The key that the PMU sees (the one that also switches the glasses on) counts as the same button. Its
 * interrupt is line 23, shared with the calendar, the charger and the ADC, so the owner of that line calls
 * input_power_key_interrupts() once and input_power_key_irq() from its handler when register 0x5e bits
 * 10..11 are set. Until then the key is polled every 40 ms. */
void input_power_key_interrupts(void);
void input_power_key_irq(void);

/* Before the glasses switch off, as 1.0.7.22 does: sensor supply off, both lines of I2C bus 0 low. Called with the interrupts held, from
 * the switch-off only: afterwards the crown and the light sensor do not work. Always ends; 0 or the first error of the PMU. */
int input_power_off(void);

/* Seconds (1..60) the button must be held until the PMU resets the glasses without any help from the
 * processor; 0 switches it off. The stock uses 10, and 40 while an update is received or installed. */
int input_hold_reset(unsigned seconds);

/* -------------------------------------------------------------- brightness */

/* Automatic brightness runs in the input thread while the screen is on. A level set by hand stays until
 * brightness_set_auto(), also over any number of screen off / on. (The stock drops it.) Both calls may be
 * made while the screen is off. Index 1..17, the stock's steps. */
int brightness_set_manual(unsigned index);
void brightness_set_auto(void);
bool brightness_is_auto(void);
unsigned brightness_index(void);
/* Tells the light sensor and the ramp that the panel was switched; called by display.c. */
void brightness_screen(bool on);

/* ------------------------------------------------ pure logic (host tests) */

struct button {
    bool raw, down, held, sequence;
    uint8_t clicks, holds;
    uint32_t raw_since, down_since, up_since;
};
/* Feed the pin every 5..20 ms while button_busy(), and once on an interrupt. Calls emit() 0..n times. */
typedef void (*button_emit)(void *arg, enum input_type type, int value);
void button_sample(struct button *b, uint32_t now_ms, bool pressed, button_emit emit, void *arg);
bool button_busy(const struct button *b);

struct wheel {
    int sum;
    int8_t direction;
    bool seen;
    uint64_t last_us, step_us;
};
/* One UI sample (sum of signed X counts, last report's timestamp). Sign maps positive X to a step. */
int wheel_motion(struct wheel *w, uint64_t now_us, int counts, int sign);

struct brightness_auto {
    bool manual, have_scene, pending;
    uint8_t manual_index, index;   /* index = the step to show now */
    uint8_t scene, next_scene;     /* scene behind index; scene waiting for its second to pass */
    uint8_t filtered, candidate, same;
    uint32_t pending_ms;
};
void brightness_auto_init(struct brightness_auto *b, unsigned index);
/* First reading after the screen came on: applied at once. */
void brightness_auto_wake(struct brightness_auto *b);
void brightness_auto_light(struct brightness_auto *b, uint32_t now_ms, float lux);
/* Call often; returns the step to show. */
unsigned brightness_auto_tick(struct brightness_auto *b, uint32_t now_ms);
void brightness_auto_manual(struct brightness_auto *b, unsigned index);
void brightness_auto_release(struct brightness_auto *b);
unsigned brightness_scene(float lux);
/* Lux from the first four data bytes of the light sensor (registers 0x13..0x16). */
float light_lux(const uint8_t data[4]);

/* The two halves of input_init(), for the tests. */
int input_start_hardware(void);
int input_pass(void);

/* ------------------------------------------- pads, GPIO, I2C, time, locks */

enum io_pull { IO_NONE, IO_UP, IO_DOWN };
enum io_irq { IO_RISING, IO_FALLING, IO_HIGH, IO_LOW };

/* pin = bank * 32 + bit, as in the stock. function 0 = GPIO. */
void io_pad(unsigned pin, unsigned function, enum io_pull pull);
void io_pad_drive(unsigned pin, unsigned strength);
void io_output(unsigned pin, bool level);   /* level first, then direction */
void io_input(unsigned pin);
void io_write(unsigned pin, bool level);
bool io_read(unsigned pin);

/* One dispatcher for the shared GPIO interrupt. The handler runs in interrupt context; a level interrupt
 * must be masked by its handler. */
typedef void (*io_handler)(void *arg);
int io_irq_attach(unsigned pin, enum io_irq type, io_handler handler, void *arg);
void io_irq_mask(unsigned pin, bool masked);

/* Register read / write at 400 kHz on I2C bus 0..2; the bus is set up at its first use. Thread context.
 * The address is 7 bits. IO_SPLIT = STOP between the register number and the read. Returns 0 or a negative errno. */
enum { IO_SPLIT = 1 };
/* Call once during boot, after input_init() enables VSENSOR and before the first bus 2 transfer. */
void io_i2c2_start(void);
int io_i2c_read(unsigned bus, unsigned address, unsigned reg, uint8_t *data, size_t count, unsigned flags);
int io_i2c_write(unsigned bus, unsigned address, unsigned reg, uint8_t value);
/* A one-byte write or split read. On error, captures the controller state before clearing the interrupt or releasing the bus. */
struct io_i2c_fault {
    uint32_t status, raw, abort;
};
int io_i2c_byte(unsigned bus, unsigned address, unsigned reg, uint8_t *value, bool write, struct io_i2c_fault *fault);
/* For other transfers on buses 0 and 1: begin takes the bus, sets it up if needed and selects the device. end counts the error, has the
 * controller set up again after -ETIMEDOUT, gives the bus back and returns the error. */
void io_i2c_begin(unsigned bus, unsigned address);
int io_i2c_end(unsigned bus, int error);

/* Register of the PMU (slave 0 of the internal SPI). -EAGAIN: another processor kept the bus, nothing was touched. *value is 0
 * after an error. */
int io_pmu_read(unsigned reg, uint16_t *value);
int io_pmu_write(unsigned reg, uint16_t value);
int io_syspll_read(uint16_t words[4]);
/* The same for chip 1 (codec's analog part) or 5 (PSRAM's PHY) on that bus, register 0..0x3ff, as the stock's sleep reaches them
 * (hal_analogif_reg_read with 0x1022, 0x508b). Other chips and registers: -EINVAL. Thread or idle context, not with a hardware lock held. */
int io_analog_read(unsigned chip, unsigned reg, uint16_t *value);
int io_analog_write(unsigned chip, unsigned reg, uint16_t value);

/* A fuse word of this chip (0..0xff), read twice. *value is 0 after an error; -EIO: the two readings differ. Thread context. */
int io_fuse(unsigned word, uint16_t *value);

uint32_t io_ms(void);              /* monotonic milliseconds, from the 16384 Hz counter */
void io_delay_us(uint32_t us);     /* busy wait */
void io_sleep_ms(uint32_t ms);     /* gives up the processor */

/* Operating system glue: bottom of input.c for NuttX, the test files under BSP_TEST. */
enum io_lock { IO_LOCK_DISPLAY, IO_LOCK_I2C0, IO_LOCK_I2C1, IO_LOCK_I2C2, IO_LOCK_BRIGHTNESS, IO_LOCK_FUSE, IO_LOCK_SYSFREQ, IO_LOCKS };
enum io_sem { IO_SEM_FRAME, IO_SEM_INPUT, IO_SEM_EVENT, IO_SEMS };
void io_lock(enum io_lock lock);
void io_unlock(enum io_lock lock);
int io_sem_wait(enum io_sem sem, int timeout_ms);   /* 0 or -ETIMEDOUT; < 0 = for ever */
void io_sem_post(enum io_sem sem);
void io_sem_drain(enum io_sem sem);
uint32_t io_irq_save(void);
void io_irq_restore(uint32_t state);
void io_nvic_attach(unsigned line, void (*handler)(void));
void io_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#ifdef BSP_HOST
volatile uint32_t *io_host_reg(uint32_t address);
#define IO_REG(address) (*io_host_reg((uint32_t)(address)))
#else
#define IO_REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#endif

#endif
