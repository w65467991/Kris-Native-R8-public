/* What the glasses draw by themselves: slides between pictures that the phone has sent ahead, the focus that glides, the voice line.
   The numbers are those of firmware 107, so that the same message gives the same pixels. MIT notice: app_lens.h. */
#include "app_private.h"

#include <string.h>

enum { FILL = 1, FILL_END, SHOW, DROP, SLOTS, FOCUS, VOICE, PARAMS, STATS };
enum { BLANK = 255, ALL = 255 };
enum { NONE, LEFT, RIGHT, UP, DOWN, FADE };
enum { LINEAR, OUT, SPRING, IN_OUT, OVERSHOOT, BEZIER = 255 };
enum { HIDE, SOLID, OUTLINE };
enum { SILENT, LISTEN, SPEAK, WORK, READY };
enum { PLAYED, DARK, CUT, AT_ONCE };
enum { TOP = 1, BOTTOM, FIRST, LAST, QUIET, SIGNAL, TRACE, THICK, AMPLITUDE, WAVELENGTH, RIPPLE, SEGMENT, SEGMENT_SPEED, SMOOTH_MS, FADE_MS, FLASH_MS,
       FLASH_FADE_MS, VOICE_MS, MOTION_MS, WOBBLE, FOCUS_TEXT, BACK, PARAMETERS };
enum { FRAME_MS = 16 };                 /* of a slide, when the phone has not said: more pictures than that nobody sees */
enum { BYTES = APP_ROW * APP_H };       /* of a picture, as the phone counts them */

static const int16_t standard[PARAMETERS] = {0, 204, 216, 20, 520, 7, 15, 3, 2, 5, 36, 90, 40, 260, 80, 160, 120, 600, 33, 0, 64, 11, 120};

struct rect { int x, y, w, h; };

static struct
{
    int16_t set[PARAMETERS];
    uint8_t state[APP_SLOTS];           /* 0 empty, 1 being filled, 2 ready */
    uint8_t fill;                       /* this one gets the phone's records */
    struct
    {
        bool on;
        uint8_t slot, kind, easing, curve[4], gap;
        uint16_t ms, frames, compose, update;
        uint32_t start, last;
    } slide;
    struct
    {
        uint8_t style, level, radius, stroke, easing;
        bool moves;
        uint16_t ms;
        uint32_t start;
        struct rect from, to;
        int y0, y1;                     /* the rows where it was drawn last */
    } focus;
    struct
    {
        uint8_t mode, shape, level, tasks;
        bool drawn;
        int strength, smooth;           /* 0..256, level << 8 */
        uint32_t since, last;
    } voice;
    bool held;                          /* the time stands at `held_ms` (test) */
    uint16_t held_ms;
    uint32_t begun;                     /* the last frame */
    bool again;                         /* something over the picture has changed */
    uint8_t feature;                    /* of the last frame: 1 slide, 2 focus, 4 voice */
    uint32_t frames[3], compose_us[3], update_us, updates;
    uint16_t compose_max, update_max;
} mo;

static uint32_t passed(uint32_t start) { return mo.held ? mo.held_ms : app_port_ms() - start; }

/* ---- easing and sine: 1 = 32768 ---- */

static uint32_t axis(uint32_t t, uint32_t p1, uint32_t p2)
{
    uint32_t rest = 32768 - t;
    uint64_t a = (((uint64_t)3 * rest * rest) >> 15) * t >> 15, b = (((uint64_t)3 * rest * t) >> 15) * t >> 15, c = (((uint64_t)t * t) >> 15) * t >> 15;
    return (uint32_t)((a * p1 + b * p2 + (c << 15)) >> 15);
}

static int bezier(uint32_t u, const uint8_t curve[4])
{
    uint32_t p[4], low = 0, high = 32768;
    if (!u) return 0;
    for (int i = 0; i < 4; i++) p[i] = (curve[i] * 32768u + 127) / 255;
    for (int i = 0; i < 14; i++)
    {
        uint32_t middle = (low + high) >> 1;
        if (axis(middle, p[0], p[2]) < u) low = middle; else high = middle;
    }
    uint32_t y = axis((low + high) >> 1, p[1], p[3]);
    return y > 32768 ? 32768 : (int)y;
}

