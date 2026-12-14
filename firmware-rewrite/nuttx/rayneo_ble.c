/* Bluetooth LE host: see rayneo_ble.h. Everything but the last section is plain C without threads and runs in
   the host tests as well. Numbers of chapters are those of the Bluetooth Core specification 5.4. */
#include "rayneo_ble.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>

#include <crypto/aes.h>
#include <crypto/sha2.h>

#include "bt.h"
#include "rayneo_link.h"

#ifdef __NuttX__
#include <stdio.h>
#endif
#if defined(__NuttX__) || (defined(BSP_DSP) && BSP_DSP)
#include "boot.h"
#if BSP_BTH
#include "bth.h"
#endif
#endif
#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
#include "kris_lens.h"
#endif
#if defined(BSP_DSP_TRIAL) && BSP_DSP_TRIAL
#include "dsp.h"
#endif

enum
{
    MTU = 515,                          /* 512 bytes in one notification, the longest value there is */
    PDU_MAX = 4 + MTU,
    REPLIES = 16384, SOUND = 32768,     /* bytes waiting for the radio */
    SOUND_FRAME = 2048,
    LONGER_PACKETS_MS = 1000, ASK_PHY_MS = 3000,        /* after the connection */
    HOST_ACL_SIZE = 1700, HOST_ACL_COUNT = 6,   /* what the stock tells the radio about its own buffers */
    ADVERTISING_SET = 0x11,
    ADVERTISING_REFRESH_MS = 30000,
    COMMAND_MS = 2000,                  /* no answer for so long: the radio core is gone */
    ALIVE_MS = 60000,                   /* ask the radio core something when nothing else was asked for so long */
    RSSI_UNKNOWN = 127,
    IDLE_MS = 30000,                    /* stock: gatt_conn_param_on_data_activity 0x10772cb4 */
    INTERVAL_FAST = 12, INTERVAL_DATA = 24, INTERVAL_IDLE = 96, SUPERVISION = 500,
    CHANNEL_ATT = 4, CHANNEL_SIGNALLING = 5, CHANNEL_SECURITY = 6
};

struct rayneo_ble_status rayneo_ble_status;
#define status rayneo_ble_status

struct pdu { uint16_t size; uint8_t data[PDU_MAX]; };

static struct
{
    uint32_t now;
    uint8_t step;                       /* of the start or of switching the advertising on */
    bool rebuild_advertising;
    uint32_t advertising_at;            /* deadline for recovery or the next enable */
#ifdef __NuttX__
    unsigned hci_logged, hci_suppressed;
    uint32_t disconnections;
    struct { uint16_t size, count; uint8_t error; } classic_acl, le_acl;
    bool acl_seen, att_seen;
#endif
    struct bt_identity me;
    struct bt_bond bonds[BT_BONDS];
    int bond_count;

    /* commands: one at a time, the answer lets the next one go */
    struct { uint8_t size, data[64]; } command[8];
    uint8_t command_in, command_out;
    bool command_sent;
    bool no_rssi;                       /* this radio core did not answer the question */
    uint32_t command_at;

    /* connection */
    uint16_t handle;
    uint8_t peer_type, peer[6];
    uint16_t credits;                   /* free buffers of the radio */
    uint16_t unreturned;                /* packets taken from the radio, for the host's flow control */
    uint16_t interval_asked;            /* 0: nothing yet */
    uint32_t interval_at;
    bool update_running;
    bool talked;                        /* the stock asks for its timing with the first data, not before */
    uint32_t connected_at;
    uint8_t asked;                      /* bit 0 data length, bit 1 PHY */
    uint32_t last_data;
    uint8_t phone_listens;              /* client configuration of the notify characteristic, 1 = notify */
    uint8_t wants_changes;              /* of Service Changed */

    /* receiving: one L2CAP packet is put together */
    uint16_t rx_need, rx_have;
    struct pdu rx;

    /* sending: answers first, then notifications */
    struct pdu answers[3];
    uint8_t answer_in, answer_out;
    struct pdu notification;
    struct pdu *current;
    uint16_t current_sent;
    size_t reply_left;                  /* of the frame that has begun to go out: nothing may come in between */
    size_t sound_left, sound_size;
    uint8_t sound[SOUND_FRAME];
    uint8_t signal_id;
} ble;

/* Shared with other threads. Frames for the phone wait in two queues: replies (who sends one waits for room), and sound,
   where a new frame pushes the oldest one out. Replies go first, but only between whole frames: the phone sees one
   stream of bytes. Each frame lies behind its length. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, writer = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t room = PTHREAD_COND_INITIALIZER;

#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
static bool trial_armed;
static uint32_t trial_rx_at;            /* protected by lock: d3 is handled in the link thread */

void trial_link_watch_arm(void)
{
    pthread_mutex_lock(&lock);
    if (!trial_armed) {
        trial_rx_at = boot_time_ms();
        trial_armed = true;
    }
    pthread_mutex_unlock(&lock);
}

static void trial_link_received(void)
{
    pthread_mutex_lock(&lock);
    if (trial_armed) trial_rx_at = boot_time_ms();
    pthread_mutex_unlock(&lock);
}

static void trial_link_watch(void)
{
#if defined(BSP_DSP_TRIAL) && BSP_DSP_TRIAL
    /* 215: in a serve window the phone is the app in local mode, which may write nothing while it only listens. The window bounds itself
       (dsp_trial_serving() is false at most its seconds + 10 s after it opened), and the 90 s count starts again when it ends. */
    bool serving = dsp_trial_serving();
#else
    bool serving = false;
#endif
    pthread_mutex_lock(&lock);
    if (serving && trial_armed) trial_rx_at = boot_time_ms();
    bool expired = trial_armed && boot_time_ms() - trial_rx_at >= 90000;
    if (expired) trial_armed = false;
    pthread_mutex_unlock(&lock);
    if (expired) kris_lens_trial_interrupted();
}
#endif

struct queue { uint32_t in, out, size; uint8_t *data; };       /* in, out: free running */

static uint8_t reply_bytes[REPLIES], sound_bytes[SOUND];
static struct
{
    bool open;                          /* connected and the phone listens */
    uint32_t session;                   /* a frame belongs to the session it was begun in */
    struct queue replies, sound;
    unsigned sound_frames;
    bool fast, measure;
    uint8_t pool[32];
    uint32_t pool_count;
} shared = {.replies = {0, 0, REPLIES, reply_bytes}, .sound = {0, 0, SOUND, sound_bytes}};

static void queue_put(struct queue *q, const void *from, size_t size)
{
    size_t at = q->in % q->size, part = q->size - at;
    if (part > size) part = size;
    if (part) memcpy(q->data + at, from, part);
    if (size > part) memcpy(q->data, (const uint8_t *)from + part, size - part);
    q->in += (uint32_t)size;
}

static void queue_get(struct queue *q, void *to, size_t size)
{
    size_t at = q->out % q->size, part = q->size - at;
    if (part > size) part = size;
    memcpy(to, q->data + at, part);
    if (size > part) memcpy((uint8_t *)to + part, q->data, size - part);
    q->out += (uint32_t)size;
}

static size_t queue_room(const struct queue *q) { return q->size - (q->in - q->out); }

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

/* ---- random numbers ---------------------------------------------------------------------------------- */

static void stir(const void *data, size_t size)
{
    SHA2_CTX hash;
    pthread_mutex_lock(&lock);
    sha256init(&hash);
    sha256update(&hash, shared.pool, sizeof shared.pool);
    sha256update(&hash, data, size);
    sha256final(shared.pool, &hash);
    pthread_mutex_unlock(&lock);
}

void rayneo_ble_random(void *out, size_t size)
{
    uint8_t block[32];
    SHA2_CTX hash;
    for (uint8_t *to = out; size; )
    {
        size_t part = size < sizeof block ? size : sizeof block;
        pthread_mutex_lock(&lock);
        uint32_t tag[2] = {++shared.pool_count, 0x4f555421};
        sha256init(&hash);
        sha256update(&hash, shared.pool, sizeof shared.pool);
        sha256update(&hash, tag, sizeof tag);
        sha256final(block, &hash);
        tag[1] = 0x4e455854;
        sha256init(&hash);              /* what was given out says nothing about what comes next */
        sha256update(&hash, shared.pool, sizeof shared.pool);
        sha256update(&hash, tag, sizeof tag);
        sha256final(shared.pool, &hash);
        pthread_mutex_unlock(&lock);
        memcpy(to, block, part);
        to += part;
        size -= part;
    }
}

