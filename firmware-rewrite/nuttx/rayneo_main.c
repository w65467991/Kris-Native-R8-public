/* Starts every part of the firmware and connects crown, button, fold and battery to the screen and the pages.
 *
 * Threads: this one takes the input events and decides whether the screen is on; `pages` draws and runs the pages' timers; the link has
 * its own (rayneo_ble.c, rayneo_link.c); `services` starts what may take long and ends; `memory` tries PSRAM once a minute. Each driver is a file of bsp/ that the build can
 * leave out. One that fails says so in the log and in its own status, and the rest goes on. */
#include <nuttx/config.h>

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app_settings.h"
#include "best1700_io.h"
#include "boot.h"
#include "input.h"
#include "kris_graphics.h"
#include "kris_lens.h"
#include "rayneo_ble.h"
#include "rayneo_link.h"
#include "rayneo_release.h"
#if BSP_DSP
#include "dsp.h"
#if BSP_BTH
#include "bth.h"
#endif
#endif
#ifdef BSP_DISPLAY
#include "display.h"
#endif
#ifdef BSP_POWER
#include "power.h"
#endif
#ifdef BSP_MOTION
#include "motion.h"
#endif
#ifdef RAYNEO_AUDIO
#include "rayneo_audio.h"
#endif
#ifdef RAYNEO_REPORT
#include "rayneo_report.h"
#endif
#ifdef RAYNEO_UPDATE
#include "rayneo_update.h"
#endif

__attribute__((section(".rayneo_build"), used))
static const char build_info[] = "\nCHIP=best1700\nPROJECT=Independent NuttX Kris Native HUD\n";

#ifdef CONFIG_SYSTEM_NSH
int nsh_main(int argc, char **argv);
#endif

enum { SCREEN_MS = 15000, WAIT_MS = 500 };

static void say(const char *what, long result)
{
    char line[64];
    snprintf(line, sizeof(line), "AP-NUTTX: %s %ld\r\n", what, result);
    boot_write(line);
}

/* Threads of one priority do not take turns (CONFIG_RR_INTERVAL=0). So what may compute or wait for a chip for seconds is below the three that
   feed the watchdog: a NAND that is slow to mount would otherwise end every run, also that of a stuck image. */
enum { FEEDS = SCHED_PRIORITY_DEFAULT, MAY_BE_SLOW = SCHED_PRIORITY_DEFAULT - 20, LAST = 40 };

static void start_thread(const char *name, int level, void *(*run)(void *))
{
    pthread_t thread;
    pthread_attr_t attributes;
    struct sched_param priority = {.sched_priority = level};
    pthread_attr_init(&attributes);
    pthread_attr_setschedparam(&attributes, &priority);
    pthread_attr_setinheritsched(&attributes, PTHREAD_EXPLICIT_SCHED);
    int error = pthread_create(&thread, &attributes, run, NULL);
    if (error)
        say(name, error);
    else
        pthread_detach(thread);
}

static char battery_line[64];           /* on the stuck page */

/* True when the line has to be drawn again. */
static bool battery_news(void)
{
#ifdef BSP_POWER
    char line[sizeof(battery_line)];
    struct power_status battery;
    power_status(&battery);
    if (!battery.readings || battery.percent < 0)
        snprintf(line, sizeof(line), "读不到电量");
    else
        snprintf(line, sizeof(line), "电量 %d%%%s", battery.percent, battery.ma > 0 ? "，正在充电" : battery.source ? "，已接充电器" :
                 battery.percent <= POWER_LOW_PERCENT ? "，请接充电器" : "");
    if (strcmp(line, battery_line)) {
        strcpy(battery_line, line);
        return true;
    }
#endif
    return false;
}

/* boot_stuck(): this image was not on trial and found no way back to the old firmware. Say so and keep Bluetooth going: the phone can
 * still send a firmware. */
