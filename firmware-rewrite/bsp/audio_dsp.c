/* rayneo_audio_main staging, Elevoc authorization and on-demand Capture graphs. */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#if BSP_DSP_TRIAL
#include <pthread.h>
#endif

#ifndef DSP_HOST
#include <nuttx/crc32.h>
#include <nuttx/mutex.h>
#include "rayneo_release.h"
#else
uint32_t crc32part(const uint8_t *src, size_t len, uint32_t crc);
#endif

#include "audio.h"
#include "audio_dsp.h"
#include "boot.h"
#include "bt.h"
#include "dsp.h"
#include "dsp_identity.h"
#include "dsp_link.h"
#include "dsp_port.h"
#include "dsp_windows.h"
#include "input.h"
#include "smf.h"
#include "sysfreq.h"

extern const uint8_t dsp_wakeup_library[DSP_WAKEUP_SIZE], dsp_up_library[DSP_UP_SIZE];
_Static_assert(DSP_WAKEUP_SIZE <= DSP_LIB_UP_OFFSET &&
               DSP_UP_SIZE <= DSP_LIB_END - DSP_LIB_FIRST - DSP_LIB_UP_OFFSET, "DSP DLL staging");

#ifndef DSP_HOST
static uint8_t dsp_up_mode DSP_PSRAM_DATA;
#endif
enum { FACTORY_LICENCE = 0x30ff2145, FIFO_MAGIC = 0x55aa5a5a, FIFO_SLOTS = 16, FIFO_CAPACITY = 8192,
       FIFO_DESCRIPTORS = 0x180, FIFO_DATA = 0x400, FIFO_DESCRIPTOR = 0x28,
       EMPTY = 1, FRAME_TIMEOUT = 500, FIRST_FRAME_TIMEOUT = 3000, OPUS_HEAD = 8, MAX_PCM = FIFO_CAPACITY };

static struct {
    uint8_t id, mode, channels;
    bool source, recorder, pcm, direct_logged, refusal_logged, sysfreq_held;
#if BSP_DSP_TRIAL
    bool seen_descriptor, head_due;
    unsigned rate;
#endif
    uint32_t bus_address, address;
    unsigned frames, bytes, high, gaps, late;
    uint32_t last_id, last_time, last_ms, licence;
    uint64_t sum[2];
    unsigned samples, seconds;
    uint32_t square[2];
    uint8_t packet[DSP_OPUS_BYTES + OPUS_HEAD];
    uint8_t pcm_bytes[MAX_PCM];
    unsigned pcm_at, pcm_size;
} rec;
static uint8_t tcm_pcm[MAX_PCM] DSP_PSRAM_DATA;
static unsigned logged_levels;
#if BSP_DSP_TRIAL
enum { ODD = 2 };                       /* Consumed a descriptor without a usable packet. */
static bool cancellable;
static bool capture_needs_stop;          /* dsp_lock covers every access, including the verified stop. */
#endif

static void log_sysfreq(const char *text)
{
    dsp_log("D2 sysfreq %s\n", text + sizeof("sysfreq ") - 1);
}

void audio_dsp_init(void)
{
    sysfreq_set_log(log_sysfreq);
}

int audio_dsp_stage(void)
{
    const unsigned size = DSP_LIB_END - DSP_LIB_FIRST;
    uint8_t *window = dsp_memory(DSP_LIB_UNCACHED);
    static const struct { size_t offset, size; const uint8_t *data; } regions[] = {
        {0, DSP_WAKEUP_SIZE, dsp_wakeup_library},
        {DSP_WAKEUP_SIZE, DSP_LIB_UP_OFFSET - DSP_WAKEUP_SIZE, NULL},
        {DSP_LIB_UP_OFFSET, DSP_UP_SIZE, dsp_up_library},
        {DSP_LIB_UP_OFFSET + DSP_UP_SIZE, DSP_LIB_END - DSP_LIB_FIRST - DSP_LIB_UP_OFFSET - DSP_UP_SIZE, NULL},
    };
    for (unsigned i = 0; i < sizeof regions / sizeof *regions; i++) {
        for (size_t at = 0, bytes; at < regions[i].size; at += bytes) {
            uint32_t began = dsp_slice_begin();
            bytes = dsp_slice_size(regions[i].size - at);
            uint8_t *p = window + regions[i].offset + at;
            if (regions[i].data) memcpy(p, regions[i].data + at, bytes);
            else memset(p, 0, bytes);
            dsp_slice_pause(began);
        }
    }
    dsp_barrier();
    const volatile uint8_t *readback = window;
    for (unsigned i = 0; i < sizeof regions / sizeof *regions; i++) {
        for (size_t at = 0, bytes; at < regions[i].size; at += bytes) {
            uint32_t began = dsp_slice_begin();
            bytes = dsp_slice_size(regions[i].size - at);
            for (size_t j = 0; j < bytes; j++) {
                uint8_t expected = regions[i].data ? regions[i].data[at + j] : 0;
                unsigned offset = regions[i].offset + at + j;
                if (readback[offset] != expected) {
                    dsp_log("D2 library readback offset=%x\n", offset);
                    return -EIO;
                }
            }
            dsp_slice_pause(began);
        }
    }
    dsp_log("D2 staged wakeup=%u up=%u cleared=%u\n", DSP_WAKEUP_SIZE, DSP_UP_SIZE,
            size - DSP_WAKEUP_SIZE - DSP_UP_SIZE);
    return 0;
}

/* The DSP sink-shm uses only the fmt/enc text. The callback fields
 * describe the local sink, which our FIFO reader implements directly. */
struct payload {
    const uint8_t *data;
    uint32_t capacity, reserved, size;
};

static void sink_callback(void *priv, struct payload *frame)
{
    (void)priv;
    (void)frame;
}

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int authorise(void)
{
    uint8_t get[SMF_GET_BYTES];
    unsigned challenge = 0, set_size = 0, status_size = 0;
    uint32_t crc = 0;
    int auth = smf_get(rec.id, 1, get, 4, &challenge);
    if (challenge >= 4) {
        int sent = -ENODATA;
#if defined(DSP_HOST) || defined(BSP_BT)
        uint8_t address[6];
        if (bt_factory_classic(address)) {
            uint8_t answer[DSP_ANSWER_BYTES];
            dsp_licence_answer(answer, word(get), address, dsp_memory(FACTORY_LICENCE));
            set_size = sizeof answer;
            crc = ~crc32part(answer, sizeof answer, UINT32_MAX);
            sent = smf_set(rec.id, 1, answer, set_size);
        }
#endif
        if (!auth) auth = sent;
    }
    /* 1.0.4.12 / 1.0.7.22: smf_elevoc_hs_auth2hifi (0x10550ac8 / 0x1047ba94) and
     * smf_elevoc_get_auth_state (0x10550b9c / 0x1047bb68) are independent. The recorder always calls
     * both and discards their results (0x108ac1d8–e2 / 0x1095bc68, 0x1095db1a–2a, 0x1095d972–a2). */
    int state = smf_get(rec.id, 1, get, 8, &status_size);
    uint32_t status = status_size >= 8 ? word(get + 4) : UINT32_MAX;
    rec.licence = status;
    dsp_log("D2 licence get=%u set=%u crc=%08lx status_bytes=%u status=%08lx\n",
            challenge, set_size, (unsigned long)crc, status_size, (unsigned long)status);
    if (auth || state || status)
        dsp_log("D2 licence went on auth=%d state=%d status=%08lx\n", auth, state, (unsigned long)status);
#if BSP_DSP_TRIAL
    if (audio_dsp_trial_cancelled()) return -ECANCELED;
#endif
    return dsp_link_error();
}

static uint32_t mode_address(void)
{
#ifdef DSP_HOST
    return 0x3a105000;
#else
    return (uintptr_t)&dsp_up_mode + DSP_PSRAM_ALIAS;
#endif
}

static int set_mode(uint8_t mode, bool live)
{
    if (rec.mode == mode) return 0;
    rec.mode = mode;
    *(volatile uint8_t *)dsp_memory(mode_address()) = mode;
    dsp_barrier();
    if (mode == 4 || !live) return 0;
    /* rayneo_algo_set_up_mode stores the shared byte and sends MODE
     * through selector 1 of algo/params on the stereo source. */
    const uint8_t data[8] = {'E', 'D', 'O', 'M', mode};
    return smf_set(SMF_STEREO, 1, data, sizeof data);
}

static int request_recorder_clock(void)
{
    bool skip = false;
#if BSP_DSP_TRIAL
    skip = dsp_trial_skip_sysfreq();
#endif
    if (skip || !dsp_clock_held()) {
        dsp_log("D2 sysfreq request skipped\n");
        return 0;
    }
    /* Stock 1.0.4.12 / 1.0.7.22: 0x108ab59a / 0x1095b3f4 before the source Add. */
    int result = sysfreq_request(SYSFREQ_USER_RECORDER, SYSFREQ_LEVEL_RECORDER);
    rec.sysfreq_held = !result;
    dsp_log("D2 sysfreq request result=%d level=%u cmu60=%08lx\n",
            result, sysfreq_level(), (unsigned long)sysfreq_cmu60());
    return result;
}

static void release_recorder_clock(void)
{
    if (!rec.sysfreq_held) return;
    /* Stock stop: 0x108ab9e6 / 0x1095b866, start rollback: 0x108ab5ea / 0x1095b45a. */
    sysfreq_release(SYSFREQ_USER_RECORDER);
    rec.sysfreq_held = false;
    dsp_log("D2 sysfreq release level=%u cmu60=%08lx\n", sysfreq_level(), (unsigned long)sysfreq_cmu60());
}

static int source_start(enum audio_source source, enum audio_pickup pickup, bool pcm)
{
#if BSP_DSP_TRIAL
    smf_trial_reset_set_replies();
#endif
    rec.id = source == AUDIO_BOTH ? SMF_STEREO : SMF_SOURCE;
    rec.channels = source == AUDIO_BOTH ? 2 : 1;
    rec.mode = 0;
    rec.pcm = pcm;
    rec.frames = rec.bytes = rec.gaps = rec.late = rec.high = 0;
#if BSP_DSP_TRIAL
    rec.seen_descriptor = rec.head_due = false;
#endif
    rec.refusal_logged = false;
    rec.samples = rec.seconds = rec.pcm_at = rec.pcm_size = 0;
    memset(rec.sum, 0, sizeof rec.sum);
    memset(rec.square, 0, sizeof rec.square);
    rec.licence = UINT32_MAX;
    int result = request_recorder_clock();
    if (result) return result;
    result = set_mode(rec.channels == 1 ? 4 : pickup == AUDIO_AHEAD ? 2 : 3, rec.channels == 2);
    if (result) return result;
    char options[32];
    snprintf(options, sizeof options, "upalgop=[opOther0=#0x%08lx]", (unsigned long)mode_address());
    result = smf_stream_start(rec.id, options);
    rec.source = !result;
    return result ? result : smf_stream_wait();
}

/* ShmFifo::Open and smf_shm_fifo_init_read. Access through the uncached
 * view in place of the stock's cache maintenance. */
