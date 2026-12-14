/* D1-T steps use the same peer and register model as the ordinary ladder. */
#if BSP_DSP_TRIAL
static bool report_maximum, serve_link_registered = true, serve_script_connected = true;
static char report_json[2048];

bool rayneo_link_registered(void) { return serve_link_registered; }

int rayneo_link_send_message(uint8_t business, uint32_t kind, const char *json, const void *data, size_t size)
{
    assert(!lock_depth && business == RAYNEO_LINK_REPORT && kind == 2 && !data && !size);
    assert(strlen(json) < sizeof report_json);
    strcpy(report_json, json);
    return 0;
}

static void report_mic_status(struct audio_status *out)
{
    audio_alone_status(out);
    if (!report_maximum) return;
    *out = (struct audio_status){
        .running = true, .error = AUDIO_DSP_STOP, .pmu = UINT32_MAX, .frames = UINT32_MAX, .lost = UINT32_MAX,
        .load = UINT32_MAX, .hz = UINT32_MAX, .hz_least = UINT32_MAX, .hz_most = UINT32_MAX, .hz_wrong = UINT32_MAX,
        .divider = UINT8_MAX, .alive = UINT8_MAX, .wearer = true, .someone = true,
    };
    for (unsigned i = 0; i < AUDIO_CHANNELS; i++) out->rms[i] = out->peak[i] = INT16_MIN;
}

static void report_mic_dsp_status(struct audio_status *out)
{
    if (!report_maximum) {
        audio_dsp_status(out);
        return;
    }
    out->dsp_up = true;
    out->dsp_stage = "waiting";
    out->dsp_error = INT_MIN;
    out->dsp_licence = (uint32_t)INT32_MIN;
    out->dsp_frames = out->dsp_bytes = out->dsp_gaps = out->dsp_late = UINT32_MAX;
    out->dsp_square[0] = out->dsp_square[1] = out->dsp_seconds = UINT32_MAX;
}

static void report_trial_status(struct dsp_trial_status *out)
{
    dsp_trial_status(out);
    if (report_maximum)
        *out = (struct dsp_trial_status){.state = "waiting", .rung = UINT_MAX, .part = UINT_MAX, .error = INT_MIN,
                                         .request = UINT32_MAX, .unsent = UINT32_MAX, .sleeps = UINT32_MAX, .up = true};
}

static void report_stream_status(struct audio_stream_status *out)
{
    audio_stream_status(out);
    if (report_maximum)
        *out = (struct audio_stream_status){.open = true, .channels = UINT8_MAX, .pickup = UINT8_MAX, .rate = UINT8_MAX,
                                           .packets = UINT32_MAX, .dropped = UINT32_MAX, .restarts = UINT32_MAX,
                                           .late = UINT32_MAX, .load = UINT32_MAX, .load_max = UINT32_MAX};
}

static void report_serve_status(struct dsp_serve_report *out)
{
    audio_dsp_serve_report(out);
    /* The AP formats 32-bit unsigned long values even on an LP64 host. */
    if (report_maximum)
        *out = (struct dsp_serve_report){
            .why = "fault", .n = UINT_MAX, .opens = UINT_MAX, .error = INT_MIN, .takeover = INT_MIN,
            .open_ms = UINT32_MAX, .attach_ms = UINT32_MAX, .end_ms = UINT32_MAX, .window_ms = UINT32_MAX,
            .frames = UINT32_MAX, .handed = UINT32_MAX, .drained = UINT32_MAX, .overrun = UINT32_MAX,
            .bytes = UINT32_MAX, .gaps = UINT32_MAX, .ts_gaps = UINT32_MAX, .slow = UINT_MAX, .waits = UINT_MAX,
            .ch = 2, .odd = UINT_MAX, .refused = UINT32_MAX, .kind = 2, .switches = UINT_MAX,
            .two_ms = UINT32_MAX, .two_frames = UINT32_MAX, .two_handed = UINT32_MAX, .one_ms = UINT32_MAX,
            .two_rate = 2,
            .ap = {UINT_MAX, UINT_MAX, UINT_MAX}, .stamp = {UINT_MAX, UINT_MAX, UINT_MAX},
        };
}

static const char *report_stop_fault(void) { return report_maximum ? "iomux-semaphore" : dsp_stop_fault(); }

#include "clock_report.h"

static unsigned attempted, lost, wakes, notified;
static bool check_busy;
static bool serve_window, serve_early, serve_closing, serve_removed, serve_hung;
static uint32_t serve_window_ms;
static bool part_clock_wait_line, part_clock_switch_line;
static unsigned long part_clock_live_ms;
static bool serve_forwarder_case(void) { return is("serve-relink") || is("serve-idle"); }
static void trial_wake(void) { assert(!lock_depth); wakes++; }
static void trial_notify(void)
{
    assert(!lock_depth && notified < attempted - lost);
    notified++;
    if (serve_forwarder_case()) line_out++;
    /* Only the notification runs outside dsp_lock, still in SERVE_ANNOUNCING. */
    if (is("serve-announce-hang") && serve_window && !serve_hung && !serve_on_phone) serve_phone_tick();
    if (part_clock_wait_line || part_clock_switch_line) {
        struct dsp_serve_report served;
        if (part_clock_wait_line) {
            part_clock_wait_line = false;
            us += 1000;  /* A report arrives after the worker logged the media wait. */
            audio_dsp_serve_report(&served);
            part_clock_live_ms = served.one_ms;
        } else {
            part_clock_switch_line = false;
            audio_dsp_serve_report(&served);
            assert(part_clock_live_ms && served.one_ms == part_clock_live_ms && "part time regressed at switch");
        }
    }
}

static struct dsp_trial_status trial_state_is(const char *state, int error, uint32_t request)
{
    struct dsp_trial_status status;
    struct audio_status mic;
    dsp_trial_status(&status);
    audio_status(&mic);
    assert(!strcmp(status.state, state) && status.error == error && status.request == request);
    assert(!strcmp(mic.dsp_stage, state) && mic.dsp_up == status.up && !mic.dsp);
    assert(status.unsent == lost);
    return status;
}

static void refused(enum dsp_trial_step step, int seconds, const char *state, int error)
{
    unsigned before = store_count, lines = attempted;
    assert(!dsp_trial_queue(step, seconds, 99, false, 0, false));
    trial_state_is(state, error, 99);
    assert(store_count == before && attempted == lines);
}

static bool trial_line(const struct dsp_trial_line *line)
{
    assert(line->n == ++attempted && line->ms == us / 1000);
    assert(host_priority == DSP_COLD_PRIORITY || !strncmp(line->text, "wfi done result=refused ", 24) ||
           !strncmp(line->text, "D3 serve ", 9) || !strncmp(line->text, "D3 alone refused ", 17));
    if (serve_case && !strncmp(line->text, "D2 rung=11 result=ok ", sizeof "D2 rung=11 result=ok " - 1)) serve_early = true;
    if (!strncmp(line->text, "D3 serve window open ", 21)) {
        assert(dsp_trial_serving());
        serve_window = true;
        serve_window_ms = line->ms;
    }
    if (!strncmp(line->text, "D3 serve end ", 13)) {
        if (is("serve-end-open") || is("serve-stall")) assert(line->ms == serve_window_ms + 3000 && serve_window);
        if (is("serve-silent")) assert(line->ms == serve_window_ms + 6000 && serve_window);
        serve_closing = true;
    }
    if (follow && !strncmp(line->text, "D2 first frame after ", 21)) {
        assert(get(fifo + 0x44) == 1);
        follow_first = boot_time_ms();
    }
    if (follow && !strncmp(line->text, "D3 serve attach ", 16)) {
        assert(codec && follow_first && get(fifo + 0x44) >= 1 && "attach preceded the new first frame");
        follow_attach_cycle = cycles;
    }
    if (is("serve-switch-part-clock")) {
        part_clock_wait_line = !strncmp(line->text, "D3 serve wait ", 14);
        part_clock_switch_line = !strncmp(line->text, "D3 serve switch ", 16);
    }
    if (!strcmp(line->text, "rung=01 begin")) assert(dsp_trial_no_wfi());
    if (!strcmp(line->text, "hold begin seconds=15")) holding = true;
    if (!strcmp(line->text, "hold end")) { holding = false; probing = true; }
    if (!strcmp(line->text, "probes end")) probing = false;
    if (probing && !strncmp(line->text, "probe ", 6)) {
        const char *address = strstr(line->text, " addr=");
        probe_address = address ? (uint32_t)strtoul(address + 6, NULL, 16) : 0;
    }
    if (is("tcm-dump") && !strcmp(line->text, "rung=09 begin")) request_sleep(0x81, 0x900000);
    if (!strncmp(line->text, "wfi begin ", 10)) wfi_watching = true;
    if (!strncmp(line->text, "wfi done result=ok ", 19)) wfi_watching = false;
    if (!strcmp(line->text, "no-wfi off")) assert(!dsp_trial_no_wfi());
    if (!strcmp(line->text, "no-wfi on")) assert(dsp_trial_no_wfi());
    if (!strncmp(line->text, "sleep irq ", 10) || !strncmp(line->text, "wake irq ", 9))
        assert(!servicing_sleep_irq);
    if (check_busy && !strcmp(line->text, "rung=01 begin")) {
        check_busy = false;
        refused(DSP_TRIAL_LADDER, 0, "ladder", -EBUSY);
        refused(DSP_TRIAL_STOP, 0, "ladder", -EBUSY);
        refused(DSP_TRIAL_CAPTURE, 1, "ladder", -EBUSY);
        refused(DSP_TRIAL_BANKS24, 0, "ladder", -EBUSY);
    }
    if (!strcmp(line->text, "banks24 begin")) {
        refused(DSP_TRIAL_LADDER, 0, "banks24", -EBUSY);
        refused(DSP_TRIAL_BANKS24, 0, "banks24", -EBUSY);
    }
    bool accepted = serve_forwarder_case() ? queue_line(line) : !is("dead") && !(is("full") && line->n >= 5 && line->n <= 12);
    if (!accepted) lost++;
    else if (serve_script_connected) printf("wire %u %u %s\n", line->n, line->ms, line->text);
    return accepted;
}

