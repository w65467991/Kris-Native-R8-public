/* Motion sensor and raise to wake. Study: docs/hw/motion.md. Addresses 0x0c...... are of the Bluetooth host image
 * (nuttx_bth.bin) of StrixOS 1.0.4.12, 0x10...... of its application processor image. */
#include "motion.h"

#include <errno.h>
#include <math.h>
#include <stddef.h>

#include "i2c.h"
#include "input.h"

/* ================================================================ the rule */

static const float default_mount[3] = { 101, -65, -65 };        /* 0x182c9678 */

/* Rz(yaw) Ry(pitch) Rx(roll), 0x0c0c5a54 */
void headup_init(struct headup *h, const float mount[3], float threshold)
{
    const float degree = 3.14159274f / 180;
    float cr = cosf(mount[0] * degree), sr = sinf(mount[0] * degree);
    float cp = cosf(mount[1] * degree), sp = sinf(mount[1] * degree);
    float cy = cosf(mount[2] * degree), sy = sinf(mount[2] * degree);

    *h = (struct headup){ .threshold = threshold, .matrix = {
        cp * cy, sr * sp * cy - cr * sy, cr * sp * cy + sr * sy,
        cp * sy, sr * sp * sy + cr * cy, cr * sp * sy - sr * cy,
        -sp, sr * cp, cr * cp,
    } };
}

/* atan2 in degrees. Not libm's: NuttX has one that iterates without a limit, is wrong by up to 0.03 degrees and answers
 * NaN now and then (docs/hw/motion.md section 8). Polynomial of Cephes' atanf, after turning by 45 or 90 degrees. */
static float direction(float y, float x)
{
    float ax = fabsf(x), ay = fabsf(y), base = 0, t;

    if (ay > 2.41421356f * ax) {
        base = 1.57079633f;
        t = -ax / ay;
    } else if (ay > 0.41421356f * ax) {
        base = 0.78539816f;
        t = (ay - ax) / (ay + ax);
    } else {
        t = ax > 0 ? ay / ax : 0;
    }
    float z = t * t;
    float angle = base + (t + t * z * (((8.05374449538e-2f * z - 1.38776856032e-1f) * z + 1.99777106478e-1f) * z - 3.33329491539e-1f));
    if (x < 0)
        angle = 3.14159274f - angle;
    return (y < 0 ? -angle : angle) * (180 / 3.14159274f);
}

static void turn(const float m[9], const float in[3], float out[3])
{
    for (int i = 0; i < 3; i++)
        out[i] = m[3 * i] * in[0] + m[3 * i + 1] * in[1] + m[3 * i + 2] * in[2];
}

/* The loop body of 0x0c0c643c, from 0x0c0c66cc */
enum headup_result headup_sample(struct headup *h, uint32_t now_ms, const float acceleration[3], const float rate[3])
{
    float a[3], w[3];

    turn(h->matrix, acceleration, a);
    turn(h->matrix, rate, w);
    h->angle = direction(a[1], a[2]);
    h->tilt = direction(-a[0], sqrtf(a[1] * a[1] + a[2] * a[2]));

    h->last[h->next].turn = w[0];
    h->last[h->next].other = sqrtf(w[1] * w[1] + w[2] * w[2]);
    h->last[h->next].angle = h->angle;
    h->next = (uint8_t)((h->next + 1) % 3);
    if (h->count < 3)
        h->count++;

    if (!(h->angle > h->threshold)) {
        if (!h->up) {
            h->below = 0;
            return HEADUP_NOTHING;
        }
        if (++h->below < 3)
            return HEADUP_NOTHING;
        h->up = false;
        h->below = 0;
        return HEADUP_DOWN;
    }
    if (h->count < 3)
        return HEADUP_NOTHING;

    unsigned first = h->next, second = (first + 1) % 3, third = (first + 2) % 3;
    float turns = 0, others = 0, peak = -1000;
    for (int i = 0; i < 3; i++) {
        turns += fabsf(h->last[i].turn);
        others += h->last[i].other;
        peak = fmaxf(peak, h->last[i].turn);
    }
    bool rising = h->last[first].angle < h->last[second].angle && h->last[second].angle < h->last[third].angle;
    bool nodding = turns / 3 >= 0.04f && peak / (others / 3 + 1e-6f) >= 1;
    if (!rising || !nodding || !(fabsf(h->tilt) < 20))
        return HEADUP_NOTHING;
    h->below = 0;
    if (h->up || (h->fired && now_ms - h->fired_ms < 2000))
        return HEADUP_NOTHING;
    h->up = h->fired = true;
    h->fired_ms = now_ms;
    return HEADUP_UP;
}

