#ifndef R8_TEST_SYSFREQ_HOST_H
#define R8_TEST_SYSFREQ_HOST_H
#include <stdbool.h>
#include <stdint.h>
uint32_t sysfreq_test_read(uint32_t address);
void sysfreq_test_write(uint32_t address, uint32_t value);
bool sysfreq_test_in_thread(void);
_Noreturn void sysfreq_test_fault(uint32_t raw);
#endif
