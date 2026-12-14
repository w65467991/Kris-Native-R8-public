#!/usr/bin/env python3
"""Run built images in Renode behind the stock's own second stage, and look at how each run ends.

emulate.py HOOKS WORK [--trial DIR] [names]     HOOKS, DIR: --out directories of build_nuttx.py, with and without --test-hooks

--entry-201: `normal` and `trial-end` start from the state that image 201 met on the owner's glasses (docs/TRIAL-201-RESULT.md), not from the model's
second stage's: 0x40000060 = 0x0081e702 and the PSRAM PHY's DLL word 0x5051 = 0x20 (the model leaves 0x0001e702 and 0x50). Both are put there at our second
instruction, before any of our code reads them. The image must then refuse the analog step at its DLL test, write nothing, say so in its log and run on.

Two runs need a phone, tests/storage/receive.py: for `pushed` against WORK/package-trial/out (from `package`) with push.py as its LENSCTL, for `installed`
against WORK/stuck-lost-4/out with the app's lensctl and the package of the old firmware. --phone names the OUT of that run.

The glasses in the emulator hold our AP on trial (validation block PEND, no attempt yet) and the recovery image of 1.0.7.22, which is also
the second-stage loader. One Renode process is one boot, from that loader's first instruction to a reset of the chip. Flash and RAM go from
one boot to the next. The model is ../../../RayNeo-emulator/platform-recovery; its watchdog is an Arm SP805 (DDI 0270B), its chip reset is
the stock's write of 0x4000 to 0x400800C8. Here the watchdog's interrupt is wired to line 10 as well, where the stock attaches its handler
(hal_wdt_set_nuttx_irq_callback 0x1057c8f4). So a pass shows that our code does the right thing on that model. Whether the silicon behaves
like the model is not shown here.

The old firmware, installed before and kept as the backup, is revision 107 as recovery-run/start.py unpacks it (or RAYNEO_OTA).

Before a rollback the AP partition behind our image holds a pattern: we have 1.8 MB, the old AP 9.6 MB, and its rest would still be there.

Needs the owner's stock files and littlefs-python. It takes no lock: whoever starts it holds the one for the emulator.
"""

import argparse
import json
from pathlib import Path
import random
import shutil
import re
import struct
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
import pack_ota  # noqa: E402

RUNNER = ROOT.parent / 'RayNeo-emulator/recovery-run'
sys.path.insert(0, str(RUNNER))
import chain  # noqa: E402
import flashimage as fi  # noqa: E402
import start  # noqa: E402

RECORD = 0x1e0000                               # of struct boot_record in the RAM dump, which starts at 0x20100000
LOG = 0x1e2000                                  # BOOT_LOG_BASE in the dump: magic, count of bytes, text
HOOK = 0x212e0ff8                               # BOOT_HOOK, seen from the bus
REASONS = ('ran', 'restart', 'trial over', 'watchdog', 'fault', 'panic', 'recovery', 'rollback')
FIELDS = ('magic version boots build stage reason entry_slow end_slow seen feeds entry_sp entry_control entry_vtor entry_ccr entry_mode '
          'entry_gate entry_cpuid entry_mpu flag_magic flag_state flag_attempts tcm0 tcm1 tcm2 tcm3 counters mpu_missing ipsr exc_return sp '
          'r0 r1 r2 r3 r12 lr pc xpsr r4 r5 r6 r7 r8 r9 r10 r11 cfsr hfsr mmfar bfar').split()

# name: (hook number, how the run has to end, what the record has to say, exception number or None)
FAILURES = {
    'early-hang': (1, 'watchdog', 10 + 16),
    'early-hang-masked': (2, 'ran', None),              # interrupts off: only the hardware's second expiry is left
    'fault-in-fault': (3, 'ran', None),
    'early-fault': (4, 'fault', 6),
    'analog-hang': (6, 'watchdog', 10 + 16),
    'analog-lost': (7, 'panic', None),                   # PSRAM is bad after the analog set-up and after the way back
    'memory-bad': (9, 'panic', None),                    # the check once a minute finds a wrong word
    'masked-fault-in-fault': (5, 'ran', None),          # a HardFault, then a bad instruction: the core locks up, the second expiry is left
    'ui-hangs': (10, 'watchdog', 10 + 16),
    'link-hangs': (11, 'watchdog', 10 + 16),
    'input-hangs': (12, 'watchdog', 10 + 16),
    'nor-write': (13, 'fault', 4),                      # 4 = memory fault, 6 = usage fault
    'null-write': (14, 'fault', 4),
    'stack-overflow': (15, 'fault', 4),                 # Renode does not enforce PSPLIM: the stack runs down to the end of our RAM. On an Armv8-M core it
                                                        # has to be a usage fault, 6, at the thread's own limit
    'run-data': (16, 'fault', 4),
    'masked-hang': (17, 'ran', None),
    'restart': (18, 'restart', None),
}


