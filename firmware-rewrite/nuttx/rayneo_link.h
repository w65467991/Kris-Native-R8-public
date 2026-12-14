/* RNLink: the frames our iPhone app exchanges with the glasses over the B81D service, the app's guest
   registration, and who gets which messages ("businesses").

   Threads. The Bluetooth host thread only puts received bytes into a ring (rayneo_link_receive); the link
   thread takes frames out of it and calls the modules. A slow module therefore slows the phone down and does
   not stop the radio. Any thread may send. */
#ifndef RAYNEO_NUTTX_LINK_H
#define RAYNEO_NUTTX_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RAYNEO_LINK_PAYLOAD_MAX 65524   /* the vendor's and our app's limit */
#define RAYNEO_LINK_RING 65536          /* more than one 51,200-byte update slice with its frame */

/* ---- receiving ---------------------------------------------------------------------------------------- */

enum rayneo_link_number
{
    RAYNEO_LINK_UPDATE = 0x09,          /* envelope */
    RAYNEO_LINK_ASSISTANT = 0x0d,       /* envelope: 58 microphone request, 59 sound */
    RAYNEO_LINK_LAUNCHER = 0x0f,        /* envelope: 5 settings and sync_time, 20 life log switch */
    RAYNEO_LINK_LENS = 0xf0,            /* control packets [10][stream][number][arguments] and record packets */
    RAYNEO_LINK_KRIS = 0xf1,
    RAYNEO_LINK_MICROPHONE = 0xf2,      /* R7's sound, glasses to phone only */
    RAYNEO_LINK_REPORT = 0xf3           /* envelope: 1 the state of the link, answered here */
};

/* One message. Envelope businesses carry [1 version][2 kind][3 text][4 data] in protobuf's encoding; kind, text and
   data are then filled in. For a control packet of RAYNEO_LINK_LENS kind is its number and data its arguments.
   Otherwise kind is 0. All pointers are gone when the handler returns. */
struct rayneo_link_message
{
    uint8_t business;
    uint32_t kind;
    const char *text;                   /* mostly JSON; not terminated */
    size_t text_size;
    const uint8_t *data;
    size_t data_size;
    const uint8_t *payload;             /* everything after the business byte */
    size_t payload_size;
};

typedef void rayneo_link_receive_fn(const struct rayneo_link_message *message);
typedef void rayneo_link_reset_fn(void);

/* Attaches a module to one kind of message of a business, or to RAYNEO_LINK_REST: all kinds nobody else has, and the
   record packets of RAYNEO_LINK_LENS. Both functions run in the link thread. `receive` is never called before the
   registration. `reset` (may be NULL): the phone is gone or begins a new registration, forget the session; it is called
   once however many kinds a module attaches with it. Call at any time, from any thread; a second call for the same
   place replaces the module, NULL removes it. -ENOSPC when the table is full. */
#define RAYNEO_LINK_REST UINT32_MAX
#define RAYNEO_LINK_MODULES 32
int rayneo_link_attach(uint8_t business, uint32_t kind, rayneo_link_receive_fn *receive, rayneo_link_reset_fn *reset);

/* Helpers for the JSON our app writes (no spaces, keys once): the number or the string behind "key": in the text.
   The text of an escaped inner object is returned as it stands, with its backslashes. */
bool rayneo_link_number(const struct rayneo_link_message *message, const char *key, int64_t *value);
bool rayneo_link_string(const struct rayneo_link_message *message, const char *key, char *out, size_t size);
/* The number (also one in quotes) behind "key" in such an inner object, as rayneo_link_string() gives it. */
bool rayneo_link_inner(const char *text, const char *key, int64_t *value);
/* The phone's time (launcher kind 5, "sync_time"): seconds since 1970 and seconds east of UTC. False for another command
   or values that cannot be right. The zone is kept for rayneo_link_zone(). The link sets clock_set_unix() with the time; a module
   that attaches to launcher kind 5 for other settings replaces that and has to do it itself. */
bool rayneo_link_time(const struct rayneo_link_message *message, int64_t *utc, int *east);
int rayneo_link_zone(void);             /* 0 until a phone has said it */

/* ---- sending ------------------------------------------------------------------------------------------- */

/* One frame. Blocks while the phone is slower than we are. 0, -EMSGSIZE, or -ENOTCONN: the phone is not there
   or does not listen; what was sent of the frame is lost with the connection. */
int rayneo_link_send(uint8_t business, const void *payload, size_t size);
int rayneo_link_send_message(uint8_t business, uint32_t kind, const char *json, const void *data, size_t size);

/* Sound: never blocks. At most `bound` frames wait to be sent, the oldest ones are dropped for the new one, and replies
   go before them. Returns how many were dropped, -ENOTCONN or -EMSGSIZE. The message form sends [1 version][2 kind]
   [4 data][5 sequence][6 mode], what our app reads as type 59. rayneo_ble_drop_sound() empties the queue. */
int rayneo_link_send_sound(uint8_t business, const void *payload, size_t size, unsigned bound);
int rayneo_link_send_sound_message(uint8_t business, uint32_t kind, const void *data, size_t size, uint32_t sequence,
                                   uint32_t mode, unsigned bound);

bool rayneo_link_registered(void);

/* ---- state --------------------------------------------------------------------------------------------- */

/* Both addresses as the pairing characteristic shows them (display order). */
struct rayneo_link_identity
{
    uint8_t glasses[6];
    bool bound;                         /* the stock firmware's bond record names a phone */
    uint8_t phone[6];
    char name[33], serial[16];
};

struct rayneo_link_stats
{
    uint32_t frames, bytes;
    uint32_t skipped;                   /* bytes thrown away to find the next frame */
    uint32_t bad_frames;                /* checksum or header wrong */
    uint32_t overrun;                   /* bytes the ring had no room for: must stay 0 */
    uint32_t unregistered, unknown;     /* frames before the registration, frames for nobody */
    uint32_t malformed;                 /* envelopes that are none */
    uint32_t late;                      /* UI messages not sent because the phone is too slow */
};
extern struct rayneo_link_stats rayneo_link_stats;

/* Everything the first run on the glasses has to tell about the link, as JSON; for the log and RAYNEO_LINK_REPORT. */
size_t rayneo_link_report(char *out, size_t size);

/* From the Bluetooth host thread. */
void rayneo_link_opened(void);          /* the phone listens: a new, unregistered session */
void rayneo_link_closed(void);
void rayneo_link_receive(const uint8_t *data, size_t size);
size_t rayneo_link_room(void);          /* free bytes in the ring: the host gives the radio its credits by this */

/* The link thread's work; returns true if there may be more. Tests call it directly. */
void rayneo_link_init(const struct rayneo_link_identity *identity);     /* once, before the phone can connect */
bool rayneo_link_step(uint32_t now_ms);

/* What the link needs from below: rayneo_ble.h (tests bring their own), and */
void rayneo_link_wake(void);                            /* something for rayneo_link_step */

/* The thread of the real image, and the modules that were there before rayneo_link_attach. */
void rayneo_link_start(const struct rayneo_link_identity *identity);

uint16_t rayneo_link_crc(uint16_t crc, const uint8_t *data, size_t size);       /* CRC-16/XMODEM, start 0 */

#endif
