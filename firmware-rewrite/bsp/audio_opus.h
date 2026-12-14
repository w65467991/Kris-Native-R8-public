/* Opus packets from 16 kHz samples: the frequency domain half of Opus (CELT), wideband, 20 ms frames, constant size.
 * One encoder, one thread. audio_opus.c is made by audio_opus.py from libopus 1.5.2. */
#ifndef BSP_AUDIO_OPUS_H
#define BSP_AUDIO_OPUS_H

#include <stdint.h>

#define AUDIO_OPUS_FRAME 320            /* samples of one channel in 20 ms */
#define AUDIO_OPUS_PACKET 240           /* longest packet made here */

/* A new stream, 1 or 2 channels. Two channels stay apart: each has its own spectrum envelope. */
void audio_opus_start(int channels);

/* One packet of `frames` (1 to 3) times 20 ms, interleaved samples: at most `limit` bytes into `packet`, all of them of
 * use for the sound. Returns the length. A lost packet does not disturb the next one. */
int audio_opus_packet(const int16_t *samples, int frames, uint8_t *packet, int limit);

#endif
