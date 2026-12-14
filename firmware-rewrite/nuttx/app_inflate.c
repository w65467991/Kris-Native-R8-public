#include "app_inflate.h"

#include <string.h>

enum { FAST = 9, LONGEST = 15, LITERALS = 288, DISTANCES = 30 };

struct code
{
    uint16_t fast[1 << FAST];           /* by the next 9 bits: symbol << 4 | length; 0 = a longer code or none */
    uint16_t count[LONGEST + 1];
    uint16_t symbol[LITERALS];          /* in the order of their codes */
};

struct work
{
    struct app_inflate *z;
    const uint8_t *in, *end;
    uint8_t *out;
    size_t made, room;
    uint32_t bits;
    unsigned held;
    bool short_of;                      /* read past the end */
    struct code literal, distance;
};

static const uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t distance_base[DISTANCES] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                                  1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t distance_extra[DISTANCES] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static unsigned take(struct work *w, unsigned count)
{
    while (w->held < count)
    {
        if (w->in == w->end) { w->short_of = true; return 0; }
        w->bits |= (uint32_t)*w->in++ << w->held;
        w->held += 8;
    }
    unsigned value = w->bits & ((1u << count) - 1);
    w->bits >>= count;
    w->held -= count;
    return value;
}

/* False when the lengths fit no code. As in zlib a single code of one bit is allowed, and no code at all for distances. */
static bool build(struct code *c, const uint8_t *lengths, unsigned symbols, bool may_miss)
{
    uint16_t next[LONGEST + 2] = {0}, first[LONGEST + 2] = {0};
    int open = 1;
    unsigned used = 0;
    memset(c->count, 0, sizeof c->count);
    memset(c->fast, 0, sizeof c->fast);
    for (unsigned i = 0; i < symbols; i++) c->count[lengths[i]]++;
    used = symbols - c->count[0];
    c->count[0] = 0;
    for (unsigned n = 1; n <= LONGEST; n++)
    {
        open = open * 2 - c->count[n];
        if (open < 0) return false;
        next[n + 1] = (uint16_t)(next[n] + c->count[n]);
        first[n + 1] = (uint16_t)((first[n] + c->count[n]) << 1);
    }
    if (open && !(may_miss && (used == 0 || (used == 1 && c->count[1] == 1)))) return false;
    for (unsigned i = 0; i < symbols; i++)
    {
        unsigned n = lengths[i];
        if (!n) continue;
        unsigned at = next[n]++, code = first[n]++, turned = 0;
        c->symbol[at] = (uint16_t)i;
        if (n > FAST) continue;
        for (unsigned b = 0; b < n; b++) turned |= (code >> b & 1) << (n - 1 - b);
        for (; turned < 1u << FAST; turned += 1u << n) c->fast[turned] = (uint16_t)(i << 4 | n);
    }
    return true;
}

static int symbol(struct work *w, const struct code *c)
{
    while (w->held < LONGEST && w->in < w->end)
    {
        w->bits |= (uint32_t)*w->in++ << w->held;
        w->held += 8;
    }
    unsigned found = c->fast[w->bits & ((1u << FAST) - 1)];
    if (found && (found & 15) <= w->held)
    {
        w->bits >>= found & 15;
        w->held -= found & 15;
        return (int)(found >> 4);
    }
    int code = 0, first = 0, index = 0;
    for (unsigned n = 1; n <= LONGEST && n <= w->held; n++)
    {
        code |= (int)(w->bits >> (n - 1) & 1);
        if (code - first < c->count[n])
        {
            w->bits >>= n;
            w->held -= n;
            return c->symbol[index + code - first];
        }
        index += c->count[n];
        first = (first + c->count[n]) << 1;
        code <<= 1;
    }
    return -1;
}

static bool stored(struct work *w)
{
    w->bits >>= w->held & 7;
    w->held &= ~7u;
    unsigned size = take(w, 16), check = take(w, 16);
    if (w->short_of || size != (check ^ 0xffff) || size > w->room - w->made) return false;
    while (size && w->held) { w->out[w->made++] = (uint8_t)take(w, 8); size--; }
    if (size > (size_t)(w->end - w->in)) return false;
    memcpy(w->out + w->made, w->in, size);
    w->in += size;
    w->made += size;
    return true;
}

