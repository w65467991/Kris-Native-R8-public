#!/usr/bin/env python3
"""Load a StrixOS OTA into the local BES1700 board model. No firmware downloads."""

import argparse
from contextlib import ExitStack, contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import zlib


ROOT = Path(__file__).resolve().parents[1]
RENODE_APP = Path('Renode.app/Contents/MacOS/renode')
AP_LIMIT = 9_600_000
# Address spaces exposed by best1700-ap.repl, in the AP's view.
WINDOWS = [(0x30000000, 0x1000000), (0x28000000, 0x400000), (0x18000000, 0x4000000)]


def ap_entry(data, address):
    # Version 5 entry trampoline at +0x10: LDR r0,[pc,#imm]; BX r0.
    if not 0x30000000 <= address < 0x31000000 or address % 4096:
        raise ValueError('AP is not in the supported NOR window')
    if data[4:8] != b'\x00\x00\x05\x00' or data[17:20] != b'\x48\x00\x47':
        raise ValueError('unsupported AP startup header')
    info = struct.unpack_from('<I', data, 12)[0] - address
    if not 0 <= info < len(data) - 8 or b'CHIP=best1700' not in data[info:-8].splitlines():
        raise ValueError('expected a best1700 AP build-info block')
    literal = 0x14 + 4 * data[16]
    if literal + 8 > len(data):
        raise ValueError('truncated AP startup literals')
    target, stack = struct.unpack_from('<II', data, literal)
    entry = address - 0x20000000 + 0x10
    if target != entry + 5 or not 0x20000000 < stack <= 0x20400000 or stack % 4:
        raise ValueError('AP entry or stack outside supported board layout')
    return entry, stack


def placements(folder):
    manifest = json.loads((folder / 'OtaFileInfo.json').read_text(encoding='utf-8-sig'))
    if not isinstance(manifest, list):
        raise ValueError('OtaFileInfo.json: expected a payload list')
    segments = []
    names = set()
    entry = stack = None
    for row in manifest:
        if not isinstance(row, dict):
            raise ValueError('OtaFileInfo.json: invalid row')
        mode = row.get('BurnMode')
        if mode == 3:  # Filesystem resources are not memory-mapped on this board yet.
            continue
        name = row.get('Name')
        if not isinstance(name, str) or not name or Path(name).name != name:
            raise ValueError('invalid OTA filename')
        path = (folder / name).resolve()
        if name in names or path.parent != folder.resolve() or not path.is_file():
            raise ValueError(f'{name}: missing, duplicate or external payload')
        names.add(name)
        data = path.read_bytes()
        if len(data) != row.get('Size') or hashlib.md5(data).hexdigest() != str(row.get('Md5')).lower():
            raise ValueError(f'{name}: OTA size or digest mismatch')
        if mode == 1:
            if len(data) < 128 or struct.unpack_from('<I', data, len(data) - 8)[0] != 0xBE57341D:
                raise ValueError(f'{name}: unsupported BES image footer')
            address = struct.unpack_from('<I', data, len(data)-4)[0]
            addresses = [address]
            if name == 'nuttx_ap.bin':
                entry, stack = ap_entry(data, address)
            elif name == 'nuttx_audio.bin' and address == 0x1bc00000:
                # dsp_open copies the installed partition into this PSRAM address.
                addresses = [0x30e10000]
        elif mode == 2:
            addresses = [int(item, 0) for item in str(row.get('BurnAddr')).split(',')]
        else:
            raise ValueError(f'{name}: unsupported BurnMode {mode}')
        for address in addresses:
            if not data or not any(base <= address and address + len(data) <= base + size for base, size in WINDOWS):
                raise ValueError(f'{name}: unmapped payload at {address:#x}')
            segments.append((address, data, name))
    if entry is None:
        raise ValueError('manifest missing nuttx_ap.bin')
    segments.sort(key=lambda s: s[0])
    end = 0
    for start, data, name in segments:
        if start < end:
            raise ValueError(f'{name}: overlapping OTA payloads')
        end = start + len(data)
    return segments, entry, stack


