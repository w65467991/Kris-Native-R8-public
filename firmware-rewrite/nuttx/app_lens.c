/* The session of app_lens.h: who we are, the page and its lease, the screen rule, presses, test requests. */
#include "app_private.h"

#include <string.h>

enum { CONTROL = 0x10 };
enum { QUERY = 1, PAGE_OPEN, PAGE_CLOSE, KEEPALIVE, HEAD_ANGLE = 7, TEST = 0xa0, PANEL = 0xa2, MOTION = 0xa4, FIELDS = 0xa8 };
enum { PAGE_OK, PAGE_LEASE = 3, LEASE_MS = 120000 };
enum { ZLIB = 1, RAW = 2, READY = 4, RASTER = 16, MICROPHONE = 32, HEAD = 64, SLIDES = 2 };
enum { POLICY = 1, WAKE, SLEEP, ASK, IGNORE_WEAR, RAISE, HEAD_MODE, STANDARD_S = 15, LONGEST_S = 3600 };
enum { WEAR = 7, KNOWN_FOLD = 4, FOLDED = 8, WILL_RAISE = 32, WEAR_IGNORED = 64 };
enum { CRC = 1, DUMP, INJECT, HEARTBEAT, DUMP_CANCEL, CLOCK, DUMP_HEAD = 7, RECORD = 192 };
enum { BUTTON_CLICK = 3, BUTTON_DOUBLE, BUTTON_HOLD = 7, HEAD_SENSOR = 2 };

#ifdef __NuttX__
struct app_far app_far __attribute__((section(".psram"), aligned(32)));
#else
struct app_far app_far;
#endif
struct app_state app = {.lit = true};
uint8_t app_live[APP_PLANE];
struct app_wearer app_wearer = {.raise = true, .degrees = 15};

#ifndef APP_BUILD
#include "rayneo_release.h"
#define APP_BUILD RAYNEO_BLE_REVISION
#endif

/* ---- messages for the phone ---- */

static uint8_t queue[4096];             /* [size][bytes] */
static size_t queue_from, queue_size;
static uint32_t queue_lost;

void app_reply(const void *data, size_t size)
{
    const uint8_t *p = data;
    if (queue_size + 1 + size > sizeof queue) { queue_lost++; return; }
    queue[(queue_from + queue_size++) % sizeof queue] = (uint8_t)size;
    while (size--) queue[(queue_from + queue_size++) % sizeof queue] = *p++;
}

size_t app_lens_next(uint8_t out[256])
{
    if (!queue_size) return 0;
    size_t size = queue[queue_from];
    for (size_t i = 0; i < size; i++) out[i] = queue[(queue_from + 1 + i) % sizeof queue];
    queue_from = (queue_from + 1 + size) % sizeof queue;
    queue_size -= 1 + size;
    return size;
}

/* ---- who we are ---- */

static struct { uint32_t events; uint8_t mode; } head;

static void ident(const struct app_board *board)
{
    uint8_t r[80] = {0x11, app_revision}, *p = r + 2;
    static const char name[] = "KRIS-NUTTX/" APP_BUILD;
    const size_t length = sizeof name <= 60 ? sizeof name : 60;
    p = app_put(app_put(app_put(p, APP_W, 2), APP_H, 2), 240, 2);
    p = app_put(app_put(p, 0, 2), app_revision, 2);         /* no store for objects */
    *p++ = ZLIB | RAW | READY | RASTER | (board->microphone ? MICROPHONE : 0) | (board->head ? HEAD : 0);
    memcpy(p, name, length);
    p += length;
    p[-1] = 0;
    *p++ = 0;                                           /* no letters of our own */
    *p++ = 1 | 2 | 4 | (app_motion_ops & SLIDES ? 8 : 0);       /* test requests: screen, inject, heartbeat, motion clock */
    *p++ = app_motion_ops;                              /* never sprites */
    app_reply(r, (size_t)(p - r));
}