# The entry state of 201 on the glasses: analog register 0x5051 through the model's analog SPI (chip 5, register 0x51, page 0, as analog.c reads it), then
# the clock word through its set and clear registers. The hook notes what was there before and what is there after.
ENTRY_201 = ['cpu AddHook 0x10190012 "s = machine[\'sysbus.ispi\']; c = int(s.ReadDoubleWord(4)); s.WriteDoubleWord(4, (c & ~0x780) | 5 << 7); '
             's.WriteDoubleWord(8, 0xa000 << 2); s.ReadDoubleWord(8); s.WriteDoubleWord(8, 1 << 28 | 0x51 << 18); d0 = int(s.ReadDoubleWord(8)) >> 2; '
             's.WriteDoubleWord(8, 0x51 << 18 | 0x20 << 2); s.ReadDoubleWord(8); s.WriteDoubleWord(8, 1 << 28 | 0x51 << 18); d1 = int(s.ReadDoubleWord(8)) >> 2; '
             's.WriteDoubleWord(4, c); b = machine.SystemBus; w0 = int(b.ReadDoubleWord(0x40000060)); b.WriteDoubleWord(0x40000060, 0x0081e702 & ~w0); '
             'b.WriteDoubleWord(0x40000064, w0 & ~0x0081e702); w1 = int(b.ReadDoubleWord(0x40000060)); '
             'machine[\'sysbus.norControl\'].Note(\'trial 201 entry: 5051 %x -> %x, cmu60 %08x -> %08x\' % (d0, d1, w0, w1)); cpu.RemoveHooksAt(0x10190012)"']
ENTRY_201_LINES = [b'analog: entry cmu60=0081e702 cmu64=0081e702', b'analog: entry 5051=00000020 ',
                   b'analog: stage=00000000 err=fffffffd dll reg=00005051 read=00000020 mask=00000040 want=00000040', b'R8-BOOT: analog undone fffffffd stage 00000000']
ENTRY = []                                      # ENTRY_201 with --entry-201


def ram_log(sram):
    """The text of our log in RAM (bsp/boot.h): its count of bytes, and the text up to the size of the ring."""
    count = struct.unpack_from('<I', sram, LOG + 4)[0]
    return count, sram[LOG + 8:LOG + 8 + min(count, 0x4000)]


def entry_problems(report):
    """With --entry-201: refused at the DLL test before anything was written (result -3, stage 0, intact), and said so."""
    if not ENTRY:
        return []
    hook = next((line for line in report['events'].splitlines() if 'trial 201 entry' in line), '')
    problems = [] if '-> 20, cmu60' in hook and hook.endswith('-> 0081e702') else [f'the entry state was not set: {hook!r}']
    if tuple(report['record']['analog']) != (-3, 0, 1):
        problems.append(f'analog set-up {report["record"]["analog"]}, not (-3, 0, 1)')
    text = ram_log(report['sram'])[1]
    return problems + [f'not in the log: {line.decode()}' for line in ENTRY_201_LINES if line not in text]


def record(sram, index=0):
    size = 0x268                                        # sizeof(struct boot_record)
    at = RECORD + index * size
    found = dict(zip(FIELDS, struct.unpack_from(f'<{len(FIELDS)}I', sram, at)))
    return {**found, **dict(zip(('rescues', 'rescue_result', 'stuck', 'pmu', 'pins', 'pending', 'analog'), (*struct.unpack_from('<IiII', sram, at + 0x12c), struct.unpack_from('<3I', sram, at + 0x148), struct.unpack_from('<I', sram, at + 0x154)[0],
                                                                                                                   struct.unpack_from('<iIII', sram, at + 0x158)[:3]))),
            'memory': struct.unpack_from('<3I', sram, at + 0x25c)}           # boot_memory_check(): how often, wrong words, the first one's address


def older(nor, knows=b'DNEP'):
    """Makes the second stage and recovery 1.0.7.22 one that knows a trial but has never heard of RBK!: ota_validation_get_state 0x10040150, which both
    ask, answers PEND or idle and nothing else. Or with `knows` the other way round."""
    at = chain.SLOT + 0x156
    if nor[at:at + 0x1e].hex() != '196a054a914206bfd3f82424586a4ff0ff30704700bf008018305641544f':
        raise SystemExit('this recovery is not the one studied')
    nor[at:at + 14] = bytes.fromhex('586a 054a 9042 18bf 4ff0ff30 7047')         # ldr r0, state; ldr r2, =PEND; cmp; it ne; mov.w r0, -1; bx lr
    nor[at + 0x1a:at + 0x1e] = knows
    return nor


def uncounting(nor):
    """Makes the second stage one that does not count the starts of a trial: BootSelect 0x10045f6c, the branch past the count is always taken."""
    at = chain.SLOT + 0x5f98
    if nor[at:at + 8].hex() != '0e4b984207d1faf7':
        raise SystemExit('this second stage is not the one studied')
    nor[at + 4:at + 6] = bytes.fromhex('07e0')
    return nor


