/* Independent little-endian BES mailbox and DSP publication from Part 1.
 * OpenAMP itself runs only in the target build. Model its board callbacks
 * here so the real physical channel, SMF and ladder run on the host.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static const char *scenario;
static uint32_t us, regs[0x85200 / 4], slow_count;
static void (*irq[128])(void);
static __attribute__((aligned(256))) uint8_t nor[0x400000], ram[0x400000], dram[0x80000];
static __attribute__((aligned(8))) uint8_t ics[0x1000], tunnel[0x330], slot[8], script[0x10000], guards[3][32];
static const void *ap_objects[3];
static bool copied, kicked, virtio, announced, ready, received, stopped, after_reset, cpu_running;
static unsigned bus_objects, alone_count, notices, slices, consumed, ap_tokens;
static void (*saved_rx)(void);
static uint32_t doorbell;
static uint8_t sleep_request, sleep_companion;

enum { REG_BASE = 0x40000000, FORCE_RESET = 0x400800c8, PEER_CTRL = 0x20882920, PEER_LIST = 0x20882940 };
enum { DB_SET = 0x40000090, DB_CLEAR = 0x40000094 };
/* The FIFO is handed out from the HiFi4's PSRAM, here by its cached address (dsp_windows.h); ring 0 lies in the DSP's
 * local DRAM, or in its PSRAM for the case that puts a FIFO reply on top of it. */
enum { FIFO_BUS = 0x1bf80000, FIFO_BYTES = 0x2400, AUTH_BYTES = 176,
       WIRE_DRAM = 0x20886000, WIRE_PSRAM = 0x1bf00000, USED = 152, RX_BUFFER = 224, RX_SIZE = 256 };
const uint8_t dsp_wakeup_library[DSP_WAKEUP_SIZE] = {0x57, 0xbe, 6, 5, 1};
const uint8_t dsp_up_library[DSP_UP_SIZE] = {0x57, 0xbe, 6, 5, 2};
static uint8_t libraries[0x100000], licence[128], expected[16][AUTH_BYTES];
static uint8_t up_mode;
static const uint8_t classic[6] = {0x1a, 0xbc, 0x23, 0x4d, 0x5e, 0x6f};
static bool source, codec, sink, allocated, authorised, phone_open, alone_open, pcm;
static unsigned boots, source_id, channels, mode_changes, alone_channels, period, frame_bytes;
static const char *runtime_fault;
static uint8_t stereo_packet[240];
static FILE *messages;
static unsigned cycles, removed, freed, frames, phone_dsp, phone_alone, get_calls;
static uint32_t due, produced;
static uint8_t *fifo = ram + FIFO_BUS - 0x1bc00000;
static uint32_t fifo_bus = FIFO_BUS;       /* dram-fifo: a pool in the DSP's local RAM, off every link region */

static bool is(const char *name) { return !strcmp(scenario, name); }
static bool trace_stores, worker_store;
static unsigned store_count;
static unsigned lock_depth;
static uint32_t semaphore;
static bool trace_regular_stop, smf_cleared;
#if BSP_DSP_TRIAL
static bool banks24_running;
static bool holding, probing, wfi_watching, servicing_sleep_irq;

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


