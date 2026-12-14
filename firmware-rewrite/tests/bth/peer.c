/* Independent 1.0.4.12 BTH device model. Part 8 §§1–3 and Part 9 §3.
 * Never include bth_windows.h or any AP wire structure.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "board.h"
#include "boot.h"
#include "bth.h"
#include "bt.h"
#include "dsp.h"
#include "dsp_link.h"
#include "input.h"
#include "kws_reference.h"
#include "smf.h"

enum { NOR = 0x28000000, NOR_BYTES = 0x400000, CTRL = 0x50140000, CTRL_END = 0x50148000,
       RAM = 0x23000000, SHARED = 0x23c00000, RSC = 0x150, ICS = 0x1d000,
       WIRE_RX = 0x23014be0, WIRE_TX = 0x23c024e8, PEER_CONTROL = 0x2301ed74, PEER_LIST = 0x2301ecd8,
       RING = 16, BUFFER = 1024, AVAIL = 256, USED = 296, POOL = 432 };
static uint8_t nor[NOR_BYTES], ram[0x1a0000], shared[0x20000];
static const char *test;
static uint32_t us, reset = 0x300, psc = 0x3ff, selector = 0x03fff000, fast, rnr, rbar = CTRL | 5;
static uint32_t vector = 7, rx, tx, release_us, ready_calls, mpu_changes, commands, repaired, wakes_closed;
static unsigned reads, stores, live_reads, live_stores, starts, stops, power_off, flags_depth;
static unsigned stops_touched, stops_ended, power_steps;
static unsigned dispatched, dropped, head_up, head_down, sends[3], ids, queued, log_bytes, calibrations;
static bool active, closing, verified, folded, enabled[128], late, rsp_neck, rsp_sensor, rsp_calibration;
static bool geometry, offered, virtio, announced, mute_peer, end_request;
static uint16_t next_avail, device_taken, device_used, consumed;
static uint32_t timer_at, ack_at;
static void (*irq[128])(void), (*timer)(void);
static const struct boot_record boot;
static const uint8_t factory_address[6] = {0x1a, 0xbc, 0x23, 0x4d, 0x5e, 0x6f};
static uint8_t factory_licence[128];
static uint8_t script;
static bool in_rptun, kws_listening, kws_add, kws_remove, sent_codec, sent_challenge;
static bool sent_add_reply, sent_remove_reply, sent_status;
static unsigned codec_starts, codec_stops, codec_users, switches, answers;
static unsigned answer_attempts;
static unsigned codec_opened, codec_closed;
static uint8_t add_header[8], remove_header[8];

int bth_host_kws_announce(const char *name, uint32_t dest);
int bth_host_kws_receive(unsigned channel, const uint8_t *data, size_t size);
bool bth_host_kws_enabled(void);


/* What a test image may force, whatever the board says: +1 release, -1 refusal. Nothing without test hooks. */
#if BOOT_TEST_HOOKS && defined(D5_EMULATOR_READY) && D5_EMULATOR_READY
enum { FORCED = 1 };
#elif BOOT_TEST_HOOKS && defined(D5_EMULATOR_WAITING) && D5_EMULATOR_WAITING
enum { FORCED = -1 };
#else
enum { FORCED = 0 };
#endif

static bool is(const char *name) { return !strcmp(test, name); }
static bool refuse_add(void)
{
    return is("kws-add-refused") || is("kws-disarm-timeout") || is("kws-disarm-send") ||
           is("kws-late-packets") || is("kws-late-challenge") || is("kws-late-challenge-send");
}
static void put(void *p, uint32_t value) { memcpy(p, &value, sizeof value); }
static uint32_t get(const void *p) { uint32_t value; memcpy(&value, p, sizeof value); return value; }
static void put16(void *p, uint16_t value) { memcpy(p, &value, sizeof value); }
static uint16_t get16(const void *p) { uint16_t value; memcpy(&value, p, sizeof value); return value; }

static uint8_t *memory(uint32_t at)
{
    if (at >= RAM && at < RAM + sizeof ram) return ram + at - RAM;
    if (at >= SHARED && at < SHARED + sizeof shared) return shared + at - SHARED;
    if (at >= NOR && at < NOR + sizeof nor) return nor + at - NOR;
    fprintf(stderr, "unexpected model address %08x\n", at);
    abort();
}

void *dsp_memory(uintptr_t at)
{
    if (at >= NOR && at < NOR + sizeof nor) {
        reads++;
        live_reads += active;
        assert(!active && !closing && !offered);
    }
    if (at == 0x30ff2145) {
        assert(!flags_depth && !in_rptun && active);
        return factory_licence;
    }
    if (at == 0x30fd0000) return &script;
    return memory((uint32_t)at);
}

