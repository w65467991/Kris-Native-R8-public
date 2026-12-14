/* RNLink framing, registration and dispatch, incl. malformed input. The phone side here is written from the
   app's code (RNFrame.swift, RNLinkSession.swift), not from rayneo_link.c. */
#include <errno.h>
#include <string.h>

#include <crypto/sha2.h>

#include "check.h"
#include "rayneo_ble.h"
#include "rayneo_link.h"

int checks;
static uint8_t sent[1 << 20];
static size_t sent_size;
static bool connected = true;
static unsigned rooms, wakes;

struct rayneo_ble_status rayneo_ble_status;
static unsigned bound_seen;

int rayneo_ble_send(const struct rayneo_ble_part *parts, size_t count)
{
    if (!connected) return -ENOTCONN;
    for (; count--; parts++)
    {
        CHECK(sent_size + parts->size <= sizeof sent);
        memcpy(sent + sent_size, parts->data, parts->size);
        sent_size += parts->size;
    }
    return 0;
}
int rayneo_ble_send_sound(const struct rayneo_ble_part *parts, size_t count, unsigned bound)
{
    bound_seen = bound;
    return rayneo_ble_send(parts, count);
}
void rayneo_ble_room(void) { rooms++; }
static unsigned measured;
void rayneo_ble_measure(void) { measured++; }
void rayneo_ble_random(void *out, size_t size) { memset(out, 0x5a, size); }
void rayneo_link_wake(void) { wakes++; }

static uint8_t got[70000];
static size_t got_size;
static unsigned got_count, resets, other, rest;
static struct rayneo_link_message seen;
static void receive(const struct rayneo_link_message *m)
{
    CHECK(!m->kind && m->data == m->payload && m->data_size == m->payload_size && !m->text);
    memcpy(got, m->payload, m->payload_size);
    got_size = m->payload_size;
    got_count++;
}
static void receive_other(const struct rayneo_link_message *m) { seen = *m; other++; }
static void receive_rest(const struct rayneo_link_message *m) { seen = *m; rest++; }
static void reset(void) { resets++; }
static void reset_other(void) { resets++; }
static struct rayneo_link_identity me = {.glasses = {2, 0x52, 0x4e, 0, 0, 1}, .name = "Glasses", .serial = "SERIAL123456789"};
static const uint8_t phone_id[6] = {0xa1, 2, 3, 4, 5, 6};
static uint32_t now = 1000;

static unsigned crc(const uint8_t *p, size_t n)         /* the slow way, as a second opinion */
{
    unsigned c = 0;
    while (n--) { c ^= (unsigned)*p++ << 8; for (int i = 0; i < 8; i++) c = c & 0x8000 ? (c << 1 ^ 0x1021) & 0xffff : c << 1; }
    return c & 0xffff;
}

static size_t frame(uint8_t *out, unsigned seq, unsigned flags, const void *options, size_t nopt, unsigned business,
                    const void *payload, size_t n)
{
    size_t length = 4 + nopt + n;
    uint8_t head[7] = {0xaa, 0x55, (uint8_t)(length >> 8), (uint8_t)length, (uint8_t)(seq >> 8), (uint8_t)seq, (uint8_t)flags};
    memcpy(out, head, 7);
    if (nopt) memcpy(out + 7, options, nopt);
    out[7 + nopt] = (uint8_t)business;
    if (n) memcpy(out + 8 + nopt, payload, n);
    unsigned c = crc(out + 4, length);
    out[4 + length] = (uint8_t)(c >> 8);
    out[5 + length] = (uint8_t)c;
    return length + 6;
}

static void run(void) { now += 10; while (rayneo_link_step(now)) {} }
static void feed(const uint8_t *data, size_t size, size_t chunk)
{
    for (size_t at = 0; at < size; at += chunk)
    {
        rayneo_link_receive(data + at, size - at < chunk ? size - at : chunk);
        run();
    }
}

