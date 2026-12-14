/* The three product endpoints from stock study Part 9 §3, 1.0.4.12. */
#if BSP_BTH
#include <errno.h>
#include <string.h>

#ifndef DSP_HOST
#include <nuttx/rpmsg/rpmsg.h>
#endif

#include "board.h"
#include "boot.h"
#include "bth.h"
#include "dsp_port.h"
#include "input.h"

enum { NECK, HALL, SENSOR, ENDPOINTS };
enum { NECK_START_MS = 5000, SENSOR_BYTES = 0x88, HALL_BYTES = 16, HEADER = 8, CALIBRATION = 6 };
static const char *const names[ENDPOINTS] = {
    "NECK_MONITOR_RPMSG_EPT_NAME", "\"rayneo-rpmsg-ept\"", "\"rn-sns-ap2bth-ept\""
};

static struct bth_endpoint_status stats;
static bool bound[ENDPOINTS], started, ack, queried, hall_pending;
static uint32_t neck_at;

#ifdef DSP_HOST
int bth_host_send(unsigned channel, const uint8_t *data, size_t size);
#else
static struct rpmsg_endpoint endpoints[ENDPOINTS];
static bool listening;
#endif

static uint32_t word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint16_t half(const uint8_t *p) { return p[0] | (uint16_t)p[1] << 8; }

static int send(unsigned channel, const uint8_t *data, size_t size)
{
#ifdef DSP_HOST
    int result = bth_host_send(channel, data, size);
#else
    int result = rpmsg_trysend(&endpoints[channel], data, size);
#endif
    if (result != (int)size) return result < 0 ? result : -EIO;
    return 0;
}

/* Stock neck_posture_manager_ap_init (0x106b0c48, study Part 9C): command 0x20 carries roll, pitch, yaw and three gyro
 * biases as six little-endian f32 at +8, used = 0x18, and goes out at every bind, defaults included. On the wire the
 * endpoint sends 8 + used bytes (0x106af534). The values come from the board, which reads the AP's factory data.
 */
static int send_calibration(void)
{
    float values[CALIBRATION];
    bool factory = board_neck_calibration(values);
    uint8_t message[HEADER + 4 * CALIBRATION] = {0x20, [4] = 4 * CALIBRATION};
    uint32_t bits[CALIBRATION];
    memcpy(bits, values, sizeof bits);
    for (unsigned i = 0; i < CALIBRATION; i++)
        for (unsigned byte = 0; byte < 4; byte++) message[HEADER + 4 * i + byte] = (uint8_t)(bits[i] >> (8 * byte));
    int result = send(NECK, message, sizeof message);
    bth_log("D5 neck calibration len=%u source=%s errno=%d mdeg=%ld/%ld/%ld bits=%08lx/%08lx/%08lx/%08lx/%08lx/%08lx\n",
            (unsigned)sizeof message, factory ? "factory" : "default", result,
            (long)(values[0] * 1000.0f), (long)(values[1] * 1000.0f), (long)(values[2] * 1000.0f),
            (unsigned long)bits[0], (unsigned long)bits[1], (unsigned long)bits[2],
            (unsigned long)bits[3], (unsigned long)bits[4], (unsigned long)bits[5]);
    return result;
}

static int32_t angle(const uint8_t *bytes)
{
    uint32_t bits = word(bytes);
    float degrees;
    memcpy(&degrees, &bits, sizeof degrees);
    return degrees >= -3600.0f && degrees <= 3600.0f ? (int32_t)(degrees * 1000.0f) : INT32_MIN;
}

static int receive_packet(unsigned channel, const uint8_t *data, size_t size)
{
    if (!bth_link_live() || bth_link_error()) return 0;
    unsigned flags = dsp_lock();
    int result = 0;
    if (channel == HALL) {
        if (size != HALL_BYTES) result = -EBADMSG;
        else if (word(data + 4) == 4) {
            stats.hall++;
            hall_pending = true;
        }
    } else if (size < HEADER || word(data + 4) > size - HEADER) {
        result = -EBADMSG;
    } else if (channel == SENSOR && half(data) == 0x15 && queried) {
        uint32_t type = size == SENSOR_BYTES && word(data + 4) == 4 ? word(data + 8) : 0;
        unsigned status = half(data + 2);
        if (status || type < 1 || type > 3) result = -EBADMSG;
        else stats.sensor = type;
        bth_log("D5 sensor len=%u status=%u type=%lu\n", (unsigned)size, status, (unsigned long)type);
    } else if (channel == NECK && half(data) == 1 && started && !ack) {
        unsigned status = half(data + 2);
        uint32_t elapsed = boot_time_ms() - neck_at;
        result = elapsed >= NECK_START_MS ? -ETIMEDOUT :
                 size != HEADER || word(data + 4) ? -EBADMSG : status ? -ECANCELED : 0;
        ack = !result;
        bth_log("D5 neck start-ack len=%u status=%u errno=%d ms=%lu\n",
                (unsigned)size, status, result, (unsigned long)elapsed);
    } else if (channel == NECK && half(data) == 0x21) {
        /* The core's answer to command 0x20. The stock goes on to Start without it (0x106b1080), so it is recorded only. */
        bth_log("D5 neck calibration answer len=%u status=%u\n", (unsigned)size, half(data + 2));
    } else if (channel == NECK && (half(data) == 0x17 || half(data) == 0x18) && ack) {
        if (size != HEADER + 24 || word(data + 4) != 24) result = -EBADMSG;
        else {
            bool up = half(data) == 0x17;
            uint64_t time = (uint64_t)word(data + 12) << 32 | word(data + 8);
            int32_t a = angle(data + 16), b = angle(data + 20);
            if (up) stats.up++;
            else stats.down++;
            dsp_unlock(flags);
            /* Outside the lock: the post wakes the UI thread, which is above rptun's worker. A task switch inside
             * the critical section would open it to the lock's other users (review N2). */
            input_head_event(up);
            bth_log("D5 head up=%u us=%llu mdeg=%ld/%ld\n", up, (unsigned long long)time, (long)a, (long)b);
            return 0;
        }
    }
    dsp_unlock(flags);
    if (result) bth_peer_error(result);
    return result;
}

