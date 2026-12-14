#include "app_settings.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_lens.h"
#include "input.h"
#include "power.h"
#include "rayneo_ble.h"
#include "rayneo_link.h"

enum { STATUS = 1, STATUS_SET, REPORT, SETTINGS, SETTINGS_SET, SETTINGS_ARE, VOICE = 16, VOICE_IS };   /* kinds of message */

/* What the phone has set and we only remember: the stock's shortcuts and its choice of who may wake the screen. The app puts them
   out of its way and reads them back. Our pages have no such shortcuts. */
static int direction = 1, twice, hold = 1, crown_wakes = 3;            /* as the stock has them at first */
static volatile bool lit, folded = true;
static atomic_bool wish;
static volatile int level = -1;         /* the phone's brightness while that counts; 0 is our darkest step, too */

static int brightness(void) { return brightness_is_auto() || level < 0 ? (int)brightness_index() : level; }

static int battery(void)
{
    struct power_status now;
    power_status(&now);
    return now.readings ? now.percent : -1;
}

static void answer(uint32_t kind, const char *json) { rayneo_link_send_message(RAYNEO_LINK_LAUNCHER, kind, json, NULL, 0); }

static void status(const struct rayneo_link_message *m)
{
    char json[256], charge[24] = "";
    const int percent = battery();
    struct power_status now;
    (void)m;
    power_status(&now);
    if (percent >= 0) snprintf(charge, sizeof charge, "\"battery\":%d,", percent);      /* not known: the app keeps what it has */
    snprintf(json, sizeof json, "{\"generalStatus\":{\"automaticBrightness\":%s,%s\"brightness\":%d,\"isCharging\":%s,\"screenStatus\":%d,"
             "\"hallStatus\":%d}}", brightness_is_auto() ? "true" : "false", charge, brightness(), now.source ? "true" : "false", lit, !folded);
    answer(STATUS, json);
}

static void settings(const struct rayneo_link_message *m)
{
    char json[256];
    (void)m;
    snprintf(json, sizeof json, "{\"generalSettings\":{\"crownConfig\":{\"direction\":%d,\"double\":%d,\"longPress\":%d},"
             "\"wakeupConfig\":{\"headupSwitch\":%d,\"headupDegree\":%d,\"crownSwitch\":%d}}}",
             direction, twice, hold, app_wearer.raise, app_wearer.degrees, crown_wakes);
    answer(SETTINGS, json);
}

static bool is(const struct rayneo_link_message *m, const char *name)
{
    char command[32];
    return rayneo_link_string(m, "cmd", command, sizeof command) && !strcmp(command, name);
}

static void set_status(const struct rayneo_link_message *m)
{
    int64_t value, mode;
    if (!is(m, "brightness_change") || !rayneo_link_number(m, "value", &value) || value < 0 || value > 17) return;
    if (rayneo_link_number(m, "mode", &mode) && mode == 1) brightness_set_auto();
    else
    {
        level = (int)value;
        brightness_set_manual(value ? (unsigned)value : 1);     /* the phone's numbers are the stock's steps */
    }
    wish = true;
    input_post(0, 0);
}

static void set_wakeup(const char *data)
{
    int64_t on, degrees, crown;
    char json[160];
    if (!rayneo_link_inner(data, "headup_switch", &on) || !rayneo_link_inner(data, "headup_degree", &degrees) || degrees < 0 || degrees > 90) return;
    if (rayneo_link_inner(data, "crown_switch", &crown)) crown_wakes = (int)(crown & 255);
    app_wearer.degrees = (uint8_t)degrees;
    app_wearer.raise = on != 0;
    input_post(0, 0);                   /* the main loop tells the sensor */
    snprintf(json, sizeof json, "{\"cmd\":\"wakeup_config\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"{\\\"headup_switch\\\":%d,"
             "\\\"headup_degree\\\":%d,\\\"crown_switch\\\":%d}\"}}", on != 0, (int)degrees, crown_wakes);
    answer(SETTINGS_ARE, json);
}

static void set_crown(const struct rayneo_link_message *m, const char *data)
{
    int64_t way, two, held;
    char json[160];
    if (!rayneo_link_number(m, "value", &way) || !rayneo_link_inner(data, "double", &two) || !rayneo_link_inner(data, "longPress", &held) ||
        (uint64_t)way > 1 || (uint64_t)two > 255 || (uint64_t)held > 255) return;
    direction = (int)way;
    twice = (int)two;
    hold = (int)held;
    snprintf(json, sizeof json, "{\"cmd\":\"crown_config\",\"payload\":{\"value\":%d,\"mode\":0,\"data\":\"{\\\"double\\\":%d,\\\"longPress\\\":%d}\"}}",
             direction, twice, hold);
    answer(SETTINGS_ARE, json);
}

static void set_settings(const struct rayneo_link_message *m)
{
    char data[160];
    int64_t utc;
    int east;
    if (rayneo_link_time(m, &utc, &east)) clock_set_unix(utc, false);           /* our own counter only, no write to the PMU */
    else if (!rayneo_link_string(m, "data", data, sizeof data)) return;
    else if (is(m, "wakeup_config")) set_wakeup(data);
    else if (is(m, "crown_config")) set_crown(m, data);
}

/* There is no wake word in this image. "Off" is therefore true, and after an "on" the app reads that it is off. */
static void voice(const struct rayneo_link_message *m)
{
    if (is(m, "set_ai_voice_wakeup"))
        answer(VOICE_IS, "{\"cmd\":\"sync_ai_settings\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"{\\\"ai_voice_wakeup\\\":0}\"}}");
}

int app_settings_start(void)
{
    static const struct { uint32_t kind; rayneo_link_receive_fn *receive; } of[] = {
        {STATUS, status}, {STATUS_SET, set_status}, {SETTINGS, settings}, {SETTINGS_SET, set_settings}, {VOICE, voice}};
    for (unsigned i = 0; i < sizeof of / sizeof *of; i++)
    {
        int error = rayneo_link_attach(RAYNEO_LINK_LAUNCHER, of[i].kind, of[i].receive, NULL);
        if (error) return error;
    }
    return 0;
}

bool app_settings_wish(void) { return atomic_exchange(&wish, false); }

/* A phone that comes asks for everything, so only what changes afterwards is said, and later while it is slow. */
void app_settings_tell(bool screen, bool temples)
{
    static int told[4];                 /* temples, screen, battery, brightness with 100 for automatic */
    static const char *const name[] = {"hall_state", "screen_status", "battery_change", "brightness_change"};
    lit = screen;
    folded = temples;
    const int now[4] = {!temples, screen, battery(), brightness() + (brightness_is_auto() ? 100 : 0)};
    for (int i = 0; i < 4; i++)
    {
        char json[96];
        if (!rayneo_link_registered()) told[i] = now[i];
        if (told[i] == now[i] || now[i] < 0 || rayneo_ble_backlog() > 2048) continue;
        told[i] = now[i];
        snprintf(json, sizeof json, "{\"cmd\":\"%s\",\"payload\":{\"value\":%d,\"mode\":%d,\"data\":\"\"}}", name[i], i == 3 ? now[i] % 100 : now[i],
                 i == 3 && now[i] >= 100);
        answer(REPORT, json);
    }
}