/* ---- commands ---------------------------------------------------------------------------------------- */

static void command(unsigned opcode, const void *parameters, size_t size)
{
    uint8_t next = (ble.command_in + 1) % 8;
    if (next == ble.command_out || size > 60) { status.dropped++; return; }
    uint8_t *data = ble.command[ble.command_in].data;
    data[0] = 1;
    put16(data + 1, opcode);
    data[3] = (uint8_t)size;
    if (size) memcpy(data + 4, parameters, size);
    ble.command[ble.command_in].size = (uint8_t)(4 + size);
    ble.command_in = next;
}

static void send_commands(void)
{
    if (ble.command_sent || ble.command_in == ble.command_out) return;
    if (bt_send(ble.command[ble.command_out].data, ble.command[ble.command_out].size) != BT_OK) return;
    ble.command_sent = true;
    ble.command_at = ble.now;
}

/* ---- advertising ------------------------------------------------------------------------------------- */

enum { FIRST_ADVERTISING = 18, ENABLE_ADVERTISING = FIRST_ADVERTISING + 3,
       ADVERTISING_ON, DISABLE_ADVERTISING };                                  /* steps of next_step() */

static void reversed(uint8_t *to, const uint8_t *from) { for (int i = 0; i < 6; i++) to[i] = from[5 - i]; }

static uint8_t bond_state(void) { return ble.me.bound ? 2 : 0; }        /* high nibble: "new phones may pair", never */

static void advertising_enable(bool enable)
{
    const uint8_t p[6] = {enable, 1, ADVERTISING_SET, 0, 0, 0};
    command(0x2039, p, sizeof p);
}

static void advertise(unsigned step)    /* one command per step */
{
    uint8_t p[40] = {ADVERTISING_SET};
    switch (step)
    {
    case 0:                             /* LE Set Extended Advertising Parameters: as ADV_IND, 30 ms, public address */
    {
        static const uint8_t parameters[25] = {ADVERTISING_SET, 0x13, 0, 0x30, 0, 0, 0x30, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 0,
                                               0, 0, 1, 0, 1, 14, 0};
        command(0x2036, parameters, sizeof parameters);
        break;
    }
    case 1:                             /* build_adv_packet 0x10832460 */
    {
        size_t name = strnlen(ble.me.name, 18);
        uint8_t *d = p + 4;
        p[1] = 3;                       /* complete data */
        p[3] = (uint8_t)(3 + 2 + name + 4);
        memcpy(d, "\2\1\0", 3);
        d[3] = (uint8_t)(name + 1);
        d[4] = 9;
        memcpy(d + 5, ble.me.name, name);
        memcpy(d + 5 + name, "\3\3\x1d\xb8", 4);
        command(0x2037, p, 4u + p[3]);
        break;
    }
    case 2:                             /* build_scan_rsp_packet 0x108324c0 */
        p[1] = 3;
        p[3] = 20;
        memcpy(p + 4, "\x13\xff\x16\x57", 4);
        p[8] = ble.me.model;
        reversed(p + 9, ble.me.classic);
        p[15] = ble.me.colour | 0x10;
        p[16] = bond_state();
        if (ble.me.bound) memcpy(p + 17, ble.me.phone, 6);
        p[23] = ble.me.lens_data;
        command(0x2038, p, 24);
        break;
    case 3:
        advertising_enable(true);
        break;
    }
}

static void advertise_again(void)
{
    if (status.connected || status.state == RAYNEO_BLE_FAILED || ble.step < ENABLE_ADVERTISING) return;
    ble.rebuild_advertising = true;
    ble.advertising_at = ble.now;        /* next run, after the rest of the received events */
}

/* ---- start ------------------------------------------------------------------------------------------- */

static void next_step(void)             /* the stock host's order, without what only classic Bluetooth needs */
{
    uint8_t p[8];
    switch (ble.step)
    {
    case 0: command(0x0c03, NULL, 0); break;                                    /* Reset */
    case 1: command(0x1005, NULL, 0); break;                                    /* Read Buffer Size */
    case 2: command(0x2002, NULL, 0); break;                                    /* LE Read Buffer Size */
    case 3:
        put16(p, HOST_ACL_SIZE);
        p[2] = 0xff;
        put16(p + 3, HOST_ACL_COUNT);
        put16(p + 5, 6);
        command(0x0c33, p, 7);                                                  /* Host Buffer Size */
        break;
    case 4: command(0x0c31, "\1", 1); break;                                    /* Controller To Host Flow Control: data */
    case 5: p[0] = 1; memcpy(p + 1, ble.me.le, 6); command(0xfc72, p, 7); break;        /* vendor: our addresses */
    case 6: p[0] = 0; memcpy(p + 1, ble.me.classic, 6); command(0xfc72, p, 7); break;
    case 7: command(0x0c01, "\xff\xff\xff\xff\xff\xff\xff\x3f", 8); break;      /* Set Event Mask */
    case 8: command(0x2001, "\xff\xff\xff\xff\xff\xff\x1f\0", 8); break;        /* LE Set Event Mask */
    case 9: command(0xfc8f, "\x33\3\0\1", 4); break;                            /* vendor: meaning unknown, always sent */
    case 10: command(0x0c6d, "\1\0", 2); break;                                 /* Write LE Host Support */
    case 11: command(0x2005, ble.me.le, 6); break;                              /* LE Set Random Address */
    case 12: command(0xfc77, "\1\1\xd0\7\x32\0\0\0", 8); break;                 /* vendor: the radio core may sleep */
    case 13: command(0x2024, "\xfb\0\x90\x42", 4); break;                       /* LE default data length 251 bytes */
    case 14: case 15: case 16: case 17: command(0x2018, NULL, 0); break;        /* LE Rand */
    case DISABLE_ADVERTISING: advertising_enable(false); break;                /* parameters require a disabled set */
    default: advertise(ble.step - FIRST_ADVERTISING); break;
    }
}

static void ask_interval_slowly(void);

static bool required(unsigned opcode)   /* without these there is no link; the others may be refused */
{
    return opcode == 0x0c03 || opcode == 0x2002 || opcode == 0x2001 || (opcode >= 0x2036 && opcode <= 0x2039);
}

static void subscribed(uint8_t value)
{
    bool was = ble.phone_listens & 1, is = value & 1;
    ble.phone_listens = value;
    if (was == is) return;
    status.subscribed = is;
    pthread_mutex_lock(&lock);
    shared.open = is;
    shared.session++;
    shared.replies.in = shared.replies.out = shared.sound.in = shared.sound.out = 0;
    shared.sound_frames = 0;
    ble.reply_left = ble.sound_left = 0;
    pthread_cond_broadcast(&room);
    pthread_mutex_unlock(&lock);
    if (is) rayneo_link_opened(); else rayneo_link_closed();
}

static void give_up(uint8_t error, unsigned opcode)     /* the radio core is of no use any more: let nobody wait for it */
{
    status.state = RAYNEO_BLE_FAILED;
    status.error = error;
    status.failed_command = (uint16_t)opcode;
    status.connected = status.encrypted = false;
    subscribed(0);
}

