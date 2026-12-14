/* The phone's page (nuttx/app_*.c) against what no phone of ours sends: damaged and random packets, records cut anywhere, commands with
   any arguments, presses and the screen at any moment, a memory that starts full of garbage. The sanitizers watch. After each session a good
   picture must still come out right. What right answers look like is checked against firmware 107 by app.py, not here. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "app_private.h"

#define CHECK(condition) do { if (condition) good++; else { printf("FAILED line %d: %s (seed %u)\n", __LINE__, #condition, seed); exit(1); } } while (0)

static unsigned good, seed, answers, shown;
static uint32_t now_ms = 5000;
static uint8_t frame[64 + APP_PLANE + 64], panel[APP_PLANE];

static uint32_t random_state = 1;
static unsigned any(unsigned limit)
{
    random_state ^= random_state << 13; random_state ^= random_state >> 17; random_state ^= random_state << 5;
    return limit ? random_state % limit : 0;
}

void app_port_board(struct app_board *b)
{
    memset(b, 0, sizeof *b);
    *b = (struct app_board){.utc = any(5) ? 1796746607 + now_ms / 1000 : 0, .zone = 480, .battery = any(9) ? 80 : -1, .level = 36, .microphone = true, .head = true};
}
void app_port_heap(uint32_t out[4]) { memset(out, 0, 16); }
bool app_port_sound(uint8_t out[84]) { memset(out, 0x5a, 84); return any(2); }
uint32_t app_port_ms(void) { return now_ms; }
uint32_t app_port_us(void) { return now_ms * 1000; }
uint8_t *app_port_frame(void) { return frame + 64; }
void app_port_show(unsigned row, unsigned rows)
{
    if (!rows || row + rows > APP_H) { printf("FAILED: shows rows %u + %u\n", row, rows); exit(1); }
    memcpy(panel + row * APP_PITCH, frame + 64 + row * APP_PITCH, rows * APP_PITCH);
    shown++;
}
void app_port_changed(void) {}
bool app_port_room(void) { return any(4) != 0; }

static void take(void)
{
    uint8_t out[256];
    size_t size;
    while ((size = app_lens_next(out))) { if (size > sizeof out) exit(1); answers++; }
}

static uint16_t crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xffff;
    while (n--)
    {
        crc ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++) crc = (uint16_t)(crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0));
    }
    return crc;
}

static z_stream packer;

/* A record with a right checksum, packed or plain, whatever the message says. */
static size_t record(uint8_t *out, const uint8_t *message, size_t size, unsigned lenses, bool packed, bool fresh)
{
    const uint16_t crc = crc16(message, size);
    size_t body = size;
    if (packed)
    {
        if (fresh) deflateReset(&packer);
        packer.next_in = (uint8_t *)message; packer.avail_in = (uInt)size;
        packer.next_out = out + 5; packer.avail_out = 70000;
        deflate(&packer, Z_SYNC_FLUSH);
        body = 70000 - packer.avail_out;
    }
    else memcpy(out + 5, message, size);
    out[0] = (uint8_t)(lenses | (packed ? 4 | (fresh ? 8 : 0) : 0));
    app_put(out + 1, (uint32_t)body, 2);
    app_put(out + 3, crc, 2);
    return 5 + body;
}

static void send(const uint8_t *data, size_t size, unsigned stream, bool damage)
{
    uint8_t packet[260];
    const unsigned part = 1 + any(240);
    for (size_t at = 0; at < size; at += part)
    {
        const size_t n = size - at < part ? size - at : part;
        packet[0] = (uint8_t)(1 | (at ? 0 : 0x80) | (at + n == size ? 0x40 : 0));
        packet[1] = (uint8_t)stream;
        memcpy(packet + 2, data + at, n);
        if (damage && !any(20)) packet[any((unsigned)n + 2)] ^= (uint8_t)(1 << any(8));
        if (damage && !any(60)) continue;
        app_lens_receive(packet, n + 2);
        if (!any(3)) { now_ms += any(30); app_lens_tick(); }
        take();
    }
}

static void control(const uint8_t *data, size_t size)
{
    uint8_t packet[64] = {0x10, (uint8_t)any(256)};
    memcpy(packet + 2, data, size);
    app_lens_receive(packet, size + 2);
    take();
}

