/* RNLink framing, guest registration and dispatch: see rayneo_link.h. What the app sends and expects is in
   lens-native/swift/GlassesKit (RNFrame, RNLinkSession). */
#include "rayneo_link.h"

#include "rayneo_ble.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <crypto/sha2.h>

enum
{
    REGISTRATION = 0x10,
    HEADER = 4,                         /* magic, length */
    BODY_MIN = 4,                       /* sequence, flags, business */
    WIRE_MAX = HEADER + 65535 + 2,
    QUIET_MS = 300,                     /* an unfinished frame: is there a whole one further on? */
    STALL_MS = 5000,                    /* a frame without a new byte for so long is not a frame */
    STRIKES = 16                        /* bad frames in a row: give up on what is buffered */
};

enum { PHONE_HELLO = 17, PHONE_PROOF = 24, GLASSES_PROOF = 25 };        /* registration commands */

static const uint8_t guest_salt[16] = {
    0x07, 0x12, 0xc8, 0xad, 0x27, 0x74, 0x41, 0x95, 0xde, 0x5f, 0xa1, 0xea, 0x6d, 0x02, 0x5f, 0xb8,
};

struct rayneo_link_stats rayneo_link_stats;
static atomic_uint sent_frames;         /* the others are only counted by the link thread */

static struct rayneo_link_identity self;

static pthread_mutex_t module_lock = PTHREAD_MUTEX_INITIALIZER;
static struct module
{
    uint8_t business;
    uint32_t kind;
    rayneo_link_receive_fn *receive;
    rayneo_link_reset_fn *reset;
} modules[RAYNEO_LINK_MODULES];         /* receive == NULL: free */

/* Between the host thread and the link thread. */
static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static struct
{
    uint8_t data[RAYNEO_LINK_RING];
    uint32_t in, out;                   /* free running */
    atomic_uint session;                /* counts openings and closings; also read without the lock */
} ring;
static atomic_bool registered;          /* cleared by the host thread at once, set by the link thread */

static atomic_uint sequence;

/* The link thread's own. */
static struct
{
    uint32_t session;
    uint32_t last_byte_ms;
    size_t used;
    unsigned strikes;
    bool greeted;
    bool active;                        /* modules have been in use: they must be told when it ends */
    uint8_t phone[6];
    uint8_t wire[WIRE_MAX];
} session;

static unsigned be16(const uint8_t *data) { return (unsigned)data[0] << 8 | data[1]; }

uint16_t rayneo_link_crc(uint16_t crc, const uint8_t *data, size_t size)
{
    static const uint16_t table[16] = {
        0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50a5, 0x60c6, 0x70e7,
        0x8108, 0x9129, 0xa14a, 0xb16b, 0xc18c, 0xd1ad, 0xe1ce, 0xf1ef,
    };
    while (size--)
    {
        crc = (uint16_t)(crc << 4 ^ table[(crc >> 12 ^ *data >> 4) & 15]);
        crc = (uint16_t)(crc << 4 ^ table[(crc >> 12 ^ *data++) & 15]);
    }
    return crc;
}

/* ---- sending ----------------------------------------------------------------------------------------- */

struct piece { const void *data; size_t size; };

static int send_frame(bool receipt, uint16_t number, uint8_t business, const struct piece *pieces, size_t count, unsigned bound)
{
    uint8_t start[HEADER + BODY_MIN], end[2];
    struct rayneo_ble_part parts[8] = {{start, sizeof start}};
    size_t length = BODY_MIN, used = 1;
    if (!receipt) number = (uint16_t)(atomic_fetch_add(&sequence, 1) + 1);
    for (size_t i = 0; i < count; i++) length += pieces[i].size;
    if (length - BODY_MIN > RAYNEO_LINK_PAYLOAD_MAX) return -EMSGSIZE;
    start[0] = receipt ? 0x55 : 0xaa;
    start[1] = receipt ? 0xaa : 0x55;
    start[2] = (uint8_t)(length >> 8);
    start[3] = (uint8_t)length;
    start[4] = (uint8_t)(number >> 8);
    start[5] = (uint8_t)number;
    start[6] = 0;
    start[7] = business;
    uint16_t crc = rayneo_link_crc(0, start + HEADER, BODY_MIN);
    for (size_t i = 0; i < count; i++)
    {
        if (!pieces[i].size) continue;
        crc = rayneo_link_crc(crc, pieces[i].data, pieces[i].size);
        parts[used++] = (struct rayneo_ble_part){pieces[i].data, pieces[i].size};
    }
    end[0] = (uint8_t)(crc >> 8);
    end[1] = (uint8_t)crc;
    parts[used++] = (struct rayneo_ble_part){end, 2};
    int result = bound ? rayneo_ble_send_sound(parts, used, bound) : rayneo_ble_send(parts, used);
    if (result >= 0) atomic_fetch_add(&sent_frames, 1);
    return result;
}

