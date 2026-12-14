/* Hardware access of bsp/storage.c and bsp/ota_stage.c in the host tests. */
#ifndef STORAGE_PORT_H
#define STORAGE_PORT_H

#include <stdint.h>

uint32_t port_rd32(uint32_t address);
void port_wr32(uint32_t address, uint32_t value);
void port_wr8(uint32_t address, uint8_t value);
void port_window(void *to, uint32_t column, uint32_t size);
void port_udelay(uint32_t us);
static inline void port_sync(void) { }
void port_lock(void);
void port_unlock(void);
static inline uint32_t port_irq_off(void) { return 0; }
static inline void port_irq_on(uint32_t flags) { (void)flags; }

#endif
