/* Part 10, CPU 6 Vad:0. The BTH monitor owns the graph and device calls. */
#if defined(BSP_BTH) && BSP_BTH
#include <errno.h>
#include <stdio.h>
#include <string.h>

#ifndef DSP_HOST
#include <nuttx/rpmsg/rpmsg.h>
#include "rayneo_release.h"
#endif

#include "audio_dsp.h"
#include "boot.h"
#include "bt.h"
#include "bth.h"
#include "bth_kws.h"
#include "dsp.h"
#include "dsp_port.h"
#include "input.h"

/* The stock's separate waits add up to 2 s. The live order of AddResponse,
 * challenge and device request is unknown. The monitor can keep polling. */
enum { MEDIA, VAD, CHANNELS, PACKET = 0x108, BODY = 8, AUTH_MS = 1000, BIND_MS = 15000,
       OPEN_MS = 5000, CLOSE_MS = 1000, CHALLENGES = 16, EVENT_VALUES = 48,
       MAX_LOGGED = 4, FACTORY_LICENCE = 0x30ff2145 };
static const char *const names[CHANNELS] = {BTH_SMF_ENDPOINT, BTH_VAD_ENDPOINT};
enum phase { IDLE, BINDING, OPENING, ARMED, REFUSED, CLOSED, FAILED };
static enum phase phase;
static const char *const phases[] = {"idle", "binding", "opening", "armed", "refused", "closed", "failed"};
enum reason { NONE, BIND_TIMEOUT, ADD_REFUSED, ADD_TIMEOUT, AUTH_ADDRESS, AUTH_LATE, AUTH_STATUS,
              CODEC2_SERVICE, CODEC2_CONFIG, STREAM_ENDED, PROTOCOL };
static const char *const reasons[] = {"", "bind-timeout", "add-refused", "add-timeout", "auth-address", "auth-late",
                                     "auth-status", "codec2-service", "codec2-config", "stream-ended", "protocol"};
static struct refusal { enum reason reason; int error; } pending;
static enum reason refused;
static uint32_t began, add_at;
static bool listening, vad_bound, enabled, added, closing;
static unsigned auth_head, auth_count, vad_logged;
static struct challenge { uint32_t value, at; } challenges[CHALLENGES];
static struct kws_report {
    const char *state;
    enum reason reason;
    int error, close_error;
    unsigned answers, events, distinct, other, late;
    struct { uint32_t value, count; } by_value[EVENT_VALUES];
} report = {.state = "idle"};

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void set_phase(enum phase next, int result)
{
    unsigned flags = dsp_lock();
    phase = next;
    report.state = phases[next];
    report.reason = refused;
    report.error = result;
    dsp_unlock(flags);
}

static void queue_refusal(enum reason reason, int error)
{
    unsigned flags = dsp_lock();
    if (!pending.reason && !closing && phase != REFUSED)
        pending = (struct refusal){reason, error};
    dsp_unlock(flags);
}

void bth_kws_late(void)
{
    unsigned flags = dsp_lock();
    report.late++;
    dsp_unlock(flags);
}

#ifdef DSP_HOST
int bth_host_kws_listen(void);
int bth_host_kws_send(unsigned channel, const uint8_t *data, size_t size);
#else
static struct rpmsg_endpoint endpoints[CHANNELS];
#endif

static int send_packet(void *arg, const uint8_t *data, size_t size)
{
    unsigned channel = *(const unsigned *)arg;
    if (!bth_link_live()) return -ENOLINK;
#ifdef DSP_HOST
    return bth_host_kws_send(channel, data, size);
#else
    return rpmsg_trysend(&endpoints[channel], data, size);
#endif
}

static int vad_send(const uint8_t data[PACKET])
{
    static const unsigned channel = VAD;
    int result = send_packet((void *)&channel, data, PACKET);
    return result == PACKET ? 0 : result < 0 ? result : -EIO;
}

static int send_switch(uint8_t selector)
{
    const uint8_t packet[PACKET] = {3, [4] = 1, [BODY] = selector};
    int result = vad_send(packet);
    bth_log("D5 kws switch selector=%u errno=%d\n", selector, result);
    return result;
}

