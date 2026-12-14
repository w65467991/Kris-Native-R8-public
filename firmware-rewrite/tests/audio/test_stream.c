/* audio_stream.c with the real encoder, a microphone made of numbers and a link that can be slow.
 * test_stream DIRECTORY also writes what was sent and what was heard, for app.swift. */
#include "../../bsp/audio_stream.c"

#include <math.h>

#include "check.h"

int checks;

/* ---- the microphones --------------------------------------------------------------------------------------------- */

static struct { int source, pickup, starts, stops, fail_starts, fail_reads, late; uint32_t waits; bool on, wearer, someone, slow, wrong_pace; } mic;
static uint32_t now_ms;
static FILE *heard;                     /* two channels always: bone, array */

static int16_t sound(unsigned channel, uint32_t n)      /* syllables of a few tones, other ones in each channel */
{
    static const double hz[2][3] = {{210, 640, 1500}, {330, 1010, 2600}};
    double t = n / 16000.0, syllable = fmax(0, sin(2 * M_PI * (channel ? 1.7 : 2.3) * t)), x = 0;
    for (unsigned i = 0; i < 3; i++)
        x += sin(2 * M_PI * hz[channel][i] * t + i);
    return (int16_t)lrint(3000 * syllable * x);
}

static uint32_t sample_count;
int audio_start(enum audio_source source, enum audio_pickup pickup)
{
    CHECK(!mic.on);
    if (mic.fail_starts) {
        mic.fail_starts--;
        return -EIO;
    }
    mic.on = true, mic.source = source, mic.pickup = pickup, mic.starts++;
    return 0;
}

static void link_step(void);
int audio_read(int16_t *samples, int timeout_ms)
{
    CHECK(mic.on && timeout_ms > 0 && timeout_ms <= 20);
    if (mic.late) {
        mic.late--;
        now_ms += (uint32_t)timeout_ms;
        return -ETIMEDOUT;
    }
    if (mic.fail_reads) {
        mic.fail_reads--;
        mic.on = false;
        return -EIO;
    }
    for (unsigned i = 0; i < AUDIO_FRAME; i++, sample_count++) {
        int16_t pair[2] = {sound(0, sample_count), sound(1, sample_count)};
        if (mic.source & AUDIO_BONE)
            *samples++ = pair[0];
        if (mic.source & AUDIO_ARRAY)
            *samples++ = pair[1];
        if (heard)
            fwrite(pair, 2, 2, heard);
    }
    now_ms += 10;
    mic.waits += !mic.slow;
    link_step();
    return 0;
}
void audio_set_pickup(enum audio_pickup pickup) { mic.pickup = pickup; }
void audio_stop(void) { mic.stops += mic.on; mic.on = false; }
void audio_status(struct audio_status *out) { *out = (struct audio_status){.running = mic.on, .error = mic.on ? AUDIO_OK : mic.wrong_pace ? AUDIO_WRONG_PACE : AUDIO_STALLED, .waits = mic.waits, .wearer = mic.wearer, .someone = mic.someone}; }
uint32_t io_irq_save(void) { return 0; }
void io_irq_restore(uint32_t state) { (void)state; }
void io_log(const char *format, ...) { (void)format; }
static uint32_t slept_ms;
void io_sleep_ms(uint32_t ms) { slept_ms += ms; now_ms += ms; }

/* ---- the link: rayneo_ble_send_sound's contract -------------------------------------------------------------------- */

struct message { uint8_t data[AUDIO_MESSAGE_MAX]; size_t size; uint32_t ms; };
static struct message waiting[200], sent[40000];
static unsigned waiting_count, most_waiting, sent_count, forgotten, wakes, link_per_second = 1000, link_credit;
static uint8_t answers_log[8][16];
static size_t answer_sizes[8];
static unsigned answer_count;
static bool is_folded, gone;
static int fast_state = -1;

