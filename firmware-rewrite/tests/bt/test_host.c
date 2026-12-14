/* The BLE host (rayneo_ble.c) with the link layer on top, against a controller and a phone written here from the Core
   specification and from the stock's recorded HCI trace (docs/hw/bt.md, sections 5 and 6). */
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <crypto/sha2.h>

#include "bt.h"
#include "check.h"
#include "rayneo_ble.h"
#include "rayneo_link.h"

int checks;
static uint32_t now = 5000;

#if defined(BSP_DSP) && BSP_DSP
#include <setjmp.h>
#include "boot.h"
#include "display.h"
#include "input.h"
#include "kris_graphics.h"
#include "kris_lens.h"

static jmp_buf reset_trial;
static int notice, trial_resets;
static bool serving, reached_last;
bool dsp_trial_serving(void) { return serving; }       /* bsp/dsp.h: an open serve window, bounded by the DSP side */

uint32_t boot_time_ms(void) { return now; }
int display_power(bool on) { CHECK(on); CHECK_IS(notice++, 0); return 0; }
void kg_clear(void) { CHECK_IS(notice++, 1); }
void kg_text(int x, int y, int width, int size, unsigned level, const char *text)
{
    (void)x; (void)y; (void)width; (void)size; (void)level;
    CHECK(notice == 2 || notice == 3);
    CHECK(!strcmp(text, notice++ == 2 ? "试用中断" : "正在回到原来的系统"));
}
void best1700_scanout(void) { CHECK_IS(notice++, 4); }
void io_sleep_ms(uint32_t ms) { CHECK_IS(notice++, 5); CHECK_IS(ms, 3000); }
void boot_write(const char *text)
{
    CHECK_IS(notice++, 6);
    CHECK(!strcmp(text, "trial: no link for 90 s after d3, ending\r\n"));
}
void boot_reset(enum boot_reason reason)
{
    CHECK_IS(reason, BOOT_TRIAL_OVER);
    CHECK_IS(notice++, 7);
    trial_resets++;
    longjmp(reset_trial, 1);
}
#endif

/* ---- the radio core --------------------------------------------------------------------------------- */

static struct
{
    bool silent;                        /* answers nothing */
    unsigned refuse;                    /* this command, with `error` */
    uint8_t error;
    unsigned acl_size, acl_count, busy_buffers, in_flight;
    bool auto_complete;                 /* sends Number Of Completed Packets by itself */
    unsigned host_credits;              /* packets we may still send to the host */
    bool advertising, advertising_set;
    unsigned sleep_commands;
    uint8_t adv[31], rsp[31], adv_size, rsp_size;
    uint8_t log[200][70];
    unsigned logged;
    uint8_t ltk_reply[19];
    unsigned ltk_replies, ltk_refusals, updates, l2cap_updates, max_in_flight;
    uint16_t update_min, update_max;
} radio;

static uint8_t events[256][80];
static size_t event_size[256];
static unsigned event_in, event_out;
static void event(const void *data, size_t size)
{
    CHECK(event_in - event_out < 250);
    memcpy(events[event_in % 256], data, size);
    event_size[event_in++ % 256] = size;
}

/* what the phone received, per L2CAP channel */
static uint8_t l2cap[600];
static size_t l2cap_need, l2cap_have;
static uint8_t att[16][600];
static size_t att_size[16];
static unsigned att_in, att_out;
static uint8_t signal_seen[64], security_seen[64];
static size_t signal_size, security_size;
static uint8_t stream[200000];
static size_t stream_size;
static unsigned notifications;
static size_t phone_mtu = 23;

static void to_phone(const uint8_t *p, size_t n)
{
    unsigned channel = p[2] | p[3] << 8;
    p += 4;
    n -= 4;
    if (channel == 4)
    {
        CHECK(n && n <= phone_mtu);
        if (p[0] == 0x1b)
        {
            CHECK(n > 3 && p[1] == 2 && p[2] == 0x80);
            CHECK(stream_size + n - 3 <= sizeof stream);
            memcpy(stream + stream_size, p + 3, n - 3);
            stream_size += n - 3;
            notifications++;
            return;
        }
        CHECK(att_in - att_out < 16);
        memcpy(att[att_in % 16], p, n);
        att_size[att_in++ % 16] = n;
    }
    else if (channel == 5) { memcpy(signal_seen, p, n); signal_size = n; if (p[0] == 0x12) radio.l2cap_updates++; }
    else if (channel == 6) { memcpy(security_seen, p, n); security_size = n; }
    else CHECK(!"channel");
}

unsigned bt_tx_free(void) { return BT_TX_BUFFERS - radio.busy_buffers; }

int bt_send(const uint8_t *p, size_t n)
{
    CHECK(n <= BT_PACKET_MAX);
    if (radio.busy_buffers == BT_TX_BUFFERS) return BT_BUSY;
    if (p[0] == 2)
    {
        unsigned handle = (p[1] | p[2] << 8) & 0xfff, flag = p[2] >> 4 & 3, length = p[3] | p[4] << 8;
        CHECK_IS(handle, 0x40);
        CHECK(length + 5 == n && length && length <= radio.acl_size);
        CHECK(radio.in_flight < radio.acl_count);       /* a full radio must not be sent to */
        radio.in_flight++;
        if (radio.in_flight > radio.max_in_flight) radio.max_in_flight = radio.in_flight;
        if (flag == 0)
        {
            CHECK(!l2cap_need);
            l2cap_need = (p[5] | p[6] << 8) + 4u;
            l2cap_have = 0;
        }
        else CHECK(flag == 1 && l2cap_need);
        CHECK(l2cap_have + length <= l2cap_need);
        memcpy(l2cap + l2cap_have, p + 5, length);
        l2cap_have += length;
        if (l2cap_have == l2cap_need) { l2cap_need = 0; to_phone(l2cap, l2cap_have); }
        if (radio.auto_complete)
        {
            event("\4\x13\5\1\x40\0\1\0", 8);
            radio.in_flight--;
        }
        return BT_OK;
    }
    CHECK_IS(p[0], 1);
    CHECK_IS(n, 4u + p[3]);
    unsigned opcode = p[1] | p[2] << 8;
    if (opcode == 0x0c35)               /* host credits: no answer */
    {
        CHECK(n == 9 && p[4] == 1 && p[5] == 0x40);
        radio.host_credits += p[7] | p[8] << 8;
        CHECK(radio.host_credits <= 6);
        return BT_OK;
    }
    if (radio.logged < 200) { memcpy(radio.log[radio.logged], p, n < 70 ? n : 70); radio.logged++; }
    if (opcode == 0xfc77)
    {
        CHECK(n == 12 && !memcmp(p + 4, "\1\1\xd0\7\x32\0\0\0", 8));
        CHECK(!radio.advertising);
        radio.sleep_commands++;
    }
    if (radio.silent) return BT_OK;
    uint8_t answer[40] = {4, 0x0e, 4, 1, p[1], p[2], opcode == radio.refuse ? radio.error : 0};
    size_t extra = 0;
    if (!answer[6]) switch (opcode)
    {
    case 0x1005: memcpy(answer + 7, "\xfd\3\x40\x08\0\x08\0", 7); extra = 7; break;     /* 1021 x 8, not the LE ones */
    case 0x2002: answer[7] = (uint8_t)radio.acl_size; answer[8] = (uint8_t)(radio.acl_size >> 8); answer[9] = (uint8_t)radio.acl_count; extra = 3; break;
    case 0x2018: memcpy(answer + 7, "\1\2\3\4\5\6\7\x08", 8); extra = 8; break;
    case 0x2030: memcpy(answer + 7, "\x40\0\2\2", 4); extra = 4; break;
    case 0x1405: memcpy(answer + 7, "\x40\0\xc4", 3); extra = 3; break;        /* -60 dBm */
    case 0x2036:
        CHECK(p[4] == 0x11 && !radio.advertising);
        radio.advertising_set = true;
        break;
    case 0x2037: CHECK(radio.advertising_set); radio.adv_size = p[7]; memcpy(radio.adv, p + 8, p[7]); break;
    case 0x2038: CHECK(radio.advertising_set); radio.rsp_size = p[7]; memcpy(radio.rsp, p + 8, p[7]); break;
    case 0x2039:
        CHECK(n == 10 && p[4] <= 1 && !memcmp(p + 5, "\1\x11\0\0\0", 5));
        if (radio.advertising_set) radio.advertising = p[4];
        else answer[6] = 0x42;
        break;
    case 0x203c:
        CHECK(p[4] == 0x11 && radio.advertising_set && !radio.advertising);
        radio.advertising_set = false;
        break;
    case 0x201a: memcpy(radio.ltk_reply, p + 4, 18); radio.ltk_replies++; break;
    case 0x201b: radio.ltk_refusals++; break;
    }
    answer[2] = (uint8_t)(4 + extra);
    if (opcode == 0x2013 || opcode == 0x2016)           /* command status, then an event later */
    {
        uint8_t state[7] = {4, 0x0f, 4, answer[6], 1, p[1], p[2]};
        event(state, 7);
        if (opcode == 0x2013)
        {
            radio.updates++;
            radio.update_min = (uint16_t)(p[6] | p[7] << 8);
            radio.update_max = (uint16_t)(p[8] | p[9] << 8);
        }
    }
    else event(answer, 7 + extra);
    return BT_OK;
}