static int receive_vad(const uint8_t *packet, size_t size, bool late, enum reason reason)
{
    unsigned command = size >= 2 ? packet[0] | (unsigned)packet[1] << 8 : 0;
    unsigned status_field = size >= 4 ? packet[2] | (unsigned)packet[3] << 8 : 0;
    uint32_t used = size >= BODY ? word(packet + 4) : 0;
    if (late && (size != PACKET || used != 4 || command != 1 || reason == AUTH_ADDRESS)) return 0;
    if (size == PACKET && used == 4 && command == 4) {
        uint32_t status = word(packet + BODY);
        bth_log("D5 kws auth status=%lu\n", (unsigned long)status);
        if (status) queue_refusal(AUTH_STATUS, -EACCES);
        return 0;
    }
    if (size != PACKET || used != 4 || command != 1) {
        if (vad_logged < MAX_LOGGED) {
            vad_logged++;
            bth_log("D5 kws vad command=%u status=%u used=%lu len=%u\n", command, status_field,
                    (unsigned long)used, (unsigned)size);
        }
        return -EBADMSG;
    }

    unsigned flags = dsp_lock();
    int result = 0;
    if (auth_count == CHALLENGES) result = -EOVERFLOW;
    else challenges[(auth_head + auth_count++) % CHALLENGES] = (struct challenge){word(packet + BODY), boot_time_ms()};
    dsp_unlock(flags);
    return late ? 0 : result;
}

static int answer_challenges(void)
{
    for (unsigned i = 0; i < CHALLENGES; i++) {
        int fault = bth_link_error();
        if (fault) return fault;
        unsigned flags = dsp_lock();
        if (refused == AUTH_ADDRESS) auth_count = 0;
        if (!auth_count) {
            dsp_unlock(flags);
            break;
        }
        struct challenge challenge = challenges[auth_head];
        auth_head = (auth_head + 1) % CHALLENGES;
        auth_count--;
        dsp_unlock(flags);

        /* vadctrl handshake 0x105eb36c uses the same factory record as HiFi4. */
        uint8_t data[PACKET] = {2, [4] = DSP_ANSWER_BYTES}, address[6];
        int result = -ENODATA;
#if defined(DSP_HOST) || defined(BSP_BT)
        if (bt_factory_classic(address)) {
            dsp_licence_answer(data + BODY, challenge.value, address, dsp_memory(FACTORY_LICENCE));
            result = 0;
        }
#else
        (void)address;
#endif
        if (result) data[2] = -result;
        int sent = 0;
        bool late = boot_time_ms() - challenge.at >= AUTH_MS;
        /* The BTH library waits indefinitely. After refusal, still release
         * that wait if a valid challenge has already missed its deadline. */
        if (!late || phase == REFUSED) sent = vad_send(data);
        late = boot_time_ms() - challenge.at >= AUTH_MS;
        if (late) result = -ETIMEDOUT;
        if (sent) result = sent;
        bth_log("D5 kws auth answer len=%u errno=%d ms=%lu\n", DSP_ANSWER_BYTES, result,
                (unsigned long)(boot_time_ms() - challenge.at));
        if (sent && phase != REFUSED) return sent;
        if (result) {
            if (!closing && phase != REFUSED) {
                queue_refusal(late ? AUTH_LATE : AUTH_ADDRESS, result);
                break;
            }
            continue;
        }
        flags = dsp_lock();
        report.answers++;
        dsp_unlock(flags);
    }
    return 0;
}

void bth_kws_event(uint32_t value)
{
    unsigned flags = dsp_lock();
    if (closing || phase == REFUSED) {
        report.late++;
        dsp_unlock(flags);
        return;
    }
    unsigned index = 0;
    while (index < report.distinct && report.by_value[index].value != value) index++;
    if (index == EVENT_VALUES) report.other++;
    else {
        if (index == report.distinct) {
            report.by_value[index].value = value;
            report.distinct++;
        }
        report.by_value[index].count++;
    }
    report.events++;
    dsp_unlock(flags);
    /* smf_message_callback 0x108ad92c excludes 4 and 9 in English-only mode. */
    bth_log("D5 kws event=%lu ms=%lu english=%u kind=%s\n", (unsigned long)value,
            (unsigned long)boot_time_ms(), value != 4 && value != 9, value == 6 ? "touch" : "voice");
}