static void command_done(unsigned opcode, uint8_t error, const uint8_t *p, size_t size)
{
#ifdef __NuttX__
    if (opcode == 0xfc77 || opcode == 0xfc8f) bt_log("HCI %04x status %02x", opcode, error);
    if (status.state == RAYNEO_BLE_STARTING)
    {
        if (opcode == 0x1005)
        {
            ble.classic_acl.error = error;
            if (!error && size >= 6)
            {
                ble.classic_acl.size = le16(p);
                ble.classic_acl.count = le16(p + 3);
            }
        }
        if (opcode == 0x2002)
        {
            ble.le_acl.error = error;
            if (!error && size >= 3)
            {
                ble.le_acl.size = le16(p);
                ble.le_acl.count = p[2];
            }
        }
    }
#endif
    if (opcode == 0x1005 && !error && size >= 6 && !status.acl_size)
    {
        status.acl_size = le16(p);      /* in case the LE side shares the buffers: LE Read Buffer Size then says 0 */
        status.acl_count = le16(p + 3);
    }
    if (opcode == 0x2002 && !error && size >= 3 && le16(p) && p[2])
    {
        status.acl_size = le16(p);
        status.acl_count = p[2];
    }
    if (opcode == 0x2018 && !error) stir(p, size);
    if (opcode == 0x2030 && !error && size >= 4 && status.connected) { status.phy_tx = p[2]; status.phy_rx = p[3]; }
    if (opcode == 0x1405) status.rssi = !error && size >= 3 && status.connected ? (int8_t)p[2] : RSSI_UNKNOWN;
    if (opcode == 0x2002 && !error && !status.acl_count) error = 0xfe;  /* answered, but no buffers at all */
    if (opcode == 0x2013 && error)
    {
        ble.update_running = false;
        if (status.connected && error == 0x1a) ask_interval_slowly();   /* the phone lacks the link layer's way */
    }
    if (status.connected || status.state == RAYNEO_BLE_FAILED) return;
    if (ble.step == ADVERTISING_ON)
    {
        if (opcode == 0x2039 && error == 0x42) advertise_again();     /* Unknown Advertising Identifier */
        return;
    }
    if (error && required(opcode) && !(ble.step == DISABLE_ADVERTISING && error == 0x42))
    {
        if (status.state == RAYNEO_BLE_STARTING) give_up(error, opcode);
        else
        {
            ble.step = ADVERTISING_ON;
            ble.rebuild_advertising = true;
            ble.advertising_at = ble.now + ADVERTISING_REFRESH_MS;
        }
        return;
    }
    ble.step = ble.step == DISABLE_ADVERTISING ? FIRST_ADVERTISING : ble.step + 1;
#ifdef __NuttX__
    if (ble.step == FIRST_ADVERTISING && status.state == RAYNEO_BLE_STARTING)
        bt_log("ACL 1005 size=%u count=%u st=%02x, 2002 size=%u count=%u st=%02x",
               ble.classic_acl.size, ble.classic_acl.count, ble.classic_acl.error,
               ble.le_acl.size, ble.le_acl.count, ble.le_acl.error);
#endif
    if (ble.step == ADVERTISING_ON)
    {
        status.state = RAYNEO_BLE_ADVERTISING;
        if (!ble.rebuild_advertising) ble.advertising_at = ble.now + ADVERTISING_REFRESH_MS;
    }
    else next_step();
}

static void answered(unsigned opcode, uint8_t error, const uint8_t *p, size_t size)
{
#ifdef __NuttX__
    if (error && (opcode == 0xfc72 || opcode == 0x2005))
    {
        const char *kind = opcode == 0x2005 || ble.command[ble.command_out].data[4] ? "LE" : "classic";
        bt_log("identity HCI %04x %s status %02x", opcode, kind, error);
    }
#endif
    ble.command_sent = false;
    ble.command_out = (ble.command_out + 1) % 8;
    command_done(opcode, error, p, size);
}

/* ---- sending ----------------------------------------------------------------------------------------- */

static struct pdu *answer_slot(void)    /* NULL: the phone sends faster than it reads, and has to wait */
{
    return (ble.answer_in + 1) % 3 == ble.answer_out ? NULL : &ble.answers[ble.answer_in];
}

static void answer(unsigned channel, const uint8_t *data, size_t size)
{
    struct pdu *pdu = answer_slot();
    if (!pdu) { status.dropped++; return; }
    put16(pdu->data, (unsigned)size);
    put16(pdu->data + 2, channel);
    if (data != pdu->data + 4) memcpy(pdu->data + 4, data, size);
    pdu->size = (uint16_t)(4 + size);
    ble.answer_in = (ble.answer_in + 1) % 3;
}

static size_t frames(uint8_t *out, size_t limit)        /* the next bytes for the phone; with the lock held */
{
    size_t n = 0;
    while (n < limit)
    {
        if (ble.sound_left)
        {
            size_t part = ble.sound_left < limit - n ? ble.sound_left : limit - n;
            memcpy(out + n, ble.sound + ble.sound_size - ble.sound_left, part);
            ble.sound_left -= part;
            n += part;
        }
        else if (ble.reply_left)
        {
            size_t part = ble.reply_left < limit - n ? ble.reply_left : limit - n;
            if (shared.replies.in - shared.replies.out < part) break;   /* still being written: no short packets */
            queue_get(&shared.replies, out + n, part);
            ble.reply_left -= part;
            n += part;
        }
        else if (shared.replies.in != shared.replies.out)
        {
            uint32_t size;
            queue_get(&shared.replies, &size, sizeof size);
            ble.reply_left = size;
        }
        else if (shared.sound_frames)
        {
            uint32_t size;
            queue_get(&shared.sound, &size, sizeof size);
            queue_get(&shared.sound, ble.sound, size);
            ble.sound_left = ble.sound_size = size;
            shared.sound_frames--;
        }
        else break;
    }
    return n;
}

static struct pdu *next_notification(void)
{
    struct pdu *pdu = &ble.notification;
    if (!(ble.phone_listens & 1)) return NULL;
    pthread_mutex_lock(&lock);
    size_t count = frames(pdu->data + 7, status.mtu - 3u);
    status.reply_bytes = shared.replies.in - shared.replies.out;
    status.sound_frames = (uint16_t)shared.sound_frames;
    pthread_cond_broadcast(&room);
    pthread_mutex_unlock(&lock);
    if (!count) return NULL;
    put16(pdu->data, (unsigned)(3 + count));
    put16(pdu->data + 2, CHANNEL_ATT);
    pdu->data[4] = 0x1b;                /* Handle Value Notification */
    put16(pdu->data + 5, 0x8002);
    pdu->size = (uint16_t)(7 + count);
    status.notifications++;
    status.bytes_out += (uint32_t)count;
    ble.last_data = ble.now;
    ble.talked = true;
    return pdu;
}

static void send_data(void)             /* as many packets as the radio has buffers: it fills each connection event itself */
{
    static uint8_t packet[BT_PACKET_MAX];
    while (status.connected && ble.credits && bt_tx_free())
    {
        if (!ble.current)
        {
            if (ble.answer_out != ble.answer_in) ble.current = &ble.answers[ble.answer_out];
            else ble.current = next_notification();
            ble.current_sent = 0;
            if (!ble.current) return;
        }
        size_t part = ble.current->size - ble.current_sent, limit = status.acl_size;
        if (limit > BT_PACKET_MAX - 5) limit = BT_PACKET_MAX - 5;
        if (part > limit) part = limit;
        packet[0] = 2;
        put16(packet + 1, ble.handle | (ble.current_sent ? 0x1000 : 0));        /* first (not flushable) / goes on */
        put16(packet + 3, (unsigned)part);
        memcpy(packet + 5, ble.current->data + ble.current_sent, part);
        if (bt_send(packet, 5 + part) != BT_OK) return;
        ble.credits--;
        status.in_flight = status.acl_count - ble.credits;
        if (status.in_flight > status.in_flight_max) status.in_flight_max = status.in_flight;
        ble.current_sent += (uint16_t)part;
        if (ble.current_sent == ble.current->size)
        {
            if (ble.current != &ble.notification) ble.answer_out = (ble.answer_out + 1) % 3;
            ble.current = NULL;
        }
    }
    if (!status.connected || ble.credits) return;
    pthread_mutex_lock(&lock);
    status.radio_full += ble.current || shared.sound_frames || shared.replies.in != shared.replies.out;
    pthread_mutex_unlock(&lock);
}

/* Tells the radio that its packets have been taken: only while the receive ring has room for all it may send. */
static void return_packets(void)
{
    if (!ble.unreturned || !status.connected || rayneo_link_room() < HOST_ACL_SIZE * HOST_ACL_COUNT) return;
    uint8_t p[9] = {1, 0x35, 0x0c, 5, 1};       /* Host Number Of Completed Packets: no answer, no waiting */
    put16(p + 5, ble.handle);
    put16(p + 7, ble.unreturned);
    if (bt_send(p, sizeof p) == BT_OK) ble.unreturned = 0;
}

/* ---- attributes -------------------------------------------------------------------------------------- */

/* The stock's table, handle for handle (read over the air in the emulator, docs/hw/bt.md section 6). An iPhone keeps the
   table it once read, also across firmware changes: it must never differ. */
