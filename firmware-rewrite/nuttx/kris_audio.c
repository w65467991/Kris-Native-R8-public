/* Microphone packets for R7's own pages, which send them on business 0xF2. The sound comes from the same driver and the same
 * thread as the phone's stream: rayneo_audio.h. (R7 spoke to the simulator's audio DSP here. On the glasses that memory has no
 * power, and a read from it would reset them.) */
#include "rayneo_release.h"
#ifdef RAYNEO_KRIS_LENS
#include "kris_audio.h"

#ifndef RAYNEO_AUDIO            /* an image without the stream (build_nuttx.py --no-link): no microphones */
bool kris_audio_start(void) { return false; }
void kris_audio_stop(void) { }
bool kris_audio_read(uint8_t packet[240], uint32_t *sequence) { (void)packet; (void)sequence; return false; }
#else
#include <string.h>

#include "input.h"
#include "rayneo_audio.h"

enum { PACKET = 240, KEPT = 4 };
static uint8_t packets[KEPT][PACKET];
static volatile uint32_t written, taken;

static void keep(const uint8_t *opus, size_t size)
{
    uint32_t state = io_irq_save();
    if (size == PACKET)
    {
        memcpy(packets[written % KEPT], opus, PACKET);
        written++;
        if (written - taken > KEPT) taken = written - KEPT;     /* the oldest goes; the page sees the gap in the number */
    }
    io_irq_restore(state);
}

bool kris_audio_start(void)
{
    written = taken = 0;
    return rayneo_audio_local(keep);
}

void kris_audio_stop(void) { rayneo_audio_local(NULL); }

bool kris_audio_read(uint8_t packet[240], uint32_t *sequence)
{
    uint32_t state = io_irq_save();
    bool there = written != taken;
    if (there)
    {
        memcpy(packet, packets[taken % KEPT], PACKET);
        *sequence = taken++;
    }
    io_irq_restore(state);
    return there;
}
#endif
#endif