/* parse_float_array 0x106b0b84 and the check behind it, 0x106b0d56 */
bool motion_mount(const char *text, unsigned length, float mount[3])
{
    unsigned i = 0, found = 0;
    float value[3];

    while (found < 3 && i < length && text[i]) {
        float sign = 1, scale = 1, number = 0;
        bool digits = false;
        while (i < length && (text[i] == ',' || text[i] == ' '))
            i++;
        if (i < length && (text[i] == '-' || text[i] == '+'))
            sign = text[i++] == '-' ? -1 : 1;
        for (bool point = false; i < length && ((text[i] >= '0' && text[i] <= '9') || (text[i] == '.' && !point)); i++) {
            if (text[i] == '.') {
                point = true;
                continue;
            }
            digits = true;
            if (number < 1000000)
                number = number * 10 + (float)(text[i] - '0');
            else
                break;
            if (point)
                scale *= 10;
        }
        if (!digits)
            break;
        while (i < length && text[i] && text[i] != ',')         /* more digits than a float holds */
            i++;
        value[found] = sign * number / scale;
        if (!(fabsf(value[found] - default_mount[found]) <= 15))
            break;
        found++;
    }
    for (int k = 0; k < 3; k++)
        mount[k] = found == 3 ? value[k] : default_mount[k];
    return found == 3;
}

/* =============================================================== the sensor */

#if defined(BSP_BTH) && BSP_BTH
bool motion_started(void) { return false; }

void motion_status(struct motion_status *out)
{
    *out = (struct motion_status){ .threshold = 20 };
}
#else
enum {
    BUS = 1,                                    /* pads 0x2e, 0x2f: the AP's controller and the other processor's share them */
    ICM = 0x68, ICM_ID = 0x81,
    ST = 0x6a,
    FACTORY = 0x30ff2000, FACTORY_MAGIC = 0x0135011b, FACTORY_MOUNT = 0x81,    /* fac_data_register 0x1054857c */
};
static struct motion_status status = { .threshold = 20 };
static bool big_endian;

static int change(unsigned chip, unsigned reg, uint8_t clear, uint8_t set)
{
    uint8_t value;
    int error = io_i2c_read(BUS, chip, reg, &value, 1, 0);
    return error ? error : io_i2c_write(BUS, chip, reg, (uint8_t)((value & ~clear) | set));
}

/* The inner registers of the ICM45608 want address and value in one transfer. */
static int inner_read(unsigned reg, uint8_t *value)             /* 0x0c0ac154 */
{
    const uint8_t address[2] = { (uint8_t)(reg >> 8), (uint8_t)reg };
    io_delay_us(4);
    int error = io_i2c_send(BUS, ICM, 0x7c, address, 2);
    io_delay_us(4);
    return error ? error : io_i2c_read(BUS, ICM, 0x7e, value, 1, 0);
}

static int inner_change(unsigned reg, uint8_t clear, uint8_t set)       /* 0x0c0ac088 */
{
    uint8_t data[3] = { (uint8_t)(reg >> 8), (uint8_t)reg, 0 };
    int error = inner_read(reg, &data[2]);
    if (error)
        return error;
    data[2] = (uint8_t)((data[2] & ~clear) | set);
    io_delay_us(4);
    error = io_i2c_send(BUS, ICM, 0x7c, data, 3);
    io_delay_us(4);
    return error;
}

/* icm45608 init and start, 0x0c09abe8 and 0x0c09ae60, without its FIFO, its interrupt and its time stamps: we read the
 * newest values. */
