.syntax unified
.thumb

.section .rayneo_entry,"ax",%progbits
.global rayneo_ap_start
.type rayneo_ap_start, %function
.thumb_func
rayneo_ap_start:
    ldr.n r0, .Lentry_address
    bx r0
.Lentry:
    cpsid i
    ldr r0, =_vectors
    ldr r1, [r0, #4]
    ldr r0, [r0]
    msr msp, r0
    bx r1
    .ltorg
    .balign 4
.Lentry_address:
    .word .Lentry + 1
    .word 0x20300000
.size rayneo_ap_start, . - rayneo_ap_start
