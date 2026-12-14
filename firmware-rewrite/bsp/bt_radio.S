/* The Bluetooth radio core's program, taken from the owner's stock package by bsp/bt_radio.py (build
   directory, never committed). Data for another core: the AP copies it, it never runs it. */
    .section .rodata.bt_radio,"a",%progbits
    .balign 4
    .global bt_radio_program
    .type bt_radio_program, %object
bt_radio_program:
    .incbin "bt_radio.bin"
    .balign 4
    .global bt_radio_program_end
bt_radio_program_end:
    .size bt_radio_program, bt_radio_program_end - bt_radio_program