static struct bt_identity device = {.classic = {1, 0, 0, 0x4e, 0x52, 2}, .le = {1, 0, 0, 0x4e, 0x52, 0xf2}, .name = "RayNeo",
                                    .serial = "SERIAL123456789", .model = 6, .colour = 1, .factory = true};

void bt_identity(struct bt_identity *out) { *out = device; }

static struct bt_bond bonds[BT_BONDS];
static int bond_count;
int bt_bonds(struct bt_bond *out) { memcpy(out, bonds, sizeof bonds); return bond_count; }

/* ---- driving it ------------------------------------------------------------------------------------- */

static volatile unsigned wakes;
void rayneo_ble_wake(void) { wakes++; }
void rayneo_link_wake(void) {}

static void run(unsigned milliseconds)
{
    unsigned quiet = 0;
    for (uint32_t end = now + milliseconds; (int32_t)(end - now) >= 0 && quiet < 3; )
    {
        bool any = event_in != event_out;
        while (event_in != event_out)
        {
            rayneo_ble_packet(events[event_out % 256], event_size[event_out % 256]);
            event_out++;
        }
        rayneo_ble_run(now);
        while (rayneo_link_step(now)) {}
        if (event_in == event_out && !any) quiet++;
        if (quiet == 3 && now < end) { quiet = 0; now = end; rayneo_ble_run(now); if (event_in == event_out) break; }
    }
}

static void fresh_radio(void)
{
    memset(&radio, 0, sizeof radio);
    radio.acl_size = 251;
    radio.acl_count = 8;
    radio.auto_complete = true;
    event_in = event_out = 0;
    l2cap_need = 0;
}

static void connect_phone(const uint8_t address[6], uint8_t type)
{
    uint8_t e[34] = {4, 0x3e, 31, 0x0a, 0, 0x40, 0, 1, type};
    CHECK(radio.advertising);
    radio.advertising = false;
    memcpy(e + 9, address, 6);
    memcpy(e + 27, "\x18\0\0\0\xf4\1\0", 7);
    radio.in_flight = 0;
    radio.host_credits = 6;
    l2cap_need = 0;
    att_in = att_out = 0;
    stream_size = 0;
    phone_mtu = 23;
    event(e, sizeof e);
    run(0);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_CONNECTED);
}

static void lose_phone(uint8_t reason)
{
    uint8_t e[7] = {4, 5, 4, 0, 0x40, 0, reason};
    event(e, 7);
    l2cap_need = 0;
}

static const uint8_t some_phone[6] = {9, 8, 7, 6, 5, 0x44};

/* A packet from the phone, cut as the link layer would. */
static void from_phone(unsigned channel, const void *data, size_t size, size_t cut)
{
    uint8_t whole[700], packet[300];
    whole[0] = (uint8_t)size; whole[1] = (uint8_t)(size >> 8); whole[2] = (uint8_t)channel; whole[3] = 0;
    memcpy(whole + 4, data, size);
    size += 4;
    for (size_t at = 0; at < size; )
    {
        size_t part = size - at < cut ? size - at : cut;
        for (int i = 0; !radio.host_credits && i < 100; i++) run(0);
        CHECK(radio.host_credits);
        radio.host_credits--;
        packet[0] = 2; packet[1] = 0x40; packet[2] = at ? 0x10 : 0x20;
        packet[3] = (uint8_t)part; packet[4] = (uint8_t)(part >> 8);
        memcpy(packet + 5, whole + at, part);
        rayneo_ble_packet(packet, 5 + part);
        at += part;
    }
}

static const uint8_t *ask(const void *request, size_t size, size_t *answer)     /* one request, one answer */
{
    unsigned before = att_in;
    from_phone(4, request, size, 251);
    run(0);
    CHECK_IS(att_in, before + 1);
    *answer = att_size[att_out % 16];
    return att[att_out++ % 16];
}

static void expect(const void *request, size_t size, const void *answer, size_t answer_size)
{
    size_t n;
    const uint8_t *p = ask(request, size, &n);
    if (n != answer_size || memcmp(p, answer, n))
    {
        for (size_t i = 0; i < size; i++) fprintf(stderr, "%02x", ((const uint8_t *)request)[i]);
        fprintf(stderr, " -> ");
        for (size_t i = 0; i < n; i++) fprintf(stderr, "%02x", p[i]);
        fprintf(stderr, "\n");
    }
    CHECK(n == answer_size && !memcmp(p, answer, n));
}
#define EXPECT(q, a) expect(q, sizeof q - 1, a, sizeof a - 1)

static void big_mtu(void) { EXPECT("\2\x0f\2", "\3\3\2"); phone_mtu = 515; }
static void listen(void) { EXPECT("\x12\3\x80\1\0", "\x13"); CHECK(rayneo_ble_status.subscribed); run(0); }

/* ---- the phone's side of RNLink (from the app) ------------------------------------------------------- */

static unsigned crc(const uint8_t *p, size_t n)
{
    unsigned c = 0;
    while (n--) { c ^= (unsigned)*p++ << 8; for (int i = 0; i < 8; i++) c = c & 0x8000 ? (c << 1 ^ 0x1021) & 0xffff : c << 1; }
    return c & 0xffff;
}

