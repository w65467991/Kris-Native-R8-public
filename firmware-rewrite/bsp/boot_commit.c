/* The validation block in NOR: what tells the second stage whether this firmware may stay. Its users:
   - boot_guard(), in every image that cannot confirm itself: started without being on trial, it asks for the old firmware.
   - boot_enter_installer(): when that led nowhere, the same image takes its request back, so that the recovery installs a package.
     These two are the only NOR writes of such an image: one block, one value each, behind one check each.
   - boot_confirm() with BOOT_ALLOW_CONFIRM: stay() in nuttx/rayneo_main.c calls it when the next package can get in.
   - boot_request_rollback() with BOOT_ALLOW_RECOVERY. Nothing calls it yet.

   boot_confirm() is final. After it the second stage starts this image for ever, however broken it is, and only code
   of this image leads out: boot_request_rollback() and the next package. */
#include "boot.h"
#include "boot_private.h"

#include <errno.h>

/* ---- NOR, from ITCM ----------------------------------------------------------------------------------- */

/* Two chips side by side (FLASH_DUAL_CHIP=1): smallest erase 8 KB, page 512 bytes, the same command goes to both, data is
   split between them. NOR answers no read while this runs, so code, literals and data are in RAM and interrupts are off.
   Order: hal_norflash_erase_int 0x10095c, hal_norflash_write_int 0x100a84, norflash_erase 0x102e70, norflash_write
   0x102f84, norflash_pre_operation_suspend 0x102328 and ..._post_ 0x1023b4. */
#define ITCM __attribute__((section(".itcm"), noinline, long_call, optimize("no-jump-tables", "no-tree-loop-distribute-patterns")))
#define INLINE static inline __attribute__((always_inline))
#define NOR          0x40190000u
#define   COMMAND    0x00
#define   MODE       0x04               /* 0 extended command, 4..11 continuous read byte, 12..24 size, 25 continuous read */
#define   TX         0x08
#define   STATUS     0x0c               /* 0 busy, 4..8 received, 9..13 room to send */
#define   RX         0x10
#define   CLEAR      0x18               /* 1 receive FIFO, 2 transmit FIFO */
#define   HIGH_ADDRESS 0x30
#define   BUS        0x34               /* 8: hold reads through the memory window */
#define   CHIPS      0x204              /* 19 two chips, 21 send the same to both */
#define PAGE         512u
#define FLAG_OFFSET  0x188000u          /* the only address there is in this file */
#define SECTOR       0x2000u
#define POLLS        4000000u           /* more than 10 ms at any clock: the controller is dead */

static uint32_t wanted[SECTOR / 4];     /* what the block shall be */
static uint32_t sector[SECTOR / 4];     /* what goes to the chips */

#define SIZE(n) ((uint32_t)(n) << 12)
#define SIZE_MASK SIZE(0x1fff)

/* A controller that stops answering leaves no code in NOR to return to. The reset is in ITCM for that. */
INLINE void nor_until(uint32_t mask, uint32_t minimum, bool busy)
{
  for (uint32_t polls = POLLS; busy ? REG(NOR + STATUS) & 1 : (REG(NOR + STATUS) & mask) < minimum;)
    if (!polls--) boot_reset_chip_itcm();
}
INLINE void nor_wait(void) { nor_until(0, 0, true); }

INLINE void nor_command(uint32_t command, uint32_t address)
{
  nor_wait();
  REG(NOR + MODE) &= ~1u;
  REG(NOR + COMMAND) = command | address << 8;
}

