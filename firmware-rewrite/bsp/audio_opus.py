#!/usr/bin/env python3
"""Makes audio_opus.c: the CELT encoder of libopus 1.5.2, fixed point, as one source file.

libopus (Xiph.Org and others, three-clause BSD, licence text at the top of the result) is 120 files in five folders.
The build takes every .c of bsp/ and knows no include paths, so the ones needed are joined here: unchanged, in order,
each header once, the macros of one source file removed before the next one. WRAPPER, our own, writes the Opus packet
around the frames. The result is in the repository; this script is only needed to make it again.

    audio_opus.py opus-1.5.2.tar.gz      (https://downloads.xiph.org/releases/opus/)

Why not SILK, the speech half that the stock uses: it needs twice the processor time, and with two channels it codes
their sum and difference, so that the wearer is heard in the other channel (docs/hw/audio.md, section 8).
"""

import hashlib
from pathlib import Path
import re
import sys
import tarfile

DIGEST = '65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1'
HERE = Path(__file__).resolve().parent
FOLDERS = ('', 'include/', 'celt/')
CELT = 'bands celt celt_encoder cwrs entcode entdec entenc kiss_fft laplace mathops mdct modes pitch celt_lpc quant_bands rate vq'
SOURCES = [f'celt/{n}.c' for n in CELT.split()]
CONFIG = '''
/* What ./configure --enable-fixed-point --disable-float-api would choose, and a work area instead of the stack. */
#define OPUS_BUILD 1
#define AUDIO_ENCODER_STATE 12000
#define FIXED_POINT 1
#define DISABLE_FLOAT_API 1
#define NONTHREADSAFE_PSEUDOSTACK 1
#define GLOBAL_STACK_SIZE 28672         /* 24,512 are used: tests/audio */
#define PACKAGE_VERSION "1.5.2"
#define CELT_ENCODER_C                  /* before opus_custom.h is read */
#define CELT_C                          /* before stack_alloc.h is read: the work area is defined here */
#define OVERRIDE_OPUS_ALLOC_SCRATCH
static void *opus_alloc_scratch(unsigned long size)
{
    static long long work[GLOBAL_STACK_SIZE / 8];
    return size <= sizeof work ? work : 0;
}
#define HAVE_LRINT 1
#define HAVE_LRINTF 1
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC push_options
#  pragma GCC optimize("O2")
#  if defined(__ARM_ARCH_8M_MAIN__) && !defined(__ARM_FEATURE_DSP)
#    pragma GCC target("arch=armv8.1-m.main+dsp")      /* NuttX compiles without. The Cortex-M55 has them, the stock's AP uses them */
#  endif
#endif
#ifdef __ARM_FEATURE_DSP                /* 16 x 32 bit multiplications of ARMv5E: a fifth less time */
#  define OPUS_ARM_INLINE_ASM 1
#  define OPUS_ARM_INLINE_EDSP 1
#endif
#define OVERRIDE_OPUS_CLEAR             /* 40 KB for each packet of 60 ms; the C library's memset goes byte by byte */
#define OPUS_CLEAR(dst, n) clear_samples((dst), (n) * sizeof(*(dst)))
static void clear_samples(void *to, size_t size)
{
    typedef uint32_t __attribute__((may_alias)) word;
    char *at = to;
    for (; size && ((uintptr_t)at & 3); size--)
        *at++ = 0;
    for (; size >= 16; size -= 16, at += 16) {
        word *w = (word *)at;
        w[0] = w[1] = w[2] = w[3] = 0;
#ifdef __GNUC__
        __asm__ volatile("" : : : "memory");    /* or the compiler makes a memset of it */
#endif
    }
    while (size--) {
        *at++ = 0;
#ifdef __GNUC__
        __asm__ volatile("" : : : "memory");
#endif
    }
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpragmas"
#pragma GCC diagnostic ignored "-Wunknown-warning-option"
#pragma GCC diagnostic ignored "-Wundef"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused"
#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
'''