/* A message of the picture family that is nearly right. */
static size_t message(uint8_t *out, unsigned depth)
{
    size_t n = 0;
    switch (any(depth ? 4 : 5))
    {
    case 0: out[n++] = 6; break;
    case 1: out[n++] = 3; out[n++] = (uint8_t)any(140); out[n++] = (uint8_t)any(115); out[n++] = (uint8_t)any(140); out[n++] = (uint8_t)any(115); n = (size_t)(app_put(out + n, any(16), 2) - out); break;
    case 2:
    {
        unsigned w = any(300), h = any(120), box[8] = {any(270), any(110), w, h, any(270), any(110), w, h};
        out[n++] = 9;
        if (!any(8)) box[any(8)] = any(65536);
        for (int i = 0; i < 8; i++) n = (size_t)(app_put(out + n, box[i], 2) - out);
        if (any(8)) return n;
        break;
    }
    case 3: out[n++] = (uint8_t)any(256); break;
    case 4:
        out[n++] = 8;
        out[n++] = (uint8_t)any(6);
        for (int i = any(6); i > 0; i--) { size_t inner = message(out + n + 2, 1); app_put(out + n, (uint32_t)(any(12) ? inner : any(65536)), 2); n += 2 + inner; }
        return n;
    }
    for (int i = any(300); i > 0; i--) out[n++] = (uint8_t)any(256);
    return n;
}

static uint8_t text[70000], data[80000];

/* As the app would send it, but for one byte now and then. */
static void command(const uint8_t *p, size_t n)
{
    uint8_t c[40];
    memcpy(c, p, n);
    if (!any(10)) c[1 + any((unsigned)n - 1)] = (uint8_t)any(256);
    control(c, n - !any(40));
}
#define COMMAND(...) do { const uint8_t c_[] = {__VA_ARGS__}; command(c_, sizeof c_); } while (0)
#define W16(v) (uint8_t)(v), (uint8_t)((unsigned)(v) >> 8)

static void time_passes(unsigned ms, unsigned step)
{
    for (unsigned end = now_ms + ms; (int)(end - now_ms) > 0; now_ms += 1 + any(step)) { app_lens_tick(); take(); }
}

static void scene(void)
{
    const uint8_t slot = (uint8_t)(1 + any(6)), strip = (uint8_t)(1 + any(2)), h = (uint8_t)(8 + any(40));
    switch (any(5))
    {
    case 0:
        COMMAND(0xa4, 1, slot, 0, any(2) ? 255 : 0);
        send(data, record(data, text, message(text, 0), 3, true, true), any(256), false);
        COMMAND(0xa4, 2, slot);
        break;
    case 1:
        COMMAND(0xa4, 3, slot, (uint8_t)any(6), W16(1 + any(500)), (uint8_t)any(6), (uint8_t)any(256), (uint8_t)any(256), (uint8_t)any(256), (uint8_t)any(256));
        break;
    case 2:
        COMMAND(0xa4, 6, (uint8_t)any(3), (uint8_t)any(16), (uint8_t)any(60), (uint8_t)any(6), W16(any(600) - 30), W16(any(260) - 30), W16(any(560)), W16(any(240)),
                W16(any(300)), (uint8_t)any(5));
        break;
    case 3: COMMAND(0xa4, 7, (uint8_t)any(5), (uint8_t)any(16), (uint8_t)any(5)); break;
    case 4:
    {
        unsigned pixels = 0, at = 0;
        uint8_t c[40] = {0xa8, 1, strip, 1, 2, 3, strip, h, 11};
        for (int i = 0; i < 11; i++) { c[9 + 2 * i] = "0123456789:"[i]; c[10 + 2 * i] = (uint8_t)(4 + any(20)); pixels += c[10 + 2 * i] * h; }
        command(c, 31);
        for (unsigned left = pixels; left && at < 8000; )
        {
            uint8_t d[40] = {0xa8, 2, strip, W16(at)};
            unsigned n = 5;
            for (; n < sizeof d && left; n++) { unsigned run = 1 + any(16); if (run > left) run = left; d[n] = (uint8_t)(any(16) << 4 | (run - 1)); left -= run; at++; }
            if (any(200)) control(d, n); else command(d, n);
        }
        COMMAND(0xa8, 3, strip);
        COMMAND(0xa8, 6, W16((int)any(1700) - 850));
        for (uint8_t i = 0; i < 4; i++) COMMAND(0xa8, 4, i, (uint8_t)(1 + any(5)), strip, (uint8_t)any(16), (uint8_t)any(4), W16(any(600) - 30), W16(any(230)), W16(any(300)), 0);
        COMMAND(0xa8, 5, (uint8_t)any(16), (uint8_t)any(2));
        break;
    }
    }
    time_passes(any(600), 20);
    if (!any(4)) { const uint8_t c[] = {0xa0, 6, W16(any(400))}; control(c, 4); time_passes(50, 20); const uint8_t d[] = {0xa0, 6, 255, 255}; control(d, 4); }
}

