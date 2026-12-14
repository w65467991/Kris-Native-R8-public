/* Microphones of the RayNeo iO: four in the air (left, right, right 2, front) and the bone conduction sensor (VPU).
 *
 * All five are PDM microphones on the chip's audio codec. Alone uses codec -> DMA0 -> SRAM, 16 kHz, 16 bit,
 * five channels. HiFi4 fetches those channels with its own DMA when the DSP backend is selected.
 * Study with the stock function behind every step: docs/hw/audio.md. Encoding and the way to the phone: audio_stream.h.
 *
 * One thread starts, reads and stops. audio_status() and audio_set_pickup() may be called from any thread.
 */
#ifndef BSP_AUDIO_H
#define BSP_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_RATE 16000
#define AUDIO_DSP_OPUS_BYTES 240
#define AUDIO_FRAME 160                 /* samples of one channel in one audio_read: 10 ms */

enum audio_source {
    AUDIO_BONE = 1,                     /* Alone bone or DSP mode 4 */
    AUDIO_ARRAY = 2,                    /* Alone array or DSP mode 4 */
    AUDIO_BOTH = 3,                     /* interleaved: Alone bone/array, DSP slots 0/1 */
};
enum audio_pickup {
    AUDIO_AHEAD,                        /* focused: what is in front of the face, sound from the sides is taken away */
    AUDIO_AROUND,                       /* wide: the microphone that hears most at the moment */
};

/* What went wrong. Every failure switches the microphones off again before it is reported. */
enum audio_error {
    AUDIO_OK,
    AUDIO_NO_PMU,                       /* the bus to the power chip does not answer */
    AUDIO_OTHER_PMU,                    /* a power chip this file has no settings for: audio_status.pmu */
    AUDIO_NO_DOMAIN,                    /* the part of the chip that holds the codec is off and does not come up */
    AUDIO_NO_CODEC,                     /* the codec does not keep what is written */
    AUDIO_NO_DMA,                       /* no free channel, or the controller does not keep what is written */
    AUDIO_NO_SAMPLES,                   /* everything runs and no sample ever came */
    AUDIO_STALLED,                      /* samples came and stopped */
    AUDIO_WRONG_PACE,                   /* too few or too many of them, also after everything was off and on once: audio_status.hz */
#if BSP_DSP
    AUDIO_DSP_STOP,                     /* DSP shutdown could not be verified, codec blocked until reboot */
#endif
};

/* Opens PCM. Alone starts in about 10 ms. A cold DSP start also waits for its link and licence.
 * 0, -EBUSY (already on), -EINVAL, -EIO (see audio_status), or -EAGAIN while the DSP ladder runs. */
int audio_start(enum audio_source source, enum audio_pickup pickup);

#if defined(BSP_BTH) && BSP_BTH
/* A device service holds one reference from open to close. */
void codec_gate_get(void);
void codec_gate_put(void);
bool audio_capture_open(void);         /* call from thread context */
/* The core's own capture (stock stream 0x18, study Part 9 §4): ADC2 and the PDM pair 2 (digital inputs 4 and 5) on the
 * common codec, the DMA the core's. Thread context. Only 16000 Hz, 16 bits, 2 channels, map 0x00030000; anything else is
 * -EINVAL. Counted with the main capture: the first user opens the common codec, the last closes it, in either order.
 * Not built yet: a valid request is refused with -ENOSYS, and stop does nothing. */
int audio_codec2_start(uint32_t rate, unsigned bits, unsigned channels, uint32_t map);
void audio_codec2_stop(void);
#endif

/* The next 10 ms. 0; -ETIMEDOUT: not yet, call again; -EIO: the microphones went dead and are off now; -EPIPE: they are
 * not on; -EBUSY: DSP Opus owns the capture. Call at least every 150 ms: a full buffer drops old samples.
 * The first second is counted against the clock. Outside 16 kHz +- 10 % everything goes off and on once (about 15 ms, inside this
 * call), and if the next first second is wrong too, off for good: AUDIO_WRONG_PACE. */
int audio_read(int16_t *samples, int timeout_ms);

void audio_set_pickup(enum audio_pickup pickup);
void audio_stop(void);                  /* also after a failure; may be called twice */
#if BSP_DSP
/* The same capture ownership as audio_start(), with Opus requested instead of PCM.
 * audio_read_opus returns a bare packet, -EAGAIN while waiting, or -ENOTSUP when
 * Alone owns the open and the caller can encode audio_read() itself. */