int rayneo_link_send(uint8_t business, const void *payload, size_t size)
{
    return send_frame(false, 0, business, &(struct piece){payload, size}, 1, 0);
}

int rayneo_link_send_sound(uint8_t business, const void *payload, size_t size, unsigned bound)
{
    return send_frame(false, 0, business, &(struct piece){payload, size}, 1, bound ? bound : 1);
}

static size_t put_varint(uint8_t *out, uint32_t value)
{
    size_t n = 0;
    do out[n++] = (uint8_t)((value & 127) | (value > 127 ? 128 : 0)); while (value >>= 7);
    return n;
}

static size_t put_tagged(uint8_t *out, uint8_t tag, size_t value)
{
    out[0] = tag;
    return 1 + put_varint(out + 1, (uint32_t)value);
}

int rayneo_link_send_message(uint8_t business, uint32_t kind, const char *json, const void *data, size_t size)
{
    uint8_t head[16] = {8, 1}, middle[8];
    size_t text = strlen(json), at = 2;
    at += put_tagged(head + at, 0x10, kind);
    at += put_tagged(head + at, 0x1a, text);
    struct piece pieces[4] = {{head, at}, {json, text}, {middle, put_tagged(middle, 0x22, size)}, {data, size}};
    return send_frame(false, 0, business, pieces, 4, 0);
}

int rayneo_link_send_sound_message(uint8_t business, uint32_t kind, const void *data, size_t size, uint32_t number,
                                   uint32_t mode, unsigned bound)
{
    uint8_t head[16] = {8, 1}, tail[16];
    size_t at = 2, end = 0;
    at += put_tagged(head + at, 0x10, kind);
    at += put_tagged(head + at, 0x22, size);
    if (number) end += put_tagged(tail + end, 0x28, number);    /* proto3: a zero is left out */
    if (mode) end += put_tagged(tail + end, 0x30, mode);
    struct piece pieces[3] = {{head, at}, {data, size}, {tail, end}};
    return send_frame(false, 0, business, pieces, 3, bound ? bound : 1);
}

/* ---- registration ------------------------------------------------------------------------------------ */

static const uint8_t *field(const uint8_t *data, size_t size, uint8_t tag, size_t need)
{
    const uint8_t *found = NULL;        /* the last one wins, as in the app */
    while (size)
    {
        if (size < 3) return NULL;
        size_t length = be16(data + 1);
        if (length > size - 3) return NULL;
        if (*data == tag) found = length == need ? data + 3 : NULL;
        data += 3 + length;
        size -= 3 + length;
    }
    return found;
}

static void guest_proof(const uint8_t nonce[4], uint8_t out[32])
{
    SHA2_CTX hash;
    sha256init(&hash);
    sha256update(&hash, nonce, 4);
    sha256update(&hash, session.phone, sizeof session.phone);
    sha256update(&hash, self.glasses, sizeof self.glasses);
    sha256update(&hash, guest_salt, sizeof guest_salt);
    sha256final(out, &hash);
}

static void forget_registration(void)
{
    bool was = session.active;
    registered = false;
    session.active = false;
    session.greeted = false;
    if (!was) return;
    rayneo_link_reset_fn *resets[RAYNEO_LINK_MODULES];
    size_t count = 0;
    pthread_mutex_lock(&module_lock);
    for (size_t i = 0; i < RAYNEO_LINK_MODULES; i++)
    {
        size_t known = 0;
        if (!modules[i].receive || !modules[i].reset) continue;
        while (known < count && resets[known] != modules[i].reset) known++;
        if (known == count) resets[count++] = modules[i].reset;
    }
    pthread_mutex_unlock(&module_lock);
    for (size_t i = 0; i < count; i++) resets[i]();     /* outside the lock: they may attach or send */
}

