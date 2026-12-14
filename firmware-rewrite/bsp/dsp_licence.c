/* 1.0.4.12 encrypt_data_m55 and elevoc_m55data_send2hifi. */
#include "audio_dsp.h"

#include <string.h>

static uint32_t read_word(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void write_word(uint8_t *p, uint32_t word)
{
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(word >> (8 * i));
}

void dsp_licence_transform(uint8_t data[DSP_LICENCE_BYTES])
{
    for (unsigned offset = 0; offset < DSP_LICENCE_BYTES; offset += 8) {
        uint32_t x = read_word(data + offset), y = read_word(data + offset + 4);
        uint32_t sum = 0;
        for (unsigned round = 0; round < 32; round++) {
            sum += UINT32_C(0x9e3679b9);
            x += ((y << 4) + 0x6b0be26bu) ^ (y + sum) ^ ((y >> 5) + 0xf038c8dfu);
            y += ((x << 4) + 0xc3ce894eu) ^ (x + sum) ^ ((x >> 5) + 0x9a6a7c38u);
        }
        write_word(data + offset, x);
        write_word(data + offset + 4, y);
    }
}

void dsp_licence_answer(uint8_t answer[DSP_ANSWER_BYTES], uint32_t challenge,
                        const uint8_t address[6], const uint8_t licence[DSP_LICENCE_BYTES])
{
    memset(answer, 0, DSP_ANSWER_BYTES);
    write_word(answer, UINT32_C(0x61757468));
    write_word(answer + 4, challenge ^ UINT32_C(0x63728456));
    for (unsigned i = 0; i < 6; i++) answer[0x28 + i] = address[5 - i];
    memcpy(answer + 0x2e, licence, DSP_LICENCE_BYTES);
    dsp_licence_transform(answer + 0x2e);
}