/* Write in progress on either chip. The two answers arrive interleaved by nibbles: bits 0 and 4 of the second byte. */
INLINE bool nor_finish(uint32_t limit_us)
{
  uint32_t start = REG(CMU_BASE + CMU_FAST_LOW), status;
  nor_wait();
  /* The stock waits 400 us after an erase and 450 us after a page only for maker 0x85 (norflash_erase 0x102EEC, norflash_write 0x102FF8).
     These glasses have C8 63 17 (firmware 108 read it), entry 6 of its table 0x20100B60, which it polls at once: here the wait costs only time. */
  for (uint32_t polls = POLLS; REG(CMU_BASE + CMU_FAST_LOW) - start < 450 * 6 && polls; polls--) {}
  do
    {
      nor_wait();
      REG(NOR + CLEAR) = 3;
      nor_wait();
      REG(NOR + MODE) = (REG(NOR + MODE) & ~SIZE_MASK) | 1;
      REG(NOR + COMMAND) = 0x05 | 0x100 | 2u << 13;
      nor_until(31u << 4, 2u << 4, false);
      (void)REG(NOR + RX);
      status = REG(NOR + RX);
      if (!(status & 0x11)) break;
    }
  while (REG(CMU_BASE + CMU_FAST_LOW) - start < limit_us * 6);
  nor_wait();
  REG(NOR + MODE) &= ~1u;
  return !(status & 0x11);
}

/* Puts `sector` on the chips: erases first if told so, then programs the pages named by a bit, the one with the state first. */
ITCM static bool nor_rewrite(bool erase, uint32_t pages)
{
  uint32_t bus = REG(NOR + BUS), mode, chips;
  bool good = true;
  REG(NOR + BUS) = bus | 0x100;
  nor_wait();
  mode = REG(NOR + MODE);
  chips = REG(NOR + CHIPS);
  REG(NOR + CHIPS) = chips | 1u << 21;
  if (mode & 1u << 25)                                          /* leave continuous read: one read with another mode byte */
    {
      REG(NOR + MODE) &= ~(1u << 25);
      nor_wait();
      REG(NOR + MODE) &= ~0xff0u;
      nor_wait();
      REG(NOR + CLEAR) = 1;
      nor_wait();
      REG(NOR + MODE) = (REG(NOR + MODE) & ~SIZE_MASK) | SIZE(4);
      nor_command(0xeb, 0);
      nor_wait();
      REG(NOR + CLEAR) = 1;
      nor_wait();
    }

  if (erase)
    {
      nor_command(0x06, 0);
      REG(NOR + HIGH_ADDRESS) = 0;
      nor_command(0x20, FLAG_OFFSET);
      good = nor_finish(2000000);
    }

  REG(NOR + CHIPS) = chips & ~(1u << 21);
  for (uint32_t page = 0; good && page < SECTOR / PAGE; page++)
    {
      const volatile uint8_t *data = (const volatile uint8_t *)sector + page * PAGE;
      uint32_t sent = 0;
      if (!(pages >> page & 1)) continue;
      nor_wait();
      REG(NOR + CLEAR) = 2;
      nor_wait();
      REG(NOR + MODE) = (REG(NOR + MODE) & ~SIZE_MASK) | SIZE(PAGE);
      for (uint32_t room = REG(NOR + STATUS) >> 9 & 31; room && sent < PAGE; room--)
        *(volatile uint8_t *)(NOR + TX) = data[sent++];
      nor_command(0x06, 0);
      REG(NOR + HIGH_ADDRESS) = 0;
      nor_command(0x02, FLAG_OFFSET + page * PAGE);
      while (sent < PAGE)
        {
          nor_until(31u << 9, 1u << 9, false);
          *(volatile uint8_t *)(NOR + TX) = data[sent++];
        }
      good = nor_finish(100000);
    }

  nor_wait();
  REG(NOR + CHIPS) = chips;
  REG(NOR + MODE) = mode & ~1u;
  nor_wait();
  REG(NOR + BUS) = bus;
  return good;
}

/* ---- validation block --------------------------------------------------------------------------------- */

static int nor_ready(void)
{
  if (REG(AP_FLASH) != 0xbe57ec1cu) return -ENXIO;              /* the installer's mark on our own image: does the window read at all? */
  if (!(REG(NOR + CHIPS) & 1u << 19)) return -ENODEV;           /* one chip: not the board this was written for */
  return 0;
}

