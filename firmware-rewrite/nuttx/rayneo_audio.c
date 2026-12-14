/* The microphone stream on our link: see rayneo_audio.h. */
#include "rayneo_audio.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "audio_stream.h"
#include "boot.h"
#include "input.h"
#include "rayneo_ble.h"
#include "rayneo_link.h"
#if BSP_DSP
#include "audio_dsp.h"
#include "dsp.h"
#if !BSP_DSP_TRIAL
#include "audio_opus.h"
#include <time.h>
#endif
#endif

static sem_t work;
static bool running;
static void (*volatile local)(const uint8_t *opus, size_t size);

#if BSP_DSP && BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
static unsigned trial_packets;
#endif

static int sound(const uint8_t *message, size_t size, unsigned bound)
{
    void (*packet)(const uint8_t *, size_t) = local;
#if BSP_DSP && BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
    if (!packet && !rayneo_link_registered() && size >= 247 && message[3] == 59) {
        trial_packets++;
        return 0;
    }
#endif
#if BSP_DSP_TRIAL
    if (packet) {
        struct audio_stream_status stream;
        audio_stream_status(&stream);
        if (stream.dsp) return -EPIPE;
    } else {
        int result = rayneo_link_send_sound(RAYNEO_LINK_ASSISTANT, message, size, bound);
        audio_dsp_serve_sent(result);
        return result;
    }
#else
    if (!packet) return rayneo_link_send_sound(RAYNEO_LINK_ASSISTANT, message, size, bound);
#endif
    size_t length = (message[5] & 127) | (size_t)message[6] << 7;       /* audio_message(): always longer than 127 bytes */
    packet(message + 7, length);
    return 0;
}

static void forget(void)
{
    if (!local) rayneo_ble_drop_sound();
}

static void reply(const uint8_t *message, size_t size)
{
    if (!local) rayneo_link_send(RAYNEO_LINK_LENS, message, size);
}

static void wake(void) { sem_post(&work); }
static uint32_t now_us(void) { return (uint32_t)boot_time_us(); }
static bool folded(void)
{
    struct input_status input;
    input_status(&input);
    return input.folded;
}

#if BSP_DSP_TRIAL
static const char *const trial_names[] = {"ladder", "stop", "capture", "banks24", "wfi", "serve"};
static sem_t trial_work, line_work;
static struct dsp_trial_line lines[32];
static unsigned line_in, line_out;

static void wake_trial(void) { sem_post(&trial_work); }
static void wake_lines(void) { sem_post(&line_work); }

static void queue_trial(enum dsp_trial_step step, int seconds, uint32_t request, bool skip_sysfreq,
                        unsigned channels, bool around)
{
    if (!dsp_trial_queue(step, seconds, request, skip_sysfreq, channels, around)) return;
#if BOOT_TRIAL
    trial_link_watch_arm();             /* an accepted request: 90 s without a phone frame ends the trial (the main line's watch) */
#endif
    wake_trial();
}

/* The DSP worker and rptun can append with IRQs masked. Wake the forwarder
 * after releasing the DSP lock. */
static bool queue_line(const struct dsp_trial_line *line)
{
    if (!rayneo_link_registered() || line_in - line_out == sizeof lines / sizeof *lines) return false;
    lines[line_in++ % (sizeof lines / sizeof *lines)] = *line;
    return true;
}

static int send_line(const struct dsp_trial_line *line)
{
    static const char hex[] = "0123456789abcdef";
    static char json[64 + 6 * DSP_TRIAL_LINE_SIZE];
    char *out = json + snprintf(json, sizeof json, "{\"ladder\":{\"n\":%lu,\"ms\":%lu,\"line\":\"",
                                (unsigned long)line->n, (unsigned long)line->ms);
    for (const unsigned char *p = (const unsigned char *)line->text; *p; p++) {
        if (*p < 32 || *p >= 127) {
            memcpy(out, "\\u00", 4);
            out += 4;
            *out++ = hex[*p >> 4];
            *out++ = hex[*p & 15];
        } else {
            if (*p == '"' || *p == '\\') *out++ = '\\';
            *out++ = *p;
        }
    }
    memcpy(out, "\"}}", 4);
    return rayneo_link_send_message(RAYNEO_LINK_REPORT, 2, json, NULL, 0);
}

