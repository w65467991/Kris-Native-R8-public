/* Who has the display: the phone's page (app_lens.c, business 0xF0) while it is open, else our own pages (kris_ui.c, business 0xF1).
 * Both run under one lock. What the phone's page has to say leaves after the lock is given back, so nobody waits for the radio
 * with it. */
#include "rayneo_release.h"
#ifdef RAYNEO_KRIS_LENS
#include <pthread.h>
#include <time.h>
#include "boot.h"
#include "kris_lens.h"
#include "kris_ui.h"

#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
#include "input.h"
#include "kris_graphics.h"
#ifdef BSP_DISPLAY
#include "display.h"
#endif
#endif

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t change = PTHREAD_COND_INITIALIZER;
static bool opened, sending, news, tap_pending, tap_dark;
static uint32_t tap_at;

static void enter(void) { pthread_mutex_lock(&lock); }

#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
/* The screen thread's own idle state stays "off" after a long silence, so it does not switch the panel off under this. */
void kris_lens_trial_interrupted(void)
{
    enter();                            /* keep other pages out until the reset */
#ifdef BSP_DISPLAY
    display_power(true);
#endif
    kg_clear();
    kg_text(20, 24, 500, 30, 15, "试用中断");
    kg_text(20, 78, 500, 20, 11, "正在回到原来的系统");
    best1700_scanout();
    io_sleep_ms(3000);
    boot_write("trial: no link for 90 s after d3, ending\r\n");
    boot_reset(BOOT_TRIAL_OVER);
}
#endif

/* After every call into app_lens.c that may open or close its page or answer. The lock is given back only while something is sent. */
static void settle(void)
{
    uint8_t message[256];
    size_t size;
    if (app_lens_open() != opened) {
        opened = !opened;
        tap_pending = false;
        if (!boot_stuck())
            kris_ui_reset();            /* our pages begin anew; their picture is behind the phone's until that goes */
    }
    if (!sending) {                     /* one at a time, so the order stays */
        sending = true;
        while ((size = app_lens_next(message))) {
            pthread_mutex_unlock(&lock);
            rayneo_lens_reply(message, size);
            pthread_mutex_lock(&lock);
        }
        sending = false;
    }
}

static void leave(void)
{
    settle();
    news = true;                        /* kris_lens_run() may be between its work and its wait */
    pthread_cond_signal(&change);
    pthread_mutex_unlock(&lock);
}

void kris_lens_reset(void)
{
    enter();
    app_lens_reset();
    opened = tap_pending = false;
    if (!boot_stuck())
        kris_ui_reset();
    leave();
}

void kris_lens_receive(const uint8_t *data, size_t size)
{
    const bool control = size >= 3 && data[0] & 0x10;
    if (boot_stuck() && !(control && data[2] == 1)) {   /* that page stays where it is; who we are may be asked */
        if (control && (data[2] == 2 || data[2] == 4))
            rayneo_lens_reply((const uint8_t *)"\x13\0\1", 3);
        return;
    }
    enter();
    app_lens_receive(data, size);
    leave();
}

void kris_native_receive(const uint8_t *data, size_t size)
{
    enter();
    if (!opened && !boot_stuck())
        kris_ui_message(data, size);
    leave();
}

static void press(enum app_input input, unsigned key, bool dark)
{
    if (opened)
        app_lens_input(input, dark);
    else if (!dark)
        kris_ui_key(key);
}

void kris_lens_run(unsigned limit_ms)
{
    struct timespec until;
    enter();
    news = false;
    uint32_t now = best1700_ticks();
    if (tap_pending && now - tap_at >= 300u * BEST1700_TICKS_PER_MS) {
        tap_pending = false;
        press(APP_CLICK, 0, tap_dark);
    }
    unsigned wait = app_lens_tick();
    settle();
    if (!app_lens_open()) {
        kris_ui_tick();
        if (kris_ui_wait() < wait)
            wait = kris_ui_wait();
    }
    if (tap_pending && wait > 20)
        wait = 20;
    if (wait > limit_ms)
        wait = limit_ms;
    if (wait && !news) {
        clock_gettime(CLOCK_MONOTONIC, &until);         /* the phone sets the other clock */
        until.tv_nsec += wait * 1000000L;
        until.tv_sec += until.tv_nsec / 1000000000;
        until.tv_nsec %= 1000000000;
        pthread_cond_clockwait(&change, &lock, CLOCK_MONOTONIC, &until);
    }
    pthread_mutex_unlock(&lock);
}

void kris_lens_battery(int percent)
{
    enter();
    kris_ui_battery(percent);
    leave();
}

void kris_lens_clock(int64_t utc, int east)
{
    enter();
    kris_ui_clock(utc, east);
    pthread_mutex_unlock(&lock);
}

void kris_lens_present(void)
{
    enter();
    if (app_lens_open())
        app_lens_again();
    else
        best1700_scanout();
    leave();
}

bool kris_lens_busy(void)
{
    enter();
    bool busy = !app_lens_open() && kris_ui_busy();
    pthread_mutex_unlock(&lock);
    return busy;
}

void kris_lens_rule(struct app_rule *rule)
{
    enter();
    app_lens_rule(rule);
    pthread_mutex_unlock(&lock);
}

void kris_lens_screen(bool on, enum app_cause cause)
{
    enter();
    app_lens_screen(on, cause);
    leave();
}

void kris_lens_fold(bool folded)
{
    enter();
    app_lens_fold(folded);
    leave();
}

void kris_lens_head_up(void)
{
    enter();
    app_lens_input(APP_HEAD, false);
    leave();
}

void kris_lens_input(enum best1700_input event, bool dark)
{
    enter();
    uint32_t now = best1700_ticks();
    if (!opened && dark)                /* it only switched the screen on */
        ;
    else if (event == BEST1700_PRESS) {
        if (tap_pending) {
            tap_pending = false;
            press(APP_DOUBLE, 3, tap_dark);
        } else {
            tap_pending = true;
            tap_dark = dark;
            tap_at = now;
        }
    } else if (event == BEST1700_LONG_PRESS) {
        tap_pending = false;
        press(APP_HOLD, 11, dark);
    } else if (event == BEST1700_FORWARD)
        press(APP_UP, 2, dark);         /* firmware 107 calls the sensor's positive counts "up"; the app turns that round if the wearer likes */
    else if (event == BEST1700_BACKWARD)
        press(APP_DOWN, 1, dark);
    leave();
}
#endif
