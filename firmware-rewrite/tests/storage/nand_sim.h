/* A strict stand-in for flash controller 2 and the NAND chip. It refuses what silicon may refuse: see nand_sim.c. */
#ifndef NAND_SIM_H
#define NAND_SIM_H

#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>

enum { SIM_BLANK, SIM_OK, SIM_CORRECTED, SIM_TORN };        /* state of a page */
enum { CUT_BEFORE, CUT_TORN, CUT_WEAK, CUT_AFTER, CUT_KINDS };

struct sim_config
{
  int tx_depth;                          /* FIFO entries */
  uint32_t delay_first, delay_last;      /* sample delays that work on the fast clock */
  bool no_pll;                           /* every source but the first is dead: the controller never finishes */
  bool starts_asleep;                    /* chip left in deep power-down */
  bool dead;                             /* nothing answers */
  uint32_t flip_fast_quad;               /* every nth window read on the fast clock has a bad bit */
};

extern struct sim_config sim_config;
extern uint32_t sim_violations;          /* things the silicon would not have accepted */
extern char sim_first_violation[160];
extern uint64_t sim_ns;                  /* simulated time */
extern uint32_t sim_programs, sim_erases, sim_loads;
extern uint32_t sim_unlocks;             /* how often the block protection was taken off, in full or in part */
extern uint32_t sim_clock_bits;          /* every bit of the source selection that was set since it was cleared */
extern uint16_t sim_touched[1024];       /* programs and erases per physical block */

/* Power cut at the nth program or erase from now (0 = off): longjmp(sim_cut_jump, 1). */
extern uint32_t sim_cut_at;
extern int sim_cut_kind;
extern jmp_buf sim_cut_jump;

void sim_power_on(void);                 /* volatile state of controller and chip */
void sim_unlock(void);                   /* after a cut inside a driver call */
void sim_blank(void);                    /* empties the array, factory state */
void sim_fail_program(uint32_t block, int from_page);       /* -1 = healthy again */
void sim_fail_erase(uint32_t block, bool fail);
void sim_factory_bad(uint32_t block);
void sim_age_page(uint32_t block, uint32_t page, int state);
uint32_t sim_find_block(uint32_t first, uint32_t page, const void *data);      /* from `first` on: whose page holds these 2048 bytes; 0 = none */
int sim_page_state(uint32_t block, uint32_t page);
bool sim_load(const char *path);         /* nand.dat as the emulator's snapshot writes it */
bool sim_save(const char *path);
uint64_t sim_digest(uint32_t first_block, uint32_t blocks);

/* The chip without the controller, for the model of stock's own driver. 0, or 1 on a chip error. */
int sim_raw_read(uint32_t block, uint32_t page, uint32_t column, void *to, uint32_t size);  /* 1 = beyond ECC */
int sim_raw_program(uint32_t block, uint32_t page, uint32_t column, const void *from, uint32_t size);
int sim_raw_erase(uint32_t block);

uint32_t sim_peek(uint32_t address);     /* registers and flag words outside the controller */
void sim_poke(uint32_t address, uint32_t value);

#endif