void rayneo_audio_trial_forward(void)
{
    for (;;) {
        if (sem_wait(&line_work)) continue;
        uint32_t flags = io_irq_save();
        struct dsp_trial_line line = lines[line_out++ % (sizeof lines / sizeof *lines)];
        io_irq_restore(flags);
        if (!rayneo_link_registered() || send_line(&line) < 0) dsp_trial_unsent();
    }
}
#elif BSP_DSP
enum { TRIAL_END, TRIAL_DOWN, TRIAL_IDLE, TRIAL_MONO, TRIAL_STEREO, TRIAL_ALONE, TRIAL_LEVELS, TRIAL_HOLD };
static const char *const trial_names[] = {"end", "down", "idle", "mono", "stereo", "alone", "levels", "hold"};
static struct trial_request { unsigned state; int seconds; bool queued; uint32_t request; } trial_request;
static struct trial_status { unsigned state, pending; uint32_t until, request; int error; } trial_status;
static unsigned trial_active, trial_filled;
static int16_t trial_pcm[2 * AUDIO_OPUS_FRAME];
static uint32_t trial_start, trial_duration, trial_active_request;

static void queue_trial(unsigned state, int seconds, uint32_t request)
{
    uint32_t flags = io_irq_save();
    trial_request = (struct trial_request){state, seconds, true, request};
    trial_status.pending = state;
    io_irq_restore(flags);
    wake();
}

static void reset(void)
{
    queue_trial(TRIAL_END, 0, 0);
    audio_stream_reset();
}

static void trial_result(unsigned state, uint32_t until, int error, uint32_t request)
{
    uint32_t flags = io_irq_save();
    trial_status.state = state;
    trial_status.until = until;
    trial_status.error = error;
    trial_status.request = request;
    io_irq_restore(flags);
}

static void end_trial(void)
{
    if (!trial_active) return;
    struct audio_status status;
    audio_status(&status);
    dsp_log("D3 trial=%s ms=%lu path=%s up=%d frames=%lu bytes=%lu gaps=%lu 0=%lu 1=%lu\n",
            trial_names[trial_active], (unsigned long)(boot_time_ms() - trial_start), status.dsp ? "DSP" : "Alone",
            status.dsp_up, (unsigned long)status.dsp_frames, (unsigned long)status.dsp_bytes, (unsigned long)status.dsp_gaps,
            (unsigned long)status.dsp_square[0], (unsigned long)status.dsp_square[1]);
    audio_stop();
    audio_dsp_power(false, 0);
    trial_active = TRIAL_END;
}

static bool run_trial(void)
{
    if (!audio_dsp_ready()) return false;
    uint32_t flags = io_irq_save();
    struct trial_request next = trial_request;
    trial_request.queued = false;
    io_irq_restore(flags);
    if (next.queued) {
        if (next.state == TRIAL_HOLD) {
            audio_dsp_set_hold(next.seconds);
            trial_result(trial_active, trial_start + trial_duration, 0, next.request);
            return trial_active != TRIAL_END;
        }
        end_trial();
        struct audio_stream_status stream;
        audio_stream_status(&stream);
        int result = stream.open && next.state != TRIAL_END ? -EBUSY : 0;
        if (!result) {
            switch (next.state) {
            case TRIAL_DOWN: result = audio_dsp_power(false, 0); break;
            case TRIAL_IDLE: result = audio_dsp_power(true, next.seconds + 1); break;
            case TRIAL_MONO: result = audio_start_opus(AUDIO_ARRAY, AUDIO_AROUND); break;
            case TRIAL_STEREO: result = audio_start_opus(AUDIO_BOTH, AUDIO_AROUND); break;
            case TRIAL_LEVELS: result = audio_start(AUDIO_BOTH, AUDIO_AROUND); break;
            case TRIAL_ALONE: result = audio_start_alone(AUDIO_BOTH, AUDIO_AROUND); break;
            }
        }
        if (!result && next.state != TRIAL_END) {
            trial_active = next.state;
            trial_active_request = next.request;
            trial_filled = 0;
            if (trial_active == TRIAL_ALONE) audio_opus_start(2);
            trial_start = boot_time_ms();
            trial_duration = next.seconds * 1000u;
        }
        trial_result(result ? TRIAL_END : next.state, trial_start + trial_duration, result, next.request);
    }
    if (!trial_active) return false;
    if (boot_time_ms() - trial_start >= trial_duration) {
        end_trial();
        trial_result(TRIAL_END, 0, 0, trial_active_request);
        return false;
    }
    int result = 0;
    struct audio_status status;
    audio_status(&status);
    if (trial_active == TRIAL_IDLE && !status.dsp_up)
        result = status.dsp_error ? status.dsp_error : -EIO;
    if (trial_active == TRIAL_MONO || trial_active == TRIAL_STEREO || trial_active == TRIAL_LEVELS) {
        if (!status.dsp) result = status.dsp_error ? status.dsp_error : -EIO;
        else if (trial_active != TRIAL_LEVELS) {
            uint8_t opus[AUDIO_DSP_OPUS_BYTES];
            result = audio_read_opus(opus);
            if (result == -EAGAIN) result = 0;
        }
    }
    if (trial_active == TRIAL_LEVELS || trial_active == TRIAL_ALONE) {
        if (!result) result = audio_read(trial_pcm + trial_filled * 2, 5);
        if (!result && trial_active == TRIAL_ALONE && (trial_filled += AUDIO_FRAME) == AUDIO_OPUS_FRAME) {
            uint8_t opus[AUDIO_OPUS_PACKET];
            if (audio_opus_packet(trial_pcm, 1, opus, sizeof opus) <= 0) result = -EIO;
            trial_filled = 0;
        }
        if (result == -ETIMEDOUT) result = 0;
    }
    if (result) {
        end_trial();
        trial_result(TRIAL_END, 0, result, trial_active_request);
        return false;
    }
    return true;
}
#endif