void *dsp_memory(uintptr_t at)
{
#if BSP_DSP_TRIAL
    diagnostic_access();
    if (probing) {
        static uint32_t all_f = UINT32_MAX;
        probe_read(at);
        return &all_f;
    }
#endif
    if (at == 0x20afffa0) return slot;
    if (at == 0x30fd0000) return script;
    if (at == 0x30e10000) return nor;
    if (at == 0x1bc00000) { copied = true; return ram; }
    if (at > 0x1bc00000 && at < 0x1c000000) return ram + at - 0x1bc00000;
    if (at >= 0x3bc00000 && at < 0x3c000000) return ram + at - 0x3bc00000;
    if (at == 0x3b600000) return libraries;
    if (at == 0x30ff2145) return licence;
    if (at == 0x3a105000) return &up_mode;
    if (at == 0x3b5fffe0) return guards[0];
    if (at == 0x3b700000) return guards[1];
    if (at == 0x3bbfffe0) return guards[2];
    if (at >= 0x20880000 && at < 0x20900000) return dram + at - 0x20880000;
    if (at >= 0x20a80000 && at < 0x20b00000) return dram + at - 0x20a80000;
    if (at >= 0x23c00000 && at < 0x23c00330) return tunnel + at - 0x23c00000;
    if (at >= 0x23c1d000 && at < 0x23c1e000) return ics + at - 0x23c1d000;
    assert(0 && "unknown fixed window");
    return NULL;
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
    if (!--lock_depth && preempt && !preempt_skip) preempt_now();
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
    if (trace_stores && !worker_store && ((at >= 0x40080100 && at <= 0x4008010c) || at == 0x400000c0))
        printf("lockread %u %08x\n", us / 1000, at);
    if (at == 0x40080100 || at == 0x400000c0) {
        assert(lock_depth && !semaphore);
#if BSP_DSP_TRIAL
        if (at == 0x40080100 && banks24_running && is("banks24-lock")) return 0;
#endif
        if (at == 0x40080100 && ((is("power") && !after_reset) || (is("no-iomux-stop") && after_reset) ||
                                 (is("no-iomux-island") && after_reset && regs[0x9c / 4]))) return 0;
        if (at == 0x400000c0 && (is("no-axi-semaphore") || (is("no-axi-release") && after_reset))) return 0;
        semaphore = at;
        return 1;
    }
    if (at == 0x400001ac) return is("no-stop-ack") ? 0 : 0x80;
    /* The plain model keeps what was last written to the register and a release does not change it: a read of the
     * reset bit says nothing there, and the stop is verified by isolation and banks. */
    if (at == 0x40080148 && is("no-stop-readback") && after_reset) return regs[(at - REG_BASE) / 4] & ~0x07f80000;
    if (at == FORCE_RESET && is("reset-low")) return cpu_running ? 0x400 : 0;  /* a register that shows reset_n */
    if (at == FORCE_RESET && is("reset-stuck")) return cpu_running || after_reset ? 0x400 : 0;  /* reset_n that never falls */
    if (at == 0x40080050) return slow_count += 4;
    if (at == DB_SET) return doorbell;
    if (at >= 0x20afffa0 && at < 0x20afffa8) return get(slot + at - 0x20afffa0);
    if (at >= 0x23c00000 && at < 0x23c00330) return get(dsp_memory(at));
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
    source = sink = allocated = authorised = false;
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
    uint8_t *peer = dsp_memory(PEER_CTRL);
    memset(peer, 0, 16);
    peer[6] = 5;
    put(peer + 8, PEER_LIST);
}

void dsp_write(uint32_t at, uint32_t value)
{
    trace_store(at, value);
    bool apc1 = false;
#if BSP_DSP_TRIAL
    apc1 = banks24_running;
#endif
    if (at == 0x40080094 || at == 0x40080090) assert(apc1);
    if (at == 0x40080100 || at == 0x400000c0) {
        assert(semaphore == at && lock_depth && value == 1);
        semaphore = 0;
        return;
    }
    if (!apc1 && at == 0x4008516c) assert(!((value ^ dsp_read(at)) & ~0x40004000));
    if (!apc1 && at == 0x40085174) assert(!((value ^ dsp_read(at)) & ~0x10));
    if (at == DB_SET) {
        if (value == 8) {                    /* the AP's channel: its start token boots us, the rest are notifications */
            const uint8_t *control = ap_ptr(get(slot)), *record = ap_ptr(get(control + 8));
            if (get(record + 12 * ((control[2] + 4) % 5) + 8) == 0xffffff10) kick();
            else ap_tokens++;
        }
        if (value == 1) assert(!(doorbell & 0x200));   /* cleared before ACK */
        return;
    }
    if (at == DB_CLEAR) { doorbell &= ~value; return; }
    if (at == 0x20afffa0) { put(slot, value); return; }
    if (at >= 0x23c00220 && at < 0x23c00330) { put(dsp_memory(at), value); return; }
    if (at == 0x400800cc && value == 0x400) cpu_running = true;
    if (at == FORCE_RESET) {
        cpu_running = false;
        after_reset = true;
        if (is("pattern")) guards[1][0] ^= 1;
    }
    if (at >= 0xe0000000) return;
    assert(at >= REG_BASE && at < REG_BASE + sizeof regs);
    regs[(at - REG_BASE) / 4] = value;
}