static size_t put_field(uint8_t *out, uint8_t tag, const void *value, size_t size)
{
    out[0] = tag;
    out[1] = (uint8_t)(size >> 8);
    out[2] = (uint8_t)size;
    memcpy(out + 3, value, size);
    return 3 + size;
}

static void greet(void)                 /* the stock's fields: park_dev_info_exchange_msg 0x10761524 */
{
    uint8_t answer[96];
    size_t at = 3;
    at += put_field(answer + at, 16, "\2", 1);  /* protocol version */
    at += put_field(answer + at, 17, self.glasses, 6);
    at += put_field(answer + at, 18, self.name, strnlen(self.name, 32));
    at += put_field(answer + at, 19, "\5", 1);  /* device type */
    at += put_field(answer + at, 20, self.serial, 15);
    at += put_field(answer + at, 21, "\5", 1);
    answer[0] = PHONE_HELLO;
    answer[1] = (uint8_t)((at - 3) >> 8);
    answer[2] = (uint8_t)(at - 3);
    rayneo_link_send(REGISTRATION, answer, at);
}

static void registration(const uint8_t *data, size_t size)
{
    if (size < 3 || be16(data + 1) != size - 3) return;
    uint8_t command = *data;
    data += 3;
    size -= 3;
    if (command == PHONE_HELLO)
    {
        const uint8_t *phone = field(data, size, 17, 6);
        if (!phone) return;
        forget_registration();
        if (self.bound && memcmp(phone, self.phone, 6)) return;         /* "already bonded, but not peer dev" */
        memcpy(session.phone, phone, 6);
        session.greeted = true;
        greet();
    }
    else if (command == PHONE_PROOF && session.greeted)
    {
        const uint8_t *nonce = field(data, size, 16, 4), *proof = field(data, size, 17, 32);
        uint8_t expected[32], difference = 0;
        if (!nonce || !proof) return;
        guest_proof(nonce, expected);
        for (size_t i = 0; i < sizeof expected; i++) difference |= proof[i] ^ expected[i];
        if (difference) return;
        uint8_t reply[45] = {GLASSES_PROOF, 0, 42, 16, 0, 4, 0, 0, 0, 0, 17, 0, 32};
        rayneo_ble_random(reply + 6, 4);
        guest_proof(reply + 6, reply + 13);
        session.active = true;
        registered = true;              /* before the answer: the phone may send at once */
        if (rayneo_link_send(REGISTRATION, reply, sizeof reply)) forget_registration();
    }
}

/* ---- who gets what ----------------------------------------------------------------------------------- */

int rayneo_link_attach(uint8_t business, uint32_t kind, rayneo_link_receive_fn *receive, rayneo_link_reset_fn *reset)
{
    struct module *place = NULL;
    pthread_mutex_lock(&module_lock);
    for (size_t i = 0; i < RAYNEO_LINK_MODULES; i++)
    {
        struct module *m = &modules[i];
        if (m->receive && m->business == business && m->kind == kind) { place = m; break; }
        if (!m->receive && !place) place = m;
    }
    if (place) *place = (struct module){business, kind, receive, reset};
    pthread_mutex_unlock(&module_lock);
    return place || !receive ? 0 : -ENOSPC;
}

static rayneo_link_receive_fn *module_for(uint8_t business, uint32_t kind)
{
    rayneo_link_receive_fn *rest = NULL, *exact = NULL;
    pthread_mutex_lock(&module_lock);
    for (size_t i = 0; i < RAYNEO_LINK_MODULES; i++)
    {
        if (!modules[i].receive || modules[i].business != business) continue;
        if (modules[i].kind == RAYNEO_LINK_REST) rest = modules[i].receive;
        else if (modules[i].kind == kind) exact = modules[i].receive;
    }
    pthread_mutex_unlock(&module_lock);
    return exact ? exact : rest;
}

