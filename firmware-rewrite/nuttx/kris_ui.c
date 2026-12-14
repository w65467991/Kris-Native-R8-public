/* Kris native scene controller. The phone sends UTF-8 data, never layout or
 * executable code. Page selection, timers, focus, recording and confirmations
 * live here. Stock firmware and the Mac project's modules are not inputs. */
#include "rayneo_release.h"
#ifdef RAYNEO_KRIS_LENS
#include "best1700_io.h"
#include "kris_graphics.h"
#include "kris_audio.h"
#include "kris_ui.h"
#include "rayneo_link.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { HOME, LAUNCHER, DETAIL, VOICE };
enum { SESSIONS, TASKS, NOTICES, MORE, NAV, TRANSLATE, PROMPTER, NOTE, REC, LIFE, WEATHER, COUNT };
enum { IDLE, CONNECTING, LISTEN, REPLY, WORK, QUESTION, RESULT, VOICE_ERROR };
enum {
    HELLO = 1,
    /* 2 was R7's clock: the phone's sync_time sets the one of the glasses, see kris_ui_clock() */
    CONTENT = 3,
    VOICE_UPDATE = 4,
    FEATURE_ACK = 5,
    ROUTE = 6,
    HEARTBEAT = 7,
    LEVEL = 8,
    EVENT = 128,
    CAPABILITIES = 129
};
enum { DIM = 5, SOFT = 9, INK = 12, SIGNAL = 15, TICKS = BEST1700_TICKS_PER_MS };
static const char *const names[] = {"会话",   "任务", "通知", "更多", "导航", "翻译",
                                    "提词器", "笔记", "录音", "智记", "天气"};
static const char *const ids[] = {"sessions", "tasks", "notices", "more", "nav",    "translate",
                                  "prompter", "note",  "record",  "life", "weather"};
static const char *const days[] = {"星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"};
struct content {
    char line[6][180];
};
static struct content cards[COUNT];
static char heard[180], spoken[180], progress[180], hint[100];
static struct {
    uint8_t x, y;
} path[40];
static uint8_t levels[40];
static unsigned points, page, selected, phase, option, cue, marks;
static bool linked;                     /* a phone has registered */
static bool online, dirty, active, pending, finished, playing, audio_on;
static uint32_t serial, turn, started, heartbeat, last_draw, last_second, cue_time;

static void copy(char *dst, size_t cap, const char *src) { snprintf(dst, cap, "%s", src); }
static const char *line(unsigned i) { return cards[selected].line[i]; }
static const char *fallback(const char *s, const char *other) { return *s ? s : other; }
static uint32_t number32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void write32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) {
        p[i] = v & 255;
        v >>= 8;
    }
}
static void event(const char *verb, const char *parameter)
{
    if (!online)
        return;
    uint8_t packet[180] = {1, EVENT};
    write32(packet + 2, turn);
    size_t a = strlen(verb) + 1, b = strlen(parameter) + 1;
    if (a + b + 6 > sizeof(packet))
        return;
    memcpy(packet + 6, verb, a);
    memcpy(packet + 6 + a, parameter, b);
    rayneo_kris_send(0xf1, packet, 6 + a + b);
}
static void stop_audio(void)
{
    if (audio_on)
        kris_audio_stop();
    audio_on = false;
}
static void renew(void)
{
    turn = ++serial;
    if (!turn)
        turn = ++serial;
    started = best1700_ticks();
    pending = false;
}
static unsigned age(uint32_t now) { return (now - started) / (1000 * TICKS); }
static void timer_string(char *buf, size_t size, unsigned seconds)
{
    snprintf(buf, size, "%u:%02u", seconds / 60, seconds % 60);
}
static void label(const char *text) { kg_text(20, 11, 490, 20, INK, text); }
static void footer(const char *text) { kg_text(20, 179, 502, 17, SOFT, text); }
static void band(unsigned fill)
{
    kg_box(90, 207, 360, 3, 1, DIM, true);
    if (fill)
        kg_box(90, 207, fill, 3, 1, SIGNAL, true);
}

