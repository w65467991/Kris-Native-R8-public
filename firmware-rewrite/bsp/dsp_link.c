/* BES physical channel 0, Part 1 §2. NuttX's rptun and OpenAMP own RPMsg, but they never see the DSP's memory: they run on
 * AP-private copies of both virtqueues (private_ring), and this file is the only code that moves descriptors and bytes
 * between those copies and the wire. Every used entry, length and RPMsg header the DSP writes is checked against what the
 * AP itself published before OpenAMP can see it (review of 2026-12-10, finding 3). A copy, not a wrapper around OpenAMP's
 * reads, because OpenAMP is handed no pointer into shared memory at all: there is no path left by which it could read an
 * unchecked value, whatever OpenAMP code runs and whenever.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef DSP_HOST
#include <nuttx/rpmsg/rpmsg.h>
#include <nuttx/rptun/rptun.h>
#include <nuttx/sched.h>
#include <nuttx/wdog.h>
#include <openamp/remoteproc.h>
#include <openamp/remoteproc_virtio.h>
#include <openamp/rpmsg_virtio.h>
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
#include <malloc.h>
#endif
#endif

#include "dsp.h"
#include "boot.h"
#include "dsp_link.h"
#include "dsp_port.h"
#include "dsp_windows.h"
#include "input.h"
#include "smf.h"

#ifndef BTH_LINK_INSTANCE
#define BTH_LINK_INSTANCE 0
#endif
#if BTH_LINK_INSTANCE
#include "bth.h"
#include "bth_kws.h"
#include "bth_windows.h"

#define dsp_log             bth_log
#define dsp_peer_error      bth_peer_error
#define dsp_link_error      bth_link_error
#define dsp_link_prepare    bth_link_prepare
#define dsp_link_resource   bth_link_resource
#define dsp_link_start      bth_link_start
#define dsp_link_stop       bth_link_stop
#define dsp_link_live       bth_link_live
#define dsp_link_kick       bth_link_open
#define dsp_host_rptun_start bth_host_rptun_start
#define dsp_host_rptun_stop bth_host_rptun_stop
#define dsp_host_rptun_notify bth_host_rptun_notify
#define dsp_host_rptun_resting bth_host_rptun_resting
#define dsp_host_rptun_release_ids bth_host_rptun_release_ids
#define dsp_host_private_ring bth_host_private_ring
#define dsp_host_link_notify bth_host_link_notify
#define dsp_host_timer bth_host_timer
#define LINK_LOG "D5 "
#define PEER_NAME "bth"
#define LINK_SLOT (DSP_TUNNEL_FIRST + DSP_TUNNEL_SLOT_SIZE)
#define LINK_ID 1
#define LINK_CONTROL (BTH_IPC_POINTERS + 4)
#define PEER_CONTROL BTH_IPC_POINTERS
enum { TX = 94, RX = 96, CHANNEL_DEPTH = 8, PEER_MAX_DEPTH = 32 };
enum { SET = 0x40000098, CLEAR = 0x4000009c, RX_BIT = 0x10000, TX_ACK = 1 };
enum { AP_RING_SIZE = 0x4200, AP_RING_ALIGN = 256 };
enum { EXPECT_COUNT = 16, EXPECT_BUFSZ = 1024 };
#else
#define LINK_LOG "D1 "
#define PEER_NAME "audio"
#define LINK_SLOT DSP_TUNNEL_SLOT
#define LINK_ID 3
#define LINK_CONTROL DSP_CONTROL_FIRST
#define PEER_CONTROL (DSP_CONTROL_FIRST + 4)
enum { AP_RING_SIZE = 0x4000, AP_RING_ALIGN = 256 };
enum { EXPECT_COUNT = 8, EXPECT_BUFSZ = 512 };
enum { TX = 79, RX = 76, CHANNEL_DEPTH = 5, PEER_MAX_DEPTH = 32 };
enum { SET = 0x40000090, CLEAR = 0x40000094, RX_BIT = 0x200, TX_ACK = 0x40 };
#endif
#define LINK_RSC (LINK_SLOT + 0x40)
enum { START_TOKEN = 0xffffff10u, PREFIX = 0xffffff00u };
enum { AP_BUS_OFFSET = 0x01000000 };
enum { RSC_VERSION = 1, TRACE_TYPE = 2, VDEV_TYPE = 3, RPMSG_DEVICE_ID = 7 };
enum { NS_FEATURE = 1, BUFSZ_FEATURE = 4, EXPECT_ALIGN = 8 };
enum { MAX_COUNT = 64, RPMSG_HEADER = 16, RPMSG_NS = 53, RPMSG_NS_BYTES = 40, RPMSG_NS_NAME = 32 };
enum { DESC_WRITE = 2, NOTIFY_IDS = 32, FENCE_MS = 200, WORKER_MS = 100 };
enum { LINK_RING0, LINK_PEER_CONTROL, LINK_PEER_RECORDS, LINK_REGIONS };

struct phys_control {
    uint16_t read, write, reserved, depth;
    uint32_t list, endpoint, first, end;
};

struct phys_record {
    uint32_t reserved, length, token;
};

/* Resource offsets from bes_rptun_setup_rsc_table. The final BES word
 * at +0x94 is outside the config NuttX exposes to OpenAMP.
 */
struct ring_layout { uint32_t da, align, count, notify, pa; };
struct descriptor { uint64_t address; uint32_t size; uint16_t flags, next; };
struct completion { uint32_t id, size; };
struct resource {
    uint32_t version, count, command_ap, command_peer;
    uint32_t trace_at, vdev_at;
    uint32_t trace_type, trace_da, trace_size, trace_reserved;
    char trace_name[32];
    uint32_t vdev_type, device_id, notify, features, accepted, config_len;
    uint8_t status, rings, reserved[2];
    struct ring_layout ring[2];
    uint32_t h2r_size, r2h_size, bes_size;
};

_Static_assert(sizeof(struct phys_control) == 24 && sizeof(struct phys_record) == 12, "BES IPC layout");
_Static_assert(offsetof(struct resource, ring[0]) == 0x64 && offsetof(struct resource, ring[1]) == 0x78, "BES vring layout");
_Static_assert(sizeof(struct descriptor) == 16 && sizeof(struct completion) == 8, "split virtqueue layout");
#define OUTSIDE_FIFO(first, end) ((end) <= DSP_FIFO_FIRST || (first) >= DSP_FIFO_END)
_Static_assert(OUTSIDE_FIFO(DSP_CONTROL_FIRST, DSP_CONTROL_FIRST + DSP_CONTROL_SIZE) &&
               OUTSIDE_FIFO(DSP_TUNNEL_FIRST, DSP_TUNNEL_END) &&
               OUTSIDE_FIFO(DSP_ICS_FIRST, DSP_ICS_FIRST + DSP_ICS_SIZE) &&
               OUTSIDE_FIFO(DSP_LIB_UNCACHED, DSP_LIB_END + DSP_PSRAM_ALIAS) &&
               OUTSIDE_FIFO(DSP_BUS_DRAM_FIRST, DSP_BUS_DRAM_END) && OUTSIDE_FIFO(DSP_DRAM_FIRST, DSP_DRAM_END),
               "the PSRAM FIFO window holds none of the link's fixed memory");
_Static_assert(DSP_CONTROL_FIRST >= DSP_BUS_DRAM_FIRST && DSP_CONTROL_FIRST + DSP_CONTROL_SIZE <= DSP_BUS_DRAM_END,
               "a FIFO in the DSP's DRAM ends below the channel pointer pair");
#ifndef DSP_HOST
_Static_assert(offsetof(struct resource, ring[0]) == offsetof(struct rptun_rsc_s, rpmsg_vring0), "NuttX vring layout");
_Static_assert(offsetof(struct resource, h2r_size) == offsetof(struct rptun_rsc_s, config), "NuttX buffer layout");
_Static_assert(offsetof(struct resource, bes_size) <= sizeof(struct rptun_rsc_s), "NuttX table size");
#endif

