/* The firmware's main loop, pages, phone's page, settings, link and Bluetooth host as a Mac process: "emulator.py native" connects it to
   the test phone's RootCanal controller through the socket that Renode's model of the radio core uses. Everything above HCI and above the
   drivers of bsp/ is the real source. This file is the drivers: a panel that remembers its picture, crown, button and hinge by the
   bench's commands on standard input, a battery at 80 %. NuttX, our own pages' drawing and the target's timing are not in it. */
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "app_private.h"
#include "best1700_io.h"
#include "boot.h"
#include "bt.h"
#include "display.h"
#include "input.h"
#include "kris_graphics.h"
#include "kris_lens.h"
#include "kris_ui.h"
#include "motion.h"
#include "power.h"
#include "rayneo_ble.h"
#include "rayneo_link.h"

static int radio, wake_pipe[2];
static pthread_mutex_t link_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t link_work = PTHREAD_COND_INITIALIZER;
static bool link_pending;
static uint8_t answers[16][16];                 /* to vendor commands: the model of the radio core has these answers too */
static unsigned answer_in, answer_out;

static uint32_t clock_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static void put(const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size)
    {
        ssize_t n = write(radio, p, size);
        if (n <= 0) { fprintf(stderr, "radio gone\n"); exit(0); }
        p += n;
        size -= (size_t)n;
    }
}

static bool take(void *data, size_t size)
{
    uint8_t *p = data;
    while (size)
    {
        ssize_t n = read(radio, p, size);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

int bt_send(const uint8_t *h4, size_t length)
{
    uint8_t head[2] = {(uint8_t)length, (uint8_t)(length >> 8)};
    if (h4[0] == 1 && h4[2] >> 2 == 0x3f)
    {
        uint8_t reply[7] = {4, 0x0e, 4, 1, h4[1], h4[2], h4[1] == 0x77 ? 0 : 1};
        memcpy(answers[answer_in++ % 16], reply, sizeof reply);
        rayneo_ble_wake();
        return BT_OK;
    }
    put(head, 2);
    put(h4, length);
    return BT_OK;
}

unsigned bt_tx_free(void) { return BT_TX_BUFFERS; }

void bt_identity(struct bt_identity *out)
{
    memset(out, 0, sizeof *out);
    memcpy(out->classic, (const uint8_t[]){1, 0, 0, 0x4e, 0x52, 2}, 6);
    memcpy(out->le, (const uint8_t[]){1, 0, 0, 0x4e, 0x52, 0xf2}, 6);
    strcpy(out->name, "RayNeo");
    strcpy(out->serial, "TESTSERIAL00001");
    out->model = 6;
    out->colour = 3;
    out->factory = true;
}

int bt_bonds(struct bt_bond *out)
{
    memset(out, 0, BT_BONDS * sizeof *out);
    memcpy(out[0].address, (const uint8_t[]){2, 0, 0, 0x4e, 0x52, 2}, 6);
    for (int i = 0; i < 16; i++) out[0].ltk[i] = (uint8_t)(0x30 + i);          /* KEY in phone.py */
    return 1;
}

void rayneo_ble_wake(void) { (void)!write(wake_pipe[1], "", 1); }

void rayneo_link_wake(void)
{
    pthread_mutex_lock(&link_lock);
    link_pending = true;
    pthread_cond_signal(&link_work);
    pthread_mutex_unlock(&link_lock);
}

static void *link_thread(void *arg)
{
    for (;;)
    {
        pthread_mutex_lock(&link_lock);
        if (!link_pending)
        {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 300000000;
            if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
            pthread_cond_timedwait(&link_work, &link_lock, &until);
        }
        link_pending = false;
        pthread_mutex_unlock(&link_lock);
        while (rayneo_link_step(clock_ms())) {}
    }
    return arg;
}

/* ---- drivers ---- */

static struct timespec begin;
static uint32_t alive[BOOT_PARTS];
static struct boot_record record;

uint64_t boot_time_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)((t.tv_sec - begin.tv_sec) * 1000000 + (t.tv_nsec - begin.tv_nsec) / 1000 + 5000000);
}
uint32_t boot_time_ms(void) { return (uint32_t)(boot_time_us() / 1000); }
uint32_t io_ms(void) { return boot_time_ms(); }
void boot_write(const char *text) { fputs(text, stdout); fflush(stdout); }
void boot_stage(enum boot_stage stage) { record.stage = stage; }
void boot_note(unsigned index, uint32_t value) { (void)index, (void)value; }
void boot_memory_check(void) {}
const struct boot_record *boot_now(void) { return &record; }
bool boot_stuck(void) { return getenv("STUCK") != NULL; }
void boot_alive(enum boot_part part)                    /* the watchdog has 8 s; more than 3 in one round is too much here */
{
    uint32_t now = boot_time_ms();
    if (alive[part] && now - alive[part] > 3000) printf("SLOW ROUND part %d: %u ms\n", part, now - alive[part]);
    alive[part] = now;
}
void io_log(const char *format, ...) { (void)format; }
int io_pmu_read(unsigned reg, uint16_t *value) { (void)reg; *value = 0; return 0; }

