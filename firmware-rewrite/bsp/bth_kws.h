#ifndef BSP_BTH_KWS_H
#define BSP_BTH_KWS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BTH_SMF_ENDPOINT "smf_m55c0_m33c0"
#define BTH_VAD_ENDPOINT "\"rn-vadctrl-ap2bth-ept\""

int bth_kws_service(void);             /* owner thread, after first-rung up */
int bth_kws_disarm(void);              /* owner thread, before verified stop */
void bth_kws_unlisten(void);           /* after the transport fence */
void bth_kws_event(uint32_t value);
void bth_kws_late(void);
int bth_kws_report(char *out, size_t size);

int bth_smf_announce(const char *name, uint32_t dest,
                     int (*bind)(void *, const char *, uint32_t),
                     int (*send)(void *, const uint8_t *, size_t), void *arg);
int bth_smf_receive(const uint8_t *data, size_t size);
int bth_smf_bound(void);
int bth_smf_poll(void);
int bth_smf_start(void);
int bth_smf_stop(void);
int bth_smf_result(void);              /* 1 while the stream transaction is pending */
int bth_smf_codec_error(void);
bool bth_smf_codec_running(void);
void bth_smf_codec_release(void);
void bth_smf_finish(void);

#endif
