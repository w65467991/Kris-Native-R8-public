/* audio.c on this computer: filters, mixing, voice detection, levels, and the driver on registers that are memory. */
#include "../../bsp/audio.c"

#include <math.h>

#include "check.h"

int checks;
#if BSP_DSP
enum { REPORT_SIZE = 600 };
#else
enum { REPORT_SIZE = 320 };
#endif

#if BSP_DSP
/* This model exercises codec ownership directly, below the capture service. */
static const char *stop_fault;
const char *dsp_stop_fault(void) { return stop_fault; }
void audio_dsp_status(struct audio_status *out)
{
    out->dsp_stage = stop_fault ? stop_fault : "test";
    if (stop_fault) out->error = AUDIO_DSP_STOP;     /* as audio_dsp.c reports it */
}
#define audio_status(out) audio_alone_status(out)
#endif

/* ---- the hardware: a table of registers, time that only passes when somebody waits, a DMA that writes the ring ---- */

static uint32_t now_us;
static int16_t (*source)(unsigned channel, uint64_t sample);
static uint64_t produced;               /* samples of one channel since the DMA was started */
static bool dead;
static const double *paces;             /* of the first, the second ... start, 0 = no more: the one before stays; NULL = the right one */
static double drift = 1;                /* what it is multiplied with while the codec runs */
static unsigned starts;                 /* times the DMA was switched on */

#if BSP_BTH
static unsigned gate_count, domain_accesses, skipped_cycles, skipped_retries;
static uint32_t gate_order[8];
static bool trace_gate;
#endif

static uint32_t *word(uint32_t address)
{
    static struct { uint32_t address, value; } table[4096];
    unsigned i = address * 2654435761u >> 20;
    while (table[i].address && table[i].address != address)
        i = (i + 1) % 4096;
    table[i].address = address;
    return &table[i].value;
}

volatile uint32_t *io_host_reg(uint32_t address)
{
#if BSP_BTH
    if (address == PSC + 0x6c)
        domain_accesses++;
    if (trace_gate && (address == BTH || address == BTH + 4 || address == BTH + 0x34 || address == BTH + 0x38)) {
        CHECK(gate_count < sizeof gate_order / sizeof gate_order[0]);
        gate_order[gate_count++] = address;
    }
#endif
    static uint32_t fixed;
    if (address == ISPI + 0x0c)
        return fixed = 4, &fixed;
    if (address == ISPI + 0x08 || address == BUS_LOCK || address == BUS_LOCK_RADIO)
        return fixed = 1, &fixed;
    if (address == CMU + 0x288)
        return fixed = now_us * 6, &fixed;
    return word(address);
}

static void pass(uint32_t us)
{
    static double owed;
    static bool running;
    uint32_t base;
    if (audio.channel < 0 || !(*word(base = channel_base(audio.channel)) && *word(base + 0x10) & 1)) {
        running = false;
        now_us += us;
        return;
    }
    if (!running) {
        running = true;
        starts++;
        owed = produced = 0;
    }
    double pace = drift;
    for (unsigned i = 0; paces && i < starts && paces[i]; i++)
        pace = paces[i] * drift;
    for (uint32_t before = now_us, after = now_us += us; before != after; before++)
        if (before % 125 == 0 && !dead)         /* 8000 times a second: two samples of five channels */
            for (owed += 2 * pace; owed >= 1; owed--, produced++)
                for (unsigned c = 0; c < AUDIO_CHANNELS; c++)
                    ring[(produced * AUDIO_CHANNELS + c) % (RING / 2)] = source(c, produced);
    *word(base + 0x04) = device(ring) + (uint32_t)(produced * AUDIO_CHANNELS * 2 % RING);
}

uint32_t io_ms(void) { return now_us / 1000; }
void io_delay_us(uint32_t us) { pass(us); }
void io_sleep_ms(uint32_t ms) { pass(ms * 1000); }
uint32_t io_irq_save(void) { return 0; }
void io_irq_restore(uint32_t state) { (void)state; }
void io_log(const char *format, ...)
{
#if BSP_BTH
    if (!strcmp(format, "audio: skipping codec power cycle for BTH\n"))
        skipped_cycles++;
    if (!strcmp(format, "audio: skipping codec power-cycle retry for BTH\n"))
        skipped_retries++;
#else
    (void)format;
#endif
}
void io_pad(unsigned pin, unsigned function, enum io_pull pull) { (void)pull; *word(0x40086000 + pin * 4) = function; }
/* Register 0 as on the owner's glasses: 0x18f0 (image 201 read it, 2026-12-10; 0x18f1 before, from 108's derived "metal 1").
   Other metals are accepted too: the stock's recording does not look at it. */