uint8_t dsp_read_byte(uint32_t at)
{
#if BSP_DSP_TRIAL
    diagnostic_access();
#endif
    assert(at == 0x212fffe9 && !(dsp_read(0x40080148) & 0x07f807f8) &&
           (dsp_read(0x40085180) & 0xa) == 8);
#if BSP_DSP_TRIAL
    if (probing) {
        probe_read(at);
        return UINT8_MAX;
    }
#endif
    return sleep_request;
}

void dsp_write_byte(uint32_t at, uint8_t value)
{
    trace_store(at, value);
    assert((at == 0x212fffe9 || at == 0x212fffeb) && !cpu_running && !value);
    assert(!(dsp_read(0x40080148) & 0x07f807f8) && (dsp_read(0x40085180) & 0xa) == 8);
    if (at == 0x212fffe9) sleep_request = value;
    else sleep_companion = value;
}

/* The NVIC as far as the link meets it: a line that is raised while masked stays pending, the port's disable clears that
 * (dsp_port.h writes ICPR), and a line enabled with its pending bit set would run its handler for a doorbell of the past. */
static bool nvic_pending[128];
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

bool boot_stuck(void) { return false; }
bool boot_memory_is(uintptr_t at, size_t size, enum boot_memory kind)
{
    (void)at; (void)size; (void)kind;
    return !is("map");
}
void boot_write(const char *text) { fputs(text, stdout); }
uint32_t boot_time_ms(void) { return us / 1000; }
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
    return 0;
}

/* The DSP sends an RPMsg name announcement in RX buffer `id`. Variants put one defect into what it writes. */
static void post_name(unsigned id)
{
    uint8_t *ring = dsp_memory(dsp_peer_ram(wire_rx(), RX_BUFFER + 8 * RX_SIZE));
    uint8_t *buffer = dsp_memory(dsp_peer_ram(get(ring + 16 * id), RX_SIZE));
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
    uint8_t *record = dsp_memory(PEER_LIST), *control = dsp_memory(PEER_CTRL);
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
    if (line == 76 && inject_at_detach) {
        uint8_t *control = dsp_memory(PEER_CTRL);
        unsigned read = control[0], queued = worker_queued;
        inject_at_detach = false;
        post_name(2);
        saved_rx();                          /* a handler that was already on its way */
        assert(control[0] == read && worker_queued == queued);
    }
}

void dsp_host_rptun_notify(uint32_t id) { assert(id == 2); notices++; worker_queued++; }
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
            uint8_t *wire = dsp_memory(dsp_peer_ram(wire_rx(), RX_BUFFER));
            put((uint8_t *)dsp_memory(get(wire + index * 16)) + 12, UINT32_MAX);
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
    uint8_t *ring = dsp_memory(dsp_peer_ram(wire_rx(), RX_BUFFER + 8 * RX_SIZE));
    device_taken = device_used = 0;
    memcpy(ring + USED + 2, &device_used, 2);
}

static bool post_next(void)
{
    uint8_t *ring = dsp_memory(dsp_peer_ram(wire_rx(), RX_BUFFER + 8 * RX_SIZE));
    uint16_t offered;
    memcpy(&offered, ring + 130, 2);
    if (offered == device_taken) return false;
    unsigned id = ring[132 + 2 * (device_taken++ % 8)];
    assert(id < 8);
    uint8_t *buffer = dsp_memory(dsp_peer_ram(get(ring + 16 * id), RX_SIZE));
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
    uint8_t *record = dsp_memory(PEER_LIST), *control = dsp_memory(PEER_CTRL);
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
    }
    assert(!smf_receive(p, sizeof p));
}