static int send_sound(const uint8_t *message, size_t size, unsigned bound)
{
    int dropped = 0;
    if (gone)
        return -ENOTCONN;
    CHECK(size <= AUDIO_MESSAGE_MAX && bound >= 1 && bound <= 100);
    while (waiting_count >= bound) {
        memmove(waiting, waiting + 1, sizeof *waiting * --waiting_count);
        dropped++;
    }
    memcpy(waiting[waiting_count].data, message, size);
    waiting[waiting_count].ms = now_ms;
    waiting[waiting_count++].size = size;
    most_waiting = waiting_count > most_waiting ? waiting_count : most_waiting;
    return dropped;
}
static void link_step(void)             /* 10 ms */
{
    for (link_credit += link_per_second; link_credit >= 100 && waiting_count; link_credit -= 100) {
        CHECK(sent_count < 40000);
        sent[sent_count] = waiting[0];
        sent[sent_count++].ms = now_ms - waiting[0].ms;         /* how long it waited */
        memmove(waiting, waiting + 1, sizeof *waiting * --waiting_count);
    }
    link_credit = link_credit > 100 ? 100 : link_credit;
}
static void forget(void) { waiting_count = 0; forgotten++; }
static void reply(const uint8_t *message, size_t size)
{
    CHECK(answer_count < 8 && size <= 16);
    memcpy(answers_log[answer_count], message, size);
    answer_sizes[answer_count++] = size;
}
static void set_fast_link(bool on) { fast_state = on; }
static bool ask_folded(void) { return is_folded; }
static void wake(void) { wakes++; }
static uint32_t clock_us(void) { return now_ms * 1000; }

static void ask(const char *json) { audio_stream_request(json, strlen(json)); }
static void run(unsigned ms)
{
    for (uint32_t end = now_ms + ms; now_ms < end && audio_stream_run();) { }
}
static void fresh(void) { sent_count = answer_count = most_waiting = waiting_count = forgotten = 0; }
static struct audio_stream_status status(void) { struct audio_stream_status s; audio_stream_status(&s); return s; }

/* An answer of business 0xF0: event, recording (1 only when the fold closed it, as firmware 107), opens, refused, folds and, when `options` is not NULL, its last four bytes. */
static void expect(unsigned n, int event, int recording, const char *options)
{
    const uint8_t *m = answers_log[n];
    struct audio_stream_status s = status();
    CHECK(n < answer_count);
    CHECK_IS(answer_sizes[n], options ? 15 : 11);
    CHECK_IS(m[0], 0xb3);
    CHECK_IS(m[1], event);
    CHECK_IS(m[2], is_folded);
    CHECK_IS(m[3], recording);
    CHECK_IS(m[4] | m[5] << 8, s.opens);
    CHECK_IS(m[6] | m[7] << 8, s.refused);
    CHECK_IS(m[8] | m[9] << 8, s.folds);
    CHECK_IS(m[10], 1);
    if (options)
        CHECK(!memcmp(m + 11, options, 4));
}

/* A type 59 message taken apart by hand. */
static void take_apart(const struct message *m, const uint8_t **packet, size_t *size, int *sequence, int *mode)
{
    const uint8_t *p = m->data, *end = p + m->size;
    CHECK(!memcmp(p, "\x08\x01\x10\x3b\x22", 5));
    p += 5;
    *size = *p & 127;
    if (*p++ & 128)
        *size |= (size_t)*p++ << 7;
    *packet = p;
    p += *size;
    *sequence = *mode = -1;
    if (p < end && *p == 0x28) {
        p++;
        *sequence = *p & 127;
        if (*p++ & 128)
            *sequence |= *p++ << 7;
        CHECK(*sequence);
    }
    if (p < end && *p == 0x30) {
        *mode = p[1], p += 2;
        CHECK(*mode > 0 && *mode < 128);
    }
    CHECK(p == end);
}

/* ---- tests ------------------------------------------------------------------------------------------------------- */

static const char *directory;           /* for app.swift: NAME.heard, NAME.messages */

static FILE *file(const char *name, const char *kind)
{
    char path[400];
    snprintf(path, sizeof path, "%s/%s.%s", directory, name, kind);
    FILE *out = fopen(path, "wb");
    CHECK(out);
    return out;
}

static void keep(const char *name)
{
    if (!directory)
        return;
    FILE *out = file(name, "messages");
    for (unsigned i = 0; i < sent_count; i++) {
        fputc((int)(sent[i].size & 255), out), fputc((int)(sent[i].size >> 8), out);
        fwrite(sent[i].data, 1, sent[i].size, out);
    }
    fclose(out);
    fclose(heard), heard = NULL;
}

