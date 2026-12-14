/* What bsp/boot.c takes from NuttX, for the host tests: the run ends where the kernel would start. */
#include "boot.h"

__attribute__((noreturn, naked)) void nx_start(void) { __asm__("ldr pc, =0x04020001"); }
__attribute__((naked)) void exception_common(void) { __asm__("udf #1"); }
__attribute__((naked)) void exception_direct(void) { __asm__("udf #2"); }

#ifndef NO_DISPLAY
/* Stands for the display driver: says that it was called, then does what the test wants. */
void display_emergency_off(void)
{
  *(volatile uint32_t *)0x40081234 = 0xd15;
  if (*(volatile uint32_t *)0x202c0000 == 1) __asm__("udf #7");
  while (*(volatile uint32_t *)0x202c0000 == 2) {}
}
#endif

#if BOOT_ANALOG
/* Stands for analog.c: the test says with which error it ends and whether everything is as before, and how many words of PSRAM are wrong later.
   It counts its calls. */
#if BOOT_TEST_HOOKS
uint32_t analog_act;
#endif
uint32_t analog_check(uint32_t *first)
{
  volatile uint32_t *test = (volatile uint32_t *)0x202c0010;
  if (test[3]) *first = 0x3a123450 + test[3];
  return test[3];
}

int analog_boot(volatile struct analog_boot *out)
{
  volatile uint32_t *test = (volatile uint32_t *)0x202c0010;
  test[2] = out->result == ANALOG_RUNNING ? test[2] + 1 : 0xbad;
  out->stage = 4;
  out->intact = test[1];
  out->entry[0].address = 0x2c16;
  out->entry[0].old = 0x0800;
  return -(int)test[0];
}
#endif

int data_test = 0x12345678;
int bss_test;
const void *const keep[] __attribute__((used)) = {
  boot_alive, boot_tick, boot_stage, boot_reset, boot_panic, boot_last, boot_now, boot_trial_left, boot_time_us,
  boot_time_ms, boot_delay_us, boot_memory_is, boot_write, boot_stuck, boot_may, boot_enter_installer, boot_note, boot_log_read,
#if BOOT_ANALOG
  boot_memory_check,
#endif
#if BOOT_ALLOW_CONFIRM
  boot_confirm,
#endif
#if BOOT_ALLOW_RECOVERY
  boot_request_rollback,
#endif
};
