/*
 * Flash controller 2 and the SPI NAND, register by register, as strict as the study allows:
 *  - no answer before clocks, resets, pads and the NAND select are set;
 *  - a command while the last one runs, a full TX FIFO, an empty RX FIFO, a starved program load are violations;
 *  - the chip is busy for realistic times and takes only "get feature" and "reset" meanwhile;
 *  - after power-on all blocks are protected, quad I/O is off, ECC is on;
 *  - pages are programmed once and in ascending order, an erase needs a write enable;
 *  - wrong sample delays return wrong bytes;
 *  - program and erase can fail, blocks can be bad from the factory, power can go at any program or erase.
 */
#include "nand_sim.h"
#include "storage_port.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCKS 1024u
#define PAGES (BLOCKS * 64u)
#define PAGE 2048u
#define SPARE 128u
#define FULL (PAGE + SPARE)

uint32_t sim_clock_bits, sim_unlocks;
struct sim_config sim_config = { .tx_depth = 16, .delay_first = 4, .delay_last = 6 };
uint32_t sim_violations, sim_programs, sim_erases, sim_loads, sim_cut_at;
uint16_t sim_touched[BLOCKS];
char sim_first_violation[160];
uint64_t sim_ns;
int sim_cut_kind;
jmp_buf sim_cut_jump;

static struct page { uint8_t *data, state; } pages[PAGES];
static int8_t last_page[BLOCKS];                    /* highest programmed page since the erase */
static int8_t fail_from[BLOCKS];                    /* page from which programs fail, -1 = none */
static bool fail_erase[BLOCKS];
static uint32_t noise = 1;

static struct
{
  uint32_t mode, timing, dma, rdcmd, io, addr_bytes;
  uint64_t busy_until;
  bool stuck;
  uint8_t tx[64][4], tx_width[64];
  int tx_used;
  uint8_t rx[8];
  int rx_used;
  uint64_t rx_at;
  /* a running program load */
  uint32_t load_left, load_column;
  uint64_t load_next;
  /* clocks */
  bool gate_core, gate_bus, reset_core, reset_bus, fast;
  uint32_t select;                       /* bits of the source selection */
} c;

static struct
{
  uint8_t cache[FULL];
  uint8_t protect, config, status, detail;
  bool write_enable, asleep;
  uint64_t ready_at;
} chip;

static struct { uint32_t address, value; } words[256];
static int word_count;

static uint32_t rnd(void)
{
  noise ^= noise << 13;
  noise ^= noise >> 17;
  return noise ^= noise << 5;
}

static void violation(const char *what)
{
  if (!sim_violations++)
    snprintf(sim_first_violation, sizeof(sim_first_violation), "%s (at %.3f ms)", what, sim_ns / 1e6);
}

uint32_t sim_peek(uint32_t address)
{
  for (int i = 0; i < word_count; i++)
    if (words[i].address == address)
      return words[i].value;
  return address >= 0x30000000 && address < 0x31000000 ? 0xffffffffu : 0;
}

void sim_poke(uint32_t address, uint32_t value)
{
  for (int i = 0; i < word_count; i++)
    if (words[i].address == address)
      {
        words[i].value = value;
        return;
      }

  if (word_count == 256)
    abort();
  words[word_count].address = address;
  words[word_count++].value = value;
}

/* ---------------------------------------------------------------------------------------------- array --- */

void sim_blank(void)
{
  for (uint32_t i = 0; i < PAGES; i++)
    {
      free(pages[i].data);
      pages[i].data = NULL;
      pages[i].state = SIM_BLANK;
    }

  memset(last_page, -1, sizeof(last_page));
  memset(fail_from, -1, sizeof(fail_from));
  memset(fail_erase, 0, sizeof(fail_erase));
}

static uint8_t *page_data(struct page *page)
{
  if (!page->data)
    {
      page->data = malloc(FULL);
      memset(page->data, 0xff, FULL);
    }

  return page->data;
}