static int channel_for(const char *name)
{
    for (int i = 0; i < CHANNELS; i++) if (!strcmp(names[i], name)) return i;
    return -ENOENT;
}

static int receive(unsigned channel, const uint8_t *data, size_t size)
{
    if (!bth_link_live() || bth_link_error()) return 0;
    unsigned flags = dsp_lock();
    bool done = phase == REFUSED;
    bool late = closing || done;
    enum reason reason = refused;
    dsp_unlock(flags);
    if (late && (channel == VAD || done)) bth_kws_late();
    if (done && channel == MEDIA) return 0;
    int result = channel == VAD ? receive_vad(data, size, late, reason) : bth_smf_receive(data, size);
    if (result && !late) queue_refusal(PROTOCOL, result);
    return result;
}

#ifndef DSP_HOST
static int receive_rpmsg(struct rpmsg_endpoint *endpoint, void *data, size_t size, uint32_t src, void *priv)
{
    (void)src;
    (void)priv;
    receive(endpoint - endpoints, data, size);
    return 0;
}

static void unbind(struct rpmsg_endpoint *endpoint)
{
    (void)endpoint;
    if (bth_link_live()) bth_peer_error(-ENOLINK);
}

static int bind_media(void *arg, const char *name, uint32_t dest)
{
    return rpmsg_create_ept(&endpoints[MEDIA], arg, name, RPMSG_ADDR_ANY, dest, receive_rpmsg, unbind);
}

static int send_media(void *arg, const uint8_t *data, size_t size)
{
    (void)arg;
    static const unsigned channel = MEDIA;
    return send_packet((void *)&channel, data, size);
}

static bool match(struct rpmsg_device *dev, void *priv, const char *name, uint32_t dest)
{
    (void)priv;
    (void)dest;
    return !strcmp(rpmsg_get_cpuname(dev), "bth") && channel_for(name) >= 0;
}

static void announce(struct rpmsg_device *dev, void *priv, const char *name, uint32_t dest)
{
    (void)priv;
    if (!bth_link_live() || bth_link_error()) return;
    int channel = channel_for(name);
    if (channel < 0 || endpoints[channel].rdev) return;
    int result;
    if (channel == MEDIA) result = bth_smf_announce(name, dest, bind_media, send_media, dev);
    else {
        result = rpmsg_create_ept(&endpoints[VAD], dev, name, RPMSG_ADDR_ANY, dest, receive_rpmsg, unbind);
        unsigned flags = dsp_lock();
        vad_bound = !result;
        dsp_unlock(flags);
    }
    if (result) bth_peer_error(result);
}

static int listen(void)
{
    return rpmsg_register_callback(NULL, NULL, NULL, match, announce);
}

void bth_kws_unlisten(void)
{
    if (!listening) return;
    rpmsg_unregister_callback(NULL, NULL, NULL, match, announce);
    for (unsigned i = 0; i < CHANNELS; i++) if (endpoints[i].rdev) rpmsg_destroy_ept(&endpoints[i]);
    listening = false;
}
#else
static int bind_media(void *arg, const char *name, uint32_t dest)
{
    (void)arg;
    (void)name;
    (void)dest;
    return 0;
}

int bth_host_kws_announce(const char *name, uint32_t dest)
{
    static unsigned media = MEDIA;
    int channel = channel_for(name);
    if (channel == MEDIA) return bth_smf_announce(name, dest, bind_media, send_packet, &media);
    if (channel == VAD) vad_bound = true;
    return channel < 0 ? channel : 0;
}

int bth_host_kws_receive(unsigned channel, const uint8_t *data, size_t size)
{
    return receive(channel, data, size);
}

static int listen(void) { return bth_host_kws_listen(); }
#endif

