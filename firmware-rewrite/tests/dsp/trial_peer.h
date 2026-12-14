/* D1-T steps use the same peer and register model as the ordinary ladder. */
#if BSP_DSP_TRIAL
static unsigned attempted, lost, wakes, notified;
static bool check_busy;
static void trial_wake(void) { assert(!lock_depth); wakes++; }
static void trial_notify(void)
{
    assert(!lock_depth && notified < attempted - lost);
    notified++;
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
    assert(!dsp_trial_queue(step, seconds, 99));
    trial_state_is(state, error, 99);
    assert(store_count == before && attempted == lines);
}

static bool trial_line(const struct dsp_trial_line *line)
{
    assert(line->n == ++attempted && line->ms == us / 1000);
    assert(host_priority == DSP_COLD_PRIORITY || !strncmp(line->text, "wfi done result=refused ", 24));
    if (!strcmp(line->text, "rung=01 begin")) assert(dsp_trial_no_wfi());
    if (!strcmp(line->text, "hold begin seconds=15")) holding = true;
    if (!strcmp(line->text, "hold end")) { holding = false; probing = true; }
    if (!strcmp(line->text, "probes end")) probing = false;
    if (!strncmp(line->text, "wfi begin ", 10)) wfi_watching = true;
    if (!strncmp(line->text, "wfi done result=ok ", 19)) wfi_watching = false;
    if (!strcmp(line->text, "no-wfi off")) assert(!dsp_trial_no_wfi());
    if (!strcmp(line->text, "no-wfi on")) assert(dsp_trial_no_wfi());
    if (!strncmp(line->text, "sleep irq ", 10)) assert(!worker_store);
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
    bool accepted = !is("dead") && !(is("full") && line->n >= 5 && line->n <= 12);
    if (accepted) printf("wire %u %u %s\n", line->n, line->ms, line->text);
    else lost++;
    return accepted;
}

static void step(enum dsp_trial_step action, int seconds, const char *active, uint32_t id)
{
    unsigned before = store_count, lines = attempted;
    bool keep_no_wfi = dsp_trial_no_wfi() || action == DSP_TRIAL_LADDER;
    assert(dsp_trial_queue(action, seconds, id));
    trial_state_is(active, 0, id);
    assert(store_count == before && attempted == lines);
    if (is("ok")) refused(DSP_TRIAL_STOP, 0, active, -EBUSY);  /* a queued step already owns the slot */
    if (action == DSP_TRIAL_CAPTURE) puts("capture trace begin");
    banks24_running = action == DSP_TRIAL_BANKS24;
    dsp_trial_run();
    banks24_running = false;
    if (action == DSP_TRIAL_CAPTURE) puts("capture trace end");
    assert(host_priority == 110 && notified == attempted - lost);
    assert(dsp_trial_no_wfi() == keep_no_wfi);
}

static void wfi_refused(int seconds, const char *state, int error)
{
    unsigned writes = store_count, lines = attempted, time = us;
    bool no_wfi = dsp_trial_no_wfi();
    assert(!dsp_trial_queue(DSP_TRIAL_WFI, seconds, 99));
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
        assert(status.sleeps == 1 && wakes == 1);
        unsigned lines = attempted;
        worker_store = true;
        irq[78]();                         /* an IRQ with no sleep doorbell */
        for (unsigned i = 0; i < 5; i++) request_sleep();
        worker_store = false;
        assert(attempted == lines && wakes == 4);
        assert(trial_state_is("up", -EBUSY, 99).sleeps == 6);
        dsp_trial_run();
        assert(attempted == lines + 3);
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
    if (is("ok") || is("no-recorder") || is("no-first-stop") || is("capture-short") || is("capture-long")) {
        unsigned seconds = is("capture-short") ? 1 : is("capture-long") ? 20 : 4;
        bool failed_capture = is("no-recorder") || is("no-first-stop");
        step(DSP_TRIAL_CAPTURE, (int)seconds, "capture", 3);
        trial_state_is("up", failed_capture ? -ETIMEDOUT : 0, 3);
        assert(cpu_running && !after_reset && !codec && !source && !sink && !allocated);
        if (!failed_capture) assert(cycles == 2 && removed == 2 && freed == 2);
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
    if (is("sleep")) assert(!sleep_request && !sleep_companion);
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
    if (is("ok") || is("trace") || is("hold")) {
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