static int ease(unsigned easing, const uint8_t curve[4], uint32_t elapsed, uint32_t ms)
{
    static const uint8_t out[4] = {0, 0, 148, 255}, in_out[4] = {107, 0, 148, 255};
    static const uint16_t spring[33] = {0,     775,   2663,  5165,  7943,  10772, 13509, 16069, 18407, 20504, 22358, 23980, 25385, 26593, 27626, 28503, 29245,
                                        29870, 30394, 30833, 31198, 31502, 31755, 31964, 32136, 32278, 32396, 32492, 32571, 32636, 32689, 32733, 32768};
    if (!ms || elapsed >= ms) return 32768;
    uint32_t u = (elapsed << 15) / ms, i = u >> 10;
    switch (easing)
    {
    case OUT: return bezier(u, out);
    case SPRING: return spring[i] + (int)(((uint32_t)(spring[i + 1] - spring[i]) * (u & 1023) + 512) >> 10);
    case IN_OUT: return bezier(u, in_out);
    case OVERSHOOT:
    {
        int64_t c = (int32_t)mo.set[BACK] * 32768 / 100, t = (int64_t)u - 32768, t2 = (t * t) >> 15, t3 = (t2 * t) >> 15;
        return (int)(32768 + (((c + 32768) * t3) >> 15) + ((c * t2) >> 15));
    }
    case BEZIER: return bezier(u, curve);
    default: return (int)u;
    }
}

static int between(int a, int b, int progress) { return a + (int)(((int64_t)(b - a) * progress + 16384) >> 15); }

static int quarter(uint32_t x)
{
    static const int16_t table[65] = {0,     402,   804,   1205,  1606,  2006,  2404,  2801,  3196,  3590,  3981,  4370,  4756,  5139,  5520,  5897,  6270,
                                      6639,  7005,  7366,  7723,  8076,  8423,  8765,  9102,  9434,  9760,  10080, 10394, 10702, 11003, 11297, 11585, 11866,
                                      12140, 12406, 12665, 12916, 13160, 13395, 13623, 13842, 14053, 14256, 14449, 14635, 14811, 14978, 15137, 15286, 15426,
                                      15557, 15679, 15791, 15893, 15986, 16069, 16143, 16207, 16261, 16305, 16340, 16364, 16379, 16384};
    uint32_t i = x >> 8;
    return i >= 64 ? table[64] : table[i] + (((table[i + 1] - table[i]) * (int)(x & 255)) >> 8);
}

static int sine(uint32_t turn)          /* 65536 = once round; 1 = 16384 */
{
    uint32_t x = turn & 0x3fff;
    int value = quarter(turn & 0x4000 ? 16384 - x : x);
    return turn & 0x8000 ? -value : value;
}

/* ---- over the picture ---- */

static void brighter(uint8_t *row, int x, unsigned level)
{
    if (level > 15) level = 15;
    if (level > app_pixel(row, x)) app_set(row, x, level);
}

static int inset(int radius, int from_edge)             /* of a row of a rounded rectangle */
{
    if (from_edge >= radius) return 0;
    uint32_t c = (uint32_t)(radius - from_edge), v = (uint32_t)(radius * radius) - c * c, root = 0;
    while ((root + 1) * (root + 1) <= v) root++;
    return radius - (int)root;
}

static struct rect focus_now(void)
{
    if (!mo.focus.moves) return mo.focus.to;
    int p = ease(mo.focus.easing, NULL, passed(mo.focus.start), mo.focus.ms);
    const struct rect *a = &mo.focus.from, *b = &mo.focus.to;
    return (struct rect){(int16_t)between(a->x, b->x, p), (int16_t)between(a->y, b->y, p), (int16_t)between(a->w, b->w, p), (int16_t)between(a->h, b->h, p)};
}

/* SOLID lights the place and makes what is written there dark; OUTLINE draws a frame. */
static void draw_focus(uint8_t *picture, struct rect r)
{
    int radius = mo.focus.radius, text = mo.set[FOCUS_TEXT], stroke = mo.focus.stroke;
    uint8_t turned[16];
    if (radius * 2 > r.w) radius = r.w / 2;
    if (radius * 2 > r.h) radius = r.h / 2;
    for (int v = 0; v < 16; v++) turned[v] = (uint8_t)((mo.focus.level * (v < text ? text - v : 0) + text / 2) / text);
    for (int j = 0; j < r.h; j++)
    {
        int y = r.y + j, edge = j < r.h - 1 - j ? j : r.h - 1 - j;
        if (y < 0 || y >= APP_H) continue;
        int in = inset(radius, edge), x0 = r.x + in, x1 = r.x + r.w - in, hole0 = x1, hole1 = x1;
        if (mo.focus.style == OUTLINE && edge >= stroke)
        {
            in = inset(radius > stroke ? radius - stroke : 0, edge - stroke);
            hole0 = r.x + stroke + in;
            hole1 = r.x + r.w - stroke - in;
        }
        uint8_t *row = picture + y * APP_PITCH;
        for (int x = x0 < 0 ? 0 : x0; x < (x1 > APP_W ? APP_W : x1); x++)
            if (mo.focus.style == SOLID) app_set(row, x, turned[app_pixel(row, x)]);
            else if (x < hole0 || x >= hole1) brighter(row, x, mo.focus.level);
    }
}