static void proof(const uint8_t *nonce, uint8_t out[32])
{
    static const uint8_t salt[] = {0x07,0x12,0xc8,0xad,0x27,0x74,0x41,0x95,0xde,0x5f,0xa1,0xea,0x6d,0x02,0x5f,0xb8};
    SHA2_CTX c;
    sha256init(&c);
    sha256update(&c, nonce, 4);
    sha256update(&c, phone_id, 6);
    sha256update(&c, me.glasses, 6);
    sha256update(&c, salt, 16);
    sha256final(out, &c);
}

static size_t hello(uint8_t *out, const uint8_t id[6])
{
    uint8_t p[64] = {17, 0, 0, 16, 0, 1, 1, 17, 0, 6};
    memcpy(p + 10, id, 6);
    uint8_t rest[] = {18, 0, 4, 'n', 'a', 'm', 'e', 19, 0, 1, 2, 22, 0, 5, 'A', 'p', 'p', 'l', 'e', 27, 0, 1, 1};
    memcpy(p + 16, rest, sizeof rest);
    size_t n = 16 + sizeof rest;
    p[2] = (uint8_t)(n - 3);
    return frame(out, 1, 0, NULL, 0, 0x10, p, n);
}

static size_t prove(uint8_t *out, bool right)
{
    uint8_t p[45] = {24, 0, 42, 16, 0, 4, 9, 8, 7, 6, 17, 0, 32};
    proof(p + 6, p + 13);
    if (!right) p[20] ^= 1;
    return frame(out, 2, 0, NULL, 0, 0x10, p, sizeof p);
}

/* Checks what the glasses sent as the app does and returns the payload of the first frame. */
static const uint8_t *answer(unsigned business, size_t *size)
{
    CHECK(sent_size >= 10);
    CHECK(sent[0] == 0xaa && sent[1] == 0x55);
    size_t length = (size_t)sent[2] << 8 | sent[3];
    CHECK(sent_size >= length + 6);
    CHECK_IS(crc(sent + 4, length), sent[4 + length] << 8 | sent[5 + length]);
    CHECK_IS(sent[6], 0);
    CHECK_IS(sent[7], business);
    *size = length - 4;
    return sent + 8;
}

static void open_link(void) { sent_size = 0; rayneo_link_opened(); run(); }

static void sign_in(size_t chunk)
{
    uint8_t f[256], expected[32];
    size_t n = hello(f, phone_id), size;
    open_link();
    feed(f, n, chunk);
    const uint8_t *p = answer(0x10, &size);
    CHECK_IS(p[0], 17);
    CHECK_IS(p[1] << 8 | p[2], size - 3);
    CHECK(!memcmp(p + 3, "\x10\0\1\2\x11\0\6", 7) && !memcmp(p + 10, me.glasses, 6));
    CHECK(!memcmp(p + 16, "\x12\0\7Glasses\x13\0\1\5\x14\0\x0fSERIAL123456789\x15\0\1\5", 36));
    CHECK_IS(size, 52);
    CHECK(!rayneo_link_registered());
    sent_size = 0;
    n = prove(f, true);
    feed(f, n, chunk);
    p = answer(0x10, &size);
    CHECK_IS(size, 45);
    CHECK(!memcmp(p, "\x19\0\x2a\x10\0\4\x5a\x5a\x5a\x5a\x11\0\x20", 13));
    proof(p + 6, expected);
    CHECK(!memcmp(p + 13, expected, 32));
    CHECK(rayneo_link_registered());
    sent_size = 0;
}

