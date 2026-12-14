/* What NuttX asks of a chip: interrupts, tick, heap, delays, console, reset. The machine itself is brought up by
   bsp/entry.S and bsp/boot.c before nx_start(). */
#include <nuttx/config.h>

#include <assert.h>
#include <errno.h>
#include <stdint.h>

#include <nuttx/arch.h>
#include <nuttx/clock.h>
#include <nuttx/irq.h>
#include <nuttx/serial/uart_pl011.h>

#include "arm_internal.h"
#include "boot.h"
#if BSP_DSP_TRIAL
#include "dsp.h"                                /* dsp_trial_no_wfi() */
#endif
#include "sleep.h"
#include "nvic.h"

#define WATCHDOG_LINE 10                        /* bsp/entry.S owns it: never disabled, never re-prioritised */

extern const void *const _vectors[];

/* The idle thread runs on the stack entry.S set up; the heap starts behind it. */
extern uint8_t _boot_stack_top[];
const uintptr_t g_idle_topstack = (uintptr_t)_boot_stack_top;

/* ---- interrupts --------------------------------------------------------------------------------------- */

void up_irqinitialize(void)
{
  /* Lines were disabled by entry.S. All priorities are set here except the watchdog's, which stays the highest. */
  for (int line = 0; line < BEST1700_LINES; line++)
    {
      putreg8(line == WATCHDOG_LINE ? 0 : NVIC_SYSH_PRIORITY_DEFAULT, ARMV8M_NVIC_BASE + 0x400 + line);
    }

  putreg32(0x80808080, NVIC_SYSH8_11_PRIORITY);
  putreg32(0x80808080, NVIC_SYSH12_15_PRIORITY);
  up_prioritize_irq(NVIC_IRQ_PENDSV, NVIC_SYSH_PRIORITY_MIN);
  up_prioritize_irq(NVIC_IRQ_SVCALL, NVIC_SYSH_SVCALL_PRIORITY);
  irq_attach(NVIC_IRQ_SVCALL, arm_svcall, NULL);

  /* Faults do not pass through NuttX: their vectors lead to boot_exception, which resets the chip. entry.S has enabled them
     at priority 0, above everything BASEPRI masks; with PRIMASK set they arrive as a HardFault, at the same vector. */
  DEBUGASSERT(getreg32(NVIC_VECTAB) == (uint32_t)_vectors);
#ifndef CONFIG_SUPPRESS_INTERRUPTS
  up_irq_enable();
#endif
}

int up_prioritize_irq(int irq, int priority)
{
  DEBUGASSERT(irq >= 4 && irq < NR_IRQS && (unsigned)priority <= 0xff);
  if (irq == BEST1700_IRQ(WATCHDOG_LINE))
    {
      return -EPERM;
    }

  putreg8(priority, irq < 16 ? ARMV8M_NVIC_BASE + 0xd14 + irq : ARMV8M_NVIC_BASE + 0x400 + irq - 16);
  return OK;
}

void up_enable_irq(int irq)
{
  if (irq >= 16)
    {
      putreg32(1u << ((irq - 16) & 31), NVIC_IRQ_ENABLE(irq - 16));
    }
}

void up_disable_irq(int irq)
{
  if (irq >= 16 && irq != BEST1700_IRQ(WATCHDOG_LINE))
    {
      putreg32(1u << ((irq - 16) & 31), NVIC_IRQ_CLEAR(irq - 16));
      __asm__ volatile("dsb sy\n\tisb sy");
    }
}

void arm_ack_irq(int irq)
{
}

/* ---- tick ----------------------------------------------------------------------------------------------- */

#ifndef CONFIG_SCHED_TICKLESS
/* SysTick on the external clock, as the stock sets it (hal_systick_timer_setup 0x105da23c writes 2): about 16 kHz,
   16384 Hz nominal on the chip, 16000 Hz in the emulator. So the interrupt only says "about a millisecond went by";
   how many system ticks are due comes from the 6 MHz counter. */
static uint32_t g_ticks;                        /* system ticks handed to the scheduler */

static int tick(int irq, void *context, void *arg)
{
  uint32_t due = (uint32_t)(boot_time_us() / CONFIG_USEC_PER_TICK);
  boot_tick();
  if ((int32_t)(due - g_ticks) > 1000000 / CONFIG_USEC_PER_TICK)
    {
      g_ticks = due - 1;                        /* stopped for more than a second: do not replay it */
    }

  while ((int32_t)(due - g_ticks) > 0)
    {
      g_ticks++;
      nxsched_process_timer();
    }

  return OK;
}

