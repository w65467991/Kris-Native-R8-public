ENTRY(entry)
SECTIONS {
    .head 0x10190000 : { KEEP(*(.head)) }
    .entry 0x10190010 : { KEEP(*(.entry)) }
    .text : { *(.text .text.*) *(.rodata .rodata.*) KEEP(*(.info)) . = ALIGN(4); ram_load = .; }
    .ram 0x20101000 : AT(ram_load) { ram_start = .; *(.ramtext) . = ALIGN(4); ram_end = .; }
    .bss 0x20102000 (NOLOAD) : { *(.bss .bss.* COMMON) }
    .tail ALIGN(ram_load + SIZEOF(.ram), 16) : AT(ALIGN(ram_load + SIZEOF(.ram), 16)) { KEEP(*(.tail)) }
    /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) *(.llvm_addrsig) }
}