static void step(enum dsp_trial_step action, int seconds, const char *active, uint32_t id)
{
    unsigned before = store_count, lines = attempted;
    bool keep_no_wfi = dsp_trial_no_wfi() || (action == DSP_TRIAL_LADDER && !clock_refused);
    bool skip_sysfreq = action == DSP_TRIAL_CAPTURE && is("sysfreq-skip");
    assert(dsp_trial_queue(action, seconds, id, skip_sysfreq, 0, false));
    trial_state_is(active, 0, id);
    assert(store_count == before && attempted == lines);
    if (is("ok")) refused(DSP_TRIAL_STOP, 0, active, -EBUSY);  /* a queued step already owns the slot */
    if (action == DSP_TRIAL_CAPTURE) puts("capture trace begin");
    banks24_running = action == DSP_TRIAL_BANKS24;
    dsp_trial_run();
    banks24_running = false;
    if (action == DSP_TRIAL_CAPTURE) {
        puts("capture trace end");
        fflush(stdout);
    }
    assert(host_priority == 110 && notified == attempted - lost);
    assert(dsp_trial_no_wfi() == keep_no_wfi);
}

static void report_command(const char *json)
{
    struct rayneo_link_message message = {.text = json, .text_size = strlen(json)};
    report_json[0] = '\0';
    report(&message);
}

static void serve_poll(const char *label)
{
    report_command("{}");
    assert(*report_json);
    printf("serve report %s %s\n", label, report_json);
}

/* The virtual clock belongs to the peer worker. The phone runs only at a
 * sleep boundary, and hands control back if its own operation must wait. */
static pthread_mutex_t serve_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t serve_turn = PTHREAD_COND_INITIALIZER;
static pthread_t serve_phone_thread;
static bool serve_phone_quit, serve_phone_turn, serve_phone_open;
static bool follow_second_window;
static unsigned serve_phone_opens, serve_phone_packets, serve_phone_retries;
static unsigned serve_phone_takeovers, serve_phone_errors, serve_alone_reads;
static uint32_t serve_phone_due, serve_pending_ms;

static void serve_phone_tick(void)
{
    assert(!lock_depth && !serve_on_phone);
    pthread_mutex_lock(&serve_mutex);
    serve_phone_turn = true;
    pthread_cond_signal(&serve_turn);
    while (serve_phone_turn) pthread_cond_wait(&serve_turn, &serve_mutex);
    pthread_mutex_unlock(&serve_mutex);
}

static void serve_phone_sleep(unsigned ms)
{
    assert(!lock_depth);
    if (follow_waiting && follow_abandoned_case() && !follow_abandoned_ms && audio_dsp_trial_waiters()) {
        follow_abandoned_ms = boot_time_ms() - follow_asked;
        assert(follow_abandoned_ms == 4000);
        printf("follow switch wait expired after=%u\n", follow_abandoned_ms);
    }
    if (serve_pending_ms) {
        /* Freeze the worker for the whole open, including any mutex retries. */
        unsigned elapsed = boot_time_ms() - serve_pending_ms;
        unsigned announcing = is("serve-announce-hang") ? 1000 : 0;
        assert(ms == (elapsed < announcing ? 1u : 5u));
        assert(audio_dsp_trial_waiters() == (elapsed >= announcing));
        assert(elapsed + ms <= announcing + 7000);
        us += ms * 1000;
        return;
    }
    pthread_mutex_lock(&serve_mutex);
    serve_phone_due = boot_time_ms() + ms;
    serve_on_phone = serve_phone_turn = false;
    pthread_cond_signal(&serve_turn);
    while (!serve_phone_quit && (!serve_phone_turn || boot_time_ms() < serve_phone_due)) {
        while (!serve_phone_quit && !serve_phone_turn) pthread_cond_wait(&serve_turn, &serve_mutex);
        if (serve_phone_turn && boot_time_ms() < serve_phone_due) {
            serve_phone_turn = false;
            pthread_cond_signal(&serve_turn);
        }
    }
    serve_on_phone = true;
    pthread_mutex_unlock(&serve_mutex);
}

static void serve_open_stream(const char *json)
{
    request(json);
    struct audio_stream_status stream;
    audio_stream_status(&stream);
    assert(stream.open && stream.dsp);
    serve_phone_open = true;
    serve_phone_opens++;
}

static void serve_mono_stream(unsigned elapsed, bool relink)
{
    static bool repeated;
    if (relink && elapsed >= 200 && serve_script_connected) {
        serve_script_connected = serve_link_registered = false;
        audio_stream_reset();
        audio_stream_run();
    }
    if (relink && elapsed >= 1500) serve_link_registered = true;
    if (!serve_phone_opens && elapsed >= (relink ? 2000u : 500u)) {
        serve_open_stream("{\"rc\":1}");
    } else if (relink && elapsed >= 3000 && !repeated) {
        unsigned lines = attempted, messages = serve_smf_count;
        const char *opens[] = {"{\"rc\":1}", "{\"rc\":1,\"ch\":2}"};
        for (unsigned i = 0; i < sizeof opens / sizeof *opens; i++) {
            request(opens[i]);
            struct audio_stream_status stream;
            struct dsp_serve_report served;
            audio_stream_status(&stream);
            audio_dsp_serve_report(&served);
            assert(stream.open && stream.dsp && stream.channels == 1 && stream.opens == 1 && !stream.restarts);
            assert(!strcmp(served.why, "open") && served.opens == 1 && !served.end_ms);
            assert(attempted == lines && serve_smf_count == messages && !serve_alone_starts && dsp_trial_serving());
        }
        repeated = true;
    } else if (relink && elapsed >= 4000 && serve_phone_opens == 1) {
        request("{\"rc\":2}");
        assert(!phone_open && !alone_open && repeated);
        serve_open_stream("{\"rc\":1}");
    } else if (!relink && elapsed >= 2000 && serve_phone_open) {
        serve_link_registered = false;
        audio_stream_reset();
        audio_stream_run();
        struct audio_status mic;
        audio_status(&mic);
        assert(!phone_open && !mic.dsp && !alone_open && dsp_trial_serving());
        serve_phone_open = false;
    }
    if (serve_phone_open) audio_stream_run();
}

static void serve_stall_reader(bool removing)
{
    assert(serve_phone_open && phone_open && codec && !serve_release_ms);
    uint8_t packet[AUDIO_DSP_OPUS_BYTES];
    us = (serve_window_ms + 12999) * 1000;
    assert(dsp_trial_serving() && audio_read_opus(packet) == -EAGAIN);
    us += 1000;
    assert(!dsp_trial_serving());
    if (!removing) assert(audio_read_opus(packet) == -EIO);
    /* During Remove the real stream must close and report CLOSED even with
     * the worker suspended inside the service mutex. */
    audio_stream_run();
    assert(!phone_open && serve_closed == 1 && audio_read_opus(packet) == -EPIPE);
    assert(!alone_open && !serve_alone_starts && !audio_dsp_trial_waiters());
    assert(trial_state_is("serve", 0, 2).part == (removing ? 3u : 1u));
    serve_phone_open = false;
    serve_hung = true;
    serve_codec_stop_due = 0;
}

static void follow_request(const char *json)
{
    printf("follow request ms=%lu %s\n", (unsigned long)boot_time_ms(), json);
    audio_stream_request(json, strlen(json));
}

/* Called by the peer clock while audio_stream_run is blocked in the open.
 * Queue the app's requests without running the stream a second time. */
static void follow_queue_late(void)
{
    unsigned elapsed = boot_time_ms() - follow_asked;
    if (!follow_late_closed && elapsed >= 2000) {
        assert(elapsed == 2000 && !phone_open);
        follow_late_closed = true;
        follow_request(follow_close);
    }
    if (!follow_late_mono && elapsed >= 2300) {
        assert(elapsed == 2300 && follow_late_closed && !phone_open);
        follow_late_mono = true;
        follow_request(follow_mono);
    }
}

static void follow_open(const char *json, bool queued)
{
    follow_asked = boot_time_ms();
    follow_open_number++;
    follow_source = json == follow_mono ? AUDIO_ARRAY : AUDIO_BOTH;
    follow_pickup = strstr(json, "\"around\"") ? AUDIO_AROUND : AUDIO_AHEAD;
    follow_rate = json == follow_stereo_0 ? 0 : json == follow_stereo_1 ? 1 : follow_source == AUDIO_BOTH ? 2 : 0;
    follow_waiting = !queued && json == follow_stereo;
    if (!queued) follow_request(json);
    audio_stream_run();
    if (follow_abandoned_case()) assert(!follow_attach_cycle && "abandoned switch let an open attach");
    follow_waiting = false;
}

