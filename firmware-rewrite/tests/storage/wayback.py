#!/usr/bin/env python3
"""The owner's way to our firmware and back, in one piece, in Renode: the firmware in service (--old, revision 108 by default; 107 before) takes our package
from the app's installer, the stock recovery installs it, our image runs, and the old firmware comes back. "107" below stands for whichever --old is.

wayback.py WORK STEP [STEP ...] [--package ZIP] [--lensctl FILE]       (Python of lens-native/bench/.venv)

    trial:  start settle take install trial rollback again [reads]      the image gives itself up after its 300 or 600 s
    stay:   start settle take install stay reinstall final              the image that may stay takes 107 from the app's installer
            --package is what `take` sends (ours); `stay` sends --old, revision 107
    refused: start settle take install trialsend rollback again [reads]   as trial, but during it the phone sends --old: a trial image that is not
            stuck must refuse it and write nothing; the trial ends as always
    reads, readback: 108 once more, after `again` or `final`, with `lensctl storage` (its read-only test ops: chips, our record in RAM, the
            backup's MD5s, the NOR below the AP); the step ends when that is through
    --glasses DIR: `start` takes the loader, both recovery slots, ota_info and the validation block from these files, read out of a pair of
            glasses (nor-loader.bin, nor-ota.bin, nor-ota_b.bin, nor-ota_info.bin, nor-validation.bin), instead of making them
    low:    start settle take install low charged late                  as stay, but the battery falls to 21 % during the transfer: nothing is installed, the
            package waits, the glasses are switched off, start charged, and the phone, sending the same package again, is asked for nothing

Every step but `start` is one boot: it begins at the first instruction of the stock second stage (recovery image 1.0.7.22) and ends with a reset of the chip or
the step's time. It takes flash, RAM and the boot-mode word exactly as the step before left them, from that step's folder, and nobody changes a byte in between:
WORK/handover.txt has the SHA-256 of every file at the end of one step and at the beginning of the next. `start` is the only thing made by hand, and 107 runs
on it once (`settle`) before anything counts: glasses with 107 installed and confirmed and its package in nand_ota (recovery-run/start.py).

After each step NOR, the Bluetooth core's NOR and the NAND are compared with those before it, by partition and by file. A change in a partition the step has
no business in is an error. So a run can be split anywhere between two steps, which is how it fits into turns of 20 minutes.

What does not go from step to step because the model does not keep it: PSRAM, the registers of the PMU, the gauge and the sensors, the Bluetooth core's RAM.

Times are the emulator's own unless "host" stands beside them.

Takes no lock: whoever starts it holds the one for the emulator.
"""

import argparse
from contextlib import contextmanager
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile

ROOT = Path(__file__).resolve().parents[3]
BT = Path(__file__).resolve().parents[1] / 'bt'
LENS = ROOT.parent / 'lens-native'
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / 'RayNeo-emulator/recovery-run'))
import chain  # noqa: E402
import flashimage as fi  # noqa: E402
from littlefs import LittleFS  # noqa: E402
from littlefs.context import UserContext  # noqa: E402
import start as glasses  # noqa: E402

OLD = LENS / 'firmware/build/rayneo-io-glassly-cfw-1.0.4.12-r108.ota.zip'      # read only
STOCK_BTH = 'a8f4594868bffbd3bc08a38d1f3899571608e2d57869d147de3d06f3e4f7a12a'
PORT = 47960
MTU = 515          # what the owner's phone and 107 agree on: 512 bytes in a write. 107 in the emulator agrees to 527 too, and then loses what is beyond 514 in each write
LOOP = chain.LOOP
FILES = 'nor.bin', 'bth-nor.bin', 'nand.dat', 'sram.bin'
NOR = ((0, 'bl'), (0x40000, 'recovery a'), (0xe0000, 'recovery b'), (0x180000, 'ota_info'), (0x188000, 'ota_flag'), (0x190000, 'ap'), (0xb80000, 'rn_log'),
       (0xbb0000, 'data'), (0xc10000, 'apc1'), (0xe10000, 'audio'), (0xfd0000, 'smf'), (0xfee000, 'user data'), (0xff2000, 'device'), (0xff8000, 'misc'), (0xffa000, 'bootinfo'),
       (0xffc000, 'factory'), (0x1000000, 'end'))