static void wrapped(const char *s, int y, unsigned rows, int size, unsigned shade)
{
    char buf[180];
    for (unsigned row = 0; *s && row < rows; row++) {
        unsigned n = 0;
        int width = 0;
        while (*s && *s != '\n') {
            unsigned char c = (unsigned char)*s;
            size_t len = c < 128 ? 1 : (c < 224 ? 2 : (c < 240 ? 3 : 4));
            size_t rest = strlen(s);
            if (len > rest)
                len = 1;
            char unit[5] = {0};
            memcpy(unit, s, len);
            int step = kg_width(size, unit);
            if (width + step > 497 || n + len >= sizeof(buf))
                break;
            memcpy(buf + n, s, len);
            n += len;
            s += len;
            width += step;
        }
        if (*s == '\n')
            s++;
        buf[n] = 0;
        kg_text(20, y, 500, size, shade, buf);
        y += size + 5;
    }
}

static int battery = -1;                /* percent, of the glasses */
static int64_t local;                   /* seconds since 1970 in the wearer's zone; 0 = nobody knows the time */
static int zone;                        /* seconds east of UTC; 0 also until a phone has said it, so the page says UTC then */

static void home(void)
{
    char clock[10] = "--:--", date[60] = "等待手机校时", level[16] = "--%";
    time_t seconds = (time_t)local;
    struct tm t;
    if (local && gmtime_r(&seconds, &t)) {
        snprintf(clock, sizeof(clock), "%02u:%02u", (unsigned)t.tm_hour, (unsigned)t.tm_min);
        snprintf(date, sizeof(date), "%d月%d日 %s%s", t.tm_mon + 1, t.tm_mday, days[t.tm_wday], zone ? "" : " UTC");
    }
    kg_digits(22, 20, 90, SIGNAL, clock);
    kg_text(22, 111, 230, 20, INK, date);
    kg_box(23, 153, 21, 10, 2, DIM, false);
    kg_line(45, 156, 45, 160, DIM);
    if (battery >= 0)
        snprintf(level, sizeof(level), "%d%%", battery);
    kg_text(54, 147, 120, 17, DIM, level);
    kg_line(264, 26, 264, 184, 3);
    kg_line(284, 108, 520, 108, 3);
    kg_text(284, 22, 237, 20, SOFT, "会话");
    kg_text(284, 51, 237, 24, SIGNAL,
            fallback(cards[SESSIONS].line[0], online ? "暂无待处理" : linked ? "手机已连接" : "手机未连接"));
    kg_text(284, 83, 237, 18, SOFT, cards[SESSIONS].line[1]);
    kg_text(284, 122, 60, 21, INK, "Kris");
    kg_mascot(329, 119, SOFT, false);
    kg_text(284, 146, 239, 21, INK, "长按旋钮叫我");
}

static void launcher(void)
{
    unsigned group = selected / 4;
    for (unsigned k = 0; k < 4 && group * 4 + k < COUNT; k++) {
        int cx = 90 + 120 * k;
        unsigned i = group * 4 + k;
        bool focus = i == selected;
        kg_box(cx - (focus ? 51 : 46), focus ? 29 : 34, focus ? 102 : 92, focus ? 102 : 92, focus ? 30 : 25,
               focus ? SIGNAL : 3, false);
        kg_icon(i, cx, 80, focus ? SIGNAL : SOFT);
        kg_text(cx - kg_width(22, names[i]) / 2, 144, 113, 22, focus ? SIGNAL : SOFT, names[i]);
    }
    for (unsigned i = 0; i < 3; i++)
        kg_box(249 + 15 * i, 205, i == group ? 15 : 5, 5, 2, i == group ? SIGNAL : 4, true);
}

static void mini_map(void)
{
    if (points < 2)
        return;
    for (unsigned i = 1; i < points; i++) {
        int a = 304 + path[i - 1].x * 212 / 255, b = 23 + path[i - 1].y * 164 / 255;
        int c = 304 + path[i].x * 212 / 255, d = 23 + path[i].y * 164 / 255;
        kg_line(a, b, c, d, INK);
        kg_line(a + 1, b, c + 1, d, INK);
    }
    kg_box(300 + path[0].x * 212 / 255, 19 + path[0].y * 164 / 255, 9, 9, 4, SIGNAL, false);
    kg_box(300 + path[points - 1].x * 212 / 255, 19 + path[points - 1].y * 164 / 255, 9, 9, 4, SIGNAL, true);
}