static void registration(void)
{
    uint8_t f[256];
    CHECK_IS(rayneo_link_crc(0, (const uint8_t *)"123456789", 9), 0x31c3);      /* the published check value */
    for (size_t chunk = 1; chunk < 60; chunk += 7) sign_in(chunk);

    /* a wrong proof, and a proof without a hello */
    open_link();
    feed(f, hello(f, phone_id), 512);
    sent_size = 0;
    feed(f, prove(f, false), 512);
    CHECK_IS(sent_size, 0);
    CHECK(!rayneo_link_registered());
    open_link();
    feed(f, prove(f, true), 512);
    CHECK_IS(sent_size, 0);
    CHECK(!rayneo_link_registered());

    /* nothing reaches a module before the registration */
    unsigned before = got_count;
    feed(f, frame(f, 3, 0, NULL, 0, 0x33, "x", 1), 512);
    CHECK_IS(got_count, before);

    /* a second hello ends the session; a disconnect does as well; each tells the modules once */
    sign_in(512);
    resets = 0;
    feed(f, hello(f, phone_id), 512);
    CHECK(!rayneo_link_registered());
    CHECK_IS(resets, 2);
    sign_in(512);
    resets = 0;
    rayneo_link_closed();
    CHECK(!rayneo_link_registered());   /* at once, before the link thread runs */
    run();
    CHECK_IS(resets, 2);
    rayneo_link_opened();
    run();
    CHECK_IS(resets, 2);

    /* bonded glasses take their own phone only */
    me.bound = true;
    memcpy(me.phone, "\1\1\1\1\1\1", 6);
    rayneo_link_init(&me);
    open_link();
    feed(f, hello(f, phone_id), 512);
    CHECK_IS(sent_size, 0);
    memcpy(me.phone, phone_id, 6);
    rayneo_link_init(&me);
    sign_in(512);
    me.bound = false;
    rayneo_link_init(&me);

    /* registration commands cut short or with lying lengths */
    uint8_t whole[256];
    size_t n = hello(whole, phone_id) - 10;
    for (size_t cut = 0; cut < n; cut++)
    {
        open_link();
        feed(f, frame(f, 1, 0, NULL, 0, 0x10, whole + 8, cut), 512);
        CHECK_IS(sent_size, 0);
    }
    for (size_t at = 0; at < n; at++)
        for (unsigned value = 0; value < 256; value += 51)
        {
            uint8_t bent[256];
            memcpy(bent, whole + 8, n);
            bent[at] = (uint8_t)value;
            open_link();
            feed(f, frame(f, 1, 0, NULL, 0, 0x10, bent, n), 512);
            CHECK(!rayneo_link_registered());
        }
}

