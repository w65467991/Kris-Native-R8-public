#!/usr/bin/env python3
"""python3 run.py [--host-only]: the tests of bsp/audio*.c that need neither an emulator nor the glasses.

  fir.py            the low pass in audio.c
  test_sound.c      filters, mixing, voice detection, levels; the driver on registers that are memory
  test_stream.c     type 58 requests, type 59 messages, the queue's bound, failures; with the real encoder
  app.swift         the messages read and decoded by the app's own source files (lens-native beside the repository; macOS)
  registers.py      our register accesses against the stock's, and hardware that does not answer

--host-only leaves out the last one, which needs arm-none-eabi-gcc, the owner's stock image (RAYNEO_LOCAL, see
tests/display/harness.py) and `pip install unicorn capstone pyelftools`. cost.py measures the encoder's share of the processor."""
import os
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TESTS = HERE.parent
BSP = TESTS.parent / 'bsp'
APP = Path(os.environ.get('LENS_NATIVE', HERE.parents[3] / 'lens-native'))
APP_FILES = [APP / 'ios/LensCore/Sources/LensCore/Voice' / name for name in ('OpusCodec.swift', 'OpusEncodeCheck.swift')] + [
    APP / 'swift/GlassesKit/Sources/GlassesKit/RNLink' / name for name in ('MicWire.swift', 'Envelope.swift', 'Bytes.swift')]
WARNINGS = ['-Wall', '-Wextra', '-Wno-missing-field-initializers', '-Werror']


def run(*command, **options):
    subprocess.run([str(x) for x in command], check=True, **options)


def main():
    with tempfile.TemporaryDirectory() as name:
        build = Path(name)
        host = ['cc', '-std=gnu11', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-DBSP_HOST', '-DBSP_TEST', f'-I{BSP}']
        run(sys.executable, HERE / 'fir.py')
        run(*host, '-O1', *WARNINGS, HERE / 'test_sound.c', '-lm', '-o', build / 'test_sound')
        run(build / 'test_sound')
        run(*host, '-O1', *WARNINGS, '-DBSP_DSP=1', '-DBSP_BTH=1', HERE / 'test_sound.c', '-lm', '-o', build / 'test_bth_sound')
        run(build / 'test_bth_sound')
        run(*host, '-O2', '-w', '-c', BSP / 'audio_opus.c', '-o', build / 'opus.o')
        run(*host, '-O1', *WARNINGS, HERE / 'test_stream.c', build / 'opus.o', '-lm', '-o', build / 'test_stream')
        run(build / 'test_stream', build)
        if shutil.which('swiftc') and all(f.exists() for f in APP_FILES):
            (build / 'main.swift').write_bytes((HERE / 'app.swift').read_bytes())           # the name that may hold statements
            run('swiftc', '-O', '-suppress-warnings', '-o', build / 'app', build / 'main.swift', HERE / 'app_rest.swift', *APP_FILES)
            run(build / 'app', build)
        else:
            print('app.swift: NOT RUN, needs swiftc and', APP)
        if '--host-only' in sys.argv:
            return
        # As NuttX compiles it. Without the DSP multiplications the encoder takes a fifth longer and nothing else would say so.
        run('arm-none-eabi-gcc', '-march=armv8.1-m.main', '-mthumb', '-mfloat-abi=soft', '-std=gnu11', '-Os', '-ffreestanding', '-fno-builtin', '-w',
            f'-I{HERE / "shim"}', f'-I{TESTS / "display/shim"}', f'-I{BSP}', '-c', BSP / 'audio_opus.c', '-o', build / 'opus-arm.o')
        listing = subprocess.run(['arm-none-eabi-objdump', '-d', '-m', 'armv7e-m', build / 'opus-arm.o'], check=True, capture_output=True, text=True).stdout
        fast = len(re.findall(r'\tsm(?:ul|la)[bwt][bt]\t', listing))
        print('audio_opus.c for the chip:', fast, 'DSP multiplications')
        if fast < 300:
            sys.exit('audio_opus.c for the chip: the DSP multiplications are missing')
        elf = build / 'ours.elf'
        run('arm-none-eabi-gcc', '-mcpu=cortex-m7', '-mthumb', '-mfloat-abi=hard', '-mfpu=fpv5-d16', '-std=gnu11', '-O2', '-ffreestanding',
            '-fno-builtin', '-nostdlib', *WARNINGS, '-DBSP_TEST', f'-I{HERE / "shim"}', f'-I{TESTS / "display/shim"}', f'-I{BSP}',
            '-T', TESTS / 'display/target.ld', HERE / 'target.c', BSP / 'audio.c', BSP / 'input.c', BSP / 'display.c', '-lgcc', '-o', elf)
        path = os.pathsep.join(filter(None, [str(TESTS / 'display'), os.environ.get('PYTHONPATH')]))
        run(sys.executable, HERE / 'registers.py', elf, env={**os.environ, 'PYTHONPATH': path, 'PYTHONDONTWRITEBYTECODE': '1'})


if __name__ == '__main__':
    try:
        main()
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
