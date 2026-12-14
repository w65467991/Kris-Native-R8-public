.syntax unified
.thumb

.section .text.ap_start,"ax",%progbits
.global ap_start
.type ap_start, %function
.thumb_func
ap_start:
    ldr.n r0, .Lentry_address
    bx r0
.Lentry:
    cpsid i
    bl ap_main
.Lhalt:
    b .Lhalt
    .balign 4
.Lentry_address:
    .word .Lentry + 1
    .word 0x20300000
.size ap_start, . - ap_start
