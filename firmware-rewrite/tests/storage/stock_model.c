#include "../../bsp/storage_crc.h"
#include "stock_model.h"
#include "lfs_box.h"
#include "nand_sim.h"

#include <stdlib.h>
#include <string.h>

/* nand_map_* 0x10960e2c..0x109613e0, offsets instead of a structure on purpose */
static uint8_t map[4096];
static int slot;
static bool dirty;
static void *mounted[5];

static const uint16_t first_block[5] = { 1, 0xa1, 0xf1, 0x181, 0x1d1 }, part_blocks[5] = { 160, 80, 144, 80, 539 };
static const uint16_t map_offset[5] = { 0x128, 0x268, 0x308, 0x428, 0x4c8 };

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put16(uint8_t *p, uint32_t v) { uint16_t s = (uint16_t)v; memcpy(p, &s, 2); }

static uint32_t crc(const uint8_t *data)            /* calc_table_crc 0x10960e58; its table is compared with the image's by run.py */
{
  uint8_t copy[4096];
  memcpy(copy, data, sizeof(copy));
  memset(copy + 12, 0, 4);
  uint32_t sum = 0xffffffff;
  for (int i = 0; i < 4096; i++)
    sum = storage_crc_table[(sum ^ copy[i]) & 0xff] ^ sum >> 8;
  return ~sum;
}

static bool is_bad(uint32_t block)       /* nandflash_raw_block_is_bad 0x1058c418 */
{
  uint8_t a, b;
  if (sim_raw_read(block, 0, 2048, &a, 1) || sim_raw_read(block, 1, 2048, &b, 1))
    return true;
  return (a & b) != 0xff;
}

static void mark_bad(uint32_t block)     /* 0x1058c8d4 */
{
  uint8_t zero = 0;
  sim_raw_erase(block);
  sim_raw_program(block, 0, 2048, &zero, 1);
  sim_raw_program(block, 1, 2048, &zero, 1);
}

static bool load(void)
{
  uint8_t copy[4096];
  bool found = false;
  for (int i = 0; i < 32; i++)
    {
      if (sim_raw_read(0, i * 2, 0, copy, 2048) || sim_raw_read(0, i * 2 + 1, 0, copy + 2048, 2048))
        continue;
      if (get32(copy) != 0x4e414e44 || get32(copy + 4) != 2 || get32(copy + 16) != 0x400 || get32(copy + 20) != 5 ||
          get32(copy + 12) != crc(copy) || (found && get32(copy + 8) <= get32(map + 8)))
        continue;
      memcpy(map, copy, sizeof(map));
      slot = i;
      found = true;
    }

  return found;
}

static void save(void)
{
  int next = slot + 1;
  if (next > 31)
    {
      sim_raw_erase(0);
      next = 0;
    }

  put32(map + 8, get32(map + 8) + 1);
  put32(map + 12, crc(map));
  if (!sim_raw_program(0, next * 2, 0, map, 2048) && !sim_raw_program(0, next * 2 + 1, 0, map + 2048, 2048))
    {
      slot = next;
      dirty = false;
    }
}

static uint32_t replace_bad(int part, uint32_t index, uint32_t bad)
{
  int pool = part == 4;
  uint8_t *p = map + 0x98 + 8 * pool;
  map[0xa8 + bad / 8] |= 1u << bad % 8;
  for (uint32_t i = 0; i < get16(p + 2); i++)
    {
      uint32_t spare = get16(p) + i;
      bool used = map[0xa8 + spare / 8] >> spare % 8 & 1;
      for (int other = 0; other < 5 && !used; other++)
        for (uint32_t n = 0; (other == 4) == pool && n < part_blocks[other] && !used; n++)
          used = get16(map + map_offset[other] + 2 * n) == spare;
      if (used)
        continue;
      put16(map + map_offset[part] + 2 * index, spare);
      put16(p + 4, get16(p + 4) + 1u);
      dirty = true;
      return spare;
    }

  return 0xffff;
}

