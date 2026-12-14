#ifndef KRIS_UI_H
#define KRIS_UI_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* All UI calls run under the display owner's mutex. */
void kris_ui_reset(void);
void kris_ui_tick(void);
unsigned kris_ui_wait(void);            /* milliseconds until the next tick has something to do */
bool kris_ui_busy(void);
void kris_ui_battery(int percent);      /* of the glasses; -1 = unknown */
void kris_ui_clock(int64_t utc, int east);  /* seconds since 1970, 0 = unknown; seconds east of UTC, 0 until a phone has said it */
void kris_ui_key(unsigned gesture);
void kris_ui_message(const uint8_t *payload, size_t size);
void kris_native_receive(const uint8_t *payload, size_t size);
void rayneo_kris_send(uint8_t business, const uint8_t *payload, size_t size);
#endif