static bool has_envelope(uint8_t business)
{
    return business == RAYNEO_LINK_UPDATE || (business >= 0x0d && business <= 0x0f) || business == 0x15 ||
           business == RAYNEO_LINK_REPORT;
}

static bool varint(const uint8_t **p, const uint8_t *end, uint64_t *value)
{
    *value = 0;
    for (unsigned shift = 0; *p < end && shift < 64; shift += 7)
    {
        uint8_t byte = *(*p)++;
        *value |= (uint64_t)(byte & 127) << shift;
        if (!(byte & 128)) return true;
    }
    return false;
}

static bool open_envelope(struct rayneo_link_message *m)
{
    const uint8_t *p = m->payload, *end = p + m->payload_size;
    bool found = false;
    uint64_t tag, value;
    while (p < end)
    {
        if (!varint(&p, end, &tag)) return false;
        switch (tag & 7)
        {
        case 0:
            if (!varint(&p, end, &value)) return false;
            if (tag >> 3 == 2)
            {
                if (value >= RAYNEO_LINK_REST) return false;
                m->kind = (uint32_t)value;
                found = true;
            }
            break;
        case 2:
            if (!varint(&p, end, &value) || value > (uint64_t)(end - p)) return false;
            if (tag >> 3 == 3) { m->text = (const char *)p; m->text_size = (size_t)value; }
            if (tag >> 3 == 4) { m->data = p; m->data_size = (size_t)value; }
            p += value;
            break;
        case 1: if (end - p < 8) return false; p += 8; break;
        case 5: if (end - p < 4) return false; p += 4; break;
        default: return false;
        }
    }
    return found;
}

static const char *behind_key(const struct rayneo_link_message *m, const char *key)
{
    size_t size = strlen(key);
    for (size_t i = 0; i + size + 3 < m->text_size; i++)        /* "key": and at least one character */
        if (m->text[i] == '"' && !memcmp(m->text + i + 1, key, size) && m->text[i + 1 + size] == '"' && m->text[i + 2 + size] == ':')
            return m->text + i + 3 + size;
    return NULL;
}

bool rayneo_link_number(const struct rayneo_link_message *m, const char *key, int64_t *value)
{
    const char *p = behind_key(m, key), *end = m->text + m->text_size;
    bool minus = p && *p == '-', any = false;
    int64_t number = 0;
    if (!p) return false;
    for (p += minus; p < end && *p >= '0' && *p <= '9'; p++)
    {
        if (number > INT64_MAX / 10 - 1) return false;
        number = number * 10 + (*p - '0');
        any = true;
    }
    if (!any || p == end || (*p != ',' && *p != '}' && *p != ']')) return false;
    *value = minus ? -number : number;
    return true;
}

bool rayneo_link_string(const struct rayneo_link_message *m, const char *key, char *out, size_t size)
{
    const char *p = behind_key(m, key), *end = m->text + m->text_size;
    size_t n = 0;
    if (!p || *p++ != '"') return false;
    for (; p < end && *p != '"'; p++)
    {
        if (n + 2 >= size) return false;
        if (*p == '\\' && p + 1 < end) out[n++] = *p++;
        out[n++] = *p;
    }
    if (p == end || n >= size) return false;
    out[n] = 0;
    return true;
}

bool rayneo_link_inner(const char *text, const char *key, int64_t *value)
{
    const char *p = text;
    const size_t size = strlen(key);
    bool minus, any = false;
    int64_t number = 0;
    while ((p = strstr(p, key)) && (p - text < 2 || memcmp(p - 2, "\\\"", 2) || memcmp(p + size, "\\\":", 3))) p++;
    if (!p) return false;
    p += size + 3;
    p += strspn(p, " ");
    if (!strncmp(p, "\\\"", 2)) p += 2;
    minus = *p == '-';
    for (p += minus; *p >= '0' && *p <= '9'; p++)
    {
        if (number > 99999999999) return false;
        number = number * 10 + (*p - '0');
        any = true;
    }
    if (!any || (*p != '\\' && *p != ',' && *p != '}')) return false;
    *value = minus ? -number : number;
    return true;
}

static atomic_int zone;
int rayneo_link_zone(void) { return zone; }