static void stuck_page(void)
{
    char line[80];
    const struct boot_record *now = boot_now();
    kg_clear();
    kg_text(20, 24, 500, 30, 15, "没能回到原来的系统");
    snprintf(line, sizeof(line), "请用手机重新安装固件。");
#ifdef RAYNEO_UPDATE
    int percent;
    enum ota_receive_phase phase = rayneo_update_phase(&percent);
    if (phase == OTA_RECEIVE_PREPARING || phase == OTA_RECEIVE_FILES)
        snprintf(line, sizeof(line), "正在接收固件 %d%%", percent);
    else if (phase == OTA_RECEIVE_CHECKING || phase == OTA_RECEIVE_RESTART)
        snprintf(line, sizeof(line), "固件已收到，正在重启安装");
    else if (phase == OTA_RECEIVE_FAILED)
        snprintf(line, sizeof(line), ota_receive_kept() ? "电量不足。充电后用手机再刷一次，不用重传。" : "没有装上，请用手机再试一次。");
#endif
    kg_text(20, 78, 500, 20, 11, line);
    snprintf(line, sizeof(line), "代码 %lu %ld %08lx %08lx %08lx", (unsigned long)now->rescues, (long)(int32_t)now->rescue_result,
             (unsigned long)now->flag_magic, (unsigned long)now->flag_state, (unsigned long)now->flag_attempts);
    kg_text(20, 118, 500, 20, 8, line);
    battery_news();
    kg_text(20, 158, 500, 20, 11, battery_line);
    best1700_scanout();
}

/* The sensor sleeps while the temples are folded and while neither the wearer nor the phone wants to know of a raised head. */
static void watch_head(bool folded)
{
#if defined(BSP_MOTION) && (!defined(BSP_BTH) || !BSP_BTH)
    unsigned degrees = app_wearer.degrees;
    motion_raise(!folded && (app_wearer.raise || app_wearer.watch), degrees < 5 ? 5 : degrees > 45 ? 45 : degrees);
#else
    (void)folded;
#endif
}

static void *pages(void *arg)
{
    const struct timespec pause = {.tv_nsec = 1000000L * WAIT_MS};
    for (;;) {
        boot_alive(BOOT_PART_UI);       /* the watchdog is fed only while this loop, the one below and the link's go round */
        if (boot_stuck()) {
            nanosleep(&pause, NULL);
            continue;
        }
#ifdef BSP_POWER
        int64_t utc;
        kris_lens_clock(clock_unix(&utc) ? 0 : utc, rayneo_link_zone());
#endif
        kris_lens_run(WAIT_MS);
    }
    return arg;
}

#if BOOT_ALLOW_CONFIRM && defined(RAYNEO_UPDATE)
/* boot_confirm() is final: whatever is broken then can only be repaired by the next package. So the one condition is that this way is there, after
   20 s and with a battery that lasts for the write. The app asks the receiver after each installation, six times in 30 s, so it comes by itself.
   Until then any reset brings the old firmware back. */
static void stay(void)
{
    for (int tries = 0; tries < 3;) {
        struct power_status battery;
        sleep(1);
        power_status(&battery);
        if (boot_time_ms() < 20000 || !rayneo_update_possible() || battery.state == POWER_UNKNOWN || battery.state >= POWER_END)
            continue;
        if (!boot_confirm())
            return;
        tries++;
    }
}
#endif

#if BOOT_ANALOG
/* PSRAM was set up cold; radio, panels and the wearer warm it. Below everybody else. */
static void *memory(void *arg)
{
    sleep(20);
    for (;;) {
        boot_memory_check();
        sleep(60);
    }
    return arg;
}
#endif

/* What may take long or needs the link, in a thread of its own: it must not hold up the loops that feed the watchdog. */
static void *services(void *arg)
{
#ifdef BSP_POWER
    say("battery", power_init());
#endif
#if defined(BSP_BTH) && BSP_BTH
    io_log("motion: BTH owns bus 1\n");
#elif defined(BSP_MOTION)
    say("motion", motion_init());
    struct input_status input;
    input_status(&input);
    watch_head(input.folded);
#endif
    const struct timespec pause = {.tv_nsec = 100000000};
    while (boot_now()->stage < BOOT_STAGE_LINK)         /* rayneo_link_start() replaces what is attached before it */
        nanosleep(&pause, NULL);
#ifdef APP_SETTINGS
    say("settings", app_settings_start());
#endif
#ifdef RAYNEO_REPORT
    say("report", rayneo_report_start());
#endif
#ifdef RAYNEO_AUDIO
    say("microphones", rayneo_audio_start());
#endif
#ifdef RAYNEO_UPDATE
    int update = rayneo_update_start();
    say("update receiver", update);
#endif
#if BSP_DSP_TRIAL
#ifdef RAYNEO_AUDIO
    rayneo_audio_trial_forward();
#endif
#elif BSP_DSP
#if BSP_BTH
    bth_start();
#endif
#ifdef RAYNEO_AUDIO
    dsp_ladder(rayneo_audio_probe);
#else
    dsp_ladder(NULL);
#endif
#endif
#if BOOT_ALLOW_CONFIRM && defined(RAYNEO_UPDATE)
    if (!update)
        stay();
#endif
    return arg;
}

