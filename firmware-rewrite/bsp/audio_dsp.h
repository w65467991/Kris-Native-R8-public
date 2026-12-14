/* HiFi4 capture service and the qualification ladder. Capture users use audio.h. */
#ifndef BSP_AUDIO_DSP_H
#define BSP_AUDIO_DSP_H

#include "audio.h"

enum { DSP_OPUS_BYTES = AUDIO_DSP_OPUS_BYTES, DSP_LICENCE_BYTES = 128, DSP_ANSWER_BYTES = 176 };

#ifndef DSP_HOLD_SECONDS
#define DSP_HOLD_SECONDS 5
#endif

void audio_dsp_init(void);
int audio_dsp_stage(void);
#if BSP_DSP_TRIAL
int audio_dsp_capture_trial(unsigned seconds, void (*rung)(unsigned step, int result));
int audio_dsp_serve_trial(unsigned seconds, unsigned channels, enum audio_pickup pickup,
                          void (*rung)(unsigned step, int result));
struct dsp_serve_report {
    const char *why;
    unsigned n, opens, ap[3], stamp[3], slow, waits;
    int error, takeover;
    uint32_t open_ms, attach_ms, end_ms, window_ms;
    unsigned long frames, handed, drained, overrun, bytes, gaps, ts_gaps;
    unsigned ch, odd;
    unsigned long refused;
    unsigned kind, switches;
    unsigned long two_ms, two_frames, two_handed, one_ms;
    unsigned two_rate;
};
void audio_dsp_serve_rate(unsigned rate);
void audio_dsp_serve_report(struct dsp_serve_report *out);
void audio_dsp_serve_sent(int result);
void audio_dsp_serve_error(int error);
void audio_dsp_trial_local(bool active);
bool audio_dsp_trial_cancelled(void);
#ifdef DSP_HOST
unsigned audio_dsp_trial_waiters(void);
#endif
void audio_dsp_trial_stopped(void);
#else
int audio_dsp_trial(void (*rung)(unsigned step, int result));
#endif
int audio_dsp_trial_stereo(void);
int audio_dsp_quiesce(void);
void audio_dsp_release(void);
void audio_dsp_qualify(int failure);
bool audio_dsp_ready(void);
void audio_dsp_status(struct audio_status *out);
#if defined(BSP_BTH) && BSP_BTH
bool audio_codec_capture_open(void);
#endif
void audio_dsp_wake(void (*wake)(void));
unsigned audio_dsp_tick(void);           /* next poll in ms, or zero to wait for a request */
void audio_dsp_set_hold(int seconds);
int audio_dsp_power(bool on, int seconds);
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
void audio_dsp_emulator_cold(void);
#endif

int audio_alone_start(enum audio_source source, enum audio_pickup pickup);
int audio_alone_read(int16_t *samples, int timeout_ms);
void audio_alone_pickup(enum audio_pickup pickup);
void audio_alone_stop(void);
void audio_alone_status(struct audio_status *out);
int audio_start_alone(enum audio_source source, enum audio_pickup pickup);

void dsp_licence_transform(uint8_t data[DSP_LICENCE_BYTES]);
void dsp_licence_answer(uint8_t answer[DSP_ANSWER_BYTES], uint32_t challenge,
                        const uint8_t address[6], const uint8_t licence[DSP_LICENCE_BYTES]);

#endif
