#include "rayneo_release.h"
#ifdef RAYNEO_KRIS_LENS
#include "kris_graphics.h"
#include "best1700_io.h"
#include <stdlib.h>
#include <string.h>

extern const uint8_t kris_text_font[], kris_digit_font[], kris_tile_icons[];
enum { W = BEST1700_PANEL_WIDTH, H = BEST1700_PANEL_HEIGHT, P = BEST1700_PANEL_PITCH };

static void pixel(int x, int y, unsigned c)
{
    if ((unsigned)x >= W || (unsigned)y >= H)
        return;
    volatile uint8_t *p = best1700_framebuffer() + y * P + x / 2;
    *p = (x & 1) ? ((*p & 0xf0) | c) : ((*p & 15) | (c << 4));
}

void kg_clear(void) { memset((void *)best1700_framebuffer(), 0, H * P); }

void kg_line(int x, int y, int ex, int ey, unsigned c)
{
    int dx = abs(ex - x), dy = -abs(ey - y), sx = x < ex ? 1 : -1, sy = y < ey ? 1 : -1, err = dx + dy;
    for (;;) {
        pixel(x, y, c);
        if (x == ex && y == ey)
            break;
        int e = 2 * err;
        if (e >= dy) {
            err += dy;
            x += sx;
        }
        if (e <= dx) {
            err += dx;
            y += sy;
        }
    }
}

static bool inside(int x, int y, int w, int h, int r)
{
    if (x < 0 || y < 0 || x >= w || y >= h)
        return false;
    int dx = x < r ? r - x : (x >= w - r ? x - (w - r - 1) : 0);
    int dy = y < r ? r - y : (y >= h - r ? y - (h - r - 1) : 0);
    return dx * dx + dy * dy <= r * r;
}

void kg_box(int x, int y, int w, int h, int r, unsigned c, bool fill)
{
    if (w <= 0 || h <= 0)
        return;
    if (r > w / 2)
        r = w / 2;
    if (r > h / 2)
        r = h / 2;
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            if (inside(i, j, w, h, r) && (fill || !inside(i - 2, j - 2, w - 4, h - 4, r > 2 ? r - 2 : 0)))
                pixel(x + i, y + j, c);
        }
}

static void mask(int x, int y, int w, int h, const uint8_t *data, int sw, int sh, unsigned level)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            unsigned k = (j * sh / h) * sw + i * sw / w;
            unsigned v = (data[k / 4] >> (6 - 2 * (k % 4))) & 3;
            if (v)
                pixel(x + i, y + j, (v * level + 1) / 3);
        }
}

static unsigned get16(const uint8_t *p) { return p[0] + 256u * p[1]; }

/* Strict, advancing UTF-8 decoder. Non-BMP symbols use the replacement glyph. */
static unsigned decode(const char **cursor)
{
    const uint8_t *p = (const uint8_t *)*cursor;
    unsigned n = 0, code = p[0];
    (*cursor)++;
    if (code < 128)
        return code;
    if (code >= 194 && code < 224) {
        n = 1;
        code &= 31;
    } else if (code >= 224 && code < 240) {
        n = 2;
        code &= 15;
    } else if (code >= 240 && code < 245) {
        n = 3;
        code &= 7;
    } else
        return 0xfffd;
    for (unsigned i = 0; i < n; i++) {
        unsigned b = (uint8_t)**cursor;
        if ((b & 192) != 128)
            return 0xfffd;
        (*cursor)++;
        code = (code << 6) | (b & 63);
    }
    if ((n == 2 && code < 2048) || code > 65535 || (code >= 0xd800 && code <= 0xdfff))
        return 0xfffd;
    return code;
}

static unsigned glyph(unsigned code)
{
    const uint8_t *ids = kris_text_font + 2;
    unsigned lo = 0, hi = get16(kris_text_font), count = hi;
    while (lo < hi) {
        unsigned mid = lo + (hi - lo) / 2;
        if (get16(ids + 2 * mid) < code)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < count && get16(ids + 2 * lo) == code ? lo : count - 1;
}

static int text_run(int x, int y, int width, int size, unsigned level, const char *text, bool draw)
{
    unsigned count = get16(kris_text_font);
    const uint8_t *advance = kris_text_font + 2 + 2 * count;
    int offset = 0;
    while (*text) {
        unsigned index = glyph(decode(&text));
        int step = (advance[index] * size + 10) / 20;
        if (step > width - offset)
            break;
        if (draw)
            mask(x + offset, y, size, size * 24 / 20, advance + count + index * 120, 20, 24, level);
        offset += step;
    }
    return offset;
}

void kg_text(int x, int y, int w, int size, unsigned c, const char *s)
{
    text_run(x, y, w, size, c, s, true);
}
int kg_width(int size, const char *s) { return text_run(0, 0, 4096, size, 0, s, false); }

void kg_digits(int x, int y, int h, unsigned c, const char *s)
{
    for (; *s; s++) {
        int idx = *s == ':' ? 10 : *s == '-' ? 11 : *s - '0';
        if (idx < 0 || idx > 11)
            continue;
        mask(x, y, 36 * h / 80, h, kris_digit_font + idx * 720, 36, 80, c);
        x += (*s == ':' ? 19 : 39) * h / 80;
    }
}

void kg_icon(int index, int x, int y, unsigned c)
{
    if ((unsigned)index < 11)
        mask(x - 24, y - 24, 48, 48, kris_tile_icons + index * 576, 48, 48, c);
}

void kg_mascot(int x, int y, unsigned c, bool step)
{
    static const uint16_t grid[] = {0xffc, 0xffc, 0xdec, 0xdec, 0x3fff, 0x3fff, 0xffc, 0xa14, 0xa14};
    for (unsigned row = 0; row < 9; row++)
        for (unsigned col = 0; col < 14; col++) {
            if (!(grid[row] & (1u << (13 - col))) || (step && row == 8 && (col == 2 || col == 9)))
                continue;
            for (int j = 0; j < 2; j++)
                for (int i = 0; i < 2; i++)
                    pixel(x + 2 * col + i, y + 2 * row + j, c);
        }
}
#endif
