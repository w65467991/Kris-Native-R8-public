#include "best1700_io.h"

#define REG32(base, offset) (*(volatile uint32_t *)((uintptr_t)(base) + (offset)))

enum {
    UART0 = 0x4000b000,
    GPIO0 = 0x40081000,
    GPIO2 = 0x4008a000,
    PANEL_PINS = 0x40089000,
    LCDC = 0x401c0000,
    I2C0 = 0x40006000,
    AON_CLOCK = 0x40080000,
    FRAMEBUFFER = 0x18000000,
    TOP_ROW = 60,
    EYE_SELECT = (1u << 16) | (1u << 23),
    CROWN_SWITCH = 1u << 1,
    CROWN_MOTION = 1u << 14,
    OTS_ADDRESS = 0x74,
};

uint32_t best1700_ticks(void)
{
    return REG32(AON_CLOCK, 0x50);
}

void best1700_uart_init(void)
{
    REG32(UART0, 0x2c) = 3u << 5; // 8-bit words
    REG32(UART0, 0x30) = 0x101;
}

void best1700_uart_write(const char *text)
{
    while (*text) {
        while (REG32(UART0, 0x18) & (1u << 5)) { }
        REG32(UART0, 0) = (uint8_t)*text++;
    }
}

static bool ots_read(uint8_t reg, uint8_t *value)
{
    REG32(I2C0, 0x10) = reg;
    // Read one byte with a repeated START and terminate the transaction.
    REG32(I2C0, 0x10) = (1u << 10) | (1u << 9) | (1u << 8);
    uint32_t start = best1700_ticks();
    while (REG32(I2C0, 0x78) == 0) {
        if ((REG32(I2C0, 0x34) & (1u << 6)) || best1700_ticks() - start >= 5 * BEST1700_TICKS_PER_MS) {
            (void)REG32(I2C0, 0x54);
            return false;
        }
    }
    *value = (uint8_t)REG32(I2C0, 0x10);
    return true;
}

bool best1700_crown_init(void)
{
    REG32(I2C0, 0x6c) = 0;
    REG32(I2C0, 0x00) = 0x63;
    REG32(I2C0, 0x04) = OTS_ADDRESS;
    REG32(I2C0, 0x6c) = 1;
    uint8_t id;
    return ots_read(0, &id) && id == 0x58;
}

static int crown_rotation(void)
{
    uint8_t high, low, y;
    if ((REG32(GPIO2, 0x50) & CROWN_MOTION) != 0 ||
        !ots_read(0x12, &high) || !ots_read(0x03, &low) || !ots_read(0x04, &y)) {
        return 0;
    }
    int delta = ((high & 0xf0) << 4) | low;
    return delta & 0x800 ? delta - 0x1000 : delta;
}

enum best1700_input best1700_crown_sample(struct best1700_crown *state)
{
    uint32_t now = best1700_ticks();
    bool sample = (REG32(GPIO0, 0x50) & CROWN_SWITCH) == 0;
    if (sample != state->last_sample) {
        state->last_sample = sample;
        state->since = now;
    } else if (sample != state->pressed && now - state->since >= 20 * BEST1700_TICKS_PER_MS) {
        state->pressed = sample;
        return sample ? BEST1700_PRESS : BEST1700_RELEASE;
    }

    int delta = crown_rotation();
    if (delta > 0) {
        return BEST1700_FORWARD;
    }
    return delta < 0 ? BEST1700_BACKWARD : BEST1700_NONE;
}

volatile uint8_t *best1700_framebuffer(void)
{
    return (volatile uint8_t *)FRAMEBUFFER;
}

void best1700_present(unsigned selection, bool confirmed)
{
    volatile uint8_t *pixels = best1700_framebuffer();
    for (unsigned y = 0; y < BEST1700_PANEL_HEIGHT; ++y) {
        for (unsigned x = 0; x < BEST1700_PANEL_WIDTH / 2; ++x) {
            unsigned shade = 0;
            if (y >= 28 && y < 40 && x >= 26 && x < 244) {
                shade = 6;
            }
            if (y >= 73 && y < 145) {
                for (unsigned tile = 0; tile < 3; ++tile) {
                    unsigned left = 32 + 72 * tile;
                    if (x >= left && x < left + 62) {
                        shade = tile == selection ? (confirmed ? 15 : 11) : 3;
                    }
                }
            }
            if (y >= 174 && y < 184 && x >= 38 && x < 232) {
                shade = confirmed ? 13 : 4;
            }
            pixels[y * BEST1700_PANEL_PITCH + x] = (uint8_t)(shade * 17);
        }
    }
    best1700_scanout();
}

void best1700_scanout(void)
{
    // Active-low chip selects, one shared packed 4-bit display buffer.
    REG32(PANEL_PINS, 4) = EYE_SELECT;
    REG32(PANEL_PINS, 0x0c) = EYE_SELECT;
    REG32(LCDC, 0x284) = 2;
    REG32(LCDC, 0x288) = 0x002a0000;
    REG32(LCDC, 0x28c) = (TOP_ROW << 24) | ((TOP_ROW + BEST1700_PANEL_HEIGHT - 1) << 8);
    REG32(LCDC, 0x280) = 0x373;
    REG32(LCDC, 0xf4) = FRAMEBUFFER;
    REG32(LCDC, 0xfc) = BEST1700_PANEL_PITCH;
    REG32(LCDC, 0x104) = (BEST1700_PANEL_HEIGHT << 16) | (BEST1700_PANEL_WIDTH / 6);
    REG32(LCDC, 0x224) = 1;
}