enum { READ = 1, WRITE = 2, COMMAND = 4, PAIRED = 8, REFUSED = 16 };    /* PAIRED: writing needs an encrypted link */

struct attribute
{
    uint16_t handle, end;               /* end: of a service's handles */
    uint16_t type;                      /* 16-bit UUID, 0 = long[] */
    const uint8_t *type128;
    uint8_t access, size;
    const uint8_t *value;
};

static const uint8_t uuid_notify[16] = {0x4b,0xea,0xd2,0xcb,0x5f,0x95,0x3c,0xa0,0xf3,0x41,0x08,0x36,0x35,0xe2,0xb3,0x7d};
static const uint8_t uuid_write[16] = {0xf9,0xc4,0xc3,0xb2,0x38,0x9c,0x31,0x9c,0xab,0x49,0xd3,0x2b,0xd5,0x70,0x8b,0xea};
static const uint8_t uuid_info[16] = {0xf9,0xc5,0xc5,0xb1,0x38,0x9d,0x31,0x9c,0xab,0x49,0xd3,0x2b,0xc5,0x60,0x8b,0xea};
#define B (const uint8_t *)
#define UUID_NOTIFY "\x4b\xea\xd2\xcb\x5f\x95\x3c\xa0\xf3\x41\x08\x36\x35\xe2\xb3\x7d"
#define UUID_WRITE "\xf9\xc4\xc3\xb2\x38\x9c\x31\x9c\xab\x49\xd3\x2b\xd5\x70\x8b\xea"
#define UUID_INFO "\xf9\xc5\xc5\xb1\x38\x9d\x31\x9c\xab\x49\xd3\x2b\xc5\x60\x8b\xea"

static const struct attribute attributes[] = {
    {0x0001, 0x001f, 0x2800, NULL, READ, 2, B"\x00\x18"},
    {0x0002, 0, 0x2803, NULL, READ, 5, B"\x0a\x03\0\x00\x2a"},
    {0x0003, 0, 0x2a00, NULL, READ | WRITE, 0, NULL},                           /* device name */
    {0x0004, 0, 0x2803, NULL, READ, 5, B"\x02\x05\0\x01\x2a"},
    {0x0005, 0, 0x2a01, NULL, READ, 2, B"\0\0"},                                /* appearance: unknown */
    {0x0006, 0, 0x2803, NULL, READ, 5, B"\x02\x07\0\xa6\x2a"},
    {0x0007, 0, 0x2aa6, NULL, READ, 1, B"\0"},                                  /* no address resolution as a central */
    {0x0008, 0, 0x2803, NULL, READ, 5, B"\x0a\x09\0\x04\x2a"},
    {0x0009, 0, 0x2a04, NULL, READ | WRITE, 8, B"\x18\0\x18\0\0\0\xf4\x01"},    /* preferred connection: 30 ms, 5 s */
    {0x0020, 0x003f, 0x2800, NULL, READ, 2, B"\x01\x18"},
    {0x0021, 0, 0x2803, NULL, READ, 5, B"\x20\x22\0\x05\x2a"},
    {0x0022, 0, 0x2a05, NULL, 0, 0, NULL},                                      /* Service Changed: never sent */
    {0x0023, 0, 0x2902, NULL, READ | WRITE, 0, NULL},
    {0x0024, 0, 0x2803, NULL, READ, 5, B"\x02\x25\0\x29\x2b"},
    {0x0025, 0, 0x2b29, NULL, READ | REFUSED, 0, NULL},                         /* the stock answers 0x85 to these three */
    {0x0026, 0, 0x2803, NULL, READ, 5, B"\x02\x27\0\x3a\x2b"},
    {0x0027, 0, 0x2b3a, NULL, READ | REFUSED, 0, NULL},
    {0x0028, 0, 0x2803, NULL, READ, 5, B"\x02\x29\0\x2a\x2b"},
    {0x0029, 0, 0x2b2a, NULL, READ | REFUSED, 0, NULL},
    {0x8000, 0x80ff, 0x2800, NULL, READ, 2, B"\x1d\xb8"},
    {0x8001, 0, 0x2803, NULL, READ, 19, B"\x30\x02\x80" UUID_NOTIFY},
    {0x8002, 0, 0, uuid_notify, 0, 0, NULL},
    {0x8003, 0, 0x2902, NULL, READ | WRITE, 0, NULL},
    {0x8004, 0, 0x2803, NULL, READ, 19, B"\x06\x05\x80" UUID_WRITE},
    {0x8005, 0, 0, uuid_write, READ | WRITE | COMMAND, 13, B"Hello RAYNEO!"},   /* rx_char_on_read 0x107726bc */
    {0x8006, 0, 0x2803, NULL, READ, 19, B"\x0e\x07\x80" UUID_INFO},
    {0x8007, 0, 0, uuid_info, READ | WRITE | COMMAND | PAIRED, 0, NULL},
};
#define ATTRIBUTES (sizeof attributes / sizeof *attributes)

static size_t value_of(const struct attribute *a, uint8_t out[32])
{
    switch (a->handle)
    {
    case 0x0003:
    {
        size_t size = strnlen(ble.me.name, sizeof ble.me.name - 1);
        memcpy(out, ble.me.name, size);
        return size;
    }
    case 0x0023: put16(out, ble.wants_changes); return 2;
    case 0x8003: put16(out, ble.phone_listens); return 2;
    case 0x8007:                        /* config_gatt_char_read_status_data 0x10760968 */
        memset(out, 0, 20);
        reversed(out, ble.me.classic);
        out[6] = bond_state();
        if (ble.me.bound) memcpy(out + 7, ble.me.phone, 6);
        return 20;
    }
    memcpy(out, a->value, a->size);
    return a->size;
}

static const struct attribute *attribute(unsigned handle)
{
    for (size_t i = 0; i < ATTRIBUTES; i++) if (attributes[i].handle == handle) return &attributes[i];
    return NULL;
}

static bool is_type(const struct attribute *a, const uint8_t *uuid, size_t size)
{
    static const uint8_t base[12] = {0xfb,0x34,0x9b,0x5f,0x80,0,0,0x80,0,0x10,0,0};
    if (size == 2) return a->type && a->type == le16(uuid);
    if (a->type) return !memcmp(uuid, base, 12) && le16(uuid + 12) == a->type && !le16(uuid + 14);
    return !memcmp(uuid, a->type128, 16);
}

static uint8_t write_attribute(unsigned handle, const uint8_t *data, size_t size, bool response)    /* ATT error */
{
    const struct attribute *a = attribute(handle);
    if (!a) return 0x01;
    if (!(a->access & (response ? WRITE : COMMAND | WRITE))) return 0x03;
    if (a->access & PAIRED && !status.encrypted && response) return 0x05;       /* makes an iPhone pair */
    switch (handle)
    {
    case 0x0023: case 0x8003:
        if (size != 2) return 0x0d;
        if (handle == 0x8003) subscribed(data[0] & 3); else ble.wants_changes = data[0] & 3;
        return 0;
    case 0x8005:
        status.bytes_in += (uint32_t)size;
        ble.last_data = ble.now;
        ble.talked = true;
        rayneo_link_receive(data, size);
        return 0;
    }
    return 0;                           /* name, connection wishes, pairing info: accepted and ignored, as the stock does */
}