static void follow_stream_close(bool queued)
{
    unsigned sent = phone_dsp + phone_alone;
    if (!queued) follow_request(follow_close);
    audio_stream_run();
    assert(!phone_open && phone_dsp + phone_alone == sent);
}

static void serve_follow_phone(void)
{
    if (!serve_window) return;
    unsigned elapsed = boot_time_ms() - serve_window_ms;
    bool initial_stereo = is("serve-follow-216");
    bool queue = follow_queue_case();
    bool sequence = is("serve-follow") || initial_stereo || is("serve-follow-late") || is("serve-follow-order") || queue;
    bool pickup_history = is("serve-follow-pickup-history");
    if (sequence) {
        if (!follow_open_number && elapsed == (initial_stereo ? 2600u : 300u)) {
            follow_open(follow_mono, false);
        } else if (elapsed == 3000) {
            follow_stream_close(false);
        } else if (elapsed == 3300) {
            follow_open(is("serve-rate-0") ? follow_stereo_0 : is("serve-rate-1") ? follow_stereo_1 : follow_stereo, false);
            assert(phone_open && !alone_open && follow_options == 1);
            if (is("serve-follow-late")) {
                assert(follow_late_closed && follow_late_mono && boot_time_ms() - follow_asked == 2505);
                follow_stream_close(true);
                follow_open(follow_mono, true);
            }
        } else if (!is("serve-follow-late") && elapsed == 8000) {
            follow_stream_close(false);
        } else if (!is("serve-follow-late") && elapsed == 8300) {
            follow_open(follow_mono, false);
        }
        if (queue && elapsed >= 4000 && !follow_pause_checked) {
            struct dsp_serve_report served;
            audio_dsp_serve_report(&served);
            if (!follow_pause_until) {
                assert(!served.overrun);
                follow_pause_until = elapsed + 960;
                follow_before_pause = served.two_handed;
                follow_pending = served.two_handed - follow_stereo_packets;
            }
            if (elapsed < follow_pause_until) return;
            unsigned depth = 480 / period, queued = served.two_handed - follow_before_pause + follow_pending;
            assert(queued >= 2 * depth - 1 && queued <= 2 * depth + 1);
            assert(served.overrun == queued - depth && "stereo queue must hold 480 ms");
            if (is("serve-rate-queue")) {
                follow_queue_last = get(fifo + 0x44);
                follow_queue_next = follow_queue_last - depth + 1;
            }
            printf("follow queue offered=%u overrun=%lu\n", queued, served.overrun);
            follow_pause_checked = true;
        }
        if ((elapsed == 1000 || elapsed == 6500) && !serve_closing) serve_poll(elapsed == 1000 ? "first" : "second");
    } else if (pickup_history) {
        if (!follow_open_number && elapsed == 300) follow_open(follow_stereo, false);
        else if (elapsed == 1000) follow_stream_close(false);
        else if (elapsed == 1300) follow_open(follow_ahead, false);
    } else if (is("serve-rate-change")) {
        if (elapsed == 300) follow_open(follow_stereo, false);
        else if (elapsed == 1300 || elapsed == 2500) follow_stream_close(false);
        else if (elapsed == 1600 || elapsed == 2800) follow_open(follow_stereo_0, false);
    } else if (is("serve-rate-second-window")) {
        if (elapsed == 300 || (follow_second_window && elapsed == 1800)) {
            bool own_rate = follow_second_window && elapsed == 300;
            follow_open(own_rate ? follow_stereo_0 : follow_stereo, false);
            struct dsp_serve_report served;
            audio_dsp_serve_report(&served);
            assert(phone_open && !alone_open);
            assert(served.switches == (own_rate ? 0u : 1u) && "second window must match its own rate");
        } else if (elapsed == 1500 || (follow_second_window && elapsed == 3000)) {
            follow_stream_close(false);
        }
    } else if (is("serve-rate-own-start") && elapsed == 3000) {
        follow_stream_close(false);
    } else if (!follow_open_number && elapsed == (is("serve-switch-expired") ? 3005u :
               is("serve-switch-expiring") ? 2990u : is("serve-switch-part-clock") ? 500u : 300u)) {
        follow_open(is("serve-follow-pickup") ? follow_ahead :
                    is("serve-rate-takeover-0") ? follow_stereo_0 : follow_stereo, false);
        if (follow_abandoned_case()) {
            assert(follow_late_closed && follow_late_mono && follow_abandoned_ms == 4000);
            if (is("serve-switch-abandoned-race")) assert(!phone_open && !alone_open);
            else assert(phone_open && alone_open);
            follow_stream_close(true);
            follow_open(follow_mono, true);
            assert(phone_open && alone_open);
        }
    }

    audio_stream_run();
}

static void serve_phone_step(void)
{
    if (follow) {
        serve_follow_phone();
        return;
    }
    bool early = is("serve-early"), stream = serve_stereo_stream();
    if (serve_hung) return;
    assert(dsp_trial_serving() == (serve_window && !serve_removed));
    if (is("serve-start-hang") || is("serve-capture-hang") || is("serve-announce-hang")) {
        if (is("serve-announce-hang") ? !serve_window : !serve_early) return;
        serve_pending_ms = boot_time_ms();
        int result = is("serve-capture-hang") ? audio_start(AUDIO_ARRAY, AUDIO_AHEAD) :
                                               audio_start_opus(AUDIO_ARRAY, AUDIO_AHEAD);
        assert(result == -EBUSY && !alone_open && !serve_alone_starts && !audio_dsp_trial_waiters());
        assert(boot_time_ms() - serve_pending_ms == (is("serve-announce-hang") ? 8000u : 7000u));
        serve_pending_ms = serve_codec_start_due = 0;
        serve_hung = true;
        return;
    }
    if (is("serve-capture-cancel")) {
        if (!serve_phone_opens && sink && frames >= 2) {
            assert(codec && !serve_release_ms);
            assert(!audio_start_opus(AUDIO_ARRAY, AUDIO_AHEAD));
            assert(alone_open && serve_release_verified && !audio_dsp_trial_waiters());
            serve_phone_opens++;
        }
        return;
    }
    if (!serve_window && !(early && serve_early)) return;
    unsigned elapsed = serve_window ? boot_time_ms() - serve_window_ms : 0;
    if ((is("serve-end-open") || is("serve-stall") || stream) && !serve_closing)
        assert(elapsed <= 3000 && "attached window missed its deadline");
    if (is("serve-silent") && !serve_closing)
        assert(elapsed <= 6000 && "attached window missed its deadline");
    bool reopen = is("serve-reopen"), stereo = is("serve-stereo") || stream || is("serve-overrun");
    bool overrun = is("serve-overrun") || is("serve-overrun-mono");
    struct dsp_trial_status trial;
    dsp_trial_status(&trial);
    if (!strcmp(trial.state, "serve"))
        assert(trial.part == (serve_closing ? 3u : !serve_window ? 0u : serve_phone_open ? 2u : 1u));
    if (is("serve-empty") || is("serve-gap")) return;
    if ((is("serve-stall") || is("serve-silent")) && elapsed == 2100) serve_poll("first");
    if (is("serve-silent") && elapsed == 5500) serve_poll("second");
    if (is("serve-idle")) {
        if (elapsed == 750) serve_poll("first");
        if (elapsed == 1750) {
            serve_poll("second");
            serve_script_connected = serve_link_registered = false;
            audio_stream_reset();
            audio_stream_run();
        }
        return;
    }
    if (is("serve-hang")) {
        if (!serve_hung && elapsed >= 600) {
            /* The worker is suspended at its sleep boundary while this thread advances the boot clock. */
            us = (serve_window_ms + 12999) * 1000;
            assert(dsp_trial_serving());
            us += 1000;
            assert(!dsp_trial_serving());
            assert(trial_state_is("serve", 0, 2).part == 1);
            serve_hung = true;
        }
        return;
    }
    if (is("serve-relink") || is("serve-mono")) {
        serve_mono_stream(elapsed, is("serve-relink"));
        return;
    }
    if (is("serve-hang-window") || is("serve-hang-removal")) {
        if (!serve_phone_open && elapsed >= 500) serve_open_stream("{\"rc\":1}");
        if (is("serve-hang-window") ? elapsed >= 600 : serve_closing) {
            serve_stall_reader(serve_closing);
            return;
        }
    }
    bool opening = !serve_phone_opens ? (early || elapsed >= 500) :
                   reopen && serve_phone_opens == 1 && elapsed >= 1500;
    if (!serve_phone_open && opening) {
        enum audio_source asked = stereo ? AUDIO_BOTH : AUDIO_ARRAY;
        if (stream) {
            serve_around = is("serve-stream");
            request(serve_around ? "{\"rc\":1,\"ch\":2,\"pickup\":\"around\",\"rate\":0,\"lag\":500}" :
                                   "{\"rc\":1,\"ch\":2,\"pickup\":\"ahead\",\"rate\":0,\"lag\":500}");
            struct audio_stream_status status;
            audio_stream_status(&status);
            assert(status.open && status.dsp && status.rate == 0 && status.channels == 2);
            report_command("{}");
            assert(strstr(report_json, "\"path\":\"DSP\""));
        } else {
            assert(!audio_start_opus(asked, is("serve-stereo") ? AUDIO_AROUND : AUDIO_AHEAD));
        }
        serve_phone_open = true;
        serve_phone_opens++;
        struct audio_status mic;
        audio_status(&mic);
        assert(mic.running && mic.dsp == !early);
        if (is("serve-stereo")) {
            audio_set_pickup(AUDIO_AHEAD);
            audio_set_pickup(AUDIO_AROUND);
            assert(!mode_changes);
        }
    }
    if (!serve_phone_open) return;
    if (stream) {
        if (elapsed == 750) serve_poll("first");
        if (elapsed == 1750) serve_poll("second");
        if (is("serve-link-refused") && elapsed == 1500) {
            request("{\"rc\":1,\"ch\":2,\"pickup\":\"around\"}");
            serve_around = true;       /* Only the stream changes pickup until Alone takes over. */
            assert(!mode_changes && up_mode == 2);
        }
        audio_stream_run();
        return;
    }
    if ((reopen && serve_phone_opens == 1 && elapsed >= 1000) ||
        ((reopen || stereo || overrun) && elapsed >= 2000)) {
        audio_stop();
        serve_phone_open = false;
        uint8_t packet[AUDIO_DSP_OPUS_BYTES];
        assert(audio_read_opus(packet) == -EPIPE);
        return;
    }
    if (alone_open) {
        int16_t samples[2 * AUDIO_FRAME];
        assert(audio_read(samples, 20) == 0);
        serve_alone_reads++;
        return;
    }
    if (overrun && elapsed < 1500) return;
    uint8_t packet[AUDIO_DSP_OPUS_BYTES];
    int result = audio_read_opus(packet);
    /* Frame 16 is read at 905 ms. The worker polls after the phone on each tick. */
    if ((is("serve-stall") || is("serve-silent")) && elapsed > 905 &&
        elapsed <= (is("serve-stall") ? 2600u : 6000u)) {
        assert(result == -EAGAIN && trial.part == 2 && serve_last_packet == 16 && !serve_alone_starts);
    }
    if (!result) {
        /* The oldest packet left: 24 are kept with two channels, 8 with one (480 ms of sound either way). */
        if (overrun && !serve_phone_packets)
            assert(packet[sizeof packet - 1] == get(fifo + 0x44) - (stereo ? 23 : 7));
        serve_check_packet(packet);
        serve_phone_packets++;
    } else if (result == -EAGAIN) {
        if (serve_closing) serve_phone_retries++;
    } else if (result == -ENOTSUP) {
        assert(serve_closing && !codec && alone_open && serve_release_verified && !serve_phone_takeovers);
        serve_phone_takeovers++;
        assert(audio_read_opus(packet) == -EPIPE);
    } else {
        assert(result == -EIO && is("serve-release-failed") && !alone_open);
        serve_phone_errors++;
        serve_phone_open = false;
        audio_stop();
    }
}