static void request(const struct rayneo_link_message *m)
{
#if BSP_DSP && !BSP_DSP_TRIAL
    queue_trial(TRIAL_END, 0, 0);
#endif
    if (local) rayneo_audio_local(NULL);                /* the phone comes first; the page sees no more packets */
    audio_stream_request(m->text, m->text_size);
}

static void report(const struct rayneo_link_message *m)
{
#if BSP_DSP
    char state[12];
    int64_t seconds, request = 0;
    /* rayneo_link_string takes the first "d3" for every step.
     * {"d3":"stop","d3":"serve",...} is a stop. */
    if (rayneo_link_string(m, "d3", state, sizeof state)) {
        if (!rayneo_link_number(m, "request", &request) || request < 0 || request > UINT32_MAX) request = 0;
#if BSP_DSP_TRIAL
        unsigned step = 0, channels = 1;
        bool skip_sysfreq = false, around = false;
        while (step < sizeof trial_names / sizeof *trial_names && strcmp(state, trial_names[step])) step++;
        if (step == DSP_TRIAL_SERVE) {
            static const char ch_key[] = "\"ch\"", pickup_key[] = "\"pickup\"";
            int64_t ch;
            char pickup[12];
            if (!rayneo_link_number(m, "seconds", &seconds) || seconds < 1 || seconds > 120) seconds = 0;
            if (memmem(m->text, m->text_size, ch_key, sizeof ch_key - 1)) {
                if (rayneo_link_number(m, "ch", &ch) && (ch == 1 || ch == 2)) channels = ch;
                else seconds = 0;
            }
            if (memmem(m->text, m->text_size, pickup_key, sizeof pickup_key - 1)) {
                if (channels != 2 || !rayneo_link_string(m, "pickup", pickup, sizeof pickup)) seconds = 0;
                else if (!strcmp(pickup, "around")) around = true;
                else if (strcmp(pickup, "ahead")) seconds = 0;
            }
        } else if (step == DSP_TRIAL_WFI) {
            static const char seconds_key[] = "\"seconds\":";
            if (!rayneo_link_number(m, "seconds", &seconds))
                seconds = memmem(m->text, m->text_size, seconds_key, sizeof seconds_key - 1) ? 0 : 15;
            if (seconds < 1 || seconds > 60) seconds = 0;
        } else if (step != DSP_TRIAL_CAPTURE || !rayneo_link_number(m, "seconds", &seconds) || seconds < 1 || seconds > 20)
            seconds = 0;
        if (step == DSP_TRIAL_CAPTURE || step == DSP_TRIAL_LADDER) {
            static const char sysfreq_key[] = "\"sysfreq\"";
            int64_t sysfreq;
            if (rayneo_link_number(m, "sysfreq", &sysfreq)) {
                if (sysfreq == 0) skip_sysfreq = true;
                else seconds = step == DSP_TRIAL_LADDER ? -1 : 0;
            } else if (memmem(m->text, m->text_size, sysfreq_key, sizeof sysfreq_key - 1)) {
                seconds = step == DSP_TRIAL_LADDER ? -1 : 0;
            }
        }
        queue_trial(step, (int)seconds, request, skip_sysfreq, channels, around);
#else
        for (unsigned i = 0; i < sizeof trial_names / sizeof *trial_names; i++) {
            if (strcmp(state, trial_names[i])) continue;
            if (i == TRIAL_END) {
#if BOOT_TRIAL
                trial_link_watch_arm();
#endif
                queue_trial(i, 0, request);
            } else if (rayneo_link_number(m, "seconds", &seconds) &&
                       (i == TRIAL_HOLD ? seconds >= -1 && seconds <= INT32_MAX / 1000 : seconds >= 1 && seconds <= 60)) {
#if BOOT_TRIAL
                trial_link_watch_arm();
#endif
                queue_trial(i, (int)seconds, request);
            }
            break;
        }
#endif
    }
#if BSP_DSP_TRIAL
    struct dsp_trial_status trial;
    dsp_trial_status(&trial);
    struct dsp_serve_report served;
    audio_dsp_serve_report(&served);
    /* rayneo_link.c's single link_thread drains frames in rayneo_link_step.
     * dispatch calls handlers synchronously. The emulator injection runs
     * before registration, so no two calls can use this buffer together. */
    static char json[1536];
#else
    uint32_t flags = io_irq_save();
    struct trial_status trial = trial_status;
    io_irq_restore(flags);
    int32_t left = trial.state ? (int32_t)(trial.until - boot_time_ms()) : 0;
    char json[896];
#endif
#else
    char json[640];
#endif
    struct audio_stream_status s;
    size_t at = (size_t)snprintf(json, sizeof json, "{\"mic\":"), part = audio_report(json + at, sizeof json - at);
    (void)m;
    if (!part) return;
    at += part;
    audio_stream_status(&s);
    int rest = snprintf(json + at, sizeof json - at, ",\"stream\":{\"open\":%d,\"ch\":%u,\"pickup\":%u,\"rate\":%u,\"packets\":%lu,"
                        "\"dropped\":%lu,\"restarts\":%lu,\"late\":%lu,\"load\":%lu,\"loadMax\":%lu"
#if BSP_DSP
                        ",\"path\":\"%s\""
#endif
#if BSP_DSP_TRIAL
                        "},\"trial\":{\"state\":\"%s\",\"rung\":%u,\"part\":%u,\"error\":%d,\"request\":%lu,"
                        "\"unsent\":%lu,\"sleeps\":%lu,\"stop_fault\":\"%s\"}"
                        ",\"serve\":{\"n\":%u,\"why\":\"%s\",\"error\":%d,\"open_ms\":%lu,\"attach_ms\":%lu,\"end_ms\":%lu,"
                        "\"window_ms\":%lu,\"frames\":%lu,\"handed\":%lu,\"drained\":%lu,\"overrun\":%lu,\"bytes\":%lu,"
                        "\"gaps\":%lu,\"ts_gaps\":%lu,\"opens\":%u,\"takeover\":%d,\"ap\":[%u,%u,%u],\"stamp\":[%u,%u,%u],"
                        "\"slow\":%u,\"waits\":%u,\"ch\":%u,\"odd\":%u,\"refused\":%lu,"
                        "\"kind\":%u,\"switches\":%u,\"two_ms\":%lu,\"two_frames\":%lu,\"two_handed\":%lu,\"one_ms\":%lu,\"two_rate\":%u}"
#elif BSP_DSP
                        "},\"trial\":{\"state\":\"%s\",\"pending\":\"%s\",\"left_ms\":%lu,\"error\":%d,\"request\":%lu}"
#else
                        "}"
#endif
                        "}", s.open, s.channels, s.pickup, s.rate,
                        (unsigned long)s.packets, (unsigned long)s.dropped, (unsigned long)s.restarts, (unsigned long)s.late, (unsigned long)s.load,
                        (unsigned long)s.load_max
#if BSP_DSP_TRIAL
                        , s.dsp && s.open ? "DSP" : "Alone", trial.state, trial.rung, trial.part, trial.error, (unsigned long)trial.request,
                        (unsigned long)trial.unsent, (unsigned long)trial.sleeps, dsp_stop_fault() ? dsp_stop_fault() : "none"
                        , served.n, served.why, served.error, (unsigned long)served.open_ms, (unsigned long)served.attach_ms,
                        (unsigned long)served.end_ms, (unsigned long)served.window_ms, served.frames, served.handed, served.drained,
                        served.overrun, served.bytes, served.gaps, served.ts_gaps, served.opens, served.takeover,
                        served.ap[0], served.ap[1], served.ap[2], served.stamp[0], served.stamp[1], served.stamp[2],
                        served.slow, served.waits, served.ch, served.odd, served.refused,
                        served.kind, served.switches, served.two_ms, served.two_frames, served.two_handed, served.one_ms,
                        served.two_rate
#elif BSP_DSP
                        , s.open && s.dsp ? "DSP" : "Alone", trial_names[trial.state], trial_names[trial.pending],
                        (unsigned long)(left > 0 ? left : 0), trial.error, (unsigned long)trial.request
#endif
                        );
    if (rest > 0 && (size_t)rest < sizeof json - at) rayneo_link_send_message(RAYNEO_LINK_REPORT, 2, json, NULL, 0);
}

