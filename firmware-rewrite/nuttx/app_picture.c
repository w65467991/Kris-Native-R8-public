/* Records, and the pictures in them. MIT notice: app_lens.h. */
#include "app_private.h"

#include <string.h>

#include "app_inflate.h"

enum { BOX = 3, FULL = 6, BUNDLE = 8, COPY = 9, CLEANUP = 11, EYES_DIFFER = 0x80, LENSES = 3, PACKED = 4, NEW_CONTEXT = 8, END = 0x40, BEGIN = 0x80 };

static struct { uint8_t stream; uint16_t ordinal; size_t used; } in;
static struct app_inflate inflater;

static uint16_t checksum(const uint8_t *p, size_t n)                    /* CRC-16/CCITT, start ffff; four bits at a time */
{
    static const uint16_t table[16] = {0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50a5, 0x60c6, 0x70e7,
                                       0x8108, 0x9129, 0xa14a, 0xb16b, 0xc18c, 0xd1ad, 0xe1ce, 0xf1ef};
    uint16_t crc = 0xffff;
    for (; n--; p++)
    {
        crc = (uint16_t)(crc << 4 ^ table[crc >> 12 ^ *p >> 4]);
        crc = (uint16_t)(crc << 4 ^ table[crc >> 12 ^ (*p & 15)]);
    }
    return crc;
}

struct place { unsigned x, y, w, h; };

static bool inside(const struct place *p) { return p->w && p->h && p->x + p->w <= APP_W && p->y + p->h <= APP_H; }

/* Runs of equal pixels: [count << 4 | level], [level][count], [level][0][count u16]. Without a canvas only a check that they
   fill the place exactly. */
static bool runs(uint8_t *canvas, const struct place *at, const uint8_t *p, size_t n)
{
    const uint8_t *end = p + n;
    uint32_t left = at->w * at->h;
    unsigned column = 0;
    uint8_t *row = canvas ? canvas + at->y * APP_PITCH : NULL;
    while (p < end)
    {
        unsigned level = *p & 15;
        uint32_t count = *p++ >> 4;
        if (!count)
        {
            if (p == end) return false;
            count = *p++;
            if (!count)
            {
                if (end - p < 2 || !(count = app_u16(p))) return false;
                p += 2;
            }
        }
        if (count > left) return false;
        left -= count;
        if (!canvas) continue;
        while (count)
        {
            unsigned part = count < at->w - column ? count : at->w - column, x = at->x + column, stop = x + part;
            column += part;
            count -= part;
            if (x & 1) app_set(row, (int)x++, level);
            if (stop > x && stop & 1) app_set(row, (int)--stop, level);
            memset(row + x / 2, (int)(level * 17), (stop - x) / 2);
            if (column == at->w) { column = 0; row += APP_PITCH; }
        }
    }
    return !left;
}

static void copy(uint8_t *canvas, const struct place *from, const struct place *to)
{
    uint8_t line[APP_W];
    for (unsigned i = 0; i < from->h; i++)
    {
        unsigned r = to->y <= from->y ? i : from->h - 1 - i;            /* they may overlap */
        const uint8_t *s = canvas + (from->y + r) * APP_PITCH;
        uint8_t *d = canvas + (to->y + r) * APP_PITCH;
        for (unsigned x = 0; x < from->w; x++) line[x] = (uint8_t)app_pixel(s, (int)(from->x + x));
        for (unsigned x = 0; x < from->w; x++) app_set(d, (int)(to->x + x), line[x]);
    }
}

/* One message. Called with canvas NULL first: what is refused leaves no trace. The panel takes one picture for both eyes, so the
   forms with a place for each eye are taken when both places are the same. */
