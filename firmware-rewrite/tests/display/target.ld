ENTRY(keep)
SECTIONS
{
    .text 0x10100000 : { *(.text*) *(.rodata*) }
    .data 0x20110000 : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) }
}