int bth_kws_disarm(void)
{
    unsigned flags = dsp_lock();
    closing = true;
    dsp_unlock(flags);
    int result = 0;
    if (added) {
        uint32_t start = boot_time_ms();
        result = bth_smf_stop();
        while (!result && bth_smf_result() == 1 && boot_time_ms() - start < CLOSE_MS) {
            result = answer_challenges();
            if (!result) result = bth_smf_poll();
            if (!result && bth_smf_result() == 1) io_sleep_ms(5);
        }
        if (!result) result = bth_smf_result() == 1 || boot_time_ms() - start >= CLOSE_MS
                             ? -ETIMEDOUT : bth_smf_result();
        bth_log("D5 kws remove errno=%d\n", result);
        added = false;
    }
    if (enabled) {
        int vad = send_switch(2);
        int kws = send_switch(4);
        if (!result) result = vad ? vad : kws;
        enabled = false;
    }
    bth_smf_codec_release();
    bth_smf_finish();
    int fault = bth_link_error();
    if (refused) set_phase(REFUSED, pending.error);
    else if (phase == BINDING || phase == OPENING || phase == ARMED)
        set_phase(fault ? FAILED : CLOSED, fault);
    flags = dsp_lock();
    closing = false;
    if (result) report.close_error = result;
    dsp_unlock(flags);
    return result;
}

static int refuse_arm(enum reason reason, int error)
{
    unsigned flags = dsp_lock();
    refused = reason;
    pending = (struct refusal){reason, error};
    dsp_unlock(flags);
    bth_log("D5 kws arm refused reason=%s errno=%d ms=%lu\n", reasons[reason], error,
            (unsigned long)(boot_time_ms() - began));
    return bth_kws_disarm();
}

int bth_kws_service(void)
{
    int result;
    if (phase == IDLE) {
        began = boot_time_ms();
        set_phase(BINDING, 0);
        result = listen();
        if (result) return result;
        listening = true;
    }
    result = answer_challenges();
    if (result) return result;
    if (phase == REFUSED) return 0;

    unsigned flags = dsp_lock();
    struct refusal failure = pending;
    dsp_unlock(flags);
    if (failure.reason) return refuse_arm(failure.reason, failure.error);

    result = bth_smf_poll();
    int fault = bth_link_error();
    if (fault) return fault;
    if (result) {
        enum reason reason = PROTOCOL;
        if (bth_smf_codec_error()) reason = CODEC2_SERVICE;
        else if (result == -EINVAL) reason = CODEC2_CONFIG;
        else if (result == -ECANCELED) reason = ADD_REFUSED;
        else if (result == -EPIPE && phase == ARMED) reason = STREAM_ENDED;
        return refuse_arm(reason, result);
    }
    if (phase == BINDING) {
        flags = dsp_lock();
        bool ready = vad_bound && !bth_smf_bound();
        dsp_unlock(flags);
        if (boot_time_ms() - began >= BIND_MS) return refuse_arm(BIND_TIMEOUT, -ETIMEDOUT);
        if (!ready) return 0;

        /* 0x105e8b4a and 0x108ae3cc. Assistant selector 3 precedes Add. */
        result = send_switch(3);
        if (result) return result;
        enabled = true;
        add_at = boot_time_ms();
        result = bth_smf_start();
        if (result) return result;
        added = true;
        set_phase(OPENING, 0);
        bth_log("D5 kws add stream=18\n");
    } else if (phase == OPENING) {
        uint32_t elapsed = boot_time_ms() - add_at;
        if (elapsed >= OPEN_MS) return refuse_arm(ADD_TIMEOUT, -ETIMEDOUT);
        if (bth_smf_result() == 0 && bth_smf_codec_running() && report.answers) {
            set_phase(ARMED, 0);
            bth_log("D5 kws armed stream=18 ms=%lu\n", (unsigned long)elapsed);
        }
    }
    return 0;
}

int bth_kws_report(char *out, size_t size)
{
    unsigned flags = dsp_lock();
    struct kws_report s = report;
    dsp_unlock(flags);
    int used = snprintf(out, size, "{\"state\":\"%s\",\"reason\":\"%s\",\"error\":%d,\"close_error\":%d,"
                        "\"answers\":%u,\"events\":%u,\"other\":%u,\"late\":%u,\"counts\":[",
                        s.state, reasons[s.reason], s.error, s.close_error, s.answers, s.events, s.other, s.late);
    for (unsigned i = 0; i < s.distinct; i++) {
        if (used < 0 || (size_t)used >= size) return -ENOSPC;
        int n = snprintf(out + used, size - used, "%s[%lu,%lu]", i ? "," : "",
                         (unsigned long)s.by_value[i].value, (unsigned long)s.by_value[i].count);
        if (n < 0) return n;
        used += n;
    }
    if (used < 0 || (size_t)used >= size) return -ENOSPC;
    return used + snprintf(out + used, size - used, "]}");
}
#endif