static void *serve_phone(void *arg)
{
    pthread_mutex_lock(&serve_mutex);
    while (!serve_phone_quit) {
        while (!serve_phone_turn && !serve_phone_quit) pthread_cond_wait(&serve_turn, &serve_mutex);
        if (serve_phone_quit) break;
        serve_on_phone = true;
        pthread_mutex_unlock(&serve_mutex);
        serve_phone_step();
        pthread_mutex_lock(&serve_mutex);
        serve_on_phone = serve_phone_turn = false;
        pthread_cond_signal(&serve_turn);
    }
    pthread_mutex_unlock(&serve_mutex);
    return arg;
}

static void check_later_capture(bool restart)
{
    assert(!audio_dsp_trial_waiters());
    if (restart) {
        step(DSP_TRIAL_STOP, 0, "stop", 5);
        trial_state_is("down", 0, 5);
        step(DSP_TRIAL_LADDER, 0, "ladder", 6);
        trial_state_is("up", 0, 6);
    }
    step(DSP_TRIAL_CAPTURE, 1, "capture", 7);
    trial_state_is("up", 0, 7);
    assert(!audio_dsp_trial_waiters() && !source && !codec);
}

static void run_follow_window(unsigned post_window_ticks)
{
    puts("serve trace begin");
    serve_window = serve_closing = serve_removed = serve_phone_quit = false;
    assert(!pthread_create(&serve_phone_thread, NULL, serve_phone, NULL));
    serve_phone_running = true;
    dsp_trial_run();
    serve_removed = true;
    assert(!dsp_trial_serving());
    for (unsigned i = 0; i < post_window_ticks; i++) io_sleep_ms(5);
    serve_phone_running = false;
    pthread_mutex_lock(&serve_mutex);
    serve_phone_quit = true;
    pthread_cond_signal(&serve_turn);
    pthread_mutex_unlock(&serve_mutex);
    pthread_join(serve_phone_thread, NULL);
    assert(!audio_dsp_trial_waiters() && !sink && !codec && !allocated);
}

static int serve_follow_checks(void)
{
    serve_case = follow = true;
    bool order = is("serve-follow-order"), late = is("serve-follow-late");
    bool first_stereo = is("serve-follow-216"), pickup = is("serve-follow-pickup");
    bool own_start = is("serve-rate-own-start"), rate_change = is("serve-rate-change");
    bool takeover = follow_takeover_case(), takeover_0 = is("serve-rate-takeover-0");
    bool second_window = is("serve-rate-second-window"), stamp_late = is("serve-rate-late");
    bool odd_headers = is("serve-rate-odd-header") || is("serve-rate-odd-prefix");
    bool rate_packets = is("serve-rate-celt") || odd_headers || is("serve-rate-odd-size") || stamp_late;
    bool pickup_history = is("serve-follow-pickup-history"), abandoned = follow_abandoned_case();
    bool expired = is("serve-switch-expired"), expiring = is("serve-switch-expiring");
    bool odd_first = is("serve-switch-odd-first"), stop_fault = is("serve-switch-stop-fault");
    bool start_fault = is("serve-switch-start-fault"), timeout = is("serve-switch-timeout");
    bool source_timeout = is("serve-switch-source-timeout");
    bool part_clock = is("serve-switch-part-clock");
    bool sequence = is("serve-follow") || order || first_stereo || late || follow_queue_case();
    if (order) {
        puts("follow capture low");
        follow_low = true;
        report_command("{\"d3\":\"ladder\",\"request\":1,\"sysfreq\":0}");
        dsp_trial_run();
        trial_state_is("up", 0, 1);
        report_command("{\"d3\":\"capture\",\"seconds\":5,\"request\":2,\"sysfreq\":0}");
        dsp_trial_run();
        trial_state_is("up", 0, 2);
        step(DSP_TRIAL_STOP, 0, "stop", 3);
        follow_low = false;
    }
    step(DSP_TRIAL_LADDER, 0, "ladder", 1);
    if (order) {
        puts("follow capture high");
        step(DSP_TRIAL_CAPTURE, 5, "capture", 3);
        trial_state_is("up", 0, 3);
        assert(boots == 2 && cycles == 4);
    }
    report_command(sequence ? (first_stereo ?
                   "{\"d3\":\"serve\",\"seconds\":12,\"ch\":2,\"pickup\":\"around\",\"request\":2}" :
                   "{\"d3\":\"serve\",\"seconds\":12,\"request\":2}") : own_start || takeover_0 ?
                   "{\"d3\":\"serve\",\"seconds\":8,\"ch\":2,\"pickup\":\"around\",\"request\":2}" : pickup ?
                   "{\"d3\":\"serve\",\"seconds\":3,\"ch\":2,\"pickup\":\"around\",\"request\":2}" : expired || expiring || odd_first ?
                   "{\"d3\":\"serve\",\"seconds\":3,\"request\":2}" :
                   abandoned ? "{\"d3\":\"serve\",\"seconds\":20,\"request\":2}" :
                   "{\"d3\":\"serve\",\"seconds\":8,\"request\":2}");
    assert(trial_state_is("serve", 0, 2).part == 0);
    run_follow_window(takeover ? 80 : 20);
    struct dsp_serve_report served;
    audio_dsp_serve_report(&served);
    int error = stop_fault || source_timeout ? -ETIMEDOUT : start_fault || timeout || abandoned ? -ECANCELED :
                odd_first ? -EIO : 0;
    assert(served.error == error);
    trial_state_is("up", error, 2);
    assert(served.opens == (sequence || rate_change ? 3u : pickup_history ? 2u :
                            pickup || odd_first || part_clock || own_start || rate_packets || takeover || second_window ? 1u : 0u));
    assert(served.switches == (first_stereo ? 3u : sequence || pickup_history || rate_change ? 2u :
                               expired || takeover_0 ? 0u : 1u));
    assert(source == stop_fault && !serve_closed);
    assert(follow_events == (sequence || rate_change ? 3u : pickup_history || is("serve-switch-abandoned") ? 2u : !stop_fault));
    assert((phone_alone > 0) == !(stop_fault || own_start || second_window));
    assert(!phone_dsp == !(sequence || pickup || pickup_history || odd_first || part_clock || own_start ||
                          rate_change || rate_packets || takeover || second_window));
    if (part_clock) assert(part_clock_live_ms == 501 && served.one_ms == part_clock_live_ms);
    if (abandoned) assert(serve_release_verified && !phone_dsp && phone_open && alone_channels == 1);
    if (source_timeout) assert(serve_release_verified && removed == 2 && serve_alone_starts == 1);
    if (sequence) {
        assert(follow_closes == 2 && follow_mono_packets >= 13);
        if (late) assert(!follow_stereo_ms);
        else assert(follow_stereo_ms && follow_stereo_ms < 2000);
        printf("follow mono packets in 3000 ms from open handling=%u\n", follow_mono_packets);
        if (is("serve-follow")) {
            enum { DUE = (3000 - 300) / 60 };
            assert(follow_wake_packets * 10 >= DUE * 9);
            assert(follow_stereo_forms == 7 && !served.odd);
            printf("follow wake packets=%u due=%u\n", follow_wake_packets, DUE);
        }
    }
    if (rate_packets) {
        assert(served.window_ms == 8000 && served.two_rate == 2 && served.stamp[0] == 60);
        if (stamp_late) {
            assert(served.stamp[2] == 130);
            assert(served.ts_gaps == 1 && "only the 130 ms stamp step is late");
        }
        assert(follow_stereo_packets == served.two_frames && served.two_frames == served.two_handed);
        assert(served.odd == (odd_headers ? served.two_frames + 1 : is("serve-rate-odd-size")));
        printf("follow stereo packets=%u\n", follow_stereo_packets);
    }
    if (is("serve-rate-queue")) {
        assert(follow_queue_last && follow_queue_next == follow_queue_last + 1);
        printf("follow queue kept=%u..%u\n", follow_queue_last - 7, follow_queue_last);
    }
    if (takeover) {
        struct audio_stream_status stream;
        audio_stream_status(&stream);
        assert(served.takeover == 0 && serve_alone_starts == 1 && phone_alone >= 5);
        assert(stream.open && !stream.dsp && stream.restarts == 1 && stream.rate == follow_rate);
        assert(stream.channels == 2 && stream.pickup == AUDIO_AROUND);
        assert(stream.bound == (takeover_0 ? 25 : 9));
        assert(stream.packets == phone_dsp + phone_alone);
        printf("follow takeover packets=%u rate=%u bound=%u\n", phone_alone, stream.rate, stream.bound);
    }
    if (second_window) {
        assert(served.n == 1 && served.kind == 2 && served.two_rate == 2 && !phone_open);
        serve_poll("retained");
        puts("serve trace end");
        follow_second_window = true;
        report_command("{\"d3\":\"serve\",\"seconds\":4,\"ch\":2,\"pickup\":\"around\",\"request\":3}");
        assert(trial_state_is("serve", 0, 3).part == 0);
        run_follow_window(20);
        trial_state_is("up", 0, 3);
        audio_dsp_serve_report(&served);
        assert(boots == 1 && served.n == 2 && served.ch == 2 && served.kind == 2 && served.two_rate == 2);
        assert(served.error == 0 && served.opens == 2 && served.switches == 1);
        assert(follow_events == 3 && follow_options == 3 && follow_closes == 3 && !phone_open && !phone_alone);
        assert(!source && !serve_closed);
    }
    serve_poll("final");
    puts("serve trace end");
    if (own_start) {
        /* Exercise a non-serve stereo recorder before a mono capture could
         * hide a stale rate, then check the ordinary capture step as well. */
        puts("follow capture after serve");
        follow = false;
        follow_capture_after = true;
        smf_capture_begin();
        assert(!audio_dsp_trial_stereo());
        smf_trial_capture_end();
        check_later_capture(false);
    }
    if (phone_open) request(follow_close);
    printf("PASS: %s\n", scenario);
    return 0;
}


