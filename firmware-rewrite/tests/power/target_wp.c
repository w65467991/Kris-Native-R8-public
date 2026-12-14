/* The neighbours of bsp/charge.c for wp_compare.py: the bus functions are caught by their symbols and answered in Python. */
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "boot.h"
#include "charge.h"
#include "i2c.h"
#include "input.h"

#define CATCH __attribute__((noinline, used, noipa))

CATCH int io_i2c_read(unsigned bus, unsigned address, unsigned reg, uint8_t *data, size_t count, unsigned flags)
{ (void)bus, (void)address, (void)reg, (void)data, (void)count, (void)flags; __asm__ volatile(""); return 0; }
CATCH int io_i2c_send(unsigned bus, unsigned address, unsigned reg, const uint8_t *data, unsigned count)
{ (void)bus, (void)address, (void)reg, (void)data, (void)count; __asm__ volatile(""); return 0; }
CATCH void io_sleep_ms(uint32_t ms) { (void)ms; __asm__ volatile(""); }
CATCH void io_log(const char *format, ...) { (void)format; __asm__ volatile(""); }
/* what harness.Ours answers in every image */
CATCH void *memset(void *to, int value, size_t n) { (void)value; (void)n; __asm__ volatile(""); return to; }
CATCH void *memcpy(void *to, const void *from, size_t n) { (void)from; (void)n; __asm__ volatile(""); return to; }
CATCH void io_lock(enum io_lock lock) { (void)lock; __asm__ volatile(""); }
CATCH void io_unlock(enum io_lock lock) { (void)lock; __asm__ volatile(""); }
CATCH uint32_t io_irq_save(void) { __asm__ volatile(""); return 0; }
CATCH void io_irq_restore(uint32_t state) { (void)state; __asm__ volatile(""); }
CATCH void io_sem_post(enum io_sem sem) { (void)sem; __asm__ volatile(""); }
CATCH void io_sem_drain(enum io_sem sem) { (void)sem; __asm__ volatile(""); }
CATCH int io_sem_wait(enum io_sem sem, int ms) { (void)sem; (void)ms; __asm__ volatile(""); return 0; }
CATCH void io_delay_us(uint32_t us) { (void)us; __asm__ volatile(""); }
CATCH uint32_t io_ms(void) { __asm__ volatile(""); return 0; }
CATCH void io_nvic_attach(unsigned line, void (*handler)(void)) { (void)line; (void)handler; __asm__ volatile(""); }
bool boot_may(bool on) { return on; }
int protect_for_test(unsigned cell, bool closed);
void *const keep[] = {protect_for_test, charge_cut_off, memset, memcpy, io_lock, io_unlock, io_irq_save, io_irq_restore, io_sem_post,
                      io_sem_drain, io_sem_wait, io_delay_us, io_ms, io_nvic_attach};