static void nor_write(bool erase, uint32_t pages)
{
  uint32_t irq;
  __asm__ volatile("mrs %0, primask\n\tcpsid i\n\tdsb sy" : "=r"(irq)::"memory");
  boot_nor_open(true);
  nor_rewrite(erase, pages);
  boot_nor_open(false);
  __asm__ volatile("dsb sy\n\tisb sy\n\tmsr primask, %0" :: "r"(irq) : "memory");
}

/* Magic and state in one go; the stock's ota_flag_write_word 0x1019652c does it in two. Everything else in the 8 KB is kept: the
   recovery's slot words live there. Where only ones have to become zeros (a blank or idle block) nothing is erased, so a power
   cut cannot lose what is there, and what is right already is sent as ones. If that does not read back, once more with an erase. A sector that
   does not read the same three times was cut off in an erase: every bit as most of the readings say, and an erase first. `rounds` and
   `starts` are our own words in the same page. */
static int flag_set(uint32_t state, uint32_t rounds, uint32_t starts)
{
  bool unsure = false;
  int error = nor_ready();
  if (error) return error;
  for (unsigned i = 0; i < SECTOR / 4; i++) wanted[i] = REG(OTA_FLAG + 4 * i);
  for (unsigned i = 0; i < SECTOR / 4; i++) sector[i] = REG(OTA_FLAG + 4 * i);
  for (unsigned i = 0; i < SECTOR / 4; i++)
    {
      uint32_t one = wanted[i], two = sector[i], three = REG(OTA_FLAG + 4 * i);
      if (one != two || two != three) unsure = true;
      wanted[i] = (one & two) | (two & three) | (one & three);
    }
  wanted[FLAG_MAGIC / 4] = FLAG_OTAV;
  wanted[FLAG_STATE / 4] = state;
  wanted[FLAG_ROUNDS / 4] = rounds;
  wanted[FLAG_STARTS / 4] = starts;

  for (int round = 0;; round++)
    {
      uint32_t changed = 0, filled = 0;
      bool erase = round == 1 || (round == 0 && unsure);
      for (unsigned i = 0; i < SECTOR / 4; i++)
        {
          uint32_t have = REG(OTA_FLAG + 4 * i), bit = 1u << i / (PAGE / 4);
          sector[i] = have == wanted[i] ? 0xffffffffu : wanted[i];
          if (have != wanted[i]) changed |= bit;
          if (~have & wanted[i]) erase = true;
          if (~wanted[i]) filled |= bit;
        }
      if (!changed) return 0;
      if (round == 2) return -EIO;
      if (erase)
        for (unsigned i = 0; i < SECTOR / 4; i++) sector[i] = wanted[i];
      nor_write(erase, erase ? filled : changed);
    }
}

#if BOOT_ALLOW_CONFIRM
int boot_confirm(void)                                          /* AP 0x10819690 */
{
  int result = REG(OTA_FLAG + FLAG_MAGIC) == FLAG_OTAV && REG(OTA_FLAG + FLAG_STATE) == FLAG_IDLE ? 0 : flag_set(FLAG_IDLE, REG(OTA_FLAG + FLAG_ROUNDS), REG(OTA_FLAG + FLAG_STARTS));
  boot_write(result ? "R8-BOOT: confirm FAILED\r\n" : "R8-BOOT: this firmware is confirmed\r\n");
  return result;
}
#endif

#if BOOT_ALLOW_RECOVERY || BOOT_TRIAL
/* sys_otaMode_enter 0x105c1ddc. The second stage goes to the recovery for RBK! alone; the stock sets the boot mode as well. */
static void __attribute__((noreturn)) to_recovery(enum boot_reason reason)
{
  __asm__ volatile("cpsid i");
  boot_end(reason);
  boot_quiet();
  boot_mode_set(BOOTMODE_REBOOT, 0);
  boot_mode_set(BOOTMODE_RECOVERY, 0);
  REG(BOOT_HANDOVER) = 0;
  boot_reset_chip();
}
#endif