static void respond(const uint8_t *p, unsigned size, bool ok)
{
    uint8_t reply[112] = {0};
    unsigned cmd = p[0], copy = size;
    if (cmd == 0x90 || cmd == 0x92) size = copy = 8;
    if (cmd == 0x96) {
        size = 112;
        copy = 48;
        assert(p[5] == source_id && p[6] == 1 && !strcmp((const char *)p + 48, "algo/params"));
        assert(!get(p + 8) && !get(p + 16) && !get(p + 28) && !get(p + 36));
        assert(get(p + 24) == 0x3a100040 && get(p + 32) == 0x3a100000 && get(p + 44) == 64);
        put(reply + 48, 0x85d7ca61u ^ (cycles - 1));
        if (authorised && (is("refused") || (runtime_fault && !strcmp(runtime_fault, "licence")))) put(reply + 52, 17);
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
    }
    assert(!smf_receive(reply, size));
}

static int offer(void *arg, const uint8_t *p, size_t bytes)
{
    assert(!arg);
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
            source = true;
            cycles++;
            source_id = p[5];
            channels = source_id == 0x1c ? 2 : 1;
            assert(bytes == 63 && !memcmp(p + 24, channels == 2 ? "mic0\0\0\0" : "mic1\0\0\0", 8));
            assert((channels == 2 ? up_mode == 2 || up_mode == 3 : up_mode == 4)
                   && !strcmp((const char *)p + 32, "upalgop=[opOther0=#0x3a105000]"));
            if (is("unknown")) {
                uint8_t message[8];
                peer_head(message, 0x77, sizeof message, 0, 0, 0);
                assert(!smf_receive(message, sizeof message));
                break;
            }
            if (!is("no-codec") && !is("no-source") && !(cycles == 2 && is("no-second-start")))
                codec_request(true);
            if (!is("no-source") && !(cycles == 2 && is("no-second-start"))) respond(p, bytes, true);
        } else {
            assert(p[5] == 0x12 && codec && authorised);
            assert(!memcmp(p + 24, "arec2\0\0", 8));
            const char *options = (const char *)p + 32;
            assert(!strncmp(options, "sink=[cboutput=#0x", 18) && strstr(options, ",priv=#0x"));
            options = strstr(options, "],fmt=");
            assert(options);
            options += 2;
            pcm = strstr(options, "keys=pcm") != NULL;
            if (pcm) {
                const char *want = channels == 2 ?
                    "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=pcm,imin=#2400]" :
                    "fmt=[rate=#16000,ch=#1,bits=#16,width=#2],enc=[keys=pcm,imin=#2400]";
                assert(!strcmp(options, want));
            } else {
                const char *want = channels == 2 ?
                    "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=opus,br=#96000,dms=#200,ch=#2,haveHead=#1,application=#2048]" :
                    "fmt=[rate=#16000,ch=#1,bits=#16,width=#2],enc=[keys=opus,br=#32000,dms=#600,haveHead=#0]";
                assert(!strcmp(options, want));
            }
            frame_bytes = pcm ? 2400 : channels == 2 ? 248 : 240;
            period = pcm ? 2400 / (32 * channels) : channels == 2 ? 20 : 60;
            sink = true;
            due = boot_time_ms() + 10;
            if (!is("no-recorder")) respond(p, bytes, true);
            uint8_t event[32] = {0};
            peer_head(event, 0xff, sizeof event, 0x12, 2, 0x02);
            event[26] = 4;
            assert(!smf_receive(event, sizeof event));
        }
        break;
    case 0x96:
        assert(source && codec && !sink && bytes == 60);
        get_calls++;
        if (!is("no-challenge") && !(is("no-status") && authorised)) respond(p, bytes, true);
        break;
    case 0x94:
        if (bytes == 44) {
            assert(p[5] == 0x1c && p[6] == 1 && !get(p + 8) && !get(p + 12));
            assert(get(p + 16) == 8 && get(p + 20) == 8 && !memcmp(p + 24, "EDOM", 4));
            assert(get(p + 28) == up_mode && (up_mode == 2 || up_mode == 3));
            assert(!strcmp((const char *)p + 32, "algo/params"));
            if (sink) mode_changes++;
            break;
        }
        assert(source && codec && !sink && bytes == 212 && p[5] == source_id && p[6] == 1);
        assert(!get(p + 8) && !get(p + 12) && get(p + 16) == AUTH_BYTES && get(p + 20) == AUTH_BYTES);
        assert(!memcmp(p + 24, expected[cycles - 1], AUTH_BYTES));
        assert(!strcmp((const char *)p + 200, "algo/params"));
        if (is("set-send")) return -ENOMEM;
        authorised = true;
        break;
    case 0x20:
        assert(sink && !allocated && bytes == 48 && p[7] == 2 && !memcmp(p + 24, "arec2\0\0", 8));
        assert(get(p + 8) == 0x5a5a5a5a && get(p + 12) == 0x5a5a5a5a && get(p + 16) == 0x3a100080);
        assert(get(p + 32) == FIFO_BYTES && get(p + 36) == 64 && !get(p + 40));
        memset(fifo, 0, FIFO_BYTES);
        put(fifo + 0x140, 0x55aa5a5a);
        put(fifo + 0x150, 1);
        put(fifo + 0x170, 0x55aa5a5a);
        allocated = true;
        frames = produced = 0;
        if (!is("no-pool")) respond(p, bytes, true);
        break;
    case 0x92:
        assert(bytes == 16);
        if (p[5] == 0x12) {
            assert(sink && source && !memcmp(p + 8, "arec2\0\0", 8));
            sink = false;
            if (!(is("no-first-stop") && cycles == 1) && !(is("no-second-stop") && cycles == 2))
                respond(p, bytes, true);
        } else {
            assert(source && !sink && p[5] == source_id && !memcmp(p + 8, channels == 2 ? "mic0\0\0\0" : "mic1\0\0\0", 8));
            source = authorised = false;
            removed++;
            if (codec) codec_request(false);
            respond(p, bytes, true);
        }
        break;
    case 0x22:
        assert(!sink && allocated && bytes == 24 && !memcmp(p + 8, "arec2\0\0", 8));
        assert(get(p + 16) == fifo_bus && !get(p + 20));
        unsigned read = get(fifo + 0x44);
        unsigned per_ring = 8192 / frame_bytes;
        if (read)
            assert(get(fifo + 0x48) == (read - 1) / per_ring * 8192 + ((read - 1) % per_ring + 1) * frame_bytes);
        allocated = false;
        freed++;
        break;
    default:
        assert(0 && "unexpected SMF command");
    }
    return (int)bytes;
}