static bool wait_for(bool open)
{
    struct audio_stream_status s;
    for (unsigned i = 0; i < 60; i++)
    {
        audio_stream_status(&s);
        if (s.open == open) return true;
        io_sleep_ms(5);
    }
    return false;
}

bool rayneo_audio_local(void (*packet)(const uint8_t *opus, size_t size))
{
    static const char open[] = "{\"rc\":1,\"ch\":2,\"rate\":0,\"lag\":100}", close[] = "{\"rc\":2}";
    struct audio_stream_status s;
    if (!running) return false;
    audio_stream_status(&s);
    if (!packet)
    {
        if (!local) return true;
        audio_stream_request(close, sizeof close - 1);
        wait_for(false);
        local = NULL;
#if BSP_DSP_TRIAL
        audio_dsp_trial_local(false);
#endif
        return true;
    }
    if (s.open) return local != NULL;
#if BSP_DSP && !BSP_DSP_TRIAL
    queue_trial(TRIAL_END, 0, 0);
#endif
#if BSP_DSP_TRIAL
    audio_dsp_trial_local(true);
#endif
    local = packet;
    audio_stream_request(open, sizeof open - 1);
#if BSP_DSP && !BSP_DSP_TRIAL
    return true;                     /* the worker may be qualifying or cold-starting HiFi4 */
#else
    if (wait_for(true)) return true;
    rayneo_audio_local(NULL);
    return false;
#endif
}

