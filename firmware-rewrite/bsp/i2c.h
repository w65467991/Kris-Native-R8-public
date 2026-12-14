/* Writes of several bytes on I2C bus 0 and 1. Everything else about the buses is in input.c. */
#ifndef BSP_I2C_H
#define BSP_I2C_H

#include <stdint.h>
#if defined(BSP_BTH) && BSP_BTH
#include <stdbool.h>
#endif

/* Register number, then `count` bytes, in one transfer at 400 kHz. Thread context, at most 5 ms. The bus must have been set
 * up, which the first io_i2c_read() on it does. Returns 0 or a negative errno. */
int io_i2c_send(unsigned bus, unsigned address, unsigned reg, const uint8_t *data, unsigned count);
#if defined(BSP_BTH) && BSP_BTH
/* Reports and logs a refused access to the bus reserved for BTH. */
bool io_i2c_bus_reserved(unsigned bus);
#endif

#endif