#if BTH_LINK_INSTANCE
#define ap (*(struct phys_control *)dsp_memory(BTH_IPC_CONTROL))
#define outgoing (*(struct phys_record (*)[CHANNEL_DEPTH])dsp_memory(BTH_IPC_TX_LIST))
#define ap_ring ((uint8_t *)dsp_memory(BTH_IPC_RING1))
_Static_assert(BTH_IPC_RING1 + AP_RING_SIZE <= BTH_IPC_TX_LIST &&
               BTH_IPC_TX_LIST + CHANNEL_DEPTH * sizeof(struct phys_record) <= BTH_IPC_CONTROL &&
               BTH_IPC_CONTROL + sizeof(struct phys_control) <= DSP_ICS_FIRST, "disjoint BTH link backing");
#else
static struct phys_control ap;
static struct phys_record outgoing[CHANNEL_DEPTH];
static uint8_t ap_ring[AP_RING_SIZE] __attribute__((aligned(AP_RING_ALIGN)));          /* ring 1 as the DSP reads it */
#endif
static uint8_t private_ring[2][AP_RING_SIZE] __attribute__((aligned(AP_RING_ALIGN)));  /* both rings as OpenAMP sees them */

/* What crossed for one virtqueue: ring 0 carries the DSP's messages into buffers the AP offers, ring 1 the AP's own. */
static struct {
    volatile uint8_t *wire;             /* the ring in shared memory, as the AP addresses it */
#if !BTH_LINK_INSTANCE
    uint32_t mapped;                    /* ring 0, mapped only inside a TCM section */
#endif
    uint32_t wire_da;                   /* the same ring as the DSP addresses it: the base of every published buffer */
    uint32_t count, ring_size, buffer_size, used_offset;
    uint16_t offered, completed;        /* private avail entries mirrored, wire used entries imported */
    struct descriptor published[MAX_COUNT];
    bool outstanding[MAX_COUNT];        /* offered to the DSP and not yet given back */
} queue[2];

static volatile struct resource *resource;
static bool physical, registered, running;
static bool live;                       /* rings checked and in use; false makes late doorbells and kicks no-ops */
static int broken;                      /* rptun could not be stopped or reset: no further start in this run */
static uint8_t pending;
static uint32_t rx_notify, tx_notify;
static uint16_t ap_write;               /* our channel's write index: never read back from the block the DSP can write */
static uint32_t peer_control, peer_list;
static uint16_t peer_depth;             /* the DSP's channel as first seen and checked: none of it is read a second time */
#if BTH_LINK_INSTANCE
static const volatile struct phys_record *peer_records;
#else
static bool seeded, return_denied;
static uint32_t return_denied_at;
#endif
static uint8_t returns_tries;
static bool mirrored;                   /* OpenAMP has kicked once since the start: the notify IDs are known */
static struct { uint32_t first, end; } link_regions[LINK_REGIONS];      /* normalized, see normal() */

#ifndef DSP_HOST
static rptun_callback_t callback;
static void *callback_arg;
static struct rptun_rsc_s local_table;  /* the only resource table OpenAMP reads: built from checked geometry */
static struct remoteproc *rproc;
static pid_t worker;                    /* NuttX's rptun thread */
static void *resting;                   /* what that thread waits on between notifications */
#else
int dsp_host_rptun_start(void);
void dsp_host_rptun_stop(void);
void dsp_host_rptun_notify(uint32_t id);
bool dsp_host_rptun_resting(void);
void dsp_host_rptun_release_ids(void);
#endif

#if BTH_LINK_INSTANCE
static uint32_t peer_ram(uint32_t address, uint32_t size);
#else
#define peer_ram dsp_peer_ram
#endif

static uint32_t bus(const void *address)
{
#if BTH_LINK_INSTANCE
    if (address == ap_ring) return BTH_IPC_RING1;
    if (address == outgoing) return BTH_IPC_TX_LIST;
    return BTH_IPC_CONTROL;
#elif defined(DSP_HOST)
    extern uint32_t dsp_host_bus(const void *);
    return dsp_host_bus(address);
#else
    return (uint32_t)(uintptr_t)address + AP_BUS_OFFSET;
#endif
}

static bool within(uint32_t at, uint32_t bytes, uint32_t first, uint32_t end)
{
    return at >= first && at < end && bytes <= end - at;
}

static bool overlap(uint32_t at, uint32_t bytes, uint32_t first, uint32_t end)
{
    return first < end && at < end && first < at + bytes;
}

/* The peer publishes bus addresses. Its image has local DRAM at
 * 0x20880000 and PSRAM at 0x1bc00000. A cached PSRAM address is read
 * through the uncached alias. Neither pointer may refer into AP RAM.
 */
#if BTH_LINK_INSTANCE
static uint32_t peer_ram(uint32_t address, uint32_t size)
{
    /* The peer's own SRAM only. The handoff vector, pointer pair and mode word stay private to boot/IPC. */
    return within(address, size, BTH_RAM_FIRST, 0x230dff00) ||
           within(address, size, 0x230e0000, BTH_RAM_END) ? address : 0;
}

static uint32_t normal(uint32_t address, uint32_t bytes) { return peer_ram(address, bytes); }
#else
uint32_t dsp_peer_ram(uint32_t address, uint32_t size)
{
    if (within(address, size, DSP_IMAGE_FIRST, DSP_IMAGE_END))
        address += DSP_PSRAM_ALIAS;
    if (within(address, size, DSP_DRAM_FIRST, DSP_DRAM_END))
        address += DSP_BUS_DRAM_FIRST - DSP_DRAM_FIRST;
    if (within(address, size, DSP_BUS_DRAM_FIRST, DSP_CONTROL_FIRST) ||
        within(address, size, DSP_IMAGE_UNCACHED, DSP_IMAGE_END + DSP_PSRAM_ALIAS))
        return address;
    return 0;
}

const char *dsp_buffer_kind(uint32_t address, uint32_t size)
{
    if (dsp_is_tcm(address, size)) return "tcm";
    if (within(address, size, DSP_IMAGE_FIRST, DSP_IMAGE_END) ||
        within(address, size, DSP_IMAGE_UNCACHED, DSP_IMAGE_END + DSP_PSRAM_ALIAS)) return "psram";
    return "other";
}

/* One name for each byte of DSP memory, whichever view the DSP used: PSRAM by its uncached alias, the DSP's local DRAM
 * by its bus view. 0 outside the peer's RAM. */
static uint32_t normal(uint32_t address, uint32_t bytes) { return dsp_peer_ram(address, bytes); }

#endif

static void link_region(unsigned which, uint32_t address, uint32_t bytes)
{
    uint32_t at = normal(address, bytes);
    link_regions[which].first = at;
    link_regions[which].end = at ? at + bytes : 0;
}

/* The recorder FIFO's allocation reply (finding 8): the whole allocation inside one of the DSP's own RAM windows, and no
 * byte of it on memory the link uses. Expected in the HiFi4's PSRAM (dsp_windows.h); its local DRAM below the channel
 * pointer pair is accepted as well, because the stock heap's address is not read (Part 2 §5) and a FIFO there can cost
 * nothing but the DSP's own memory. The fixed parts of the link (control array, tunnel records, ICS, AP RAM, the
 * libraries) lie outside both by construction; the parts the DSP places itself (ring 0 with its buffers, its channel
 * control and record list) are the regions recorded as they were accepted. Returns the AP's address for it, 0 if
 * refused. */
#if !BTH_LINK_INSTANCE
uint32_t dsp_fifo_ram(uint32_t address, uint32_t size)
{
    uint32_t at = normal(address, size);
    if (!at || (!within(at, size, DSP_FIFO_FIRST, DSP_FIFO_END) &&
                !within(at, size, DSP_BUS_DRAM_FIRST, DSP_CONTROL_FIRST)))
        return 0;
    for (unsigned i = 0; i < LINK_REGIONS; i++)
        if (overlap(at, size, link_regions[i].first, link_regions[i].end)) return 0;
    return dsp_peer_ram(address, size);
}

#endif

/* A link error ends the link's use of its two interrupts at once, in whatever context found it (re-review R5): a DSP
 * that keeps ringing must not pre-empt the thread that cleans up, nor the threads that feed the watchdog. Teardown
 * detaches the lines later, and a new start attaches and enables them again. */
static void quiet(void)
{
    dsp_irq_disable(RX);
    dsp_irq_disable(TX);
}

#if BTH_LINK_INSTANCE
void bth_link_quiet(void) { quiet(); }
#endif

static void link_fault(int result)
{
    dsp_peer_error(result);
    quiet();
}