static void feature(uint32_t now)
{
    char buf[64];
    label(names[selected]);
    switch (selected) {
    case NAV:
        kg_text(20, 48, 278, 29, SIGNAL, fallback(line(0), "等待目的地"));
        if (*line(1)) {
            kg_digits(20, 91, 43, SIGNAL, active ? line(5) : line(1));
            kg_text(100, 106, 160, 18, SOFT, active ? "米" : "分钟");
        }
        if (!active && *line(2)) {
            kg_digits(157, 91, 43, INK, line(2));
            kg_text(246, 106, 44, 18, SOFT, "米");
        }
        kg_text(20, 141, 285, 20, INK, active ? line(4) : line(3));
        mini_map();
        break;
    case PROMPTER: {
        unsigned count = 0;
        while (count < 6 && *line(count))
            count++;
        if (count) {
            if (cue >= count)
                cue = count - 1;
            snprintf(buf, sizeof(buf), "%u/%u", cue + 1, count);
            kg_text(455, 12, 65, 18, SOFT, buf);
            wrapped(line(cue), 52, 2, 24, SIGNAL);
            if (cue + 1 < count)
                kg_text(20, 120, 498, 19, SOFT, line(cue + 1));
        } else
            kg_text(20, 63, 500, 22, SOFT, "等待手机传稿");
        break;
    }
    case LIFE:
        kg_text(417, 12, 100, 19, active ? SIGNAL : SOFT, active ? "● 开着" : "未开启");
        timer_string(buf, sizeof(buf), active ? age(now) : 0);
        kg_digits(20, 52, 44, INK, buf);
        kg_text(156, 72, 250, 20, SOFT, "本次");
        kg_box(20, 119, 500, 12, 6, DIM, false);
        kg_text(20, 136, 500, 17, DIM,
                "6                    10                    14                    18                    22");
        kg_text(20, 158, 505, 18, INK, fallback(line(1), "没有已保存的事件"));
        break;
    case REC:
    case NOTE:
        if (selected == NOTE && finished) {
            kg_text(20, 49, 492, 27, SIGNAL, fallback(line(0), "笔记已结束"));
            wrapped(line(1), 95, 2, 20, INK);
            break;
        }
        timer_string(buf, sizeof(buf), active ? age(now) : 0);
        if (selected == NOTE && active) {
            kg_text(432, 12, 93, 18, SOFT, buf);
            wrapped(fallback(line(1), "等待转写"), 57, 3, 22, INK);
        } else {
            kg_digits(20, 52, 61, active ? SIGNAL : SOFT, buf);
            snprintf(buf, sizeof(buf), "已标 %u 处重点", marks);
            kg_text(20, 124, 505, 19, INK, buf);
            if (selected == REC && active)
                for (unsigned i = 0; i < 40; i++) {
                    int height = 1 + levels[i] * 2;
                    kg_line(247 + i * 7, 90 - height / 2, 247 + i * 7, 90 + height / 2, INK);
                }
        }
        if (active)
            kg_box(3, 18, 9, 9, 4, SIGNAL, true);
        break;
    case TRANSLATE:
        kg_text(99, 13, 350, 18, SOFT, fallback(line(0), "英 → 中"));
        kg_text(20, 57, 495, 20, SOFT, line(1));
        wrapped(fallback(line(2), active ? "等待下一句" : "尚未开启"), 97, 2, 24, SIGNAL);
        break;
    case WEATHER:
        kg_text(370, 12, 155, 19, SOFT, line(0));
        kg_digits(20, 49, 62, SIGNAL, fallback(line(1), "--"));
        if (*line(2))
            kg_icon(WEATHER, 150, 84, INK);
        kg_text(180, 58, 328, 29, INK, fallback(line(2), "暂无预报"));
        kg_text(145, 103, 361, 20, SOFT, line(3));
        kg_line(20, 144, 520, 144, 3);
        kg_text(20, 151, 500, 16, DIM, line(4));
        break;
    case MORE:
        kg_text(20, 55, 500, 25, SIGNAL, "Kris · 独立 NuttX");
        kg_text(20, 97, 500, 19, INK, "OpenCode · Sol Ultrafast · xhigh");
        kg_text(20, 133, 500, 18, SOFT, "Qwen Audio Live · 耳机播放");
        break;
    default:
        kg_text(20, 58, 498, 25, SIGNAL, fallback(line(0), linked ? "暂无内容" : "请连接手机"));
        wrapped(line(1), 99, 2, 20, INK);
        break;
    }
    const char *action = "双击返回";
    if (selected == PROMPTER)
        action = playing ? "单击暂停，旋转翻行" : "单击播放，旋转翻行";
    else if (selected == REC || selected == NOTE)
        action = active ? "单击标重点，双击结束" : finished ? "双击返回" : "单击开始，双击返回";
    else if (selected == NAV || selected == TRANSLATE || selected == LIFE)
        action = active ? "单击切换，双击结束" : "单击开始，双击返回";
    footer(*hint ? hint : action);
    if (active || playing)
        band(300);
}