bool rayneo_link_time(const struct rayneo_link_message *m, int64_t *utc, int *east)
{
    char text[160];
    int64_t seconds, offset;
    if (!rayneo_link_string(m, "cmd", text, sizeof text) || strcmp(text, "sync_time")) return false;
    if (!rayneo_link_string(m, "data", text, sizeof text)) return false;
    if (!rayneo_link_inner(text, "utc", &seconds) || !rayneo_link_inner(text, "offset", &offset)) return false;
    if (seconds < 1704067200 || seconds >= 4102444800 || offset < -50400 || offset > 50400) return false;  /* 2024 to 2099 */
    *utc = seconds;
    *east = (int)offset;
    zone = *east;
    return true;
}

size_t rayneo_link_report(char *out, size_t size)       /* reads the host thread's counters without a lock: each is right, not their sum */
{
    const struct rayneo_ble_status *b = &rayneo_ble_status;
    const struct rayneo_link_stats *l = &rayneo_link_stats;
    int n = snprintf(out, size, "{\"interval\":%u,\"asked\":%u,\"latency\":%u,\"timeout\":%u,\"mtu\":%u,\"phyTx\":%u,\"phyRx\":%u,"
                     "\"dataTx\":%u,\"dataRx\":%u,\"aclSize\":%u,\"aclCount\":%u,\"inFlight\":%u,\"inFlightMax\":%u,"
                     "\"radioFull\":%" PRIu32 ",\"completions\":%" PRIu32 ",\"completed\":%" PRIu32 ",\"notifications\":%" PRIu32 ","
                     "\"bytesOut\":%" PRIu32 ",\"bytesIn\":%" PRIu32 ",\"replyBytes\":%" PRIu32 ",\"replyBytesMax\":%" PRIu32 ","
                     "\"soundFrames\":%u,\"soundFramesMax\":%u,\"soundDropped\":%" PRIu32 ",",
                     b->interval, b->interval_asked, b->latency, b->timeout, b->mtu, b->phy_tx, b->phy_rx, b->data_tx, b->data_rx,
                     b->acl_size, b->acl_count, b->in_flight, b->in_flight_max, b->radio_full, b->completions, b->completed,
                     b->notifications, b->bytes_out, b->bytes_in, b->reply_bytes, b->reply_bytes_max, b->sound_frames,
                     b->sound_frames_max, b->sound_dropped);
    if (n > 0 && (size_t)n < size)
        n += snprintf(out + n, size - (size_t)n, "\"rssi\":%d,\"connections\":%" PRIu32 ",\"lastReason\":%u,\"encrypted\":%u,\"keysMissing\":%" PRIu32 ","
                      "\"attDropped\":%" PRIu32 ",\"frames\":%" PRIu32 ",\"sent\":%u,\"skipped\":%" PRIu32 ",\"bad\":%" PRIu32 ","
                      "\"overrun\":%" PRIu32 ",\"unregistered\":%" PRIu32 ",\"unknown\":%" PRIu32 ",\"malformed\":%" PRIu32 ","
                      "\"late\":%" PRIu32 ",\"trims\":\"%04x %04x %04x %04x %04x %04x %04x %04x\","
                      "\"vusb\":\"%03x %03x %s fuse %04x %s\"}",
                      b->rssi, b->connections, b->disconnect_reason, b->encrypted, b->keys_missing, b->dropped, l->frames,
                      atomic_load(&sent_frames), l->skipped, l->bad_frames, l->overrun, l->unregistered, l->unknown, l->malformed, l->late,
                      b->trims[0], b->trims[1], b->trims[2], b->trims[3], b->trims[4], b->trims[5], b->trims[6], b->trims[7],
                      b->vusb[0], b->vusb[1], b->vusb_stock ? "stock" : "other", b->vusb_fuse,
                      b->vusb_agrees == 1 ? "agrees" : b->vusb_agrees == 2 ? "disagrees" : "unread");
    return n > 0 && (size_t)n < size ? (size_t)n : 0;
}