def pattern(nor, size):
    """Fills the AP partition behind an image of this size, so that nothing of an earlier AP and no erased page is left there."""
    nor[fi.AP + size:fi.AP + fi.AP_SIZE] = random.Random(size).randbytes(fi.AP_SIZE - size)
    return nor


def old_ap(before, after):
    """Problems, if the old firmware is not in the AP partition or was not all written by the rollback."""
    old = fi.MAGIC + (start.STOCK / 'nuttx_ap.bin').read_bytes()[4:]
    pages = range(0, len(old), 4096)
    same = [sum(nor[fi.AP + at:fi.AP + min(at + 4096, len(old))] == old[at:at + 4096] for at in pages) for nor in (before, after)]
    print(f'     pages of the old AP in the partition: {same[0]} of {len(pages)} before the rollback, {same[1]} after it', flush=True)
    return [] if same == [0, len(pages)] else [f'the old AP is not back, or was there before: {same} of {len(pages)} pages']


class Bench:
    def __init__(self, work):
        self.work, self.results = Path(work).resolve(), {}
        self.work.mkdir(parents=True, exist_ok=True)
        if (self.work / 'results.json').exists():
            self.results = json.loads((self.work / 'results.json').read_text())        # of earlier runs in this WORK
        self.model = self.work / 'model'
        if not self.model.exists():
            shutil.copytree(chain.MODEL, self.model)
        board = self.model / 'best1700-recovery.repl'
        text = board.read_text()
        plain = 'watchdog: Miscellaneous.BesWatchdog @ sysbus 0x40082000\n'
        if plain not in text:
            raise SystemExit('the watchdog in platform-recovery changed: look at it')
        if plain + '    IRQ' not in text:
            board.write_text(text.replace(plain, plain + '    IRQ -> nvic@10\n'))
        chain.MODEL = self.model
        self.start = self.work / 'start'
        if not self.start.exists():
            start.base(self.start)

    def empty(self):
        folder = self.work / 'start-empty'
        return folder if folder.exists() else start.base(folder, backup=None)

    def glasses(self, name, image, state=0x50454e44, attempts=0xffffffff, blank=False, folder=None):
        """Flash with this AP installed and the given validation state, or with the whole block erased."""
        folder = folder or self.start
        nor = bytearray((folder / 'nor.bin').read_bytes())
        pattern(nor, len(image))
        nor[fi.AP:fi.AP + len(image)] = image
        nor[fi.AP:fi.AP + 4] = fi.MAGIC
        if state != 0xffffffff:
            struct.pack_into('<II', nor, fi.OTA_FLAG + 0x20, 0x4f544156, state)
            struct.pack_into('<I', nor, fi.OTA_FLAG + 0x38, attempts)
        if blank:
            nor[fi.OTA_FLAG:fi.OTA_FLAG + 0x2000] = b'\xff' * 0x2000
        path = self.work / f'{name}-nor.bin'
        path.write_bytes(nor)
        return {'nor': path, 'bth': folder / 'bth-nor.bin', 'nand': folder / 'nand.dat'}

    def run(self, name, state, **options):
        folder = self.work / name
        if folder.exists():
            raise SystemExit(f'{folder}: this run was done; choose a new WORK to do it again')
        report = chain.boot(state, folder, **options)
        report['sram'] = (folder / 'out/sram.bin').read_bytes()
        report['record'], report['last'] = record(report['sram']), record(report['sram'], 1)
        report['events'] = (folder / 'events.log').read_text() if (folder / 'events.log').exists() else ''
        report['uart'] = (folder / 'uart0.log').read_text(errors='replace') if (folder / 'uart0.log').exists() else ''
        report['entered'] = next((float(line.split()[0]) for line in report['events'].splitlines() if 'AP entered' in line), None)
        report['seconds'] = round(report['ms'] / 1000 - report['entered'], 2) if report['entered'] is not None else None
        return report

    def verdict(self, name, report, problems):
        r = report['record']
        line = (f"{'FAIL' if problems else 'ok  '} {name}: {report['end']}, {report['seconds']} s after the AP was entered, record: "
                f"{REASONS[r['reason']] if r['reason'] < 8 else r['reason']}, stage {r['stage']}, feeds {r['feeds']}, pc {r['pc']:#x}, flash operations "
                f"of the AP {report.get('ap_ops')}, host {report['host_s']} s")
        print(line + ''.join('\n     ' + p for p in problems), flush=True)
        self.results[name] = {'ok': not problems, 'line': line, 'problems': problems,
                              'uart': [text for text in report['uart'].splitlines() if 'R8-BOOT' in text or 'AP-NUTTX' in text]}
        (self.work / 'results.json').write_text(json.dumps(self.results, indent=1))

    def common(self, report):
        """True of every run of a trial image: it was entered, and the flash is as the second stage left it."""
        problems = []
        if report['entered'] is None:
            return ['the AP was never entered']
        ops = [line for line in report['events'].splitlines() if ' flash ' in line and float(line.split()[0]) > report['entered'] + 0.001]
        late = [line for line in ops if float(line.split(' from ')[1].split()[0]) > report['entered']]
        report['ap_ops'] = len(late)
        if late:
            problems.append(f'flash was written while the AP ran: {late}')
        if report['record']['magic'] != 0x52384252:
            problems.append('no record in RAM')
        if report['after']['state'] != 'PEND':
            problems.append(f'the validation state is {report["after"]}')
        return problems