static int serve_trial_checks(void)
{
    if (!strncmp(scenario, "serve-follow", 12) || !strncmp(scenario, "serve-switch-", 13) ||
        !strncmp(scenario, "serve-rate-", 11))
        return serve_follow_checks();
    serve_case = true;
    bool low = is("serve-no-hold"), early = is("serve-early");
    bool rejected = is("serve-refused"), capture = is("serve-capture-cancel") || is("serve-capture-hang");
    bool pending = is("serve-start-hang") || is("serve-capture-hang") || is("serve-announce-hang");
    bool reader = is("serve-hang-window") || is("serve-hang-removal");
    bool fault = is("serve-fault") || is("serve-release-failed");
    bool empty = is("serve-empty") || is("serve-all-odd"), gap = is("serve-gap") || is("serve-odd-gaps");
    bool stream = serve_stereo_stream(), around = is("serve-stereo") || is("serve-stream");
    bool stereo = around || stream || is("serve-overrun"), relink = is("serve-relink");
    assert(!dsp_trial_serving());
    if (is("serve-idle")) serve_poll("before");
    if (is("serve-report-max")) {
        report_maximum = true;
        serve_poll("maximum");
        return 0;
    }
    report_command(low ? "{\"d3\":\"ladder\",\"request\":1,\"sysfreq\":0}" : "{\"d3\":\"ladder\",\"request\":1}");
    dsp_trial_run();
    trial_state_is("up", 0, 1);
    unsigned stores = store_count, sends = serve_smf_count, lines = attempted;
    if (is("serve-parse")) {
        static const char *const invalid[] = {
            "\"seconds\":0", "\"seconds\":121", "\"ch\":2", "\"seconds\":\"3\"", "\"seconds\":3,\"ch\":0",
            "\"seconds\":3,\"ch\":3", "\"seconds\":3,\"ch\":\"2\"", "\"seconds\":3,\"pickup\":\"ahead\"",
            "\"seconds\":3,\"ch\":2,\"pickup\":\"side\"", "\"seconds\":3,\"ch\":2,\"pickup\":null",
            "\"seconds\":3,\"ch\":2,\"pickup\":\"around", "\"seconds\":3,\"ch\" : false",
            "\"seconds\":3,\"ch\":", "\"seconds\":3,\"ch\":1,\"pickup\":\"around\"",
            "\"seconds\":3,\"ch\":2,\"pickup\":3", "\"seconds\":3,\"ch\":2,\"pickup\" : \"ahead\"",
            "\"seconds\":3,\"ch\":4294967297", "\"seconds\":4294967297", "\"seconds\":99999999999999999999",
        };
        for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; i++) {
            char json[128];
            snprintf(json, sizeof json, "{\"d3\":\"serve\",\"request\":2,%s}", invalid[i]);
            report_command(json);
            trial_state_is("up", -EINVAL, 2);
            assert(store_count == stores && serve_smf_count == sends && attempted == lines);
        }
        report_command("{\"seconds\":\"3\",\"request\":2,\"d3\":\"serve\"}");
        trial_state_is("up", -EINVAL, 2);
        assert(store_count == stores && serve_smf_count == sends && attempted == lines);
        static const char *const valid[] = {
            "{\"d3\":\"serve\",\"seconds\":120,\"request\":7}",
            "{\"d3\":\"serve\",\"seconds\":120,\"request\":7,\"extra\":true}",
            "{\"d3\":\"serve\",\"d3\":\"stop\",\"seconds\":120,\"request\":7}",
            "{\"d3\":\"serve\",\"seconds\":120,\"ch\":2,\"request\":7}",
            "{\"d3\":\"serve\",\"seconds\":120,\"ch\":2,\"pickup\":\"ahead\",\"request\":7}",
        };
        for (unsigned i = 0; i < sizeof valid / sizeof *valid; i++) {
            report_command(valid[i]);
            assert(trial_state_is("serve", 0, 7).part == 0);
            dsp_trial_run();
            trial_state_is("up", 0, 7);
            struct dsp_serve_report served;
            audio_dsp_serve_report(&served);
            assert(channels == (i < 3 ? 1u : 2u) && served.window_ms == 120000 && !served.opens);
        }
        report_command("{\"d3\":\"stop\",\"d3\":\"serve\",\"seconds\":120,\"request\":8}");
        trial_state_is("stop", 0, 8);
        puts("PASS: serve-parse");
        return 0;
    }
    if (is("serve-capture-failed")) {
        step(DSP_TRIAL_CAPTURE, 1, "capture", 2);
        trial_state_is("up", -ETIMEDOUT, 2);
        assert(source && !codec && forced_codec_stop && !dsp_stop_fault());
        assert(audio_start(AUDIO_ARRAY, AUDIO_AHEAD) == -EIO);
        report_command("{\"d3\":\"serve\",\"seconds\":1,\"request\":3}");
        dsp_trial_run();
        trial_state_is("up", -EIO, 3);
        assert(audio_start_opus(AUDIO_ARRAY, AUDIO_AHEAD) == -EIO);
        assert(!serve_alone_starts && !alone_open && source);
        check_later_capture(true);
        serve_on_phone = true;
        assert(!audio_start_opus(AUDIO_ARRAY, AUDIO_AHEAD) && alone_open);
        audio_stop();
        serve_on_phone = false;
        puts("PASS: serve-capture-failed");
        return 0;
    }
    report_command(capture ? "{\"d3\":\"capture\",\"seconds\":3,\"request\":2}" :
                   relink || is("serve-silent") ? "{\"d3\":\"serve\",\"seconds\":6,\"request\":2}" :
                   around ? "{\"d3\":\"serve\",\"seconds\":3,\"ch\":2,\"pickup\":\"around\",\"request\":2}" :
                   stereo ? "{\"d3\":\"serve\",\"seconds\":3,\"ch\":2,\"pickup\":\"ahead\",\"request\":2}" :
                            "{\"d3\":\"serve\",\"seconds\":3,\"request\":2}");
    if (low) {
        trial_state_is("up", -EPERM, 2);
        assert(store_count == stores && serve_smf_count == sends && attempted == lines + 1);
        puts("PASS: serve-no-hold");
        return 0;
    }
    assert(trial_state_is(capture ? "capture" : "serve", 0, 2).part == 0);
    puts("serve trace begin");
    assert(!pthread_create(&serve_phone_thread, NULL, serve_phone, NULL));
    serve_phone_running = true;
    dsp_trial_run();
    serve_removed = true;
    assert(!dsp_trial_serving());
    if (is("serve-hang")) assert(serve_hung);
    struct dsp_trial_status status;
    dsp_trial_status(&status);
    assert(!strcmp(status.state, "up") && (capture || status.part == 3) && status.up && status.request == 2);
    bool cancelled = early || rejected || is("serve-capture-cancel");
    bool no_fifo = early || rejected || is("serve-start-hang") || is("serve-capture-hang");
    assert(status.error == (is("serve-bad-order") ? -EOVERFLOW : serve_bad_address() ? -EBADMSG :
                            cancelled ? -ECANCELED : fault || empty || gap || is("serve-announce-hang") ? -EIO :
                            pending || is("serve-hang-removal") ? -ETIMEDOUT : 0));
    assert(removed == 1 && freed == !no_fifo && !source && !codec && !sink && !allocated && cpu_running);
    assert(channels == (stereo ? 2u : 1u) && up_mode == (around ? 3u : stereo ? 2u : 4u));
    if (!no_fifo) {
        unsigned read = get(fifo + 0x44);
        assert(read <= frames && frames <= read + 1);
        assert(frame_bytes == (serve_bad_address() ? 512u : is("serve-all-odd") ? 200u : stereo ? 248u : 240u));
    }
    for (unsigned i = 0; i < 20; i++) io_sleep_ms(5);
    serve_phone_running = false;
    pthread_mutex_lock(&serve_mutex);
    serve_phone_quit = true;
    pthread_cond_signal(&serve_turn);
    pthread_mutex_unlock(&serve_mutex);
    pthread_join(serve_phone_thread, NULL);
    assert(!audio_dsp_trial_waiters());
    if (pending || reader) {
        assert(serve_hung && !serve_alone_starts && !alone_open && !serve_phone_open);
        assert(serve_closed == reader && serve_phone_opens == reader);
        if (is("serve-hang-removal")) assert(!serve_release_verified);
    } else if (capture) {
        assert(serve_phone_opens == 1 && serve_alone_starts == 1 && alone_open && serve_release_verified);
        audio_stop();
    } else if (stream || relink) {
        struct audio_stream_status stream_status;
        audio_stream_status(&stream_status);
        assert(phone_alone && stream_status.open && !stream_status.dsp && stream_status.restarts == 1);
        assert((phone_dsp == 0) == is("serve-all-odd"));
        if (relink) {
            assert(serve_phone_opens == 2 && stream_status.opens == 2 && serve_alone_starts == 1);
            assert(status.unsent == lost && line_in == line_out && !serve_script_connected);
            serve_link_registered = false;
            audio_stream_reset();
            audio_stream_run();
            serve_link_registered = serve_script_connected = true;
        } else {
            struct dsp_serve_report served;
            audio_dsp_serve_report(&served);
            assert(phone_open && !serve_closed && serve_alone_starts == 1 && serve_release_verified);
            assert(stream_status.channels == 2 && stream_status.rate == 0 && stream_status.opens == 1);
            assert(stream_status.pickup == (serve_around ? AUDIO_AROUND : AUDIO_AHEAD));
            assert(served.handed == phone_dsp && stream_status.packets == phone_dsp + phone_alone);
            assert(served.refused == (is("serve-link-refused") ? 11u : 0u));
            assert(stream_status.dropped == (is("serve-link-refused") ? 11 + 3 + phone_alone - 1 : 0));
            request("{\"rc\":2}");
        }
        report_command("{}");
        assert(strstr(report_json, "\"path\":\"Alone\""));
    } else if (is("serve-release-failed")) {
        assert(serve_release_verified && source_remove_due);
        assert(serve_phone_errors == 1 && serve_phone_retries && !serve_alone_starts && !serve_phone_takeovers);
        serve_poll("final");
        report_command("{\"d3\":\"serve\",\"seconds\":1,\"request\":3}");
        dsp_trial_run();
        trial_state_is("up", -EIO, 3);
        serve_poll("next");
    } else if (is("serve-end-open") || is("serve-stall") || is("serve-silent") || fault || early) {
        assert(serve_alone_starts == 1 && serve_alone_reads > 0 && serve_phone_takeovers == !early);
        assert(early || serve_phone_retries);
        if (is("serve-stall")) assert(serve_last_packet > 17 && serve_phone_packets == frames - 9);
        if (is("serve-silent")) assert(serve_last_packet == 16 && serve_phone_packets == 7);
        audio_stop();
    } else {
        assert(!serve_alone_starts && !alone_open && !serve_phone_takeovers && !serve_phone_open);
        bool no_phone = is("serve-idle") || is("serve-hang") || empty || gap || rejected;
        assert(serve_phone_opens == (is("serve-reopen") ? 2u : !no_phone));
        if (is("serve-mono")) assert(phone_dsp && !phone_alone);
    }
    if (is("serve-idle")) {
        assert(lost && status.unsent == lost && line_in == line_out && !serve_link_registered);
        serve_link_registered = serve_script_connected = true;
    }
    if (!is("serve-release-failed")) serve_poll("final");
    printf("serve phone packets=%u retries=%u takeovers=%u errors=%u alone=%u\n",
           serve_phone_packets, serve_phone_retries, serve_phone_takeovers, serve_phone_errors, serve_alone_reads);
    puts("serve trace end");
    if (pending || reader || capture) check_later_capture(is("serve-hang-removal"));
    step(DSP_TRIAL_STOP, 0, "stop", 4);
    trial_state_is("down", 0, 4);
    if (is("serve-idle")) serve_poll("retained");
    printf("PASS: %s\n", scenario);
    return 0;
}

