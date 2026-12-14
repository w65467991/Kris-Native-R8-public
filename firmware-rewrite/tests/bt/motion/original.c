/* The motion code of our firmware for the stock (patches/motion.c), through its own host test. */
#define main original_main
#include "motion_test.c"
#undef main
#include "pixels.h"

static void fill_canvas(uint8_t *canvas, unsigned seed)
{
    for (int y = 0; y < (int)CFW_H; y++) for (int x = 0; x < (int)CFW_W; x++) canvas[y * CFW_W + x] = (uint8_t)(grey(seed, x, y) * 17);
}

int main(void)
{
    char order[16], hex[200];
    unsigned a, b;
    setup();
    while (scanf("%15s", order) == 1)
    {
        recs = 0;
        if (!strcmp(order, "live") && scanf("%u", &a) == 1)
        {
            for (int eye = 0; eye < 2; eye++) fill_canvas(ctx.lens[eye].canvas, a);
            ctx.disp_dirty = 1;
        }
        else if (!strcmp(order, "fill") && scanf("%u %u", &a, &b) == 2)
        {
            int skip;
            ctl((uint8_t[]){MO_OP_FILL, (uint8_t)a, 0, MO_BASE_BLANK}, 4);
            uint8_t *canvas = cfw_motion_fill_canvas(&ctx, &ctx.lens[0], &skip);
            if (canvas) fill_canvas(canvas, b);
            ctl((uint8_t[]){MO_OP_END, (uint8_t)a}, 2);
        }
        else if (!strcmp(order, "ctl") && scanf("%199s", hex) == 1)
        {
            uint8_t data[100];
            ctl(data, bytes(hex, data));
            for (int i = 0; i < recs; i++) if (rec[i][0] == RPL_MOTION) answer(hex, rec[i]);
        }
        else if (!strcmp(order, "tick") && scanf("%u", &a) == 1) now += a;
        else if (!strcmp(order, "at") && scanf("%u", &a) == 1)
        {
            unsigned sum[2] = {~0u, ~0u};
            at((uint16_t)a);
            cfw_motion_tick(&ctx);
            for (unsigned eye = 0; eye < 2; eye++)
                for (int y = 0; y < (int)CFW_H; y++) for (int x = 0; x < (int)CFW_W; x++) sum[eye] = crc(sum[eye], (unsigned)eye_px(eye, x, y));
            printf("at %u %08x%s\n", a, sum[0], sum[0] == sum[1] ? "" : " the eyes differ");
        }
        else return 1;
    }
    return 0;
}
