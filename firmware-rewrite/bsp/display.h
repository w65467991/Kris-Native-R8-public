/* The two IV654DSF micro-displays of the RayNeo iO: 540 x 280 pixels per eye, 16 grey levels, one frame for
 * both eyes. Study with the stock function behind every step: docs/hw/display.md.
 *
 * What can damage the panel is decided in this file only: the order of the supplies, the pixel supply
 * voltage, the registers that may be written. No function here takes a register number or a voltage.
 */
#ifndef BSP_DISPLAY_H
#define BSP_DISPLAY_H

#ifdef __ASSEMBLER__

/* Pixel supply off, for the first instructions after a reset, when nobody could call display_emergency_off(): neither the
 * second-stage loader nor, for all we know, the reset itself switches it off (docs/hw/display.md, 12). Pin 0x2b: latch low,
 * then output, then the pad to GPIO, so it is never driven high on the way. Uses the two registers given, no stack, no
 * clock, no PMU. Right in every state, also for a panel that was never on. display_power() does the rest of the pins. */
    .macro display_pixel_off a, b
    movw    \a, #0x9000
    movt    \a, #0x4008             /* GPIO 32..63 */
    mov.w   \b, #0x800
    str     \b, [\a, #0xc]
    str     \b, [\a, #4]
    movw    \a, #0x6018             /* functions of the pads 40..47, four bits each, 0 = GPIO */
    movt    \a, #0x4008
    ldr     \b, [\a]
    bic     \b, \b, #0xf000
    str     \b, [\a]
    dsb
    .endm

#else

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    DISPLAY_WIDTH = 540,
    DISPLAY_HEIGHT = 220,        /* rows of the picture */
    DISPLAY_PANEL_ROWS = 280,    /* rows of the panel; the picture sits at display_set_row() */
    DISPLAY_ROW = 60,            /* stock default position */
    DISPLAY_ROW_BYTES = 270,     /* two pixels per byte, left pixel in the high nibble */
};

enum display_state {
    DISPLAY_OFF,
    DISPLAY_ON,
    DISPLAY_DARK,    /* panel works, pixel supply refused: frames are accepted, nothing is lit */
    DISPLAY_FAULT,   /* did not answer or a frame did not finish; everything is switched off */
};

/* Both block the caller: about 0.4 s for the first start, 0.2 s later, 4 ms for off. power(true) clears the panel
 * before it returns. Returns 0, or a negative errno with the state above. Not from an interrupt. */
int display_power(bool on);

/* Sends rows of a 540 x 220 picture. `pixels` points at row `y`, `pitch` is its distance between rows in bytes.
 * The rows are copied before the call returns, so the caller may draw on at once. Waits for the frame before
 * it, at most one frame time (about 4 ms). -EPERM while off. */
int display_present(const void *pixels, size_t pitch, unsigned y, unsigned rows);

/* Waits until the last frame is on the panel. 0 or -ETIMEDOUT. */
int display_wait(unsigned timeout_ms);

/* Pixel current, 1..255 (the stock's own range). Takes effect at once; remembered while off.
 * The normal caller is the brightness code in input.c: use brightness_set_manual() / brightness_set_auto(). */
int display_brightness(unsigned level);
unsigned display_level(void);

/* First panel row of the picture, 0..60. Clears the panel; send the whole picture again. */
int display_set_row(unsigned row);

/* Reads back a register of each eye, as the stock can do every second to notice a panel that was reset by a
 * discharge, and starts the panel again when it lost its setup or a frame did not finish. After a repair the
 * picture is black until the next display_present(). The input thread calls it once a second. 0 = fine or
 * repaired. */
int display_check(void);

/* For fault handlers and before a reset: pixel supply off, then the others. Registers only, no locks. */
void display_emergency_off(void);

struct display_status {
    enum display_state state;
    int error;                    /* of the last power(true) or frame */
    uint8_t id;                   /* 0x87 = IV654DSF */
    bool soft_spi;                /* old board revision: registers are read by GPIO */
    bool factory;                 /* factory data found */
    bool calibrated;              /* with a luminance table for this pair of panels */
    uint32_t frames, errors, timeouts, repairs;
};
void display_status(struct display_status *out);

/* ------------------------------------------------ pure logic (host tests) */

/* Where the pictures of the two eyes sit, from the factory data. Index 0 = left, 1 = right. */
struct display_geometry {
    uint8_t row[2];         /* 0..16, even */
    uint8_t column[2];      /* 0..16, multiple of 4 */
    int8_t shift[2];        /* remaining shift in pixels, done by the start address, 2 pixels per step */
};
void display_geometry(struct display_geometry *g, const char *convergence, const char *distance, const char *rows);

/* Current of the two eyes for a brightness level, so that both look equally bright.
 * Returns false when the string holds no valid calibration: then both eyes get the level itself. */
bool display_luminance(const char *calibration, uint8_t table[2][256]);

unsigned display_index_level(unsigned index);            /* the stock's 17 steps */
unsigned display_ramp(unsigned level, unsigned target);  /* next level on the way to target, every 16 ms */

#endif /* __ASSEMBLER__ */
#endif
