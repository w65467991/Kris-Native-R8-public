/* What the pages of R7 (kris_*.c) know as best1700_io.h, on the drivers of bsp/: a picture in RAM, sent as a whole. The file of that
 * name in src/ is for the bare menu program in the emulator and is in no image for the glasses. */
#include "best1700_io.h"

#include "boot.h"
#include "rayneo_release.h"
#ifdef BSP_DISPLAY
#include "display.h"
#endif

static uint8_t pixels[BEST1700_PANEL_HEIGHT * BEST1700_PANEL_PITCH] __attribute__((aligned(32)));

uint32_t best1700_ticks(void) { return (uint32_t)(boot_time_us() * BEST1700_TICKS_PER_MS / 1000); }
void best1700_uart_write(const char *text) { boot_write(text); }
volatile uint8_t *best1700_framebuffer(void) { return pixels; }

/* While the screen is off this does nothing; rayneo_main.c sends the picture again when it goes on. */
void best1700_scanout(void)
{
#ifdef BSP_DISPLAY
    display_present(pixels, BEST1700_PANEL_PITCH, 0, BEST1700_PANEL_HEIGHT);
#endif
}