static void produce(void)
{
    if (!sink || !allocated || get(fifo + 0x40) != 0x55aa5a5a || fifo[0x50] != 1 || boot_time_ms() < due ||
        is("no-first-frame") || (is("no-second-frames") && cycles == 2) ||
        (frames == 7 && (is("stall") || (cycles == 2 && is("second-stall")))))
        return;
    if (runtime_fault && !strcmp(runtime_fault, "stall")) return;
    due += period;
    unsigned offset = produced % 8192;
    if (8192 - offset < frame_bytes) {
        produced += 8192 - offset;
        offset = 0;
    }
    uint8_t *d = fifo + 0x180 + frames % 16 * 40;
    uint8_t *packet = fifo + 0x400 + offset;
    if (pcm) {
        for (unsigned i = 0; i < frame_bytes; i += 2 * channels) {
            packet[i] = 0xe8; packet[i + 1] = 3;        /* 1000 LE */
            if (channels == 2) {
                packet[i + 2] = 0x30; packet[i + 3] = 0xf8;  /* -2000 LE */
            }
        }
    } else if (channels == 2) {
        memset(packet, 0x61, 8);
        memcpy(packet + 8, stereo_packet, sizeof stereo_packet);
    } else {
        memset(packet, 0x5d, 240);
        /* 3 x 20 ms (CELT narrowband) or 1 x 60 ms (SILK wideband). */
        packet[0] = is("bad-head") ? 0xff : frames & 1 ? 0x58 : 0x9b;
        packet[1] = frames & 1 ? 0x5d : 0x83;
        if (!(frames & 1)) packet[2] = packet[3] = 78;
    }
    put(d + 0, is("headed-packet") ? 248 : frame_bytes);
    put(d + 8, frames - 2 + (is("gap") && frames >= 3));
    put(d + 12, frames * period);
    put(d + 20, 0x400 + offset);
    put(d + 24, produced);
    produced += frame_bytes;
    put(fifo + 0x148, produced);
    frames++;
    put(fifo + 0x144, is("overrun") ? frames + 16 : frames);
}

