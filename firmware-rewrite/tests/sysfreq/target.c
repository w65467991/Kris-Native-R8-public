/* Test boundaries answered by compare.py. The BSP uses real M55 register access and masking. */
#include <stdio.h>
#include "input.h"

#define TEST __attribute__((noipa, used))

TEST void io_lock(enum io_lock lock) { (void)lock; }
TEST void io_unlock(enum io_lock lock) { (void)lock; }
TEST uint32_t io_irq_save(void) { return 0; }
TEST void io_irq_restore(uint32_t state) { (void)state; }
TEST int io_pmu_read(unsigned reg, uint16_t *value) { (void)reg; *value = 0; return 0; }
TEST int io_pmu_write(unsigned reg, uint16_t value) { (void)reg; (void)value; return 0; }
TEST int io_fuse(unsigned word, uint16_t *value) { (void)word; *value = 0; return 0; }
TEST int io_syspll_read(uint16_t words[4]) { (void)words; return 0; }
TEST void *memset(void *p, int c, size_t n)
{
    volatile unsigned char *bytes = p;
    for (size_t i = 0; i < n; i++) bytes[i] = (unsigned char)c;
    return p;
}
TEST int snprintf(char *to, size_t size, const char *fmt, ...)
{
    (void)fmt;
    if (size) *to = 0;
    return 0;
}

__attribute__((section(".itcm"), noreturn))
void boot_reset_chip_itcm(void) { for (;;) __asm__ volatile(""); }