@contextmanager
def phone_link(run, python, state, offer=None, lab_ble=False, lens_frame=None, native=False):
    # The listening descriptor exists before Renode starts. No port discovery,
    # Bluetooth adapter, or network exposure is needed for the virtual radio.
    with tempfile.TemporaryDirectory(prefix='rn-') as directory, socket.socket(socket.AF_UNIX) as listener:
        path = str(Path(directory) / 'hci')
        listener.bind(path)
        listener.listen(1)
        with (run / 'phone.log').open('w') as log:
            command = [python, '-B', str(ROOT / 'scripts/virtual-phone.py'), str(listener.fileno()), str(run), str(state)]
            if offer:
                command.extend(['--ota-offer', offer.resolve()])
            if lab_ble:
                command.append('--lab-ble')
            if lens_frame:
                command.extend(['--lab-lens-frame', lens_frame.resolve()])
            if native:
                command.append('--lab-native')
            proc = subprocess.Popen(command, pass_fds=(listener.fileno(),), stdout=log, stderr=log)
            try:
                yield path
                if proc.poll() not in (0, None): raise ValueError(f'virtual phone failed; see {run / "phone.log"}')
            finally:
                proc.terminate()
                try: proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    proc.kill(); proc.wait()


def virtual_factory_record():
    """Manufacturing data is not an OTA payload. Seed only virtual identities."""
    record = bytearray(0x2000)
    # V2 Bluetooth data, as parsed by factory_section_bt_open and nvrec_dev_data_open.
    struct.pack_into('<I', record, 0, 0x2ba80)
    record[0x13c:0x143] = b'RayNeo\0'
    record[0x238:0x23e] = bytes.fromhex('0100004e5202')  # RootCanal glasses radio, LE byte order
    record[0x240:0x246] = bytes.fromhex('0100004e52f2')
    record[0x254:0x25b] = b'RayNeo\0'
    struct.pack_into('<II', record, 0x12c, 0x264, zlib.crc32(record[0x134:0x398]))
    struct.pack_into('<I', record, 0x800, 0x2ba80)
    struct.pack_into('<I', record, 0x804, zlib.crc32(record[0x808:0xac8]))
    return record