static void good_picture(void)
{
    size_t n = 0;
    const unsigned level = any(16), other = level ^ 5;
    text[n++] = 6;
    for (unsigned left = APP_W * APP_H, i = 0; left; i++)       /* runs of 15 to 800 */
    {
        unsigned run = any(2) ? 1 + any(15) : 256 + any(600);
        if (run > left) run = left;
        const unsigned c = i & 1 ? level : other;
        if (run < 16) text[n++] = (uint8_t)(run << 4 | c);
        else if (run < 256) { text[n++] = (uint8_t)c; text[n++] = (uint8_t)run; }
        else { text[n++] = (uint8_t)c; text[n++] = 0; n = (size_t)(app_put(text + n, run, 2) - text); }
        left -= run;
        if (n > sizeof text - 8) exit(2);
    }
    app_lens_reset();
    take();
    control((const uint8_t[]){2}, 1);
    CHECK(app_lens_open());
    app_lens_fold(false);
    app_lens_screen(true, APP_OTHER);
    const unsigned before = answers;
    send(data, record(data, text, n, 3, true, true), 7, false);
    CHECK(answers == before + 2);
    app_lens_tick();
    take();
    size_t at = 0;
    unsigned left = 0, c = 0;
    const uint8_t *p = text + 1;
    for (unsigned y = 0; y < APP_H; y++)
        for (unsigned x = 0; x < APP_W; x++, left--)
        {
            if (!left)
            {
                c = *p & 15;
                if (*p >> 4) left = *p++ >> 4;
                else if (p[1]) { left = p[1]; p += 2; }
                else { left = app_u16(p + 2); p += 4; }
            }
            if (app_pixel(panel + y * APP_PITCH, (int)x) != c) at++;
        }
    CHECK(at == 0);
}

int main(int argc, char **argv)
{
    deflateInit2(&packer, 6, Z_DEFLATED, 15, 8, Z_DEFAULT_STRATEGY);
    memset(&app_far, 0xa5, sizeof app_far);
    memset(frame, 0xee, sizeof frame);
    const unsigned rounds = argc > 1 ? (unsigned)atoi(argv[1]) : 400;
    for (seed = 1; seed <= rounds; seed++)
    {
        random_state = seed * 2654435761u | 1;
        good_picture();
        for (int step = 0; step < 150; step++)
        {
            uint8_t c[40];
            static const uint8_t families[] = {1, 2, 4, 7, 0xa0, 0xa2, 0xa4, 0xa8, 0xa4, 0xa8, 0xa2};
            switch (any(13))
            {
            case 10: case 11: case 12: if (app_lens_open()) { app_lens_screen(true, APP_OTHER); scene(); } else control((const uint8_t[]){2}, 1); break;
            case 0: case 1: case 2:
                send(data, record(data, text, message(text, 0), any(8) ? 3 : any(4), any(2), any(3) == 0), any(256), any(3) == 0);
                break;
            case 3: case 4: case 5: case 6:
                for (unsigned i = 0; i < sizeof c; i++) c[i] = (uint8_t)(any(3) ? any(12) : any(256));
                c[0] = families[any(sizeof families)];
                if (c[0] == 0xa4 && any(2)) { c[1] = (uint8_t)(1 + any(8)); c[2] = (uint8_t)any(8); c[4] = (uint8_t)(any(2) ? 255 : any(8)); }
                control(c, 1 + any(sizeof c));
                break;
            case 7: app_lens_input((enum app_input)any(6), any(2)); break;
            case 8: if (any(2)) app_lens_screen(any(3) != 0, (enum app_cause)any(6)); else app_lens_fold(any(6) == 0); break;
            case 9: { struct app_rule rule; app_lens_rule(&rule); app_lens_again(); break; }
            }
            now_ms += any(4) ? any(40) : any(4000);
            app_lens_tick();
            take();
        }
        for (unsigned i = 0; i < 64; i++) CHECK(frame[i] == 0xee && frame[64 + APP_PLANE + i] == 0xee);
    }
    deflateEnd(&packer);
    printf("app: %u checks, %u sessions, %u answers, %u times shown\n", good, rounds, answers, shown);
    return 0;
}
