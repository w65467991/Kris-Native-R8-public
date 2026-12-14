/* rayneo_audio_main staging, Elevoc authorization and on-demand Capture graphs. */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

extern const uint8_t dsp_wakeup_library[DSP_WAKEUP_SIZE], dsp_up_library[DSP_UP_SIZE];
_Static_assert(DSP_WAKEUP_SIZE <= DSP_LIB_UP_OFFSET &&
               DSP_UP_SIZE <= DSP_LIB_END - DSP_LIB_FIRST - DSP_LIB_UP_OFFSET, "DSP DLL staging");

#ifndef DSP_HOST
static uint8_t dsp_up_mode DSP_PSRAM_DATA;
#endif
enum { FACTORY_LICENCE = 0x30ff2145, FIFO_MAGIC = 0x55aa5a5a, FIFO_SLOTS = 16, FIFO_CAPACITY = 8192,
       FIFO_DESCRIPTORS = 0x180, FIFO_DATA = 0x400, FIFO_DESCRIPTOR = 0x28,
       EMPTY = 1, FRAME_TIMEOUT = 500, OPUS_HEAD = 8, MAX_PCM = FIFO_CAPACITY };

static struct {
    uint8_t id, mode, channels;
    bool source, recorder, pcm;
    uint32_t bus_address, address;
    volatile uint32_t *fifo;
    unsigned frames, bytes, high, gaps, late;
    uint32_t last_id, last_time, last_ms, licence;
    uint64_t sum[2];
    unsigned samples, seconds;
    uint32_t square[2];
    uint8_t packet[DSP_OPUS_BYTES + OPUS_HEAD];
    uint8_t pcm_bytes[MAX_PCM];
    unsigned pcm_at, pcm_size;
} rec;
static unsigned logged_levels;
#if BSP_DSP_TRIAL
static bool cancellable, capture_needs_stop;
#endif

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
    uint8_t get[SMF_GET_BYTES], address[6], answer[DSP_ANSWER_BYTES];
    unsigned challenge = 0, status_size = 0;
    int result = smf_get(rec.id, 1, get, 4, &challenge);
    if (result) return result;
#if defined(DSP_HOST) || defined(BSP_BT)
    if (!bt_factory_classic(address)) return -ENODATA;
#else
    return -ENODATA;
#endif
    dsp_licence_answer(answer, word(get), address, dsp_memory(FACTORY_LICENCE));
    uint32_t crc = ~crc32part(answer, sizeof answer, UINT32_MAX);
    result = smf_set(rec.id, 1, answer, sizeof answer);
    if (!result) result = smf_get(rec.id, 1, get, 8, &status_size);
    uint32_t status = status_size >= 8 ? word(get + 4) : UINT32_MAX;
    rec.licence = status;
    dsp_log("D2 licence get=%u set=%u crc=%08lx status_bytes=%u status=%08lx\n",
            challenge, (unsigned)sizeof answer, (unsigned long)crc, status_size, (unsigned long)status);
    /* The stock AP's status getter treats a nonzero value as an error in
     * 1.0.7.22. The 1.0.4.12 DSP's full status space is unverified. */
    return result ? result : status ? -EACCES : 0;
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

static int source_start(enum audio_source source, enum audio_pickup pickup, bool pcm)
{
    rec.id = source == AUDIO_BOTH ? SMF_STEREO : SMF_SOURCE;
    rec.channels = source == AUDIO_BOTH ? 2 : 1;
    rec.mode = 0;
    rec.pcm = pcm;
    rec.frames = rec.bytes = rec.gaps = rec.late = rec.high = 0;
    rec.samples = rec.seconds = rec.pcm_at = rec.pcm_size = 0;
    memset(rec.sum, 0, sizeof rec.sum);
    memset(rec.square, 0, sizeof rec.square);
    rec.licence = UINT32_MAX;
    int result = set_mode(rec.channels == 1 ? 4 : pickup == AUDIO_AHEAD ? 2 : 3, rec.channels == 2);
    if (result) return result;
    char options[32];
    snprintf(options, sizeof options, "upalgop=[opOther0=#0x%08lx]", (unsigned long)mode_address());
    result = smf_stream_start(rec.id, options);
    rec.source = !result;
    return result ? result : smf_stream_wait();
}

