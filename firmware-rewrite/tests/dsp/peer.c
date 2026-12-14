/* Independent little-endian BES mailbox and DSP publication from Part 1.
 * OpenAMP itself runs only in the target build. Model its board callbacks
 * here so the real physical channel, SMF and ladder run on the host.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#if BSP_DSP_TRIAL
#include <pthread.h>
#include "rayneo_link.h"
#endif

#include "boot.h"
#include "audio.h"
#include "audio_dsp.h"
#include "audio_opus.h"
#include "audio_stream.h"
#include "bt.h"
#include "dsp.h"
#include "dsp_identity.h"
#include "dsp_link.h"
#include "dsp_port.h"
#include "dsp_windows.h"
#include "input.h"
#include "sleep.h"
#include "smf.h"
#include "sysfreq.h"

static const char *scenario;
static uint32_t us, regs[0x85200 / 4], slow_count;
static void (*irq[128])(void);
static __attribute__((aligned(256))) uint8_t nor[0x400000], ram[0x400000];
static __attribute__((aligned(8))) uint8_t ics[0x1000], tunnel[0x330], script[0x10000], guards[3][32];
static uint8_t *peer_tcm, *ap_tcm, *slot;
static bool ap_tcm_open;
static const void *ap_objects[3];
static bool copied, kicked, virtio, announced, ready, received, stopped, after_reset, cpu_running;
static unsigned bus_objects, alone_count, notices, slices, consumed, ap_tokens;
static void (*saved_rx)(void);
static uint32_t doorbell;
static uint8_t sleep_request, sleep_companion;
static bool parked, servicing_sleep_irq, stop_wake, wake_granted, resume_before_grant, resumed_early;
static unsigned sleep_irqs, wake_irqs, last_sleep_boot, sleep_clears, wake_reads;
static uint32_t wake_at, fast_ticks, sleep_word, stale_word;
static unsigned stale_clears, stale_starts;
static bool blocked_iomux;
static bool arm_pending, stop_no_tcm, arm_during_access, sleep_on_ack, sleep_on_kick;
static bool sleep_before_open, sleep_before_clear, sleep_before_seed;
static bool rx_cleared, refill_on_notify, refill_on_ack;
static bool bootstrap_only;
static unsigned tcm_accesses, rx_acks, armed_after_section;
static uint32_t pending_sleep_status;
static bool nvic_pending[128];
static void (*sleep_vectors[128])(void);

enum { REG_BASE = 0x40000000, FORCE_RESET = 0x400800c8, PEER_CTRL = 0x20882920, PEER_LIST = 0x20882940 };
enum { DB_SET = 0x40000090, DB_CLEAR = 0x40000094 };
enum { SLEEP_CMU = 0x1e0 / 4, GRANT_CMU = 0x194 / 4, DSP_SLEEP_BITS = 0x920492 };
/* The FIFO is handed out from the HiFi4's PSRAM, here by its cached address (dsp_windows.h); ring 0 lies in the DSP's
 * local DRAM, or in its PSRAM for the case that puts a FIFO reply on top of it. */
enum { FIFO_BUS = 0x1bf80000, FIFO_BYTES = 0x2400, AUTH_BYTES = 176,
       WIRE_DRAM = 0x20886000, WIRE_PSRAM = 0x1bf00000, USED = 152, RX_BUFFER = 224, RX_SIZE = 256 };
const uint8_t dsp_wakeup_library[DSP_WAKEUP_SIZE] = {0x57, 0xbe, 6, 5, 1};
const uint8_t dsp_up_library[DSP_UP_SIZE] = {0x57, 0xbe, 6, 5, 2};
static uint8_t libraries[0x100000], licence[128], expected[16][AUTH_BYTES];
static uint8_t up_mode;
static const uint8_t classic[6] = {0x1a, 0xbc, 0x23, 0x4d, 0x5e, 0x6f};
static bool source, codec, sink, allocated, phone_open, alone_open, pcm;
static unsigned boots, source_id, channels, mode_changes, alone_channels, period, frame_bytes;
static const char *runtime_fault;
static uint8_t stereo_packet[240];
static FILE *messages;
static unsigned cycles, removed, freed, frames, phone_dsp, phone_alone, get_calls;
static uint32_t due, produced, frame_stamp;
static uint8_t *fifo = ram + (FIFO_BUS - 0x1bc00000);
static uint32_t fifo_bus = FIFO_BUS;       /* dram-fifo: a pool in the DSP's local RAM, off every link region */
static bool direct_capture;

static bool is(const char *name) { return !strcmp(scenario, name); }
#if BSP_DSP_TRIAL
static bool serve_case, serve_phone_running, serve_on_phone, serve_release_verified;
static unsigned serve_smf_count, serve_codec_start_due, serve_codec_stop_due;
static unsigned serve_release_ms, serve_alone_starts, serve_last_packet, serve_closed;
static uint8_t serve_fixtures[610][AUDIO_DSP_OPUS_BYTES];
static uint32_t serve_ends[610], unread_start, unread_end;
static bool serve_around;
static void serve_phone_tick(void);
static void serve_phone_sleep(unsigned ms);

static bool follow, follow_low, follow_mode_set;
static unsigned follow_asked, follow_first, follow_packet_ms, follow_sequence;
static unsigned follow_stereo_ms, follow_mono_packets, follow_wake_packets, follow_closes, follow_options;
static unsigned follow_open_number, follow_events, follow_attach_cycle;
static bool follow_waiting, follow_late_closed, follow_late_mono;
static enum audio_source follow_source;
static enum audio_pickup follow_pickup;
static unsigned follow_stop_began, follow_abandoned_ms;
static const char follow_mono[] = "{\"rc\":1,\"flags\":1}";
static const char follow_close[] = "{\"rc\":2}";
static const char follow_stereo_0[] = "{\"rc\":1,\"ch\":2,\"pickup\":\"around\",\"fast\":0,\"lag\":500,\"rate\":0}";
static const char follow_stereo_1[] = "{\"rc\":1,\"ch\":2,\"pickup\":\"around\",\"fast\":0,\"lag\":500,\"rate\":1}";
static const char follow_stereo[] = "{\"rc\":1,\"ch\":2,\"pickup\":\"around\",\"fast\":0,\"lag\":500,\"rate\":2}";
static const char follow_ahead[] = "{\"rc\":1,\"ch\":2,\"pickup\":\"ahead\",\"fast\":0,\"lag\":500,\"rate\":2}";
static unsigned follow_rate, follow_stereo_packets, follow_stereo_forms;
static unsigned follow_pause_until, follow_before_pause, follow_pending;
static unsigned follow_queue_next, follow_queue_last;
static unsigned follow_alone_read_ms, follow_alone_packet_ms, follow_alone_waits;
static bool follow_pause_checked;
static bool follow_capture_after;

/* Stereo TOC, count and padding length. The 20 ms payload comes from the
 * existing encoder fixture; longer packets exercise framing, not decoding. */
static const struct { uint8_t toc, count, padding; } stereo_formats[][3] = {
    {{0xbc, 0, 0}},                                  /* 20 ms, image 216 */
    {{0x57, 0x41, 4}, {0x57, 0x01, 0}, {0x54, 0, 0}}, /* 40 ms, not measured */
    {{0x5f, 0x41, 4}, {0x5f, 0x01, 0}, {0x5c, 0, 0}}, /* 60 ms, measured */
    {{0xbf, 0x43, 3}},                               /* 60 ms, three 20 ms CELT frames */
};
static const unsigned stereo_mix[] = {0, 0, 1, 0, 2, 0, 0, 1, 0, 0, 2, 0};
static struct {
    unsigned due;
    uint8_t request[8];
} follow_ack;

static void follow_queue_late(void);

static bool follow_abandoned_case(void)
{
    return is("serve-switch-abandoned") || is("serve-switch-abandoned-race");
}

static bool follow_queue_case(void)
{
    return is("serve-rate-0") || is("serve-rate-1") || is("serve-rate-queue");
}

static bool follow_takeover_case(void)
{
    return is("serve-rate-takeover") || is("serve-rate-takeover-0");
}

static bool recorder_opus(const char *options, unsigned *bitrate, unsigned *dms)
{
    unsigned fmt_channels, enc_channels = 0, head;
    char canonical[128];
    if (channels == 1) {
        static const char fmt[] = "fmt=[rate=#16000,ch=#%u,bits=#16,width=#2],enc=[keys=opus,br=#%u,dms=#%u,haveHead=#%u]";
        if (sscanf(options, fmt, &fmt_channels, bitrate, dms, &head) != 4) return false;
        snprintf(canonical, sizeof canonical, fmt, 1u, 32000u, 600u, 0u);
        return !strcmp(options, canonical);
    }
    static const char fmt[] = "fmt=[rate=#16000,ch=#%u,bits=#16,width=#2],enc=[keys=opus,br=#%u,dms=#%u,ch=#%u,haveHead=#%u,application=#2048]";
    if (sscanf(options, fmt, &fmt_channels, bitrate, dms, &enc_channels, &head) != 5) return false;
    snprintf(canonical, sizeof canonical, fmt, 2u, *bitrate, *dms, 2u, 1u);
    if (strcmp(options, canonical) || fmt_channels != 2 || enc_channels != 2 || head != 1) return false;
    return (*dms == 200 && *bitrate == 96000) || (*dms == 400 && *bitrate == 48000) ||
           (*dms == 600 && *bitrate == 32000);
}

static bool serve_bad_address(void)
{
    return is("serve-bad-order") || is("serve-bad-place") || is("serve-bad-direct");
}

static bool serve_stereo_stream(void)
{
    return is("serve-stream") || is("serve-ahead") || is("serve-link-refused") ||
           is("serve-odd-size") || is("serve-odd-big") || is("serve-odd-opus") ||
           is("serve-all-odd") || is("serve-odd-gaps") || serve_bad_address();
}

static void serve_check_packet(const uint8_t packet[AUDIO_DSP_OPUS_BYTES])
{
    unsigned index = packet[AUDIO_DSP_OPUS_BYTES - 1];
    assert(index > serve_last_packet && index <= sizeof serve_fixtures / sizeof *serve_fixtures);
    assert(!memcmp(packet, serve_fixtures[index - 1], AUDIO_DSP_OPUS_BYTES));
    serve_last_packet = index;
}
#endif
static bool trace_stores, worker_store;
static unsigned store_count;
static unsigned lock_depth;
static uint32_t semaphore;
static unsigned sysfreq_votes[SYSFREQ_USER_DSP + 1], sysfreq_requests, sysfreq_releases, skipped_cycles;
static unsigned clock_requests, clock_releases, stop_readbacks;
static bool trace_clock, clock_refused;
static void (*sysfreq_log)(const char *);
static bool source_remove_due, sink_remove_due, device_stop_pending, forced_codec_stop;
static bool capture_round_done;

void sysfreq_set_log(void (*line)(const char *)) { sysfreq_log = line; }

unsigned sysfreq_level(void)
{
    assert(!lock_depth && !servicing_sleep_irq);
    unsigned level = 0x0b;
    for (unsigned user = 0; user < sizeof sysfreq_votes / sizeof *sysfreq_votes; user++)
        if (sysfreq_votes[user] > level) level = sysfreq_votes[user];
    return level;
}

uint32_t sysfreq_cmu60(void)
{
    return dsp_read(0x40000060);
}

int sysfreq_request(unsigned user, unsigned level)
{
    assert(!lock_depth && !semaphore && !servicing_sleep_irq && !ap_tcm_open && sysfreq_log);
    if (user == SYSFREQ_USER_DSP) {
        if (trace_clock) printf("clock vote ms=%u level=%u\n", us / 1000, level);
        if (level) {
            assert(level == SYSFREQ_LEVEL_RECORDER && !sysfreq_votes[user] && !cpu_running);
            clock_requests++;
            if (clock_refused) return -EIO;
            stop_readbacks = 0;
        } else {
            assert(sysfreq_votes[user] && !cpu_running && !dsp_stop_fault());
            assert(stop_readbacks || (!after_reset && (is("map") || is("power") || is("image") || is("clock-stuck"))) &&
                   "DSP vote released before verified stop or unpowered start failure");
            clock_releases++;
            if (is("clock-release-failed")) return -EIO;
        }
        unsigned before = sysfreq_level();
        sysfreq_votes[user] = level;
        if (trace_clock && sysfreq_level() != before) {
            sysfreq_log(level ? "sysfreq mux cmu60=00000700->00001f00 cmu70=00601000->00601000 aon4c=00c00000->00c00000" :
                                "sysfreq mux cmu60=00001f00->00000700 cmu70=00601000->00601000 aon4c=00c00000->00c00000");
            sysfreq_log(level ? "sysfreq clock khz=192000 fast=11718 level=19" :
                                "sysfreq clock khz=48000 fast=11718 level=11");
        }
        return 0;
    }
    assert(user == SYSFREQ_USER_RECORDER && level == SYSFREQ_LEVEL_RECORDER);
    assert(!is("sysfreq-skip") && !is("clock-skip") && "sysfreq=0 must bypass the recorder request");
    assert(!sysfreq_votes[user] && !source && !sink && !codec);
    sysfreq_requests++;
    if (is("sysfreq-refused")) return -EIO;
    uint32_t cmu60 = sysfreq_cmu60();
    assert(sysfreq_votes[SYSFREQ_USER_DSP] == level && dsp_clock_held());
    sysfreq_votes[user] = level;
    assert(sysfreq_cmu60() == cmu60 && "recorder vote must tie the DSP vote");
    forced_codec_stop = false;
    return 0;
}

int sysfreq_release(unsigned user)
{
    if (user == SYSFREQ_USER_DSP) return sysfreq_request(user, 0);     /* the module's own body */
    assert(!lock_depth && !semaphore && !servicing_sleep_irq);
    assert(user == SYSFREQ_USER_RECORDER && sysfreq_votes[user] == SYSFREQ_LEVEL_RECORDER);
    assert(((!source_remove_due && !sink_remove_due) || forced_codec_stop) &&
           "recorder vote released before Remove answers");
    assert(!codec && "recorder vote released before codec stop");
    sysfreq_votes[user] = 0;
    sysfreq_releases++;
    return 0;
}

static void check_recorder_votes(void)
{
    assert(!sysfreq_votes[SYSFREQ_USER_RECORDER] && "recorder vote leaked after capture cleanup");
    assert(dsp_clock_held() == !!sysfreq_votes[SYSFREQ_USER_DSP]);
    if (is("sysfreq-refused")) assert(sysfreq_requests == 1 && !sysfreq_releases && !cycles);
    else assert(sysfreq_requests == cycles - skipped_cycles && sysfreq_releases == sysfreq_requests);
}

static bool tcm_check;
static bool trace_regular_stop, smf_cleared;
#if BSP_DSP_TRIAL
static bool banks24_running;
static bool holding, probing, wfi_watching;
static uint32_t probe_address;

static void diagnostic_access(void)
{
    assert((!holding && !wfi_watching) || servicing_sleep_irq);
}

static void probe_read(uintptr_t at)
{
    printf("probe read %u %08lx\n", us / 1000, (unsigned long)at);
}
#endif

static void trace_store(uint32_t address, uint32_t value)
{
#if BSP_DSP_TRIAL
    diagnostic_access();
#endif
    if (!trace_stores || worker_store) return;
    store_count++;
    const char *lock = semaphore == 0x40080100 ? "iomux" : semaphore == 0x400000c0 ? "memsc" :
                       lock_depth ? "irq" : "none";
    printf("store %u %08x %08x %s\n", us / 1000, address, value, lock);
}

/* Finding 6: the most work this test accepts between two sleeps of an on-demand start. 64 KiB held the emulator's
 * processor for under 30 ms at 40 MIPS (tests/dsp/emulator.py). */
enum { SLICE_LIMIT = 64 * 1024 };
static unsigned slices_of(size_t bytes) { return (unsigned)((bytes + SLICE_LIMIT - 1) / SLICE_LIMIT); }
static uint32_t wire_rx(void) { return is("fifo-ring-psram") ? WIRE_PSRAM : WIRE_DRAM; }
static uint32_t fifo_reply;                /* the address the last allocation reply named */
static void put(void *p, uint32_t x) { memcpy(p, &x, 4); }
static uint32_t get(const void *p) { uint32_t x; memcpy(&x, p, 4); return x; }