static void diagnosis(const struct app_board *board)    /* 81 bytes as revision 105, 167 as 107 */
{
    uint8_t r[167] = {0x15, 2}, *p = r + 10;
    union { float f; uint32_t u; } angle = {.f = app_wearer.degrees};
    uint32_t heap[4];
    *p++ = 1;
    p = app_put(p + 2 + 4, app_port_ms(), 4);
    app_port_heap(heap);
    for (int i = 0; i < 4; i++) p = app_put(p, heap[i], 4);
    p = app_put(p + 2 + 8 + 4, head.events, 4);
    *p++ = head.events ? 2 : 0;                         /* the last one was "up" */
    *p++ = app_wearer.degrees;
    *p++ = app_wearer.watch ? 1 : 0;                    /* the angle counts */
    p = app_put(p, (uint32_t)board->pitch, 2) + 2 + 1 + 1 + 1;
    *p++ = board->head;
    *p++ = board->starts != 0;
    *p++ = board->watching;
    p += 1;
    *p++ = 3;
    p += 3;
    p = app_put(p, angle.u, 4);
    *p = 1;
    const bool sound = app_port_sound(r + 81);
    app_put(r + 165, app.wheel_dropped, 2);
    app_reply(r, sound ? sizeof r : 81);
}

static void page(unsigned reason)
{
    const uint8_t r[3] = {0x13, app.open, (uint8_t)reason};
    app_reply(r, sizeof r);
}

/* ---- screen ---- */

static struct
{
    bool sleeps;                        /* after idle_s without crown or button; else it stays on */
    uint16_t idle_s, hold_s;            /* hold_s: the time of one wake by the phone */
    uint8_t wish, wear;
    bool again;
    uint32_t ignore_until;
    bool ignore;
    uint16_t held, power_on;
} rule;

static uint8_t wear(void)
{
    return (uint8_t)(KNOWN_FOLD | (app.folded ? FOLDED : 0) | (app_wearer.raise ? WILL_RAISE : 0) | (rule.ignore ? WEAR_IGNORED : 0));
}

static void panel(unsigned op, unsigned status, bool on, unsigned cause, const struct app_board *board)
{
    uint8_t r[44] = {0xa9, (uint8_t)op, (uint8_t)status, on, (uint8_t)cause, rule.sleeps}, *p;
    uint32_t now = app_port_ms(), d = now - app.since;
    p = app_put(app_put(r + 6, rule.idle_s, 2), now, 4);
    *p++ = wear();
    if (board)
    {
        p = app_put(app_put(p, app.on_ms + (app.lit ? d : 0), 4), app.off_ms + (app.lit ? 0 : d), 4);
        p = app_put(app_put(app_put(p, app.swallowed, 2), app.wheel_dropped, 2), rule.held, 2);
        p = app_put(p, rule.ignore ? (rule.ignore_until - now + 999) / 1000 : 0, 2);
        p = app_put(p, rule.power_on, 2) + 2;           /* never a frame of somebody else */
        *p++ = board->automatic;
        *p++ = board->automatic;
        *p++ = board->level;
        p += 4;
        *p++ = head.mode;
        *p++ = board->watching;
        *p++ = board->head ? 0 : 0xed;                  /* -ENODEV */
        *p++ = board->starts;
    }
    app_reply(r, (size_t)(p - r));
}

static void news(void)                                  /* for the main loop */
{
    app_port_changed();
}

static void panel_control(const uint8_t *p, size_t n, const struct app_board *board)
{
    unsigned op = n ? p[0] : 0, status = APP_OK, value = n > 2 ? app_u16(p + 1) : 0;
    bool on = app.lit;
    switch (op)
    {
    case POLICY:                                        /* [0 stays on, 1 sleeps][after s u16] */
        if (n < 4 || p[1] > 1 || (p[1] && (!app_u16(p + 2) || app_u16(p + 2) > LONGEST_S))) { status = APP_BAD; break; }
        rule.sleeps = p[1];
        rule.idle_s = p[1] ? (uint16_t)app_u16(p + 2) : 0;
        rule.hold_s = 0;
        rule.again = true;
        news();
        break;
    case WAKE:                                          /* [for s u16] */
        status = !app.open ? APP_CLOSED : value > LONGEST_S ? APP_BAD : app.folded ? APP_FOLDED : APP_OK;
        if (status) break;
        rule.hold_s = (uint16_t)value;
        rule.wish = APP_SCREEN_ON;
        on = true;
        news();
        break;
    case SLEEP:
        if (!app.open) { status = APP_CLOSED; break; }
        rule.wish = APP_SCREEN_OFF;
        on = false;
        news();
        break;
    case ASK: panel(op, status, on, APP_OTHER, board); return;
    case IGNORE_WEAR:                                   /* no wear sensor here: only the answer is as in 107 */
        if (n < 3 || value > LONGEST_S) { status = APP_BAD; break; }
        rule.ignore = value != 0;
        rule.ignore_until = app_port_ms() + value * 1000;
        break;
    case RAISE:
        if (n < 2 || p[1] > 1) { status = APP_BAD; break; }
        app_wearer.raise = p[1];
        news();
        break;
    case HEAD_MODE:                                     /* there is one detector; the choice is kept for the answer */
        if (n < 2 || p[1] > 2) { status = APP_BAD; break; }
        head.mode = p[1];
        break;
    default: status = APP_BAD; break;
    }
    panel(op, status, on, APP_OTHER, NULL);
}