static void check_peer_command(void)
{
    if (resource && (resource->command_peer >> 16) == 1) {
        resource->command_peer = 0;       /* the stock's peer panic request; never forwarded */
        link_fault(-ECONNRESET);
    }
}

static void returns_watch(void);

#if !BTH_LINK_INSTANCE
/* Startup runs in thread context. Let the sleep and wake IRQs run between attempts. */
static bool launch_begin(unsigned *flags)
{
    for (unsigned attempt = 0; attempt < 3; attempt++) {
        if (dsp_tcm_begin(flags)) return true;
        dsp_tcm_denied(DSP_TCM_LAUNCH);
        if (attempt < 2) io_sleep_ms(1);
    }
    return false;
}

static bool rx_begin(unsigned *flags)
{
    if (dsp_tcm_begin(flags)) return true;
    dsp_tcm_denied(DSP_TCM_RX);
    return false;
}

static volatile uint8_t *wire_ring(unsigned i)
{
    return i ? queue[i].wire : dsp_memory(queue[0].mapped);
}
#endif

/* Moves what the DSP has given back into the private used ring. A used entry is accepted only for a descriptor the AP has
 * offered and not yet seen back, whose wire copy still holds what the AP published, with a length inside that buffer; for
 * ring 0 the bytes are copied out of shared memory first and their RPMsg header must fit them. Everything else is a link
 * error and nothing of it reaches OpenAMP. Called with the IRQ lock held. */
#if BTH_LINK_INSTANCE
static int import_completions(unsigned i)
{
    uint32_t count = queue[i].count, used_offset = queue[i].used_offset;
    const volatile uint8_t *wire = queue[i].wire;
    const volatile uint16_t *used = (const volatile void *)(wire + used_offset);
    const volatile struct completion *entries = (const volatile void *)(used + 2);
    const volatile struct descriptor *descriptors = (const volatile void *)wire;
    uint16_t *local = (void *)(private_ring[i] + used_offset);
    struct completion *checked = (void *)(local + 2);
    uint16_t end = used[1];
    dsp_barrier();
    if ((uint16_t)(end - queue[i].completed) > count) return -EBADMSG;
    for (; queue[i].completed != end; queue[i].completed++) {
        unsigned slot = queue[i].completed & (count - 1);
        struct completion entry = {entries[slot].id, entries[slot].size};
        if (entry.id >= count || !queue[i].outstanding[entry.id]) return -EBADMSG;
        struct descriptor expected = queue[i].published[entry.id];
        if (descriptors[entry.id].address != expected.address || descriptors[entry.id].size != expected.size ||
            descriptors[entry.id].flags != expected.flags || descriptors[entry.id].next != expected.next ||
            entry.size > expected.size)
            return -EBADMSG;
        uint32_t offset = (uint32_t)expected.address - queue[i].wire_da;
        if (i == 0) {
            if (entry.size < RPMSG_HEADER) return -EBADMSG;
            uint8_t *buffer = private_ring[i] + offset;
            for (unsigned n = 0; n < entry.size; n++) buffer[n] = wire[offset + n];
            uint32_t destination;
            memcpy(&destination, buffer + 4, sizeof destination);
            unsigned length = buffer[12] | (unsigned)buffer[13] << 8;
            if (length > entry.size - RPMSG_HEADER ||
                (destination == RPMSG_NS && (length != RPMSG_NS_BYTES ||
                                             !memchr(buffer + RPMSG_HEADER, 0, RPMSG_NS_NAME))))
                return -EBADMSG;
        } else {
            /* OpenAMP takes a reclaimed TX buffer's capacity from this length and subtracts the header from it. What the
             * DSP wrote there means nothing for a buffer it only reads: give back the slot's real size. */
            entry.size = queue[i].buffer_size;
        }
        checked[slot] = entry;
        queue[i].outstanding[entry.id] = false;
    }
    dsp_barrier();
    local[1] = end;
    return 0;
}

#else
static int import_completions(unsigned i)
{
    uint32_t count = queue[i].count, used_offset = queue[i].used_offset;
    unsigned flags;
    if (!i && !rx_begin(&flags)) return DSP_TCM_ASLEEP;
    const volatile uint8_t *wire = wire_ring(i);
    uint16_t end = ((const volatile uint16_t *)(wire + used_offset))[1];
    dsp_barrier();
    if (!i) dsp_tcm_end(flags);
    uint16_t *local = (void *)(private_ring[i] + used_offset);
    struct completion *checked = (void *)(local + 2);
    if ((uint16_t)(end - queue[i].completed) > count) return -EBADMSG;
    for (; queue[i].completed != end; queue[i].completed++) {
        unsigned slot = queue[i].completed & (count - 1);
        if (!i && !rx_begin(&flags)) return DSP_TCM_ASLEEP;
        wire = wire_ring(i);
        const volatile struct completion *entries = (const volatile void *)(wire + used_offset + 4);
        const volatile struct descriptor *descriptors = (const volatile void *)wire;
        struct completion entry = {entries[slot].id, entries[slot].size};
        bool valid = entry.id < count && queue[i].outstanding[entry.id];
        struct descriptor expected;
        if (valid) {
            expected = queue[i].published[entry.id];
            valid = descriptors[entry.id].address == expected.address && descriptors[entry.id].size == expected.size &&
                    descriptors[entry.id].flags == expected.flags && descriptors[entry.id].next == expected.next &&
                    entry.size <= expected.size;
        }
        if (!i) dsp_tcm_end(flags);
        if (!valid) return -EBADMSG;
        uint32_t offset = (uint32_t)expected.address - queue[i].wire_da;
        if (i == 0) {
            if (entry.size < RPMSG_HEADER) return -EBADMSG;
            uint8_t *buffer = private_ring[i] + offset;
            for (unsigned n = 0; n < entry.size;) {
                unsigned bytes = entry.size - n > 512 ? 512 : entry.size - n;
                if (!rx_begin(&flags)) return DSP_TCM_ASLEEP;
                const volatile uint8_t *payload = dsp_memory(queue[0].mapped + offset + n);
                for (unsigned j = 0; j < bytes; j++) buffer[n + j] = payload[j];
                dsp_tcm_end(flags);
                n += bytes;
            }
            uint32_t destination;
            memcpy(&destination, buffer + 4, sizeof destination);
            unsigned length = buffer[12] | (unsigned)buffer[13] << 8;
            if (RPMSG_HEADER + length > entry.size ||
                (destination == RPMSG_NS && (length != RPMSG_NS_BYTES ||
                                             !memchr(buffer + RPMSG_HEADER, 0, RPMSG_NS_NAME))))
                return -EBADMSG;
        } else {
            /* Use the real capacity for a reclaimed TX buffer. */
            entry.size = queue[i].buffer_size;
        }
        checked[slot] = entry;
        queue[i].outstanding[entry.id] = false;
    }
    dsp_barrier();
    local[1] = end;
    return 0;
}

#endif

/* Mirrors what OpenAMP has offered since the last kick onto the wire. OpenAMP's own descriptors must be single buffers
 * inside its pool for that ring; the DSP gets the same buffer at the same offset of the wire ring, in its own addresses.
 * TX bytes are copied out here, so the DSP never reads AP-private memory. Called with the IRQ lock held. */