int audio_start_opus(enum audio_source source, enum audio_pickup pickup);
int audio_read_opus(uint8_t packet[AUDIO_DSP_OPUS_BYTES]);
int audio_codec_dsp_start(void);         /* five channels at 16 kHz, DMA owned by HiFi4 */
void audio_codec_dsp_stop(void);
#endif

/* The five microphones as they come from the codec. */
enum audio_channel { AUDIO_LEFT, AUDIO_RIGHT, AUDIO_RIGHT2, AUDIO_FRONT, AUDIO_VPU, AUDIO_CHANNELS };

struct audio_status {
    bool running;
    enum audio_error error;             /* of the last start or read */
    uint32_t pmu;                       /* identity registers 1 and 0 of the power chip: 0x065018f0 is the known one */
    uint32_t frames, lost;              /* Alone 10 ms frames read and dropped. DSP has its own descriptor counters below. */
    uint32_t waits;                     /* times audio_read() had to wait for sound; stands still = the processor does not keep up */
    uint32_t load;                      /* processor time for filters and mixing, in thousandths of real time */
    /* Samples a second of one channel against the 6 MHz counter: 16000, that is 100 frames. Measured for whole seconds, all the time. */
    uint32_t hz, hz_least, hz_most;     /* the last second; the slowest and the fastest since the start. 0 = no whole second yet */
    uint32_t hz_wrong;                  /* 0, or what the first second was when the microphones were switched off and on for it */
    uint8_t divider;                    /* of the converters' clock, bits 20..23 of the codec's 0x70. Nobody writes it: what the reset left */
    /* Since the start, one bit for each audio_channel: */
    uint8_t alive;                      /* gave at least two different values */
    /* The last whole second, each channel after a high pass at 100 Hz. Tenths of dBFS; -999 = nothing but zeros. */
    int16_t rms[AUDIO_CHANNELS], peak[AUDIO_CHANNELS];
    /* Now: */
    bool wearer;                        /* speaks: the bone conduction sensor says so */
    bool someone;                       /* speaks: the air microphones say so, the wearer included */
#if BSP_DSP
    bool dsp, dsp_up;
    int dsp_error;                      /* latched fault, or zero */
    const char *dsp_stage;
    uint32_t dsp_licence;               /* UINT32_MAX until a status is received */
    uint32_t dsp_frames, dsp_bytes, dsp_gaps, dsp_late;
    uint32_t dsp_square[2], dsp_seconds; /* latest whole PCM second and its index */
#endif
};
void audio_status(struct audio_status *out);

/* One line for the log or the phone: {"on":1,"error":0,"pmu":"065018f0",...,"rms":[-612,...]}. Returns its length, 0 when
 * it does not fit. Allow 320 bytes for Alone and 600 for a BSP_DSP build. */
size_t audio_report(char *out, size_t size);

/* ------------------------------------------------ pure logic (host tests) */

struct audio_high_pass { int32_t x[2], y[2]; };
int32_t audio_high_pass(struct audio_high_pass *f, int32_t sample);

/* Samples the side filter looks back and ahead. Sound needs 7 from one temple to the other and comes to the nearer one louder:
 * what the filter has to be is 1, 2a, 2a^2 ... at 0, 7, 14 ... samples, a < 1. */
enum { AUDIO_FOCUS_TAPS = 24, AUDIO_FOCUS_WAIT = 2 };
struct audio_mixer {
    struct audio_high_pass high_pass[AUDIO_CHANNELS];
    uint64_t square[AUDIO_CHANNELS];    /* sums since somebody set them to 0: for the levels */
    int32_t peak[AUDIO_CHANNELS];
    enum audio_pickup pickup;
    /* ahead */
    int32_t sum[AUDIO_FOCUS_WAIT], side[AUDIO_FOCUS_TAPS], weight[AUDIO_FOCUS_TAPS];        /* weights Q24 */
    uint64_t side_square;
    /* around; left, right, front */
    uint32_t loud[3];
    uint8_t best, hold;
};
/* 10 ms of the five channels in; bone and array, AUDIO_FRAME samples each, out. Either may be NULL. */
void audio_mix(struct audio_mixer *m, const int16_t *raw, enum audio_pickup pickup, int16_t *bone, int16_t *array);

struct audio_voice { uint32_t floor, level; uint8_t frames, hold; };
/* One 10 ms frame. `least`: mean square below which nothing is a voice. */
bool audio_voice(struct audio_voice *v, const int16_t *samples, uint32_t least);

int audio_decibel(uint64_t mean_square_q8);     /* tenths of dBFS of a mean square of 16-bit samples, times 256 */

#endif