static size_t frame(uint8_t *out, unsigned business, const void *payload, size_t n)
{
    size_t length = 4 + n;
    memcpy(out, (uint8_t[]){0xaa, 0x55, (uint8_t)(length >> 8), (uint8_t)length, 0, 1, 0, (uint8_t)business}, 8);
    if (n) memcpy(out + 8, payload, n);
    unsigned c = crc(out + 4, length);
    out[4 + length] = (uint8_t)(c >> 8);
    out[5 + length] = (uint8_t)c;
    return length + 6;
}

static void write_frame(unsigned business, const void *payload, size_t n)
{
    static uint8_t f[70000];
    uint8_t pdu[520] = {0x52, 5, 0x80};
    size_t size = frame(f, business, payload, n), most = phone_mtu - 3 < 512 ? phone_mtu - 3 : 512;
    for (size_t at = 0; at < size; at += most)
    {
        size_t part = size - at < most ? size - at : most;
        memcpy(pdu + 3, f + at, part);
        from_phone(4, pdu, 3 + part, 251);
        if (at % 4096 == 0) run(0);
    }
    run(0);
}

static const uint8_t *next_frame(size_t *at, unsigned *business, size_t *size)
{
    if (stream_size - *at < 10) return NULL;
    const uint8_t *p = stream + *at;
    CHECK(p[0] == 0xaa && p[1] == 0x55);
    size_t length = (size_t)p[2] << 8 | p[3];
    if (stream_size - *at < length + 6) return NULL;
    CHECK_IS(crc(p + 4, length), p[4 + length] << 8 | p[5 + length]);
    *business = p[7];
    *size = length - 4;
    *at += length + 6;
    return p + 8;
}

static void sign_in(void)
{
    static const uint8_t phone[6] = {0xa1, 2, 3, 4, 5, 6};
    static const uint8_t salt[] = {0x07,0x12,0xc8,0xad,0x27,0x74,0x41,0x95,0xde,0x5f,0xa1,0xea,0x6d,0x02,0x5f,0xb8};
    uint8_t hello[12] = {17, 0, 9, 17, 0, 6}, proof[45] = {24, 0, 42, 16, 0, 4, 9, 8, 7, 6, 17, 0, 32};
    size_t at = stream_size, size;
    unsigned business;
    SHA2_CTX c;
    memcpy(hello + 6, phone, 6);
    write_frame(0x10, hello, 12);
    const uint8_t *p = next_frame(&at, &business, &size);
    CHECK(p && business == 0x10 && p[0] == 17 && !memcmp(p + 10, "\2\x52\x4e\0\0\1", 6));
    sha256init(&c);
    sha256update(&c, proof + 6, 4);
    sha256update(&c, phone, 6);
    sha256update(&c, "\2\x52\x4e\0\0\1", 6);
    sha256update(&c, salt, 16);
    sha256final(proof + 13, &c);
    write_frame(0x10, proof, 45);
    p = next_frame(&at, &business, &size);
    CHECK(p && p[0] == 25 && size == 45);
    CHECK(rayneo_link_registered());
}

static uint8_t got[70000];
static size_t got_size;
static unsigned got_count, resets;
static void module(const struct rayneo_link_message *m)
{
    memcpy(got, m->payload, m->payload_size);
    got_size = m->payload_size;
    got_count++;
    if (m->payload_size < 100) rayneo_link_send(0x33, m->payload, m->payload_size);     /* echo */
}
static void module_reset(void) { resets++; }

/* ---- tests ------------------------------------------------------------------------------------------ */

#define COMMAND(text) {sizeof text - 1, text}
static const struct { unsigned size; const char *bytes; } start_commands[] = {          /* the stock's order and bytes */
    COMMAND("\1\x03\x0c\0"), COMMAND("\1\x05\x10\0"), COMMAND("\1\x02\x20\0"), COMMAND("\1\x33\x0c\7\xa4\6\xff\6\0\6\0"),
    COMMAND("\1\x31\x0c\1\1"), COMMAND("\1\x72\xfc\7\1\1\0\0\x4e\x52\xf2"), COMMAND("\1\x72\xfc\7\0\1\0\0\x4e\x52\2"),
    COMMAND("\1\1\x0c\x08\xff\xff\xff\xff\xff\xff\xff\x3f"), COMMAND("\1\1\x20\x08\xff\xff\xff\xff\xff\xff\x1f\0"),
    COMMAND("\1\x8f\xfc\4\x33\3\0\1"), COMMAND("\1\x6d\x0c\2\1\0"), COMMAND("\1\5\x20\6\1\0\0\x4e\x52\xf2"),
    COMMAND("\1\x77\xfc\x08\1\1\xd0\7\x32\0\0\0"), COMMAND("\1\x24\x20\4\xfb\0\x90\x42"),
    COMMAND("\1\x18\x20\0"), COMMAND("\1\x18\x20\0"), COMMAND("\1\x18\x20\0"), COMMAND("\1\x18\x20\0"),
    COMMAND("\1\x36\x20\x19\x11\x13\0\x30\0\0\x30\0\0\7\0\0\0\0\0\0\0\0\0\0\1\0\1\x0e\0"),
    COMMAND("\1\x37\x20\x13\x11\3\0\x0f\2\1\0\7\x09RayNeo\3\3\x1d\xb8"),
    COMMAND("\1\x38\x20\x18\x11\3\0\x14\x13\xff\x16\x57\6\2\x52\x4e\0\0\1\x11\0\0\0\0\0\0\0\0"),
    COMMAND("\1\x39\x20\6\1\1\x11\0\0\0"),
};
enum { STARTS = sizeof start_commands / sizeof *start_commands };

static void start(void)
{
    fresh_radio();
    rayneo_ble_open();
    run(0);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_ADVERTISING);
    CHECK_IS(radio.logged, STARTS);
    for (unsigned i = 0; i < STARTS; i++) CHECK(!memcmp(radio.log[i], start_commands[i].bytes, start_commands[i].size));
    CHECK(radio.advertising && rayneo_ble_status.acl_size == 251 && rayneo_ble_status.acl_count == 8);
    /* the same as the stock's, byte for byte (scan answer: bound phone and lens data are zero here as in its recording) */
    CHECK(radio.adv_size == 15 && !memcmp(radio.adv, "\2\1\0\7\x09RayNeo\3\3\x1d\xb8", 15));
    CHECK(radio.rsp_size == 20 && !memcmp(radio.rsp, "\x13\xff\x16\x57\6\2\x52\x4e\0\0\1\x11\0\0\0\0\0\0\0\0", 20));

    struct bt_identity saved = device;
    strcpy(device.name, "RayNeo iO-DE01");
    memcpy(device.classic, "\xfe\x2d\x5f\x5e\x6a\x00", 6);
    device.lens_data = true;
    fresh_radio();
    rayneo_ble_open();
    run(0);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_ADVERTISING);
    CHECK(!memcmp(radio.log[5], "\1\x72\xfc\7\1\1\0\0\x4e\x52\xf2", 11)); /* fixture LE, unknown on the glasses */
    CHECK(!memcmp(radio.log[6], "\1\x72\xfc\7\0\xfe\x2d\x5f\x5e\x6a\x00", 11));
    CHECK(radio.rsp_size == 20 && !memcmp(radio.rsp, "\x13\xff\x16\x57\6\0\x6a\x5e\x5f\x2d\xfe\x11\0\0\0\0\0\0\0\1", 20));
    connect_phone(some_phone, 1);
    EXPECT("\x0a\7\x80", "\x0b\0\x6a\x5e\x5f\x2d\xfe\0\0\0\0\0\0\0\0\0\0\0\0\0\0");
    device = saved;

    /* what is refused and does not matter, what is refused and does, and silence */
    static const unsigned harmless[] = {0x0c31, 0x0c33, 0xfc72, 0xfc8f, 0xfc77, 0x2024, 0x2005, 0x2018};
    for (unsigned i = 0; i < sizeof harmless / sizeof *harmless; i++)
    {
        fresh_radio();
        radio.refuse = harmless[i];
        radio.error = 1;
        rayneo_ble_open();
        run(0);
        CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_ADVERTISING);
    }
    static const unsigned needed[] = {0x0c03, 0x2002, 0x2001, 0x2036, 0x2037, 0x2038, 0x2039};
    for (unsigned i = 0; i < sizeof needed / sizeof *needed; i++)
    {
        fresh_radio();
        radio.refuse = needed[i];
        radio.error = 0x12;
        rayneo_ble_open();
        run(0);
        CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_FAILED);
        CHECK_IS(rayneo_ble_status.failed_command, needed[i]);
        CHECK_IS(rayneo_ble_status.error, 0x12);
    }
    fresh_radio();
    radio.silent = true;
    rayneo_ble_open();
    run(1000);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_STARTING);
    run(1500);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_FAILED);
    CHECK_IS(rayneo_ble_status.error, 0xff);

    /* a radio that shares its buffers says 0 for LE */
    fresh_radio();
    radio.acl_size = 0;
    rayneo_ble_open();
    run(0);
    CHECK(rayneo_ble_status.acl_size == 1021 && rayneo_ble_status.acl_count == 8);

    fresh_radio();
    rayneo_ble_open();
    run(0);
}