uint32_t dsp_read(uint32_t at)
{
    switch (at) {
    case 0x40000288: fast += 60; return us * 6 + fast;
    case 0x40080050: return is("slow-timer") ? 0 : (us + fast / 6) * 16ull / 1000;
    case 0x400800c8:
        if (closing && (reset & 0x300) == 0x300) {
            assert(!enabled[94] && !enabled[96]);
            closing = active = offered = false;
            verified = true;
            stops++;
        }
        return reset;
    case 0x400800cc: return ~reset & 0x300;
    case 0x40080098: return selector;
    case 0x400800b8: return vector;
    case 0x40085044: return psc;
    case 0x400000ec: return rx;
    case 0x40000224: return tx;
    case 0xe000ed90: return 16 << 8;
    case 0xe000ed94: return 5;
    case 0xe000ed98: return rnr;
    case 0xe000ed9c: return rnr == 12 ? rbar : 1;
    case 0xe000eda0: return rnr == 12 ? 0x50147fe5 : 0;
    case CTRL + 0xc:
        assert(!active && !closing && rbar == (CTRL | 1));
        return is("busy-before") || (is("busy-after") && commands == 1) ||
               (is("busy-stop") && verified);
    case CTRL + 4: return 1;
    }
    if ((at >= RAM && at < RAM + sizeof ram) || (at >= SHARED && at < SHARED + sizeof shared) ||
        (at >= NOR && at < NOR + sizeof nor)) {
        if (at == 0x230dffe4 && is("ipc")) return 0;
        return get(dsp_memory(at));
    }
    return 0;
}

void dsp_write(uint32_t at, uint32_t value)
{
    if (at >= NOR && at < NOR + sizeof nor) abort();
    if (at >= CTRL && at < CTRL_END) {
        stores++;
        live_stores += active;
        assert(!active && !closing && rbar == (CTRL | 1));
        if (at == CTRL) {
            assert(value == 0xab);
            if (verified) assert(repaired == stops);
            commands++;
        } else assert(at == CTRL + 4 && value == 0);
        return;
    }
    switch (at) {
    case 0x40080100: abort();            /* the AP board hook owns this, never BTH */
    case 0x40085044:
        assert((value >> 16) == 0xcafe);
        if (!is("domain")) psc = value & 0xffff;
        if (repaired > stops_ended && ++power_steps == 5) {
            assert((value & 0xffff) == 0x3ff);
            power_off++;
            power_steps = 0;
        }
        return;
    case 0x40080098: selector = value; return;
    case 0x400800b8: vector = value; return;
    case 0x400800cc:
        if (value == 0x200) {
            assert(stores == 2 && commands == 1 && rbar == (CTRL | 5) && reads >= 68);
            assert(enabled[94] && enabled[96] && !(reset & 0x100));
            assert(vector == 0x230dff07 && get(memory(0x230dff00)) == 0x230dffe0);
            assert(get(memory(0x230dff04)) == 0x28000011);
            starts++;
            release_us = us;
            offered = active = true;
            if (is("factory-changed")) nor[0x3ff004] ^= 1;
            if (is("misc-changed")) nor[0x3c0000] ^= 1;
            if (is("blank-stop")) memset(nor + 0x3bf000, 0xff, 0x41000);
            if (is("release-readback")) return;
        }
        reset &= ~value;
        return;
    case 0x400800c8:
        assert(value == 0x1200 || value == 0x1300);
        if (value == 0x1300) {
            assert(stops_touched == stops_ended);
            stops_touched++;
            closing = true;
        }
        reset |= is("stuck-reset") ? value & ~0x200 : value;
        return;
    case 0x40000098:
        assert(value == 0x10000 && flags_depth && (active || mute_peer));
        return;
    case 0x4000009c: tx = 0; return;
    case 0x50000138: rx = 0; return;
    case 0xe000ed98: rnr = value; return;
    }
    if ((at >= RAM && at < RAM + sizeof ram) || (at >= SHARED && at < SHARED + sizeof shared))
        put(memory(at), value);
}

void boot_bth_nor_open(bool open)
{
    if (open) assert(!active && !closing && (reset & 0x200));
    if (!open && !is("mpu-close")) wakes_closed++;
    if (!open && is("mpu-close")) return;
    rbar = CTRL | (open ? 1u : 5u);
    mpu_changes++;
}

bool board_ready_for_bth(void)
{
    ready_calls++;
    return !is("hook-false") && !is("honor-test-hooks");
}

/* What the board hands over: the factory's numbers, or the stock's default angles with the bias kept (Part 9C). */
static const float factory_values[6] = {96.5f, -70.25f, -61.0f, 0.5f, -0.25f, 0.125f};
static const float default_values[6] = {101.0f, -65.0f, -65.0f, 0.5f, -0.25f, 0.125f};

bool board_neck_calibration(float out[6])
{
    assert(!flags_depth && virtio && !sends[0]);     /* thread context, once, with the endpoint bound and before any send */
    calibrations++;
    bool factory = !is("calibration-default");
    memcpy(out, factory ? factory_values : default_values, sizeof factory_values);
    return factory;
}

void board_bth_stopped(void)
{
    assert(verified && !active && !closing && stops == repaired + 1);
    assert(codec_starts == codec_stops);
    repaired++;
}

void board_bth_stop_ended(bool powered_off)
{
    assert(!flags_depth && stops_ended + 1 == stops_touched);
    if (powered_off) {
        assert(verified && !closing && !active && psc == 0x3ff && power_off == stops_touched);
        assert(repaired == stops_touched);
    } else {
        assert(closing && !verified && (reset & 0x300) != 0x300 && psc != 0x3ff && !power_off);
        assert(repaired == stops_ended);
    }
    stops_ended++;
}