static void column(uint8_t *picture, int x, int centre, int thick, int level)           /* centre in 1/256 pixel, soft edges */
{
    if (level <= 0) return;
    int a = centre - thick * 128, b = centre + thick * 128;
    for (int y = a >> 8; y < (b + 255) >> 8; y++)
    {
        if (y < mo.set[TOP] || y > mo.set[BOTTOM]) continue;
        int low = y * 256, high = low + 256, part = (high < b ? high : b) - (low > a ? low : a);
        if (part > 0) brighter(picture + y * APP_PITCH, x, (unsigned)((level * part + 128) >> 8));
    }
}

static void voice_step(uint32_t now)
{
    uint32_t dt = mo.held || !mo.voice.last ? 0 : now - mo.voice.last;
    if (dt > 200) dt = 200;
    mo.voice.last = now;
    if (mo.voice.mode == READY && passed(mo.voice.since) >= (uint32_t)(mo.set[FLASH_MS] + mo.set[FLASH_FADE_MS]))
    {
        mo.voice.mode = SILENT;
        mo.voice.strength = 0;
    }
    if (mo.voice.mode != SILENT) mo.voice.shape = mo.voice.mode;
    int fade = mo.set[FADE_MS], step = fade > 0 && !mo.held ? (int)(256 * dt / (uint32_t)fade) : 256, aim = mo.voice.mode != SILENT ? 256 : 0;
    if (mo.voice.strength < aim) mo.voice.strength = mo.voice.strength + step > aim ? aim : mo.voice.strength + step;
    else if (mo.voice.strength > aim) mo.voice.strength = mo.voice.strength - step < aim ? aim : mo.voice.strength - step;
    int level = mo.voice.level * 256, slow = mo.set[SMOOTH_MS];
    if (slow <= 0 || mo.held) mo.voice.smooth = level;
    else mo.voice.smooth += (level - mo.voice.smooth) * (int)dt / (slow + (int)dt);
}

/* Listening: an arch as high as the wearer is loud. Speaking: ripples. Working: a light for each task runs along a thin line.
   Ready: a flash that fades. */
static void draw_voice(uint8_t *picture)
{
    const int first = mo.set[FIRST], last = mo.set[LAST], w = last - first, thick = mo.set[THICK], strength = mo.voice.strength, loud = mo.voice.smooth;
    const int quiet = mo.set[QUIET], signal = mo.set[SIGNAL];
    /* The resting line's upper edge lies on a pixel. */
    const int centre = ((((mo.set[TOP] + mo.set[BOTTOM] + 1) * 128) - thick * 128 + 128) >> 8) * 256 + thick * 128;
    const int high = mo.set[AMPLITUDE] * loud / 15 * strength / 256, level = (quiet * 256 + (signal - quiet) * loud / 15) * strength >> 16;
    const uint32_t t = passed(mo.voice.since);
    if (mo.voice.shape == LISTEN)
        for (int x = first; x < last; x++)
        {
            int arch = sine((uint32_t)((x - first) * 65536 / w) >> 1), wobble = mo.set[WOBBLE];
            int part = 256 - wobble + (int)(((int64_t)wobble * (sine((uint32_t)x * 364 + t * 46) + 16384)) >> 15);
            column(picture, x, centre - (int)(((int64_t)high * arch * part) >> 22), thick, level);
        }
    else if (mo.voice.shape == SPEAK)
    {
        int wave = mo.set[WAVELENGTH], speed = mo.set[RIPPLE];
        uint32_t shift = 0;
        if (speed > 0)
        {
            uint32_t period = (uint32_t)wave * 1000 / (uint32_t)speed;
            if (period < 1) period = 1;
            if (period > 65535) period = 65535;
            shift = ((t % period) << 16) / period;
        }
        for (int x = first; x < last; x++)
        {
            int arch = sine((uint32_t)((x - first) * 65536 / w) >> 1);
            int d = (int)(((int64_t)high * sine((uint32_t)((x - first) * 65536 / wave) - shift) >> 14) * arch >> 14);
            column(picture, x, centre - d, thick, level);
        }
    }
    else if (mo.voice.shape == WORK)
    {
        int tasks = mo.voice.tasks > 8 ? 8 : mo.voice.tasks, speed = mo.set[SEGMENT_SPEED], at = 0;
        if (speed > 0)
        {
            uint32_t lap = (uint32_t)w * 1000 / (uint32_t)speed;
            at = (int)(t % (lap ? lap : 1) * (uint32_t)speed / 1000) % w;
        }
        for (int x = first; x < last; x++)
        {
            bool lit = false;
            for (int i = 0; i < tasks && !lit; i++) lit = ((at + i * w / tasks) % w - (x - first) + w) % w < mo.set[SEGMENT];
            if (lit) column(picture, x, centre, thick, signal * strength >> 8);
            else column(picture, x, centre - thick * 128 + 128, 1, mo.set[TRACE] * strength >> 8);
        }
    }
    else if (mo.voice.shape == READY)
    {
        int flash = mo.set[FLASH_MS], fade = mo.set[FLASH_FADE_MS], now = (int)t;
        int bright = now < flash ? signal : fade > 0 && now < flash + fade ? signal * (flash + fade - now) / fade : 0;
        for (int x = first; x < last; x++) column(picture, x, centre, thick, bright * strength >> 8);
    }
}