static void framing(void)
{
    static uint8_t big[66000], f[70000];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 31 + (i >> 8));
    sign_in(512);

    /* an update slice in the pieces an iPhone makes of it, and the largest frame there is */
    size_t n = frame(f, 7, 0, NULL, 0, 0x33, big, 51200 + 60);
    feed(f, n, 512);
    CHECK_IS(got_size, 51260);
    CHECK(!memcmp(got, big, got_size));
    n = frame(f, 8, 0, NULL, 0, 0x33, big, RAYNEO_LINK_PAYLOAD_MAX);
    feed(f, n, 509);
    CHECK_IS(got_size, RAYNEO_LINK_PAYLOAD_MAX);
    CHECK(!memcmp(got, big, got_size));

    /* the whole slice arrives before the link thread runs */
    n = frame(f, 9, 0, NULL, 0, 0x33, big, 51200 + 60);
    unsigned before = got_count;
    for (size_t at = 0; at < n; at += 512) rayneo_link_receive(f + at, n - at < 512 ? n - at : 512);
    CHECK_IS(rayneo_link_room(), RAYNEO_LINK_RING - n);
    run();
    CHECK_IS(got_count, before + 1);
    CHECK_IS(rayneo_link_room(), RAYNEO_LINK_RING);
    CHECK_IS(rayneo_link_stats.overrun, 0);

    /* options before the business byte, a receipt asked for, several frames in one piece */
    sent_size = 0;
    n = frame(f, 0x1234, 0x43, "\x77\x01\x02", 3, 0x33, "opt", 3);
    n += frame(f + n, 11, 0, NULL, 0, 0x33, "two", 3);
    n += frame(f + n, 12, 0, NULL, 0, 0x44, "nobody", 6);
    before = got_count;
    unsigned unknown = rayneo_link_stats.unknown;
    feed(f, n, sizeof f);
    CHECK_IS(got_count, before + 2);
    CHECK(got_size == 3 && !memcmp(got, "two", 3));
    CHECK_IS(rayneo_link_stats.unknown, unknown + 1);
    CHECK_IS(sent_size, 10);
    CHECK(!memcmp(sent, "\x55\xaa\0\4\x12\x34\0\x33", 8));
    CHECK_IS(crc(sent + 4, 4), sent[8] << 8 | sent[9]);

    /* a receipt from the phone is no message */
    n = frame(f, 13, 0, NULL, 0, 0x33, "r", 1);
    f[0] = 0x55; f[1] = 0xaa;
    before = got_count;
    feed(f, n, 512);
    CHECK_IS(got_count, before);

    /* garbage, a broken checksum and half a magic in front of a good frame */
    static const char *rubbish[] = {"\xaa", "\x55", "\xaa\xaa", "\xaa\x55\x00\x02", "\xaa\x55\x00\x04\x00\x00\xff", "hello",
                                    "\x55\xaa\x00\x05garbage....", ("\xaa\x55\x00\x03" "abc")};
    for (size_t i = 0; i < sizeof rubbish / sizeof *rubbish; i++)
        for (size_t chunk = 1; chunk <= 64; chunk *= 4)
        {
            size_t r = i == 3 ? 4 : i == 4 ? 7 : i == 6 ? 15 : i == 7 ? 7 : strlen(rubbish[i]);
            memcpy(f, rubbish[i], r);
            n = r + frame(f + r, 14, 0, NULL, 0, 0x33, "after", 5);
            before = got_count;
            feed(f, n, chunk);
            if (got_count == before) { now += 301; run(); }     /* the rubbish looked like a long frame */
            CHECK_IS(got_count, before + 1);
            CHECK(got_size == 5 && !memcmp(got, "after", 5));
        }
    n = frame(f, 15, 0, NULL, 0, 0x33, big, 300);
    f[100] ^= 4;
    n += frame(f + n, 16, 0, NULL, 0, 0x33, "good", 4);
    before = got_count;
    feed(f, n, 64);
    CHECK_IS(got_count, before + 1);
    CHECK(got_size == 4);

    /* a magic with a huge length that never comes: after 0.3 s without a byte the stream goes on */
    feed((const uint8_t *)"\xaa\x55\xff\x00" "abc", 7, 7);
    n = frame(f, 17, 0, NULL, 0, 0x33, "late", 4);
    before = got_count;
    feed(f, n, 512);
    CHECK_IS(got_count, before);
    now += 301;
    run();
    CHECK_IS(got_count, before + 1);

    /* more than the ring holds: counted, and the stream recovers */
    for (int i = 0; i < 140; i++) rayneo_link_receive(big, 512);
    CHECK(rayneo_link_stats.overrun > 0);
    run();
    now += 6000;
    run();
    for (int i = 0; i < 20; i++) { now += 6000; run(); }
    before = got_count;
    feed(f, n, 512);
    if (got_count == before) { now += 6000; run(); }
    CHECK_IS(got_count, before + 1);
    rayneo_link_stats.overrun = 0;

    /* what was half received belongs to the old connection */
    feed(f, n - 3, 512);
    sign_in(512);
    before = got_count;
    feed(f, n, 512);
    CHECK_IS(got_count, before + 1);
}

static void sending(void)
{
    static uint8_t big[RAYNEO_LINK_PAYLOAD_MAX + 1];
    size_t size;
    sign_in(512);
    for (size_t i = 0; i < sizeof big; i++) big[i] = (uint8_t)(i * 7);
    CHECK_IS(rayneo_link_send(0xf1, big, 60003), 0);
    const uint8_t *p = answer(0xf1, &size);
    CHECK_IS(size, 60003);
    CHECK(!memcmp(p, big, size));
    sent_size = 0;
    CHECK_IS(rayneo_link_send(0xf1, big, RAYNEO_LINK_PAYLOAD_MAX), 0);
    answer(0xf1, &size);
    CHECK_IS(rayneo_link_send(0xf1, big, sizeof big), -EMSGSIZE);
    sent_size = 0;
    connected = false;
    CHECK_IS(rayneo_link_send(0xf1, big, 3), -ENOTCONN);
    connected = true;
    /* numbers go up by one */
    rayneo_link_send(1, NULL, 0);
    unsigned first = (unsigned)sent[4] << 8 | sent[5];
    rayneo_link_send(1, NULL, 0);
    CHECK_IS(sent_size, 20);
    CHECK_IS(((unsigned)sent[14] << 8 | sent[15]), (first + 1) & 0xffff);
    sent_size = 0;
}

