#include <stdlib.h>
struct mallinfo { int arena, ordblks, mxordblk, uordblks, fordblks; };
static inline struct mallinfo mallinfo(void) { return (struct mallinfo){1000000, 1, 800000, 100000, 900000}; }