/* ---- the frame ---- */

static void draw_slide(uint8_t *frame, uint32_t elapsed)
{
    const uint8_t *from = app_far.from, *to = app_far.slot[mo.slide.slot];
    uint8_t mix[256];
    int p = ease(mo.slide.easing, mo.slide.curve, elapsed, mo.slide.ms);
    p = p < 0 ? 0 : p > 32768 ? 32768 : p;
    const unsigned sx = ((unsigned)p * APP_ROW + 16384) >> 15, sy = ((unsigned)p * APP_H + 16384) >> 15, k = ((unsigned)p * 64 + 16384) >> 15;
    for (unsigned a = 0; a < 16; a++)
        for (unsigned b = 0; b < 16; b++) mix[a << 4 | b] = (uint8_t)((a * (64 - k) + b * k + 32) >> 6);
    for (unsigned y = 0; y < APP_H; y++, frame += APP_PITCH)
    {
        const uint8_t *f = from + y * APP_PITCH, *t = to + y * APP_PITCH;
        switch (mo.slide.kind)
        {
        case LEFT:
            memcpy(frame, f + sx, APP_ROW - sx);
            memcpy(frame + APP_ROW - sx, t, sx);
            break;
        case RIGHT:
            memcpy(frame, t + APP_ROW - sx, sx);
            memcpy(frame + sx, f, APP_ROW - sx);
            break;
        case UP: memcpy(frame, y + sy < APP_H ? from + (y + sy) * APP_PITCH : to + (y + sy - APP_H) * APP_PITCH, APP_ROW); break;
        case DOWN: memcpy(frame, y < sy ? to + (APP_H - sy + y) * APP_PITCH : from + (y - sy) * APP_PITCH, APP_ROW); break;
        default:
            for (unsigned i = 0; i < APP_ROW; i++) frame[i] = (uint8_t)(mix[(f[i] & 0xf0) | t[i] >> 4] << 4 | mix[(f[i] & 15) << 4 | (t[i] & 15)]);
        }
    }
}

static void done(unsigned how, uint32_t elapsed)
{
    uint8_t r[16] = {0xad, 1, mo.slide.slot, mo.slide.kind, (uint8_t)how};
    uint8_t *p = app_put(r + 5, mo.slide.frames, 2);
    p = app_put(p, elapsed > 0xffff ? 0xffff : elapsed, 2);
    p = app_put(p, mo.slide.ms, 2);
    p = app_put(p, mo.slide.compose, 2);
    p = app_put(p, mo.slide.update, 2);
    *p = mo.slide.gap;
    app_reply(r, sizeof r);
}

static void widen(int *y0, int *y1, int a, int b)
{
    if (a < 0) a = 0;
    if (b > APP_H) b = APP_H;
    if (b <= a) return;
    if (a < *y0) *y0 = a;
    if (b > *y1) *y1 = b;
}

