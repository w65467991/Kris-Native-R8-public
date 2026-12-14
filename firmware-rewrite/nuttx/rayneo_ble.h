/* Bluetooth LE host of the glasses: one phone, peripheral role, the stock's advertising and attribute table.
   Below is bsp/bt.h (the radio core, HCI packets), above is rayneo_link.h (frames, registration, modules).
   Study of the stock and the reasons for a host of our own: docs/hw/bt.md. */
#ifndef RAYNEO_NUTTX_BLE_H
#define RAYNEO_NUTTX_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Thread body: starts the radio core and runs the host. Never returns. */
void *rayneo_ble_start(void *arg);

struct rayneo_ble_status
{
    uint8_t state;                      /* enum rayneo_ble_state */
    uint8_t error;                      /* HCI status of the command that ended the start, 0xff = no answer */
    uint16_t failed_command;
    bool connected, encrypted, subscribed;
    uint16_t mtu, interval, latency, timeout;   /* interval in 1.25 ms, timeout in 10 ms */
    uint16_t data_tx, data_rx;          /* link layer payload, 27 until the phone agrees on more */
    uint8_t phy_tx, phy_rx;             /* 1 = 1M, 2 = 2M */
    int8_t rssi;                        /* dBm, how loud the phone was when rayneo_ble_measure() was called last; 127 = not known */
    uint16_t acl_size, acl_count;       /* the radio's buffers for us */
    uint16_t trims[8];                  /* bt_status.trims: analog settings when the radio started */
    uint16_t vusb[2];                   /* bt_status.vusb: the radio's supply before and then */
    bool vusb_stock;
    uint8_t vusb_agrees;                /* 1 the fuse word gives the same, 2 not, 0 not read */
    uint16_t vusb_fuse;
    uint8_t disconnect_reason;          /* of the last connection: 0x13 the phone, 0x08 out of range */
    uint32_t connections, notifications, bytes_out, bytes_in, dropped;
    uint32_t keys_missing;              /* the phone wanted to encrypt with a key we do not have */
    /* Where the time goes. notifications/s low and radio_full rising: the air or the phone. Low and radio_full still:
       we do not hand over fast enough. completed / completions: packets the radio got rid of at a time. */
    uint16_t interval_asked;            /* the last one we asked for, 0 = none yet */
    uint16_t in_flight, in_flight_max;  /* packets with the radio, of acl_count */
    uint32_t radio_full;                /* times there was something to send and no free buffer in the radio */
    uint32_t completions, completed;
    uint32_t reply_bytes, reply_bytes_max;      /* waiting */
    uint16_t sound_frames, sound_frames_max;
    uint32_t sound_dropped;
};
extern struct rayneo_ble_status rayneo_ble_status;

enum rayneo_ble_state { RAYNEO_BLE_OFF, RAYNEO_BLE_STARTING, RAYNEO_BLE_ADVERTISING, RAYNEO_BLE_CONNECTED, RAYNEO_BLE_FAILED };

/* Frames for the phone; `parts` are the pieces of one frame. Any thread but the host's own.
   rayneo_ble_send blocks while the buffer is full. 0 or -ENOTCONN.
   rayneo_ble_send_sound never blocks: at most `bound` frames wait, the oldest are dropped for the new one. Returns how
   many were, -ENOTCONN or -EMSGSIZE (2048 bytes at most). Replies overtake waiting sound. */
struct rayneo_ble_part { const void *data; size_t size; };
int rayneo_ble_send(const struct rayneo_ble_part *parts, size_t count);
int rayneo_ble_send_sound(const struct rayneo_ble_part *parts, size_t count, unsigned bound);
void rayneo_ble_drop_sound(void);       /* the stream was closed: what waits is of no use */
size_t rayneo_ble_backlog(void);        /* bytes of replies not yet with the radio */

/* Ask for 15 to 30 ms between connection events while something is streamed; without it 30 ms while data flows and
   120 ms after 30 s of silence, as the stock asks. The phone decides. Any thread. */
void rayneo_ble_fast(bool on);

/* Ask the radio how loud the phone is; status.rssi has it some milliseconds later. Any thread. */
void rayneo_ble_measure(void);

/* Random bytes from the radio core's generator, mixed. Any thread. */
void rayneo_ble_random(void *out, size_t size);

/* The receive ring has room again. */
void rayneo_ble_room(void);

/* The host without its thread, for the tests. */
void rayneo_ble_open(void);             /* queue the start-up commands */
void rayneo_ble_packet(const uint8_t *h4, size_t length);
uint32_t rayneo_ble_run(uint32_t now_ms);       /* timers and sending; returns when to come back at the latest, ms */

/* What the host needs. NuttX versions at the end of rayneo_ble.c. */
void rayneo_ble_wake(void);             /* let the host thread run; also from interrupts */

#endif