static uint16_t pmu_id = 0x18f0;
int io_pmu_read(unsigned reg, uint16_t *value) { *value = reg ? 0x0650 : pmu_id; return 0; }

/* ---- sounds ------------------------------------------------------------------------------------------------------ */

static double level(const double *x, unsigned from, unsigned to)        /* dBFS */
{
    double sum = 0;
    for (unsigned i = from; i < to; i++)
        sum += x[i] * x[i];
    return 10 * log10(sum / (to - from) / 1073741824.0 + 1e-12);
}

static uint32_t seed = 1;
static double noise(void) { return (seed = seed * 1664525u + 1013904223u) / 2147483648.0 - 1; }

/* Speech-like: noise with more low than high, in syllables. */
static void voice(double *x, unsigned count, double gain, uint32_t start)
{
    double low = 0, lower = 0;
    seed = start;
    for (unsigned i = 0; i < count; i++) {
        double t = i / 16000.0, syllable = fmax(0, sin(2 * M_PI * (2.1 + start % 5 * 0.2) * t + start));
        low += 0.35 * (noise() - low);
        lower += 0.02 * (low - lower);
        x[i] = gain * syllable * (low - lower) * 12000;
    }
}

static double at(const double *x, unsigned count, double i)     /* between two samples; a little duller, the same on all sides */
{
    int n = (int)floor(i);
    double f = i - n;
    return n < 1 || n + 2 >= (int)count ? 0 : x[n] * (1 - f) + x[n + 1] * f;
}

enum { SECONDS = 12, COUNT = SECONDS * 16000 };
static double front[COUNT], side[COUNT], heard[COUNT], bone_heard[COUNT];
static int16_t raw[AUDIO_FRAME * AUDIO_CHANNELS];

/* The glasses: temples 15 cm apart, one voice in front, one at 90 degrees right, through the whole mixer. */
static void room(enum audio_pickup pickup, bool with_front, bool with_side, double vpu)
{
    static struct audio_mixer mixer;
    int16_t bone[AUDIO_FRAME], array[AUDIO_FRAME];
    double across = 0.15 / 343 * 16000;
    memset(&mixer, 0, sizeof mixer);
    mixer.pickup = pickup;
    for (unsigned f = 0; f < COUNT / AUDIO_FRAME; f++) {
        for (unsigned i = 0; i < AUDIO_FRAME; i++) {
            double n = f * AUDIO_FRAME + i, a = with_front ? at(front, COUNT, n - 8) : 0;
            double right = with_side ? at(side, COUNT, n - 8) : 0, left = with_side ? 0.7 * at(side, COUNT, n - 8 - across) : 0;
            double middle = with_side ? 0.85 * at(side, COUNT, n - 8 - across / 2) : 0;
            /* microphones differ: 0.5 dB between the sides, and each has its own noise at -78 dBFS */
            raw[i * 5 + AUDIO_LEFT] = (int16_t)lrint(a + left + 4 * noise());
            raw[i * 5 + AUDIO_RIGHT] = raw[i * 5 + AUDIO_RIGHT2] = (int16_t)lrint(0.944 * (a + right) + 4 * noise());
            raw[i * 5 + AUDIO_FRONT] = (int16_t)lrint(a + middle + 4 * noise());
            raw[i * 5 + AUDIO_VPU] = (int16_t)lrint(vpu * a + 4 * noise());
        }
        audio_mix(&mixer, raw, pickup, bone, array);
        for (unsigned i = 0; i < AUDIO_FRAME; i++) {
            heard[f * AUDIO_FRAME + i] = array[i];
            bone_heard[f * AUDIO_FRAME + i] = bone[i];
        }
    }
}

static void test_decibel(void)
{
    for (double square = 1; square < 1e12; square *= 1.37) {
        double right = fmax(-99.8, 10 * log10(floor(square) / 256 / 1073741824.0));
        CHECK_IN(audio_decibel((uint64_t)square) / 10.0, right - 0.11, right + 0.11);
    }
    CHECK_IS(audio_decibel(0), -999);
    CHECK_IS(audio_decibel(256ull << 30), 0);
}

