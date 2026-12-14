#!/usr/bin/env python3
"""Power cut during the recovery's install or rollback, then power on again and follow every boot until the glasses settle. In Renode.

cuts.py WORK CASE... --install-from STEP --rollback-from STEP --ours ZIP --old ZIP [--loader-remap] [--turn S]   (Python of lens-native/bench/.venv)

    CASE is NAME=PHASE:SPEC, PHASE install or rollback, SPEC the model's cut: REGION:erase|program:N:before|torn|after (BoardPower.cs). REGION is a
    flash region of the model (ap, hifi, apc1, smf, bth_nor, ota_flag, ota_info, nand_data, ...) or "any".
    --install-from / --rollback-from: a folder of wayback.py (e.g. WORK/take, WORK/trial) whose out/ and report.json are the state the recovery starts in.

The boot with the cut starts from that state with its boot mode and RAM. After the cut the power is gone: the next boot starts cold (boot mode 0, no RAM). Every
boot that ends with a reset of the chip hands boot mode and RAM to the next one, as the chip does. A boot that runs into its time (120 s; 660 s for our image without a counted trial, which runs it all the same) has settled: the AP in it
stays if it is 108 with its shell, or ours on trial. Anything else that runs into its time is taken as reset by the watchdog (its second expiry
comes after 120 s), with boot mode and RAM. More than --boots boots without settling is a loop.

For each case WORK/NAME/result.json and a line in WORK/cuts.txt: every boot with who ran (recovery, 108, ours, nobody), how it ended, the validation block before
and after, and what the lens showed at the end of it (lit pixels of the frame). Takes no lock: whoever starts it holds the one for the emulator.
"""

import argparse
import json
from pathlib import Path
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))
import wayback as w  # noqa: E402

chain, fi = w.chain, w.fi
AP_SECONDS, RECOVERY_SECONDS, UNCOUNTED = 120, 200, 660     # UNCOUNTED: our image without a counted trial runs its trial all the same (hw/boot.md, the guard)


def lit(folder):
    """Share of lit pixels in the frame the lens showed when the boot ended; None without a frame."""
    frame = folder / 'frame.pgm'
    if not frame.is_file():
        return None
    data = frame.read_bytes()
    pixels = data[data.index(b'255\n') + 4:]
    return round(sum(1 for b in pixels if b > 16) / max(1, len(pixels)), 3)


def who(nor, bth, ours, old):
    if not w.holds(nor, bth, ours):
        return 'ours'
    if not w.holds(nor, bth, old):
        return '108'
    return 'neither'


def one(folder, state, mode, sram, seconds, cut, ours, old, remap):
    nor, bth = Path(state['nor']).read_bytes(), Path(state['bth']).read_bytes()
    extra = []
    chain.fi = fi
    if fi.words(nor, fi.OTA_INFO + 4, 1)[0] == 0x5a5a5a5a:
        if nor[0x40000:0xe0000] != nor[0xe0000:0x180000]:
            raise SystemExit('ota_info[4] = 0x5A5A5A5A and the two recovery slots differ: the model has no NOR remap')
        chain.fi = w.SameSlots()
        if remap:
            extra.append(f'sysbus WriteDoubleWord {w.REMAP:#x} 0x2')
    installed = who(nor, bth, ours, old)
    extra += w.OURS if installed == 'ours' else w.OF_OLD
    report = chain.boot(state, folder, bootmode=mode, sram=sram, milliseconds=seconds * 1000, cut=cut, extra=extra)
    events = (folder / 'events.log').read_text() if (folder / 'events.log').is_file() else ''
    uart = (folder / 'uart0.log').read_text(errors='replace') if (folder / 'uart0.log').is_file() else ''
    after = chain.state_of(folder / 'out')
    entered = next((float(line.split()[0]) for line in events.splitlines() if 'AP entered' in line), None)
    ran = (installed if entered is not None else 'recovery' if 'nand_map' in uart or '[ota]' in uart else 'nobody')
    flash = [line.split(' flash ')[1].split(' ops ')[0] for line in events.splitlines() if ' flash ' in line]
    marks = [line.strip()[:160] for line in uart.splitlines() if 'R8-BOOT' in line or 'validated ota backup' in line or 'keep validation' in line]
    return report, after, {
        'ran': ran, 'installed_before': installed, 'end': report['end'], 'seconds': round(report['ms'] / 1000, 1), 'ap_entered': entered,
        'mode_out': report['bootmode_out'], 'block_before': report['before'], 'block_after': report['after'], 'lit': lit(folder),
        'shell': 'NuttShell' in uart, 'regions_written': sorted(set(flash)), 'marks': list(dict.fromkeys(marks))[:8], 'host_s': report['host_s']}


