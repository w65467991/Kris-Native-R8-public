#include <stddef.h>
#include <nuttx/config.h>

#include "menu.h"
#include "best1700_io.h"
#include "rayneo_release.h"

/* Seven rows of five pixels per symbol, bit 4 at the left. */
static const uint8_t letters[26][7] = {
    {14,17,17,31,17,17,17}, {30,17,17,30,17,17,30}, {14,17,16,16,16,17,14},
    {30,17,17,17,17,17,30}, {31,16,16,30,16,16,31}, {31,16,16,30,16,16,16},
    {14,17,16,23,17,17,15}, {17,17,17,31,17,17,17}, {14,4,4,4,4,4,14},
    {7,2,2,2,18,18,12}, {17,18,20,24,20,18,17}, {16,16,16,16,16,16,31},
    {17,27,21,21,17,17,17}, {17,25,21,19,17,17,17}, {14,17,17,17,17,17,14},
    {30,17,17,30,16,16,16}, {14,17,17,17,21,18,13}, {30,17,17,30,20,18,17},
    {15,16,16,14,1,1,30}, {31,4,4,4,4,4,4}, {17,17,17,17,17,17,14},
    {17,17,17,17,17,10,4}, {17,17,17,21,21,21,10}, {17,17,10,4,10,17,17},
    {17,17,10,4,4,4,4}, {31,1,2,4,8,16,31},
};
static const uint8_t digits[10][7] = {
    {14,17,19,21,25,17,14}, {4,12,4,4,4,4,14}, {14,17,1,2,4,8,31},
    {30,1,1,14,1,1,30}, {2,6,10,18,31,2,2}, {31,16,16,30,1,1,30},
    {14,16,16,30,17,17,14}, {31,1,2,4,8,8,8}, {14,17,17,14,17,17,14},
    {14,17,17,15,1,1,14},
};
static const uint8_t dot[7] = {0,0,0,0,0,12,12};
static const char *const titles[RAYNEO_MENU_COUNT] = {"STATUS", "INPUT", "ABOUT"};
static const char *const details[RAYNEO_MENU_COUNT][2] = {
    {"SYSTEM READY", "DISPLAY AND INPUT RUNNING"},
    {"CROWN ENABLED", "ROTATE OR PRESS"},
    {"NUTTX 12.10.0",
#ifdef CONFIG_WIRELESS_BLUETOOTH
     "BLE OTA REV " RAYNEO_BLE_REVISION},
#else
     "BEST1700 SIMULATOR"},
#endif
};

/* The panel stores two 4-bit pixels per byte. Layout uses even x/sizes. */
static void rectangle(unsigned x, unsigned y, unsigned width, unsigned height, unsigned shade)
{
    volatile uint8_t *pixels = best1700_framebuffer();
    unsigned left = x / 2;
    unsigned right = (x + width) / 2;
    uint8_t value = (uint8_t)(shade * 17);
    for (unsigned row = y; row < y + height; ++row) {
        for (unsigned column = left; column < right; ++column) {
            pixels[row * BEST1700_PANEL_PITCH + column] = value;
        }
    }
}

static const uint8_t *glyph(char symbol)
{
    if (symbol >= 'A' && symbol <= 'Z') {
        return letters[symbol - 'A'];
    }
    if (symbol >= '0' && symbol <= '9') {
        return digits[symbol - '0'];
    }
    return symbol == '.' ? dot : NULL;
}

static void text(unsigned x, unsigned y, const char *value, unsigned scale, unsigned shade)
{
    for (; *value; ++value, x += 6 * scale) {
        const uint8_t *rows = glyph(*value);
        if (!rows) {
            continue;
        }
        for (unsigned row = 0; row < 7; ++row) {
            for (unsigned column = 0; column < 5; ++column) {
                if (rows[row] & (1u << (4 - column))) {
                    rectangle(x + column * scale, y + row * scale, scale, scale, shade);
                }
            }
        }
    }
}

const char *rayneo_menu_title(unsigned selection)
{
    return titles[selection];
}

void rayneo_menu_display(unsigned selection, bool detail)
{
    rectangle(0, 0, BEST1700_PANEL_WIDTH, BEST1700_PANEL_HEIGHT, 0);
    text(34, 18, detail ? titles[selection] : "RAYNEO AP", 4, 15);
    text(416, 25, "NUTTX", 2, 10);
    rectangle(34, 56, 472, 2, 6);

    if (detail) {
        rectangle(36, 72, 468, 76, 2);
        text(52, 78, details[selection][0], 2, 15);
        text(52, 116, details[selection][1], 2, 10);
        text(34, 176, "PRESS OR HOLD TO GO BACK", 2, 9);
    } else {
        for (unsigned index = 0; index < RAYNEO_MENU_COUNT; ++index) {
            unsigned left = 64 + 144 * index;
            bool active = selection == index;
            rectangle(left, 72, 124, 76, active ? 11 : 3);
            text(left + 22, 114, titles[index], 2, active ? 0 : 15);
        }
        text(34, 176, "ROTATE TO SELECT   PRESS TO OPEN", 2, 9);
    }
    best1700_scanout();
}
