/* What the stock AP does to the analog side at its start and the second stage (BOOT2) does not: docs/hw/bt.md section 2.
   BOOT2 runs the analog supply `vana` at 1100 mV and the crystal, PLL and radio analog part with the trims for that. The stock AP goes
   to 1250 mV, with other trims, at every start, before its radio, and then starts PSRAM from nothing and calibrates it. So does this. */
#ifndef RAYNEO_BSP_ANALOG_H
#define RAYNEO_BSP_ANALOG_H
#include <stdint.h>

#define ANALOG_VERSION 3                /* 3: PSRAM started from nothing and calibrated, as the stock does. ANALOG= in the image's text */

enum { ANALOG_ENTRIES = 16, ANALOG_SIDE = 16, ANALOG_RUNNING = 1 };
#define ANALOG_NOT_TRIED 0xffffffffu

struct analog_boot                 /* in the boot record, which survives a reset: every field is written as soon as it is known */
{
  int32_t result;                  /* boot.c: ANALOG_RUNNING before the call, then what analog_boot() returned */
  uint32_t stage;                  /* analog_boot(): how far it is; 0 = nothing written yet */
  uint32_t intact;                 /* analog_boot(): with a negative result 1 = everything is as the second stage left it, and PSRAM answers */
  uint32_t dll[2], clock[2];       /* Raw 5051 and 0x40000060 before and after. 5051 bits 0-5 count, 6 lock at the read, 7 and 8 at an end */
  struct { uint16_t address, old, set, read; } entry[ANALOG_ENTRIES];

  /* PSRAM. "After" is the new supply; a way back does not overwrite it, and `intact` says that the old values read back. */
  uint16_t range[2];               /* of the DLL, 0-3, before and after */
  uint16_t delay[4][2];            /* 5005 5006 5025 5026 before and after. 5005 and 5025: bits 0-4 chip select, 5-9 clock; 5006 and 5026: 5-9 receive */
  uint16_t works[ANALOG_SIDE];     /* the search: works[clock delay / stride] bit (receive delay / stride) = that pair worked */
  uint8_t stride, side;            /* its delays are 0, stride, 2 x stride ...: `side` of them in each direction, so side x side pairs */
  uint8_t window[2][2];            /* [clock, receive][first, last] of the largest window, in strides; the delays are its middle */
  uint16_t dll_slow;               /* the DLL word at 24 MHz, before the controller is set up: half its count are the delays until the search */
  uint32_t dll_back;               /* the DLL word after the way back, 0 = there was none */
  uint32_t wrong[3], wrong_at[3];  /* words that failed, and the first one's address: before, after, after the way back. ANALOG_NOT_TRIED */
  uint32_t us;                     /* the whole call, by the 16 kHz timer 0x40080050, so in steps of 61 */
};

enum                               /* stage: what is going on. ANALOG_BACK is added while the old values are put back */
{
  ANALOG_LOOKING, ANALOG_MEMORY_IDLE, ANALOG_FLASH_SLOW, ANALOG_CLOCKS_DOWN, ANALOG_TRIMS, ANALOG_CLOCKS_UP, ANALOG_SUPPLY,
  ANALOG_FLASH_FAST, ANALOG_MEMORY_START, ANALOG_SEARCH, ANALOG_MEMORY_UP, ANALOG_DONE, ANALOG_BACK = 0x100
};
enum                               /* result */
{
  ANALOG_NO_BUS = -1,              /* the analog registers do not answer */
  ANALOG_OTHER_PMU = -2,           /* not type 6 (0x18fX / 0x0650, X = metal revision), the one in these glasses */
  ANALOG_OTHER_CLOCKS = -3,        /* the clocks or the PSRAM controller are not as BOOT2 leaves them */
  ANALOG_OTHER_VALUES = -4,        /* trims or supply are neither BOOT2's nor the stock's */
  ANALOG_BUSY = -5,                /* PSRAM or NOR controller does not become idle, or a wait of PSRAM's start does not end */
  ANALOG_REFUSED = -6,             /* a register does not read back what was written */
  ANALOG_BAD_FLASH = -7,           /* NOR reads other data than before */
  ANALOG_NO_LOCK = -8,             /* the DLL of the PSRAM PHY does not lock */
  ANALOG_BAD_MEMORY = -9,          /* PSRAM does not keep what is written */
  ANALOG_NO_WINDOW = -10,          /* no window of delays that is as wide as the stock asks for: three by three */
  ANALOG_WARM = -11                /* boot.c: analog_check() found something while the system ran */
};

/* 0, or negative. From ITCM, with NOR's controller open for writing (boot_nor_open), before anybody uses PSRAM: it writes to all of it
   (0x18000000 to 0x1b600000). Well under a second, estimated; about twice that if it has to go back. It does not feed the watchdog. The processor
   is at 26 MHz in between; on return all clocks are as they were. NOR can be read at any moment, so the watchdog's handler works all the time. */
int analog_boot(volatile struct analog_boot *out);

/* For the running system, from a thread of low priority: tries 64 KB of PSRAM of its own again. What it wrote the last time must still be there,
   then it writes and reads something new. Returns the number of wrong words and puts the first one's address into *first (if there is one).
   Can be interrupted anywhere, but not called by two at once. No device register is touched. */
uint32_t analog_check(uint32_t *first);

#if BOOT_TEST_HOOKS
enum { ANALOG_ACT_NO_WINDOW = 1, ANALOG_ACT_BAD_MEMORY = 2, ANALOG_ACT_WARM = 3 };
extern uint32_t analog_act;        /* 1 = the search finds no window; 2 = PSRAM fails every test after the first write; 3 = analog_check() finds one wrong word */
#endif
#endif
