/* The operating system side of the drivers for the register comparison: compare.py catches every call to these
 * functions by its symbol and does the work (time, locks, interrupts) in Python. */
#include <stdarg.h>
#include <string.h>

#include "display.h"
#include "input.h"
#include "sysfreq.h"

#define CATCH __attribute__((noinline, used, noipa))

#ifdef DISPLAY_SYSFREQ_TEST
CATCH int snprintf(char *to, size_t size, const char *format, ...)
{
    (void)format;
    if (size) *to = 0;
    return 0;
}
__attribute__((section(".itcm"), noreturn))
void boot_reset_chip_itcm(void) { for (;;) __asm__ volatile(""); }
#else
/* Audio and power register comparisons use the display only as a neighbour. */
CATCH int sysfreq_pll_take(unsigned user) { (void)user; return 0; }
#endif

#if BSP_BTH
#include "board.h"
#include "i2c.h"
#include "motion.h"

CATCH bool bt_start_returned(void) { return false; }
CATCH bool audio_capture_open(void) { return false; }
#endif

CATCH void io_lock(enum io_lock lock) { (void)lock; __asm__ volatile(""); }
CATCH void io_unlock(enum io_lock lock) { (void)lock; __asm__ volatile(""); }
CATCH int io_sem_wait(enum io_sem sem, int ms) { (void)sem; (void)ms; __asm__ volatile(""); return 0; }
CATCH void io_sem_post(enum io_sem sem) { (void)sem; __asm__ volatile(""); }
CATCH void io_sem_drain(enum io_sem sem) { (void)sem; __asm__ volatile(""); }
CATCH uint32_t io_irq_save(void) { __asm__ volatile(""); return 0; }
CATCH void io_irq_restore(uint32_t state) { (void)state; __asm__ volatile(""); }
CATCH void io_nvic_attach(unsigned line, void (*handler)(void)) { (void)line; (void)handler; __asm__ volatile(""); }
CATCH void io_sleep_ms(uint32_t ms) { (void)ms; __asm__ volatile(""); }
CATCH void io_log(const char *format, ...) { (void)format; __asm__ volatile(""); }
CATCH void *memcpy(void *to, const void *from, size_t n) { (void)from; (void)n; __asm__ volatile(""); return to; }
CATCH void *memset(void *to, int value, size_t n) { (void)value; (void)n; __asm__ volatile(""); return to; }

void *const keep[] = {
    display_power, display_present, display_brightness, display_check, display_set_row, display_emergency_off,
    display_geometry, display_luminance, input_start_hardware, input_pass, input_hold_reset, brightness_set_manual,
    input_power_key_interrupts, display_wait, input_status, io_i2c_read, io_i2c_write, io_pmu_read, io_pmu_write, io_fuse, io_pad, input_power_off,
    io_analog_read, io_analog_write, io_i2c2_start, input_probe_boost,
#if BSP_BTH
    board_ready_for_bth, board_bth_stopped, board_neck_calibration, board_version_init, input_head_event, input_read, motion_status, io_i2c_send, io_i2c_byte,
#endif
};