static uint16_t capped(uint32_t v) { return v > 0xffff ? 0xffff : (uint16_t)v; }

/* The rows that have changed, and those where something lies over the picture, are taken from it again; then the focus and the voice
   line go on top, each once. During a slide there is only the voice line. */
void app_show(bool all)
{
    uint8_t *frame = app_port_frame();
    uint32_t now = app_port_ms(), begin = app_port_us(), elapsed = 0;
    int y0 = APP_H, y1 = 0;
    bool last = false;
    if (!app.open || !app.lit) return;
    mo.begun = now;
    mo.again = false;
    mo.feature = 0;
    if (mo.slide.on)
    {
        elapsed = passed(mo.slide.start);
        if (mo.slide.last && now - mo.slide.last > mo.slide.gap) mo.slide.gap = now - mo.slide.last > 255 ? 255 : (uint8_t)(now - mo.slide.last);
        mo.slide.last = now;
        mo.slide.frames++;
        mo.feature = 1;
        all = true;
        if (elapsed >= mo.slide.ms) { last = true; mo.slide.on = false; }       /* app_live is its last frame */
        else draw_slide(frame, elapsed);
    }
    const bool focus = mo.focus.style != HIDE && !mo.slide.on;
    struct rect place = mo.focus.to;
    if (focus && mo.focus.moves)
    {
        mo.feature |= 2;
        place = focus_now();
        if (passed(mo.focus.start) >= mo.focus.ms) mo.focus.moves = false;
    }
    voice_step(now);
    const bool voice = mo.voice.strength > 0 && mo.voice.shape != SILENT;
    if (voice) mo.feature |= 4;
    if (all || app.dirty) { y0 = 0; y1 = APP_H; }
    widen(&y0, &y1, mo.focus.y0, mo.focus.y1);
    if (focus) widen(&y0, &y1, place.y, place.y + place.h);
    if (voice || mo.voice.drawn) widen(&y0, &y1, mo.set[TOP], mo.set[BOTTOM] + 1);
    if (!mo.slide.on)
    {
        if (y1 > y0)
        {
            memcpy(frame + y0 * APP_PITCH, app_live + y0 * APP_PITCH, (size_t)(y1 - y0) * APP_PITCH);
            app_fields_draw(frame, y0, y1);
        }
        app.dirty = false;
    }
    if (focus) draw_focus(frame, place);
    mo.focus.y0 = focus ? place.y : 0;
    mo.focus.y1 = focus ? place.y + place.h : 0;
    if (voice) draw_voice(frame);
    mo.voice.drawn = voice;
    uint32_t composed = app_port_us();
    if (y1 > y0) app_port_show((unsigned)y0, (unsigned)(y1 - y0));
    uint16_t compose = capped(composed - begin), update = capped(app_port_us() - composed);
    if (compose > mo.compose_max) mo.compose_max = compose;
    if (!mo.feature) return;
    unsigned i = mo.feature & 1 ? 0 : mo.feature & 2 ? 1 : 2;
    mo.frames[i]++;
    mo.compose_us[i] += compose;
    mo.update_us += update;
    mo.updates++;
    if (update > mo.update_max) mo.update_max = update;
    if (!(mo.feature & 1)) return;
    if (compose > mo.slide.compose) mo.slide.compose = compose;
    if (update > mo.slide.update) mo.slide.update = update;
    if (last) done(PLAYED, elapsed);
}

unsigned app_motion_wait(void)
{
    if (mo.again) return 0;
    if (mo.held) return UINT32_MAX;
    uint32_t period = mo.slide.on || mo.focus.moves ? (mo.set[MOTION_MS] > 0 ? (uint32_t)mo.set[MOTION_MS] : FRAME_MS)
                      : mo.voice.mode != SILENT || mo.voice.strength > 0 || mo.voice.drawn ? (mo.set[VOICE_MS] > 0 ? (uint32_t)mo.set[VOICE_MS] : FRAME_MS) : 0;
    uint32_t gone = app_port_ms() - mo.begun;
    return !period ? UINT32_MAX : gone < period ? period - gone : 0;
}

/* ---- what the phone says ---- */

static unsigned count(void)
{
    unsigned n = 0;
    for (unsigned i = 1; i < APP_SLOTS; i++) n += mo.state[i] == 2;
    return n;
}

static uint32_t taken(void)                             /* bytes, with the one that is being filled */
{
    uint32_t n = 0;
    for (unsigned i = 1; i < APP_SLOTS; i++) n += mo.state[i] ? BYTES : 0;
    return n;
}

