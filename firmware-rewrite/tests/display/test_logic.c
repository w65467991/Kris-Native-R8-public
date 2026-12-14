/* Host tests of the pure logic in bsp/input.c and bsp/display.c: debounce, clicks and holds, detents, the brightness
 * curve with its hysteresis, the manual level, the ramp, the factory strings. */
#include <stdio.h>
#include <string.h>

#include "display.h"
#include "input.h"

static int failures, checks;
#define CHECK(condition) \
    do { checks++; if (!(condition)) { failures++; printf("test_logic.c:%d: %s\n", __LINE__, #condition); } } while (0)

/* ------------------------------------------------------------------------------------------------- button */

static char trace[512];

static void record(void *arg, enum input_type type, int value)
{
    char text[16];
    (void)arg;
    snprintf(text, sizeof text, type == INPUT_PRESS ? "P " : type == INPUT_RELEASE ? "R " : type == INPUT_CLICK ? "C%d " : "H%d ", value);
    strncat(trace, text, sizeof trace - strlen(trace) - 1);
}

/* Feeds "down for a ms, up for b ms, ..." every 10 ms and returns what came out. */
static const char *press(const int *ms, int count)
{
    struct button b = { 0 };
    uint32_t now = 0xffffff00;          /* the clock wraps during the test */

    trace[0] = 0;
    for (int i = 0; i < count; i++)
        for (int t = 0; t < ms[i]; t += 10, now += 10)
            button_sample(&b, now, i % 2 == 0, record, NULL);
    for (int t = 0; t < 600; t += 10, now += 10)
        button_sample(&b, now, false, record, NULL);
    CHECK(!button_busy(&b));
    return trace;
}
#define PRESS(...) press((const int[]){ __VA_ARGS__ }, sizeof((const int[]){ __VA_ARGS__ }) / sizeof(int))

static void test_button(void)
{
    CHECK(!strcmp(PRESS(40), ""));                                          /* too short */
    CHECK(!strcmp(PRESS(20, 10, 30, 10, 20), ""));                          /* bouncing only */
    CHECK(!strcmp(PRESS(120), "P R C1 "));
    CHECK(!strcmp(PRESS(20, 10, 120, 20, 50), "P R C1 "));                  /* bounces at both ends and in the middle */
    CHECK(!strcmp(PRESS(120, 20, 120), "P R C1 "));                         /* the contact opens for 20 ms */
    CHECK(!strcmp(PRESS(120, 200, 120), "P R P R C2 "));
    CHECK(!strcmp(PRESS(100, 200, 100, 200, 100), "P R P R P R C3 "));
    CHECK(!strcmp(PRESS(120, 700, 120), "P R C1 P R C1 "));                 /* two single clicks */
    CHECK(!strcmp(PRESS(700), "P R "));                                     /* neither click nor hold event */
    CHECK(!strcmp(PRESS(1200), "P H1 R "));
    CHECK(!strcmp(PRESS(9000), "P H1 H3 H5 H8 R "));
    CHECK(!strcmp(PRESS(120, 200, 1200), "P R P C1 H1 R "));                /* the click before a hold is not lost */
}

/* -------------------------------------------------------------------------------------------------- wheel */

static int turn(struct wheel *w, uint64_t *now, int counts, int reports, int every_ms)
{
    int steps = 0;
    for (int i = 0; i < reports; i++, *now += every_ms * 1000u)
        steps += wheel_motion(w, *now, counts, 1);
    return steps;
}

static void test_wheel(void)
{
    struct wheel w = { 0 };
    uint64_t now = 0xfffffff0;

    CHECK(turn(&w, &now, 700, 1, 10) == 0);                                  /* the first nonzero report sets the clock */
    CHECK(turn(&w, &now, 374, 1, 10) == 0);
    CHECK(turn(&w, &now, 8, 1, 10) == 1);                                   /* 382 counts */
    CHECK(turn(&w, &now, 400, 11, 10) == 0);                                /* 120 ms pause after a step, counts are dropped */
    CHECK(turn(&w, &now, 400, 1, 10) == 1);
    now += 500000;
    CHECK(turn(&w, &now, -100, 3, 10) == 0);
    CHECK(turn(&w, &now, -100, 1, 10) == -1);
    now += 500000;
    CHECK(turn(&w, &now, 300, 1, 10) == 0);
    CHECK(turn(&w, &now, -300, 1, 10) == 0);                                /* a change of direction starts again */
    CHECK(turn(&w, &now, 100, 1, 10) == 0);
    now += 500000;
    CHECK(turn(&w, &now, 7, 1000, 10) == 0);                                /* noise never adds up */
    now += 500000;
    CHECK(turn(&w, &now, 300, 1, 201) == 0);
    CHECK(turn(&w, &now, 300, 1, 10) == 0);                                 /* after 200 ms without motion it starts again */
    now += 500000;
    CHECK(turn(&w, &now, 400, 100, 10) == 9);                               /* 1 s of fast turning: 120 ms per step */
    memset(&w, 0, sizeof w);
    CHECK(turn(&w, &now, 400, 1, 10) == 0);
    CHECK(wheel_motion(&w, now, -375, -1) == 1);
    CHECK(wheel_motion(&w, now + 120000, 331, -1) == 0);
}

/* --------------------------------------------------------------------------------------------- brightness */

static struct brightness_auto light;
static uint32_t clock_ms;

/* The sensor shows `lux` for `ms`; returns the step shown at the end, and how long it took to get there. */
static unsigned shine(float lux, int ms, int *took)
{
    unsigned index = brightness_auto_tick(&light, clock_ms), before = index;
    if (took)
        *took = -1;
    for (int t = 0; t < ms; t += 50, clock_ms += 50) {
        if (t % 300 == 0)
            brightness_auto_light(&light, clock_ms, lux);
        index = brightness_auto_tick(&light, clock_ms);
        if (took && *took < 0 && index != before)
            *took = t;
    }
    return index;
}

static void test_brightness(void)
{
    static const struct { float lux; unsigned index; } curve[] = {
        { -1, 1 }, { 0, 1 }, { 0.99f, 1 }, { 1, 3 }, { 2.9f, 3 }, { 3, 5 }, { 9.9f, 5 }, { 10, 7 }, { 299, 7 }, { 300, 9 },
        { 599, 9 }, { 600, 11 }, { 999, 11 }, { 1000, 13 }, { 3999, 13 }, { 4000, 16 }, { 4999, 16 }, { 5000, 17 }, { 100000, 17 },
    };
    int took;

    clock_ms = 0xffffe000;
    for (size_t i = 0; i < sizeof curve / sizeof curve[0]; i++) {
        brightness_auto_init(&light, 14);
        CHECK(shine(curve[i].lux, 50, NULL) == curve[i].index);             /* the first reading counts at once */
    }

    brightness_auto_init(&light, 14);
    shine(100, 1000, NULL);
    CHECK(shine(2000, 3000, &took) == 13 && took >= 1600 && took <= 1700);   /* 3 readings of 300 ms, then a second */
    CHECK(shine(100, 600, NULL) == 13 && shine(2000, 3000, NULL) == 13);     /* a shadow of 0.6 s changes nothing */
    CHECK(shine(100, 1200, NULL) == 13 && shine(2000, 3000, NULL) == 13);    /* nor one that ends during the second */
    CHECK(shine(100, 3000, NULL) == 7);
    CHECK(shine(400, 3000, NULL) == 9);
    CHECK(shine(700, 5000, NULL) == 9 && shine(400, 5000, NULL) == 9);       /* 300..600 and 600..1000 lux are close */
    CHECK(shine(2000, 3000, NULL) == 13);
    CHECK(shine(700, 3000, NULL) == 11);
    CHECK(shine(400, 3000, NULL) == 11);
    CHECK(shine(0.5f, 3000, NULL) == 1 && shine(2, 5000, NULL) == 1);        /* darkness and almost darkness too */
    CHECK(shine(5, 3000, NULL) == 5);
    for (int i = 0; i < 40; i++)                                             /* on an edge, jumping at every reading */
        CHECK(shine(i % 2 ? 9 : 11, 300, NULL) == 5);

    brightness_auto_manual(&light, 4);
    CHECK(shine(9000, 5000, NULL) == 4);
    brightness_auto_wake(&light);                                            /* screen off and on */
    CHECK(shine(9000, 5000, NULL) == 4 && light.manual);
    brightness_auto_release(&light);
    CHECK(brightness_auto_tick(&light, clock_ms) == 17);                     /* the curve went on behind it */
    brightness_auto_manual(&light, 0);
    CHECK(brightness_auto_tick(&light, clock_ms) == 1);
    brightness_auto_manual(&light, 99);
    CHECK(brightness_auto_tick(&light, clock_ms) == 17);

    const uint8_t sunlight[4] = { 0xf1, 0x00, 0xf2, 0xff }, lamp[4] = { 0xf1, 0x00, 0xf3, 0x00 }, night[4] = { 0 };
    CHECK(light_lux(night) == 0 && light_lux(sunlight) == 256 * 0.0113f && light_lux(lamp) == 256 * 0.00855f);
}

static void test_ramp(void)
{
    for (unsigned from = 1; from <= 17; from++)
        for (unsigned to = 1; to <= 17; to++) {
            unsigned level = display_index_level(from), target = display_index_level(to), steps = 0;
            for (unsigned next; level != target && steps < 40; level = next, steps++) {
                next = display_ramp(level, target);
                CHECK(next >= 1 && next <= 255 && (target > level ? next > level && next <= target : next < level && next >= target));
            }
            CHECK(level == target && steps <= 32);
        }
    CHECK(display_ramp(127, 127) == 127 && display_index_level(14) == 127 && display_index_level(17) == 255);
    CHECK(display_index_level(0) == 2 && display_index_level(1) == 2 && display_index_level(1000) == 255);
    CHECK(display_ramp(0, 5) == 1 && display_ramp(200, 130) == 192 && display_ramp(6, 200) == 7);
    CHECK(display_ramp(200, 210) == 210 && display_ramp(200, 195) == 195);                 /* between two steps of the table */
}

/* ------------------------------------------------------------------------------------------- factory data */

static bool geometry(const char *convergence, const char *distance, const char *rows, const struct display_geometry wanted)
{
    struct display_geometry g;
    display_geometry(&g, convergence, distance, rows);
    return memcmp(&g, &wanted, sizeof g) == 0;
}

static void test_factory(void)
{
    const struct display_geometry normal = { { 8, 8 }, { 8, 8 }, { 0, 0 } };
    static const char *const broken[] = { "", "Y", "Y,", "N,1,1", "Y,1,2,3", "Y,17,0,1,17,0,1,0,0,1,1", "\xff\xff\xff",
                                          "Y,0,0,1.5,4,x,3,0,0,6,1", "Y,0,0,1.5,4,4,3,0,0,6,0", "Y,0,0,1.5,4,4,3,0,0,6,99999999999" };
    uint8_t table[2][256];

    for (size_t i = 0; i < sizeof broken / sizeof broken[0]; i++) {
        CHECK(geometry(broken[i], broken[i], broken[i], normal));
        CHECK(!display_luminance(broken[i], table) && table[0][0] == 0 && table[0][200] == 200 && table[1][255] == 255);
    }
    CHECK(geometry("Y,0,0,1.5,5,-3,3.0,0,0,6,1", "8,8", "4,10", (struct display_geometry){ { 4, 10 }, { 12, 8 }, { 1, -3 } }));
    CHECK(geometry("", "104,97", "", (struct display_geometry){ { 8, 8 }, { 12, 8 }, { 0, -3 } }));
    CHECK(geometry("", "-4,8", "3,4", (struct display_geometry){ { 8, 8 }, { 4, 0 }, { 0, 0 } }));

    const char *same = "Y,0.5,1.1,0.9,1,0.8,10,0.5,1.1,0.9,1,0.8,10,L,300";
    CHECK(display_luminance(same, table));
    for (int i = 1; i < 256; i++)
        CHECK(table[0][i] == i && table[1][i] >= i - 1 && table[1][i] <= i + 1);
    const char *darker = "Y,0.5,1.1,0.9,1,0.8,10,0.4,1.1,0.72,0.8,0.64,8,L,300";      /* the right eye gives less light */
    CHECK(display_luminance(darker, table) && table[0][100] == 100 && table[1][100] > 110 && table[1][255] == 255);
}

/* ------------------------------------------------------------------------- what may reach the panel at all */

static void test_limits(void)
{
    static const uint8_t pixels[270 * 220];
    struct display_status status;

    CHECK(display_brightness(0) < 0 && display_brightness(256) < 0);
    CHECK(display_present(pixels, 270, 0, 220) < 0);
    display_status(&status);
    CHECK(status.state == DISPLAY_OFF);
    CHECK(display_set_row(61) < 0);
}

int main(void)
{
    test_button();
    test_wheel();
    test_brightness();
    test_ramp();
    test_factory();
    test_limits();
    printf("%s: %d checks, %d failed\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures != 0;
}
