#ifndef BEST1700_IO_H
#define BEST1700_IO_H

#include <stdbool.h>
#include <stdint.h>

enum {
    BEST1700_TICKS_PER_MS = 16,
    BEST1700_PANEL_WIDTH = 540,
    BEST1700_PANEL_HEIGHT = 220,
    BEST1700_PANEL_PITCH = 272,
};

enum best1700_input {
    BEST1700_NONE,
    BEST1700_PRESS,
    BEST1700_RELEASE,
    BEST1700_LONG_PRESS,
    BEST1700_FORWARD,
    BEST1700_BACKWARD,
};

struct best1700_crown {
    uint32_t since;
    bool pressed;
    bool last_sample;
};

uint32_t best1700_ticks(void);
void best1700_uart_init(void);
void best1700_uart_write(const char *text);
bool best1700_crown_init(void);
enum best1700_input best1700_crown_sample(struct best1700_crown *state);
volatile uint8_t *best1700_framebuffer(void);
void best1700_scanout(void);
void best1700_present(unsigned selection, bool confirmed);

#endif