unsigned dsp_lock(void) { return flags_depth++; }
void dsp_unlock(unsigned past) { assert(flags_depth == past + 1); flags_depth = past; }
void dsp_barrier(void) { }
int dsp_priority(int priority) { assert(priority == 95); return 80; }
void dsp_priority_restore(int priority) { assert(priority == 80); }
void dsp_irq_disable(unsigned line) { assert(line == 94 || line == 96); enabled[line] = false; }
void dsp_irq_detach(unsigned line)
{
    dsp_irq_disable(line);
    if (line == 96 && late && irq[line]) {
        unsigned before = queued;
        irq[line]();                     /* doorbell racing the fence */
        assert(queued == before);
    }
    irq[line] = NULL;
}

void io_nvic_attach(unsigned line, void (*handler)(void))
{
    assert(line == 94 || line == 96);
    irq[line] = handler;
    enabled[line] = true;
}

void input_status(struct input_status *out) { memset(out, 0, sizeof *out); out->folded = folded; }
void input_head_event(bool up) { assert(!flags_depth); if (up) head_up++; else head_down++; }  /* never under the lock */
uint32_t boot_time_ms(void) { return us / 1000; }
uint64_t boot_time_us(void) { return us; }
unsigned boot_trial_left(void) { return us / 1000000 < 300 ? 300 - us / 1000000 : 0; }
const struct boot_record *boot_now(void) { return &boot; }

void boot_write(const char *line)
{
    log_bytes += strlen(line);
    fputs(line, stdout);
    if (is("read-refused") && strstr(line, "step=2 result=ok")) rbar = CTRL | 1;
    if (is("crc-refused") && strstr(line, "step=4 result=ok")) rbar = CTRL | 1;
    if (is("open-release") && strstr(line, "step=6 result=ok")) rbar = CTRL | 1;
}

uint32_t crc32part(const uint8_t *src, size_t size, uint32_t crc)
{
    while (size--) {
        crc ^= *src++;
        for (unsigned bits = 0; bits < 8; bits++) crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320 : 0);
    }
    return crc;
}

uint32_t dsp_crc32(const void *src, size_t size) { return ~crc32part(src, size, UINT32_MAX); }
void dsp_log(const char *format, ...) { (void)format; }
int dsp_link_error(void) { return 0; }
uint32_t dsp_fifo_ram(uint32_t at, uint32_t size) { (void)at; (void)size; return 0; }

void smf_ics_prepare(void)
{
    uint8_t *ics = shared + ICS;
    put(ics, 0xbe5be5be);
    put(ics + 4, 0xab8);
    put(ics + 0xab0, 0xab8);
    put(ics + 0xab4, 0xbe5be5be);
    ics[0xf] = 2;
}
void smf_ics_bth_stopped(void) { assert(verified); shared[ICS + 0xf] &= ~0x40; }

void *bth_host_private_ring(unsigned i);
int bth_host_link_notify(uint32_t id);
int bth_host_announce(const char *name);
int bth_host_receive(unsigned channel, const uint8_t *data, size_t size);
int bth_host_wake(void);
bool bth_host_service(void);

static const char *const names[] = {
    "NECK_MONITOR_RPMSG_EPT_NAME", "\"rayneo-rpmsg-ept\"", "\"rn-sns-ap2bth-ept\""
};

static void publish(void)
{
    uint8_t *table = shared + RSC;
    assert(get(shared + 0x110) == 1 && get(table + 0x78) == WIRE_TX);
    assert(get(table + 0x8c) == 1024 && get(table + 0x90) == 0);
    assert(get(ram + 0xdffe4) == 0x23c06808 && get(shared + 0x6808 + 8) == 0x23c0676c);
    assert(get(shared + 0x676c + 4) == 0 && get(shared + 0x676c + 8) == 0xffffff10);
    shared[0x6808] = 1;
    put(table + 0x64, is("bad-da") ? NOR : WIRE_RX);
    put(table + 0x68, 8);
    put(table + 0x6c, is("bad-count") ? 8 : 16);
    put(table + 0x70, 2);
    put(table + 0x74, UINT32_MAX);
    put(table + 0x84, 3);
    put(table + 0x90, 1024);
    uint8_t *ctl = memory(PEER_CONTROL);
    put16(ctl + 6, 8);
    put(ctl + 8, PEER_LIST);
    put(ram + 0xdffe0, PEER_CONTROL);
    assert(get(shared + ICS) == 0xbe5be5be);
    if (!is("no-ready")) shared[ICS + 0xf] |= 0x40;
    geometry = true;
}

static void ring(unsigned token)
{
    uint8_t *ctl = memory(PEER_CONTROL);
    uint16_t producer = get16(ctl + 2);
    put(memory(PEER_LIST) + 12 * producer + 8, token);
    put16(ctl + 2, (producer + 1) % 8);
    rx = 0x10000;
    if (enabled[96]) irq[96]();
}