/* An iPhone's way through the table. The answers are the stock's from its recording, except where noted in bt.md. */
static void table(void)
{
    static const char notify[] = "\x4b\xea\xd2\xcb\x5f\x95\x3c\xa0\xf3\x41\x08\x36\x35\xe2\xb3\x7d";
    static const char b81d[] = "\xfb\x34\x9b\x5f\x80\0\0\x80\0\x10\0\0\x1d\xb8\0\0";
    uint8_t q[32];
    size_t n;
    connect_phone(some_phone, 1);

    /* with the smallest MTU */
    EXPECT("\x10\1\0\xff\xff\0\x28", "\x11\6\1\0\x1f\0\0\x18\x20\0\x3f\0\1\x18\0\x80\xff\x80\x1d\xb8");
    EXPECT("\x10\0\x81\xff\xff\0\x28", "\1\x10\0\x81\x0a");
    EXPECT("\x10\1\0\xff\xff\1\x28", "\1\x10\1\0\x0a");
    EXPECT("\x10\1\0\xff\xff\2\x28", "\1\x10\1\0\x10");
    const uint8_t *p = ask("\x08\0\x80\xff\x80\3\x28", 7, &n);
    CHECK(n == 23 && p[1] == 21 && !memcmp(p + 2, "\1\x80\x30\2\x80", 5) && !memcmp(p + 7, notify, 16));
    big_mtu();
    CHECK_IS(rayneo_ble_status.mtu, 515);

    EXPECT("\6\1\0\xff\xff\0\x28\x1d\xb8", "\7\0\x80\xff\x80");
    EXPECT("\6\1\0\xff\xff\0\x28\x0a\x18", "\1\6\1\0\x0a");
    EXPECT("\x08\1\0\x1f\0\3\x28", "\x09\7\2\0\x0a\3\0\0\x2a\4\0\2\5\0\1\x2a\6\0\2\7\0\xa6\x2a\x08\0\x0a\x09\0\4\x2a");
    EXPECT("\x08\x20\0\x3f\0\3\x28", "\x09\7\x21\0\x20\x22\0\5\x2a\x24\0\2\x25\0\x29\x2b\x26\0\2\x27\0\x3a\x2b\x28\0\2\x29\0\x2a\x2b");
    p = ask("\x08\0\x80\xff\x80\3\x28", 7, &n);
    CHECK(n == 2 + 3 * 21 && !memcmp(p + 2 + 21, "\4\x80\6\5\x80", 5) && !memcmp(p + 2 + 42, "\6\x80\x0e\7\x80", 5));
    EXPECT("\4\3\x80\3\x80", "\5\1\3\x80\2\x29");
    EXPECT("\4\x23\0\x23\0", "\5\1\x23\0\2\x29");
    p = ask("\4\2\x80\3\x80", 5, &n);                   /* two sizes of type do not mix in one answer */
    CHECK(n == 20 && p[1] == 2);
    EXPECT("\4\x08\x80\xff\x80", "\1\4\x08\x80\x0a");
    /* the same characteristic by its UUID, short and long */
    EXPECT("\x08\1\0\xff\xff\0\x2a", "\x09\x08\3\0RayNeo");
    memcpy(q, "\x08\1\0\xff\xff", 5);
    memcpy(q + 5, "\xfb\x34\x9b\x5f\x80\0\0\x80\0\x10\0\0\0\x2a\0\0", 16);
    expect(q, 21, "\x09\x08\3\0RayNeo", 10);
    memcpy(q + 5, notify, 16);
    expect(q, 21, "\1\x08\2\x80\2", 5);                 /* not readable */
    memcpy(q, "\6\1\0\xff\xff\0\x28", 7);
    memcpy(q + 7, b81d, 16);
    ask(q, 23, &n);                                     /* a service has one UUID, written short: not found is right */
    CHECK_IS(n, 5);

    /* values */
    EXPECT("\x0a\3\0", "\x0bRayNeo");
    EXPECT("\x0c\3\0\3\0", "\x0dNeo");
    EXPECT("\x0c\3\0\6\0", "\x0d");
    EXPECT("\x0c\3\0\7\0", "\1\x0c\3\0\7");
    EXPECT("\x0a\5\0", "\x0b\0\0");
    EXPECT("\x0a\x09\0", "\x0b\x18\0\x18\0\0\0\xf4\1");
    EXPECT("\x0a\x25\0", "\1\x0a\x25\0\x85");
    EXPECT("\x0a\x27\0", "\1\x0a\x27\0\x85");
    EXPECT("\x0a\x29\0", "\1\x0a\x29\0\x85");
    EXPECT("\x0a\5\x80", "\x0bHello RAYNEO!");
    EXPECT("\x0a\7\x80", "\x0b\2\x52\x4e\0\0\1\0\0\0\0\0\0\0\0\0\0\0\0\0\0");
    EXPECT("\x0a\2\x80", "\1\x0a\2\x80\2");
    EXPECT("\x0a\x40\0", "\1\x0a\x40\0\1");
    EXPECT("\x0a\3\x80", "\x0b\0\0");
    /* writing */
    EXPECT("\x12\x23\0\2\0", "\x13");
    EXPECT("\x0a\x23\0", "\x0b\2\0");
    EXPECT("\x12\3\x80\1", "\1\x12\3\x80\x0d");
    EXPECT("\x12\5\0\1\0", "\1\x12\5\0\3");
    EXPECT("\x12\x40\0\1\0", "\1\x12\x40\0\1");
    EXPECT("\x12\7\x80xyz", "\1\x12\7\x80\5");          /* what makes an iPhone pair */
    /* what we do not have */
    EXPECT("\x16\5\x80\0\0xyz", "\1\x16\5\x80\6");
    EXPECT("\x18\1", "\1\x18\0\0\6");
    EXPECT("\x0e\3\0\5\0", "\1\x0e\3\0\6");
    /* malformed */
    EXPECT("\2\x0f", "\1\2\0\0\4");
    EXPECT("\4\0\0\xff\xff", "\1\4\0\0\1");
    EXPECT("\4\5\0\4\0", "\1\4\5\0\1");
    EXPECT("\x0a\3", "\1\x0a\0\0\4");
    unsigned before = att_in;
    from_phone(4, "\x52\5", 2, 251);                    /* commands and confirmations are never answered */
    from_phone(4, "\x1e", 1, 251);
    from_phone(4, "\xd2\5\x80signed", 9, 251);
    run(0);
    CHECK_IS(att_in, before);

    /* signalling and pairing */
    from_phone(5, "\x0a\x21\4\0\1\2\3\4", 8, 251);
    run(0);
    CHECK(signal_size == 6 && !memcmp(signal_seen, "\1\x21\2\0\0\0", 6));
    from_phone(6, "\1\4\0\x2d\x10\7\7", 7, 251);
    run(0);
    CHECK(security_size == 2 && !memcmp(security_seen, "\5\5", 2));
    lose_phone(0x13);
    run(0);
    CHECK_IS(rayneo_ble_status.disconnect_reason, 0x13);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_ADVERTISING);
}