static int publish_offers(unsigned i)
{
#if BTH_LINK_INSTANCE
    volatile uint8_t *wire = queue[i].wire;
#else
    volatile uint8_t *wire = wire_ring(i);
#endif
    uint8_t *local = private_ring[i];
    uint32_t count = queue[i].count;
    const volatile uint16_t *avail = (const volatile void *)(local + 16 * count);
    volatile uint16_t *wire_avail = (volatile void *)(wire + 16 * count);
    uint16_t end = avail[1];
    dsp_barrier();
    if ((uint16_t)(end - queue[i].offered) > count) return -EIO;
#if !BTH_LINK_INSTANCE
    /* Bound the TCM section even if the peer publishes a larger ring. */
    if (!i && (uint16_t)(end - queue[i].offered) > EXPECT_COUNT)
        end = queue[i].offered + EXPECT_COUNT;
#endif
    for (; queue[i].offered != end; queue[i].offered++) {
        unsigned slot = queue[i].offered & (count - 1);
        unsigned id = avail[2 + slot];
        if (id >= count || queue[i].outstanding[id]) return -EIO;
        struct descriptor desc;
        memcpy(&desc, local + 16 * id, sizeof desc);
        uintptr_t base = (uintptr_t)local + queue[i].ring_size;
        if (desc.address < base || desc.address - base >= (uint64_t)queue[i].buffer_size * count ||
            (desc.address - base) % queue[i].buffer_size || desc.size > queue[i].buffer_size ||
            (i == 1 && desc.size < RPMSG_HEADER) || desc.flags != (i == 0 ? DESC_WRITE : 0)) {
#if BTH_LINK_INSTANCE
            dsp_log(LINK_LOG "offer queue=%u id=%u offset=%lx size=%lu capacity=%lu flags=%x\n", i, id,
                    (unsigned long)(desc.address - (uintptr_t)local), (unsigned long)desc.size,
                    (unsigned long)queue[i].buffer_size, desc.flags);
#endif
            return -EIO;
        }
        uint32_t offset = (uint32_t)(desc.address - (uintptr_t)local);
        desc.address = queue[i].wire_da + offset;
        desc.next = 0;
        if (i == 1) memcpy((void *)(wire + offset), local + offset, desc.size);
        queue[i].published[id] = desc;
        queue[i].outstanding[id] = true;
        ((volatile struct descriptor *)(volatile void *)wire)[id] = desc;
        wire_avail[2 + slot] = id;
    }
    wire_avail[0] = avail[0];
    dsp_barrier();
    wire_avail[1] = end;
    return 0;
}

/* A DSP notification. Its completions are checked and imported first; only then may rptun look at the rings. Once the
 * link is no longer live (stop has begun) nothing is imported and rptun is not woken. */
static void notify_host(uint32_t id)
{
    check_peer_command();
    if (!live || dsp_link_error()) return;
    int result = import_completions(0);
    if (!result) result = import_completions(1);
    if (result) {
#if !BTH_LINK_INSTANCE
        if (result == DSP_TCM_ASLEEP) return;
#endif
        link_fault(result);
        return;
    }
#ifdef DSP_HOST
    if (running) dsp_host_rptun_notify(id);
    if (running) returns_watch();
#else
    if (callback) callback(callback_arg, id);
    if (callback) returns_watch();
#endif
}

/* hal_rmt_ipc_send: write fields, publish write index, then ring. The DSP writes its read index into this block and
 * can write the rest of it, so the index that addresses `outgoing` is our own copy, and a read index outside the ring is
 * a link error (re-review R1). */
static int send_token(uint32_t token)
{
    volatile struct phys_control *control = &ap;
    uint16_t write = ap_write, next = (write + 1) % CHANNEL_DEPTH, read = control->read;
    if (read >= CHANNEL_DEPTH) {
        link_fault(-EBADMSG);
        return -EIO;
    }
    if (next == read) return -EAGAIN;
    ap_write = next;
    outgoing[write].length = 0;
    outgoing[write].token = token;
    dsp_barrier();
    control->write = next;
    (void)control->write;
    dsp_barrier();
#if BTH_LINK_INSTANCE
    dsp_write(SET, RX_BIT);             /* hal_cmu_bth2m55_set, AP to BTH */
#else
    dsp_write(SET, 8);                 /* the physical doorbell is also the DSP's wake source */
#endif
    return 0;
}

/* Coalesce a full physical ring until its TX ACK. A notification
 * tells the peer to look at the virtqueue, so one of each ID suffices.
 */
static void drain_tx(void)
{
    if ((pending & 1) && !send_token(PREFIX | rx_notify)) pending &= ~1u;
    if ((pending & 2) && !send_token(PREFIX | tx_notify)) pending &= ~2u;
}

static void tx_irq(void)
{
#if BTH_LINK_INSTANCE
    if (!physical || !(dsp_read(0x40000224) & RX_BIT)) return;
#else
    if (!physical || !(dsp_read(SET) & TX_ACK)) return;
#endif
    dsp_write(CLEAR, TX_ACK);
    (void)dsp_read(CLEAR);
    dsp_barrier();
    if (dsp_link_error()) {
        quiet();
        return;
    }
    /* send_token has a second caller in an interrupt: returns_check, in the tick, which pre-empts this line's priority.
     * Inside the lock the tick waits, so the two never share a record or step the write index back (short pass N1). */
    unsigned flags = dsp_lock();
#if !BTH_LINK_INSTANCE
    uint16_t before = ap_write;
#endif
    drain_tx();
#if !BTH_LINK_INSTANCE
    /* hal_rmt_ipc_tx_irq_handler_by_chan repeats the kick if the ACK
     * covered only part of the physical ring. A new record already rang.
     */
    uint16_t read = ((volatile struct phys_control *)&ap)->read;
    if (read >= CHANNEL_DEPTH) link_fault(-EBADMSG);
    else if (ap_write == before && read != ap_write && !dsp_link_error()) dsp_write(SET, 8);
#endif
    dsp_unlock(flags);
}

/* The peer's channel control block and record list. Fixed once seen, with their depth: a DSP that moves or resizes them
 * is a link error. The record list is excluded from the FIFO's window for the largest depth we accept where that much
 * is DSP memory, so the exclusion does not depend on the depth the DSP chose. */
static volatile struct phys_control *peer_channel(uint32_t address)
{
    uint32_t mapped = (address & 3) ? 0 : peer_ram(address, sizeof(struct phys_control));
    if (!mapped || (peer_control && address != peer_control)) return NULL;
    volatile struct phys_control *peer = dsp_memory(mapped);
    uint16_t depth = peer->depth;
    uint32_t list = peer->list, bytes = (uint32_t)depth * sizeof(struct phys_record);
    if (!depth || depth > PEER_MAX_DEPTH || (list & 3) || !peer_ram(list, bytes) ||
        (peer_control && (list != peer_list || depth != peer_depth)))
        return NULL;
#if BTH_LINK_INSTANCE
    uint32_t ring_first = link_regions[LINK_RING0].first, ring_end = link_regions[LINK_RING0].end;
    if (overlap(address, sizeof *peer, list, list + bytes) ||
        overlap(address, sizeof *peer, ring_first, ring_end) ||
        overlap(list, bytes, ring_first, ring_end)) return NULL;
#endif
    if (!peer_control) {
#if BTH_LINK_INSTANCE
        uint32_t most = bytes;          /* this peer cannot resize a published channel */
#else
        uint32_t most = PEER_MAX_DEPTH * sizeof(struct phys_record);
#endif
        peer_control = address;
        peer_list = list;
        peer_depth = depth;
#if BTH_LINK_INSTANCE
        peer_records = dsp_memory(peer_ram(list, bytes));
#endif
        link_region(LINK_PEER_CONTROL, address, sizeof(struct phys_control));
        link_region(LINK_PEER_RECORDS, list, peer_ram(list, most) ? most : bytes);
    }
    return peer;
}