static void att(const uint8_t *q, size_t size)
{
#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
    if (size) trial_link_received();    /* a complete ATT PDU from the connected peer, even if we cannot answer */
#endif
#ifdef __NuttX__
    /* Requests have an even method number. 0x1c and 0x1e are indication and confirmation. */
    if (!ble.att_seen && size && q[0] >= 0x02 && q[0] <= 0x20 && !(q[0] & 1) &&
        q[0] != 0x14 && q[0] != 0x1a && q[0] != 0x1c && q[0] != 0x1e)
    {
        ble.att_seen = true;
        bt_log("ATT first request op=%02x", q[0]);
    }
#endif
    struct pdu *slot = answer_slot();
    if (!size || !slot) { status.dropped += !slot; return; }
    uint8_t *a = slot->data + 4, value[32];
    uint8_t op = q[0], error = 0x04;    /* Invalid PDU */
    size_t room_left = status.mtu, n = 0;
    unsigned first = size >= 3 ? le16(q + 1) : 0, last = size >= 5 ? le16(q + 3) : 0;
    bool range = size >= 5 && first && first <= last;

    if (op & 0x40)                      /* commands get no answer, whatever happens */
    {
        if (op == 0x52 && size >= 3) write_attribute(first, q + 3, size - 3, false);
        return;
    }
    switch (op)
    {
    case 0x02:                          /* Exchange MTU */
        if (size != 3) break;
        a[0] = 3;
        put16(a + 1, MTU);
        answer(CHANNEL_ATT, a, 3);
        status.mtu = first < 23 ? 23 : first > MTU ? MTU : (uint16_t)first;
#ifdef __NuttX__
        bt_log("ATT MTU %u", status.mtu);
#endif
        return;
    case 0x04:                          /* Find Information */
        if (!range) { if (size == 5) error = 0x01; break; }
        error = 0x0a;
        a[0] = 5;
        for (size_t i = 0; i < ATTRIBUTES; i++)
        {
            const struct attribute *t = &attributes[i];
            uint8_t format = t->type ? 1 : 2;
            size_t each = t->type ? 4 : 18;
            if (t->handle < first || t->handle > last) continue;
            if (!n) { a[1] = format; n = 2; }
            if (a[1] != format || n + each > room_left) break;
            put16(a + n, t->handle);
            if (t->type) put16(a + n + 2, t->type); else memcpy(a + n + 2, t->type128, 16);
            n += each;
        }
        break;
    case 0x06:                          /* Find By Type Value: services by UUID */
        if (size < 7 || !range) { if (size >= 7) error = 0x01; break; }
        error = 0x0a;
        a[0] = 7;
        for (size_t i = 0; i < ATTRIBUTES; i++)
        {
            const struct attribute *t = &attributes[i];
            if (t->handle < first || t->handle > last || le16(q + 5) != 0x2800 || t->type != 0x2800) continue;
            if (size - 7 != t->size || memcmp(q + 7, t->value, t->size)) continue;
            if (!n) n = 1;
            if (n + 4 > room_left) break;
            put16(a + n, t->handle);
            put16(a + n + 2, t->end);
            n += 4;
        }
        break;
    case 0x08:                          /* Read By Type */
    case 0x10:                          /* Read By Group Type */
        if ((size != 7 && size != 21) || !range) { if (size == 7 || size == 21) error = 0x01; break; }
        error = 0x0a;
        if (op == 0x10 && !(size == 7 && le16(q + 5) == 0x2800))
        {
            if (size != 7 || le16(q + 5) != 0x2801) error = 0x10;       /* 0x2801: there are no secondary services */
            break;
        }
        a[0] = op + 1;
        for (size_t i = 0; i < ATTRIBUTES; i++)
        {
            const struct attribute *t = &attributes[i];
            if (t->handle < first || t->handle > last || !is_type(t, q + 5, size - 5)) continue;
            if (!(t->access & READ) || t->access & REFUSED)
            {
                if (!n) { error = t->access & READ ? 0x85 : 0x02; first = t->handle; }
                break;
            }
            size_t length = value_of(t, value), head = op == 0x10 ? 4 : 2;
            if (length > room_left - 2 - head) length = room_left - 2 - head;
            if (!n) { a[1] = (uint8_t)(head + length); n = 2; }
            if (a[1] != head + length || n + a[1] > room_left) break;
            put16(a + n, t->handle);
            if (op == 0x10) put16(a + n + 2, t->end);
            memcpy(a + n + head, value, length);
            n += head + length;
        }
        break;
    case 0x0a:                          /* Read */
    case 0x0c:                          /* Read Blob */
    {
        if (size != (op == 0x0a ? 3u : 5u)) break;
        const struct attribute *t = attribute(first);
        size_t offset = op == 0x0c ? last : 0;
        if (!t) { error = 0x01; break; }
        if (!(t->access & READ)) { error = 0x02; break; }
        if (t->access & REFUSED) { error = 0x85; break; }
        size_t length = value_of(t, value);
        if (offset > length) { error = 0x07; break; }
        length -= offset;
        if (length > room_left - 1) length = room_left - 1;
        a[0] = op + 1;
        memcpy(a + 1, value + offset, length);
        n = 1 + length;
        break;
    }
    case 0x12:                          /* Write */
        if (size < 3) break;
        error = write_attribute(first, q + 3, size - 3, true);
        a[0] = 0x13;
        n = error ? 0 : 1;
        break;
    case 0x1e:                          /* confirmation of an indication we never send */
        return;
    default:
        error = 0x06;                   /* Request Not Supported: multiple and queued reads and writes */
        break;
    }
    if (!n)
    {
        a[0] = 1;
        a[1] = op;
        put16(a + 2, first);
        a[4] = error;
        n = 5;
    }
    answer(CHANNEL_ATT, a, n);
}

/* ---- signalling and pairing -------------------------------------------------------------------------- */

static void signalling(const uint8_t *p, size_t size)
{
    if (size < 4 || p[0] == 0x01 || p[0] == 0x13) return;       /* answers to our connection wish */
    uint8_t reject[6] = {0x01, p[1], 2, 0, 0, 0};               /* Command Reject: not understood */
    answer(CHANNEL_SIGNALLING, reject, sizeof reject);
}

static void security(const uint8_t *p, size_t size)
{
    /* New pairings are refused: nothing here may write the flash yet, and a phone that remembers a pairing the
       glasses forget at the next start could not connect again until its owner removes the glasses by hand. */
    if (size && p[0] == 0x01) answer(CHANNEL_SECURITY, (const uint8_t *)"\5\5", 2);     /* Pairing Not Supported */
}

static bool resolves(const struct bt_bond *bond, uint8_t type, const uint8_t address[6])
{
    uint8_t key[16], block[16] = {0}, out[16], any = 0;
    AES_CTX aes;
    if ((type & 1) == bond->address_type % 2 && !memcmp(address, bond->address, 6)) return true;
    for (int i = 0; i < 16; i++) any |= key[i] = bond->irk[15 - i];
    if (!any || !(type & 1) || (address[5] & 0xc0) != 0x40) return false;
    block[13] = address[5];             /* ah(), Vol 3 Part H 2.2.2 */
    block[14] = address[4];
    block[15] = address[3];
    aes_setkey(&aes, key, 16);
    aes_encrypt(&aes, block, out);
    return out[13] == address[2] && out[14] == address[1] && out[15] == address[0];
}

static void key_request(const uint8_t *p)       /* handle, random number, diversifier */
{
    uint8_t reply[18];
    for (int i = 0; i < ble.bond_count; i++)
    {
        const struct bt_bond *bond = &ble.bonds[i];
        if (memcmp(p + 2, bond->rand, 8) || memcmp(p + 10, bond->ediv, 2) || !resolves(bond, ble.peer_type, ble.peer)) continue;
        memcpy(reply, p, 2);
        memcpy(reply + 2, bond->ltk, 16);
        command(0x201a, reply, 18);
        return;
    }
    status.keys_missing++;
    command(0x201b, p, 2);
}

/* ---- connection -------------------------------------------------------------------------------------- */

static void ask_interval(uint16_t interval, uint16_t most)
{
    uint8_t p[14] = {0};
    uint32_t since = ble.now - ble.interval_at;
    if (ble.update_running && since < IDLE_MS) return;
    /* Not granted, or changed by the phone since: ask again, but not all the time. */
    if (ble.interval_asked == interval && ((status.interval >= interval && status.interval <= most) || since < IDLE_MS)) return;
    ble.interval_asked = interval;
    ble.interval_at = ble.now;
    ble.update_running = true;
    put16(p, ble.handle);
    put16(p + 2, interval);
    put16(p + 4, most);
    put16(p + 8, SUPERVISION);
    status.interval_asked = interval;
    command(0x2013, p, sizeof p);       /* LE Connection Update, as hal_gatt_conn_para_update 0x10772c24 */
}

static void ask_packets(void)           /* the phone usually does this; with 27 bytes a notification takes 20 packets */
{
    uint8_t p[6];
    ble.asked |= 1;
    if (status.data_tx > 27) return;
    put16(p, ble.handle);
    put16(p + 2, 251);
    put16(p + 4, 17040);
    command(0x2022, p, sizeof p);       /* LE Set Data Length */
}

