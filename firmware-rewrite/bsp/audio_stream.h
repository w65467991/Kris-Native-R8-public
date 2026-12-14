/* The microphone stream our iPhone app knows: business 0x0D, type 58 opens and closes it, type 59 carries the sound.
 *
 *   {"rc":1}                                       one channel (ahead), 60 ms packets, type 59 without fields 5 and 6
 *   {"rc":1,"flags":1}                             the same with fields 5 (counter) and 6 (who speaks)
 *   {"rc":1,"ch":2,"pickup":"ahead" or "around"}   two channels: 0 = the wearer by bone conduction, 1 = the array
 *       with "rate" 0, 1, 2 = 20, 40, 60 ms packets (50, 25, 16.7 a second); without it 60 ms
 *       with "lag" 100..2000 ms = how much sound may wait for the link (default 2000)
 *       with "fast" 1 or 2 = ask the phone for a short connection interval while it runs
 *       with "flags":1 = say who speaks
 *   {"rc":2}                                       closes it
 *
 * Wire format: lens-native/firmware/docs/PROTOCOL.md, "Microphone modes". Differences to that firmware: the Opus packets
 * are CELT instead of SILK, 239 or 240 bytes (the app reads the length from the packet); without "rate" two channels
 * come in 60 ms packets; when the link is too slow the OLDEST sound is dropped. Dropped packets keep their number.
 *
 * This module has no thread and knows no link. The owner gives it the functions below and calls audio_stream_run() in a
 * thread of its own with at least 12 KB of stack: nuttx/rayneo_audio.c.
 */
#ifndef BSP_AUDIO_STREAM_H
#define BSP_AUDIO_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct audio_stream_port {
    /* A type 59 message for business 0x0D. Must not block. At most `bound` of them may wait for the link, replies go
     * first, the oldest is dropped for a new one. Returns how many were dropped, or a negative errno. */
    int (*sound)(const uint8_t *message, size_t size, unsigned bound);
    void (*forget)(void);               /* the stream was closed: drop what waits */
    void (*reply)(const uint8_t *message, size_t size);         /* RPL_MIC on business 0xF0; may block */
    void (*fast)(bool on);              /* short connection interval wanted; may be NULL */
    bool (*folded)(void);               /* temples folded: no stream then; may be NULL */
    void (*wake)(void);                 /* make audio_stream_run() be called again; any thread */
    uint32_t (*now_us)(void);           /* free running, for the load; may be NULL */
};
void audio_stream_init(const struct audio_stream_port *port);

/* Any thread. The JSON of a type 58 message; the phone is gone or registers again. */
void audio_stream_request(const char *json, size_t size);
void audio_stream_reset(void);

/* Does the next piece of work. False: there is none until wake() is called. While a stream runs it waits inside for the
 * next 10 ms of sound. */
bool audio_stream_run(void);

struct audio_stream_status {
    bool open, flags, fast;
#if BSP_DSP
    bool dsp;
#endif
    uint8_t channels, pickup, rate;     /* enum audio_pickup; 0..2 */
    uint8_t bound;                      /* packets that may wait */
    uint8_t options;                    /* audio_request.options of the open */
    bool bad;                           /* an open was refused for its options, since the boot */
    uint16_t opens, refused, folds;     /* since the boot; refused and closed because the temples are folded */
    uint32_t packets, dropped;          /* of this stream (or the last one); dropped by the link's bound */
    uint32_t restarts;                  /* times the microphones went dead and were started again */
    uint32_t late;                      /* packets made without a single wait for sound: the processor does not keep up */
    uint32_t load, load_max;            /* processor time for encoding, in thousandths of real time */
};
void audio_stream_status(struct audio_stream_status *out);

/* ------------------------------------------------ pure logic (host tests) */

struct audio_request {
    int rc;                             /* 1 open, 2 close */
    bool flags, two, around;
    uint8_t options;                    /* which of them were there: bit 0 rate, 1 lag, 2 fast */
    uint8_t result;                     /* 0, or what is wrong with them: 1 rate, 2 lag, 3 fast, 4 not beside "ch":2 */
    uint8_t rate, fast;
    uint16_t lag;
};
bool audio_request_parse(const char *json, size_t size, struct audio_request *out);

/* [1 version][2 type][4 packet] and, for a tagged stream, [5 sequence][6 mode]. Returns the size, at most 252. */
enum { AUDIO_MESSAGE_MAX = 7 + 240 + 5 };
size_t audio_message(uint8_t *out, const uint8_t *packet, size_t size, bool tagged, uint32_t sequence, uint32_t mode);

#endif
