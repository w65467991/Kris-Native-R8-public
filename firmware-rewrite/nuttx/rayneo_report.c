#include "rayneo_report.h"

#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "sleep.h"
#include "boot.h"
#if BSP_BTH
#include "bth.h"
#endif
#include "input.h"
#include "rayneo_link.h"
#include "rayneo_release.h"
#ifdef BSP_DISPLAY
#include "display.h"
#endif
#ifdef BSP_MOTION
#include "motion.h"
#endif
#ifdef BSP_POWER
#include "power.h"
#endif

enum { RECORD = 3, LOG = 4, BOARD = 5, END = 6, SLEEP_TEST = 7 };

/* A file name or an assertion's text inside quotes. */
static void plain(char *out, const char *in, size_t size)
{
    size_t i = 0;
    for (; i < size && in[i]; i++)
        out[i] = in[i] >= ' ' && in[i] < 127 && in[i] != '"' && in[i] != '\\' ? in[i] : '?';
    out[i] = 0;
}

/* What analog_boot() found and set, how the search for PSRAM's delays went, and the checks since. -1 in `wrong`: not tried. */
static size_t analog(char *out, size_t size, const struct boot_record *r)
{
#define U(x) (unsigned long)(x)
    const struct analog_boot *a = &r->analog;
    size_t at = (size_t)snprintf(out, size, ",\"analog\":{\"state\":\"%s\",\"result\":%ld,\"stage\":%lu,\"intact\":%lu,\"skipped\":%lu,\"slow\":%lu,\"core\":%lu,\"dll\":[\"%08lx\",\"%08lx\"],"
                                 "\"clock\":[\"%08lx\",\"%08lx\"],\"set\":[", boot_analog_state(r), (long)a->result, U(a->stage), U(a->intact), U(r->analog_skipped), U(r->analog_counters), U(r->analog_core),
                                 U(a->dll[0]), U(a->dll[1]), U(a->clock[0]), U(a->clock[1]));
    for (int i = 0; i < ANALOG_ENTRIES && a->entry[i].address && at < size; i++)         /* address, old, new, read back */
        at += (size_t)snprintf(out + at, size - at, "%s\"%04x %04x %04x %04x\"", i ? "," : "", a->entry[i].address, a->entry[i].old, a->entry[i].set, a->entry[i].read);
    if (at < size) at += (size_t)snprintf(out + at, size - at, "],\"range\":[%u,%u],\"delay\":[", a->range[0], a->range[1]);
    for (int i = 0; i < 4 && at < size; i++)                                            /* 5005 5006 5025 5026: before, after */
        at += (size_t)snprintf(out + at, size - at, "%s\"%04x %04x\"", i ? "," : "", a->delay[i][0], a->delay[i][1]);
    if (at < size) at += (size_t)snprintf(out + at, size - at, "],\"works\":\"");
    for (int i = 0; i < ANALOG_SIDE && i < a->side && at < size; i++) at += (size_t)snprintf(out + at, size - at, "%s%04x", i ? " " : "", a->works[i]);
    if (at < size)
        at += (size_t)snprintf(out + at, size - at, "\",\"stride\":%u,\"window\":[%u,%u,%u,%u],\"dllSlow\":\"%04x\",\"back\":\"%08lx\",\"wrong\":[%ld,%ld,%ld],\"at\":[\"%08lx\",\"%08lx\",\"%08lx\"],\"us\":%lu,"
                               "\"checks\":%lu,\"lost\":%lu,\"lostAt\":\"%08lx\"}}", a->stride, a->window[0][0], a->window[0][1], a->window[1][0], a->window[1][1], a->dll_slow, U(a->dll_back),
                               (long)(int32_t)a->wrong[0], (long)(int32_t)a->wrong[1], (long)(int32_t)a->wrong[2], U(a->wrong_at[0]), U(a->wrong_at[1]), U(a->wrong_at[2]), U(a->us),
                               U(r->memory_checks), U(r->memory_wrong), U(r->memory_at));
#undef U
    return at;
}