static void voice(uint32_t now)
{
    const char *const phase_names[] = {"Kris",          "连接中",        "在听", "Kris",
                                       "OpenCode 在办", "OpenCode 在问", "完成", "未完成"};
    const char *title = phase_names[phase];
    kg_text(20, 12, 350, 21, phase == LISTEN ? SIGNAL : INK, title);
    kg_mascot(28 + kg_width(21, title), 15, SOFT, phase == WORK && (age(now) & 1));
    char t[20];
    timer_string(t, sizeof(t), age(now));
    kg_text(449, 13, 78, 19, SOFT, t);
    if (phase == QUESTION) {
        wrapped(spoken, 48, 2, 24, SIGNAL);
        kg_text(26, 114, 450, 19, option ? SOFT : SIGNAL, option ? "确认" : "› 确认");
        kg_text(26, 147, 450, 19, option ? SIGNAL : SOFT, option ? "› 先等等" : "先等等");
    } else {
        if (*heard)
            kg_text(20, 49, 500, 19, SOFT, heard);
        wrapped(spoken, *heard ? 87 : 53, 3, 23, SIGNAL);
        if (phase == WORK || phase == VOICE_ERROR)
            footer(progress);
    }
    if (phase == LISTEN || phase == REPLY || phase == WORK)
        band(phase == LISTEN ? 360 : 180);
}

static void draw(uint32_t now)
{
    kg_clear();
    switch (page) {
    case HOME:
        home();
        break;
    case LAUNCHER:
        launcher();
        break;
    case DETAIL:
        feature(now);
        break;
    case VOICE:
        voice(now);
        break;
    }
    best1700_scanout();
    dirty = false;
    last_draw = now;
    last_second = age(now);
}

void kris_ui_reset(void)
{
    stop_audio();
    page = HOME;
    selected = 0;
    phase = IDLE;
    online = active = pending = playing = finished = false;
    linked = rayneo_link_registered();
    points = marks = cue = 0;
    memset(cards, 0, sizeof(cards));
    memset(levels, 0, sizeof(levels));
    hint[0] = heard[0] = spoken[0] = progress[0] = 0;
    renew();
    draw(best1700_ticks());
}

static void finish_feature(void)
{
    stop_audio();
    active = pending = playing = false;
    event("stop", ids[selected]);
    if (selected == NOTE) {
        finished = true;
        hint[0] = 0;
    } else
        page = LAUNCHER;
}

