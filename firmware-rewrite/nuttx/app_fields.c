/* The clock, the date and the battery in the phone's own digits, filled in by the glasses: right at the moment the screen lights, also
   when iOS has stopped the app. MIT notice: app_lens.h. */
#include "app_private.h"

#include <string.h>

enum { STRIP = 1, DATA, STRIP_END, FIELD, SHOW, ZONE, QUERY, DROP };
enum { CLOCK24 = 1, CLOCK12, BATTERY, DATE };
enum { PAD = 4, PERCENT = 8, DAY_FIRST = 16 };
enum { GLYPHS = 16, FIELDS = 4, NO_ZONE = 0x7fff };
static const char glyphs[GLYPHS + 1] = "0123456789:%/.- ";

static struct strip
{
    bool there, ready;
    uint8_t h, w[GLYPHS];
    uint16_t at[GLYPHS], size, taken;                   /* taken: bytes of packed data so far */
    uint32_t tag, pixels, got;
    unsigned glyph;                                     /* where the next pixel goes */
    uint32_t pixel;
} strips[APP_STRIPS];

static struct field
{
    uint8_t kind, strip, flags, ground;
    int x, y, w;
} fields[FIELDS];
static uint8_t shown, next;                             /* which fields, as bits */
static bool waits;                                      /* `next` counts from the phone's next picture on */
static bool zone_said;
static int zone;
static uint16_t redrawn;
static int64_t utc;                                     /* what is drawn: changed by the tick only, so no digit is half old */
static int own_zone = NO_ZONE;
static int battery = -1;
static int64_t minute = -1;
static int percent = -2;

static int minutes_east(void) { return zone_said ? zone : own_zone; }

static bool local(int64_t *seconds)
{
    if (utc < 1700000000 || minutes_east() == NO_ZONE) return false;
    *seconds = utc + minutes_east() * 60;
    return true;
}

static void reply(unsigned op, unsigned status, unsigned id, unsigned a, uint32_t b)
{
    uint8_t r[26] = {0xb1, (uint8_t)op, (uint8_t)status, (uint8_t)id};
    app_put(app_put(r + 4, a, 2), b, 4);
    if (op == QUERY)
    {
        int64_t now;
        bool known = local(&now);
        app_put(r + 10, (uint32_t)minutes_east(), 2);
        app_put(r + 12, known ? (uint32_t)(now / 3600 % 24 * 100 + now / 60 % 60) : 0xffff, 2);
        r[14] = battery < 0 ? 255 : (uint8_t)battery;
        r[15] = (uint8_t)(strips[0].ready | strips[1].ready << 1);
        for (int i = 0; i < APP_STRIPS; i++) app_put(r + 16 + 4 * i, strips[i].ready ? strips[i].tag : 0, 4);
        r[24] = shown;
        r[25] = waits ? 0x80 | next : 0;
    }
    app_reply(r, op == QUERY ? 26 : 10);
}

/* ---- values ---- */

static unsigned digits(uint8_t *out, unsigned value, bool pad)
{
    unsigned n = 0;
    if (value >= 100) { out[n++] = (uint8_t)(value / 100); pad = true; }
    if (value % 100 >= 10 || pad) out[n++] = (uint8_t)(value / 10 % 10);
    out[n++] = (uint8_t)(value % 10);
    return n;
}

