/* Entry points and library functions for cost.py. Nothing here touches a register. */
#include <stddef.h>
#include <stdint.h>

#include "audio.h"
#include "audio_opus.h"
#include "input.h"

int16_t pcm[1920], raw[AUDIO_FRAME * AUDIO_CHANNELS], bone[AUDIO_FRAME], array[AUDIO_FRAME];
uint8_t packet[AUDIO_OPUS_PACKET];
static struct audio_mixer mixer;
static struct audio_voice voice[2];

__attribute__((used)) void encoder(int channels) { audio_opus_start(channels); }
__attribute__((used)) int encode(int frames) { return audio_opus_packet(pcm, frames, packet, sizeof packet); }
__attribute__((used)) int mix(int pickup)
{
    audio_mix(&mixer, raw, (enum audio_pickup)pickup, bone, array);
    return audio_voice(&voice[0], bone, 1000) | audio_voice(&voice[1], array, 1000);
}
void *const keep[] = {encoder, encode, mix};

void abort(void) { for (;;) { } }
void *memcpy(void *to, const void *from, size_t n)
{
    uint8_t *a = to;
    const uint8_t *b = from;
    if (!(((uintptr_t)a | (uintptr_t)b) & 3))
        for (; n >= 4; n -= 4, a += 4, b += 4)
            *(uint32_t *)a = *(const uint32_t *)b;
    while (n--)
        *a++ = *b++;
    return to;
}
void *memmove(void *to, const void *from, size_t n)
{
    uint8_t *a = to;
    const uint8_t *b = from;
    if (a <= b || a >= b + n)
        return memcpy(to, from, n);
    while (n--)
        a[n] = b[n];
    return to;
}
void *memset(void *to, int value, size_t n)
{
    uint8_t *a = to;                    /* byte by byte, as NuttX does it */
    while (n--)
        *a++ = (uint8_t)value;
    return to;
}
/* audio.c's driver half is linked and never called */
int snprintf(char *to, size_t size, const char *format, ...) { (void)to; (void)size; (void)format; return 0; }
void io_log(const char *format, ...) { (void)format; }
uint32_t io_ms(void) { return 0; }
void io_delay_us(uint32_t us) { (void)us; }
void io_sleep_ms(uint32_t ms) { (void)ms; }
uint32_t io_irq_save(void) { return 0; }
void io_irq_restore(uint32_t state) { (void)state; }
void io_pad(unsigned pin, unsigned function, enum io_pull pull) { (void)pin; (void)function; (void)pull; }
int io_pmu_read(unsigned reg, uint16_t *value) { (void)reg; *value = 0; return 0; }