void sim_fail_program(uint32_t block, int from_page) { fail_from[block] = (int8_t)from_page; }
void sim_fail_erase(uint32_t block, bool fail) { fail_erase[block] = fail; }
int sim_page_state(uint32_t block, uint32_t page) { return pages[block * 64 + page].state; }

void sim_factory_bad(uint32_t block)
{
  page_data(&pages[block * 64])[PAGE] = 0;
  pages[block * 64].state = SIM_OK;
  fail_erase[block] = true;
  fail_from[block] = 0;
}

void sim_age_page(uint32_t block, uint32_t page, int state)
{
  struct page *p = &pages[block * 64 + page];
  if (state == SIM_TORN)
    for (int i = 0; i < 200; i++)
      page_data(p)[rnd() % PAGE] ^= 1u << rnd() % 8;
  p->state = (uint8_t)state;
}

uint32_t sim_find_block(uint32_t first, uint32_t page, const void *data)
{
  for (uint32_t block = first; block < 1024; block++)
    if (pages[block * 64 + page].state != SIM_BLANK && !memcmp(page_data(&pages[block * 64 + page]), data, 2048))
      return block;
  return 0;
}

static bool powered_off(void) { return sim_cut_at && !--sim_cut_at; }

static bool reads_blank(const uint8_t *data)
{
  uint32_t i = 0;
  while (i < FULL && data[i] == 0xff)
    i++;
  return i == FULL;
}

static int array_program(uint32_t row, const uint8_t *cache)
{
  uint32_t block = row / 64, page = row % 64;
  struct page *p = &pages[row];
  bool worn = fail_from[block] >= 0 && (int)page >= fail_from[block];

  sim_programs++;
  sim_touched[block]++;
  if (!worn && fail_from[block] < 0)
    {
      if (p->state != SIM_BLANK)
        violation("program of a page that is not erased");
      if ((int)page <= last_page[block])
        violation("pages of a block not programmed in ascending order");
    }

  bool cut = powered_off();
  if (cut && sim_cut_kind == CUT_BEFORE)
    longjmp(sim_cut_jump, 1);
  uint8_t *data = page_data(p);
  for (uint32_t i = 0; i < FULL; i++)
    {
      uint8_t done = 0xff;
      if (cut && sim_cut_kind == CUT_TORN)
        done = (uint8_t)rnd();
      if (cut && sim_cut_kind == CUT_WEAK)
        done = rnd() % 400 ? 0 : 1u << rnd() % 8;   /* only a few cells have moved yet */
      data[i] &= (uint8_t)(cache[i] | ~done);
    }

  p->state = worn || (cut && sim_cut_kind == CUT_TORN) ? SIM_TORN :
             cut && sim_cut_kind == CUT_WEAK ? SIM_CORRECTED : SIM_OK;
  if (p->state == SIM_CORRECTED && reads_blank(data))
    p->state = SIM_BLANK;                           /* no cell has moved far enough to be seen */
  if (p->state != SIM_BLANK && (int)page > last_page[block])
    last_page[block] = (int8_t)page;
  if (cut)
    longjmp(sim_cut_jump, 1);
  return worn;
}

static int array_erase(uint32_t block)
{
  sim_erases++;
  sim_touched[block]++;
  bool cut = powered_off();
  if (cut && sim_cut_kind == CUT_BEFORE)
    longjmp(sim_cut_jump, 1);
  if (fail_erase[block])
    {
      if (cut)
        longjmp(sim_cut_jump, 1);
      return 1;
    }

  for (uint32_t i = block * 64; i < block * 64 + 64; i++)
    if (cut && sim_cut_kind != CUT_AFTER)
      {
        if (pages[i].state != SIM_BLANK)
          {
            if (sim_cut_kind == CUT_TORN || i % 2)
              sim_age_page(block, i % 64, SIM_TORN);
          }
      }
    else
      {
        free(pages[i].data);
        pages[i].data = NULL;
        pages[i].state = SIM_BLANK;
      }

  last_page[block] = -1;
  if (cut)
    longjmp(sim_cut_jump, 1);
  return 0;
}