#if BTH_LINK_INSTANCE
/* Take one snapshot of the producer index so an IRQ has a fixed bound. */
static void rx_irq(void)
{
    if (!physical || !(dsp_read(0x400000ec) & RX_BIT)) return;
    dsp_write(0x400001f8, 1);
    (void)dsp_read(0x400001f8);
    dsp_barrier();
    if (dsp_link_error()) {             /* an error found elsewhere (the watchdog line, a thread): no more of these */
        quiet();
        return;
    }

    volatile struct phys_control *peer = NULL;
    uint32_t address = dsp_read(PEER_CONTROL);
    if (address) {
        peer = peer_channel(address);
        /* The depth and the list are the ones peer_channel checked when the channel was first seen (re-review R1): what
         * bounds this loop and addresses the records is not read from the DSP a second time. */
        uint16_t depth = peer ? peer_depth : 0, read = peer ? peer->read : 0, write = peer ? peer->write : 0;
        if (!peer || read >= depth || write >= depth) {
            peer = NULL;
            link_fault(-EBADMSG);
        } else {
            const volatile struct phys_record *records = peer_records;
            while (read != write) {
                uint32_t token = records[read].token;
                if (records[read].length || (token & PREFIX) != PREFIX)
                    link_fault(-EBADMSG);
                else if (token == (PREFIX | 0x40))
                    link_fault(-ECONNRESET);
                else if (token != START_TOKEN && token != (PREFIX | 0x20) && token != (PREFIX | 0x30))
                    notify_host((uint8_t)token == 0xff ? UINT32_MAX : (uint8_t)token);
                read = (read + 1) % depth;
            }
            peer->read = read;
        }
    }

    dsp_barrier();
    dsp_write(0x50000138, RX_BIT);
    (void)dsp_read(0x50000138);
    dsp_barrier();
    if (!dsp_link_error()) dsp_write(0x400001f4, 1);
}
#else
static void rx_records(void)
{
    unsigned flags;
    if (!rx_begin(&flags)) return;
    uint32_t address = dsp_read(PEER_CONTROL);
    volatile struct phys_control *peer = address ? peer_channel(address) : NULL;
    uint16_t read = peer ? peer->read : 0, write = peer ? peer->write : 0;
    dsp_tcm_end(flags);
    if (address && !peer) link_fault(-EBADMSG);
    if (!peer) return;

    uint32_t control = peer_ram(address, sizeof *peer);
    uint32_t list = peer_ram(peer_list, sizeof(struct phys_record) * peer_depth);
    for (;;) {
        if (read >= peer_depth || write >= peer_depth) {
            link_fault(-EBADMSG);
            return;
        }
        if (read == write || dsp_link_error() || !rx_begin(&flags)) return;
        const volatile struct phys_record *record = dsp_memory(list + read * sizeof *record);
        uint32_t token = record->token, length = record->length;
        dsp_tcm_end(flags);
        if (length || (token & PREFIX) != PREFIX)
            link_fault(-EBADMSG);
        else if (token == (PREFIX | 0x40))
            link_fault(-ECONNRESET);
        else if (token != START_TOKEN && token != (PREFIX | 0x20) && token != (PREFIX | 0x30))
            notify_host((uint8_t)token == 0xff ? UINT32_MAX : (uint8_t)token);

        if (!rx_begin(&flags)) return;
        peer = dsp_memory(control);
        read = (read + 1) % peer_depth;
        peer->read = read;
        write = peer->write;
        dsp_tcm_end(flags);
    }
}

static void rx_irq(void)
{
    if (!physical || !(dsp_read(SET) & RX_BIT)) return;
    /* Stock clears data first. A producer advance after the final read
     * leaves a fresh doorbell for the next IRQ. The ACK is the last step. */
    dsp_write(CLEAR, RX_BIT);
    (void)dsp_read(CLEAR);
    dsp_barrier();
    if (!dsp_link_error()) rx_records();
    else quiet();
    dsp_write(SET, 1);
}
#endif

int dsp_link_prepare(void)
{
    /* boot_init_sram_sections installs the template from 0x10a96fec.
     * Reconstruct the fields used by the peer. up_rptun_init_ap2dsp
     * publishes ring 1. The DSP publishes ring 0 and may fill the trace.
     */
    memset(dsp_memory(LINK_SLOT), 0, DSP_TUNNEL_SLOT_SIZE);
    dsp_write(LINK_SLOT + 4, 0x02003d01);   /* BES slot header, semantics of this word unconfirmed */
    volatile struct resource *table = dsp_memory(LINK_RSC);
    *table = (struct resource){
        .version = RSC_VERSION, .count = 2,
        .trace_at = offsetof(struct resource, trace_type), .vdev_at = offsetof(struct resource, vdev_type),
        .trace_type = TRACE_TYPE, .trace_da = UINT32_MAX,
        .vdev_type = VDEV_TYPE, .device_id = RPMSG_DEVICE_ID, .notify = UINT32_MAX,
        .features = 7, .config_len = 0x40, .rings = 2,
        .ring = {{0}, {.da = bus(ap_ring), .align = EXPECT_ALIGN, .count = EXPECT_COUNT, .notify = UINT32_MAX}},
        .h2r_size = EXPECT_BUFSZ,
#if !BTH_LINK_INSTANCE
        .r2h_size = EXPECT_BUFSZ,
#endif
    };
    dsp_barrier();
    dsp_write(LINK_SLOT, LINK_ID);
    return 0;
}

int dsp_link_kick(void)
{
    /* hal_rmt_ipc_open and hal_rmt_ipc_start_recv.
     * Zero the AP channel backing and publish it before the first kick.
     */
    ap = (struct phys_control){
        .depth = CHANNEL_DEPTH, .list = bus(outgoing), .endpoint = bus(&ap),
        .first = DSP_TUNNEL_FIRST, .end = DSP_TUNNEL_END
    };
    memset(outgoing, 0, sizeof outgoing);
    ap_write = 0;
#if BTH_LINK_INSTANCE
    dsp_write(CLEAR, 0x10001);
    (void)dsp_read(CLEAR);
    dsp_barrier();
    dsp_write(0x400001f4, 1);
    dsp_write(0x400001f4, RX_BIT);
    dsp_write(PEER_CONTROL, 0);
#else
    dsp_write(CLEAR, 9);
#endif
    (void)dsp_read(CLEAR);
    dsp_barrier();
#if BTH_LINK_INSTANCE
    dsp_write(LINK_CONTROL, bus(&ap));
    dsp_barrier();
#else
    unsigned flags;
    if (!launch_begin(&flags)) return DSP_TCM_ASLEEP;
    uint32_t control = bus(&ap);
    dsp_write(LINK_CONTROL, control);
    dsp_barrier();
    uint32_t readback = dsp_read(LINK_CONTROL);
    dsp_tcm_end(flags);
    if (readback != control) return -EIO;
#endif
    physical = true;
    dsp_irq_disable(TX);
    dsp_irq_disable(RX);
    io_nvic_attach(TX, tx_irq);
    io_nvic_attach(RX, rx_irq);
#if BTH_LINK_INSTANCE
    return dsp_read(LINK_CONTROL) == BTH_IPC_CONTROL ? 0 : -EIO;
}

#undef dsp_link_kick
int bth_link_kick(void)
{
    unsigned flags = dsp_lock();
    int result = physical && !dsp_link_error() ? send_token(START_TOKEN) : -EIO;
    dsp_unlock(flags);
    return result;
#else
    return send_token(START_TOKEN);
#endif
}

#if !BTH_LINK_INSTANCE
static uint32_t pick(uint32_t live_value, uint32_t fallback, unsigned flag, unsigned *used)
{
    if (live_value) return live_value;
    *used |= flag;
    return fallback;
}

#endif

static bool power_of_two(uint32_t value) { return value && !(value & (value - 1)); }

static uint32_t ring_bytes(uint32_t count, uint32_t align)
{
    /* OpenAMP vring_size, including both event words, rounded as rptun_dev_start rounds it. */
    uint32_t avail_end = 16 * count + 2 * (3 + count);
    uint32_t used_end = ((avail_end + align - 1) & ~(align - 1)) + 2 * 3 + 8 * count;
    return (used_end + align - 1) & ~(align - 1);
}

static bool notify_id(uint32_t id) { return id == UINT32_MAX || id < NOTIFY_IDS; }

#if BSP_DSP_TRIAL && !BTH_LINK_INSTANCE
bool dsp_link_trial_das(uint32_t da[2])
{
    if (dsp_read(LINK_SLOT) != LINK_ID) return false;
    da[0] = dsp_read(LINK_RSC + offsetof(struct resource, ring[0].da));
    da[1] = dsp_read(LINK_RSC + offsetof(struct resource, ring[1].da));
    return true;
}
#endif

#if !BTH_LINK_INSTANCE
void dsp_link_clear(void)
{
    /* rptun_ops_ap2dsp_stop clears the first ring record after dsp_close. */
    if (dsp_read(LINK_SLOT) != LINK_ID) return;
    for (unsigned at = 0; at < sizeof(struct ring_layout); at += sizeof(uint32_t))
        dsp_write(LINK_RSC + offsetof(struct resource, ring[0]) + at, 0);
}
#endif

