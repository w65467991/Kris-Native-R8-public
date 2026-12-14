/* Part 1 §2 and Part 2 §§2–5, AP side of SMF. */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#ifndef DSP_HOST
#include <nuttx/rpmsg/rpmsg.h>
#endif

#include "audio.h"
#if BSP_DSP_TRIAL
#include "audio_dsp.h"
#endif
#include "boot.h"
#include "dsp.h"
#include "dsp_link.h"
#include "dsp_identity.h"
#include "dsp_port.h"
#include "dsp_windows.h"
#include "input.h"
#include "smf.h"

#ifndef SMF_BTH_INSTANCE
#define SMF_BTH_INSTANCE 0
#endif
#if SMF_BTH_INSTANCE
#include "bth.h"
#include "bth_kws.h"
#include "bth_stream.h"
#define smf_announce bth_smf_announce
#define smf_receive bth_smf_receive
#define smf_bound bth_smf_bound
#define smf_poll bth_smf_poll
#define dsp_link_error bth_link_error
#define SMF_PEER_ENDPOINT BTH_SMF_ENDPOINT
enum { PEER = 6, SMF_VAD = 0x18, CODEC2 = 2, VAD_EVENT = 0x10, NOTIFY_BYTES = 0x88 };
enum { ADD_BYTES = 32, REMOVE_BYTES = 16 };
#else
#define SMF_PEER_ENDPOINT SMF_ENDPOINT
enum { PEER = 4 };
#endif

enum { AP = 1, AP_BIT = 1 << AP, DSP_BIT = 1 << PEER };
enum { REGISTERED = 0xe, READY = 0xf, ICS_BYTES = 0xab8, HEAD_BYTES = 8 };
enum { MAGIC = 0xbe5be5beu, SCRIPT_BYTES = 0x5000, MAX_LOGGED = 4 };
enum { ADD = 0x90, REMOVE = 0x92, SET = 0x94, GET = 0x96, ALLOC = 0x20, FREE = 0x22,
       JOB = 0xf1, DEVICE = 0xf3, NOTIFY = 0xff, SUCCESS = 0x20, OPTIONS = 0x40,
       TIMEOUT_MS = 1000, RX_COUNT = 8, RPMSG_PAYLOAD = 496, PENDING = 1 };

#if !SMF_BTH_INSTANCE
static bool prepared;
static volatile bool bound, message;
static unsigned logged;
#else
static volatile bool bound;
#endif
static int (*send_media)(void *, const uint8_t *, size_t);
static void *send_arg;
#if SMF_BTH_INSTANCE
static bool source_requested, removing, codec_running;
static int codec_error;
static unsigned device_logged, media_logged, notify_logged;
static uint8_t counter, vad_sequence;
static const char vad_name[8] = BTH_STREAM_NAME;
#else
static bool capture, codec_running, source_requested, removing, codec_failed;
static unsigned events, set_replies, jobs, unknown, refused, invalid;
static bool pool_name_logged;
static uint8_t counter, source_sequence, recorder_sequence;
#endif
static struct received { size_t size; uint8_t data[RPMSG_PAYLOAD]; } inbox[RX_COUNT];
static unsigned head, count;
static struct request {
    uint32_t began, deadline;
    uint8_t command, counter, id, sequence;
    int result;
} stream;
#if !SMF_BTH_INSTANCE
static struct request param, pool;
static uint8_t smf_pool[DSP_SMF_POOL_SIZE] DSP_PSRAM_DATA;
static const char param_path[] = "algo/params";
static const char recorder_name[8] = "arec2", mono_name[8] = "mic1", stereo_name[8] = "mic0";

/* The peer echoes these addresses. Use local storage and match the
 * returned fields even when a response has arrived after a timeout. */
static uint8_t *shared(void)
{
#ifdef DSP_HOST
    return smf_pool;
#else
    return dsp_memory((uintptr_t)smf_pool + DSP_PSRAM_ALIAS);
#endif
}

static uint32_t shared_address(unsigned offset)
{
#ifdef DSP_HOST
    return 0x3a100000u + offset;
#else
    return (uintptr_t)shared() + offset;
#endif
}
#endif

static unsigned get16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static void put16(uint8_t *p, unsigned word) { p[0] = word; p[1] = word >> 8; }

static void put32(volatile uint8_t *p, uint32_t word)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(word >> (8 * i));
}

static uint32_t get32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

#if !SMF_BTH_INSTANCE
#if BSP_BTH
static bool ics_published;