enum { TCM_BANK_SIZE = 0x80000, TCM_BYTES = 2 * TCM_BANK_SIZE };

static size_t tcm_offset(uint32_t at)
{
    switch (at & ~(TCM_BANK_SIZE - 1u)) {
    case 0x20880000:
    case 0x20a80000: return at & (TCM_BANK_SIZE - 1u);
    case 0x00880000:
    case 0x20c80000: return TCM_BANK_SIZE + (at & (TCM_BANK_SIZE - 1u));
    default: return TCM_BYTES;
    }
}

static const char *tcm_state(void)
{
    if ((regs[0x85180 / 4] & 0xa) != 8) return "unpowered";
    if (!cpu_running) return "reset";
    if (parked || (regs[SLEEP_CMU] & DSP_SLEEP_BITS)) return "asleep";
    if (stop_no_tcm) return "stopping";
    if (semaphore != 0x40080100) return "unguarded";
    return NULL;
}

static void stalled_pointer(int signal, siginfo_t *info, void *context)
{
    (void)context;
    size_t offset = (uintptr_t)info->si_addr - (uintptr_t)ap_tcm;
    if (offset >= TCM_BYTES) {
        struct sigaction original = {.sa_handler = SIG_DFL};
        sigaction(signal, &original, NULL);
        return;
    }
    static const char hex[] = "0123456789abcdef";
    char line[] = "STALL addr=00000000 state=";
    uint32_t at = offset < TCM_BANK_SIZE ? 0x20a80000 + offset : 0x20c80000 + offset - TCM_BANK_SIZE;
    for (unsigned i = 0; i < 8; i++) line[11 + i] = hex[(at >> (28 - 4 * i)) & 15];
    const char *state = tcm_state();
    if (!state) state = "unguarded";
    size_t length = 0;
    while (state[length]) length++;
    (void)write(STDOUT_FILENO, line, sizeof line - 1);
    (void)write(STDOUT_FILENO, state, length);
    (void)write(STDOUT_FILENO, "\n", 1);
    _exit(73);
}

static void map_tcm(void)
{
    /* The two maps share the same bytes. Protect the AP view even when
     * a caller retains a raw pointer past the end of a section. */
    FILE *backing = tmpfile();
    assert(backing && !ftruncate(fileno(backing), TCM_BYTES));
    peer_tcm = mmap(NULL, TCM_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(backing), 0);
    ap_tcm = mmap(NULL, TCM_BYTES, PROT_NONE, MAP_SHARED, fileno(backing), 0);
    assert(peer_tcm != MAP_FAILED && ap_tcm != MAP_FAILED);
    fclose(backing);
    slot = peer_tcm + tcm_offset(DSP_CONTROL_FIRST);
    struct sigaction trap = {.sa_sigaction = stalled_pointer, .sa_flags = SA_SIGINFO};
    sigemptyset(&trap.sa_mask);
    assert(!sigaction(SIGSEGV, &trap, NULL) && !sigaction(SIGBUS, &trap, NULL));
}

static void *model_memory(uintptr_t at)
{
#if BSP_DSP_TRIAL
    diagnostic_access();
#endif
    size_t offset = tcm_offset(at);
    if (offset < TCM_BYTES) return peer_tcm + offset;
    if (at == 0x30fd0000) return script;
    if (at == 0x30e10000) return nor;
    if (at == 0x1bc00000) { copied = true; return ram; }
    if (at > 0x1bc00000 && at < 0x1c000000) return ram + (at - 0x1bc00000);
    if (at >= 0x3bc00000 && at < 0x3c000000) return ram + (at - 0x3bc00000);
    if (at == 0x3b600000) return libraries;
    if (at == 0x30ff2145) return licence;
    if (at == 0x3a105000) return &up_mode;
    if (at == 0x3b5fffe0) return guards[0];
    if (at == 0x3b700000) return guards[1];
    if (at == 0x3bbfffe0) return guards[2];
    if (at >= 0x23c00000 && at < 0x23c00330) return tunnel + (at - 0x23c00000);
    if (at >= 0x23c1d000 && at < 0x23c1e000) return ics + (at - 0x23c1d000);
    assert(0 && "unknown fixed window");
    return NULL;
}

static void request_sleep(uint8_t request, uint32_t status);
static bool post_next(void);

static void tcm_access(uint32_t at)
{
    if (tcm_offset(at) == TCM_BYTES) return;
    const char *state = tcm_state();
    if (state) {
        printf("STALL addr=%08x state=%s\n", at, state);
        exit(73);
    }
    tcm_accesses++;
    if (arm_during_access) {
        arm_during_access = false;
        request_sleep(0x81, 0x900000);
        assert(arm_pending && !parked && !(regs[SLEEP_CMU] & DSP_SLEEP_BITS));
    }
}

void *dsp_memory(uintptr_t at)
{
#if BSP_DSP_TRIAL
    assert(!serve_on_phone);
    assert(at < unread_start || at >= unread_end);
    const uint32_t first_fifo = FIFO_BUS + DSP_PSRAM_ALIAS;
    if (follow) assert((at < first_fifo || at >= first_fifo + freed * FIFO_BYTES) && "access to a retired FIFO");
#endif
    if (trace_clock && (at == DSP_IMAGE_NOR || at == DSP_IMAGE_FIRST || at == DSP_IMAGE_UNCACHED ||
                        at == DSP_LIB_UNCACHED - DSP_GUARD_SIZE || at == DSP_IMAGE_UNCACHED - DSP_GUARD_SIZE))
        printf("clock memory %08lx\n", (unsigned long)at);
    tcm_access(at);
#if BSP_DSP_TRIAL
    if (probing) {
        assert(at == probe_address);
        static uint32_t all_f = UINT32_MAX;
        probe_read(at);
        return &all_f;
    }
#endif
    size_t offset = tcm_offset(at);
    if (offset < TCM_BYTES) {
        if (!ap_tcm_open) {
            assert(!mprotect(ap_tcm, TCM_BYTES, PROT_READ | PROT_WRITE));
            ap_tcm_open = true;
        }
        return ap_tcm + offset;
    }
    return model_memory(at);
}

uint32_t dsp_host_bus(const void *p)
{
    for (unsigned i = 0; i < bus_objects; i++)
        if (p == ap_objects[i]) return 0x21120000 + i * 0x4000;
    assert(bus_objects < 3);
    ap_objects[bus_objects] = p;
    return 0x21120000 + bus_objects++ * 0x4000;
}

static const uint8_t *ap_ptr(uint32_t address)
{
    assert(address >= 0x21120000 && (address - 0x21120000) / 0x4000 < bus_objects);
    return ap_objects[(address - 0x21120000) / 0x4000];
}

/* One core with a tick that pre-empts the link's interrupts: the lock masks it (BASEPRI on the target), and what was held
 * back runs when the lock is let go. A test arms `preempt` to run at the first barrier after `preempt_skip` of them, as a
 * tick that lands between two instructions there. */
static void (*preempt)(void);
static unsigned preempt_skip;
static void raise_sleep_line(unsigned line);
static void preempt_now(void)
{
    void (*run)(void) = preempt;
    preempt = NULL;
    run();
}

unsigned dsp_lock(void)
{
    lock_depth++;
    return 0;
}

void dsp_unlock(unsigned flags)
{
    assert(!flags && lock_depth);
    assert(lock_depth > 1 || !semaphore);
    if (!--lock_depth) {
        if (nvic_pending[78] && (doorbell & 0x800) && irq[78]) raise_sleep_line(78);
        if (preempt && !preempt_skip) preempt_now();
    }
}

void dsp_barrier(void)
{
    if (trace_stores && !worker_store && after_reset && !smf_cleared && get(ics) &&
        !ics[0xe] && !ics[0xf]) {
        smf_cleared = true;
        puts("smf cleared");
    }
    if (copied && is("copy")) ram[0x1effff] = 0;        /* inside what is copied from NOR */
    if (copied && is("copy-tail")) ram[0x3fffff] = 1;   /* inside what is cleared behind it */
    if (is("stage") && libraries[0]) libraries[0xfffff] = 1;
    if (!preempt) return;
    if (preempt_skip) preempt_skip--;
    else if (!lock_depth) preempt_now();
}

uint32_t dsp_read(uint32_t at)
{
    tcm_access(at);
    switch (at) {
    case 0x40000060: return sysfreq_level() == SYSFREQ_LEVEL_RECORDER ? 0x1f00 : 0x700;
    case 0x40000070: assert(!lock_depth && !semaphore); return 0x00601000;
    case 0x400000a8: assert(!lock_depth && !semaphore); return 0x00000003;
    case 0x400000e4: assert(!lock_depth && !semaphore); return 0x00000022;
    }
#if BSP_DSP_TRIAL
    if (probing && is("hold-slp-skipped") && at == 0x40080148) return 0x07f8;
    if (holding || wfi_watching) {
        if (at < REG_BASE || at >= REG_BASE + sizeof regs) diagnostic_access();
        if (!worker_store && !servicing_sleep_irq) {
            const uint32_t watch[] = {0x400001e0, 0x40000194, 0x40000090, 0x400850a8,
                                      0x40085168, 0x4008516c, 0x40085174, 0x40080148, 0x40082004, 0x40080050};
            for (unsigned i = 0; i < sizeof watch / sizeof *watch; i++)
                if (at == watch[i]) return (us / 1000) % 1000 < 500 ? UINT32_MAX : at;
            assert(false && "watch must only read its register set");
        }
    }
#endif
    if (trace_stores && !worker_store &&
#if BSP_DSP_TRIAL
        !probing &&
#endif
        ((at >= 0x40080100 && at <= 0x4008010c) || at == 0x400000c0))
        printf("lockread %u %08x\n", us / 1000, at);
    if (at == 0x40080100 || at == 0x400000c0) {
        assert(lock_depth && !semaphore);
        if (at == 0x40080100 && blocked_iomux) return 0;
#if BSP_DSP_TRIAL
        if (at == 0x40080100 && banks24_running && is("banks24-lock")) return 0;
#endif
        if (at == 0x40080100 && (((is("power") || bootstrap_only) && !after_reset) ||
                                 (is("no-iomux-stop") && after_reset) ||
                                 (is("no-iomux-island") && after_reset && regs[0x9c / 4]))) return 0;
        if (at == 0x400000c0 && (is("no-axi-semaphore") || (is("no-axi-release") && after_reset))) return 0;
        semaphore = at;
        tcm_check = false;
        return 1;
    }
    if (at == 0x400001ac) return is("no-stop-ack") ? 0 : 0x80;
    /* The plain model keeps what was last written to the register and a release does not change it: a read of the
     * reset bit says nothing there, and the stop is verified by isolation and banks. */
    if (at == 0x40080148 && (is("no-stop-readback") || is("clock-stop-fault")) && after_reset)
        return regs[(at - REG_BASE) / 4] & ~0x07f80000;
    if (after_reset && !lock_depth && !worker_store) {
        static const uint32_t order[] = {0x40085180, 0x40080148, 0x40080144, 0x4008516c, 0x40085174};
        static unsigned next;
        next = at == order[next] ? next + 1 : at == order[0];
        if (next == sizeof order / sizeof *order) {
            next = 0;
            if (regs[(at - REG_BASE) / 4] & 0x10) {
                stop_readbacks++;
                if (trace_clock) puts("clock stop readback");
            }
        }
    }
    if (at == FORCE_RESET && is("reset-low")) return cpu_running ? 0x400 : 0;  /* a register that shows reset_n */
    if (at == FORCE_RESET && is("reset-stuck")) return cpu_running || after_reset ? 0x400 : 0;  /* reset_n that never falls */
    if (at == 0x40080050 && servicing_sleep_irq) return slow_count + fast_ticks / 366;
    if (at == 0x40080050) return slow_count += 4;
    if (at == 0x400800cc) return cpu_running ? 0x400 : 0;
    if (at == 0x40000288 && servicing_sleep_irq) return fast_ticks += 6;
    if (at == 0x400001e0) {
        if (servicing_sleep_irq) wake_reads++;
        else if (semaphore == 0x40080100 && cpu_running) tcm_check = true;   /* the guard; the start reads in reset */
        /* With the island off the status reads set while the controls are armed (image 210, stop part 5). */
        if ((regs[0x85180 / 4] & 0xa) != 8 && (regs[SLEEP_CMU] & 0x20492) == 0x20492)
            return regs[SLEEP_CMU] | 0x900000;
    }
    if (at == DB_SET) return doorbell;
    if (tcm_offset(at) < TCM_BYTES) return get(model_memory(at));
    if (at >= 0x23c00000 && at < 0x23c00330) return get(model_memory(at));
    assert(at >= REG_BASE && at < REG_BASE + sizeof regs);
    return regs[(at - REG_BASE) / 4];
}

static void kick(void)
{
    smf_cleared = false;
    assert(!memcmp(libraries, dsp_wakeup_library, DSP_WAKEUP_SIZE));
    assert(!memcmp(libraries + 0x50000, dsp_up_library, DSP_UP_SIZE));
    assert(!libraries[0x4ffff] && !libraries[0xfffff]);
    const uint8_t *control = ap_ptr(get(slot));
    const uint8_t *record = ap_ptr(get(control + 8));
    assert(control[2] == 1 && control[6] == 5 && !get(record + 4) && get(record + 8) == 0xffffff10);
    assert(get(ics + 0x190) == 0x30fd0000 && get(ics + 0x194) == 0x5000);
    assert(get(ics) == 0xbe5be5be && get(ics + 0xab4) == 0xbe5be5be && ics[0xf] == 2);
    kicked = true;
    regs[0x1b8 / 4] = 0x180c2040;
    regs[0x1bc / 4] = 0x071a3899;
    regs[0x1c0 / 4] = 0x2d261104;
    regs[0x284 / 4] = 0xffffffff;  /* exercise diagnostic width with all bits set */
    boots++;
    virtio = announced = ready = received = stopped = false;
    source = sink = allocated = false;
    if (is("no-resource") || is("watchdog")) return;

    uint8_t *r = tunnel + 0x260;
    assert(get(r + 0x78) == 0x21120000);
    put(r + 0, 1);                           /* version, two offsets */
    put(r + 4, 2);
    put(r + 0x10, 0x18); put(r + 0x14, 0x48);
    put(r + 0x18, 2);                        /* trace */
    put(r + 0x48, 3); put(r + 0x4c, 7);      /* RPMsg vdev */
    put(r + 0x54, 7); put(r + 0x5c, 8);
    r[0x61] = 2;
    put(r + 0x64, is("bad-da") ? 0x20101000 : wire_rx());
    put(r + 0x70, 2); put(r + 0x84, 3);
    if (is("fallback-geometry")) {
        put(r + 0x7c, 0); put(r + 0x80, 0);
        put(r + 0x8c, 0); put(r + 0x90, 0);
    } else {
        put(r + 0x68, 8); put(r + 0x6c, 8);
        put(r + 0x7c, 16); put(r + 0x80, 8);
        put(r + 0x8c, 512); put(r + 0x90, 256);
    }
    assert(get(tunnel + 0x220) == 3);
    put(slot + 4, PEER_CTRL);
    uint8_t *peer = model_memory(PEER_CTRL);
    memset(peer, 0, 16);
    peer[6] = 5;
    put(peer + 8, PEER_LIST);
}

static void raise_sleep_line(unsigned line)
{
    assert(!lock_depth && !servicing_sleep_irq);
    nvic_pending[line] = true;
    if (!irq[line]) return;
    nvic_pending[line] = false;
    servicing_sleep_irq = true;
    irq[line]();
    servicing_sleep_irq = false;
}

static void peer_wake(void)
{
    assert(parked);
    wake_at = 0;
    wake_reads = 0;
    raise_sleep_line(7);
    if (wake_granted) {
        assert(wake_reads == 1);
        wake_granted = false;
        wake_irqs++;
        if (resumed_early) {
            /* The peer retired the grant before the AP stored it: the bit stays until the next wake. */
            resumed_early = false;
            assert(!parked && !sleep_request && (regs[GRANT_CMU] & 0x400));
        } else {
            parked = false;
            sleep_request = 0;
            regs[SLEEP_CMU] &= ~0x900000;
            regs[GRANT_CMU] &= ~0x400;
        }
    }
}