static bool capture_begin(uint32_t address, uint32_t bytes, bool *tcm, unsigned *flags)
{
    *tcm = dsp_is_tcm(address, bytes);
    if (!*tcm || dsp_tcm_begin(flags)) return true;
    dsp_tcm_denied(DSP_TCM_FIFO);
    return false;
}

static int init_fifo(void)
{
    unsigned flags;
    bool tcm;
    if (!capture_begin(rec.address, SMF_FIFO_BYTES, &tcm, &flags)) return EMPTY;
    volatile uint32_t *f = dsp_memory(rec.address);
    /* The stock initializer takes any block without FIFO_MAGIC as fresh
     * (0x10561fac / 0x1048cf7c in 1.0.4.12 / 1.0.7.22). */
    if (f[0] != FIFO_MAGIC) {
        f[1] = SMF_FIFO_BYTES;
        f[2] = FIFO_SLOTS;
        f[3] = SMF_FIFO_BYTES - 0x80;
        f[4] = FIFO_CAPACITY;
        f[5] = FIFO_SLOTS * FIFO_DESCRIPTOR;
        f[6] = FIFO_DATA;
        f[7] = FIFO_DESCRIPTORS;
        f[8] = 0x7c;
        f[9] = 0x100;
        f[10] = 0x4084;
        f[0x94 / 4] = rec.address + 0x100;
        dsp_barrier();
        f[0] = FIFO_MAGIC;
    }
    uint32_t magic = f[0], total = f[1], slots = f[2], capacity = f[4], data = f[6], descriptors = f[7];
    bool valid = magic == FIFO_MAGIC && slots == FIFO_SLOTS && capacity == FIFO_CAPACITY &&
                 data == FIFO_DATA && descriptors == FIFO_DESCRIPTORS;
    if (valid) {
        for (unsigned i = 0x44 / 4; i < 0x80 / 4; i++) f[i] = 0;
        ((volatile uint8_t *)f)[0x52] = 2;   /* cacheable for the stock peer */
        f[0x58 / 4] = rec.address;
        dsp_barrier();
        f[0x40 / 4] = FIFO_MAGIC;
        dsp_barrier();
    }
    if (tcm) dsp_tcm_end(flags);
    if (!valid)
        dsp_log("D2 fifo header magic=%08lx total=%lu slots=%lu capacity=%lu data=%lx descriptors=%lx\n",
                (unsigned long)magic, (unsigned long)total, (unsigned long)slots, (unsigned long)capacity,
                (unsigned long)data, (unsigned long)descriptors);
    return valid ? 0 : -EBADMSG;
}

static int open_fifo(void)
{
    uint32_t allocated;
    int result = smf_fifo_alloc(&rec.bus_address, &allocated);
    if (result) return result;
    dsp_log("D3 fifo addr=%08lx size=%lu kind=%s\n", (unsigned long)rec.bus_address,
            (unsigned long)allocated, dsp_buffer_kind(rec.bus_address, allocated));
    rec.address = dsp_fifo_ram(rec.bus_address, SMF_FIFO_BYTES);
    if (!rec.address) return -EBADMSG;
    uint32_t started = boot_time_ms();
    while ((result = init_fifo()) == EMPTY) {
        if (boot_time_ms() - started >= FRAME_TIMEOUT) return -ETIMEDOUT;
        io_sleep_ms(5);
    }
    if (result) return result;
    dsp_log("D2 fifo bus=%08lx ap=%08lx slots=%u bytes=%u\n",
            (unsigned long)rec.bus_address, (unsigned long)rec.address, FIFO_SLOTS, FIFO_CAPACITY);
    return 0;
}

#if BSP_DSP_TRIAL
static unsigned opus_frame_ms(void)
{
    return rec.channels == 2 ? 20 * (rec.rate + 1) : 60;
}
#endif

static int recorder_start(void)
{
    /* The DSP graph consumes fmt and enc. Its sink-shm does not call the
     * AP's sink callback. The local sink uses the same options' context. */
    static const char mono[] =
        "fmt=[rate=#16000,ch=#1,bits=#16,width=#2],enc=[keys=opus,br=#32000,dms=#600,haveHead=#0]";
    static const char stereo[] =
        "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=opus,br=#96000,dms=#200,ch=#2,haveHead=#1,application=#2048]";
#if BSP_DSP_TRIAL
    static const char stereo_40[] =
        "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=opus,br=#48000,dms=#400,ch=#2,haveHead=#1,application=#2048]";
    static const char stereo_60[] =
        "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=opus,br=#32000,dms=#600,ch=#2,haveHead=#1,application=#2048]";
    static const char *const stereo_options[] = {stereo, stereo_40, stereo_60};
#endif
    static const char pcm[] = "fmt=[rate=#16000,ch=#%u,bits=#16,width=#2],enc=[keys=pcm,imin=#2400]";
    char pcm_options[sizeof pcm + 2], options[sizeof stereo + 64];
    snprintf(pcm_options, sizeof pcm_options, pcm, rec.channels);
    snprintf(options, sizeof options, "sink=[cboutput=#0x%08lx,priv=#0x%08lx],%s",
             (unsigned long)(uintptr_t)sink_callback, (unsigned long)(uintptr_t)&rec,
#if BSP_DSP_TRIAL
             rec.pcm ? pcm_options : rec.channels == 2 ? stereo_options[rec.rate] : mono);
#else
             rec.pcm ? pcm_options : rec.channels == 2 ? stereo : mono);
#endif
    int result = smf_stream_start(SMF_RECORDER, options);
    if (result) return result;
    rec.recorder = true;
    result = open_fifo();                /* local Add while the remote Add is in flight */
    return result ? result : smf_stream_wait();
}

static unsigned opus_size(const uint8_t *p, unsigned *at, unsigned end)
{
    if (*at >= end) return end + 1;
    unsigned length = p[(*at)++];
    if (length >= 252) {
        if (*at >= end) return end + 1;
        length += 4 * p[(*at)++];
    }
    return length;
}

/* Check the bare Opus TOC (RFC 6716,
 * §3), including code 3's frame count, padding and VBR lengths. */
static bool valid_opus(const uint8_t p[DSP_OPUS_BYTES])
{
    static const unsigned silk[] = {4, 8, 16, 24};   /* units of 2.5 ms */
    unsigned config = p[0] >> 3, code = p[0] & 3;
    unsigned duration = config < 12 ? silk[config & 3] : config < 16 ? 4u << (config & 1) : 1u << (config & 3);
    bool stereo = rec.channels == 2;
#if BSP_DSP_TRIAL
    unsigned want = opus_frame_ms() * 2 / 5;
#else
    unsigned want = stereo ? 8 : 24;
#endif
    if (!!(p[0] & 4) != stereo) return false;
    if (!code) return duration == want;
    if (code < 3) {
        if (2 * duration != want) return false;
        unsigned at = 1;
        if (code == 1) return (DSP_OPUS_BYTES - 1) % 2 == 0;
        unsigned size = opus_size(p, &at, DSP_OPUS_BYTES);
        return size <= DSP_OPUS_BYTES - at;
    }
    unsigned count = p[1] & 63, at = 2, end = DSP_OPUS_BYTES;
    if (count * duration != want) return false;
    if (p[1] & 64) {
        unsigned more;
        do {
            if (at == end) return false;
            more = p[at++];
            unsigned pad = more == 255 ? 254 : more;
            if (pad > end - at) return false;
            end -= pad;
        } while (more == 255);
    }
    if (!(p[1] & 128)) return (end - at) % count == 0;
    unsigned used = 0;
    for (unsigned i = 1; i < count; i++) used += opus_size(p, &at, end);
    return used <= end - at;
}

#if BSP_DSP_TRIAL
static bool serve_tolerant(void);
#endif