int dsp_link_resource(void)
{
    /* rptun_get_rsc_info scans the three fixed-size BES records. */
    unsigned slot = DSP_TUNNEL_FIRST;
    while (slot < DSP_TUNNEL_END && dsp_read(slot) != LINK_ID) slot += DSP_TUNNEL_SLOT_SIZE;
    if (slot == DSP_TUNNEL_END) return 1;
    if (slot != LINK_SLOT) return -EBADMSG;
    volatile struct resource *r = dsp_memory(LINK_RSC);
    uint32_t da0 = r->ring[0].da, da1 = r->ring[1].da;
    if (!da0 || da0 == UINT32_MAX || !da1 || da1 == UINT32_MAX) return 1;
    dsp_barrier();
#if BTH_LINK_INSTANCE
    /* The peer may write these words at any time. Validate the same snapshot we give to OpenAMP. */
    const struct resource snapshot = *r;
    const struct resource *read = &snapshot;
    if (!read->r2h_size) return 1;        /* its publication is still in progress */
#else
    const volatile struct resource *read = r;
#endif
    dsp_log(LINK_LOG "table slot=%08x da0=%08lx da1=%08lx features=%08lx status=%02x\n",
            slot, (unsigned long)da0, (unsigned long)da1, (unsigned long)read->features, read->status);
    if (read->version != RSC_VERSION || read->count != 2 ||
        read->trace_at != offsetof(struct resource, trace_type) || read->trace_type != TRACE_TYPE ||
        read->vdev_at != offsetof(struct resource, vdev_type) || read->vdev_type != VDEV_TYPE ||
        read->device_id != RPMSG_DEVICE_ID || read->rings != 2 || !(read->features & NS_FEATURE) ||
        read->config_len > DSP_TUNNEL_RSC_SIZE - offsetof(struct resource, h2r_size))
        return -EBADMSG;

    unsigned fallback = 0;
#if BTH_LINK_INSTANCE
    uint32_t h2r = read->h2r_size, r2h = read->r2h_size;
#else
    uint32_t h2r = pick(read->h2r_size, EXPECT_BUFSZ, 1, &fallback);
    uint32_t r2h = pick(read->r2h_size, EXPECT_BUFSZ, 2, &fallback);
#endif
    uint32_t sizes[] = {r2h, h2r};
    struct ring_layout rings[] = {read->ring[0], read->ring[1]};
    uint32_t features = read->features & 7u, config_len = read->config_len, vdev_id = read->notify;
    uint32_t mapped[2], bytes[2];
    for (unsigned i = 0; i < 2; i++) {
        struct ring_layout *q = &rings[i];
#if BTH_LINK_INSTANCE
        if (q->align != EXPECT_ALIGN || q->count != EXPECT_COUNT || sizes[i] != EXPECT_BUFSZ ||
            q->notify == START_TOKEN - PREFIX) return -EBADMSG;
#else
        q->align = pick(q->align, EXPECT_ALIGN, 4u << (2 * i), &fallback);
        q->count = pick(q->count, EXPECT_COUNT, 8u << (2 * i), &fallback);
#endif
        if (!power_of_two(q->align) || q->align < 4 || q->align > AP_RING_ALIGN ||
            !power_of_two(q->count) || q->count > MAX_COUNT || (q->da & (q->align - 1)) ||
            sizes[i] < 32 || sizes[i] > 4096 || !notify_id(q->notify)) return -EBADMSG;
        bytes[i] = ring_bytes(q->count, q->align) + sizes[i] * q->count;
        if (bytes[i] > AP_RING_SIZE) return -EBADMSG;
        if (i == 0) mapped[i] = peer_ram(q->da, bytes[i]);
        else mapped[i] = q->da == bus(ap_ring) ? q->da : 0;
    }
    if (!mapped[0] || !mapped[1] || !notify_id(vdev_id) ||
        (!(features & BUFSZ_FEATURE) && (h2r != EXPECT_BUFSZ || r2h != EXPECT_BUFSZ)) ||
        ((features & BUFSZ_FEATURE) && config_len < 8)) return -EBADMSG;
#if BTH_LINK_INSTANCE
    if (!(features & BUFSZ_FEATURE) || rings[0].da != da0 || rings[1].da != da1) return -EBADMSG;
    unsigned region_flags = dsp_lock();
    bool collision = false;
    for (unsigned i = LINK_PEER_CONTROL; i <= LINK_PEER_RECORDS; i++)
        collision |= overlap(mapped[0], bytes[0], link_regions[i].first, link_regions[i].end);
    if (!collision) link_region(LINK_RING0, rings[0].da, bytes[0]);
    dsp_unlock(region_flags);
    if (collision) return -EBADMSG;
#endif
    dsp_log(LINK_LOG "geometry fallback=%02x a0=%lu n0=%lu id0=%08lx a1=%lu n1=%lu id1=%08lx h2r=%lu r2h=%lu\n",
            fallback, (unsigned long)rings[0].align, (unsigned long)rings[0].count, (unsigned long)rings[0].notify,
            (unsigned long)rings[1].align, (unsigned long)rings[1].count, (unsigned long)rings[1].notify,
            (unsigned long)h2r, (unsigned long)r2h);
    r->ring[0].align = rings[0].align;
    r->ring[0].count = rings[0].count;
    r->ring[1].align = rings[1].align;
    r->ring[1].count = rings[1].count;
    r->r2h_size = r2h;
    r->h2r_size = h2r;

    /* live is false here (never set, or cleared by the last stop): no IRQ or kick touches what is set up now. */
    memset(queue, 0, sizeof queue);
    memset(private_ring, 0, sizeof private_ring);
    for (unsigned i = 0; i < 2; i++) {
        uint32_t align = rings[i].align, count = rings[i].count;
#if BTH_LINK_INSTANCE
        queue[i].wire = i == 0 ? dsp_memory(mapped[0]) : ap_ring;
#else
        queue[i].wire = i ? ap_ring : NULL;
        queue[i].mapped = mapped[i];
#endif
        queue[i].wire_da = rings[i].da;
        queue[i].count = count;
        queue[i].ring_size = ring_bytes(count, align);
        queue[i].buffer_size = sizes[i];
        queue[i].used_offset = (16 * count + 2 * (3 + count) + align - 1) & ~(align - 1);
#if BTH_LINK_INSTANCE
        for (uint32_t n = 0; n < queue[i].ring_size; n++) queue[i].wire[n] = 0;
#else
        if (i) memset(ap_ring, 0, queue[i].ring_size);
        else for (uint32_t n = 0; n < bytes[i];) {
            uint32_t length = bytes[i] - n > 512 ? 512 : bytes[i] - n;
            unsigned flags;
            if (!launch_begin(&flags)) return DSP_TCM_ASLEEP;
            volatile uint8_t *p = dsp_memory(mapped[i] + n);
            for (unsigned j = 0; j < length; j++) p[j] = 0;
            dsp_tcm_end(flags);
            n += length;
        }
#endif
    }
#if !BTH_LINK_INSTANCE
    link_region(LINK_RING0, rings[0].da, bytes[0]);
#endif
#ifndef DSP_HOST
    /* The resource OpenAMP consumes: only checked geometry, the AP's private rings, and none of the peer's pointers,
     * negotiated status, trace or command words (a zero command word keeps rptun_command quiet). */
    struct resource trusted = {
        .version = RSC_VERSION, .count = 2,
        .trace_at = offsetof(struct resource, trace_type), .vdev_at = offsetof(struct resource, vdev_type),
        .trace_type = TRACE_TYPE, .trace_da = UINT32_MAX,
        .vdev_type = VDEV_TYPE, .device_id = RPMSG_DEVICE_ID, .notify = vdev_id,
        .features = features, .config_len = sizeof(struct fw_rsc_config), .rings = 2,
        .ring = {rings[0], rings[1]}, .h2r_size = h2r, .r2h_size = r2h,
    };
#if BTH_LINK_INSTANCE
    /* The master assigns IDs. In the stock seed, ring 0 starts at 0
     * and the vdev is ANY. Passing that combination to this OpenAMP
     * would allocate vdev 0 before trying to reserve ring 0.
     */
    trusted.notify = UINT32_MAX;
    trusted.ring[0].notify = trusted.ring[1].notify = UINT32_MAX;
#endif
    for (unsigned i = 0; i < 2; i++) {
        trusted.ring[i].da = (uint32_t)(uintptr_t)private_ring[i];
        trusted.ring[i].pa = 0;
    }
    memset(&local_table, 0, sizeof local_table);
    memcpy(&local_table, &trusted, offsetof(struct resource, bes_size));
#endif
    dsp_barrier();
    unsigned flags = dsp_lock();
    resource = r;
    live = true;
    dsp_unlock(flags);
    return 0;
}