static bool message(uint8_t *canvas, const uint8_t *p, size_t n, bool part)
{
    if (!n) return false;
    bool two = p[0] & EYES_DIFFER;
    switch (p[0] & 0x7f)
    {
    case FULL:
        return !two && n >= 3 && runs(canvas, &(struct place){0, 0, APP_W, APP_H}, p + 1, n - 1);
    case BOX:
    {
        size_t head = two ? 11 : 7;                                     /* two bytes before the runs: a number that nobody needs */
        if (n <= head || (two && memcmp(p + 1, p + 5, 4))) return false;
        const struct place at = {p[1] * 4u, p[2] * 2u, p[3] * 4u, p[4] * 2u};
        return inside(&at) && runs(canvas, &at, p + head, n - head);
    }
    case COPY:
    {
        if (n != (two ? 33 : 17) || (two && memcmp(p + 1, p + 17, 16))) return false;
        const struct place from = {app_u16(p + 1), app_u16(p + 3), app_u16(p + 5), app_u16(p + 7)};
        const struct place to = {app_u16(p + 9), app_u16(p + 11), app_u16(p + 13), app_u16(p + 15)};
        if (from.w != to.w || from.h != to.h || !inside(&from) || !inside(&to)) return false;
        if (canvas) copy(canvas, &from, &to);
        return true;
    }
    case CLEANUP:
        if (two || part) return false;
        if (canvas) memset(canvas, 0, APP_PLANE);
        return true;
    case BUNDLE:
    {
        if (two || part || n < 2) return false;
        size_t at = 2;
        for (unsigned left = p[1]; left--;)
        {
            if (n - at < 2) return false;
            size_t size = app_u16(p + at);
            at += 2;
            if (size > n - at || !message(canvas, p + at, size, true)) return false;
            at += size;
        }
        return true;
    }
    default:
        return false;
    }
}

static void answer(bool taken, unsigned lenses, size_t size, unsigned crc)
{
    for (unsigned lens = 1; lens <= 2; lens++)
    {
        uint8_t r[9] = {taken ? 1 : 3, in.stream};
        if (!(lenses & lens)) continue;
        app_put(app_put(app_put(app_put(r + 2, in.ordinal, 2), lens, 1), (uint32_t)size, 2), crc, 2);
        app_reply(r, sizeof r);
    }
}

/* [flags][size u16][CRC u16 of the unpacked message][size bytes]. Every eye that is meant gets an answer. */
static void record(const uint8_t *p)
{
    const unsigned flags = p[0], lenses = flags & LENSES, crc = app_u16(p + 3);
    const uint8_t *data = p + 5;
    size_t size = app_u16(p + 1);
    if (!lenses) { answer(false, 1, 0, crc); return; }
    if (flags & NEW_CONTEXT) app_inflate_reset(&inflater);
    if (flags & PACKED)
    {
        int made = app_inflate_record(&inflater, data, size, app_far.message, sizeof app_far.message - 1);
        if (made < 0) { answer(false, lenses, 0, crc); return; }
        data = app_far.message;
        size = (size_t)made;
    }
    bool good = checksum(data, size) == crc && app.open;
    if (good)
    {
        uint8_t *canvas = app_motion_canvas();
        app_fields_frame();
        /* One picture for both eyes: the left eye's. For the right eye alone there is only the answer, and that only while a slot
           is filled, as in 107. */
        good = lenses & 1 ? message(NULL, data, size, false) : canvas != app_live;
        if (good && lenses & 1)
        {
            message(canvas, data, size, false);
            if (canvas == app_live) { app.dirty = true; app.drawn++; }
        }
    }
    answer(good, lenses, size, crc);
}

void app_picture_packet(unsigned options, unsigned stream, const uint8_t *data, size_t size)
{
    if (options & BEGIN)
    {
        in.used = 0;
        in.ordinal = 0;
        in.stream = (uint8_t)stream;
    }
    while (size)
    {
        size_t whole = in.used < 5 ? 5 : 5 + app_u16(app_far.record + 1), part = whole - in.used < size ? whole - in.used : size;
        memcpy(app_far.record + in.used, data, part);
        in.used += part;
        data += part;
        size -= part;
        if (in.used >= 5 && in.used == 5 + app_u16(app_far.record + 1))
        {
            record(app_far.record);
            in.used = 0;
            in.ordinal++;
        }
    }
    if (options & END) in.used = 0;
}

void app_picture_reset(void)
{
    memset(&in, 0, sizeof in);
    app_inflate_reset(&inflater);
}