static void wake_at_stop(void)
{
    peer_wake();
    assert(parked && !irq[7] && !sleep_clears);
}

static void arm_sleep(void)
{
    assert(semaphore != 0x40080100 && arm_pending);
    uint32_t ap_semaphore = semaphore;
    semaphore = 0x40080100;             /* HiFi4 owns the same semaphore while arming */
    regs[SLEEP_CMU] |= 0x20000;
    regs[SLEEP_CMU] |= 0x20492;
    semaphore = ap_semaphore;
    regs[SLEEP_CMU] |= pending_sleep_status;  /* hardware status at WAITI */
    sleep_word = regs[SLEEP_CMU];
    sleep_clears = 0;
    arm_pending = false;
    parked = true;
    sleep_irqs++;
    last_sleep_boot = boots;
    doorbell |= 0x800;
    if (lock_depth) nvic_pending[78] = true;
    else {
        raise_sleep_line(78);
        assert(!(doorbell & 0x800));
    }
}

static void request_sleep(uint8_t request, uint32_t status)
{
    assert(cpu_running && !parked && !arm_pending);
    sleep_request = request;
    sleep_companion = 0;
    pending_sleep_status = status;
    arm_pending = true;
    if (semaphore != 0x40080100) arm_sleep();
}

void dsp_write(uint32_t at, uint32_t value)
{
    tcm_access(at);
    if (at != 0x40080100 || (!tcm_check
#if BSP_DSP_TRIAL
                            && !probing
#endif
                            )) trace_store(at, value);
    bool apc1 = false;
#if BSP_DSP_TRIAL
    apc1 = banks24_running;
#endif
    if (at == 0x40080094 || at == 0x40080090) assert(apc1);
    if (at == 0x40080100 || at == 0x400000c0) {
        assert(semaphore == at && lock_depth && value == 1);
        if (ap_tcm_open && at == 0x40080100) {
            assert(!mprotect(ap_tcm, TCM_BYTES, PROT_NONE));
            ap_tcm_open = false;
        }
        semaphore = 0;
        if (at == 0x40080100 && arm_pending) {
            armed_after_section++;
            arm_sleep();
        }
        return;
    }
    if (!apc1 && at == 0x4008516c) assert(!((value ^ dsp_read(at)) & ~0x40004000));
    if (!apc1 && at == 0x40085174) assert(!((value ^ dsp_read(at)) & ~0x10));
    if (at == DB_SET) {
        if (value == 8) {                    /* the AP's channel: its start token boots us, the rest are notifications */
            bool was_parked = parked;
            const uint8_t *control = ap_ptr(get(slot)), *record = ap_ptr(get(control + 8));
            if (!parked && get(record + 12 * ((control[2] + 4) % 5) + 8) == 0xffffff10) {
                kick();
                if (sleep_before_clear) request_sleep(0x81, 0x900000);
            }
            else ap_tokens++;
            if (was_parked && !wake_at) wake_at = us + 200;
            if (sleep_on_kick) {
                sleep_on_kick = false;
                request_sleep(0x81, 0x900000);
            }
        }
        if (value == 1) {
            assert(rx_cleared);           /* a fresh doorbell can already be pending */
            rx_cleared = false;
            rx_acks++;
            if (refill_on_ack) {
                refill_on_ack = false;
                assert(post_next());
            }
            if (sleep_on_ack) {
                sleep_on_ack = false;
                request_sleep(0x81, 0x900000);
            }
        }
        return;
    }
    if (at == DB_CLEAR) {
        if (value & 0x200) rx_cleared = true;
        doorbell &= ~value;
        return;
    }
    if (tcm_offset(at) < TCM_BYTES) { put(model_memory(at), value); return; }
    if (at >= 0x23c00220 && at < 0x23c00330) { put(model_memory(at), value); return; }
    if (at == 0x400800cc && value == 0x400) {
        cpu_running = true;
        put(slot + 4, PEER_CTRL);        /* boot owns a4, even before the first AP kick */
    }
    if (at == FORCE_RESET) {
        cpu_running = false;
        parked = false;
        wake_at = 0;
        /* The stock close has no software clear for these bits, and neither has the reset (image 210 on the
         * glasses: 0092f492 before, 0002f492 after the reset, 0092f492 again with the island off). The reset
         * drops the status alone. */
        regs[SLEEP_CMU] &= ~0x900000;
        after_reset = true;
        if (is("pattern")) guards[1][0] ^= 1;
    }
    if (at == 0xe000e280 && value == 0x80) nvic_pending[7] = false;
    if (at == 0xe000e288 && value == 0x4000) nvic_pending[78] = false;
    if ((at == 0xe000e100 && value == 0x80) || (at == 0xe000e108 && value == 0x4000)) {
        unsigned line = at == 0xe000e100 ? 7 : 78;
        assert(sleep_vectors[line] && !nvic_pending[line]);
        irq[line] = sleep_vectors[line];
    }
    if (at >= 0xe0000000) return;
    assert(at >= REG_BASE && at < REG_BASE + sizeof regs);
    bool stale_clear = at == 0x400001e0 && !parked && !servicing_sleep_irq;
    if (stale_clear && !stale_clears) stale_word = regs[SLEEP_CMU];
    regs[(at - REG_BASE) / 4] = value;
    if (stale_clear) {
        /* The start's clear of a field left armed by a stop from sleep: island on, CPU in reset, IOMUX held, the
         * two stores of the stock's wake handler from one read (0x104c44, 0x104c48 in 1.0.7.22), clocks first. */
        assert(!cpu_running && (regs[0x85180 / 4] & 0xa) == 8 && semaphore == 0x40080100);
        assert((stale_word & DSP_SLEEP_BITS) == 0x20492);
        assert(value == (stale_word & ~(stale_clears ? 0x20492 : 0x492)));
        if (++stale_clears == 2) {
            stale_clears = 0;
            stale_starts++;
        }
    }
    if (at == 0x400001e0 && parked) {
        assert(semaphore == 0x40080100 && sleep_clears < 2);
        assert(value == (sleep_word & ~(sleep_clears ? 0x20492 : 0x492)));
        sleep_clears++;
        if (resume_before_grant && sleep_clears == 2) {
            /* The clocks are back: the peer runs at once, sees the doorbell acknowledged, zeroes its request byte
             * and retires a grant that the AP has not stored yet (DSP +0xe6583-0xe65cd). */
            assert(!(doorbell & 0x800));
            parked = false;
            sleep_request = 0;
            regs[SLEEP_CMU] &= ~0x900000;
            regs[GRANT_CMU] &= ~0x400;
            resumed_early = true;
        }
    }
    if (at == 0x40000194 && (value & 0x400)) {
        assert((parked || resumed_early) && sleep_clears == 2 && !semaphore && lock_depth && !(doorbell & 0x800));
        assert((regs[0x80144 / 4] & 0x07f807f8) == 0x07f8 && !(regs[0x85174 / 4] & 0x10));
        wake_granted = true;
    }
}

uint8_t dsp_read_byte(uint32_t at)
{
    tcm_access(at);
    if (tcm_offset(at) < TCM_BYTES) return *(const uint8_t *)model_memory(at);
#if BSP_DSP_TRIAL
    diagnostic_access();
#endif
    assert(at == 0x212fffe9);
#if BSP_DSP_TRIAL
    if (probing && at == probe_address) {
        probe_read(at);
        return UINT8_MAX;
    }
#endif
    return sleep_request;
}

void dsp_write_byte(uint32_t at, uint8_t value)
{
    tcm_access(at);
    if (tcm_offset(at) < TCM_BYTES) {
        *(uint8_t *)model_memory(at) = value;
        return;
    }
    trace_store(at, value);
    if (at == 0xe000e407 || at == 0xe000e44e) {
        assert(value == 0xa0 && sleep_vectors[at - 0xe000e400]);
        return;
    }
    assert((at == 0x212fffe9 || at == 0x212fffeb) && !cpu_running && !value);
    if (at == 0x212fffe9) sleep_request = value;
    else sleep_companion = value;
}

/* The NVIC as far as the link meets it: a line that is raised while masked stays pending, the port's disable clears that
 * (dsp_port.h writes ICPR), and a line enabled with its pending bit set would run its handler for a doorbell of the past. */
void dsp_irq_bind(unsigned line, void (*handler)(void))
{
    assert((line == 7 || line == 78) && !irq[line]);
    if (trace_stores && (!worker_store || servicing_sleep_irq)) printf("attach %u\n", line);
    sleep_vectors[line] = handler;
}

void dsp_irq_mask(unsigned line)
{
    assert(line == 7 || line == 78);
    trace_store(0xe000e180 + (line / 32) * 4, 1u << (line % 32));
    irq[line] = NULL;
}

void dsp_irq_disarm(unsigned line)
{
    dsp_irq_mask(line);
    sleep_vectors[line] = NULL;
}
#if BSP_DSP_TRIAL
bool dsp_irq_pending(unsigned line)
{
    assert(!lock_depth && (holding || wfi_watching));
    assert(line == 7 || line == 12 || line == 78);
    return wfi_watching ? line == 12 : line != 12;
}
#endif
void io_nvic_attach(unsigned line, void (*handler)(void))
{
    assert(!nvic_pending[line]);
    trace_store(0xe000e400 + line, 0xa0);
    trace_store(0xe000e100 + (line / 32) * 4, 1u << (line % 32));
    irq[line] = handler;
    if (line == 76) saved_rx = handler;
}
void dsp_irq_disable(unsigned line)
{
    trace_store(0xe000e180 + (line / 32) * 4, 1u << (line % 32));
    trace_store(0xe000e280 + (line / 32) * 4, 1u << (line % 32));
    irq[line] = NULL;
    nvic_pending[line] = false;
}

bool boot_stuck(void) { return is("clock-stuck"); }
bool boot_memory_is(uintptr_t at, size_t size, enum boot_memory kind)
{
    (void)at; (void)size; (void)kind;
    return !is("map");
}
#if BSP_DSP_TRIAL
/* dsp.c writes each of its lines with the scheduler held (image 215's broken line). */
static int scheduler_held;
void sched_lock(void) { assert(!lock_depth); scheduler_held++; }
void sched_unlock(void) { assert(!lock_depth && scheduler_held > 0); scheduler_held--; }
#endif
void boot_write(const char *text)
{
    assert(!lock_depth && semaphore != 0x40080100);
#if BSP_DSP_TRIAL
    assert(scheduler_held == 1);
#endif
    fputs(text, stdout);
}
uint32_t boot_time_ms(void) { return us / 1000; }
#if BSP_DSP_TRIAL
uint64_t boot_time_us(void) { return us; }
#endif
void boot_delay_us(uint32_t delay) { us += delay; }

/* ---- NuttX rptun and OpenAMP, as far as the transport meets them ----------------------------------------------------
 * The fake keeps what rptun keeps: a notify-ID bitmap that only the transport's release empties (remoteproc_shutdown does
 * not), heap state that its stop frees, and a worker that runs when its caller sleeps and works on that state. It reads
 * only the private rings, as OpenAMP does on the target. */
void *dsp_host_private_ring(unsigned i);
int dsp_host_link_notify(uint32_t id);

struct fake_vq { unsigned consumed; uint16_t next_avail; };
static struct fake_vq *vq;                 /* OpenAMP's virtqueue state: allocated by start, freed by stop */
static uint32_t id_bitmap;                 /* remoteproc's notify-ID bitmap */
static unsigned live_objects, worker_queued, late_dropped, ids_now[3];
static bool inject_at_detach;              /* late-stop: the DSP rings at the instant its IRQ is detached */

static unsigned allocate_id(uint32_t wanted)          /* remoteproc_allocate_id: ANY or exactly the one asked for */
{
    unsigned first = wanted == UINT32_MAX ? 0 : wanted, end = wanted == UINT32_MAX ? 32 : wanted + 1;
    for (unsigned id = first; id < end && id < 32; id++)
        if (!(id_bitmap & 1u << id)) {
            id_bitmap |= 1u << id;
            return id;
        }
    return UINT32_MAX;
}

int dsp_host_rptun_start(void)
{
    assert(kicked && !virtio && !vq);
    if (is("no-virtio")) return -ENOMEM;
    uint8_t *r = tunnel + 0x260;
    assert(get(r + 0x68) == 8 && get(r + 0x6c) == 8 && get(r + 0x78) == 0x21120000);
    /* handle_vdev_rsc: the vdev's ID and each ring's, written back into the table the AP mirrors to the DSP */
    for (unsigned i = 0; i < 3; i++) {
        unsigned at = i == 0 ? 0x50 : i == 1 ? 0x70 : 0x84;
        ids_now[i] = allocate_id(get(r + at));
        if (ids_now[i] == UINT32_MAX) return -EBUSY;
        put(r + at, ids_now[i]);
    }
    vq = calloc(1, sizeof *vq);
    assert(vq);
    live_objects++;
    /* rpmsg_init_vdev: offer every RX buffer, then kick ring 0 */
    uint8_t *local = dsp_host_private_ring(0);
    unsigned size = get(r + 0x90);
    for (unsigned i = 0; i < 8; i++) {
        uint64_t buffer = (uintptr_t)(local + RX_BUFFER + i * size);
        memcpy(local + 16 * i, &buffer, 8);
        put(local + 16 * i + 8, size);
        put(local + 16 * i + 12, 2);
        local[132 + 2 * i] = i;
    }
    vq->next_avail = 8;
    memcpy(local + 130, &vq->next_avail, 2);
    assert(!dsp_host_link_notify(ids_now[1]));
    virtio = true;
    if (sleep_before_seed) request_sleep(0x81, 0x900000);
    return 0;
}

/* The DSP sends an RPMsg name announcement in RX buffer `id`. Variants put one defect into what it writes. */
static void post_name(unsigned id)
{
    uint8_t *ring = model_memory(dsp_peer_ram(wire_rx(), RX_BUFFER + 8 * RX_SIZE));
    uint8_t *buffer = model_memory(dsp_peer_ram(get(ring + 16 * id), RX_SIZE));
    memset(buffer, 0, 56);
    put(buffer, 0x48);
    put(buffer + 4, 53);
    put(buffer + 12, is("ring-rpmsg") ? 41 : 40);
    memcpy(buffer + 16, "smf_m55c0_hifi4", sizeof "smf_m55c0_hifi4");
    put(buffer + 48, 0x48);
    if (is("ring-address")) put(ring + 16 * id, get(ring + 16 * id) + RX_SIZE);
    put(ring + USED + 4 + 8 * id, is("ring-id") ? UINT32_MAX : id);
    put(ring + USED + 8 + 8 * id, is("ring-length") ? RX_SIZE + 1 : 56);
    ring[USED + 2] = id + 1;
    uint8_t *record = model_memory(PEER_LIST), *control = model_memory(PEER_CTRL);
    put(record + 12 * control[2] + 8, 0xffffff02);
    control[2] = (control[2] + 1) % 5;
    doorbell |= 0x200;
}

void dsp_irq_detach(unsigned line)
{
    if (trace_regular_stop && line == 76 && !worker_store && !trace_stores) {
        puts("trace begin");
        trace_stores = true;
    }
    dsp_irq_disable(line);
    if (line == 76 && stop_wake) {
        stop_wake = false;
        assert(lock_depth && !preempt);
        preempt = wake_at_stop;
    }
    if (line == 76 && inject_at_detach) {
        uint8_t *control = model_memory(PEER_CTRL);
        unsigned read = control[0], queued = worker_queued;
        inject_at_detach = false;
        post_name(2);
        saved_rx();                          /* a handler that was already on its way */
        assert(control[0] == read && worker_queued == queued);
    }
}

void dsp_host_rptun_notify(uint32_t id)
{
    assert(id == 2 && !lock_depth);
    notices++;
    worker_queued++;
    if (refill_on_notify) {
        refill_on_notify = false;
        assert(post_next());
    }
}
bool dsp_host_rptun_resting(void) { return !worker_queued && !is("no-stop-fence"); }

static int bind(void *arg, const char *name, uint32_t dest)
{
    assert(!arg && dest == 0x48 && !strcmp(name, "smf_m55c0_hifi4"));
    return 0;
}