int bth_host_rptun_start(void)
{
    assert(!flags_depth);
    if (is("rptun")) return -ENOMEM;
    assert(!virtio && !ids);
    ids = 13;
    next_avail = RING;
    consumed = device_taken = device_used = 0;
    uint8_t *local = bth_host_private_ring(0);
    for (unsigned i = 0; i < RING; i++) {
        uint64_t pointer = (uintptr_t)(local + POOL + i * BUFFER);
        memcpy(local + i * 16, &pointer, 8);
        put(local + i * 16 + 8, BUFFER);
        put(local + i * 16 + 12, 2);
        put16(local + AVAIL + 4 + 2 * i, i);
    }
    put16(local + AVAIL + 2, next_avail);
    assert(!bth_host_link_notify(2));
    virtio = true;
    return 0;
}

static bool post(unsigned dest, const void *body, unsigned size, bool corrupt)
{
    uint8_t *wire = memory(WIRE_RX);
    if (get16(wire + AVAIL + 2) == device_taken) return false;
    unsigned i = get16(wire + AVAIL + 4 + 2 * (device_taken++ % RING));
    assert(i < RING && get(wire + 16 * i + 8) == BUFFER);
    uint8_t *buffer = memory(get(wire + 16 * i));
    put(buffer + 4, dest);
    put(buffer + 12, size);
    memcpy(buffer + 16, body, size);
    uint8_t *used = wire + USED + 4 + 8 * (device_used % RING);
    put(used, i);
    put(used + 4, corrupt && is("ring-length") ? 1025 : size + 16);
    if (corrupt && is("ring-address")) put(wire + 16 * i, 0x20200000);
    if (corrupt && is("ring-rpmsg")) put(buffer + 12, size + 1);
    put16(wire + USED + 2, ++device_used);
    ring(0xffffff02);
    return true;
}

static void ns(const char *name, bool corrupt)
{
    uint8_t bytes[40] = {0};
    assert(strlen(name) < 32);
    memcpy(bytes, name, strlen(name));
    put(bytes + 32, 0x44);
    assert(post(53, bytes, sizeof bytes, corrupt));
}

void bth_host_rptun_notify(uint32_t id) { assert(!flags_depth && id == 2 && virtio); queued++; }
bool bth_host_rptun_resting(void) { return !queued && !is("fence-timeout"); }
void bth_host_rptun_stop(void)
{
    assert(!flags_depth && !queued);
    virtio = false;
}
void bth_host_rptun_release_ids(void) { assert(!virtio && ids == 13); ids = 0; }
void bth_host_timer(void (*due)(void), unsigned ticks) { timer = due; timer_at = us + 1000 * ticks; }

static void consume(void)
{
    if (!queued || is("fence-timeout")) return;
    uint8_t *local = bth_host_private_ring(0);
    uint16_t end = get16(local + USED + 2);
    in_rptun = true;
    while (consumed != end) {
        uint8_t *used = local + USED + 4 + 8 * (consumed++ % RING);
        unsigned id = get(used), size = get(used + 4);
        assert(id < RING && size >= 16 && size <= BUFFER);
        uint64_t pointer;
        memcpy(&pointer, local + 16 * id, 8);
        uint8_t *buffer = (void *)(uintptr_t)pointer;
        unsigned dest = get(buffer + 4), length = get16(buffer + 12);
        assert(length + 16 <= size);
        if (!bth_link_live()) dropped++;
        else if (dest == 53) {
            assert(length == 40);
            int channel = bth_host_announce((const char *)(buffer + 16));
            if (channel >= 0) dispatched++;
            else assert(channel == -ENOENT);
        } else if (dest == 63 || dest == 64) {
            bth_host_kws_receive(dest - 63, buffer + 16, length);
            dispatched++;
        } else {
            assert(dest >= 60 && dest <= 62);
            bth_host_receive(dest - 60, buffer + 16, length);
            dispatched++;
        }
        put16(local + AVAIL + 4 + 2 * (next_avail++ % RING), id);
    }
    put16(local + AVAIL + 2, next_avail);
    queued = 0;
    if (kws_listening && bth_link_live() && enabled[96]) assert(!bth_host_link_notify(2));
    in_rptun = false;
}

int bth_host_send(unsigned channel, const uint8_t *data, size_t size)
{
    assert(!flags_depth && channel < 3);
    unsigned nth = sends[channel]++;
    assert(nth == 0 || (channel == 0 && nth == 1));
    switch (channel) {
    case 0:
        if (!nth) {                     /* command 0x20: 8 + 0x18 bytes on the wire, six f32 in the stock's order */
            assert(calibrations == 1 && size == 32 && get(data) == 0x20 && get(data + 4) == 0x18);
            assert(!memcmp(data + 8, is("calibration-default") ? default_values : factory_values, 24));
            rsp_calibration = !is("calibration-silent");
            if (is("calibration-error")) return -ENOMEM;
            break;
        }
        assert(!is("calibration-error"));     /* no Start after a calibration that could not be sent */
        assert(size == 8 && !get(data) && !get(data + 4));
        rsp_neck = !is("no-neck-ack");
        ack_at = us + (is("late-neck-ack") ? 5000000 : 0);
        if (is("send-error")) return -ENOMEM;
        break;
    case 1:
        assert(size == 16 && !get(data) && get(data + 4) == 3 && !get(data + 8) && !get(data + 12) && folded);
        break;
    case 2:
        assert(size == 0x88 && get(data) == 0x14);
        for (unsigned i = 1; i < size; i++) assert(data[i] == 0);
        rsp_sensor = !is("no-sensor");
        break;
    }
    return (int)size;
}