static void test_high_pass(void)
{
    static const struct { double hz, low, high; } points[] = {{20, -35, -25}, {50, -14, -10}, {100, -3.2, -2.8}, {300, -0.2, 0.1}, {3000, -0.1, 0.1}};
    static double out[16000];
    for (unsigned p = 0; p < 5; p++) {
        struct audio_high_pass f = {{0}, {0}};
        for (unsigned i = 0; i < 16000; i++)
            out[i] = audio_high_pass(&f, (int32_t)lrint(10000 * sin(2 * M_PI * points[p].hz * i / 16000)) + 3000);
        CHECK_IN(level(out, 8000, 16000) - 20 * log10(10000 / 32768.0 / sqrt(2)), points[p].low, points[p].high);
    }
    struct audio_high_pass f = {{0}, {0}};              /* the loudest there is, and an offset alone */
    for (unsigned i = 0; i < 16000; i++)
        CHECK(abs(audio_high_pass(&f, i / 100 % 2 ? 32767 : -32768)) < 70000);
    for (unsigned i = 0; i < 32000; i++)
        audio_high_pass(&f, 5000);
    CHECK_IN(audio_high_pass(&f, 5000), -1, 1);
}

static void test_mixer(void)
{
    /* Where each microphone goes. */
    for (unsigned c = 0; c < AUDIO_CHANNELS; c++)
        for (int pickup = AUDIO_AHEAD; pickup <= AUDIO_AROUND; pickup++) {
            struct audio_mixer mixer = {.pickup = (enum audio_pickup)pickup};
            static double b[16000], a[16000];
            int16_t bone[AUDIO_FRAME], array[AUDIO_FRAME];
            for (unsigned f = 0; f < 100; f++) {
                for (unsigned i = 0; i < AUDIO_FRAME * AUDIO_CHANNELS; i++)
                    raw[i] = i % AUDIO_CHANNELS == c ? (int16_t)lrint(8000 * sin(2 * M_PI * 1000 * (f * AUDIO_FRAME + i / AUDIO_CHANNELS) / 16000)) : 0;
                audio_mix(&mixer, raw, (enum audio_pickup)pickup, bone, array);
                for (unsigned i = 0; i < AUDIO_FRAME; i++)
                    b[f * AUDIO_FRAME + i] = bone[i], a[f * AUDIO_FRAME + i] = array[i];
            }
            CHECK_IN(level(b, 8000, 16000), c == AUDIO_VPU ? -15.4 : -121, c == AUDIO_VPU ? -15.1 : -119);
            if (c == AUDIO_VPU || c == AUDIO_RIGHT2 || (c == AUDIO_FRONT && pickup == AUDIO_AHEAD))
                CHECK_IN(level(a, 8000, 16000), -121, -119);
            else if (pickup == AUDIO_AROUND)
                CHECK_IN(level(a, 8000, 16000), -15.4, -15.1);
        }
}

static void test_focus(void)
{
    double front_alone, side_alone, wide_front, wide_side, both, kept = 0, power = 0, error = 0;
    static double alone[COUNT];
    voice(front, COUNT, 1, 11);
    voice(side, COUNT, 1, 23);
    room(AUDIO_AROUND, true, false, 1), wide_front = level(heard, COUNT / 2, COUNT);
    room(AUDIO_AROUND, false, true, 1), wide_side = level(heard, COUNT / 2, COUNT);
    room(AUDIO_AHEAD, true, false, 1), front_alone = level(heard, COUNT / 2, COUNT);
    memcpy(alone, heard, sizeof alone);
    room(AUDIO_AHEAD, false, true, 1), side_alone = level(heard, COUNT / 2, COUNT);
    room(AUDIO_AHEAD, true, true, 1), both = level(heard, COUNT / 2, COUNT);
    for (unsigned i = COUNT / 2; i < COUNT; i++)
        kept += heard[i] * alone[i], power += alone[i] * alone[i];
    kept /= power;
    for (unsigned i = COUNT / 2; i < COUNT; i++)
        error += (heard[i] - kept * alone[i]) * (heard[i] - kept * alone[i]);
    printf("focus: front %.1f dBFS ahead, %.1f around; a voice at the side %.1f ahead, %.1f around; both at once ahead: %.1f, the front one\n"
           "       at %.1f dB, %.1f dB above what else is there (a room without echo, which is kinder than a real one)\n", front_alone,
           wide_front, side_alone, wide_side, both, 20 * log10(kept), 10 * log10(kept * kept * power / error));
    CHECK_IN(front_alone - wide_front, -1.5, 0.5);      /* the focus does not take away what is in front */
    CHECK_IN(side_alone - wide_side, -60, -10);
    CHECK_IN(20 * log10(kept), -1.5, 0.5);
    CHECK_IN(10 * log10(kept * kept * power / error), 8, 60);

    /* Two voices one after the other: the wide mode follows, the bone channel hears the wearer only. */
    memset(front + COUNT / 2, 0, sizeof front / 2);
    memset(side, 0, sizeof side / 2);
    room(AUDIO_AROUND, true, true, 0.5);
    CHECK_IN(level(heard, COUNT / 4, COUNT / 2) - level(heard, 3 * COUNT / 4, COUNT), -4, 4);
    CHECK_IN(level(bone_heard, COUNT / 4, COUNT / 2) - level(bone_heard, 3 * COUNT / 4, COUNT), 30, 90);
}

