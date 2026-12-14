/* rayneo_report.c on this computer: the link and the boot code are stand-ins. Prints the answers, one a line; the log pieces in hex. */
#include <errno.h>
#include <limits.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "boot.h"
#include "display.h"
#include "input.h"
#include "motion.h"
#include "power.h"
#include "rayneo_link.h"
#include "rayneo_report.h"

static struct boot_record now, last;
static bool has_last, full, gauges = true, stuck;
static char text[40000];
static uint32_t oldest, end;
static rayneo_link_receive_fn *handler[8];

const char *boot_profile(void) { return "TRIAL 300S"; }
const char *boot_source(void) { return "0123456789012345678901234567890123456789"; }
unsigned boot_trial_left(void) { return 271; }
const struct boot_record *boot_now(void) { return &now; }
const struct boot_record *boot_last(void) { return has_last ? &last : NULL; }

bool boot_stuck(void) { return stuck; }
uint32_t boot_time_ms(void) { return full ? UINT32_MAX : 4711; }
uint32_t boot_idle_ms(uint32_t *wakes) { *wakes = full ? UINT32_MAX : 4600; return full ? UINT32_MAX : 4500; }
struct mallinfo mallinfo(void) { return full ? (struct mallinfo){INT_MAX, INT_MAX} : (struct mallinfo){900000, 800000}; }
unsigned display_level(void) { return 127; }
unsigned brightness_index(void) { return 7; }
bool brightness_is_auto(void) { return true; }

void boot_reset(enum boot_reason reason)
{
    printf("reset %d\n", reason);
    exit(0);
}

/* Either plain values or the longest numbers there are. */
void input_status(struct input_status *out)
{
    memset(out, 0xff, sizeof *out);
    out->light = out->pressed = out->folded = out->crown = out->vsensor = true;
    out->counts = INT_MIN;
    out->lux = 99999999.0f;
    if (!full) *out = (struct input_status){.light = true, .crown_id = 0xa1, .counts = -1234, .lux = 45.67f, .i2c_errors = 3, .boost = -5, .lock_misses = 2};
}
void power_status(struct power_status *out)
{
    memset(out, 0xff, sizeof *out);
    out->source = true;
    for (int i = 0; i < 2; i++) out->cell[i] = (struct power_cell){.level = 65535, .mv = 65535, .ma = -32768, .celsius = -128, .status = 65535, .protection = 65535};
    out->percent = out->state = INT_MIN;
    if (!full) *out = (struct power_status){.cell = {{.mv = 3900, .ma = -21, .celsius = 24, .level = 20000, .status = 2}, {.mv = 3910, .ma = -19, .celsius = 25, .level = 20100}}, .percent = 77,
                                            .state = POWER_OK, .readings = 5};
}
int power_now(struct power_now *out)
{
    memset(out, 0, sizeof *out);
    out->cell[0].present = true;
    out->cell[1].present = full;
    out->cell[0].ua = out->cell[1].ua = full ? INT_MIN : -20500;
    out->cell[0].average_ua = out->cell[1].average_ua = full ? INT_MIN : -18000;
    out->cell[0].mv = out->cell[1].mv = full ? 65535 : 3905;
    return gauges ? 0 : -EBUSY;
}
void display_status(struct display_status *out)
{
    memset(out, 0xff, sizeof *out);
    out->soft_spi = out->factory = out->calibrated = false;
    out->error = INT_MIN;
    if (!full) *out = (struct display_status){.state = 1, .id = 0x87, .frames = 12};
}
void motion_status(struct motion_status *out)
{
    memset(out, 0xff, sizeof *out);
    out->running = out->factory = true;
    out->angle = out->tilt = -180;
    if (!full) *out = (struct motion_status){.chip = MOTION_ICM45608, .id = 0x81, .running = true, .angle = -12.34f, .tilt = 5.5f, .samples = 99};
}

size_t boot_log_read(uint32_t *from, char *out, size_t size)
{
    if (*from < oldest) *from = oldest;
    if (*from > end) *from = end;
    if (size > end - *from) size = end - *from;
    memcpy(out, text + *from, size);
    return size;
}

int rayneo_link_attach(uint8_t business, uint32_t kind, rayneo_link_receive_fn *receive, rayneo_link_reset_fn *reset)
{
    (void)reset;
    if (business != RAYNEO_LINK_REPORT || kind >= 8 || handler[kind]) return -1;
    handler[kind] = receive;
    return 0;
}

bool rayneo_link_number(const struct rayneo_link_message *m, const char *key, int64_t *value)
{
    char form[32];
    long long number;
    snprintf(form, sizeof form, "{\"%s\":%%lld", key);
    if (sscanf(m->text, form, &number) != 1) return false;
    *value = number;
    return true;
}

int rayneo_link_send_message(uint8_t business, uint32_t kind, const char *json, const void *data, size_t size)
{
    printf("%d %u %s ", business, (unsigned)kind, json);
    for (size_t i = 0; i < size; i++) printf("%02x", ((const uint8_t *)data)[i]);
    putchar('\n');
    return 0;
}

static void ask(uint32_t kind, const char *json)
{
    struct rayneo_link_message m = {.business = RAYNEO_LINK_REPORT, .kind = kind, .text = json, .text_size = strlen(json)};
    handler[kind](&m);
}

int main(void)
{
    if (rayneo_report_start()) return 1;
    now.boots = 7;
    now.notes[BOOT_NOTE_PMU] = 0x18f00650;
    now.notes[BOOT_NOTE_NOR_REMAP] = 2;
    now.entry_pins[1] = 0x3800;
    now.analog = (struct analog_boot){.result = -5, .stage = 4, .intact = 1, .clock = {1}, .entry = {{0x2c16, 0x0800, 0x1000, 0x1000}}, .range = {1, 2},
                                      .delay = {{0x104, 0x105}, {0x100, 0x100}, {0x104, 0x105}, {0x100, 0x100}}, .works = {0xe, 0x1f, 7}, .stride = 4, .side = 3, .window = {{0, 2}, {1, 2}}, .dll_slow = 0x48, .dll_back = 0x4a,
                                      .wrong = {0, ANALOG_NOT_TRIED, 3}, .wrong_at = {0, 0, 0x3a100010}, .us = 61};
    now.memory_checks = 9;
    ask(3, "");                                         /* no run before this one */
    has_last = true;
    memset(&last, 0xff, sizeof last);                   /* the longest numbers there are, text without an end */
    memset(last.file, '"', sizeof last.file);
    memset(last.text, '\\', sizeof last.text);
    now = last;
    ask(3, "{}");
    for (unsigned i = 0; i < sizeof text; i++) text[i] = (char)(i * 7 + i / 256);
    oldest = 20000;
    end = 23000;
    char from[32];
    for (uint32_t at = 0, i = 0; i < 4; i++, at = at < oldest ? oldest + 1024 : at + 1024) {
        snprintf(from, sizeof from, "{\"from\":%u}", (unsigned)at);
        ask(4, from);
    }
    ask(4, "{\"from\":-5}");
    ask(4, "nonsense");
    ask(5, "");
    gauges = false;
    ask(5, "{}");
    gauges = full = true;
    ask(5, "{}");
    ask(6, "");
    ask(6, "{\"end\":0}");
    stuck = true;
    ask(6, "{\"end\":1}");
    stuck = false;
    ask(6, "{\"end\":1}");
    return 1;                                           /* that one resets */
}