/* Nobody is attached: say so where our app understands it, and stay silent where it does not ask for an answer. */
static void nobody(const struct rayneo_link_message *m)
{
    int64_t value;
    rayneo_link_stats.unknown++;
    if (m->business == RAYNEO_LINK_REPORT && m->kind == 1)
    {
        static char json[1152];
        if (rayneo_link_report(json, sizeof json)) rayneo_link_send_message(RAYNEO_LINK_REPORT, 1, json, NULL, 0);
        rayneo_ble_measure();           /* for the next question */
        rayneo_link_stats.unknown--;
    }
    else if (m->business == RAYNEO_LINK_LAUNCHER && m->kind == 20)      /* life log: "off" is true, "on" did not work */
    {
        bool on = rayneo_link_number(m, "value", &value) && value;
        rayneo_link_send_message(RAYNEO_LINK_LAUNCHER, 21,
                                 on ? "{\"cmd\":\"life_log_switch_result\",\"payload\":{\"value\":255,\"mode\":0,\"data\":\"\"}}"
                                    : "{\"cmd\":\"life_log_switch_result\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"\"}}", NULL, 0);
    }
    else if (m->business == 0x15 && m->kind == 20)                      /* the phone's own notifications: we do not read them */
        rayneo_link_send_message(0x15, 21, "{\"available\":false}", NULL, 0);
    else if (m->business == RAYNEO_LINK_ASSISTANT && m->kind == 58 && rayneo_link_number(m, "rc", &value) && value == 1 &&
             (behind_key(m, "rate") || behind_key(m, "lag") || behind_key(m, "fast")))
    {
        static const uint8_t refused[15] = {0xb3, 4, [11] = 6};         /* OPTIONS: refused, no stream */
        rayneo_link_send(RAYNEO_LINK_LENS, refused, sizeof refused);
    }
    else if (m->business == RAYNEO_LINK_LENS && m->kind == 0xa0 && m->data_size)
    {
        const uint8_t reply[4] = {0xa1, m->data[0], 1, 0};              /* TEST: bad request */
        rayneo_link_send(RAYNEO_LINK_LENS, reply, sizeof reply);
    }
    else if (m->business == RAYNEO_LINK_LENS && (m->kind == 2 || m->kind == 4))
        rayneo_link_send(RAYNEO_LINK_LENS, "\x13\0\1", 3);              /* PAGE: closed, busy */
    else if (m->business == RAYNEO_LINK_UPDATE && (m->kind == 3 || m->kind == 4 || m->kind == 11))
        rayneo_link_send_message(RAYNEO_LINK_UPDATE, m->kind, "{\"Result\":false}", NULL, 0);
}

/* ---- receiving --------------------------------------------------------------------------------------- */

static void dispatch(const uint8_t *body, size_t length, bool receipt)
{
    size_t options = (body[2] >> 1 & 1) + (body[2] >> 5);
    struct rayneo_link_message m = {.business = body[3 + options], .payload = body + 4 + options,
                                    .payload_size = length - 4 - options};
    if (receipt) return;                /* we never ask for one */
    if (body[2] & 1) send_frame(true, (uint16_t)be16(body), m.business, NULL, 0, 0);
    if (m.business == REGISTRATION) { registration(m.payload, m.payload_size); return; }
    if (!registered) { rayneo_link_stats.unregistered++; return; }
    m.data = m.payload;
    m.data_size = m.payload_size;
    if (has_envelope(m.business))
    {
        m.data = NULL;
        m.data_size = 0;
        if (!open_envelope(&m)) { rayneo_link_stats.malformed++; return; }
    }
    bool records = false;
    if (m.business == RAYNEO_LINK_LENS)
    {
        records = m.payload_size < 3 || m.payload[0] != 0x10;
        if (!records) { m.kind = m.payload[2]; m.data += 3; m.data_size -= 3; }
    }
    rayneo_link_receive_fn *receive = module_for(m.business, records ? RAYNEO_LINK_REST : m.kind);
    if (receive) receive(&m); else nobody(&m);
}

static void drop(size_t count)
{
    session.used -= count;
    memmove(session.wire, session.wire + count, session.used);
}

static void skip(size_t count)          /* to the next possible beginning after `count` bytes */
{
    const uint8_t *wire = session.wire;
    while (count < session.used && !(count + 1 < session.used ? (wire[count] == 0xaa && wire[count + 1] == 0x55) ||
                                                                (wire[count] == 0x55 && wire[count + 1] == 0xaa)
                                                              : wire[count] == 0xaa || wire[count] == 0x55)) count++;
    rayneo_link_stats.skipped += (uint32_t)count;
    drop(count);
}