WRAPPER = '''
/* ======== ours */

static long long encoder_state[AUDIO_ENCODER_STATE / 8];
static int encoder_channels = 1;

void audio_opus_start(int channels)
{
    CELTEncoder *encoder = (CELTEncoder *)encoder_state;
    celt_assert(celt_encoder_get_size(channels) <= (int)sizeof encoder_state);
    encoder_channels = channels;
    celt_encoder_init(encoder, 16000, channels, 0);
    celt_encoder_ctl(encoder, CELT_SET_SIGNALLING(0));      /* plain frames, as they stand in an Opus packet */
    celt_encoder_ctl(encoder, CELT_SET_END_BAND(17));       /* wideband: up to 8 kHz */
    celt_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(0));
    celt_encoder_ctl(encoder, OPUS_SET_VBR(0));
}

/* RFC 6716, section 3: one byte says 20 ms CELT wideband, mono or stereo, and how the frames follow: 0 = one frame,
   1 = two of equal size, 3 = as many as the next byte says, here of equal size. */
int audio_opus_packet(const int16_t *samples, int frames, uint8_t *packet, int limit)
{
    CELTEncoder *encoder = (CELTEncoder *)encoder_state;
    int head = frames > 2 ? 2 : 1, each = (limit - head) / frames;

    if (frames < 1 || frames > 3 || limit > AUDIO_OPUS_PACKET || each < 8)
        return -1;
    packet[0] = (uint8_t)(23 << 3 | (encoder_channels == 2) << 2 | (frames > 2 ? 3 : frames - 1));
    if (frames > 2)
        packet[1] = (uint8_t)frames;
    for (int i = 0; i < frames; i++) {
        celt_encoder_ctl(encoder, CELT_SET_PREDICTION(i ? 2 : 0));      /* the first frame stands alone */
        if (celt_encode_with_ec(encoder, samples + i * AUDIO_OPUS_FRAME * encoder_channels, AUDIO_OPUS_FRAME,
                                packet + head + i * each, each, NULL) != each)
            return -1;
    }
    return head + frames * each;
}
'''


def main(archive):
    data = Path(archive).read_bytes()
    if hashlib.sha256(data).hexdigest() != DIGEST:
        raise SystemExit(f'{archive}: not the opus-1.5.2.tar.gz this was made for')
    with tarfile.open(archive) as tar:
        files = {m.name.split('/', 1)[1]: tar.extractfile(m).read().decode('latin-1') for m in tar if m.isfile()}
    licence = files['COPYING']
    seen, system = set(), set()

    def find(name, at):
        if re.search(r'x86|mips|neon|NEON|ne10|FLP|float/|_float|custom_support', name) or (name.startswith('arm/') and 'armv' not in name):
            return None
        for folder in (str(Path(at).parent) + '/', *FOLDERS):
            path = str(Path(folder + name)) if folder != './' else name
            path = re.sub(r'[^/]+/\\.\\./', '', path)
            if path in files:
                return path
        return None

    def inline(path, only=None):
        out = []
        text = files[path].replace('\r\n', '\n').replace('\r', '\n')
        text = re.sub(r'\A\s*/\*.*?\*/\n', '', text, count=1, flags=re.S)       # the licence, once at the top
        for line in text.split('\n'):
            m = re.match(r'\s*#\s*include\s+"([^"]+)"', line)
            if not m:
                out.append(line.rstrip())
                continue
            target = find(m[1], path)
            if m[1] == 'config.h' or target is None:            # files of other processors, behind #if
                out.append('#error "left out: ' + m[1] + '"' if m[1] != 'config.h' else '')
            elif target in seen and target.endswith('.h'):
                out.append('')
            else:
                seen.add(target)
                out.append(f'/* ---- {target} */')
                out += inline(target)
        return out

    top = '/* Made by audio_opus.py from libopus 1.5.2; do not edit.\n\n' + licence.replace('*/', '* /') + '*/\n'
    body = ['#include "audio_opus.h"', '#include <stddef.h>', '#include <stdint.h>', CONFIG]
    for source in SOURCES:
        body.append(f'/* ======== {source} */')
        part = inline(source)
        own = re.findall(r'^\s*#\s*define\s+(\w+)', files[source], re.M)
        body += part + [f'#undef {name}' for name in dict.fromkeys(own)]
    body += [WRAPPER]
    body += ['#pragma GCC diagnostic pop', '#if defined(__GNUC__) && !defined(__clang__)', '#  pragma GCC pop_options', '#endif']

    def squeeze(lines):
        return re.sub(r'\n{3,}', '\n\n', '\n'.join(lines)) + '\n'
    (HERE / 'audio_opus.c').write_text(top + squeeze(body), encoding='utf-8')
    print(len(SOURCES), 'sources')


if __name__ == '__main__':
    main(*sys.argv[1:])