/* ---- screen ------------------------------------------------------------------------------------------- */

static void picture(void)
{
    if (boot_stuck())
        stuck_page();
    else
        kris_lens_present();
}

#ifdef BSP_POWER
static struct idle idle;                /* the rule for the screen: power.h */
static enum app_cause why;              /* of the next change of the screen, when somebody asked for it */
#endif
static struct app_rule phone;           /* what the phone wants of the screen while its page is open */

/* True while there is something the wearer wants to see. */
static bool working(void)
{
    if (!boot_stuck())
        return kris_lens_busy();
#ifdef RAYNEO_UPDATE
    static int seen;
    int percent;
    enum ota_receive_phase phase = rayneo_update_phase(&percent);
    if (seen != (int)phase * 1000 + percent) {
        seen = (int)phase * 1000 + percent;
        stuck_page();
    }
    return phase != OTA_RECEIVE_IDLE && phase != OTA_RECEIVE_FAILED;
#else
    return false;
#endif
}

/* Switches the screen, and sends the picture again when the panel has lost it. */
static void screen(void)
{
#ifdef BSP_DISPLAY
    static bool lit = true;
    static uint32_t repairs;
    static unsigned step;
    struct display_status status;
#ifdef BSP_POWER
    static uint32_t asked;
    uint32_t now = boot_time_ms();
    if (now - asked >= 2000) {
        struct power_status battery;
        asked = now;
        power_status(&battery);
        /* A stuck image goes on at a low battery, and its page says what to do: dark for good only when empty or too warm. */
        idle_feed(&idle, now, battery.state >= (boot_stuck() ? POWER_EMPTY : POWER_END) ? IDLE_POWER_BAD : IDLE_POWER_GOOD);
        kris_lens_battery(battery.readings ? battery.percent : -1);
        if (boot_stuck() && lit && battery_news())
            stuck_page();
    }
    bool busy = working();              /* on a page of ours */
    kris_lens_rule(&phone);
    if (boot_stuck())
        phone.open = false;
    if (busy && !phone.open && !idle.keep)
        idle_feed(&idle, now, IDLE_MESSAGE);
    idle.keep = phone.open ? phone.keep : busy;
    idle.timeout_ms = phone.open ? phone.timeout_ms : SCREEN_MS;
    idle.raise = app_wearer.raise;
    if (phone.open && phone.again)
        idle.since_ms = now;
    if (phone.open && phone.wish == APP_SCREEN_ON && idle_feed(&idle, now, IDLE_MESSAGE))
        why = APP_PHONE;
    if (phone.open && phone.wish == APP_SCREEN_OFF && idle.on) {
        idle.on = false;
        why = APP_PHONE;
    }
#ifdef APP_SETTINGS
    if (app_settings_wish())
        idle_feed(&idle, now, IDLE_MESSAGE);
#endif
    watch_head(idle.folded);
    if (idle_screen(&idle, now) != lit) {
        lit = !lit;
        say(lit ? "screen on" : "screen off", display_power(lit));
        if (!lit && why != APP_PHONE)
            why = idle.folded ? APP_FOLD : idle.power_bad ? APP_OTHER : APP_IDLE;
        kris_lens_screen(lit, why);
        why = APP_OTHER;
        if (lit)
            picture();
    }
#ifdef APP_SETTINGS
    app_settings_tell(lit, idle.folded);
#endif
#endif
    if (brightness_index() != step) {
        step = brightness_index();
        say("brightness", (long)step);
    }
    display_status(&status);
    if (status.repairs != repairs) {
        repairs = status.repairs;
        say("panel started again", (long)repairs);
        if (lit)
            picture();
    }
#endif
}