def case(work, name, phase, spec, args, ours, old):
    folder = work / name
    if (folder / 'result.json').exists():
        return json.loads((folder / 'result.json').read_text())
    if folder.exists():
        folder.rename(work / f'{name}-cut-short-{int(time.time())}')
    folder.mkdir(parents=True)
    source = args.install_from if phase == 'install' else args.rollback_from
    given = json.loads((source / 'report.json').read_text())
    state, mode, sram = chain.state_of(source / 'out'), int(given['bootmode_out'], 16), source / 'out/sram.bin'
    boots = []
    report, state, row = one(folder / 'boot1', state, mode, sram, RECOVERY_SECONDS, spec, ours, old, args.loader_remap)
    row['note'] = f'{phase} with the cut {spec}'
    boots.append(row)
    if not report['end'].startswith('power'):
        result = {'case': name, 'phase': phase, 'cut': spec, 'outcome': f'the cut was not reached: {report["end"]}', 'boots': boots}
    else:
        mode, sram, outcome = 0, None, None                 # the power is gone: boot mode and RAM with it
        while outcome is None:
            if len(boots) > args.boots:
                outcome = 'loop'
                break
            nor, bth = Path(state['nor']).read_bytes(), Path(state['bth']).read_bytes()
            seconds = UNCOUNTED if who(nor, bth, ours, old) == 'ours' and fi.validation(nor)['state'] != 'PEND' else AP_SECONDS
            report, state, row = one(folder / f'boot{len(boots) + 1}', state, mode, sram, seconds, None, ours, old, args.loader_remap)
            row['note'] = 'power on' if len(boots) == 1 else 'after a reset'
            boots.append(row)
            after = report['after']
            if report['end'].startswith('reset') or not (row['ran'] == '108' and row['shell'] or row['ran'] == 'ours' and after['state'] == 'PEND'):
                if not report['end'].startswith('reset'):
                    row['note'] += '; did not settle in its time: taken as the watchdog\'s reset'
                mode, sram = int(report['bootmode_out'], 16), folder / f'boot{len(boots)}/out/sram.bin'
                continue
            outcome = (f'108 back, block {after["state"]}/{after["attempts"]}' if row['ran'] == '108' else
                       f'ours on trial, block {after["state"]}/{after["attempts"]}')
        settled = sum(b['seconds'] for b in boots[1:-1]) + (boots[-1]['ap_entered'] or 0)
        result = {'case': name, 'phase': phase, 'cut': spec, 'outcome': outcome, 'seconds_to_settle': round(settled, 1),
                  'path': ' -> '.join(f'{b["ran"]} ({b["end"]}, {b["seconds"]} s)' for b in boots), 'boots': boots}
    (folder / 'result.json').write_text(json.dumps(result, indent=1))
    with (work / 'cuts.txt').open('a') as log:
        log.write(f'{name}  {phase}  {spec}  ->  {result["outcome"]}  |  {result.get("path", "")}\n')
    print(f'{name}: {result["outcome"]} | {result.get("path", "")}', flush=True)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('work', type=lambda v: Path(v).resolve())
    parser.add_argument('cases', nargs='+')
    parser.add_argument('--install-from', type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument('--rollback-from', type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument('--ours', type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument('--old', type=lambda v: Path(v).resolve(), required=True)
    parser.add_argument('--loader-remap', action='store_true')
    parser.add_argument('--boots', type=int, default=8)
    parser.add_argument('--turn', type=int, default=100000, help='begin no case later than this many seconds minus 500 from now')
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    ours, old = w.unpack(args.work, 'ours', args.ours), w.unpack(args.work, w.revision(args.old), args.old)
    begin, left = time.time(), []
    for text in args.cases:
        name, rest = text.split('=', 1)
        phase, spec = rest.split(':', 1)
        if not (args.work / name / 'result.json').exists() and time.time() - begin > args.turn - 500:
            left.append(name)
            continue
        case(args.work, name, phase, spec, args, ours, old)
    if left:
        print('left for the next turn: ' + ' '.join(left))
        sys.exit(3)


if __name__ == '__main__':
    main()
