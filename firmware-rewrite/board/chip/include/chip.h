#ifndef __ARCH_ARM_INCLUDE_CHIP_CHIP_H
#define __ARCH_ARM_INCLUDE_CHIP_CHIP_H

/* Priorities as the stock uses them: 0 is kept for the watchdog, interrupts of NuttX drivers start at 0x80
   (BASEPRI 0x80 masks them), three or more priority bits are assumed and steps of 0x20 are safe with that. */
#define NVIC_SYSH_PRIORITY_MIN     0xe0
#define NVIC_SYSH_PRIORITY_DEFAULT 0x80
#define NVIC_SYSH_PRIORITY_MAX     0x00
#define NVIC_SYSH_PRIORITY_STEP    0x20

#endif