static bool codes(struct work *w, bool fixed)
{
    uint8_t lengths[LITERALS + 32];
    if (fixed)
    {
        memset(lengths, 8, 144);
        memset(lengths + 144, 9, 112);
        memset(lengths + 256, 7, 24);
        memset(lengths + 280, 8, 8);
        if (!build(&w->literal, lengths, LITERALS, false)) return false;
        memset(lengths, 5, 32);                         /* 30 and 31 complete the code and are refused when they come */
        return build(&w->distance, lengths, 32, false);
    }
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    unsigned literals = take(w, 5) + 257, distances = take(w, 5) + 1, given = take(w, 4) + 4, at = 0;
    if (w->short_of || literals > 286 || distances > DISTANCES) return false;
    memset(lengths, 0, 19);
    for (unsigned i = 0; i < given; i++) lengths[order[i]] = (uint8_t)take(w, 3);
    if (w->short_of || !build(&w->literal, lengths, 19, false)) return false;
    while (at < literals + distances)
    {
        int s = symbol(w, &w->literal);
        unsigned again = 1;
        uint8_t value = (uint8_t)s;
        if (s < 0) return false;
        if (s == 16)
        {
            if (!at) return false;
            value = lengths[at - 1];
            again = 3 + take(w, 2);
        }
        else if (s == 17) { value = 0; again = 3 + take(w, 3); }
        else if (s == 18) { value = 0; again = 11 + take(w, 7); }
        if (w->short_of || again > literals + distances - at) return false;
        memset(lengths + at, value, again);
        at += again;
    }
    return lengths[256] && build(&w->literal, lengths, literals, true) && build(&w->distance, lengths + literals, distances, true);
}

static bool block(struct work *w)
{
    for (;;)
    {
        int s = symbol(w, &w->literal);
        if (s == 256) return true;
        if (s < 0) return false;
        if (s < 256)
        {
            if (w->made == w->room) return false;
            w->out[w->made++] = (uint8_t)s;
            continue;
        }
        if ((s -= 257) >= 29) return false;
        unsigned size = length_base[s] + take(w, length_extra[s]);
        int d = symbol(w, &w->distance);
        if (d < 0 || d >= DISTANCES) return false;
        size_t distance = distance_base[d] + take(w, distance_extra[d]);
        if (w->short_of || size > w->room - w->made || distance > w->made + w->z->have) return false;
        while (size && distance > w->made)              /* begins in the records before */
        {
            w->out[w->made] = w->z->window[(w->z->at - (distance - w->made)) & 32767];
            w->made++;
            size--;
        }
        uint8_t *to = w->out + w->made;
        const uint8_t *from = to - distance;
        w->made += size;
        if (distance >= size) memcpy(to, from, size);
        else while (size--) *to++ = *from++;
    }
}

static bool record(struct work *w)
{
    if (!w->z->started)
    {
        unsigned method = take(w, 8), flags = take(w, 8);
        if (w->short_of || (method & 15) != 8 || method >> 4 > 7 || (method << 8 | flags) % 31 || flags & 32) return false;
        w->z->started = true;
    }
    do
    {
        unsigned last = take(w, 1), kind = take(w, 2);
        if (w->short_of || last || kind == 3) return false;             /* the phone never ends its stream */
        if (kind == 0 ? !stored(w) : !codes(w, kind == 1) || !block(w)) return false;
    }
    while (w->in < w->end || w->held);
    return true;
}

void app_inflate_reset(struct app_inflate *z)
{
    z->at = z->have = 0;
    z->started = z->broken = false;
}

int app_inflate_record(struct app_inflate *z, const uint8_t *in, size_t size, uint8_t *out, size_t room)
{
    static struct work w;                               /* 2.5 KB; one caller */
    static const uint8_t flush[4] = {0, 0, 0xff, 0xff};
    if (z->broken || size < 4 || memcmp(in + size - 4, flush, 4)) return -1;
    w.z = z;
    w.in = in;
    w.end = in + size;
    w.out = out;
    w.made = 0;
    w.room = room;
    w.bits = w.held = 0;
    w.short_of = false;
    if (!record(&w)) { z->broken = true; return -1; }
    size_t keep = w.made < sizeof z->window ? w.made : sizeof z->window;
    const uint8_t *from = out + w.made - keep;
    size_t end = sizeof z->window - z->at, part = keep < end ? keep : end;
    memcpy(z->window + z->at, from, part);
    memcpy(z->window, from + part, keep - part);
    z->at = (z->at + keep) & 32767;
    z->have = z->have + keep > sizeof z->window ? sizeof z->window : z->have + (unsigned)keep;
    return (int)w.made;
}