# What 107 needs of the model, as in lens-native/bench/boot.py: the speed of the core with its Bluetooth host, somebody who wears the glasses, the bus of BTH.
# The wear hook is in stock 1.0.4.12 code, which 107 and 108 leave as it is (the same bytes there in both)
BTH_BUS = '''bth AddHook 0x0c0008c4 "machine['sysbus.aonCmu'].MapBthPrivatePeripheralBus()"'''
OF_OLD = ['apc1 PerformanceInMips 24', BTH_BUS, 'uart0 SetWorn true',
          '''cpu AddHook 0x107a1cf8 "machine['sysbus.uart0'].RefreshWear(); cpu.RemoveHooksAt(0x107a1cf8)"''']
OURS = ['apc1 PerformanceInMips 24', 'bth PerformanceInMips 24', BTH_BUS]

# Where a step may change something. The settings and logs of 107 are in data, rn_log, misc, bootinfo, user data (two copies, with the phone it is bonded to),
# the last sector of the Bluetooth core's chip and nand_data; what it does with them is not our subject. The recovery and our image may touch none of them but nand_data.
OF_AP_OLD = {'data', 'rn_log', 'misc', 'bootinfo', 'user data', 'bth record', 'nand_data'}
STEPS = {           # name: before, seconds, for the model, who may write where, how it has to end
    'settle': ('start', 60, OF_OLD, OF_AP_OLD | {'nand_map'}, 'time-limit'),        # writes the first block map
    'take': ('settle', 1000, OF_OLD, OF_AP_OLD, 'reset:chip'),
    'install': ('take', 200, [], {'ap', 'apc1', 'audio', 'smf', 'bth', 'ota_flag', 'nand_data'}, 'reset:chip'),
    'trial': ('install', 640, OURS, {'ota_flag'}, 'reset:chip'),
    'trialsend': ('install', 640, OURS, {'ota_flag'}, 'reset:chip'),
    'rollback': ('trial', 200, [], {'ap', 'apc1', 'audio', 'smf', 'bth', 'ota_flag', 'nand_data'}, 'reset:chip'),
    'again': ('rollback', 90, OF_OLD, OF_AP_OLD | {'ota_flag'}, 'time-limit'),
    'stay': ('install', 1000, OURS, {'ota_flag', 'nand_data'}, 'reset:chip'),
    'reinstall': ('stay', 200, [], {'ap', 'apc1', 'audio', 'smf', 'bth', 'ota_flag', 'nand_data'}, 'reset:chip'),
    'low': ('install', 1000, OURS, {'ota_flag', 'nand_data'}, 'time-limit'),        # as stay, but the battery falls to 21 % on the way; then the glasses are switched off
    'charged': ('low', 400, OURS, {'nand_data'}, 'reset:chip'),                     # they start again, charged, and the phone sends the same package
    'late': ('charged', 200, [], {'ap', 'apc1', 'audio', 'smf', 'bth', 'ota_flag', 'nand_data'}, 'reset:chip'),     # the recovery
    'reads': ('again', 900, OF_OLD, OF_AP_OLD, 'time-limit'),
    'readback': ('final', 900, OF_OLD, OF_AP_OLD, 'time-limit'),
    'adopt': ('install', 180, OF_OLD, OF_AP_OLD | {'ota_flag', 'nand_ota'}, 'time-limit'),   # --package is a staying image (108 itself, repacked, or 109 over 108): it confirms and copies its package to nand_ota
    'final': ('reinstall', 150, OF_OLD, OF_AP_OLD | {'ota_flag', 'nand_ota'}, 'time-limit'),
}


HOST = {'adopt': 260, 'trialsend': 720, 'settle': 160, 'take': 750, 'install': 130, 'trial': 720, 'rollback': 180, 'again': 250, 'stay': 750, 'low': 750, 'charged': 300, 'late': 180, 'reinstall': 180, 'final': 350, 'reads': 800, 'readback': 800}    # seconds, generous: two emulators share the Mac


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def note(work, text):
    print(text, flush=True)
    with (work / 'handover.txt').open('a') as log:
        log.write(text + '\n')