/* Where a complete frame begins behind a beginning that waits for more bytes than will come; 0 if nowhere. */
static size_t whole_frame(void)
{
    const uint8_t *wire = session.wire;
    for (size_t at = 1; at + HEADER + BODY_MIN + 2 <= session.used; at++)
    {
        if (!((wire[at] == 0xaa && wire[at + 1] == 0x55) || (wire[at] == 0x55 && wire[at + 1] == 0xaa))) continue;
        size_t length = be16(wire + at + 2);
        if (length >= BODY_MIN && at + HEADER + length + 2 <= session.used &&
            rayneo_link_crc(0, wire + at + HEADER, length) == be16(wire + at + HEADER + length)) return at;
    }
    return 0;
}

/* Handles one frame of what is buffered. False: more bytes are needed. */
static bool take_frame(void)
{
    skip(0);
    if (session.used < HEADER) return false;
    size_t length = be16(session.wire + 2);
    const uint8_t *body = session.wire + HEADER;
    bool sane = length >= BODY_MIN &&
                (session.used < 7 || length >= BODY_MIN + (size_t)(body[2] >> 1 & 1) + (size_t)(body[2] >> 5));
    if (sane && session.used < HEADER + length + 2) return false;
    if (!sane || rayneo_link_crc(0, body, length) != be16(body + length))
    {
        rayneo_link_stats.bad_frames++;
        if (++session.strikes >= STRIKES)
        {
            rayneo_link_stats.skipped += (uint32_t)session.used;
            session.used = 0;
            session.strikes = 0;
        }
        else skip(1);
        return session.used > 0;
    }
    session.strikes = 0;
    rayneo_link_stats.frames++;
    dispatch(body, length, session.wire[0] == 0x55);
    drop(HEADER + length + 2);
    return true;
}

bool rayneo_link_step(uint32_t now_ms)
{
    pthread_mutex_lock(&ring_lock);
    bool changed = ring.session != session.session;
    if (changed) session.session = ring.session;
    uint32_t waiting = ring.in - ring.out;
    size_t count = changed ? 0 : waiting;
    if (count > sizeof session.wire - session.used) count = sizeof session.wire - session.used;
    for (size_t done = 0; done < count; )
    {
        size_t at = ring.out % RAYNEO_LINK_RING, part = RAYNEO_LINK_RING - at;
        if (part > count - done) part = count - done;
        memcpy(session.wire + session.used + done, ring.data + at, part);
        ring.out += (uint32_t)part;
        done += part;
    }
    pthread_mutex_unlock(&ring_lock);
    if (changed)
    {
        session.used = 0;
        session.strikes = 0;
        forget_registration();
        return true;
    }
    session.used += count;
    rayneo_link_stats.bytes += (uint32_t)count;
    if (count)
    {
        session.last_byte_ms = now_ms;
        rayneo_ble_room();
    }
    else if (session.used && now_ms - session.last_byte_ms > QUIET_MS)
    {
        size_t at = whole_frame();
        if (!at && now_ms - session.last_byte_ms > STALL_MS) at = 1;
        if (at)
        {
            rayneo_link_stats.bad_frames++;
            skip(at);
            session.last_byte_ms = now_ms;
        }
    }
    while (ring.session == session.session && take_frame()) {}
    return waiting > count;
}

/* ---- from the host thread ---------------------------------------------------------------------------- */

static void new_session(void)
{
    pthread_mutex_lock(&ring_lock);
    ring.out = ring.in;
    ring.session++;
    pthread_mutex_unlock(&ring_lock);
    registered = false;                 /* at once, for whoever is about to send */
    rayneo_link_wake();
}

void rayneo_link_opened(void) { new_session(); }
void rayneo_link_closed(void) { new_session(); }

void rayneo_link_receive(const uint8_t *data, size_t size)
{
    pthread_mutex_lock(&ring_lock);
    size_t room = RAYNEO_LINK_RING - (ring.in - ring.out);
    if (size > room)
    {
        rayneo_link_stats.overrun += (uint32_t)(size - room);
        size = room;
    }
    for (size_t done = 0; done < size; )
    {
        size_t at = ring.in % RAYNEO_LINK_RING, part = RAYNEO_LINK_RING - at;
        if (part > size - done) part = size - done;
        memcpy(ring.data + at, data + done, part);
        ring.in += (uint32_t)part;
        done += part;
    }
    pthread_mutex_unlock(&ring_lock);
    rayneo_link_wake();
}

