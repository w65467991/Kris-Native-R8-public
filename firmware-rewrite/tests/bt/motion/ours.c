/* nuttx/app_motion.c and its neighbours, without glasses. */
#include <stdio.h>
#include <string.h>
#include "app_private.h"
#include "pixels.h"

static uint32_t now = 1000;
static uint8_t frame[APP_PLANE], panel[APP_PLANE];

void app_port_board(struct app_board *b) { memset(b, 0, sizeof *b); }
void app_port_heap(uint32_t out[4]) { memset(out, 0, 16); }
bool app_port_sound(uint8_t out[84]) { (void)out; return false; }
uint32_t app_port_ms(void) { return now; }
uint32_t app_port_us(void) { return now * 1000; }
uint8_t *app_port_frame(void) { return frame; }
void app_port_show(unsigned row, unsigned rows) { memcpy(panel + row * APP_PITCH, frame + row * APP_PITCH, rows * APP_PITCH); }
void app_port_changed(void) {}
bool app_port_room(void) { return true; }

static void control(const char *hex, const uint8_t *data, unsigned size)
{
    uint8_t out[256];
    app_motion_control(data, size);
    while (app_lens_next(out)) if (hex && out[0] == 0xab) answer(hex, out);
}

static void fill_canvas(uint8_t *canvas, unsigned seed)
{
    for (int y = 0; y < APP_H; y++) for (int x = 0; x < APP_W; x++) app_set(canvas + y * APP_PITCH, x, grey(seed, x, y));
}

int main(void)
{
    char order[16], hex[200];
    unsigned a, b;
    memset(&app_far, 0xa5, sizeof app_far);             /* that memory is not cleared at the start */
    app_lens_receive((const uint8_t *)"\x10\1\2", 3);   /* PAGE_OPEN */
    while (scanf("%15s", order) == 1)
    {
        if (!strcmp(order, "live") && scanf("%u", &a) == 1) { fill_canvas(app_live, a); app.dirty = true; }
        else if (!strcmp(order, "fill") && scanf("%u %u", &a, &b) == 2)
        {
            control(NULL, (uint8_t[]){1, (uint8_t)a, 0, 255}, 4);
            if (app_motion_canvas() != app_live) fill_canvas(app_motion_canvas(), b);
            control(NULL, (uint8_t[]){2, (uint8_t)a}, 2);
        }
        else if (!strcmp(order, "ctl") && scanf("%199s", hex) == 1)
        {
            uint8_t data[100];
            control(hex, data, bytes(hex, data));
        }
        else if (!strcmp(order, "tick") && scanf("%u", &a) == 1) now += a;
        else if (!strcmp(order, "at") && scanf("%u", &a) == 1)
        {
            uint8_t out[256];
            unsigned sum = ~0u;
            app_motion_clock(a);
            app_show(false);
            while (app_lens_next(out)) {}
            for (int y = 0; y < APP_H; y++) for (int x = 0; x < APP_W; x++) sum = crc(sum, app_pixel(panel + y * APP_PITCH, x));
            printf("at %u %08x\n", a, sum);
        }
        else return 1;
    }
    return 0;
}