void app_lens_screen(bool on, enum app_cause cause)
{
    uint32_t now = app_port_ms();
    if (on == app.lit) return;
    *(app.lit ? &app.on_ms : &app.off_ms) += now - app.since;
    app.since = now;
    app.lit = on;
    if (on && app.open) rule.power_on++;
    if (cause != APP_PHONE || !on) rule.hold_s = 0;
    if (!on) app_motion_asleep();
    if (app.queried) panel(0, APP_OK, on, cause, NULL);
}

void app_lens_fold(bool folded) { app.folded = folded; }

void app_lens_again(void)
{
    struct app_board board;
    app_port_board(&board);
    app_fields_tick(&board);
    app_show(true);
}

void app_lens_rule(struct app_rule *out)
{
    out->open = app.open;
    out->keep = !rule.sleeps;
    out->timeout_ms = (rule.hold_s ? rule.hold_s : rule.idle_s) * 1000u;
    out->wish = rule.wish;
    out->again = rule.again;
    rule.wish = APP_NOTHING;
    rule.again = false;
}

/* ---- the page ---- */

static uint32_t lease;

static void open_page(void)
{
    if (!app.open)
    {
        app.open = app.dirty = true;
        memset(app_live, 0, sizeof app_live);
        rule.sleeps = rule.again = true;
        rule.idle_s = STANDARD_S;
        rule.hold_s = rule.held = rule.power_on = 0;
        rule.wish = APP_NOTHING;
        app.on_ms = app.off_ms = 0;
        app.swallowed = app.wheel_dropped = 0;
        app.since = app_port_ms();
        app_motion_opened();
        news();
    }
    lease = app_port_ms();
    page(PAGE_OK);
}

static void close_page(void)
{
    if (!app.open) return;
    app.open = app.dirty = false;
    rule.wish = APP_NOTHING;
    app_motion_closed();
    app_fields_closed();
    news();
}

bool app_lens_open(void) { return app.open; }

/* ---- crown, button, head ---- */

static void gesture(unsigned type, unsigned source)
{
    uint8_t r[7] = {7, (uint8_t)type, (uint8_t)source};
    app_put(r + 3, app_port_ms(), 4);
    app_reply(r, sizeof r);
}

void app_lens_input(enum app_input input, bool dark)
{
    if (input == APP_HEAD)
    {
        head.events++;
        if (app.queried) gesture(12, HEAD_SENSOR);
        return;
    }
    if (!app.open) return;
    rule.hold_s = 0;                                    /* the wearer uses it: the usual time again */
    switch (input)
    {
    case APP_CLICK:
    case APP_DOUBLE:
        if (dark) app.swallowed++;                      /* it was for the screen */
        else if (input == APP_CLICK) gesture(0, BUTTON_CLICK);
        else gesture(3, BUTTON_DOUBLE);
        break;
    case APP_HOLD: gesture(11, BUTTON_HOLD); break;     /* also from the dark: it calls Kris */
    default:
        if (!app.lit) app.wheel_dropped++;
        else gesture(input == APP_UP ? 1 : 2, 0);
    }
}

/* ---- test requests ---- */

static struct { uint8_t lenses, transfer; uint32_t at, crc; uint16_t records; } dump;
static struct { uint8_t seconds; uint16_t number; uint32_t last; } beat;

static uint32_t crc32(uint32_t crc, unsigned level, uint32_t count)     /* a pixel is a byte, 0..15; as in zlib, begins and ends inverted */
{
    static const uint32_t table[16] = {0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
                                       0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c};
    while (count--)
    {
        crc ^= level;
        crc = table[crc & 15] ^ crc >> 4;
        crc = table[crc & 15] ^ crc >> 4;
    }
    return crc;
}

static uint32_t frame_crc(void)
{
    const uint8_t *p = app_port_frame();
    uint32_t crc = UINT32_MAX;
    for (unsigned y = 0; y < APP_H; y++, p += APP_PITCH)
        for (unsigned i = 0; i < APP_ROW; i++) crc = crc32(crc32(crc, p[i] >> 4, 1), p[i] & 15, 1);
    return ~crc;
}

