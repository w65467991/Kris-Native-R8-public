/* Operating system side of the drivers for compare.py: the functions of tests/display/target.c, which harness.py answers,
 * and the parts of libm that motion.c needs. */
#include "../display/target.c"

#include "boot.h"
#include "charge.h"
#include "motion.h"
#include "power.h"

bool boot_may(bool on) { return on; }
bool gauges_lock(int timeout_ms) { (void)timeout_ms; return true; }
void gauges_unlock(void) { }
bool boot_stuck(void) { return false; }                  /* an image that stays, first run */
const struct boot_record *boot_last(void) { return 0; }

CATCH float sinf(float x) { __asm__ volatile(""); return x; }
CATCH float cosf(float x) { __asm__ volatile(""); return x; }

void *const keep_power[] = {
    power_update, power_status, power_start_hardware, clock_unix, clock_set_unix, motion_start_hardware, motion_read, motion_stop,
    motion_status, charge_pass, charge_cut_off, power_pmu_off,
};