/* True: this event only switched the screen on, or there is nothing to see. */
static bool wakes(enum input_type type, int value)
{
#ifdef BSP_POWER
    uint32_t now = boot_time_ms();
    if (type == INPUT_FOLD) {
        idle_feed(&idle, now, value ? IDLE_FOLDED : IDLE_OPEN);
        kris_lens_fold(value);
    } else if (type == INPUT_HEAD_UP) {
        if (idle_feed(&idle, now, IDLE_RAISE))
            why = APP_RAISE;
        kris_lens_head_up();
    } else if (type == INPUT_WHEEL && phone.open && !idle_screen(&idle, now))
        return true;                    /* firmware 107's rule for the phone's page: a turn does not light it */
    else if (idle_feed(&idle, now, IDLE_USE)) {
        why = APP_CROWN;
        return true;
    } else if (!idle_screen(&idle, now))
        return true;
#endif
    return false;
}

/* ---- crown and button --------------------------------------------------------------------------------- */

static void take(const struct input_event *event)
{
#if defined(BSP_BTH) && BSP_BTH
    if (event->type == INPUT_HEAD_DOWN)
        return;
#endif
    static bool pressed, began_dark;    /* a press without a hold so far; it woke the screen */
    bool dark = wakes(event->type, event->value);
    enum best1700_input gesture = BEST1700_NONE;
    if (event->type != INPUT_PRESS && event->type != INPUT_RELEASE && event->type != INPUT_WHEEL)
        io_log("input: event %d value %d\n", event->type, event->value);
    switch (event->type) {
    case INPUT_WHEEL:
        gesture = event->value > 0 ? BEST1700_FORWARD : BEST1700_BACKWARD;
        break;
    case INPUT_PRESS:
        pressed = true;
        began_dark = dark;
        break;
    case INPUT_RELEASE:
        gesture = pressed ? BEST1700_PRESS : BEST1700_NONE;     /* the pages tell one press from two themselves */
        dark = began_dark;
        pressed = false;
        break;
    case INPUT_HOLD:
        gesture = pressed ? BEST1700_LONG_PRESS : BEST1700_NONE;
        dark = began_dark;
        pressed = false;
        break;
    default:
        break;
    }
    if (gesture == BEST1700_NONE)
        return;
    if (!boot_stuck())
        kris_lens_input(gesture, dark); /* the phone's page wants to know of a hold that began in the dark */
    else if (!dark)
        stuck_page();
}

int rayneo_main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    boot_stage(BOOT_STAGE_MAIN);
    boot_write("AP-NUTTX: boot\r\n");

    /* The PMU resets the chip after 10 s on the key, without this processor: the way out when the bus hangs. The stock's value. Its type decides how
       bt.c talks to it. Its bus is shared with the other processors and may be taken for a moment. */
    uint16_t pmu[2] = {0, 0};
    int error = 1, held = 1;
    for (int i = 0; i < 5 && error; i++)
        if (!(error = io_pmu_read(0, &pmu[0])))
            error = io_pmu_read(1, &pmu[1]);
    for (int i = 0; i < 5 && held; i++)
        held = input_hold_reset(10);
    say("key-hold reset", held);
    boot_note(BOOT_NOTE_PMU, (uint32_t)pmu[0] << 16 | pmu[1]);
    io_log("pmu %04x %04x, error %d\n", pmu[0], pmu[1], error);
    say("crown and button", input_init());
    io_i2c2_start();
    board_version_init();
    boot_stage(BOOT_STAGE_BOARD);

#ifdef BSP_DISPLAY
    say("display", display_power(true));
#endif
    input_probe_boost();
    kris_lens_reset();
    if (boot_stuck())
        stuck_page();
    boot_stage(BOOT_STAGE_DISPLAY);
    start_thread("pages", FEEDS, pages);
#ifdef CONFIG_SYSTEM_NSH
    if (task_create("nsh", CONFIG_SYSTEM_NSH_PRIORITY, CONFIG_SYSTEM_NSH_STACKSIZE, nsh_main, NULL) < 0)
        boot_write("AP-NUTTX: cannot start console\r\n");
#endif
    start_thread("Bluetooth", FEEDS, rayneo_ble_start);        /* of this task group, so it survives its own setup */
#ifdef BSP_POWER
    idle_init(&idle, boot_time_ms(), SCREEN_MS);
#endif
    start_thread("services", MAY_BE_SLOW, services);
#if BOOT_ANALOG
    start_thread("memory", LAST, memory);
#endif

    for (;;) {
        struct input_event event;
        boot_alive(BOOT_PART_INPUT);
        if (input_read(&event, WAIT_MS) == 0 && event.type)      /* type 0: app_port_changed(), screen() has something to do */
            take(&event);
        screen();
    }
}
