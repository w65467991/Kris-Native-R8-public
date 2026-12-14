/* The microphone stream for the phone: see audio_stream.h. */
#include "audio_stream.h"

#include <errno.h>
#include <string.h>

#include "audio.h"
#include "audio_opus.h"
#include "input.h"
#if BSP_DSP
#include "audio_dsp.h"
#endif

enum { SEQUENCES = 16384, LAG = 2000, COMMANDS = 8, RETRIES = 3 };
enum { OPENED = 1, REFUSED = 2, CLOSED = 3, OPTIONS = 4 };      /* events of RPL_MIC */
enum { RESULT_TAKEN = 0, RESULT_RUNNING = 5, RESULT_REFUSED = 6 };

/* ---- the request --------------------------------------------------------------------------------------------------- */

struct reader { const char *at, *end; };

static void space(struct reader *r)
{
    while (r->at < r->end && (*r->at == ' ' || *r->at == '\t' || *r->at == '\n' || *r->at == '\r'))
        r->at++;
}

static bool accept(struct reader *r, char c)
{
    space(r);
    if (r->at == r->end || *r->at != c)
        return false;
    r->at++;
    return true;
}

/* A string without its quotes; escapes stay as they are, none of our words has one. */
static bool string(struct reader *r, const char **text, size_t *size)
{
    if (!accept(r, '"'))
        return false;
    for (*text = r->at; r->at < r->end; r->at++) {
        if (*r->at == '\\')
            r->at += r->at + 1 < r->end;
        else if (*r->at == '"') {
            *size = (size_t)(r->at++ - *text);
            return true;
        }
    }
    return false;
}

struct value {
    enum { IS_NUMBER, IS_STRING, IS_TRUE, IS_OTHER } kind;
    long number;
    const char *text;
    size_t size;
};

static bool is(const char *text, size_t size, const char *word) { return size == strlen(word) && !memcmp(text, word, size); }

static bool value(struct reader *r, struct value *v)
{
    struct reader ahead = *r;
    memset(v, 0, sizeof *v);
    if (accept(&ahead, '"')) {
        v->kind = IS_STRING;
        return string(r, &v->text, &v->size);
    }
    if (accept(&ahead, '{') || (ahead = *r, accept(&ahead, '['))) {     /* not used: skip it */
        unsigned depth = 1;
        const char *text;
        size_t size;
        for (*r = ahead; depth && r->at < r->end;) {
            if (*r->at == '"') {
                if (!string(r, &text, &size))
                    return false;
                continue;
            }
            depth += *r->at == '{' || *r->at == '[';
            depth -= *r->at == '}' || *r->at == ']';
            r->at++;
        }
        v->kind = IS_OTHER;
        return !depth;
    }
    space(r);
    for (v->text = r->at; r->at < r->end && !strchr(",} \t\r\n", *r->at); r->at++) { }
    v->size = (size_t)(r->at - v->text);
    v->kind = is(v->text, v->size, "true") ? IS_TRUE : IS_OTHER;
    if (v->size && v->size < 10) {
        bool minus = *v->text == '-';
        size_t i = minus;
        for (; i < v->size && v->text[i] >= '0' && v->text[i] <= '9'; i++)
            v->number = v->number * 10 + v->text[i] - '0';
        if (i == v->size && i > minus) {
            v->kind = IS_NUMBER;
            v->number = minus ? -v->number : v->number;
        }
    }
    return v->size != 0;
}