static void first_head(const uint8_t *data, unsigned bytes)
{
    char hex[65];
    static const char digits[] = "0123456789abcdef";
    unsigned shown = bytes < 32 ? bytes : 32;
    /* RFC 6716 §3.2.5: code 3 adds the frame count and flags, then any padding length bytes.
     * Keep the stock stereo prefix and the Opus format bytes. Zero the coded sound. */
    unsigned format = (rec.channels == 2 ? OPUS_HEAD : 0) + 1;
    if (format < shown && (data[format - 1] & 3) == 3) {
        uint8_t count = data[format++];
#if BSP_DSP_TRIAL
        /* Log only the TOC and count after the stereo prefix, even for an odd header. */
        if (!serve_tolerant() && (count & 64)) {
#else
        if (count & 64) {
#endif
            for (unsigned i = 0; i < 4 && format < shown; i++)
                if (data[format++] != 0xff) break;
        }
    }
    for (unsigned i = 0; i < shown; i++) {
        uint8_t byte = i < format ? data[i] : 0;
        hex[2 * i] = digits[byte >> 4];
        hex[2 * i + 1] = digits[byte & 15];
    }
    hex[2 * shown] = 0;
    dsp_log(rec.channels == 1 && !rec.pcm ? "D2 first frame len=%u hex=%s\n" : "D3 first frame len=%u hex=%s\n",
            bytes, hex);
}

static uint64_t position(const volatile uint32_t *p)
{
    return (uint64_t)p[1] << 32 | p[0];
}

static void fifo_media_update(volatile uint32_t *fifo)
{
    /* media_wait and media_update. The stock reader also installs an AP
     * media-format vtable. Our fixed graph checks format at the packet. */
    volatile uint16_t *read = (volatile uint16_t *)fifo + 0x50 / 2;
    const volatile uint16_t *written = (volatile uint16_t *)fifo + 0x150 / 2;
    if (fifo[0x170 / 4] == FIFO_MAGIC && fifo[0x20 / 4] && *read != *written) {
        ++*read;
        dsp_barrier();
    }
}

static int16_t pcm_sample(const uint8_t *p)
{
    return (int16_t)(p[0] | (unsigned)p[1] << 8);
}

static void levels(const uint8_t *data, unsigned size)
{
    for (unsigned i = 0; i < size;) {
        for (unsigned c = 0; c < rec.channels; c++, i += 2) {
            int32_t sample = pcm_sample(data + i);
            rec.sum[c] += (uint32_t)(sample * sample);
        }
        if (++rec.samples == AUDIO_RATE) {
            rec.samples = 0;
            for (unsigned c = 0; c < rec.channels; c++) {
                rec.square[c] = rec.sum[c] / AUDIO_RATE;
                rec.sum[c] = 0;
            }
            rec.seconds++;
            if (rec.channels == 2 && logged_levels++ < 30)
                dsp_log("D3 levels second=%u mode=%u 0=%lu 1=%lu\n", rec.seconds, rec.mode,
                        (unsigned long)rec.square[0], (unsigned long)rec.square[1]);
        }
    }
}

/* smf_shm_fifo_read uses descriptor order and advances bytes before the
 * frame index. The writer pads the tail before wrapping a copied frame. */
struct fifo_frame {
    uint32_t read, bytes, direct, start, id, timestamp;
    uint64_t offset, previous;
};

static int fifo_frame(struct fifo_frame *frame)
{
    unsigned flags;
    bool tcm;
    if (!capture_begin(rec.address, SMF_FIFO_BYTES, &tcm, &flags)) return EMPTY;
    volatile uint32_t *f = dsp_memory(rec.address);
    fifo_media_update(f);
    uint32_t read = f[0x44 / 4], write = f[0x144 / 4];
    unsigned used = write - read;
    if (used > rec.high) rec.high = used;
    if (used && used <= FIFO_SLOTS) {
        dsp_barrier();
        const volatile uint32_t *desc = f + (FIFO_DESCRIPTORS + FIFO_DESCRIPTOR * (read % FIFO_SLOTS)) / 4;
        *frame = (struct fifo_frame){
            .read = read, .bytes = desc[0], .id = desc[2], .timestamp = desc[3],
            .direct = desc[4], .start = desc[5], .offset = position(desc + 6), .previous = position(f + 0x48 / 4)
        };
    }
    if (tcm) dsp_tcm_end(flags);
    if (used > FIFO_SLOTS && !rec.refusal_logged) {
        rec.refusal_logged = true;
        dsp_log("D2 fifo overrun read=%lu write=%lu\n", (unsigned long)read, (unsigned long)write);
    }
    return !used ? EMPTY : used > FIFO_SLOTS ? -EOVERFLOW : 0;
}

static int frame_refused(const struct fifo_frame *frame, const char *why, int error)
{
    if (!rec.refusal_logged) {
        rec.refusal_logged = true;
        dsp_log("D2 frame refused why=%s bytes=%lu id=%lu direct=%08lx start=%lx offset=%llx previous=%llx\n",
                why, (unsigned long)frame->bytes, (unsigned long)frame->id, (unsigned long)frame->direct,
                (unsigned long)frame->start, (unsigned long long)frame->offset, (unsigned long long)frame->previous);
    }
    return error;
}

static bool fifo_consume(uint32_t read, uint64_t end)
{
    unsigned flags;
    bool tcm;
    if (!capture_begin(rec.address, SMF_FIFO_BYTES, &tcm, &flags)) return false;
    volatile uint32_t *f = dsp_memory(rec.address);
    f[0x48 / 4] = (uint32_t)end;
    f[0x4c / 4] = (uint32_t)(end >> 32);
    dsp_barrier();
    f[0x44 / 4] = read + 1;
    fifo_media_update(f);
    dsp_barrier();
    if (tcm) dsp_tcm_end(flags);
    return true;
}

static bool read_payload(uint32_t address, unsigned bytes, uint8_t *packet)
{
    bool tcm = dsp_is_tcm(address, bytes);
    for (unsigned offset = 0; offset < bytes;) {
        unsigned length = tcm && bytes - offset > 512 ? 512 : bytes - offset;
        unsigned flags;
        if (tcm && !capture_begin(address + offset, length, &tcm, &flags)) return false;
        const volatile uint8_t *payload = dsp_memory(address + offset);
        for (unsigned i = 0; i < length; i++) packet[offset + i] = payload[i];
        if (tcm) dsp_tcm_end(flags);
        offset += length;
    }
    return true;
}

static uint8_t *append_pcm(unsigned bytes)
{
    unsigned left = rec.pcm_size - rec.pcm_at;
    /* Keep complete sample frames when the reader is behind. */
    if (left + bytes > MAX_PCM) {
        unsigned overflow = left + bytes - MAX_PCM;
        rec.pcm_at += overflow;
        left -= overflow;
    }
    memmove(rec.pcm_bytes, rec.pcm_bytes + rec.pcm_at, left);
    rec.pcm_at = 0;
    rec.pcm_size = left + bytes;
    return rec.pcm_bytes + left;
}

#if BSP_DSP_TRIAL
static void serve_odd(const struct fifo_frame *frame, bool size, unsigned prefix);
#endif

static int fifo_read(bool log_head)
{
    struct fifo_frame frame = {0};
    int result = fifo_frame(&frame);
    if (result) return result;
    unsigned bytes = frame.bytes, stride = 2 * rec.channels, prefix = rec.channels == 2 ? OPUS_HEAD : 0;
#if BSP_DSP_TRIAL
    /* Only a frame inside the FIFO, whose offset the order check below covers, may be dropped and passed over:
     * a direct descriptor's offset is not checked, and its end becomes the shared read position. */
    bool tolerant = !rec.pcm && !frame.direct && serve_tolerant();
    bool odd_size = !rec.pcm && bytes != DSP_OPUS_BYTES + prefix;
    if (log_head) rec.head_due = true;
    if (rec.pcm ? !bytes || bytes > MAX_PCM || bytes % stride : odd_size && !tolerant)
#else
    if (rec.pcm ? !bytes || bytes > MAX_PCM || bytes % stride : bytes != DSP_OPUS_BYTES + prefix)
#endif
        return frame_refused(&frame, "size", -EBADMSG);
    uint64_t offset = frame.offset, end = offset + bytes;
    uint32_t address;
    if (frame.direct) {
        if (!rec.direct_logged) {
            dsp_log("D3 direct addr=%08lx size=%lu kind=%s\n",
                    (unsigned long)frame.direct, (unsigned long)bytes, dsp_buffer_kind(frame.direct, bytes));
            rec.direct_logged = true;
        }
        address = dsp_peer_ram(frame.direct, bytes);
    } else {
        if (offset < frame.previous || end < offset || end - frame.previous > FIFO_CAPACITY)
            return frame_refused(&frame, "order", -EOVERFLOW);
        if (frame.start != FIFO_DATA + offset % FIFO_CAPACITY || frame.start > SMF_FIFO_BYTES - bytes)
            return frame_refused(&frame, "place", -EBADMSG);
        address = rec.address + frame.start;
    }
    if (!address) return frame_refused(&frame, "map", -EBADMSG);
    bool staged = rec.pcm && (dsp_is_tcm(address, bytes) || dsp_is_tcm(rec.address, SMF_FIFO_BYTES));
    uint8_t *packet = rec.pcm ? (staged ? tcm_pcm : append_pcm(bytes)) : rec.packet;
#if BSP_DSP_TRIAL
    /* Validate the address even for a size mismatch, but never read its payload. */
    if (!odd_size && !read_payload(address, bytes, packet)) return EMPTY;
    bool odd_opus = !rec.pcm && !odd_size && !valid_opus(packet + prefix);
    if (odd_opus && !tolerant) return frame_refused(&frame, "opus", -EBADMSG);
#else
    if (!read_payload(address, bytes, packet)) return EMPTY;
    if (!rec.pcm && !valid_opus(packet + prefix)) return frame_refused(&frame, "opus", -EBADMSG);
#endif
    if (!fifo_consume(frame.read, end)) return EMPTY;
    uint32_t now = boot_time_ms();
#if BSP_DSP_TRIAL
    if (!rec.seen_descriptor)
#else
    if (!rec.frames)
#endif
        dsp_log(rec.channels == 1 && !rec.pcm ?
                "D2 first descriptor bytes=%lu id=%lu stamp=%lu direct=%08lx start=%lx offset=%llx previous=%llx\n" :
                "D3 first descriptor bytes=%lu id=%lu stamp=%lu direct=%08lx start=%lx offset=%llx previous=%llx\n",
                (unsigned long)frame.bytes, (unsigned long)frame.id, (unsigned long)frame.timestamp,
                (unsigned long)frame.direct, (unsigned long)frame.start,
                (unsigned long long)frame.offset, (unsigned long long)frame.previous);
    if (staged) {
        packet = append_pcm(bytes);
        memcpy(packet, tcm_pcm, bytes);
    }
#if BSP_DSP_TRIAL
    /* Owed until the first usable size, even if its Opus header is unusual. */
    if (rec.head_due && !rec.pcm && !odd_size) {
        static const uint8_t stereo_prefix[OPUS_HEAD] = {0, 0, 0, 0xf0, 1, 0, 0, 0};
        static const uint8_t redacted[32];
        rec.head_due = false;
        /* An odd header with an unknown prefix might put coded sound in the format bytes. */
        bool unknown_layout = odd_opus && memcmp(packet, stereo_prefix, sizeof stereo_prefix);
        first_head(unknown_layout ? redacted : packet, bytes);
    }
#else
    if (log_head && !rec.pcm) first_head(packet, bytes);
#endif
    if (rec.pcm) levels(packet, bytes);

    uint32_t id = frame.id, timestamp = frame.timestamp;
#if BSP_DSP_TRIAL
    if (rec.seen_descriptor) {
#else
    if (rec.frames) {
#endif
        uint32_t step = id - rec.last_id;
        if (step != 1) rec.gaps += step > 1 && step <= 1000 ? step - 1 : 1;
#if BSP_DSP_TRIAL
        unsigned frame_ms = rec.pcm ? bytes / (stride * 16) : opus_frame_ms();
#else
        unsigned frame_ms = rec.pcm ? bytes / (stride * 16) : rec.channels == 2 ? 20 : 60;
#endif
        if (timestamp - rec.last_time > 2 * frame_ms) rec.late++;
    }
    rec.last_id = id;
    rec.last_time = timestamp;
    rec.last_ms = now;
#if BSP_DSP_TRIAL
    rec.seen_descriptor = true;
    if (odd_size || odd_opus) serve_odd(&frame, odd_size, prefix);
    if (odd_size) return ODD;
#endif
    rec.frames++;
    rec.bytes += bytes;
    return 0;
}

static int poll_frame(bool log_head, unsigned timeout)
{
    int result = smf_poll();
    if (result) return result;
    if (smf_codec_failed()) return -EIO;
    result = fifo_read(log_head);
#if BSP_DSP_TRIAL
    if (!timeout) return result;        /* Serve counts empty waits separately from SMF errors. */
#endif
    if (result == EMPTY && boot_time_ms() - rec.last_ms >= timeout) return -ETIMEDOUT;
    return result;
}

static int wait_first_frame(bool log_head, unsigned timeout)
{
    rec.last_ms = boot_time_ms();
    for (;;) {
        int result = poll_frame(log_head, timeout);
        if (result != EMPTY) return result;
        io_sleep_ms(5);
    }
}

static int first_frame(bool log_head)
{
    /* Stock logs a 500 ms media wait and keeps reading (1.0.4.12 / 1.0.7.22:
     * 0x10561ea4 / 0x1048ce74 and 0x10562e1c / 0x1048ddec). Allow 3 s for the first frame here. */
    uint32_t started = boot_time_ms();
    int result = wait_first_frame(log_head, FIRST_FRAME_TIMEOUT);
#if BSP_DSP_TRIAL
    if (result == ODD) result = 0;       /* An odd first descriptor also starts the timed window. */
#endif
    if (!result) dsp_log("D2 first frame after ms=%u\n", (unsigned)(rec.last_ms - started));
    return result;
}

struct frame_intervals {
    uint32_t min, max;
    uint64_t sum;
};

static void add_interval(struct frame_intervals *intervals, uint32_t step)
{
    if (step < intervals->min) intervals->min = step;
    if (step > intervals->max) intervals->max = step;
    intervals->sum += step;
}

static void measure_clock(unsigned elapsed)
{
    dsp_log("D2 clock t=%u cmu60=%08lx cmu70=%08lx cmua8=%08lx cmue4=%08lx level=%u\n",
            elapsed, (unsigned long)sysfreq_cmu60(), (unsigned long)dsp_read(0x40000070),
            (unsigned long)dsp_read(0x400000a8), (unsigned long)dsp_read(0x400000e4), sysfreq_level());
}

static void log_steps(bool d2, const char *clock, const uint16_t *steps, unsigned count)
{
    enum { STEPS_PER_LINE = 16 };
    for (unsigned at = 0; at < count;) {
        char line[STEPS_PER_LINE * 5];    /* four digits per step, separators and the terminator */
        unsigned length = 0;
        for (unsigned i = 0; i < STEPS_PER_LINE && at < count; i++, at++)
            length += snprintf(line + length, sizeof line - length, "%s%u", i ? "," : "", (unsigned)steps[at]);
        dsp_log(d2 ? "D2 steps %s=%s\n" : "D3 steps %s=%s\n", clock, line);
    }
}

#if BSP_DSP_TRIAL
enum { STEP_COUNT = 64, STEP_MAX = 9999 };
struct frame_measurement {
    struct frame_intervals ap, stamp;
    uint16_t ap_steps[STEP_COUNT], stamp_steps[STEP_COUNT];
    unsigned steps, more, slow;
};

static int measure_frame(struct frame_measurement *m, unsigned timeout)
{
    uint32_t previous_ms = rec.last_ms, previous_stamp = rec.last_time;
    int result = poll_frame(false, timeout);
    if (result) return result;
    uint32_t ap_ms = rec.last_ms - previous_ms, stamp_ms = rec.last_time - previous_stamp;
    add_interval(&m->ap, ap_ms);
    add_interval(&m->stamp, stamp_ms);
    if (m->steps < STEP_COUNT) {
        m->ap_steps[m->steps] = ap_ms > STEP_MAX ? STEP_MAX : ap_ms;
        m->stamp_steps[m->steps] = stamp_ms > STEP_MAX ? STEP_MAX : stamp_ms;
        m->steps++;
    } else m->more++;
    if (ap_ms > 90) m->slow++;
    return 0;
}

static void interval_pace(const struct frame_intervals *intervals, unsigned frames, unsigned pace[3])
{
    pace[0] = frames ? intervals->min : 0;
    pace[1] = frames ? intervals->sum / frames : 0;
    pace[2] = intervals->max;
}

static void measure_pace(const struct frame_measurement *m, bool d2, unsigned frames)
{
    unsigned ap[3], stamp[3];
    interval_pace(&m->ap, frames, ap);
    interval_pace(&m->stamp, frames, stamp);
    dsp_log(d2 ? "D2 pace n=%u ap_ms=%u/%u/%u stamp=%lu/%lu/%lu slow=%u\n" :
                 "D3 pace n=%u ap_ms=%u/%u/%u stamp=%lu/%lu/%lu slow=%u\n",
            frames, ap[0], ap[1], ap[2], (unsigned long)stamp[0], (unsigned long)stamp[1], (unsigned long)stamp[2], m->slow);
}

static void measure_steps(const struct frame_measurement *m, bool d2)
{
    log_steps(d2, "ap", m->ap_steps, m->steps);
    log_steps(d2, "stamp", m->stamp_steps, m->steps);
    if (m->more) dsp_log(d2 ? "D2 steps more=%u\n" : "D3 steps more=%u\n", m->more);
}
#endif

static int measure_frames(unsigned duration, bool d2, int *verdict)
{
    /* The PCM paths can enter here just after opening. Seed both clocks before their first window. */
    int result = rec.frames ? 0 : wait_first_frame(false, FRAME_TIMEOUT);
    uint32_t start = boot_time_ms();
    uint32_t sleeps, wakes, end_sleeps, end_wakes;
    dsp_sleep_counts(&sleeps, &wakes);
    unsigned initial_frames = rec.frames, initial_bytes = rec.bytes;
#if BSP_DSP_TRIAL
    struct frame_measurement m = {.ap.min = UINT32_MAX, .stamp.min = UINT32_MAX};
    unsigned clock_ms = 0;
#else
    struct frame_intervals ap = {.min = UINT32_MAX}, stamp = {.min = UINT32_MAX};
    enum { STEP_COUNT = 64, STEP_MAX = 9999 };
    uint16_t ap_steps[STEP_COUNT], stamp_steps[STEP_COUNT];
    unsigned steps = 0, more = 0;
    unsigned slow = 0, clock_ms = 0;
#endif
    measure_clock(0);
    while (result >= 0) {
        for (unsigned i = 0; i < FIFO_SLOTS; i++) {
#if BSP_DSP_TRIAL
            result = measure_frame(&m, FRAME_TIMEOUT);
            if (result) break;
#else
            uint32_t previous_ms = rec.last_ms, previous_stamp = rec.last_time;
            result = poll_frame(false, FRAME_TIMEOUT);
            if (result) break;
            uint32_t ap_ms = rec.last_ms - previous_ms;
            uint32_t stamp_ms = rec.last_time - previous_stamp;
            add_interval(&ap, ap_ms);
            add_interval(&stamp, stamp_ms);
            if (steps < STEP_COUNT) {
                ap_steps[steps] = ap_ms > STEP_MAX ? STEP_MAX : ap_ms;
                stamp_steps[steps] = stamp_ms > STEP_MAX ? STEP_MAX : stamp_ms;
                steps++;
            } else more++;
            if (ap_ms > 90) slow++;
#endif
        }
        unsigned elapsed = boot_time_ms() - start;
        if (result < 0 || elapsed >= duration) break;
        if (elapsed - clock_ms >= 1000) {
            clock_ms = elapsed;
            measure_clock(clock_ms);
        }
        io_sleep_ms(5);
    }

    unsigned ms = boot_time_ms() - start;
    unsigned frames = rec.frames - initial_frames, rate = ms ? frames * 10000 / ms : 0;
    dsp_sleep_counts(&end_sleeps, &end_wakes);
    dsp_log(d2 ? "D2 frames ms=%u frames=%u fps=%u.%u bytes=%u gaps=%u ts_gaps=%u fifo_high=%u\n" :
                 "D3 frames ms=%u frames=%u fps=%u.%u bytes=%u gaps=%u ts_gaps=%u fifo_high=%u\n",
            ms, frames, rate / 10, rate % 10, rec.bytes - initial_bytes, rec.gaps, rec.late, rec.high);
#if BSP_DSP_TRIAL
    measure_pace(&m, d2, frames);
#else
    dsp_log(d2 ? "D2 pace n=%u ap_ms=%u/%u/%u stamp=%lu/%lu/%lu slow=%u\n" :
                 "D3 pace n=%u ap_ms=%u/%u/%u stamp=%lu/%lu/%lu slow=%u\n",
            frames, frames ? (unsigned)ap.min : 0, frames ? (unsigned)(ap.sum / frames) : 0, (unsigned)ap.max,
            frames ? (unsigned long)stamp.min : 0, frames ? (unsigned long)(stamp.sum / frames) : 0,
            (unsigned long)stamp.max, slow);
#endif
    dsp_log("D2 rounds irq78=%lu irq7=%lu\n",
            (unsigned long)(end_sleeps - sleeps), (unsigned long)(end_wakes - wakes));
#if BSP_DSP_TRIAL
    measure_steps(&m, d2);
#else
    log_steps(d2, "ap", ap_steps, steps);
    log_steps(d2, "stamp", stamp_steps, steps);
    if (more) dsp_log(d2 ? "D2 steps more=%u\n" : "D3 steps more=%u\n", more);
#endif
    if (result < 0) return result;
    *verdict = !frames || rec.gaps || (d2 && (rate < 150 || rate > 180)) ? -EIO : 0;
    return 0;
}

static int measure(unsigned duration, bool d2)
{
    int verdict;
    int result = measure_frames(duration, d2, &verdict);
    return result ? result : verdict;
}

static int stop_capture(void)
{
    bool stopping = rec.recorder || rec.source;
    int result = 0;
    if (rec.recorder) {
        result = smf_stream_stop(SMF_RECORDER);
        int local = rec.address ? smf_fifo_free(rec.bus_address) : 0;
        if (!result) result = smf_stream_wait();
        if (!result) result = local;
        rec.recorder = false;
        rec.address = 0;
    }
#if BSP_DSP_TRIAL
    if (rec.source) {
        /* Still request source removal if the recorder failed to acknowledge
         * its Remove. Keep the first failure so another capture needs a stop. */
        int source_result = smf_stream_stop(rec.id);
        if (!source_result) source_result = smf_stream_wait();
        if (!source_result) source_result = smf_codec_wait(false);
        if (!result) result = source_result;
    }
    if (result) {
        /* A forced local codec release cannot verify either remote Remove. */
        unsigned flags = dsp_lock();
        capture_needs_stop = true;
        dsp_unlock(flags);
    }
#else
    if (!result && rec.source) {
        result = smf_stream_stop(rec.id);
        if (!result) result = smf_stream_wait();
        if (!result) result = smf_codec_wait(false);
    }
#endif
    rec.source = false;
    if (stopping && !result) release_recorder_clock();
    return result;
}

#if BSP_DSP_TRIAL
static int start_capture_at_rate(enum audio_source source, enum audio_pickup pickup, bool pcm,
                                 void (*rung)(unsigned, int), unsigned rate)
#else
static int start_capture(enum audio_source source, enum audio_pickup pickup, bool pcm,
                         void (*rung)(unsigned, int))
#endif
{
#if BSP_DSP_TRIAL
    rec.rate = rate;
#endif
    int result = source_start(source, pickup, pcm);
    if (rung) rung(11, result);
    if (!result) { result = smf_codec_wait(true); if (rung) rung(12, result); }
    if (!result) { result = authorise(); if (rung) rung(13, result); }
    if (!result) { result = recorder_start(); if (rung) rung(14, result); }
    return result;
}

#if BSP_DSP_TRIAL
static int start_capture(enum audio_source source, enum audio_pickup pickup, bool pcm,
                         void (*rung)(unsigned, int))
{
    return start_capture_at_rate(source, pickup, pcm, rung, 0);
}

static int audio_dsp_trial(unsigned seconds, void (*rung)(unsigned, int))
#else
int audio_dsp_trial(void (*rung)(unsigned, int))
#endif
{
    smf_capture_begin();
    int result = start_capture(AUDIO_ARRAY, AUDIO_AROUND, false, rung);
    if (!result) { result = first_frame(true); rung(15, result); }
#if BSP_DSP_TRIAL
    unsigned second = seconds == 1 ? 500 : 1000;
    unsigned first = seconds * 1000 - second;
    int first_error = 0;
    if (!result) {
        result = measure_frames(first, true, &first_error);
        rung(16, result ? result : first_error);
    }
#else
    if (!result) { result = measure(3000, true); rung(16, result); }
#endif
    if (result) return result;
#if BSP_DSP_TRIAL
    cancellable = false;
#endif
    result = stop_capture();
#if BSP_DSP_TRIAL
    cancellable = true;
#endif
    rung(17, result);
    if (!result) {
        result = start_capture(AUDIO_ARRAY, AUDIO_AROUND, false, NULL);
        if (!result) result = first_frame(false);
        rung(18, result);
    }
#if BSP_DSP_TRIAL
    if (!result) { result = measure(second, true); rung(19, result); }
    return first_error ? first_error : result;
#else
    if (!result) { result = measure(1000, true); rung(19, result); }
    return result;
#endif
}

static void d3_rung(unsigned rung, int result)
{
    dsp_log("D3 rung=%02u result=%s errno=%d ms=%lu\n", rung, dsp_reason(result), result, (unsigned long)boot_time_ms());
}

int audio_dsp_quiesce(void) { return stop_capture(); }

int audio_dsp_trial_stereo(void)
{
    int result = start_capture(AUDIO_BOTH, AUDIO_AHEAD, false, NULL);
    if (!result) result = first_frame(true);
    if (!result) result = measure(3000, false);
    d3_rung(1, result);
    if (!result) {
        result = set_mode(3, true);
        if (!result) result = measure(2000, false);
        d3_rung(2, result);
    }
    if (!result) {
        result = stop_capture();
        if (!result) result = start_capture(AUDIO_BOTH, AUDIO_AROUND, true, NULL);
        if (!result) result = measure(2000, false);
        d3_rung(3, result);
    }
    if (!result) { result = stop_capture(); d3_rung(4, result); }
    return result;
}

void audio_dsp_release(void)
{
    audio_codec_dsp_stop();
    release_recorder_clock();
    rec.source = rec.recorder = false;
    rec.address = 0;
}

/* The ladder owns the peer until qualification. Thereafter capture calls
 * and the microphone worker's idle/PCM pump serialize here. Pickup updates
 * and status snapshots can come from the link thread. */
#ifndef DSP_HOST
static mutex_t service_lock = NXMUTEX_INITIALIZER;
#define lock_service() nxmutex_lock(&service_lock)
#define unlock_service() nxmutex_unlock(&service_lock)
#if BSP_DSP_TRIAL
#define try_lock_service() (nxmutex_trylock(&service_lock) == 0)
#endif
#elif BSP_DSP_TRIAL
static pthread_mutex_t service_lock = PTHREAD_MUTEX_INITIALIZER;
#define lock_service() pthread_mutex_lock(&service_lock)
#define unlock_service() pthread_mutex_unlock(&service_lock)
#define try_lock_service() (pthread_mutex_trylock(&service_lock) == 0)
#else
#define lock_service() ((void)0)
#define unlock_service() ((void)0)
#endif

#if BSP_DSP_TRIAL
static unsigned voice_waiting;
static struct audio_status captured = {.dsp_licence = UINT32_MAX};

enum { SERVE_QUEUE_MS = 480, SERVE_QUEUE = SERVE_QUEUE_MS / 20, SERVE_SWITCH_MS = 4000 };
struct serve_request {
    enum audio_source source;
    enum audio_pickup pickup;
    unsigned rate;
    uint32_t asked_ms;
};
/* service_lock serializes the graph with Alone. dsp_lock protects the AP-only
 * packet queue, attachment, window state and report, including during graph waits. */
static struct {
    enum { SERVE_IDLE, SERVE_STARTING, SERVE_ANNOUNCING, SERVE_OPEN, SERVE_CLOSING } phase;
    enum { SWITCH_NONE, SWITCH_REQUESTED, SWITCH_RUNNING, SWITCH_READY } switching;
    struct serve_request request;
    bool switch_abandoned, attached, pickup_logged, local, part_active;
    unsigned attachment_step, attachment_open, head, count;
    unsigned long read;
    uint32_t duration, part_ms;
    unsigned long gaps_before, ts_gaps_before;
    uint64_t watch_until;
    struct dsp_serve_report report;
    enum audio_source source;
    enum audio_pickup pickup, graph_pickup;
    unsigned graph_rate;
    uint8_t packets[SERVE_QUEUE][DSP_OPUS_BYTES];
} serve;

static bool serve_watch_active(void)
{
    return serve.watch_until && boot_time_us() / 1000 < serve.watch_until;
}

bool dsp_trial_serving(void)
{
    unsigned flags = dsp_lock();
    bool active = serve_watch_active();
    dsp_unlock(flags);
    return active;
}

static uint32_t serve_elapsed(void) { return boot_time_ms() - serve.report.open_ms; }

void audio_dsp_serve_report(struct dsp_serve_report *out)
{
    unsigned flags = dsp_lock();
    *out = serve.report;
    uint32_t now = boot_time_ms();
    if (serve.phase == SERVE_OPEN || serve.phase == SERVE_ANNOUNCING) out->window_ms = now - out->open_ms;
    if (serve.part_active) *(out->kind == 2 ? &out->two_ms : &out->one_ms) += now - serve.part_ms;
    dsp_unlock(flags);
    if (!out->why) out->why = "none";
}

void audio_dsp_serve_error(int error)
{
    unsigned flags = dsp_lock();
    serve.report.error = error;
    dsp_unlock(flags);
}

void audio_dsp_serve_sent(int result)
{
    unsigned flags = dsp_lock();
    if (serve.phase == SERVE_OPEN && serve.attached)
        serve.report.refused += result > 0 ? result : result < 0;
    dsp_unlock(flags);
}

bool audio_dsp_trial_cancelled(void)
{
    return cancellable && __atomic_load_n(&voice_waiting, __ATOMIC_ACQUIRE);
}

#ifdef DSP_HOST
unsigned audio_dsp_trial_waiters(void) { return __atomic_load_n(&voice_waiting, __ATOMIC_ACQUIRE); }
#endif

/* Called with dsp_lock held. */
static bool removal_unverified(void) { return capture_needs_stop || dsp_stop_fault(); }

static int trial_capture_ready(void)
{
    struct audio_status alone;
    audio_alone_status(&alone);
    return alone.running || serve.attached || __atomic_load_n(&voice_waiting, __ATOMIC_ACQUIRE) ? -EBUSY :
           removal_unverified() ? -EIO : 0;
}

static void trial_capture_release(void)
{
    smf_trial_capture_end();
    audio_dsp_release();
    unsigned flags = dsp_lock();
    captured.dsp_licence = rec.id ? rec.licence : UINT32_MAX;
    captured.dsp_frames = rec.frames;
    captured.dsp_bytes = rec.bytes;
    captured.dsp_gaps = rec.gaps;
    captured.dsp_late = rec.late;
    dsp_unlock(flags);
}

int audio_dsp_capture_trial(unsigned seconds, void (*rung)(unsigned, int))
{
    lock_service();
    unsigned flags = dsp_lock();
    int result = trial_capture_ready();
    dsp_unlock(flags);
    if (!result) {
        cancellable = true;
        result = audio_dsp_trial(seconds, rung);
        cancellable = false;
        int quiesce = audio_dsp_quiesce();
        rung(20, quiesce);
        trial_capture_release();
        if (!result) result = quiesce;
    }
    unlock_service();
    return result;
}

/* Worker only. rec.channels describes the graph being read, including during
 * first_frame before a new part is published. Capture steps stay strict. */
static bool serve_tolerant(void)
{
    return rec.channels == 2 &&
           (serve.phase == SERVE_STARTING || serve.phase == SERVE_ANNOUNCING || serve.phase == SERVE_OPEN);
}

static void serve_odd(const struct fifo_frame *frame, bool size, unsigned prefix)
{
    unsigned flags = dsp_lock();
    unsigned n = ++serve.report.odd;
    serve.report.gaps = serve.gaps_before + rec.gaps;
    serve.report.ts_gaps = serve.ts_gaps_before + rec.late;
    dsp_unlock(flags);
    if (n > 8) return;
    if (size)
        dsp_log("D3 serve odd n=%u why=size bytes=%lu id=%lu\n",
                n, (unsigned long)frame->bytes, (unsigned long)frame->id);
    else {
        unsigned toc = rec.packet[prefix];
        dsp_log("D3 serve odd n=%u why=opus toc=%02x id=%lu\n",
                n, toc, (unsigned long)frame->id);
        if ((toc & 3) == 3)
            dsp_log("D3 serve odd2 n=%u toc=%02x count=%02x id=%lu\n",
                    n, toc, (unsigned)rec.packet[prefix + 1], (unsigned long)frame->id);
    }
}

static void serve_frame(const struct frame_measurement *m, unsigned frames)
{
    unsigned ap[3], stamp[3];
    interval_pace(&m->ap, frames, ap);
    interval_pace(&m->stamp, frames, stamp);
    unsigned flags = dsp_lock();
    bool stereo = serve.report.kind == 2;
    serve.report.frames++;
    serve.report.bytes += DSP_OPUS_BYTES + (stereo ? OPUS_HEAD : 0);
    if (stereo) serve.report.two_frames++;
    serve.report.gaps = serve.gaps_before + rec.gaps;
    serve.report.ts_gaps = serve.ts_gaps_before + rec.late;
    memcpy(serve.report.ap, ap, sizeof ap);
    memcpy(serve.report.stamp, stamp, sizeof stamp);
    serve.report.slow = m->slow;
    if (!serve.attached) {
        serve.report.drained++;
    } else {
        if (serve.count == SERVE_QUEUE_MS / opus_frame_ms()) {
            serve.head = (serve.head + 1) % SERVE_QUEUE;
            serve.count--;
            serve.report.overrun++;
        }
        unsigned tail = (serve.head + serve.count++) % SERVE_QUEUE;
        memcpy(serve.packets[tail], rec.packet + (stereo ? OPUS_HEAD : 0), DSP_OPUS_BYTES);
        serve.report.handed++;
        if (stereo) serve.report.two_handed++;
    }
    dsp_unlock(flags);
}

static bool serve_expired(void) { return serve_elapsed() >= serve.duration; }

struct serve_part {
    struct frame_measurement pace;
    struct dsp_serve_report before;
    unsigned number, frames, fifo_high;
    uint32_t started;
    bool direct_logged_before;
};

/* Called with dsp_lock held. Log the snapshot after unlocking. */
static void serve_end_part(uint32_t now)
{
    struct dsp_serve_report *r = &serve.report;
    if (serve.part_active) *(r->kind == 2 ? &r->two_ms : &r->one_ms) += now - serve.part_ms;
    serve.part_active = false;
}

static void serve_log_part(const struct serve_part *part, const struct dsp_serve_report *end, uint32_t now)
{
    const struct dsp_serve_report *base = &part->before;
    dsp_log("D3 serve part n=%u ch=%u ms=%lu frames=%lu handed=%lu drained=%lu overrun=%lu gaps=%lu ts_gaps=%lu "
            "ap_ms=%u/%u/%u stamp=%u/%u/%u slow=%u\n",
            part->number, end->kind, (unsigned long)(now - part->started), end->frames - base->frames,
            end->handed - base->handed, end->drained - base->drained, end->overrun - base->overrun,
            end->gaps - base->gaps, end->ts_gaps - base->ts_gaps, end->ap[0], end->ap[1], end->ap[2],
            end->stamp[0], end->stamp[1], end->stamp[2], end->slow);
}

static int serve_switch(const struct serve_request *request, struct serve_part *part, const char **why)
{
    unsigned flags = dsp_lock();
    uint32_t now = boot_time_ms();
    serve_end_part(now);
    struct dsp_serve_report old = serve.report;
    serve.gaps_before = old.gaps;
    serve.ts_gaps_before = old.ts_gaps;
    serve.head = serve.count = 0;
    dsp_unlock(flags);

    unsigned n = old.switches + 1, kind = request->source == AUDIO_BOTH ? 2 : 1;
    dsp_log("D3 serve switch n=%u from=%u to=%u pickup=%s ms=%lu\n", n, old.kind, kind,
            kind == 1 ? "-" : request->pickup == AUDIO_AROUND ? "around" : "ahead", (unsigned long)now);
    serve_log_part(part, &old, now);
    if (rec.high > part->fifo_high) part->fifo_high = rec.high;
    cancellable = false;
    int result = stop_capture();
    if (!result) {
        cancellable = true;
        /* Allow the first direct descriptor of this graph to be reported.
         * Keep the boot-wide latch for windows that never switch. */
        part->direct_logged_before |= rec.direct_logged;
        rec.direct_logged = false;
        if (kind == 2)       /* As the lines above and below: no dsp_lock held; the service lock stays ours. */
            dsp_log("D3 serve rate n=%u rate=%u frame_ms=%u\n", n, request->rate, 20 * (request->rate + 1));
        result = start_capture_at_rate(request->source, request->pickup, false, NULL, request->rate);
        if (!result) result = first_frame(true);
    }

    flags = dsp_lock();
    if (result) {
        *why = result == -ECANCELED && audio_dsp_trial_cancelled() ? "phone" : "fault";
    } else {
        part->before = old;
        part->pace = (struct frame_measurement){.ap.min = UINT32_MAX, .stamp.min = UINT32_MAX};
        part->number++;
        part->started = rec.last_ms;
        part->frames = 0;
        serve.part_active = true;
        serve.part_ms = part->started;
        serve.report.kind = kind;
        serve.graph_pickup = request->pickup;
        serve.graph_rate = request->rate;
        if (kind == 2) serve.report.two_rate = request->rate;
        memset(serve.report.ap, 0, sizeof serve.report.ap);
        memset(serve.report.stamp, 0, sizeof serve.report.stamp);
        serve.report.slow = 0;
    }
    serve.report.switches = n;
    now = boot_time_ms();
    unsigned long took = (result ? now : part->started) - request->asked_ms;
    dsp_unlock(flags);

    dsp_log("D3 serve switched n=%u ch=%u took=%lu result=%d ms=%lu\n", n, kind, took, result, (unsigned long)now);
    flags = dsp_lock();
    if (!result) {
        serve.switching = serve.switch_abandoned ? SWITCH_NONE : SWITCH_READY;
        serve.switch_abandoned = false;
    }
    dsp_unlock(flags);
    return result;
}

int audio_dsp_serve_trial(unsigned seconds, unsigned channels, enum audio_pickup pickup,
                          void (*rung)(unsigned, int))
{
    lock_service();
    unsigned flags = dsp_lock();
    int result = trial_capture_ready();
    serve.report = (struct dsp_serve_report){.n = serve.report.n + 1, .why = result ? "fault" : "none",
                                             .error = result, .takeover = 1, .ch = channels};
    if (!result) {
        serve.phase = SERVE_STARTING;
        serve.duration = seconds * 1000;
        serve.part_active = serve.pickup_logged = false;
        serve.gaps_before = serve.ts_gaps_before = 0;
        serve.report.kind = channels;
        serve.graph_pickup = pickup;
        serve.graph_rate = 0;
        cancellable = true;
    }
    dsp_unlock(flags);
    if (result) {
        unlock_service();
        return result;
    }

    dsp_log("D3 serve begin seconds=%u ch=%u pickup=%s\n", seconds, channels,
            channels == 1 ? "-" : pickup == AUDIO_AROUND ? "around" : "ahead");
    smf_capture_begin();
    result = start_capture(channels == 2 ? AUDIO_BOTH : AUDIO_ARRAY,
                           channels == 2 ? pickup : AUDIO_AROUND, false, rung);
    if (!result) { result = first_frame(true); rung(15, result); }

    struct serve_part part = {.pace = {.ap.min = UINT32_MAX, .stamp.min = UINT32_MAX},
                              .number = 1, .started = rec.last_ms};
    uint32_t sleeps, wakes, end_sleeps, end_wakes;
    dsp_sleep_counts(&sleeps, &wakes);
    flags = dsp_lock();
    const char *why = NULL;
    /* A negative Add acknowledgement also returns -ECANCELED. Sample the
     * waiting open at the end of the start, before releasing the lock. */
    bool cancelled = audio_dsp_trial_cancelled();
    if (!result && cancelled) result = -ECANCELED;
    if (result) why = result == -ECANCELED && cancelled ? "phone" : "fault";
    uint32_t started = 0;
    if (!result) {
        uint64_t now = boot_time_us() / 1000;
        started = serve.report.open_ms = (uint32_t)now;
        serve.report.why = "open";
        serve.part_active = true;
        serve.part_ms = part.started;
        serve.watch_until = now + serve.duration + 10000;
        serve.phase = SERVE_ANNOUNCING;
        dsp_trial_serve_part(1);
    }
    dsp_unlock(flags);
    if (!result) {
        dsp_log("D3 serve window open ms=%lu\n", (unsigned long)started);
        flags = dsp_lock();
        serve.phase = SERVE_OPEN;
        dsp_unlock(flags);
    }

    /* Keep rec.last_ms at the last frame for the next real AP interval.
     * Count a complete wait on waking, including one ending at the deadline. */
    uint32_t wait_from = started;
    unsigned burst = 0;
    bool last_part_logged = false;
    while (!result || result == EMPTY) {
        unsigned wait = 0;
        flags = dsp_lock();
        uint32_t now = boot_time_ms();
        if (result == EMPTY && now - wait_from >= FRAME_TIMEOUT && now - started <= serve.duration) {
            wait_from = now;
            wait = ++serve.report.waits;
        }
        if (serve_expired()) why = "time";
        else if (audio_dsp_trial_cancelled()) {
            why = "phone";
            result = -ECANCELED;
        }
        bool change = !why && serve.switching == SWITCH_REQUESTED &&
                      now - serve.request.asked_ms < SERVE_SWITCH_MS;
        struct serve_request request;
        if (change) {
            request = serve.request;
            serve.switching = SWITCH_RUNNING;
        }
        dsp_unlock(flags);
        if (wait && wait <= 8) dsp_log("D3 serve wait n=%u ms=%lu\n", wait, (unsigned long)now);
        if (why) {
            if (result == EMPTY) result = 0;
            break;
        }
        if (change) {
            result = serve_switch(&request, &part, &why);
            last_part_logged = result != 0;
            if (result) break;
            wait_from = part.started;
            burst = 0;
            continue;
        }
        result = measure_frame(&part.pace, 0);
        if (result == ODD) {
            wait_from = rec.last_ms;
            result = 0;
        } else if (!result) {
            wait_from = rec.last_ms;
            serve_frame(&part.pace, ++part.frames);
        }
        if (result < 0) break;
        /* A writer that never leaves the FIFO empty (frames of no length, say) must not keep the threads below
         * this one from running for the whole window. */
        bool rest = result == EMPTY || ++burst >= FIFO_SLOTS;
        if (rest) burst = 0;
        unlock_service();
        if (rest) io_sleep_ms(5);
        lock_service();
    }

    flags = dsp_lock();
    if (!why && result == -ECANCELED && audio_dsp_trial_cancelled())
        why = "phone";
    if (!result && (!serve.report.frames || serve.report.gaps)) result = -EIO;
    if (!why) why = "fault";
    uint32_t ended = boot_time_ms();
    serve.report.why = why;
    serve_end_part(ended);
    serve.switching = SWITCH_NONE;
    serve.switch_abandoned = false;
    if (serve.phase == SERVE_OPEN) {
        serve.report.end_ms = ended;
        serve.report.window_ms = ended - started;
    }
    serve.report.error = result;
    serve.phase = SERVE_CLOSING;
    serve.count = 0;
    dsp_trial_serve_part(3);
    cancellable = false;
    struct dsp_serve_report finished = serve.report;
    dsp_unlock(flags);
    dsp_sleep_counts(&end_sleeps, &end_wakes);
    dsp_log("D3 serve end why=%s ms=%lu\n", why, (unsigned long)ended);
    int removed = stop_capture();
    rung(17, removed);
    int quiesced = audio_dsp_quiesce();
    rung(20, quiesced);
    trial_capture_release();
    rec.direct_logged |= part.direct_logged_before;
    if (!result) result = removed ? removed : quiesced;
    flags = dsp_lock();
    serve.report.error = result;
    serve.phase = SERVE_IDLE;
    serve.watch_until = 0;
    dsp_unlock(flags);
    unlock_service();

    if (finished.switches && !last_part_logged) serve_log_part(&part, &finished, ended);
    if (rec.high > part.fifo_high) part.fifo_high = rec.high;
    dsp_log("D3 serve frames=%lu handed=%lu drained=%lu overrun=%lu bytes=%lu gaps=%lu ts_gaps=%lu opens=%u fifo_high=%u\n",
            finished.frames, finished.handed, finished.drained, finished.overrun, finished.bytes,
            finished.gaps, finished.ts_gaps, finished.opens, part.fifo_high);
    measure_pace(&part.pace, false, part.frames);
    measure_steps(&part.pace, false);
    dsp_log("D2 rounds irq78=%lu irq7=%lu\n", (unsigned long)(end_sleeps - sleeps),
            (unsigned long)(end_wakes - wakes));
    return result;
}

void audio_dsp_trial_stopped(void)
{
    unsigned flags = dsp_lock();
    capture_needs_stop = false;
    dsp_unlock(flags);
}

void audio_dsp_trial_local(bool active)
{
    unsigned flags = dsp_lock();
    serve.local = active;
    dsp_unlock(flags);
}

/* Both entry paths hold service_lock through this check and the codec claim. */
static int trial_start_alone(enum audio_source source, enum audio_pickup pickup)
{
    unsigned flags = dsp_lock();
    bool unsafe = removal_unverified(), attached = serve.attached;
    dsp_unlock(flags);
    if (unsafe) {
        dsp_log("D3 alone refused why=unverified ms=%lu\n", (unsigned long)boot_time_ms());
        return -EIO;
    }
    return attached ? -EBUSY : audio_alone_start(source, pickup);
}

static int start_waiting_alone(enum audio_source source, enum audio_pickup pickup)
{
    /* Budget both stop_capture and quiesce, each with two Remove replies
     * and codec stop (3 x 1000 ms). A cancelled start polls smf_poll every
     * 5 ms or sooner except FIFO init (500 ms). Allow 500 ms for polling,
     * local work and scheduling. One deadline for phase and mutex together. */
    enum { WAIT_MS = 2 * 3 * 1000 + FRAME_TIMEOUT + 500 };
    uint32_t began = boot_time_ms();
    while (boot_time_ms() - began < WAIT_MS) {
        unsigned flags = dsp_lock();
        bool idle = serve.phase == SERVE_IDLE;
        dsp_unlock(flags);
        if (idle && try_lock_service()) {
            int result = trial_start_alone(source, pickup);
            __atomic_sub_fetch(&voice_waiting, 1, __ATOMIC_RELEASE);
            unlock_service();
            return result;
        }
        io_sleep_ms(5);
    }
    __atomic_sub_fetch(&voice_waiting, 1, __ATOMIC_RELEASE);
    dsp_log("D3 alone refused why=busy ms=%lu\n", (unsigned long)boot_time_ms());
    return -EBUSY;
}

int audio_start(enum audio_source source, enum audio_pickup pickup)
{
    /* A phone open takes precedence over the optional capture. The SMF waits
     * notice it at their next poll and remove the trial streams. */
    __atomic_add_fetch(&voice_waiting, 1, __ATOMIC_RELEASE);
    return start_waiting_alone(source, pickup);
}

/* The stream thread sets this immediately before opening. Other callers of
 * audio_start_opus cannot take its rate. dsp_lock protects the handoff. */
static struct {
    pthread_t owner;
    unsigned rate;
    bool pending;
} serve_next_open;

void audio_dsp_serve_rate(unsigned rate)
{
    pthread_t self = pthread_self();
    unsigned flags = dsp_lock();
    serve_next_open.owner = self;
    serve_next_open.rate = rate <= 2 ? rate : 0;
    serve_next_open.pending = true;
    dsp_unlock(flags);
}

int audio_start_opus(enum audio_source source, enum audio_pickup pickup)
{
    pthread_t self = pthread_self();
    unsigned flags = dsp_lock();
    unsigned rate = 0;
    if (serve_next_open.pending && pthread_equal(serve_next_open.owner, self)) {
        if (source == AUDIO_BOTH) rate = serve_next_open.rate;
        serve_next_open.pending = false;
    }
    if (source < AUDIO_BONE || source > AUDIO_BOTH || pickup > AUDIO_AROUND) {
        dsp_unlock(flags);
        return -EINVAL;
    }
    uint32_t began = boot_time_ms();
    while (serve.phase == SERVE_ANNOUNCING && boot_time_ms() - began < 1000) {
        dsp_unlock(flags);
        io_sleep_ms(1);
        flags = dsp_lock();
    }
    if (serve.switching == SWITCH_NONE && serve.attached) {
        dsp_unlock(flags);
        return -EBUSY;
    }
    if (serve.switching == SWITCH_NONE && serve.phase == SERVE_OPEN && boot_time_ms() - began < 1000 &&
        !serve_expired() && !audio_dsp_trial_cancelled() && !serve.local) {
        unsigned kind = source == AUDIO_BOTH ? 2 : 1;
        bool matches = serve.report.kind == kind &&
                       (kind == 1 || (serve.graph_pickup == pickup && serve.graph_rate == rate));
        if (!matches) {
            serve.request = (struct serve_request){.source = source, .pickup = pickup, .rate = rate, .asked_ms = began};
            serve.switching = SWITCH_REQUESTED;
            uint32_t elapsed = boot_time_ms() - began;
            while (serve.switching != SWITCH_NONE && serve.switching != SWITCH_READY && elapsed < SERVE_SWITCH_MS) {
                uint32_t remaining = SERVE_SWITCH_MS - elapsed;
                dsp_unlock(flags);
                io_sleep_ms(remaining < 5 ? remaining : 5);
                flags = dsp_lock();
                elapsed = boot_time_ms() - began;
            }
            matches = serve.switching == SWITCH_READY && elapsed < SERVE_SWITCH_MS &&
                      !serve_expired() && !audio_dsp_trial_cancelled() && !serve.local;
            /* Once the worker takes the request, only it can release the switch. */
            if (serve.switching == SWITCH_RUNNING) serve.switch_abandoned = true;
            else if (serve.switching == SWITCH_REQUESTED || serve.switching == SWITCH_READY)
                serve.switching = SWITCH_NONE;
        }
        if (matches) {
            serve.attached = true;
            serve.attachment_step = serve.report.n;
            serve.source = source;
            serve.pickup = pickup;
            serve.head = serve.count = serve.read = 0;
            unsigned n = serve.attachment_open = ++serve.report.opens;
            uint32_t attached = boot_time_ms();
            if (n == 1) serve.report.attach_ms = attached;
            dsp_trial_serve_part(2);
            dsp_unlock(flags);
            dsp_log("D3 serve attach n=%u ms=%lu\n", n, (unsigned long)attached);
            return 0;
        }
    }
    __atomic_add_fetch(&voice_waiting, 1, __ATOMIC_RELEASE);
    dsp_unlock(flags);
    return start_waiting_alone(source, pickup);
}

int audio_read_opus(uint8_t packet[AUDIO_DSP_OPUS_BYTES])
{
    unsigned flags = dsp_lock();
    if (!serve.attached) {
        dsp_unlock(flags);
        return -EPIPE;
    }
    if (serve.phase != SERVE_IDLE) {
        if (!serve_watch_active()) {
            serve.attached = false;
            serve.count = 0;
            if (serve.phase == SERVE_OPEN) dsp_trial_serve_part(1);
            dsp_unlock(flags);
            dsp_log("D3 serve reader gave up ms=%lu\n", (unsigned long)boot_time_ms());
            return -EIO;
        }
        int result = -EAGAIN;
        if (serve.phase == SERVE_OPEN && !serve_expired() && serve.count) {
            memcpy(packet, serve.packets[serve.head], DSP_OPUS_BYTES);
            serve.head = (serve.head + 1) % SERVE_QUEUE;
            serve.count--;
            serve.read++;
            result = 0;
        }
        dsp_unlock(flags);
        return result;
    }
    dsp_unlock(flags);

    if (!try_lock_service()) return -EAGAIN;
    flags = dsp_lock();
    if (!serve.attached) {
        dsp_unlock(flags);
        unlock_service();
        return -EPIPE;
    }
    enum audio_source source = serve.source;
    enum audio_pickup pickup = serve.pickup;
    unsigned step = serve.attachment_step;
    serve.attached = false;
    dsp_unlock(flags);
    int result = trial_start_alone(source, pickup);
    flags = dsp_lock();
    if (serve.report.n == step) serve.report.takeover = result;
    dsp_unlock(flags);
    unlock_service();
    dsp_log("D3 serve takeover alone ms=%lu result=%d\n", (unsigned long)boot_time_ms(), result);
    return result ? -EIO : -ENOTSUP;
}

void audio_stop(void)
{
    unsigned flags = dsp_lock();
    if (serve.attached) {
        serve.attached = false;
        serve.count = 0;
        unsigned n = serve.attachment_open;
        unsigned long packets = serve.read;
        if (serve.phase == SERVE_OPEN) dsp_trial_serve_part(1);
        dsp_unlock(flags);
        dsp_log("D3 serve detach n=%u packets=%lu ms=%lu\n", n, packets, (unsigned long)boot_time_ms());
        return;
    }
    dsp_unlock(flags);
    /* listen_dsp closes immediately after a failed read. The reader may
     * already have detached while a stuck removal still owns service_lock. */
    struct audio_status alone;
    audio_alone_status(&alone);
    if (!alone.running) return;
    lock_service();
    audio_alone_stop();
    unlock_service();
}

int audio_read(int16_t *samples, int timeout_ms) { return audio_alone_read(samples, timeout_ms); }
void audio_set_pickup(enum audio_pickup pickup)
{
    unsigned flags = dsp_lock();
    bool attached = serve.attached;
    bool log = attached && !serve.pickup_logged;
    if (attached) {
        serve.pickup = pickup;
        serve.pickup_logged = true;
    }
    dsp_unlock(flags);
    if (log) dsp_log("D3 serve pickup ignored\n");
    if (!attached) audio_alone_pickup(pickup);
}

void audio_dsp_status(struct audio_status *out)
{
    unsigned flags = dsp_lock();
    struct dsp_trial_status status;
    dsp_trial_status(&status);
    out->dsp = serve.attached;
    out->dsp_up = status.up;
    out->dsp_error = status.error;
    out->dsp_stage = status.state;
    out->dsp_licence = captured.dsp_licence;
    out->dsp_frames = captured.dsp_frames;
    out->dsp_bytes = captured.dsp_bytes;
    out->dsp_gaps = captured.dsp_gaps;
    out->dsp_late = captured.dsp_late;
    out->dsp_square[0] = out->dsp_square[1] = out->dsp_seconds = 0;
    if (dsp_stop_fault()) {
        out->running = false;
        out->error = AUDIO_DSP_STOP;
    } else if (out->dsp) {
        out->running = true;
        out->error = AUDIO_OK;
    }
    dsp_unlock(flags);
}

void audio_status(struct audio_status *out)
{
    audio_alone_status(out);
    audio_dsp_status(out);
}
#else
enum delivery { CLOSED, ALONE, PCM, OPUS };
static enum delivery delivery;
static enum audio_source requested_source;
static volatile enum audio_pickup requested_pickup;
static bool up, qualified;
static int error;
static const char *stage = "ladder";
static uint32_t idle_since;
static int hold_seconds = DSP_HOLD_SECONDS;
static int active_hold;
static struct audio_status snapshot = {.dsp_licence = UINT32_MAX, .dsp_stage = "ladder"};
static void (*wake_worker)(void);

#if defined(BSP_BTH) && BSP_BTH
bool audio_capture_open(void)
{
    lock_service();
    unsigned flags = dsp_lock();
    /* The ladder uses the source and recorder before normal delivery is available. */
    bool open = delivery != CLOSED || rec.source || rec.recorder || audio_codec_capture_open();
    dsp_unlock(flags);
    unlock_service();
    return open;
}
#endif

static void publish(void)
{
    unsigned flags = dsp_lock();
    snapshot.dsp = delivery == PCM || delivery == OPUS;
    snapshot.dsp_up = up;
    snapshot.dsp_error = error;
    snapshot.dsp_stage = dsp_stop_fault() ? dsp_stop_fault() : stage;
    snapshot.error = dsp_stop_fault() ? AUDIO_DSP_STOP : AUDIO_OK;
    snapshot.dsp_licence = rec.id ? rec.licence : UINT32_MAX;
    snapshot.dsp_frames = rec.frames;
    snapshot.dsp_bytes = rec.bytes;
    snapshot.dsp_gaps = rec.gaps;
    snapshot.dsp_late = rec.late;
    snapshot.dsp_square[0] = rec.square[0];
    snapshot.dsp_square[1] = rec.square[1];
    snapshot.dsp_seconds = rec.seconds;
    dsp_unlock(flags);
}

void audio_dsp_status(struct audio_status *out)
{
    unsigned flags = dsp_lock();
    out->dsp = snapshot.dsp;
    out->dsp_up = snapshot.dsp_up;
    out->dsp_error = snapshot.dsp_error;
    out->dsp_stage = snapshot.dsp_stage;
    out->dsp_licence = snapshot.dsp_licence;
    out->dsp_frames = snapshot.dsp_frames;
    out->dsp_bytes = snapshot.dsp_bytes;
    out->dsp_gaps = snapshot.dsp_gaps;
    out->dsp_late = snapshot.dsp_late;
    out->dsp_square[0] = snapshot.dsp_square[0];
    out->dsp_square[1] = snapshot.dsp_square[1];
    out->dsp_seconds = snapshot.dsp_seconds;
    if (snapshot.error == AUDIO_DSP_STOP) {
        out->running = false;
        out->error = snapshot.error;
    } else if (out->dsp) {
        out->running = true;
        out->error = AUDIO_OK;
        out->frames = out->dsp_frames;
        out->lost = out->dsp_gaps;
        out->wearer = out->someone = false;
        out->alive = 0;
        for (unsigned c = 0; c < AUDIO_CHANNELS; c++) out->rms[c] = out->peak[c] = -999;
    }
    dsp_unlock(flags);
}

void audio_status(struct audio_status *out)
{
    audio_alone_status(out);
    audio_dsp_status(out);
}

static int stop_peer(void)
{
    int result = dsp_stop();
    audio_dsp_release();
    up = false;
    return result;
}

static void fail(const char *at, int result)
{
    int stop = stop_peer();             /* no Remove waits on a failing peer */
    if (!error) {
        /* A mode-4 sleep request deliberately closes the peer. After
         * a clean stop the next capture may start it again on demand.
         */
        if (result != -EHOSTDOWN || stop) error = result;
        stage = error ? at : "down";
        dsp_log("D3 fallback path=%s stage=%s reason=%s errno=%d stop=%d\n",
                dsp_stop_fault() ? "Error" : "Alone", at, dsp_reason(result), result, stop);
    }
}

static int start_peer(void)
{
    if (up) return smf_poll();
    int result = dsp_start();
    if (!result) {
        smf_capture_begin();
        up = true;
    }
    return result;
}

/* A logical open survives the DSP-to-Alone handoff. The codec has been
 * released before the Alone driver is called. */
static int start_alone(void)
{
    int result = dsp_stop_fault() ? -EIO : audio_alone_start(requested_source, requested_pickup);
    delivery = result ? CLOSED : ALONE;
    return result;
}

static int open_capture(enum audio_source source, enum audio_pickup pickup, bool opus, bool force_alone)
{
    if (delivery != CLOSED) return -EBUSY;
    requested_source = source;
    requested_pickup = pickup;
    if (force_alone && up) {
        int result = stop_peer();
        if (result) fail("stop", result);
    }
    if (!force_alone && !error) {
        int result = start_peer();
        if (result) {
            fail("start", result);
        } else {
            result = start_capture(source, pickup, !opus, NULL);
            if (result) {
                fail(rec.licence != UINT32_MAX && rec.licence ? "licence" : "open", result);
            } else {
                rec.last_ms = boot_time_ms();
                delivery = opus ? OPUS : PCM;
                stage = opus ? "opus" : "pcm";
                return 0;
            }
        }
    }
    return start_alone();
}

bool audio_dsp_ready(void) { return __atomic_load_n(&qualified, __ATOMIC_ACQUIRE); }

#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
/* Renode only (review finding 6): one cold on-demand start from the audio worker, at the worker's own priority, whatever
 * the ladder found. One changed byte in the retained PSRAM copy makes it the worst case: the full image copy, clear and
 * both CRCs, then staging and read-back. dsp_start logs the watchdog feeds it saw, the priority it ran at and its longest
 * slice. */
void audio_dsp_emulator_cold(void)
{
    lock_service();
    if (!up && delivery == CLOSED && !dsp_stop_fault()) {
        volatile uint8_t *retained = dsp_memory(DSP_IMAGE_UNCACHED + 0x1000);
        *retained ^= 1;
        dsp_barrier();
        int result = dsp_start();
        int stop = stop_peer();
        dsp_log("D3 emulator cold start result=%d stop=%d fault=%s\n", result, stop,
                dsp_stop_fault() ? dsp_stop_fault() : "none");
    }
    unlock_service();
}
#endif

static int open_audio(enum audio_source source, enum audio_pickup pickup, bool opus, bool alone)
{
    if (source < AUDIO_BONE || source > AUDIO_BOTH || pickup > AUDIO_AROUND) return -EINVAL;
    if (!audio_dsp_ready()) return -EAGAIN;
    lock_service();
    int result = open_capture(source, pickup, opus, alone);
    publish();
    unlock_service();
    if (wake_worker) wake_worker();
    return result;
}

int audio_start(enum audio_source source, enum audio_pickup pickup)
{
    return open_audio(source, pickup, false, false);
}

int audio_start_opus(enum audio_source source, enum audio_pickup pickup)
{
    return open_audio(source, pickup, true, false);
}

int audio_start_alone(enum audio_source source, enum audio_pickup pickup)
{
    return open_audio(source, pickup, false, true);
}

void audio_set_pickup(enum audio_pickup pickup)
{
    if (pickup > AUDIO_AROUND) return;
    requested_pickup = pickup;
    audio_alone_pickup(pickup);
}

static int pump(void)
{
    int result = rec.channels == 2 ? set_mode(requested_pickup == AUDIO_AHEAD ? 2 : 3, true) : 0;
    const char *at = "mode";
    if (!result) {
        result = poll_frame(false, FRAME_TIMEOUT);
        at = result == -ETIMEDOUT ? "frames" : "stream";
    }
    if (result < 0) {
        fail(at, result);
        result = start_alone() ? -EIO : -ENOTSUP;
    }
    publish();
    return result;
}

int audio_read_opus(uint8_t packet[AUDIO_DSP_OPUS_BYTES])
{
    lock_service();
    int result = delivery == OPUS ? pump() : delivery == ALONE ? -ENOTSUP : -EPIPE;
    if (!result) memcpy(packet, rec.packet + (rec.channels == 2 ? OPUS_HEAD : 0), DSP_OPUS_BYTES);
    unlock_service();
    return result == EMPTY ? -EAGAIN : result;
}

static int read_pcm(int16_t *samples)
{
    unsigned count = AUDIO_FRAME * rec.channels;
    if (delivery != PCM) return delivery == OPUS ? -EBUSY : -EPIPE;
    /* Poll faults even if there is enough buffered PCM. */
    int result = pump();
    if (result < 0) return result;
    if (rec.pcm_size - rec.pcm_at < count * 2) return -EAGAIN;
    for (unsigned i = 0; i < count; i++, rec.pcm_at += 2)
        samples[i] = pcm_sample(rec.pcm_bytes + rec.pcm_at);
    return 0;
}

int audio_read(int16_t *samples, int timeout_ms)
{
    uint32_t start = boot_time_ms();
    for (;;) {
        lock_service();
        int result = delivery == ALONE ? audio_alone_read(samples, timeout_ms) : read_pcm(samples);
        if (result == -ENOTSUP && delivery == ALONE) result = audio_alone_read(samples, timeout_ms);
        if (delivery == ALONE && result == -EIO) delivery = CLOSED;
        unlock_service();
        if (result != -EAGAIN) return result;
        if ((int32_t)(boot_time_ms() - start) >= timeout_ms) return -ETIMEDOUT;
        io_sleep_ms(5);
    }
}

static void close_capture(int hold)
{
    if (delivery == ALONE) {
        audio_alone_stop();
    } else if (delivery != CLOSED) {
        int result = stop_capture();
        if (result) fail("remove", result);
        else if (!hold) {
            result = stop_peer();
            if (result) fail("stop", result);
            else stage = "down";
        } else {
            idle_since = boot_time_ms();
            active_hold = hold;
            stage = "hold";
        }
    }
    delivery = CLOSED;
    publish();
}

void audio_stop(void)
{
    lock_service();
    close_capture(hold_seconds);
    unlock_service();
    if (wake_worker) wake_worker();
}

static void idle(void)
{
    int result = smf_poll();
    if (result) {
        fail("idle", result);
    } else if (active_hold >= 0 && boot_time_ms() - idle_since >= (uint32_t)active_hold * 1000u) {
        result = stop_peer();
        if (result) fail("stop", result);
        else stage = "down";
    }
    publish();
}

unsigned audio_dsp_tick(void)
{
    if (!audio_dsp_ready()) return 0;
    lock_service();
    if (up && delivery == CLOSED) idle();
    if (delivery == PCM) {
        /* One descriptor per turn. A replenished FIFO must still let the
         * audio thread sleep and the PCM reader acquire the service lock. */
        pump();
    }
    unsigned poll_ms = delivery == PCM ? 5 : up && delivery == CLOSED ? 50 : 0;
    unlock_service();
    return poll_ms;
}

void audio_dsp_wake(void (*wake)(void)) { wake_worker = wake; }

void audio_dsp_set_hold(int seconds)
{
    if (seconds < -1 || seconds > INT32_MAX / 1000) return;
    lock_service();
    hold_seconds = seconds;
    if (up && delivery == CLOSED) {
        active_hold = seconds;
        idle();
    }
    unlock_service();
    if (wake_worker) wake_worker();
}

/* Trial power steps use the same idle service as a normal last close.
 * The down and forced-Alone steps can also end an indefinite hold. */
int audio_dsp_power(bool on, int seconds)
{
    if (!audio_dsp_ready()) return -EAGAIN;
    lock_service();
    int result = delivery != CLOSED ? -EBUSY : dsp_stop_fault() ? -EIO : on ? error : 0;
    if (!result && on) {
        result = start_peer();
        if (result) fail("start", result);
        else {
            active_hold = seconds;
            idle_since = boot_time_ms();
            stage = "hold";
        }
    } else if (!result && up) {
        result = stop_peer();
        if (result) fail("stop", result);
        else stage = "down";
    }
    publish();
    unlock_service();
    return result;
}

static void exercise_service(void)
{
    /* The qualification request uses a one-second hold to bound the
     * ladder even when normal capture is configured to hold forever. */
    int result = open_capture(AUDIO_BOTH, AUDIO_AROUND, false, false);
    if (!result && delivery == PCM) result = measure(1000, false);
    if (!result && error) result = error;
    d3_rung(5, result);
    if (result) {
        if (!error) fail("exercise", result);
        if (delivery == ALONE) audio_alone_stop();
        delivery = CLOSED;
        return;
    }
    close_capture(1);
    d3_rung(6, error);
    for (unsigned ms = 0; up && ms <= 1000; ms += 50) {
        if (ms) io_sleep_ms(50);
        idle();
    }
    if (up) fail("hold", -ETIMEDOUT);
    d3_rung(7, error);
}

void dsp_ladder(int (*alone)(void))
{
#if !defined(DSP_HOST) && !defined(RAYNEO_AUDIO)
    /* The boot ladder also runs in images without the link's audio service. */
    audio_dsp_init();
#endif
    dsp_boot_ladder(alone);
}

void audio_dsp_qualify(int failure)
{
    if (failure) fail("ladder", failure);
    else exercise_service();
    if (!error) stage = "down";
    publish();
    dsp_log("D3 service path=%s stage=%s errno=%d hold=%d\n",
            dsp_stop_fault() ? "Error" : error ? "Alone" : "DSP", snapshot.dsp_stage, error, hold_seconds);
    __atomic_store_n(&qualified, true, __ATOMIC_RELEASE);
    if (wake_worker) wake_worker();
}
#endif
