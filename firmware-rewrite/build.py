"""Build the standalone BEST1700 AP and its Renode loader manifest."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess


ROOT = Path(__file__).resolve().parent


def write_sim_image(out, data):
    image_dir = out / 'sim-image'
    image_dir.mkdir()
    # The simulator keys the AP entry on the stock manifest filename.
    image = image_dir / 'nuttx_ap.bin'
    image.write_bytes(data)
    manifest = [{'Name': image.name, 'Size': len(data), 'Md5': hashlib.md5(data).hexdigest(),
                 'BurnMode': 1, 'BurnAddr': '0', 'BurnPath': ''}]
    (image_dir / 'OtaFileInfo.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(f'{image}: {len(data):,} bytes, SHA-256 {hashlib.sha256(data).hexdigest()}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=ROOT / 'build/ap-lab')
    parser.add_argument('--objcopy', default=shutil.which('llvm-objcopy') or 'llvm-objcopy-18')
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)

    flags = ['--target=arm-none-eabi', '-mcpu=cortex-m55', '-mthumb', '-mfloat-abi=soft',
             '-ffreestanding', '-fno-builtin', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
             '-Os', '-Wall', '-Wextra', '-Werror']
    objects = []
    for source in ('start.S', 'main.c', 'best1700_io.c'):
        source = ROOT / 'src' / source
        obj = out / (source.stem + '.o')
        subprocess.run(['clang', *flags, '-c', source, '-o', obj], check=True)
        objects.append(obj)

    elf = out / 'ap-lab.elf'
    subprocess.run(['ld.lld', '--no-undefined', '--fatal-warnings', '-T', ROOT / 'link.ld',
                    '-Map', out / 'ap-lab.map', '-o', elf, *objects], check=True)
    binary = out / 'ap-lab.bin'
    subprocess.run([args.objcopy, '-O', 'binary', elf, binary], check=True)
    write_sim_image(out, binary.read_bytes())


if __name__ == '__main__':
    main()