def rollback(bench, name, report, after):
    """From the flash and the RAM of a run that ended with a reset: the recovery brings the old AP back."""
    folder = bench.work / name / 'out'
    back = bench.run(after, chain.state_of(folder), sram=folder / 'sram.bin', bootmode=int(report['bootmode_out'], 16), milliseconds=180000, step=100)
    problems = old_ap((folder / 'nor.bin').read_bytes(), (bench.work / after / 'out/nor.bin').read_bytes())
    if back['end'] != 'reset:chip' or back['entered'] is not None:
        problems.append(f'ended with {back["end"]}, our AP entered at {back["entered"]}')
    if back['record']['magic'] != 0x52384252 or back['record']['reason'] != report['record']['reason']:
        problems.append('our record did not survive the recovery')
    bench.verdict(after, back, problems)


def failure(bench, image, name):
    number, reason, exception = FAILURES[name]
    report = bench.run(name, bench.glasses('hooks', image), milliseconds=45000, extra=[f'sysbus WriteDoubleWord {HOOK:#x} {0x484f4f00 + number:#x}'])
    problems, r = bench.common(report), report['record']
    wanted = 'reset:watchdog' if reason == 'ran' and name != 'fault-in-fault' else 'reset:chip'
    if report['end'] != wanted:
        problems.append(f'ended with {report["end"]}, not {wanted}')
    if REASONS[min(r['reason'], 7)] != reason:
        problems.append(f'the record says {REASONS[min(r["reason"], 7)]}, not {reason}')
    if exception and r['ipsr'] != exception:
        problems.append(f'exception {r["ipsr"]}, not {exception}')
    count = struct.unpack_from('<I', report['sram'], LOG + 4)[0]       # the log in RAM: the early ones act before the UART is up
    if b'acting out a failure' not in report['sram'][LOG + 8:LOG + 8 + count]:
        problems.append('the failure was never acted out')
    bench.verdict(name, report, problems)
    if name in ('analog-lost', 'memory-bad'):
        rollback(bench, name, report, name + '-back')


def normal(bench, image, name='normal', milliseconds=20000):
    """No failure: the system gets to its last stage and is still there."""
    report = bench.run(name, bench.glasses('trial', image), milliseconds=milliseconds, extra=ENTRY)
    problems, r = bench.common(report) + entry_problems(report), report['record']
    if report['end'] != 'time-limit':
        problems.append(f'ended with {report["end"]}')
    if r['stage'] != 8:
        problems.append(f'only got to stage {r["stage"]}')
    bench.verdict(name, report, problems)
    return report


def window(bench, hooks):
    """The search for PSRAM's delays finds nothing good at the new supply: everything goes back to what the second stage had, and the trial takes place."""
    report = bench.run('analog-window', bench.glasses('hooks', hooks), milliseconds=45000, extra=[f'sysbus WriteDoubleWord {HOOK:#x} {0x484f4f08:#x}'])
    problems, r = bench.common(report), report['record']
    if (report['end'], r['stage'], r['analog'][0], r['analog'][2]) != ('time-limit', 8, -10, 1):
        problems.append(f'ended with {report["end"]}, stage {r["stage"]}, analog set-up {r["analog"]}')
    if b'R8-BOOT: analog undone' not in report['sram'][LOG:LOG + 0x4008]:
        problems.append('the log does not say that it is undone')
    bench.verdict('analog-window', report, problems)