size_t rayneo_link_room(void)
{
    pthread_mutex_lock(&ring_lock);
    size_t room = RAYNEO_LINK_RING - (ring.in - ring.out);
    pthread_mutex_unlock(&ring_lock);
    return room;
}

bool rayneo_link_registered(void) { return registered; }

void rayneo_link_init(const struct rayneo_link_identity *identity) { self = *identity; }

/* ---- NuttX side -------------------------------------------------------------------------------------- */

#ifdef __NuttX__
#include <semaphore.h>
#include <time.h>

#include "best1700_io.h"
#include "kris_lens.h"
#include "kris_ui.h"
#include "power.h"
#include "rayneo_ota.h"

static void lens(const struct rayneo_link_message *m) { kris_lens_receive(m->payload, m->payload_size); }
static void kris(const struct rayneo_link_message *m) { kris_native_receive(m->payload, m->payload_size); }
static void update(const struct rayneo_link_message *m) { rayneo_ota_receive(m->payload, m->payload_size); }

static void phone_time(const struct rayneo_link_message *m)     /* no answer: the app expects none */
{
    int64_t utc;
    int east;
    if (!rayneo_link_time(m, &utc, &east)) { rayneo_link_stats.unknown++; return; }
    clock_set_unix(utc, false);         /* our own counter only, no write to the PMU */
}

static sem_t work = SEM_INITIALIZER(0);

void rayneo_link_wake(void)
{
    int waiting;
    if (!sem_getvalue(&work, &waiting) && waiting < 1) sem_post(&work);
}

static void *link_thread(void *arg)
{
    (void)arg;
    for (;;)
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (rayneo_link_step((uint32_t)now.tv_sec * 1000u + (uint32_t)(now.tv_nsec / 1000000))) continue;
        if (!session.used) { sem_wait(&work); continue; }
        now.tv_nsec += QUIET_MS * 1000000;      /* a frame is incomplete: look again soon */
        now.tv_sec += now.tv_nsec / 1000000000;
        now.tv_nsec %= 1000000000;
        sem_clockwait(&work, CLOCK_MONOTONIC, &now);
    }
    return NULL;
}

void rayneo_link_start(const struct rayneo_link_identity *identity)
{
    pthread_t thread;
    pthread_attr_t attributes;
    rayneo_link_init(identity);
    rayneo_link_attach(RAYNEO_LINK_UPDATE, RAYNEO_LINK_REST, update, rayneo_ota_reset);
    rayneo_link_attach(RAYNEO_LINK_LENS, RAYNEO_LINK_REST, lens, kris_lens_reset);
    rayneo_link_attach(RAYNEO_LINK_KRIS, RAYNEO_LINK_REST, kris, kris_lens_reset);
    rayneo_link_attach(RAYNEO_LINK_LAUNCHER, 5, phone_time, NULL);
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16384);      /* modules run here: littlefs, JSON, drawing */
    if (pthread_create(&thread, &attributes, link_thread, NULL)) best1700_uart_write("LINK: cannot start\r\n");
    else pthread_detach(thread);
}

/* What the UI modules call, with the display locked: these never wait for a slow phone. Half a second of sound (25 frames
   of 20 ms) may wait; a UI message is dropped only when the phone has not read 12 KB of earlier ones. */
void rayneo_kris_send(uint8_t business, const uint8_t *data, size_t size)
{
    if (business == RAYNEO_LINK_MICROPHONE) rayneo_link_send_sound(business, data, size, 25);
    else if (rayneo_ble_backlog() > 12288) rayneo_link_stats.late++;
    else rayneo_link_send(business, data, size);
}
void rayneo_lens_reply(const uint8_t *data, size_t size) { rayneo_kris_send(RAYNEO_LINK_LENS, data, size); }
bool rayneo_lens_room(void) { return rayneo_ble_backlog() < 2048; }
#endif
