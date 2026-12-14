#ifndef KRIS_AUDIO_H
#define KRIS_AUDIO_H
#include <stdbool.h>
#include <stdint.h>

/* 20 ms stereo Opus packets for the pages of kris_ui.c: channel 0 the wearer (bone conduction), 1 the array. */
bool kris_audio_start(void);
void kris_audio_stop(void);
bool kris_audio_read(uint8_t packet[240], uint32_t *sequence);
#endif