bool audio_request_parse(const char *json, size_t size, struct audio_request *out)
{
    struct reader r = {json, json + size};
    struct value v;
    const char *key;
    size_t length;
    bool rate_bad = false, lag_bad = false, fast_bad = false;

    memset(out, 0, sizeof *out);
    out->rate = 2;
    out->lag = LAG;
    if (!accept(&r, '{'))
        return false;
    while (!accept(&r, '}')) {
        if (!string(&r, &key, &length) || !accept(&r, ':') || !value(&r, &v))
            return false;
        bool number = v.kind == IS_NUMBER;
        if (is(key, length, "rc") && number)
            out->rc = v.number == 1 || v.number == 2 ? (int)v.number : 0;
        else if (is(key, length, "flags"))
            out->flags = v.kind == IS_TRUE || (number && v.number);
        else if (is(key, length, "ch"))
            out->two = number && v.number == 2;
        else if (is(key, length, "pickup"))
            out->around = v.kind == IS_STRING && is(v.text, v.size, "around");
        else if (is(key, length, "rate")) {
            out->options |= 1;
            rate_bad = !number || v.number < 0 || v.number > 2;
            out->rate = rate_bad ? 0 : (uint8_t)v.number;
        } else if (is(key, length, "lag")) {
            out->options |= 2;
            lag_bad = !number || v.number < 100 || v.number > 2000;
            out->lag = lag_bad ? 0 : (uint16_t)v.number;
        } else if (is(key, length, "fast")) {
            out->options |= 4;
            fast_bad = !number || v.number < 0 || v.number > 2;
            out->fast = fast_bad ? 0 : (uint8_t)v.number;
        }
        if (!accept(&r, ',') && (r.at == r.end || *r.at != '}'))
            return false;
    }
    if (out->options)
        out->result = !out->two ? 4 : rate_bad ? 1 : lag_bad ? 2 : fast_bad ? 3 : 0;
    return out->rc != 0;
}

/* ---- the message --------------------------------------------------------------------------------------------------- */

static size_t put_number(uint8_t *out, uint8_t tag, uint32_t number)
{
    size_t n = 0;
    out[n++] = tag;
    for (; number > 127; number >>= 7)
        out[n++] = (uint8_t)(number | 128);
    out[n++] = (uint8_t)number;
    return n;
}

size_t audio_message(uint8_t *out, const uint8_t *packet, size_t size, bool tagged, uint32_t sequence, uint32_t mode)
{
    size_t n = put_number(out, 0x08, 1);
    n += put_number(out + n, 0x10, 59);
    n += put_number(out + n, 0x22, (uint32_t)size);
    memcpy(out + n, packet, size);
    n += size;
    if (tagged && sequence)             /* protobuf leaves a zero out */
        n += put_number(out + n, 0x28, sequence);
    if (tagged && mode)
        n += put_number(out + n, 0x30, mode);
    return n;
}

/* ---- the stream ---------------------------------------------------------------------------------------------------- */

static struct audio_stream_port port;

/* Filled by other threads, emptied by audio_stream_run(). rc 0 = reset. */
static struct audio_request commands[COMMANDS];
static volatile unsigned command_count;

static struct {
    struct audio_stream_status status;
    uint8_t fast_asked;                 /* the request's value, for the answers */
    bool fast_on;
    unsigned frames;                    /* 20 ms frames in a packet */
    unsigned filled;                    /* samples of one channel in `samples` */
    uint32_t sequence;
    uint8_t spoken;                     /* mode bits 0 and 1 of the packet being filled */
    uint32_t good;                      /* packets since the last restart */
    uint32_t waits;                     /* audio_status.waits when the last packet was made */
    unsigned retries;
} stream;
static int16_t samples[3 * AUDIO_OPUS_FRAME * 2];
#if BSP_DSP && !BSP_DSP_TRIAL
static struct audio_request deferred;
#endif

void audio_stream_init(const struct audio_stream_port *p) { port = *p; }

static void command(const struct audio_request *request)
{
    uint32_t state = io_irq_save();
    if (command_count == COMMANDS)      /* a phone that talks nonsense; what counts is its last word */
        command_count--;
    commands[command_count++] = *request;
    io_irq_restore(state);
    port.wake();
}

void audio_stream_request(const char *json, size_t size)
{
    struct audio_request request;
    if (audio_request_parse(json, size, &request))
        command(&request);
}

void audio_stream_reset(void) { command(&(struct audio_request){0}); }

static bool next_command(struct audio_request *out)
{
    uint32_t state = io_irq_save();
    bool there = command_count != 0;
    if (there) {
        *out = commands[0];
        command_count--;
        memmove(commands, commands + 1, sizeof *commands * command_count);
    }
    io_irq_restore(state);
    return there;
}

static bool folded(void) { return port.folded && port.folded(); }
static uint32_t now_us(void) { return port.now_us ? port.now_us() : 0; }