void smf_ics_prepare(void)
{
    if (ics_published) return;
#else
int smf_prepare(void)
{
    const uint8_t *script = dsp_memory(DSP_SCRIPT_NOR);
    uint32_t crc = dsp_crc32(script, DSP_SCRIPT_FILE_SIZE);
    dsp_log("D1 script addr=%08x size=%u crc=%08lx want=%08lx\n", DSP_SCRIPT_NOR,
            DSP_SCRIPT_FILE_SIZE, (unsigned long)crc, (unsigned long)DSP_SCRIPT_FILE_CRC);
    if (crc != DSP_SCRIPT_FILE_CRC) return -ENODATA;

#endif
    /* smf::ics::Register, RtcSync and SetScript. AP is ready when its
     * publication is complete. The stock's nominal length is 0x5000.
     */
    volatile uint8_t *ics = dsp_memory(DSP_ICS_FIRST);
    memset((void *)ics, 0, DSP_ICS_SIZE);
    put32(ics, MAGIC);
    put32(ics + 4, ICS_BYTES);
    put32(ics + 8, 0x20251127);
    put32(ics + 0xab0, ICS_BYTES);
    put32(ics + 0xab4, MAGIC);
    memcpy((void *)(ics + 0x10 + 8 * AP), "m55c0", 6);
    ics[REGISTERED] = AP_BIT;
    put32(ics + 0x190, DSP_SCRIPT_NOR);
    put32(ics + 0x194, SCRIPT_BYTES);
    put32(ics + 0x198, (uint32_t)time(NULL));
    put32(ics + 0x19c, dsp_read(0x40000288) >> 4);
    dsp_barrier();
    ics[READY] = AP_BIT;
    dsp_barrier();
#if BSP_BTH
    ics_published = true;
}

void smf_ics_bth_stopped(void)
{
    unsigned flags = dsp_lock();
    volatile uint8_t *ics = dsp_memory(DSP_ICS_FIRST);
    ics[READY] &= ~0x40u;
    ics[REGISTERED] &= ~0x40u;
    dsp_barrier();
    dsp_unlock(flags);
}

int smf_prepare(void)
{
    uint32_t crc = dsp_crc32(dsp_memory(DSP_SCRIPT_NOR), DSP_SCRIPT_FILE_SIZE);
    dsp_log("D1 script addr=%08x size=%u crc=%08lx want=%08lx\n", DSP_SCRIPT_NOR,
            DSP_SCRIPT_FILE_SIZE, (unsigned long)crc, (unsigned long)DSP_SCRIPT_FILE_CRC);
    if (crc != DSP_SCRIPT_FILE_CRC) return -ENODATA;
    smf_ics_prepare();
#endif
    prepared = true;
    return 0;
}
#endif

int smf_announce(const char *name, uint32_t dest,
                 int (*bind)(void *, const char *, uint32_t),
                 int (*send)(void *, const uint8_t *, size_t), void *arg)
{
#if !SMF_BTH_INSTANCE
    if (!prepared) return -ENOENT;
#endif
    if (strcmp(name, SMF_PEER_ENDPOINT)) return -ENOENT;
    if (bound) return -EALREADY;
    /* master_bind / create_ept and the private five-byte ICS offer. */
    uint8_t offer[5] = {0};
    put32(offer + 1, DSP_ICS_FIRST);
    int result = bind(arg, name, dest);
    if (!result) {
        result = send(arg, offer, sizeof offer);
        if (result == sizeof offer) result = 0;
        else if (result >= 0) result = -EIO;
    }
#if SMF_BTH_INSTANCE
    bth_log("D5 kws SMF bind len=%u errno=%d\n", (unsigned)sizeof offer, result);
#else
    dsp_log("D1 ns name=%s addr=%08lx result=%d\n", name, (unsigned long)dest, result);
#endif
    if (!result) {
        send_media = send;
        send_arg = arg;
    }
    bound = !result;
    return result;
}

#if SMF_BTH_INSTANCE
static bool first_messages(unsigned *logged)
{
    unsigned flags = dsp_lock();
    bool show = *logged < MAX_LOGGED;
    if (show) (*logged)++;
    dsp_unlock(flags);
    return show;
}

static void log_bth_message(const uint8_t *data, size_t size, unsigned type)
{
    if (!first_messages(type == NOTIFY ? &notify_logged : &media_logged)) return;
    static const char hex[] = "0123456789abcdef";
    char first[49];
    size_t n = size < 24 ? size : 24;
    for (size_t i = 0; i < n; i++) {
        first[2 * i] = hex[data[i] >> 4];
        first[2 * i + 1] = hex[data[i] & 15];
    }
    first[2 * n] = 0;
    bth_log("D5 kws smf %stype=%03x id=%02x action=%02x flags=%02x len=%u hex=%s\n",
            type == NOTIFY ? "kind=notify " : "", type, size > 5 ? data[5] : 0,
            size > 6 ? data[6] : 0, size > 7 ? data[7] : 0, (unsigned)size, first);
}

static unsigned body_offset(const uint8_t *data)
{
    unsigned ext = data[7] & 15;
    return HEAD_BYTES + (ext == 1 || ext == 2 ? 16 : 0) + (data[7] & 0x10 ? 16 : 0);
}

static void log_bth_device(const uint8_t *data, size_t size)
{
    if (!first_messages(&device_logged)) return;
    unsigned body = size >= HEAD_BYTES ? body_offset(data) : HEAD_BYTES;
    bth_log("D5 kws device id=%u action=%u rate=%lu bits=%u ch=%u map=%05lx len=%u\n",
            size > 5 ? data[5] : 0, size > 6 ? data[6] : 0,
            size >= body + 4 ? (unsigned long)get32(data + body) : 0ul,
            size > body + 4 ? data[body + 4] : 0, size > body + 5 ? data[body + 5] : 0,
            size >= body + 12 ? (unsigned long)get32(data + body + 8) : 0ul, (unsigned)size);
}
#else
static void log_message(const uint8_t *data, size_t size, unsigned type, const char *kind)
{
    if (logged >= MAX_LOGGED) return;
    logged++;
    static const char hex[] = "0123456789abcdef";
    char first[33];
    size_t n = size < 16 ? size : 16;
    for (size_t i = 0; i < n; i++) {
        first[2 * i] = hex[data[i] >> 4];
        first[2 * i + 1] = hex[data[i] & 15];
    }
    first[2 * n] = 0;
    dsp_log("D1 smf kind=%s type=%03x len=%u hex=%s\n", kind, type, (unsigned)size, first);
}
#endif

#if SMF_BTH_INSTANCE
static int notify(const uint8_t *data, size_t size, unsigned body);
static int receive_media(uint8_t *data, size_t size);

static int receive_bth(const uint8_t *data, size_t size, unsigned type)
{
    unsigned flags = dsp_lock();
    bool closing = removing;
    dsp_unlock(flags);
    if (closing && (size < HEAD_BYTES || (type != REMOVE + 1 && (type != DEVICE || data[6])))) {
        bth_kws_late();
        return 0;
    }
    if (size < HEAD_BYTES) {
        /* internal_extra_data_recv, CPU 6. Direct-link ICS and connect-to-AP only. */
        if (size != 5) return -EBADMSG;
        uint32_t value = get32(data + 1);
        if (data[0] == 0) return value == DSP_ICS_FIRST ? 0 : -EBADMSG;
        return data[0] == 1 && value == AP ? 0 : -ENOTSUP;
    }
    unsigned length = data[2] | (data[3] & 15u) << 8;
    if (length != size || size > RPMSG_PAYLOAD || data[1] >> 4 != PEER || data[3] >> 4 != AP)
        return -EBADMSG;
    /* Notifications only update counters and log. Process them as each checked
     * packet arrives so a full RX ring of events cannot fill the control queue. */
    if (type == NOTIFY) {
        unsigned body = body_offset(data);
        return body <= size ? notify(data, size, body) : -EBADMSG;
    }
    flags = dsp_lock();
    int result = 0;
    if (count == RX_COUNT) result = -EOVERFLOW;
    else {
        struct received *entry = &inbox[(head + count++) % RX_COUNT];
        entry->size = size;
        memcpy(entry->data, data, size);
    }
    dsp_unlock(flags);
    return result;
}

int smf_receive(const uint8_t *data, size_t size)
{
    unsigned type = size >= 2 ? get16(data) & 0xfff : size ? data[0] : 0;
    if (type == DEVICE) log_bth_device(data, size);
    int result = receive_bth(data, size, type);
    if (result) log_bth_message(data, size, type);
    return result;
}
#else
int smf_receive(const uint8_t *data, size_t size)
{
    if (!prepared) return -EBADMSG;
    if (!size) return -EBADMSG;
    if (size < HEAD_BYTES) {
        log_message(data, size, data[0], "private");
        if (size != 5 || (data[0] == 0 && get32(data + 1) != DSP_ICS_FIRST)) return -EBADMSG;
        return 0;
    }

    /* MsgService::Send and the capture study's little-endian header.
     * The low twelve bits at +2 give the entire SMF message length. */
    unsigned type = data[0] | (data[1] & 15u) << 8;
    unsigned length = data[2] | (data[3] & 15u) << 8;
    unsigned flags = dsp_lock();
    bool capturing = capture;
    int result = 0;
    if (length != size || size > RPMSG_PAYLOAD) {
        result = -EBADMSG;
    } else if (capturing) {
        if (count == RX_COUNT) {
            result = -EOVERFLOW;
        } else {
            struct received *entry = &inbox[(head + count++) % RX_COUNT];
            entry->size = size;
            memcpy(entry->data, data, size);
        }
    }
    dsp_unlock(flags);
    if (!capturing && type != SET && type != GET + 1)
        log_message(data, size, type, result ? "invalid" : "media");
    /* During a capture this ends the link: say which message did it. */
    if (result && capturing && invalid++ < 4)
        dsp_log("D2 invalid smf=%03x length=%u size=%u errno=%d\n", type, length, (unsigned)size, result);
    if (result) return result;
    message = true;
    return 0;
}
#endif

int smf_bound(void) { return bound ? 0 : 1; }
#if !SMF_BTH_INSTANCE
int smf_message(void) { return message ? 0 : 1; }

int smf_ready(void)
{
    /* smf_ics_sync_ready waits on both magic and the DSP's byte bit. */
    const volatile uint8_t *ics = dsp_memory(DSP_ICS_FIRST);
    if (get32(ics) != MAGIC) return -EBADMSG;
    if (!(ics[READY] & DSP_BIT)) return 1;
    dsp_log("D1 ics registered=%02x ready=%02x\n", ics[REGISTERED], ics[READY]);
    return 0;
}

void smf_finish(void)
{
    if (!prepared) return;
    volatile uint8_t *ics = dsp_memory(DSP_ICS_FIRST);
#if BSP_BTH
    unsigned flags = dsp_lock();
    ics[READY] &= ~DSP_BIT;
    ics[REGISTERED] &= ~DSP_BIT;
    dsp_barrier();
    dsp_unlock(flags);
#else
    ics[READY] &= ~(AP_BIT | DSP_BIT);
    ics[REGISTERED] &= ~(AP_BIT | DSP_BIT);
    dsp_barrier();
#endif
    prepared = bound = message = false;
    send_media = NULL;
    codec_running = source_requested = removing = codec_failed = false;
    stream.result = param.result = pool.result = 0;
    smf_capture_end();
}

enum { GET_REPLY = 0x00, GET_SIGNAL = 0x40, POOL_REQUEST = 0x80 };

static unsigned elapsed(const struct request *r) { return boot_time_ms() - r->began; }

void smf_capture_begin(void)
{
    memset(shared(), 0, sizeof smf_pool);
    unsigned flags = dsp_lock();
    capture = true;
    dsp_unlock(flags);
}

void smf_capture_end(void)
{
    unsigned flags = dsp_lock();
    capture = false;
    count = head = 0;
    dsp_unlock(flags);
}
#if BSP_DSP_TRIAL
void smf_trial_reset_set_replies(void) { set_replies = 0; }

void smf_trial_capture_end(void)
{
    unsigned flags = dsp_lock();
    codec_running = source_requested = removing = codec_failed = false;
    smf_capture_end();
    dsp_unlock(flags);
}
#endif
#endif

static int transmit(const uint8_t *data, size_t size)
{
    if (!bound || !send_media) return -ENOTCONN;
    int result = send_media(send_arg, data, size);
    return result == (int)size ? 0 : result < 0 ? result : -EIO;
}

static void header(uint8_t *data, unsigned cmd, unsigned size, uint8_t id, uint8_t seq, uint8_t flags)
{
    put16(data, AP << 12 | cmd);
    put16(data + 2, PEER << 12 | size);
    if (!++counter) ++counter;
    data[4] = counter;
    data[5] = id;
    data[6] = seq;
    data[7] = flags;
}

static int request(struct request *r, uint8_t *data, size_t size)
{
    r->began = boot_time_ms();
    r->command = data[0] + 1;
    r->counter = data[4];
    r->id = data[5];
    r->sequence = data[6];
    r->result = PENDING;
    int result = transmit(data, size);
    if (result) r->result = result;
    return result;
}

static bool matches(const struct request *r, const uint8_t *data)
{
    return r->result == PENDING && data[0] == r->command &&
           data[4] == r->counter && data[5] == r->id && data[6] == r->sequence;
}

/* StreamClient::Device in 1.0.4.12 runs the codec callback and has no
 * reply on the wire. The main codec's capture index is zero. */
static int device(const uint8_t *data, size_t size, unsigned body)
{
    unsigned id = data[5], action = data[6];
#if SMF_BTH_INSTANCE
    /* StreamServer::Device at 0x2c01c6a0 sends the codec selector (2 for
     * codec2) and a zero-filled config on Stop. The AP's Device handler
     * reports a failed Start locally. There is no reply packet. */
    if (body != HEAD_BYTES || size - body != 16 || action > 1) return -EBADMSG;
    if (id != CODEC2) return -EINVAL;
    if (!source_requested && (action || !removing)) return -EBADMSG;
    if (!action) {
        for (unsigned i = body; i < size; i++) if (data[i]) return -EINVAL;
        bool ended = codec_running && !removing;
        bth_smf_codec_release();
        return ended ? -EPIPE : 0;
    }
    unsigned rate = get32(data + body), bits = data[body + 4], channels = data[body + 5];
    unsigned map = get32(data + body + 8);
    if (rate != 16000 || bits != 16 || channels != 2 || map != 0x30000) return -EINVAL;
    if (codec_running || codec_error) return -EBADMSG;
    codec_error = audio_codec2_start(rate, bits, channels, map);
    codec_running = !codec_error;
    bth_log("D5 kws codec2 start errno=%d ms=%lu\n", codec_error,
            (unsigned long)(boot_time_ms() - stream.began));
    return codec_error;
#else
    if (size - body != 16 || id != 0 || action > 1 || !source_requested)
        return -ENOTSUP;
    if (!action) {
        if (codec_running) audio_codec_dsp_stop();
        codec_running = false;
        if (!removing) codec_failed = true;
        return 0;
    }
    unsigned rate = get32(data + body), bits = data[body + 4], channels = data[body + 5];
    unsigned map = get32(data + body + 8);
    if (rate != AUDIO_RATE || bits != 16 || channels != 5 || map != 0x3d000 || removing)
        return -ENOTSUP;
    if (codec_running || codec_failed) return 0;
    int result = audio_codec_dsp_start();
    codec_running = !result;
    codec_failed = result != 0;
    dsp_log("D2 codec id=%u rate=%u bits=%u ch=%u map=%05x result=%d\n", id, rate, bits, channels, map, result);
    return 0;
#endif
}

static int notify(const uint8_t *data, size_t size, unsigned body)
{
    if (size - body < 4 || get16(data + body + 2) > size - body - 4) return -EBADMSG;
#if SMF_BTH_INSTANCE
    /* StreamServer::Notify at 0x2c01c3c8 sends a full 0x88-byte record.
     * AP 0x1056e53c copies its subtype and used payload into the callback.
     * Family 0x10 carries a single u32 for stream 0x18. */
    if (size != NOTIFY_BYTES || body != HEAD_BYTES || data[6] != VAD_EVENT ||
        data[5] != SMF_VAD || get16(data + body + 2) != 4)
        return -EBADMSG;
    bth_kws_event(get32(data + body + 4));
    return 0;
#else
    if (events++ < 8)
        dsp_log("D2 event id=%02x subtype=%u size=%u\n", data[5], data[6], get16(data + body + 2));
    return 0;
#endif
}

static int receive_media(uint8_t *data, size_t size)
{
    unsigned command = get16(data) & 0xfff;
#if !SMF_BTH_INSTANCE
    if (data[1] >> 4 != PEER || data[3] >> 4 != AP) return -EBADMSG;
#endif
    unsigned ext = data[7] & 15;
    unsigned body = HEAD_BYTES + (ext == 1 || ext == 2 ? 16 : 0) + (data[7] & 0x10 ? 16 : 0);
    if (body > size) return -EBADMSG;

    switch (command) {
    case ADD + 1:
    case REMOVE + 1:
#if SMF_BTH_INSTANCE
        /* BTH 0x2c01c386 replies in place via 0x2c01511a, keeping the request length. */
        if (size != (command == ADD + 1 ? ADD_BYTES : REMOVE_BYTES)) return -EBADMSG;
#endif
        if (matches(&stream, data)) {
            stream.result = data[7] & SUCCESS ? 0 : -ECANCELED;
#if SMF_BTH_INSTANCE
            if (command == ADD + 1) {
                bth_log("D5 kws add response flags=%02x ms=%lu\n", data[7],
                        (unsigned long)(boot_time_ms() - stream.began));
                return stream.result;
            }
#endif
        }
        return 0;
#if !SMF_BTH_INSTANCE
    case GET + 1:
        if (!matches(&param, data)) return 0;
        /* ProcessAsync 0x1057069c / 0x1049b66c (1.0.4.12 / 1.0.7.22) echoes a refused Get's
         * 60-byte request. The body at +48 is still the path. */
        if (!(data[7] & SUCCESS)) {
            param.result = -ECANCELED;
            return 0;
        }
        if (size < 48 || get32(data + 44) > SMF_GET_BYTES || size != 48 + get32(data + 44) ||
            get32(data + 8) || get32(data + 12) || get32(data + 16) || get32(data + 20) ||
            get32(data + 24) != shared_address(GET_SIGNAL) || get32(data + 28) ||
            get32(data + 32) != shared_address(GET_REPLY) || get32(data + 36) ||
            get32(data + 40) != param.deadline)
            return -EBADMSG;
        memcpy(shared() + GET_REPLY, data + 48, size - 48);
        put32(shared() + GET_SIGNAL, size - 48);
        param.result = 0;
        return 0;
    case ALLOC + 1: {
        if (!matches(&pool, data)) return 0;
        uint8_t *original = shared() + POOL_REQUEST;
        /* The stock copies the answer to the cookie pointer when the markers are there (DefaultProcess
         * 0x10561344 / 0x1048c314) and checks nothing else. The length, the form and our own pointer stay checked:
         * they decide where the copy goes. The echoed name decides nothing, so a different one is logged, not refused. */
        if (size != 48 || ext != 2 || get32(data + 16) != shared_address(POOL_REQUEST) || get32(data + 20))
            return -EBADMSG;
        if (memcmp(data + 24, recorder_name, sizeof recorder_name) && !pool_name_logged) {
            pool_name_logged = true;
            dsp_log("D2 pool reply name differs\n");
        }
        memcpy(original, data, size);
        put32(original + 8, 0x7a7a7a7a);
        put32(original + 12, 0x7a7a7a7a);
        pool.result = data[7] & SUCCESS ? 0 : -ENOMEM;
        return 0;
    }
#endif
    case DEVICE: {
#if SMF_BTH_INSTANCE
        return device(data, size, body);
#else
        int result = device(data, size, body);
        if (!result) return 0;
        break;
#endif
    }
    case NOTIFY:
        return notify(data, size, body);
#if !SMF_BTH_INSTANCE
    case 0x031:
    case 0x033:
        /* StreamClient::Process 0x1056e67c / 0x1049964c (1.0.4.12 / 1.0.7.22) takes hook replies. */
        return 0;
    case SET + 1:
        /* The peer's stream server answers every Set: StreamServer::Process 0x1056d7f4 calls Set and then always
         * MsgClientBase::Response 0x1056163c (1.0.4.12 names; response bit, routing swapped, length kept, flags
         * bit 5 = the Set's result). The stock AP takes the answer and does nothing with it: StreamClient::Process
         * 0x1056e604 / 0x104995d4, jump table entry x5 = return 1. Nothing waits for it; the status GET says what
         * the Set did. Seen on the glasses in image 211: 095, id 1d, selector 01, flags 20, 212 bytes. */
        if (set_replies++ < 4)
            dsp_log("D2 set reply id=%02x selector=%02x flags=%02x len=%u\n", data[5], data[6], data[7], (unsigned)size);
        return 0;
    case FREE + 1:
        /* MsgClientPool::Process 0x10565ede hands both pool answers to MsgClientBase::DefaultProcess 0x10561344,
         * which does nothing for an answer that carries no waiter. Our free carries none. */
        return 0;
    case JOB:
        /* StreamClient::Job 0x1056f894: JobHold or JobRelease on the AP's own SMF background objects, no answer.
         * R8 has no such objects (known deviation). */
        if (jobs++ < 4) dsp_log("D2 job action=%02x\n", data[6]);
        return 0;
    case ADD:
    case REMOVE:
    case GET:
        /* The AP server's response swaps routing and clears the success
         * bit when it cannot provide the requested stream or parameter. */
        put16(data, AP << 12 | (command + 1));
        put16(data + 2, PEER << 12 | size);
        data[7] &= ~SUCCESS;
        return transmit(data, size);
#endif
    }
#if !SMF_BTH_INSTANCE
    /* A message no stock service takes is dropped: MsgService::ProcessAsync 0x1057069c gets -1 from every
     * service, MsgService::Process 0x10570744 queues it, ProcessSync 0x1057064c ends in DefaultProcess. It ends
     * nothing there, so it ends nothing here (image 211 lost its capture to this line). */
    if (unknown++ < 8)
        dsp_log("D2 unsupported smf=%03x id=%02x action=%02x flags=%02x len=%u\n",
                command, data[5], data[6], data[7], (unsigned)size);
    return 0;
#else
    return -ENOTSUP;
#endif
}

int smf_poll(void)
{
#if BSP_DSP_TRIAL
    if (audio_dsp_trial_cancelled()) return -ECANCELED;
#endif
    int fault = dsp_link_error();
    if (fault) return fault;
    for (unsigned i = 0; i < RX_COUNT; i++) {
        struct received item;
        unsigned flags = dsp_lock();
        if (!count) {
            dsp_unlock(flags);
            break;
        }
        item.size = inbox[head].size;
        memcpy(item.data, inbox[head].data, item.size);
        head = (head + 1) % RX_COUNT;
        count--;
        dsp_unlock(flags);
        int result = receive_media(item.data, item.size);
#if !SMF_BTH_INSTANCE
        /* Header fields only: the body of a Get answer is the challenge. */
        if (result && refused++ < 4)
            dsp_log("D2 refused smf=%03x id=%02x action=%02x flags=%02x len=%u errno=%d\n",
                    get16(item.data) & 0xfff, item.data[5], item.data[6], item.data[7], (unsigned)item.size, result);
#endif
#if SMF_BTH_INSTANCE
        if (result && result != -EPIPE) log_bth_message(item.data, item.size, get16(item.data) & 0xfff);
        if (result && removing) {
            bth_kws_late();
            continue;
        }
#endif
        if (result) return result;
    }
    return dsp_link_error();
}

#if SMF_BTH_INSTANCE
int bth_smf_start(void)
{
    uint8_t data[ADD_BYTES] = {0};
    header(data, ADD, sizeof data, SMF_VAD, ++vad_sequence, 0);
    memcpy(data + 24, vad_name, sizeof vad_name);
    int result = request(&stream, data, sizeof data);
    source_requested = !result;
    return result;
}

int bth_smf_stop(void)
{
    uint8_t data[REMOVE_BYTES];
    header(data, REMOVE, sizeof data, SMF_VAD, vad_sequence, 0);
    memcpy(data + 8, vad_name, sizeof vad_name);
    unsigned flags = dsp_lock();
    removing = true;
    count = head = 0;
    dsp_unlock(flags);
    return request(&stream, data, sizeof data);
}

int bth_smf_result(void) { return stream.result; }
int bth_smf_codec_error(void) { return codec_error; }
bool bth_smf_codec_running(void) { return codec_running; }

void bth_smf_codec_release(void)
{
    if (!codec_running) return;
    audio_codec2_stop();
    codec_running = false;
}

void bth_smf_finish(void) { source_requested = false; }
#else
bool smf_codec_failed(void) { return codec_failed; }

static int wait_reply(struct request *r, unsigned interval)
{
    while (r->result == PENDING && elapsed(r) < TIMEOUT_MS) {
        int result = smf_poll();
        if (result) return result;
        if (r->result == PENDING) io_sleep_ms(interval);
    }
    return r->result == PENDING ? -ETIMEDOUT : r->result;
}

static uint8_t *sequence_for(uint8_t id)
{
    return id == SMF_RECORDER ? &recorder_sequence : &source_sequence;
}

static const char *stream_name(uint8_t id)
{
    return id == SMF_RECORDER ? recorder_name : id == SMF_STEREO ? stereo_name : mono_name;
}

int smf_stream_start(uint8_t id, const char *options)
{
    uint8_t data[RPMSG_PAYLOAD] = {0};
    unsigned size = 32 + strlen(options) + 1;
    if (size > sizeof data) return -EMSGSIZE;
    header(data, ADD, size, id, ++*sequence_for(id), OPTIONS);
    memcpy(data + 24, stream_name(id), 8);
    memcpy(data + 32, options, size - 32);
    if (id != SMF_RECORDER) {
        source_requested = true;
        removing = codec_failed = false;
    }
    return request(&stream, data, size);
}

int smf_stream_stop(uint8_t id)
{
    uint8_t data[16];
    header(data, REMOVE, sizeof data, id, *sequence_for(id), 0);
    memcpy(data + 8, stream_name(id), 8);
    if (id != SMF_RECORDER) removing = true;
    return request(&stream, data, sizeof data);
}

int smf_stream_wait(void) { return wait_reply(&stream, 5); }

int smf_codec_wait(bool running)
{
    uint32_t start = boot_time_ms();
    do {
        int result = smf_poll();
        if (result) return result;
        if (running && codec_failed) return -EIO;
        if (codec_running == running) return 0;
        io_sleep_ms(5);
    } while (boot_time_ms() - start < TIMEOUT_MS);
    return -ETIMEDOUT;
}

int smf_get(uint8_t id, uint8_t selector, uint8_t out[SMF_GET_BYTES], unsigned minimum, unsigned *length)
{
    uint8_t data[48 + sizeof param_path] = {0};
    header(data, GET, sizeof data, id, selector, 0);
    memset(shared() + GET_REPLY, 0, SMF_GET_BYTES);
    put32(shared() + GET_SIGNAL, 0);
    put32(data + 24, shared_address(GET_SIGNAL));
    put32(data + 32, shared_address(GET_REPLY));
    /* smf::get_timestamp uses hal_sys_timer_get (the slow AON counter)
     * shifted by four. The AP wait has its own monotonic deadline. */
    param.deadline = (dsp_read(0x40080050) >> 4) + TIMEOUT_MS;
    put32(data + 40, param.deadline);
    put32(data + 44, SMF_GET_BYTES);
    memcpy(data + 48, param_path, sizeof param_path);
    int result = request(&param, data, sizeof data);
    if (!result) result = wait_reply(&param, 5);
    *length = get32(shared() + GET_SIGNAL);
    if (*length) memcpy(out, shared() + GET_REPLY, SMF_GET_BYTES);
    if (result) return result;
    if (*length < minimum) return -EBADMSG;
    return 0;
}

int smf_set(uint8_t id, uint8_t selector, const uint8_t *value, size_t size)
{
    uint8_t data[RPMSG_PAYLOAD] = {0};
    if (size > sizeof data - 24 - sizeof param_path) return -EMSGSIZE;
    unsigned length = 24 + size + sizeof param_path;
    header(data, SET, length, id, selector, 0);
    put16(data + 16, size);
    put32(data + 20, size);
    memcpy(data + 24, value, size);
    memcpy(data + 24 + size, param_path, sizeof param_path);
    return transmit(data, length);
}

int smf_fifo_alloc(uint32_t *address, uint32_t *allocated)
{
    uint8_t *data = shared() + POOL_REQUEST;
    memset(data, 0, 48);
    header(data, ALLOC, 48, 0, 0, 2);
    put32(data + 8, 0x5a5a5a5a);
    put32(data + 12, 0x5a5a5a5a);
    put32(data + 16, shared_address(POOL_REQUEST));
    memcpy(data + 24, recorder_name, 8);
    put32(data + 32, SMF_FIFO_BYTES);
    put32(data + 36, SMF_FIFO_ALIGNMENT);
    dsp_barrier();
    /* RPMsg copies this buffer before returning. The reply is picked up
     * by smf_poll; the request pointer is an opaque echo on the wire. */
    int result = request(&pool, data, 48);
    if (!result) result = wait_reply(&pool, 2);
    if (result) return result;
    /* Checked before a byte is written there (finding 8): our size at least, our alignment, the whole of it in the FIFO
     * window and on none of the link's memory. */
    uint32_t at = get32(data + 40), size = get32(data + 32);
    if (get32(data + 44) != (at & 0x80000000u ? UINT32_MAX : 0) ||
        size < SMF_FIFO_BYTES || at % SMF_FIFO_ALIGNMENT || !dsp_fifo_ram(at, SMF_FIFO_BYTES)) {
        dsp_log("D3 fifo refused at=%08lx size=%lu\n", (unsigned long)at, (unsigned long)size);
        return -EBADMSG;
    }
    *address = at;
    *allocated = size;
    return 0;
}

int smf_fifo_free(uint32_t address)
{
    /* In 1.0.4.12 / 1.0.7.22 ShmFifo::Close (0x10562dfc / 0x1048ddcc) passes a null name
     * to the pool Free (0x1056608c / 0x1049105c). */
    uint8_t data[24] = {0};
    header(data, FREE, sizeof data, 0, 0, 0);
    put32(data + 16, address);
    put32(data + 20, address & 0x80000000u ? UINT32_MAX : 0);
    return transmit(data, sizeof data);
}

#ifndef DSP_HOST
static struct rpmsg_endpoint endpoint;
static bool listening;

static int receive(struct rpmsg_endpoint *ept, void *data, size_t size, uint32_t src, void *priv)
{
    (void)ept;
    (void)src;
    (void)priv;
    if (!dsp_link_live()) return 0;     /* rptun work that outlived the start of stop */
    int result = smf_receive(data, size);
    if (result) dsp_peer_error(result);
    return 0;
}

static void unbind(struct rpmsg_endpoint *ept)
{
    (void)ept;
    dsp_peer_error(-ECONNRESET);
}

static int bind_endpoint(void *arg, const char *name, uint32_t dest)
{
    return rpmsg_create_ept(&endpoint, arg, name, RPMSG_ADDR_ANY, dest, receive, unbind);
}

static int send_offer(void *arg, const uint8_t *data, size_t size)
{
    (void)arg;
    return rpmsg_trysend(&endpoint, data, size);
}

static bool match(struct rpmsg_device *dev, void *priv, const char *name, uint32_t dest)
{
    (void)priv;
    (void)dest;
    return !strcmp(rpmsg_get_cpuname(dev), "audio") && !strcmp(name, SMF_ENDPOINT);
}

static void announced(struct rpmsg_device *dev, void *priv, const char *name, uint32_t dest)
{
    (void)priv;
    if (!dsp_link_live()) return;
    int result = smf_announce(name, dest, bind_endpoint, send_offer, dev);
    if (result && result != -EALREADY) dsp_peer_error(result);
}

int smf_listen(void)
{
    int result = rpmsg_register_callback(NULL, NULL, NULL, match, announced);
    listening = !result;
    return result;
}

void smf_unlisten(void)
{
    if (listening) rpmsg_unregister_callback(NULL, NULL, NULL, match, announced);
    listening = false;
    if (endpoint.rdev) rpmsg_destroy_ept(&endpoint);
}
#endif
#endif /* !SMF_BTH_INSTANCE */
