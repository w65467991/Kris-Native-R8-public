/* Between app_lens.c, app_picture.c, app_motion.c, app_fields.c and app_board.c only. */
#ifndef APP_PRIVATE_H
#define APP_PRIVATE_H

#include "app_lens.h"

/* Every picture has the rows of best1700_framebuffer(): 270 bytes and two that nobody sees. */
enum { APP_W = 540, APP_H = 220, APP_ROW = APP_W / 2, APP_PITCH = 272, APP_PLANE = APP_PITCH * APP_H, APP_SLOTS = 64, APP_STRIPS = 2, APP_STRIP = 32768 };

/* Large and seldom touched: outside the fast memory, and not cleared at the start. Nothing may be read before it was written. */
struct app_far
{
    uint8_t record[5 + 65535], message[65536];
    uint8_t from[APP_PLANE];                            /* the picture that leaves */
    uint8_t slot[APP_SLOTS][APP_PLANE];                 /* [0] is not used: 0 means app_live */
    uint8_t strip[APP_STRIPS][APP_STRIP];
};
extern struct app_far app_far;

struct app_state
{
    bool open, queried;
    bool lit, folded;
    bool dirty;                                         /* app_live, the fields or what lies over them has changed */
    uint32_t on_ms, off_ms, since;                      /* since the page was opened */
    uint16_t swallowed, wheel_dropped;
    uint16_t drawn;                                     /* records that changed app_live */
};
extern struct app_state app;
extern uint8_t app_live[APP_PLANE];                     /* the phone's picture without what we draw over it */

enum app_status { APP_OK, APP_BAD, APP_CLOSED, APP_EMPTY, APP_NO_MEMORY, APP_BUSY, APP_ASLEEP, APP_FOLDED };

static inline unsigned app_u16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static inline int app_i16(const uint8_t *p) { return (int16_t)app_u16(p); }
static inline uint32_t app_u32(const uint8_t *p) { return app_u16(p) | (uint32_t)app_u16(p + 2) << 16; }
static inline uint8_t *app_put(uint8_t *p, uint32_t value, unsigned bytes)
{
    while (bytes--) { *p++ = (uint8_t)value; value >>= 8; }
    return p;
}
static inline unsigned app_pixel(const uint8_t *row, int x) { return x & 1 ? row[x >> 1] & 15 : row[x >> 1] >> 4; }
static inline void app_set(uint8_t *row, int x, unsigned level)
{
    uint8_t *b = row + (x >> 1);
    *b = (uint8_t)(x & 1 ? (*b & 0xf0) | level : (*b & 15) | level << 4);
}

void app_reply(const void *data, size_t size);          /* at most 192 bytes */

void app_picture_reset(void);                           /* a new session */
void app_picture_packet(unsigned options, unsigned stream, const uint8_t *data, size_t size);

void app_motion_opened(void);
void app_motion_closed(void);
void app_motion_asleep(void);                           /* the panel went off */
extern const uint8_t app_revision;      /* 105, or 107: the microphone's messages, too (docs/hw/app-compat.md section 5). Of the build as well: */
extern const uint8_t app_motion_ops;    /* IDENT's last byte, of the build: 1 screen rule, 2 slots and slides, 4 focus ring, 8 voice line, 32 fields */
void app_motion_control(const uint8_t *p, size_t n);
bool app_motion_slides(void);           /* a slide is on the panel; app_live is what it ends with */
unsigned app_motion_clock(unsigned ms);                 /* test: the time stands at ms, 0xffff = it runs; returns whether it stands */
uint8_t *app_motion_canvas(void);                       /* where the phone's records draw: app_live, or the slot that is being filled */
void app_show(bool all);                                /* composes the frame and sends the rows that differ */
unsigned app_motion_wait(void);                         /* ms until the next frame, 0 = now, UINT32_MAX = nothing moves */

void app_fields_control(const uint8_t *p, size_t n);
void app_fields_closed(void);
void app_fields_frame(void);                            /* a picture of the phone comes: what waits for it begins to show */
void app_fields_tick(const struct app_board *board);    /* takes the time and the battery; app.dirty when a shown value has changed */
void app_fields_draw(uint8_t *frame, int from, int to); /* over these rows */

#endif