int sim_raw_read(uint32_t block, uint32_t page, uint32_t column, void *to, uint32_t size)
{
  struct page *p = &pages[block * 64 + page];
  if (p->data)
    memcpy(to, p->data + column, size);
  else
    memset(to, 0xff, size);
  return p->state == SIM_TORN;
}

int sim_raw_program(uint32_t block, uint32_t page, uint32_t column, const void *from, uint32_t size)
{
  uint8_t cache[FULL];
  memset(cache, 0xff, sizeof(cache));
  memcpy(cache + column, from, size);
  return array_program(block * 64 + page, cache);
}

int sim_raw_erase(uint32_t block) { return array_erase(block); }

bool sim_load(const char *path)
{
  FILE *f = fopen(path, "rb");
  uint32_t count = 0, index;
  uint8_t data[FULL];
  if (!f || fread(&count, 4, 1, f) != 1)
    return f && (fclose(f), false);
  sim_blank();
  for (uint32_t i = 0; i < count; i++)
    {
      if (fread(&index, 4, 1, f) != 1 || index >= PAGES || fread(data, FULL, 1, f) != 1)
        return fclose(f), false;
      memcpy(page_data(&pages[index]), data, FULL);
      pages[index].state = SIM_OK;
      bool blank = true;
      for (uint32_t n = 0; blank && n < FULL; n++)
        blank = data[n] == 0xff;
      if (blank)
        pages[index].state = SIM_BLANK;
      else if ((int)(index % 64) > last_page[index / 64])
        last_page[index / 64] = (int8_t)(index % 64);
    }

  fclose(f);
  return true;
}

bool sim_save(const char *path)
{
  uint32_t count = 0;
  for (uint32_t i = 0; i < PAGES; i++)
    count += pages[i].state != SIM_BLANK;
  FILE *f = fopen(path, "wb");
  if (!f)
    return false;
  bool ok = fwrite(&count, 4, 1, f) == 1;
  for (uint32_t i = 0; ok && i < PAGES; i++)
    if (pages[i].state != SIM_BLANK)
      ok = fwrite(&i, 4, 1, f) == 1 && fwrite(pages[i].data, FULL, 1, f) == 1;
  return !fclose(f) && ok;
}

uint64_t sim_digest(uint32_t first_block, uint32_t blocks)
{
  uint64_t hash = 14695981039346656037u;
  for (uint32_t i = first_block * 64; i < (first_block + blocks) * 64; i++)
    for (uint32_t n = 0; pages[i].state != SIM_BLANK && n < FULL; n += 8)
      {
        uint64_t word;
        memcpy(&word, pages[i].data + n, 8);
        hash = (hash ^ word ^ ((uint64_t)i << 32) ^ n) * 1099511628211u;
      }

  return hash;
}

/* ----------------------------------------------------------------------------------------------- chip --- */

static bool chip_busy(void) { return sim_ns < chip.ready_at; }

static void chip_power_on(bool asleep)
{
  memset(&chip, 0, sizeof(chip));
  chip.protect = 0x38;
  chip.config = 0x10;
  chip.asleep = asleep;
}

void sim_power_on(void)
{
  memset(&c, 0, sizeof(c));
  c.timing = 0x00010000;
  chip_power_on(sim_config.starts_asleep);
  sim_cut_at = 0;
}

static double bit_ns(void)
{
  double mhz = c.fast ? 104.0 : 24.0;
  uint32_t div = (c.timing >> 16) & 0xff;
  return 1000.0 / (mhz / (div ? div : 1));
}

static bool delay_good(void)
{
  uint32_t delay = (c.timing >> 12) & 0xf;
  return c.fast ? delay >= sim_config.delay_first && delay <= sim_config.delay_last : delay >= 2 && delay <= 9;
}

