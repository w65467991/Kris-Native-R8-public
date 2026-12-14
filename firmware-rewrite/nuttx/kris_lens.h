#ifndef KRIS_LENS_H
#define KRIS_LENS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "app_lens.h"
#include "best1700_io.h"

void kris_lens_reset(void);
void kris_lens_receive(const uint8_t *packet, size_t size);
/* `dark`: it began while the screen was off, or it switched it on. */
void kris_lens_input(enum best1700_input event, bool dark);
void kris_lens_head_up(void);
/* One round of the pages' timers and drawing; then waits for an input or a message, at most this long or until the next timer. */
void kris_lens_run(unsigned limit_ms);
void kris_lens_battery(int percent);    /* for the home page; -1 = unknown */
void kris_lens_clock(int64_t utc, int east);     /* the same, before each kris_lens_run(): see kris_ui_clock() */
void kris_lens_present(void);           /* the same picture again, after the screen was off */
bool kris_lens_busy(void);              /* a page of ours shows something that runs; the phone's page has a rule of its own: */
void kris_lens_rule(struct app_rule *rule);
void kris_lens_screen(bool on, enum app_cause cause);   /* the panel was switched */
void kris_lens_fold(bool folded);
/* The armed DSP trial's last screen, then the reset (BOOT_TRIAL_OVER). */
void kris_lens_trial_interrupted(void) __attribute__((noreturn));
/* Provided by rayneo_link.c. */
void rayneo_lens_reply(const uint8_t *data, size_t size);
bool rayneo_lens_room(void);            /* it has little to send */

#endif