static int clock_trial_checks(void)
{
    trace_clock = true;
    clock_refused = is("clock-refused");
    bool low = is("clock-skip");
    const char *fault = is("clock-stop-fault") ? "stop-readback" : NULL;
    if (low) {
        report_command("{\"d3\":\"ladder\",\"request\":90,\"sysfreq\":1}");
        trial_state_is("waiting", -EINVAL, 90);
        report_command("{\"d3\":\"ladder\",\"request\":91,\"sysfreq\":\"0\"}");
        trial_state_is("waiting", -EINVAL, 91);
        assert(!attempted && !store_count && !clock_requests);
    }
    report_command(low ? "{\"d3\":\"ladder\",\"request\":1,\"sysfreq\":0}" : "{\"d3\":\"ladder\",\"request\":1}");
    trial_state_is("ladder", 0, 1);
    dsp_trial_run();
    if (clock_refused || is("clock-stuck")) {
        struct dsp_trial_status status = trial_state_is("down", clock_refused ? -EIO : -EPERM, 1);
        assert(status.rung == (clock_refused ? 0u : 1u) && !store_count && !copied && !sleep_held && !dsp_clock_held());
        assert(clock_requests == 1 && clock_releases == !clock_refused);
        refused(DSP_TRIAL_STOP, 0, "down", -ENODEV);
        puts("PASS: trial start ended before touching HiFi4");
        return 0;
    }
    assert(trial_state_is("up", 0, 1).rung == 10);
    assert(dsp_clock_held() == !low && clock_requests == !low);
    if (low) {
        report_command("{\"d3\":\"capture\",\"request\":2,\"seconds\":1,\"sysfreq\":0}");
        dsp_trial_run();
        trial_state_is("up", 0, 2);
        assert(!dsp_trial_skip_sysfreq());
        report_command("{\"d3\":\"capture\",\"request\":3,\"seconds\":1}");
        dsp_trial_run();
        trial_state_is("up", 0, 3);
        assert(!sysfreq_requests && skipped_cycles == 4);
    }
    step(DSP_TRIAL_STOP, 0, "stop", 4);
    trial_state_is("down", fault ? -EIO : 0, 4);
    assert(dsp_clock_held() == !!fault && clock_releases == (!low && !fault));
    unsigned lines = attempted, writes = store_count, releases = clock_releases;
    assert(dsp_stop() == (fault ? -EIO : 0));
    assert(attempted == lines && store_count == writes && clock_releases == releases);
    if (fault) refused(DSP_TRIAL_LADDER, 0, "down", -EIO);
    puts("PASS: trial start and stop clock lifetime");
    return 0;
}

