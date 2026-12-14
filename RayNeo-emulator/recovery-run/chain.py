"""Run the stock recovery as second-stage loader in Renode, boot after boot, with flash kept between boots."""

import json
import os
import shutil
import signal
import struct
import subprocess
import time
from pathlib import Path

import flashimage as fi

HERE = Path(__file__).resolve().parent
MODEL = HERE.parent / 'platform-recovery'
RENODE = Path(os.environ.get('RENODE', str(Path(__file__).resolve().parents[3] / '.local/renode/Renode.app/Contents/MacOS/renode')))
BOOTMODE_OTA, BOOTMODE_REBOOT = 0x800000, 0x10000
SLOT, SLOT_SIZE = 0x40000, 0xa0000
AP_ENTRY = 0x10190010

LOOP = '''
import System, clr
from Antmicro.Renode.Core import EmulationManager
from Antmicro.Renode.Time import TimeInterval
from Antmicro.Renode.Extensions.Utilities import UartFileBackendExtensions
run = System.Environment.GetEnvironmentVariable('RAYNEO_RUN')
def mc_uart_to_file():
    UartFileBackendExtensions.CreateFileBackend(monitor.Machine['sysbus.uart0'], System.IO.Path.Combine(run, 'uart0.log'), True)
def mc_run_boot(limit, step):
    emulation = EmulationManager.Instance.CurrentEmulation
    machine = monitor.Machine
    chip = machine['sysbus.norControl']
    elapsed = 0
    while elapsed < limit and chip.StopReason == '':
        emulation.RunFor(TimeInterval.FromMilliseconds(step))
        elapsed += step
    chip.EndBoot()
    bus, path = machine.SystemBus, System.IO.Path.Combine
    cpu = machine['sysbus.cpu']
    out = path(run, 'out')
    System.IO.Directory.CreateDirectory(out)
    System.IO.File.WriteAllBytes(path(out, 'nor.bin'), bus.ReadBytes(0x30000000, 0x1000000))
    System.IO.File.WriteAllBytes(path(out, 'bth-nor.bin'), bus.ReadBytes(0x28000000, 0x400000))
    machine['sysbus.nandControl'].SaveState(path(out, 'nand.dat'))
    System.IO.File.WriteAllBytes(path(out, 'sram.bin'), bus.ReadBytes(0x21100000, 0x200000))
    System.IO.File.WriteAllText(path(run, 'end.txt'), '%s|%d|0x%08x|%d|0x%08x|%d' % (chip.StopReason, elapsed, cpu.PC.RawValue,
        cpu.ExecutedInstructions, bus.ReadDoubleWord(0x40080038), chip.FlashOperations))
'''


def stop(number, _):
    raise SystemExit(128 + number)                       # so that boot() still ends its own Renode


for number in (signal.SIGTERM, signal.SIGALRM, signal.SIGHUP):
    signal.signal(number, stop)


def boot(state, out, *, bootmode=0, sram=None, milliseconds=60000, cut=None, extra=(), step=20, phone=None, env=None):
    """One boot. state: dict of paths nor / bth / nand. Returns the report; new flash in out/out."""
    out = Path(out).resolve()
    out.mkdir(parents=True, exist_ok=False)
    nor_file, bth_file, nand_file = (Path(state[key]).resolve() for key in ('nor', 'bth', 'nand'))    # read only, the new state goes to out/out
    nor = nor_file.read_bytes()
    if fi.words(nor, fi.OTA_INFO + 4, 1)[0] == 0x5a5a5a5a:
        raise NotImplementedError('the second recovery slot needs the NOR remap, which this runner does not set up')
    entry, stack = entry_point(nor[SLOT:SLOT + SLOT_SIZE])
    shutil.copyfile(MODEL / 'best1700-recovery.repl', out / 'board.repl')
    models = sorted(MODEL.glob('*.cs'), key=lambda p: (p.name != 'BoardPower.cs', p.name))
    lines = []
    for model in models:
        shutil.copyfile(model, out / model.name)
        lines.append(f'include @{model.name}')
    (out / 'loop.py').write_text(LOOP)
    lines += ['include @loop.py', 'mach create "glasses"', 'machine LoadPlatformDescription @board.repl',
              'machine SetSerialExecution true', 'emulation SetGlobalQuantum "0.001"',
              'cpu PerformanceInMips 24', 'apc1 PerformanceInMips 3', 'bth PerformanceInMips 3',
              f'sysbus LoadBinary @{nor_file} 0x30000000', f'sysbus LoadBinary @{bth_file} 0x28000000', f'nandControl LoadState @{nand_file}']
    if sram:
        lines.append(f'sysbus LoadBinary @{Path(sram).resolve()} 0x21100000')
    if bootmode:
        lines.append(f'sysbus WriteDoubleWord 0x40080038 {bootmode:#x}')
    if cut:
        lines.append(f'norControl CutPower "{cut}"')
    lines += [f'cpu SP {stack:#x}', f'cpu PC {entry | 1:#x}', 'uart_to_file',
              f'''cpu AddHook {AP_ENTRY:#x} "machine['sysbus.norControl'].Note('AP entered'); cpu.RemoveHooksAt({AP_ENTRY})"''', *extra, f'run_boot {milliseconds} {step}']
    (out / 'boot.resc').write_text('\n'.join(lines) + '\n')
    started = time.time()
    with (out / 'renode.log').open('w') as log:
        process = subprocess.Popen([str(RENODE), '--disable-gui', '--console', '--plain', '-e', 'include @boot.resc; quit'], cwd=out,
                                   env=dict(os.environ, RAYNEO_RUN=str(out), **(env or {})), stdin=subprocess.DEVNULL, stdout=log,
                                   stderr=subprocess.STDOUT)
        # Other benches run Renode with the same command line: stop this one only by this number, never by name.
        (out / 'renode.pid').write_text(str(process.pid))
        try:
            if process.wait(timeout=1100):
                raise RuntimeError(f'Renode ended with {process.returncode}, see {out}/renode.log')
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            (out / 'renode.pid').rename(out / 'renode.ended')
    if not (out / 'end.txt').is_file():
        raise RuntimeError(f'boot did not end cleanly, see {out}/renode.log')
    reason, elapsed, pc, instructions, mode, ops = (out / 'end.txt').read_text().split('|')
    after = (out / 'out/nor.bin').read_bytes()
    report = {'end': reason or 'time-limit', 'ms': int(elapsed), 'pc': pc, 'instructions': int(instructions),
              'bootmode_in': f'{bootmode:08x}', 'bootmode_out': mode, 'flash_ops': int(ops), 'cut': cut,
              'before': fi.validation(nor), 'after': fi.validation(after), 'host_s': round(time.time() - started, 1)}
    (out / 'report.json').write_text(json.dumps(report, indent=1))
    return report


def entry_point(image):
    literal = 0x14 + 4 * image[16]
    target, stack = struct.unpack_from('<II', image, literal)
    if image[:4] != fi.MAGIC or target != 0x10040015:
        raise ValueError('no recovery image in the slot')
    return 0x10040010, stack


def state_of(folder):
    folder = Path(folder)
    return {'nor': folder / 'nor.bin', 'bth': folder / 'bth-nor.bin', 'nand': folder / 'nand.dat'}