static void month_and_day(int64_t days, unsigned *month, unsigned *day)         /* since 1970 */
{
    static const uint8_t length[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    unsigned year = 1970;
    for (;; year++)
    {
        unsigned all = year % 4 == 0 && (year % 100 || year % 400 == 0) ? 366 : 365;
        if (days < all) break;
        days -= all;
    }
    bool leap = year % 4 == 0 && (year % 100 || year % 400 == 0);
    for (*month = 1;; ++*month)
    {
        unsigned all = length[*month - 1] + (*month == 2 && leap);
        if (days < all) break;
        days -= all;
    }
    *day = (unsigned)days + 1;
}

/* The value as numbers of glyphs; 0 = not known, nothing is drawn. */
static unsigned text(const struct field *f, uint8_t out[8])
{
    int64_t now;
    unsigned n = 0, first, second;
    if (f->kind == BATTERY)
    {
        if (battery < 0 || battery > 100) return 0;
        n = digits(out, (unsigned)battery, false);
        if (f->flags & PERCENT) out[n++] = 11;
        return n;
    }
    if (!f->kind || !local(&now)) return 0;
    if (f->kind == DATE)
    {
        month_and_day(now / 86400, &first, &second);
        if (f->flags & DAY_FIRST) { unsigned day = second; second = first; first = day; }
        n = digits(out, first, f->flags & PAD);
        out[n++] = f->flags & DAY_FIRST ? 13 : 12;
        return n + digits(out + n, second, f->flags & PAD);
    }
    first = (unsigned)(now / 3600 % 24);
    if (f->kind == CLOCK12) first = first % 12 ? first % 12 : 12;
    n = digits(out, first, f->kind == CLOCK24 || f->flags & PAD);
    out[n++] = 10;
    return n + digits(out + n, (unsigned)(now / 60 % 60), true);
}

void app_fields_draw(uint8_t *frame, int from, int to)
{
    for (int i = 0; i < FIELDS; i++)
    {
        const struct field *f = &fields[i];
        uint8_t t[8];
        if (!(shown >> i & 1) || !f->kind || !strips[f->strip - 1].ready) continue;
        const struct strip *s = &strips[f->strip - 1];
        unsigned n = text(f, t);
        int wide = 0;
        for (unsigned k = 0; k < n; k++) wide += s->w[t[k]];
        if (!n) continue;
        int box = f->w > wide ? f->w : wide, align = f->flags & 3, start = f->x + (align == 1 ? (box - wide) / 2 : align == 2 ? box - wide : 0);
        for (int r = 0; r < s->h; r++)
        {
            int y = f->y + r, x = start;
            if (y < from || y >= to) continue;
            uint8_t *row = frame + y * APP_PITCH;
            for (int c = f->x < 0 ? 0 : f->x; c < f->x + box && c < APP_W; c++) app_set(row, c, f->ground);
            for (unsigned k = 0; k < n; k++)
            {
                int w = s->w[t[k]];
                const uint8_t *from_row = app_far.strip[f->strip - 1] + s->at[t[k]] + r * ((w + 1) / 2);
                for (int c = 0; c < w; c++, x++)
                {
                    unsigned level = app_pixel(from_row, c);
                    if (level && x >= 0 && x < APP_W) app_set(row, x, level);
                }
            }
        }
    }
}

void app_fields_tick(const struct app_board *board)
{
    int64_t now = 0;
    utc = board->utc;
    own_zone = board->utc ? board->zone : NO_ZONE;
    battery = board->battery;
    if (!shown) return;
    now = local(&now) ? now / 60 : 0;
    if (now == minute && battery == percent) return;
    minute = now;
    percent = battery;
    redrawn++;
    app.dirty = true;
}

void app_fields_frame(void)
{
    if (!waits) return;
    waits = false;
    shown = next;
    app.dirty = true;
}

void app_fields_closed(void)                            /* the digits stay: the phone asks for their tags and does not send them again */
{
    memset(fields, 0, sizeof fields);
    shown = next = 0;
    waits = false;
}

/* ---- what the phone says ---- */

static void strip(const uint8_t *p, size_t n)           /* [1|2][tag u32][height][count]{[character][width]} */
{
    unsigned id = n > 1 ? p[1] : 0, i;
    struct strip new = {.there = true};
    uint32_t size = 0;
    if (id < 1 || id > APP_STRIPS || n < 8 || !p[6] || p[6] > APP_H || !p[7] || p[7] > GLYPHS || n < 8u + 2 * p[7]) { reply(STRIP, APP_BAD, id, 0, 0); return; }
    new.tag = app_u32(p + 2);
    new.h = p[6];
    for (i = 0; i < p[7]; i++)
    {
        const char *found = p[8 + 2 * i] ? strchr(glyphs, p[8 + 2 * i]) : NULL;
        if (!found || !p[9 + 2 * i] || new.w[found - glyphs]) { reply(STRIP, APP_BAD, id, i, 0); return; }
        new.w[found - glyphs] = p[9 + 2 * i];
    }
    for (i = 0; i < GLYPHS; i++)
    {
        new.at[i] = (uint16_t)(size > 0xffff ? 0xffff : size);
        size += (new.w[i] + 1u) / 2 * new.h;
        new.pixels += (uint32_t)new.w[i] * new.h;
    }
    if (size > APP_STRIP) { reply(STRIP, APP_BAD, id, 0, size); return; }
    new.size = (uint16_t)size;
    strips[id - 1] = new;                               /* the old digits stop at once */
    memset(app_far.strip[id - 1], 0, size);
    app.dirty |= shown != 0;
    reply(STRIP, APP_OK, id, size, new.pixels);
}

static bool unpack(struct strip *s, uint8_t *to, const uint8_t *p, size_t n)    /* [level << 4 | count - 1], glyph after glyph */
{
    for (; n--; p++)
        for (unsigned left = (*p & 15) + 1u; left--; s->pixel++, s->got++)
        {
            while (s->glyph < GLYPHS && s->pixel >= (uint32_t)s->w[s->glyph] * s->h) { s->glyph++; s->pixel = 0; }
            if (s->glyph == GLYPHS) return false;
            unsigned w = s->w[s->glyph];
            app_set(to + s->at[s->glyph] + s->pixel / w * ((w + 1) / 2), (int)(s->pixel % w), *p >> 4);
        }
    return true;
}

void app_fields_control(const uint8_t *p, size_t n)
{
    unsigned op = n ? p[0] : 0, id = n > 1 ? p[1] : 0;
    struct strip *s = id >= 1 && id <= APP_STRIPS ? &strips[id - 1] : NULL;
    switch (op)
    {
    case STRIP: strip(p, n); break;
    case DATA:                                          /* [strip][offset u16][packed]: in order; an answer only when refused */
        if (!s || n < 4 || !s->there || s->ready) { reply(op, APP_BAD, id, s ? s->taken : 0, 0); break; }
        if (app_u16(p + 2) != s->taken || !unpack(s, app_far.strip[id - 1], p + 4, n - 4)) { reply(op, APP_BAD, id, s->taken, s->got); break; }
        s->taken = (uint16_t)(s->taken + n - 4);
        break;
    case STRIP_END:
        if (!s || !s->there || s->got != s->pixels) { reply(op, APP_BAD, id, 0, s ? s->got : 0); break; }
        s->ready = true;
        app.dirty |= shown != 0;
        reply(op, APP_OK, id, s->size, s->tag);
        break;
    case FIELD:                                         /* [field][kind][strip][flags][ground][x i16][y i16][w u16][shift of the right eye] */
    {
        if (n < 13 || id >= FIELDS || p[2] > DATE || (p[2] && (p[3] < 1 || p[3] > APP_STRIPS)) || p[5] > 15 || (p[4] & 3) == 3 || app_u16(p + 10) > APP_W)
        {
            reply(op, APP_BAD, id, 0, 0);
            break;
        }
        fields[id] = (struct field){p[2], p[3], p[4], p[5], app_i16(p + 6), app_i16(p + 8), (int)app_u16(p + 10)};
        app.dirty |= shown >> id & 1;
        reply(op, APP_OK, id, 0, 0);
        break;
    }
    case SHOW:                                          /* [fields as bits][0 now, 1 with the next picture] */
        if (n < 3 || p[1] >> FIELDS || p[2] > 1) { reply(op, APP_BAD, 0, 0, 0); break; }
        waits = p[2];
        next = p[1];
        if (!waits) { shown = p[1]; app.dirty = true; }
        reply(op, APP_OK, p[1], p[2], 0);
        break;
    case ZONE:                                          /* [minutes east i16] */
        if (n < 3 || app_i16(p + 1) < -840 || app_i16(p + 1) > 840) { reply(op, APP_BAD, 0, 0, 0); break; }
        zone = app_i16(p + 1);
        zone_said = true;
        reply(op, APP_OK, 0, app_u16(p + 1), (uint32_t)utc);
        break;
    case QUERY: reply(op, APP_OK, 0, redrawn, (uint32_t)utc); break;
    case DROP:
        if (id != 255 && !s) { reply(op, APP_BAD, id, 0, 0); break; }
        for (unsigned i = 0; i < APP_STRIPS; i++)
            if (id == 255 || id == i + 1) memset(&strips[i], 0, sizeof strips[i]);
        app.dirty |= shown != 0;
        reply(op, APP_OK, id, 0, 0);
        break;
    default: reply(op, APP_BAD, 0, 0, 0); break;
    }
}