static void ask_phy(void)               /* to know, not to change: the stock never asks for 2M and takes it when offered */
{
    uint8_t p[2];
    ble.asked |= 2;
    put16(p, ble.handle);
    command(0x2030, p, sizeof p);       /* LE Read PHY */
}

static void ask_rssi(void)
{
    uint8_t p[2];
    put16(p, ble.handle);
    command(0x1405, p, sizeof p);       /* Read RSSI */
}

static void ask_interval_slowly(void)   /* L2CAP Connection Parameter Update Request */
{
    uint8_t p[12] = {0x12, 0, 8, 0};
    if (!++ble.signal_id) ble.signal_id = 1;
    p[1] = ble.signal_id;
    put16(p + 4, ble.interval_asked);
    put16(p + 6, ble.interval_asked == INTERVAL_FAST ? INTERVAL_DATA : ble.interval_asked);
    put16(p + 10, SUPERVISION);
    answer(CHANNEL_SIGNALLING, p, sizeof p);
}

static void connected(uint8_t error, const uint8_t *p, const uint8_t *timing)
{
    uint8_t handle[2];
    if (status.connected || status.state == RAYNEO_BLE_FAILED ||
        (status.state == RAYNEO_BLE_STARTING && ble.step != ENABLE_ADVERTISING)) return;
    if (error) { advertise_again(); return; }
    ble.command_in = (ble.command_out + ble.command_sent) % 8;
    ble.step = ADVERTISING_ON;
    ble.rebuild_advertising = false;
    ble.handle = le16(p) & 0xfff;
    ble.peer_type = p[3];
    memcpy(ble.peer, p + 4, 6);
    ble.credits = status.acl_count;
    ble.unreturned = 0;
    ble.interval_asked = 0;
    ble.update_running = ble.talked = false;
#ifdef __NuttX__
    ble.acl_seen = ble.att_seen = false;
#endif
    ble.phone_listens = ble.wants_changes = 0;
    ble.rx_need = ble.rx_have = 0;
    ble.answer_in = ble.answer_out = 0;
    ble.current = NULL;
    ble.last_data = ble.connected_at = ble.now;
    ble.asked = 0;
    ble.reply_left = ble.sound_left = 0;
    status.in_flight = 0;
    status.interval_asked = 0;
    status.interval = le16(timing);
    status.latency = le16(timing + 2);
    status.timeout = le16(timing + 4);
    status.mtu = 23;
    status.data_tx = status.data_rx = 27;
    status.phy_tx = status.phy_rx = 1;
    status.rssi = RSSI_UNKNOWN;
    status.encrypted = false;
    status.connected = true;
    status.connections++;
    status.state = RAYNEO_BLE_CONNECTED;
    advertising_enable(false);          /* an enable already in flight may have restarted the set */
    command(0x203c, "\x11", 1);         /* LE Remove Advertising Set */
    put16(handle, ble.handle);
    command(0x2016, handle, 2);         /* LE Read Remote Features: what the phone lets us ask for */
    command(0x2018, NULL, 0);
}

#ifdef __NuttX__
static void log_rx(const char *when)
{
    bt_log("RX%s received=%lu spurious=%lu", when,
           (unsigned long)bt_status.received, (unsigned long)bt_status.spurious);
}
#endif

static void disconnected(uint8_t reason)
{
    status.disconnect_reason = reason;
    status.connected = status.encrypted = false;
#ifdef __NuttX__
    ble.disconnections++;
    log_rx(" disconnect");
#endif
    subscribed(0);
    ble.current = NULL;
    ble.command_in = (ble.command_out + ble.command_sent) % 8;  /* drop commands for the old connection */
    status.state = RAYNEO_BLE_ADVERTISING;
    advertise_again();
}

static void data(const uint8_t *p, size_t size)
{
    if (size < 4 || !status.connected) return;
    unsigned handle = le16(p) & 0xfff;
    unsigned boundary = p[1] >> 4 & 3;
    size_t length = le16(p + 2);
#ifdef __NuttX__
    if (!ble.acl_seen)
    {
        static const char hex[] = "0123456789abcdef";
        char prefix[17] = {0};
        for (size_t i = 0; i < 8 && i < length && i < size - 4; i++)
        {
            prefix[2 * i] = hex[p[4 + i] >> 4];
            prefix[2 * i + 1] = hex[p[4 + i] & 15];
        }
        bt_log("ACL first h=%04x pb=%u len=%u data=%s", handle, boundary, (unsigned)length, prefix);
        ble.acl_seen = true;
    }
#endif
    if (handle != ble.handle) return;
    ble.unreturned++;
    if (length > size - 4) length = size - 4;
    p += 4;
    if (boundary != 1)                  /* a new packet; what was not finished is lost */
    {
        status.dropped += ble.rx_need != 0;
        if (length < 4) { ble.rx_need = 0; status.dropped++; return; }
        ble.rx_need = le16(p) + 4u > PDU_MAX ? 0 : (uint16_t)(le16(p) + 4);
        ble.rx_have = 0;
        if (!ble.rx_need) { status.dropped++; return; }
    }
    else if (!ble.rx_need) return;
    if (ble.rx_have + length > ble.rx_need) { ble.rx_need = 0; status.dropped++; return; }
    memcpy(ble.rx.data + ble.rx_have, p, length);
    ble.rx_have += (uint16_t)length;
    if (ble.rx_have < ble.rx_need) return;
    ble.rx_need = 0;
    const uint8_t *body = ble.rx.data + 4;
    size = ble.rx_have - 4u;
    switch (le16(ble.rx.data + 2))
    {
    case CHANNEL_ATT: att(body, size); break;
    case CHANNEL_SIGNALLING: signalling(body, size); break;
    case CHANNEL_SECURITY: security(body, size); break;
    }
}

#ifdef __NuttX__
static bool hci_log_room(void)
{
    if (ble.hci_logged < 40)
    {
        ble.hci_logged++;
        return true;
    }
    ble.hci_suppressed++;
    return false;
}

#define hci_log(...) do { if (hci_log_room()) bt_log(__VA_ARGS__); } while (0)

static void log_le_event(const uint8_t *p, size_t size)
{
    char hci_status[3] = "--", handle[5] = "----";
    size_t handle_at = 0;
    switch (p[0])
    {
    case 0x01: case 0x03: case 0x04: case 0x0a: case 0x0c: case 0x29:
        if (size >= 2) snprintf(hci_status, sizeof hci_status, "%02x", p[1]);
        handle_at = 2;
        break;
    case 0x05: case 0x06: case 0x07: case 0x14:
        handle_at = 1;                 /* these events have a handle and no status byte */
        break;
    case 0x12:
        if (size >= 6)
        {
            hci_log("LE 12 st %02x h %04x adv %02x n %u", p[1], le16(p + 3), p[2], p[5]);
            return;
        }
        break;
    }
    if (handle_at && size >= handle_at + 2) snprintf(handle, sizeof handle, "%04x", le16(p + handle_at));
    hci_log("LE %02x st %s h %s", p[0], hci_status, handle);
}
#endif

static void le_event(const uint8_t *p, size_t size)
{
#ifdef __NuttX__
    log_le_event(p, size);
#endif
    switch (p[0])
    {
    case 0x01: if (size >= 19) connected(p[1], p + 2, p + 12); break;
    case 0x0a: if (size >= 31) connected(p[1], p + 2, p + 24); break;           /* enhanced: two more addresses */
    case 0x29: if (size >= 34) connected(p[1], p + 2, p + 24); break;           /* v2: adds Advertising_Handle, Sync_Handle */
    case 0x12:                          /* Advertising Set Terminated */
        if (size >= 6 && p[2] == ADVERTISING_SET) advertise_again();
        break;
    case 0x03:                          /* Connection Update Complete */
        if (size < 10) break;
        ble.update_running = false;
        if (!p[1]) { status.interval = le16(p + 4); status.latency = le16(p + 6); status.timeout = le16(p + 8); }
        break;
    case 0x05: if (size >= 13) key_request(p + 1); break;
    case 0x06:                          /* the phone asks for other timing: it is the master, agree */
        if (size >= 11)
        {
            uint8_t reply[14] = {0};
            memcpy(reply, p + 1, 10);
            command(0x2020, reply, sizeof reply);
        }
        break;
    case 0x07: if (size >= 11) { status.data_tx = le16(p + 3); status.data_rx = le16(p + 7); } break;
    case 0x0c: if (size >= 6 && !p[1]) { status.phy_tx = p[4]; status.phy_rx = p[5]; } break;
    }
}