static unsigned room(void) { return (unsigned)((uint32_t)(APP_SLOTS - 1) * BYTES - taken()) / 1024; }

static void reply(unsigned op, unsigned status, unsigned slot, unsigned a, uint32_t b, const uint8_t *map)
{
    uint8_t r[18] = {0xab, (uint8_t)op, (uint8_t)status, (uint8_t)slot};
    app_put(app_put(r + 4, a, 2), b, 4);
    if (map) memcpy(r + 10, map, 8);
    app_reply(r, map ? 18 : 10);
}

static void end_fill(unsigned slot)
{
    mo.state[slot] = 2;
    mo.fill = 0;
    reply(FILL_END, APP_OK, slot, room(), BYTES, NULL);
}

static void fill(const uint8_t *p, size_t n)            /* [slot][1 = a picture for each eye][what it begins with: slot, 0 = now, 255 = black] */
{
    unsigned slot = n > 1 ? p[1] : 0, base = n > 3 ? p[3] : 0;
    unsigned status = n < 4 ? APP_BAD : !app.open ? APP_CLOSED : !slot || slot >= APP_SLOTS || (base != BLANK && base >= APP_SLOTS) || p[2] & 1 ? APP_BAD
                      : mo.slide.on && mo.slide.slot == slot ? APP_BUSY : base && base != BLANK && mo.state[base] != 2 ? APP_EMPTY : APP_OK;
    if (status) { reply(FILL, status, n < 4 ? 0 : slot, 0, 0, NULL); return; }
    if (mo.fill) end_fill(mo.fill);
    uint8_t *to = app_far.slot[slot];
    if (base == BLANK) memset(to, 0, APP_PLANE);
    else if (base != slot) memcpy(to, base ? app_far.slot[base] : app_live, APP_PLANE);
    mo.state[slot] = 1;
    mo.fill = (uint8_t)slot;
    reply(FILL, APP_OK, slot, room(), taken(), NULL);
}

static void show(const uint8_t *p, size_t n)            /* [slot][how][ms u16][easing]([curve]) */
{
    unsigned slot = n > 1 ? p[1] : 0, kind = n > 2 ? p[2] : 0, easing = n > 5 ? p[5] : 0;
    unsigned status = n < 6 ? APP_BAD : !app.open ? APP_CLOSED
                      : slot >= APP_SLOTS || kind > FADE || (easing > OVERSHOOT && easing != BEZIER) || (easing == BEZIER && n < 10) ? APP_BAD : APP_OK;
    if (!status && slot && mo.fill == slot) end_fill(slot);
    if (!status && slot && mo.state[slot] != 2) status = APP_EMPTY;
    if (status) { reply(SHOW, status, slot, 0, 0, NULL); return; }
    if (mo.slide.on) { mo.slide.on = false; done(CUT, passed(mo.slide.start)); }
    const unsigned ms = app_u16(p + 3);
    const bool play = slot && kind != NONE && ms && app.lit;
    if (play) memcpy(app_far.from, app_live, APP_PLANE);
    if (mo.focus.style != HIDE)                         /* it leaves with its page */
    {
        if (play) draw_focus(app_far.from, focus_now());
        mo.focus.style = HIDE;
        mo.focus.moves = false;
    }
    memset(&mo.slide, 0, sizeof mo.slide);
    mo.slide.slot = (uint8_t)slot;
    mo.slide.kind = (uint8_t)kind;
    mo.slide.ms = (uint16_t)ms;
    mo.slide.easing = (uint8_t)easing;
    if (easing == BEZIER) memcpy(mo.slide.curve, p + 6, 4);
    if (slot) memcpy(app_live, app_far.slot[slot], APP_PLANE);          /* what the phone draws next lands on it */
    app.dirty = true;
    reply(SHOW, app.lit ? APP_OK : APP_ASLEEP, slot, play ? ms : 0, 0, NULL);
    if (!play) { done(app.lit ? AT_ONCE : DARK, 0); return; }
    mo.slide.start = app_port_ms();
    mo.slide.on = mo.again = true;
}