#if !BTH_LINK_INSTANCE
static void publish_ids(void)
{
#ifndef DSP_HOST
    resource->notify = local_table.rpmsg_vdev.notifyid;
    resource->accepted = local_table.rpmsg_vdev.gfeatures;
    resource->ring[0].notify = rx_notify = local_table.rpmsg_vring0.notifyid;
    resource->ring[1].notify = tx_notify = local_table.rpmsg_vring1.notifyid;
    dsp_barrier();
    if (seeded) resource->status = local_table.rpmsg_vdev.status;
#else
    rx_notify = resource->ring[0].notify;
    tx_notify = resource->ring[1].notify;
#endif
    mirrored = true;
}

static bool rx_offers_pending(void)
{
    const volatile uint16_t *avail = (const volatile void *)(private_ring[0] + 16 * queue[0].count);
    return avail[1] != queue[0].offered;
}

static int seed_rx(void)
{
    if (!rx_offers_pending()) return -EIO;
    do {
        unsigned flags;
        if (!launch_begin(&flags)) return DSP_TCM_ASLEEP;
        int result = publish_offers(0);
        dsp_tcm_end(flags);
        if (result) return result;
    } while (rx_offers_pending());

    unsigned flags = dsp_lock();
    seeded = true;
    publish_ids();
    if (send_token(PREFIX | rx_notify)) pending |= 1;
    dsp_unlock(flags);
    return 0;
}
#endif

/* OpenAMP kicked a virtqueue. A no-op once stop has begun. */
static int link_notify(uint32_t id)
{
    if (id == UINT32_MAX) id = 0xff;
    if (id > 0xff) return -EINVAL;
    unsigned flags = dsp_lock();
    if (!physical || !live || dsp_link_error()) {
        dsp_unlock(flags);
        return 0;
    }
#if BTH_LINK_INSTANCE
    int result = publish_offers(0);
    if (!result) result = publish_offers(1);
    if (!result) {
#ifndef DSP_HOST
        resource->notify = local_table.rpmsg_vdev.notifyid;
        resource->accepted = local_table.rpmsg_vdev.gfeatures;
        resource->ring[0].notify = rx_notify = local_table.rpmsg_vring0.notifyid;
        resource->ring[1].notify = tx_notify = local_table.rpmsg_vring1.notifyid;
        dsp_barrier();
        resource->status = local_table.rpmsg_vdev.status;
#else
        rx_notify = resource->ring[0].notify;
        tx_notify = resource->ring[1].notify;
#endif
        mirrored = true;
        /* OpenAMP may notify during virtio creation before register_callback. */
        if (send_token(PREFIX | id)) {
            if (id == rx_notify) pending |= 1;
            else if (id == tx_notify) pending |= 2;
            else result = -ENOBUFS;
        }
    }
    if (result) link_fault(result);
    dsp_unlock(flags);
    return result;
#else
    publish_ids();
    if (id == rx_notify) {
        if (seeded && rx_offers_pending()) returns_watch();
        dsp_unlock(flags);
        return 0;
    }
    int result = publish_offers(1);
    if (!result && send_token(PREFIX | id)) {
        if (id == tx_notify) pending |= 2;
        else result = -ENOBUFS;
    }
    if (result) link_fault(result);
    dsp_unlock(flags);
    return result;
#endif
}

#ifndef DSP_HOST
static const char *peer_name(struct rptun_dev_s *dev) { (void)dev; return PEER_NAME; }
static const char *ap_name(struct rptun_dev_s *dev)
{
    (void)dev;
#if BTH_LINK_INSTANCE
    return "ap";
#else
    return "m55c0";
#endif
}
static bool master(struct rptun_dev_s *dev) { (void)dev; return true; }
static int transport_ready(struct rptun_dev_s *dev) { (void)dev; return 0; }
static int configure(struct rptun_dev_s *dev, void *data)
{
    (void)dev;
    (void)data;
    return physical && live ? 0 : -ESHUTDOWN;
}

static struct rptun_rsc_s *checked_table(struct rptun_dev_s *dev)
{
    (void)dev;
    return &local_table;
}

static int notify(struct rptun_dev_s *dev, uint32_t id)
{
    (void)dev;
    return link_notify(id);
}

static int register_callback(struct rptun_dev_s *dev, rptun_callback_t cb, void *arg)
{
    (void)dev;
    unsigned flags = dsp_lock();
    callback = cb;
    callback_arg = arg;
    dsp_unlock(flags);
    return 0;
}

static const struct rptun_ops_s ops = {
    .get_local_cpuname = ap_name, .get_cpuname = peer_name,
    .get_resource = checked_table, .is_master = master, .config = configure, .start = transport_ready,
    .stop = transport_ready, .notify = notify, .register_callback = register_callback,
};
static struct rptun_dev_s tunnel = {.ops = &ops};

/* rpmsg_device_created after each good start: the remoteproc behind our device, through OpenAMP's public structures
 * (rptun's own is private). Accepted only if it runs on our table. */
static void created(struct rpmsg_device *rdev, void *priv)
{
    (void)priv;
    if (strcmp(rpmsg_get_cpuname(rdev), PEER_NAME)) return;
    struct rpmsg_virtio_device *rvdev = metal_container_of(rdev, struct rpmsg_virtio_device, rdev);
    if (!rvdev->vdev) return;
    struct remoteproc_virtio *rpvdev = metal_container_of(rvdev->vdev, struct remoteproc_virtio, vdev);
    struct remoteproc *found = rpvdev->priv;
    if (found && found->rsc_table == (void *)&local_table) rproc = found;
}

#if BSP_BTH
#if BTH_LINK_INSTANCE
#define OTHER_WORKER dsp_link_worker
#define THIS_WORKER bth_link_worker
#else
#define OTHER_WORKER bth_link_worker
#define THIS_WORKER dsp_link_worker
#endif
extern pid_t OTHER_WORKER(void);
pid_t THIS_WORKER(void) { return worker; }
#endif

static void find_worker(struct tcb_s *tcb, void *arg)
{
    unsigned *found = arg;
    if (strcmp(tcb->name, "rptun")) return;
#if BSP_BTH
    if (tcb->pid == OTHER_WORKER()) return;
#endif
    worker = tcb->pid;
    (*found)++;
}

/* NuttX's rptun thread is idle exactly when it waits on its receive semaphore: then no notification is being handled and
 * none is queued (a post would have woken it). Its first wait after rptun_initialize is that one (rptun_thread, no
 * autostart), which is how that semaphore is learned without reaching into rptun's private data. */
static bool worker_resting(void)
{
    unsigned flags = dsp_lock();
    struct tcb_s *tcb = nxsched_get_tcb(worker);
    bool rest = tcb && tcb->task_state == TSTATE_WAIT_SEM && tcb->waitobj == resting;
    dsp_unlock(flags);
    return rest;
}

static int learn_worker(void)
{
    unsigned found = 0;
    nxsched_foreach(find_worker, &found);
    if (found != 1) return -ESRCH;
    for (unsigned ms = 0; ms < WORKER_MS; ms++) {
        unsigned flags = dsp_lock();
        struct tcb_s *tcb = nxsched_get_tcb(worker);
        if (tcb && tcb->task_state == TSTATE_WAIT_SEM) resting = tcb->waitobj;
        dsp_unlock(flags);
        if (resting) return 0;
        io_sleep_ms(1);
    }
    return -ETIMEDOUT;
}

static int register_tunnel(void)
{
    unsigned found = 0;
    nxsched_foreach(find_worker, &found);
    if (found) return -EEXIST;          /* the worker must be recognizable as ours */
    int result = rptun_initialize(&tunnel);
#if BSP_BTH
    if (!result) result = learn_worker();
    if (!result) result = rpmsg_register_callback(&tunnel, created, NULL, NULL, NULL);
#else
    if (!result) result = rpmsg_register_callback(&tunnel, created, NULL, NULL, NULL);
    if (!result) result = learn_worker();
#endif
    return result;
}

/* After a stop or a failed start: remoteproc back to OFFLINE and its notify-ID bitmap empty, as remoteproc_init left it
 * (finding 5). remoteproc_shutdown, which rptun's stop uses, keeps the bitmap; only remoteproc_stop clears it, and that
 * would run the stop operation a second time. So clear it here, under the remoteproc's own lock. */