static int icm_start(void)
{
    uint8_t value, kept[2];                                     /* 0x2d, 0x32: how it drives the bus; the stock keeps them */
    int error = io_i2c_read(BUS, ICM, 0x2d, &kept[0], 1, 0);
    if (!error)
        error = io_i2c_read(BUS, ICM, 0x32, &kept[1], 1, 0);
    if (!error)
        error = io_i2c_write(BUS, ICM, 0x7f, 0x02);             /* reset */
    io_sleep_ms(2);
    if (!error)
        error = io_i2c_write(BUS, ICM, 0x32, kept[1]);
    if (!error)
        error = io_i2c_write(BUS, ICM, 0x2d, kept[0]);
    if (!error)
        error = io_i2c_read(BUS, ICM, 0x19, &value, 1, 0);
    if (!error && !(value & 0x80))
        error = -EIO;                                           /* reset not finished */
    io_sleep_ms(3);
    if (!error)
        error = change(ICM, 0x1b, 0x7f, 0x4b);                  /* acceleration: 2 g, 50 Hz */
    if (!error)
        error = change(ICM, 0x1c, 0xff, 0x2b);                  /* turn rate: 1000 degrees/s, 50 Hz */
    if (!error)
        error = inner_change(0xa583, 0x07, 0x01);               /* filters: a quarter of the rate */
    if (!error)
        error = inner_change(0xa4ac, 0x07, 0x01);
    if (!error)
        error = inner_change(0xa581, 0x0f, 0x00);               /* no averaging in low power */
    if (!error)
        error = inner_change(0xa4aa, 0x1e, 0x00);
    if (!error)
        error = inner_read(0xa267, &value);                     /* order of the two bytes of a value */
    big_endian = !error && (value & 2);
    if (!error)
        error = change(ICM, 0x10, 0x0f, 0x0a);                  /* both on, low power */
    return error;
}

/* lsm6dso32_register 0x0c097e84 and activate, without FIFO, time stamp and interrupt */
static int st_start(void)
{
    big_endian = false;
    int error = change(ST, 0x12, 0, 0x44);                      /* whole samples only; register number counts up */
    if (!error)
        error = change(ST, 0x15, 0, 0x10);                      /* acceleration: low power */
    if (!error)
        error = change(ST, 0x16, 0, 0x80);                      /* turn rate: low power */
    if (!error)
        error = change(ST, 0x10, 0xfc, 0x20);                   /* 26 Hz, 2 g */
    if (!error)
        error = change(ST, 0x11, 0xff, 0x28);                   /* 26 Hz, 1000 degrees/s */
    return error;
}

static void load_mount(void)                                    /* neck_posture_manager_ap_init 0x106b0c48 */
{
    const char *text = "";
    unsigned length = 0;
#ifndef BSP_HOST
    if (IO_REG(FACTORY + 0x1ffc) == FACTORY_MAGIC) {
        text = (const char *)(uintptr_t)(FACTORY + FACTORY_MOUNT);
        length = 64;
    }
#endif
    status.factory = motion_mount(text, length, status.mount);
}

int motion_start_hardware(void)
{
    uint8_t id = 0;
    int error;

    load_mount();
    status.running = false;
    status.chip = MOTION_NONE;
    if (io_i2c_read(BUS, ST, 0x0f, &id, 1, 0) == 0 && id != 0 && id != 0xff) {     /* the stock's order: 0x0c07a1c4 */
        status.chip = MOTION_LSM6DS;
        error = st_start();
    } else if (io_i2c_read(BUS, ICM, 0x72, &id, 1, 0) == 0 && id == ICM_ID) {
        status.chip = MOTION_ICM45608;
        error = icm_start();
    } else {
        status.id = id;
        return -ENODEV;
    }
    status.id = id;
    status.starts++;
    status.running = !error;
    return error;
}

int motion_read(float acceleration[3], float rate[3])
{
    bool st = status.chip == MOTION_LSM6DS;
    uint8_t d[12];
    int error = status.chip == MOTION_NONE ? -ENODEV : io_i2c_read(BUS, st ? ST : ICM, st ? 0x22 : 0x00, d, sizeof d, 0);

    if (error)
        return error;
    for (int i = 0; i < 3; i++) {
        unsigned a = (unsigned)i * 2 + (st ? 6 : 0), w = (unsigned)i * 2 + (st ? 0 : 6);
        int16_t av = (int16_t)(big_endian ? d[a] << 8 | d[a + 1] : d[a + 1] << 8 | d[a]);
        int16_t wv = (int16_t)(big_endian ? d[w] << 8 | d[w + 1] : d[w + 1] << 8 | d[w]);
        if (av == INT16_MIN && wv == INT16_MIN)
            return -EAGAIN;                                     /* no sample yet */
        acceleration[i] = (float)av * (st ? 0.061e-3f : 1 / 16384.f);              /* g */
        rate[i] = (float)wv * (st ? 35e-3f : 1 / 32.8f) * (3.14159274f / 180);     /* rad/s */
    }
    return 0;
}