def snapshot_commands(include_ble=False):
    commands = ['''python "d = System.IO.Path.Combine(runDir, 'flash-state'); b = monitor.Machine.SystemBus; System.IO.File.WriteAllBytes(System.IO.Path.Combine(d, 'nor.bin'), b.ReadBytes(0x30000000, 0x1000000)); System.IO.File.WriteAllBytes(System.IO.Path.Combine(d, 'bth-nor.bin'), b.ReadBytes(0x28000000, 0x400000)); monitor.Machine['sysbus.nandControl'].SaveState(System.IO.Path.Combine(d, 'nand.dat'))"''']
    if include_ble:
        commands.append('''python "size = b.ReadDoubleWord(0x19000004); valid = b.ReadDoubleWord(0x19000000) == 0x4f544131 and 128 <= size <= 9600000; System.IO.File.WriteAllBytes(System.IO.Path.Combine(d, 'ble-ap.bin'), b.ReadBytes(0x19000010, size)) if valid else None"''')
    return commands


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('firmware', type=Path, help='extracted folder containing OtaFileInfo.json')
    parser.add_argument('--output', type=Path, help='new run directory')
    parser.add_argument('--milliseconds', type=int, default=10000, help='virtual time to simulate in batch mode')
    parser.add_argument('--live', action='store_true', help='stream frames until the viewer closes')
    parser.add_argument('--phone-python', type=Path, help='Python with RootCanal and Bumble installed')
    parser.add_argument('--resources', action='store_true', help='load OTA resources with LittleFS, without requiring a virtual phone')
    parser.add_argument('--fonts', type=Path, help='directory of glasses TTFs for the font partition')
    parser.add_argument('--ota-offer', type=Path, help='offer this OTA through the simulated phone')
    parser.add_argument('--lab-ble', action='store_true', help='probe the standalone AP over BLE only')
    parser.add_argument('--lab-lens-frame', type=Path, help='present a 540x220 binary PGM to the independent Kris AP over BLE')
    parser.add_argument('--lab-native',action='store_true',help='connect the local semantic Kris companion to the native NuttX UI (no framebuffer uploads)')
    parser.add_argument('--flash-state', type=Path, help='restore NOR, BTH NOR and NAND from a simulated snapshot')
    parser.add_argument('--recovery', action='store_true', help='enter the retained vendor OTA image instead of AP')
    parser.add_argument('--lab-recovery', type=Path, help='enter the independent guest installer in virtual RAM')
    parser.add_argument('--lab-ap', type=Path, help='AP extracted from the simulated OTA staging area')
    parser.add_argument('--snapshot', action='store_true', help='save simulated flash at the end of a batch')
    parser.add_argument('--monitor-script', type=Path, help='include local Renode instrumentation before boot')
    args = parser.parse_args()
    if args.lab_lens_frame and (not args.lab_ble or args.ota_offer):
        parser.error('--lab-lens-frame requires --lab-ble without an OTA offer')
    if args.lab_native and (not args.lab_ble or args.ota_offer or args.lab_lens_frame):
        parser.error('--lab-native requires --lab-ble and a dedicated connection')
    if (args.ota_offer or args.lab_ble) and not args.phone_python:
        parser.error('--ota-offer and --lab-ble need a virtual phone')
    if args.recovery and not args.flash_state:
        parser.error('--recovery needs an existing simulated flash state')
    if args.lab_recovery or args.lab_ap:
        if not (args.lab_recovery and args.lab_ap and args.flash_state and args.snapshot) or args.recovery or args.phone_python:
            parser.error('the lab installer requires --lab-recovery, --lab-ap, --flash-state and --snapshot on their own')
    if args.snapshot and args.live:
        parser.error('--snapshot needs a bounded batch')
    if args.fonts and not (args.resources or args.phone_python):
        parser.error('--fonts requires --resources or --phone-python')
    if not 1 <= args.milliseconds <= 60000:
        parser.error('--milliseconds must be between 1 and 60000')
    segments, entry, stack = placements(args.firmware)
    if args.recovery:
        recovery = next(((address, data) for address, data, name in segments if name == 'nuttx_ota.bin'), None)
        if recovery is None:
            raise ValueError('the base manifest has no vendor recovery image')
        entry, stack = ap_entry(recovery[1], recovery[0])
    if args.lab_recovery:
        entry, stack = 0x18100000, 0x20300000
    candidates = [ROOT / '.local/renode' / RENODE_APP, Path('/Applications') / RENODE_APP]
    executable = os.getenv('RENODE') or shutil.which('renode') or next((str(p) for p in candidates if p.is_file()), None)
    if not executable:
        raise ValueError('Renode not found: install Renode.app or set RENODE')
    executable = Path(shutil.which(executable) or executable).resolve()
    if args.output:
        run = args.output.resolve()
        run.mkdir(parents=True, exist_ok=False)
    else:
        runs = ROOT / '.local/runs'
        runs.mkdir(parents=True, exist_ok=True)
        run = Path(tempfile.mkdtemp(dir=runs))

    shutil.copyfile(ROOT / 'platform/best1700-ap.repl', run / 'board.repl')
    commands = []
    for model in sorted((ROOT / 'platform').glob('*.cs')):
        shutil.copyfile(model, run / model.name)
        commands.append(f'include @{model.name}')
    ap = next(data for _, data, name in segments if name == 'nuttx_ap.bin')
    stock = hashlib.sha256(ap).hexdigest() == '53afdf5298815849eafca6f315a70606d2a605aff2e563f79050f797d615a988'
    commands += ['mach create "RayNeo-AP"', 'machine LoadPlatformDescription @board.repl', 'cpu PerformanceInMips 24']
    # Renode's MIPS values are instruction budgets per virtual second. Avoid
    # host-thread rendezvous every time an idle radio core polls the shared bus.
    if stock: commands += ['machine SetSerialExecution true', 'emulation SetGlobalQuantum "0.001"']
    secondary_mips = 3 if stock else 24
    commands += [f'apc1 PerformanceInMips {secondary_mips}', f'bth PerformanceInMips {secondary_mips}']
    if any(name == 'nuttx_bth.bin' and hashlib.sha256(data).hexdigest() == 'a8f4594868bffbd3bc08a38d1f3899571608e2d57869d147de3d06f3e4f7a12a'
             for _, data, name in segments):
        # BTH's startup copies .ram_text from 0x2c000a10 to 0x23000480;
        # branches into 0x03000480 access those very same bytes (RAMX).
        commands.append('''bth AddHook 0x0c0008c4 "machine['sysbus.aonCmu'].MapBthPrivatePeripheralBus()"''')
    for index, (address, data, name) in enumerate(segments):
        # On a persistent reboot the snapshot is the sole source of NOR bytes.
        if args.flash_state and (0x30000000 <= address < 0x31000000 or 0x28000000 <= address < 0x28400000):
            continue
        payload = f'segment-{index}.bin'
        (run / payload).write_bytes(data)
        commands.append(f'sysbus LoadBinary @{payload} {address:#x}')
        if name in ('nuttx_bth.bin', 'nuttx_apc1.bin', 'nuttx_audio.bin', 'nuttx_ap.bin') and data[:4] == b'\xff' * 4:
            # The OTA installer commits the BES boot-structure magic after
            # writing and checking a partition. Apply it to simulated flash only.
            commands.append(f'sysbus WriteDoubleWord {address:#x} 0xbe57ec1c')
        print(f'{name}: {address:#010x} + {len(data):#x}')
        if name == 'nuttx_ap.bin' and b'\nPROFILE=' in data and not args.flash_state:
            # Our own AP asks for the old firmware when it is not on trial (docs/hw/boot.md section 7): the words BOOT2 leaves, OTAV PEND 1.
            commands += [f'sysbus WriteDoubleWord {0x30188000 + at:#x} {value:#x}' for at, value in ((0x20, 0x4f544156), (0x24, 0x50454e44), (0x38, 1))]
    # Hand off directly to the AP trampoline instead of executing an absent mask ROM.
    commands += [f'cpu SP {stack:#x}', f'cpu PC {entry | 1:#x}',
                 '''python "import System; from Antmicro.Renode.Extensions.Utilities import UartFileBackendExtensions; runDir = System.Environment.GetEnvironmentVariable('RAYNEO_RUN'); UartFileBackendExtensions.CreateFileBackend(monitor.Machine['sysbus.uart0'], System.IO.Path.Combine(runDir, 'uart0.log'), True)"''']
    if args.resources or (stock and args.phone_python):
        resource_python = args.phone_python or sys.executable
        resources = [resource_python, ROOT / 'scripts/nand-resources.py', args.firmware, run / 'resources.lfs']
        if args.fonts: resources.append(args.fonts)
        subprocess.run(resources, check=True)
        commands += ['nandControl LoadResources @resources.lfs', 'sysbus LoadBinary @data.lfs 0x30bb0000', 'uart0 SetWorn true']
        if args.fonts: commands.append('nandControl LoadFonts @fonts.lfs')
    if stock or (args.resources and args.phone_python):
        (run / 'factory.bin').write_bytes(virtual_factory_record())
        commands += ['sysbus LoadBinary @factory.bin 0x30ffc000', 'sysbus LoadBinary @factory.bin 0x30ffe000']
    # Observation only. Addresses come from this build's AP symbol table, and
    # must never be used with a different firmware. Hooks leave CPU state alone.
    if stock:
        if args.phone_python:
            # RNLink reopens its sensor subscriber across first-time pairing.
            # Republish the physical input via the console when the bond page exits.
            commands.append('''cpu AddHook 0x107a1cf8 "machine['sysbus.uart0'].RefreshWear(); cpu.RemoveHooksAt(0x107a1cf8)"''')
        for address, label in [(entry, 'AP entry'), (0x10196384, 'hal_cmu_setup'),
                               (0x10ada8, 'hal_psram_init'), (0x105c2dc4, 'nx_start'),
                               (0x105db640, 'up_initialize'), (0x105c3068, 'nx_bringup'),
                               (0x10879480, 'board_late_initialize'), (0x108dc700, 'rayneo_mixo_ots_init'),
                               (0x108dcb0c, 'mixo_ots_register'), (0x108798f0, 'board_bes_nand_initialize'),
                               (0x10756e18, 'rayneo_fb_register'), (0x105905b0, 'btdrv_start_bt'),
                               (0x10590498, 'btdrv_SendData'), (0x12bc48, 'rptun_ops_ap2bth_rx_handler'),
                               (0x12beb4, 'rptun_ops_ap2dsp_start'), (0x12b8c4, 'rptun_ops_ap2apc1_start'),
                               (0x10949ddc, 'rayneo_app_main'), (0x108222f4, 'lv_rayneo_font_manager_init'),
                               (0x1094b300, 'Service_Init'), (0x1094a694, 'lv_nuttx_uv_init')]:
            commands.append(f'''cpu AddHook {address:#x} "cpu.Log(LogLevel.Info, 'AP checkpoint: {label}'); cpu.RemoveHooksAt({address})"''')
    if args.flash_state:
        for name, address, size in (('nor.bin', 0x30000000, 0x1000000), ('bth-nor.bin', 0x28000000, 0x400000)):
            if (args.flash_state / name).stat().st_size != size:
                raise ValueError(f'invalid flash-state size for {name}')
            shutil.copyfile(args.flash_state / name, run / name)
            commands.append(f'sysbus LoadBinary @{name} {address:#x}')
        shutil.copyfile(args.flash_state / 'nand.dat', run / 'nand.dat')
        commands.append('nandControl LoadState @nand.dat')
    if args.recovery:
        # The vendor early startup consumes the always-on reboot reason.
        # Renode starts a new machine here, so model entering recovery as well
        # as handing off to the retained installer entry point.
        commands.append('sysbus WriteDoubleWord 0x40080038 0x800000')
    if args.lab_recovery:
        payload = args.lab_ap.read_bytes()
        if not 128 <= len(payload) <= AP_LIMIT or payload[-8:] != bytes.fromhex('1d3457be00001930'):
            raise ValueError('invalid virtual AP payload for the lab installer')
        shutil.copyfile(args.lab_recovery, run / 'lab-recovery.bin')
        descriptor = struct.pack('<4I', 0x52415031, len(payload), zlib.crc32(payload), 0)
        (run / 'lab-stage.bin').write_bytes(descriptor + payload)
        commands += ['sysbus LoadBinary @lab-recovery.bin 0x18100000', 'sysbus LoadBinary @lab-stage.bin 0x19000000']
    if args.monitor_script:
        shutil.copyfile(args.monitor_script, run / 'instrumentation.resc')
        commands.append('include @instrumentation.resc')
    if args.live: commands.append('start')
    else: commands += [f'emulation RunFor "{args.milliseconds / 1000:.3f}"',
                  '''python "c = monitor.Machine['sysbus.cpu']; System.IO.File.WriteAllText(System.IO.Path.Combine(runDir, 'registers.txt'), '0x%x %d' % (c.PC.RawValue, c.ExecutedInstructions))"''']
    if args.snapshot:
        (run / 'flash-state').mkdir()
        commands.extend(snapshot_commands(args.lab_ble))
    (run / 'boot.resc').write_text('\n'.join(commands) + '\n')
    print(f'Renode AP run: {run}', flush=True)
    log = run / 'renode.log'
    with log.open('w') as stream, ExitStack() as resources:
        environment = dict(os.environ, RAYNEO_RUN=str(run))
        if args.phone_python:
            environment['RAYNEO_HCI_SOCKET'] = resources.enter_context(
                phone_link(run, args.phone_python, run / 'phone-state', args.ota_offer, args.lab_ble, args.lab_lens_frame, args.lab_native))
        command = 'include @boot.resc' if args.live else 'include @boot.resc; quit'
        proc = subprocess.Popen([str(executable), '--disable-gui', '--console', '--plain', '-e', command],
                                env=environment, cwd=run, stdin=None if args.live else subprocess.DEVNULL,
                                stdout=stream, stderr=subprocess.STDOUT)
        def stop(signum, frame):
            proc.terminate()
            raise SystemExit(128 + signum)
        signal.signal(signal.SIGTERM, stop)
        try:
            code = proc.wait(timeout=None if args.live else 60 + args.milliseconds * 0.15)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    if args.live:
        if code: raise ValueError(f'Renode stopped with status {code}; see {log}')
        return
    report = {'milliseconds': args.milliseconds, 'checkpoints': []}
    with log.open(errors='replace') as stream:
        for line in stream:
            if '[INFO] cpu: AP checkpoint: ' in line:
                report['checkpoints'].append(line.split('AP checkpoint: ')[1].strip())
            if '[WARNING] bth: Trying to execute code outside RAM or ROM' in line and 'bth_fault' not in report:
                address = re.search(r'at (0x[0-9a-fA-F]+)', line)
                if address: report['bth_fault'] = f'unmapped instruction fetch at {address[1]}'
    report['display_frame'] = 'frame.pgm' if (run / 'frame.pgm').is_file() else None
    if (run / 'phone.jsonl').is_file():
        report['phone_events'] = [json.loads(line) for line in (run / 'phone.jsonl').read_text().splitlines()]
    registers = run / 'registers.txt'
    if code or not registers.is_file():
        raise ValueError(f'Renode did not complete the AP run; see {log}')
    pc, instructions = registers.read_text().split()
    report.update(pc=pc, instructions=int(instructions))
    if not report['instructions']:
        raise ValueError(f'AP executed no instructions; see {log}')
    with (run / 'uart0.log').open(errors='replace') as serial:
        for line in serial:
            if 'Assertion failed' in line:
                report['assertion'] = line.split('Assertion failed', 1)[1].strip()
                break
    text = json.dumps(report, ensure_ascii=False)
    (run / 'result.json').write_text(text + '\n')
    print(text)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.TimeoutExpired) as error:
        sys.exit(str(error))