static void set_focus(const uint8_t *p, size_t n)       /* [style][level][radius][stroke][x][y][w][h][ms u16][easing] */
{
    if (n < 16 || p[1] > OUTLINE || p[15] > OVERSHOOT) { reply(FOCUS, APP_BAD, 0, 0, 0, NULL); return; }
    if (!app.open) { reply(FOCUS, APP_CLOSED, 0, 0, 0, NULL); return; }
    struct rect to = {app_i16(p + 5), app_i16(p + 7), app_i16(p + 9), app_i16(p + 11)};
    if (p[1] != HIDE && (to.w <= 0 || to.h <= 0 || to.w > APP_W || to.h > APP_H)) { reply(FOCUS, APP_BAD, 0, 0, 0, NULL); return; }
    const bool seen = mo.focus.style != HIDE;
    struct rect from = seen ? focus_now() : to;
    mo.focus.moves = false;
    mo.focus.style = p[1];
    mo.focus.level = p[2] > 15 ? 15 : p[2];
    mo.focus.radius = p[3];
    mo.focus.stroke = p[4] ? p[4] : 1;
    if (p[1] != HIDE)
    {
        mo.focus.from = from;
        mo.focus.to = to;
        mo.focus.ms = (uint16_t)app_u16(p + 13);
        mo.focus.easing = p[15];
        mo.focus.start = app_port_ms();
        mo.focus.moves = seen && mo.focus.ms && memcmp(&from, &to, sizeof to);
    }
    mo.again = true;
    reply(FOCUS, APP_OK, 0, mo.focus.moves ? mo.focus.ms : 0, 0, NULL);
}

static void parameters(const uint8_t *p, size_t n)      /* {[number][value i16]} */
{
    int16_t *s = mo.set;
    if (n < 4 || (n - 1) % 3) { reply(PARAMS, APP_BAD, 0, 0, 0, NULL); return; }
    for (size_t i = 1; i < n; i += 3)
        if (!p[i] || p[i] >= PARAMETERS) { reply(PARAMS, APP_BAD, p[i], 0, 0, NULL); return; }
    for (size_t i = 1; i < n; i += 3) s[p[i]] = (int16_t)app_i16(p + i + 1);
    if (s[TOP] < 0) s[TOP] = 0;
    if (s[TOP] >= APP_H) s[TOP] = APP_H - 1;
    if (s[BOTTOM] >= APP_H) s[BOTTOM] = APP_H - 1;
    if (s[BOTTOM] < s[TOP]) s[BOTTOM] = s[TOP];
    if (s[FIRST] < 0) s[FIRST] = 0;
    if (s[FIRST] >= APP_W) s[FIRST] = APP_W - 1;
    if (s[LAST] > APP_W) s[LAST] = APP_W;
    if (s[LAST] <= s[FIRST]) s[LAST] = (int16_t)(s[FIRST] + 1);
    if (s[THICK] < 1) s[THICK] = 1;
    if (s[WAVELENGTH] < 4) s[WAVELENGTH] = 4;
    if (s[AMPLITUDE] < 0) s[AMPLITUDE] = 0;
    if (s[AMPLITUDE] > 64) s[AMPLITUDE] = 64;
    if (s[FOCUS_TEXT] < 1) s[FOCUS_TEXT] = 1;
    for (int i = QUIET; i < PARAMETERS; i++)            /* 107 takes any number; here the sums stay inside 32 bits */
        if (i == FADE_MS || i == FLASH_MS || i == FLASH_FADE_MS || i == SMOOTH_MS || i == BACK || i == WOBBLE) s[i] = s[i] < 0 ? 0 : s[i] > 10000 ? 10000 : s[i];
        else if (i == QUIET || i == SIGNAL || i == TRACE) s[i] = s[i] < 0 ? 0 : s[i] > 15 ? 15 : s[i];
        else if (i == THICK && s[i] > APP_H) s[i] = APP_H;
    mo.again = true;
    reply(PARAMS, APP_OK, 0, (unsigned)(n - 1) / 3, 0, NULL);
}

static void statistics(bool clear)
{
    uint8_t r[60] = {0xad, 2}, *p = r + 2;
    uint32_t d = app_port_ms() - app.since;
    p = app_put(p, app.on_ms + (app.lit ? d : 0), 4);
    p = app_put(p, app.off_ms + (app.lit ? 0 : d), 4);
    for (int i = 0; i < 3; i++) p = app_put(app_put(p, mo.frames[i], 4), mo.compose_us[i], 4);
    p = app_put(p, mo.updates ? mo.update_us / mo.updates : 0, 4);
    p = app_put(app_put(p, mo.update_max, 2), mo.compose_max, 2);
    p = app_put(app_put(p, count(), 1), taken(), 4);
    p = app_put(app_put(app_put(p, room(), 2), app.swallowed, 2), app.wheel_dropped, 2);
    app_reply(r, (size_t)(p - r));
    if (!clear) return;
    memset(mo.frames, 0, sizeof mo.frames);
    memset(mo.compose_us, 0, sizeof mo.compose_us);
    mo.update_us = mo.updates = 0;
    mo.update_max = mo.compose_max = 0;
}