static void test_voice(void)
{
    struct audio_voice v = {0};
    int16_t frame[AUDIO_FRAME];
    unsigned quiet = 0, spoken = 0, after = 0;
    voice(front, COUNT, 0.3, 5);
    for (unsigned f = 0; f < 1200; f++) {       /* 4 s of noise, 4 s of voice in it, 4 s of noise */
        bool talks = f >= 400 && f < 800;
        for (unsigned i = 0; i < AUDIO_FRAME; i++)
            frame[i] = (int16_t)lrint(40 * noise() + (talks ? front[f * AUDIO_FRAME + i] : 0));
        bool says = audio_voice(&v, frame, 1074);
        quiet += f < 400 && says;
        spoken += talks && says;
        after += f >= 840 && says;
    }
    printf("voice: said in %u of 400 frames of noise, %u of 400 of speech, %u of 360 after it\n", quiet, spoken, after);
    CHECK_IS(quiet + after, 0);
    CHECK_IN(spoken, 250, 400);
    /* A machine is not a voice after some seconds, be it loud or, after perfect silence, faint. */
    for (unsigned loud = 0; loud < 2; loud++) {
        memset(&v, 0, sizeof v);
        for (unsigned f = 0; f < 2500; f++) {
            for (unsigned i = 0; i < AUDIO_FRAME; i++)
                frame[i] = f < 300 ? 0 : (int16_t)lrint((loud ? 3000 : 180) * noise());
            spoken = audio_voice(&v, frame, 1074);
        }
        CHECK(!spoken);
    }
}

/* ---- the driver -------------------------------------------------------------------------------------------------- */

static const double amplitude[AUDIO_CHANNELS] = {8000, 6000, 4000, 3000, 2000};
static int16_t tones(unsigned channel, uint64_t sample)
{
    return (int16_t)lrint(amplitude[channel] * sin(2 * M_PI * (400 + 100 * channel) * (double)(sample % 16000) / 16000) + 500);
}

/* How far the samples are from one unbroken tone, in dB below it. */
static double unbroken(const double *x, unsigned count, double hz)
{
    double s = 0, c = 0, rest = 0, power = 0;
    for (unsigned i = 0; i < count; i++) {
        double w = 2 * M_PI * hz * i / 16000;
        s += x[i] * sin(w) * 2 / count, c += x[i] * cos(w) * 2 / count;
    }
    for (unsigned i = 0; i < count; i++) {
        double w = 2 * M_PI * hz * i / 16000, d = x[i] - s * sin(w) - c * cos(w);
        rest += d * d, power += x[i] * x[i];
    }
    return 10 * log10(power / rest);
}

/* Reads until `ms` have passed or it fails; a pause of `pause` ms before every third read. */
static int listen_for(uint32_t ms, uint32_t pause)
{
    int16_t samples[2 * AUDIO_FRAME];
    int result = 0;
    for (uint32_t began = io_ms(), n = 1; io_ms() - began < ms; n++) {
        if (pause && n % 3 == 0)
            io_sleep_ms(pause);
        result = audio_read(samples, 20);
        if (result && result != -ETIMEDOUT)
            return result;
    }
    return 0;
}

static void open_at(const double *pace)
{
    starts = 0;
    paces = pace;
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AROUND), 0);
    CHECK(sleep_held & SLEEP_AUDIO);            /* no deep sleep while they run (bsp/sleep.h) */
}