#if BSP_DSP && !BSP_DSP_TRIAL
enum { PROBE_IDLE, PROBE_WANTED, PROBE_DONE };
static unsigned probe;
static int probe_result;

int rayneo_audio_probe(void)
{
    if (!running) return -ENODEV;
    __atomic_store_n(&probe, PROBE_WANTED, __ATOMIC_RELEASE);
    wake();
    uint32_t start = boot_time_ms();
    while (boot_time_ms() - start < 300) {
        if (__atomic_load_n(&probe, __ATOMIC_ACQUIRE) == PROBE_DONE)
            return probe_result;
        io_sleep_ms(5);
    }
    return -ETIMEDOUT;
}

static void probe_audio(void)
{
    if (__atomic_load_n(&probe, __ATOMIC_ACQUIRE) != PROBE_WANTED)
        return;
    struct audio_status status;
    audio_status(&status);
    if (status.running) {
        if (!status.frames) return;
        probe_result = 0;
    } else {
        int16_t samples[AUDIO_FRAME];
        probe_result = audio_alone_start(AUDIO_ARRAY, AUDIO_AROUND);
        if (!probe_result) {
            probe_result = audio_alone_read(samples, 60);
            audio_alone_stop();
        }
    }
    __atomic_store_n(&probe, PROBE_DONE, __ATOMIC_RELEASE);
}
#endif

#if BSP_DSP_TRIAL
static void *audio_thread(void *arg)
{
    for (;;)
        if (!sem_wait(&trial_work)) dsp_trial_run();
    return arg;
}

