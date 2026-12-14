/* The microphone stream on our link: bsp/audio_stream.h with rayneo_link.h and rayneo_ble.h. */
#ifndef RAYNEO_NUTTX_AUDIO_H
#define RAYNEO_NUTTX_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Starts the thread and attaches type 58 of business 0x0D, and the report below. Call once, after rayneo_link_start(), which
   replaces what was attached before it. The microphones stay off until the phone asks.
   RAYNEO_LINK_REPORT, kind 2, any text: answered with {"mic":{...},"stream":{...}}, levels of all five microphones. */
int rayneo_audio_start(void);
#if BSP_DSP_TRIAL
void rayneo_audio_trial_forward(void);  /* drains diagnostic lines from the services thread */
#endif

/* For pages of this firmware that want the sound themselves (kris_audio.c): a two-channel stream of 20 ms packets that goes to
   `packet`, in the audio thread, instead of to the phone. False: the phone's stream is open, or the microphones do not start.
   NULL closes it. There is one stream: a request of the phone (type 58) ends this one. */
bool rayneo_audio_local(void (*packet)(const uint8_t *opus, size_t size));

#if BSP_DSP
/* Read one Alone frame on the existing worker, or observe a frame from
 * a stream it already owns. The caller must be below the worker.
 */
int rayneo_audio_probe(void);
#endif

#endif