/* What the app sends, byte for byte (Envelope.swift), and what it reads back. */
static size_t message(uint8_t *out, unsigned business, unsigned kind, const char *json, const void *data, size_t size)
{
    uint8_t p[8192] = {8, 1, 0x10, (uint8_t)kind, 0x1a};
    size_t n = 5, text = strlen(json);
    if (text > 127) p[n++] = (uint8_t)(text | 128), p[n++] = (uint8_t)(text >> 7); else p[n++] = (uint8_t)text;
    memcpy(p + n, json, text);
    n += text;
    p[n++] = 0x22;
    if (size > 127) p[n++] = (uint8_t)(size | 128), p[n++] = (uint8_t)(size >> 7); else p[n++] = (uint8_t)size;
    if (size) memcpy(p + n, data, size);
    return frame(out, 5, 0, NULL, 0, business, p, n + size);
}

static void said(unsigned business, const void *payload, size_t size)   /* exactly one answer */
{
    size_t n;
    const uint8_t *p = answer(business, &n);
    CHECK_IS(sent_size, n + 10);
    CHECK_IS(n, size);
    CHECK(!memcmp(p, payload, size));
    sent_size = 0;
}

static void said_json(unsigned business, unsigned kind, const char *json)
{
    static uint8_t whole[9000];
    size_t n = message(whole, business, kind, json, NULL, 0);
    said(business, whole + 8, n - 10);
}

