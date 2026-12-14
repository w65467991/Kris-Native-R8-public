/* Operating system side of the drivers for tests on the Mac: time is a variable, registers are memory. */
#include <stdarg.h>
#include <stdlib.h>

#include "display.h"
#include "input.h"
#include "sysfreq.h"

uint32_t host_ms;
static uint32_t words[4096];

volatile uint32_t *io_host_reg(uint32_t address) { return &words[(address >> 2 ^ address >> 14) & 4095]; }
void io_lock(enum io_lock lock) { (void)lock; }
void io_unlock(enum io_lock lock) { (void)lock; }
int io_sem_wait(enum io_sem sem, int ms) { (void)sem; return ms < 0 ? 0 : -1; }
void io_sem_post(enum io_sem sem) { (void)sem; }
void io_sem_drain(enum io_sem sem) { (void)sem; }
uint32_t io_irq_save(void) { return 0; }
void io_irq_restore(uint32_t state) { (void)state; }
void io_nvic_attach(unsigned line, void (*handler)(void)) { (void)line; (void)handler; }
void io_sleep_ms(uint32_t ms) { host_ms += ms; }
void io_log(const char *format, ...) { (void)format; }

int sysfreq_pll_take(unsigned user) { (void)user; return 0; }
