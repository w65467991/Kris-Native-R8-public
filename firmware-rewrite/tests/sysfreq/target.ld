ENTRY(sysfreq_request)
SECTIONS
{
    .itcm 0x00100000 : { *(.itcm) }
    .text 0x10100000 : { *(.text*) *(.rodata*) }
    .data 0x20110000 : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) }
}
