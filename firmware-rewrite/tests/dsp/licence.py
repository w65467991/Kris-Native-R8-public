"""Compare our transform and 176-byte builder with the stock AP in Unicorn or Renode."""

import argparse
import ctypes
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
STOCK = Path(os.environ.get('RAYNEO_LOCAL', HERE.parents[3] / '.local')) / 'StrixOS-1.0.4.12/nuttx_ap.bin'


def unicorn():
    sys.path.insert(0, str(HERE.parent / 'display'))
    from harness import SCRATCH, Stock

    stock = Stock()
    source, challenge, reply, factory = (SCRATCH + offset for offset in (0, 0x200, 0x300, 0x400))
    # Seed the selector's output as factory_section_bt_open would.
    # The address lookup, reversal, licence fetch, challenge XOR and
    # full builder execute in Unicorn.
    stock.put(0x184bc3ec, factory)
    rng = random.Random(0x10550a2c)
    with tempfile.TemporaryDirectory(dir=ROOT / 'build', prefix='d2-licence-') as tmp:
        library = Path(tmp) / 'licence.so'
        subprocess.run([os.environ.get('CC', 'clang'), '-std=c99', '-shared', '-fPIC', '-O2',
                        ROOT / 'bsp/dsp_licence.c', '-o', library], check=True)
        ours = ctypes.CDLL(str(library))
        ours.dsp_licence_transform.argtypes = [ctypes.c_void_p]
        ours.dsp_licence_transform.restype = None
        ours.dsp_licence_answer.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_void_p]
        ours.dsp_licence_answer.restype = None
        for i in range(256):
            key = bytes([0 if i == 0 else 255] * 128) if i < 2 else rng.randbytes(128)
            address, nonce = rng.randbytes(6), rng.getrandbits(32)
            version = 1 + i % 2
            stock.uc.mem_write(0x1832a0a0, bytes([version]))
            stock.uc.mem_write(factory + (0x10c if version == 1 else 0x238), address)
            stock.uc.mem_write(source, key)
            stock.call(0x10550a2c, source, len(key))
            transformed = ctypes.create_string_buffer(key)
            ours.dsp_licence_transform(transformed)
            assert transformed.raw[:128] == bytes(stock.uc.mem_read(source, 128)), f'transform case {i}'
            stock.uc.mem_write(source, key)
            stock.uc.mem_write(challenge, struct.pack('<I', nonce))
            stock.uc.mem_write(reply, bytes(176))
            stock.call(0x105508c0, source)
            assert not stock.call(0x10550a0c, challenge)
            assert not stock.call(0x105509b0, reply)
            answer = ctypes.create_string_buffer(176)
            ours.dsp_licence_answer(answer, nonce, address, key)
            assert answer.raw == bytes(stock.uc.mem_read(reply, 176)), f'reply case {i}'
    print('PASS: 256 transforms and 256 complete licence answers match stock 1.0.4.12 in Unicorn')


def renode():
    """Run the stock routines on a minimal Cortex-M55 without booting the AP."""
    platform = """cpu: CPU.CortexM @ sysbus
    cpuType: "cortex-m55"
    nvic: nvic
nvic: IRQControllers.NVIC @ sysbus new Bus.BusPointRegistration { address: 0xE000E000; cpu: cpu }
    systickFrequency: 16000
    IRQ -> cpu@0
itcm: Memory.MappedMemory @ sysbus 0x00100000
    size: 0x10000
stock: Memory.MappedMemory @ sysbus 0x10190000
    size: 0x9f0000
psram: Memory.MappedMemory @ sysbus 0x18000000
    size: 0x800000
ram: Memory.MappedMemory @ sysbus 0x20000000
    size: 0x40000
"""
    # Stub the diagnostic logger in modeled RAM so the stock never prints
    # input. Keep the stock transform, builder and address getter intact.
    script = f"""mach create
machine LoadPlatformDescription @model.repl
sysbus LoadBinary @{STOCK.resolve()} 0x10190000
sysbus WriteDoubleWord 0x105d3c2c 0x47702000
sysbus LoadELF @check.elf
cpu VectorTableOffset 0x20000000
emulation RunFor "0.2"
sysbus ReadDoubleWord 0x20020000
q
"""
    linker = """ENTRY(reset)
SECTIONS {
    .itcm 0x001000a0 : { KEEP(*(.stock_memcpy)) }
    .vectors 0x20000000 : { KEEP(*(.vectors)) }
    .text : { *(.text*) *(.rodata*) *(.data*) }
}
"""
    launcher = Path(os.environ.get('RENODE', ROOT / 'build/d1-renode')).resolve()
    with tempfile.TemporaryDirectory(dir=ROOT / 'build', prefix='d2-licence-renode-') as tmp:
        path = Path(tmp)
        (path / 'model.repl').write_text(platform)
        (path / 'check.resc').write_text(script)
        (path / 'memory.ld').write_text(linker)
        subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m55', '-mthumb', '-mfloat-abi=soft',
                        '-std=c99', '-Os', '-ffreestanding', '-fno-builtin', '-nostdlib',
                        '-I', ROOT / 'bsp', '-I', HERE.parent / 'audio/shim', '-T', 'memory.ld',
                        HERE / 'licence_renode.c', ROOT / 'bsp/dsp_licence.c', '-o', 'check.elf'],
                       cwd=tmp, check=True)
        output = subprocess.check_output([launcher, '--disable-gui', '--console', '--plain', '-e', 'include @check.resc'],
                                         cwd=tmp, stderr=subprocess.STDOUT, text=True, timeout=30)
        if '0x00000100' not in output.splitlines():
            raise SystemExit(output)
    print('PASS: 256 transforms and 256 complete licence answers match stock 1.0.4.12 in Renode')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--renode', action='store_true', help='run without Unicorn')
    renode() if parser.parse_args().renode else unicorn()