static void modules(void)
{
    static uint8_t f[9000];
    static const char time_json[] = "{\"cmd\":\"sync_time\",\"payload\":{\"mode\":0,\"value\":0,\"data\":"
                                    "\"{\\\"utc\\\":\\\"1796746607\\\",\\\"offset\\\":-18000,\\\"timezone\\\":\\\"EST\\\"}\"}}";
    uint8_t big[300];
    int64_t number;
    char text[128];
    sign_in(512);

    /* a kind of its own, the rest, and nobody */
    CHECK_IS(rayneo_link_attach(0x0f, 5, receive_other, reset), 0);
    other = rest = 0;
    feed(f, message(f, 0x0f, 5, time_json, NULL, 0), 20);
    CHECK_IS(other, 1);
    CHECK(seen.business == 0x0f && seen.kind == 5 && seen.text_size == strlen(time_json) && !memcmp(seen.text, time_json, seen.text_size));
    CHECK_IS(seen.data_size, 0);
    feed(f, message(f, 0x0f, 6, "{}", NULL, 0), 512);
    CHECK(other == 1 && rest == 0 && sent_size == 0);
    CHECK_IS(rayneo_link_attach(0x0f, RAYNEO_LINK_REST, receive_rest, reset), 0);
    memset(big, 0xee, sizeof big);
    feed(f, message(f, 0x0f, 6, "{}", big, sizeof big), 512);
    CHECK(rest == 1 && seen.kind == 6 && seen.data_size == 300 && seen.data[299] == 0xee);
    feed(f, message(f, 0x0f, 5, "{}", NULL, 0), 512);
    CHECK(other == 2 && rest == 1);
    rayneo_link_attach(0x0f, RAYNEO_LINK_REST, NULL, NULL);
    rayneo_link_attach(0x0f, 5, NULL, NULL);
    feed(f, message(f, 0x0f, 5, "{}", NULL, 0), 512);
    CHECK(other == 2 && rest == 1 && sent_size == 0);

    /* the JSON helpers */
    struct rayneo_link_message m = {.text = time_json, .text_size = sizeof time_json - 1};
    CHECK(rayneo_link_string(&m, "cmd", text, sizeof text) && !strcmp(text, "sync_time"));
    CHECK(!rayneo_link_string(&m, "cmd", text, 9) && !rayneo_link_string(&m, "mode", text, sizeof text));
    CHECK(rayneo_link_string(&m, "cmd", text, 11));
    CHECK(rayneo_link_number(&m, "mode", &number) && number == 0);
    CHECK(!rayneo_link_number(&m, "cmd", &number) && !rayneo_link_number(&m, "nothing", &number));
    CHECK(rayneo_link_string(&m, "data", text, sizeof text));
    static const struct { const char *data; int64_t utc; int east; } times[] = {       /* utc 0: refused */
        {"{\\\"utc\\\":\\\"1796746607\\\",\\\"offset\\\":-18000,\\\"timezone\\\":\\\"America\\\\/New_York\\\"}", 1796746607, -18000},
        {"{\\\"utc\\\":\\\"1796746607\\\",\\\"offset\\\":28800}", 1796746607, 28800},
        {"{\\\"xutc\\\": 5, \\\"utc\\\": \\\"1796746607\\\", \\\"offset\\\": 28800}", 1796746607, 28800}, {"{\\\"utc\\\"", 0, 0},
        {"{\\\"utc\\\":\\\"0\\\",\\\"offset\\\":0}", 0, 0}, {"{\\\"utc\\\":\\\"-1796746607\\\",\\\"offset\\\":0}", 0, 0},
        {"{\\\"utc\\\":\\\"99999999999999999999\\\",\\\"offset\\\":0}", 0, 0}, {"{\\\"utc\\\":\\\"\\\",\\\"offset\\\":0}", 0, 0},
        {"{\\\"utc\\\":\\\"1796746607\\\",\\\"offset\\\":50401}", 0, 0}, {"{\\\"utc\\\":\\\"1796746607\\\"}", 0, 0}, {"", 0, 0}};
    for (unsigned i = 0; i < sizeof times / sizeof *times; i++)
    {
        char json[300];
        int64_t utc = 0;
        int east = 0;
        m.text_size = (size_t)snprintf(json, sizeof json, "{\"cmd\":\"sync_time\",\"payload\":{\"mode\":0,\"value\":0,\"data\":\"%s\"}}", times[i].data);
        m.text = json;
        CHECK_IS(rayneo_link_time(&m, &utc, &east), times[i].utc != 0);
        CHECK(utc == times[i].utc && east == times[i].east);
        m.text_size -= 4;                                       /* cut off */
        CHECK(!rayneo_link_time(&m, &utc, &east));
    }
    m.text = "{\"cmd\":\"brightness\",\"payload\":{\"data\":\"{\\\"utc\\\":\\\"1796746607\\\",\\\"offset\\\":0}\"}}";
    m.text_size = strlen(m.text);
    CHECK(!rayneo_link_time(&m, &number, &(int){0}));
    m.text = "{\"a\":-12,\"b\":99999999999999999999,\"c\":7";
    m.text_size = strlen(m.text);
    CHECK(rayneo_link_number(&m, "a", &number) && number == -12);
    CHECK(!rayneo_link_number(&m, "b", &number) && !rayneo_link_number(&m, "c", &number));

    /* control packets of 0xF0 by their number, records and unknown controls to the rest */
    other = rest = 0;
    rayneo_link_attach(0xf0, 7, receive_other, reset_other);
    rayneo_link_attach(0xf0, RAYNEO_LINK_REST, receive_rest, reset_other);
    feed(f, frame(f, 1, 0, NULL, 0, 0xf0, "\x10\x33\7\x0f", 4), 512);
    CHECK(other == 1 && rest == 0 && seen.kind == 7 && seen.data_size == 1 && seen.data[0] == 15 && seen.payload_size == 4);
    feed(f, frame(f, 1, 0, NULL, 0, 0xf0, "\x10\x33\4", 3), 512);
    CHECK(other == 1 && rest == 1 && seen.kind == 4 && seen.data_size == 0);
    feed(f, frame(f, 1, 0, NULL, 0, 0xf0, "\xc1\x33\7abc", 6), 512);
    CHECK(other == 1 && rest == 2 && seen.payload_size == 6);
    feed(f, frame(f, 1, 0, NULL, 0, 0xf0, "\x10", 1), 512);
    CHECK(other == 1 && rest == 3);
    resets = 0;
    rayneo_link_closed();
    run();
    CHECK_IS(resets, 2);                /* reset and reset_other, each once */
    rayneo_link_attach(0xf0, 7, NULL, NULL);
    rayneo_link_attach(0xf0, RAYNEO_LINK_REST, NULL, NULL);
    sign_in(512);

    /* honest answers where the app understands one */
    feed(f, message(f, 0x0f, 20, "{\"cmd\":\"life_log_switch\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"\"}}", NULL, 0), 512);
    said_json(0x0f, 21, "{\"cmd\":\"life_log_switch_result\",\"payload\":{\"value\":0,\"mode\":0,\"data\":\"\"}}");
    feed(f, message(f, 0x0f, 20, "{\"cmd\":\"life_log_switch\",\"payload\":{\"value\":1,\"mode\":0,\"data\":\"\"}}", NULL, 0), 512);
    said_json(0x0f, 21, "{\"cmd\":\"life_log_switch_result\",\"payload\":{\"value\":255,\"mode\":0,\"data\":\"\"}}");
    feed(f, message(f, 0x15, 20, "{}", NULL, 0), 512);
    said_json(0x15, 21, "{\"available\":false}");
    feed(f, message(f, 0x0d, 58, "{\"rc\":1}", NULL, 0), 512);
    CHECK_IS(sent_size, 0);             /* the phone expects sound or silence */
    feed(f, message(f, 0x0d, 58, "{\"rc\":1,\"ch\":2,\"pickup\":\"around\",\"rate\":2}", NULL, 0), 512);
    said(0xf0, "\xb3\4\0\0\0\0\0\0\0\0\0\6\0\0\0", 15);
    feed(f, frame(f, 1, 0, NULL, 0, 0xf0, "\x10\x33\2", 3), 512);
    said(0xf0, "\x13\0\1", 3);
    feed(f, frame(f, 1, 0, NULL, 0, 0xf0, "\x10\x33\xa0\x0a\1", 5), 512);
    said(0xf0, "\xa1\x0a\1\0", 4);
    feed(f, message(f, 0x09, 11, "{}", NULL, 0), 512);
    said_json(0x09, 11, "{\"Result\":false}");

    /* the report parses as one JSON object */
    rayneo_ble_status.interval = 24;
    rayneo_ble_status.bytes_out = UINT32_MAX;
    feed(f, message(f, 0xf3, 1, "", NULL, 0), 512);
    size_t n;
    const uint8_t *p = answer(0xf3, &n);
    CHECK(!memcmp(p, "\x08\1\x10\1\x1a", 5) && memcmp(p + 7, "{\"interval\":24,\"asked\":0,", 25) == 0);
    CHECK(!memcmp(p + n - 3, "}\x22\0", 3));
    CHECK_IS(measured, 1);
    sent_size = 0;
    char json[1152];
    memset(&rayneo_ble_status, 0xff, sizeof rayneo_ble_status);         /* the largest numbers still fit */
    rayneo_ble_status.encrypted = rayneo_ble_status.vusb_stock = true;
    memset(&rayneo_link_stats, 0xff, sizeof rayneo_link_stats);
    CHECK(rayneo_link_report(json, sizeof json) && strstr(json, ",\"rssi\":-1,") && strstr(json, ",\"trims\":\"ffff ffff ") &&
          strstr(json, ",\"vusb\":\"ffff ffff stock fuse ffff unread\"}"));
    memset(&rayneo_ble_status, 0, sizeof rayneo_ble_status);
    memset(&rayneo_link_stats, 0, sizeof rayneo_link_stats);

    /* sound as the app reads it: 08 01 10 3b 22 f0 01 + 240 bytes, then fields 5 and 6 */
    CHECK_IS(rayneo_link_send_sound_message(0x0d, 59, big, 240, 0, 0, 25), 0);
    p = answer(0x0d, &n);
    CHECK(n == 247 && !memcmp(p, "\x08\1\x10\x3b\x22\xf0\1", 7) && bound_seen == 25);
    sent_size = 0;
    rayneo_link_send_sound_message(0x0d, 59, big, 240, 300, 0x1a, 9);
    p = answer(0x0d, &n);
    CHECK(n == 252 && !memcmp(p + 247, "\x28\xac\2\x30\x1a", 5));
    sent_size = 0;

    /* envelopes that are none, cut and bent */
    uint32_t bad = rayneo_link_stats.malformed;
    rayneo_link_attach(0x0e, RAYNEO_LINK_REST, receive_rest, NULL);
    rest = 0;
    size_t whole = message(f, 0x0e, 3, time_json, big, 100) - 10;
    static uint8_t copy[9000], g[9000];
    memcpy(copy, f + 8, whole);
    for (size_t cut = 0; cut < whole; cut++) feed(g, frame(g, 1, 0, NULL, 0, 0x0e, copy, cut), 512);
    CHECK(rayneo_link_stats.malformed > bad + 200 && rest < 10);
    for (size_t at = 0; at < whole; at++)
        for (unsigned bit = 0; bit < 8; bit++)
        {
            copy[at] ^= (uint8_t)(1 << bit);
            feed(g, frame(g, 1, 0, NULL, 0, 0x0e, copy, whole), 512);
            copy[at] ^= (uint8_t)(1 << bit);
            CHECK(seen.text_size <= whole && seen.data_size <= whole);
        }
    rayneo_link_attach(0x0e, RAYNEO_LINK_REST, NULL, NULL);

    /* a full table says so and keeps working */
    unsigned free_places = 0;
    while (rayneo_link_attach(0x50, free_places, receive_other, NULL) == 0) free_places++;
    CHECK_IS(free_places, RAYNEO_LINK_MODULES - 2);
    CHECK_IS(rayneo_link_attach(0x51, 1, receive_other, NULL), -ENOSPC);
    while (free_places--) CHECK_IS(rayneo_link_attach(0x50, free_places, NULL, NULL), 0);
    CHECK_IS(rayneo_link_attach(0x51, 1, NULL, NULL), 0);
}