static int offer(void *arg, const uint8_t *p, size_t bytes);

/* rptun's worker, scheduled when its caller sleeps: rpmsg_virtio_rx_callback over the private used ring, the endpoint
 * callbacks (smf.c receive and announced drop everything once the link is not live), and the buffer's return. */
static void worker(void)
{
    if (!worker_queued) return;
    worker_queued = 0;
    assert(vq);                              /* rptun's state freed under its own worker */
    uint8_t *local = dsp_host_private_ring(0);
    uint16_t end;
    memcpy(&end, local + USED + 2, 2);
    while (vq->consumed != end) {
        const uint8_t *used = local + USED + 4 + 8 * (vq->consumed++ % 8);
        unsigned index = get(used);
        assert(index < 8 && get(used + 4) == 56);
        if (is("ring-changes")) {
            uint8_t *wire = model_memory(dsp_peer_ram(wire_rx(), RX_BUFFER));
            put((uint8_t *)model_memory(get(wire + index * 16)) + 12, UINT32_MAX);
            put(wire + USED + 4, UINT32_MAX);
        }
        uint64_t pointer;
        memcpy(&pointer, local + index * 16, 8);
        uint8_t *buffer = (void *)(uintptr_t)pointer;
        assert(get(buffer + 12) == 40 && get(buffer + 4) == 53);
        if (!dsp_link_live()) {
            late_dropped++;
        } else {
            consumed++;
            assert(smf_announce("other", 0x48, bind, offer, NULL) == -ENOENT);
            int result = smf_announce((const char *)buffer + 16, get(buffer + 48), bind, offer, NULL);
            assert(!result || result == -EALREADY);
        }
        /* rpmsg_virtio_return_buffer: back on the private avail ring, and no kick. In NuttX 12.10.0 the kick that
         * rpmsg_virtio_rx_callback should give afterwards cannot be reached (re-review R2); the transport has to see
         * these returns by itself. */
        local[132 + 2 * (vq->next_avail % 8)] = index;
        vq->next_avail++;
        memcpy(local + 130, &vq->next_avail, 2);
    }
}

/* The transport's one-shot timer (a NuttX watchdog timer on the target): it fires from io_sleep_ms once its time has
 * come, after rptun's worker has had its turn. */
static void (*timer_due)(void);
static uint32_t timer_at;
void dsp_host_timer(void (*due)(void), unsigned ticks)
{
    timer_due = due;
    timer_at = us + ticks * 1000;
}

static void timer(void)
{
    if (!timer_due || us < timer_at) return;
    void (*due)(void) = timer_due;
    timer_due = NULL;
    due();
}

static void tick_lands(void)                 /* the tick, at whatever instruction it pre-empts: the timer is due */
{
    assert(timer_due);
    void (*due)(void) = timer_due;
    timer_due = NULL;
    due();
}

/* The DSP as the device of ring 0: it takes the next buffer the AP has offered on the wire, as a real one does, and has
 * nothing to send in when there is none. */
static uint16_t device_taken, device_used;
static void device_reset(void)
{
    uint8_t *ring = model_memory(dsp_peer_ram(wire_rx(), RX_BUFFER + 8 * RX_SIZE));
    device_taken = device_used = 0;
    memcpy(ring + USED + 2, &device_used, 2);
}

static bool post_next(void)
{
    uint8_t *ring = model_memory(dsp_peer_ram(wire_rx(), RX_BUFFER + 8 * RX_SIZE));
    uint16_t offered;
    memcpy(&offered, ring + 130, 2);
    if (offered == device_taken) return false;
    unsigned id = ring[132 + 2 * (device_taken++ % 8)];
    assert(id < 8);
    uint8_t *buffer = model_memory(dsp_peer_ram(get(ring + 16 * id), RX_SIZE));
    memset(buffer, 0, 56);
    put(buffer, 0x48);
    put(buffer + 4, 53);
    put(buffer + 12, 40);
    memcpy(buffer + 16, "smf_m55c0_hifi4", sizeof "smf_m55c0_hifi4");
    put(buffer + 48, 0x48);
    put(ring + USED + 4 + 8 * (device_used % 8), id);
    put(ring + USED + 8 + 8 * (device_used % 8), 56);
    device_used++;
    memcpy(ring + USED + 2, &device_used, 2);
    uint8_t *record = model_memory(PEER_LIST), *control = model_memory(PEER_CTRL);
    put(record + 12 * control[2] + 8, 0xffffff02);
    control[2] = (control[2] + 1) % 5;
    doorbell |= 0x200;
    return true;
}

void dsp_host_rptun_stop(void)
{
    assert(!stopped && !worker_queued);      /* the fence: nothing queued, nothing running */
    free(vq);
    if (vq) live_objects--;
    vq = NULL;
    stopped = true;
}

void dsp_host_rptun_release_ids(void) { id_bitmap = 0; }

static void peer_head(uint8_t *p, unsigned command, unsigned size, unsigned id, unsigned action, unsigned flags)
{
    p[0] = command;
    p[1] = 0x40;
    p[2] = size;
    p[3] = 0x10 | size >> 8;
    p[4] = 1;
    p[5] = id;
    p[6] = action;
    p[7] = flags;
}

static void codec_request(bool start)
{
    /* The extension bits place the configuration at +40. */
    uint8_t p[56] = {0};
    peer_head(p, 0xf3, sizeof p, 0, start, 0x11);
    if (start) {
        put(p + 40, 16000);
        p[44] = 16;
        p[45] = 5;
        put(p + 48, 0x3d000);
    } else device_stop_pending = true;
    assert(!smf_receive(p, sizeof p));
}

#if BSP_DSP_TRIAL
static void follow_delay_ack(const uint8_t *request, unsigned delay)
{
    assert(!follow_ack.due);
    memcpy(follow_ack.request, request, sizeof follow_ack.request);
    follow_ack.due = boot_time_ms() + delay;
}
#endif

static void respond(const uint8_t *p, unsigned size, bool ok)
{
    uint8_t reply[112] = {0};
    unsigned cmd = p[0], copy = size;
    if (cmd == 0x90 || cmd == 0x92) size = copy = 8;
    if (cmd == 0x96) {
        assert(size == 60 && p[5] == source_id && p[6] == 1 && !strcmp((const char *)p + 48, "algo/params"));
        assert(!get(p + 8) && !get(p + 16) && !get(p + 28) && !get(p + 36));
        assert(get(p + 24) == 0x3a100040 && get(p + 32) == 0x3a100000 && get(p + 44) == 64);
        /* A refusal echoes the original request, including the path at +48. */
        if (ok) {
            size = 112;
            copy = 48;
            put(reply + 48, 0x85d7ca61u ^ (cycles - 1));
            if (get_calls == 2 && (is("refused") || (runtime_fault && !strcmp(runtime_fault, "licence"))))
                put(reply + 52, 17);
        }
    }
    memcpy(reply, p, copy);
    peer_head(reply, cmd + 1, size, p[5], p[6], (p[7] & 15) | (ok ? 0x20 : 0));
    reply[4] = p[4];
    if (cmd == 0x20) {
        uint32_t address = fifo_bus;
        if (is("bad-fifo-address")) address = 0x20101500;
        if (is("fifo-ring") || is("fifo-ring-psram")) address = wire_rx();
        if (is("fifo-ics")) address = DSP_ICS_FIRST;
        if (is("fifo-outside")) address = DSP_FIFO_END - 64;
        if (is("fifo-control")) address = 0x20afdc00;   /* aligned, the last 0x2400 bytes of the DSP's DRAM: over the channel pointer pair */
        if (is("fifo-unaligned")) address++;
        if (is("fifo-small")) put(reply + 32, FIFO_BYTES - 64);
        put(reply + 40, address);
        fifo_reply = address;
        if (is("pool-name")) memset(reply + 24, 0, 8);          /* a name the AP did not send: logged, taken */
        if (is("pool-echo")) put(reply + 16, 0x3a100040);       /* not the AP's request pointer: refused, logged */
    }
    assert(!smf_receive(reply, size));
}

/* What the real HiFi4 sent to image 211 after the licence Set: the request with the response bit, the routing
 * swapped, the length kept and the result in flags bit 5 (095, id 1d, selector 01, flags 20, 212 bytes). */
static unsigned set_replies;

static void set_reply(const uint8_t *p, unsigned size)
{
    if (is("set-silent")) return;                  /* nothing in the AP waits for it */
    uint8_t reply[512];
    assert(size <= sizeof reply);
    memcpy(reply, p, size);
    peer_head(reply, 0x95, size, p[5], p[6], (p[7] & 15) | (is("set-failed") ? 0 : 0x20));
    reply[4] = p[4];
    assert(!smf_receive(reply, size));
    set_replies++;
}

static struct { uint8_t data[512]; size_t bytes; } asleep_messages[2];
static unsigned asleep_message_count;

static void ack_ap(unsigned count)
{
    uint8_t *control = (uint8_t *)(uintptr_t)ap_ptr(get(slot));
    while (count-- && control[0] != control[2]) control[0] = (control[0] + 1) % 5;
    doorbell |= 0x40;
    assert(irq[79]);
    irq[79]();
}

static void partial_ack(void)
{
    ack_ap(5);
    assert(!dsp_host_link_notify(ids_now[2]) && !dsp_host_link_notify(ids_now[2]));
    const uint8_t *control = ap_ptr(get(slot));
    unsigned tokens = ap_tokens, write = control[2];
    ack_ap(1);
    assert(ap_tokens == tokens + 1 && control[2] == write && control[0] != write);
    ack_ap(1);
    assert(ap_tokens == tokens + 1 && control[0] == write && !dsp_link_error());
    puts("PASS: partial TX ACK repeats the kick without publishing a record");
}

