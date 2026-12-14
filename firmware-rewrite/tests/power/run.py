"""python3 run.py [--host-only]: the tests of bsp/power.c, charge.c, motion.c and i2c.c.

The host tests need only a C compiler. The comparison with the stock code needs arm-none-eabi-gcc, the owner's stock images
in .local (see tests/display/harness.py) and `pip install unicorn capstone pyelftools`."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'


SWITCHES = ['-DCHARGE_WRITES=1', '-DPOWER_OFF=1', '-DBOOT_ALLOW_CONFIRM=1']          # what an image that stays may have


def host(directory, name, sources, *flags):
    program = Path(directory, name + str(len(flags)))
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-g', '-fsanitize=address,undefined', '-DBSP_HOST',
                    '-DBSP_TEST', *flags, f'-I{BSP}', HERE / f'{name}.c', *(BSP / source for source in sources), '-lm', '-o', program],
                   check=True)
    subprocess.run([program], check=True)
    return program


def nothing_left(directory):
    """Which code is in which image. Charging is in every trial image, for boot_stuck(); test_power.c shows that its gate holds."""
    built = {name: subprocess.run(['cc', '-std=gnu11', '-c', '-DBSP_HOST', '-DBSP_TEST', *flags, f'-I{BSP}', BSP / 'charge.c', '-o',
                                   Path(directory, 'one.o')], capture_output=True).returncode == 0 for name, flags in
             (('a trial', []), ('a trial with --charge-writes', ['-DCHARGE_WRITES=1']))}
    if built != {'a trial': True, 'a trial with --charge-writes': False}:
        sys.exit(f'FAIL: {built}')
    stays, charge, off = ['-DBOOT_ALLOW_CONFIRM=1'], {'charge_pass', 'charge_status', 'charge_allowed'}, {'charge_cut_off', 'power_pmu_off', 'charge_allowed'}
    for flags, wanted in (([], charge), (['-DPOWER_OFF=1'], charge | off), (stays, set()), ([*stays, '-DCHARGE_WRITES=1'], charge),
                          ([*stays, '-DPOWER_OFF=1'], off), (SWITCHES, charge | off)):
        found = set()
        for source in ('charge.c', 'power.c'):
            subprocess.run(['cc', '-std=gnu11', '-c', '-DBSP_HOST', '-DBSP_TEST', *flags, f'-I{BSP}', BSP / source, '-o', Path(directory, 'one.o')], check=True)
            found |= {line.split()[-1].lstrip('_') for line in subprocess.run(['nm', Path(directory, 'one.o')], check=True, capture_output=True,
                                                                             text=True).stdout.splitlines() if ' T ' in line}
        found = {name for name in found if name.startswith('charge_') or name == 'power_pmu_off'}
        if found != wanted:
            sys.exit(f'FAIL: built with {flags} there is {found}, wanted {wanted}')
    print('PASS: an image that stays has charging and switching off only with their switches; a trial has charging, and switching off with its switch')


def main():
    with tempfile.TemporaryDirectory() as directory:
        elf = Path(directory, 'ours.elf')
        tester = host(directory, 'test_power', ('power.c', 'charge.c', 'motion.c', 'i2c.c', 'sleep.c'))
        host(directory, 'test_power', ('power.c', 'charge.c', 'motion.c', 'i2c.c', 'sleep.c'), '-DPOWER_OFF=1')
        host(directory, 'test_charge', ('power.c', 'charge.c'), *SWITCHES)
        host(directory, 'test_charge', ('power.c', 'charge.c'), '-DPOWER_OFF=1')
        nothing_left(directory)
        if '--host-only' in sys.argv:
            return
        subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m7', '-mfloat-abi=hard', '-mfpu=fpv5-d16', '-mthumb', '-std=gnu11', '-O2',
                        '-ffreestanding', '-fno-builtin', '-nostdlib', '-Wall', '-Wextra', '-Werror', '-DBSP_TEST', *SWITCHES,
                        f'-I{HERE / "shim"}', f'-I{BSP}', '-T', HERE.parent / 'display/target.ld', HERE / 'target.c',
                        *(BSP / source for source in ('display.c', 'input.c', 'power.c', 'charge.c', 'motion.c', 'i2c.c')), '-lgcc', '-o', elf],
                       check=True)
        path = os.pathsep.join(filter(None, [str(HERE.parent / 'display'), os.environ.get('PYTHONPATH')]))
        subprocess.run([sys.executable, HERE / 'compare.py', elf, tester], check=True, env={**os.environ, 'PYTHONPATH': path,
                       'PYTHONDONTWRITEBYTECODE': '1'})
        subprocess.run([sys.executable, HERE / 'sleep_compare.py'], check=True, env={**os.environ, 'PYTHONPATH': path, 'PYTHONDONTWRITEBYTECODE': '1'})
        subprocess.run([sys.executable, HERE / 'wp_compare.py'], check=True, env={**os.environ, 'PYTHONPATH': path, 'PYTHONDONTWRITEBYTECODE': '1'})


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