static void test_pace(void)
{
#if BSP_BTH
    *word(PSC + 0x6c) = 0x2f0;
    unsigned accesses = domain_accesses, cycles = skipped_cycles, retries = skipped_retries;
    source = tones;
    open_at((const double[]){1 / 6.0, 1, 0});
    CHECK_IS(listen_for(2500, 0), -EIO);
    CHECK_IS(starts, 1);
    CHECK_IS(audio.status.error, AUDIO_WRONG_PACE);
    CHECK(!audio_codec_capture_open() && !(sleep_held & SLEEP_AUDIO));
    CHECK_IS(domain_accesses - accesses, 1);    /* power-on checks the domain, but leaves it on */
    CHECK_IS(*word(PSC + 0x6c), 0x2f0);
    CHECK_IS(skipped_cycles - cycles, 1);
    CHECK_IS(skipped_retries - retries, 1);
    paces = NULL;
#else
    static const double wrong[] = {1 / 6.0, 2, 0.5, 0.88, 1.12, 6, 1 / 52.0}, right[] = {0.92, 1, 1.08};
    struct audio_status s;
    int16_t samples[2 * AUDIO_FRAME];
    char json[REPORT_SIZE];
    uint32_t began;

    source = tones;
    for (unsigned i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        double hz = 16000 * wrong[i];

        /* Wrong once: off and on, and it goes on as if nothing had been. What another thread chose meanwhile counts. */
        open_at((const double[]){wrong[i], 1, 0});
        CHECK_IS(listen_for(500, 0), 0);
        audio_set_pickup(AUDIO_AHEAD);
        CHECK_IS(listen_for(400, 0), 0);
        CHECK_IS(starts, 1);
        audio_status(&s);
        CHECK(!s.hz && !s.hz_least && !s.hz_most && !s.hz_wrong);
        CHECK_IS(listen_for(200, 0), 0);
        CHECK_IS(starts, 2);
        audio_status(&s);
        CHECK(s.running && !s.error && !s.hz);
        CHECK_IN(s.hz_wrong, hz * 0.99 - 10, hz * 1.01 + 10);
        CHECK_IS(audio.mixer.pickup, AUDIO_AHEAD);
        CHECK_IS(audio.source, AUDIO_BOTH);
        CHECK(sleep_held & SLEEP_AUDIO);            /* also after the restart */
        CHECK_IS(listen_for(3000, 0), 0);
        audio_status(&s);
        CHECK_IS(starts, 2);
        CHECK_IN(s.hz, 15900, 16100);
        CHECK_IN(s.hz_least, 15900, s.hz);
        CHECK_IN(s.hz_most, s.hz, 16100);
        CHECK_IN(s.hz_wrong, hz * 0.99 - 10, hz * 1.01 + 10);
        CHECK_IN(s.frames, 290, 325);
        audio_stop();

        /* Wrong twice: an error of its own, everything off, and only two starts. */
        open_at((const double[]){wrong[i], 0});
        began = io_ms();
        CHECK_IS(listen_for(5000, 0), -EIO);
        CHECK_IN(io_ms() - began, 2000, 2200);
        audio_status(&s);
        CHECK_IS(s.error, AUDIO_WRONG_PACE);
        CHECK(!s.running && !audio.on && audio.channel < 0);
        CHECK_IS(starts, 2);
        CHECK_IN(s.hz, hz * 0.99 - 10, hz * 1.01 + 10);
        CHECK_IS(audio_read(samples, 20), -EPIPE);
        CHECK(!(sleep_held & SLEEP_AUDIO));
        if (!i) {
            audio_report(json, sizeof json);
            printf("a sixth, twice: %s\n", json);
        }

        /* The next start is a new one. */
        open_at(NULL);
        CHECK_IS(listen_for(1500, 0), 0);
        audio_status(&s);
        CHECK(starts == 1 && s.running && !s.error && !s.hz_wrong && s.hz);
        audio_stop();
    }

    /* Within bounds, and a reader that is late: nothing happens, and the number is there. Not with pauses of 80 ms and more and no
     * other waiting: the ring may have gone round in each of them, so there is nothing to count. The stream's thread pauses 10 ms at most. */
    for (unsigned i = 0; i < sizeof right / sizeof *right; i++)
        for (uint32_t pause = 0; pause <= 120; pause += 10) {
            open_at((const double[]){right[i], 0});
            CHECK_IS(listen_for(12000, pause), 0);
            audio_status(&s);
            CHECK(starts == 1 && s.running && !s.hz_wrong && (s.hz || pause >= 80));
            if (!s.hz) {
                audio_stop();
                continue;
            }
            CHECK_IN(s.hz_least, 16000 * right[i] * 0.985, s.hz);
            CHECK_IN(s.hz_most, s.hz, 16000 * right[i] * 1.015);
            audio_stop();
        }

    /* A late reader must not hide it either. */
    for (uint32_t pause = 10; pause < 80; pause += 23) {
        open_at((const double[]){1 / 6.0, 1, 0});
        CHECK_IS(listen_for(3000, pause), 0);
        CHECK_IS(starts, 2);
        audio_stop();
    }

    /* Nothing at all comes after the second start: that error, not the pace's. */
    open_at((const double[]){1 / 6.0, 1e-9, 0});
    CHECK_IS(listen_for(3000, 0), -EIO);
    audio_status(&s);
    CHECK(s.error == AUDIO_NO_SAMPLES && !s.running && !audio.on && audio.channel < 0);
    CHECK_IN(s.hz_wrong, 2600, 2740);
    CHECK_IS(audio_read(samples, 20), -EPIPE);
    CHECK(!(sleep_held & SLEEP_AUDIO));                     /* the second start failed */

    /* Later it only shows: slower by a half for some seconds, then slowly by a tenth. */
    open_at(NULL);
    CHECK_IS(listen_for(3000, 0), 0);
    drift = 0.5;
    CHECK_IS(listen_for(3000, 0), 0);
    audio_status(&s);
    CHECK_IN(s.hz, 7900, 8100);
    CHECK_IN(s.hz_most, 15900, 16100);
    for (drift = 1; drift > 0.9; drift -= 0.005)
        CHECK_IS(listen_for(1000, 0), 0);
    audio_status(&s);
    CHECK(starts == 1 && s.running && !s.error && !s.hz_wrong);
    CHECK_IN(s.hz, 14300, 14700);
    CHECK_IN(s.hz_least, 7900, 8100);
    CHECK(audio_report(json, sizeof json) > 0);
    printf("drifted: %s\n", json);
    drift = 1;
    audio_stop();

    /* The power chip: every metal of the 18f family, nothing else. */
    for (unsigned metal = 0; metal < 16; metal++) {
        pmu_id = (uint16_t)(0x18f0 | metal);
        CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AROUND), 0);
        audio_status(&s);
        CHECK_IS(s.pmu, 0x065018f0u | metal);
        audio_stop();
    }
    pmu_id = 0x1850;
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AROUND), -EIO);
    audio_status(&s);
    CHECK_IS(s.error, AUDIO_OTHER_PMU);
    pmu_id = 0x18f0;
    open_at(NULL);
    audio_report(json, sizeof json);
    CHECK(strstr(json, "\"pmu\":\"065018f0\""));
    audio_stop();

    /* What the reset left in the divider is reported, and it stays: only the bits above it are written. */
    *word(CODEC + 0x70) = 0x00e12345;
    open_at(NULL);
    audio_status(&s);
    CHECK_IS(s.divider, 14);
    CHECK_IS(*word(CODEC + 0x70), 0x20e12345);
    audio_report(json, sizeof json);
    CHECK(strstr(json, "\"div\":14,"));
    audio_stop();
    *word(CODEC + 0x70) = 0;

    /* The longest report there can be. */
    audio.status = (struct audio_status){true, AUDIO_WRONG_PACE, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, 15, 31,
                                         {-999, -999, -999, -999, -999}, {-999, -999, -999, -999, -999}, true, true};
    began = (uint32_t)audio_report(json, sizeof json);
    printf("longest report: %u bytes\n", began);
    CHECK(began > 200);
    paces = NULL;
