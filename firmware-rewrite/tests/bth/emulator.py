"""Run the D5 release/refusal with the BTH CPU halted in Renode."""

import argparse
import json
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'dsp'))
from emulator import BOOT, CLOCK_HANDOFF, STOCK, verify, verify_clock_hold


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('ready', 'board', 'waiting', 'mpu', 'table'))
    parser.add_argument('image', type=Path)
    parser.add_argument('out', type=Path)
    args = parser.parse_args()

    out = args.out.resolve()
    out.mkdir(parents=True)
    firmware = out / 'firmware'
    firmware.mkdir()
    image = args.image.resolve() / 'sim-image/nuttx_ap.bin'
    manifest = json.loads((image.parent / 'OtaFileInfo.json').read_text())
    manifest.extend(row for row in json.loads((STOCK / 'OtaFileInfo.json').read_text())
                    if row['Name'] in ('nuttx_audio.bin', 'smf.json'))
    for row in manifest:
        name = row['Name']
        shutil.copyfile((image.parent if name == image.name else STOCK) / name, firmware / name)
    (firmware / 'OtaFileInfo.json').write_text(json.dumps(manifest))
    pcm = out / 'samples.pcm'
    pcm.write_bytes(struct.pack('<5h', 1024, -768, 512, -256, 128) * 160)
    symbols = subprocess.check_output(['arm-none-eabi-nm', args.image.resolve() / 'ap-nuttx.elf'],
                                      text=True, timeout=10)
    ladder = int(re.search(r'^([0-9a-f]+) T dsp_ladder$', symbols, re.M)[1], 16)
    monitor = out / 'parts.resc'
    publish = '; publishTable: true' if args.mode == 'table' else ''
    monitor.write_text('\n'.join([
        f'include @{HERE.parent / "audio/Microphones.cs"}',
        f'include @{HERE / "Audit.cs"}',
        'machine LoadPlatformDescriptionFromString "codec: Miscellaneous.Microphones @ sysbus 0x50300000"',
        'machine LoadPlatformDescriptionFromString "d5audit: Miscellaneous.BthFirstRungAudit @ sysbus 0x5ffff000'
        f' {{ cpu: cpu; aon: aonCmu{publish} }}"',
        f'sysbus.codec Load @{pcm}',
        'sysbus WriteDoubleWord 0x400001ac 0x80',
        *CLOCK_HANDOFF,
        'sysbus WriteDoubleWord 0x400800c8 0x1300',
        'sysbus WriteDoubleWord 0x28000000 0xbe57ec1c',
        'sysbus WriteDoubleWord 0x283ff000 0x0002ba80',
        'sysbus WriteDoubleWord 0x283bf000 0x01234567',
        'cpu PerformanceInMips 40',
        f'''cpu AddHook {ladder:#x} "machine['sysbus.d5audit'].Flush()"''',
    ]) + '\n')
    run = out / 'machine'
    subprocess.run([sys.executable, '-B', BOOT, firmware, '--output', run, '--monitor-script', monitor,
                    '--milliseconds', '3000' if args.mode == 'mpu' else '40000'], check=True, timeout=210)
    uart = (run / 'uart0.log').read_text(errors='replace')
    log = [line for line in uart.splitlines() if line.startswith('D5 ')]
    print('\n'.join(log))
    assert not any(line.startswith('D5 kws ') for line in log), 'BTH never reached first-rung up'
    phase, pre, live, post, pre_store, live_store, post_store, releases, stops = [
        int(i) for i in (run / 'd5-counts.txt').read_text().split()]
    print(f'D5 audit phase={phase} NOR reads={pre}/{live}/{post} controller stores={pre_store}/{live_store}/{post_store} '
          f'release={releases} verified={stops}')
    assert live == live_store == 0
    if args.mode == 'mpu':
        assert 'D5 MPU probe begin closed=1' in uart
        returned = 'D5 MPU probe store returned' in uart
        assert returned and pre_store >= 1 or not returned and 'R8-BOOT: fault' in uart
        print('PASS: MPU ' + ('allowed a closed-row store in Renode' if returned else 'faulted on the closed-row store in Renode'))
        return
    if args.mode in ('ready', 'board', 'table'):
        rows = re.findall(r'^D5 step=(\d+) result=(\S+) errno=(-?\d+) ms=(\d+)$', uart, re.M)
        assert [(int(n), state, int(error)) for n, state, error, _ in rows] == [
            *((i, 'ok', 0) for i in range(8)), (8, 'stop', -110)]
        assert int(rows[-1][-1]) - int(rows[-2][-1]) <= (1200 if args.mode == 'table' else 10100)
        if args.mode == 'table':
            assert 'D5 virtio ids=00000001/00000002 ' in uart and 'D5 link phase=ready errno=-110' in uart
        else:
            assert 'D5 link phase=resource errno=-110' in uart
        assert 'D5 stop verified=1 fence=0' in uart and 'status=match' in uart
        assert (phase, pre, post, pre_store, post_store, releases, stops) == (2, 270338, 270336, 2, 2, 1, 1)
    else:
        assert re.search(r'^D5 no release reason=board-hook errno=-110 waited_ms=10[01]\d\d$', uart, re.M)
        assert 'D5 step=1' not in uart and 'D5 release' not in uart
        assert phase == pre == post == pre_store == post_store == releases == stops == 0
    assert uart.index('D5 step=') < uart.index('D1 rung=01 ')
    verify_clock_hold(uart, 2)          # the boot ladder and the hook's cold start, as in the DSP test
    verify(run, image)
    print(f'PASS: D5 {args.mode}, zero accesses in the release interval and the existing D3 proof')


if __name__ == '__main__':
    main()