static uint8_t blob[65000];
static int send_result;
static void *sender(void *arg) { send_result = rayneo_link_send(0x33, blob, *(size_t *)arg); return NULL; }

static void transfer(void)
{
    size_t size, at = 0;
    unsigned business;
    pthread_t thread;
    for (size_t i = 0; i < sizeof blob; i++) blob[i] = (uint8_t)(i * 13 + (i >> 8));
    connect_phone(some_phone, 1);
    CHECK_IS(rayneo_link_send(0x33, "x", 1), -ENOTCONN);        /* nobody listens yet */
    big_mtu();
    listen();
    sign_in();

    /* an update slice in, and an answer */
    got_count = 0;
    write_frame(0x33, blob, 51260);
    CHECK(got_count == 1 && got_size == 51260 && !memcmp(got, blob, got_size));
    CHECK_IS(rayneo_link_stats.overrun, 0);

    /* 60,003 bytes out from another thread. The radio has 4 buffers and gets rid of them one connection event at a time. */
    radio.auto_complete = false;
    radio.acl_count = rayneo_ble_status.acl_count = 8;
    radio.max_in_flight = 0;
    at = stream_size;
    size = 60003;
    unsigned first = notifications, rounds = 0;
    pthread_create(&thread, NULL, sender, &size);
    while (stream_size < at + 60013)
    {
        rayneo_ble_run(now += 30);
        CHECK(radio.in_flight <= 8);
        unsigned done = radio.in_flight > 3 ? 3 : radio.in_flight;
        if (done)
        {
            uint8_t e[8] = {4, 0x13, 5, 1, 0x40, 0, (uint8_t)done, 0};
            radio.in_flight -= done;
            rayneo_ble_packet(e, 8);
        }
        else usleep(1000);
        while (event_in != event_out) { rayneo_ble_packet(events[event_out % 256], event_size[event_out % 256]); event_out++; }
        CHECK(++rounds < 100000);
    }
    pthread_join(thread, NULL);
    CHECK_IS(send_result, 0);
    const uint8_t *p = next_frame(&at, &business, &size);
    CHECK(p && business == 0x33 && size == 60003 && !memcmp(p, blob, size));
    CHECK_IS(notifications - first, (60013 + 511) / 512);       /* full packets only, although it was written in pieces */
    CHECK_IS(radio.max_in_flight, 8);
    CHECK(rayneo_ble_status.radio_full > 0 && rayneo_ble_status.in_flight_max == 8);
    while (radio.in_flight) { radio.in_flight--; event("\4\x13\5\1\x40\0\1\0", 8); }
    radio.auto_complete = true;
    run(0);

    /* sound: bounded, the oldest goes, replies overtake, nothing is cut in two */
    uint8_t sound[240];
    uint32_t dropped = rayneo_ble_status.sound_dropped;
    at = stream_size;
    int lost = 0;
    radio.auto_complete = false;
    radio.busy_buffers = BT_TX_BUFFERS;                         /* the radio takes nothing for a while */
    for (unsigned i = 0; i < 40; i++)
    {
        memset(sound, (int)i, sizeof sound);
        int result = rayneo_link_send_sound_message(0x0d, 59, sound, sizeof sound, i, 0, 25);
        CHECK(result >= 0);
        lost += result;
    }
    CHECK_IS(rayneo_link_send(0x33, "reply", 5), 0);
    CHECK_IS(lost, 15);
    CHECK_IS(rayneo_ble_status.sound_dropped - dropped, 15);
    CHECK_IS(rayneo_ble_status.sound_frames_max, 25);
    radio.busy_buffers = 0;
    radio.auto_complete = true;
    run(0);
    p = next_frame(&at, &business, &size);
    CHECK(p && business == 0x33 && size == 5);
    for (unsigned i = 15; i < 40; i++)
    {
        p = next_frame(&at, &business, &size);
        CHECK(p && business == 0x0d && p[7] == i);
    }
    CHECK(!next_frame(&at, &business, &size) && at == stream_size);
    /* a reply that comes while a sound frame is half out waits for its end */
    radio.auto_complete = false;
    rayneo_link_send_sound(0xf2, blob, 2000, 5);                /* 4 notifications, the radio takes 2 and a part */
    rayneo_link_send_sound(0xf2, blob, 2000, 5);
    rayneo_ble_run(now);
    CHECK_IS(radio.in_flight, 8);
    rayneo_link_send(0x33, "reply", 5);
    while (radio.in_flight || rayneo_ble_backlog() || rayneo_ble_status.sound_frames)
    {
        while (radio.in_flight) { radio.in_flight--; event("\4\x13\5\1\x40\0\1\0", 8); }
        run(0);
        CHECK(++rounds < 100000);
    }
    radio.auto_complete = true;
    CHECK(next_frame(&at, &business, &size) && size == 2000);
    CHECK(next_frame(&at, &business, &size) && size == 5);
    CHECK(next_frame(&at, &business, &size) && size == 2000);
    rayneo_link_send_sound(0xf2, blob, 100, 5);
    rayneo_ble_drop_sound();
    run(0);
    CHECK(!next_frame(&at, &business, &size));
    CHECK_IS(rayneo_link_send_sound(0xf2, blob, 2100, 5), -EMSGSIZE);

    /* the radio's packets are given back only while there is room for what it may still send */
    static uint8_t long_frame[60000];
    size_t total = frame(long_frame, 0x33, blob, 59000);
    uint8_t pdu[520] = {0x52, 5, 0x80};
    size_t sent_bytes = 0;
    while (sent_bytes + 512 <= total)                           /* the link thread sleeps */
    {
        memcpy(pdu + 3, long_frame + sent_bytes, 512);
        if (radio.host_credits < 3) { rayneo_ble_run(now); if (radio.host_credits < 3) break; }
        from_phone(4, pdu, 515, 251);
        sent_bytes += 512;
    }
    CHECK(rayneo_link_room() < 6 * 1700 && rayneo_link_room() > 6 * 1700 - 3000);
    CHECK_IS(rayneo_link_stats.overrun, 0);
    got_count = 0;
    while (sent_bytes < total)
    {
        size_t part = total - sent_bytes < 512 ? total - sent_bytes : 512;
        memcpy(pdu + 3, long_frame + sent_bytes, part);
        run(0);
        from_phone(4, pdu, 3 + part, 251);
        sent_bytes += part;
    }
    run(0);
    CHECK(got_count == 1 && got_size == 59000);
    lose_phone(0x13);
    run(0);
}