static pthread_mutex_t events_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t events_there = PTHREAD_COND_INITIALIZER;
static struct input_event events[64];
static unsigned event_in, event_out;
static volatile bool folded;

bool input_post(enum input_type type, int value)
{
    pthread_mutex_lock(&events_lock);
    bool room = event_in - event_out < 64;
    if (room) events[event_in++ % 64] = (struct input_event){(uint8_t)type, (int8_t)value, boot_time_ms()};
    pthread_cond_signal(&events_there);
    pthread_mutex_unlock(&events_lock);
    return room;
}

int input_read(struct input_event *event, int timeout_ms)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += timeout_ms % 1000 * 1000000L;
    until.tv_sec += timeout_ms / 1000 + until.tv_nsec / 1000000000;
    until.tv_nsec %= 1000000000;
    pthread_mutex_lock(&events_lock);
    while (event_in == event_out)
        if (pthread_cond_timedwait(&events_there, &events_lock, &until)) break;
    bool there = event_in != event_out;
    if (there) *event = events[event_out++ % 64];
    pthread_mutex_unlock(&events_lock);
    return there ? 0 : -ETIMEDOUT;
}
void board_version_init(void) {}
int input_init(void) { return input_post(INPUT_FOLD, 0) ? 0 : -1; }
void io_i2c2_start(void) { }
void input_probe_boost(void) { }
int input_hold_reset(unsigned seconds) { (void)seconds; return 0; }
void input_status(struct input_status *out) { memset(out, 0, sizeof *out); out->folded = folded; }
void input_wheel_direction(int sign) { printf("wheel direction %d\n", sign); fflush(stdout); }

static void pause_ms(unsigned ms) { usleep(ms * 1000); }

struct pulse { unsigned length, delay; };
static void *pulse(void *arg)
{
    struct pulse p = *(struct pulse *)arg;
    free(arg);
    pause_ms(p.delay);
    input_post(INPUT_PRESS, 0);
    if (p.length >= 1000) { pause_ms(1000); input_post(INPUT_HOLD, 1); p.length -= 1000; }
    pause_ms(p.length);
    input_post(INPUT_RELEASE, 0);
    return NULL;
}

static void *commands(void *arg)                        /* the bench's lines for Renode's monitor */
{
    char line[128];
    unsigned length, delay;
    int counts;
    while (fgets(line, sizeof line, stdin))
    {
        pthread_t thread;
        delay = 0;
        if (sscanf(line, "gpio0 Pulse 1 false %u %u", &length, &delay) >= 1)
        {
            struct pulse *p = malloc(sizeof *p);
            *p = (struct pulse){length, delay};
            pthread_create(&thread, NULL, pulse, p);
            pthread_detach(thread);
        }
        else if (sscanf(line, "i2c0.ots Rotate %d", &counts) == 1) input_post(INPUT_WHEEL, counts > 0 ? 1 : -1);
        else if (!strncmp(line, "gpio0 SetInput 0 ", 17)) { folded = line[17] == 't'; input_post(INPUT_FOLD, folded); }
        else if (!strncmp(line, "head up", 7)) input_post(INPUT_HEAD_UP, 1);
        else printf("not understood: %s", line);
    }
    return arg;
}

static uint8_t panel[DISPLAY_HEIGHT][DISPLAY_ROW_BYTES];
static volatile bool panel_on;
static unsigned manual, level = 120;
int display_power(bool on) { pause_ms(on ? 200 : 4); memset(panel, 0, sizeof panel); panel_on = on; return 0; }
int display_present(const void *pixels, size_t pitch, unsigned y, unsigned rows)
{
    if (!panel_on) return -EPERM;
    if (y + rows > DISPLAY_HEIGHT) abort();
    for (unsigned i = 0; i < rows; i++) memcpy(panel[y + i], (const uint8_t *)pixels + i * pitch, DISPLAY_ROW_BYTES);
    pause_ms(4);
    return 0;
}
void display_status(struct display_status *out) { memset(out, 0, sizeof *out); }
unsigned display_level(void) { return level; }
int brightness_set_manual(unsigned index) { manual = index; printf("brightness %u\n", index); fflush(stdout); return 0; }
void brightness_set_auto(void) { manual = 0; }
bool brightness_is_auto(void) { return !manual; }
unsigned brightness_index(void) { return manual ? manual : 9; }

static bool raise_on;
int motion_init(void) { return 0; }
void motion_raise(bool on, float degrees)
{
    static float before;
    if (on != raise_on || degrees != before) { printf("raise to wake %d at %.0f degrees\n", on, degrees); fflush(stdout); }
    raise_on = on;
    before = degrees;
}
void motion_status(struct motion_status *out) { *out = (struct motion_status){.chip = MOTION_ICM45608, .running = raise_on, .threshold = 15, .starts = 1}; }
int power_init(void) { return 0; }
void power_status(struct power_status *out) { *out = (struct power_status){.percent = 80, .mv = 3900, .state = POWER_OK, .readings = 1}; }