static void *voice_thread(void *arg)
#else
static void *audio_thread(void *arg)
#endif
{
#if BSP_DSP && !BSP_DSP_TRIAL
    for (;;) {
#if BOOT_TEST_HOOKS && defined(D3_EMULATOR_REQUEST)
        static bool asked, done;
        if (audio_dsp_ready() && !asked) {
            audio_dsp_emulator_cold();
            static const char open[] = "{\"rc\":1,\"ch\":2,\"rate\":2}";
            struct rayneo_link_message m = {.text = open, .text_size = sizeof open - 1};
            request(&m);
            asked = true;
        }
        if (!done && trial_packets >= 2) {
            struct audio_stream_status stream;
            struct audio_status mic;
            audio_stream_status(&stream);
            audio_status(&mic);
            dsp_log("D3 phone path=%s open=%d ch=%u packets=%u error=%d\n",
                    stream.dsp ? "DSP" : "Alone", stream.open, stream.channels, trial_packets, mic.dsp_error);
            audio_stream_reset();
            done = true;
        }
#endif
        bool trial = run_trial();
        bool active = !trial && audio_stream_run();
        probe_audio();
        if (!active) {
            unsigned poll_ms = audio_dsp_tick();
            if (!poll_ms && trial_active == TRIAL_DOWN) {
                uint32_t elapsed = boot_time_ms() - trial_start;
                poll_ms = elapsed < trial_duration ? trial_duration - elapsed : 1;
            } else if (trial && !poll_ms) {
                poll_ms = trial_active == TRIAL_ALONE ? 1 : 5;
            }
            if (!poll_ms) sem_wait(&work);
            else {
                struct timespec until;
                clock_gettime(CLOCK_MONOTONIC, &until);
                until.tv_nsec += (poll_ms % 1000) * 1000000;
                until.tv_sec += poll_ms / 1000 + until.tv_nsec / 1000000000;
                until.tv_nsec %= 1000000000;
                sem_clockwait(&work, CLOCK_MONOTONIC, &until);
            }
        }
    }
#else
    for (;;)
        if (!audio_stream_run()) sem_wait(&work);
#endif
    return arg;
}

int rayneo_audio_start(void)
{
    static const struct audio_stream_port port = {sound, forget, reply, rayneo_ble_fast, folded, wake, now_us};
    pthread_t thread;
    pthread_attr_t attributes;
    /* Above the user interface, below the radio: 160 ms of sound wait in the ring, a packet takes some milliseconds.
     * A cold DSP start on this thread drops itself below the watchdog's feeders for its duration (dsp_start). */
    struct sched_param priority = {.sched_priority = SCHED_PRIORITY_DEFAULT + 10};
    sem_init(&work, 0, 0);
    audio_stream_init(&port);
#if BSP_DSP_TRIAL
    sem_init(&trial_work, 0, 0);
    sem_init(&line_work, 0, 0);
    dsp_trial_init(queue_line, wake_lines, wake_trial);
#elif BSP_DSP
    audio_dsp_wake(wake);
#endif
#if BSP_DSP
    audio_dsp_init();
#endif
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 12288);
    pthread_attr_setschedparam(&attributes, &priority);
    pthread_attr_setinheritsched(&attributes, PTHREAD_EXPLICIT_SCHED);
#if BSP_DSP_TRIAL
    /* Voice keeps its ordinary worker loop and priority during the paced steps. */
    int error = pthread_create(&thread, &attributes, voice_thread, NULL);
    if (error) return -error;
    pthread_detach(thread);
    priority.sched_priority = DSP_COLD_PRIORITY;
    pthread_attr_setschedparam(&attributes, &priority);
#if BOOT_TEST_HOOKS && defined(DSP_TRIAL_EMULATOR_LADDER)
    static const char ladder[] = "{\"d3\":\"ladder\",\"request\":1}";
    struct rayneo_link_message m = {.text = ladder, .text_size = sizeof ladder - 1};
    report(&m);
#endif
    error = pthread_create(&thread, &attributes, audio_thread, NULL);
#else
    int error = pthread_create(&thread, &attributes, audio_thread, NULL);
#endif
    if (error) return -error;
    pthread_detach(thread);
    running = true;
    rayneo_link_attach(RAYNEO_LINK_REPORT, 2, report, NULL);
#if BSP_DSP && !BSP_DSP_TRIAL
    return rayneo_link_attach(RAYNEO_LINK_ASSISTANT, 58, request, reset);
#else
    return rayneo_link_attach(RAYNEO_LINK_ASSISTANT, 58, request, audio_stream_reset);
#endif
}