static void timing(void)
{
    fresh_radio();
    rayneo_ble_open();
    run(0);
    connect_phone(some_phone, 1);
    unsigned logged = radio.logged;
    run(1100);
    CHECK(logged < radio.logged && !memcmp(radio.log[radio.logged - 1], "\1\x22\x20\6\x40\0\xfb\0\x90\x42", 10));
    run(2000);
    CHECK(!memcmp(radio.log[radio.logged - 1], "\1\x30\x20\2\x40\0", 6));
    CHECK(rayneo_ble_status.phy_tx == 2 && rayneo_ble_status.phy_rx == 2);
    CHECK_IS(rayneo_ble_status.rssi, 127);
    rayneo_ble_measure();
    run(0);
    CHECK(!memcmp(radio.log[radio.logged - 1], "\1\x05\x14\2\x40\0", 6));
    CHECK_IS(rayneo_ble_status.rssi, -60);
    logged = radio.logged;
    run(0);
    CHECK_IS(radio.logged, logged);                             /* once for each question */
    radio.refuse = 0x1405;
    radio.error = 1;                                            /* a radio that does not know the command */
    rayneo_ble_measure();
    run(0);
    CHECK(rayneo_ble_status.rssi == 127 && rayneo_ble_status.connected);
    radio.refuse = 0;
    radio.silent = true;                                        /* or one that says nothing at all */
    rayneo_ble_measure();
    run(0);
    radio.silent = false;
    run(2100);
    CHECK(rayneo_ble_status.rssi == 127 && rayneo_ble_status.connected && rayneo_ble_status.state == RAYNEO_BLE_CONNECTED);
    logged = radio.logged;
    rayneo_ble_measure();
    run(0);
    CHECK_IS(radio.logged, logged);                             /* not asked again */
    event("\4\x3e\x0b\7\x40\0\xfb\0\x48\x08\xfb\0\x48\x08", 14);
    run(0);
    CHECK(rayneo_ble_status.data_tx == 251 && rayneo_ble_status.data_rx == 251);
    CHECK_IS(radio.updates, 0);                                 /* nothing said yet: the phone's timing stays */
    big_mtu();
    listen();
    sign_in();
    CHECK(radio.updates == 1 && radio.update_min == 24 && radio.update_max == 24);
    event("\4\x3e\x0a\3\0\x40\0\x18\0\0\0\xf4\1", 13);
    run(0);
    run(29000);
    CHECK_IS(radio.updates, 1);
    run(2000);
    CHECK(radio.updates == 2 && radio.update_min == 96);
    event("\4\x3e\x0a\3\0\x40\0\x60\0\0\0\xf4\1", 13);
    write_frame(0x33, "hello", 5);
    CHECK(radio.updates == 3 && radio.update_min == 24);
    event("\4\x3e\x0a\3\0\x40\0\x18\0\0\0\xf4\1", 13);
    rayneo_ble_fast(true);
    run(0);
    CHECK(radio.updates == 4 && radio.update_min == 12 && radio.update_max == 24);
    event("\4\x3e\x0a\3\0\x40\0\x18\0\0\0\xf4\1", 13);         /* 30 ms is within what was asked */
    run(40000);
    CHECK_IS(radio.updates, 4);
    radio.refuse = 0x2013;                                      /* a phone without the link layer procedure */
    radio.error = 0x1a;
    rayneo_ble_fast(false);
    run(0);
    CHECK(radio.l2cap_updates == 1 && signal_size == 12 && signal_seen[4] == (rayneo_ble_status.interval_asked & 255));
    from_phone(5, "\x13\1\2\0\0\0", 6, 251);
    run(0);
    /* the phone wants other timing */
    event("\4\x3e\x0b\6\x40\0\x0c\0\x0c\0\0\0\xf4\1", 14);
    run(0);
    CHECK(!memcmp(radio.log[radio.logged - 1], "\1\x20\x20\x0e\x40\0\x0c\0\x0c\0\0\0\xf4\1", 14));
    /* a quiet link still notices when the radio core dies */
    radio.refuse = 0;
    run(61000);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_CONNECTED);
    radio.silent = true;
    run(61000);
    run(3000);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_FAILED);
    CHECK(!rayneo_link_registered());                           /* nobody waits for a dead radio */
    CHECK_IS(rayneo_link_send(0x33, "x", 1), -ENOTCONN);
}

static void reconnect(void)
{
    unsigned business;
    size_t size, at;
    fresh_radio();
    rayneo_ble_open();
    run(0);
    for (unsigned round = 0; round < 200; round++)
    {
        uint8_t address[6] = {(uint8_t)round, 1, 2, 3, 4, 0x55};
        radio.logged = 0;
        connect_phone(address, 1);
        CHECK_IS(radio.logged, 4);                              /* disable and remove the old set first */
        CHECK(!memcmp(radio.log[0], "\1\x39\x20\6\0\1\x11\0\0\0", 10));
        CHECK(!memcmp(radio.log[1], "\1\x3c\x20\1\x11", 5) && !memcmp(radio.log[2], "\1\x16\x20\2\x40\0", 6));
        CHECK(!rayneo_link_registered());
        if (round % 7 == 6) { lose_phone(0x3e); run(0); continue; }     /* gone before it said anything */
        EXPECT("\x10\1\0\xff\xff\0\x28", "\x11\6\1\0\x1f\0\0\x18\x20\0\x3f\0\1\x18\0\x80\xff\x80\x1d\xb8");
        if (round % 3) big_mtu();
        listen();
        sign_in();
        at = stream_size;
        write_frame(0x33, "echo", 4);
        const uint8_t *p = next_frame(&at, &business, &size);
        CHECK(p && size == 4 && !memcmp(p, "echo", 4));
        pthread_t thread;
        bool sending = false;
        switch (round % 5)
        {
        case 1:                                                 /* in the middle of a frame from the phone */
        {
            static uint8_t f[60000];
            uint8_t pdu[23] = {0x52, 5, 0x80};
            frame(f, 0x33, blob, 50000);
            for (int i = 0; i < 20; i++) { memcpy(pdu + 3, f + 20 * i, 20); from_phone(4, pdu, 23, 10 + (size_t)round % 17); run(0); }
            break;
        }
        case 2:                                                 /* in the middle of a frame to the phone, with a thread waiting */
            radio.auto_complete = false;
            size = 60000;
            pthread_create(&thread, NULL, sender, &size);
            while (rayneo_ble_backlog() < 10000) { rayneo_ble_run(now); usleep(100); }
            sending = true;
            break;
        case 3:                                                 /* in the middle of an L2CAP packet */
        {
            uint8_t part[] = {2, 0x40, 0x20, 8, 0, 100, 0, 4, 0, 0x52, 5, 0x80, 1};
            rayneo_ble_packet(part, sizeof part);
            break;
        }
        }
        lose_phone(round % 2 ? 0x08 : 0x13);                    /* out of range, or closed by the phone */
        resets = 0;
        run(0);
        if (sending) { pthread_join(thread, NULL); CHECK_IS(send_result, -ENOTCONN); radio.auto_complete = true; }
        CHECK_IS(resets, 1);
        CHECK(radio.advertising);
        CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_ADVERTISING);
        CHECK(!rayneo_link_registered());
        CHECK(radio.adv_size == 15 && radio.rsp_size == 20);
        CHECK_IS(rayneo_link_send(0x33, "x", 1), -ENOTCONN);
    }
    CHECK_IS(rayneo_ble_status.connections, 200);
}

