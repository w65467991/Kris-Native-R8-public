/* HiFi4 SMF bootstrap and the capture client. The services thread pumps
 * replies and peer requests while it waits for each transaction. */
#ifndef BSP_SMF_H
#define BSP_SMF_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#define SMF_ENDPOINT "smf_m55c0_hifi4"

#if BSP_BTH
void smf_ics_prepare(void);               /* publish the common header once for both peers */
void smf_ics_bth_stopped(void);
#endif
int smf_prepare(void);
int smf_listen(void);
void smf_unlisten(void);
void smf_finish(void);
int smf_bound(void);                     /* 1 while waiting, as for ready and message */
int smf_ready(void);
int smf_message(void);

int smf_announce(const char *name, uint32_t dest,
                 int (*bind)(void *arg, const char *name, uint32_t dest),
                 int (*send)(void *arg, const uint8_t *data, size_t size), void *arg);
int smf_receive(const uint8_t *data, size_t size);

enum { SMF_STEREO = 0x1c, SMF_SOURCE = 0x1d, SMF_RECORDER = 0x12, SMF_GET_BYTES = 64,
       SMF_FIFO_BYTES = 0x2400, SMF_FIFO_ALIGNMENT = 64 };
void smf_capture_begin(void);
void smf_capture_end(void);
#if BSP_DSP_TRIAL
void smf_trial_capture_end(void);
void smf_trial_reset_set_replies(void);
#endif
int smf_poll(void);
bool smf_codec_failed(void);
int smf_stream_start(uint8_t id, const char *options);
int smf_stream_stop(uint8_t id);
int smf_stream_wait(void);
int smf_codec_wait(bool running);
int smf_get(uint8_t id, uint8_t selector, uint8_t out[SMF_GET_BYTES], unsigned minimum, unsigned *length);
int smf_set(uint8_t id, uint8_t selector, const uint8_t *data, size_t size);
int smf_fifo_alloc(uint32_t *address, uint32_t *allocated);
int smf_fifo_free(uint32_t address);

#endif