#if BOOT_ALLOW_RECOVERY
int boot_request_rollback(void)                                 /* AP 0x108195e4, 0x1081076c */
{
  int result = flag_set(FLAG_RBK, REG(OTA_FLAG + FLAG_ROUNDS), REG(OTA_FLAG + FLAG_STARTS));
  if (result) return result;
  to_recovery(BOOT_ROLLBACK);
}
#endif

#if BOOT_TRIAL
#define PENDING_TRIALS  3               /* guard_pending(): starts with a trial, by the word in the block alone */
/* How many times a word of ours has been counted up, or -1 if it is not ours. */
static int count_of(uint32_t word, int most)
{
  for (int n = 0; n <= most; n++)
    if (word == 0xffffffffu << n) return n;
  return -1;
}

/* The same word for a new trial: blank, unless it is somebody else's. */
static uint32_t fresh(uint32_t offset, int most)
{
  uint32_t word = REG(OTA_FLAG + offset);
  return count_of(word, most) < 0 ? word : 0xffffffffu;
}
#endif

/* The recovery rolls back, and does not install, when it finds RBK! or PEND (1.0.7.22: 0x100b1b00). Idle is the state in which the stock asks for
   an installation, but to the second stage it also means "confirmed": only a stuck image gets to that write. If the installation does
   not happen, the next start begins with boot_guard() again. If the block cannot be written, go all the same: a recovery that knows RBK! and PEND
   rolls back, one that does not installs. Both lead out of here, staying does not. */
void boot_enter_installer(void)
{
  if (!boot_may(BOOT_ALLOW_RECOVERY)) return;
#if BOOT_TRIAL
  if (boot_stuck() && flag_set(FLAG_IDLE, fresh(FLAG_ROUNDS, BOOT_RESCUES), fresh(FLAG_STARTS, PENDING_TRIALS + 1))) boot_write("R8-BOOT: the validation block cannot be set to idle\r\n");
#endif
#if BOOT_ALLOW_RECOVERY || BOOT_TRIAL
  to_recovery(BOOT_RECOVERY);
#endif
}

#if BOOT_TRIAL
/* The record as two readings in a row say: one that went wrong, or a cell that was being erased, must not decide what this image is. */
static void flag_read(volatile struct boot_record *now)
{
  for (int i = 0; i < 20; i++)
    {
      uint32_t magic = REG(OTA_FLAG + FLAG_MAGIC), state = REG(OTA_FLAG + FLAG_STATE), attempts = REG(OTA_FLAG + FLAG_ATTEMPTS);
      if (i && magic == now->flag_magic && state == now->flag_state && attempts == now->flag_attempts) return;
      now->flag_magic = magic;
      now->flag_state = state;
      now->flag_attempts = attempts;
      boot_delay_us(500);
    }
}

/* The installer has marked us as on trial, but the second stage has not counted this start as 1.0.7.22 does. That mark is all the recovery needs, so it stays
   as it is, and the trial takes place (returns true): from here on the boot mode says "recovery", which outlives every reset but a power cut, so each end of
   this run leads there, also one without our code. Were we to go at once, we would come back the same way and know nothing.
   Started again all the same: to the recovery at once, still without touching the mark. After that returns false: the caller asks with RBK!.
   Who was here before is in the RAM that survives a reset, and in case it does not, in a word of the block, where a count is only zeros more
   and no erase. That word may be of an earlier trial: so without the RAM it takes three starts until the trial is left out, not one. */