void up_timer_initialize(void)
{
  g_ticks = (uint32_t)(boot_time_us() / CONFIG_USEC_PER_TICK);
  irq_attach(NVIC_IRQ_SYSTICK, tick, NULL);
  putreg32(0, NVIC_SYSTICK_CTRL);
  putreg32(15, NVIC_SYSTICK_RELOAD);
  putreg32(0, NVIC_SYSTICK_CURRENT);
  putreg32(NVIC_SYSTICK_CTRL_TICKINT | NVIC_SYSTICK_CTRL_ENABLE, NVIC_SYSTICK_CTRL);
}

#else /* CONFIG_SCHED_TICKLESS: --deep-sleep */

/* No tick. The alarm is the stock's hardware timer 0 (hal_timer_setup 0x109ca0): the second channel of the SP804 at 0x40083000, on the
   slow clock, line 59. It also wakes a deep sleep, which stops SysTick. Counts as the stock's one-shot computes them (bes_oneshot_start
   0x105dc924: 16 a millisecond, plus one), so an alarm rings up to 2.3 % early on the chip's 16384 Hz and never late; early, it is
   only set again for the rest. Time stays on the 6 MHz counter (boot_time_us, put right after a deep sleep by bsp/sleep.c).

   The alarm never stops: at most HEARTBEAT_US apart also when NuttX wants none, so that boot_tick() ends a trial in time. */
#  define ALARM          0x40083020u
#  define ALARM_LINE     59
#  define HEARTBEAT_US   2000000u
#  define NONE           UINT64_MAX

static uint64_t g_target_us = NONE;              /* NuttX's alarm */

static void alarm_set(uint64_t now)
{
  uint64_t until = g_target_us < now + HEARTBEAT_US ? g_target_us : now + HEARTBEAT_US;
  uint32_t us = until > now ? (uint32_t)(until - now) : 0;
  uint32_t counts = (us * 16 + 999) / 1000 + 1;
  putreg32(0x23, ALARM + 0x08);                 /* off: one-shot, interrupt, 32 bits (hal_timer_common_setup 0x109a04) */
  putreg32(1, ALARM + 0x0c);
  putreg32(counts, ALARM + 0x00);
  putreg32(0xa3, ALARM + 0x08);
}

static int alarm_rang(int irq, void *context, void *arg)
{
  putreg32(1, ALARM + 0x0c);
  boot_tick();
  uint64_t now = boot_time_us();
  if (g_target_us != NONE && now + 500 >= g_target_us)
    {
      g_target_us = NONE;
      nxsched_alarm_tick_expiration((clock_t)(now / CONFIG_USEC_PER_TICK));   /* may set the next one */
    }

  alarm_set(boot_time_us());
  return OK;
}

void up_timer_initialize(void)
{
  g_oneshot_maxticks = HEARTBEAT_US / CONFIG_USEC_PER_TICK;
  irq_attach(BEST1700_IRQ(ALARM_LINE), alarm_rang, NULL);
  alarm_set(boot_time_us());
  up_enable_irq(BEST1700_IRQ(ALARM_LINE));
}

int up_timer_gettick(clock_t *ticks)
{
  *ticks = (clock_t)(boot_time_us() / CONFIG_USEC_PER_TICK);
  return OK;
}

int up_timer_gettime(struct timespec *ts)
{
  uint64_t us = boot_time_us();
  ts->tv_sec = (time_t)(us / 1000000);
  ts->tv_nsec = (long)(us % 1000000) * 1000;
  return OK;
}

int up_alarm_tick_start(clock_t ticks)
{
  irqstate_t flags = enter_critical_section();
  g_target_us = (uint64_t)ticks * CONFIG_USEC_PER_TICK;
  alarm_set(boot_time_us());
  leave_critical_section(flags);
  return OK;
}

int up_alarm_tick_cancel(clock_t *ticks)
{
  irqstate_t flags = enter_critical_section();
  g_target_us = NONE;
  uint64_t now = boot_time_us();
  *ticks = (clock_t)(now / CONFIG_USEC_PER_TICK);
  alarm_set(now);
  leave_critical_section(flags);
  return OK;
}

/* bsp/sleep.c: how long the idle loop may sleep, and the alarm for the test of the backstops. */
static uint32_t alarm_left_us(void)
{
  return getreg32(ALARM + 0x04) * 1000 / 16;    /* VALUE, counting down at about 16 a millisecond */
}

void board_alarm_again(void)                     /* after the test sleep: NuttX's alarm, or the heartbeat, again */
{
  alarm_set(boot_time_us());
}

