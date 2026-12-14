"""Scenarios a to g: install, trial, rollback, power cuts. Each starts from a known image and follows every reset."""

import argparse
import functools
import hashlib
import json
import shutil
from pathlib import Path

import chain
import flashimage as fi
import start
import tiny

HAND = 'reset-by-hand'


class Scenario:
    def __init__(self, name, work, evidence, state):
        self.name, self.work, self.evidence = name, Path(work) / name, Path(evidence) / name
        self.work.mkdir(parents=True, exist_ok=True)
        self.evidence.mkdir(parents=True)               # nothing is ever deleted or overwritten: a repeat needs a new --batch
        self.state, self.boots, self.mode, self.sram = chain.state_of(state), [], 0, None
        self.first = Path(self.state['nor']).read_bytes()

    def boot(self, note, *, milliseconds, cut=None, extra=(), keep_mode=True):
        """One boot from the present flash. A time limit stands for "somebody holds the key" or "still running"."""
        folder = self.work / f'boot{len(self.boots) + 1}'
        report = chain.boot(self.state, folder, bootmode=self.mode, sram=self.sram, milliseconds=milliseconds, cut=cut, extra=extra)
        report['note'] = note
        events = (folder / 'events.log').read_text() if (folder / 'events.log').is_file() else ''
        report['ap_entered'] = 'AP entered' in events
        self.state = chain.state_of(folder / 'out')
        nor = Path(self.state['nor']).read_bytes()
        report['ap_sha256'] = fi.ap_digest(nor)
        report['ap_is'] = self.identify(nor)
        warm = report['end'].startswith('reset:')
        self.mode = int(report['bootmode_out'], 16) if warm or (keep_mode and report['end'] == 'time-limit') else 0
        self.sram = folder / 'out/sram.bin' if warm else None
        self.boots.append(report)
        keep = self.evidence / f'boot{len(self.boots)}'
        keep.mkdir()
        for name in ('uart0.log', 'events.log', 'report.json'):
            if (folder / name).is_file():
                shutil.copyfile(folder / name, keep / name)
        if (folder / 'frame.pgm').is_file():
            shutil.copyfile(folder / 'frame.pgm', keep / 'frame.pgm')
        b, a = report['before'], report['after']
        print(f"{self.name} {len(self.boots)} {note}: {report['end']} {report['ms']} ms, {b['state']}/{b['attempts']} -> {a['state']}/{a['attempts']}, "
              f"AP entered {report['ap_entered']}, AP now {report['ap_is']}, ops {report['flash_ops']}, host {report['host_s']} s", flush=True)
        return report

    def change_nand(self, change):
        """Damage the NAND between two boots, as a bad AP might have done. change(pages) edits the dict in place."""
        pages = fi.load_nand(self.state['nand'])
        change(pages)
        fi.save_nand(self.state['nand'], pages)

    IMAGES = {}

    def identify(self, nor):
        head = nor[fi.AP:fi.AP + 4]
        magic = 'ok' if head == fi.MAGIC else 'blank' if head == b'\xff' * 4 else head.hex()
        for label, (size, digest) in self.IMAGES.items():
            if fi.ap_digest(nor, size) == digest:
                return f'{label} (magic {magic})'
        return f'neither (magic {magic})'

    def finish(self, verdict=''):
        nand = fi.load_nand(self.state['nand'])
        nor = Path(self.state['nor']).read_bytes()
        same = {}
        for label, low, high in (('slot0', 0x40000, 0xe0000), ('slot1', 0xe0000, 0x180000), ('apc1', 0xc10000, 0xe10000),
                                 ('hifi', 0xe10000, 0xfd0000), ('smf', 0xfd0000, 0xff8000), ('factory', 0xffc000, 0x1000000)):
            same[label] = nor[low:high] == self.first[low:high]
        files = {}
        for partition in ('nand_font', 'nand_ota', 'nand_data'):
            found = fi.read_files(nand, partition)
            files[partition] = {k: [len(v), hashlib.sha256(v).hexdigest()[:16]] for k, v in found.items()}
            for path, data in found.items():
                if path.endswith(('OtaRuntimeInfo.json', 'otainstalllog.lz4')):
                    (self.evidence / Path(path).name).write_bytes(data)
        result = {'scenario': self.name, 'verdict': verdict, 'end_ap': self.identify(nor), 'ap_partition_sha256': fi.ap_digest(nor),
                  'validation_end': fi.validation(nor), 'nor_unchanged': same, 'nand_files_end': files, 'boots': self.boots}
        (self.evidence / 'result.json').write_text(json.dumps(result, indent=1))
        return result


def register(label, image):
    Scenario.IMAGES[label] = (len(image), hashlib.sha256(b'\xff' * 4 + image[4:]).hexdigest())


INSTALL_MS, TRIAL_MS, LONG_MS = 180000, 10000, 150000
ASK = chain.BOOTMODE_OTA | chain.BOOTMODE_REBOOT        # what the AP's boardctl(0xFF04, 4) leaves in 0x40080038