void kris_ui_key(unsigned key)
{
    uint32_t now = best1700_ticks();
    dirty = true;
    hint[0] = 0;
    if (key == 11 && page != VOICE) {
        if (active || pending)
            finish_feature();
        renew();
        page = VOICE;
        phase = online ? CONNECTING : VOICE_ERROR;
        option = 0;
        heard[0] = progress[0] = 0;
        copy(spoken, sizeof(spoken), online ? "正在连接千问" : linked ? "手机未响应" : "请先连接手机");
        event("voice", "start");
        return;
    }
    if (page == VOICE) {
        if (phase == QUESTION && (key == 1 || key == 2)) {
            option = !option;
            return;
        }
        if (phase == QUESTION && key == 0) {
            event("answer", option ? "no" : "yes");
            phase = WORK;
            copy(spoken, sizeof(spoken), "已回复，等待结果");
            return;
        }
        if (key == 0 || key == 3 || key == 11) {
            stop_audio();
            event("voice", "stop");
            renew();
            phase = IDLE;
            page = HOME;
        }
        return;
    }
    if (page == HOME) {
        if (key != 3) {
            page = LAUNCHER;
            selected = 0;
        }
        return;
    }
    if (page == LAUNCHER) {
        if (key == 3 || (key == 1 && !selected)) {
            page = HOME;
            return;
        }
        if (key == 1) {
            selected--;
            return;
        }
        if (key == 2) {
            if (selected + 1 < COUNT)
                selected++;
            return;
        }
        if (key == 0) {
            renew();
            page = DETAIL;
            cue = marks = 0;
            active = playing = finished = false;
            event("open", ids[selected]);
        }
        return;
    }
    if (key == 3) {
        if (active || pending)
            finish_feature();
        else {
            page = LAUNCHER;
            playing = false;
            renew();
        }
        return;
    }
    if (selected == PROMPTER) {
        unsigned count = 0;
        while (count < 6 && *line(count))
            count++;
        if (key == 0 && count) {
            playing = !playing;
            if (playing && cue + 1 == count)
                cue = 0;
            cue_time = now;
        }
        if (key == 1 && cue)
            cue--;
        if (key == 2 && cue + 1 < count)
            cue++;
        return;
    }
    if (key != 0)
        return;
    if (!online) {
        copy(hint, sizeof(hint), linked ? "手机未响应" : "手机未连接");
        return;
    }
    if (active) {
        if (selected == REC || selected == NOTE) {
            marks++;
            event("mark", ids[selected]);
        } else
            event("next", ids[selected]);
        return;
    }
    if (pending)
        return;
    if (selected == MORE)
        return;
    if (selected == WEATHER || selected == SESSIONS || selected == TASKS || selected == NOTICES) {
        event("open", ids[selected]);
        return;
    }
    finished = false;
    pending = true;
    started = now;
    event("start", ids[selected]);
    copy(hint, sizeof(hint), "等待手机确认");
}

void kris_ui_tick(void)
{
    uint32_t now = best1700_ticks();
    if (linked != rayneo_link_registered()) {
        linked = !linked;
        dirty = true;
    }
    if (online && now - heartbeat > 45000u * TICKS) {
        kris_ui_reset();
        return;
    }
    if (pending && age(now) > 15) {
        pending = false;
        copy(hint, sizeof(hint), "手机未响应");
        dirty = true;
    }
    if (page == VOICE && phase == CONNECTING && age(now) > 20) {
        phase = VOICE_ERROR;
        copy(spoken, sizeof(spoken), "语音服务未响应");
        dirty = true;
    }
    if (playing && now - cue_time >= 3000u * TICKS) {
        if (cue < 5 && *line(cue + 1))
            cue++;
        else
            playing = false;
        cue_time = now;
        dirty = true;
    }
    if (audio_on) {
        uint8_t p[248];
        uint32_t seq;
        if (kris_audio_read(p + 8, &seq)) {
            write32(p, turn);
            write32(p + 4, seq);
            rayneo_kris_send(0xf2, p, sizeof(p));
        }
    }
    if ((page == VOICE || active) && age(now) != last_second)
        dirty = true;
    if (dirty && now - last_draw >= 60 * TICKS)
        draw(now);
}

void kris_ui_battery(int percent)
{
    if (percent != battery && page == HOME)
        dirty = true;
    battery = percent;
}

void kris_ui_clock(int64_t utc, int east)
{
    int64_t now = utc ? utc + east : 0;
    if (page == HOME && (now / 60 != local / 60 || !east != !zone))
        dirty = true;
    local = now;
    zone = east;
}

