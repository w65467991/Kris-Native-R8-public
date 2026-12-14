/* The operating system and the neighbours of bsp/sleep.c for sleep_compare.py: io_* as in tests/display/target.c, the rest here.
 * Built with DEEP_SLEEP=1 for a Cortex-M7, run in Unicorn beside the stock's hal_sleep_proc. */
#include "../display/target.c"

#include "boot.h"
#include "boot_private.h"
#include "bt.h"
#include "sleep.h"

struct boot_record sleep_record = {.stage = BOOT_STAGE_HEALTHY};
uint32_t sleep_test_alarm_us, sleep_resumed;
uint64_t sleep_slept_us;
uint32_t *const sleep_test_note = &sleep_record.notes[BOOT_NOTE_SLEEP_TEST];

const struct boot_record *boot_now(void) { return &sleep_record; }
void boot_note(enum boot_note which, uint32_t value) { sleep_record.notes[which] = value; }
void boot_time_slept(uint64_t us) { sleep_slept_us += us; }
CATCH uint64_t boot_time_us(void) { __asm__ volatile(""); return 0; }
uint32_t boot_time_ms(void) { return 45000; }
CATCH void boot_nor_open(bool open) { (void)open; __asm__ volatile(""); }
CATCH void boot_panic(const char *file, int line, const char *text, uintptr_t caller) { (void)file, (void)line, (void)text, (void)caller; for (;;) __asm__ volatile(""); }
CATCH bool bt_idle(void) { __asm__ volatile(""); return true; }
void bt_resume(void) { sleep_resumed++; }
void board_alarm_arm_us(uint32_t us) { sleep_test_alarm_us = us; }
uint32_t sleep_test_alarm_again;
void board_alarm_again(void) { sleep_test_alarm_again++; }
#if DEEP_SLEEP_TEST
uint32_t sleep_test_watchdog_expired, sleep_test_watchdog_taken;
bool boot_sleep_test_watchdog(void) { sleep_test_watchdog_taken += sleep_test_watchdog_expired; return sleep_test_watchdog_expired != 0; }
#endif

void *const keep_sleep[] = {sleep_deep, sleep_hold, sleep_status, sleep_switch, io_analog_read, io_analog_write};

volatile uint32_t sleep_test_sysfreq;
bool sysfreq_sleep_blocked(void) { return sleep_test_sysfreq != 0; }
