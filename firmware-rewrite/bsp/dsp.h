/* Run the ladder below the boot_alive() callers, after the PSRAM check. */
#ifndef BSP_DSP_H
#define BSP_DSP_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Long DSP work (image copy and clear, CRCs, library staging and read-back) goes in slices of this size with a 1 ms sleep
 * between them; an on-demand start runs at DSP_COLD_PRIORITY, SCHED_PRIORITY_DEFAULT - 5: below the three threads that
 * feed the watchdog (rayneo_main.c FEEDS), above rptun's worker (CONFIG_RPTUN_PRIORITY 85). Review finding 6. */
enum { DSP_SLICE_BYTES = 64 * 1024, DSP_COLD_PRIORITY = 95 };
static inline size_t dsp_slice_size(size_t remaining)
{
    return remaining < DSP_SLICE_BYTES ? remaining : DSP_SLICE_BYTES;
}
uint32_t dsp_crc32(const void *data, size_t size);
uint32_t dsp_slice_begin(void);
void dsp_slice_pause(uint32_t began);

void dsp_ladder(int (*alone)(void));
#if BSP_DSP_TRIAL
enum dsp_trial_step { DSP_TRIAL_LADDER, DSP_TRIAL_STOP, DSP_TRIAL_CAPTURE, DSP_TRIAL_BANKS24, DSP_TRIAL_WFI,
                      DSP_TRIAL_SERVE, DSP_TRIAL_INVALID };
enum { DSP_TRIAL_LINE_SIZE = 225 };
struct dsp_trial_line {
    uint32_t n, ms;
    char text[DSP_TRIAL_LINE_SIZE];
};
struct dsp_trial_status {
    const char *state;
    unsigned rung, part;
    int error;
    uint32_t request, unsent, sleeps;
    bool up;
};
bool dsp_trial_queue(enum dsp_trial_step step, int seconds, uint32_t request, bool skip_sysfreq,
                     unsigned channels, bool around);
void dsp_trial_serve_part(unsigned part);
bool dsp_trial_serving(void);           /* Graph owned by an open serve window, bounded by its deadline plus 10 s. */
bool dsp_trial_skip_sysfreq(void);
void dsp_trial_init(bool (*queue_line)(const struct dsp_trial_line *line), void (*notify_line)(void), void (*wake)(void));
void dsp_trial_run(void);
void dsp_trial_status(struct dsp_trial_status *out);
void dsp_trial_unsent(void);
bool dsp_trial_no_wfi(void);
#else
void dsp_boot_ladder(int (*alone)(void));
static inline bool dsp_trial_no_wfi(void) { return false; }
#endif
int dsp_start(void);                     /* bounded start, after the ladder */
int dsp_stop(void);                      /* safe at a partial start and after stop */
bool dsp_clock_held(void);
const char *dsp_stop_fault(void);        /* latched until the next AP boot */
const char *dsp_reason(int result);
int dsp_link_error(void);
void dsp_peer_error(int result);
void dsp_sleep_counts(uint32_t *sleeps, uint32_t *wakes);

enum { DSP_TCM_ASLEEP = -EHOSTUNREACH };
enum dsp_tcm_site { DSP_TCM_RX, DSP_TCM_RETURN, DSP_TCM_LAUNCH, DSP_TCM_FIFO, DSP_TCM_DIAG, DSP_TCM_SITES };
bool dsp_tcm_begin(unsigned *flags);
void dsp_tcm_end(unsigned flags);
bool dsp_is_tcm(uint32_t address, uint32_t size);
void dsp_tcm_denied(enum dsp_tcm_site site);
uint32_t dsp_tcm_counts(uint32_t counts[DSP_TCM_SITES]);
void dsp_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