static void report(uint8_t event, const struct audio_request *asked, uint8_t result)
{
    const struct audio_stream_status *s = &stream.status;
    uint8_t m[15] = {0xb3, event, folded(), event == CLOSED /* it was recording */, (uint8_t)s->opens, (uint8_t)(s->opens >> 8), (uint8_t)s->refused,
                     (uint8_t)(s->refused >> 8), (uint8_t)s->folds, (uint8_t)(s->folds >> 8), 1};
    size_t size = 11;
    if (event == OPTIONS) {
        bool running = result == RESULT_TAKEN || result == RESULT_RUNNING;
        unsigned rate = asked->options & 1 ? asked->rate : 0, length = 20u * (rate + 1u);
        m[11] = result;                 /* refused: what was asked, 0 for what was not */
        m[12] = (uint8_t)(running ? s->rate : rate);
        m[13] = (uint8_t)(running ? s->bound : asked->options & 2 ? (asked->lag + length - 1) / length : 0);
        m[14] = running ? stream.fast_asked : asked->fast;
        size = 15;
    }
    port.reply(m, size);
}

static void set_fast(bool on)
{
    if (on != stream.fast_on && port.fast)
        port.fast(on);
    stream.fast_on = on;
}

static void close_stream(void)
{
    if (!stream.status.open)
        return;
    audio_stop();
    stream.status.open = false;
    set_fast(false);
    port.forget();
}

static void open_stream(const struct audio_request *r)
{
    struct audio_stream_status *s = &stream.status;
    unsigned length = 20u * (r->two ? r->rate + 1u : 3u);

    if (r->result) {
        s->bad |= !s->open;
        report(OPTIONS, r, r->result);
        return;
    }
    if (s->open) {                      /* the kind stays; only where to listen can change */
        if (r->two && s->channels == 2) {
            s->pickup = r->around ? AUDIO_AROUND : AUDIO_AHEAD;
            audio_set_pickup(s->pickup);
        }
        if (r->options)
            report(OPTIONS, r, RESULT_RUNNING);
        return;
    }
    if (folded()) {
        s->refused++;
        report(REFUSED, r, 0);
    } else {
        enum audio_pickup pickup = r->two && r->around ? AUDIO_AROUND : AUDIO_AHEAD;
#if BSP_DSP && !BSP_DSP_TRIAL
        if (!audio_dsp_ready()) {
            deferred = *r;
            return;
        }
#endif
#if BSP_DSP
        struct audio_status backend;
#if BSP_DSP_TRIAL
        audio_dsp_serve_rate(r->two ? r->rate : 0);
#endif
        int error = audio_start_opus(r->two ? AUDIO_BOTH : AUDIO_ARRAY, pickup);
        audio_status(&backend);
        bool dsp = !error && backend.dsp;
#if !BSP_DSP_TRIAL
        if (dsp && r->two) length = 20;       /* the stock stereo encoder produces 20 ms packets */
#endif
#else
        int error = audio_start(r->two ? AUDIO_BOTH : AUDIO_ARRAY, pickup);
#endif
        if (!error) {
#if BSP_DSP
            if (!dsp)
#endif
            audio_opus_start(r->two ? 2 : 1);
            *s = (struct audio_stream_status){
                .open = true, .flags = r->flags, .fast = r->fast != 0, .channels = r->two ? 2 : 1, .pickup = pickup,
#if BSP_DSP
                .dsp = dsp,
#endif
                .rate = (uint8_t)(length / 20 - 1), .bound = (uint8_t)((r->lag + length - 1) / length),
                .options = r->options, .bad = s->bad,
                .opens = (uint16_t)(s->opens + 1), .refused = s->refused, .folds = s->folds};
            stream.fast_asked = r->fast;
            stream.frames = length / 20;
            stream.filled = stream.sequence = stream.good = stream.retries = stream.spoken = 0;
            stream.waits = 0;
            report(OPENED, r, 0);
            if (r->options)
                report(OPTIONS, r, RESULT_TAKEN);
            return;
        }
        io_log("audio: no stream, error %d\n", error);
    }
    if (r->options)
        report(OPTIONS, r, RESULT_REFUSED);
}

