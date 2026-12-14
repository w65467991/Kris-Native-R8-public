/* app_inflate.c against zlib: what our phone app sends, and the same with damage. */
#include <string.h>
#include <time.h>
#include <zlib.h>

#include "app_inflate.h"
#include "check.h"

int checks;
static struct app_inflate ours;
static z_stream packer, theirs;
static uint8_t plain[65536], packed[70000], out[65536], other[65536];
static uint32_t seed = 1;

static unsigned any(unsigned n) { seed = seed * 1664525 + 1013904223; return (seed >> 8) % n; }

static size_t make(void)                                /* pictures as run lengths, text, noise, repeats of earlier data */
{
    static uint8_t old[65536];
    size_t size = any(4) ? any(6000) : any(65535);
    unsigned kind = any(5);
    for (size_t i = 0; i < size; i++)
        plain[i] = kind == 0 ? (uint8_t)any(256) : kind == 1 ? (uint8_t)(any(9) ? 0xf0 : any(256)) : kind == 2 ? "time 12:34 Kris "[i % 16]
                   : kind == 3 ? old[(i + 77) % 65536] : (uint8_t)(i / 50);
    if (size > 300 && any(2)) memcpy(plain + any((unsigned)size - 200), old + any(60000), 200);
    memcpy(old, plain, size);
    return size;
}

static size_t pack(size_t size)
{
    packer.next_in = plain;
    packer.avail_in = (uInt)size;
    packer.next_out = packed;
    packer.avail_out = sizeof packed;
    CHECK_IS(deflate(&packer, Z_SYNC_FLUSH), Z_OK);
    return sizeof packed - packer.avail_out;
}

static int unpack(const uint8_t *in, size_t size)       /* what firmware 107 does with the stock's zlib */
{
    static const uint8_t flush[4] = {0, 0, 0xff, 0xff};
    if (size < 4 || memcmp(in + size - 4, flush, 4)) return -1;
    theirs.next_in = (Bytef *)in;
    theirs.avail_in = (uInt)size;
    theirs.next_out = other;
    theirs.avail_out = sizeof other;
    while (theirs.avail_in)
    {
        uInt before = theirs.avail_in, room = theirs.avail_out;
        if (inflate(&theirs, Z_SYNC_FLUSH) || !theirs.avail_out || (before == theirs.avail_in && room == theirs.avail_out)) return -1;
    }
    return (int)(sizeof other - theirs.avail_out);
}

int main(void)
{
    unsigned accepted = 0, stricter = 0, damaged = 0;
    double seconds = 0, bytes = 0;
    CHECK_IS(inflateInit(&theirs), Z_OK);
    for (int round = 0; round < 400; round++)
    {
        CHECK_IS(deflateInit2(&packer, (int)any(10), Z_DEFLATED, any(2) ? 15 : 9 + (int)any(7), 1 + (int)any(9), any(6) ? Z_DEFAULT_STRATEGY : Z_FIXED), Z_OK);
        app_inflate_reset(&ours);
        inflateReset(&theirs);
        for (int record = 0; record < 12; record++)
        {
            size_t size = make(), length = pack(size);
            clock_t begin = clock();
            CHECK_IS(app_inflate_record(&ours, packed, length, out, sizeof out - 1), size);
            seconds += (double)(clock() - begin) / CLOCKS_PER_SEC;
            bytes += (double)size;
            CHECK(!memcmp(out, plain, size));
            CHECK_IS(unpack(packed, length), size);
        }
        /* One more record with damage. Whatever we take must be what zlib takes; memory is watched by the sanitizer. */
        size_t size = make(), length = pack(size);
        (void)size;
        for (unsigned n = 1 + any(3); n--;) packed[any((unsigned)length)] ^= (uint8_t)(1 << any(8));
        if (any(3) == 0 && length > 8) { length = 4 + any((unsigned)length - 4); memcpy(packed + length - 4, "\0\0\xff\xff", 4); }
        int us = app_inflate_record(&ours, packed, length, out, sizeof out - 1), them = unpack(packed, length);
        damaged++;
        if (us >= 0) { accepted++; CHECK_IS(us, them); CHECK(!memcmp(out, other, (size_t)us)); }
        else if (them >= 0) stricter++;
        if (us < 0) CHECK_IS(app_inflate_record(&ours, packed, length, out, sizeof out - 1), -1);
        deflateEnd(&packer);
    }
    /* Noise and the edges. */
    for (int round = 0; round < 20000; round++)
    {
        size_t length = 4 + any(300);
        for (size_t i = 0; i < length; i++) packed[i] = (uint8_t)any(256);
        memcpy(packed + length - 4, "\0\0\xff\xff", 4);
        packed[0] = 0x78;
        packed[1] = 0x9c;
        packed[2] &= ~1;
        app_inflate_reset(&ours);
        inflateReset(&theirs);
        int us = app_inflate_record(&ours, packed, length, out, sizeof out - 1), them = unpack(packed, length);
        if (us >= 0) { CHECK_IS(us, them); CHECK(!memcmp(out, other, (size_t)us)); }
    }
    app_inflate_reset(&ours);
    CHECK_IS(app_inflate_record(&ours, packed, 3, out, sizeof out), -1);
    CHECK_IS(app_inflate_record(&ours, (const uint8_t *)"\x78\x9c\0\0\0\xff\xff", 7, out, sizeof out), 0);
    memset(plain, 7, 65536);                            /* one byte more than a message may have */
    CHECK_IS(deflateInit(&packer, 9), Z_OK);
    size_t length = pack(65536);
    app_inflate_reset(&ours);
    CHECK_IS(app_inflate_record(&ours, packed, length, out, 65535), -1);
    printf("inflate: %d checks; of %u damaged records %u were taken (as zlib does), %u only by zlib; %.0f MB/s with sanitizers\n", checks, damaged, accepted,
           stricter, bytes / seconds / 1e6);
    return 0;
}
