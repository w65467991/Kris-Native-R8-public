/* Opaque HiFi4 data checked and staged by build_nuttx.py. */
    .section .rodata.dsp_libraries,"a",%progbits
    .balign 4
    .global dsp_wakeup_library
    .type dsp_wakeup_library, %object
dsp_wakeup_library:
    .incbin "dsp_wakeup.bin"
    .size dsp_wakeup_library, . - dsp_wakeup_library
    .balign 4
    .global dsp_up_library
    .type dsp_up_library, %object
dsp_up_library:
    .incbin "dsp_up.bin"
    .size dsp_up_library, . - dsp_up_library