bool bth_host_kws_enabled(void) { return !strncmp(test, "kws-", 4); }

int bth_host_kws_listen(void)
{
    assert(!flags_depth && !in_rptun && offered);
    assert(kws_listening == false);
    kws_listening = true;
    if (is("kws-no-bind")) return 0;
    if (!is("kws-no-smf")) assert(!bth_host_kws_announce("smf_m55c0_m33c0", 0x44));
    if (!is("kws-no-vad")) assert(!bth_host_kws_announce("\"rn-vadctrl-ap2bth-ept\"", 0x45));
    assert(bth_host_kws_announce("rn-vadctrl-ap2bth-ept", 0x46) == -ENOENT);
    return 0;
}

bool bt_factory_classic(uint8_t address[6])
{
    assert(!flags_depth && !in_rptun);
    memcpy(address, factory_address, 6);
    return !is("kws-missing-identity");
}

static void capture_get(void)
{
    if (!codec_users++) codec_opened++;
}

static void capture_put(void)
{
    assert(codec_users);
    if (!--codec_users) codec_closed++;
}

int audio_codec_dsp_start(void)
{
    assert(!flags_depth && !in_rptun && active);
    capture_get();
    return 0;
}

void audio_codec_dsp_stop(void)
{
    assert(!flags_depth && !in_rptun);
    capture_put();
}

static int hifi4_bind(void *arg, const char *name, uint32_t dest)
{
    (void)arg;
    assert(!strcmp(name, "smf_m55c0_hifi4") && dest == 0x54);
    return 0;
}

static int hifi4_send(void *arg, const uint8_t *data, size_t size)
{
    (void)arg;
    assert(!flags_depth && !in_rptun);
    if (size == 5) {
        assert(!data[0] && get(data + 1) == SHARED + ICS);
        return (int)size;
    }
    bool start = get16(data) == 0x1090;
    assert((start || get16(data) == 0x1092) && (get16(data + 2) >> 12) == 4 && data[5] == 0x1c);
    uint8_t device[24] = {0xf3, 0x40, 24, 0x10, 1, 0, start, 0};
    if (start) {
        put(device + 8, 16000);
        device[12] = 16;
        device[13] = 5;
        put(device + 16, 0x3d000);
    }
    assert(!smf_receive(device, sizeof device));
    const uint8_t reply[8] = {data[0] + 1, 0x40, 8, 0x10, data[4], 0x1c, data[6], 0x20};
    assert(!smf_receive(reply, sizeof reply));
    return (int)size;
}

static void main_capture(bool start)
{
    if (start) {
        smf_capture_begin();
        assert(!smf_stream_start(SMF_STEREO, "upalgop=[opOther0=#0x39d85544]"));
    } else assert(!smf_stream_stop(SMF_STEREO));
    assert(!smf_stream_wait() && !smf_codec_wait(start));
    if (!start) smf_capture_end();
}

int audio_codec2_start(uint32_t rate, unsigned bits, unsigned channels, uint32_t map)
{
    assert(!flags_depth && !in_rptun && active && codec_starts == codec_stops);
    assert(rate == 16000 && bits == 16 && channels == 2 && map == 0x30000);
    if (is("kws-refuse")) return -ENOSYS;
    codec_starts++;
    capture_get();
    return 0;
}

void audio_codec2_stop(void)
{
    assert(!flags_depth && !in_rptun && active && codec_starts == codec_stops + 1);
    codec_stops++;
    capture_put();
}

int bth_host_kws_send(unsigned channel, const uint8_t *data, size_t size)
{
    assert(!flags_depth && !in_rptun && active);
    if (channel == 0) {
        if (!kws_add && size == 5) {
            assert(!data[0] && get(data + 1) == SHARED + ICS);
        } else if (get16(data) == 0x1090) {
            assert(!kws_add && switches == 1 && size == 32);
            assert(get16(data + 2) == 0x6020 && data[4] && data[5] == 0x18 && data[6] == 1 && !data[7]);
            assert(!memcmp(data + 8, (uint8_t[16]){0}, 16));
            assert(!memcmp(data + 24, "vad\0\0\0\0", 8));
            memcpy(add_header, data, 8);
            kws_add = true;
        } else {
            assert(kws_add && !kws_remove && switches == 1 && size == 16);
            assert(get16(data) == 0x1092 && get16(data + 2) == 0x6010);
            assert(data[4] && data[4] != add_header[4] && data[5] == 0x18 && data[6] == add_header[6] && !data[7]);
            assert(!memcmp(data + 8, "vad\0\0\0\0", 8));
            memcpy(remove_header, data, 8);
            kws_remove = true;
            if (is("kws-disarm-send")) return -ENOMEM;
        }
        return (int)size;
    }

    assert(channel == 1 && size == 0x108);
    if (get16(data) == 3) {
        static const uint8_t order[] = {3, 2, 4};
        assert(switches < sizeof order && data[8] == order[switches] && get(data + 4) == 1);
        assert(!switches || kws_remove);
        for (unsigned i = 9; i < size; i++) assert(!data[i]);
        switches++;
    } else {
        assert(!is("kws-late") && !is("kws-link-fault"));
        assert(get16(data) == 2 && get(data + 4) == 0xb0);
        if (is("kws-missing-identity")) assert(get16(data + 2) == ENODATA);
        else {
            assert(!get16(data + 2));
            assert(!memcmp(data + 8, reference_answers[is("kws-repeat") && answers != 0], 176));
        }
        for (unsigned i = 184; i < size; i++) assert(!data[i]);
        answer_attempts++;
        if (is("kws-auth-send") || (is("kws-late-challenge-send") && answer_attempts == 2)) return -ENOMEM;
        if (is("kws-late-send")) us += 1000000;
        answers++;
    }
    return (int)size;
}