unsigned kris_ui_wait(void)
{
    return audio_on ? 10 : dirty ? 60 : playing || pending || active || page == VOICE ? 100 : 1000;
}

bool kris_ui_busy(void) { return (page == VOICE && phase != RESULT && phase != VOICE_ERROR) || active || pending; }

/* NUL-delimited UTF-8 fields, each bounded by the destination storage. */
static int fields(const uint8_t *p, size_t n, const char **out, int max)
{
    int count = 0;
    while (n) {
        const uint8_t *end = memchr(p, 0, n);
        if (!end || end - p >= 180 || count == max)
            return -1;
        out[count++] = (const char *)p;
        size_t len = end - p + 1;
        p += len;
        n -= len;
    }
    return count;
}

void kris_ui_message(const uint8_t *p, size_t n)
{
    if (n < 6 || p[0] != 1)
        return;
    unsigned op = p[1];
    uint32_t id = number32(p + 2), now = best1700_ticks();
    p += 6;
    n -= 6;
    if (op == HELLO && n == 0) {
        if (!online) {
            online = true;
            dirty = true;
        }
        heartbeat = now;
        static const uint8_t caps[] = "\x01\x81\0\0\0\0Kris-NuttX\0opus-stereo-16k-20ms";
        rayneo_kris_send(0xf1, caps, sizeof(caps));
        return;
    }
    if (!online)
        return;
    heartbeat = now;
    if (op == HEARTBEAT)
        return;
    if (id && id != turn)
        return;
    if (op == LEVEL) {
        if (id == turn && audio_on && n == 1 && *p < 16) {
            memmove(levels, levels + 1, sizeof(levels) - 1);
            levels[39] = *p;
            dirty = true;
        }
        return;
    }
    if (op == ROUTE) {
        if (n % 2 || n > sizeof(path))
            return;
        memcpy(path, p, n);
        points = n / 2;
        dirty = true;
        return;
    }
    const char *f[7];
    int k = fields(p, n, f, 7);
    if (k < 0)
        return;
    if (op == CONTENT && k >= 2) {
        unsigned i = 0;
        while (i < COUNT && strcmp(ids[i], f[0]))
            i++;
        if (i == COUNT)
            return;
        memset(&cards[i], 0, sizeof(cards[i]));
        for (int j = 1; j < k; j++)
            copy(cards[i].line[j - 1], sizeof(cards[i].line[0]), f[j]);
    } else if (op == VOICE_UPDATE && page == VOICE && turn == id && k == 4) {
        const char *const states[] = {"", "", "listen", "reply", "work", "question", "result", "error"};
        unsigned i = LISTEN;
        while (i <= VOICE_ERROR && strcmp(states[i], f[0]))
            i++;
        if (i > VOICE_ERROR)
            return;
        if (i == LISTEN && !audio_on) {
            audio_on = kris_audio_start();
            if (!audio_on) {
                phase = VOICE_ERROR;
                copy(spoken, sizeof(spoken), "麦克风未就绪");
                event("voice", "stop");
                dirty = true;
                return;
            }
        }
        if (i == RESULT || i == VOICE_ERROR)
            stop_audio();
        phase = i;
        option = 0;
        copy(heard, sizeof(heard), f[1]);
        copy(spoken, sizeof(spoken), f[2]);
        copy(progress, sizeof(progress), f[3]);
    } else if (op == FEATURE_ACK && page == DETAIL && turn == id && k == 2 &&
               (pending || (active && !strcmp(f[0], "error")))) {
        pending = false;
        active = !strcmp(f[0], "ready");
        if (!active)
            stop_audio();
        if (active && (selected == REC || selected == NOTE || selected == TRANSLATE)) {
            audio_on = kris_audio_start();
            if (!audio_on) {
                active = false;
                event("stop", ids[selected]);
            }
        }
        started = now;
        copy(hint, sizeof(hint), active ? "" : fallback(f[1], "输入源未就绪"));
    } else
        return;
    dirty = true;
}
#endif