static void event(const uint8_t *p, size_t size)
{
    if (size < 2 || p[1] > size - 2) return;
    uint8_t code = p[0];
    size = p[1];
    p += 2;
    switch (code)
    {
    case 0x05:                          /* Disconnection Complete */
        if (size < 4) break;
#ifdef __NuttX__
        hci_log("disc h %04x reason %02x st %02x", le16(p + 1), p[3], p[0]);
#endif
        if (!status.connected) advertise_again();
        else if (!p[0] && (le16(p + 1) & 0xfff) == ble.handle) disconnected(p[3]);
        break;
    case 0x08: case 0x59:               /* Encryption Change */
        if (size >= 4 && (le16(p + 1) & 0xfff) == ble.handle) status.encrypted = !p[0] && p[3];
        break;
    case 0x0e: case 0x0f:               /* Command Complete, Command Status */
    {
        size_t at = code == 0x0e ? 1 : 2;
        if (size < at + 2) break;
        unsigned opcode = le16(p + at);
        uint8_t error = code == 0x0f ? p[0] : size > 3 ? p[3] : 0;
#ifdef __NuttX__
        if (error && (opcode == 0x0c31 || opcode == 0x0c33 ||
                      (opcode != 0xfc77 && opcode != 0xfc8f && status.state >= RAYNEO_BLE_ADVERTISING)))
            hci_log("HCI %02x op %04x st %02x", code, opcode, error);
#endif
        if (!ble.command_sent || opcode != le16(ble.command[ble.command_out].data + 1)) break;
        answered(opcode, error, p + 4, code == 0x0e && size > 4 ? size - 4 : 0);
        break;
    }
    case 0x10:                          /* Hardware Error: the radio core's program gave up */
#ifdef __NuttX__
        hci_log("hardware error %02x", size ? p[0] : 0xff);
#endif
        give_up(size ? p[0] : 0xff, 0);
        break;
    case 0x13:                          /* Number Of Completed Packets */
        status.completions++;
        for (size_t i = 0; i < (size ? p[0] : 0u) && 1 + 4 * i + 4 <= size; i++)
            if (status.connected && (le16(p + 1 + 4 * i) & 0xfff) == ble.handle)
            {
                unsigned done = le16(p + 3 + 4 * i), total = ble.credits + done;
                ble.credits = (uint16_t)(total > status.acl_count ? status.acl_count : total);
                status.in_flight = status.acl_count - ble.credits;
                status.completed += done;
#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
                /* 216: the peer's link layer took our notifications. An app that only listens writes nothing for minutes, and the
                   watch ended that trial at 90 s although the link was up (RX counts kept rising). A gone phone completes nothing. */
                if (done) trial_link_received();
#endif
            }
        break;
    case 0x3e: if (size) le_event(p, size); break;
    }
}

void rayneo_ble_packet(const uint8_t *h4, size_t length)
{
    if (length < 2 || status.state == RAYNEO_BLE_OFF) return;
    if (h4[0] == 4) event(h4 + 1, length - 1);
    else if (h4[0] == 2) data(h4 + 1, length - 1);
}

void rayneo_ble_open(void)
{
    subscribed(0);
    memset(&ble, 0, sizeof ble);
    memset(&status, 0, sizeof status);
    status.rssi = RSSI_UNKNOWN;
    bt_identity(&ble.me);
    ble.bond_count = bt_bonds(ble.bonds);
    if (ble.bond_count < 0) ble.bond_count = 0;
    status.state = RAYNEO_BLE_STARTING;
    next_step();
}

uint32_t rayneo_ble_run(uint32_t now_ms)
{
#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
    trial_link_watch();                /* checked even when the controller has failed or has nothing to deliver */
#endif
    ble.now = now_ms;
    if (ble.command_sent && now_ms - ble.command_at > COMMAND_MS && status.state != RAYNEO_BLE_FAILED)
    {
        unsigned opcode = le16(ble.command[ble.command_out].data + 1);
        ble.no_rssi = opcode == 0x1405;
        if (ble.no_rssi) answered(opcode, 0xff, NULL, 0);               /* the stock never sends it itself: no reason to lose the link */
        else give_up(0xff, opcode);
    }
    if (status.state == RAYNEO_BLE_OFF || status.state == RAYNEO_BLE_FAILED) return 500;
    if (!status.connected && status.state == RAYNEO_BLE_ADVERTISING && ble.step == ADVERTISING_ON &&
        !ble.command_sent && ble.command_in == ble.command_out && (int32_t)(now_ms - ble.advertising_at) >= 0)
    {
        ble.advertising_at = now_ms + ADVERTISING_REFRESH_MS;
        if (ble.rebuild_advertising)
        {
            ble.rebuild_advertising = false;
            ble.step = DISABLE_ADVERTISING;
            next_step();
        }
        else advertising_enable(true);  /* Core 5.4, Vol 4, Part E, 7.8.56: may enable an already enabled set */
    }
    if (!ble.command_sent && ble.command_in == ble.command_out && now_ms - ble.command_at > ALIVE_MS) command(0x2002, NULL, 0);
    if (status.connected)
    {
        pthread_mutex_lock(&lock);
        bool fast = shared.fast, measure = shared.measure;
        shared.measure = false;
        pthread_mutex_unlock(&lock);
        if (measure && !ble.no_rssi) ask_rssi();
        /* 15 ms only as the lower end: an iPhone refused it alone (measured 2026-12-08), and then keeps what it has. */
        uint16_t wanted = now_ms - ble.last_data >= IDLE_MS ? INTERVAL_IDLE : INTERVAL_DATA;
        if (fast) ask_interval(INTERVAL_FAST, INTERVAL_DATA);
        else if (ble.talked) ask_interval(wanted, wanted);
        if (!(ble.asked & 1) && now_ms - ble.connected_at >= LONGER_PACKETS_MS) ask_packets();
        if (!(ble.asked & 2) && now_ms - ble.connected_at >= ASK_PHY_MS) ask_phy();
    }
    return_packets();
    send_commands();
    send_data();
    return 500;                         /* the watchdog wants to hear from this thread once a second */
}

/* ---- from other threads ------------------------------------------------------------------------------ */

static size_t total_size(const struct rayneo_ble_part *parts, size_t count)
{
    size_t size = 0;
    while (count--) size += parts++->size;
    return size;
}

int rayneo_ble_send(const struct rayneo_ble_part *parts, size_t count)
{
    uint32_t size = (uint32_t)total_size(parts, count);
    size_t done = 0, part = 0;
    bool begun = false;
    int result = 0;
    if (!size) return 0;
    pthread_mutex_lock(&writer);        /* one frame after the other */
    pthread_mutex_lock(&lock);
    uint32_t session = shared.session;
    while (part < count)
    {
        size_t free_bytes = queue_room(&shared.replies);
        if (!shared.open || shared.session != session) { result = -ENOTCONN; break; }
        if (free_bytes < (begun ? 1 : sizeof size + 1))
        {
            rayneo_ble_wake();
            pthread_cond_wait(&room, &lock);
            continue;
        }
        if (!begun) { queue_put(&shared.replies, &size, sizeof size); begun = true; continue; }
        size_t take = parts[part].size - done;
        if (take > free_bytes) take = free_bytes;
        queue_put(&shared.replies, (const uint8_t *)parts[part].data + done, take);
        done += take;
        if (done == parts[part].size) { part++; done = 0; }
    }
    status.reply_bytes = shared.replies.in - shared.replies.out;
    if (status.reply_bytes > status.reply_bytes_max) status.reply_bytes_max = status.reply_bytes;
    pthread_mutex_unlock(&lock);
    pthread_mutex_unlock(&writer);
    rayneo_ble_wake();
    return result;
}