static int release_ids(void)
{
    if (!rproc) return -ENODEV;
    if (rproc->state != RPROC_OFFLINE && remoteproc_shutdown(rproc)) return -EBUSY;
    metal_mutex_acquire(&rproc->lock);
    bool offline = rproc->state == RPROC_OFFLINE;
    if (offline) rproc->bitmap = 0;
    metal_mutex_release(&rproc->lock);
    return offline ? 0 : -EBUSY;
}
#else
static bool worker_resting(void) { return dsp_host_rptun_resting(); }
static int release_ids(void) { dsp_host_rptun_release_ids(); return 0; }

/* Give the host peer the same transport adapter the target's rptun ops use. */
void *dsp_host_private_ring(unsigned i) { return private_ring[i]; }
int dsp_host_link_notify(uint32_t id) { return link_notify(id); }
#endif

/* The kick OpenAMP owes after receiving (re-review R2). Its receive path gives a buffer back by putting it on the private
 * avail ring, and in NuttX 12.10.0's rpmsg_virtio.c the virtqueue_kick that should follow cannot be reached: in
 * rpmsg_virtio_rx_callback it stands under `if (!next_hdr)` inside the branch taken only when next_hdr is set. The mirror
 * publishes offers on a kick, so without one the DSP had no buffer left after a ring's worth of its own messages with no
 * AP send in between. The link makes the kick up: whenever rptun has been woken for the DSP, a timer looks every tick
 * (every 10 after the first 16) until rptun's thread rests, then mirrors ring 0's returns and rings as a kick would.
 * It runs in the timer interrupt and ends by itself once the thread rests or the link is no longer live. */
#ifndef DSP_HOST
static struct wdog_s returns_timer;
static void returns_due(wdparm_t arg);
static void returns_arm(unsigned ticks) { wd_start(&returns_timer, ticks, returns_due, 0); }
static void returns_cancel(void) { wd_cancel(&returns_timer); }
#else
void dsp_host_timer(void (*due)(void), unsigned ticks);     /* one shot; a new call replaces it; NULL cancels */
static void returns_check(void);
static void returns_arm(unsigned ticks) { dsp_host_timer(returns_check, ticks); }
static void returns_cancel(void) { dsp_host_timer(NULL, 0); }
#endif

static void returns_check(void)
{
    unsigned flags = dsp_lock();
    if (physical && live && !dsp_link_error()) {
#if !BTH_LINK_INSTANCE
        if (!seeded) {
            dsp_unlock(flags);
            return;
        }
#endif
        if (!mirrored || !worker_resting()) {
            if (returns_tries < UINT8_MAX) returns_tries++;
#if BTH_LINK_INSTANCE
            if (returns_tries == 36) link_fault(-ETIMEDOUT);
            else
#endif
            returns_arm(returns_tries < 16 ? 1 : 10);
        } else {
#if BTH_LINK_INSTANCE
            uint16_t before = queue[0].offered;
            int result = publish_offers(0);
            if (result) link_fault(result);
            else if (queue[0].offered != before && send_token(PREFIX | rx_notify)) pending |= 1;
#else
            if (rx_offers_pending()) {
                unsigned tcm_flags;
                if (dsp_tcm_begin(&tcm_flags)) {
                    int result = publish_offers(0);
                    dsp_tcm_end(tcm_flags);
                    return_denied = false;
                    if (result) link_fault(result);
                    else {
                        if (send_token(PREFIX | rx_notify)) pending |= 1;
                        if (rx_offers_pending()) returns_arm(1);
                    }
                } else {
                    dsp_tcm_denied(DSP_TCM_RETURN);
                    uint32_t now = boot_time_ms();
                    if (!return_denied) return_denied_at = now;
                    return_denied = true;
                    if (now - return_denied_at >= 2000) link_fault(DSP_TCM_ASLEEP);
                    else returns_arm(1);
                }
            }
#endif
        }
    }
    dsp_unlock(flags);
}

#ifndef DSP_HOST
static void returns_due(wdparm_t arg)
{
    (void)arg;
    returns_check();
}
#endif

static void returns_watch(void)
{
#if !BTH_LINK_INSTANCE
    if (return_denied) return;         /* the refusal already scheduled the next tick */
#endif
    returns_tries = 0;
    returns_arm(1);
}

int dsp_link_start(void)
{
    if (broken) return broken;
#ifdef DSP_HOST
    registered = true;
    int result = dsp_host_rptun_start();
#else
    if (!registered) {
        int result = register_tunnel();
        if (result) {
            broken = result;            /* rptun_initialize must not run twice */
            dsp_log(LINK_LOG "rptun register errno=%d\n", result);
            return result;
        }
        registered = true;              /* NuttX keeps the device and worker across STOP/START. */
    }
#if BTH_LINK_INSTANCE
    int result = bth_endpoints_listen();
#else
    int result = smf_listen();
#endif
    if (!result) {
        result = rptun_boot(PEER_NAME);
        /* A start that failed after remoteproc_config leaves rptun READY, which no later start or stop leaves. One that
         * failed before rpmsg_device_created gave us no remoteproc to bring back: the DSP is then not started again in
         * this run, and Alone serves. */
        if (result && release_ids()) {
            broken = result;
            dsp_log(LINK_LOG "rptun start errno=%d, ids not released: no DSP restart in this run\n", result);
        }
    }
#endif
    if (!result) {
        running = true;
#if !BTH_LINK_INSTANCE
        result = seed_rx();
        if (result) return result;
#endif
        dsp_log(LINK_LOG "virtio ids=%08lx/%08lx features=%08lx status=%02x\n",
                (unsigned long)resource->ring[0].notify, (unsigned long)resource->ring[1].notify,
                (unsigned long)resource->accepted, resource->status);
#if !defined(DSP_HOST) && BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
        dsp_log(LINK_LOG "rptun ids=%08lx heap=%lu\n", rproc ? (unsigned long)rproc->bitmap : 0ul,
                (unsigned long)mallinfo().uordblks);
#endif
    }
    return result;
}

/* Teardown (finding 4): after the IRQs are gone and the link is no longer live, nothing can queue new work for rptun, and
 * work already queued finds nothing to import and nothing to publish. Wait (bounded) until rptun's thread rests, and only
 * then let rptun free its virtqueues. A thread that does not come to rest keeps all it uses: rptun is then not stopped,
 * not started again in this run, and only AP memory is ever touched by it (the private rings never point at the DSP). */
int dsp_link_stop(void)
{
    unsigned flags = dsp_lock();
    bool was_physical = physical, was_running = running;
    physical = running = live = mirrored = false;
#if !BTH_LINK_INSTANCE
    seeded = return_denied = false;
#endif
    returns_cancel();
    dsp_irq_detach(RX);
    dsp_irq_detach(TX);
    if (was_physical) {
#if BTH_LINK_INSTANCE
        dsp_write(0x400001f8, 0x10001);
        dsp_write(CLEAR, RX_BIT | TX_ACK);
#else
        dsp_write(CLEAR, RX_BIT | TX_ACK | 9);
#endif
        (void)dsp_read(CLEAR);
#if BTH_LINK_INSTANCE
        dsp_write(LINK_CONTROL, 0);
#endif
        dsp_barrier();
    }
    dsp_unlock(flags);

    int result = 0;
    for (unsigned ms = 0; registered && !worker_resting(); ms++) {
        if (ms == FENCE_MS) {
            result = -ETIMEDOUT;
            break;
        }
        io_sleep_ms(1);
    }
    if (!result) {
#ifdef DSP_HOST
        if (registered) dsp_host_rptun_stop();
        registered = false;
        if (was_running) result = release_ids();
#else
#if BTH_LINK_INSTANCE
        bth_endpoints_unlisten();
        bth_kws_unlisten();
#else
        smf_unlisten();
#endif
        if (was_running) result = rptun_poweroff(PEER_NAME);
        if (was_running && !result) result = release_ids();
#endif
    }
    if (result && !broken) {
        broken = result;
        dsp_log(LINK_LOG "rptun stop errno=%d, no restart in this run\n", result);
    }
    flags = dsp_lock();
    resource = NULL;
    memset(&ap, 0, sizeof ap);
    memset(outgoing, 0, sizeof outgoing);   /* hal_rmt_ipc_close clears its channel state */
    memset(link_regions, 0, sizeof link_regions);
    pending = 0;
    ap_write = 0;
    peer_control = peer_list = 0;
    peer_depth = 0;
#if BTH_LINK_INSTANCE
    peer_records = NULL;
#endif
    dsp_unlock(flags);
    return result;
}

bool dsp_link_live(void) { return live; }
