#!/usr/bin/env python3
"""Tests of bsp/display.c, input.c and i2c.c that need neither an emulator nor the glasses.

  1. test_logic.c      pure logic, on this computer, with sanitizers
  2. wheel_logic.py    wheel steps against executable models of the stock readers
  3. stock_logic.py    the same logic against the stock's functions
  4. compare.py        register accesses against the stock's
  5. test_faults.py    hardware that does not answer
                       and BTH ownership and readiness, with a separate driver build
  6. boot2_pins.py     the pins after a bare chip reset: the owner's second-stage loaders, then our first instructions

3, 4 and 6 need the owner's stock images (RAYNEO_LOCAL, default .local beside the checkout). Needs cc, arm-none-eabi-gcc,
llvm-objdump and pip install unicorn pyelftools. The emulator test is emulator_ui.py.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'
SOURCES = [BSP / 'display.c', BSP / 'input.c', BSP / 'i2c.c']


def run(*command, **environment):
    print('\n==', ' '.join(Path(str(c)).name for c in command[:3]), flush=True)
    return subprocess.run([str(c) for c in command], env=dict(os.environ, **environment)).returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--build', type=Path, default=HERE.parents[1] / 'build/display-tests')
    parser.add_argument('--verbose', action='store_true', help='list the explained differences')
    options = parser.parse_args()
    build = options.build.resolve()
    build.mkdir(parents=True, exist_ok=True)
    host = ['cc', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-DBSP_TEST', '-DBSP_HOST', f'-I{BSP}', HERE / 'host.c', *SOURCES]
    target = ['-std=gnu11', '-O2', '-ffreestanding', '-nostdlib', '-fno-builtin', '-mcpu=cortex-m7', '-mthumb',
              '-mfloat-abi=hard', '-mfpu=fpv5-d16', '-Wall', '-Wextra', '-Werror', '-DBSP_TEST', '-DDISPLAY_SYSFREQ_TEST', f'-I{HERE / "shim"}', f'-I{BSP}', HERE / 'target.c',
              *SOURCES, BSP / 'sysfreq.c', '-T', HERE / 'target.ld']
    bth = build / 'bth-drivers.elf'
    for command in ([*host, '-fsanitize=address,undefined', HERE / 'test_logic.c', '-lm', '-o', build / 'test_logic'],
                    [*host, '-shared', '-fPIC', '-lm', '-o', build / 'logic.so'],
                    ['arm-none-eabi-gcc', *target, '-o', build / 'drivers.elf', '-lgcc'],
                    ['arm-none-eabi-gcc', f'-I{HERE.parent / "power/shim"}', *target,
                     '-DBSP_BTH=1', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
                     BSP / 'board.c', BSP / 'motion.c', '-o', bth, '-lgcc']):
        subprocess.run([str(c) for c in command], check=True)
    failed = [name for name, code in (
        ('test_logic', run(build / 'test_logic')),
        ('wheel_logic', run(sys.executable, HERE / 'wheel_logic.py', build / 'logic.so')),
        ('stock_logic', run(sys.executable, HERE / 'stock_logic.py', build / 'logic.so')),
        ('compare', run(sys.executable, HERE / 'compare.py', *['--verbose'] * options.verbose, BSP_ELF=str(build / 'drivers.elf'))),
        ('test_faults', run(sys.executable, HERE / 'test_faults.py', BSP_ELF=str(build / 'drivers.elf'), BSP_BTH_ELF=str(bth))),
        ('boot2_pins', run(sys.executable, HERE / 'boot2_pins.py', *['--verbose'] * options.verbose))) if code]
    print('\nFAILED: ' + ', '.join(failed) if failed else '\nall passed')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
