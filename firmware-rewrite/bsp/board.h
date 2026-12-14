/* The AP side of the Bluetooth-host core (BTH), build_nuttx.py --bth (needs --dsp). The core itself is started and stopped by
 * the audio branch's bth.c (docs/hw/audio-dsp.md, D5); this is what our side of the board promises it. Study: stock-audio-study Part 9.
 */
#ifndef BSP_BOARD_H
#define BSP_BOARD_H

#include <stdbool.h>

/* True once the AP no longer needs what the core takes over or disturbs when it starts: the radio start has returned, the board
 * version is read, crown and light are probed on bus 0, the motion sensor is not started, and no audio capture is open. The core's
 * release code polls it with a bound and does not release while it is false. Call from thread context. */
bool board_ready_for_bth(void);

/* Called once by the stop code after the core is verified stopped (held in reset). Whatever the core may have left taken on our
 * side is put right here: the shared pad lock (AON 0x40080100). */
void board_bth_stopped(void);

#if defined(BSP_BTH) && BSP_BTH
/* Called exactly once per stop that touched the block, when the stop ends. True follows power_off(). False means the
 * reset could not be verified, so the block is still powered and the core's CPU may still run. */
void board_bth_stop_ended(bool powered_off);
#endif

/* The six numbers of the neck endpoint's calibration command 0x20, as the stock sends them (neck_posture_manager_ap_init 0x106b0c48,
 * stock-audio-study/part9c): { roll, pitch, yaw, bias 0, bias 1, bias 2 }. Always filled: the angles from the factory text at +0x81
 * when it parses and lies within 15 of the stock's defaults, else the defaults 101, -65, -65; the bias from the text at +0xc1 when it
 * parses, else 0, 0, 0 (no range check). True when the angles came from the factory data. */
bool board_neck_calibration(float out[6]);

#endif
