/* First instructions of the AP, its vector table, the way into the fault handler and the chip reset.
   Nothing here uses .data, .bss, a driver or (before the stack is set) a stack. Why each step: docs/hw/boot.md. */

#include "boot.h"
#include "boot_private.h"
#include "display.h"

    .syntax unified
    .cpu cortex-m33                     /* no Armv8.1-M instruction is needed here */
    .thumb

/* ---- 0x10190010: the second-stage loader jumps here ------------------------------------------------- */

    .section .rayneo_entry,"ax",%progbits
    .global rayneo_ap_start
    .type rayneo_ap_start, %function
    .thumb_func
rayneo_ap_start:
    ldr.n   r0, .Lfirst_address         /* the shape of the stock's own first two instructions */
    bx      r0
.Lfirst:
    cpsid   i

    /* 1. The watchdog, with registers only. From here on a hang ends in a reset. */
    ldr     r0, =CMU_BASE
    ldr     r12, [r0, #CMU_WDT_GATE]    /* kept for the record */
    orr     r1, r12, #CMU_WDT_GATE_BITS
    str     r1, [r0, #CMU_WDT_GATE]
    ldr     r0, =WDT_BASE
    ldr     r1, =WDT_UNLOCK
    str     r1, [r0, #WDT_LOCK]
    ldr     r1, =WDT_TICKS
    str     r1, [r0, #WDT_LOAD]
    movs    r1, #1
    str     r1, [r0, #WDT_INTCLR]
    movs    r2, #3                      /* interrupt at the first expiry, reset at the second */
    str     r2, [r0, #WDT_CTRL]
    str     r1, [r0, #WDT_LOCK]

    /* 2. Our vector table. Until here a fault goes to the ROM's. */
    ldr     r3, =SCB_VTOR
    ldr     r2, [r3]
    ldr     r1, =_vectors
    str     r1, [r3]
    /* Faults of their own, at priority 0. Were they all HardFaults, a second one while the first is recorded would not come to
       boot_exception again: the core would lock up, and only the watchdog's second expiry would be left. */
    movs    r1, #0
    str     r1, [r3, #SCB_SHPR1 - SCB_VTOR]
    mov     r1, #0x00070000
    str     r1, [r3, #SCB_SHCSR - SCB_VTOR]
    dsb
    isb

    /* 3. The pixel supply of the panels may still be on from before the reset; the loader does not touch it. Ten instructions after
       the watchdog, so that a fault here has our handler. First keep what its pin was like: nobody has seen what a reset of the real chip
       leaves of it. */
    ldr     r4, =BOOT_PINS
    ldr     r5, =0x40089000             /* GPIO 32..63: output latch, direction */
    ldr     r6, [r5]
    ldr     r7, [r5, #4]
    ldr     r5, =0x40086018             /* functions of the pads 40..47 */
    ldr     r8, [r5]
    stmia   r4, {r6-r8}
    display_pixel_off r5, r6

    /* 4. Our stack: the one we were given belongs to the loader. */
    mrs     r0, msp
    mrs     r1, control
    movs    r4, #0
    msr     msplim, r4
    msr     psplim, r4
    msr     control, r4
    isb
    ldr     r5, =_boot_stack_limit
    ldr     r6, =_boot_stack_top
    msr     msp, r6
    msr     msplim, r5
    msr     psp, r4

    /* 5. Only the watchdog line may interrupt: priority 0, everything else is masked by BASEPRI until NuttX. */
    ldr     r5, =NVIC_BASE
    movs    r6, #-1
    str     r6, [r5, #0x180 - 0x100]    /* disable lines 0..127 */
    str     r6, [r5, #0x184 - 0x100]
    str     r6, [r5, #0x188 - 0x100]
    str     r6, [r5, #0x18c - 0x100]
    strb    r4, [r5, #0x400 - 0x100 + WDT_IRQ]
    mov     r6, #1 << WDT_IRQ
    str     r6, [r5, #0x280 - 0x100]    /* clear pending */
    str     r6, [r5]                    /* enable */
    movs    r6, #0x80
    msr     basepri, r6
    ldr     r5, =BOOT_BUSY
    str     r4, [r5]                    /* no fault is being handled */
    dsb
    isb
    cpsie   f
    cpsie   i

    /* 6. boot_main(old msp, old control, old vtor, old clock gate) */
    mov     r3, r12
    mov     lr, r4
    mov     r7, r4
    mov     r11, r4
    b       boot_main
    .ltorg
    .balign 4
.Lfirst_address:
    .word   .Lfirst + 1
    .word   _boot_stack_top             /* where a stock image names its stack */
    .size   rayneo_ap_start, . - rayneo_ap_start

/* ---- vector table ----------------------------------------------------------------------------------- */

    .section .vectors,"a",%progbits
    .balign 1024                        /* 136 entries: the next power of two, as VTOR needs */
    .global _vectors
    .type _vectors, %object
_vectors:
    .word   _boot_stack_top
    .word   rayneo_ap_start
    .rept   9                           /* 2..10: NMI, hard, memory, bus, usage, secure fault, reserved */
    .word   boot_exception
    .endr
    .word   exception_common            /* 11 SVCall */
    .word   boot_exception              /* 12 debug monitor */
    .word   boot_exception              /* 13 */
    .word   exception_common            /* 14 PendSV */
    .word   exception_direct            /* 15 SysTick */
    .rept   WDT_IRQ
    .word   exception_direct
    .endr
    .word   boot_exception              /* the watchdog's first expiry */
    .rept   BOOT_IRQS - WDT_IRQ - 1
    .word   exception_direct
    .endr
    .size   _vectors, . - _vectors

/* ---- NMI, faults, watchdog -------------------------------------------------------------------------- */

    .section .text.boot_exception,"ax",%progbits
    .global boot_exception
    .type boot_exception, %function
    .thumb_func
boot_exception:
    cpsid   i
    ldr     r1, =BOOT_BUSY              /* a fault while one is being handled: no more writing, just reset */
    ldr     r2, [r1]
    cbz     r2, 1f
    b       boot_reset_chip
1:  movs    r2, #1
    str     r2, [r1]
    ldr     r2, =SCB_CCR                /* it was a HardFault after all (interrupts off): there, data bus errors lock the core up */
    ldr     r0, [r2]                    /* unless BFHFNMIGN says to ignore them. The panel's blocks may have no power */
    orr     r0, r0, #0x100
    str     r0, [r2]
    dsb
    isb
    ldr     r1, =BOOT_RECORD_BASE
    mrs     r0, ipsr
    str     r0, [r1, #REC_IPSR]
    str     lr, [r1, #REC_EXC_RETURN]
    tst     lr, #4
    ite     eq
    mrseq   r3, msp
    mrsne   r3, psp
    str     r3, [r1, #REC_SP]
    add     r2, r1, #REC_R4
    stmia   r2, {r4-r11}
    movs    r2, #0                      /* a stack of its own: the old one may be what broke */
    msr     msplim, r2
    ldr     r2, =BOOT_FAULT_STACK + 0x1000
    msr     msp, r2
    ldr     r2, =BOOT_FAULT_STACK
    msr     msplim, r2
    isb
    b       boot_exception_record
    .ltorg
    .size   boot_exception, . - boot_exception

/* ---- chip reset ------------------------------------------------------------------------------------- */

/* hal_cmu_reset_set(0xd8) 0x104fb4 and hal_psc_ram_ret_during_reset 0x105b1d78 of the stock, in their order:
   keep all RAM powered over the reset, then the reset bit. No stack. Does not return. */
    .macro  reset_chip name
    .global \name
    .type \name, %function
    .thumb_func
\name:
    cpsid   i
    dsb
    ldr     r0, =AON_BASE
    movs    r1, #1
    str     r1, [r0, #0x84]
    movw    r1, #0xffff
    str     r1, [r0, #0x88]
    str     r1, [r0, #0x90]
    str     r1, [r0, #0xb0]
    str     r1, [r0, #0xe8]
    str     r1, [r0, #0x24]
    str     r1, [r0, #0x2c]
    str     r1, [r0, #0x16c]
    str     r1, [r0, #0xd4]
    str     r1, [r0, #0x144]
    mov     r1, #0x00ff0000
    str     r1, [r0, #0x9c]
    ldr     r1, [r0, #0x88]
    dsb
    ldr     r2, =PSC_BASE
    movs    r1, #0
    str     r1, [r2, #0x168]
    str     r1, [r2, #0x16c]
    str     r1, [r2, #0x174]
    ldr     r1, [r2, #0x174]
    dsb
    mov     r1, #0x4000
    str     r1, [r0, #AON_RESET_SET]
    dsb
    /* Not reached if the stock's way works. The architecture's own request next, then the watchdog. */
    mov     r3, #0x01000000
1:  subs    r3, #1
    bne     1b
    ldr     r0, =SCB_AIRCR
    ldr     r1, =0x05fa0004
    str     r1, [r0]
    dsb
2:  b       2b
    .ltorg
    .size   \name, . - \name
    .endm

    .section .text.boot_reset_chip,"ax",%progbits
    reset_chip boot_reset_chip

    .section .itcm,"ax",%progbits       /* for boot_commit.c, while NOR does not answer */
    .balign 4
    reset_chip boot_reset_chip_itcm