void motion_stop(void)
{
    if (status.chip == MOTION_ICM45608)
        change(ICM, 0x10, 0x0f, 0);
    if (status.chip == MOTION_LSM6DS) {
        change(ST, 0x10, 0xf0, 0);
        change(ST, 0x11, 0xf0, 0);
    }
    status.running = false;
}

/* =================================================================== thread */

void motion_status(struct motion_status *out)
{
    uint32_t lock = io_irq_save();
    *out = status;
    io_irq_restore(lock);
}

static volatile bool wanted = true;
static volatile float wanted_angle = 20;

static void wake_thread(void);

void motion_raise(bool on, float degrees)
{
    if (degrees >= 5 && degrees <= 45)
        wanted_angle = degrees;
    if (on != wanted) {
        wanted = on;
        wake_thread();
    }
}

/* One turn of the thread; returns the milliseconds until the next one, -1 = when motion_raise() changes something. */
int motion_pass(void)
{
    static struct headup head;
    static uint32_t due, failed;
    struct input_status input;
    float a[3], w[3];

    input_status(&input);
    if (!wanted || input.folded) {                              /* action_disable_imu 0x1077fc10: fold, or not wanted */
        if (status.running)
            motion_stop();
        return wanted ? 500 : -1;
    }
    if (!status.running) {
        if (motion_start_hardware())
            return 10000;
        headup_init(&head, status.mount, wanted_angle);
        failed = 0;
        due = io_ms() + 100;                                    /* the first values take some 10 ms */
        return 100;
    }
    status.threshold = head.threshold = wanted_angle;
    int error = motion_read(a, w);
    if (error) {
        status.errors++;
        if (++failed >= 10)
            motion_stop();                                      /* start it from the beginning at the next turn */
    } else {
        failed = 0;
        status.samples++;
        if (headup_sample(&head, io_ms(), a, w) == HEADUP_UP) {
            status.ups++;
            input_post(INPUT_HEAD_UP, 1);
        }
        status.angle = head.angle;
        status.tilt = head.tilt;
    }
    int32_t wait = (int32_t)(due += MOTION_PERIOD_MS) - (int32_t)io_ms();
    if (wait < 1 || wait > MOTION_PERIOD_MS) {                  /* late: go on from here, do not catch up */
        due = io_ms() + MOTION_PERIOD_MS;
        wait = MOTION_PERIOD_MS;
    }
    return wait;
}

#ifdef BSP_TEST
static void wake_thread(void) { }
#else

#include <nuttx/config.h>
#include <nuttx/clock.h>
#include <nuttx/kthread.h>
#include <nuttx/semaphore.h>

static sem_t changed = SEM_INITIALIZER(0);

static void wake_thread(void)
{
    nxsem_post(&changed);
}

static int motion_thread(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    io_sleep_ms(100);                                           /* motion_init() has just started the sensor */
    for (;;) {
        int wait = motion_pass();
        if (wait < 0)
            nxsem_wait_uninterruptible(&changed);
        else
            nxsem_tickwait_uninterruptible(&changed, MSEC2TICK(wait) + 1);
    }
    return 0;
}

int motion_init(void)
{
    static bool started;
    if (started)
        return status.chip == MOTION_NONE ? -ENODEV : 0;
    started = true;
    motion_pass();
    io_log("motion: %s (id %02x), mount %d %d %d (%s)\n", status.chip == MOTION_ICM45608 ? "ICM45608" :
           status.chip == MOTION_LSM6DS ? "LSM6DS" : "MISSING", status.id, (int)status.mount[0], (int)status.mount[1],
           (int)status.mount[2], status.factory ? "factory" : "default");
    int pid = kthread_create("bsp_motion", 100, 3072, motion_thread, NULL);
    return pid < 0 ? pid : status.chip == MOTION_NONE ? -ENODEV : 0;
}

#endif
#endif