static int offer(void *arg, const uint8_t *p, size_t bytes)
{
    assert(!arg);
#if BSP_DSP_TRIAL
    assert(!serve_on_phone);
    if (serve_case) serve_smf_count++;
#endif
    if (parked) {
        assert(asleep_message_count < sizeof asleep_messages / sizeof *asleep_messages && bytes <= sizeof asleep_messages[0].data);
        memcpy(asleep_messages[asleep_message_count].data, p, bytes);
        asleep_messages[asleep_message_count++].bytes = bytes;
        assert(!dsp_host_link_notify(ids_now[2]));
        return (int)bytes;
    }
    if (bytes == 5) {
        assert(p[0] == 0 && get(p + 1) == 0x23c1d000);
        return 5;
    }
    assert(p[1] == 0x10 && ((p[3] >> 4) == 4) && (get(p) >> 16 & 0xfff) == bytes && p[4]);
    switch (p[0]) {
    case 0x90:
        assert(p[7] == 0x40 && !get(p + 8) && !get(p + 12) && !get(p + 16) && !get(p + 20));
        if (p[5] == 0x1d || p[5] == 0x1c) {
            assert(!sink && !source && !codec && !allocated);
            bool skip_vote = is("sysfreq-skip") || is("clock-skip");
#if BSP_DSP_TRIAL
            skip_vote |= follow_low;
#endif
            if (skip_vote) {
                assert(!sysfreq_votes[SYSFREQ_USER_RECORDER]);
                assert(sysfreq_level() == (is("sysfreq-skip") ? SYSFREQ_LEVEL_RECORDER : 0x0b));
                skipped_cycles++;
            } else assert(sysfreq_votes[SYSFREQ_USER_RECORDER] == SYSFREQ_LEVEL_RECORDER &&
                          sysfreq_requests == cycles - skipped_cycles + 1 && "source Add received before recorder vote");
            source = true;
            source_remove_due = true;
            sink_remove_due = false;
            device_stop_pending = false;
            cycles++;
            get_calls = 0;
            source_id = p[5];
            channels = source_id == 0x1c ? 2 : 1;
            assert(bytes == 63 && !memcmp(p + 24, channels == 2 ? "mic0\0\0\0" : "mic1\0\0\0", 8));
            assert((channels == 2 ? up_mode == 2 || up_mode == 3 : up_mode == 4)
                   && !strcmp((const char *)p + 32, "upalgop=[opOther0=#0x3a105000]"));
            if (is("unknown")) {                   /* no stock service takes it: dropped, the capture goes on */
                uint8_t message[8];
                peer_head(message, 0x77, sizeof message, 0, 0, 0);
                assert(!smf_receive(message, sizeof message));
            }
            if (is("hook-replies")) {
                uint8_t message[72] = {0};
                peer_head(message, 0x31, sizeof message, 0, 1, 0x20);
                assert(!smf_receive(message, sizeof message));
                peer_head(message, 0x33, sizeof message, 0, 1, 0x20);
                assert(!smf_receive(message, sizeof message));
            }
            if (is("job")) {                       /* StreamClient::Job: hold */
                uint8_t message[8];
                peer_head(message, 0xf1, sizeof message, 0, 1, 0);
                assert(!smf_receive(message, sizeof message));
            }
#if BSP_DSP_TRIAL
            if (follow) {
                assert((channels == 2) == follow_mode_set && "Mode Set must precede stereo Add, with no Set for mono");
                assert(cycles == 1 || (serve_release_verified && !follow_ack.due));
                follow_mode_set = false;
                follow_first = 0;
                printf("follow add n=%u id=%02x mode=%u ms=%lu\n", cycles, source_id, up_mode,
                       (unsigned long)boot_time_ms());
                if (cycles == 2) {
                    if (is("serve-switch-start-fault")) {
                        respond(p, bytes, false);
                        break;
                    }
                    if (is("serve-switch-source-timeout")) {
                        codec_request(true);
                        break;
                    }
                }
                if (channels == 2 && (is("serve-follow-late") || is("serve-switch-timeout")) && cycles == 2) {
                    /* Late case: 1650 ms of verified removal, 840 ms
                     * to answer this Add, and 10 ms to the first frame. */
                    unsigned delay = is("serve-follow-late") ? 840 : 400;
                    follow_delay_ack(p, delay);
                    serve_codec_start_due = follow_ack.due;
                    break;
                }
            }
            if (is("serve-refused")) {
                respond(p, bytes, false);
                break;
            }
            if (is("serve-early") || ((is("serve-start-hang") || is("serve-capture-hang")) && cycles == 1)) {
                serve_codec_start_due = boot_time_ms() + 15;
            } else
#endif
            if (!is("no-codec") && !is("no-source") && !(cycles == 2 && is("no-second-start")))
                codec_request(true);
            if (!is("no-source") && !(cycles == 2 && is("no-second-start"))) respond(p, bytes, true);
        } else {
            assert(p[5] == 0x12 && codec);
            assert(!memcmp(p + 24, "arec2\0\0", 8));
            const char *options = (const char *)p + 32;
            assert(!strncmp(options, "sink=[cboutput=#0x", 18) && strstr(options, ",priv=#0x"));
            options = strstr(options, "],fmt=");
            assert(options);
            options += 2;
            pcm = strstr(options, "keys=pcm") != NULL;
#if BSP_DSP_TRIAL
            unsigned bitrate, dms;
#endif
            if (pcm) {
                const char *want = channels == 2 ?
                    "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=pcm,imin=#2400]" :
                    "fmt=[rate=#16000,ch=#1,bits=#16,width=#2],enc=[keys=pcm,imin=#2400]";
                assert(!strcmp(options, want));
            } else {
#if BSP_DSP_TRIAL
                if (!recorder_opus(options, &bitrate, &dms)) {
                    /* The AP can still allocate and remove its local FIFO
                     * before it collects the refused remote Add. */
                    sink = sink_remove_due = true;
                    period = 0;
                    if (follow) printf("follow recorder refused n=%u\n", cycles);
                    respond(p, bytes, false);
                    break;
                }
                if (follow_capture_after && channels == 2)
                    assert(dms == 200 && "capture inherited the serve rate");
                if (follow && channels == 2)
                    printf("follow recorder n=%u br=%u dms=%u\n", cycles, bitrate, dms);
#else
                const char *want = channels == 2 ?
                    "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=opus,br=#96000,dms=#200,ch=#2,haveHead=#1,application=#2048]" :
                    "fmt=[rate=#16000,ch=#1,bits=#16,width=#2],enc=[keys=opus,br=#32000,dms=#600,haveHead=#0]";
                assert(!strcmp(options, want));
#endif
            }
            frame_bytes = pcm ? 2400 : channels == 2 ? 248 : 240;
#if BSP_DSP_TRIAL
            period = pcm ? 2400 / (32 * channels) : dms / 10;
#else
            period = pcm ? 2400 / (32 * channels) : channels == 2 ? 20 : 60;
#endif
            sink = true;
            sink_remove_due = true;
            due = boot_time_ms() + (is("late-first-frame") ? 1000 : 10);
            bool reply_add = !is("no-recorder");
#if BSP_DSP_TRIAL
            /* The stop and source Add take 3100 ms. Suppress the recorder
             * Add reply so the phone's 4000 ms budget expires first. */
            if (follow && is("serve-switch-timeout") && cycles == 2) reply_add = false;
#endif
            if (reply_add) respond(p, bytes, true);
            uint8_t event[32] = {0};
            peer_head(event, 0xff, sizeof event, 0x12, 2, 0x02);
            event[26] = 4;
            assert(!smf_receive(event, sizeof event));
        }
        break;
    case 0x96:
        assert(source && codec && !sink && bytes == 60);
        assert(get_calls < 2);
        get_calls++;
        if (!((get_calls == 1 && is("no-challenge")) || (get_calls == 2 && is("no-status"))))
            respond(p, bytes, !(get_calls == 1 && is("get-refused")));
        break;
    case 0x94:
        if (bytes == 44) {
            assert(p[5] == 0x1c && p[6] == 1 && !get(p + 8) && !get(p + 12));
            assert(get(p + 16) == 8 && get(p + 20) == 8 && !memcmp(p + 24, "EDOM", 4));
            assert(get(p + 28) == up_mode && (up_mode == 2 || up_mode == 3));
            assert(!strcmp((const char *)p + 32, "algo/params"));
#if BSP_DSP_TRIAL
            if (follow) {
                assert(!source && !sink && !codec && !follow_mode_set);
                follow_mode_set = true;
                printf("follow mode command=094 id=1c selector=1 mode=%u ms=%lu\n", up_mode,
                       (unsigned long)boot_time_ms());
            }
#endif
            if (sink) mode_changes++;
            set_reply(p, bytes);
            break;
        }
        assert(source && codec && !sink && bytes == 212 && p[5] == source_id && p[6] == 1);
        assert(!get(p + 8) && !get(p + 12) && get(p + 16) == AUTH_BYTES && get(p + 20) == AUTH_BYTES);
        assert(!memcmp(p + 24, expected[cycles - 1], AUTH_BYTES));
        assert(!strcmp((const char *)p + 200, "algo/params"));
        assert(get_calls == 1);
#if BSP_DSP_TRIAL
        if (follow) printf("follow licence n=%u id=%02x ms=%lu\n", cycles, source_id, (unsigned long)boot_time_ms());
#endif
        if (is("set-send")) return -ENOMEM;
        set_reply(p, bytes);
        break;
    case 0x20:
        assert(sink && !allocated && bytes == 48 && p[7] == 2 && !memcmp(p + 24, "arec2\0\0", 8));
        assert(get(p + 8) == 0x5a5a5a5a && get(p + 12) == 0x5a5a5a5a && get(p + 16) == 0x3a100080);
        assert(get(p + 32) == FIFO_BYTES && get(p + 36) == 64 && !get(p + 40));
#if BSP_DSP_TRIAL
        if (follow) {
            fifo_bus = FIFO_BUS + (cycles - 1) * FIFO_BYTES;
            fifo = model_memory(fifo_bus);
        }
#endif
        memset(fifo, 0, FIFO_BYTES);
        if (is("fifo-dirty") || is("fifo-bad-header")) memset(fifo, 0xa5, 0x40);
        if (is("fifo-bad-header")) put(fifo, 0x55aa5a5a);
        put(fifo + 0x140, 0x55aa5a5a);
        put(fifo + 0x150, 1);
        put(fifo + 0x170, 0x55aa5a5a);
        allocated = true;
        frames = produced = frame_stamp = 0;
        capture_round_done = false;
        if (!is("no-pool")) respond(p, bytes, true);
        break;
    case 0x92:
        assert(bytes == 16);
        if (p[5] == 0x12) {
            assert(sink && source && !memcmp(p + 8, "arec2\0\0", 8));
            sink = false;
#if BSP_DSP_TRIAL
            if (follow && cycles == 1 && follow_abandoned_case()) {
                follow_stop_began = boot_time_ms();
                follow_delay_ack(p, 900);
                break;
            }
            if (follow && cycles == 1 && (is("serve-follow-late") || is("serve-switch-timeout"))) {
                follow_delay_ack(p, is("serve-follow-late") ? 800 : 900);
                break;
            }
#endif
            if (!(is("no-first-stop") && cycles == 1) && !(is("no-second-stop") && cycles == 2)) {
                respond(p, bytes, true);
                sink_remove_due = false;
            }
        } else {
            assert(source && !sink && p[5] == source_id && !memcmp(p + 8, channels == 2 ? "mic0\0\0\0" : "mic1\0\0\0", 8));
#if BSP_DSP_TRIAL
            if (follow) {
                printf("follow remove n=%u id=%02x ms=%lu\n", cycles, source_id, (unsigned long)boot_time_ms());
                if (is("serve-switch-stop-fault")) break;
                if (cycles == 1 && follow_abandoned_case()) {
                    source = false;
                    removed++;
                    follow_delay_ack(p, 900);
                    serve_codec_stop_due = boot_time_ms() + 1800;
                    break;
                }
                if (cycles == 1 && (is("serve-follow-late") || is("serve-switch-timeout"))) {
                    source = false;
                    removed++;
                    unsigned delay = is("serve-follow-late") ? 850 : 900;
                    follow_delay_ack(p, delay);
                    serve_codec_stop_due = boot_time_ms() + (is("serve-follow-late") ? delay : 1800);
                    break;
                }
            }
            if (is("serve-capture-failed") && cycles == 1) break;  /* The remote source remains live until reset. */
#endif
            source = false;
            removed++;
#if BSP_DSP_TRIAL
            /* After the unsolicited Device stop the codec is already off.
             * Delay the source Remove reply for a read, or lose it entirely. */
            if (is("serve-release-failed")) break;
            if (is("serve-fault")) io_sleep_ms(5);
#endif
            if (codec) {
#if BSP_DSP_TRIAL
                if (serve_case) serve_codec_stop_due = boot_time_ms() + 25;
                else
#endif
                codec_request(false);
            }
            respond(p, bytes, true);
            source_remove_due = false;
#if BSP_DSP_TRIAL
            if (follow) printf("follow remove ack n=%u id=%02x ms=%lu\n", cycles, source_id, (unsigned long)boot_time_ms());
#endif
            if (is("sleep-between")) request_sleep(0x81, 0x900000);
#if !BSP_DSP_TRIAL
            if (is("sleep") && removed == 4) {
                regs[SLEEP_CMU] = 0xf249;
                regs[GRANT_CMU] = 0x7a0e;
                request_sleep(0x81, 0x900000);
                sleep_companion = 0x81;
            }
#endif
        }
        break;
    case 0x22:
        assert(!sink && allocated && bytes == 24);
        assert(!get(p + 8) && !get(p + 12) && "FIFO Free name must be zero");
        assert(get(p + 16) == fifo_bus && !get(p + 20));
        unsigned read = get(fifo + 0x44);
        unsigned per_ring = 8192 / frame_bytes;
#if BSP_DSP_TRIAL
        if (serve_phone_running && channels == 2) {
            if (follow) {
                assert(read <= frames && get(fifo + 0x48) == (read ? serve_ends[read - 1] : 0));
            } else {
                assert(read && read == frames - 1 && get(fifo + 0x48) == serve_ends[read - 1]);
            }
        } else
#endif
        if (read)
            assert(get(fifo + 0x48) == (read - 1) / per_ring * 8192 + ((read - 1) % per_ring + 1) * frame_bytes);
        allocated = false;
        freed++;
#if BSP_DSP_TRIAL
        if (follow) memset(fifo, 0xa5, FIFO_BYTES);
#endif
        if (is("free-reply")) respond(p, bytes, true);     /* a pool server that answers a free (0x023) */
        if (is("job")) {                           /* StreamClient::Job: release */
            uint8_t message[8];
            peer_head(message, 0xf1, sizeof message, 0, 0, 0);
            assert(!smf_receive(message, sizeof message));
        }
        break;
    default:
        assert(0 && "unexpected SMF command");
    }
    return (int)bytes;
}

static void produce(void)
{
    if (!sink || !period || !allocated || get(fifo + 0x40) != 0x55aa5a5a || fifo[0x50] != 1 || boot_time_ms() < due ||
        is("no-first-frame") || (is("no-second-frames") && cycles == 2) ||
        ((is("empty-window") || is("serve-empty") || (is("serve-switch-part-clock") && cycles == 1)) && frames == 1) ||
        (frames == 7 && (is("stall") || (cycles == 2 && is("second-stall")))))
        return;
    if (runtime_fault && !strcmp(runtime_fault, "stall")) return;
#if BSP_DSP_TRIAL
    if (frames == 16 && is("serve-silent")) return;
    if (frames == 16 && (is("serve-fault") || is("serve-release-failed"))) {
        assert(codec && !device_stop_pending);
        codec_request(false);
        return;
    }
    if (serve_phone_running && channels == 2) {
        unread_start = unread_end = 0;
        frame_bytes = 248;
        if (is("serve-all-odd") || (is("serve-odd-size") && frames < 40) ||
            (is("serve-switch-odd-first") && !frames)) frame_bytes = 200;
        if (frames == 40 && (is("serve-odd-big") || serve_bad_address())) frame_bytes = 512;
        if (is("serve-rate-odd-size") && frames == 10) frame_bytes = 200;
    }
#endif
    bool slow_pace = is("slow-pace");
    due += slow_pace ? 112 : period;
    unsigned offset = produced % 8192;
    if (8192 - offset < frame_bytes) {
        produced += 8192 - offset;
        offset = 0;
    }
    uint8_t *d = fifo + 0x180 + frames % 16 * 40;
    uint8_t *packet = fifo + 0x400 + offset;
    if (direct_capture) {
        uint32_t at = 0x20aa4000 + offset;
        put(d + 16, at);
        packet = model_memory(at);
    }
    if (pcm) {
        for (unsigned i = 0; i < frame_bytes; i += 2 * channels) {
            packet[i] = 0xe8; packet[i + 1] = 3;        /* 1000 LE */
            if (channels == 2) {
                packet[i + 2] = 0x30; packet[i + 3] = 0xf8;  /* -2000 LE */
            }
        }
#if BSP_DSP_TRIAL
    } else if (channels == 2 && frame_bytes != 248) {
        memset(packet, 0x61, frame_bytes);
        /* Even a bounded or partial read of a skipped payload must fail the test. */
        unread_start = fifo_bus + DSP_PSRAM_ALIAS + 0x400 + offset;
        unread_end = unread_start + frame_bytes;
#endif
    } else if (channels == 2) {
        memset(packet, 0x61, 8);
        memcpy(packet + 8, stereo_packet, sizeof stereo_packet);
#if BSP_DSP_TRIAL
        if (serve_phone_running) {
            static const uint8_t prefix[] = {0, 0, 0, 0xf0, 1, 0, 0, 0};
            memcpy(packet, prefix, sizeof prefix);
        }
        unsigned rate = period / 20 - 1;
        unsigned format = !rate || is("serve-rate-odd-header") ? 0 : is("serve-rate-celt") ? 3 : rate;
        unsigned form = format == 1 || format == 2 ? stereo_mix[frames % (sizeof stereo_mix / sizeof *stereo_mix)] : 0;
        packet[8] = stereo_formats[format][form].toc;
        if (stereo_formats[format][form].count) packet[9] = stereo_formats[format][form].count;
        if (stereo_formats[format][form].padding) packet[10] = stereo_formats[format][form].padding;
        if (is("serve-rate-odd-prefix")) {
            for (unsigned i = 0; i < 8; i++) packet[i] = 0xa1 + i;
            packet[8] = 0x57;  /* 40 ms SILK frames cannot make a 60 ms packet. */
            packet[9] = 1;
        }
#endif
    } else {
        memset(packet, 0x5d, 240);
        /* One 60 ms SILK wideband frame, code 3, with padding. */
        packet[0] = is("bad-head") ? 0xff : 0x5b;
        packet[1] = 0x41;
        packet[2] = 4;
    }
#if BSP_DSP_TRIAL
    if (serve_phone_running) {
        assert(!pcm && frames < sizeof serve_fixtures / sizeof *serve_fixtures);
        serve_ends[frames] = produced + frame_bytes;
        if ((is("serve-odd-opus") && frames == 40) || (is("serve-odd-gaps") && frames == 149)) {
            packet[8] = 0x5b;       /* Mono TOC after the stereo prefix. */
            packet[9] = 0x41;
            packet[10] = 4;
        }
        if (frame_bytes == (channels == 2 ? 248u : 240u)) {
            packet[frame_bytes - 1] = frames + 1;
            if (follow) {
                packet[frame_bytes - 2] = (frames + 1) >> 8;
                packet[frame_bytes - 3] = cycles;
            }
            memcpy(serve_fixtures[frames], packet + frame_bytes - AUDIO_DSP_OPUS_BYTES, AUDIO_DSP_OPUS_BYTES);
        }
    }
#endif
    put(d + 0, is("headed-packet") ? 248 : frame_bytes);
    put(d + 8, frames - 2 + ((is("gap") || is("serve-gap")) && cycles == 1 && frames >= 3));
#if BSP_DSP_TRIAL
    if (is("serve-switch-odd-first") && cycles == 1 && frames == 3) frame_stamp += 120;
    if (is("serve-switch-odd-first") && cycles == 1 && frames >= 3) put(d + 8, frames - 1);
#endif
    put(d + 12, frame_stamp);
    frame_stamp += is("steps-clip") && !frames ? 12345 : slow_pace ? ((frames + 1) % 5 ? 112 : 125) : period;
#if BSP_DSP_TRIAL
    if (is("serve-rate-late") && channels == 2 && period == 60) {
        if (frames == 10) frame_stamp += 50;  /* 110 ms to the next stamp. */
        if (frames == 20) frame_stamp += 70;  /* 130 ms to the next stamp. */
    }
#endif
    if (is("bad-map")) put(d + 16, 0x20101500);
    put(d + 20, 0x400 + offset + is("bad-place"));
    put(d + 24, is("bad-order") ? 8192 : produced);
#if BSP_DSP_TRIAL
    if (is("serve-odd-gaps") && frames == 149) {
        put(d + 8, frames - 1);
        put(d + 12, frame_stamp + 40);
    }
    if (frames == 40) {
        if (is("serve-bad-order")) put(d + 24, produced + 8192);
        if (is("serve-bad-place")) put(d + 20, 0x401 + offset);
        if (is("serve-bad-direct")) put(d + 16, 0x20101500);
    }
#endif
    produced += frame_bytes;
    put(fifo + 0x148, produced);
    frames++;
    if (frames == 16 && is("serve-stall")) due += 1700 - period;
    put(fifo + 0x144, is("overrun") ? frames + 16 : frames);
}

int audio_codec_dsp_start(void)
{
#if BSP_DSP_TRIAL
    assert(!serve_on_phone);
#endif
    assert(!codec && !alone_open);
    if (is("codec-error")) return -EIO;
    codec = true;
    return 0;
}

void audio_codec_dsp_stop(void)
{
#if BSP_DSP_TRIAL
    assert(!serve_on_phone);
    if (serve_case && codec) {
        if (follow_stop_began && cycles == 1) {
            /* Both Removes and Device Stop arrived within their SMF bounds.
             * Preempt the worker in the local codec stop before it can verify
             * release. The race variant also outlasts the stream's Alone wait. */
            assert(device_stop_pending && !source_remove_due && !sink_remove_due);
            unsigned duration = is("serve-switch-abandoned-race") ? 11200 : 4500;
            while (boot_time_ms() - follow_stop_began < duration) io_sleep_ms(5);
            printf("follow verified stop took=%u\n", boot_time_ms() - follow_stop_began);
        }
        serve_release_ms = boot_time_ms();
        serve_release_verified = device_stop_pending;
        printf("serve codec release ms=%u\n", serve_release_ms);
    }
#endif
    forced_codec_stop = !device_stop_pending || !cpu_running || dsp_stop_fault();
    device_stop_pending = false;
    codec = false;
}