static uint32_t seed = 1;
static unsigned next(void) { seed = seed * 1103515245u + 12345u; return seed >> 16 & 0x7fff; }

static void noise(unsigned rounds)
{
    static uint8_t f[4096];
    for (unsigned round = 0; round < rounds; round++)
    {
        if (round % 50 == 0) sign_in(512);
        size_t n = 0;
        while (n < 3000)
        {
            unsigned what = next() % 4;
            size_t k = next() % 200, at = n;
            uint8_t random[200];
            for (size_t i = 0; i < k; i++) random[i] = next() % 8 ? (uint8_t)next() : next() % 2 ? 0xaa : 0x55;
            if (what == 0) memcpy(f + n, random, k), n += k;
            else n += frame(f + n, next(), next() % 3 ? 0 : next() & 1, NULL, 0, next() % 2 ? 0x33 : next() & 0xff, random, k);
            if (what == 1 && n > at) f[at + next() % (n - at)] ^= (uint8_t)(1 << next() % 8);
        }
        feed(f, n, 1 + next() % 512);
        sent_size = 0;
        now += 6000;
        run();
    }
    /* whatever came before, a new connection works */
    sign_in(512);
    unsigned before = got_count;
    feed(f, frame(f, 1, 0, NULL, 0, 0x33, "ok", 2), 512);
    CHECK_IS(got_count, before + 1);
}

int main(void)
{
    rayneo_link_init(&me);
    rayneo_link_attach(0x33, RAYNEO_LINK_REST, receive, reset);
    rayneo_link_attach(0x34, RAYNEO_LINK_REST, receive_other, reset_other);
    rayneo_link_attach(0x33, 99, receive, reset);       /* the same reset twice: called once */
    rayneo_link_attach(0x33, 99, NULL, NULL);
    registration();
    framing();
    sending();
    modules();
    noise(2000);
    printf("link: %d checks, %u frames, %u bad, %u bytes skipped\n", checks, rayneo_link_stats.frames,
           rayneo_link_stats.bad_frames, rayneo_link_stats.skipped);
    return 0;
}