static uint8_t *feature(uint8_t reg)
{
  static uint8_t nothing;
  return reg == 0xa0 ? &chip.protect : reg == 0xb0 ? &chip.config : reg == 0xc0 ? &chip.status :
         reg == 0xf0 ? &chip.detail : &nothing;
}

/* --------------------------------------------------------------------------------------- controller --- */

static void advance(void)
{
  while (c.load_left && sim_ns >= c.load_next)
    {
      if (!c.tx_used)
        {
          if (sim_ns > c.load_next + 10000)
            {
              violation("program load starved for more than 10 us");
              c.load_next = sim_ns;
            }

          c.busy_until = sim_ns + 100;
          return;
        }

      uint32_t width = c.tx_width[0];
      for (uint32_t i = 0; i < width && c.load_left; i++, c.load_left--)
        if (c.load_column < FULL)
          chip.cache[c.load_column++] = c.tx[0][i];
      memmove(c.tx, c.tx + 1, sizeof(c.tx) - sizeof(c.tx[0]));
      memmove(c.tx_width, c.tx_width + 1, sizeof(c.tx_width) - 1);
      c.tx_used--;
      c.load_next += (uint64_t)(width * 2 * bit_ns());
      c.busy_until = c.load_next;
    }
}

static void tick(uint64_t ns)
{
  sim_ns += ns;
  advance();
}

static bool running(void) { return c.stuck || c.load_left || sim_ns < c.busy_until; }

static bool clocked(void)
{
  return c.gate_core && c.gate_bus && c.reset_core && c.reset_bus && (sim_peek(0x40080154) & 0x800000) &&
         (sim_peek(0x40086008) & 0xffffff) == 0x777777 && !(sim_peek(0x40086064) & 0x3f00) &&
         !(sim_peek(0x4008606c) & 0x3f00);
}

static void command(uint32_t value)
{
  uint8_t op = (uint8_t)value, in[4] = { 0 };
  uint32_t size = (c.mode >> 12) & 0x1fff, row = value >> 8;
  bool ext = c.mode & 1;

  if (!(c.dma & 1))
    violation("command without NAND select");
  if (c.dma & 6)
    violation("DMA left on");
  if (running())
    {
      violation("command while the controller is busy");
      return;
    }

  if (c.fast && sim_config.no_pll)
    {
      c.stuck = true;
      return;
    }

  c.busy_until = sim_ns + (uint64_t)(8 * bit_ns());
  if (ext)
    {
      if (size > 2 || c.tx_used != (int)size)
        violation("command bytes and TX FIFO do not match");
      for (int i = 0; i < c.tx_used && i < 4; i++)
        in[i] = c.tx[i][0];
      c.tx_used = 0;
      c.busy_until += (uint64_t)(size * 8 * bit_ns());
    }
  else
    c.busy_until += (uint64_t)(24 * bit_ns());

  bool deaf = sim_config.dead || (chip.asleep && op != 0xab);
  if (!deaf && chip_busy() && op != 0x0f && op != 0xff)
    {
      violation("command while the chip is busy");
      return;
    }

  if (ext && (value & 0x100))
    {
      int count = (int)((value >> 13) & 0x1fff);
      if (c.rx_used)
        violation("RX FIFO not empty before a receive");
      static const uint8_t id[3] = { 0xc8, 0x81, 0xc8 };
      for (int i = 0; i < count && i < 8; i++)
        {
          uint8_t byte = 0xff;
          if (!deaf && op == 0x9f)
            byte = id[i % 3];
          else if (!deaf && op == 0x0f)
            byte = (uint8_t)(*feature(in[0]) | (in[0] == 0xc0 && chip_busy()));
          else if (op != 0x9f && op != 0x0f)
            violation("unknown receive command");
          c.rx[i] = delay_good() ? byte : (uint8_t)(byte ^ rnd() ^ 0x10);
        }

      c.rx_used = count;
      c.busy_until += (uint64_t)(count * 8 * bit_ns());
      c.rx_at = c.busy_until;
      return;
    }

  if (deaf)
    return;
  switch (op)
    {
      case 0xff:
        chip_power_on(false);
        chip.ready_at = sim_ns + 300000;
        break;

      case 0x1f:
        if (!ext || size != 2)
          violation("set feature without two bytes");
        sim_unlocks += in[0] == 0xa0 && (in[1] & 0x38) != 0x38;
        if (in[0] == 0xa0 || in[0] == 0xb0)
          *feature(in[0]) = in[1];
        break;

      case 0x06: chip.write_enable = true; break;
      case 0xb9: chip.asleep = true; break;

      case 0xab:
        chip.asleep = false;
        chip.ready_at = sim_ns + 20000;
        break;

      case 0x13:
        sim_loads++;
        if (ext || row >= PAGES)
          violation("page read outside the chip");
        else
          {
            int torn = sim_raw_read(row / 64, row % 64, 0, chip.cache, FULL);
            chip.status = (uint8_t)((chip.status & ~0x30) | (torn ? 0x20 : pages[row].state == SIM_CORRECTED ? 0x10 : 0));
            chip.ready_at = sim_ns + 60000;
          }
        break;

      case 0x32:
        if (!(chip.config & 1))
          violation("quad load without quad enable");
        memset(chip.cache, 0xff, sizeof(chip.cache));
        c.load_left = size;
        c.load_column = row;
        c.load_next = c.busy_until;
        break;

      case 0x10:
      case 0xd8:
        chip.status &= (uint8_t)~0x0c;
        if (!chip.write_enable || row >= PAGES || (chip.protect & 0x38))
          {
            violation(!chip.write_enable ? "program or erase without write enable" : "program or erase of a protected block");
            chip.status |= op == 0x10 ? 8 : 4;
            break;
          }

        chip.write_enable = false;
        if (op == 0x10)
          chip.status |= array_program(row, chip.cache) ? 8 : 0;
        else if (row % 64)
          violation("erase address inside a block");
        else
          chip.status |= array_erase(row / 64) ? 4 : 0;
        chip.ready_at = sim_ns + (op == 0x10 ? 350000 : 3000000);
        break;

      default:
        violation("unknown command");
    }
}

