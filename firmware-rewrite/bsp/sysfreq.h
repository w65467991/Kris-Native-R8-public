#ifndef R8_SYSFREQ_H
#define R8_SYSFREQ_H

#include <stdbool.h>
#include <stdint.h>

#define SYSFREQ_USER_RECORDER  0x1d   /* the stock's recorder user */
#define SYSFREQ_LEVEL_RECORDER 0x13
/* Ours: the HiFi4's lifetime vote, taken before its start and given after its stop, standing in for the stock's DVFS policy
   (user 0x0f), which holds 0x13 whenever the AP is awake. 0x3e is in none of the three live vote tables of firmware 111
   (users there: 0x0b, 0x0f, 0x14, 0x17, 0x1a, 0x1d, 0x2a, 0x34, 0x39). */
#define SYSFREQ_USER_DSP       0x3e

/* Thread context with IRQs enabled. A failed request leaves the previous vote in force. */
int sysfreq_request(unsigned user, unsigned level);  /* 0, -EINVAL, -EIO or -EBUSY */
int sysfreq_release(unsigned user);                  /* request(user, 0): its result, failures logged */
unsigned sysfreq_level(void);
uint32_t sysfreq_cmu60(void);
void sysfreq_set_log(void (*line)(const char *text));
int sysfreq_pll_take(unsigned user);
void sysfreq_pll_give(unsigned user);
uint32_t sysfreq_measure_khz(void);

/* SYSPLL's stock user numbers. PSRAM's inherited hold is permanent. */
enum { SYSFREQ_PLL_SYSTEM = 0, SYSFREQ_PLL_PIXEL = 6, SYSFREQ_PLL_PSRAM = 11, SYSFREQ_PLL_QSPI = 13 };

/* Called with IRQs masked by sleep_deep(). */
bool sysfreq_sleep_blocked(void);

#endif
