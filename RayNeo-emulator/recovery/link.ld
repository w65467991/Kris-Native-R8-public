ENTRY(recovery_main)

SECTIONS {
    .text 0x18100000 : {
        KEEP(*(.text.entry))
        *(.text .text.*)
        *(.rodata .rodata.*)
    }
    .data : { *(.data .data.*) }
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) }
    /DISCARD/ : { *(.ARM.exidx* .ARM.extab* .comment .note* .llvm_addrsig) }
}

ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "recovery runs without a data startup")