#if BSP_BTH
bool audio_codec_capture_open(void) { return codec || alone_open; }
static unsigned bth_told;               /* dsp.c tells the core's release code before every DSP start (bth.c, D5) */
void bth_dsp_starting(void) { bth_told++; }
#endif

bool bt_factory_classic(uint8_t address[6])
{
    if (is("no-factory")) return false;
    memcpy(address, classic, sizeof classic);
    return true;
}

int audio_alone_start(enum audio_source source_id, enum audio_pickup pickup)
{
    assert(source_id >= AUDIO_BONE && source_id <= AUDIO_BOTH && pickup <= AUDIO_AROUND);
#if BSP_DSP_TRIAL
    if (dsp_stop_fault()) return -EIO;
    assert(!codec && !alone_open);
    if (serve_case) {
        assert(serve_on_phone && !source && !sink && !allocated && (!serve_release_ms || serve_release_verified));
        if (serve_stereo_stream())
            assert(source_id == AUDIO_BOTH && pickup == (serve_around ? AUDIO_AROUND : AUDIO_AHEAD));
        if (follow) assert(source_id == follow_source && pickup == follow_pickup && "Alone must use the open's source and pickup");
        serve_alone_starts++;
        printf("serve alone start ms=%u released=%u\n", (unsigned)boot_time_ms(), serve_release_ms);
    }
#else
    assert(after_reset && !codec && !alone_open);
#endif
    alone_channels = source_id == AUDIO_BOTH ? 2 : 1;
    alone_open = true;
    return 0;
}

void audio_alone_stop(void) { alone_open = false; }
void audio_alone_pickup(enum audio_pickup pickup) { (void)pickup; }
void audio_alone_status(struct audio_status *out)
{
    memset(out, 0, sizeof *out);
    out->running = alone_open;
#if BSP_DSP_TRIAL
    out->waits = follow_alone_waits;
#endif
}
int audio_alone_read(int16_t *samples, int timeout)
{
    (void)timeout;
    assert(!codec && alone_open);
#if BSP_DSP_TRIAL
    if (follow_takeover_case()) {
        /* Model the next 10 ms of samples arriving on the AP's capture clock. */
        if (!follow_alone_read_ms) follow_alone_read_ms = boot_time_ms();
        follow_alone_read_ms += 10;
        assert(follow_alone_read_ms > boot_time_ms());
        io_sleep_ms(follow_alone_read_ms - boot_time_ms());
        if (boot_time_ms() < follow_alone_read_ms) return -ETIMEDOUT;
        follow_alone_waits++;
    } else
#endif
    us += 10000;
    memset(samples, 0, alone_channels * AUDIO_FRAME * sizeof *samples);
    return 0;
}

uint32_t io_irq_save(void) { return 0; }
void io_irq_restore(uint32_t flags) { assert(!flags); }
void io_log(const char *format, ...) { (void)format; }