class Bench:
    def __init__(self, work, evidence, recovery):
        self.work, self.evidence, self.recovery = Path(work), Path(evidence), recovery

    def open(self, name, **options):
        state = start.base(self.work / name / 'start', recovery=self.recovery, **options)
        return Scenario(name, self.work, self.evidence, state)

    def staged(self, name, image, **options):
        """Glasses that run the old AP, with a package staged by it and the request for the recovery written."""
        s = self.open(name, staged=fi.ap_package(image), **options)
        s.mode = ASK
        return s


def follow(s, note, boots, **options):
    """Boot until the AP is entered and still runs at the time limit, or the recovery stops by itself."""
    for _ in range(boots):
        report = s.boot(note, **options)
        if not report['end'].startswith('reset:'):
            return report
    return report


def bad_ap(bench, name, image, trial_ms=TRIAL_MS, **options):
    s = bench.staged(name, image, **options)
    s.boot('install', milliseconds=INSTALL_MS)
    first = s.boot('trial of the new AP', milliseconds=trial_ms)
    s.boot('after the reset' if first['end'].startswith('reset:') else 'after the key-hold reset', milliseconds=INSTALL_MS)
    s.boot('next', milliseconds=20000)
    return s


def b(bench):
    return bad_ap(bench, 'b-hang', tiny.build('hang'))


def b2(bench):
    """As b, but nobody resets for 150 s: does anything bring it back without the key?"""
    return bad_ap(bench, 'b2-hang-no-key-for-150-s', tiny.build('hang'), trial_ms=LONG_MS)


def c(bench):
    return bad_ap(bench, 'c-fault', tiny.build('fault'))


def d(bench):
    return bad_ap(bench, 'd-never-confirms', tiny.build('run'), trial_ms=30000)


def d2(bench):
    return bad_ap(bench, 'd2-resets-itself', tiny.build('selfreset', seconds=10))


def w(bench):
    return bad_ap(bench, 'w-own-watchdog', tiny.build('watchdog'))


# As large as the old AP. The other trial images replace only its first 16 KB, so that the rest of the old AP is still in NOR
# when the rollback starts: there an incomplete restore would look complete.
FULL = 0x930000


def no_backup(bench, name, backup, boots=4, image=None, **options):
    s = bench.staged(name, image or tiny.build('hang'), backup=backup, **options)
    s.boot('install', milliseconds=INSTALL_MS)
    s.boot('trial of the new AP', milliseconds=5000)
    started = 0
    for n in range(boots):
        started += s.boot('after the reset by hand' if not n or started else f'round {n + 1}', milliseconds=40000 if not started else 10000)['ap_entered']
        if started == 2:
            break
    return s


def b3(bench):
    return bad_ap(bench, 'b3-hang-full-size', tiny.build('hang', pad=FULL))


def e1(bench):
    return no_backup(bench, 'e1-backup-empty', {})


def e2(bench):
    files = fi.package(start.STOCK)
    del files['nuttx_ap.bin']
    return no_backup(bench, 'e2-backup-without-ap-file', files)


def e3(bench):
    files = fi.package(start.STOCK)
    files['nuttx_ap.bin'] = files['nuttx_ap.bin'][:0x400000]
    return no_backup(bench, 'e3-backup-ap-file-cut-short', files, image=tiny.build('hang', pad=FULL))


def e4(bench):
    files = fi.package(start.STOCK)
    del files['OtaFileInfo.json']
    return no_backup(bench, 'e4-backup-without-manifest', files)


def e5(bench):
    files = fi.package(start.STOCK)
    image = bytearray(files['nuttx_ap.bin'])
    image[0x500000] ^= 1
    files['nuttx_ap.bin'] = bytes(image)
    return no_backup(bench, 'e5-backup-ap-file-one-bit-wrong', files, image=tiny.build('hang', pad=FULL))


def e6(bench):
    """The backup is complete, but the Bluetooth core's NOR does not pass the recovery's check."""
    return no_backup(bench, 'e6-bluetooth-flash-not-usable', 'full', boots=3, bth_calibration=False)


def damaged(bench, name, change, boots=3):
    s = bench.staged(name, tiny.build('hang'))
    s.boot('install', milliseconds=INSTALL_MS)
    s.boot('trial of the new AP', milliseconds=5000)
    s.change_nand(change)
    follow(s, 'recovery, NAND damaged before it', boots, milliseconds=20000)
    return s


def e7(bench):
    """The whole NAND blank, the block map too."""
    return damaged(bench, 'e7-nand-blank', dict.clear)


def e8(bench):
    """Only /mnt/nand_data unreadable, the backup intact."""
    first, count = fi.NAND['nand_data']

    def change(pages):
        for page in [n for n in pages if first <= n < first + count]:
            pages[page] = bytes(fi.PAGE + fi.SPARE)
    return damaged(bench, 'e8-nand-data-destroyed', change)


def a(bench):
    s = bench.staged('a-confirms', tiny.build('confirm'))
    s.boot('install', milliseconds=INSTALL_MS)
    s.boot('trial, the AP confirms', milliseconds=5000)
    s.boot('after a reset', milliseconds=5000)
    s.boot('after another reset', milliseconds=5000)
    return s