static void send_packet(void)
{
    struct audio_stream_status *s = &stream.status;
    uint8_t packet[AUDIO_OPUS_PACKET], message[AUDIO_MESSAGE_MAX];
    uint32_t began = now_us(), thousandths;
    int size = audio_opus_packet(samples, (int)stream.frames, packet, sizeof packet);
    uint32_t mode = (s->flags ? 4u | stream.spoken : 0) | (s->channels == 2 ? 8u | (s->pickup == AUDIO_AROUND ? 2u : 1u) << 4 : 0);

    thousandths = (now_us() - began) / (20 * stream.frames);
    s->load = s->packets ? (s->load * 7 + thousandths) / 8 : thousandths;
    s->load_max = thousandths > s->load_max ? thousandths : s->load_max;
    stream.filled = 0;
    stream.spoken = 0;
    if (size > 0) {
        size_t length = audio_message(message, packet, (size_t)size, s->flags || s->channels == 2, stream.sequence, mode);
        int dropped = port.sound(message, length, s->bound);
        s->dropped += dropped > 0 ? (uint32_t)dropped : dropped < 0;
    }
    stream.sequence = (stream.sequence + 1) % SEQUENCES;
    s->packets++;
    if (++stream.good == 200)           /* the last restart helped */
        stream.retries = 0;
    if (s->fast)
        set_fast(true);
}

#if BSP_DSP
static void listen_dsp(void)
{
    struct audio_stream_status *s = &stream.status;
    uint8_t packet[AUDIO_DSP_OPUS_BYTES], message[AUDIO_MESSAGE_MAX];
    int result = audio_read_opus(packet);
    if (result == -ENOTSUP) {
        audio_opus_start(s->channels);
        s->dsp = false;
        s->restarts++;
        return;
    }
    if (result == -EAGAIN) {
        io_sleep_ms(5);
        return;
    }
    if (result) {
        close_stream();
        report(CLOSED, NULL, 0);
        return;
    }
    bool two = s->channels == 2;
    uint32_t mode = two ? 8u | (s->pickup == AUDIO_AROUND ? 2u : 1u) << 4 : 0;
    size_t size = audio_message(message, packet, sizeof packet, s->flags || two, stream.sequence, mode);
    int dropped = port.sound(message, size, s->bound);
    s->dropped += dropped > 0 ? (uint32_t)dropped : dropped < 0;
    stream.sequence = (stream.sequence + 1) % SEQUENCES;
    s->packets++;
    if (s->fast)
        set_fast(true);
    io_sleep_ms(1);                    /* A queued DSP burst still leaves a scheduling point. */
}
#endif

static void listen(void)
{
    struct audio_stream_status *s = &stream.status;
    struct audio_status voice;
    int error;

    if (folded()) {
        s->folds++;
        close_stream();
        report(CLOSED, NULL, 0);
        return;
    }
#if BSP_DSP
    if (s->dsp) {
        listen_dsp();
        return;
    }
#endif
    error = audio_read(&samples[stream.filled * s->channels], 20);
    if (error == -ETIMEDOUT)
        return;
    if (error) {                        /* they are off now: once more from the start, the numbers go on. A wrong pace: that was tried */
        audio_status(&voice);
        while (voice.error != AUDIO_WRONG_PACE && stream.retries++ < RETRIES)
            if (!audio_start(s->channels == 2 ? AUDIO_BOTH : AUDIO_ARRAY, s->pickup)) {
                s->restarts++;
                stream.good = 0;
                return;
            }
        io_log("audio: the microphones stay dead, stream closed\n");
        close_stream();
        return;
    }
    audio_status(&voice);
    stream.spoken |= (uint8_t)(voice.wearer | (voice.wearer || voice.someone) << 1);
    stream.filled += AUDIO_FRAME;
    if (stream.filled < stream.frames * AUDIO_OPUS_FRAME)
        return;
    send_packet();
    if (voice.waits == stream.waits) {  /* behind for a whole packet. This thread goes before the link: without a pause nobody could
                                           even close the stream. What is too much is lost in the ring and counted there */
        s->late++;
        io_sleep_ms(20 * stream.frames / 6);
    }
    stream.waits = voice.waits;
}

bool audio_stream_run(void)
{
    struct audio_request r;
    if (next_command(&r)) {
#if BSP_DSP && !BSP_DSP_TRIAL
        deferred.rc = 0;                /* a new open, close or disconnect replaces the waiting request */
#endif
        if (r.rc == 1)
            open_stream(&r);
        else
            close_stream();
        return true;
    }
#if BSP_DSP && !BSP_DSP_TRIAL
    if (deferred.rc) {
        if (audio_dsp_ready()) {
            r = deferred;
            deferred.rc = 0;
            open_stream(&r);
        } else {
            io_sleep_ms(5);
        }
        return true;
    }
#endif
    if (stream.status.open)
        listen();
    return stream.status.open || command_count;
}

void audio_stream_status(struct audio_stream_status *out) { *out = stream.status; }
