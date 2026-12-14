/*
 * SPI NAND (GigaDevice C8 81 C8, 128 MiB) on flash controller 2 of the BEST1700, with stock's block map on top.
 * Every sequence below is stock 1.0.4.12's; docs/hw/storage.md names the function and address for each and lists
 * the places where this driver does more than stock (timeouts, slow clock fallback, copying a failing block).
 */
#include "storage.h"
#include "boot.h"
#include "storage_crc.h"
#include "sleep.h"

#include <errno.h>
#include <string.h>

/* -------------------------------------------------------------------------------------------- port --- */

#ifdef STORAGE_HOST
#  include "storage_port.h"              /* host tests: a simulated controller and chip answer */
#else
#  include <nuttx/config.h>
#  include <nuttx/arch.h>
#  include <nuttx/fs/fs.h>
#  include <nuttx/fs/ioctl.h>
#  include <nuttx/irq.h>
#  include <nuttx/mtd/mtd.h>
#  include <nuttx/mutex.h>

static mutex_t g_lock = NXMUTEX_INITIALIZER;

static inline uint32_t port_rd32(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline void port_wr32(uint32_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
static inline void port_wr8(uint32_t a, uint8_t v) { *(volatile uint8_t *)(uintptr_t)a = v; }
static inline void port_sync(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void port_udelay(uint32_t us) { up_udelay(us); }
static inline void port_lock(void) { nxmutex_lock(&g_lock); sleep_hold(SLEEP_STORAGE, true); }       /* bsp/sleep.h */
static inline void port_unlock(void) { sleep_hold(SLEEP_STORAGE, false); nxmutex_unlock(&g_lock); }
static inline uint32_t port_irq_off(void) { return enter_critical_section(); }
static inline void port_irq_on(uint32_t f) { leave_critical_section(f); }

/* The window is ordinary memory to the core, and the loader hands over with the D-cache on, whatever NuttX is
 * configured for. So the lines are dropped here by hand (DCIMVAC); nothing ever writes to the window. */
static void port_window(void *to, uint32_t column, uint32_t size)
{
  port_sync();
  for (uint32_t line = column & ~31u; line < column + size; line += 32)
    port_wr32(0xe000ef5c, STORAGE_WINDOW_BASE + line);
  port_sync();
  __asm__ volatile("isb" ::: "memory");
  memcpy(to, (const void *)(uintptr_t)(STORAGE_WINDOW_BASE + column), size);
}
#endif

/* --------------------------------------------------------------------------------------- registers --- */

#define CTL              0x40198000u
#define R_CMD            0x00
#define R_MODE           0x04
#define   MODE_EXT       0x1u
#define   MODE_SIZE(n)   ((uint32_t)(n) << 12)
#define   MODE_SIZE_MASK 0x01fff000u
#define R_TX             0x08
#define R_STAT           0x0c
#define   STAT_BUSY      0x1u
#define   STAT_RX_EMPTY  0x8u
#define   STAT_TX_FREE(v) (((v) >> 9) & 0x1fu)
#define R_RX             0x10
#define R_TIMING         0x14
#define R_FIFO_CLEAR     0x18
#define R_DMA            0x1c
#define R_RDCMD          0x20
#define R_IO             0x34
#define R_ADDR_BYTES     0x44

#define CMU              0x40000000u
#define AON_CMU          0x40080000u
#define IOMUX            0x40086000u

#define C_RESET          0xff
#define C_READ_ID        0x9f
#define C_GET_FEATURE    0x0f
#define C_SET_FEATURE    0x1f
#define C_PAGE_READ      0x13
#define C_READ_QUAD      0x6b
#define C_SLEEP          0xb9
#define C_WAKE           0xab
#define C_WRITE_ENABLE   0x06
#define C_LOAD_QUAD      0x32
#define C_EXECUTE        0x10
#define C_ERASE          0xd8

#define F_PROTECT        0xa0
#define   PROTECT_MASK   0x3c             /* BP2..BP0 and INV */
#define   PROTECT_ALL    0x38
#define F_CONFIG         0xb0
#define   CONFIG_QUAD    0x01
#define   CONFIG_ECC     0x10
#define F_STATUS         0xc0
#define   STATUS_BUSY    0x01
#define   STATUS_E_FAIL  0x04
#define   STATUS_P_FAIL  0x08
#define F_ECC_DETAIL     0xf0

#define NOR_FLAGS        0x30188000u      /* ota_flag partition, uncached alias */
#define VALIDATION_MAGIC 0x20
#define   VALIDATION_OTAV 0x4f544156u
#define VALIDATION_STATE 0x24
#define RESOURCE_SLOT    0x44
#define SLOT_B           0x5a5a5a5au

#define BLOCKS           1024u
#define MARK_COLUMN      STORAGE_PAGE_SIZE

/* Longest waits, µs. Stock has none and hangs. The chip's own maxima are far lower (erase 10 ms). */
#define T_CONTROLLER     5000u
#define T_FEATURE        5000u
#define T_PAGE_READ      5000u
#define T_PROGRAM        20000u
#define T_ERASE          100000u

/* ---------------------------------------------------------------------------- block map, as on flash --- */

#define MAP_MAGIC        0x4e414e44u
#define MAP_VERSION      2u
#define MAP_SLOTS        32u
#define MAP_LOGICAL      1003u            /* logical blocks 1..1003 */
#define MAP_NO_BLOCK     0xffffu

struct map
{
  uint32_t magic, version, seq, crc, blocks, parts, zero[2];
  struct { char name[12]; uint16_t first, count; uint8_t data[2], zero[6]; } part[STORAGE_PARTS];
  struct { uint16_t first, count, used, zero; } pool[2];
  uint8_t bad[BLOCKS / 8];
  uint16_t phys[MAP_LOGICAL];
  uint8_t unused[4096 - 0x128 - 2 * MAP_LOGICAL];
};

_Static_assert(sizeof(struct map) == 2 * STORAGE_PAGE_SIZE, "block map size");
_Static_assert(offsetof(struct map, part) == 0x20 && offsetof(struct map, pool) == 0x98 &&
               offsetof(struct map, bad) == 0xa8 && offsetof(struct map, phys) == 0x128, "block map layout");

static const struct { const char *name; uint16_t first, count; } g_parts[STORAGE_PARTS] =
{
  [STORAGE_FONT]       = { "nand_font",  0x001, 160 },
  [STORAGE_RESOURCE_A] = { "nand_res_a", 0x0a1,  80 },
  [STORAGE_BACKUP]     = { "nand_ota",   0x0f1, 144 },
  [STORAGE_RESOURCE_B] = { "nand_res_b", 0x181,  80 },
  [STORAGE_DATA]       = { "nand_data",  0x1d1, 539 },
};

static struct
{
  bool open, slow, hung, asleep, writable;
  uint8_t delay, id[3];
  enum storage_map_source source;
  uint8_t slot;
  uint32_t corrected, timeouts, remapped;
  uint8_t damaged[BLOCKS / 8];            /* logical blocks with a page beyond ECC */
  uint8_t checked[BLOCKS / 8];            /* physical blocks whose bad mark was read since boot */
} g;

static struct map g_map;
static struct map g_scratch;

static bool bit_get(const uint8_t *map, uint32_t n) { return (map[n / 8] >> (n % 8)) & 1; }
static void bit_set(uint8_t *map, uint32_t n) { map[n / 8] |= (uint8_t)(1u << (n % 8)); }
static void bit_clear(uint8_t *map, uint32_t n) { map[n / 8] &= (uint8_t)~(1u << (n % 8)); }

/* --------------------------------------------------------------------------------------- controller --- */

static uint32_t rd(uint32_t reg) { return port_rd32(CTL + reg); }

/* After the first timeout `hung` is set: waits return at once, nothing more is written, the operation
 * reports -ETIMEDOUT, and the next one starts by resetting the controller. */
static void wr(uint32_t reg, uint32_t value)
{
  if (!g.hung)
    port_wr32(CTL + reg, value);
}

static void wr8(uint32_t reg, uint8_t value)
{
  if (!g.hung)
    port_wr8(CTL + reg, value);
}

static void field(uint32_t reg, uint32_t mask, uint32_t value) { wr(reg, (rd(reg) & ~mask) | value); }

static void wait_stat(uint32_t mask)
{
  for (uint32_t spins = 0, us = 0; !g.hung && (rd(R_STAT) & mask); spins++)
    if (spins > 200)
      {
        port_udelay(1);
        if (++us > T_CONTROLLER)
          {
            g.hung = true;
            g.timeouts++;
          }
      }
}

static void ready(void) { wait_stat(STAT_BUSY); }

static void cmd_addr(uint32_t op, uint32_t address)
{
  ready();
  field(R_MODE, MODE_EXT, 0);
  wr(R_CMD, op | (address << 8));
}

static void cmd_ext_tx(uint32_t op, uint32_t bytes)
{
  ready();
  field(R_MODE, MODE_SIZE_MASK, MODE_SIZE(bytes) | MODE_EXT);
  wr(R_CMD, op);
}

static void cmd_ext_rx(uint32_t op, uint32_t tx, uint32_t rx)
{
  ready();
  field(R_MODE, MODE_SIZE_MASK, MODE_SIZE(tx) | MODE_EXT);
  wr(R_CMD, op | 0x100 | (rx << 13));
}

static void cmd_done(void)
{
  ready();
  field(R_MODE, MODE_EXT, 0);
}

static void fifo_clear(uint32_t which)
{
  ready();
  wr(R_FIFO_CLEAR, which);
  ready();
}

static void timing(uint32_t mask, uint32_t value)
{
  ready();
  field(R_TIMING, mask, value);
}

static void set_divider(uint32_t div) { timing(0x00ff0000, div << 16); }
static void set_delay(uint32_t delay) { timing(0x0000f000, delay << 12); }

static void tx_bytes(const uint8_t *data, uint32_t count)
{
  field(R_MODE, MODE_SIZE_MASK, MODE_SIZE(count));
  for (uint32_t free = STAT_TX_FREE(rd(R_STAT)); count && free; free--, count--)
    wr8(R_TX, *data++);
}

/* ---------------------------------------------------------------------------------- clocks and pads --- */

static void clocks_on(bool reset_first)
{
  if (reset_first)                                  /* not in stock, which never gives up on a wait */
    {
      port_wr32(CMU + 0x34, 1u << 29);
      port_wr32(CMU + 0x44, 1u << 21);
      port_rd32(CMU + 0x00);
      port_sync();
    }

  port_wr32(CMU + 0x10, 1u << 21);                  /* controller clock */
  port_rd32(CMU + 0x00);
  port_sync();

  uint32_t flags = port_irq_off();
  port_wr32(AON_CMU + 0x154, port_rd32(AON_CMU + 0x154) | 0x800000);
  port_wr32(IOMUX + 0x08, (port_rd32(IOMUX + 0x08) & 0xff000000) | 0x777777);
  port_wr32(IOMUX + 0x64, port_rd32(IOMUX + 0x64) & ~0x3f00u);
  port_wr32(IOMUX + 0x6c, port_rd32(IOMUX + 0x6c) & ~0x3f00u);
  port_irq_on(flags);

  port_wr32(CMU + 0x00, 1u << 29);                  /* bus clock */
  port_rd32(CMU + 0x00);
  port_sync();
  port_wr32(CMU + 0x48, 1u << 21);                  /* out of reset */
  port_rd32(CMU + 0x00);
  port_sync();
  port_wr32(CMU + 0x38, 1u << 29);
  port_rd32(CMU + 0x00);
  port_sync();
}

/* Source of the controller clock. Stock identifies the chip on the slow one and works on the fast one; see STORAGE_FAST_CLOCK.
 * hal_cmu_flash2_set_freq 0x104488: field 27, 23..19 of 0x40000060 (set) and 0x40000064 (clear). */
static void clock_source(bool fast)
{
  bool on = port_rd32(CMU + 0x14) & (1u << 21);
  if (on)
    {
      port_wr32(CMU + 0x14, 1u << 21);
      port_wr32(CMU + 0x04, 1u << 29);
      port_rd32(CMU + 0x04);
      port_sync();
    }

  port_wr32(CMU + 0x60, fast ? 0x00100000 : 0);
  port_wr32(CMU + 0x64, fast ? 0x08c80000 : 0x08f80000);
  if (on)
    {
      port_wr32(CMU + 0x00, 1u << 29);
      port_wr32(CMU + 0x10, 1u << 21);
    }

  port_rd32(CMU + 0x60);
  port_sync();
}

/* --------------------------------------------------------------------------------------------- chip --- */

static void chip_receive(uint32_t op, uint8_t argument, uint8_t *out, uint32_t count)
{
  fifo_clear(3);
  tx_bytes(&argument, 1);
  cmd_ext_rx(op, 1, count);
  while (count--)
    {
      wait_stat(STAT_RX_EMPTY);
      *out++ = g.hung ? 0 : (uint8_t)rd(R_RX);
    }

  cmd_done();
}

static uint8_t feature_get(uint8_t reg)
{
  uint8_t value = 0;
  chip_receive(C_GET_FEATURE, reg, &value, 1);
  return value;
}

static uint8_t chip_wait(uint32_t limit_us)
{
  uint8_t status;
  for (uint32_t polls = 0, us = 0; (status = feature_get(F_STATUS)) & STATUS_BUSY && !g.hung; polls++)
    if (polls > 50)
      {
        port_udelay(5);
        if ((us += 5) > limit_us)
          {
            g.hung = true;
            g.timeouts++;
          }
      }

  return status;
}

static void feature_set(uint8_t reg, uint8_t value)
{
  uint8_t pair[2] = { reg, value };
  fifo_clear(2);
  tx_bytes(pair, 2);
  cmd_ext_tx(C_SET_FEATURE, 2);
  chip_wait(T_FEATURE);
  cmd_done();
}

static void chip_reset(void)
{
  ready();
  cmd_ext_tx(C_RESET, 0);
  port_udelay(500);
  cmd_done();
}

static bool chip_identified(void)
{
  chip_receive(C_READ_ID, 0, g.id, 3);
  cmd_done();
  return !g.hung && g.id[0] == 0xc8 && g.id[1] == 0x81 && g.id[2] == 0xc8;
}

static void slow_clock(void)
{
  clock_source(false);
  set_divider(8);
  set_delay(4);
}

/* The sample delays 2..9 are tried in order on the working clock; the middle of the first good run is used. */
static bool fast_clock(void)
{
  uint32_t first = 0, good = 0;

  clock_source(true);
  set_delay(3);
  set_divider(2);
  for (uint32_t i = 0; i < 8; i++)
    {
      ready();
      set_delay(2 + i);
      if (chip_identified())
        {
          if (!good++)
            first = i;
        }
      else if (good)
        break;
    }

  if (!good)
    return false;

  uint32_t pick = first + good / 2;
  if (good == 2 && first <= 1 && 1 < first + 2)
    pick = 1;
  g.delay = (uint8_t)(2 + pick);
  set_delay(g.delay);
  return true;
}

static void protect(bool on)
{
  uint8_t value = feature_get(F_PROTECT);
  feature_set(F_PROTECT, (uint8_t)((value & ~PROTECT_MASK) | (on ? PROTECT_ALL : 0)));
}

static int chip_open(bool fast)
{
  clocks_on(g.hung);
  g.open = g.hung = g.asleep = false;
  ready();
  field(R_DMA, 0x1, 0x1);                           /* NAND, not NOR */
  field(R_DMA, 0x2, 0);
  field(R_DMA, 0x4, 0);
  field(R_DMA, 0x3e00, 8 << 9);
  field(R_DMA, 0x01f0, 4 << 4);
  field(R_IO, 0x003c0000, 0);
  slow_clock();
  fifo_clear(3);
  timing(0x10, 0);
  timing(0x20, 0);
  chip_reset();
  if (!chip_identified())
    {
      /* Not in stock: after a crash during system sleep the chip can still be powered down. */
      cmd_addr(C_WAKE, 0);
      port_udelay(40);
      fifo_clear(1);
      chip_reset();
      if (!chip_identified())
        return g.hung ? -ETIMEDOUT : -ENODEV;
    }

  if (fast && !fast_clock())
    {
      fast = false;
      if (g.hung)
        return chip_open(false);
      slow_clock();
      if (!chip_identified())
        return g.hung ? -ETIMEDOUT : -ENODEV;
    }

  g.slow = !fast;
  if (g.slow)
    g.delay = 4;

  protect(!g.writable);                             /* stock always clears the protection here */
  timing(0x10, 0);
  timing(0x20, 0);
  feature_set(F_CONFIG, feature_get(F_CONFIG) | CONFIG_QUAD);
  field(R_RDCMD, 0x00ff0000, C_READ_QUAD << 16);    /* command behind the window */
  ready();
  feature_set(F_CONFIG, feature_get(F_CONFIG) | CONFIG_ECC);
  wr(R_ADDR_BYTES, 1 << 2);
  cmd_done();
  if (g.hung || (feature_get(F_CONFIG) & (CONFIG_QUAD | CONFIG_ECC)) != (CONFIG_QUAD | CONFIG_ECC))
    return -EIO;

  g.open = true;
  return 0;
}

/* Lock, wake, and repair after a timeout. Pair with port_unlock(). */
static int begin(void)
{
  port_lock();
  if (!g.open && !g.hung)
    return -ENODEV;
  if (g.hung)
    return chip_open(!g.slow);
  if (g.asleep)
    {
      cmd_addr(C_WAKE, 0);
      port_udelay(40);
      fifo_clear(1);
      g.asleep = false;
    }

  return 0;
}

enum { PAGE_OK = 0, PAGE_DAMAGED = 1 };             /* or a negative errno */

/* Moves a page into the chip's buffer, where the window shows it. */
static int page_load(uint32_t block, uint32_t page)
{
  cmd_addr(C_PAGE_READ, block << 6 | page);
  ready();
  chip_wait(T_PAGE_READ);
  uint8_t status = feature_get(F_STATUS);
  feature_get(F_ECC_DETAIL);                        /* stock reads both; only bits 5:4 of C0 decide */
  cmd_done();
  if (g.hung)
    return -ETIMEDOUT;
  if ((status & 0x30) == 0x20)
    return PAGE_DAMAGED;
  if (status & 0x30)
    g.corrected++;
  return PAGE_OK;
}

static int page_read(uint32_t block, uint32_t page, void *buffer)
{
  int result = page_load(block, page);
  if (result >= 0)
    {
      fifo_clear(1);
      port_window(buffer, 0, STORAGE_PAGE_SIZE);
    }

  return result;
}

/* Stock also takes a first or second page beyond ECC for a bad mark (`torn_is_bad`). A power cut leaves such pages in
 * good blocks, so that rule is used only where the result has to be the same as stock's. */
static bool block_marked_bad(uint32_t block, bool torn_is_bad)
{
  uint8_t mark = 0;
  for (uint32_t page = 0; page < 2; page++)
    {
      int result = page_load(block, page);
      if (result < 0 || (result == PAGE_DAMAGED && torn_is_bad))
        return true;
      port_window(&mark, MARK_COLUMN, 1);
      if (mark != 0xff)
        return true;
    }

  return false;
}

/* ---------------------------------------------------------------------------------------- block map --- */

static uint32_t map_crc(const struct map *map)
{
  return storage_crc(map, sizeof(*map), offsetof(struct map, crc));
}

static int part_of(uint32_t logical)
{
  for (int part = 0; part < STORAGE_PARTS; part++)
    if (logical >= g_parts[part].first && logical < (uint32_t)g_parts[part].first + g_parts[part].count)
      return part;
  return -1;
}

static int pool_of(int part) { return part == STORAGE_DATA; }

/* A replacement for `bad` behind `logical`: the first block of the pool that is neither bad nor in use. */
static uint32_t map_replace(struct map *map, uint32_t logical, uint32_t bad)
{
  int pool = pool_of(part_of(logical));

  bit_set(map->bad, bad);
  for (uint32_t i = 0; i < map->pool[pool].count; i++)
    {
      uint32_t spare = map->pool[pool].first + i;
      bool taken = bit_get(map->bad, spare);
      for (uint32_t l = 1; l <= MAP_LOGICAL && !taken; l++)
        taken = map->phys[l - 1] == spare;
      if (!taken)
        {
          map->phys[logical - 1] = (uint16_t)spare;
          map->pool[pool].used++;
          return spare;
        }
    }

  return MAP_NO_BLOCK;
}

static void map_frame(struct map *map)
{
  memset(map, 0xff, sizeof(*map));
  map->magic = MAP_MAGIC;
  map->version = MAP_VERSION;
  map->seq = map->crc = map->zero[0] = map->zero[1] = 0;
  map->blocks = BLOCKS;
  map->parts = STORAGE_PARTS;
  memset(map->part, 0, sizeof(map->part));
  for (int i = 0; i < STORAGE_PARTS; i++)
    {
      memcpy(map->part[i].name, g_parts[i].name, strlen(g_parts[i].name));
      map->part[i].first = g_parts[i].first;
      map->part[i].count = g_parts[i].count;
      map->part[i].data[0] = map->part[i].data[1] = i == STORAGE_DATA;
    }

  for (int i = 0; i < 2; i++)
    {
      map->pool[i].first = i ? 0x3ec : 0x3f6;
      map->pool[i].count = 10;
      map->pool[i].used = map->pool[i].zero = 0;
    }

  memset(map->bad, 0, sizeof(map->bad));
}

/* What stock and the recovery would build when block 0 holds no table. */
static int map_rebuild(struct map *map)
{
  map_frame(map);
  for (uint32_t block = 1; block < BLOCKS; block++)
    {
      if (block_marked_bad(block, true))
        bit_set(map->bad, block);
      if (g.hung)
        return -ETIMEDOUT;
    }

  for (uint32_t logical = 1; logical <= MAP_LOGICAL; logical++)
    if (!bit_get(map->bad, logical))
      map->phys[logical - 1] = (uint16_t)logical;
    else if (map_replace(map, logical, logical) == MAP_NO_BLOCK)
      return -ENOSPC;
  return 0;
}

static bool map_valid(const struct map *map)
{
  return map->magic == MAP_MAGIC && map->version == MAP_VERSION && map->blocks == BLOCKS &&
         map->parts == STORAGE_PARTS && map->crc == map_crc(map);
}

static int slot_read(uint32_t slot, struct map *map)
{
  int first = page_read(0, 2 * slot, map);
  int second = page_read(0, 2 * slot + 1, (uint8_t *)map + STORAGE_PAGE_SIZE);
  return first < 0 ? first : second < 0 ? second : first | second;
}

/* 0, -ENOENT without a valid table, -EPROTO if the table describes other partitions than ours. */
static int map_load(void)
{
  g.source = STORAGE_MAP_NONE;
  for (uint32_t slot = 0; slot < MAP_SLOTS; slot++)
    {
      int result = slot_read(slot, &g_scratch);
      if (result < 0)
        return result;
      if (result == PAGE_OK && map_valid(&g_scratch) &&
          (g.source == STORAGE_MAP_NONE || g_scratch.seq > g_map.seq))
        {
          g_map = g_scratch;
          g.slot = (uint8_t)slot;
          g.source = STORAGE_MAP_LOADED;
        }
    }

  if (g.source == STORAGE_MAP_NONE)
    return -ENOENT;
  map_frame(&g_scratch);
  if (memcmp(g_map.part, g_scratch.part, sizeof(g_map.part)))
    return -EPROTO;
  return 0;
}

static uint32_t physical(uint32_t logical)
{
  uint32_t block = g.source == STORAGE_MAP_NONE ? MAP_NO_BLOCK : g_map.phys[logical - 1];
  return block > 0 && block < BLOCKS ? block : MAP_NO_BLOCK;
}

/* --------------------------------------------------------------------------------------------- init --- */

int storage_init(void)
{
  port_lock();
  int result = 0;
  if (!g.open || g.source == STORAGE_MAP_NONE)
    {
      result = chip_open(STORAGE_FAST_CLOCK);
      if (!result)
        result = map_load();
      if (result && result != -EPROTO)
        {
          /* A table that fails on the fast clock gets a second look on the slow one before it counts as gone. */
          result = chip_open(false);
          if (!result)
            result = map_load();
        }

      if (result == -ENOENT)
        {
          result = map_rebuild(&g_map);
          if (!result)
            g.source = STORAGE_MAP_REBUILT;
        }

      if (result)
        g.source = STORAGE_MAP_NONE;
    }

  port_unlock();
  return result;
}

int storage_sleep(void)
{
  int result = begin();
  if (!result)
    {
      cmd_addr(C_SLEEP, 0);
      port_udelay(6);
      g.asleep = true;
    }

  port_unlock();
  return result;
}

void storage_get_status(struct storage_status *status)
{
  memset(status, 0, sizeof(*status));
  port_lock();
  memcpy(status->id, g.id, sizeof(status->id));
  status->sample_delay = g.delay;
  status->slow = g.slow;
  status->map = g.source;
  status->map_slot = g.slot;
  status->corrected = g.corrected;
  status->timeouts = g.timeouts;
  status->remapped = g.remapped;
  if (g.source != STORAGE_MAP_NONE)
    {
      status->map_seq = g_map.seq;
      status->spares_used[0] = g_map.pool[0].used;
      status->spares_used[1] = g_map.pool[1].used;
      for (uint32_t block = 0; block < BLOCKS; block++)
        status->bad_blocks += bit_get(g_map.bad, block);
    }

  for (uint32_t logical = 1; logical <= MAP_LOGICAL; logical++)
    if (bit_get(g.damaged, logical))
      status->uncorrectable[part_of(logical)]++;
  port_unlock();
}

int storage_active_resource_slot(void)
{
  return port_rd32(NOR_FLAGS + RESOURCE_SLOT) == SLOT_B;
}

uint32_t storage_validation_state(void)
{
  uint32_t state = port_rd32(NOR_FLAGS + VALIDATION_STATE);
  return port_rd32(NOR_FLAGS + VALIDATION_MAGIC) == VALIDATION_OTAV && state != 0xffffffffu ? state : 0;
}

uint32_t storage_part_blocks(enum storage_part part)
{
  return (unsigned)part < STORAGE_PARTS ? g_parts[part].count : 0;
}

const char *storage_part_path(enum storage_part part)
{
  switch (part)
    {
      case STORAGE_FONT:       return "/mnt/nand_font";
      case STORAGE_BACKUP:     return "/mnt/nand_ota";
      case STORAGE_DATA:       return "/mnt/nand_data";
      case STORAGE_RESOURCE_A: return storage_active_resource_slot() ? "/mnt/nand_resource_backup"
                                                                     : "/mnt/nand_resource";
      case STORAGE_RESOURCE_B: return storage_active_resource_slot() ? "/mnt/nand_resource"
                                                                     : "/mnt/nand_resource_backup";
      default:                 return NULL;
    }
}

static bool range_ok(enum storage_part part, uint32_t page, uint32_t count)
{
  uint32_t pages = storage_part_blocks(part) * STORAGE_PAGES_PER_BLOCK;
  return page <= pages && count <= pages - page;
}

int storage_read(enum storage_part part, uint32_t page, uint32_t count, void *buffer)
{
  if (!range_ok(part, page, count))
    return -EINVAL;

  int result = begin();
  for (uint8_t *to = buffer; !result && count--; page++, to += STORAGE_PAGE_SIZE)
    {
      uint32_t logical = g_parts[part].first + page / STORAGE_PAGES_PER_BLOCK;
      uint32_t block = physical(logical);
      result = block == MAP_NO_BLOCK ? -EIO : page_read(block, page % STORAGE_PAGES_PER_BLOCK, to);
      if (result == PAGE_DAMAGED)
        {
          bit_set(g.damaged, logical);
          result = 0;
        }
    }

  port_unlock();
  return result;
}

/* ------------------------------------------------------------------------------------------- writing --- */

#if BOOT_CODE(STORAGE_WRITES)

/* The chip takes one program or erase for each 06, and this is the only place that sends it. */
static bool write_enable(void)
{
  if (!g.writable || !boot_may(STORAGE_WRITES))
    return false;
  cmd_addr(C_WRITE_ENABLE, 0);
  return true;
}

static void page_program_load(uint32_t column, const uint8_t *data, uint32_t count)
{
  fifo_clear(2);
  field(R_MODE, MODE_SIZE_MASK, MODE_SIZE(count));
  bool started = false;
  uint32_t flags = port_irq_off();                  /* keep the FIFO fed until the page is in the chip */
  for (uint32_t us = 0; !started || (count && !g.hung); )
    {
      uint32_t free = STAT_TX_FREE(rd(R_STAT));
      if (free)
        us = 0;
      else if (started)
        {
          port_udelay(1);
          if (++us > T_CONTROLLER)
            {
              g.hung = true;
              g.timeouts++;
            }
        }

      /* Bytes, as stock's norflash_write 0x102f84 does for every NOR page. A word without DMA is used by stock only as a way out that it
       * never needs, and the emulator takes one byte of it. */
      for (; free && count; free--, count--)
        wr8(R_TX, *data++);
      if (!started)
        {
          cmd_addr(C_LOAD_QUAD, column);
          started = true;
        }
    }

  port_irq_on(flags);
  ready();
}

/* 0, 1 if the chip reports a failed program or erase, or a negative errno. */
static int page_program(uint32_t block, uint32_t page, uint32_t column, const void *data, uint32_t count)
{
  if (!write_enable())
    return -EROFS;
  page_program_load(column, data, count);
  if (g.hung)
    return -ETIMEDOUT;                              /* never execute a half filled buffer */
  cmd_addr(C_EXECUTE, block << 6 | page);
  ready();
  chip_wait(T_PROGRAM);
  uint8_t status = feature_get(F_STATUS);
  cmd_done();
  return g.hung ? -ETIMEDOUT : (status & STATUS_P_FAIL) != 0;
}

static int block_erase(uint32_t block)
{
  if (block == 0 || block >= BLOCKS)
    return -EINVAL;                                 /* the table is never erased */
  if (!write_enable())
    return -EROFS;
  cmd_addr(C_ERASE, block << 6);
  ready();
  chip_wait(T_ERASE);
  uint8_t status = feature_get(F_STATUS);
  cmd_done();
  return g.hung ? -ETIMEDOUT : (status & STATUS_E_FAIL) != 0;
}

static void block_mark_bad(uint32_t block)
{
  static const uint8_t mark = 0;
  block_erase(block);
  page_program(block, 0, MARK_COLUMN, &mark, 1);
  page_program(block, 1, MARK_COLUMN, &mark, 1);
}

static uint8_t g_page[STORAGE_PAGE_SIZE] __attribute__((aligned(4)));

static bool blank(const uint8_t *data, uint32_t count)
{
  while (count && *data == 0xff)
    data++, count--;
  return !count;
}

static bool slot_blank(uint32_t slot)
{
  return page_read(0, 2 * slot, g_page) == PAGE_OK && blank(g_page, sizeof(g_page)) &&
         page_read(0, 2 * slot + 1, g_page) == PAGE_OK && blank(g_page, sizeof(g_page));
}

/* The next blank slot gets the new table and is read back. Stock would go on to erase block 0 after slot 31, and a
 * power cut there loses the table; 20 spares need at most 20 of the 32 slots, so here that case is an error. */
static int map_save(struct map *map)
{
  map->seq = g_map.seq + 1;
  map->crc = map_crc(map);
  for (uint32_t slot = g.slot + 1; slot < MAP_SLOTS && !g.hung; slot++)
    {
      if (!slot_blank(slot))
        continue;
      int first = page_program(0, 2 * slot, 0, map, STORAGE_PAGE_SIZE);
      int second = first ? first : page_program(0, 2 * slot + 1, 0, (uint8_t *)map + STORAGE_PAGE_SIZE,
                                                STORAGE_PAGE_SIZE);
      if (first < 0 || second < 0)
        return -EIO;
      if (second == 0 && page_read(0, 2 * slot, g_page) == PAGE_OK && !memcmp(g_page, map, sizeof(g_page)) &&
          page_read(0, 2 * slot + 1, g_page) == PAGE_OK &&
          !memcmp(g_page, (uint8_t *)map + STORAGE_PAGE_SIZE, sizeof(g_page)))
        {
          g.slot = (uint8_t)slot;
          g_map = *map;
          return 0;
        }
    }

  return g.hung ? -ETIMEDOUT : -ENOSPC;
}

/* Moves a logical block off `old`. With `copy` its pages come along, page `page` being replaced by `data`. Until the
 * new table is on flash the old block stays in force and untouched. (Stock erases the failing block at once and
 * loses what it held.) */
static int relocate(uint32_t logical, uint32_t old, bool copy, uint32_t page, const uint8_t *data)
{
  g_scratch = g_map;
  uint32_t spare = map_replace(&g_scratch, logical, old);
  while (spare != MAP_NO_BLOCK)
    {
      int failed = block_marked_bad(spare, true) ? 1 : block_erase(spare);
      for (uint32_t i = 0; copy && !failed && i < STORAGE_PAGES_PER_BLOCK; i++)
        {
          const uint8_t *from = data;
          if (!data || i != page)
            {
              failed = page_read(old, i, g_page);
              if (failed >= 0)
                failed = 0;                         /* a page beyond ECC moves as it is */
              from = g_page;
            }

          if (!failed && !blank(from, STORAGE_PAGE_SIZE))
            failed = page_program(spare, i, 0, from, STORAGE_PAGE_SIZE);
        }

      if (failed < 0 || g.hung)
        return -EIO;
      if (!failed)
        break;
      uint32_t next = map_replace(&g_scratch, logical, spare);
      block_mark_bad(spare);
      spare = next;
    }

  if (spare == MAP_NO_BLOCK)
    return -ENOSPC;

  int result = map_save(&g_scratch);
  if (result)
    return result;
  bit_set(g.checked, spare);
  block_mark_bad(old);
  g.remapped++;
  return g.hung ? -EIO : 0;
}

static int write_begin(enum storage_part part, uint32_t page, uint32_t count)
{
  if (part != STORAGE_DATA)
    {
      port_lock();
      return -EROFS;
    }

  if (!range_ok(part, page, count))
    {
      port_lock();
      return -EINVAL;
    }

  int result = begin();
  if (!result && (!g.writable || g.source != STORAGE_MAP_LOADED))
    result = -EROFS;
  return result;
}

/* The block behind a logical one, after its bad mark was looked at once since boot. */
static int usable(uint32_t logical, bool copy, uint32_t *block)
{
  *block = physical(logical);
  if (*block == MAP_NO_BLOCK)
    return -EIO;
  if (!bit_get(g.checked, *block))
    {
      bool bad = block_marked_bad(*block, false);
      if (g.hung)
        return -ETIMEDOUT;
      if (bad)
        {
          int result = relocate(logical, *block, copy, 0, NULL);
          if (result)
            return result;
          *block = physical(logical);
        }

      bit_set(g.checked, *block);
    }

  return 0;
}

int storage_program(enum storage_part part, uint32_t page, uint32_t count, const void *buffer)
{
  int result = write_begin(part, page, count);
  for (const uint8_t *from = buffer; !result && count--; page++, from += STORAGE_PAGE_SIZE)
    {
      uint32_t logical = g_parts[part].first + page / STORAGE_PAGES_PER_BLOCK;
      uint32_t index = page % STORAGE_PAGES_PER_BLOCK, block;
      result = usable(logical, true, &block);
      if (!result)
        result = page_program(block, index, 0, from, STORAGE_PAGE_SIZE);
      if (result > 0)
        result = relocate(logical, block, true, index, from);
    }

  port_unlock();
  return result;
}

int storage_erase(enum storage_part part, uint32_t erase)
{
  int result = write_begin(part, erase * STORAGE_PAGES_PER_BLOCK, STORAGE_PAGES_PER_BLOCK);
  if (!result)
    {
      uint32_t logical = g_parts[part].first + erase, block;
      result = usable(logical, false, &block);
      if (!result)
        result = block_erase(block);
      if (result > 0)
        result = relocate(logical, block, false, 0, NULL);
      if (!result)
        bit_clear(g.damaged, logical);
    }

  port_unlock();
  return result;
}

#endif /* BOOT_CODE(STORAGE_WRITES) */

static void forget_damage(enum storage_part part)
{
  port_lock();
  for (uint32_t i = 0; i < g_parts[part].count; i++)
    bit_clear(g.damaged, g_parts[part].first + i);
  port_unlock();
}

static int set_writable(bool on)
{
#if BOOT_CODE(STORAGE_WRITES)
  int result = begin();
  if (!result && on && (g.source != STORAGE_MAP_LOADED || !boot_may(STORAGE_WRITES)))
    result = -EROFS;
  if (!result && on != g.writable)
    {
      protect(!on);
      uint8_t state = feature_get(F_PROTECT) & PROTECT_MASK;
      g.writable = on;
      if (g.hung || state != (on ? 0 : PROTECT_ALL))
        {
          g.writable = false;
          result = -EIO;
        }
    }

  port_unlock();
  return result;
#else
  return on ? -EROFS : 0;
#endif
}

/* ---------------------------------------------------------------------------------- NuttX, littlefs --- */

#ifndef STORAGE_HOST

/* What the file systems on the owner's chip were made with. With other limits littlefs refuses to mount them. */
#if CONFIG_FS_LITTLEFS_NAME_MAX != 256 || CONFIG_FS_LITTLEFS_FILE_MAX != 2147483647 || CONFIG_FS_LITTLEFS_ATTR_MAX != 1022 || \
    CONFIG_FS_LITTLEFS_READ_SIZE_FACTOR != 4 || CONFIG_FS_LITTLEFS_PROGRAM_SIZE_FACTOR != 1 || CONFIG_FS_LITTLEFS_BLOCK_SIZE_FACTOR != 1 || \
    CONFIG_FS_LITTLEFS_CACHE_SIZE_FACTOR != 4
#  error "littlefs must be configured as in board/glasses/configs/rayneo/defconfig: see docs/hw/storage.md section 4"
#endif

struct part_mtd
{
  struct mtd_dev_s mtd;
  enum storage_part part;
};

static struct part_mtd g_mtd[STORAGE_PARTS];
static bool g_registered, g_mounted[STORAGE_PARTS], g_data_rw;

static ssize_t mtd_bread(struct mtd_dev_s *dev, off_t page, size_t count, uint8_t *buffer)
{
  int result = storage_read(((struct part_mtd *)dev)->part, (uint32_t)page, count, buffer);
  return result ? result : (ssize_t)count;
}

static ssize_t mtd_read(struct mtd_dev_s *dev, off_t offset, size_t count, uint8_t *buffer)
{
  if (offset % STORAGE_PAGE_SIZE || count % STORAGE_PAGE_SIZE)
    return -EINVAL;
  ssize_t result = mtd_bread(dev, offset / STORAGE_PAGE_SIZE, count / STORAGE_PAGE_SIZE, buffer);
  return result < 0 ? result : (ssize_t)count;
}

static ssize_t mtd_bwrite(struct mtd_dev_s *dev, off_t page, size_t count, const uint8_t *buffer)
{
#if BOOT_CODE(STORAGE_WRITES)
  int result = storage_program(((struct part_mtd *)dev)->part, (uint32_t)page, count, buffer);
  return result ? result : (ssize_t)count;
#else
  return -EROFS;
#endif
}

static int mtd_erase(struct mtd_dev_s *dev, off_t block, size_t count)
{
#if BOOT_CODE(STORAGE_WRITES)
  for (size_t i = 0; i < count; i++)
    {
      int result = storage_erase(((struct part_mtd *)dev)->part, (uint32_t)(block + i));
      if (result)
        return result;
    }

  return (int)count;
#else
  return -EROFS;
#endif
}

static int mtd_ioctl(struct mtd_dev_s *dev, int cmd, unsigned long arg)
{
  if (cmd == MTDIOC_GEOMETRY && arg)
    {
      struct mtd_geometry_s *geometry = (struct mtd_geometry_s *)arg;
      memset(geometry, 0, sizeof(*geometry));
      geometry->blocksize = STORAGE_PAGE_SIZE;
      geometry->erasesize = STORAGE_BLOCK_SIZE;
      geometry->neraseblocks = storage_part_blocks(((struct part_mtd *)dev)->part);
      strlcpy(geometry->model, "nand", sizeof(geometry->model));
      return 0;
    }

  return cmd == BIOC_FLUSH ? 0 : -ENOTTY;           /* every write is on the chip when it returns */
}

static void device_name(int part, char *name, size_t size)
{
  strlcpy(name, "/dev/", size);
  strlcat(name, g_parts[part].name, size);
}

static int mount_part(int part, bool writable)
{
  char device[32];
  device_name(part, device, sizeof(device));

  /* Without "ro" littlefs_bind takes an unknown option for "no option": mount, and never format. */
  int result = nx_mount(device, storage_part_path(part), "littlefs", 0, writable ? "noformat" : "ro");
  g_mounted[part] = !result;
  return result;
}

static int unmount_part(int part)
{
  if (!g_mounted[part])
    return 0;
  int result = nx_umount2(storage_part_path(part), 0);
  if (!result)
    g_mounted[part] = false;
  return result;
}

int storage_mount(void)
{
  int first = storage_init();
  if (first)
    return first;

  for (int part = 0; part < STORAGE_PARTS; part++)
    {
      int result = 0;
      if (!g_registered)
        {
          struct mtd_dev_s *mtd = &g_mtd[part].mtd;
          char device[32];
          g_mtd[part].part = part;
          mtd->erase = mtd_erase;
          mtd->bread = mtd_bread;
          mtd->bwrite = mtd_bwrite;
          mtd->read = mtd_read;
          mtd->ioctl = mtd_ioctl;
          mtd->name = g_parts[part].name;
          device_name(part, device, sizeof(device));
          result = register_mtddriver(device, mtd, 0444, NULL);
        }

      if (!result && !g_mounted[part])
        result = mount_part(part, false);
      if (result && !first)
        first = result;
    }

  g_registered = true;
  return first;
}

static int remount_data(bool writable)
{
  int result = unmount_part(STORAGE_DATA);
  if (result)
    return result;
  if (g_data_rw && !writable)
    result = set_writable(false);
  forget_damage(STORAGE_DATA);
  if (!result && writable)
    result = set_writable(true);
  g_data_rw = !result && writable;
  int mounted = mount_part(STORAGE_DATA, g_data_rw);
  return result ? result : mounted;
}

int storage_data_writable(bool on)
{
  return on && !boot_may(STORAGE_WRITES) ? -EROFS : remount_data(on);
}

int storage_data_check(void)
{
  struct storage_status status;
  int result = remount_data(g_data_rw);
  storage_get_status(&status);
  return result ? result : (int)status.uncorrectable[STORAGE_DATA];
}

#endif /* !STORAGE_HOST */
