/* kris_ui.c on this computer, as the pages' thread runs it; the drawing is a stand-in that keeps the texts of the last picture.
   Reads "MS UTC EAST GESTURE PHONE" lines: lets MS pass, hands in the clock and whether a phone has registered, then the gesture (-1 = none)
   and one round of the timers. Prints how many pictures there were so far and what the last one says: clock, date, and the line about the phone (home page),
   the big line of a page of the launcher or the one at its foot. */
#include <stdio.h>

#include "best1700_io.h"
#include "kris_audio.h"
#include "kris_graphics.h"
#include "kris_ui.h"
#include "rayneo_link.h"

static uint32_t ticks;
static unsigned pictures;
static char digits[16], date[64], phone[64], foot[128];
static int registered;

bool rayneo_link_registered(void) { return registered; }
uint32_t best1700_ticks(void) { return ticks; }
void best1700_scanout(void) { pictures++; }
void kg_clear(void) { digits[0] = date[0] = phone[0] = foot[0] = 0; }
void kg_box(int x, int y, int w, int h, int radius, unsigned level, bool fill) { (void)x, (void)y, (void)w, (void)h, (void)radius, (void)level, (void)fill; }
void kg_line(int x, int y, int end_x, int end_y, unsigned level) { (void)x, (void)y, (void)end_x, (void)end_y, (void)level; }
int kg_width(int size, const char *text) { (void)text; return size; }
void kg_icon(int index, int cx, int cy, unsigned level) { (void)index, (void)cx, (void)cy, (void)level; }
void kg_mascot(int x, int y, unsigned level, bool step) { (void)x, (void)y, (void)level, (void)step; }
bool kris_audio_start(void) { return false; }
void kris_audio_stop(void) {}
bool kris_audio_read(uint8_t packet[240], uint32_t *sequence) { (void)packet, (void)sequence; return false; }
void rayneo_kris_send(uint8_t business, const uint8_t *payload, size_t size) { (void)business, (void)payload, (void)size; }

void kg_digits(int x, int y, int height, unsigned level, const char *text)
{
    (void)x, (void)y, (void)height, (void)level;
    snprintf(digits, sizeof digits, "%s", text);
}

void kg_text(int x, int y, int width, int size, unsigned level, const char *text)
{
    (void)width, (void)size, (void)level;
    if (x == 22 && y == 111) snprintf(date, sizeof date, "%s", text);
    if ((x == 284 && y == 51) || (x == 20 && y == 58)) snprintf(phone, sizeof phone, "%s", text);
    if (x == 20 && y == 179) snprintf(foot, sizeof foot, "%s", text);
}

int main(void)
{
    unsigned ms;
    long long utc;
    int east, gesture;
    kris_ui_reset();
    while (scanf("%u %lld %d %d %d", &ms, &utc, &east, &gesture, &registered) == 5) {
        ticks += ms * BEST1700_TICKS_PER_MS;
        kris_ui_clock(utc, east);
        if (gesture >= 0) kris_ui_key((unsigned)gesture);
        kris_ui_tick();
        printf("%u|%s|%s|%s|%s\n", pictures, digits, date, phone, foot);
    }
}
