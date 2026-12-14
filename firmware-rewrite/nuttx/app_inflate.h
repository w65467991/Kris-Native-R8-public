/* Unpacks what the phone sends: one zlib stream (RFC 1950, 1951) over many records. Each record ends with a sync flush, so
   it holds whole blocks and may refer to the 32 KB before it. */
#ifndef APP_INFLATE_H
#define APP_INFLATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct app_inflate
{
    uint8_t window[32768];              /* the last bytes of the records before: a ring, `at` is the next place */
    unsigned at, have;
    bool started, broken;
};

void app_inflate_reset(struct app_inflate *z);          /* a new stream begins, with its two header bytes */
/* One record. The number of bytes written to out, at most room; -1 when the data is wrong: then every record is, until
   the next reset. */
int app_inflate_record(struct app_inflate *z, const uint8_t *in, size_t size, uint8_t *out, size_t room);

#endif