static void rebuild(void)
{
  static const char *const names[5] = { "nand_font", "nand_res_a", "nand_ota", "nand_res_b", "nand_data" };
  memset(map, 0xff, sizeof(map));
  memset(map + 8, 0, 8);
  put32(map, 0x4e414e44);
  put32(map + 4, 2);
  put32(map + 16, 0x400);
  put32(map + 20, 5);
  memset(map + 24, 0, 8);
  for (int i = 0; i < 5; i++)
    {
      uint8_t *entry = map + 0x20 + 0x18 * i;
      memset(entry, 0, 0x18);
      strncpy((char *)entry, names[i], 11);
      put16(entry + 12, first_block[i]);
      put16(entry + 14, part_blocks[i]);
      entry[16] = entry[17] = i == 4;
    }

  put32(map + 0x98, 0x000a03f6);
  put32(map + 0x9c, 0);
  put32(map + 0xa0, 0x000a03ec);
  put32(map + 0xa4, 0);
  memset(map + 0xa8, 0, 128);
  for (uint32_t block = 1; block < 1024; block++)
    if (is_bad(block))
      map[0xa8 + block / 8] |= 1u << block % 8;
  for (int part = 0; part < 5; part++)
    for (uint32_t i = 0; i < part_blocks[part]; i++)
      {
        uint32_t block = first_block[part] + i;
        if (map[0xa8 + block / 8] >> block % 8 & 1)
          replace_bad(part, i, block);
        else
          put16(map + map_offset[part] + 2 * i, block);
      }

  slot = -1;
  save();
}

static int io_read(void *ctx, uint32_t page, uint32_t count, void *to)      /* bes_nand_bread 0x108c6694 */
{
  int part = (int)(intptr_t)ctx;
  for (; count--; page++, to = (uint8_t *)to + 2048)
    if (sim_raw_read(get16(map + map_offset[part] + page / 64 * 2), page % 64, 0, to, 2048))
      return -74;
  return 0;
}

static int io_program(void *ctx, uint32_t page, uint32_t count, const void *from)   /* 0x108c651c */
{
  int part = (int)(intptr_t)ctx;
  for (; count--; page++, from = (const uint8_t *)from + 2048)
    {
      uint32_t block;
      while (block = get16(map + map_offset[part] + page / 64 * 2), is_bad(block))
        {
          uint32_t spare = replace_bad(part, page / 64, block);
          save();
          if (spare == 0xffff)
            return -74;
        }

      if (sim_raw_program(block, page % 64, 0, from, 2048))
        {
          mark_bad(block);
          return -74;
        }
    }

  return 0;
}

static int io_erase(void *ctx, uint32_t block)      /* 0x108c6838 */
{
  int part = (int)(intptr_t)ctx;
  return sim_raw_erase(get16(map + map_offset[part] + block * 2)) ? -74 : 0;
}

struct stock_boot stock_boot(void)       /* nand_map_system_init 0x108f69e8, nandflash_mount_all_partitions 0x108f7b5c */
{
  struct stock_boot boot = { 0 };
  if (!load())
    {
      boot.map_rebuilt = true;
      rebuild();
    }

  for (int part = 0; part < 5; part++)
    {
      struct box_io io = { io_read, io_program, io_erase, (void *)(intptr_t)part, part_blocks[part] };
      int error;
      mounted[part] = lfs_box_old()->mount(&io, &error);
      if (!mounted[part])
        {
          boot.formatted |= 1 << part;
          lfs_box_old()->format(&io);
          mounted[part] = lfs_box_old()->mount(&io, &error);
        }
    }

  return boot;
}

void stock_shutdown(void)
{
  for (int part = 0; part < 5; part++)
    if (mounted[part])
      lfs_box_old()->unmount(mounted[part]);
  memset(mounted, 0, sizeof(mounted));
}

void *stock_fs(int part) { return mounted[part]; }
uint32_t stock_map_slot(void) { return (uint32_t)slot; }
const uint8_t *stock_map(void) { return map; }
