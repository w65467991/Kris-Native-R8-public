/* BES channel 0 below NuttX rptun. The probe calls prepare, kick,
 * resource and start in order. Stop can be called after any of them.
 */
#ifndef BSP_DSP_LINK_H
#define BSP_DSP_LINK_H

#include <stdbool.h>
#include <stdint.h>

uint32_t dsp_peer_ram(uint32_t address, uint32_t size);
const char *dsp_buffer_kind(uint32_t address, uint32_t size);
uint32_t dsp_fifo_ram(uint32_t address, uint32_t size);   /* 0 unless inside the FIFO window and off every link region */

int dsp_link_prepare(void);
int dsp_link_kick(void);
int dsp_link_resource(void);              /* 1 while waiting for peer publication */
#if BSP_DSP_TRIAL
bool dsp_link_trial_das(uint32_t da[2]);
#endif
void dsp_link_clear(void);
int dsp_link_start(void);
int dsp_link_stop(void);
bool dsp_link_live(void);                 /* false from the first instruction of stop: late RPMsg work does nothing */

#endif