def g1(bench):
    """The running AP itself asks for the recovery, with a package staged."""
    s = bench.open('g1-ap-asks-for-recovery', installed=tiny.build('recovery'), staged=fi.ap_package(tiny.build('confirm')))
    s.boot('old AP writes the request and resets', milliseconds=20000)
    s.boot('install', milliseconds=INSTALL_MS)
    s.boot('trial, the AP confirms', milliseconds=5000)
    s.boot('after a reset', milliseconds=5000)
    return s


def g2(bench):
    """A confirmed AP writes RBK! and resets: "take me back"."""
    s = bench.open('g2-ap-writes-rollback-word', installed=tiny.build('rollback'))
    s.boot('AP writes RBK! and resets', milliseconds=20000)
    s.boot('rollback', milliseconds=INSTALL_MS)
    s.boot('next', milliseconds=20000)
    return s


def g3(bench):
    """The AP asks for the recovery and nothing is staged."""
    s = bench.open('g3-ap-asks-nothing-staged', installed=tiny.build('recovery'))
    s.boot('AP writes the request and resets', milliseconds=20000)
    s.boot('recovery', milliseconds=INSTALL_MS)
    s.boot('next', milliseconds=20000)
    return s


# Power cuts. The old AP is a small image here, so that a whole rollback takes seconds; the recovery's steps are the same.
OLD = {'seconds': 5, 'pad': 0x14000, 'version': 'old'}


def cut(bench, phase, spec, keep_request=False):
    """Cut the power at one flash operation of one boot, then power on again and follow what happens."""
    old = tiny.build('run', **OLD)
    s = bench.staged(f"f-{phase}-{spec.replace(':', '-')}{'-request-kept' if keep_request else ''}", tiny.build('hang'),
                     installed=old, backup=fi.ap_package(old))
    for step in ('install', 'trial', 'rollback'):
        hit = step == phase
        report = s.boot(step + (' CUT' if hit else ''), milliseconds=3000 if step == 'trial' else INSTALL_MS, cut=spec if hit else None)
        if hit:
            if not report['end'].startswith('power'):
                raise RuntimeError(f"the cut {spec} was not reached: {report['end']}")
            break
    if keep_request:
        s.mode = ASK
    entered = []
    while len(entered) < 2 and len(s.boots) < 9:         # two boots in a row that reach an AP settle it
        report = s.boot('power on' if not entered else 'key-hold reset', milliseconds=3000 if entered else 8000)
        entered = entered + [report['ap_is']] if report['ap_entered'] else []
        if not report['ap_entered'] and report['end'] == 'time-limit':
            s.boots[-1]['note'] += ' (not finished)'
    return s


CUTS = [(phase, f'ota_flag:erase:{n}:after', False) for phase, count in (('install', 7), ('trial', 1), ('rollback', 2)) for n in range(1, count + 1)]
CUTS += [('install', 'ap:erase:1:after', False), ('install', 'ap:program:10:torn', False), ('install', 'ap:program:10:torn', True),
         ('rollback', 'ap:erase:1:after', False), ('rollback', 'ap:program:60:torn', False), ('install', 'ota_flag:erase:1:before', False),
         ('trial', 'ota_flag:erase:1:before', False), ('trial', 'ota_flag:erase:1:torn', False), ('trial', 'ota_flag:program:2:torn', False)]


SCENARIOS = {f.__name__: f for f in (a, b, b2, b3, c, d, d2, w, e1, e2, e3, e4, e5, e6, e7, e8, g1, g2, g3)}
SCENARIOS.update({f'f{n}': functools.partial(cut, phase=phase, spec=spec, keep_request=keep) for n, (phase, spec, keep) in enumerate(CUTS, 1)})


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('names', nargs='+', choices=[*SCENARIOS])
    p.add_argument('--work', type=Path, required=True, help='folder for the large flash images')
    p.add_argument('--evidence', type=Path, default=chain.HERE.parent.parent / 'runs/recovery')
    p.add_argument('--batch', required=True, help='name of a new folder for this series of runs')
    p.add_argument('--recovery', default='1.0.7.22', choices=[*start.RECOVERY])
    args = p.parse_args()
    register('old AP (r107)', (start.STOCK / 'nuttx_ap.bin').read_bytes())
    for mode in tiny.MODES:
        register(f'new AP (tiny {mode})', tiny.build(mode, seconds=10 if mode == 'selfreset' else 5))
    register('new AP (tiny hang, full size)', tiny.build('hang', pad=FULL))
    register('old AP (tiny)', tiny.build('run', **OLD))
    bench = Bench(args.work / args.batch / args.recovery, args.evidence / args.batch / args.recovery, args.recovery)
    for name in args.names:
        result = SCENARIOS[name](bench).finish()
        print(f"{name}: end AP {result['end_ap']}, validation {result['validation_end']}", flush=True)


if __name__ == '__main__':
    main()
