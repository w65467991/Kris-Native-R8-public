/* Standalone AP-side licence oracle for Renode. The stock AP is loaded
 * into the model by licence.py. Only its two pure routines and their
 * helpers run. Supplying a memcpy avoids running the stock ITCM startup.
 */
#include <stddef.h>
#include <stdint.h>
#include "audio_dsp.h"

static uint32_t state = 0x10550a2cu;
static volatile uint32_t *const result = (volatile uint32_t *)0x20020000;

static uint32_t random_word(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    return state ^= state << 5;
}

__attribute__((section(".stock_memcpy")))
void *stub_memcpy(void *out, const void *in, size_t length)
{
    uint8_t *to = out;
    const uint8_t *from = in;
    while (length--) *to++ = *from++;
    return out;
}

static unsigned same(const uint8_t *a, const uint8_t *b, size_t size)
{
    for (size_t i = 0; i < size; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

void check(void)
{
    typedef void (*transform)(void *, unsigned);
    typedef int (*stock_arg)(const void *);
    uint8_t key[128], stock_key[128], our_key[128], stock_reply[176], our_reply[176], factory[0x240];
    *(volatile uint32_t *)0x184bc3ec = (uintptr_t)factory;
    for (unsigned i = 0; i < 256; i++) {
        uint8_t *address = factory + (i % 2 ? 0x238 : 0x10c);
        *(volatile uint8_t *)0x1832a0a0 = 1 + i % 2;
        for (unsigned n = 0; n < 6; n++) address[n] = random_word();
        for (unsigned n = 0; n < 128; n++) key[n] = i == 0 ? 0 : i == 1 ? 255 : random_word();
        uint32_t nonce = random_word();
        stub_memcpy(stock_key, key, 128);
        stub_memcpy(our_key, key, 128);
        ((transform)0x10550a2d)(stock_key, 128);
        dsp_licence_transform(our_key);
        if (!same(stock_key, our_key, 128)) { *result = 0xd1000000u | i; break; }
        for (unsigned n = 0; n < 176; n++) stock_reply[n] = 0;
        ((stock_arg)0x105508c1)(key);
        int challenge = ((stock_arg)0x10550a0d)(&nonce);
        int answer = ((stock_arg)0x105509b1)(stock_reply);
        dsp_licence_answer(our_reply, nonce, address, key);
        if (challenge || answer || !same(stock_reply, our_reply, 176)) { *result = 0xd2000000u | i; break; }
        *result = i + 1;
    }
    for (;;) __asm__ volatile ("wfi");
}

void reset(void);
extern const uintptr_t vectors[2];
__attribute__((section(".vectors"), used))
const uintptr_t vectors[2] = {0x2001fff0, (uintptr_t)reset};

__attribute__((naked, noreturn))
void reset(void)
{
    __asm__ volatile("ldr sp, =0x2001fff0\n b check");
}

void *memset(void *p, int value, size_t n)
{
    unsigned char *out = p;
    while (n--) *out++ = value;
    return p;
}

void *memcpy(void *out, const void *in, size_t n) { return stub_memcpy(out, in, n); }