static void test_parser(void)
{
    static const struct { const char *json; bool good; struct audio_request r; } cases[] = {
        {"{\"rc\":1}", true, {.rc = 1, .rate = 2, .lag = 2000}},
        {" { \"rc\" : 2 } ", true, {.rc = 2, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"flags\":1}", true, {.rc = 1, .flags = true, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"flags\":true}", true, {.rc = 1, .flags = true, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"flags\":0}", true, {.rc = 1, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"flags\":\"1\"}", true, {.rc = 1, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"ch\":2,\"pickup\":\"around\"}", true, {.rc = 1, .two = true, .around = true, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"ch\":2,\"pickup\":\"ahead\",\"flags\":1,\"fast\":1,\"lag\":500,\"rate\":0}", true,
         {.rc = 1, .two = true, .flags = true, .options = 7, .fast = 1, .lag = 500, .rate = 0}},
        {"{\"rc\":1,\"ch\":2,\"pickup\":\"sideways\"}", true, {.rc = 1, .two = true, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"ch\":3,\"pickup\":\"around\"}", true, {.rc = 1, .around = true, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"ch\":\"2\"}", true, {.rc = 1, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"rate\":1}", true, {.rc = 1, .options = 1, .result = 4, .rate = 1, .lag = 2000}},
        {"{\"rc\":1,\"ch\":2,\"rate\":3}", true, {.rc = 1, .two = true, .options = 1, .result = 1, .lag = 2000}},
        {"{\"rc\":1,\"ch\":2,\"rate\":\"1\"}", true, {.rc = 1, .two = true, .options = 1, .result = 1, .lag = 2000}},
        {"{\"rc\":1,\"ch\":2,\"rate\":1.5}", true, {.rc = 1, .two = true, .options = 1, .result = 1, .lag = 2000}},
        {"{\"rc\":1,\"ch\":2,\"lag\":99}", true, {.rc = 1, .two = true, .options = 2, .result = 2, .rate = 2}},
        {"{\"rc\":1,\"ch\":2,\"lag\":2001}", true, {.rc = 1, .two = true, .options = 2, .result = 2, .rate = 2}},
        {"{\"rc\":1,\"ch\":2,\"lag\":-100}", true, {.rc = 1, .two = true, .options = 2, .result = 2, .rate = 2}},
        {"{\"rc\":1,\"ch\":2,\"lag\":99999999999999}", true, {.rc = 1, .two = true, .options = 2, .result = 2, .rate = 2}},
        {"{\"rc\":1,\"ch\":2,\"fast\":3}", true, {.rc = 1, .two = true, .options = 4, .result = 3, .rate = 2, .lag = 2000}},
        {"{\"rc\":1,\"x\":{\"rc\":[2,\"}\"]},\"y\":[{}],\"z\":null,\"ch\":2}", true, {.rc = 1, .two = true, .rate = 2, .lag = 2000}},
        {"{\"say \\\"rc\\\"\":2,\"rc\":1}", true, {.rc = 1, .rate = 2, .lag = 2000}},
        {"{\"rc\":3}", false, {0}}, {"{\"rc\":\"1\"}", false, {0}}, {"{}", false, {0}}, {"", false, {0}}, {"{", false, {0}}, {"[1]", false, {0}},
        {"{\"rc\":1", false, {0}}, {"{\"rc\":1 \"ch\":2}", false, {0}}, {"{\"rc\"}", false, {0}}, {"{\"rc\":}", false, {0}}, {"{\"rc", false, {0}},
        {"{\"rc\":1,\"x\":{", false, {0}}, {"null", false, {0}},
    };
    struct audio_request r;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        const struct audio_request *w = &cases[i].r;
        size_t size = strlen(cases[i].json);
        char *exact = malloc(size + !size);             /* no byte behind it, so that reading too far is noticed */
        memcpy(exact, cases[i].json, size);
        bool good = audio_request_parse(exact, size, &r);
        free(exact);
        if (good != cases[i].good || (good && (r.rc != w->rc || r.flags != w->flags || r.two != w->two || r.around != w->around ||
            r.options != w->options || r.result != w->result || r.rate != w->rate || r.lag != w->lag || r.fast != w->fast))) {
            fprintf(stderr, "parser: %s\n", cases[i].json);
            exit(1);
        }
        checks++;
    }
    uint32_t seed = 7;
    for (unsigned n = 0; n < 200000; n++) {             /* nonsense */
        const char *start = cases[n % (sizeof cases / sizeof *cases)].json;
        size_t size = strlen(start);
        char *text = malloc(size + 1);
        memcpy(text, start, size);
        for (unsigned k = 0; k < 3 && size; k++) {
            seed = seed * 1664525u + 1013904223u;
            text[(seed >> 8) % size] = "{}[]\":,\\ 129etru\0\xff"[seed >> 27 & 15];
        }
        audio_request_parse(text, size, &r);
        free(text);
    }
}

static void test_mono(void)
{
    const uint8_t *packet;
    size_t size;
    int sequence, mode;
    fresh();
    if (directory)
        heard = file("one-60", "heard");
    ask("{\"rc\":1}");
    run(6000);
    keep("one-60");
    expect(0, OPENED, 0, NULL);
    CHECK_IS(answer_count, 1);
    CHECK_IS(mic.source, AUDIO_ARRAY);
    CHECK_IS(mic.pickup, AUDIO_AHEAD);
    CHECK_IN(sent_count, 99, 100);                      /* 60 ms each */
    for (unsigned i = 0; i < sent_count; i++) {
        take_apart(&sent[i], &packet, &size, &sequence, &mode);
        CHECK(sequence == -1 && mode == -1);
        CHECK(size <= 240 && size > 230);
        CHECK_IS(packet[0], 23 << 3 | 0 << 2 | 3);      /* wideband, 20 ms, one channel, several frames */
        CHECK_IS(packet[1], 3);
    }
    CHECK(mic.on);
    ask("{\"rc\":2}");
    run(10);
    CHECK(!mic.on && !status().open && forgotten == 1);
    CHECK(!audio_stream_run());

    fresh();                                            /* with the two fields */
    mic.wearer = true;
    ask("{\"rc\":1,\"flags\":1}");
    run(1000);
    mic.wearer = false, mic.someone = true;
    run(1020);
    mic.someone = false;
    run(1000);
    for (unsigned i = 0; i < sent_count; i++) {
        take_apart(&sent[i], &packet, &size, &sequence, &mode);
        CHECK_IS(sequence, i ? (int)i : -1);
        CHECK(mode == (i < 16 ? 7 : i == 16 ? 7 : i < 33 ? 6 : i == 33 ? mode : 4));
    }
    ask("{\"rc\":2}");
    run(10);
}

static void test_two(void)
{
    static const char *const pickups[] = {"ahead", "around"};
    for (int rate = 0; rate < 3; rate++)
        for (int around = 0; around < 2; around++) {
            const uint8_t *packet;
            size_t size;
            int sequence, mode, ms = 20 * (rate + 1);
            char json[120], name[20];
            fresh();
            snprintf(name, sizeof name, "two-%d", ms);
            if (directory && !around)
                heard = file(name, "heard");
            snprintf(json, sizeof json, "{\"rc\":1,\"ch\":2,\"pickup\":\"%s\"%s,\"lag\":500,\"rate\":%d}", pickups[around], around ? ",\"flags\":1" : "", rate);
            ask(json);
            run(6000);
            expect(0, OPENED, 0, NULL);
            char wanted[4] = {RESULT_TAKEN, (char)rate, (char)((int[]){25, 13, 9})[rate], 0};
            expect(1, OPTIONS, 0, wanted);
            CHECK_IS(answer_count, 2);
            CHECK_IS(mic.source, AUDIO_BOTH);
            CHECK_IS(mic.pickup, around);
            CHECK_IN(sent_count, 6000 / ms - 1, 6000 / ms);
            for (unsigned i = 0; i < sent_count; i++) {
                take_apart(&sent[i], &packet, &size, &sequence, &mode);
                CHECK_IS(sequence, i ? (int)i : -1);
                CHECK_IS(mode, 8 | (around ? 2 << 4 | 4 : 1 << 4));
                CHECK(size <= 240 && size > 230);
                CHECK_IS(packet[0], 23 << 3 | 1 << 2 | (rate == 2 ? 3 : rate));
            }
            if (!around)
                keep(name);
            ask("{\"rc\":2}");
            run(10);
        }
    fresh();                                            /* without "rate": 60 ms, and no answer with options */
    ask("{\"rc\":1,\"ch\":2,\"pickup\":\"around\"}");
    run(1200);
    CHECK_IS(answer_count, 1);
    CHECK_IN(sent_count, 19, 20);
    CHECK_IS(status().bound, 34);
    /* Another open changes nothing but where it listens, and says so when options were asked. */
    ask("{\"rc\":1,\"ch\":2,\"pickup\":\"ahead\",\"rate\":0,\"fast\":1}");
    run(1200);
    expect(1, OPTIONS, 0, "\5\2\x22\0");
    CHECK(mic.pickup == AUDIO_AHEAD && status().rate == 2 && status().opens == answers_log[0][4] && fast_state != 1);
    ask("{\"rc\":1}");
    ask("{\"rc\":1,\"flags\":1}");
    run(1200);
    CHECK(status().channels == 2 && answer_count == 2 && mic.starts == status().opens);
    ask("{\"rc\":1,\"ch\":2,\"rate\":7}");              /* refused, the stream goes on */
    run(120);
    expect(2, OPTIONS, 0, "\1\0\0\0");
    CHECK(mic.on);
    stream.sequence = 16380;
    sent_count = 0;
    run(600);
    int numbers[10], mode;
    const uint8_t *packet;
    size_t size;
    for (unsigned i = 0; i < 9; i++)
        take_apart(&sent[i], &packet, &size, &numbers[i], &mode);
    CHECK_IS(numbers[1], 16380);                        /* the first one was waiting already */
    for (unsigned i = 2; i < 9; i++)
        CHECK_IS(numbers[i] < 0 ? 0 : numbers[i], ((numbers[i - 1] < 0 ? 0 : numbers[i - 1]) + 1) % 16384);
    ask("{\"rc\":2}");
    run(10);
}

static void test_refusals(void)
{
    fresh();
    ask("{\"rc\":1,\"ch\":2,\"rate\":9}");
    ask("{\"rc\":1,\"ch\":2,\"rate\":1,\"lag\":20}");
    ask("{\"rc\":1,\"ch\":2,\"fast\":\"yes\"}");
    ask("{\"rc\":1,\"rate\":1}");
    run(100);
    CHECK(!mic.on);
    expect(0, OPTIONS, 0, "\1\0\0\0");
    expect(1, OPTIONS, 0, "\2\1\0\0");
    expect(2, OPTIONS, 0, "\3\0\0\0");
    expect(3, OPTIONS, 0, "\4\1\0\0");
    fresh();
    is_folded = true;
    ask("{\"rc\":1}");
    run(100);
    ask("{\"rc\":1,\"ch\":2,\"rate\":2}");
    run(100);
    CHECK(!mic.on && answer_count == 3 && status().refused == 2);
    CHECK_IS(answers_log[0][1], REFUSED);
    CHECK_IS(answers_log[0][6], 1);
    expect(1, REFUSED, 0, NULL);
    expect(2, OPTIONS, 0, "\6\2\0\0");
    is_folded = false;
    fresh();                                            /* folded while it runs */
    ask("{\"rc\":1,\"ch\":2}");
    run(1000);
    is_folded = true;
    run(1000);
    CHECK(!mic.on && status().folds == 1 && forgotten == 1);
    expect(1, CLOSED, 1, NULL);
    is_folded = false;
    CHECK(!audio_stream_run());                         /* it does not come back by itself */
}

static void test_slow_link(void)
{
    const uint8_t *packet;
    size_t size;
    int sequence, mode, last = -1, jumps = 0;
    uint32_t longest = 0;
    fresh();
    link_per_second = 27;
    ask("{\"rc\":1,\"ch\":2,\"rate\":0,\"lag\":500,\"fast\":1}");
    run(60000);
    CHECK_IS(most_waiting, 25);
    CHECK_IS(fast_state, 1);
    CHECK_IN(sent_count, 1600, 1640);
    for (unsigned i = 0; i < sent_count; i++) {
        take_apart(&sent[i], &packet, &size, &sequence, &mode);
        sequence = sequence < 0 ? 0 : sequence;
        CHECK(sequence > last);
        jumps += sequence - last - 1;
        last = sequence;
        longest = sent[i].ms > longest ? sent[i].ms : longest;
    }
    CHECK_IN(longest, 450, 540);                        /* the sound is never older than asked */
    CHECK_IN(status().dropped - jumps, 0, 25);
    CHECK_IS(status().packets, sent_count + waiting_count + status().dropped);
    printf("slow link: 27 a second for 60 s of 20 ms packets: %u sent, %u dropped, oldest %u ms\n", sent_count, status().dropped, longest);
    CHECK_IS(waiting_count, 25);
    ask("{\"rc\":2}");
    run(10);
    CHECK(!waiting_count && fast_state == 0);

    fresh();                                            /* the default fits */
    ask("{\"rc\":1,\"ch\":2}");
    run(60000);
    CHECK_IS(status().dropped, 0);
    CHECK_IN(sent_count, 998, 1000);
    CHECK(most_waiting <= 1);
    gone = true;                                        /* the link is gone before it says so */
    run(1200);
    CHECK(mic.on && status().dropped == 20);
    gone = false;
    audio_stream_reset();
    run(10);
    CHECK(!mic.on && !audio_stream_run());
    link_per_second = 1000;
}

static void test_failures(void)
{
    const uint8_t *packet;
    size_t size;
    int sequence, mode, starts;
    fresh();
    mic.fail_starts = 1;
    ask("{\"rc\":1,\"ch\":2,\"rate\":1}");
    run(100);
    CHECK_IS(answer_count, 1);
    expect(0, OPTIONS, 0, "\6\1\0\0");
    ask("{\"rc\":1,\"ch\":2,\"rate\":1}");
    run(1000);
    expect(1, OPENED, 0, NULL);
    mic.late = 30;                                      /* nothing for 600 ms: it waits, it does not hang */
    run(1000);
    starts = mic.starts;
    mic.fail_reads = 1;
    mic.fail_starts = 1;
    run(1000);
    CHECK_IS(mic.starts, starts + 1);
    CHECK_IS(status().restarts, 1);
    CHECK(status().open);
    for (unsigned i = 0; i < sent_count; i++) {
        take_apart(&sent[i], &packet, &size, &sequence, &mode);
        CHECK_IS(sequence, i ? (int)i : -1);
    }
    mic.fail_reads = mic.fail_starts = 1000;            /* dead for good */
    run(1000);
    CHECK(!status().open && !mic.on && !audio_stream_run());
    mic.fail_reads = mic.fail_starts = 0;
    fresh();
    ask("{\"rc\":1}");
    run(10000);
    mic.fail_reads = 4;                                 /* it runs for a moment and dies, again and again */
    for (unsigned i = 0; i < 4; i++)
        run(10);
    CHECK(!status().open);
    mic.fail_reads = 0;
    fresh();
    ask("{\"rc\":1}");
    run(1000);
    starts = mic.starts;
    mic.fail_reads = 1;                                 /* at the wrong pace, also after the driver had started it once more: no third time */
    mic.wrong_pace = true;
    run(1000);
    CHECK(!status().open && !mic.on && !audio_stream_run());
    CHECK_IS(mic.starts, starts);
    CHECK_IS(status().restarts, 0);
    mic.wrong_pace = false;
    for (unsigned i = 0; i < 50; i++)                   /* more than fit: the last one counts */
        ask(i % 2 ? "{\"rc\":2}" : "{\"rc\":1}");
    run(100);
    CHECK(!mic.on && !status().open);
    for (unsigned i = 0; i < 51; i++)
        ask(i % 2 ? "{\"rc\":2}" : "{\"rc\":1,\"ch\":2}");
    answer_count = 0;
    run(100);
    CHECK(mic.on && status().channels == 2);
    ask("nonsense");
    ask("{\"rc\":2}");
    run(100);
    CHECK(!mic.on);
}

/* A processor that never gets to wait for sound: the others still get a part of it, and the stream can be closed. */
static void test_too_slow(void)
{
    fresh();
    slept_ms = 0;
    ask("{\"rc\":1,\"ch\":2,\"rate\":0}");
    run(1000);
    CHECK_IS(slept_ms, 0);
    CHECK_IS(status().late, 0);
    mic.slow = true;
    for (uint32_t end = now_ms + 1000; now_ms < end;)
        audio_stream_run();
    CHECK_IN(slept_ms, 110, 150);
    CHECK_IS(status().late * 3, slept_ms);
    mic.slow = false;
    slept_ms = 0;
    run(1000);
    CHECK_IN(slept_ms, 0, 3);
    ask("{\"rc\":2}");
    run(100);
    CHECK(!mic.on);
}

int main(int count, char **arguments)
{
    static const struct audio_stream_port p = {send_sound, forget, reply, set_fast_link, ask_folded, wake, clock_us};
    static const struct audio_stream_port least = {.sound = send_sound, .forget = forget, .reply = reply, .wake = wake};
    directory = count > 1 ? arguments[1] : NULL;
    audio_stream_init(&p);
    test_parser();
    test_mono();
    test_two();
    test_refusals();
    test_slow_link();
    test_failures();
    test_too_slow();
    audio_stream_init(&least);
    fresh();
    ask("{\"rc\":1,\"ch\":2,\"fast\":1,\"flags\":1}");
    run(1000);
    CHECK_IN(sent_count, 15, 17);
    audio_stream_reset();
    run(100);
    CHECK(!mic.on && wakes > 100);
    printf("test_stream: %d checks passed\n", checks);
    return 0;
}