static void device(unsigned action)
{
    uint8_t packet[24] = {0xf3, 0x60, 24, 0x10, 1, 2, action, 0};
    if (action) {
        put(packet + 8, is("kws-bad-codec") ? 8000 : 16000);
        packet[12] = 16;
        packet[13] = 2;
        put(packet + 16, 0x30000);
    }
    if (action && (is("kws-bad-route") || is("kws-protocol-logs"))) packet[1] = 0x40;
    if (action && is("kws-bad-length")) packet[2]--;
    if (action && is("kws-bad-device")) packet[5] = 0;
    if (action && is("kws-bad-action")) packet[6] = 2;
    assert(post(63, packet, sizeof packet, false));
}

static void completion(uint8_t command, const uint8_t *header)
{
    unsigned size = command == 0x93 ? 16 : is("kws-bad-add-reply-size") ? 8 : 32;
    uint8_t reply[32] = {command, 0x60, size, 0x10, header[4], header[5], header[6], 0x20};
    if (size >= 16) memcpy(reply + size - 8, "vad\0\0\0\0", 8);
    if (is("kws-stale-reply") && command == 0x91) reply[4]--;
    if (command == 0x91 && refuse_add()) reply[7] = 0;
    assert(post(63, reply, size, false));
}

static void challenge(unsigned command, unsigned vector)
{
    uint8_t packet[0x108] = {command, [4] = is("kws-bad-used") ? 5 : 4};
    put(packet + 8, reference_nonces[vector]);
    assert(post(64, packet, is("kws-short") ? 12 : sizeof packet, false));
}

static void kws_traffic(void)
{
    if (!enabled[96] || !kws_add) return;
    if (!sent_challenge && !is("kws-refuse")) {
        challenge(is("kws-unknown") ? 7 : 1, 0);
        sent_challenge = true;
        if (is("kws-repeat")) challenge(1, 1);
    }
    if (!sent_codec) {
        device(1);
        if (is("kws-duplicate-device")) device(1);
        sent_codec = true;
    }
    if (answers && !sent_add_reply && !is("kws-timeout-open")) {
        completion(0x91, add_header);
        sent_add_reply = true;
    }
    if (sent_add_reply && !sent_status && (is("kws-auth-status") || is("kws-auth-zero"))) {
        uint8_t status[0x108] = {4, [4] = 4, [8] = is("kws-auth-status")};
        assert(post(64, status, sizeof status, false));
        sent_status = true;
    }
    if (kws_remove && !sent_remove_reply && !is("kws-timeout-stop") && !is("kws-disarm-timeout")) {
        if (refuse_add()) {
            const uint8_t unrelated[] = {0x82, 0x60, 8, 0x10, 2, 0x18, 0, 0};
            assert(post(63, unrelated, sizeof unrelated, false));
        }
        device(0);
        completion(0x93, remove_header);
        sent_remove_reply = true;
    }
}

static void kws_event(uint32_t value)
{
    uint8_t notify[0x88] = {0xff, 0x60, 0x88, 0x10, 2, 0x18, 0x10, 0, 1, 0, 4};
    if (is("kws-bad-event") || is("kws-protocol-logs")) notify[6] = 0x11;
    if (is("kws-bad-event-route")) notify[1] = 0x40;
    if (is("kws-bad-event-stream")) notify[5] = 0x62;
    if (is("kws-bad-event-size")) notify[10] = 8;
    put(notify + 12, value);
    assert(post(63, notify, sizeof notify, false));
}

void io_sleep_ms(uint32_t ms);
static void head(unsigned command);

static void kws_overflow(void)
{
    sent_challenge = sent_codec = true;
    if (is("kws-control-full")) {
        for (unsigned i = 0; i < 9; i++) {
            device(1);
            if (i % 4 == 3) io_sleep_ms(1);
        }
    } else {
        for (unsigned i = 0; i < 17; i++) {
            challenge(1, 0);
            if (i % 4 == 3) io_sleep_ms(1);
        }
    }
    io_sleep_ms(1);
}

static bool kws_refused(void)
{
    char json[1632];
    assert(bth_report(json, sizeof json) > 0);
    return strstr(json, "\"kws\":{\"state\":\"refused\"") != NULL;
}

