/* RayNeo iO application processor. Image in the NOR partition "ap", RAM in the 2 MB the AP owns: bsp/boot.h, docs/hw/boot.md. */
#include <nuttx/config.h>
#define __ASSEMBLER__ 1
#include "boot.h"

MEMORY
{
  flash (rx)  : ORIGIN = BOOT_FLASH_BASE, LENGTH = BOOT_FLASH_SIZE
  ram   (rw)  : ORIGIN = BOOT_RAM_FIRST, LENGTH = BOOT_RAM_LAST - BOOT_RAM_FIRST
  itcm  (rwx) : ORIGIN = BOOT_ITCM_BASE, LENGTH = BOOT_ITCM_SIZE
  psram (rw)  : ORIGIN = 0x1a100000, LENGTH = BOOT_PSRAM_AP_END - 0x1a100000      /* below: buffers at fixed addresses */
}

OUTPUT_ARCH(arm)
ENTRY(rayneo_ap_start)
EXTERN(_vectors)
#if BOOT_ALLOW_CONFIRM                            /* in the image also while nothing calls them */
EXTERN(boot_confirm)
#endif
#if BOOT_ALLOW_RECOVERY
EXTERN(boot_request_rollback)
#endif

SECTIONS
{
  .rayneo_header :
  {
    LONG(0xffffffff)                              /* the installer turns this into 0xbe57ec1c, as its last write */
    LONG(0x00050000)
    LONG(0)
    LONG(ADDR(.rayneo_info) + 0x20000000)         /* uncached address of the build text */
    KEEP(*(.rayneo_entry))
  } > flash
  ASSERT(rayneo_ap_start == (BOOT_FLASH_BASE + 0x10) | 1 || rayneo_ap_start == BOOT_FLASH_BASE + 0x10, "entry must be at +0x10")

  .text : ALIGN(1024)
  {
    _stext = ABSOLUTE(.);
    KEEP(*(.vectors))
    *(.text .text.*)
    *(.fixup)
    *(.glue_7) *(.glue_7t)
    *(.gcc_except_table)
    *(.rodata .rodata.*)
    . = ALIGN(4);
    _etext = ABSOLUTE(.);
  } > flash

  .init_section : ALIGN(4)
  {
    _sinit = ABSOLUTE(.);
    KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
    KEEP(*(.init_array))
    _einit = ABSOLUTE(.);
  } > flash

  .ARM.extab : ALIGN(4) { *(.ARM.extab*) } > flash
  .ARM.exidx : ALIGN(4)
  {
    __exidx_start = ABSOLUTE(.);
    *(.ARM.exidx*)
    __exidx_end = ABSOLUTE(.);
  } > flash

  .tdata : { _stdata = ABSOLUTE(.); *(.tdata .tdata.*); _etdata = ABSOLUTE(.); } > flash
  .tbss : { _stbss = ABSOLUTE(.); *(.tbss .tbss.* .tcommon); _etbss = ABSOLUTE(.); } > flash

  .rayneo_info : ALIGN(4)
  {
    KEEP(*boot.o(.rayneo_build))                  /* "\nCHIP=best1700\n" first: the loaders look for that line */
    KEEP(*(.rayneo_build))
    . = ALIGN(4);
  } > flash

  .itcm : ALIGN(4)
  {
    _sitcm = ABSOLUTE(.);
    *(.itcm)
    . = ALIGN(4);
    _eitcm = ABSOLUTE(.);
  } > itcm AT > flash
  _itcm_load = LOADADDR(.itcm);

  .data : ALIGN(8)
  {
    _sdata = ABSOLUTE(.);
    *(.data .data.*)
    *(.got*)
    CONSTRUCTORS
    . = ALIGN(8);
    _edata = ABSOLUTE(.);
  } > ram AT > flash
  _eronly = LOADADDR(.data);

  .bss (NOLOAD) : ALIGN(8)
  {
    _sbss = ABSOLUTE(.);
    *(.bss .bss.*)
    *(COMMON)
    . = ALIGN(8);
    _ebss = ABSOLUTE(.);
  } > ram

  /* First stack of the boot code, later the idle thread's. The heap follows. */
  .stack (NOLOAD) : ALIGN(8)
  {
    _boot_stack_limit = ABSOLUTE(.);
    . += CONFIG_IDLETHREAD_STACKSIZE;
    _boot_stack_top = ABSOLUTE(.);
  } > ram
  ASSERT(_boot_stack_top + 0x40000 <= BOOT_RAM_LAST, "less than 256 KB left for the heap")

  /* Large buffers: __attribute__((section(".psram"))). Neither loaded nor cleared. */
  .psram (NOLOAD) : ALIGN(32) { *(.psram .psram.*) } > psram

  /* What is switched off is not in the image. */
#if !BOOT_ALLOW_CONFIRM
  ASSERT(!DEFINED(boot_confirm), "built without --confirm, but boot_confirm is in the image")
#endif
#if !BOOT_ALLOW_RECOVERY                          /* a stuck trial has boot_enter_installer(), which asks boot_may() */
  ASSERT(!DEFINED(boot_request_rollback), "built without --recovery, but the request for a rollback is in the image")
#endif
#if !BOOT_CODE(CHARGE_WRITES)
  ASSERT(!DEFINED(charge_pass), "built without --charge-writes, but charging code is in the image")
#endif
#if !POWER_OFF
  ASSERT(!DEFINED(power_off) && !DEFINED(power_pmu_off) && !DEFINED(charge_cut_off), "built without --power-off, but code that switches off is in the image")
#endif
#if !BOOT_CODE(STORAGE_WRITES)
  ASSERT(!DEFINED(storage_program) && !DEFINED(storage_erase), "built without --nand-writes, but NAND writing code is in the image")
#endif

  .comment 0 : { *(.comment) }
  .debug_abbrev 0 : { *(.debug_abbrev) }
  .debug_info 0 : { *(.debug_info) }
  .debug_line 0 : { *(.debug_line) }
  .debug_str 0 : { *(.debug_str) }
  .debug_loclists 0 : { *(.debug_loclists) }
  .debug_rnglists 0 : { *(.debug_rnglists) }
  .debug_line_str 0 : { *(.debug_line_str) }
  .debug_frame 0 : { *(.debug_frame) }
  .debug_aranges 0 : { *(.debug_aranges) }
  .ARM.attributes 0 : { *(.ARM.attributes) }
  /DISCARD/ : { *(.note.*) *(.eh_frame*) }
}