void bth_endpoints_tick(void)
{
    if (!bth_link_live() || bth_link_error()) return;
    unsigned flags = dsp_lock();
    bool neck = bound[NECK] && !started, sensor = bound[SENSOR] && !queried;
    bool hall = bound[HALL] && hall_pending;
    bool expired = started && !ack && boot_time_ms() - neck_at >= NECK_START_MS;
    if (neck) {
        started = true;
        neck_at = boot_time_ms();
    }
    if (sensor) queried = true;
    dsp_unlock(flags);

    int result = 0;
    if (neck) {
        /* Calibration first, then Start at once, as the stock does: the 5 s limit is for the Start's ack alone. */
        result = send_calibration();
        if (!result) {
            const uint8_t start[HEADER] = {0};
            result = send(NECK, start, sizeof start);
            bth_log("D5 neck start len=%u errno=%d\n", (unsigned)sizeof start, result);
        }
    }
    if (!result && sensor) {
        const uint8_t query[SENSOR_BYTES] = {0x14};
        result = send(SENSOR, query, sizeof query);
        bth_log("D5 sensor query len=%u errno=%d\n", (unsigned)sizeof query, result);
    }
    if (!result && hall) {
        struct input_status input;
        input_status(&input);
        if (input.folded) {
            /* rayneo_rpmsg responds when folded. If the query arrived open,
             * the stock also sends cmd 3 on the subsequent sleep transition.
             */
            const uint8_t reply[HALL_BYTES] = {[4] = 3};
            flags = dsp_lock();
            hall_pending = false;
            dsp_unlock(flags);
            result = send(HALL, reply, sizeof reply);
            flags = dsp_lock();
            if (!result) stats.hall_replied++;
            dsp_unlock(flags);
            bth_log("D5 hall reply len=%u errno=%d\n", (unsigned)sizeof reply, result);
        }
    }
    if (!result && expired) {
        bth_log("D5 neck ack timeout ms=%u\n", NECK_START_MS);
        result = -ETIMEDOUT;
    }
    if (result) bth_peer_error(result);
}

bool bth_endpoints_ready(void)
{
    unsigned flags = dsp_lock();
    bool ready = ack && bound[HALL] && stats.sensor;
    dsp_unlock(flags);
    return ready;
}

struct bth_endpoint_status bth_endpoints_status(void)
{
    unsigned flags = dsp_lock();
    struct bth_endpoint_status status = stats;
    dsp_unlock(flags);
    return status;
}

static int channel_for(const char *name)
{
    for (int i = 0; i < ENDPOINTS; i++)
        if (!strcmp(name, names[i])) return i;
    return -1;
}

#ifndef DSP_HOST
static int receive(struct rpmsg_endpoint *endpoint, void *data, size_t size, uint32_t src, void *priv)
{
    (void)src;
    (void)priv;
    receive_packet(endpoint - endpoints, data, size);
    return 0;
}

static void unbind(struct rpmsg_endpoint *endpoint)
{
    (void)endpoint;
    if (bth_link_live()) bth_peer_error(-ENOLINK);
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
    int channel = channel_for(name);
    if (channel < 0 || !bth_link_live() || bth_link_error() || bound[channel]) return;
    int result = rpmsg_create_ept(&endpoints[channel], dev, name, RPMSG_ADDR_ANY, dest, receive, unbind);
    unsigned flags = dsp_lock();
    bound[channel] = !result;
    dsp_unlock(flags);
    bth_log("D5 endpoint channel=%d errno=%d\n", channel, result);
    if (result) bth_peer_error(result);
}

int bth_endpoints_listen(void)
{
    int result = rpmsg_register_callback(NULL, NULL, NULL, match, announce);
    listening = !result;
    return result;
}

void bth_endpoints_unlisten(void)
{
    if (listening) rpmsg_unregister_callback(NULL, NULL, NULL, match, announce);
    listening = false;
    for (unsigned i = 0; i < ENDPOINTS; i++)
        if (endpoints[i].rdev) rpmsg_destroy_ept(&endpoints[i]);
}
#else
int bth_host_announce(const char *name)
{
    int channel = channel_for(name);
    if (channel >= 0 && bth_link_live()) bound[channel] = true;
    else channel = -ENOENT;
    return channel;
}

int bth_host_receive(unsigned channel, const uint8_t *data, size_t size)
{
    return receive_packet(channel, data, size);
}
#endif
#endif