#ifndef LENS_MOTION
#  define LENS_MOTION 0x21              /* as firmware 107 says; build_nuttx.py --motion makes it 0x2f */
#endif
#ifndef LENS_REVISION
#  define LENS_REVISION 105             /* build_nuttx.py --lens-revision */
#endif
const uint8_t app_motion_ops = LENS_MOTION;             /* read by app_lens.c, so that the image holds them: test_image.py looks at them */
const uint8_t app_revision = LENS_REVISION;

void app_motion_control(const uint8_t *p, size_t n)
{
    unsigned op = n ? p[0] : 0, slot = n > 1 ? p[1] : 0;
    switch (op)
    {
    case FILL: fill(p, n); break;
    case FILL_END:
        if (slot && slot == mo.fill) end_fill(slot);
        else reply(op, slot && slot < APP_SLOTS ? APP_EMPTY : APP_BAD, slot, 0, 0, NULL);
        break;
    case SHOW: show(p, n); break;
    case DROP:
    {
        unsigned status = APP_OK;
        uint32_t before = taken();
        if (!slot || (slot >= APP_SLOTS && slot != ALL)) { reply(op, APP_BAD, slot, 0, 0, NULL); break; }
        for (unsigned i = 1; i < APP_SLOTS; i++)
            if (slot != ALL && slot != i) continue;
            else if ((mo.slide.on && mo.slide.slot == i) || mo.fill == i) status = APP_BUSY;
            else mo.state[i] = 0;
        reply(op, status, slot, count(), before - taken(), NULL);
        break;
    }
    case SLOTS:
    {
        uint8_t map[8] = {0};
        for (unsigned i = 1; i < APP_SLOTS; i++)
            if (mo.state[i] == 2) map[i >> 3] |= (uint8_t)(1 << (i & 7));
        reply(op, APP_OK, count(), room(), taken(), map);
        break;
    }
    case FOCUS: set_focus(p, n); break;
    case VOICE:                                         /* [mode][level][tasks]; about five a second, no answer */
        if (n < 4 || p[1] > READY) { reply(op, APP_BAD, 0, 0, 0, NULL); break; }
        if (!app.open) { reply(op, APP_CLOSED, 0, 0, 0, NULL); break; }
        if (p[1] != mo.voice.mode) { mo.voice.mode = p[1]; mo.voice.since = app_port_ms(); }
        mo.voice.level = p[2] > 15 ? 15 : p[2];
        mo.voice.tasks = p[3];
        if (mo.held) mo.again = true;                   /* else its next frame comes by itself */
        break;
    case PARAMS: parameters(p, n); break;
    case STATS: statistics(n > 1 && p[1]); break;
    default: reply(op, APP_BAD, 0, 0, 0, NULL); break;  /* sprites too: IDENT does not offer them */
    }
}

bool app_motion_slides(void) { return mo.slide.on; }

unsigned app_motion_clock(unsigned ms)
{
    if (ms == 0xffff)
    {
        if (mo.held) mo.slide.start = mo.focus.start = mo.voice.since = app_port_ms() - mo.held_ms;     /* as if it had run to here */
        mo.held = false;
    }
    else
    {
        mo.held = true;
        mo.held_ms = (uint16_t)ms;
    }
    mo.again = true;
    return mo.held;
}

uint8_t *app_motion_canvas(void) { return mo.fill ? app_far.slot[mo.fill] : app_live; }

void app_motion_closed(void)
{
    memset(mo.state, 0, sizeof mo.state);
    memset(&mo.slide, 0, sizeof mo.slide);
    memset(&mo.focus, 0, sizeof mo.focus);
    memset(&mo.voice, 0, sizeof mo.voice);
    mo.fill = 0;
    mo.again = mo.held = false;
}

void app_motion_opened(void)
{
    app_motion_closed();
    memcpy(mo.set, standard, sizeof mo.set);
}

void app_motion_asleep(void)
{
    if (mo.slide.on)
    {
        mo.slide.on = false;
        app.dirty = true;
        done(DARK, passed(mo.slide.start));
    }
    mo.focus.moves = false;
}