size_t rayneo_report_record(char *out, size_t size, const struct boot_record *r)
{
    char file[sizeof r->file + 1], text[sizeof r->text + 1];
    int at;
    if (!r) return size > 4 ? (size_t)snprintf(out, size, "null") : 0;
    plain(file, r->file, sizeof r->file);
    plain(text, r->text, sizeof r->text);
#define U(x) (unsigned long)(x)
    at = snprintf(out, size,
                  "{\"boots\":%lu,\"build\":\"%08lx\",\"stage\":%lu,\"reason\":%lu,\"missing\":%lu,\"feeds\":%lu,\"seconds\":%lu,"
                  "\"pmu\":\"%08lx\",\"remap\":\"%08lx\",\"sleep_test\":\"%08lx\",\"sleep\":\"%08lx\",\"block\":[\"%08lx\",\"%08lx\",\"%08lx\"],\"rescues\":%lu,\"rescue\":%ld,\"pending\":%lu,\"stuck\":%d,"
                  "\"mode\":\"%08lx\",\"slow\":%lu,\"core\":%lu,\"mpu\":%lu,\"tcm\":[\"%lx\",\"%lx\",\"%lx\",\"%lx\"],"
                  "\"entry\":[\"%08lx\",\"%08lx\",\"%08lx\",\"%08lx\"],\"pins\":[\"%08lx\",\"%08lx\",\"%08lx\"],"
                  "\"fault\":{\"ipsr\":%lu,\"pc\":\"%08lx\",\"lr\":\"%08lx\",\"sp\":\"%08lx\",\"cfsr\":\"%08lx\",\"hfsr\":\"%08lx\","
                  "\"address\":\"%08lx\"},\"panic\":{\"file\":\"%s\",\"line\":%lu,\"text\":\"%s\",\"caller\":\"%08lx\"}",
                  U(r->boots), U(r->build), U(r->stage), U(r->reason), U(~r->seen & ((1u << BOOT_PARTS) - 1)), U(r->feeds),
                  U(r->end_slow ? (r->end_slow - r->entry_slow) / 16384 : 0), U(r->notes[BOOT_NOTE_PMU]), U(r->notes[BOOT_NOTE_NOR_REMAP]), U(r->notes[BOOT_NOTE_SLEEP_TEST]), U(r->notes[BOOT_NOTE_SLEEP]), U(r->flag_magic), U(r->flag_state),
                  U(r->flag_attempts), U(r->rescues), (long)(int32_t)r->rescue_result, U(r->pending), r->stuck != 0, U(r->entry_mode), U(r->counters),
                  U(r->core), U(r->mpu_missing), U(r->tcm[0]), U(r->tcm[1]), U(r->tcm[2]), U(r->tcm[3]), U(r->entry_sp), U(r->entry_vtor),
                  U(r->entry_gate), U(r->entry_cpuid), U(r->entry_pins[0]), U(r->entry_pins[1]), U(r->entry_pins[2]), U(r->ipsr), U(r->frame[6]), U(r->frame[5]), U(r->sp), U(r->cfsr), U(r->hfsr),
                  U(r->cfsr & 0x80 ? r->mmfar : r->bfar), file, U(r->line), text, U(r->caller));
#undef U
    if (at > 0 && (size_t)at < size) at += (int)analog(out + at, size - (size_t)at, r);
    return at > 0 && (size_t)at < size ? (size_t)at : 0;
}

static void record(const struct rayneo_link_message *m)
{
    static char json[4800];             /* one link thread */
    size_t at = (size_t)snprintf(json, sizeof json, "{\"profile\":\"%s\",\"source\":\"%s\",\"left\":%u,\"now\":", boot_profile(), boot_source(), boot_trial_left()), part;
    (void)m;
    if (!(part = rayneo_report_record(json + at, sizeof json - at, boot_now()))) return;
    at += part;
    at += (size_t)snprintf(json + at, sizeof json - at, ",\"last\":");
    if (at >= sizeof json || !(part = rayneo_report_record(json + at, sizeof json - at, boot_last()))) return;
    at += part;
    if (at + 2 > sizeof json) return;
    memcpy(json + at, "}", 2);
    rayneo_link_send_message(RAYNEO_LINK_REPORT, RECORD, json, NULL, 0);
}

static void log_piece(const struct rayneo_link_message *m)
{
    static char piece[1024];
    char json[64], next;
    int64_t from = 0;
    if (!rayneo_link_number(m, "from", &from) || from < 0 || from > UINT32_MAX) from = 0;
    uint32_t at = (uint32_t)from, after;
    size_t size = boot_log_read(&at, piece, sizeof piece);
    after = at + size;
    snprintf(json, sizeof json, "{\"from\":%lu,\"size\":%u,\"more\":%d}", (unsigned long)at, (unsigned)size, boot_log_read(&after, &next, 1) != 0);
    rayneo_link_send_message(RAYNEO_LINK_REPORT, LOG, json, piece, size);
}