static bool guard_pending(volatile struct boot_record *now)
{
  uint32_t word = REG(OTA_FLAG + FLAG_STARTS);
  int marks = count_of(word, PENDING_TRIALS + 1), before = now->pending ? PENDING_TRIALS - 1 + (int)now->pending : marks;
  if (before > PENDING_TRIALS) return false;
  now->pending++;
  __asm__ volatile("dsb sy");
  boot_mode_set(BOOTMODE_REBOOT, 0);
  boot_mode_set(BOOTMODE_RECOVERY, 0);
  if (marks >= 0 && marks <= PENDING_TRIALS && !nor_ready())
    {
      for (unsigned i = 0; i < PAGE / 4; i++) sector[i] = 0xffffffffu;
      sector[FLAG_STARTS / 4] = word << 1;
      nor_write(false, 1);                                      /* one try: the RAM knows too */
    }
  if (before == PENDING_TRIALS)
    {
      boot_write("R8-BOOT: on trial and started again: to the recovery\r\n");
      to_recovery(BOOT_ROLLBACK);
    }
  boot_write("R8-BOOT: on trial, but not counted as we know it: every reset goes to the recovery\r\n");
  now->rescues = 0;
  return true;
}

/* A trial ends in the old firmware only because the second stage has noted "on trial, one start used". A power cut while it notes
   that leaves the block blank, which means "confirmed" (docs/RECOVERY-RUNS.md, f8 and f9), and this image would start for ever. So
   believe nothing but that exact note. If only the count is another: guard_pending(). Otherwise ask for the rollback. Whatever led back here
   may have been a matter of the moment, so three times; then stay up. The count is in the RAM that survives a reset and, in case it does not, in
   the block itself, where stock keeps what it does not know. If that word is in use for something else, a request that was passed over is
   enough. A request that cannot be written leaves no count there: stay up at once. */
void boot_guard(void)
{
  volatile struct boot_record *now = BOOT_NOW;
  uint32_t word, starts;
  int rounds, result;
  bool known, pending;
  flag_read(now);
  known = (now->flag_magic == FLAG_OTAV || now->flag_magic == 0xffffffffu) &&
          (now->flag_state == FLAG_PEND || now->flag_state == FLAG_RBK || now->flag_state == FLAG_ADOP || now->flag_state == FLAG_IDLE);
  pending = now->flag_magic == FLAG_OTAV && now->flag_state == FLAG_PEND;
  if (pending && now->flag_attempts == 1)
    {
      now->rescues = now->pending = 0;
      return;
    }
  if (pending && guard_pending(now)) return;
  word = REG(OTA_FLAG + FLAG_ROUNDS);
  starts = REG(OTA_FLAG + FLAG_STARTS);
  rounds = count_of(word, BOOT_RESCUES);
  if (pending)                                                  /* what our words say is of an earlier trial or has served its time, and the state needs an erase anyway */
    {
      starts = fresh(FLAG_STARTS, PENDING_TRIALS + 1);
      rounds = 0;
    }
  else if (rounds < 0 && !known) word = 0xffffffffu;            /* the sector is damaged: nobody's word */
  else if (rounds < 0 && now->flag_state == FLAG_RBK) rounds = BOOT_RESCUES;
  now->pending = 0;
  if (rounds > (int)now->rescues) now->rescues = (uint32_t)rounds;
  if (now->rescues < BOOT_RESCUES)
    {
      now->rescues++;
      __asm__ volatile("dsb sy");
      boot_write("R8-BOOT: not on trial: asking for the rollback\r\n");
      result = flag_set(FLAG_RBK, count_of(word, BOOT_RESCUES) < 0 ? word : 0xffffffffu << now->rescues, starts);
      now->rescue_result = (uint32_t)result;
      if (!result) to_recovery(BOOT_ROLLBACK);
      boot_write("R8-BOOT: the request could not be written\r\n");
    }
  now->stuck = BOOT_STUCK;
  boot_write("R8-BOOT: not on trial, and no way to the recovery: staying up\r\n");
}
#endif