static void traffic_after_refusal(void)
{
    assert(active && !verified && enabled[94] && enabled[96] && !bth_link_error());
    assert(kws_add == kws_remove && switches == (kws_add ? 3u : 0u));
    assert(codec_starts == codec_stops && !codec_users);
    unsigned tries = answer_attempts, started = codec_starts;
    if (is("kws-late-packets")) {
        device(1);
        kws_event(8);
        challenge(7, 0);
    }
    if (is("kws-missing-identity") || is("kws-late-challenge") || is("kws-late-challenge-send"))
        challenge(1, 0);
    head(0x17);
    head(0x18);
    const uint8_t hall[16] = {[4] = 4};
    const uint8_t sensor[0x88] = {0x15, 0, 0, 0, 4, 0, 0, 0, 3};
    assert(post(61, hall, sizeof hall, false));
    assert(post(62, sensor, sizeof sensor, false));
    folded = true;
    io_sleep_ms(20);
    assert(bth_host_service() && bth_host_service() && active && kws_refused());
    assert(answer_attempts == tries + (is("kws-late-challenge") || is("kws-late-challenge-send")));
    assert(head_up == 1 && head_down == 1 && sends[1] == 1 && codec_starts == started);
    puts("kws model first rung still up");
}

static void second_rung(void)
{
    bool capture_first = is("kws-capture-first") || is("kws-capture-at-stop");
    if (capture_first) main_capture(true);
    assert(bth_host_service() && active);
    if (is("kws-auth-full") || is("kws-control-full")) kws_overflow();
    if (is("kws-protocol-logs")) {
        sent_challenge = sent_codec = true;
        for (unsigned i = 0; i < 5; i++) {
            device(1);
            kws_event(8);
            challenge(7, 0);
            io_sleep_ms(1);
        }
    }
    if (is("kws-link-fault")) {
        io_sleep_ms(20);
        ring(0xffffff40);
    }
    if (is("kws-late")) {
        io_sleep_ms(20);
        us += 1000000;
    }
    for (unsigned i = 0; i < 760 && active; i++) {
        io_sleep_ms(20);
        if (!bth_host_service()) {
            assert(verified && !active && codec_starts == codec_stops);
            assert(is("kws-auth-send") || is("kws-disarm-timeout") || is("kws-disarm-send") || is("kws-link-fault"));
            return;
        }
        if (kws_refused()) break;
        if (sent_add_reply && codec_starts && !is("kws-stale-reply")) break;
    }
    if (!kws_refused()) {
        assert(active && codec_starts == 1 && !codec_stops && answers == (is("kws-repeat") ? 2u : 1u));
        if (is("kws-capture-first")) {
            assert(codec_users == 2 && codec_opened == 1);
            main_capture(false);
            assert(codec_users == 1 && !codec_closed);
        }
        if (is("kws-bth-first")) {
            assert(codec_users == 1 && codec_opened == 1);
            main_capture(true);
            assert(codec_users == 2 && codec_opened == 1);
            main_capture(false);
            assert(codec_users == 1 && !codec_closed);
        }
        if (is("kws-stream-ended")) device(0);
        else if (is("kws-burst") || is("kws-event-full")) {
            bool unique = is("kws-event-full");
            for (unsigned i = 0; i < (unique ? 49 : 40); i++) {
                const uint32_t values[] = {6, 8, 9, 65536};
                kws_event(unique ? i : values[i % 4]);
                if (i % 10 == 9) io_sleep_ms(1);
            }
        } else kws_event(8);
        io_sleep_ms(1);
        assert(bth_host_service());
    }
    if (kws_refused()) traffic_after_refusal();
    assert(!bth_stop() && verified && !active);
    if (is("kws-capture-at-stop")) {
        assert(codec_users == 1 && !codec_closed);
        main_capture(false);
    }
    assert(!codec_users && codec_closed == codec_opened);
    printf("kws model switches=%u answers=%u codec=%u/%u gate=%u/%u\n",
           switches, answers, codec_starts, codec_stops, codec_opened, codec_closed);
}

void io_sleep_ms(uint32_t ms)
{
    assert(!flags_depth);
    us += ms * 1000;
    if (active && !mute_peer && !geometry && !is("no-geometry")) publish();
    if (virtio && !mute_peer && !announced) {
        if (!is("no-neck")) ns(names[0], false);
        ns(names[1], false);
        ns(names[2], false);
        ns("unknown-endpoint", false);
        const uint8_t hall[16] = {[4] = 4};
        assert(post(61, hall, sizeof hall, false));
        announced = true;
    }
    if (virtio && rsp_calibration) {
        uint8_t answer[8] = {0x21};
        answer[2] = is("calibration-status") ? 1 : 0;
        assert(post(60, answer, sizeof answer, false));
        rsp_calibration = false;
    }
    if (virtio && rsp_neck && us >= ack_at) {
        uint8_t ack[8] = {1};
        ack[2] = is("neck-status") ? 1 : 0;
        assert(post(60, ack, sizeof ack, false));
        rsp_neck = false;
    }
    if (virtio && rsp_sensor) {
        uint8_t type[0x88] = {0x15, 0, 0, 0, 4, 0, 0, 0, 2};
        if (is("bad-sensor")) type[8] = 4;
        assert(post(62, type, sizeof type, false));
        rsp_sensor = false;
    }
    if (kws_listening) kws_traffic();
    consume();
    if (end_request) {
        end_request = false;
        assert(!bth_host_service());
    }
    if (timer && us >= timer_at) {
        void (*due)(void) = timer;
        timer = NULL;
        due();
    }
}

