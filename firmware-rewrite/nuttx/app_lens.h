/* The page that our iPhone app draws on the lenses, business 0xF0: pictures, slides, focus, voice line, clock, screen rule, presses.
   It speaks what firmware 107 speaks (docs/hw/app-compat.md), written new for this image.

   No hardware, no threads, no lock: the owner of the display (kris_lens.c) holds its lock around every call, gives the functions
   app_port_*, and sends afterwards what app_lens_next() returns. Host tests do the same.

   Parts of app_lens.c, app_picture.c, app_motion.c and app_fields.c are adapted from the module of firmware 107:
   Copyright (c) 2026 Tetramo, Inc., MIT licence, full text in THIRD_PARTY_NOTICES.md. */
#ifndef APP_LENS_H
#define APP_LENS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- the phone's session ---- */
void app_lens_reset(void);                              /* the phone is gone */
void app_lens_receive(const uint8_t *packet, size_t size);
unsigned app_lens_tick(void);                           /* timers and drawing; how many ms it may take until the next call */
size_t app_lens_next(uint8_t out[256]);                 /* the next message for the phone, 0 = none */
bool app_lens_open(void);                               /* the page is open: the panel shows app_port_frame() as we leave it */

/* ---- crown, button, head, screen ---- */
enum app_input { APP_CLICK, APP_DOUBLE, APP_HOLD, APP_UP, APP_DOWN, APP_HEAD };
/* `dark`: it began while the screen was off. */
void app_lens_input(enum app_input input, bool dark);
enum app_cause { APP_OTHER, APP_CROWN, APP_RAISE, APP_PHONE, APP_IDLE, APP_FOLD };
void app_lens_screen(bool on, enum app_cause cause);    /* the panel was switched */
void app_lens_fold(bool folded);
void app_lens_again(void);                              /* the panel has lost the picture: send all of it */

/* What the phone wants of the screen while its page is open. Folded temples and an empty battery stay above it. */
struct app_rule
{
    bool open;
    bool keep;                                          /* no time-out */
    bool again;                                         /* the time begins now; true once */
    enum { APP_NOTHING, APP_SCREEN_ON, APP_SCREEN_OFF } wish;   /* once */
    uint32_t timeout_ms;
};
void app_lens_rule(struct app_rule *rule);

/* The wearer's choice, from here and from app_settings.c; the main loop does what it says. In RAM only. */
struct app_wearer
{
    volatile bool raise;                                /* raise to wake */
    volatile uint8_t degrees;                           /* its angle */
    volatile bool watch;                                /* the phone wants to hear of a raised head, lit or not */
};
extern struct app_wearer app_wearer;

/* ---- what the owner provides ---- */
struct app_board
{
    int64_t utc;                                        /* seconds since 1970, 0 = unknown */
    int zone;                                           /* minutes east of UTC */
    int battery;                                        /* percent, -1 = unknown */
    bool automatic;                                     /* brightness */
    uint8_t level;                                      /* of the panel, 0..255 */
    bool microphone, head;                              /* this image has them */
    bool watching;                                      /* the head sensor runs */
    uint8_t starts;                                     /* of it */
    int pitch;                                          /* tenths of a degree */
};
void app_port_board(struct app_board *board);
void app_port_heap(uint32_t out[4]);                    /* size, free, largest free piece, used */
bool app_port_sound(uint8_t out[84]);                   /* DIAG's parts about the microphones and the link; false = no microphones in this image */
uint32_t app_port_ms(void);
uint32_t app_port_us(void);
uint8_t *app_port_frame(void);                          /* 540 x 220 pixels, two in a byte, the left one in the high half; 272 bytes a row */
void app_port_show(unsigned row, unsigned rows);        /* sends them to the panel */
void app_port_changed(void);                            /* app_lens_rule() or app_wearer has news; returns at once */
bool app_port_room(void);                               /* the link has little to send: a copy of the screen may go on */

#endif