static int64_t utc_shift;
int clock_unix(int64_t *seconds) { *seconds = time(NULL) + utc_shift; return 0; }
int clock_set_unix(int64_t seconds, bool store) { (void)store; utc_shift = seconds - time(NULL); return 0; }

/* Our own pages: only that they come back is of interest here. */
static uint8_t pixels[BEST1700_PANEL_HEIGHT * BEST1700_PANEL_PITCH];
uint32_t best1700_ticks(void) { return (uint32_t)(boot_time_us() * BEST1700_TICKS_PER_MS / 1000); }
volatile uint8_t *best1700_framebuffer(void) { return pixels; }
void best1700_scanout(void) { display_present(pixels, BEST1700_PANEL_PITCH, 0, BEST1700_PANEL_HEIGHT); }
void kris_ui_reset(void) { memset(pixels, 0x31, sizeof pixels); best1700_scanout(); }
void kris_ui_tick(void) {}
unsigned kris_ui_wait(void) { return 1000; }
bool kris_ui_busy(void) { return false; }
void kris_ui_battery(int percent) { (void)percent; }
void kris_ui_clock(int64_t utc, int east) { (void)utc, (void)east; }
void kris_ui_key(unsigned gesture) { printf("our page: key %u\n", gesture); fflush(stdout); }
void kris_ui_message(const uint8_t *payload, size_t size) { (void)payload, (void)size; }
void kg_clear(void) {}
void kg_text(int x, int y, int width, int size, unsigned bright, const char *text) { (void)x, (void)y, (void)width, (void)size, (void)bright; printf("%s\n", text); fflush(stdout); }

void rayneo_kris_send(uint8_t business, const uint8_t *data, size_t size)
{
    if (rayneo_ble_backlog() > 12288) rayneo_link_stats.late++;
    else rayneo_link_send(business, data, size);
}
void rayneo_lens_reply(const uint8_t *data, size_t size) { rayneo_kris_send(RAYNEO_LINK_LENS, data, size); }
bool rayneo_lens_room(void) { return rayneo_ble_backlog() < 2048; }

/* ---- the radio ---- */

static void lens(const struct rayneo_link_message *m) { kris_lens_receive(m->payload, m->payload_size); }
static void phone_time(const struct rayneo_link_message *m)
{
    int64_t utc;
    int east;
    if (rayneo_link_time(m, &utc, &east)) clock_set_unix(utc, false);
}

void *rayneo_ble_start(void *arg)
{
    struct bt_identity me;
    struct rayneo_link_identity identity = {0};
    static uint8_t packet[8192];
    pthread_t thread;
    bt_identity(&me);
    for (int i = 0; i < 6; i++) identity.glasses[i] = me.classic[5 - i];
    strcpy(identity.name, me.name);
    strcpy(identity.serial, me.serial);
    rayneo_link_init(&identity);
    rayneo_link_attach(RAYNEO_LINK_LENS, RAYNEO_LINK_REST, lens, kris_lens_reset);
    rayneo_link_attach(RAYNEO_LINK_LAUNCHER, 5, phone_time, NULL);
    pthread_create(&thread, NULL, link_thread, NULL);
    rayneo_ble_open();
    boot_stage(BOOT_STAGE_LINK);
    for (unsigned shown = 99;;)
    {
        uint32_t wait = rayneo_ble_run(clock_ms());
        struct pollfd fd[2] = {{.fd = radio, .events = POLLIN}, {.fd = wake_pipe[0], .events = POLLIN}};
        if (rayneo_ble_status.state != shown)
        {
            shown = rayneo_ble_status.state;
            printf("state %u, reason %02x, error %02x after %04x\n", shown, rayneo_ble_status.disconnect_reason, rayneo_ble_status.error,
                   rayneo_ble_status.failed_command);
            fflush(stdout);
        }
        poll(fd, 2, (int)wait);
        if (fd[1].revents) (void)!read(wake_pipe[0], packet, 64);
        while (answer_out != answer_in) rayneo_ble_packet(answers[answer_out++ % 16], 7);
        if (fd[0].revents)
        {
            size_t size;
            if (!take(packet, 2)) exit(0);
            size = packet[0] | (size_t)packet[1] << 8;
            if (size > sizeof packet || !take(packet, size)) exit(0);
            rayneo_ble_packet(packet, size);
        }
    }
    return arg;
}

int rayneo_main(int argc, char **argv);

int main(int argc, char **argv)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    pthread_t thread;
    if (argc != 2 || strlen(argv[1]) >= sizeof address.sun_path || pipe(wake_pipe)) return 2;
    strcpy(address.sun_path, argv[1]);
    radio = socket(AF_UNIX, SOCK_STREAM, 0);
    if (connect(radio, (struct sockaddr *)&address, sizeof address)) { perror("connect"); return 2; }
    clock_gettime(CLOCK_MONOTONIC, &begin);
    memset(&app_far, 0xa5, sizeof app_far);             /* as after a reset: not cleared */
    pthread_create(&thread, NULL, commands, NULL);
    return rayneo_main(0, NULL);
}