static void advertising_recovery(void)
{
    fresh_radio();
    rayneo_ble_open();
    run(0);

    /* HCI header, v2 status and handle, role and peer, both RPAs, timing, accuracy, advertising and sync handles. */
    const uint8_t v2[] = {4, 0x3e, 34, 0x29, 0, 0x40, 0, 1, 1, 9, 8, 7, 6, 5, 0x44,
                          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x18, 0, 2, 0, 0xf4, 1, 0, 0xff, 0xff, 0xff};
    const uint8_t terminated[] = {4, 0x3e, 6, 0x12, 0, 0x11, 0x40, 0, 1};
    radio.advertising = false;
    event(terminated, sizeof terminated);
    run(0);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING && !rayneo_ble_status.connections);

    radio.advertising = false;
    event(terminated, sizeof terminated);                    /* both may arrive before the host can send commands */
    event(v2, sizeof v2);
    run(0);
    CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_CONNECTED);
    CHECK_IS(rayneo_ble_status.connections, 1);
    CHECK_IS(rayneo_ble_status.interval, 0x18);
    CHECK_IS(rayneo_ble_status.latency, 2);
    CHECK_IS(rayneo_ble_status.timeout, 500);
    event(terminated, sizeof terminated);                    /* stock order: 0x29 then 0x12 */
    event("\4\5\4\0\x41\0\x3e", 7);                      /* another handle cannot displace the known one */
    run(0);
    CHECK(rayneo_ble_status.connected && !radio.advertising);
    run(30000);                                               /* peer ends a link with no ATT traffic */
    CHECK(rayneo_ble_status.connected && !radio.advertising);
    lose_phone(0x13);
    run(0);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);

    radio.advertising = false;
    event(v2, sizeof v2);
    event(terminated, sizeof terminated);
    run(0);
    radio.host_credits = 6;
    EXPECT("\x02\x0f\x02", "\x03\x03\x02");                       /* Exchange MTU: 527 requested, 515 agreed */
    CHECK_IS(rayneo_ble_status.mtu, 515);
    lose_phone(0x13);
    run(0);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);

    static const uint8_t connection_events[][2] = {{0x01, 19}, {0x0a, 31}, {0x29, 34}};
    for (unsigned i = 0; i < sizeof connection_events / sizeof *connection_events; i++)
    {
        uint8_t failed[sizeof v2] = {4, 0x3e, connection_events[i][1], connection_events[i][0], 0x3e, 0xff, 0xff};
        radio.advertising = false;
        event(failed, 3u + failed[2]);
        run(0);
        CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);
        CHECK_IS(rayneo_ble_status.connections, 2);
    }

    radio.advertising = false;
    event("\4\5\4\0\x41\0\x3e", 7);
    run(0);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);
    event("\4\5\4\0\x41\0\x3e", 7);                      /* can also arrive while the set is still on */
    run(0);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);

    unsigned before = radio.logged;
    const uint8_t other_set[] = {4, 0x3e, 6, 0x12, 0x3c, 0x10, 0, 0, 1};
    event(other_set, sizeof other_set);
    run(0);
    CHECK_IS(radio.logged, before);
    radio.advertising = false;
    run(29999);
    CHECK_IS(radio.logged, before);
    CHECK(!radio.advertising);
    run(1);
    CHECK_IS(radio.logged, before + 1);
    CHECK(!memcmp(radio.log[before], "\1\x39\x20\6\1\1\x11\0\0\0", 10));
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);
    run(30000);                                               /* re-enabling a set that is still on is valid */
    CHECK_IS(radio.logged, before + 2);
    CHECK(radio.advertising);

    radio.advertising = radio.advertising_set = false;
    run(30000);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);

    /* A transient configuration refusal is retried without a tight loop. */
    radio.advertising = false;
    radio.refuse = 0x2036;
    radio.error = 0x0c;
    event(terminated, sizeof terminated);
    run(0);
    CHECK(!radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);
    radio.refuse = 0;
    run(30000);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);

    /* The link came up while a periodic enable was in flight. The set can be back on. */
    radio.advertising = false;
    rayneo_ble_run(now += 30000);
    CHECK(radio.advertising && event_in != event_out);
    rayneo_ble_packet(v2, sizeof v2);
    run(0);
    CHECK(rayneo_ble_status.connected && !radio.advertising && !radio.advertising_set);
    run(30000);
    CHECK(rayneo_ble_status.connected && !radio.advertising);
    lose_phone(0x3e);
    run(0);
    CHECK(radio.advertising && rayneo_ble_status.state == RAYNEO_BLE_ADVERTISING);
    CHECK_IS(radio.sleep_commands, 1);
}

static void keys(void)
{
    static const uint8_t address[6] = {0, 0, 0, 0xaa, 0xbb, 0x4c};
    /* the specification's sample for ah(): IRK ec0234a357c8ad05341010a60a397d9b, prand 708194 -> 0dfbaa */
    static const uint8_t irk[16] = {0x9b,0x7d,0x39,0x0a,0xa6,0x10,0x10,0x34,0x05,0xad,0xc8,0x57,0xa3,0x34,0x02,0xec};
    static const uint8_t sample[6] = {0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x70};
    memset(bonds, 0, sizeof bonds);
    for (int i = 0; i < 2; i++)
    {
        memset(bonds[i].ltk, 0x10 + i, 16);
        memset(bonds[i].address, 0x20 + i, 6);
    }
    memcpy(bonds[1].irk, irk, 16);
    bond_count = 2;
    fresh_radio();
    rayneo_ble_open();
    run(0);
    connect_phone(sample, 1);
    event("\4\x3e\x0d\5\x40\0\0\0\0\0\0\0\0\0\0\0", 16);
    run(0);
    CHECK_IS(radio.ltk_replies, 1);
    CHECK(radio.ltk_reply[0] == 0x40 && radio.ltk_reply[2] == 0x11 && radio.ltk_reply[17] == 0x11);
    event("\4\x08\4\0\x40\0\1", 7);
    run(0);
    CHECK(rayneo_ble_status.encrypted);
    big_mtu();
    EXPECT("\x12\7\x80xyz", "\x13");                            /* allowed on a paired link */
    lose_phone(0x13);
    run(0);
    CHECK(!rayneo_ble_status.encrypted);
    connect_phone(bonds[0].address, 0);                         /* by its fixed address */
    event("\4\x3e\x0d\5\x40\0\0\0\0\0\0\0\0\0\0\0", 16);
    run(0);
    CHECK(radio.ltk_replies == 2 && radio.ltk_reply[2] == 0x10);
    event("\4\x3e\x0d\5\x40\0\1\0\0\0\0\0\0\0\0\0", 16);       /* another random number: not this key */
    run(0);
    CHECK(radio.ltk_replies == 2 && radio.ltk_refusals == 1);
    lose_phone(0x13);
    run(0);
    connect_phone(address, 1);                                  /* a stranger */
    event("\4\x3e\x0d\5\x40\0\0\0\0\0\0\0\0\0\0\0", 16);
    run(0);
    CHECK(radio.ltk_replies == 2 && radio.ltk_refusals == 2 && rayneo_ble_status.keys_missing == 2);
    lose_phone(0x13);
    run(0);
    bond_count = 0;
}