/* ShmFifo::Open and smf_shm_fifo_init_read. Access through the uncached
 * view in place of the stock's cache maintenance. */
static int open_fifo(void)
{
    int result = smf_fifo_alloc(&rec.bus_address);
    if (result) return result;
    rec.address = dsp_fifo_ram(rec.bus_address, SMF_FIFO_BYTES);  /* the AP's view; smf_fifo_alloc has checked it */
    if (!rec.address) return -EBADMSG;
    rec.fifo = dsp_memory(rec.address);
    volatile uint32_t *f = rec.fifo;
    if (!f[0]) {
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
    if (f[0] != FIFO_MAGIC || f[2] != FIFO_SLOTS || f[4] != FIFO_CAPACITY ||
        f[6] != FIFO_DATA || f[7] != FIFO_DESCRIPTORS) return -EBADMSG;

    for (unsigned i = 0x44 / 4; i < 0x80 / 4; i++) f[i] = 0;
    ((volatile uint8_t *)f)[0x52] = 2;   /* cacheable for the stock peer */
    f[0x58 / 4] = rec.address;
    dsp_barrier();
    f[0x40 / 4] = FIFO_MAGIC;
    dsp_barrier();
    dsp_log("D2 fifo bus=%08lx ap=%08lx slots=%u bytes=%u\n",
            (unsigned long)rec.bus_address, (unsigned long)rec.address, FIFO_SLOTS, FIFO_CAPACITY);
    return 0;
}

static int recorder_start(void)
{
    /* The DSP graph consumes fmt and enc. Its sink-shm does not call the
     * AP's sink callback. The local sink uses the same options' context. */
    static const char mono[] =
        "fmt=[rate=#16000,ch=#1,bits=#16,width=#2],enc=[keys=opus,br=#32000,dms=#600,haveHead=#0]";
    static const char stereo[] =
        "fmt=[rate=#16000,ch=#2,bits=#16,width=#2],enc=[keys=opus,br=#96000,dms=#200,ch=#2,haveHead=#1,application=#2048]";
    static const char pcm[] = "fmt=[rate=#16000,ch=#%u,bits=#16,width=#2],enc=[keys=pcm,imin=#2400]";
    char pcm_options[sizeof pcm + 2], options[sizeof stereo + 64];
    snprintf(pcm_options, sizeof pcm_options, pcm, rec.channels);
    snprintf(options, sizeof options, "sink=[cboutput=#0x%08lx,priv=#0x%08lx],%s",
             (unsigned long)(uintptr_t)sink_callback, (unsigned long)(uintptr_t)&rec,
             rec.pcm ? pcm_options : rec.channels == 2 ? stereo : mono);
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
    unsigned want = stereo ? 8 : 24;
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

static void first_head(const uint8_t *data, unsigned bytes)
{
    char hex[65];
    static const char digits[] = "0123456789abcdef";
    unsigned shown = bytes < 32 ? bytes : 32;
    for (unsigned i = 0; i < shown; i++) {
        hex[2 * i] = digits[data[i] >> 4];
        hex[2 * i + 1] = digits[data[i] & 15];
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
static int fifo_read(bool log_head)
{
    volatile uint32_t *f = rec.fifo;
    uint32_t read = f[0x44 / 4], write = f[0x144 / 4];
    unsigned used = write - read;
    if (used > rec.high) rec.high = used;
    if (!used) return EMPTY;
    if (used > FIFO_SLOTS) return -EOVERFLOW;
    dsp_barrier();
    const volatile uint32_t *desc = f + (FIFO_DESCRIPTORS + FIFO_DESCRIPTOR * (read % FIFO_SLOTS)) / 4;
    unsigned bytes = desc[0], stride = 2 * rec.channels, prefix = rec.channels == 2 ? OPUS_HEAD : 0;
    if (rec.pcm ? !bytes || bytes > MAX_PCM || bytes % stride : bytes != DSP_OPUS_BYTES + prefix)
        return -EBADMSG;
    uint32_t direct = desc[4];
    uint64_t offset = position(desc + 6), previous = position(f + 0x48 / 4), end = offset + bytes;
    uint32_t address;
    if (direct) {
        address = dsp_peer_ram(direct, bytes);
    } else {
        unsigned start = desc[5];
        if (offset < previous || end < offset || end - previous > FIFO_CAPACITY) return -EOVERFLOW;
        if (start != FIFO_DATA + offset % FIFO_CAPACITY || start > SMF_FIFO_BYTES - bytes) return -EBADMSG;
        address = rec.address + start;
    }
    if (!address) return -EBADMSG;
    const volatile uint8_t *payload = dsp_memory(address);
    uint8_t *packet = rec.packet;
    if (rec.pcm) {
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
        packet = rec.pcm_bytes + left;
    }
    for (unsigned i = 0; i < bytes; i++) packet[i] = payload[i];
    if (log_head && !rec.pcm) first_head(packet, bytes);
    if (rec.pcm) levels(packet, bytes);
    else if (!valid_opus(packet + prefix)) return -EBADMSG;

    uint32_t id = desc[2], timestamp = desc[3];
    if (rec.frames) {
        uint32_t step = id - rec.last_id;
        if (step != 1) rec.gaps += step > 1 && step <= 1000 ? step - 1 : 1;
        unsigned frame_ms = rec.pcm ? bytes / (stride * 16) : rec.channels == 2 ? 20 : 60;
        if (timestamp - rec.last_time > 2 * frame_ms) rec.late++;
    }
    rec.last_id = id;
    rec.last_time = timestamp;
    rec.last_ms = boot_time_ms();
    rec.frames++;
    rec.bytes += bytes;
    f[0x48 / 4] = (uint32_t)end;
    f[0x4c / 4] = (uint32_t)(end >> 32);
    dsp_barrier();
    f[0x44 / 4] = read + 1;
    fifo_media_update(f);
    dsp_barrier();
    return 0;
}

static int poll_frame(bool log_head)
{
    int result = smf_poll();
    if (result) return result;
    if (smf_codec_failed()) return -EIO;
    fifo_media_update(rec.fifo);
    result = fifo_read(log_head);
    if (result == EMPTY && boot_time_ms() - rec.last_ms >= FRAME_TIMEOUT) return -ETIMEDOUT;
    return result;
}

static int first_frame(bool log_head)
{
    rec.last_ms = boot_time_ms();
    for (;;) {
        int result = poll_frame(log_head);
        if (result != EMPTY) return result;
        io_sleep_ms(5);
    }
}

static int measure(unsigned duration, bool d2)
{
    uint32_t start = boot_time_ms();
    unsigned initial_frames = rec.frames, initial_bytes = rec.bytes;
    int result;
    do {
        for (unsigned i = 0; i < FIFO_SLOTS; i++) {
            result = poll_frame(false);
            if (result) break;
        }
        if (result < 0 || boot_time_ms() - start >= duration) break;
        io_sleep_ms(5);
    } while (true);

    unsigned ms = boot_time_ms() - start;
    unsigned frames = rec.frames - initial_frames, rate = ms ? frames * 10000 / ms : 0;
    dsp_log(d2 ? "D2 frames ms=%u frames=%u fps=%u.%u bytes=%u gaps=%u ts_gaps=%u fifo_high=%u\n" :
                 "D3 frames ms=%u frames=%u fps=%u.%u bytes=%u gaps=%u ts_gaps=%u fifo_high=%u\n",
            ms, frames, rate / 10, rate % 10, rec.bytes - initial_bytes, rec.gaps, rec.late, rec.high);
    if (result < 0) return result;
    if (!frames || rec.gaps || (d2 && (rate < 150 || rate > 180))) return -EIO;
    return 0;
}

static int stop_capture(void)
{
    int result = 0;
    if (rec.recorder) {
        result = smf_stream_stop(SMF_RECORDER);
        int local = rec.address ? smf_fifo_free(rec.bus_address) : 0;
        if (!result) result = smf_stream_wait();
        if (!result) result = local;
        rec.recorder = false;
        rec.fifo = NULL;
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
#else
    if (!result && rec.source) {
        result = smf_stream_stop(rec.id);
        if (!result) result = smf_stream_wait();
        if (!result) result = smf_codec_wait(false);
    }
#endif
    rec.source = false;
    return result;
}

static int start_capture(enum audio_source source, enum audio_pickup pickup, bool pcm,
                         void (*rung)(unsigned, int))
{
    int result = source_start(source, pickup, pcm);
    if (rung) rung(11, result);
    if (!result) { result = smf_codec_wait(true); if (rung) rung(12, result); }
    if (!result) { result = authorise(); if (rung) rung(13, result); }
    if (!result) { result = recorder_start(); if (rung) rung(14, result); }
    return result;
}

#if BSP_DSP_TRIAL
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
    if (!result) { result = measure(first, true); rung(16, result); }
#else
    if (!result) { result = measure(3000, true); rung(16, result); }
#endif
    if (result) return result;
#if BSP_DSP_TRIAL
    cancellable = false;
#endif
    result = stop_capture();
#if BSP_DSP_TRIAL
    capture_needs_stop = result != 0;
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
#else
    if (!result) { result = measure(1000, true); rung(19, result); }
#endif
    return result;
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
    rec.source = rec.recorder = false;
    rec.fifo = NULL;
    rec.address = 0;
}

/* The ladder owns the peer until qualification. Thereafter capture calls
 * and the microphone worker's idle/PCM pump serialize here. Pickup updates
 * and status snapshots can come from the link thread. */
#ifndef DSP_HOST
static mutex_t service_lock = NXMUTEX_INITIALIZER;
#define lock_service() nxmutex_lock(&service_lock)
#define unlock_service() nxmutex_unlock(&service_lock)
#else
#define lock_service() ((void)0)
#define unlock_service() ((void)0)
#endif

#if BSP_DSP_TRIAL
static unsigned voice_waiting;
static struct audio_status captured = {.dsp_licence = UINT32_MAX};

bool audio_dsp_trial_cancelled(void)
{
    return cancellable && __atomic_load_n(&voice_waiting, __ATOMIC_ACQUIRE);
}

int audio_dsp_capture_trial(unsigned seconds, void (*rung)(unsigned, int))
{
    lock_service();
    struct audio_status alone;
    audio_alone_status(&alone);
    int result = alone.running || __atomic_load_n(&voice_waiting, __ATOMIC_ACQUIRE) ? -EBUSY :
                 capture_needs_stop ? -EIO : 0;
    if (!result) {
        cancellable = true;
        result = audio_dsp_trial(seconds, rung);
        cancellable = false;
        int quiesce = audio_dsp_quiesce();
        rung(20, quiesce);
        capture_needs_stop |= quiesce != 0;
        smf_trial_capture_end();
        audio_dsp_release();
        unsigned flags = dsp_lock();
        captured.dsp_licence = rec.id ? rec.licence : UINT32_MAX;
        captured.dsp_frames = rec.frames;
        captured.dsp_bytes = rec.bytes;
        captured.dsp_gaps = rec.gaps;
        captured.dsp_late = rec.late;
        dsp_unlock(flags);
        if (!result) result = quiesce;
    }
    unlock_service();
    return result;
}

void audio_dsp_trial_stopped(void)
{
    capture_needs_stop = false;
}

int audio_start(enum audio_source source, enum audio_pickup pickup)
{
    /* A phone open takes precedence over the optional capture. The SMF waits
     * notice it at their next poll and remove the trial streams. */
    __atomic_add_fetch(&voice_waiting, 1, __ATOMIC_RELEASE);
    lock_service();
    int result = audio_alone_start(source, pickup);
    __atomic_sub_fetch(&voice_waiting, 1, __ATOMIC_RELEASE);
    unlock_service();
    return result;
}

void audio_stop(void)
{
    lock_service();
    audio_alone_stop();
    unlock_service();
}

int audio_read(int16_t *samples, int timeout_ms) { return audio_alone_read(samples, timeout_ms); }
void audio_set_pickup(enum audio_pickup pickup) { audio_alone_pickup(pickup); }

void audio_dsp_status(struct audio_status *out)
{
    unsigned flags = dsp_lock();
    struct dsp_trial_status status;
    dsp_trial_status(&status);
    out->dsp = false;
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
        error = result;
        stage = at;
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
        result = poll_frame(false);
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