#endif
}

static void test_driver(void)
{
    static double bone[64000], array[64000];
    int16_t samples[2 * AUDIO_FRAME];
    struct audio_status s;
    char json[REPORT_SIZE];
    unsigned n = 0;

    source = tones;
    CHECK_IS(audio_read(samples, 0), -EPIPE);
    CHECK_IS(audio_start((enum audio_source)0, AUDIO_AHEAD), -EINVAL);
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AROUND), 0);
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AROUND), -EBUSY);
    while (n < 400) {                           /* 4 s with a reader that comes late, up to 120 ms */
        int result = audio_read(samples, 20);
        if (result == -ETIMEDOUT)
            continue;
        CHECK_IS(result, 0);
        for (unsigned i = 0; i < AUDIO_FRAME; i++)
            bone[n * AUDIO_FRAME + i] = samples[2 * i], array[n * AUDIO_FRAME + i] = samples[2 * i + 1];
        n++;
        if (n % 13 == 0)
            io_sleep_ms(n * 7 % 121);
    }
    audio_status(&s);
    CHECK_IS(s.lost, 0);
    CHECK_IS(s.frames, 400);
    CHECK_IS(s.alive, 31);
    CHECK_IN(s.hz_least, 15840, 16000);
    CHECK_IN(s.hz_most, 16000, 16160);
    CHECK(!s.hz_wrong && !s.divider);
    for (unsigned i = 0; i < 5 * AUDIO_FRAME; i++)
        CHECK(!bone[i] && !array[i]);
    CHECK_IN(unbroken(bone + 16000, 48000, 800), 50, 120);     /* VPU */
    CHECK_IN(unbroken(array + 16000, 48000, 400), 55, 120);    /* left, the loudest */
    for (unsigned c = 0; c < AUDIO_CHANNELS; c++) {
        CHECK_IN(s.rms[c] / 10.0, 20 * log10(amplitude[c] / 32768 / sqrt(2)) - 0.3, 20 * log10(amplitude[c] / 32768 / sqrt(2)) + 0.2);
        CHECK_IN(s.peak[c] / 10.0, 20 * log10(amplitude[c] / 32768) - 0.3, 20 * log10(amplitude[c] / 32768) + 0.2);
    }
    CHECK(audio_report(json, sizeof json) > 0);
    CHECK_IS(audio_report(json, 60), 0);
    audio_report(json, sizeof json);
    printf("report: %s\n", json);

    for (unsigned late = 130; late < 2000; late += 37) {        /* a reader that was away: what is gone is counted */
        uint64_t before = s.frames + s.lost, began = produced;
        unsigned got = 0;
        io_sleep_ms(late);
        while (!audio_read(samples, 0))
            got++;
        audio_status(&s);
        CHECK_IN((double)(s.frames + s.lost - before) - (double)(produced - began) / AUDIO_FRAME, -1.01, 1.01);
        CHECK(late < 140 || s.lost);
        CHECK(got < BLOCKS);
    }
    audio_stop();
    audio_stop();
    audio_status(&s);
    CHECK(!s.running && !s.error);
    CHECK_IS(audio_read(samples, 0), -EPIPE);

    /* One channel each; the pickup can change while it runs. */
    for (int which = AUDIO_BONE; which <= AUDIO_ARRAY; which++) {
        produced = 0;
        CHECK_IS(audio_start((enum audio_source)which, AUDIO_AROUND), 0);
        for (n = 0; n < 200;)
            if (!audio_read(samples, 20)) {
                for (unsigned i = 0; i < AUDIO_FRAME; i++)
                    bone[n * AUDIO_FRAME + i] = samples[i];
                if (++n == 190)
                    audio_set_pickup(AUDIO_AHEAD);
            }
        CHECK_IN(unbroken(bone + 8000, 16000, which == AUDIO_BONE ? 800 : 400), 50, 120);
        audio_stop();
    }

    /* Nobody reads for exactly one round of the ring: no false alarm. It stands still: noticed within 120 ms. */
    produced = 0;
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AHEAD), 0);
    for (unsigned i = 0; i < 20; i++) {
        io_sleep_ms(160);
        CHECK_IS(audio_read(samples, 20), 0);
    }
    while (!audio_read(samples, 0)) { }
    dead = true;
    uint32_t began = io_ms();
    int result;
    while ((result = audio_read(samples, 20)) == -ETIMEDOUT) { }
    CHECK_IS(result, -EIO);
    CHECK_IN(io_ms() - began, 80, 130);
    audio_status(&s);
    CHECK(s.error == AUDIO_STALLED && !s.running);
    CHECK(!(sleep_held & SLEEP_AUDIO));
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AHEAD), -EIO);
    audio_status(&s);
    CHECK_IS(s.error, AUDIO_NO_SAMPLES);
    CHECK(!(sleep_held & SLEEP_AUDIO));
    dead = false;
    produced = 0;
    CHECK_IS(audio_start(AUDIO_BOTH, AUDIO_AHEAD), 0);
    audio_stop();
    CHECK(!(sleep_held & SLEEP_AUDIO));
}