static void wfi_refused(int seconds, const char *state, int error)
{
    unsigned writes = store_count, lines = attempted, time = us;
    bool no_wfi = dsp_trial_no_wfi();
    assert(!dsp_trial_queue(DSP_TRIAL_WFI, seconds, 99, false, 0, false));
    trial_state_is(state, error, 99);
    assert(store_count == writes && attempted == lines + 1 && us == time);
    assert(notified == attempted - lost && dsp_trial_no_wfi() == no_wfi);
}

static int banks24_checks(void)
{
    bool down = is("banks24-down"), locked = !is("banks24-lock");
    if (down) {
        step(DSP_TRIAL_LADDER, 0, "ladder", 1);
        refused(DSP_TRIAL_BANKS24, 0, "up", -EBUSY);
        step(DSP_TRIAL_STOP, 0, "stop", 2);
    }
    assert(!cpu_running && !sleep_held);

    regs[0x80090 / 4] = 0x8077f234;
    regs[0x80094 / 4] = 0x4112a567;
    regs[0x8516c / 4] &= ~0x20002000;
    regs[0x85174 / 4] &= ~8u;
    static uint32_t expected[sizeof regs / sizeof *regs];
    memcpy(expected, regs, sizeof regs);
    if (locked) {
        expected[0x80090 / 4] = 0xff770034;
        expected[0x80094 / 4] = 0xff120067;
        expected[0x8516c / 4] = 0x60006040;
        expected[0x85174 / 4] |= 8;
    }
    uint8_t shared[sizeof ics], resource[sizeof tunnel];
    memcpy(shared, ics, sizeof ics);
    memcpy(resource, tunnel, sizeof tunnel);
    puts("banks trace begin");
    step(DSP_TRIAL_BANKS24, 0, "banks24", 3);
    puts("banks trace end");
    struct dsp_trial_status status = trial_state_is(down ? "down" : "waiting", locked ? 0 : -ETIMEDOUT, 3);
    assert(!status.up && status.rung == (down ? 10 : 0) && status.part == (down ? 6 : 0));
    assert(!cpu_running && !sleep_held && !memcmp(regs, expected, sizeof regs));
    assert(!memcmp(shared, ics, sizeof ics) && !memcmp(resource, tunnel, sizeof tunnel));

    if (is("banks24-waiting")) {
        step(DSP_TRIAL_LADDER, 0, "ladder", 4);
        trial_state_is("up", 0, 4);
        step(DSP_TRIAL_STOP, 0, "stop", 5);
        trial_state_is("down", 0, 5);
        assert(regs[0x80090 / 4] == expected[0x80090 / 4] && regs[0x80094 / 4] == expected[0x80094 / 4]);
        assert(regs[0x8516c / 4] == expected[0x8516c / 4] && regs[0x85174 / 4] == (expected[0x85174 / 4] | 0x10));
    }
    printf("PASS: D1-T %s, %u attempted lines, %u unsent\n", scenario, attempted, lost);
    return 0;
}

static void exchange_checks(unsigned rounds)
{
    regs[SLEEP_CMU] = 0xf249;
    regs[GRANT_CMU] = 0x7a0e;
    ack_ap(5);
    for (unsigned i = 0; i < rounds; i++) {
        nvic_pending[7] = true;   /* arming retires stale NVIC state */
        printf("exchange %s begin\n", i & 1 ? "81" : "80");
        request_sleep(0x80 | (i & 1), 0x900000);
        printf("exchange %s end\n", i & 1 ? "81" : "80");
        assert(parked && !irq[78] && irq[7] && (sleep_held & SLEEP_DSP));
        if (i == 0) {
            assert(!dsp_host_link_notify(ids_now[2]));
            assert(wake_at == us + 200);
        } else {
            wake_at = us + 200;    /* peer's timer wake source */
        }
        nvic_pending[78] = true;
        us = wake_at;
        puts("exchange wake begin");
        peer_wake();
        puts("exchange wake end");
        assert(!parked && !sleep_request && irq[78] && !irq[7] && wake_irqs == i + 1);
        assert(regs[SLEEP_CMU] == 0xf249 && regs[GRANT_CMU] == 0x7a0e);
    }
    ack_ap(5);
}

static int exchange_fault(const char *kind)
{
    if (is("sleep-in-reset")) {
        cpu_running = false;
        doorbell |= 0x800;
        raise_sleep_line(78);
        assert((doorbell & 0x800) && !irq[78] && !dsp_link_error());
        cpu_running = true;
    } else if (is("sleep-no-status")) {
        doorbell |= 0x800;
        raise_sleep_line(78);
        assert(!(doorbell & 0x800) && irq[78] && !irq[7] && !dsp_link_error());
    } else {
        unsigned fast = fast_ticks;
        blocked_iomux = is("sleep-lock");
        uint8_t req = is("sleep-request") ? 1 : is("sleep-mode") ? 0x84 : 0x81;
        request_sleep(req, is("sleep-status") ? 0x100000 : 0x900000);
        if (is("wake-lock") || is("wake-request") || is("wake-zero")) {
            assert(irq[7]);
            blocked_iomux = is("wake-lock");
            if (is("wake-lock")) fast = fast_ticks;
            if (is("wake-request")) sleep_request = 1;
            if (is("wake-zero")) sleep_request = 0;
            peer_wake();
        }
        blocked_iomux = false;
        if (is("sleep-lock") || is("wake-lock")) assert(fast_ticks - fast == 6006);
        assert(!irq[78] && !irq[7] && !sleep_clears && parked);
    }
    int fault = dsp_link_error();
    if (kind) {
        assert(fault && !strcmp(dsp_reason(fault), kind));
        dsp_trial_run();
        trial_state_is("down", fault, 99);
    } else {
        assert(!fault);
        step(DSP_TRIAL_STOP, 0, "stop", 8);
    }
    assert(!irq[78] && !irq[7] && !sleep_vectors[78] && !sleep_vectors[7] && !sleep_request && !cpu_running);
    assert(!sleep_held && !dsp_stop_fault());
    if (is("sleep-mode")) {
        step(DSP_TRIAL_LADDER, 0, "ladder", 9);
        trial_state_is("up", 0, 9);
        step(DSP_TRIAL_STOP, 0, "stop", 10);
    }
    printf("PASS: D1-S %s\n", scenario);
    return 0;
}