uint32_t port_rd32(uint32_t address)
{
  tick(40);
  if (address >= 0x40198000 && address < 0x40199000)
    {
      if (!clocked())
        {
          violation("controller read without clock, reset or pads");
          return 0;
        }

      switch (address - 0x40198000)
        {
          case 0x04: return c.mode;
          case 0x0c:
            {
              int rx = sim_ns >= c.rx_at ? c.rx_used : 0, room = sim_config.tx_depth - c.tx_used;
              return (uint32_t)running() | (rx ? 0 : 8) | (uint32_t)(rx << 4) | (uint32_t)((room > 31 ? 31 : room) << 9);
            }

          case 0x10:
            if (!c.rx_used || sim_ns < c.rx_at)
              {
                violation("read of an empty RX FIFO");
                return 0;
              }

            uint8_t byte = c.rx[0];
            memmove(c.rx, c.rx + 1, sizeof(c.rx) - 1);
            c.rx_used--;
            return byte;

          case 0x14: return c.timing;
          case 0x1c: return c.dma;
          case 0x20: return c.rdcmd;
          case 0x34: return c.io;
          default:
            violation("read of a controller register the study does not know");
            return 0;
        }
    }

  if (address == 0x40000014)
    return (uint32_t)c.gate_core << 21;
  if (address >= 0x40000000 && address < 0x40001000)
    return 0;
  return sim_peek(address);
}

