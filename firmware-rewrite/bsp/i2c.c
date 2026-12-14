/* Writes of several bytes; the controllers of input.c. */
#include "i2c.h"

#include <errno.h>

#include "input.h"

int io_i2c_send(unsigned bus, unsigned address, unsigned reg, const uint8_t *data, unsigned count)
{
    enum { DATA = 0x10, RAW = 0x34, STATUS = 0x70, TICKS = 0x40080050,
           NOT_FULL = 2, EMPTY = 4, ACTIVE = 1, FAILED = 0x40, RESTART = 0x400, STOP = 0x200 };
    const uint32_t base = 0x40006000 + bus * 0x1000;
    uint32_t start;
    bool late = false;
    int error = 0;

#if defined(BSP_BTH) && BSP_BTH
    if (io_i2c_bus_reserved(bus))
        return -EPERM;
#endif
    if (bus > 1 || !count)
        return -EINVAL;
    io_i2c_begin(bus, address);
    start = IO_REG(TICKS);
    for (unsigned i = 0; i <= count + 1 && !error;) {           /* register, data, then the end of the transfer */
        uint32_t state = IO_REG(base + STATUS);
        if (IO_REG(base + RAW) & FAILED) {
            error = -EIO;
        } else if (i <= count && (state & NOT_FULL)) {
            IO_REG(base + DATA) = i ? data[i - 1] | (i == count ? STOP : 0u) : reg | RESTART;
            i++;
        } else if (i > count && (state & (EMPTY | ACTIVE)) == EMPTY) {
            i++;
        } else if (late) {
            error = -ETIMEDOUT;
        } else {
            late = IO_REG(TICKS) - start > 82;                  /* 5 ms, then one more look */
        }
    }
    return io_i2c_end(bus, error);
}