#if BSP_DSP_TRIAL
int rayneo_link_send_sound(uint8_t business, const void *payload, size_t size, unsigned bound)
{
    assert(!lock_depth && business == RAYNEO_LINK_ASSISTANT);
    const uint8_t *message = payload;
#else
static int sound(const uint8_t *message, size_t size, unsigned bound)
{
#endif
    const uint8_t header[] = {8, 1, 16, 59, 34, 0xf0, 1};
#if BSP_DSP_TRIAL
    if (follow) {
        assert(serve_on_phone && phone_open);
        bool stereo = follow_source == AUDIO_BOTH;
        assert(size > sizeof header && !memcmp(message, header, 5));
        assert((message[5] & 0x80) && message[6] == 1);
        unsigned bytes = (message[5] & 0x7f) + 128;
        size_t at = sizeof header + bytes;
        assert(at <= size);
        const uint8_t *packet = message + sizeof header;
        assert(!!(packet[0] & 4) == stereo && "packet kind must agree with the open");
        if (follow_sequence) {
            assert(at + 2 <= size && message[at++] == 0x28);
            unsigned seq = message[at++];
            if (seq & 0x80) {
                assert(at < size);
                seq = (seq & 127) | (unsigned)message[at++] << 7;
            }
            assert(seq == follow_sequence);
        }
        if (stereo || alone_open) {
            unsigned mode = stereo ? (follow_pickup == AUDIO_AROUND ? 0x28 : 0x18) : 0;
            unsigned mask = !stereo && alone_open ? 3 : 0;
            if (!stereo && alone_open) mode |= 4;  /* tagged mono on Alone carries VPU/VAD bits */
            assert(at + 2 <= size && message[at++] == 0x30 && (message[at++] & ~mask) == mode);
        }
        assert(at == size && "field 6 must agree with the open");
        unsigned frame_ms = 20 * (follow_rate + 1);
        if (alone_open) {
            assert(!codec);
            if (follow_takeover_case()) {
                assert(stereo && phone_dsp && follow_sequence == phone_dsp + phone_alone);
                assert(bound == (500 + frame_ms - 1) / frame_ms);
                assert(packet[0] == (follow_rate ? 0xbf : 0xbc) && "Alone packet duration must agree with the open");
                if (follow_rate) assert(packet[1] == 3 && bytes == 239);
                else assert(bytes == 240);
                if (phone_alone) assert(boot_time_ms() - follow_alone_packet_ms == frame_ms);
                follow_alone_packet_ms = boot_time_ms();
            }
            follow_sequence++;
            phone_alone++;
            return 0;
        }
        assert(codec && follow_first && bytes == AUDIO_DSP_OPUS_BYTES);
        assert(up_mode == (stereo ? follow_pickup == AUDIO_AROUND ? 3 : 2 : 4) && "graph pickup must agree with the open");
        if (stereo) assert(period == frame_ms && "recorder cadence must agree with the open");
        assert(bound == (stereo ? (500 + frame_ms - 1) / frame_ms : 34u));
        unsigned index = packet[237] == cycles ? (unsigned)packet[238] << 8 | packet[239] : 0;
        if (follow_queue_next && follow_queue_next <= follow_queue_last) {
            assert(index == follow_queue_next && "stereo queue must retain the newest eight in order");
            follow_queue_next++;
        }
        assert(index > serve_last_packet && index <= frames && !memcmp(packet, serve_fixtures[index - 1], bytes));
        serve_last_packet = index;
        if (stereo) {
            follow_stereo_packets++;
            if (packet[0] == 0x5f && packet[1] == 0x41) follow_stereo_forms |= 1;
            if (packet[0] == 0x5f && packet[1] == 0x01) follow_stereo_forms |= 2;
            if (packet[0] == 0x5c) follow_stereo_forms |= 4;
            if (is("serve-rate-celt")) assert(packet[0] == 0xbf && packet[1] == 0x43);
            if (is("serve-rate-odd-header")) assert(packet[0] == 0xbc);
            if (!follow_sequence) {
                follow_stereo_ms = boot_time_ms() - follow_asked;
                printf("follow first stereo packet took=%u\n", follow_stereo_ms);
            }
        } else {
            if (follow_open_number == 1) follow_wake_packets++;
            if (follow_closes == 2 && boot_time_ms() - follow_asked < 3000) follow_mono_packets++;
        }
        if (follow_sequence && !follow_queue_case()) {
            unsigned elapsed = boot_time_ms() - follow_packet_ms;
            assert(elapsed == period || (is("serve-rate-odd-size") && index == 12 && elapsed == 2 * period));
        }
        follow_packet_ms = boot_time_ms();
        follow_sequence++;
        phone_dsp++;
        return 0;
    }
    if (is("serve-relink") || is("serve-mono")) {
        assert(serve_on_phone && bound == 34 && !memcmp(message, header, 5));
        if (alone_open) {
            assert(!codec && (size == sizeof header + 239 || size == sizeof header + 240));
            assert(message[5] == (128 | (size - sizeof header) % 128) && message[6] == 1);
            phone_alone++;
        } else {
            assert(codec && size == sizeof header + 240 && !memcmp(message, header, sizeof header));
            serve_check_packet(message + sizeof header);
            phone_dsp++;
        }
        return 0;
    }
    if (serve_stereo_stream()) {
        unsigned seq = phone_dsp + phone_alone;
        size_t at = sizeof header + AUDIO_DSP_OPUS_BYTES;
        assert(serve_on_phone && phone_open && bound == 25 && size == at + 2 + (seq ? 2 + (seq >= 128) : 0));
        assert(!memcmp(message, header, sizeof header));
        bool odd_header = !alone_open && ((is("serve-odd-opus") && serve_last_packet == 40) ||
                                         (is("serve-odd-gaps") && serve_last_packet == 149));
        assert(message[7] == (odd_header ? 0x5b : 0xbc));
        if (seq) {
            assert(message[at++] == 0x28 && message[at++] == (uint8_t)seq);
            if (seq >= 128) assert(message[at++] == 1);
        }
        assert(message[at] == 0x30 && message[at + 1] == (serve_around ? 0x28 : 0x18));
        if (alone_open) {
            assert(!codec && alone_channels == 2);
            phone_alone++;
            if (is("serve-link-refused")) return phone_alone == 1 ? 3 : -ENOTCONN;
        } else {
            assert(codec);
            serve_check_packet(message + sizeof header);
            phone_dsp++;
            if (is("serve-link-refused")) {
                if (phone_dsp >= 10 && phone_dsp < 15) return 2;
                if (phone_dsp == 30) return -ENOTCONN;
            }
        }
        return 0;
    }
#endif
    assert(bound == 25 && size >= sizeof header + 240 && !memcmp(message, header, sizeof header));
    if (alone_open) {
        assert(!codec);
        phone_alone++;
    } else {
        assert(codec && !memcmp(message + 7, stereo_packet, sizeof stereo_packet));
        assert(message[size - 2] == 0x30 && message[size - 1] == (mode_changes > 1 ? 0x28 : 0x18));
        phone_dsp++;
    }
    if (messages) {
        fputc(size & 255, messages);
        fputc(size >> 8, messages);
        fwrite(message, 1, size, messages);
    }
    return 0;
}

static void reply(const uint8_t *data, size_t size)
{
    assert(data[0] == 0xb3);
    if (data[1] == 1) { assert(!phone_open); phone_open = true; }
#if BSP_DSP_TRIAL
    if (serve_case && data[1] == 3) serve_closed++;
    if (follow) {
        assert(serve_on_phone);
        if (data[1] == 1) {
            follow_events++;
            follow_sequence = serve_last_packet = 0;
            assert(alone_open || (codec && follow_first && follow_attach_cycle == cycles));
            printf("follow OPENED n=%u ms=%lu\n", follow_events, (unsigned long)boot_time_ms());
        } else if (data[1] == 4) {
            assert(size == 15 && (data[11] || follow_events == follow_open_number));
            if (!data[11] && !alone_open) {
                unsigned length = 20 * (follow_rate + 1);
                assert(data[12] == follow_rate && data[13] == (500 + length - 1) / length && !data[14]);
            }
            follow_options++;
            printf("follow OPTIONS result=%u rate=%u ms=%lu\n", data[11], data[12], (unsigned long)boot_time_ms());
        }
        return;
    }
#endif
    if (data[1] == 4) assert(size == 15 && data[12] == 0);
}

static void nothing(void) {}
static void forget(void)
{
#if BSP_DSP_TRIAL
    if (follow && phone_open) {
        follow_closes++;
        printf("follow closed stream ms=%lu\n", (unsigned long)boot_time_ms());
    }
#endif
    phone_open = false;
}

/* The audio worker's priority, as dsp_priority sees it: a cold start must drop below the watchdog's feeders. */
static int host_priority = 110;
static unsigned cold_sleeps, work_since_sleep;
int dsp_priority(int priority)
{
    int had = host_priority;
    if (had > priority) host_priority = priority;
    return had;
}
void dsp_priority_restore(int had) { if (had > host_priority) host_priority = had; }

#if BSP_DSP_TRIAL
size_t bt_trial_words(char *out, size_t size)
{
    assert(!worker_store && !lock_depth && host_priority == DSP_COLD_PRIORITY);
    if (holding || wfi_watching) {
        memset(out, 'f', size - 1);
        out[size - 1] = '\0';
        return 300;
    }
    if (is("banks24-truncate")) return snprintf(out, size, "bt %0300d", 0);
    return snprintf(out, size, "bt rx=12 tx=34 spur=0 free=4 flags=01234567 head=00000000 d0=00000000/00000001/12/abcdef00");
}
#endif

static void advance_peer(uint32_t ms)
{
    slices += ms == 1;
    work_since_sleep = 0;
    if (host_priority != 110) {
        assert(host_priority == DSP_COLD_PRIORITY);
        cold_sleeps++;
    }
    us += ms * 1000;
    if (sleep_before_open && ms == 2 && cpu_running && !parked)
        request_sleep(0x81, 0x900000);
    if (parked && wake_at && us >= wake_at) {
        peer_wake();
        if (!parked && asleep_message_count) {
            ack_ap(5);
            unsigned count = asleep_message_count;
            asleep_message_count = 0;
            for (unsigned i = 0; i < count; i++) {
                size_t bytes = asleep_messages[i].bytes;
                assert(offer(NULL, asleep_messages[i].data, bytes) == (int)bytes);
            }
        }
    }
    worker();
    timer();
    if (is("pace-rounds") && sink && frames == 3 && !capture_round_done && !parked) {
        capture_round_done = true;
        request_sleep(0x81, 0x900000);
        peer_wake();
    }
    if (!parked) produce();
#if BSP_DSP_TRIAL
    if ((is("hold") || is("hold-slp-skipped")) && cpu_running && ms == 2000 && last_sleep_boot < boots) {
        struct dsp_trial_status status;
        dsp_trial_status(&status);
        if (status.rung == 8 && !status.part) request_sleep(0x81, 0x900000);
    }
    if (is("hold") && holding && parked && !wake_irqs) {
        peer_wake();
        request_sleep(0x80, 0x900000);
    }
#endif
    if (is("watchdog") && kicked && irq[12]) irq[12]();
    if (!virtio || stopped || parked) {
#if BSP_DSP_TRIAL
        if ((is("hold") || is("hold-slp-skipped")) && parked && !ready && announced && !holding && !probing && ms == 5)
            wake_at = us + 200;
#endif
        return;
    }
    if (!announced && !is("no-name")) {
        unsigned before = notices;
        assert(irq[76]);
        post_name(0);
        saved_rx();
        assert(notices == before + 1 || dsp_link_error());
        /* Re-review R5: the interrupt that found a link error has masked both of the link's lines before it returned. */
        if (dsp_link_error()) assert(!irq[76] && !irq[79]);
        announced = true;
    } else if (announced && !ready && !is("no-ready")) {
        ics[0xf] |= 0x10;
        ready = true;
    } else if (ready && !received && boots == 1 && !is("no-message")) {
        uint8_t private[] = {0, 0, 0xd0, 0xc1, 0x23};
        uint8_t media[] = {0xf3, 0x40, 8, 0x10, 1, 2, 1, 0};
        if (is("bad-message")) media[2] = 9;
        assert(!smf_receive(private, sizeof private));
        int result = smf_receive(media, sizeof media);
        if (result) dsp_peer_error(result);
        received = true;
    }
}

void io_sleep_ms(uint32_t ms)
{
#if BSP_DSP_TRIAL
    if (serve_on_phone) {
        serve_phone_sleep(ms);
        return;
    }
    if (holding || wfi_watching) assert(ms == 500 && dsp_trial_no_wfi() == holding);
#endif
    worker_store = true;
    advance_peer(ms);
    worker_store = false;
#if BSP_DSP_TRIAL
    if (follow_ack.due && boot_time_ms() >= follow_ack.due) {
        const uint8_t *p = follow_ack.request;
        if (p[0] == 0x92) {
            if (p[5] == 0x12) sink_remove_due = false;
            else {
                source_remove_due = false;
                printf("follow remove ack n=%u id=%02x ms=%lu\n", cycles, source_id, (unsigned long)boot_time_ms());
            }
        }
        respond(p, sizeof follow_ack.request, true);
        follow_ack.due = 0;
    }
    if (serve_codec_start_due && boot_time_ms() >= serve_codec_start_due) {
        serve_codec_start_due = 0;
        if (source) codec_request(true);
    }
    if (serve_codec_stop_due && boot_time_ms() >= serve_codec_stop_due) {
        serve_codec_stop_due = 0;
        codec_request(false);
    }
    if (serve_phone_running) {
        if (follow_waiting && (is("serve-follow-late") || follow_abandoned_case())) follow_queue_late();
        serve_phone_tick();
    }
#endif
}

uint32_t crc32part(const uint8_t *src, size_t len, uint32_t crc)
{
    if (len >= 4096) {                                  /* image, script and library sizes; not the 176-byte licence */
        work_since_sleep += len;
        assert(work_since_sleep <= SLICE_LIMIT);        /* finding 6: no long CRC without a sleep after each slice */
    }
    while (len--) {
        crc ^= *src++;
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (crc & 1 ? 0xedb88320 : 0);
    }
    return crc;
}

static int alone(void)
{
    assert(after_reset && (dsp_read(0x400850a8) & 0x3ff) == 0x3ff);
    assert(!(dsp_read(0x400001a0) & 0x80));  /* a verified stop has let the AXI port go */
    assert((dsp_read(0x40080148) & 0x07f807f8) == 0x07f80000);
    assert(!irq[12] && !irq[76] && !irq[78] && !irq[79]);
    assert(!virtio || stopped);
    assert(!cpu_running);
    assert(!codec);
    alone_count++;
    return is("no-samples") ? -ETIMEDOUT : 0;
}

static void load(const char *file, uint8_t *array, size_t bytes)
{
    FILE *f = fopen(file, "rb");
    assert(f && fread(array, 1, bytes, f) == bytes);
    fclose(f);
}

static void request(const char *text)
{
    audio_stream_request(text, strlen(text));
    audio_stream_run();
}

static void tcm_transport_cases(void)
{
    /* Initialize image identity and the PSRAM guards, then exercise the
     * subsequent start from its first physical open. */
    bootstrap_only = true;
    dsp_ladder(alone);
    bootstrap_only = false;
    uint32_t counts[DSP_TCM_SITES];
    assert(dsp_is_tcm(0x20a7ffff, 2) && dsp_is_tcm(0x20880000, 1) &&
           dsp_is_tcm(0x00880000, 1) && dsp_is_tcm(0x20cfffff, UINT32_MAX));
    assert(!dsp_is_tcm(0x20a80000, 0) && !dsp_is_tcm(0x20a7ffff, 1) &&
           !dsp_is_tcm(DSP_ICS_FIRST, 4096) && !dsp_is_tcm(0x21120000, 512));
    if (is("tcm-launch") || is("tcm-clear") || is("tcm-seed")) {
        sleep_before_open = is("tcm-launch");
        sleep_before_clear = is("tcm-clear");
        sleep_before_seed = is("tcm-seed");
        assert(dsp_start() == DSP_TCM_ASLEEP && parked);
        dsp_tcm_counts(counts);
        assert(counts[DSP_TCM_LAUNCH] == 3);
        assert(!dsp_stop());
        puts("PASS: launch refused three guarded attempts");
        return;
    }
    assert(!dsp_start());
    if (is("tcm-stale") || is("tcm-empty")) {
        if (is("tcm-empty")) {
            /* A duplicate transport notification schedules a tick with no new credit. */
            ack_ap(5);
            uint8_t *control = model_memory(PEER_CTRL);
            uint8_t *record = model_memory(PEER_LIST) + 12 * control[2];
            put(record + 4, 0);
            put(record + 8, 0xffffff02);
            control[2] = (control[2] + 1) % 5;
            doorbell |= 0x200;
            saved_rx();
        }
        request_sleep(0x81, 0x900000);
        unsigned access = tcm_accesses, acks = rx_acks;
        if (is("tcm-stale")) {
            doorbell |= 0x200;
            saved_rx();
            dsp_tcm_counts(counts);
            assert(rx_acks == acks + 1 && !(doorbell & 0x200) && counts[DSP_TCM_RX] == 1);
        } else {
            assert(timer_due);
            io_sleep_ms(1);
            assert(!timer_due);
        }
        assert(tcm_accesses == access && !dsp_link_error() && parked);
    } else if (is("tcm-rx-ack")) {
        sleep_on_ack = true;
        doorbell |= 0x200;
        saved_rx();
        assert(parked && !sleep_on_ack && !dsp_link_error());
    } else if (is("tcm-rx-refill")) {
        device_taken = device_used = 1;
        unsigned seen = notices, acks = rx_acks;
        assert(post_next());
        refill_on_notify = refill_on_ack = true;
        saved_rx();
        assert(notices == seen + 2 && rx_acks == acks + 1 && (doorbell & 0x200));
        saved_rx();
        assert(notices == seen + 3 && rx_acks == acks + 2 && !(doorbell & 0x200));
    } else if (is("tcm-return")) {
        ack_ap(5);
        device_taken = device_used = 1;  /* the name announcement used the first seed credit */
        assert(post_next());
        saved_rx();
        worker();
        unsigned access = tcm_accesses, tokens = ap_tokens;
        sleep_on_kick = true;
        io_sleep_ms(1);
        assert(parked && tcm_accesses > access && ap_tokens == tokens + 1 && !dsp_link_error());
    } else if (is("tcm-grant-late")) {
        /* An IRQ 7 handler preempted before its grant store: the peer is awake with the grant bit set. Its next
         * record must be read, not acknowledged unread. */
        ack_ap(5);
        device_taken = device_used = 1;  /* the name announcement used the first seed credit */
        request_sleep(0x81, 0x900000);
        assert(parked);
        resume_before_grant = true;
        peer_wake();
        resume_before_grant = false;
        assert(!parked && !sleep_request && (regs[GRANT_CMU] & 0x400) && !(regs[SLEEP_CMU] & DSP_SLEEP_BITS));
        unsigned seen = notices, access = tcm_accesses, acks = rx_acks;
        assert(post_next());
        saved_rx();
        dsp_tcm_counts(counts);
        assert(notices == seen + 1 && rx_acks == acks + 1 && tcm_accesses > access && !counts[DSP_TCM_RX] &&
               !dsp_link_error());
    } else if (is("tcm-arm")) {
        unsigned flags;
        assert(dsp_tcm_begin(&flags));
        arm_during_access = true;
        (void)dsp_read(DSP_CONTROL_FIRST);
        assert(arm_pending && !parked && sleep_request == 0x81);
        dsp_tcm_end(flags);
        assert(parked && !arm_pending && armed_after_section == 1);
    } else if (is("tcm-stop-restart")) {
        request_sleep(0x81, 0x900000);
        uint32_t control = get(slot);
        unsigned access = tcm_accesses;
        stop_no_tcm = true;
        assert(!dsp_stop() && tcm_accesses == access && get(slot) == control && get(slot + 4) == PEER_CTRL);
        stop_no_tcm = false;
        put(slot + 4, UINT32_MAX);       /* the next boot must replace the peer's pointer */
        unsigned before = boots;
        assert(!dsp_start() && get(slot) == control && get(slot + 4) == PEER_CTRL && boots == before + 1);
    }
    assert(!dsp_stop());
    printf("PASS: %s\n", scenario);
}

#if !BSP_DSP_TRIAL
static void tcm_service_cases(void)
{
    uint32_t counts[DSP_TCM_SITES];
    if (is("tcm-return-timeout")) {
        assert(!audio_start(AUDIO_BOTH, AUDIO_AHEAD));
        ack_ap(5);
        device_taken = device_used = 1;
        assert(post_next());
        saved_rx();
        worker();
        unsigned tokens = ap_tokens;
        request_sleep(0x81, 0x900000);
        io_sleep_ms(1);
        uint32_t first = boot_time_ms();
        while (boot_time_ms() - first < 1999) io_sleep_ms(1);
        assert(!dsp_link_error() && ap_tokens == tokens);
        io_sleep_ms(1);
        assert(dsp_link_error() == DSP_TCM_ASLEEP && ap_tokens == tokens);
        dsp_tcm_counts(counts);
        assert(counts[DSP_TCM_RETURN] >= 2000);
        assert(audio_dsp_tick() == 0 && alone_open && !cpu_running);
        puts("PASS: refused returns time out at two seconds and Alone serves");
        return;
    }
    direct_capture = is("tcm-direct");
    assert(!audio_start_opus(AUDIO_ARRAY, AUDIO_AHEAD));
    uint8_t packet[AUDIO_DSP_OPUS_BYTES];
    assert(audio_read_opus(packet) == -EAGAIN);       /* publish the media-format acknowledgment */
    io_sleep_ms(60);
    assert(get(fifo + 0x144) != get(fifo + 0x44));
    request_sleep(0x81, 0x900000);
    unsigned read = get(fifo + 0x44), accesses = tcm_accesses;
    assert(audio_read_opus(packet) == -EAGAIN && tcm_accesses == accesses && get(fifo + 0x44) == read);
    dsp_tcm_counts(counts);
    assert(counts[DSP_TCM_FIFO]);
    peer_wake();
    assert(!audio_read_opus(packet) && get(fifo + 0x44) == read + 1);
    audio_stop();
    printf("PASS: %s returned no data while asleep and resumed the same frame\n", scenario);
}

static void service_checks(const char *fixture)
{
    struct audio_status status;
    struct audio_stream_status stream;
    int16_t samples[2 * AUDIO_FRAME];
    audio_status(&status);
    assert(!status.dsp_error && !status.dsp_up && mode_changes == 1 && boots == 2);
    if (is("service-pcm-stall")) {
        assert(!audio_start(AUDIO_BOTH, AUDIO_AROUND));
        assert(!audio_read(samples, 100) && samples[0] == 1000 && samples[1] == -2000);
        runtime_fault = "stall";
        uint32_t at = boot_time_ms();
        for (unsigned i = 0; i <= 100 && !alone_open; i++) {
            io_sleep_ms(5);
            audio_dsp_tick();
        }
        assert(boot_time_ms() - at < 1000 && alone_open && !codec);
        assert(!audio_read(samples, 0) && !samples[0] && !samples[1]);
        audio_status(&status);
        assert(status.running && !status.dsp_up && status.dsp_error == -ETIMEDOUT);
        audio_stop();
        puts("service: the PCM open survived a stall even when its reader was idle");
        return;
    }
    if (is("ok")) {
        audio_dsp_set_hold(1);
#if BSP_BTH
        assert(!audio_capture_open());
#endif
        assert(!audio_start(AUDIO_BOTH, AUDIO_AHEAD));
#if BSP_BTH
        assert(audio_capture_open());
#endif
        assert(audio_start_opus(AUDIO_ARRAY, AUDIO_AHEAD) == -EBUSY);
        assert(!audio_read(samples, 100) && samples[0] == 1000 && samples[1] == -2000);
        audio_stop();
#if BSP_BTH
        assert(!audio_capture_open());               /* idle hold keeps the peer up without a capture */
#endif
        unsigned warm = boots;
        assert(audio_dsp_tick() == 50);
        assert(!audio_start(AUDIO_BONE, AUDIO_AHEAD) && boots == warm);
        assert(!audio_read(samples, 100) && samples[0] == 1000);
        audio_stop();
        io_sleep_ms(999);
        assert(audio_dsp_tick() == 50);
        io_sleep_ms(1);
        assert(!audio_dsp_tick());
        audio_dsp_set_hold(-1);
        assert(!audio_start(AUDIO_ARRAY, AUDIO_AHEAD));
        audio_stop();
        io_sleep_ms(5000);
        assert(audio_dsp_tick() == 50 && boots == warm + 1);
        audio_dsp_set_hold(0);
        audio_status(&status);
        assert(!status.dsp_up);
        /* An image change forces the full copy, independently of the retained library. */
        ram[0x1000] ^= 1;
        assert(!audio_start(AUDIO_BONE, AUDIO_AROUND) && ram[0x1000] == nor[0x1000]);
        audio_stop();
        audio_status(&status);
        assert(!status.dsp_up);
#if BSP_BTH
        assert(!audio_start_alone(AUDIO_BOTH, AUDIO_AROUND));
        assert(audio_capture_open());
        audio_stop();
        assert(!audio_capture_open());
        assert(bth_told);
        puts("PASS: BTH capture query follows DSP, idle hold and Alone");
#endif
        puts("service: PCM slots, warm reuse, timed hold, indefinite hold, immediate stop and CRC recopy passed");
        messages = fopen(fixture, "wb");
        assert(messages);
    }

    if (is("service-licence")) runtime_fault = "licence";
    request("{\"rc\":1,\"ch\":2,\"rate\":0,\"lag\":500}");
    for (unsigned i = 0; i < 12; i++) {
        audio_stream_run();
        io_sleep_ms(5);
    }
    audio_stream_status(&stream);
    assert(stream.open && stream.dsp && phone_dsp >= 2 && !phone_alone);
    if (is("service-licence")) {
        audio_status(&status);
        assert(status.dsp_up && status.dsp && status.dsp_licence == 17 && !status.dsp_error && phone_open);
        printf("service: %s, phone open on DSP, licence=%lu, DSP=%u Alone=%u\n",
               scenario, (unsigned long)status.dsp_licence, phone_dsp, phone_alone);
        request("{\"rc\":2}");
        return;
    }
    request("{\"rc\":1,\"ch\":2,\"pickup\":\"around\"}");
    for (unsigned i = 0; i < 10; i++) { audio_stream_run(); io_sleep_ms(5); }
    assert(mode_changes == 2 && up_mode == 3);
    uint32_t fault_at = boot_time_ms();
    if (is("service-watchdog")) irq[12]();
    else if (is("service-link")) {
        dsp_peer_error(-ECONNRESET);
        /* Re-review R5: the error was not found by the link's interrupt; the first doorbell after it is the last. */
        unsigned before = notices;
        assert(irq[76] && irq[79]);
        doorbell |= 0x200;
        irq[76]();
        assert(!irq[76] && !irq[79] && notices == before);
    }
    else runtime_fault = "stall";
    for (unsigned i = 0; i < 250 && phone_alone < 4 && boot_time_ms() - fault_at < 1000; i++)
        audio_stream_run();
    audio_status(&status);
    audio_stream_status(&stream);
    assert(stream.open && !stream.dsp && !status.dsp_up && status.dsp_error && phone_alone >= 4);
    if (is("service-watchdog")) assert(status.dsp_error == -EINTR);
    if (is("service-link")) assert(status.dsp_error == -ECONNRESET);
    if (is("service-stall")) assert(status.dsp_error == -ETIMEDOUT);
    assert(boot_time_ms() - fault_at < 1000 && phone_open);
    printf("service: %s, phone open across fallback, %u ms, DSP=%u Alone=%u\n", scenario,
           boot_time_ms() - fault_at, phone_dsp, phone_alone);
    if (messages) { fclose(messages); messages = NULL; }
    request("{\"rc\":2}");
    unsigned prior = boots;
    assert(!audio_start(AUDIO_BOTH, AUDIO_AROUND) && boots == prior);
    audio_stop();
}
#endif

#include "trial_peer.h"

static int run_peer(int argc, char *argv[])
{
    assert(argc == 7);
    map_tcm();
    scenario = argv[1];
    bool d1t = !strncmp(scenario, "d1t-", 4);
    if (d1t) scenario += 4;
    load(argv[2], nor, sizeof nor);
    load(argv[3], script, DSP_SCRIPT_FILE_SIZE);
    load(argv[4], licence, sizeof licence);
    load(argv[5], expected[0], sizeof expected);
    static const struct audio_stream_port port = {.sound = sound, .forget = forget, .reply = reply, .wake = nothing};
    audio_stream_init(&port);
    audio_dsp_init();
    if (is("image")) nor[DSP_IMAGE_FILE_SIZE - 1] ^= 0x80;
    if (is("script")) script[0] ^= 0x80;
    if (is("dram-fifo") || is("tcm-fifo") || is("fifo-bad-header")) {
        fifo_bus = 0x20aa0000;
        fifo = model_memory(fifo_bus);
    }
    regs[(0x400850a8 - REG_BASE) / 4] = 0x10f;
    regs[(0x4008516c - REG_BASE) / 4] = 0x60006040;
    regs[(0x40085174 - REG_BASE) / 4] = 0x140;
    regs[(0x40080148 - REG_BASE) / 4] = 0x80008007;
    regs[(0x40080144 - REG_BASE) / 4] = 0x800087ff;
    int16_t fixture[AUDIO_OPUS_FRAME * 2] = {0};
    audio_opus_start(2);
    assert(audio_opus_packet(fixture, 1, stereo_packet, sizeof stereo_packet) == sizeof stereo_packet);
#if BSP_DSP_TRIAL
    assert(d1t);
    return trial_checks();
#else
    assert(!dsp_trial_no_wfi());
    if (!d1t && !strncmp(scenario, "tcm-", 4) && !is("tcm-return-timeout") &&
        !is("tcm-fifo") && !is("tcm-direct")) {
        tcm_transport_cases();
        return 0;
    }
    if (d1t) {
        trace_regular_stop = true;
        dsp_ladder(NULL);
        puts("trace end");
        assert(trace_stores);
        trace_stores = false;
        int result = dsp_stop();
        printf("regular stop result=%s errno=%d\n",
               dsp_stop_fault() ? dsp_stop_fault() : dsp_reason(result), result);
        return 0;
    }
#endif
#if !BSP_DSP_TRIAL
    if (is("clock-boot") || is("clock-start") || is("clock-boot-refused") || is("clock-start-refused") ||
        is("clock-release-failed")) {
        bool on_demand = is("clock-start") || is("clock-start-refused");
        clock_refused = is("clock-boot-refused") || is("clock-start-refused");
        trace_stores = trace_clock = true;
        if (on_demand) {
            if (!clock_refused) {
                trace_stores = trace_clock = false;
                dsp_ladder(NULL);
                ram[0x1000] ^= 1;       /* require another image copy */
                trace_stores = trace_clock = true;
            }
            puts("clock start begin");
            assert(dsp_start() == (clock_refused ? -EIO : 0));
            puts("clock start end");
        } else dsp_ladder(NULL);
        if (clock_refused) {
            assert(!cpu_running && !copied && !sleep_held && !store_count && !dsp_clock_held());
            assert(clock_requests == 1 && !clock_releases);
        }
        assert(!dsp_stop());
        unsigned writes = store_count, releases = clock_releases;
        assert(!dsp_stop() && store_count == writes && clock_releases == releases);
        assert(dsp_clock_held() == is("clock-release-failed"));
        puts("PASS: ordinary start and stop clock lifetime");
        return 0;
    }
    dsp_ladder(alone);
    if (is("sleep-between")) {
        assert(audio_dsp_ready() && cycles == 5 && removed == 5 && wake_irqs == 3 && !dsp_link_error());
        puts("PASS: D2 mono and D3 stereo captures woke HiFi4 between streams");
        return 0;
    }
    if (is("sleep-mode")) {
        assert(!audio_start(AUDIO_ARRAY, AUDIO_AROUND));
        audio_stop();
        unsigned before = boots;
        request_sleep(0x84, 0x900000);
        assert(audio_dsp_tick() == 0 && !cpu_running && !dsp_stop_fault());
        assert(!audio_start(AUDIO_ARRAY, AUDIO_AROUND) && boots == before + 1 && cpu_running);
        audio_dsp_set_hold(0);
        audio_stop();
        assert(!cpu_running);
        puts("PASS: ordinary capture restarts on demand after the mode-4 stop");
        return 0;
    }
    const char *stop = is("no-stop-ack") ? "axi-idle" : is("no-iomux-stop") ? "iomux-semaphore" :
                       is("no-stop-readback") || is("reset-stuck") ? "stop-readback" : NULL;
    if (stop) {
        /* Finding 7: the stop could not be verified. No sound in this run, the reason in the report and the log, and the
         * codec for nobody: not Alone, not the DSP. */
        struct audio_status status;
        audio_status(&status);
        assert(!alone_count && !status.running && status.error == AUDIO_DSP_STOP);
        assert(!strcmp(status.dsp_stage, stop) && !strcmp(dsp_stop_fault(), stop) && dsp_stop() < 0);
        /* AXI stays forced if stop never reached the release in part 3. */
        assert(!!(dsp_read(0x400001a0) & 0x80) == (is("no-stop-ack") || is("no-iomux-stop")));
        assert(audio_start(AUDIO_ARRAY, AUDIO_AROUND) == -EIO && !alone_open);
        assert(audio_start_alone(AUDIO_ARRAY, AUDIO_AROUND) == -EIO && !alone_open);
        assert(dsp_start() < 0 && boots == 1 && !codec);
        printf("PASS: shutdown %s blocked Alone and the DSP for this run, reason in the status\n", stop);
        return 0;
    }
    assert(!dsp_stop());
    dsp_ladder(alone);
    /* Four full D3/D2 authorization timeouts can now run through the seeded PCM window and idle hold. */
    unsigned limit = is("no-challenge") || is("no-status") ? 19000 : 18000;
    assert(alone_count == 1 && boot_time_ms() <= limit);
    if (is("tcm-return-timeout") || is("tcm-fifo") || is("tcm-direct")) {
        tcm_service_cases();
        return 0;
    }
    if (is("late-stop") || is("tx-partial") || is("rx-burst") || is("peer-depth") || is("ap-index") || is("tx-race")) {
        assert(!dsp_start());
        assert(!dsp_link_stop());
        smf_finish();
    }
    if (is("slices")) {
        /* Finding 6: every long piece of work sleeps between slices of DSP_SLICE_BYTES (CRCs are checked byte for byte in
         * crc32part); the count is what copy, clear, CRCs, staging and read-back need at least. On-demand starts ran at
         * DSP_COLD_PRIORITY and gave the caller its priority back. */
        unsigned gap = DSP_LIB_UP_OFFSET - DSP_WAKEUP_SIZE, tail = DSP_LIB_END - DSP_LIB_FIRST - DSP_LIB_UP_OFFSET - DSP_UP_SIZE;
        unsigned least = 3 * slices_of(DSP_IMAGE_NOR_SIZE) + 2 * slices_of(DSP_IMAGE_SIZE - DSP_IMAGE_NOR_SIZE) +
                         slices_of(DSP_IMAGE_FILE_SIZE - 4) + slices_of(DSP_SCRIPT_FILE_SIZE) +
                         2 * (slices_of(DSP_WAKEUP_SIZE) + slices_of(gap) + slices_of(DSP_UP_SIZE) + slices_of(tail));
        assert(slices >= least && cold_sleeps && host_priority == 110);
        printf("PASS: %u sleeps between slices of %u bytes (at least %u), %u of them in cold starts at priority %d\n",
               slices, (unsigned)DSP_SLICE_BYTES, least, cold_sleeps, DSP_COLD_PRIORITY);
    }
    if (is("late-stop")) {
        /* Findings 4 and 5: 50 link starts and stops in one run. Each time one message is queued for rptun's worker just
         * before the stop and another rings as the IRQ is detached. The stop waits for the worker, whose late work does
         * nothing, and lets rptun free its state only then; IDs, rptun's objects and the endpoint come back the same. */
        unsigned first[3] = {0}, dropped = late_dropped;
        for (unsigned i = 0; i < 50; i++) {
            assert(!smf_prepare() && !dsp_link_prepare() && !dsp_link_kick());
            assert(!dsp_link_resource() && !dsp_link_start());
            if (!i) memcpy(first, ids_now, sizeof first);
            assert(!memcmp(first, ids_now, sizeof first) && live_objects == 1);
            for (unsigned n = 0; n < 4 && smf_bound(); n++) io_sleep_ms(1);
            assert(!smf_bound());
            post_name(1);
            saved_rx();
            assert(worker_queued == 1);
            inject_at_detach = true;
            assert(!dsp_link_stop());
            assert(!inject_at_detach && !worker_queued && !live_objects && !id_bitmap && stopped);
            smf_finish();
            assert(smf_bound());
        }
        assert(late_dropped - dropped == 50);
        printf("PASS: 50 start/stop cycles, IDs %u/%u/%u each time, no rptun object left, 50 late messages dropped\n",
               first[0], first[1], first[2]);
    }
    if (is("tx-partial") || is("rx-burst") || is("peer-depth") || is("ap-index") || is("tx-race")) {
        assert(!smf_prepare() && !dsp_link_prepare() && !dsp_link_kick());
        assert(!dsp_link_resource() && !dsp_link_start());
        announced = ready = true;            /* the model's own first messages stay out of these */
        device_reset();
    }
    if (is("tx-partial")) {
        partial_ack();
        assert(!dsp_link_stop());
        smf_finish();
    }
    if (is("rx-burst")) {
        /* Re-review R2: OpenAMP gives received buffers back without a kick. Forty DSP messages over a ring of eight with
         * no AP send in between, as whole rings at once and one at a time: the DSP finds a buffer for every one. */
        unsigned tokens = ap_tokens, before = consumed;
        for (unsigned burst = 0; burst < 3; burst++) {
            for (unsigned n = 0; n < 8; n++) {
                assert(post_next());
                saved_rx();
                assert(!dsp_link_error());
            }
            assert(!post_next());            /* the whole ring is with the AP */
            io_sleep_ms(1);                  /* rptun's worker, and the tick that follows it */
            io_sleep_ms(1);
        }
        for (unsigned n = 0; n < 16; n++) {
            assert(post_next());
            saved_rx();
            io_sleep_ms(1);
            io_sleep_ms(1);
        }
        assert(consumed - before == 40 && ap_tokens > tokens && !dsp_link_error());
        assert(!dsp_link_stop());
        smf_finish();
        printf("PASS: 40 DSP messages over a ring of 8 with no AP send, every buffer came back, %u notifications\n",
               ap_tokens - tokens);
    }
    if (is("peer-depth")) {
        /* Re-review R1: the depth of the DSP's channel is the one checked when it was first seen. A DSP that changes it,
         * even to a depth that would pass by itself, is a link error, and nothing of that doorbell is dispatched. */
        assert(post_next());
        saved_rx();
        assert(!dsp_link_error());
        io_sleep_ms(1);
        unsigned seen = notices;
        ((uint8_t *)model_memory(PEER_CTRL))[6] = 6;
        assert(post_next());
        saved_rx();
        assert(dsp_link_error() == -EBADMSG && notices == seen && !irq[76] && !irq[79]);
        ((uint8_t *)model_memory(PEER_CTRL))[6] = 5;
        assert(!dsp_link_stop());
        smf_finish();
        printf("PASS: a changed channel depth is a link error, nothing dispatched, both lines masked\n");
    }
    if (is("ap-index")) {
        /* Re-review R1: the DSP can write the AP's own channel block. The write index in it is not what addresses the
         * AP's records, and a read index outside the ring is a link error. */
        uint8_t *control = (uint8_t *)(uintptr_t)ap_ptr(get(slot));
        unsigned tokens = ap_tokens;
        control[2] = 77;
        assert(!dsp_host_link_notify(ids_now[2]));
        assert(control[2] < 5 && ap_tokens == tokens + 1 && !dsp_link_error());
        assert(get(ap_ptr(get(control + 8)) + 12 * ((control[2] + 4) % 5) + 8) == (0xffffff00 | ids_now[2]));
        control[0] = 200;
        (void)dsp_host_link_notify(ids_now[2]);
        assert(dsp_link_error() == -EBADMSG && ap_tokens == tokens + 1 && !irq[76] && !irq[79]);
        control[0] = 0;
        assert(!dsp_link_stop());
        smf_finish();
        printf("PASS: a scribbled AP write index is ignored, a read index outside the ring is a link error\n");
    }
    if (is("tx-race")) {
        /* Short pass N1: the tick's returns_check and tx_irq both send tokens, and the tick pre-empts tx_irq. With the
         * AP's channel full a notification is left pending; the DSP then acknowledges, and the tick lands inside the
         * send that tx_irq makes for it, with a returned buffer to announce. Both tokens must get a record of their
         * own and the write index must end two further on. */
        uint8_t *control = (uint8_t *)(uintptr_t)ap_ptr(get(slot));
        const uint8_t *record = ap_ptr(get(control + 8));
        uint32_t token = 0xffffff00 | ids_now[2];
        while ((control[2] + 1) % 5 != control[0]) assert(!dsp_host_link_notify(ids_now[2]));
        unsigned tokens = ap_tokens;
        assert(!dsp_host_link_notify(ids_now[2]) && ap_tokens == tokens);     /* full: this one is pending */
        assert(post_next());
        saved_rx();
        worker();                            /* rptun has given the buffer back; the transport's timer is armed */
        assert(timer_due && !dsp_link_error());
        unsigned start = control[2];
        control[0] = start;                  /* the DSP has read every token and acknowledges */
        doorbell |= 0x40;
        preempt = tick_lands;
        preempt_skip = 1;                    /* past the barrier behind the acknowledge, into the send */
        assert(irq[79]);
        irq[79]();
        assert(!preempt && !dsp_link_error());
        assert(ap_tokens == tokens + 2 && control[2] == (start + 2) % 5);
        assert(get(record + 12 * start + 8) == token && get(record + 12 * ((start + 1) % 5) + 8) == (0xffffff00 | ids_now[1]));
        assert(!dsp_link_stop());
        smf_finish();
        printf("PASS: a tick inside tx_irq's send waited for it: two tokens in two records, the write index two on\n");
    }
    if (is("link-restart")) {
        /* A link error masks both lines; the DSP rings on into the masked line and again after the stop. The next start
         * clears what is pending before it attaches, enables both lines again, and the new link carries messages. */
        assert(!dsp_start() && irq[76] && irq[79]);
        unsigned started = boots;
        ((uint8_t *)model_memory(PEER_CTRL))[6] = 6;
        post_name(1);
        saved_rx();
        assert(dsp_link_error() == -EBADMSG && !irq[76] && !irq[79]);
        doorbell |= 0x200;
        nvic_pending[76] = true;             /* rung while masked */
        assert(!dsp_stop() && !nvic_pending[76]);
        doorbell |= 0x200;
        nvic_pending[76] = true;             /* and once more before its reset took hold */
        assert(!dsp_start() && boots == started + 1 && irq[76] && irq[79] && !dsp_link_error());
        unsigned seen = notices;
        post_name(1);
        saved_rx();
        assert(notices == seen + 1 && !dsp_link_error());
        assert(!dsp_stop());
        printf("PASS: after a link error, the next start cleared a pending line, enabled both and carried a message\n");
    }
    if (is("dram-fifo")) {
        /* The stock heap's address is not read, so a FIFO in the DSP's local RAM is taken like one in its PSRAM. */
        assert(fifo_reply == fifo_bus && get(fifo + 0x40) == 0x55aa5a5a && frames);
        printf("PASS: dram-fifo reply %08x accepted, %u frames through it\n", fifo_reply, frames);
    }
    if (!strncmp(scenario, "fifo-", 5) && !is("fifo-dirty") && !is("fifo-bad-header")) {
        /* Finding 8: a refused reply is refused before the AP writes there: neither of its FIFO markers is in place. */
        uint32_t at = dsp_peer_ram(fifo_reply & ~3u, 0x44);
        const uint8_t *p = at ? model_memory(at) : NULL;
        assert(!p || (get(p) != 0x55aa5a5a && get(p + 0x40) != 0x55aa5a5a));
        printf("PASS: %s reply %08x, nothing written there\n", scenario, fifo_reply);
    }
    if (!strncmp(scenario, "ring-", 5) && !is("ring-changes")) {
        assert(stopped && !consumed && dsp_link_error() == -EBADMSG && !live_objects);
        printf("PASS: %s rejected before dispatch, DSP stopped and Alone available\n", scenario);
    }
    if (is("ok") || !strncmp(scenario, "service-", 8)) service_checks(argv[6]);
    else if (is("no-source")) {
        request("{\"rc\":1,\"ch\":2,\"rate\":0,\"lag\":500}");
        for (unsigned i = 0; i < 8; i++) audio_stream_run();
        assert(phone_open && phone_alone && !phone_dsp && boots == 1);
    }
    return 0;
#else
    return 1;
#endif
}

int main(int argc, char *argv[])
{
    int result = run_peer(argc, argv);
    check_recorder_votes();
    return result;
}