static int trial_checks(void)
{
    trial_state_is("waiting", 0, 0);
    assert(!kicked && !copied && !codec && !dsp_trial_no_wfi());
    trace_stores = true;
    dsp_trial_init(trial_line, trial_notify, trial_wake);
    dsp_trial_run();
    refused(DSP_TRIAL_STOP, 0, "waiting", -ENODEV);
    refused(DSP_TRIAL_CAPTURE, 1, "waiting", -ENODEV);
    refused(DSP_TRIAL_CAPTURE, 0, "waiting", -EINVAL);
    refused(DSP_TRIAL_CAPTURE, 21, "waiting", -EINVAL);
    refused(DSP_TRIAL_INVALID, 0, "waiting", -EINVAL);
    assert(!store_count && !attempted && !sleep_held);
    if (!strncmp(scenario, "banks24-", 8)) return banks24_checks();
    if (!strncmp(scenario, "clock-", 6)) return clock_trial_checks();
    if (!strncmp(scenario, "serve-", 6)) return serve_trial_checks();
    if (is("wfi")) wfi_refused(15, "waiting", -ENODEV);

    if (is("ok")) {
        request("{\"rc\":1,\"ch\":2,\"rate\":0,\"lag\":500}");
        for (unsigned i = 0; i < 8; i++) audio_stream_run();
        assert(phone_open && phone_alone && !boots);
        check_busy = true;
    }

    step(DSP_TRIAL_LADDER, 0, "ladder", 1);
    int failed = is("map") ? -EBADMSG : is("power") ? -EBUSY :
                 is("no-resource") ? -ETIMEDOUT : is("watchdog") ? -EINTR : 0;
    struct dsp_trial_status status = trial_state_is(failed ? "down" : "up", failed, 1);
    unsigned rung = is("map") ? 1 : is("power") ? 4 : failed ? 6 : 10;
    assert(status.rung == rung && !status.part && !codec && !source && !after_reset);
    assert(!check_busy && (sleep_held & SLEEP_DSP));
    if (is("map") || is("power")) assert(!dsp_clock_held() && clock_releases == 1);
    if (is("no-resource") || is("watchdog")) assert(dsp_clock_held() && !clock_releases);
    refused(DSP_TRIAL_LADDER, 0, status.state, -EBUSY);
    refused(DSP_TRIAL_BANKS24, 0, status.state, -EBUSY);
    if (failed) refused(DSP_TRIAL_CAPTURE, 1, "down", -ENODEV);
    if (is("no-resource")) {             /* failed past the release: the HiFi4 is still there to watch */
        unsigned writes = store_count;
        step(DSP_TRIAL_WFI, 1, "wfi", 8);
        trial_state_is("down", 0, 8);
        assert(store_count == writes && cpu_running);
    }
    if (is("map")) wfi_refused(15, "down", -ENODEV);     /* failed before the release: nothing to watch */

    if (is("sleep")) {
        unsigned lines = attempted;
        unsigned worker_wakes = wakes;
        puts("exchange trace begin");
        raise_sleep_line(78);               /* an IRQ with no sleep doorbell */
        exchange_checks(5);
        request_sleep(0x81, 0x900000);       /* stop while still parked */
        sleep_companion = 0x81;             /* sentinel for stock's preserve rule */
        puts("exchange trace end");
        assert(attempted == lines && wakes == worker_wakes + 8);
        assert(trial_state_is("up", -EBUSY, 99).sleeps == 6);
        dsp_trial_run();
        assert(attempted == lines + 8);
    }
    if (is("sleep-rounds")) {
        exchange_checks(20);
        assert(trial_state_is("up", -EBUSY, 99).sleeps == 20);
        step(DSP_TRIAL_WFI, 1, "wfi", 7);
        step(DSP_TRIAL_STOP, 0, "stop", 8);
        puts("PASS: D1-S completed 20 sleep/wake rounds");
        return 0;
    }
    if (is("sleep-reset-stale")) {
        /* Image 210 on the glasses: a HiFi4 stopped in its sleep keeps its controls through the reset and reads
         * its status again with the island off. The stop verifies as the stock's does, without that word, and the
         * next start clears the field before it releases the CPU. */
        regs[SLEEP_CMU] = 0xf000;                  /* the values of image 210: 0092f492, 0002f492, 0092f492 */
        request_sleep(0x81, 0x900000);
        assert(regs[SLEEP_CMU] == 0x0092f492);
        step(DSP_TRIAL_STOP, 0, "stop", 8);
        assert(!dsp_stop_fault() && !cpu_running && !sleep_vectors[7] && !sleep_vectors[78]);
        assert(regs[SLEEP_CMU] == 0x0002f492 && dsp_read(0x400001e0) == 0x0092f492);
        trial_state_is("down", 0, 8);
        unsigned before = stale_starts;
        step(DSP_TRIAL_LADDER, 0, "ladder", 9);
        assert(trial_state_is("up", 0, 9).rung == 10 && cpu_running && stale_starts == before + 1);
        assert(regs[SLEEP_CMU] == 0xf000);
        step(DSP_TRIAL_STOP, 0, "stop", 10);
        assert(!dsp_stop_fault());
        trial_state_is("down", 0, 10);
        puts("PASS: D1-S a stop from sleep verifies and the restart clears the stale HiFi4 sleep word");
        return 0;
    }
    if (is("sleep-in-flight") || is("sleep-stop-race")) {
        ack_ap(5);
        assert(!dsp_host_link_notify(ids_now[2]));
        unsigned tokens = ap_tokens;
        request_sleep(0x81, 0x900000);
        if (is("sleep-in-flight")) {
            assert(!dsp_host_link_notify(ids_now[2]) && ap_tokens == tokens + 1);
            io_sleep_ms(1);
            assert(!parked && wake_irqs == 1);
            ack_ap(5);
        } else {
            stop_wake = true;
        }
        step(DSP_TRIAL_STOP, 0, "stop", 8);
        assert(!parked && !stop_wake && !sleep_vectors[7] && !sleep_vectors[78]);
        puts("PASS: D1-S wake during an in-flight send or physical stop");
        return 0;
    }
    if (is("sleep-lock") || is("sleep-status") || is("sleep-request") || is("wake-lock") ||
        is("wake-request") || is("sleep-mode")) return exchange_fault(scenario);
    if (is("sleep-in-reset") || is("sleep-no-status") || is("wake-zero")) return exchange_fault(NULL);
    if (is("tx-partial")) {
        partial_ack();
        step(DSP_TRIAL_STOP, 0, "stop", 8);
        return 0;
    }
    if (is("tcm-dump")) {
        uint32_t counts[DSP_TCM_SITES];
        dsp_tcm_counts(counts);
        assert(counts[DSP_TCM_DIAG] == 3 && parked);
        step(DSP_TRIAL_STOP, 0, "stop", 8);
        puts("PASS: asleep snapshot and hold probes declined TCM reads");
        return 0;
    }

    if (is("wfi")) {
        wfi_refused(0, "up", -EINVAL);
        wfi_refused(61, "up", -EINVAL);
        unsigned writes = store_count;
        step(DSP_TRIAL_WFI, 1, "wfi", 8);
        trial_state_is("up", 0, 8);
        step(DSP_TRIAL_WFI, 60, "wfi", 9);
        trial_state_is("up", 0, 9);
        assert(cpu_running && store_count == writes && (sleep_held & SLEEP_DSP));
    }

    if (is("ok")) {
        unsigned packets = phone_alone;
        for (unsigned i = 0; i < 8; i++) audio_stream_run();
        assert(phone_alone > packets && !phone_dsp && cpu_running);
        unsigned writes = store_count;
        step(DSP_TRIAL_CAPTURE, 1, "capture", 2);
        trial_state_is("up", -EBUSY, 2);
        assert(store_count == writes && !codec && alone_open && !cycles);
        request("{\"rc\":2}");
    }
    bool replies = is("unknown") || is("set-silent") || is("set-failed") || is("job") || is("free-reply");
    bool continued = is("refused") || is("no-status") || is("get-refused") || is("set-send") ||
                     is("fifo-dirty") || is("late-first-frame") || is("gap");
    bool no_source = is("no-source") || is("sysfreq-refused");
    bool stopped_early = no_source || is("no-recorder") || is("no-first-stop") || is("stall") || is("empty-window");
    if (is("ok") || is("capture-short") || is("capture-long") || replies || continued || stopped_early ||
        is("slow-pace") || is("pace-rounds") || is("sysfreq-skip") || is("steps-clip")) {
        unsigned seconds = is("capture-short") ? 1 : is("capture-long") || is("steps-clip") ? 20 : is("slow-pace") ? 5 : 4;
        step(DSP_TRIAL_CAPTURE, (int)seconds, "capture", 3);
        int capture_error = is("sysfreq-refused") || is("gap") || is("slow-pace") ? -EIO :
                            stopped_early ? -ETIMEDOUT : 0;
        trial_state_is("up", capture_error, 3);
        assert(cpu_running && !after_reset && !codec && !source && !sink && !allocated);
        if (!stopped_early) {
            assert(cycles == 2 && removed == 2 && freed == 2);
            /* Each sent licence Set gets a reply unless the peer is silent. */
            assert(set_replies == ((is("set-silent") || is("set-send") || is("get-refused")) ? 0 : 2));
        }
        if (is("stall") || is("empty-window")) assert(cycles == 1 && removed == 1 && freed == 1);
        if (is("no-source")) assert(cycles == 1 && removed == 1 && !freed);
        if (is("no-first-stop")) {
            unsigned writes = store_count;
            step(DSP_TRIAL_CAPTURE, 1, "capture", 7);
            trial_state_is("up", -EIO, 7);
            assert(store_count == writes);
        }
        assert(sleep_held & SLEEP_DSP);
    }

    puts("trace begin");
    unsigned before = store_count;
    step(DSP_TRIAL_STOP, 0, "stop", 4);
    puts("trace end");
    bool no_reset = is("no-stop-ack") || is("no-axi-semaphore");
    assert(store_count > before && cpu_running == no_reset && !codec);
    if (is("sleep")) assert(!sleep_request && sleep_companion == 0x81 && !sleep_vectors[7] && !sleep_vectors[78] &&
                            !parked && regs[SLEEP_CMU] == (0xf249 | 0x20492));   /* stopped in its sleep: controls stay */
    int stop = dsp_stop_fault() ? (is("no-stop-readback") || is("reset-stuck") ? -EIO : -ETIMEDOUT) :
               is("no-stop-fence") ? -ETIMEDOUT : 0;
    assert(!!(sleep_held & SLEEP_DSP) == !!dsp_stop_fault());
    if (is("no-stop-ack")) assert(dsp_read(0x400001a0) & 0x80);
    status = trial_state_is("down", stop, 4);
    unsigned part = no_reset ? 1 : is("no-iomux-stop") ? 2 : is("no-axi-release") ? 3 : is("no-iomux-island") ? 5 : 6;
    assert(status.rung == rung && status.part == part && !status.up);
    refused(DSP_TRIAL_STOP, 0, "down", -ENODEV);
    refused(DSP_TRIAL_CAPTURE, 1, "down", -ENODEV);
    if (is("wfi")) wfi_refused(15, "down", -ENODEV);
    if (dsp_stop_fault()) refused(DSP_TRIAL_BANKS24, 0, "down", -EBUSY);
    if (stop) refused(DSP_TRIAL_LADDER, 0, "down", stop);
    if (is("ok") || is("trace") || is("hold") || is("sleep")) {
        copied = false;
        step(DSP_TRIAL_LADDER, 0, "ladder", 5);
        status = trial_state_is("up", 0, 5);
        assert(status.rung == 10 && !status.part && copied == is("ok") && boots == 2 && cpu_running);
        if (is("hold")) assert(status.sleeps == 3);
        step(DSP_TRIAL_STOP, 0, "stop", 6);
        trial_state_is("down", 0, 6);
    }
    assert(is("dead") ? lost == attempted && lost > 0 : is("full") ? lost == 8 : !lost);
    printf("PASS: D1-T %s, %u attempted lines, %u unsent\n", scenario, attempted, lost);
    return 0;
}
#endif