#if BSP_DSP
static void test_codec_owners(void)
{
    int16_t samples[AUDIO_FRAME];
    pmu_id = 0x1850;
    CHECK_IS(audio_codec_dsp_start(), -EIO);
    pmu_id = 0x18f0;
    CHECK_IS(audio_start(AUDIO_ARRAY, AUDIO_AHEAD), 0);
    CHECK_IS(audio_codec_dsp_start(), -EBUSY);
    audio_codec_dsp_stop();
    CHECK_IS(audio_read(samples, 60), 0);
    audio_stop();

    uint32_t line = *word(LINE_SELECT), started = starts;
    CHECK_IS(audio_codec_dsp_start(), 0);
    CHECK(sleep_held & SLEEP_AUDIO);
    CHECK_IS(audio_start(AUDIO_ARRAY, AUDIO_AHEAD), -EBUSY);
    CHECK_IS(audio_codec_dsp_start(), -EBUSY);
    CHECK_IS(audio_read(samples, 0), -EPIPE);
    CHECK_IS(*word(LINE_SELECT), line);
    CHECK_IS(starts, started);
    CHECK_IS(*word(CODEC + 0xc8) & 0x7fff, 0x58d0);
    CHECK_IS(*word(CODEC) & 0x83f, 0x83f);
    audio_codec_dsp_stop();
    audio_codec_dsp_stop();
    CHECK(!(sleep_held & SLEEP_AUDIO));
    CHECK_IS(*word(LINE_SELECT), line);
    CHECK_IS(audio_start(AUDIO_ARRAY, AUDIO_AHEAD), 0);
    CHECK_IS(audio_read(samples, 60), 0);
    audio_stop();

    stop_fault = "axi-idle";            /* a DSP stop that could not be verified: the codec is nobody's until reboot */
    CHECK_IS(audio_start(AUDIO_ARRAY, AUDIO_AHEAD), -EIO);
    CHECK_IS(audio_codec_dsp_start(), -EBUSY);
    CHECK(!(sleep_held & SLEEP_AUDIO));
    char json[REPORT_SIZE];
    CHECK(audio_report(json, sizeof json) > 0);
    CHECK(strstr(json, "\"path\":\"Error\"") && strstr(json, "\"stage\":\"axi-idle\"") && strstr(json, "\"on\":0"));
    stop_fault = NULL;
    puts("codec: HiFi4 uses all five channels, leaves AP DMA alone, releases the codec back to Alone, "
         "and nobody gets it after an unverified DSP stop");
}
#endif