int rayneo_ble_send_sound(const struct rayneo_ble_part *parts, size_t count, unsigned bound)
{
    uint32_t size = (uint32_t)total_size(parts, count);
    int dropped = 0;
    if (!size || size > SOUND_FRAME || !bound) return -EMSGSIZE;
    pthread_mutex_lock(&lock);
    if (!shared.open) dropped = -ENOTCONN;
    else
    {
        while (shared.sound_frames && (shared.sound_frames >= bound || queue_room(&shared.sound) < sizeof size + size))
        {
            uint32_t oldest;
            queue_get(&shared.sound, &oldest, sizeof oldest);
            shared.sound.out += oldest;
            shared.sound_frames--;
            dropped++;
        }
        queue_put(&shared.sound, &size, sizeof size);
        while (count--) { queue_put(&shared.sound, parts->data, parts->size); parts++; }
        shared.sound_frames++;
        status.sound_dropped += (uint32_t)dropped;
        status.sound_frames = (uint16_t)shared.sound_frames;
        if (status.sound_frames > status.sound_frames_max) status.sound_frames_max = status.sound_frames;
    }
    pthread_mutex_unlock(&lock);
    if (dropped >= 0) rayneo_ble_wake();
    return dropped;
}

void rayneo_ble_drop_sound(void)
{
    pthread_mutex_lock(&lock);
    shared.sound.in = shared.sound.out = 0;
    shared.sound_frames = 0;
    status.sound_frames = 0;
    pthread_mutex_unlock(&lock);
}

size_t rayneo_ble_backlog(void)
{
    pthread_mutex_lock(&lock);
    size_t count = shared.replies.in - shared.replies.out;
    pthread_mutex_unlock(&lock);
    return count;
}

void rayneo_ble_fast(bool on)
{
    pthread_mutex_lock(&lock);
    shared.fast = on;
    pthread_mutex_unlock(&lock);
    rayneo_ble_wake();
}

void rayneo_ble_measure(void)
{
    pthread_mutex_lock(&lock);
    shared.measure = true;
    pthread_mutex_unlock(&lock);
    rayneo_ble_wake();
}

void rayneo_ble_room(void) { rayneo_ble_wake(); }

/* ---- NuttX side -------------------------------------------------------------------------------------- */

#ifdef __NuttX__
#include <semaphore.h>
#include <time.h>

#include "rayneo_release.h"
#if BSP_POWER
#include "power.h"
#endif

static sem_t work = SEM_INITIALIZER(0);

void rayneo_ble_wake(void)              /* also from interrupts */
{
    int waiting;
    if (!sem_getvalue(&work, &waiting) && waiting < 1) sem_post(&work);
}

static void radio_event(void *context, unsigned events)
{
    (void)context;
    (void)events;
    rayneo_ble_wake();
}

static void radio_packet(void *context, const uint8_t *h4, size_t length)
{
    (void)context;
    rayneo_ble_packet(h4, length);
}

static uint32_t clock_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)now.tv_sec * 1000u + (uint32_t)(now.tv_nsec / 1000000);
}

void *rayneo_ble_start(void *arg)
{
    static const struct bt_client client = {.packet = radio_packet, .event = radio_event};
    struct rayneo_link_identity identity = {0};
    uint8_t shown = RAYNEO_BLE_OFF;
    uint32_t shown_connections = 0, shown_disconnections = 0, hci_summary_at = 0;
    unsigned shown_suppressed = 0;
    uint32_t up_since = 0, warmth_at = 0, rx_summary_at = 0;
    (void)arg;
    (void)warmth_at;

    int result = bt_start(&client);
    bt_log("radio core %d, step %u, program %06lx, pmu %08lx, fuse %04x, HCI refused=%u timeout=%u",
           result, bt_status.stage, (unsigned long)bt_status.program_date, (unsigned long)bt_status.pmu, bt_status.fuse,
           bt_status.refused, bt_status.unanswered);
    bt_log("VUSB was %03x, is %03x: %s; fuse word 19 %04x %s", bt_status.vusb[0], bt_status.vusb[1],
           bt_status.vusb_stock ? "as the stock" : "NOT THE STOCK'S, BOOT2 left a level outside both ranges", bt_status.vusb_fuse,
           bt_status.vusb_agrees == 1 ? "agrees" : bt_status.vusb_agrees == 2 ? "DISAGREES" : "not read");
    for (int i = 0; i < BT_TRIMS; i++)                  /* only looked at, docs/hw/bt.md section 2 */
    {
        const struct bt_trim *t = &bt_trims[i];
        if (!bt_status.pmu || !((bt_status.trims[i] ^ t->stock) & t->mask)) continue;
        bt_log("analog %04x is %04x, the stock has %04x in bits %04x", t->address, bt_status.trims[i], t->stock, t->mask);
    }
    if (result == BT_OK)
    {
        rayneo_ble_open();
        _Static_assert(sizeof status.trims == sizeof bt_status.trims, "trims");
        for (int i = 0; i < BT_TRIMS; i++) status.trims[i] = bt_status.trims[i];
        status.vusb[0] = bt_status.vusb[0];
        status.vusb[1] = bt_status.vusb[1];
        status.vusb_stock = bt_status.vusb_stock;
        status.vusb_agrees = bt_status.vusb_agrees;
        status.vusb_fuse = bt_status.vusb_fuse;
        bt_log("%s, %s, %d paired phones", ble.me.name, ble.me.factory ? "factory record" : "NO RECORD", ble.bond_count);
        reversed(identity.glasses, ble.me.classic);
        identity.bound = ble.me.bound;
        memcpy(identity.phone, ble.me.phone, sizeof identity.phone);
        memcpy(identity.name, ble.me.name, sizeof identity.name);
        memcpy(identity.serial, ble.me.serial, sizeof identity.serial);
        rayneo_link_start(&identity);
    }
    else
    {
        status.state = RAYNEO_BLE_FAILED;
        status.error = 0xff;
    }
    boot_stage(BOOT_STAGE_LINK);
    for (;;)
    {
        struct timespec until;
        boot_alive(BOOT_PART_LINK);
        if (result == BT_OK) while (bt_poll()) {}
        uint32_t now = clock_ms(), wait = rayneo_ble_run(now);
#if BSP_POWER                           /* the stock asks the PMU's own sensor; the cells are 2 cm away from it */
        if (result == BT_OK && now - warmth_at >= 10000)
        {
            struct power_status power;
            power_status(&power);
            if (power.state != POWER_UNKNOWN) bt_temperature(power.celsius);
            warmth_at = now;
        }
#endif
        if (shown_connections != status.connections) rx_summary_at = now;
        if (status.connected && now - rx_summary_at >= 60000)
        {
            log_rx("");
            rx_summary_at = now;
        }
        if (shown != status.state || shown_connections != status.connections || shown_disconnections != ble.disconnections)
        {
            shown = status.state;
            shown_connections = status.connections;
            shown_disconnections = ble.disconnections;
            bt_log("state %u, MTU %u, reason %02x, error %02x after %04x, conn %lu disc %lu",
                   shown, status.mtu, status.disconnect_reason, status.error, status.failed_command,
                   (unsigned long)shown_connections, (unsigned long)shown_disconnections);
        }
        if (shown_suppressed != ble.hci_suppressed && now - hci_summary_at >= 30000)
        {
            shown_suppressed = ble.hci_suppressed;
            hci_summary_at = now;
            bt_log("HCI suppressed %u", shown_suppressed);
        }
        if (status.state >= RAYNEO_BLE_ADVERTISING && status.state != RAYNEO_BLE_FAILED && !up_since) up_since = now | 1;
        /* The radio core gave up after it worked: start everything again, as the stock does (its assertion ends in a
           reset), but not more often than once a minute. If it never worked, a reset would not help. */
        if (status.state == RAYNEO_BLE_FAILED && up_since && now - up_since > 60000) {
#if defined(BSP_DSP) && BSP_DSP && BOOT_TRIAL
            pthread_mutex_lock(&lock);
            bool armed = trial_armed;
            pthread_mutex_unlock(&lock);
            if (!armed)               /* an armed trial ends with the notice and BOOT_TRIAL_OVER */
#endif
            {
#if BSP_BTH
                bth_end_trial();
#endif
                boot_reset(BOOT_RESTART);
            }
        }
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_nsec += (long)(wait % 1000) * 1000000;
        until.tv_sec += wait / 1000 + until.tv_nsec / 1000000000;
        until.tv_nsec %= 1000000000;
        sem_clockwait(&work, CLOCK_MONOTONIC, &until);
    }
}
#endif