static void head(unsigned command)
{
    uint8_t packet[32] = {command, 0, 0, 0, 24};
    put(packet + 8, 123456);
    put(packet + 16, 0x41900000);
    put(packet + 20, 0xc1740000);
    assert(post(60, packet, sizeof packet, false));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    test = argv[1];
    for (unsigned i = 0; i < sizeof factory_licence; i++) factory_licence[i] = i;
    memset(nor, 0xff, sizeof nor);
    put(nor, is("boot-gate") ? 0 : 0xbe57ec1c);
    put(nor + 0x3ff000, is("factory-gate") ? 0 : 0x2ba80);
    put(nor + 0x3bf000, 0x12345678);
    if (is("order")) bth_dsp_starting();
    if (is("cpu-running")) reset = 0;
    if (is("kws-capture-first") || is("kws-bth-first") || is("kws-capture-at-stop")) {
        assert(!smf_prepare());
        assert(!smf_announce("smf_m55c0_hifi4", 0x54, hifi4_bind, hifi4_send, NULL));
    }
    bth_start();
    unsigned begins = starts;
    bth_start();
    assert(starts == begins);
    if (bth_link_live() && begins) {
        unsigned before = dispatched;
        if (bth_host_kws_enabled()) {
            second_rung();
        } else if (is("panic")) {
            ring(0xffffff40);
            assert(!enabled[94] && !enabled[96] && !bth_host_service());
        } else if (is("wake-running")) {
            unsigned changes = mpu_changes;
            assert(bth_host_wake() == -EPERM && mpu_changes == changes && stores == 2);
        } else if (is("late-stop")) {
            late = mute_peer = true;
            ns(names[0], false);
            assert(queued);
            assert(!bth_stop() && dropped == 1 && !ids);
        } else if (is("ring-changes")) {
            ns(names[0], false);
            uint8_t *wire = memory(WIRE_RX);
            unsigned used = (device_used - 1) % RING;
            unsigned id = get(wire + USED + 4 + 8 * used);
            put(memory(get(wire + 16 * id)) + 12, UINT32_MAX);
            put(wire + USED + 4 + 8 * used, UINT32_MAX);
            io_sleep_ms(1);
            assert(dispatched == before + 1);
        } else if (!strncmp(test, "ring-", 5)) {
            if (is("ring-id")) {
                uint8_t *wire = memory(WIRE_TX);
                put(wire + USED + 4, RING);  /* no descriptor at this ID, even if its claimed size is zero */
                put16(wire + USED + 2, 1);
                ring(0xffffff02);
            } else if (is("ring-rpmsg")) {
                const uint8_t message[8] = {1};
                assert(post(60, message, sizeof message, true));
            } else ns(names[0], true);
            assert(!enabled[94] && !enabled[96] && !queued && dispatched == before);
            assert(!bth_host_service());
        } else if (is("rx-burst")) {
            for (unsigned i = 0; i < 40; i++) {
                head(i % 2 ? 0x18 : 0x17);
                io_sleep_ms(1);
            }
            assert(dispatched == before + 40 && head_up == 20 && head_down == 20);
        } else if (is("phone-stop")) {
            end_request = true;
            assert(!bth_end_trial() && !bth_link_live() && !active && repaired == 1);
        } else if (is("phone-stop-timeout")) {
            uint32_t at = us;
            assert(bth_end_trial() == -ETIMEDOUT && us - at == 1500000 && active && commands == 1);
        } else if (is("scheduled")) {
            us = 292000000u;
            assert(!bth_host_service());
        } else if (is("ok") || !strncmp(test, "calibration-", 12) || (FORCED > 0 && is("hook-false"))) {
            assert(!sends[1]);
            head(0x17);
            head(0x18);
            io_sleep_ms(1);
            assert(head_up == 1 && head_down == 1 && dispatched == before + 2);
            folded = true;
            assert(bth_host_service() && sends[1] == 1);
        }
    }
    bth_stop();
    assert(stops_touched == stops_ended);
    if (!is("stuck-reset") && !is("fence-timeout")) assert(!virtio && !ids);
    if (starts && !is("stuck-reset")) assert(stops == 1 && repaired == 1 && power_off == 1);
    if (is("stuck-reset")) assert(starts == 1 && !stops && !repaired && commands == 1 && active);
    if (is("blank-stop")) assert(commands == 2);
    assert(!live_reads && !live_stores);
    char json[1632];
    int length = bth_report(json, sizeof json);
    assert(length > 0 && (size_t)length < sizeof json);
    puts(json);
    printf("PASS: %s start=%u verified=%u wake=%u reads=%u stores=%u live=%u/%u hook=%u log=%u ms=%u closed=%u\n",
           test, starts, stops, commands, reads, stores, live_reads, live_stores,
           ready_calls, log_bytes, boot_time_ms(), wakes_closed);
}