int audio_codec_dsp_start(void)
{
    assert(!codec && !alone_open);
    if (is("codec-error")) return -EIO;
    codec = true;
    return 0;
}

void audio_codec_dsp_stop(void) { codec = false; }

#if BSP_BTH
bool audio_codec_capture_open(void) { return codec || alone_open; }
static unsigned bth_told;               /* dsp.c tells the core's release code before every DSP start (bth.c, D5) */
void bth_dsp_starting(void) { bth_told++; }
#endif

bool bt_factory_classic(uint8_t address[6])
{
    memcpy(address, classic, sizeof classic);
    return true;
}

int audio_alone_start(enum audio_source source_id, enum audio_pickup pickup)
{
    assert(source_id >= AUDIO_BONE && source_id <= AUDIO_BOTH && pickup <= AUDIO_AROUND);
#if BSP_DSP_TRIAL
    if (dsp_stop_fault()) return -EIO;
    assert(!codec && !alone_open);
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
}
int audio_alone_read(int16_t *samples, int timeout)
{
    (void)timeout;
    assert(!codec && alone_open);
    us += 10000;
    memset(samples, 0, alone_channels * AUDIO_FRAME * sizeof *samples);
    return 0;
}

uint32_t io_irq_save(void) { return 0; }
void io_irq_restore(uint32_t flags) { assert(!flags); }
void io_log(const char *format, ...) { (void)format; }

static int sound(const uint8_t *message, size_t size, unsigned bound)
{
    const uint8_t header[] = {8, 1, 16, 59, 34, 0xf0, 1};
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
    if (data[1] == 4) assert(size == 15 && data[12] == 0);
}

static void nothing(void) {}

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
static unsigned sleep_irqs, last_sleep_boot;

static void request_sleep(void)
{
    assert(cpu_running && irq[78]);
    sleep_request = 0x80 + ++sleep_irqs;
    last_sleep_boot = boots;
    sleep_companion = 7;
    regs[0x1e0 / 4] = 0x900000 | sleep_irqs;
    doorbell |= 0x800;
    servicing_sleep_irq = true;
    irq[78]();
    servicing_sleep_irq = false;
    assert(!(doorbell & 0x800));
}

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
    worker();
    timer();
    produce();
#if BSP_DSP_TRIAL
    if (is("sleep") && cpu_running && kicked && !sleep_irqs) request_sleep();
    if ((is("hold") || is("hold-slp-skipped")) && cpu_running && ms == 2000 && last_sleep_boot < boots) {
        struct dsp_trial_status status;
        dsp_trial_status(&status);
        if (status.rung == 8 && !status.part) request_sleep();
    }
    if (is("hold") && holding && sleep_irqs == 1) request_sleep();
#endif
    if (is("watchdog") && kicked && irq[12]) irq[12]();
    if (!virtio || stopped) return;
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
    if (holding || wfi_watching) assert(ms == 500 && dsp_trial_no_wfi() == holding);
#endif
    worker_store = true;
    advance_peer(ms);
    worker_store = false;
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
    assert(!get(slot));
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

#if !BSP_DSP_TRIAL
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

    uint32_t fault_at = boot_time_ms();
    if (is("service-licence")) runtime_fault = "licence";
    request("{\"rc\":1,\"ch\":2,\"rate\":0,\"lag\":500}");
    for (unsigned i = 0; i < 12; i++) {
        audio_stream_run();
        io_sleep_ms(5);
    }
    audio_stream_status(&stream);
    assert(stream.open && stream.dsp != is("service-licence"));
    if (!is("service-licence")) {
        assert(phone_dsp >= 2 && !phone_alone);
        request("{\"rc\":1,\"ch\":2,\"pickup\":\"around\"}");
        for (unsigned i = 0; i < 10; i++) { audio_stream_run(); io_sleep_ms(5); }
        assert(mode_changes == 2 && up_mode == 3);
    }
    if (!is("service-licence")) fault_at = boot_time_ms();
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
    else if (!is("service-licence")) runtime_fault = "stall";
    for (unsigned i = 0; i < 250 && phone_alone < 4 && boot_time_ms() - fault_at < 1000; i++)
        audio_stream_run();
    audio_status(&status);
    audio_stream_status(&stream);
    assert(stream.open && !stream.dsp && !status.dsp_up && status.dsp_error && phone_alone >= 4);
    if (is("service-watchdog")) assert(status.dsp_error == -EINTR);
    if (is("service-link")) assert(status.dsp_error == -ECONNRESET);
    if (is("service-stall")) assert(status.dsp_error == -ETIMEDOUT);
    if (is("service-licence")) assert(status.dsp_error == -EACCES && status.dsp_licence == 17);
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