#if BSP_BTH
#define BOARD_JSON_SIZE 3072
#else
#define BOARD_JSON_SIZE 1400
#endif
static char board_json[BOARD_JSON_SIZE];           /* one link thread */
static size_t board_size;

static void __attribute__((format(printf, 1, 2))) add(const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    int size = vsnprintf(board_json + board_size, sizeof board_json - board_size, format, arguments);
    va_end(arguments);
    board_size = size < 0 || (size_t)size >= sizeof board_json - board_size ? sizeof board_json : board_size + (size_t)size;
}

#ifdef BSP_POWER
static void pair(const char *name, const struct power_now *now, int32_t left, int32_t right)
{
    char text[2][12];
    snprintf(text[0], sizeof text[0], "%ld", (long)left);
    snprintf(text[1], sizeof text[1], "%ld", (long)right);
    add("\"%s\":[%s,%s],", name, now->cell[0].present ? text[0] : "null", now->cell[1].present ? text[1] : "null");
}
#endif

static void board(const struct rayneo_link_message *m)
{
    uint32_t wakes, idle = boot_idle_ms(&wakes);
    struct mallinfo heap = mallinfo();
    struct input_status input;
    (void)m;
#define U(x) (unsigned long)(x)
    board_size = 0;
    add("{\"ms\":%lu,\"left\":%u,\"idle\":%lu,\"wakes\":%lu,\"heap\":[%lu,%lu]", U(boot_time_ms()), boot_trial_left(), U(idle), U(wakes), U(heap.fordblks), U(heap.mxordblk));
#ifdef BSP_POWER
    struct power_status p;
    struct power_now fresh;
    const struct power_cell *l = &p.cell[0], *r = &p.cell[1];
    power_status(&p);
    add(",\"battery\":{\"percent\":%d,\"state\":%d,\"source\":%d,\"readings\":%lu,\"errors\":%lu,\"mv\":[%d,%d],\"ma\":[%d,%d],\"celsius\":[%d,%d],"
        "\"level\":[%d,%d],\"status\":[\"%04x\",\"%04x\"],\"protection\":[\"%04x\",\"%04x\"]", p.percent, (int)p.state, p.source, U(p.readings), U(p.errors), l->mv, r->mv,
        l->ma, r->ma, l->celsius, r->celsius, l->level, r->level, l->status, r->status, l->protection, r->protection);
    int error = power_now(&fresh);
    if (error)
        add(",\"now\":{\"error\":%d}}", error);
    else {
        add(",\"now\":{");
        pair("ua", &fresh, fresh.cell[0].ua, fresh.cell[1].ua);
        pair("average", &fresh, fresh.cell[0].average_ua, fresh.cell[1].average_ua);
        pair("mv", &fresh, fresh.cell[0].mv, fresh.cell[1].mv);
        add("\"source\":%d}}", fresh.source);
    }
#endif
#if DEEP_SLEEP                                          /* bsp/sleep.h: how often and how long it slept deeply, and why not */
    struct sleep_status s;
    sleep_status(&s);
    add(",\"sleep\":{\"on\":%d,\"on_ms\":%lu,\"psram_us\":%lu,\"deep\":%lu,\"ms\":%lu,\"lost_ms\":%lu,\"refused\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu],\"back\":%lu,\"off\":%d,\"wake\":[\"%08lx\",\"%08lx\",\"%08lx\",\"%08lx\"],\"test_wake\":[\"%08lx\",\"%08lx\"]}",
        s.on, U(s.on_ms), U(s.psram_wake_us), U(s.deep), U(s.deep_us / 1000), U(s.lost_us / 1000), U(s.refused[0]), U(s.refused[1]), U(s.refused[2]), U(s.refused[3]), U(s.refused[4]),
        U(s.refused[5]), U(s.refused[6]), U(s.refused[7]), U(s.back), s.off, U(s.wake[0]), U(s.wake[1]), U(s.wake[2]), U(s.wake[3]), U(s.test_wake[0]), U(s.test_wake[1]));
#endif
#ifdef BSP_DISPLAY
    struct display_status d;
    display_status(&d);
    add(",\"screen\":{\"state\":%d,\"error\":%d,\"id\":\"%02x\",\"level\":%u,\"step\":%u,\"auto\":%d,\"frames\":%lu,\"errors\":%lu,\"timeouts\":%lu,\"repairs\":%lu}", (int)d.state,
        d.error, d.id, display_level(), brightness_index(), brightness_is_auto(), U(d.frames), U(d.errors), U(d.timeouts), U(d.repairs));
#endif
    input_status(&input);
    add(",\"input\":{\"lux\":%ld,\"light\":%d,\"crown\":\"%02x\",\"counts\":%ld,\"folded\":%d,\"pressed\":%d,\"errors\":%lu,\"lost\":%lu,\"boost\":%d,\"locks\":%lu}", input.lux < 0 ? -1 : (long)(input.lux * 10),
        input.light, input.crown_id, (long)input.counts, input.folded, input.pressed, U(input.i2c_errors), U(input.lost_events),
        input.boost, U(input.lock_misses));
#ifdef BSP_MOTION
    struct motion_status o;
    motion_status(&o);
    add(",\"motion\":{\"chip\":%d,\"id\":\"%02x\",\"running\":%d,\"angle\":%ld,\"tilt\":%ld,\"samples\":%lu,\"errors\":%lu,\"ups\":%lu}", (int)o.chip, o.id, o.running,
        (long)(o.angle * 10), (long)(o.tilt * 10), U(o.samples), U(o.errors), U(o.ups));
#endif
#if BSP_BTH
    static char bth[1632];
    int length = bth_report(bth, sizeof bth);
    if (length > 0 && (size_t)length < sizeof bth) add(",\"bth\":%s", bth);
#endif
#undef U
    add("}");
    if (board_size < sizeof board_json)
        rayneo_link_send_message(RAYNEO_LINK_REPORT, BOARD, board_json, NULL, 0);
}

