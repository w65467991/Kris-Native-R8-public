#!/usr/bin/env python3
"""How much of the processor mixing and encoding take: instructions counted in Unicorn, our code compiled with the firmware's
optimisation for the plain Cortex-M7 it knows (the firmware's -march=armv8.1-m.main adds loop instructions and gains a little;
run.py sees to it that the encoder has the DSP multiplications there too).

Instructions are not cycles. The M55 does most of these in one; loads from the uncached SRAM and the cached PSRAM cost more. What
is printed is a lower bound for the share; audio_stream_status.load measures the real one on the glasses.
Needs arm-none-eabi-gcc and pip install unicorn pyelftools."""
import math
from pathlib import Path
import random
import struct
import subprocess
import tempfile

from elftools.elf.elffile import ELFFile
from unicorn import UC_ARCH_ARM, UC_HOOK_BLOCK, UC_MODE_MCLASS, UC_MODE_THUMB, Uc
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_SP, UC_CPU_ARM_CORTEX_M7

HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'
STACK, END = 0x203ffff0, 0x2ff00000


class Program:
    def __init__(self, elf):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M7)
        for base, size in ((0x10000000, 0x400000), (0x20000000, 0x400000), (END, 0x1000)):
            uc.mem_map(base, size)
        with open(elf, 'rb') as stream:
            file = ELFFile(stream)
            self.symbols = {s.name: s['st_value'] for s in file.get_section_by_name('.symtab').iter_symbols()}
            for segment in file.iter_segments():
                if segment['p_type'] == 'PT_LOAD' and segment['p_filesz']:
                    uc.mem_write(segment['p_vaddr'], segment.data())
        self.blocks, self.count = {}, 0
        uc.hook_add(UC_HOOK_BLOCK, self.block)
        uc.mem_write(STACK - 0xfff0, b'\xa5' * 0xfff0)

    def block(self, uc, address, size, data):
        if address not in self.blocks:
            code, i, n = bytes(uc.mem_read(address, size)), 0, 0
            while i < size:
                i += 4 if code[i + 1] >> 3 >= 0x1d else 2
                n += 1
            self.blocks[address] = n
        self.count += self.blocks[address]

    def call(self, name, argument):
        self.uc.reg_write(UC_ARM_REG_R0, argument)
        self.uc.reg_write(UC_ARM_REG_SP, STACK)
        self.uc.reg_write(UC_ARM_REG_LR, END | 1)
        self.count = 0
        self.uc.emu_start(self.symbols[name] | 1, END, timeout=20_000_000)
        assert self.uc.reg_read(UC_ARM_REG_PC) == END, name
        return self.uc.reg_read(UC_ARM_REG_R0)

    def put(self, name, samples):
        self.uc.mem_write(self.symbols[name], struct.pack(f'<{len(samples)}h', *samples))

    def stack(self):
        memory = bytes(self.uc.mem_read(STACK - 0xfff0, 0xfff0))
        return len(memory) - next(i for i, b in enumerate(memory) if b != 0xa5)


def speech(count, seed):
    """Voiced sounds with formants and breath, in syllables."""
    generator, out, phase = random.Random(seed), [], 0.0
    for i in range(count):
        t = i / 16000
        pitch = (110 + 40 * seed) * (1 + 0.1 * math.sin(2 * math.pi * 0.7 * t))
        phase += 2 * math.pi * pitch / 16000
        voiced = sum(math.sin(k * phase) / (1 + abs(k * pitch - 600) / 200 * (1 + abs(k * pitch - 1700) / 600)) for k in range(1, 20))
        loud = max(0.0, math.sin(2 * math.pi * 2.3 * t + seed))
        out.append(int(max(-30000, min(30000, 3500 * loud * voiced + 900 * generator.gauss(0, 1) * (0.1 + (1 - loud) * (int(t * 3) % 3 == 0))))))
    return out


def main():
    seconds, mixing = 1.2, 0
    count = int(seconds * 16000)
    a, b = speech(count, 1), speech(count, 2)
    with tempfile.TemporaryDirectory() as name:
        elf, script = Path(name, 'cost.elf'), Path(name, 'cost.ld')
        script.write_text('SECTIONS { .text 0x10100000 : { *(.text*) *(.rodata*) } .data 0x20110000 : { *(.data*) } '
                          '.bss : { *(.bss*) *(COMMON) } /DISCARD/ : { *(.ARM.*) *(.comment) *(.note*) } }')
        subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m7', '-mfloat-abi=soft', '-mthumb', '-std=gnu11', '-Os', '-ffreestanding', '-nostdlib',
                        '-fno-builtin', '-ffunction-sections', '-Wl,--gc-sections', '-fno-tree-loop-distribute-patterns', '-w', '-DBSP_TEST', f'-I{HERE / "shim"}', f'-I{HERE.parent / "display/shim"}',
                        f'-I{BSP}', '-T', script, '-Wl,-e,keep,-u,keep', HERE / 'cost.c', BSP / 'audio.c', BSP / 'audio_opus.c', '-lgcc', '-o', elf], check=True)
        program = Program(elf)
        for pickup, name in enumerate(('ahead', 'around')):
            total = 0
            for f in range(count // 160):
                program.put('raw', [x for i in range(f * 160, f * 160 + 160) for x in (a[i], b[i], b[i], (a[i] + b[i]) // 2, a[i])])
                program.call('mix', pickup)
                total += program.count
            mixing = max(mixing, total / seconds / 1e6)
            print(f'filters, {name}, voice detection: {total / seconds / 1e6:.1f} million instructions a second')
        for channels, frames in ((1, 3), (2, 3), (2, 2), (2, 1)):
            program.call('encoder', channels)
            total = worst = 0
            size = 320 * frames
            for p in range(count // size):
                part = range(p * size, p * size + size)
                program.put('pcm', [x for i in part for x in ((a[i], b[i]) if channels == 2 else (b[i],))])
                length = program.call('encode', frames)
                assert 230 < length <= 240
                total, worst = total + program.count, max(worst, program.count)
            encoding = total / (count // size * size / 16000) / 1e6
            print(f'{channels} channel, {20 * frames} ms packets: encoding {encoding:.1f}, worst packet {worst / 1e6:.2f} million; with the mixing '
                  f'{(mixing + encoding) / 52 * 100:.0f} % of 52 MHz at one instruction per cycle')
        print(f'stack: {program.stack()} bytes')


if __name__ == '__main__':
    main()
