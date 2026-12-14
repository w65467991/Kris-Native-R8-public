/* Shared by entry.S, boot.c and boot_commit.c. Not for drivers. */
#ifndef RAYNEO_BSP_BOOT_PRIVATE_H
#define RAYNEO_BSP_BOOT_PRIVATE_H

#define BOOT_IRQS       120             /* interrupt lines of the stock's table (0x88 entries, NVIC_InitVectors 0x10190090) */
#define BOOT_BUSY       0x202e0ffc      /* 1 while a fault is being recorded */
#define BOOT_HOOK       0x202e0ff8      /* test builds only: which failure to act out */
#define BOOT_HOOK_MAGIC 0x484f4f00      /* 'HOO' + number */
#define BOOT_PINS       0x202e0fe0      /* three words from entry.S for the record: entry_pins */

#define CMU_BASE        0x40000000      /* clock unit of the AP domain */
#define CMU_WDT_GATE    0x194           /* hal_cmu_wdt_wakeup 0x103fb8 */
#define CMU_WDT_GATE_BITS 0xc
#define CMU_FAST_LOW    0x288           /* 6 MHz, hal_sys_timer_delay_us 0x11492c, hal_fast_sys_timer64_get 0x12f436 */
#define CMU_FAST_HIGH   0x28c
#define AON_BASE        0x40080000      /* always-on clock unit */
#define AON_BOOTMODE    0x38            /* kept over a chip reset; read by the second stage */
#define   BOOTMODE_REBOOT   0x00010000
#define   BOOTMODE_RECOVERY 0x00800000
#define AON_SLOW        0x50            /* 16384 Hz nominal, calibrated by the stock (hal_sys_timer_calib 0x114a9c) */
#define AON_RESET_SET   0xc8            /* 0x4000 = the whole chip */
#define PSC_BASE        0x40085000

#define WDT_BASE        0x40082000      /* Arm SP805 */
#define WDT_IRQ         10              /* also wired to NMI by the stock: hal_wdt_set_nuttx_irq_callback 0x1057c8f4 */
#define WDT_LOAD        0x000
#define WDT_CTRL        0x008
#define WDT_INTCLR      0x00c
#define WDT_LOCK        0xc00
#define WDT_UNLOCK      0x1acce551
#define WDT_HZ          16384           /* hal_wdt_set_timeout_ms 0x105c1478 */
#define WDT_TICKS       (BOOT_WATCHDOG_MS * WDT_HZ / 1000 - 1)

#define NVIC_BASE       0xe000e100
#define SCB_VTOR        0xe000ed08
#define SCB_AIRCR       0xe000ed0c
#define SCB_CCR         0xe000ed14
#define SCB_SHPR1       0xe000ed18      /* priorities of memory, bus and usage fault */
#define SCB_SHCSR       0xe000ed24

#define UART_BASE       0x4000b000

#define OTA_FLAG        0x30188000      /* validation block, uncached window */
#define   FLAG_MAGIC    0x20
#define   FLAG_STATE    0x24
#define   FLAG_ATTEMPTS 0x38
#define   FLAG_ROUNDS   0x100           /* ours, the stock knows no word from 0x48 on: one more zero from the right for each request of boot_guard() */
#define   FLAG_STARTS   0x104           /* ours, the same way: starts that found PEND and a count other than the second stage's 1 */
#define   FLAG_OTAV     0x4f544156
#define   FLAG_PEND     0x50454e44
#define   FLAG_RBK      0x52424b21
#define   FLAG_ADOP     0x41444f50
#define   FLAG_IDLE     0xffffffff
#define AP_FLASH        0x30190000      /* our own image, uncached window */
#define BOOT_RESCUES    3               /* requests for the rollback before a trial image gives up and stays */
#define BOOT_STUCK      0x5354434b      /* 'STCK' */

/* offsets in struct boot_record; boot.c checks them */
#define REC_IPSR        0x6c
#define REC_EXC_RETURN  0x70
#define REC_SP          0x74
#define REC_R4          0x98

#ifndef __ASSEMBLER__
#define REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define BOOT_NOW ((volatile struct boot_record *)BOOT_RECORD_BASE)
void boot_reset_chip(void) __attribute__((noreturn));
void boot_reset_chip_itcm(void) __attribute__((noreturn));      /* the same for code that runs while NOR does not answer */
void boot_end(enum boot_reason reason);                         /* record, without the reset */
void boot_mode_set(uint32_t set, uint32_t clear);
void boot_quiet(void);                                          /* panel off, with the hardware's time limit running */
void boot_nor_open(bool open);                                  /* the MPU's lock on the NOR controller */
void boot_guard(void);                                          /* boot_commit.c: is this really a trial? */
#endif
#endif