int main(int argc, char *argv[])
{
    assert(argc == 7);
    scenario = argv[1];
    bool d1t = !strncmp(scenario, "d1t-", 4);
    if (d1t) scenario += 4;
    load(argv[2], nor, sizeof nor);
    load(argv[3], script, DSP_SCRIPT_FILE_SIZE);
    load(argv[4], licence, sizeof licence);
    load(argv[5], expected[0], sizeof expected);
    static const struct audio_stream_port port = {.sound = sound, .forget = nothing, .reply = reply, .wake = nothing};
    audio_stream_init(&port);
    if (is("image")) nor[DSP_IMAGE_FILE_SIZE - 1] ^= 0x80;
    if (is("script")) script[0] ^= 0x80;
    if (is("dram-fifo")) {
        fifo_bus = 0x20aa0000;
        fifo = dsp_memory(fifo_bus);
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
    dsp_ladder(alone);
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
    assert(alone_count == 1 && boot_time_ms() <= 18000);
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
    if (is("rx-burst") || is("peer-depth") || is("ap-index") || is("tx-race")) {
        assert(!smf_prepare() && !dsp_link_prepare() && !dsp_link_kick());
        assert(!dsp_link_resource() && !dsp_link_start());
        announced = ready = true;            /* the model's own first messages stay out of these */
        device_reset();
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
        ((uint8_t *)dsp_memory(PEER_CTRL))[6] = 6;
        assert(post_next());
        saved_rx();
        assert(dsp_link_error() == -EBADMSG && notices == seen && !irq[76] && !irq[79]);
        ((uint8_t *)dsp_memory(PEER_CTRL))[6] = 5;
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
        assert(!dsp_host_link_notify(ids_now[1]));
        assert(control[2] < 5 && ap_tokens == tokens + 1 && !dsp_link_error());
        assert(get(ap_ptr(get(control + 8)) + 12 * ((control[2] + 4) % 5) + 8) == (0xffffff00 | ids_now[1]));
        control[0] = 200;
        (void)dsp_host_link_notify(ids_now[1]);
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
        uint32_t token = 0xffffff00 | ids_now[1];
        while ((control[2] + 1) % 5 != control[0]) assert(!dsp_host_link_notify(ids_now[1]));
        unsigned tokens = ap_tokens;
        assert(!dsp_host_link_notify(ids_now[1]) && ap_tokens == tokens);     /* full: this one is pending */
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
        assert(get(record + 12 * start + 8) == token && get(record + 12 * ((start + 1) % 5) + 8) == token);
        assert(!dsp_link_stop());
        smf_finish();
        printf("PASS: a tick inside tx_irq's send waited for it: two tokens in two records, the write index two on\n");
    }
    if (is("link-restart")) {
        /* A link error masks both lines; the DSP rings on into the masked line and again after the stop. The next start
         * clears what is pending before it attaches, enables both lines again, and the new link carries messages. */
        assert(!dsp_start() && irq[76] && irq[79]);
        unsigned started = boots;
        ((uint8_t *)dsp_memory(PEER_CTRL))[6] = 6;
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
    if (!strncmp(scenario, "fifo-", 5)) {
        /* Finding 8: a refused reply is refused before the AP writes there: neither of its FIFO markers is in place. */
        uint32_t at = dsp_peer_ram(fifo_reply & ~3u, 0x44);
        const uint8_t *p = at ? dsp_memory(at) : NULL;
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