def trial_end(bench, image, seconds):
    """The image resets itself when its time is up, then the second stage goes to the recovery, which brings the old AP back."""
    report = bench.run('trial-end', bench.glasses('trial', image), milliseconds=(seconds + 30) * 1000, step=100, extra=ENTRY)
    problems = bench.common(report) + entry_problems(report)
    if report['end'] != 'reset:chip' or report['record']['reason'] != 2:
        problems.append(f'ended with {report["end"]}')
    if report['seconds'] is None or abs(report['seconds'] - seconds) > seconds * 0.03:
        problems.append(f'after {report["seconds"]} s, not {seconds}')
    checks, wrong, _ = report['record']['memory']                       # PSRAM, 20 s after the start and then once a minute
    if wrong or (report['record']['analog'][0] == 0 and checks < (seconds - 20) // 60):
        problems.append(f'PSRAM checked {checks} times, {wrong} wrong words')
    print(f'     PSRAM checked {checks} times in {seconds} s, {wrong} wrong words; log in RAM {ram_log(report["sram"])[0]} bytes of 16384', flush=True)
    bench.verdict('trial-end', report, problems)
    rollback(bench, 'trial-end', report, 'rollback')


def blank(bench, image):
    """A power cut has erased the validation block (f8, f9 of docs/RECOVERY-RUNS.md): our trial image is confirmed, as far as the second stage can
    tell. It has to ask for the rollback, and the recovery has to bring the old AP back."""
    report = bench.run('blank', bench.glasses('blank', image, state=0xffffffff, blank=True), milliseconds=20000)
    r, problems = report['record'], []
    ops = [line.split(' ', 1)[1] for line in report['events'].splitlines() if ' flash ' in line]
    if (report['end'], r['reason'], r['rescues'], r['rescue_result'], report['after']['state']) != ('reset:chip', 7, 1, 0, 'RBK!'):
        problems.append(f'ended with {report["end"]}, record {r}, block {report["after"]}')
    report['ap_ops'] = ops
    bench.verdict('blank', report, problems)
    folder = bench.work / 'blank/out'
    back = bench.run('blank-back', chain.state_of(folder), sram=folder / 'sram.bin', bootmode=int(report['bootmode_out'], 16), milliseconds=180000, step=100)
    problems = old_ap((folder / 'nor.bin').read_bytes(), (bench.work / 'blank-back/out/nor.bin').read_bytes())
    if back['end'] != 'reset:chip' or back['entered'] is not None:
        problems.append(f'ended with {back["end"]}, our AP entered at {back["entered"]}')
    bench.verdict('blank-back', back, problems)


def stuck(bench, image):
    """The same, but the second stage forgets every request. The fourth start stays up."""
    state, sram = bench.glasses('stuck', image, state=0xffffffff, blank=True), None
    for count in range(1, 5):
        name = f'stuck-{count}'
        report = bench.run(name, state, sram=sram, milliseconds=20000)
        r, up = report['record'], count == 4
        problems = [] if (report['end'], r['rescues'], r['stuck'] != 0) == ('time-limit' if up else 'reset:chip', min(count, 3), up) else [f'{r}']
        if up and (r['stage'] != 8 or 'staying up' not in report['uart']):
            problems.append('not up')
        bench.verdict(name, report, problems)
        folder = bench.work / name / 'out'
        state, sram = chain.state_of(folder), folder / 'sram.bin'
        nor = bytearray((folder / 'nor.bin').read_bytes())
        nor[fi.OTA_FLAG:fi.OTA_FLAG + 0x2000] = b'\xff' * 0x2000
        state['nor'] = bench.work / f'{name}-nor.bin'
        state['nor'].write_bytes(nor)


def passed_over(bench, image, keep):
    """The recovery has never heard of our request for the rollback, finds nothing to install and starts us again. Three rounds, then we stay up; also
    when the RAM holds nothing but noise after each reset. nand_ota is empty: what leads here will often be a bad backup."""
    name, sram, mode = 'stuck-ram' if keep else 'stuck-lost', None, 0
    noise = bench.work / 'noise.bin'
    if not noise.exists():
        noise.write_bytes(random.Random(1).randbytes(0x200000))
    state = bench.glasses(name, image, state=0xffffffff, blank=True, folder=bench.empty())
    nor = older(bytearray(state['nor'].read_bytes()))
    state['nor'].write_bytes(nor)
    for count in range(1, 5):
        step, up = f'{name}-{count}', count == 4
        before = Path(state['nor']).read_bytes()
        report = bench.run(step, state, sram=sram if keep else noise, bootmode=mode, milliseconds=20000)
        r, folder, problems = report['record'], bench.work / step / 'out', []
        nor = (folder / 'nor.bin').read_bytes()
        block = struct.unpack_from('<II', nor, fi.OTA_FLAG + 0x20), struct.unpack_from('<I', nor, fi.OTA_FLAG + 0x100)[0]
        found = report['end'], r['rescues'], r['stuck'] != 0, r['boots'], block
        wanted = ('time-limit' if up else 'reset:chip', min(count, 3), up, count if keep else 1, ((0x4f544156, 0x52424b21), 0xffffffff << min(count, 3) & 0xffffffff))
        if found != wanted:
            problems.append(f'found {found}, wanted {wanted}')
        if up and (r['stage'] != 8 or 'staying up' not in report['uart'] or nor != before):
            problems.append('not up, or NOR was written')
        if pages(folder / 'nand.dat') != pages(state['nand']):
            problems.append('NAND was written')
        bench.verdict(step, report, problems)
        state, sram, mode = chain.state_of(folder), folder / 'sram.bin', int(report['bootmode_out'], 16)
        if up or problems:
            return
        back = bench.run(step + '-recovery', state, sram=sram if keep else noise, bootmode=mode, milliseconds=60000, step=50)
        folder = bench.work / (step + '-recovery') / 'out'
        state, sram, mode = chain.state_of(folder), folder / 'sram.bin', int(back['bootmode_out'], 16)
        bench.verdict(step + '-recovery', back, [] if (back['end'], back['entered'], mode & 0x800000) == ('reset:chip', None, 0) else [f'ended with {back["end"]}, mode {mode:#x}'])


def uncounted(bench, hooks):
    """On trial, but the second stage does not count the start as we know it. The trial takes place, and every reset goes to the recovery by the boot mode:
    once a hang that ends without our code, with a recovery that knows PEND. Once a restart, with one that knows only RBK!: it sends us back, we go there
    once more without touching the record, and then ask with RBK!. The old firmware comes back both times."""
    def ours(name, state, sram, mode, extra, wanted, writes):
        report = bench.run(name, state, sram=sram, bootmode=mode, milliseconds=45000, extra=extra)
        folder, problems = bench.work / name / 'out', []
        nor = (folder / 'nor.bin').read_bytes()
        block = struct.unpack_from('<II', nor, fi.OTA_FLAG + 0x100)
        found = report['end'], report['record']['stage'], report['after']['state'], report['after']['attempts'], block, int(report['bootmode_out'], 16)
        report['ap_ops'] = [line.split(' ', 1)[1] for line in report['events'].splitlines() if ' flash ' in line]
        if found != wanted:
            problems.append(f'found {found}, wanted {wanted}')
        if [tuple(int(line.split(word)[1].split()[0]) for word in ('erase', 'program')) for line in report['ap_ops']] != [writes]:
            problems.append(f'not (erase, program) {writes}')
        bench.verdict(name, report, problems)
        return chain.state_of(folder), folder / 'sram.bin', int(report['bootmode_out'], 16)

    def recovery(name, state, sram, mode):
        report = bench.run(name, state, sram=sram, bootmode=mode, milliseconds=180000, step=100)
        folder = bench.work / name / 'out'
        return report, (chain.state_of(folder), folder / 'sram.bin', int(report['bootmode_out'], 16))

    def act(number):
        return [f'sysbus WriteDoubleWord {HOOK:#x} {0x484f4f00 + number:#x}']

    def back(name, now):
        report, after = recovery(name, *now)
        problems = old_ap(Path(now[0]['nor']).read_bytes(), Path(after[0]['nor']).read_bytes())
        if (report['end'], report['entered']) != ('reset:chip', None):
            problems.append(f'ended with {report["end"]}, our AP entered at {report["entered"]}')
        bench.verdict(name, report, problems)

    state, blank = bench.glasses('uncounted', hooks, attempts=0), 0xffffffff
    state['nor'].write_bytes(uncounting(bytearray(state['nor'].read_bytes())))
    now = ours('uncounted-hang', state, None, 0, act(FAILURES['masked-hang'][0]), ('reset:watchdog', 8, 'PEND', '00000000', (blank, blank - 1), 0x810000), (0, 1))
    back('uncounted-hang-back', now)

    state = bench.glasses('uncounted-again', hooks, attempts=0)
    state['nor'].write_bytes(older(bytearray(state['nor'].read_bytes()), b'!KBR'))
    now = ours('uncounted-1', state, None, 0, act(FAILURES['restart'][0]), ('reset:chip', 8, 'PEND', '00000000', (blank, blank - 1), 0x810000), (0, 1))
    for step, wanted, writes in ((2, ('reset:chip', 2, 'PEND', '00000000', (blank, blank - 3), 0x810000), (0, 1)), (3, ('reset:chip', 2, 'RBK!', '00000000', (blank - 1, blank), 0x810000), (1, 1))):
        report, now = recovery(f'uncounted-{step - 1}-recovery', *now)
        bench.verdict(f'uncounted-{step - 1}-recovery', report, [] if (report['end'], report['entered'], now[2] & 0x800000) == ('reset:chip', None, 0) else [f'ended with {report["end"]}, mode {now[2]:#x}'])
        now = ours(f'uncounted-{step}', *now, [], wanted, writes)
    back('uncounted-back', now)


def pages(path):
    """Content of a NAND state by page, without pages that were never written."""
    return {page: data for page, data in fi.load_nand(path).items() if data.strip(b'\xff')}


def pushed(bench, phone):
    """After push.py: nothing of the NAND and of the validation block has changed, although all of the package was sent. The glasses are those on which the
    recovery has installed our image: with a block map and a nand_data that mounts, so that only the gate is in the way."""
    before, after = bench.work / 'package-trial/out', phone / 'run/flash-state'
    one, two = pages(before / 'nand.dat'), pages(after / 'nand.dat')
    block = [(folder / 'nor.bin').read_bytes()[fi.OTA_FLAG:fi.OTA_FLAG + 0x2000] for folder in (before, after)]
    text = (phone / 'flash.txt').read_text()
    problems = ['no block map: that alone would refuse'] * (0 not in one) + ['not on trial'] * (block[0][0x24:0x28] != b'DNEP') + ['the NAND changed'] * (one != two) + ['the validation block changed'] * (block[0] != block[1]) + ['not all of it was sent'] * ('refused [True, True, True]' not in text)
    line = f"{'FAIL' if problems else 'ok  '} pushed: {len(one)} NAND pages before and {len(two)} after, {text.splitlines()[-1]}"
    print(line + ''.join('\n     ' + p for p in problems), flush=True)
    bench.results['pushed'] = {'ok': not problems, 'line': line, 'problems': problems}
    (bench.work / 'results.json').write_text(json.dumps(bench.results, indent=1))


def installed(bench, image, phone):
    """After the phone has sent the old firmware to the stuck image: the unchanged recovery 1.0.7.22 installs it, and it starts. There is no backup, and
    the recovery would roll back, not install, had our request for the rollback still been there."""
    after = phone / 'run/flash-state'
    nor = bytearray((after / 'nor.bin').read_bytes())
    block = fi.validation(nor), struct.unpack_from('<I', nor, fi.OTA_FLAG + 0x100)[0]
    print(f'     validation block after our image asked for the installation: {block}', flush=True)
    own = nor[fi.AP:fi.AP + len(image)] == fi.MAGIC + image[4:]
    recovery = start.RECOVERY['1.0.7.22'].read_bytes()
    nor[chain.SLOT:chain.SLOT + len(recovery)] = fi.MAGIC + recovery[4:]
    pattern(nor, len(image))
    state = {'nor': bench.work / 'installed-nor.bin', 'bth': after / 'bth-nor.bin', 'nand': after / 'nand.dat'}
    state['nor'].write_bytes(nor)
    report = bench.run('installed', state, sram=None, bootmode=chain.BOOTMODE_OTA | chain.BOOTMODE_REBOOT, milliseconds=180000, step=100)
    folder = bench.work / 'installed/out'
    problems = old_ap(nor, (folder / 'nor.bin').read_bytes()) + ['our AP was not in the partition before'] * (not own)
    if (report['end'], report['after']['state'], report['entered']) != ('reset:chip', 'PEND', None):
        problems.append(f'ended with {report["end"]}, block {report["after"]}')
    bench.verdict('installed', report, problems)
    if problems:
        return
    report = bench.run('installed-starts', chain.state_of(folder), bootmode=int(report['bootmode_out'], 16), milliseconds=60000, step=100)
    bench.verdict('installed-starts', report, [] if report['entered'] is not None and 'NuttShell' in report['uart'] else ['the old firmware did not get to its shell'])


def package(bench, image):
    """The whole way with the file pack_ota.py makes: the old firmware has staged it and asks for the recovery; the stock installer writes it; our AP
    runs on trial; somebody holds the key after 20 s (no RAM kept); the recovery brings the old firmware back."""
    folder, file = bench.work / 'package', bench.work / 'package.ota.zip'
    pack_ota.pack(image, pack_ota.STOCK, file, ['unreleased'])
    with zipfile.ZipFile(file) as archive:
        archive.extractall(folder)
    state = chain.state_of(start.base(bench.work / 'package-start', staged=fi.package(folder)))
    steps = (('package-install', {'bootmode': chain.BOOTMODE_OTA | chain.BOOTMODE_REBOOT, 'milliseconds': 180000, 'step': 100}),
             ('package-trial', {'milliseconds': 20000}), ('package-back', {'milliseconds': 180000, 'step': 100}))
    for name, options in steps:
        report = bench.run(name, state, **options)
        state = chain.state_of(bench.work / name / 'out')
        nor, r, problems = Path(state['nor']).read_bytes(), report['record'], []
        if name == 'package-install':
            if nor[fi.AP:fi.AP + len(image)] != fi.MAGIC + image[4:]:
                problems.append('our AP is not in the partition')
            wanted = ('reset:chip', 'PEND', False)
        elif name == 'package-trial':
            problems += [] if (r['stage'], r['reason']) == (8, 0) else [f'record {r}']
            wanted = ('time-limit', 'PEND', True)
            nor = pattern(bytearray(nor), len(image))           # the installer left the rest of the old AP there
            state['nor'] = bench.work / 'package-back-nor.bin'
            state['nor'].write_bytes(nor)
        else:
            problems += old_ap(before, nor)
            wanted = ('reset:chip', None, False)
        found = (report['end'], report['after']['state'], report['entered'] is not None)
        if found[::2] != wanted[::2] or wanted[1] not in (None, found[1]):
            problems.append(f'found {found}, wanted {wanted}')
        bench.verdict(name, report, problems)
        before = nor
        if problems:
            return


def accesses(bench, name, image, milliseconds, loader=False):
    """Registers the AP writes until `milliseconds` after the power came, in order: [(address, value, pc, device)]. loader: the second stage's instead."""
    log = f"""cpu AddHook 0x10190012 "machine['sysbus'].LogAllPeripheralsAccess({not loader}); cpu.RemoveHooksAt(0x10190012)\""""
    bench.run(name, bench.glasses(name, image), milliseconds=milliseconds, step=5, extra=[*(['sysbus LogAllPeripheralsAccess true'] if loader else []), log])
    bases, found = {}, []
    for line in (bench.model / 'best1700-recovery.repl').read_text().splitlines():
        match = re.match(r'(\w+): [\w.]+ @ (?:\{ )?\D*(0x[0-9a-fA-F]+)', line)
        if match:
            bases[match[1]] = int(match[2], 16)
    for line in (bench.work / name / 'renode.log').read_text(errors='replace').splitlines():
        match = re.search(r'(\w+): \[cpu: (0x[0-9A-F]+)\] Write\w+ to (0x[0-9A-F]+).*?, value (0x[0-9A-F]+)', line)
        if match:
            found.append((bases.get(match[1], 0) + int(match[3], 16), int(match[4], 16), int(match[2], 16), match[1]))
    return found


def compare(bench, image, milliseconds=1500):
    """What the stock AP writes to device registers early on, and what we write. Into WORK/registers.txt."""
    stock = accesses(bench, 'stock', (pack_ota.STOCK / 'nuttx_ap.bin').read_bytes(), milliseconds)
    ours = accesses(bench, 'ours', image, milliseconds)
    mine = {a for a, *_ in ours}
    with open(bench.work / 'registers.txt', 'w') as out:
        for title, one, other in (('ours', ours, {a for a, *_ in stock}), ('stock', stock, mine)):
            print(f'== {title}: {len(one)} writes to {len({a for a, *_ in one})} registers', file=out)
            seen = {}
            for address, value, pc, device in one:
                seen.setdefault(address, [device, 0, pc, []])
                seen[address][1] += 1
                seen[address][3].append(value)
            for address, (device, count, pc, values) in seen.items():
                print(f'{address:#010x} {device:12} {"both" if address in other else title + " only":10} {count:6} times, first at {pc:#x}, values '
                      + ' '.join(f'{v:x}' for v in dict.fromkeys(values[:8])), file=out)
        before = {}
        for address, value, *_ in accesses(bench, 'loader', image, 450, loader=True):
            before.setdefault(address, []).append(value)
        print('== what the stock AP writes and we do not: did the second stage write it before us?', file=out)
        count = dict.fromkeys(('same', 'other', 'never'), 0)
        for address in dict.fromkeys(a for a, *_ in stock if a not in mine):
            values = list(dict.fromkeys(v for a, v, *_ in stock if a == address))
            theirs = list(dict.fromkeys(before.get(address, ())))
            answer = 'never' if not theirs else 'same' if set(values) <= set(theirs) else 'other'
            count[answer] += 1
            print(f'{answer:6} {address:#010x} {next(d for a, _, _, d in stock if a == address):12} stock {" ".join(f"{v:x}" for v in values[:8])}; second stage '
                  + (' '.join(f'{v:x}' for v in theirs[:8]) or '-'), file=out)
    print(f'registers.txt: ours {len(mine)}, stock {len({a for a, *_ in stock})}; of those only the stock writes, the second stage wrote before: {count}')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('hooks', type=Path)
    parser.add_argument('work', type=Path)
    parser.add_argument('--trial', type=Path, help='build without test hooks: normal run, end of the trial, rollback')
    parser.add_argument('names', nargs='*', help='normal, blank, stuck, stuck-ram, stuck-lost, uncounted, analog-window, pushed, installed, package, registers, trial-end, ' + ', '.join(FAILURES))
    parser.add_argument('--phone', type=Path, help='OUT of tests/storage/receive.py')
    parser.add_argument('--entry-201', action='store_true', help='normal and trial-end from the entry state of 201 on the glasses')
    args = parser.parse_intermixed_args()
    if args.entry_201:
        ENTRY[:] = ENTRY_201
    hooks = (args.hooks / 'sim-image/nuttx_ap.bin').read_bytes()
    if 'TEST-HOOKS' not in pack_ota.check_image(hooks)['PROFILE']:
        parser.error('HOOKS must be a build with --test-hooks')
    bench = Bench(args.work)
    names = args.names or [*(['normal'] if args.trial else []), *FAILURES, 'analog-window', 'uncounted', *(['blank', 'stuck', 'stuck-ram', 'stuck-lost', 'package', 'registers', 'trial-end'] if args.trial else [])]
    for name in names:
        if name in FAILURES:
            failure(bench, hooks, name)
        elif name == 'uncounted':
            uncounted(bench, hooks)
        elif name == 'analog-window':
            window(bench, hooks)
        else:
            image = (args.trial / 'sim-image/nuttx_ap.bin').read_bytes()
            profile = pack_ota.check_image(image)['PROFILE']
            if name == 'normal':
                normal(bench, image)
            elif name in ('blank', 'stuck', 'package'):
                {'blank': blank, 'stuck': stuck, 'package': package}[name](bench, image)
            elif name in ('stuck-ram', 'stuck-lost'):
                passed_over(bench, image, name == 'stuck-ram')
            elif name == 'pushed':
                pushed(bench, args.phone.resolve())
            elif name == 'installed':
                installed(bench, image, args.phone.resolve())
            elif name == 'registers':
                compare(bench, image)
            elif name == 'trial-end':
                trial_end(bench, image, int(profile.split()[1][:-1]))
            else:
                parser.error(f'no run called {name}')
    sys.exit(any(not r['ok'] for r in bench.results.values()))


if __name__ == '__main__':
    main()
