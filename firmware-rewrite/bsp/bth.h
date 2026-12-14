/* D5 first rung, stock BTH under our AP. Only built by --bth. */
#ifndef BSP_BTH_H
#define BSP_BTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if BSP_BTH
void bth_start(void);                  /* once, immediately before the DSP ladder */
int bth_stop(void);                    /* bounded, idempotent, thread context */
void bth_dsp_starting(void);           /* latch even a DSP start that later failed */
int bth_end_trial(void);               /* cancel or join the attempt and stop before controlled reset */
int bth_report(char *out, size_t size);

void boot_bth_nor_open(bool open);
void bth_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
void bth_peer_error(int error);
int bth_link_error(void);

int bth_link_prepare(void);
int bth_link_open(void);
int bth_link_kick(void);
int bth_link_resource(void);
int bth_link_start(void);
int bth_link_stop(void);
bool bth_link_live(void);
void bth_link_quiet(void);

struct bth_endpoint_status { uint32_t up, down, hall, hall_replied, sensor; };
struct bth_endpoint_status bth_endpoints_status(void);
void bth_endpoints_tick(void);
bool bth_endpoints_ready(void);
int bth_endpoints_listen(void);
void bth_endpoints_unlisten(void);
#endif
#endif
