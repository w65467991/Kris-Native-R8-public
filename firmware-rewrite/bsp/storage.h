/*
 * NAND of the RayNeo iO, laid out as stock 1.0.4.12 and its recovery image expect it.
 * Study, stock addresses and open points: docs/hw/storage.md.
 *
 * READ-ONLY BY DEFAULT. What changes the chip (program, erase, bad block remap) happens only if boot_may(STORAGE_WRITES) says yes,
 * asked again before every single one: a build with -DSTORAGE_WRITES=1, or a trial image that found no way back to the old firmware
 * (boot_stuck()). And then only on the partition nand_data, only while storage_data_writable(true) is in force. Nothing here formats a partition, erases physical block 0
 * or writes a first block map: the recovery image formats whatever it cannot mount, so a wrong write of
 * ours could cost the backup in /mnt/nand_ota.
 */
#ifndef BSP_STORAGE_H
#define BSP_STORAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef STORAGE_WRITES
#  define STORAGE_WRITES 0
#endif

/* 0: the controller stays on the source on which stock identifies the chip, with every selection bit clear: no PLL is asked for.
 * 1: stock's working clock. Whether the PLL that only stock's AP starts feeds it is open (docs/hw/storage.md section 2). */
#ifndef STORAGE_FAST_CLOCK
#  define STORAGE_FAST_CLOCK 0
#endif

#define STORAGE_PAGE_SIZE       2048u
#define STORAGE_PAGES_PER_BLOCK 64u
#define STORAGE_BLOCK_SIZE      131072u

/* Uncached window on the chip's page buffer. If the boot code programs the MPU, map it as
 * non-cacheable, never execute. The driver invalidates the D-cache for it as well. */
#define STORAGE_WINDOW_BASE 0x34000000u
#define STORAGE_WINDOW_SIZE 0x1000u

enum storage_part
{
  STORAGE_FONT,                         /* /mnt/nand_font */
  STORAGE_RESOURCE_A,                   /* active: /mnt/nand_resource, else /mnt/nand_resource_backup */
  STORAGE_BACKUP,                       /* /mnt/nand_ota: the package a rollback installs. Never written */
  STORAGE_RESOURCE_B,
  STORAGE_DATA,                         /* /mnt/nand_data, with the staging folder ota/ */
  STORAGE_PARTS
};

enum storage_map_source
{
  STORAGE_MAP_NONE,
  STORAGE_MAP_LOADED,                   /* a valid table was found in block 0 */
  STORAGE_MAP_REBUILT                   /* none was: built in RAM as stock would. Never saved, no writes */
};

struct storage_status
{
  uint8_t id[3];                        /* C8 81 C8 expected */
  uint8_t sample_delay;                 /* chosen by calibration */
  bool slow;                            /* running on the slow identification clock */
  enum storage_map_source map;
  uint8_t map_slot;                     /* 0..31 */
  uint32_t map_seq;
  uint16_t bad_blocks;                  /* marked in the table */
  uint16_t spares_used[2];              /* of 10 each: [0] fonts, resources, backup; [1] nand_data */
  uint32_t corrected;                   /* pages the chip had to correct */
  uint32_t uncorrectable[STORAGE_PARTS];/* distinct blocks with a page beyond ECC. Stock and recovery
                                         * cannot mount a file system whose metadata has one */
  uint32_t timeouts;
  uint32_t remapped;                    /* blocks replaced by this driver since boot */
};

/* Clocks, pads, controller, chip identification, sample delay, block map. 0 or a negative errno.
 * Takes about 10 ms; safe to call again. Must run after the boot code has set up the PLLs. */
int storage_init(void);
void storage_get_status(struct storage_status *status);

/* Deep power-down of the chip around system sleep. Every other call wakes it by itself. */
int storage_sleep(void);

/* A = 0, B = 1. Read from the recovery's flag word in NOR, 0x30188044. */
int storage_active_resource_slot(void);

/* The boot loader's validation word, 0x30188024: 0 = idle, else 'PEND', 'RBK!' or 'ADOP' as a number. Read only:
 * confirming belongs to the boot code. */
#define STORAGE_VALIDATION_PENDING 0x50454e44u
uint32_t storage_validation_state(void);

uint32_t storage_part_blocks(enum storage_part part);
const char *storage_part_path(enum storage_part part);

/* Pages are counted from the start of the partition. A page beyond ECC is delivered as the chip holds it and
 * counted: littlefs has its own checksums over metadata, and whoever reads file data must check it. */
int storage_read(enum storage_part part, uint32_t page, uint32_t count, void *buffer);

/* Not in an image that stays and has no STORAGE_WRITES. nand_data only, -EROFS if boot_may() says no. A block that fails is replaced from the spare pool, its pages are copied, and the new table
 * goes to block 0 before the old block is given up. */
int storage_program(enum storage_part part, uint32_t page, uint32_t count, const void *buffer);
int storage_erase(enum storage_part part, uint32_t block);

/* NuttX: registers /dev/nand_* and mounts all five partitions with littlefs, all read-only, no formatting.
 * Returns 0, or the first error; what could be mounted stays mounted. */
int storage_mount(void);

/* Remounts /mnt/nand_data writable and back. -EROFS if boot_may(STORAGE_WRITES) says no or without a valid
 * block map. No file may be open there. */
int storage_data_writable(bool on);

/* Reads nand_data's metadata again (unmount, mount) and returns how many of its blocks hold a page
 * that would keep stock or the recovery from mounting it. */
int storage_data_check(void);

#endif