static void test_reply(unsigned op, unsigned status, unsigned argument)
{
    const uint8_t r[4] = {0xa1, (uint8_t)op, (uint8_t)status, (uint8_t)argument};
    app_reply(r, sizeof r);
}

static void screen(unsigned transfer, unsigned lens, unsigned status, uint32_t crc, unsigned records)
{
    uint8_t r[22] = {0xa3, (uint8_t)transfer, (uint8_t)lens, (uint8_t)status};          /* one picture for both eyes, not shifted */
    r[5] = (uint8_t)((app.open ? 2 | 4 : 0) | (app.open && app.dirty && !(app.lit && app_motion_slides()) ? 8 : 0) | (app.lit ? 16 : 0));
    app_put(app_put(app_put(app_put(app_put(r + 8, APP_W, 2), APP_H, 2), crc, 4), APP_W * APP_H, 4), records, 2);
    app_reply(r, sizeof r);
}

static void stop_dump(void)
{
    if (dump.lenses) screen(dump.transfer, dump.lenses & 1 ? 1 : 2, 3, ~dump.crc, dump.records);
    dump.lenses = 0;
}

static void dump_lens(void)
{
    dump.at = dump.records = 0;
    dump.crc = UINT32_MAX;
}

static unsigned pixel(const uint8_t *frame, uint32_t at) { return app_pixel(frame + at / APP_W * APP_PITCH, (int)(at % APP_W)); }

static void dump_record(void)                           /* [a5][transfer][lens][offset u32][runs]: whole runs only */
{
    const uint8_t *frame = app_port_frame();
    const unsigned lens = dump.lenses & 1 ? 1 : 2;
    uint8_t r[RECORD] = {0xa5, dump.transfer, (uint8_t)lens}, *p = app_put(r + 3, dump.at, 4);
    while (dump.at < APP_W * APP_H)
    {
        unsigned level = pixel(frame, dump.at);
        uint32_t count = 1;
        while (count < 0xffff && dump.at + count < APP_W * APP_H && pixel(frame, dump.at + count) == level) count++;
        if (p + (count < 16 ? 1 : count < 256 ? 2 : 4) > r + sizeof r) break;
        if (count < 16) *p++ = (uint8_t)(count << 4 | level);
        else
        {
            *p++ = (uint8_t)level;
            if (count > 255) *p++ = 0;
            p = app_put(p, count, count > 255 ? 2 : 1);
        }
        dump.crc = crc32(dump.crc, level, count);
        dump.at += count;
    }
    app_reply(r, (size_t)(p - r));
    dump.records++;
    if (dump.at < APP_W * APP_H) return;
    screen(dump.transfer, lens, frame_crc() != ~dump.crc, ~dump.crc, dump.records);     /* 1: it changed meanwhile */
    dump.lenses &= (uint8_t)~lens;
    dump_lens();
}

static void test_control(const uint8_t *p, size_t n)
{
    unsigned op = n ? p[0] : 0, argument = n > 1 ? p[1] : 0, lenses = n > 1 ? argument & 3 : 3;
    if (!n) return;
    if ((op == CRC || op == DUMP) && !lenses) op = 0;
    switch (op)
    {
    case CRC:
        if (app.dirty || !app_motion_wait()) app_show(false);           /* what came just before is on the panel then */
        uint32_t crc = frame_crc();
        for (unsigned lens = 1; lens <= 2; lens++)
            if (lenses & lens) screen(0, lens, 0, crc, 0);
        break;
    case DUMP:
        stop_dump();
        dump.transfer = dump.transfer == 255 ? 1 : dump.transfer + 1;
        dump.lenses = (uint8_t)lenses;
        dump_lens();
        test_reply(op, 0, dump.transfer);
        break;
    case DUMP_CANCEL:
        test_reply(op, 0, dump.lenses ? dump.transfer : 0);
        stop_dump();
        break;
    case INJECT:                                        /* 1 press, 2 presses, hold, up, down */
        if (argument < 1 || argument > 5) { test_reply(op, 1, argument); break; }
        test_reply(op, app.open ? 0 : 2, argument);
        app_lens_input((enum app_input)(argument - 1), false);
        if (app.open) { rule.again = true; news(); }
        break;
    case HEARTBEAT:                                     /* [seconds, 0 = none]; a beat wakes the phone's app behind another one */
        if (n < 2) { test_reply(op, 1, 0); break; }
        beat.seconds = (uint8_t)argument;
        beat.last = app_port_ms();
        test_reply(op, 0, argument);
        break;
    case CLOCK:
        if (n < 3 || !(app_motion_ops & SLIDES)) test_reply(op, 1, argument);
        else if (!app.open) test_reply(op, 2, 0);
        else test_reply(op, 0, app_motion_clock(app_u16(p + 1)));
        break;
    default: test_reply(p[0], 1, argument); break;
    }
}

