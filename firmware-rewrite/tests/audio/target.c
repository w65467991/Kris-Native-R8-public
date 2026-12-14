/* Operating system side of audio.c for registers.py: the functions of tests/display/target.c, which harness.py answers. Pads
 * and PMU access come from the real input.c. */
#include "../display/target.c"

#include "audio.h"

CATCH int snprintf(char *to, size_t size, const char *format, ...) { (void)to; (void)size; (void)format; __asm__ volatile(""); return 0; }

void *const keep_audio[] = {audio_start, audio_read, audio_stop, audio_status};
