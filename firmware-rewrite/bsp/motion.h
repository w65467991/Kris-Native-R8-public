/* Motion sensor and raise to wake of the RayNeo iO.
 *
 * In the stock the sensor hangs on the Bluetooth host processor and a thread there looks for the head movement. That
 * processor is not started by our firmware: the application processor reads the sensor over the same two wires and
 * runs its own version of the same rule. Study, and where every number comes from: docs/hw/motion.md.
 *
 * Folded temples are INPUT_FOLD of input.h. There is no wear sensor that the stock uses, so none here.
 */
#ifndef BSP_MOTION_H
#define BSP_MOTION_H

#include <stdbool.h>
#include <stdint.h>

enum motion_chip { MOTION_NONE, MOTION_ICM45608, MOTION_LSM6DS };

struct motion_status {
    enum motion_chip chip;
    uint8_t id;                 /* what the chip says it is */
    bool running;               /* switched on and delivering */
    bool factory;               /* mount angles of this pair from the factory data; else the stock's defaults */
    float mount[3];             /* roll, pitch, yaw of the sensor in the temple, degrees */
    float threshold;            /* degrees */
    float angle, tilt;          /* last reading: head up (+) / down, to the side */
    uint32_t samples, errors, starts, ups;
};

#if defined(BSP_BTH) && BSP_BTH
bool motion_started(void);
#else
/* Looks for the sensor and starts the thread. Raise to wake sends INPUT_HEAD_UP through input_post(). Returns 0, or
 * -ENODEV when no sensor answered; the thread looks again every 10 s. */
int motion_init(void);

/* Raise to wake: on / off, and the angle of the wearer's setting (the owner uses 15; the stock's default is 20).
 * The sensor sleeps while it is off or the temples are folded, as in the stock. */
void motion_raise(bool on, float degrees);      /* off: the sensor sleeps and its thread waits for the next call */
#endif
void motion_status(struct motion_status *out);

/* ------------------------------------------------ pure logic (host tests) */

struct headup {
    float matrix[9];            /* sensor axes to head axes */
    float threshold;
    float angle, tilt;          /* of the last sample */
    struct { float turn, other, angle; } last[3];       /* ring; `next` is the oldest */
    uint8_t next, count, below;
    bool up, fired;
    uint32_t fired_ms;
};
enum headup_result { HEADUP_NOTHING, HEADUP_UP, HEADUP_DOWN };

void headup_init(struct headup *h, const float mount[3], float threshold);
/* One sample every MOTION_PERIOD_MS: acceleration in any unit, turn rate in rad/s, both in sensor axes. */
enum headup_result headup_sample(struct headup *h, uint32_t now_ms, const float acceleration[3], const float rate[3]);
/* Three numbers with commas. Returns false, and the stock's defaults, when one is missing or more than 15 degrees off. */
bool motion_mount(const char *text, unsigned length, float mount[3]);

enum { MOTION_PERIOD_MS = 200 };

#if !defined(BSP_BTH) || !BSP_BTH
/* Parts of motion_init(), for the tests. */
int motion_start_hardware(void);
int motion_read(float acceleration[3], float rate[3]);
void motion_stop(void);
int motion_pass(void);
#endif

#endif
