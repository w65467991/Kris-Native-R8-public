/* The AP side of the Bluetooth-host core: board.h. Only in an image built with --bth (build_nuttx.py drops this file otherwise). */
#if defined(BSP_BTH) && BSP_BTH
#include "board.h"

#include "audio.h"
#include "bt.h"
#include "input.h"
#include "motion.h"

#include <stdint.h>

void board_bth_stop_ended(bool powered_off)
{
    (void)powered_off;
}

bool board_ready_for_bth(void)
{
    return bt_start_returned() && board_version_read() && input_probes_done() &&
           !motion_started() && !audio_capture_open();
}

void board_bth_stopped(void)
{
    input_pad_lock_after_bth();
}

enum { FACTORY = 0x30ff2000, FACTORY_MAGIC = 0x0135011b, FACTORY_ANGLES = 0x81, FACTORY_BIAS = 0xc1, TEXT = 64 };

/* parse_float_array 0x106b0b84: the first three comma-separated decimals, no range check; fewer than three is a failure. The same
 * reading of a number as motion_mount(). */
static bool three_numbers(const char *text, unsigned length, float out[3])
{
    unsigned i = 0, found = 0;
    float value[3];

    while (found < 3 && i < length && text[i]) {
        float sign = 1, scale = 1, number = 0;
        bool digits = false;
        while (i < length && (text[i] == ',' || text[i] == ' '))
            i++;
        if (i < length && (text[i] == '-' || text[i] == '+'))
            sign = text[i++] == '-' ? -1 : 1;
        for (bool point = false; i < length && ((text[i] >= '0' && text[i] <= '9') || (text[i] == '.' && !point)); i++) {
            if (text[i] == '.') {
                point = true;
                continue;
            }
            digits = true;
            if (number < 1000000)
                number = number * 10 + (float)(text[i] - '0');
            else
                break;
            if (point)
                scale *= 10;
        }
        if (!digits)
            break;
        while (i < length && text[i] && text[i] != ',')
            i++;
        value[found++] = sign * number / scale;
    }
    for (int k = 0; k < 3; k++)
        out[k] = found == 3 ? value[k] : 0;
    return found == 3;
}

bool board_neck_calibration(float out[6])
{
    const char *angles = "", *bias = "";
    unsigned length = 0;
    if (IO_REG(FACTORY + 0x1ffc) == FACTORY_MAGIC) {                    /* checked again at 0x106b0d44: else nothing is parsed */
        angles = (const char *)(uintptr_t)(FACTORY + FACTORY_ANGLES);
        bias = (const char *)(uintptr_t)(FACTORY + FACTORY_BIAS);
        length = TEXT;
    }
    bool factory = motion_mount(angles, length, out);                  /* the 15-degree check of 0x106b0d5a, defaults otherwise */
    three_numbers(bias, length, out + 3);                               /* kept even when the angles fall back */
    return factory;
}
#endif