void board_alarm_arm_us(uint32_t us)
{
  uint64_t now = boot_time_us();
  putreg32(0x23, ALARM + 0x08);
  putreg32(1, ALARM + 0x0c);
  putreg32((uint32_t)(((uint64_t)us * 16 + 999) / 1000 + 1), ALARM + 0x00);
  putreg32(0xa3, ALARM + 0x08);
  (void)now;
}
#endif

void up_udelay(useconds_t microseconds)
{
  boot_delay_us(microseconds);
}

void up_mdelay(unsigned int milliseconds)
{
  while (milliseconds-- > 0)
    {
      boot_delay_us(1000);
    }
}

/* The stock's light sleep, hal_sleep_proc 0x12f058: no clock and no wake mask is touched, any enabled interrupt ends it, at the latest the
   tick. The watchdog runs on meanwhile and is not fed here. */
static uint64_t g_idle_us;
static uint32_t g_idle_wakes;

/* Interrupts are held back for the few instructions after the wait, so that the time is the wait's alone. A pending one ends it all the same.
   A DSP trial image (build_nuttx.py --dsp-trial) does not wait while dsp_trial_no_wfi() says so: on 207 and 208 the whole chip stopped, the
   watchdog with it, about 4 s after the HiFi4's first sleep request while the M55 idled in plain WFI (docs/TRIAL-208-RESULT.md). Spinning here
   keeps the M55 out of any sleep, so that either the freeze goes away (it needed every core idle) or the M55 is still running to end the
   trial itself; the phone's "wfi" request then allows the wait for a while, to tell the two apart. */
void up_idle(void)
{
  putreg32(0, NVIC_SYSCON);                     /* first, in every image: tests/boot/test_image.py sees this 0 and no other value */
#if BSP_DSP_TRIAL
  if (dsp_trial_no_wfi())                       /* bsp/dsp.c: from the first ladder request on, except during the phone's "wfi" request */
    {
      g_idle_wakes++;                           /* a round of the idle loop; no idle time is counted */
      return;
    }
#endif
  __asm__ volatile("cpsid i" ::: "memory");
  uint64_t before = boot_time_us();
#if DEEP_SLEEP
  if (!sleep_deep(alarm_left_us()))             /* bsp/sleep.c: the stock's deep sleep, when nothing holds it back */
#endif
  __asm__ volatile("dsb sy\n\twfi" ::: "memory");
  g_idle_us += boot_time_us() - before;
  g_idle_wakes++;
  __asm__ volatile("cpsie i\n\tisb sy" ::: "memory");
}

uint32_t boot_idle_ms(uint32_t *wakes)
{
  irqstate_t flags = enter_critical_section();
  uint64_t us = g_idle_us;
  *wakes = g_idle_wakes;
  leave_critical_section(flags);
  return (uint32_t)(us / 1000);
}

/* ---- memory ------------------------------------------------------------------------------------------- */

void up_allocate_heap(void **start, size_t *size)
{
  *start = (void *)g_idle_topstack;
  *size = BOOT_RAM_LAST - g_idle_topstack;
}

#if BSP_DSP
/* libmetal addresses the flat AP bus map. rptun separately translates
 * between AP bus addresses and the addresses the peer publishes.
 */
void *up_addrenv_pa_to_va(uintptr_t pa)
{
  return (void *)pa;
}

uintptr_t up_addrenv_va_to_pa(void *va)
{
  return (uintptr_t)va;
}
#endif

/* ---- console, panic, reset ---------------------------------------------------------------------------- */

#ifdef USE_SERIALDRIVER                         /* builds with a shell (--console) */
void arm_serialinit(void)
{
  pl011_serialinit();
}
#endif

/* The linker sends every call of NuttX's _assert() here (--wrap). Its own version prints for seconds, in a context
   that is broken by definition, and lets a failed thread die alone. Ours records and resets. */
void __wrap__assert(const char *file, int line, const char *text, void *regs)
{
  boot_panic(file, line, text, (uintptr_t)__builtin_return_address(0));
}

void up_systemreset(void)
{
  boot_reset(BOOT_RESTART);
}

#ifdef CONFIG_UART0_SERIAL_CONSOLE      /* --console: the serial driver has an up_putc() of its own, syslog() then is not in the log in RAM */
int board_app_initialize(uintptr_t arg) /* NSH asks for it; everything is started by rayneo_main.c */
{
  (void)arg;
  return OK;
}
#else
/* Byte output of syslog() and printf(): to UART0 and to the log in RAM that survives a reset. */
void up_putc(int ch)
{
  char text[2] = {(char)ch, 0};
  boot_write(text);
}
#endif
