/* What app_lens.h wants to know of these glasses, from the drivers of bsp/ that this image has. */
#include <malloc.h>
#include <string.h>

#include "app_private.h"
#include "best1700_io.h"
#include "boot.h"
#include "input.h"
#include "kris_lens.h"
#include "rayneo_link.h"
#include "rayneo_release.h"
#ifdef RAYNEO_AUDIO
#include "audio.h"
#include "audio_stream.h"
#include "rayneo_ble.h"
#endif
#ifdef BSP_DISPLAY
#include "display.h"
#endif
#ifdef BSP_MOTION
#include "motion.h"
#endif
#ifdef BSP_POWER
#include "power.h"
#endif

void app_port_board(struct app_board *board)
{
    memset(board, 0, sizeof *board);
    board->battery = -1;
    board->zone = rayneo_link_zone() / 60;
    board->automatic = brightness_is_auto();
#ifdef BSP_DISPLAY
    board->level = (uint8_t)display_level();
#endif
#ifdef RAYNEO_AUDIO
    board->microphone = true;
#endif
#ifdef BSP_POWER
    struct power_status battery;
    power_status(&battery);
    if (battery.readings) board->battery = battery.percent;
    if (clock_unix(&board->utc)) board->utc = 0;
#endif
#ifdef BSP_MOTION
    struct motion_status motion;
    motion_status(&motion);
    board->head = motion.chip != MOTION_NONE;
    board->watching = motion.running;
    board->starts = motion.starts > 255 ? 255 : (uint8_t)motion.starts;
    board->pitch = (int)(motion.angle * 10);
#endif
}

void app_port_heap(uint32_t out[4])
{
    struct mallinfo m = mallinfo();
    out[0] = (uint32_t)m.arena;
    out[1] = (uint32_t)m.fordblks;
    out[2] = (uint32_t)m.mxordblk;
    out[3] = (uint32_t)m.uordblks;
}

/* 52 bytes and the first 32 of 34, lens-native/firmware/docs/PROTOCOL.md "Microphone modes". Differences: what belongs to the stock's
   recorder is 0; the counters of frames are those of the last stream; instead of the length of the reply list its bytes. */
bool app_port_sound(uint8_t out[84])
{
#ifdef RAYNEO_AUDIO
    struct audio_stream_status s;
    struct audio_status voice;
    const struct rayneo_ble_status *b = &rayneo_ble_status;
    audio_stream_status(&s);
    audio_status(&voice);
    const bool two = s.open && s.channels == 2, live = s.open && s.flags;
    const unsigned kind = two ? 2 : live ? 1 : 0, up = !two ? 4 : s.pickup == AUDIO_AROUND ? 3 : 2;
    uint8_t *p = out;
    memset(out, 0, 84);
    *p++ = (uint8_t)((s.open ? kind | 0xc0 : 0) | (live ? 0x0c | voice.wearer << 4 | voice.someone << 5 : 0));
    *p++ = (uint8_t)(live | two << 1 | (two && up == 3) << 2 | (two ? s.options << 3 : 0));
    *p++ = (uint8_t)up;
    *p++ = two ? (uint8_t)up : 0;
    *p++ = (uint8_t)(s.bad << 3);
    *p++ = (uint8_t)(b->connected << 4 | live << 6);
    p = app_put(p, s.packets % 16384, 2) + 10;
    app_put(p + 4 * (s.channels == 2 ? 2 : s.flags), s.packets, 4);
    p = app_put(p + 12 + 2 * 3, s.refused, 2) + 2 * 6;
    p = app_put(p, 0xffff, 2);

    p = app_put(app_put(app_put(p, b->interval, 2), b->latency, 2), b->timeout, 2) + 2;
    p = app_put(p, b->interval_asked, 2) + 2;
    p = app_put(p, b->mtu, 2);
    *p++ = b->phy_tx;
    *p++ = b->phy_rx;
    *p++ = two ? s.rate : 0xff;
    *p++ = two ? s.bound : 0;
    *p = (uint8_t)(two ? 4 | s.fast | s.fast << 1 : 0);
    p += 2;
    p = app_put(app_put(p, b->sound_frames, 2), b->sound_frames_max, 2);
    p = app_put(p, b->reply_bytes > 65535 ? 65535 : b->reply_bytes, 2);
    app_put(p, b->sound_dropped, 4);
    return true;
#else
    (void)out;
    return false;
#endif
}

uint32_t app_port_ms(void) { return boot_time_ms(); }
uint32_t app_port_us(void) { return (uint32_t)boot_time_us(); }
uint8_t *app_port_frame(void) { return (uint8_t *)best1700_framebuffer(); }

void app_port_show(unsigned row, unsigned rows)
{
#ifdef BSP_DISPLAY
    display_present(app_port_frame() + row * BEST1700_PANEL_PITCH, BEST1700_PANEL_PITCH, row, rows);
#else
    (void)row;
    (void)rows;
#endif
}

void app_port_changed(void) { input_post(0, 0); }       /* the main loop looks again; it takes no event of type 0 for a press */
bool app_port_room(void) { return rayneo_lens_room(); }
