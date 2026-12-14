/* Connects the update receiver to the link, the battery, the clock and the reset. */
#include <stdatomic.h>
#include <syslog.h>

#include "boot.h"
#include "ota_receive.h"
#include "power.h"
#include "rayneo_link.h"
#include "rayneo_update.h"
#include "storage.h"

static atomic_bool answered;

static int send(const void *payload, size_t size)
{
    int result = rayneo_link_send(RAYNEO_LINK_UPDATE, payload, size);
    if (!result) answered = true;
    return result;
}

bool rayneo_update_possible(void)
{
    struct storage_status nand;
    storage_get_status(&nand);
    return STORAGE_WRITES && BOOT_ALLOW_RECOVERY && answered && nand.map == STORAGE_MAP_LOADED;
}

static int battery_percent(void)
{
    struct power_status now;
    power_status(&now);
    return now.percent;
}

static int64_t wall_ms(void)
{
    int64_t seconds;
    return clock_unix(&seconds) ? 0 : seconds * 1000;
}

static atomic_int state;

enum ota_receive_phase rayneo_update_phase(int *percent)
{
    int now = state;
    *percent = now % 1000;
    return now / 1000;
}

static void show(enum ota_receive_phase phase, int percent, const char *text)
{
    static int last = -1;
    int now = phase * 1000 + percent / 10;
    state = phase * 1000 + percent;
    if (now == last) return;
    last = now;
    static const char *const names[] = {"idle", "preparing", "files", "checking", "restart", "failed"};
    syslog(LOG_INFO, "update: %s %d %% %s\n", names[phase], percent, text);
}

static const struct ota_receive_port port =
{
    .send = send, .battery_percent = battery_percent, .reset = boot_enter_installer, .wall_ms = wall_ms, .show = show,
    .os_version = "Strix OS 1.0.4.12",      /* of the package we are in; our app compares it with the one it has flashed */
    .language = "zh",
};

static void receive(const struct rayneo_link_message *m) { ota_receive_message(m->payload, m->payload_size); }

int rayneo_update_start(void)
{
    int mounted = storage_mount();
    if (mounted) syslog(LOG_ERR, "update: NAND %d\n", mounted);
    int result = ota_receive_start(&port);
    if (!result) result = rayneo_link_attach(RAYNEO_LINK_UPDATE, RAYNEO_LINK_REST, receive, ota_receive_reset);
    return result ? result : mounted;
}