void port_wr32(uint32_t address, uint32_t value)
{
  tick(40);
  if (address >= 0x40198000 && address < 0x40199000)
    {
      if (!clocked())
        {
          violation("controller write without clock, reset or pads");
          return;
        }

      uint32_t reg = address - 0x40198000;
      if (running() && (reg == 0x14 || reg == 0x18 || reg == 0x04))
        violation("controller set up while it is busy");
      switch (reg)
        {
          case 0x00: command(value); break;
          case 0x04: c.mode = value; break;
          case 0x08:
            if (c.tx_used >= sim_config.tx_depth)
              {
                violation("write to a full TX FIFO");
                break;
              }

            violation("word in the TX FIFO without DMA: unknown on silicon, one byte in the emulator");
            break;

          case 0x14: c.timing = value; break;
          case 0x18:
            if (value & 1)
              c.rx_used = 0;
            if (value & 2)
              c.tx_used = 0;
            break;

          case 0x1c: c.dma = value; break;
          case 0x20: c.rdcmd = value; break;
          case 0x34: c.io = value; break;
          case 0x44: c.addr_bytes = value; break;
          default: violation("write to a controller register the study does not know");
        }

      return;
    }

  switch (address)
    {
      case 0x40000000: c.gate_bus |= value >> 29 & 1; return;
      case 0x40000004: c.gate_bus &= !(value >> 29 & 1); return;
      case 0x40000010: c.gate_core |= value >> 21 & 1; return;
      case 0x40000014: c.gate_core &= !(value >> 21 & 1); return;
      case 0x40000034: c.reset_bus &= !(value >> 29 & 1); return;
      case 0x40000044:
        if (value >> 21 & 1)
          {
            bool bus = c.reset_bus, core = c.gate_core, gate = c.gate_bus, fast = c.fast;
            uint32_t select = c.select;
            memset(&c, 0, sizeof(c));
            c.timing = 0x00010000;
            c.reset_bus = bus;
            c.gate_core = core;
            c.gate_bus = gate;
            c.fast = fast;
            c.select = select;
          }
        return;
      case 0x40000038: c.reset_bus |= value >> 29 & 1; return;
      case 0x40000048: c.reset_core |= value >> 21 & 1; return;
      case 0x40000060: case 0x40000064:             /* source selection: set and clear */
        if (value & ~0x08f80000u)
          violation("clock selection of something else");
        c.select = address & 4 ? c.select & ~value : c.select | value;
        sim_clock_bits |= address & 4 ? 0 : value;
        c.fast = c.select != 0;
        return;
      case 0x40080154: case 0x40086008: case 0x40086064: case 0x4008606c: case 0x40080038: case 0x20100400:
        sim_poke(address, value);
        return;
      default: violation("write to an address outside the study");
    }
}

void port_wr8(uint32_t address, uint8_t value)
{
  tick(40);
  if (address != 0x40198008 || !clocked())
    violation("byte write outside the TX FIFO");
  else if (c.tx_used >= sim_config.tx_depth)
    violation("write to a full TX FIFO");
  else
    {
      c.tx[c.tx_used][0] = value;
      c.tx_width[c.tx_used++] = 1;
    }
}

void port_window(void *to, uint32_t column, uint32_t size)
{
  static uint32_t reads;
  if (!clocked() || running() || chip_busy() || (c.mode & 1) || ((c.rdcmd >> 16) & 0xff) != 0x6b ||
      c.addr_bytes != 4 || !(chip.config & 1) || !(c.dma & 1) || column + size > FULL)
    violation("window read in the wrong state");
  memcpy(to, chip.cache + column, size);
  if (!delay_good())
    for (uint32_t i = 0; i < size; i++)
      ((uint8_t *)to)[i] ^= (uint8_t)rnd();
  if (c.fast && sim_config.flip_fast_quad && !(++reads % sim_config.flip_fast_quad))
    ((uint8_t *)to)[rnd() % size] ^= 4;
  tick((uint64_t)((32 + size * 2) * bit_ns()));
}

void port_udelay(uint32_t us) { tick(us * 1000ull); }
uint32_t port_ms(void) { return (uint32_t)(sim_ns / 1000000); }

static int locked;
void port_lock(void) { if (locked++) violation("lock taken twice"); }
void port_unlock(void) { if (--locked) violation("lock released twice"); }
void sim_unlock(void) { locked = 0; }