GLASSES = {'nor-loader.bin': (0, 0x40000), 'nor-ota.bin': (0x40000, 0xa0000), 'nor-ota_b.bin': (0xe0000, 0xa0000), 'nor-ota_info.bin': (0x180000, 0x8000),
           'nor-validation.bin': (0x188000, 0x8000)}


REMAP = 0x401900b0


class SameSlots:
    """flashimage for the runner, which refuses to start when ota_info[4] = 0x5A5A5A5A: then the loader runs the second slot through the NOR remap,
    and the model has no remap. Used only when both slots hold the same bytes, so that every fetch finds what it would find through the remap."""
    def __getattr__(self, name):
        return getattr(fi, name)

    @staticmethod
    def words(nor, at, count):
        found = fi.words(nor, at, count)
        return (0xffffffff,) + tuple(found[1:]) if at == fi.OTA_INFO + 4 else found


def make_start(work, old, label, real=None):
    glasses.STOCK = old                                 # the installed firmware and the backup are those of --old
    folder = glasses.base(work / 'start')
    out = work / 'start/out'
    out.mkdir()
    spec = importlib.util.spec_from_file_location('bt_emulator', BT / 'emulator.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.flash(folder)                                # name and serial number, which the factory has put there; not its bond
    nor, device = bytearray((folder / 'nor.bin').read_bytes()), (folder / 'device.bin').read_bytes()
    nor[0xff2000:0xff2000 + len(device)] = device
    if real:
        for name, (at, size) in GLASSES.items():
            data = (real / name).read_bytes()
            if len(data) != size:
                raise SystemExit(f'{real / name}: {len(data)} bytes, not {size:#x}')
            nor[at:at + size] = data
        note(work, 'start: loader, both recovery slots, ota_info and validation block from ' + str(real) + ': ' +
             ', '.join(f'{name} {hashlib.md5(nor[at:at + size]).hexdigest()}' for name, (at, size) in GLASSES.items()))
    (out / 'nor.bin').write_bytes(nor)
    for name in ('bth-nor.bin', 'nand.dat'):
        (folder / name).rename(out / name)
    note(work, f'start: {label} installed and confirmed, its package as the backup in nand_ota, block {fi.validation(nor)}')


# ---- what changed ------------------------------------------------------------------------------------------

def load(folder):
    return (folder / 'nor.bin').read_bytes(), (folder / 'bth-nor.bin').read_bytes(), {p: d for p, d in fi.load_nand(folder / 'nand.dat').items() if d.strip(b'\xff')}


def read_files(pages, name):
    """{path: content}. Not the runner's own reader: 107 writes the limit for names it uses itself, 256, into the superblock, and that one knows 128
    and then returns a file named !mount. Here a partition that does not mount ends the run, so that nothing is compared with nothing."""
    first, count = fi.NAND[name]
    content = bytearray(b'\xff') * (count * 2048)
    for page, data in pages.items():
        if first <= page < first + count:
            content[(page - first) * 2048:(page - first + 1) * 2048] = data[:2048]
    fs = LittleFS(context=UserContext(buffer=content), block_size=0x20000, block_count=count // 64, read_size=2048, prog_size=2048, cache_size=8192,
                  lookahead_size=64, disk_version=0x20001, name_max=256, mount=False)
    try:
        fs.mount()
    except Exception as error:
        raise SystemExit(f'{name} does not mount: {error}')
    found = {}
    for base, _, names in fs.walk('/'):
        for item in names:
            path = f'{base.rstrip("/")}/{item}'
            with fs.open(path, 'rb') as stream:
                found[path] = stream.read()
    fs.unmount()
    return found


def files(pages, name):
    return {path: hashlib.md5(data).hexdigest()[:8] + f' {len(data)}' for path, data in read_files(pages, name).items()}


def changes(before, after):
    """{partition: text} for all that is different."""
    a, b, found = load(before), load(after), {}
    for (first, name), (end, _) in zip(NOR, NOR[1:]):
        count = sum(a[0][at:at + 4096] != b[0][at:at + 4096] for at in range(first, end, 4096))
        if count:
            found[name] = f'{count} sectors of 4 KB'
    for name, first, end in (('bth', 0, 0x3ff000), ('bth record', 0x3ff000, len(a[1]))):
        count = sum(a[1][at:at + 4096] != b[1][at:at + 4096] for at in range(first, end, 4096))
        if count:
            found[name] = f'{count} sectors of 4 KB'
    changed = {page for page in a[2].keys() | b[2].keys() if a[2].get(page) != b[2].get(page)}
    rows = {'nand_map': (0, 0x40), **fi.NAND}
    for name, (first, size) in rows.items():
        mine = {page for page in changed if first <= page < first + size}
        changed -= mine
        if mine:
            found[name] = f'{len(mine)} pages'
            if name != 'nand_map':
                old, new = files(a[2], name), files(b[2], name)
                moved = [f'{"+" if p not in old else "-" if p not in new else "~"}{p} ({new.get(p, old.get(p))})' for p in sorted(old.keys() | new.keys()) if old.get(p) != new.get(p)]
                found[name] += '; files: ' + (', '.join(moved) or 'the same')
    if changed:
        found['nand_spare'] = f'{len(changed)} pages'
    return found


def same_map(old, new):
    """The recovery copies the map of 107 into the next slot when it meets it for the first time. The same blocks, and what was there stays; only behind the
    last block its copy has other bytes than 0xff, which nobody reads."""
    def slots(pages):
        tables = [b''.join(pages[at + n][:2048] for n in (0, 1)) for at in range(0, 64, 2) if at in pages and at + 1 in pages]
        return [table for table in tables if table[:4] == b'DNAN']
    a, b = slots(old), slots(new)
    return b[:len(a)] == a and len(b) == len(a) + 1 and a[-1][16:0x128 + 2 * 1003] == b[-1][16:0x128 + 2 * 1003] \
        and struct.unpack_from('<I', b[-1], 8)[0] == struct.unpack_from('<I', a[-1], 8)[0] + 1


def holds(nor, bth, package):
    """Problems, if what the recovery writes to the two NOR chips is not this package's."""
    problems = []                                       # a package that lists only some images: the others are not its business
    for name, at in fi.INSTALLED.items():
        if not (package / name).exists():
            continue
        data = (package / name).read_bytes()
        if nor[at + 4:at + len(data)] != data[4:]:
            problems.append(f'{name} in NOR is not that of {package.name}')
    data = (package / 'nuttx_bth.bin').read_bytes() if (package / 'nuttx_bth.bin').exists() else None
    at = data and struct.unpack_from('<I', data, len(data) - 4)[0] - 0x28000000
    if data and bth[at + 4:at + len(data)] != data[4:]:
        problems.append(f'nuttx_bth.bin is not that of {package.name}')
    if nor[fi.AP:fi.AP + 4] != fi.MAGIC:
        problems.append('the AP has no boot word')
    return problems


def whole(pages, name, folder, package):
    """Problems, if the package in this NAND folder is not complete."""
    problems, found = [], read_files(pages, name)
    for path, data in fi.package(package).items():
        if found.get(f'{folder}/{path}') != data and path != 'OtaFileInfo.json':
            problems.append(f'{name}{folder}/{path}: {"missing" if f"{folder}/{path}" not in found else "not that of " + package.name}')
    if f'{folder}/OtaFileInfo.json' not in found:
        problems.append(f'{name}{folder}: no manifest')
    return problems


# ---- one boot ----------------------------------------------------------------------------------------------

@contextmanager
def phone_link(folder, port):
    """The phone of the Bluetooth tests. Its run folder is beside the step's, which the runner makes itself."""
    with tempfile.TemporaryDirectory(prefix='rn-') as place, socket.socket(socket.AF_UNIX) as listener:
        path = str(Path(place) / 'hci')
        listener.bind(path)
        listener.listen(1)
        folder.mkdir()
        (folder / 'machine').symlink_to('.')
        with (folder / 'phone.log').open('w') as log:
            phone = subprocess.Popen([sys.executable, '-B', str(BT / 'phone.py'), str(listener.fileno()), str(folder), '--port', str(port), '--mtu', str(MTU)],
                                     pass_fds=(listener.fileno(),), stdout=log, stderr=log)
            try:
                yield path
            finally:
                phone.terminate()
                try:
                    phone.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    phone.kill()
                    phone.wait()


def installer(folder, lensctl, port, stop, arguments, confirmed, battery=None):
    """The app's installer, once the phone listens. If it fails the step ends, with the flash as it is then.
    confirmed: ask as the app does after an installation, until the image says that it stays; before that the installer would send nothing."""
    record, limit = folder / 'shim.jsonl', time.time() + 120
    while time.time() < limit and not (record.exists() and '"listening"' in record.read_text()):
        time.sleep(0.5)
    begin, code, rounds = time.time(), 0, 0

    def run(words, name):
        with (folder / name).open('a') as log:
            log.write(f'---- {time.time() - begin:.0f} s: bench-flash {" ".join(words)}\n')
            log.flush()
            return subprocess.run([str(lensctl), 'bench-flash', '--port', str(port), *words], stdout=log, stderr=log, timeout=1000).returncode

    while confirmed and not code and '"OtaValidationConfirmed":true' not in (folder / 'asked.txt').read_text() if rounds else confirmed:
        if rounds == 12:
            code = 'never confirmed'
            break
        if rounds:
            time.sleep(15)
        code, rounds = run(['--status-only'], 'asked.txt'), rounds + 1
    if battery and not code:                            # (file, level): from 60 % of the package on the gauges say so
        def fall():
            while not (folder / 'exit.txt').exists():
                seen = re.findall(r'glasses report (\d+) %', (folder / 'flash.txt').read_text(errors='replace')) if (folder / 'flash.txt').exists() else []
                if seen and int(seen[-1]) >= 60:
                    battery[0].write_text(str(battery[1]))
                    return
                time.sleep(0.5)
        threading.Thread(target=fall, daemon=True).start()
    code = code or run(arguments, 'flash.txt')
    (folder / 'exit.txt').write_text(f'{code} after {time.time() - begin:.0f} s' + (f', confirmed at question {rounds}' if confirmed else '') + '\n')
    if code:
        time.sleep(5)
        stop.write_text('the installer failed')


def reader(folder, lensctl, port, stop, old):
    """`lensctl storage` against 108 once the phone listens; then the step ends"""
    record, limit = folder / 'shim.jsonl', time.time() + 120
    while time.time() < limit and not (record.exists() and '"listening"' in record.read_text()):
        time.sleep(0.5)
    begin = time.time()
    with (folder / 'reads.txt').open('w') as log:
        code = subprocess.run([str(lensctl), 'storage', '--port', str(port), '--package', str(old), '--out-dir', str(folder / 'reads')],
                              stdout=log, stderr=log, timeout=1000).returncode
    (folder / 'exit.txt').write_text(f'{code} after {time.time() - begin:.0f} s\n')
    time.sleep(5)
    stop.write_text('read')


def boot(work, name, args):
    """Returns whether the step was as it should be. A step that was done before is only judged again."""
    before, seconds, model, _, wanted = STEPS[name]
    if (work / name / 'left.json').exists():
        note(work, f'\n== {name}: judged again')
        return judge(work, name, json.loads((work / name / 'report.json').read_text()), args)
    previous = work / before / 'out'
    report = json.loads((work / before / 'report.json').read_text()) if (work / before / 'report.json').exists() else {'bootmode_out': '0'}
    given = {file: digest(previous / file) for file in FILES if (previous / file).exists()}
    mode, stop, phone, gauge = int(report['bootmode_out'], 16), work / f'{name}.stop', work / f'{name}-phone', work / f'{name}.battery'
    note(work, f'\n== {name}: from {before}, boot mode {mode:#x}, ' + ', '.join(f'{file} {value[:16]}' for file, value in given.items()))
    if before != 'start':
        kept = json.loads((work / before / 'left.json').read_text())
        if kept != given:
            raise SystemExit(f'{before}: somebody changed what this step left')
    loop = 'elapsed < limit and chip.StopReason =='
    assert loop in LOOP
    chain.LOOP = LOOP.replace(loop, f'not System.IO.File.Exists({str(stop)!r}) and {loop}')
    if name == 'low':
        tick = '        elapsed += step\n'
        assert chain.LOOP.count(tick) == 1
        chain.LOOP = chain.LOOP.replace(tick, tick + f'''        if System.IO.File.Exists({str(gauge)!r}):
            level = int(System.IO.File.ReadAllText({str(gauge)!r}))
            System.IO.File.Delete({str(gauge)!r})
            for side in ('leftGauge', 'rightGauge'):
                machine['sysbus.i2c0.' + side].Write(System.Array[System.Byte]([6, 0, level]))     # RepSOC, percent * 256
            chip.Note('gauges say %d' % level)
''')
    options = {'bootmode': mode, 'sram': previous / 'sram.bin' if 'sram.bin' in given else None, 'milliseconds': seconds * 1000, 'extra': model, 'step': 20}
    sending = {'take': ['--package', str(args.package), '--version', args.version, '--no-reboot'], **{step: ['--package', str(args.old), '--no-reboot'] for step in ('stay', 'low', 'charged')},
               'trial': ['--status-only'], 'adopt': ['--status-only'], 'trialsend': ['--package', str(args.old), '--no-reboot'], 'again': ['--status-only'], 'final': ['--status-only']}.get(name)
    given_nor = (previous / 'nor.bin').read_bytes()
    chain.fi = fi
    if fi.words(given_nor, fi.OTA_INFO + 4, 1)[0] == 0x5a5a5a5a:
        if given_nor[0x40000:0xe0000] != given_nor[0xe0000:0x180000]:
            raise SystemExit('ota_info[4] = 0x5A5A5A5A and the two recovery slots differ: the model has no NOR remap')
        chain.fi = SameSlots()
        note(work, '   ota_info[4] = 0x5A5A5A5A: the second slot through the remap; run from the first, which holds the same bytes (the model has no remap)' +
             ('; remap bit set as the loader leaves it' if args.loader_remap else ''))
        if args.loader_remap:                           # NOR controller 0 +0xB0 bit 1: the recovery (0x101754, 0x110764) reads it and moves its own flash accesses in
            options['extra'] = [*options['extra'], f'sysbus WriteDoubleWord {REMAP:#x} 0x2']    # 0x40000..0xE0000 by 0xA0000; the model moves nothing itself
    if name in ('reads', 'readback'):
        with phone_link(phone, args.port) as path:
            app = threading.Thread(target=reader, args=(phone, args.lensctl, args.port, stop, args.old), daemon=True)
            app.start()
            report = chain.boot(chain.state_of(previous), work / name, env={'RAYNEO_HCI_SOCKET': path}, **options)
            app.join(20)
    elif sending:
        with phone_link(phone, args.port) as path:
            app = threading.Thread(target=installer, args=(phone, args.lensctl, args.port, stop if name != 'trialsend' else work / 'refusal-ends-nothing', sending, name in ('stay', 'low'), (gauge, 20) if name == 'low' else None), daemon=True)
            app.start()
            report = chain.boot(chain.state_of(previous), work / name, env={'RAYNEO_HCI_SOCKET': path}, **options)
            app.join(20)
    else:
        report = chain.boot(chain.state_of(previous), work / name, **options)
    out = work / name / 'out'
    (work / name / 'left.json').write_text(json.dumps({file: digest(out / file) for file in FILES}))
    if {file: digest(previous / file) for file in given} != given:
        raise SystemExit(f'{before}: this step changed the state it was given')
    good = judge(work, name, report, args)
    if report['end'] != wanted:
        raise SystemExit(1)                             # the next step would not start from what it is made for
    return good


def judge(work, name, report, args):
    before, _, _, allowed, wanted = STEPS[name]
    previous, out, phone = work / before / 'out', work / name / 'out', work / f'{name}-phone'
    nor, bth, pages = load(out)
    uart = (work / name / 'uart0.log').read_text(errors='replace') if (work / name / 'uart0.log').exists() else ''
    events = (work / name / 'events.log').read_text().splitlines() if (work / name / 'events.log').exists() else []
    entered = next((float(line.split()[0]) for line in events if 'AP entered' in line), None)
    problems = [] if report['end'] == wanted else [f'ended with {report["end"]}, not {wanted}']
    note(work, f'   ended: {report["end"]} after {report["ms"] / 1000:.1f} s, AP entered at {entered}, boot mode {report["bootmode_out"]}, host {report["host_s"]} s')
    note(work, f'   block: {report["before"]["state"]} / {report["before"]["attempts"]} -> {report["after"]["state"]} / {report["after"]["attempts"]}')
    for partition, text in changes(previous, out).items():
        note(work, f'   changed: {partition}: {text}')
        files = text.split('; files: ')[1] if '; files: ' in text else ''
        if partition in ('nand_resource_a', 'nand_resource_b') and name == 'take' and (files.startswith('+/OtaNandResourceManifest.json (') and ', ' not in text or files == 'the same'):
            continue                                    # 107 writes down what it has found in the standby slot; the files themselves stay. Once the manifest is there
                                                        # (109 after its own install), it is written again with the same files
        if partition == 'nand_map' and name in ('install', 'rollback', 'reinstall', 'late') and same_map(load(previous)[2], pages):
            continue
        if partition not in allowed:
            problems.append(f'{partition} changed')
    late = [line for line in events if ' flash ' in line and entered is not None and float(line.split(' from ')[1].split()[0]) > entered]
    if name in ('trial', 'trialsend', 'stay', 'low', 'charged'):
        note(work, '   flash operations while our AP ran: ' + ('; '.join(line.split(' flash ')[1] for line in late) or 'none'))
    if phone.exists():
        text = ''.join((phone / f).read_text(errors='replace') for f in ('flash.txt', 'reads.txt') if (phone / f).exists())
        code = (phone / 'exit.txt').read_text().strip() if (phone / 'exit.txt').exists() else 'did not end'
        said = [line.strip() for line in text.splitlines() if 'type 1 (version) {"' in line or line.startswith(('type 9', 'link up', 'install failed', 'package '))
                or name in ('reads', 'readback') and not line.startswith(('…', '  …'))]
        note(work, f'   phone: exit {code}; ' + '; '.join(dict.fromkeys(line[:260] for line in said)))
        if name == 'low':
            if code.startswith('0') or '固件已收好' not in text or 'type 9' in text:
                problems.append('the phone was not told that the battery is too low and the package stays')
        elif name == 'trialsend':
            if code.startswith('0') or 'type 9' in text or 'install failed' not in text:
                problems.append('the trial image did not refuse the package')
        elif not code.startswith('0'):
            problems.append('the phone was not content')
        if name == 'charged' and not re.search(r'type 9: .* 0 slices', text):
            problems.append('the phone had to send something again')
    unpacked = {'ours': unpack(work, 'ours', args.package), '107': unpack(work, args.label, args.old)}
    kept = unpacked['ours'] if name == 'adopt' else unpacked['107']     # after adopt the firmware in service is the package it adopted: --old repacked (108), or the next one (109)
    if name in ('take', 'stay', 'low', 'charged'):
        problems += whole(pages, 'nand_data', '/ota', unpacked['ours' if name == 'take' else '107'])
        if (int(report['bootmode_out'], 16) & 0x800000 == 0) != (name == 'low'):
            problems.append('the recovery is asked for' if name == 'low' else 'no request for the recovery')
    if name in ('install', 'trial', 'trialsend', 'stay', 'low', 'charged'):
        problems += holds(nor, bth, unpacked['ours'])
    if name in ('settle', 'take', 'rollback', 'again', 'reinstall', 'late', 'final', 'reads', 'readback', 'adopt'):
        problems += holds(nor, bth, kept)
    if name == 'adopt':
        held = read_files(pages, 'nand_ota')
        note(work, '   nand_ota now: ' + ', '.join(f'{p} ({hashlib.md5(d).hexdigest()[:8]} {len(d)})' for p, d in sorted(held.items())))
        note(work, '   its list: ' + held.get('/OtaFileInfo.json', b'none').decode(errors='replace')[:600])
    if name not in ('final', 'adopt'):                  # 107 may replace it there, by the same files
        problems += ['nand_ota changed'] * ('nand_ota' in changes(work / 'start/out', out))
    problems += whole(pages, 'nand_ota', '', kept)
    state = report['after']['state'], report['after']['attempts']
    if name in ('install', 'reinstall', 'late') and state[0] != 'PEND' or name in ('rollback', 'again', 'final', 'stay', 'low', 'charged', 'reads', 'readback', 'adopt') and state[0] != 'idle':
        problems.append(f'block {report["after"]}')
    if name in ('trial', 'trialsend'):
        if late:
            problems.append('our trial image wrote to the flash')
        if state != ('PEND', '00000001'):
            problems.append(f'block {report["after"]}')
    if name in ('settle', 'again', 'final', 'reads', 'readback', 'adopt') and 'NuttShell' not in uart:
        problems.append(f'{args.label} did not get to its shell')
    ours = [line.strip()[:200] for line in uart.splitlines() if 'R8-BOOT' in line or line.startswith('update')]
    if ours and name in ('trial', 'trialsend', 'stay', 'low', 'charged'):
        note(work, '   our log: ' + ' | '.join(dict.fromkeys(ours)))
    note(work, f'   {"FAIL " + name + ": " + "; ".join(problems) if problems else "ok   " + name}')
    return not problems


def revision(package):
    """'107', '108', ...: the number in the IDENT of the package's AP"""
    with zipfile.ZipFile(package) as archive:
        found = re.findall(rb'GLASSLYCFW-IO/(\d+)', archive.read('nuttx_ap.bin'))
    if len(set(found)) != 1:
        raise SystemExit(f'{package}: no single GLASSLYCFW-IO revision in its AP')
    return found[0].decode()


def unpack(work, name, package):
    folder = work / f'package-{name}'
    if not folder.exists():
        with zipfile.ZipFile(package) as archive:
            if any('/' in item or item.startswith('.') for item in archive.namelist()):
                raise SystemExit(f'{package}: folders in the package')
            archive.extractall(folder)
        note(work, f'package {name}: {package}, SHA-256 {digest(Path(package))}, nuttx_ap.bin {digest(folder / "nuttx_ap.bin")}')
    return folder


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('work', type=lambda v: Path(v).resolve())
    parser.add_argument('steps', nargs='+', choices=['start', *STEPS])
    parser.add_argument('--package', type=lambda v: Path(v).resolve(), required=True, help='ours')
    parser.add_argument('--old', type=lambda v: Path(v).resolve(), default=OLD, help='the firmware in service, a GLASSLYCFW package; default revision 108')
    parser.add_argument('--version', default='1.0.4.12', help='what our package calls itself; its file name does not say')
    parser.add_argument('--lensctl', type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument('--port', type=int, default=PORT)
    parser.add_argument('--glasses', type=lambda v: Path(v).resolve(), help='NOR regions read out of the glasses, for `start`')
    parser.add_argument('--loader-remap', action='store_true', help='with ota_info[4] = 0x5A5A5A5A, start each step with the remap bit that the loader (LIKELY) sets')
    parser.add_argument('--start-from', type=lambda v: Path(v).resolve(), help='a step folder whose flash is the start, instead of making one')
    parser.add_argument('--turn', type=int, default=100000, help='begin no step that may not end within this many seconds from now; the same command goes on there')
    args = parser.parse_args()
    with socket.socket() as probe:
        if args.port in (47800, 47801, 47802, 47850, 47851, 47900) or not probe.connect_ex(('127.0.0.1', args.port)):
            parser.error(f'port {args.port} is not ours')
    args.work.mkdir(parents=True, exist_ok=True)
    unpack(args.work, 'ours', args.package)
    args.label = revision(args.old)
    unpack(args.work, args.label, args.old)
    if 'trialsend' in args.steps:                       # the recovery takes over from that trial instead
        STEPS['rollback'] = ('trialsend', *STEPS['rollback'][1:])
    good, begin = True, time.time()
    for name in args.steps:
        if name == 'start' and args.start_from and not (args.work / 'start').exists():
            (args.work / 'start/out').mkdir(parents=True)
            for file in ('nor.bin', 'bth-nor.bin', 'nand.dat'):
                (args.work / 'start/out' / file).write_bytes((args.start_from / 'out' / file).read_bytes())
            note(args.work, f'start: what {args.start_from} left, power off and on')
        elif name == 'start':
            if not (args.work / 'start').exists():
                make_start(args.work, args.work / f'package-{args.label}', args.label, args.glasses)
        elif not (args.work / name / 'left.json').exists() and time.time() - begin + HOST[name] > args.turn:
            print(f'{name}: left for the next turn')
            sys.exit(3 if good else 1)
        else:
            good &= boot(args.work, name, args)
    sys.exit(0 if good else 1)


if __name__ == '__main__':
    main()