/* ---- packets and time ---- */

static void control(const uint8_t *p, size_t n)         /* [number][arguments] */
{
    struct app_board board;
    app_port_board(&board);
    switch (p[0])
    {
    case QUERY:
        app.queried = true;
        rule.wear = wear();
        ident(&board);
        diagnosis(&board);
        break;
    case PAGE_OPEN: open_page(); break;
    case PAGE_CLOSE:
        close_page();
        page(PAGE_OK);
        break;
    case KEEPALIVE:
        if (!app.open) break;
        lease = app_port_ms();
        page(PAGE_OK);
        break;
    case HEAD_ANGLE:
        if (n < 2) break;
        app_wearer.degrees = p[1] > 90 ? 90 : p[1];
        app_wearer.watch = true;
        news();
        diagnosis(&board);
        break;
    case TEST: test_control(p + 1, n - 1); break;
    case PANEL: panel_control(p + 1, n - 1, &board); break;
    case MOTION: if (app_motion_ops & SLIDES) app_motion_control(p + 1, n - 1); break;         /* else silent, as 107 */
    case FIELDS:
        app_fields_tick(&board);
        app_fields_control(p + 1, n - 1);
        break;
    default: break;                                     /* compass, head sensor's raw values, display probe: not offered */
    }
}

void app_lens_receive(const uint8_t *packet, size_t size)
{
    if (size < 3) return;
    if (packet[0] & CONTROL) { control(packet + 2, size - 2); return; }
    uint16_t was = app.drawn;
    app_picture_packet(packet[0], packet[1], packet + 2, size - 2);
    if (!app.lit) rule.held += (uint16_t)(app.drawn - was);
}

static void sooner(unsigned *wait, uint32_t ms)
{
    if (ms < *wait) *wait = ms;
}

unsigned app_lens_tick(void)
{
    unsigned wait = 60000;
    uint32_t now = app_port_ms();
    if (app.open && now - lease >= LEASE_MS) { close_page(); page(PAGE_LEASE); }
    if (rule.ignore && (int32_t)(now - rule.ignore_until) >= 0) rule.ignore = false;
    if (app.queried && wear() != rule.wear) { rule.wear = wear(); panel(0, APP_OK, app.lit, WEAR, NULL); }
    if (beat.seconds && app.queried)
    {
        uint32_t period = beat.seconds * 1000u;
        if (now - beat.last >= period)
        {
            uint8_t r[8] = {0xa7};
            beat.last = now - beat.last < 2 * period ? beat.last + period : now;
            app_put(app_put(r + 1, ++beat.number, 2), now, 4);
            r[7] = (uint8_t)((app.open ? 1 : 0) | (dump.lenses ? 2 : 0) | (app.lit ? 4 : 0));
            app_reply(r, sizeof r);
        }
        sooner(&wait, period - (now - beat.last));
    }
    for (int i = 0; i < 8 && dump.lenses && queue_size < sizeof queue / 2 && app_port_room(); i++) dump_record();
    if (dump.lenses) sooner(&wait, 20);
    if (!app.open) return wait;
    struct app_board board;
    app_port_board(&board);
    app_fields_tick(&board);
    sooner(&wait, LEASE_MS - (now - lease));
    if (!app.lit) return wait;
    uint32_t motion = app_motion_wait();
    if (!motion || (app.dirty && motion == UINT32_MAX)) { app_show(false); motion = app_motion_wait(); }
    sooner(&wait, motion);
    if (board.utc) sooner(&wait, (uint32_t)(60 - board.utc % 60) * 1000);
    return wait;
}

void app_lens_reset(void)                               /* the screen, the fold and the wearer's choice stay */
{
    close_page();
    app_picture_reset();
    app.queried = false;
    app_wearer.watch = false;
    dump.lenses = 0;
    beat.seconds = 0;
    queue_size = 0;
}