#if DEEP_SLEEP
/* Kind 7, deep sleep (bsp/sleep.h).
   {"sleep_test":1}: the next deep sleep tests the backstops. Answers {"sleep_test":1} = armed, 0 = not a --sleep-test image, or done.
   {"deep_sleep":1} or 0: on or off for the rest of the run. Answers {"deep_sleep":n} with the state after it: on is refused in a
   --sleep-test image until the test sleep was woken by the watchdog, and after RAM or the PSRAM DLL failed. */
static void sleep_test(const struct rayneo_link_message *m)
{
    int64_t wanted = 0;
    if (rayneo_link_number(m, "deep_sleep", &wanted) && (wanted == 0 || wanted == 1))
    {
        bool on = sleep_switch(wanted == 1);
        rayneo_link_send_message(RAYNEO_LINK_REPORT, SLEEP_TEST, on ? "{\"deep_sleep\":1}" : "{\"deep_sleep\":0}", NULL, 0);
        return;
    }
    int armed = rayneo_link_number(m, "sleep_test", &wanted) && wanted == 1 ? sleep_test_arm() : 0;
    rayneo_link_send_message(RAYNEO_LINK_REPORT, SLEEP_TEST, armed ? "{\"sleep_test\":1}" : "{\"sleep_test\":0}", NULL, 0);
}
#endif

static void end_trial(const struct rayneo_link_message *m)
{
    int64_t wanted = 0;
    const bool end = rayneo_link_number(m, "end", &wanted) && wanted == 1 && BOOT_TRIAL && !boot_stuck();
#if BSP_BTH
    int64_t stop = 0;
    if (!end && BOOT_TRIAL && !boot_stuck() && rayneo_link_number(m, "bth_stop", &stop) && stop == 1) {
        char reply[48];
        snprintf(reply, sizeof reply, "{\"end\":0,\"bth_stop\":%d}", bth_end_trial());
        rayneo_link_send_message(RAYNEO_LINK_REPORT, END, reply, NULL, 0);
        return;
    }
    if (end) bth_end_trial();
#endif
    rayneo_link_send_message(RAYNEO_LINK_REPORT, END, end ? "{\"end\":1}" : "{\"end\":0}", NULL, 0);
    if (!end) return;
    usleep(500000);                     /* the answer is with the radio core by then */
    boot_reset(BOOT_TRIAL_OVER);
}

int rayneo_report_start(void)
{
    static const struct { uint32_t kind; rayneo_link_receive_fn *receive; } kinds[] = {{RECORD, record}, {LOG, log_piece}, {BOARD, board}, {END, end_trial},
#if DEEP_SLEEP
                                                                                      {SLEEP_TEST, sleep_test},
#endif
    };
    int error = 0;
    for (unsigned i = 0; !error && i < sizeof kinds / sizeof *kinds; i++)
        error = rayneo_link_attach(RAYNEO_LINK_REPORT, kinds[i].kind, kinds[i].receive, NULL);
    return error;
}