static uint32_t seed = 7;
static unsigned any(void) { seed = seed * 1103515245u + 12345u; return seed >> 16 & 0x7fff; }

static void noise(void)
{
    uint8_t p[600];
    fresh_radio();
    rayneo_ble_open();
    run(0);
    for (unsigned round = 0; round < 300; round++)
    {
        connect_phone(some_phone, 1);
        if (round & 1) big_mtu();
        listen();
        for (unsigned i = 0; i < 100; i++)                      /* ATT: a request gets one answer, anything else none */
        {
            static const uint8_t operations[] = {2, 4, 6, 8, 0x0a, 0x0c, 0x0e, 0x10, 0x12, 0x16, 0x18, 0x20, 0x52, 0xd2, 0x1e};
            static const uint16_t handles[] = {0, 1, 3, 5, 9, 0x20, 0x22, 0x25, 0x3f, 0x40, 0x8000, 0x8002, 0x8005, 0x8007, 0xffff};
            size_t n = any() % 24;
            for (size_t k = 0; k < n; k++) p[k] = (uint8_t)any();
            if (!n) continue;
            p[0] = any() % 8 ? operations[any() % sizeof operations] : (uint8_t)(any() & 0x7f);
            if (n >= 3) { uint16_t h = handles[any() % 15]; p[1] = (uint8_t)h; p[2] = (uint8_t)(h >> 8); }
            if (n >= 5) { uint16_t h = handles[any() % 15]; p[3] = (uint8_t)h; p[4] = (uint8_t)(h >> 8); }
            if (p[0] == 2) continue;                            /* the MTU is this test's own */
            if (p[0] == 0x12 && n >= 3 && p[1] == 3 && p[2] == 0x80) continue;
            unsigned before = att_in;
            from_phone(4, p, n, 251);
            run(0);
            CHECK_IS(att_in, before + (p[0] & 0x40 || p[0] == 0x1e ? 0 : 1));
            att_out = att_in;
        }
        for (unsigned i = 0; i < 100; i++)                      /* HCI: anything, also what no radio would send */
        {
            size_t n = 1 + any() % 60;
            for (size_t k = 0; k < n; k++) p[k] = (uint8_t)any();
            p[0] = any() % 3 ? 4 : 2;
            if (p[0] == 4 && n > 3)
            {
                static const uint8_t codes[] = {8, 0x0e, 0x0f, 0x13, 0x3e, 0x3e, 0x59, 0xff};
                static const uint8_t sub[] = {3, 5, 6, 7, 0x0c, 0x12, 0x14};
                p[1] = codes[any() % 8];
                p[2] = any() % 4 ? (uint8_t)(n - 3) : (uint8_t)any();
                p[3] = p[1] == 0x3e ? sub[any() % 7] : p[3];
            }
            if (p[0] == 2 && n > 5) { p[1] = 0x40; p[2] = (uint8_t)(any() & 0x30); p[3] = any() % 4 ? (uint8_t)(n - 5) : p[3]; p[4] = 0; }
            radio.host_credits = 5;
            uint8_t exact[600];
            memcpy(exact, p, n);
            uint8_t *copy = malloc(n);                          /* so that reading past the end is seen */
            memcpy(copy, exact, n);
            rayneo_ble_packet(copy, n);
            free(copy);
            radio.in_flight = 0;
            radio.host_credits = 0;
            run(0);
            att_out = att_in;
            if (rayneo_ble_status.state == RAYNEO_BLE_FAILED) break;
        }
        if (rayneo_ble_status.state == RAYNEO_BLE_CONNECTED) { lose_phone(0x13); run(0); }
        if (rayneo_ble_status.state != RAYNEO_BLE_ADVERTISING) { fresh_radio(); rayneo_ble_open(); run(0); }
        CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_ADVERTISING);
    }
}

#if defined(BSP_DSP) && BSP_DSP
static void link_silence(void)
{
    fresh_radio();
    rayneo_ble_open();
    run(0);
    connect_phone(some_phone, 0);
    if (setjmp(reset_trial) == 0) {
        run(91000);
        CHECK(!notice && !trial_resets);
        puts("trial: unarmed, 91 s of silence, no reset");

        trial_link_watch_arm();
        for (int i = 0; i < 4; i++) {
            run(30000);
            from_phone(4, "\x52\x05\x80", 3, 251);
            run(0);
        }
        run(30000);
        from_phone(4, "\x1e", 1, 251);      /* ATT confirmation */
        run(0);
        CHECK(!notice && !trial_resets);
        puts("trial: armed, ATT writes and confirmation, no reset");

        serving = true;                     /* 215: the app in local mode listens and writes nothing through a 120 s window */
        run(30000);
        for (int i = 0; i < 4; i++) run(30000);
        CHECK(!notice && !trial_resets);
        serving = false;
        run(89000);
        CHECK(!notice && !trial_resets);
        from_phone(4, "\x52\x05\x80", 3, 251);
        run(0);
        puts("trial: armed, 150 s of silence inside a serve window and 89 s after it, no reset");

        for (int i = 0; i < 5; i++) {       /* 216: the app only listens: no ATT for 150 s, its link layer completes our notifications */
            run(30000);
            rayneo_ble_packet((const uint8_t *)"\x04\x13\x05\x01\x40\x00\x01\x00", 8);
        }
        run(0);
        CHECK(!notice && !trial_resets);
        puts("trial: armed, 150 s with no ATT from the phone but our packets completed, no reset");

        reached_last = true;                /* an earlier expiry would jump past this */
        rayneo_ble_packet((const uint8_t *)"\x04\x10\x01\x01", 4);
        CHECK_IS(rayneo_ble_status.state, RAYNEO_BLE_FAILED);
        now += 89000;
        CHECK_IS(rayneo_ble_run(now), 500);
        CHECK(!notice && !trial_resets);
        puts("trial: armed, 89 s of silence with a failed controller, no reset");

        now += 2000;
        rayneo_ble_run(now);
        CHECK(!"91 s of silence must end the trial");
    }
    CHECK(reached_last);
    CHECK_IS(notice, 8);
    rayneo_ble_run(now + 500);
    CHECK_IS(trial_resets, 1);
    puts("trial: armed, 91 s of silence, both lens lines and BOOT_TRIAL_OVER once");
}
#endif

int main(void)
{
    struct rayneo_link_identity identity = {.glasses = {2, 0x52, 0x4e, 0, 0, 1}, .name = "RayNeo", .serial = "SERIAL123456789"};
    rayneo_link_init(&identity);
    rayneo_link_attach(0x33, RAYNEO_LINK_REST, module, module_reset);
    start();
    table();
    transfer();
    timing();
    reconnect();
    advertising_recovery();
    keys();
    noise();
    uint8_t a[64], b[64];
    rayneo_ble_random(a, sizeof a);
    rayneo_ble_random(b, sizeof b);
    CHECK(memcmp(a, b, 64) && memcmp(a, a + 32, 32));
#if defined(BSP_DSP) && BSP_DSP
    link_silence();
#endif
    printf("host: %d checks, %u notifications\n", checks, notifications);
    return 0;
}
