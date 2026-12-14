/* Everything that writes to the two MAX17335: charging, and cutting the cells off.
 *
 * Each chip charges its cell by itself, but only while the processor says every 1.4 s that a source is there. This file says
 * so, with the voltage and the current of the stock, and does nothing else. Study: docs/hw/power.md section 4.
 *
 * Who may: an image that stays and is built with CHARGE_WRITES=1, always. A trial image only while boot_stuck(): it found no way
 * back to the old firmware, so nobody else will ever charge. A trial that still has its way back writes nothing to a gauge. That is
 * one function, charge_allowed(), which asks boot_may(), and every write asks it.
 *
 *   CHARGE_WRITES=1   an image that stays charges. Without it such an image has no charging code
 *   POWER_OFF=1       charge_cut_off(), which power.c needs for an empty battery
 */
#ifndef BSP_CHARGE_H
#define BSP_CHARGE_H

#include <stdbool.h>
#include <stdint.h>

#include "boot.h"

#ifndef CHARGE_WRITES
#define CHARGE_WRITES 0
#endif
#ifndef POWER_OFF
#define POWER_OFF 0
#endif
#define CHARGE_ON BOOT_CODE(CHARGE_WRITES)

enum charge_step {
    CHARGE_NONE,            /* no source, or no answer that can be true */
    CHARGE_NORMAL,          /* 4530 mV, 72 mA a cell: max17335_charge_apply_usb_manual_mode 0x1081fa9c */
    CHARGE_WARM,            /* 4300 mV, 120 mA, from 45 to 60 degrees: max17335_charge_temp_monitor_worker 0x1081f8ac */
};

struct charge_status {
    bool source;                    /* as the rule below sees it: unplugged counts after 1.2 s */
    struct charge_cell {
        enum charge_step step;      /* what the chip was set to */
        int8_t celsius;
        uint32_t feeds, errors;
    } cell[2];
    uint8_t locked_out;             /* a bit per gauge: its write protection read back wrong three times; nothing more is written to it */
    uint32_t protection_retries;    /* tries beyond the first that set the protection right in the end */
};

bool charge_allowed(void);

/* One turn. Returns the milliseconds until the next one, or -1 = when the voltage at the contacts changes. Thread context,
 * one caller. */
int charge_pass(void);
void charge_status(struct charge_status *out);

/* Disconnects both cells: "ship mode", what the stock does before it switches off with an empty battery
 * (max17335_enter_ship_mode 0x107442f0). Some seconds later the glasses have no supply. Only voltage at the charging contacts
 * ends it; the button does not. Returns the number of cells that took the command. */
int charge_cut_off(void);

#endif