#if BSP_BTH
static void test_counted_gate(void)
{
    trace_gate = true;
    codec_gate_get();
    codec_gate_get();
    codec_gate_put();
    CHECK_IS(gate_count, 2);
    CHECK_IS(gate_order[0], BTH);
    CHECK_IS(gate_order[1], BTH + 0x38);
    CHECK_IS(*word(BTH), 0x8000);
    CHECK_IS(*word(BTH + 0x38), 0x8000);
    codec_gate_put();
    codec_gate_put();                                /* no reference to release */
    CHECK_IS(gate_count, 4);
    CHECK_IS(gate_order[2], BTH + 0x34);
    CHECK_IS(gate_order[3], BTH + 0x04);
    CHECK_IS(*word(BTH + 0x34), 0x8000);
    CHECK_IS(*word(BTH + 0x04), 0x8000);
    trace_gate = false;

    unsigned accesses = domain_accesses;
    codec_gate_get();                                /* BTH device service */
    *word(BTH + 0x34) = *word(BTH + 0x04) = 0;
    CHECK(!audio_codec_capture_open());               /* a gate reference alone is not an AP capture */
    open_at(NULL);
    CHECK(audio_codec_capture_open());
    audio_stop();
    CHECK(!audio_codec_capture_open());
    CHECK_IS(audio_codec_dsp_start(), 0);
    CHECK(audio_codec_capture_open());
    audio_codec_dsp_stop();
    CHECK(!audio_codec_capture_open());
    CHECK_IS(*word(BTH + 0x34) | *word(BTH + 0x04), 0);
    CHECK_IS(domain_accesses - accesses, 2);          /* one read per capture, no PSC writes */
    codec_gate_put();
    CHECK_IS(*word(BTH + 0x34) & *word(BTH + 0x04), 0x8000);
    puts("PASS: BTH counted codec gate, Alone and HiFi4 sharing, no PSC power cycle or retry");
}
#endif

int main(void)
{
    audio.channel = -1;
    test_decibel();
    test_high_pass();
    test_mixer();
    test_focus();
    test_voice();
    test_driver();
    test_pace();
#if BSP_DSP
    test_codec_owners();
#endif
#if BSP_BTH
    test_counted_gate();
#endif
    printf("test_sound: %d checks passed\n", checks);
    return 0;
}
