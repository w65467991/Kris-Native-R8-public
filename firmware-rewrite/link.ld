ENTRY(ap_start)

MEMORY {
    EXEC_FLASH (rx) : ORIGIN = 0x10190000, LENGTH = 64K
}

SECTIONS {
    .boot ORIGIN(EXEC_FLASH) : {
        LONG(0xffffffff)
        LONG(0x00050000)
        LONG(0)
        LONG(ADDR(.build_info) + 0x20000000)
        KEEP(*(.text.ap_start))
    } > EXEC_FLASH

    .text : { *(.text .text.*) *(.rodata .rodata.*) } > EXEC_FLASH
    .build_info : { KEEP(*(.build_info)) } > EXEC_FLASH

    .footer ALIGN(4) : {
        LONG(0xbe57341d)
        LONG(0x30190000)
    } > EXEC_FLASH

    .data : { *(.data .data.*) } > EXEC_FLASH
    .bss (NOLOAD) : { *(.bss .bss.* COMMON) } > EXEC_FLASH
    /DISCARD/ : { *(.ARM.exidx* .ARM.extab* .comment .note* .llvm_addrsig) }
}

ASSERT(SIZEOF(.data) == 0 && SIZEOF(.bss) == 0, "startup does not initialize static RAM")
