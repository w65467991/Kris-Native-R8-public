"""D1-T's command state, stock store trace and mutation checks against the host peer."""
from errno import EACCES, EBADMSG, ECANCELED, EINVAL, EIO, ENODEV, ENOMEM, EOVERFLOW, ETIMEDOUT
import json
import os
from pathlib import Path
import re
import resource
import subprocess
import sys

from run import MONO_HEAD, check_measurements, check_start_clock, check_steps


HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'
WORDS_A = 'cmu20 cmu90 cmu94 cmu9c cmu1e0 cmu1e8 cmu194 cmu1a0 cmu1ac irq78'.split()
WORDS_B = 'cmu1b8 cmu1bc cmu1c0 cmu284 aonc8 aon90 aon94 aon148 psca8 psc180 psc16c psc174 slp rsc'.split()
BT_WORDS = 'words c bt rx=12 tx=34 spur=0 free=4 flags=01234567 head=00000000 d0=00000000/00000001/12/abcdef00'
WATCH_WORDS = dict(cmu1e0='400001e0', cmu194='40000194', cmu90='40000090', psca8='400850a8',
                   psc168='40085168', psc16c='4008516c', psc174='40085174', aon148='40080148', wdt='40082004', tick='40080050')
MAX_BT_WORDS = 'words c ' + 'f' * 216
BANK_CASES = ('banks24-waiting', 'banks24-down', 'banks24-lock', 'banks24-truncate')
WATCH_CASES = ('hold', 'hold-slp-skipped', 'wfi')
EXCHANGE_CASES = ('sleep-rounds', 'sleep-in-flight', 'sleep-stop-race', 'sleep-lock', 'wake-lock', 'sleep-status',
                  'sleep-request', 'wake-request', 'wake-zero', 'sleep-mode', 'sleep-in-reset', 'sleep-no-status',
                  'sleep-reset-stale', 'tx-partial')
CAPTURE_CASES = ('ok', 'unknown', 'set-silent', 'set-failed', 'job', 'free-reply', 'refused', 'no-status',
                 'get-refused', 'set-send', 'fifo-dirty', 'late-first-frame', 'gap', 'stall', 'slow-pace',
                 'pace-rounds', 'empty-window', 'no-source', 'sysfreq-refused', 'sysfreq-skip', 'steps-clip')
LICENCE_CONTINUED = {
    'refused': (0, 0, '00000011'),
    'no-status': (0, -ETIMEDOUT, 'ffffffff'),
    'get-refused': (-ECANCELED, 0, '00000000'),
    'set-send': (-ENOMEM, 0, '00000000'),
}
TRACE_CASES = ('trace', 'map', 'power', 'no-resource', 'watchdog', 'reset-low', 'no-stop-ack', 'no-axi-semaphore',
               'no-iomux-stop', 'no-iomux-island', 'no-stop-readback', 'reset-stuck', 'no-axi-release', 'no-stop-fence',
               'sleep')


def stores(output):
    return [(int(address, 16), int(value, 16), lock)
            for address, value, lock in (line.split()[2:] for line in output.splitlines() if line.startswith('store '))]


def stop_trace(output):
    return output.split('\ntrace begin\n', 1)[1].split('\ntrace end\n', 1)[0]


def hexword(value):
    assert re.fullmatch('[0-9a-f]{8}', value), value
    return int(value, 16)


def words(line, kind):
    if kind == 'd':
        match = re.fullmatch(r'words d tcm denied=(\d+) rx=(\d+) ret=(\d+) launch=(\d+) fifo=(\d+) diag=(\d+)', line)
        assert match, line
        total, *sites = map(int, match.groups())
        assert total == sum(sites), line
        return
    prefix, actual, *parts = line.split()
    fields = dict(part.split('=', 1) for part in parts)
    assert len(line) <= 224 and prefix == 'words' and actual == kind, line
    assert list(fields) == (WORDS_A if kind == 'a' else WORDS_B), line
    if kind == 'a':
        values = {key: hexword(fields[key]) for key in WORDS_A[:-1]}
        assert re.fullmatch('0|[1-9][0-9]*', fields['irq78']), line
        return {**values, 'irq78': int(fields['irq78'])}
    values = {key: hexword(fields[key]) for key in WORDS_B[:-2]}
    assert re.fullmatch('--|[0-9a-f]{2}', fields['slp']), line
    values['slp'] = fields['slp']
    values['rsc'] = None if fields['rsc'] == '--' else tuple(hexword(da) for da in fields['rsc'].split('/'))
    assert values['rsc'] is None or len(values['rsc']) == 2, line
    return values


def check_timing(output, require_writes=True, last='stop done '):
    phase, result, word = None, None, None
    wrote = set()
    sequence = 0
    previous = None
    snapshots = []
    capture = False
    before_release = False
    for line in output.splitlines():
        if line in ('capture trace begin', 'exchange trace begin'):
            capture = True
        elif line in ('capture trace end', 'exchange trace end'):
            capture = False
        elif line.startswith('store ') and not capture:
            _, ms, address, _, _ = line.split()
            assert phase and result is None, (line, phase, result)
            assert int(ms) - phase[1] >= 300, (phase, line)
            wrote.add((phase[0], address))
        elif line.startswith('lockread ') and not capture:
            assert phase and result is None, (phase, result, line)
        elif line.startswith('wire '):
            _, number, ms, body = line.split(' ', 3)
            assert int(number) == sequence + 1, line
            sequence, ms = int(number), int(ms)
            if before_release:
                assert body == 'rung=05 begin', body
                before_release = False
            if re.fullmatch(r'(rung=\d\d|stop=[1-6]) begin', body):
                assert phase is None, body
                if body == 'rung=01 begin':
                    assert previous.startswith('words d tcm '), previous
                if body == 'rung=05 begin':
                    assert previous.startswith('words b '), previous
                phase = (body.split()[0], ms)
                result = word = None
                snapshots = []
            elif re.fullmatch(r'(rung=\d\d|stop=[1-6]) result=[a-z-]+ errno=-?\d+ ms=\d+', body):
                assert phase and body.startswith(phase[0] + ' ') and ms - phase[1] >= 300 and result is None, body
                result = ms
            elif body.startswith('words '):
                kind = body[6]
                if kind == 'c':
                    assert ((body == BT_WORDS and previous.startswith('words b ')) or
                            (body == MAX_BT_WORDS and previous.startswith('watch '))), body
                else:
                    words(body, kind)
                if phase:
                    assert result is not None, body
                    snapshots.append(kind)
                    word = ms
                elif kind == 'b' and not (previous or '').startswith('words a '):
                    before_release = True
            elif body == 'beat':
                assert phase and word is not None and ms - word >= 2000, (word, ms, body)
                assert snapshots == list('abcd'), (phase, snapshots)
                phase = None
            previous = body
    assert sequence and phase is None and previous.startswith(last)
    if require_writes:
        assert {('rung=04', '4008516c'), ('rung=04', '40000094'), ('rung=05', '400800cc'), ('stop=1', '400001a0'),
                ('stop=2', '400800c8'), ('stop=3', '400001a0'), ('stop=4', '40000094'), ('stop=5', '400850a8')} <= wrote, wrote


def stock_stop(case):
    """1.0.4.12 stop table in audio-dsp.md, evaluated on the peer's seeded registers."""
    live = case not in ('map', 'power')
    ipc = [(0xe000e188, 0x1000, 'irq'), (0xe000e288, 0x1000, 'irq'),
           (0xe000e188, 0x8000, 'irq'), (0xe000e288, 0x8000, 'irq')]
    if live:
        ipc += [(0x40000094, 0x249, 'irq')]
    ipc += [(0xe000e180, 0x1000, 'none'), (0xe000e280, 0x1000, 'none')]
    if case == 'no-axi-semaphore':
        return ipc, 1, 'axi-semaphore', -ETIMEDOUT
    if live:
        ipc += [(0x400001a0, 0x80, 'memsc'), (0x400000c0, 1, 'memsc')]
    if case == 'no-stop-ack':
        return ipc, 1, 'axi-idle', -ETIMEDOUT

    reset = [(0x400800c8, 0x400, 'none'), (0x40000020, 0xc000000, 'irq')]
    reset += [(0x40000000 + offset, value, 'none') for offset, value in (
        (0x44, 0xc000000), (0x14, 0xc000000), (0x170, 0x80000), (0x44, 0x80), (0x3c, 0x10000010),
        (0x164, 0x80000), (0x14, 0x80), (0xc, 0x10000010))]
    reset += [(0xe000e188, 0x4000, 'none'), (0xe000e180, 0x80, 'none'), (0x212fffe9, 0, 'none')]
    if case == 'no-iomux-stop':
        return ipc + reset, 2, 'iomux-semaphore', -ETIMEDOUT
    reset += [(0x40000194, 0x7a0e if case == 'sleep' else 0, 'iomux'), (0x40080100, 1, 'iomux')]
    if case == 'no-axi-release':
        return ipc + reset, 3, 'axi-semaphore', -ETIMEDOUT

    release = [(0x400001a0, 0, 'memsc'), (0x400000c0, 1, 'memsc')] if live else []
    doorbells = [(0x40000094, 0xfc0, 'none'), (0x400001e8, 0xfc0, 'none'), (0x4000009c, 0x300030, 'none')]
    island = [(0x40085180, 0, 'irq')]
    island += [(0x400850a8, (0xcafe02f0 if live else 0x10f) | step, 'none') for step in
               (0xcafe02f1, 0xcafe02f3, 0xcafe02f7, 0xcafe03f7, 0xcafe03ff)]
    trace = ipc + reset + release + doorbells + island
    if case == 'no-iomux-island':
        return trace, 5, 'iomux-semaphore', -ETIMEDOUT
    trace += [(0x40080148, 0x87f88007, 'iomux'), (0x4008516c, 0x60006040, 'iomux'),
              (0x40080144, 0x87f88007, 'iomux'), (0x40085174, 0x150, 'iomux'), (0x40080100, 1, 'iomux')]
    if case == 'no-stop-fence':
        return trace, 6, 'timeout', -ETIMEDOUT
    if live:
        trace += [(a, 0, 'none') for a in range(0x23c002c4, 0x23c002d8, 4)]
    if case in ('no-stop-readback', 'reset-stuck'):
        return trace, 6, 'stop-readback', -EIO
    return trace, 6, 'ok', 0


def compare_stop(output, case, regular=None):
    trace, parts, reason, error = stock_stop(case)
    paced = stop_trace(output)
    assert stores(paced) == trace, (stores(paced), trace)
    assert re.search(rf'^stop done result={reason} errno={error} ms=\d+ parts={parts}$', paced, re.M), paced
    smf = parts >= 6 and case not in ('map', 'power')
    assert paced.count('smf cleared') == smf, paced
    if smf:
        assert re.search(r'^smf cleared\n(?:wire \d+ \d+ )?stop=5 result=', paced, re.M), paced
    if regular is not None:
        assert f'regular stop result={reason} errno={error}' in regular, regular
        ordinary = stop_trace(regular)
        assert stores(ordinary) == trace, (stores(ordinary), trace)
        assert ordinary.count('smf cleared') == smf, ordinary
        if smf and case != 'no-stop-fence':
            assert re.search(r'^store \d+ 23c002d4 00000000 none\nsmf cleared$', ordinary, re.M), ordinary
    return len(trace)


def check_start(output):
    power = output.split(' rung=04 begin\n', 1)[1].split(' rung=04 result=', 1)[0]
    expected = [(0x4008516c, 0x20002040, 'iomux'), (0x40080148, 0x80008007, 'iomux'),
                (0x40080144, 0x87f88007, 'iomux'), (0x40085174, 0x150, 'iomux'), (0x40080100, 1, 'iomux')]
    expected += [(0x400850a8, value, 'none') for value in (0xcafe03f7, 0xcafe02f7, 0xcafe02f3, 0xcafe02f1, 0xcafe02f0)]
    expected += [(0x40085180, 8, 'irq'), (0x40000020, 0xc000000, 'irq')]
    expected += [(0x40000000 + offset, value, 'none') for offset, value in (
        (0x10, 0xc000000), (0x48, 0xc000000), (0x160, 0x80000), (0x10, 0x80), (8, 0x10000010),
        (0x174, 0x80000), (0x48, 0x80), (0x40, 0x10000010))]
    expected += [(0x40000020, 0, 'irq'), (0x40000094, 0x800, 'none'), (0x40000194, 0, 'iomux'),
                 (0x40080100, 1, 'iomux'), (0xe000e44e, 0xa0, 'none'), (0xe000e288, 0x4000, 'none'),
                 (0xe000e108, 0x4000, 'none'), (0xe000e180, 0x80, 'none')]
    assert stores(power) == expected, (stores(power), expected)
    assert re.search(r'^attach 78\nstore \d+ e000e44e 000000a0 none$', power, re.M)
    release = output.split(' rung=05 begin\n', 1)[1].split(' rung=05 result=', 1)[0]
    aon = [item for item in stores(release) if 0x40080000 <= item[0] < 0x40081000]
    expected = [(0x40080164, 0x1bc00460, 'none'), (0x400801a4, 4, 'irq'), (0x40080160, 2, 'irq'),
                (0x400800cc, 0x400, 'none'), (0x40080160, 2, 'irq'), (0x400801a4, 0, 'irq')]
    assert aon == expected, (aon, expected)
    wiring = [line.split(' ', 3)[3] for line in output.splitlines() if line.startswith('wire ')]
    before = words(wiring[wiring.index('rung=05 begin') - 1], 'b')
    after = words(wiring[next(i for i, line in enumerate(wiring) if line.startswith('rung=06 result=')) + 2], 'b')
    assert before['cmu1b8'] == before['cmu284'] == 0 and before['slp'] == '00' and before['rsc'] is None
    assert [after[key] for key in WORDS_B[:4]] == [0x180c2040, 0x071a3899, 0x2d261104, 0xffffffff], after
    assert after['rsc'] == (0x20886000, 0x21120000), after
    final = words(next(line for line in reversed(wiring) if line.startswith('words b ')), 'b')
    assert final['slp'] == '--' and final['rsc'][0] == 0, final
    assert any(re.fullmatch(r'ladder done result=ok errno=0 ms=\d+ rungs=10', line) for line in wiring)


def check_banks24(output, case):
    phase = output.split('banks trace begin\n', 1)[1].split('banks trace end\n', 1)[0]
    locked = case != 'banks24-lock'
    # 207 banks(false) with only group 3, and its caller's IOMUX unlock.
    expected = [(0x40080094, 0xff120067, 'iomux'), (0x4008516c, 0x60006040, 'iomux'),
                (0x40080090, 0xff770034, 'iomux'), (0x40085174, 0x158 if case == 'banks24-down' else 0x148, 'iomux'),
                (0x40080100, 1, 'iomux')] if locked else []
    assert stores(phase) == expected, phase
    wire = [(int(ms), line) for _, _, ms, line in
            (row.split(' ', 3) for row in phase.splitlines() if row.startswith('wire '))]
    assert len(wire) == 16 and wire[0][1] == 'banks24 begin', wire
    at = wire[0][0]
    error, reason = (0, 'ok') if locked else (-ETIMEDOUT, 'iomux-semaphore')
    assert wire[1][0] - at >= 300
    assert wire[1][1] == f'banks24 result={reason} errno={error} ms={wire[1][0] - at}', wire
    for row in phase.splitlines():
        if row.startswith(('store ', 'lockread ')):
            assert at + 300 <= int(row.split()[1]) <= wire[1][0], row
    assert words(wire[2][1], 'a')['irq78'] == 0
    snapshot = words(wire[3][1], 'b')
    assert (snapshot['aon90'], snapshot['aon94']) == ((0xff770034, 0xff120067) if locked else (0x8077f234, 0x4112a567))
    assert snapshot['slp'] == '--'
    radio = 'words c bt ' + '0' * 213 if case == 'banks24-truncate' else BT_WORDS
    assert wire[4][1] == radio, wire
    words(wire[5][1], 'd')
    assert wire[6] == (wire[5][0] + 2000, 'beat'), wire
    for sample in range(7, 15, 2):
        assert wire[sample] == (wire[sample - 1][0] + 2000, radio)
        assert wire[sample + 1] == (wire[sample][0], 'beat')
    elapsed = wire[-1][0] - at
    assert 10300 <= elapsed < 15000
    assert wire[-1][1] == f'banks24 done result={reason} errno={error} ms={elapsed}', wire[-1]


def check_sleep(output):
    wire = [line.split(' ', 3) for line in output.splitlines() if line.startswith('wire ')]
    events = [re.fullmatch(r'sleep irq n=(\d+) ms=(\d+) cmu1e0=(\w+) slp=(\w+) act=ret', row[3])
              for row in wire if row[3].startswith('sleep irq ')]
    v = 0xf249 | 0x920492
    expected = [(str(i), f'{v:08x}', f'{0x80 + (i - 1) % 2:02x}') for i in range(1, 5)]
    assert all(events) and [event.group(1, 3, 4) for event in events] == expected
    assert all(int(events[i][2]) <= int(events[i + 1][2]) for i in range(3))
    woken = [re.fullmatch(r'wake irq n=(\d+) ms=(\d+) cmu1e0=(\w+) slp=(\w+)', row[3])
             for row in wire if row[3].startswith('wake irq ')]
    assert all(woken) and [event.group(1, 3, 4) for event in woken] == expected
    assert max(words(row[3], 'a')['irq78'] for row in wire if row[3].startswith('words a ')) == 6
    for mode in ('80', '81'):
        seq = output.split(f'exchange {mode} begin\n', 1)[1].split(f'exchange {mode} end\n', 1)[0]
        want = [(0x40000094, 0x800, 'none'), (0xe000e188, 0x4000, 'none'),
                (0x40080144, 0x800087ff, 'iomux'), (0x40085174, 0x140, 'iomux'),
                (0x40080100, 1, 'iomux'), (0xe000e407, 0xa0, 'none'),
                (0xe000e280, 0x80, 'none'), (0xe000e100, 0x80, 'none')]
        assert stores(seq) == want, seq
        assert re.search(r'^attach 7\nstore \d+ e000e407 000000a0 none$', seq, re.M)
    seq = output.split('exchange wake begin\n', 1)[1].split('exchange wake end\n', 1)[0]
    want = [(0xe000e180, 0x80, 'none'), (0xe000e44e, 0xa0, 'none'),
            (0xe000e288, 0x4000, 'none'), (0xe000e108, 0x4000, 'none'),
            (0x400001e0, v & ~0x492, 'iomux'), (0x400001e0, v & ~0x20492, 'iomux'),
            (0x40080100, 1, 'iomux'), (0x40000194, 0x7e0e, 'irq')]
    assert stores(seq) == want, seq
    assert re.search(r'^attach 78\nstore \d+ e000e44e 000000a0 none$', seq, re.M)


def check_exchange_case(output, case):
    if case == 'sleep-rounds':
        lines = re.findall(r'^wire \d+ \d+ ((?:sleep|wake) irq .*|watch .*)$', output, re.M)
        assert sum(row.startswith('sleep irq ') for row in lines) == 4
        assert sum(row.startswith('wake irq ') for row in lines) == 4
        watch = [row for row in lines if row.startswith('watch ')]
        assert len(watch) == 2 and all(row.endswith(' n78=20 n7=20') for row in watch)
    if case in ('sleep-lock', 'wake-lock', 'sleep-status', 'sleep-request', 'wake-request', 'sleep-mode'):
        assert f'sleep exchange fault={case} ' in output
    if case == 'sleep-mode':
        assert re.search(r'^wire \d+ \d+ sleep irq .* slp=84 act=stop$', output, re.M)
    if case == 'sleep-no-status':
        assert re.search(r'^wire \d+ \d+ sleep irq .* slp=00 act=none$', output, re.M)


def check_capture(output, case):
    phase = output.split('capture trace begin\n')[-1].split('capture trace end\n', 1)[0]
    no_start = case in ('no-source', 'sysfreq-refused')
    one_window = case in ('stall', 'empty-window')
    result, error = ('readback', -EIO) if case in ('gap', 'slow-pace', 'sysfreq-refused') else (
        ('timeout', -ETIMEDOUT) if one_window or no_start else ('ok', 0))
    assert re.search(rf'^wire \d+ \d+ capture done result={result} errno={error} ms=\d+$', phase, re.M), case
    rungs = re.findall(r'^wire \d+ \d+ D2 rung=(\d+) result=(\w+) errno=(-?\d+) ms=\d+$', phase, re.M)
    steps = [11, 20] if no_start else [*range(11, 17), 20] if one_window else list(range(11, 21))
    failing = (11,) if no_start else (16, 19) if case == 'slow-pace' else (16,)
    assert rungs == [(str(n), result, str(error)) if n in failing else (str(n), 'ok', '0') for n in steps], (case, rungs)

    wire = '\n'.join(re.findall(r'^wire \d+ \d+ (.+)$', phase, re.M))
    count = 0 if no_start else 1 if one_window else 2
    windows = check_measurements(wire, case)
    assert len(windows) == count, (case, windows)
    if case == 'slow-pace':
        assert [ms for _, ms, _ in windows] == [4000, 1000], windows
    if case == 'empty-window':
        assert windows == [('D2', 500, 0)], windows
    descriptors = re.findall(r'^D2 first descriptor .+$', wire, re.M)
    assert descriptors == ['D2 first descriptor bytes=240 id=4294967294 stamp=0 direct=00000000 '
                           'start=400 offset=0 previous=0'] * count, (case, descriptors)
    assert re.findall(r'^D2 first frame len=240 hex=(\w+)$', wire, re.M) == ([MONO_HEAD] if count else []), (
        'Opus format head', case)
    votes = re.findall(r'^D2 sysfreq .+$', wire, re.M)
    pair = ['D2 sysfreq request result=0 level=19 cmu60=00001f00', 'D2 sysfreq release level=19 cmu60=00001f00']
    if case == 'sysfreq-refused':
        assert votes == ['D2 sysfreq request result=-5 level=19 cmu60=00001f00'], votes
    elif case == 'sysfreq-skip':
        assert votes == ['D2 sysfreq request skipped'] * 2, votes
    else:
        assert votes == pair * (count or 1), votes

    replies = re.findall(r'^D2 set reply id=1d selector=01 flags=(\w\w) len=212$', phase, re.M)
    if case in ('get-refused', 'set-send', 'set-silent'):
        count = 0
    assert replies == ['00' if case == 'set-failed' else '20'] * count, (case, replies)
    unknown = re.findall(r'^D2 unsupported smf=(\w+) ', phase, re.M)
    assert unknown == (['077', '077'] if case == 'unknown' else []), (case, unknown)
    assert len(re.findall(r'^D2 job action=', phase, re.M)) == (4 if case == 'job' else 0), case
    went_on = re.findall(r'^wire \d+ \d+ D2 licence went on (.+)$', phase, re.M)
    expected = []
    if case in LICENCE_CONTINUED:
        auth, state, status = LICENCE_CONTINUED[case]
        expected = [f'auth={auth} state={state} status={status}'] * 2
    assert went_on == expected, (case, went_on)
    if case == 'late-first-frame':
        times = [int(ms) for ms in re.findall(r'^wire \d+ \d+ D2 first frame after ms=(\d+)$', phase, re.M)]
        assert len(times) == 2 and all(995 <= ms <= 1005 for ms in times), (case, times)


def trace_mutations(output, fragment, verify, first_store=0):
    """Delete each store and exchange each adjacent pair of stores."""
    lines = fragment.splitlines(keepends=True)
    at = [index for index, line in enumerate(lines) if line.startswith('store ')][first_store:]
    changes = [(index, None) for index in at] + list(zip(at, at[1:]))
    rejected = 0
    for first, second in changes:
        modified = lines.copy()
        if second is None:
            modified[first] = ''
        else:
            modified[first], modified[second] = modified[second], modified[first]
        if modified == lines:
            continue
        try:
            verify(output.replace(fragment, ''.join(modified), 1))
        except AssertionError:
            rejected += 1
            continue
        raise AssertionError(f'trace mutation survived: {lines[first]}')
    return rejected


def check_watch(rows, began, seconds, first_irq=None, count=0, wake_count=0):
    kept = [(ms, body) for ms, body in rows if not body.startswith(('sleep irq ', 'wake irq '))]
    assert len(kept) == 4 * seconds
    for index in range(0, len(kept), 2):
        ms, body = kept[index]
        assert ms == began + (index // 2 + 1) * 500 and len(body) <= 224
        assert kept[index + 1] == (ms, MAX_BT_WORDS)
        tag, *parts = body.split()
        fields = dict(part.split('=', 1) for part in parts)
        assert tag == 'watch' and list(fields) == ['t', *WATCH_WORDS, 'p7', 'p12', 'p78', 'n78', 'n7'], body
        assert fields['t'] == str(0 if first_irq is None else ms - first_irq)
        assert fields['n78'] == str(count)
        assert fields['n7'] == str(wake_count)
        assert [fields[key] for key in ('p7', 'p12', 'p78')] == (['0', '1', '0'] if first_irq is None else ['1', '0', '1'])
        for key, address in WATCH_WORDS.items():
            assert fields[key] == ('ffffffff' if ms % 1000 < 500 else address), body


def check_watch_case(output, case):
    rows = [(int(ms), body) for ms, body in re.findall(r'^wire \d+ (\d+) (.*)$', output, re.M)]
    logged = set(output.splitlines())
    for _, body in rows:
        assert len(body) <= 224 and body in logged, body
    bodies = [body for _, body in rows]
    assert bodies.index('no-wfi on') < bodies.index('rung=01 begin')
    if case == 'wfi':
        assert bodies.count('hold skipped no sleep irq') == 1 and 'hold end' not in bodies
        refused = [body for body in bodies if 'result=refused' in body]
        assert refused == [f'wfi done result=refused errno={-error} ms=0' for error in (ENODEV, EINVAL, EINVAL, ENODEV)]
        assert bodies.count('no-wfi off') == 2 and bodies.count('no-wfi on') == 3
        for seconds in (1, 60):
            start = bodies.index(f'wfi begin seconds={seconds}')
            done = bodies.index(f'wfi done result=ok errno=0 ms={seconds * 1000}')
            assert bodies[start + 1] == 'no-wfi off' and bodies[done - 1] == 'no-wfi on'
            check_watch(rows[start + 2:done - 1], rows[start][0], seconds)
        return

    start, end = bodies.index('hold begin seconds=15'), bodies.index('hold end')
    assert bodies.count('hold begin seconds=15') == bodies.count('hold end') == 1
    masks = [body for body in bodies if body.startswith('dsp wake masks ')]
    assert len(masks) == 1 and bodies[start - 1] == masks[0], 'the wake masks come once, just before the hold'
    assert [part.split('=')[0] for part in masks[0].split()[3:]] == ['m0', 'm1', 'm2', 'm3']
    assert bodies.count('no-wfi on') == 1 and 'hold skipped no sleep irq' not in bodies
    irq = next(i for i, body in enumerate(bodies) if body.startswith('sleep irq n=1 '))
    assert bodies[irq - 1] == 'beat' and start == irq + 2 and start < bodies.index('rung=09 begin')     # the wake masks line is between
    forwarded = [body for body in bodies[start + 1:end] if body.startswith('sleep irq ')]
    assert len(forwarded) == (case == 'hold')
    if forwarded:
        assert bodies[start + 1] == forwarded[0] and forwarded[0].startswith('sleep irq n=2 ')
    check_watch(rows[start + 1:end], rows[start][0], 15, rows[irq][0], 1 + len(forwarded), int(case == 'hold'))
    assert rows[end][0] - rows[start][0] == 15000
    probes = [('slp', '212fffe9', 'ff'), ('tunnel', '23c00220', 'ffffffff'), ('control', '20afffa0', None),
              ('dram', '20a80000', None), ('ics', '23c1d000', 'ffffffff')]
    tail = output.split(' hold end\n', 1)[1].split('\nprobes end\n', 1)[0]
    trace = [line for line in tail.splitlines() if line.startswith(('wire ', 'probe read '))]
    if case == 'hold-slp-skipped':
        assert trace.pop(0).endswith(' probe slp skipped')
        probes.pop(0)
    for name, address, value in probes:
        begin = trace.pop(0)
        prefix = f' probe {name} addr={address} begin'
        if name == 'ics':
            assert re.search(re.escape(prefix) + r' cmu1e0=[0-9a-f]{8} slp=[0-9a-f]{2}$', begin), begin
        else:
            assert begin.endswith(prefix), begin
        read_at = int(begin.split()[2]) + 300
        if value is not None:
            assert trace.pop(0) == f'probe read {read_at} {address}'
        ok = trace.pop(0)
        assert ok.endswith(f' probe {name} asleep' if value is None else f' probe {name} ok value={value}')
        assert int(ok.split()[2]) == read_at
        if name == 'ics':
            # The state sampled at the load: here the model sleeps through the probes, as the begin line said.
            assert trace, 'the ICS probe must say in which state its load returned'
            state = trace.pop(0)
            assert state.endswith(' probe ics state ' + begin.split(' begin ', 1)[1]), (begin, state)
            assert re.search(r' cmu1e0=009[0-9a-f]{5} slp=8[01]$', state), state
    assert not trace
    assert bodies[bodies.index('probes end') + 1] == 'rung=09 begin'


def confirms_refused(script):
    result = subprocess.run([sys.executable, '-B', script, '--dsp', '--dsp-trial', '--lens-revision', '107', '--confirm'],
                            env={**os.environ, 'PYTHONPATH': str(BSP.parent)}, capture_output=True, text=True, timeout=10)
    return result.returncode == 2 and '--dsp-trial cannot be used with --confirm' in result.stderr


# Validate the boot log even where forwarding stopped, plus the peer's own
# events. Each wire record must repeat the preceding validated boot line.
SERVE_LOG = re.compile('|'.join((
    r'no-wfi on|beat|hold skipped no sleep irq',
    r'(?:rung=\d\d|stop=[1-6]) (?:begin|result=(?:ok|none) errno=0 ms=\d+)',
    r'ladder done result=ok errno=0 ms=\d+ rungs=10',
    r'stop done result=ok errno=0 ms=\d+ parts=6',
    r'D1 image size=\d+ crc=[0-9a-f]{8} want=[0-9a-f]{8} entry=[0-9a-f]{8}',
    r'D1 copy size=\d+ nor=[0-9a-f]{8} psram=[0-9a-f]{8} cleared=\d+ dirty=\d+',
    r'D1 script addr=[0-9a-f]{8} size=\d+ crc=[0-9a-f]{8} want=[0-9a-f]{8}',
    r'D1 reset bit [0-9a-f]+ before release, [0-9a-f]+ after: says nothing, stop verified by banks',
    r'D1 table slot=[0-9a-f]{8} da0=[0-9a-f]{8} da1=[0-9a-f]{8} features=[0-9a-f]{8} status=[0-9a-f]{2}',
    r'D1 geometry fallback=[0-9a-f]{2} a0=\d+ n0=\d+ id0=[0-9a-f]{8} a1=\d+ n1=\d+ id1=[0-9a-f]{8} h2r=\d+ r2h=\d+',
    r'D1 dump=(?:06|09) addr=[0-9a-f]{8} hex=(?:[0-9a-f]{2}){1,32}',
    r'D1 virtio ids=[0-9a-f]{8}/[0-9a-f]{8} features=[0-9a-f]{8} status=[0-9a-f]{2}',
    r'D1 ns name=smf_m55c0_hifi4 addr=[0-9a-f]{8} result=0',
    r'D1 smf kind=(?:private type=000 len=5 hex=[0-9a-f]{10}|media type=0f3 len=8 hex=[0-9a-f]{16})',
    r'D1 ics registered=[0-9a-f]{2} ready=[0-9a-f]{2}',
    r'D2 staged wakeup=\d+ up=\d+ cleared=\d+',
    r'D2 sysfreq (?:hold (?:request user=62 level=19|skipped)|request skipped)',
    r'D2 sysfreq (?:hold (?:release )?|request )result=0 level=\d+ cmu60=[0-9a-f]{8}',
    r'D2 sysfreq release level=\d+ cmu60=[0-9a-f]{8}',
    r'D2 rung=\d\d result=(?:ok|error|timeout|readback) errno=-?\d+ ms=\d+',
    r'D2 codec id=\d+ rate=\d+ bits=\d+ ch=\d+ map=[0-9a-f]{5} result=0',
    r'D2 set reply id=1[cd] selector=01 flags=20 len=\d+',
    r'D2 licence get=\d+ set=\d+ crc=[0-9a-f]{8} status_bytes=\d+ status=[0-9a-f]{8}',
    r'D2 event id=12 subtype=\d+ size=\d+',
    r'D2 unsupported smf=0f3 id=00 action=01 flags=11 len=56',
    r'D2 fifo bus=[0-9a-f]{8} ap=[0-9a-f]{8} slots=\d+ bytes=\d+',
    r'D[23] first descriptor bytes=\d+ id=\d+ stamp=\d+ direct=[0-9a-f]{8} start=[0-9a-f]+ offset=[0-9a-f]+ previous=[0-9a-f]+',
    rf'D2 first frame len=240 hex={MONO_HEAD}',
    r'D3 first frame len=248 hex=(?:(?:61){8}bc0{46}|000000f001000000(?:bc0{46}|(?:5741|5f41|bf43)0{44}))',
    r'D2 first frame after ms=\d+',
    r'D2 clock t=\d+ cmu60=[0-9a-f]{8} cmu70=[0-9a-f]{8} cmua8=[0-9a-f]{8} cmue4=[0-9a-f]{8} level=\d+',
    r'D2 frames ms=\d+ frames=\d+ fps=\d+\.\d bytes=\d+ gaps=\d+ ts_gaps=\d+ fifo_high=\d+',
    r'D2 rounds irq78=\d+ irq7=\d+',
    r'D3 image=(?:copied|reused) reuse_ms=\d+ write_ms=\d+ check_ms=\d+',
    r'D3 fifo addr=[0-9a-f]{8} size=\d+ kind=psram',
    r'D2 frame refused why=(?:order|place|size) bytes=512 id=38 direct=[0-9a-f]{8} start=[0-9a-f]+ offset=[0-9a-f]+ previous=26c8',
    r'D3 alone refused why=(?:unverified|busy) ms=\d+',
    r'D3 serve refused why=hold',
    r'D3 serve begin seconds=\d+ (?:ch=1 pickup=-|ch=2 pickup=(?:ahead|around))',
    r'D3 serve odd n=[1-8] why=(?:size bytes=\d+|opus toc=[0-9a-f]{2}) id=\d+',
    r'D3 serve odd2 n=[1-8] toc=[0-9a-f]{2} count=[0-9a-f]{2} id=\d+',
    r'D3 serve window open ms=\d+',
    r'D3 serve wait n=[1-8] ms=\d+',
    r'D3 serve attach n=\d+ ms=\d+',
    r'D3 serve detach n=\d+ packets=\d+ ms=\d+',
    r'D3 serve pickup ignored',
    r'D3 serve reader gave up ms=\d+',
    r'D3 serve end why=(?:time|phone|fault) ms=\d+',
    r'D3 serve switch n=\d+ from=[12] to=[12] pickup=(?:-|ahead|around) ms=\d+',
    r'D3 serve rate n=\d+ rate=[012] frame_ms=(?:20|40|60)',
    r'D3 serve switched n=\d+ ch=[12] took=\d+ result=-?\d+ ms=\d+',
    r'D3 serve part n=\d+ ch=[12] ms=\d+ frames=\d+ handed=\d+ drained=\d+ overrun=\d+ gaps=\d+ ts_gaps=\d+ '
    r'ap_ms=\d+/\d+/\d+ stamp=\d+/\d+/\d+ slow=\d+',
    r'D3 serve takeover alone ms=\d+ result=-?\d+',
    r'D3 serve frames=\d+ handed=\d+ drained=\d+ overrun=\d+ bytes=\d+ gaps=\d+ ts_gaps=\d+ opens=\d+ fifo_high=\d+',
    r'D[23] pace n=\d+ ap_ms=\d+/\d+/\d+ stamp=\d+/\d+/\d+ slow=\d+',
    r'D[23] steps (?:ap|stamp)=\d{1,4}(?:,\d{1,4}){0,15}',
    r'D[23] steps more=\d+',
    r'(?:serve|capture) done result=(?:ok|error|timeout|readback|layout|overrun) errno=-?\d+ ms=\d+',
)))

SERVE_PEER = re.compile('|'.join((
    r'(?:capture|serve) trace (?:begin|end)',
    r'store \d+ [0-9a-f]{8} [0-9a-f]{8} (?:iomux|irq|memsc|none)',
    r'lockread \d+ [0-9a-f]{8}|attach 78|smf cleared',
    r'follow (?:capture (?:low|high)|add n=\d+ id=1[cd] mode=[234] ms=\d+|'
    r'mode command=094 id=1c selector=1 mode=[23] ms=\d+|(?:remove(?: ack)?|licence) n=\d+ id=1[cd] ms=\d+|'
    r'OPENED n=\d+ ms=\d+|OPTIONS result=\d+ rate=\d+ ms=\d+|closed stream ms=\d+|'
    r'recorder n=\d+ br=\d+ dms=\d+|stereo packets=\d+|queue offered=\d+ overrun=\d+|queue kept=\d+\.\.\d+|'
    r'takeover packets=\d+ rate=[02] bound=\d+|'
    r'first stereo packet took=\d+|mono packets in 3000 ms from open handling=\d+|'
    r'wake packets=\d+ due=\d+|switch wait expired after=\d+|verified stop took=\d+)',
    r'follow request ms=\d+ (?:\{"rc":1,"flags":1\}|\{"rc":2\}|'
    r'\{"rc":1,"ch":2,"pickup":"(?:around|ahead)","fast":0,"lag":500,"rate":[012]\})',
    r'serve codec release ms=\d+',
    r'serve alone start ms=\d+ released=\d+',
    r'serve phone packets=\d+ retries=\d+ takeovers=\d+ errors=\d+ alone=\d+',
)))


def check_serve_report(text):
    report = json.loads(text)
    assert json.dumps(report, separators=(',', ':')) == text and len(text) < 1536
    assert list(report) == ['mic', 'stream', 'trial', 'serve']
    for obj, keys in (
        (report['mic'], 'on error pmu frames lost load hz wrong div alive wearer someone rms peak path dsp'),
        (report['mic']['dsp'], 'up stage error licence frames bytes gaps late square seconds'),
        (report['stream'], 'open ch pickup rate packets dropped restarts late load loadMax path'),
        (report['trial'], 'state rung part error request unsent sleeps stop_fault'),
        (report['serve'], 'n why error open_ms attach_ms end_ms window_ms frames handed drained overrun bytes '
                          'gaps ts_gaps opens takeover ap stamp slow waits ch odd refused kind switches two_ms two_frames two_handed one_ms two_rate'),
    ):
        assert list(obj) == keys.split()
        for key, value in obj.items():
            if key == 'dsp':
                continue
            if key == 'pmu':
                hexword(value)
            elif key in ('stage', 'state', 'path', 'why', 'stop_fault'):
                assert value in ('waiting', 'up', 'down', 'serve', 'Alone', 'DSP', 'Error', 'none', 'iomux-semaphore',
                                 'open', 'phone', 'time', 'fault')
            elif key in ('hz', 'rms', 'peak', 'square', 'ap', 'stamp'):
                assert len(value) == {'rms': 5, 'peak': 5, 'square': 2}.get(key, 3) and all(type(n) is int for n in value)
            else:
                assert type(value) is int
    return report


REDACTED_FIRST_FRAME = 'D3 first frame len=248 hex=' + '0' * 64


def check_serve_trace(output, case):
    wire, reports, previous = [], {}, None
    for number, line in enumerate(output.splitlines(), 1):
        sent = re.fullmatch(r'wire \d+ \d+ (.+)', line)
        report = re.fullmatch(r'serve report (before|first|second|final|retained|next|maximum) (.+)', line)
        if sent:
            assert sent[1] == previous, (case, 'unexpected wire line', number)
            wire.append(sent[1])
        elif report:
            assert report[1] not in reports
            reports[report[1]] = check_serve_report(report[2])
        elif (line == BT_WORDS or SERVE_LOG.fullmatch(line) or
              (case == 'serve-rate-odd-prefix' and line == REDACTED_FIRST_FRAME)):
            previous = line
            continue
        elif line.startswith(('words a ', 'words b ', 'words d ')):
            words(line, line[6])
            previous = line
            continue
        else:
            assert line == f'PASS: {case}' or SERVE_PEER.fullmatch(line), (case, 'unexpected trace line', number)
        previous = None
    return wire, reports


STEREO_STREAMS = ('serve-stream', 'serve-ahead', 'serve-link-refused', 'serve-odd-size', 'serve-odd-big',
                  'serve-odd-opus', 'serve-all-odd', 'serve-odd-gaps', 'serve-bad-order', 'serve-bad-place', 'serve-bad-direct')


def check_stereo_stream(case, lines, reports):
    # The opening descriptor seeds the clocks. The peer then supplies indices 1..149
    # before the deadline, with the phone attached for indices 25..149 (2.5 s).
    bad_address = case.startswith('serve-bad-')
    pushed = case == 'serve-link-refused'
    odd = {
        'serve-odd-size': range(40), 'serve-all-odd': range(150),
        'serve-odd-big': [40], 'serve-odd-opus': [40], 'serve-odd-gaps': [149],
    }.get(case, [])
    expected = []
    odd2 = []
    for n, index in enumerate(odd[:8], 1):
        if case in ('serve-odd-opus', 'serve-odd-gaps'):
            why = 'opus toc=5b'
        else:
            why = 'size bytes=512' if case == 'serve-odd-big' else 'size bytes=200'
        frame_id = (index - 2 + (case == 'serve-odd-gaps')) % 2**32
        expected.append(f'D3 serve odd n={n} why={why} id={frame_id}')
        if why == 'opus toc=5b':
            odd2.append(f'D3 serve odd2 n={n} toc=5b count=41 id={frame_id}')
    assert [line for line in lines if line.startswith('D3 serve odd ')] == expected
    assert [line for line in lines if line.startswith('D3 serve odd2 ')] == odd2
    dropped = [] if odd2 else odd
    assert sum(line.startswith('D3 first descriptor ') for line in lines) == 1
    # The head is owed until a frame is accepted, so 40 odd frames at the start do not lose it.
    assert sum(line.startswith('D3 first frame len=') for line in lines) == (case != 'serve-all-odd')
    # An odd frame outside the FIFO is refused by its size before its address is looked at.
    assert not any(line.startswith('D3 direct ') for line in lines)
    if bad_address:
        refusal, = [line for line in lines if line.startswith('D2 frame refused ')]
        why = 'size' if case == 'serve-bad-direct' else case.split('-')[-1]
        assert refusal.startswith(f'D2 frame refused why={why} ') and ('direct=00000000' in refusal) == (why != 'size')
        error = -EOVERFLOW if case == 'serve-bad-order' else -EBADMSG
    else:
        error = -EIO if case in ('serve-all-odd', 'serve-odd-gaps') else 0
    assert reports['final']['trial']['error'] == reports['final']['serve']['error'] == error
    for label, elapsed, count, refused in (
        ('first', 750, 38, 6), ('second', 1750, 88, 11),
        ('final', 800 if bad_address else 3000, 40 if bad_address else 150, 11),
    ):
        if label == 'second' and bad_address:
            assert label not in reports
            continue
        live = label != 'final'
        served, stream = reports[label]['serve'], reports[label]['stream']
        assert served['window_ms'] == elapsed and served['ch'] == 2 and served['opens'] == 1
        assert served['odd'] == sum(i < count for i in odd)
        assert served['frames'] == sum(i not in dropped for i in range(1, count))
        assert served['handed'] == sum(i not in dropped for i in range(25, count))
        assert served['bytes'] == 248 * served['frames']
        assert served['refused'] == (refused if pushed else 0)
        assert stream['ch'] == 2 and stream['rate'] == 0
        if live:
            assert served['why'] == 'open' and served['takeover'] == 1 and not served['end_ms']
            assert stream['path'] == 'DSP' and stream['dropped'] == served['refused']
        else:
            assert served['takeover'] == 0 and stream['restarts'] == 1 and stream['packets'] > served['handed']
            assert (stream['dropped'] > served['refused']) == pushed


def check_serve(output, case):
    wire, reports = check_serve_trace(output, case)
    if case == 'serve-report-max':
        report = reports['maximum']
        assert report['mic']['dsp']['frames'] == report['stream']['packets'] == report['trial']['request'] == 2**32 - 1
        assert report['serve']['why'] == 'fault' and report['serve']['slow'] == report['serve']['waits'] == 2**32 - 1
        assert report['serve']['two_rate'] == 2
        assert report['serve']['ch'] == report['serve']['kind'] == 2
        assert report['serve']['odd'] == report['serve']['switches'] == 2**32 - 1
        assert all(report['serve'][key] == 2**32 - 1 for key in ('two_ms', 'two_frames', 'two_handed', 'one_ms'))
        assert report['serve']['refused'] == report['serve']['bytes'] == 2**32 - 1
        print(f"Maximum trial report: {len(json.dumps(report, separators=(',', ':')))} bytes in 1536")
        return
    relink = case == 'serve-relink'
    if relink or case == 'serve-idle':
        trace = output.split('serve trace begin\n', 1)[1].split('serve trace end\n', 1)[0]
        lines = [line for line in trace.splitlines() if line.startswith(('D2 ', 'D3 ', 'serve done '))]
        assert not any(line.startswith(('D3 serve attach ', 'D3 serve end ', 'D3 serve frames=', 'serve done '))
                       for line in wire)
        if not relink:
            assert reports['final']['trial']['unsent'] > 0
    else:
        lines = wire
    serve = [line for line in lines if line.startswith(('D3 serve ', 'D3 pace ', 'D3 steps ', 'serve done '))]
    if case == 'serve-no-hold':
        assert serve == ['D3 serve refused why=hold']
        return
    refusals = [line.split()[3] for line in wire if line.startswith('D3 alone refused ')]
    busy = case in ('serve-start-hang', 'serve-capture-hang', 'serve-announce-hang')
    blocked = 2 if case == 'serve-capture-failed' else int(case == 'serve-release-failed')
    assert refusals == ['why=unverified'] * blocked + ['why=busy'] * busy
    if case == 'serve-parse':
        assert [line for line in serve if line.startswith('D3 serve begin ')] == [
            f'D3 serve begin seconds=120 ch={ch} pickup={"ahead" if ch == 2 else "-"}' for ch in (1, 1, 1, 2, 2)]
        assert sum(line.startswith('serve done result=ok errno=0 ') for line in serve) == 5
        return
    reader = case in ('serve-hang-window', 'serve-hang-removal')
    if busy or reader or case.startswith('serve-capture-'):
        assert 'capture done result=ok errno=0 ' in output
    if case.startswith('serve-capture-'):
        if case == 'serve-capture-failed':
            assert serve == [f'serve done result=readback errno={-EIO} ms=0']
            assert output.index('D2 rung=17 result=timeout') < output.index('D3 alone refused')
            assert output.rindex('D3 alone refused') < output.index('stop done result=ok') < output.index('serve alone start')
        elif case == 'serve-capture-cancel':
            assert f'capture done result=error errno={-ECANCELED} ' in output
            assert output.index('serve codec release') < output.index('D2 rung=20 result=ok') < output.index('serve alone start')
            assert len(re.findall('^serve alone start ', output, re.M)) == 1
        else:
            assert f'capture done result=timeout errno={-ETIMEDOUT} ' in output
            assert 'serve alone start' not in output
        return
    early = case == 'serve-early'
    no_window = early or case in ('serve-refused', 'serve-start-hang')
    around = case in ('serve-stereo', 'serve-stream')
    stereo = case in STEREO_STREAMS or case in ('serve-stereo', 'serve-overrun')
    bad_address = case.startswith('serve-bad-')
    codec_stop = case in ('serve-fault', 'serve-release-failed')
    fault = codec_stop or bad_address or case in ('serve-refused', 'serve-start-hang')
    stall, silent = case == 'serve-stall', case == 'serve-silent'
    duration = 6 if relink or silent else 3
    pickup = 'around' if around else 'ahead' if stereo else '-'
    assert serve[0] == f'D3 serve begin seconds={duration} ch={2 if stereo else 1} pickup={pickup}'
    windows = [line for line in serve if line.startswith('D3 serve window open ')]
    assert len(windows) == (not no_window), (case, serve)
    why = 'phone' if early else 'fault' if fault else 'time'
    ending, = [line for line in serve if line.startswith('D3 serve end ')]
    assert ending.startswith(f'D3 serve end why={why} '), (case, serve)
    opened = 0 if no_window else int(windows[0].split('ms=')[1])
    ended = 0 if no_window else int(ending.split('ms=')[1])
    if case == 'serve-announce-hang':
        assert ended - opened == 8000
    elif why == 'time':
        assert ended - opened == (13000 if case in ('serve-hang', 'serve-hang-window') else duration * 1000)
    elif codec_stop:
        assert ended - opened == 960 and f'serve codec release ms={ended}\n' in output
        removal = f'timeout errno={-ETIMEDOUT}' if case == 'serve-release-failed' else 'ok errno=0'
        assert f'D2 rung=17 result={removal} ' in output
    # Frame 16 follows the opening frame by 15 mono periods. The empty
    # window has only the opening frame, with a final wait at the deadline.
    last = opened + (15 * 60 if stall or silent else 0)
    waits = 3 if stall else (ended - last) // 500 if silent or case == 'serve-empty' else 0
    wait_lines = [line for line in serve if line.startswith('D3 serve wait ')]
    assert wait_lines == [f'D3 serve wait n={n} ms={last + n * 500}' for n in range(1, min(waits, 8) + 1)]
    if wait_lines:
        assert serve.index(windows[0]) < serve.index(wait_lines[0]) <= serve.index(wait_lines[-1]) < serve.index(ending)
    if stall or silent:
        live = reports['first']['serve']
        assert live['why'] == 'open' and live['window_ms'] == live['one_ms'] == 2100 and live['waits'] == 2
        assert live['opens'] == 1 and live['frames'] == 15 and live['handed'] == 7 and not live['end_ms']
        if silent:
            assert reports['second']['serve'] == live | dict(window_ms=5500, waits=9, one_ms=5500)
    gave_up = [line for line in serve if line.startswith('D3 serve reader gave up ')]
    assert gave_up == ([f'D3 serve reader gave up ms={opened + 13000}'] if reader else [])
    summary, = [line for line in serve if line.startswith('D3 serve frames=')]
    frames, handed, drained, overrun, size, gaps, late, opens, high = map(int, re.findall(r'=([0-9]+)', summary))
    assert frames == handed + drained and size == frames * (248 if stereo else 240)
    assert gaps == (case in ('serve-gap', 'serve-odd-gaps')) and late == (case == 'serve-odd-gaps')
    assert high == (not no_window)
    if stall:
        assert frames == 22 and handed == 14
    if silent or codec_stop:
        assert frames == 15 and handed == 7
    if case == 'serve-empty':
        assert frames == 0
    expected_opens = 0 if no_window or busy or case in ('serve-idle', 'serve-hang', 'serve-empty', 'serve-gap') else 2 if (
        relink or case == 'serve-reopen') else 1
    assert opens == expected_opens
    attaches = [line for line in serve if line.startswith('D3 serve attach ')]
    assert [int(re.search(r'n=(\d+)', line)[1]) for line in attaches] == list(range(1, opens + 1))
    attached = 0
    if attaches:
        attached = int(attaches[0].split('ms=')[1])
        assert attached - opened == (2000 if relink else 500)
        if relink:
            assert 4000 <= int(attaches[1].split('ms=')[1]) - opened <= 4005
    detaches = [line for line in serve if line.startswith('D3 serve detach ')]
    if case in ('serve-mono', 'serve-stereo', 'serve-reopen', 'serve-overrun', 'serve-overrun-mono'):
        assert len(detaches) == opens
        if not case.startswith('serve-overrun'):
            assert abs(sum(int(re.search(r'packets=(\d+)', line)[1]) for line in detaches) - handed) <= opens
            assert abs(handed - (1000 if case == 'serve-reopen' else 1500) / (20 if stereo else 60)) <= opens
    elif relink:
        detach, = detaches
        assert detach.startswith('D3 serve detach n=1 ')
        assert 4000 <= int(detach.split('ms=')[1]) - opened <= 4005
    else:
        assert not detaches
    # A reader away for a second: 24 packets are kept with two channels, 8 with one (480 ms of sound either way).
    lost = {'serve-overrun': (50 - 24, 75), 'serve-overrun-mono': (16 - 8, 25)}.get(case, (0, None))
    assert overrun == lost[0], (case, overrun, handed)
    if lost[1] is not None:
        assert handed == lost[1] and f'packets={handed - overrun} ' in detaches[0], (case, overrun, handed)
    assert not any('fifo overrun' in line for line in lines)
    assert sum('frame refused' in line for line in lines) == bad_address
    assert serve.count('D3 serve pickup ignored') == (case in ('serve-stereo', 'serve-link-refused'))
    pace = re.fullmatch(r'D3 pace n=(\d+) ap_ms=(\d+)/(\d+)/(\d+) stamp=(\d+)/(\d+)/(\d+) slow=(\d+)',
                        lines[lines.index(summary) + 1])
    assert pace and int(pace[1]) == frames
    interval = (20 if stereo else 60) if frames else 0
    stamp = (20, 20, 80) if case == 'serve-odd-gaps' else (interval,) * 3
    ap = (60, (60 * (frames - 1) + 1700) // frames, 1700) if stall else (interval,) * 3
    assert tuple(map(int, pace.groups()[1:])) == ap + stamp + (int(stall),), (case, pace.group())
    rounds = lines.index('D2 rounds irq78=0 irq7=0', lines.index(summary))
    check_steps(lines[lines.index(summary) + 2:rounds], 'D3', frames, case, ap, stamp)
    rung20 = next(i for i, line in enumerate(lines) if line.startswith('D2 rung=20 '))
    assert lines.index(ending) < rung20 < lines.index(summary)
    takeovers = [line for line in serve if line.startswith('D3 serve takeover alone ')]
    expected_takeover = relink or stall or silent or codec_stop or case == 'serve-end-open' or case in STEREO_STREAMS
    assert len(takeovers) == expected_takeover
    takeover = 1
    if expected_takeover:
        assert lines.index(takeovers[0]) > rung20
        assert takeovers[0].endswith('result=-5' if case == 'serve-release-failed' else 'result=0')
        takeover = int(takeovers[0].split('result=')[1])
    alone = re.findall(r'^serve alone start ms=(\d+) released=(\d+)$', output, re.M)
    if expected_takeover and not takeover:
        (started, released), = alone
        assert int(started) >= int(released) >= ended > 0
        assert output.index('serve codec release ms=') < output.index('D2 rung=20 ') < output.index('serve alone start ms=')
    elif not early:
        assert not alone
    else:
        assert len(alone) == 1 and 'D2 rung=12 result=error' in output
    done, *later = [line for line in serve if line.startswith('serve done ')]
    if stall or silent or codec_stop or case in ('serve-empty', 'serve-gap', 'serve-announce-hang'):
        error = 0 if stall or silent else -EIO
        assert f'errno={error} ' in done and reports['final']['trial']['error'] == error
    if case == 'serve-refused':
        assert f'D2 rung=11 result=error errno={-ECANCELED} ' in output
        assert f'errno={-ECANCELED} ' in done and not opens and reports['final']['trial']['error'] == -ECANCELED
    assert later == (['serve done result=readback errno=-5 ms=0'] if case == 'serve-release-failed' else [])
    final = reports['final']['serve']
    if case in STEREO_STREAMS:
        check_stereo_stream(case, lines, reports)
    else:
        assert not final['odd'] and not final['refused'] and not any(line.startswith('D3 serve odd ') for line in lines)
    assert final == dict(n=1, why=why, error=int(re.search(r'errno=(-?\d+)', done)[1]),
                         open_ms=opened, attach_ms=attached, end_ms=ended, window_ms=ended - opened,
                         frames=frames, handed=handed, drained=drained, overrun=overrun, bytes=size, gaps=gaps,
                         ts_gaps=late, opens=opens, takeover=takeover, ap=list(map(int, pace.groups()[1:4])),
                         stamp=list(map(int, pace.groups()[4:7])), slow=int(pace[8]), waits=waits,
                         ch=2 if stereo else 1, odd=final['odd'], refused=final['refused'],
                         kind=2 if stereo else 1, switches=0, two_ms=ended - opened if stereo else 0,
                         two_frames=frames if stereo else 0, two_handed=handed if stereo else 0,
                         one_ms=0 if stereo else ended - opened, two_rate=0)
    if case == 'serve-idle':
        empty = {key: 0 for key in final} | dict(why='none', ap=[0]*3, stamp=[0]*3)
        assert reports['before']['serve'] == empty
        first, second = (reports[name]['serve'] for name in ('first', 'second'))
        for report, elapsed in ((first, 750), (second, 1750)):
            frames = report['frames']
            assert report == empty | dict(n=1, ch=1, kind=1, why='open', open_ms=opened, window_ms=elapsed,
                                          frames=frames, drained=frames, bytes=frames*240, takeover=1,
                                          ap=[60]*3, stamp=[60]*3, one_ms=elapsed)
        assert 0 < first['frames'] < second['frames'] < final['frames']
        assert reports['retained']['serve'] == final
    if case == 'serve-release-failed':
        assert reports['next']['serve'] == dict.fromkeys(final, 0) | dict(
            n=2, ch=1, why='fault', error=-EIO, takeover=1, ap=[0]*3, stamp=[0]*3)


FOLLOW_CASES = ('serve-follow', 'serve-follow-216', 'serve-follow-late', 'serve-follow-pickup',
                'serve-follow-pickup-history', 'serve-switch-abandoned', 'serve-switch-abandoned-race',
                'serve-switch-stop-fault', 'serve-switch-start-fault', 'serve-switch-timeout',
                'serve-switch-source-timeout', 'serve-switch-part-clock',
                'serve-switch-expired', 'serve-switch-expiring', 'serve-switch-odd-first', 'serve-follow-order')
RATE_CASES = ('serve-rate-0', 'serve-rate-1', 'serve-rate-change', 'serve-rate-celt', 'serve-rate-odd-header',
              'serve-rate-odd-size', 'serve-rate-own-start', 'serve-rate-queue', 'serve-rate-odd-prefix',
              'serve-rate-takeover', 'serve-rate-takeover-0', 'serve-rate-second-window', 'serve-rate-late')


def check_rate_second_window(output):
    _, reports = check_serve_trace(output, 'serve-rate-second-window')
    first, second = (reports[label]['serve'] for label in ('retained', 'final'))
    assert (first['n'], first['ch'], first['kind'], first['two_rate'], first['switches'], first['opens']) == (1, 1, 2, 2, 1, 1)
    assert (second['n'], second['ch'], second['kind'], second['two_rate'], second['switches'], second['opens']) == (2, 2, 2, 2, 1, 2)
    assert first['why'] == second['why'] == 'time'
    _, first_log, second_log = output.split('serve trace begin\n')
    assert 'follow recorder n=2 br=32000 dms=600' in first_log
    rate_0 = second_log.index('follow recorder n=3 br=96000 dms=200')
    attached = second_log.index('D3 serve attach n=1 ')
    switched = second_log.index('D3 serve switch n=1 from=2 to=2 pickup=around ')
    rate_2 = second_log.index('follow recorder n=4 br=32000 dms=600')
    assert rate_0 < attached < switched < rate_2
    assert re.findall(r'^follow OPTIONS result=0 rate=(\d+) ', second_log, re.M) == ['0', '2']
    addresses = re.findall(r'^D3 fifo addr=([0-9a-f]{8}) ', output, re.M)
    assert len(addresses) == len(set(addresses)) == 4


def check_follow(output, case):
    if case == 'serve-rate-second-window':
        check_rate_second_window(output)
        return
    odd_prefix = case == 'serve-rate-odd-prefix'
    if odd_prefix:
        pattern = r'[ ,:-]*(?:0x)?'.join(f'{byte:02x}' for byte in range(0xa1, 0xa9))
        assert not re.search(pattern, output, re.I), 'malformed prefix appeared in the log'
        assert re.findall(r'^D3 first frame len=248 hex=[0-9a-f]+$', output, re.M) == [REDACTED_FIRST_FRAME], (
            'malformed prefix first frame must be zeroed')
    if case == 'serve-rate-own-start':
        output, capture = output.split('follow capture after serve\n')
        assert 'D3 rung=04 result=ok errno=0 ' in capture
        assert 'capture done result=ok errno=0 ' in capture
    wire, reports = check_serve_trace(output, case)
    lines = [line for line in output.splitlines() if not line.startswith('wire ')]
    served = reports['final']['serve']
    rate = {'serve-rate-0': 0, 'serve-rate-1': 1, 'serve-rate-takeover-0': 0}.get(case, 2)
    takeover = case in ('serve-rate-takeover', 'serve-rate-takeover-0')
    stamp_late = case == 'serve-rate-late'
    frame_ms = 20 * (rate + 1)
    sequence = case in ('serve-follow', 'serve-follow-216', 'serve-follow-late', 'serve-follow-order',
                        'serve-rate-0', 'serve-rate-1', 'serve-rate-queue')
    parts = []
    for line in wire:
        if not line.startswith('D3 serve part '):
            continue
        part = dict(item.split('=') for item in line.split()[3:])
        parts.append({k: tuple(map(int, v.split('/'))) if '/' in v else int(v) for k, v in part.items()})
    assert [part['n'] for part in parts] == list(range(1, len(parts) + 1))
    if parts:
        for key in ('frames', 'handed', 'drained', 'overrun', 'gaps', 'ts_gaps'):
            assert served[key] == sum(part[key] for part in parts), (case, key)
        assert served['bytes'] == sum(p['frames'] * (248 if p['ch'] == 2 else 240) for p in parts)
        for key, field in (('two_ms', 'ms'), ('two_frames', 'frames'), ('two_handed', 'handed')):
            assert served[key] == sum(p[field] for p in parts if p['ch'] == 2)
        assert served['one_ms'] == sum(p['ms'] for p in parts if p['ch'] == 1)
        last = parts[-1]
        pace = next(i for i, line in enumerate(wire) if line.startswith('D3 pace '))
        ap, stamp = last['ap_ms'], last['stamp']
        assert wire[pace] == (f"D3 pace n={last['frames']} ap_ms={'/'.join(map(str, ap))} "
                              f"stamp={'/'.join(map(str, stamp))} slow={last['slow']}")
        assert (served['ap'], served['stamp'], served['slow']) == (list(ap), list(stamp), last['slow'])
        check_steps(wire[pace + 1:], 'D3', last['frames'], case, ap, stamp)
        for p in parts:
            if p['frames']:
                if p['ch'] == 1:
                    pace = 60
                elif p['n'] == 1 or (case == 'serve-rate-change' and p['n'] == 3):
                    pace = 20
                else:
                    pace = frame_ms
                assert not p['slow']
                assert p['ap_ms'] == (pace,) * 3
                if stamp_late and p['ch'] == 2:
                    assert p['stamp'][0] == 60 and p['stamp'][2] == 130 and p['ts_gaps'] == 1
                    measured = [int(value) for row in wire if row.startswith('D3 steps stamp=')
                                for value in row.split('=')[1].split(',')]
                    assert [step for step in measured if step != 60] == [110, 130]
                elif case != 'serve-switch-odd-first' or p['ch'] == 2:
                    assert p['stamp'] == (pace,) * 3
    totals = next(line for line in wire if line.startswith('D3 serve frames='))
    assert all(served[key] == int(value) for key, value in
               (item.split('=') for item in totals.split()[2:]) if key != 'fifo_high')
    assert sum(line.startswith('D3 serve switched ') for line in wire) == served['switches']
    rate_lines = []
    for line in wire:
        match = re.fullmatch(r'D3 serve switch n=(\d+) from=[12] to=2 .*', line)
        if match and case != 'serve-switch-stop-fault':
            n = int(match[1])
            asked_rate = 0 if case == 'serve-rate-change' and n == 2 else rate
            rate_line = f'D3 serve rate n={n} rate={asked_rate} frame_ms={20 * (asked_rate + 1)}'
            assert wire.index(line) < wire.index(rate_line) < next(
                i for i, row in enumerate(wire) if row.startswith(f'D3 serve switched n={n} '))
            rate_lines.append(rate_line)
    assert [line for line in wire if line.startswith('D3 serve rate ')] == rate_lines
    assert not any('why=channels' in line for line in lines)
    fifo_addresses = re.findall(r'^D3 fifo addr=([0-9a-f]{8}) ', output, re.M)
    assert fifo_addresses and len(fifo_addresses) == len(set(fifo_addresses))
    abandoned = case in ('serve-switch-abandoned', 'serve-switch-abandoned-race')
    fault = {'serve-switch-stop-fault': -ETIMEDOUT, 'serve-switch-start-fault': -ECANCELED,
             'serve-switch-source-timeout': -ETIMEDOUT,
             'serve-switch-timeout': -ECANCELED}.get(case, 0)
    if abandoned:
        fault = -ECANCELED
    why = 'phone' if abandoned or case == 'serve-switch-timeout' else 'fault' if fault else 'time'
    assert served['why'] == why and served['error'] == (-EIO if case == 'serve-switch-odd-first' else fault)
    ends_stereo = (case in RATE_CASES and not sequence) or case in (
        'serve-follow-pickup', 'serve-follow-pickup-history', 'serve-switch-expiring',
        'serve-switch-odd-first', 'serve-switch-part-clock')
    assert served['kind'] == (2 if ends_stereo else 1)
    if case == 'serve-switch-expired':
        assert not parts and not any('D3 serve switch ' in line for line in wire)
        asked = next(line for line in lines if line.startswith('follow request '))
        assert int(asked.split()[2][3:]) == served['end_ms'] + 5
    if case == 'serve-switch-expiring':
        assert served['window_ms'] == 3025 and served['opens'] == 0 and served['two_ms'] == 0
        assert len(parts) == 2 and parts[1]['frames'] == 0 and 'took=35 result=0' in output
    if case == 'serve-switch-odd-first':
        assert served['opens'] == 1 and served['odd'] == served['gaps'] == served['ts_gaps'] == 1
        assert parts[0]['gaps'] == parts[0]['ts_gaps'] == 1 and parts[1]['gaps'] == parts[1]['ts_gaps'] == 0
        assert any(line.startswith('D3 serve odd n=1 why=size bytes=200 ') for line in wire)
    if fault:
        assert served['two_rate'] == 0
        assert re.search(rf'D3 serve switched n=1 ch=2 took=\d+ result={fault} ms=\d+', output)
        assert ('D3 alone refused why=unverified' in output) == (case == 'serve-switch-stop-fault')
        assert ('serve alone start ms=' in output) == (case != 'serve-switch-stop-fault')
        if case == 'serve-switch-timeout':
            assert re.search(r'D3 serve switched n=1 ch=2 took=4000 result=-\d+ ms=\d+', output)
        if case == 'serve-switch-source-timeout':
            add = int(re.search(r'^follow add n=2 id=1c mode=3 ms=(\d+)$', output, re.M)[1])
            switched = int(re.search(rf'^D3 serve switched n=1 ch=2 took=\d+ result={fault} ms=(\d+)$', output, re.M)[1])
            ack = int(re.search(r'^follow remove ack n=2 id=1c ms=(\d+)$', output, re.M)[1])
            alone = int(re.search(r'^serve alone start ms=(\d+) released=\d+$', output, re.M)[1])
            assert switched - add == 1000 and ack >= switched and alone > ack
            assert 'follow licence n=2' not in output and served['opens'] == served['two_ms'] == 0
        if abandoned:
            assert served['opens'] == served['two_ms'] == served['two_handed'] == 0 and len(parts) == 1
            asked, close, fallback = re.findall(r'^follow request ms=(\d+) (.+)$', output, re.M)
            assert asked[1] == '{"rc":1,"ch":2,"pickup":"around","fast":0,"lag":500,"rate":2}'
            assert close == (str(int(asked[0]) + 2000), '{"rc":2}')
            assert fallback == (str(int(asked[0]) + 2300), '{"rc":1,"flags":1}')
            assert 'follow switch wait expired after=4000' in output
            assert f'follow verified stop took={4500 if case == "serve-switch-abandoned" else 11200}' in output
            assert ('D3 alone refused why=busy' in output) == (case == 'serve-switch-abandoned-race')
        return

    if sequence:
        assert served['window_ms'] == 12000 and served['opens'] == 3 and served['takeover'] == 0
        assert [p['ch'] for p in parts] == ([2, 1, 2, 1] if case == 'serve-follow-216' else [1, 2, 1])
        assert served['ch'] == parts[0]['ch']
        assert len(re.findall(r'^D3 serve detach n=[12] packets=\d+ ms=\d+$', output, re.M)) == 2
        if case != 'serve-follow-late':
            live = reports['second']['serve']
            assert live['why'] == 'open' and live['frames'] < served['frames']
            assert live['kind'] == 2 and live['stamp'] == [frame_ms]*3 and live['two_rate'] == rate
            assert 0 < live['two_ms'] < served['two_ms']
        mono = '{"rc":1,"flags":1}'
        stereo = '{"rc":1,"ch":2,"pickup":"around","fast":0,"lag":500,"rate":%d}' % rate
        close = '{"rc":2}'
        times = (2600 if case == 'serve-follow-216' else 300, 3000, 3300,
                 *( (5300, 5600) if case == 'serve-follow-late' else (8000, 8300)))
        actual = [(int(ms) - served['open_ms'], text) for ms, text in
                  re.findall(r'^follow request ms=(\d+) (.+)$', output, re.M)]
        assert actual == list(zip(times, (mono, close, stereo, close, mono)))
        assert int(re.search(r'follow mono packets in 3000 ms from open handling=(\d+)', output)[1]) >= 13
        if case == 'serve-follow':
            got, due = map(int, re.search(r'follow wake packets=(\d+) due=(\d+)', output).groups())
            assert due == (3000 - 300) // 60 and got * 10 >= due * 9
        if case == 'serve-follow-late':
            rows = [line for line in lines if re.match(
                r'follow (?:request|OPENED|OPTIONS|closed stream|first stereo packet)|D3 serve attach', line)]
            mono_queued = rows.index(f'follow request ms={served["open_ms"] + 5600} {mono}')
            opened = next(i for i, line in enumerate(rows) if line.startswith('follow OPENED n=2 '))
            assert mono_queued < opened and rows[opened + 1].startswith('follow OPTIONS result=0 rate=2 ')
            assert rows[opened + 2].startswith('follow closed stream ')
            assert not any(line.startswith('follow first stereo packet') for line in rows)
            assert 'ch=2 took=2500 result=0' in output
        else:
            took = int(re.search(r'follow first stereo packet took=(\d+)', output)[1])
            assert took < 2000
            assert abs(served['two_handed'] - (8000 - 3300 - took) // frame_ms) <= 1
            print(f'{case}: first stereo packet handed to link in {took} ms')
        if case in ('serve-rate-0', 'serve-rate-1', 'serve-rate-queue'):
            queued, overrun = map(int, re.search(r'^follow queue offered=(\d+) overrun=(\d+)$', output, re.M).groups())
            assert served['overrun'] == overrun == queued - 480 // frame_ms
            if case == 'serve-rate-queue':
                oldest, newest = map(int, re.search(r'^follow queue kept=(\d+)\.\.(\d+)$', output, re.M).groups())
                assert newest - oldest + 1 == 8
        else:
            assert not served['overrun']
    elif case == 'serve-follow-pickup':
        assert served['opens'] == served['switches'] == 1 and [p['ch'] for p in parts] == [2, 2]
        assert 'D3 serve switch n=1 from=2 to=2 pickup=ahead ' in output
    elif case == 'serve-follow-pickup-history':
        assert served['opens'] == served['switches'] == 2 and [p['ch'] for p in parts] == [1, 2, 2]
        assert all(p['handed'] for p in parts[1:]) and served['takeover'] == 0
        assert 'D3 serve switch n=1 from=1 to=2 pickup=around ' in output
        assert 'D3 serve switch n=2 from=2 to=2 pickup=ahead ' in output
        assert 'follow mode command=094 id=1c selector=1 mode=2 ' in output
    elif case == 'serve-rate-change':
        assert served['opens'] == 3 and served['switches'] == 2 and [p['ch'] for p in parts] == [1, 2, 2]
        assert 'D3 serve switch n=2 from=2 to=2 pickup=around ' in output
        assert 'follow remove ack n=2 id=1c ' in output
    elif case == 'serve-rate-own-start':
        assert served['ch'] == 2 and [p['ch'] for p in parts] == [2, 2]
        assert 'D3 serve switch n=1 from=2 to=2 pickup=around ' in output
        assert parts[0]['handed'] == 0 and parts[0]['stamp'] == (20, 20, 20)
    elif takeover:
        stream = reports['final']['stream']
        assert served['ch'] == (1 if rate else 2) and served['opens'] == 1
        assert served['switches'] == bool(rate) and served['takeover'] == 0
        assert stream['open'] and stream['ch'] == 2 and stream['path'] == 'Alone'
        assert stream['rate'] == rate and stream['restarts'] == 1
        packets = int(re.search(rf'^follow takeover packets=(\d+) rate={rate} bound={9 if rate else 25}$', output, re.M)[1])
        assert packets >= 5
    elif case in ('serve-rate-celt', 'serve-rate-odd-header', 'serve-rate-odd-prefix', 'serve-rate-odd-size', 'serve-rate-late'):
        assert served['window_ms'] == 8000 and served['two_frames'] == served['two_handed']
        assert served['two_frames'] == int(re.search(r'^follow stereo packets=(\d+)$', output, re.M)[1])
        odd = [row for row in wire if row.startswith('D3 serve odd ')]
        if case == 'serve-rate-celt':
            assert not odd and '000000f001000000bf43' in output
        elif case == 'serve-rate-odd-header' or odd_prefix:
            assert served['odd'] == served['two_frames'] + 1
            toc = '57' if odd_prefix else 'bc'
            assert odd == [f'D3 serve odd n={i + 1} why=opus toc={toc} id={(i - 2) % 2**32}' for i in range(8)]
            if not odd_prefix:
                assert '000000f001000000bc' in output
        elif case == 'serve-rate-odd-size':
            assert odd == ['D3 serve odd n=1 why=size bytes=200 id=8']
        odd2 = [row for row in wire if row.startswith('D3 serve odd2 ')]
        assert odd2 == ([f'D3 serve odd2 n={i + 1} toc=57 count=01 id={(i - 2) % 2**32}' for i in range(8)]
                        if odd_prefix else [])

    expected_rate = 0 if case in ('serve-switch-expired', 'serve-rate-change') else rate
    assert served['two_rate'] == expected_rate
    if case not in ('serve-rate-odd-header', 'serve-rate-odd-prefix', 'serve-rate-odd-size', 'serve-switch-odd-first'):
        assert served['odd'] == 0

    # Check the SMF and phone order independently of report totals.
    for i, line in enumerate(lines):
        add = re.match(r'follow add n=(\d+) id=(1[cd]) mode=([234])', line)
        if not add:
            continue
        n, stream, mode = add.groups()
        if n != '1':
            previous = int(n) - 1
            ack = next(j for j, row in enumerate(lines) if row.startswith(f'follow remove ack n={previous} '))
            assert ack < i
        before = lines[i - 1]
        assert before.startswith(f'follow mode command=094 id=1c selector=1 mode={mode} ') == (stream == '1c')
        assert (mode == '4') == (stream == '1d')
        stop = next(j for j, row in enumerate(lines[i + 1:], i + 1) if row.startswith(f'follow remove n={n} '))
        after = lines[i + 1:stop]
        licence = next(j for j, row in enumerate(after) if row.startswith(f'follow licence n={n} id={stream} '))
        first = next(j for j, row in enumerate(after) if row.startswith('D2 first frame after '))
        assert licence < first
        if stream == '1c':
            descriptor = 200 if case == 'serve-switch-odd-first' else 248
            assert any(row.startswith(f'D3 first descriptor bytes={descriptor} ') for row in after[:first])
            asked_rate = 0 if n == '1' or (case == 'serve-rate-change' and n == '3') else rate
            assert f'follow recorder n={n} br={96000 // (asked_rate + 1)} dms={200 * (asked_rate + 1)}' in after[:first]
        attach = [j for j, row in enumerate(after) if row.startswith('D3 serve attach ')]
        if attach:
            opened = next(j for j, row in enumerate(after) if row.startswith('follow OPENED '))
            assert first < attach[0] < opened
            if stream == '1c':
                assert after[opened + 1].startswith(f'follow OPTIONS result=0 rate={asked_rate} ')
        if case == 'serve-follow-order':
            replies = [row for row in after if row.startswith('D2 set reply ')]
            assert replies == ([f'D2 set reply id={stream} selector=01 flags=20 len=44'] if stream == '1c' else []) + [
                f'D2 set reply id={stream} selector=01 flags=20 len=212'], ('per-start Set replies', n)


def run_trial_checks(work, command, sources, peer):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    # Compile the actual sound port, report handler and link field readers without the transport or NuttX worker.
    port = BSP.parent / 'nuttx'
    audio = (port / 'rayneo_audio.c').read_text()
    link = (port / 'rayneo_link.c').read_text()
    mic = (BSP / 'audio.c').read_text()
    (work / 'clock_report.h').write_text(
        '#include "rayneo_link.h"\n'
        'void *memmem(const void *, size_t, const void *, size_t);\n'
        + audio[audio.index('static void (*volatile local)'):audio.index('static void forget(')]
        + link[link.index('static const char *behind_key('):link.index('bool rayneo_link_inner(')]
        + next(line for line in audio.splitlines(keepends=True) if line.startswith('static const char *const trial_names[]'))
        + 'static void queue_trial(enum dsp_trial_step step, int seconds, uint32_t request, bool skip_sysfreq,\n'
          '                        unsigned channels, bool around)\n'
          '{ dsp_trial_queue(step, seconds, request, skip_sysfreq, channels, around); }\n'
        + audio[audio.index('static struct dsp_trial_line lines'):audio.index('static void wake_trial(')]
        + audio[audio.index('static bool queue_line('):audio.index('static int send_line(')]
        + '#define audio_alone_status report_mic_status\n'
          '#define audio_dsp_status report_mic_dsp_status\n'
        + mic[mic.index('size_t audio_report('):]
        + '#undef audio_alone_status\n#undef audio_dsp_status\n'
          '#define dsp_trial_status(...) report_trial_status(__VA_ARGS__)\n'
          '#define audio_dsp_serve_report report_serve_status\n'
          '#define audio_stream_status(...) report_stream_status(__VA_ARGS__)\n'
          '#define dsp_stop_fault report_stop_fault\n'
        + audio[audio.index('static void report('):audio.index('static bool wait_for(')]
        + '#undef dsp_trial_status\n#undef audio_dsp_serve_report\n#undef audio_stream_status\n#undef dsp_stop_fault\n')

    def build(output, mutation=None, trial=True, flags=()):
        paths = [BSP / path for path in sources]
        include = []
        if mutation:
            name, old, new = mutation
            original = BSP / name
            source = original.read_text()
            if isinstance(old, str):
                old, new = (old,), (new,)
            for before, after in zip(old, new):
                assert source.count(before) == 1, (name, before)
                source = source.replace(before, after)
            amended = work / ('mutant-' + name)
            amended.write_text(source)
            if original.suffix == '.h':
                include = ['-include', amended]
            else:
                paths[paths.index(original)] = amended
        subprocess.run([*command, *flags, '-I', port, f'-DBSP_DSP_TRIAL={int(trial)}', '-Wno-unused-function', '-pthread',
                        *include, HERE / 'peer.c', *paths, work / 'opus.o', '-lm', '-o', work / output], check=True, timeout=60)

    def run(case, binary='trial', *, stderr=None):
        return peer('d1t-' + case, binary, stderr=stderr)

    build('trial')
    build('regular', trial=False)
    serve_cases = ('serve-idle', 'serve-mono', 'serve-reopen', 'serve-relink', 'serve-end-open', 'serve-early',
                   'serve-no-hold', 'serve-stereo', 'serve-overrun', 'serve-overrun-mono', 'serve-stall', 'serve-silent', 'serve-empty',
                   'serve-gap', 'serve-fault', 'serve-release-failed',
                   *STEREO_STREAMS, 'serve-parse', 'serve-hang', 'serve-report-max', 'serve-refused',
                   'serve-capture-failed', 'serve-capture-cancel', 'serve-start-hang', 'serve-capture-hang',
                   'serve-announce-hang', 'serve-hang-window', 'serve-hang-removal')
    for case in serve_cases:
        check_serve(run(case), case)
        print(f'PASS: {case}')
    for case in (*FOLLOW_CASES, *RATE_CASES):
        check_follow(run(case), case)
        print(f'PASS: {case}')
    build('trial-sanitized', flags=('-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                                    '-fno-omit-frame-pointer'))
    for case in STEREO_STREAMS:
        check_serve(run(case, 'trial-sanitized'), case)
    for case in (*FOLLOW_CASES, *RATE_CASES):
        check_follow(run(case, 'trial-sanitized'), case)
    print(f'PASS: {len(STEREO_STREAMS) + len(FOLLOW_CASES) + len(RATE_CASES)} stream cases (ASan and UBSan)')
    serve_mutations = (
        ('Alone before release', 'serve-end-open', 'if (!serve_watch_active()) {',
         'if (serve.phase == SERVE_CLOSING) {\n'
         '            dsp_unlock(flags);\n'
         '            return audio_alone_start(serve.source, serve.pickup);\n'
         '        }\n        if (!serve_watch_active()) {', '!codec && !alone_open'),
        ('duplicate packet', 'serve-mono',
         'serve.head = (serve.head + 1) % SERVE_QUEUE;\n            serve.count--;\n            serve.read++;',
         'serve.read++;', 'index > serve_last_packet'),
        ('attached past deadline', 'serve-end-open', 'if (serve_expired()) why = "time";',
         'if (serve_expired() && !serve.attached) why = "time";', 'attached window missed its deadline'),
    )
    for name, case, old, new, evidence in serve_mutations:
        build('mutant', ('audio_dsp.c', old, new))
        try:
            run(case, 'mutant', stderr=subprocess.STDOUT)
        except subprocess.CalledProcessError as error:
            assert error.returncode == -6 and evidence in error.output, name
        else:
            raise AssertionError(f'serve mutation survived: {name}')
        print(f'PASS: serve mutation rejected: {name}')
    # The extra line is unsent in serve-idle, so checking the wire alone would miss it.
    ending = 'dsp_log("D3 serve end why=%s ms=%lu\\n", why, (unsigned long)ended);'
    build('mutant', ('audio_dsp.c', ending, ending + '\n    dsp_log("D3 extra sentinel\\n");'))
    try:
        check_serve(run('serve-idle', 'mutant'), 'serve-idle')
    except AssertionError as error:
        assert error.args[0][1] == 'unexpected trace line'
    else:
        raise AssertionError('unexpected serve line accepted')
    print('PASS: serve mutation rejected: unexpected trace line')
    # A frame that is dropped and passed over must lie inside the FIFO: one outside it ends the window by its size.
    build('mutant', ('audio_dsp.c', '!rec.pcm && !frame.direct && serve_tolerant()', '!rec.pcm && serve_tolerant()'))
    try:
        check_serve(run('serve-bad-direct', 'mutant', stderr=subprocess.STDOUT), 'serve-bad-direct')
    except (AssertionError, subprocess.CalledProcessError):
        pass
    else:
        raise AssertionError('serve mutation survived: odd frame outside the FIFO passed over')
    print('PASS: serve mutation rejected: odd frame outside the FIFO passed over')
    # The device's own log_write is compiled here, so a line that leaves the scheduler held is caught at the next line.
    build('mutant', ('dsp.c', '    boot_write(line);\n    sched_unlock();\n}', '    boot_write(line);\n}'))
    try:
        run('serve-idle', 'mutant', stderr=subprocess.STDOUT)
    except subprocess.CalledProcessError as error:
        assert error.returncode == -6 and 'scheduler_held == 1' in error.output
    else:
        raise AssertionError('mutation survived: scheduler left held after a log line')
    print('PASS: mutation rejected: scheduler left held after a log line')
    mode_setup = """    result = set_mode(rec.channels == 1 ? 4 : pickup == AUDIO_AHEAD ? 2 : 3, rec.channels == 2);
    if (result) return result;"""
    add = '    result = smf_stream_start(rec.id, options);'
    switching = (
        ('skip verified stop', 'serve-follow', 'audio_dsp.c',
         '    int result = stop_capture();\n    if (!result) {\n        cancellable = true;',
         '    int result = 0;\n    if (!result) {\n        cancellable = true;'),
        ('Mode Set after Add', 'serve-follow', 'audio_dsp.c',
         (mode_setup, add, '    rec.source = !result;'), (
             mode_setup.replace(', rec.channels == 2)', ', false)'),
             add,
             '    if (!result && rec.channels == 2) {\n'
             '        rec.mode = 0;\n'
             '        result = set_mode(pickup == AUDIO_AHEAD ? 2 : 3, true);\n'
             '    }\n    rec.source = !result;')),
        ('attach before first frame', 'serve-follow', 'audio_dsp.c',
         '        if (!result) result = first_frame(true);', '        /* publish without a frame */'),
        ('leave mode 3 on mono restart', 'serve-follow', 'audio_dsp.c',
         '    rec.mode = mode;',
         '    static unsigned previous;\n'
         '    if (previous == 3 && mode == 4) return 0;\n'
         '    previous = mode;\n'
         '    rec.mode = mode;'),
        ('lose pre-switch totals', 'serve-follow', 'audio_dsp.c',
         '        part->before = old;', '        part->before = old;\n        serve.report.frames = part->before.frames = 0;'),
        ('leave Set-reply count exhausted', 'serve-follow-order', 'smf.c',
         'void smf_trial_reset_set_replies(void) { set_replies = 0; }',
         'void smf_trial_reset_set_replies(void) {}'),
        ('release switch while worker runs', 'serve-switch-abandoned-race', 'audio_dsp.c',
         '            if (serve.switching == SWITCH_RUNNING) serve.switch_abandoned = true;\n'
         '            else if (serve.switching == SWITCH_REQUESTED || serve.switching == SWITCH_READY)\n'
         '                serve.switching = SWITCH_NONE;',
         '            serve.switching = SWITCH_NONE;'),
        ('read previous FIFO mapping', 'serve-follow', 'audio_dsp.c',
         '    if (result) return result;\n    dsp_log("D2 fifo bus=',
         '    if (result) return result;\n    static uint32_t previous_address;\n'
         '    uint32_t address = rec.address;\n    if (previous_address) rec.address = previous_address;\n'
         '    previous_address = address;\n    dsp_log("D2 fifo bus='),
        ('forget switch pickup', 'serve-follow-pickup-history', 'audio_dsp.c',
         '        serve.graph_pickup = request->pickup;', ''),
        ('use pre-wait part clock', 'serve-switch-part-clock', 'audio_dsp.c',
         ('const char **why)\n{\n    unsigned flags = dsp_lock();\n    uint32_t now = boot_time_ms();',
          'result = serve_switch(&request, &part, &why);'),
         ('const char **why, uint32_t now)\n{\n    unsigned flags = dsp_lock();',
          'result = serve_switch(&request, &part, &why, now);')),
        ('force the stereo preset', 'serve-follow', 'audio_dsp.c',
         'stereo_options[rec.rate]', 'stereo_options[0]'),
        ('send unrecognised recorder options', 'serve-follow', 'audio_dsp.c',
         'br=#32000,dms=#600,ch=#2', 'br=#32001,dms=#600,ch=#2'),
        ('ignore rate when matching', 'serve-rate-change', 'audio_dsp.c',
         'serve.graph_pickup == pickup && serve.graph_rate == rate', 'serve.graph_pickup == pickup'),
        ('validate stereo Opus at 20 ms', 'serve-follow', 'audio_dsp.c',
         'unsigned want = opus_frame_ms() * 2 / 5;', 'unsigned want = stereo ? 8 : 24;'),
        ('drop odd Opus headers', 'serve-odd-opus', 'audio_dsp.c',
         'if (odd_size) return ODD;', 'if (odd_size || odd_opus) return ODD;'),
        ('carry serve rate into capture', 'serve-rate-own-start', 'audio_dsp.c',
         '    rec.rate = rate;', '    if (rate) rec.rate = rate;'),
        ('keep 24 stereo queue slots at 60 ms', 'serve-rate-queue', 'audio_dsp.c',
         'SERVE_QUEUE_MS / opus_frame_ms()', '(stereo ? SERVE_QUEUE : 8)'),
    )
    evidence = {
        'release switch while worker runs': 'abandoned switch let an open attach',
        'read previous FIFO mapping': 'access to a retired FIFO',
        'forget switch pickup': 'graph pickup must agree with the open',
        'use pre-wait part clock': 'part time regressed at switch',
        'force the stereo preset': 'recorder cadence must agree with the open',
        'send unrecognised recorder options': 'follow recorder refused n=2',
        'ignore rate when matching': 'recorder cadence must agree with the open',
        'validate stereo Opus at 20 ms': 'follow_stereo_forms == 7 && !served.odd',
        'carry serve rate into capture': 'capture inherited the serve rate',
        'keep 24 stereo queue slots at 60 ms': 'stereo queue must hold 480 ms',
    }
    for name, case, source, old, new in switching:
        build('mutant', (source, old, new))
        try:
            check = check_serve if case in STEREO_STREAMS else check_follow
            check(run(case, 'mutant', stderr=subprocess.STDOUT), case)
        except (AssertionError, subprocess.CalledProcessError) as error:
            if isinstance(error, subprocess.CalledProcessError):
                assert error.returncode == -6 and evidence.get(name, 'Assertion failed:') in error.output, name
            else:
                assert name not in evidence, (name, error)
        else:
            raise AssertionError(f'switch mutation survived: {name}')
        print(f'PASS: switch mutation rejected: {name}')
    queue_push = """        if (serve.count == SERVE_QUEUE_MS / opus_frame_ms()) {
            serve.head = (serve.head + 1) % SERVE_QUEUE;
            serve.count--;
            serve.report.overrun++;
        }
        unsigned tail = (serve.head + serve.count++) % SERVE_QUEUE;
        memcpy(serve.packets[tail], rec.packet + (stereo ? OPUS_HEAD : 0), DSP_OPUS_BYTES);"""
    rate_fixes = (
        ('log malformed prefix verbatim', 'serve-rate-odd-prefix', 'audio_dsp.c',
         '        bool unknown_layout = odd_opus && memcmp(packet, stereo_prefix, sizeof stereo_prefix);',
         '        bool unknown_layout = false && odd_opus && memcmp(packet, stereo_prefix, sizeof stereo_prefix);',
         'malformed prefix appeared in the log'),
        ('force 20 ms on Alone takeover', 'serve-rate-takeover', 'audio_stream.c',
         '        audio_opus_start(s->channels);\n        s->dsp = false;',
         '        audio_opus_start(s->channels);\n        stream.frames = 1;\n        s->dsp = false;',
         'Alone packet duration must agree with the open'),
        ('keep the previous window rate', 'serve-rate-second-window', 'audio_dsp.c',
         '        serve.graph_rate = 0;', '',
         'second window must match its own rate'),
        ('count late stamps at 40 ms', 'serve-rate-late', 'audio_dsp.c',
         '        unsigned frame_ms = rec.pcm ? bytes / (stride * 16) : opus_frame_ms();',
         '        unsigned frame_ms = rec.pcm ? bytes / (stride * 16) : rec.channels == 2 ? 20 : 60;',
         'only the 130 ms stamp step is late'),
        ('drop newest packet on overrun', 'serve-rate-queue', 'audio_dsp.c', queue_push,
         """        if (serve.count == SERVE_QUEUE_MS / opus_frame_ms()) {
            serve.report.overrun++;
        } else {
            unsigned tail = (serve.head + serve.count++) % SERVE_QUEUE;
            memcpy(serve.packets[tail], rec.packet + (stereo ? OPUS_HEAD : 0), DSP_OPUS_BYTES);
        }""",
         'stereo queue must retain the newest eight in order'),
    )
    for name, case, source, old, new, expected in rate_fixes:
        build('mutant', (source, old, new))
        try:
            check_follow(run(case, 'mutant', stderr=subprocess.STDOUT), case)
        except AssertionError as error:
            assert error.args == (expected,), name
        except subprocess.CalledProcessError as error:
            assert error.returncode == -6 and expected in error.output, name
        else:
            raise AssertionError(f'rate mutation survived: {name}')
        print(f'PASS: rate mutation rejected: {name}')
    clock_cases = ('clock-order', 'clock-refused', 'clock-skip', 'clock-stuck', 'clock-stop-fault')
    for case in clock_cases:
        out = run(case)
        wire = '\n'.join(re.findall(r'^wire \d+ \d+ (.+)$', out, re.M))
        if case in ('clock-order', 'clock-stop-fault', 'clock-refused'):
            check_start_clock(out, refused=case == 'clock-refused')
            requested = re.search(r'^wire \d+ (\d+) D2 sysfreq hold request user=62 level=19$', out, re.M)
            voted = re.search(r'^clock vote ms=(\d+) level=19$', out, re.M)
            assert int(voted[1]) - int(requested[1]) == 300
        if case == 'clock-order':
            assert wire.index('D2 sysfreq hold result=0 ') < wire.index('rung=01 begin')
            assert re.search(r'^stop=6 result=ok .*\n(?:.*\n)*D2 sysfreq hold release result=0 level=11 cmu60=00000700$', wire, re.M)
            assert len(re.findall(r'^D2 sysfreq hold release ', wire, re.M)) == 1
        elif case == 'clock-refused':
            assert re.search(r'^ladder done result=readback errno=-5 ms=\d+ rungs=0$', wire, re.M)
            assert 'rung=01 begin' not in wire and 'D2 sysfreq hold release' not in wire
        elif case == 'clock-skip':
            assert 'clock vote ' not in out
            assert [row for row in wire.splitlines() if row.startswith('D2 sysfreq ')] == (
                ['D2 sysfreq hold skipped'] + ['D2 sysfreq request skipped'] * 4)
            assert len(check_measurements(wire, case, level=11)) == 4
        elif case == 'clock-stuck':
            assert 'D2 sysfreq hold release result=0 level=11 cmu60=00000700' in wire and 'stop=1 begin' not in wire
        elif case == 'clock-stop-fault':
            assert wire.count('D2 sysfreq hold kept fault=stop-readback') == 1 and 'clock stop readback' not in out
            assert 'D2 sysfreq hold release' not in out and 'D2 sysfreq hold release' not in wire
        print(f'PASS: {case}')
    print(f'PASS: {len(clock_cases)} diagnostic DSP clock cases')
    for case in ('ok', 'capture-short', 'capture-long', 'no-recorder', 'no-first-stop', 'no-message', 'dead', 'full'):
        out = run(case)
        if case not in ('dead', 'full'):
            check_timing(out)
        if case == 'no-message':
            assert 'rung=10 result=none errno=0' in out
        if case == 'ok':
            assert out.count('D3 image=copied') == 4 and out.count('ladder done result=ok') == 4  # board and wire, twice
        if case in ('capture-short', 'capture-long'):
            check_capture(out, case)
        print(out.splitlines()[-1])
    for case in CAPTURE_CASES:
        out = run(case)
        check_capture(out, case)
        if case != 'ok':
            print(out.splitlines()[-1])

    order_mutations = 0
    for case in TRACE_CASES:
        out = run(case)
        check_timing(out, require_writes=case in ('trace', 'reset-low', 'no-stop-fence', 'sleep'))
        count = compare_stop(out, case, run(case, 'regular'))
        if case in ('map', 'power'):
            assert 'D2 sysfreq hold release result=0 level=11 cmu60=00000700' in out.split('\ntrace begin\n')[0]
        if case in ('no-resource', 'watchdog'):
            before_stop = out.split('\ntrace begin\n')[0]
            reason = 'timeout' if case == 'no-resource' else 'watchdog'
            assert f'D2 sysfreq hold kept fault={reason}' in before_stop and 'D2 sysfreq hold release' not in before_stop
        if case == 'trace':
            check_start(out)
            power = out.split(' rung=04 begin\n', 1)[1].split(' rung=04 result=', 1)[0]
            first = next(i for i, (address, _, _) in enumerate(stores(power)) if address == 0x40000094)
            order_mutations += trace_mutations(out, power, check_start, first)
            assert out.count('D3 image=reused') == 2
        if case == 'sleep':
            check_sleep(out)
            for sequence in ('80', '81', 'wake'):
                section = out.split(f'exchange {sequence} begin\n', 1)[1].split(f'exchange {sequence} end\n', 1)[0]
                order_mutations += trace_mutations(out, section, check_sleep)
            order_mutations += trace_mutations(out, stop_trace(out), lambda changed: compare_stop(changed, case))
        print(f'PASS: {case}: ordinary and diagnostic stops match {count} ordered stores in the stop table')

    for case in BANK_CASES:
        out = run(case)
        check_banks24(out, case)
        print(out.splitlines()[-1])

    for case in WATCH_CASES:
        out = run(case)
        check_timing(out, last='wfi done result=refused ' if case == 'wfi' else 'stop done ')
        check_watch_case(out, case)
        print(out.splitlines()[-1])

    for case in EXCHANGE_CASES:
        out = run(case)
        check_exchange_case(out, case)
        print(f'PASS: D1-S {case}')

    out = run('tcm-dump')
    assert 'D1 dump=09 addr=20afffa0 unavailable=asleep' in out
    assert 'probe control asleep' in out and 'probe dram asleep' in out
    assert 'words d tcm denied=3 rx=0 ret=0 launch=0 fifo=0 diag=3' in out
    print(out.splitlines()[-1])

    tcm_mutations = (
        ('stale-rx', 'tcm-stale', 'dsp_link.c',
         'if (!rx_begin(&flags)) return;\n    uint32_t address',
         'flags = dsp_lock();\n    uint32_t address'),
        ('rx-record', 'tcm-return', 'dsp_link.c',
         'if (read == write || dsp_link_error() || !rx_begin(&flags)) return;\n        const volatile',
         'if (read == write || dsp_link_error()) return;\n        flags = dsp_lock();\n        const volatile'),
        ('rx-consumer', 'tcm-return', 'dsp_link.c',
         'if (!rx_begin(&flags)) return;\n        peer = dsp_memory(control);',
         'flags = dsp_lock();\n        peer = dsp_memory(control);'),
        ('rx-used-index', 'tcm-return', 'dsp_link.c',
         'if (!i && !rx_begin(&flags)) return DSP_TCM_ASLEEP;\n    const volatile uint8_t *wire',
         'if (!i) flags = dsp_lock();\n    const volatile uint8_t *wire'),
        ('rx-used-entry', 'tcm-return', 'dsp_link.c',
         'if (!i && !rx_begin(&flags)) return DSP_TCM_ASLEEP;\n        wire =',
         'if (!i) flags = dsp_lock();\n        wire ='),
        ('rx-payload', 'tcm-return', 'dsp_link.c',
         'if (!rx_begin(&flags)) return DSP_TCM_ASLEEP;\n                const volatile',
         'flags = dsp_lock();\n                const volatile'),
        ('rx-behind-ack', 'tcm-rx-ack', 'dsp_link.c',
         '    dsp_write(SET, 1);\n}\n#endif',
         '    dsp_write(SET, 1);\n    (void)dsp_read(PEER_CONTROL);\n}\n#endif'),
        ('rx-stale-pointer', 'tcm-rx-ack', 'dsp_link.c',
         '    dsp_write(SET, 1);\n}\n#endif',
         '    unsigned flags;\n    if (!dsp_tcm_begin(&flags)) return;\n'
         '    const volatile uint32_t *peer = dsp_memory(PEER_CONTROL);\n'
         '    dsp_tcm_end(flags);\n    dsp_write(SET, 1);\n    (void)*peer;\n}\n#endif'),
        ('return-guard', 'tcm-return-timeout', 'dsp_link.c',
         'if (dsp_tcm_begin(&tcm_flags)) {',
         'if ((tcm_flags = dsp_lock(), true)) {'),
        ('return-behind-kick', 'tcm-return', 'dsp_link.c',
         '                        if (rx_offers_pending()) returns_arm(1);',
         '                        (void)*wire_ring(0);\n'
         '                        if (rx_offers_pending()) returns_arm(1);'),
        ('return-empty', 'tcm-empty', 'dsp_link.c',
         '            if (rx_offers_pending()) {',
         '            if (!rx_offers_pending()) (void)publish_offers(0);\n            if (rx_offers_pending()) {'),
        ('launch-pointer', 'tcm-launch', 'dsp_link.c',
         'if (!launch_begin(&flags)) return DSP_TCM_ASLEEP;\n    uint32_t control',
         'flags = dsp_lock();\n    uint32_t control'),
        ('launch-clear', 'tcm-clear', 'dsp_link.c',
         'if (!launch_begin(&flags)) return DSP_TCM_ASLEEP;\n            volatile uint8_t *p',
         'flags = dsp_lock();\n            volatile uint8_t *p'),
        ('launch-seed', 'tcm-seed', 'dsp_link.c',
         'if (!launch_begin(&flags)) return DSP_TCM_ASLEEP;\n        int result = publish_offers(0);',
         'flags = dsp_lock();\n        int result = publish_offers(0);'),
        ('stop-pointer', 'tcm-stop-restart', 'dsp_link.c',
         '#if BTH_LINK_INSTANCE\n        dsp_write(LINK_CONTROL, 0);\n#endif',
         '        dsp_write(LINK_CONTROL, 0);'),
        ('fifo-init', 'tcm-fifo', 'audio_dsp.c',
         'if (!capture_begin(rec.address, SMF_FIFO_BYTES, &tcm, &flags)) return EMPTY;\n'
         '    volatile uint32_t *f = dsp_memory(rec.address);\n    /* The stock initializer',
         'tcm = false;\n    flags = 0;\n    volatile uint32_t *f = dsp_memory(rec.address);\n    /* The stock initializer'),
        ('fifo-metadata', 'tcm-fifo', 'audio_dsp.c',
         'if (!capture_begin(rec.address, SMF_FIFO_BYTES, &tcm, &flags)) return EMPTY;\n'
         '    volatile uint32_t *f = dsp_memory(rec.address);\n    fifo_media_update(f);',
         'tcm = false;\n    flags = 0;\n    volatile uint32_t *f = dsp_memory(rec.address);\n    fifo_media_update(f);'),
        ('fifo-cursors', 'tcm-fifo', 'audio_dsp.c',
         'if (!capture_begin(rec.address, SMF_FIFO_BYTES, &tcm, &flags)) return false;',
         'tcm = false;\n    flags = 0;'),
        ('direct-payload', 'tcm-direct', 'audio_dsp.c',
         'if (tcm && !capture_begin(address + offset, length, &tcm, &flags)) return false;',
         'if (tcm) flags = dsp_lock();'),
        ('dump', 'tcm-dump', 'dsp.c',
         'if (tcm && !dsp_tcm_begin(&flags)) {\n            dsp_tcm_denied(DSP_TCM_DIAG);\n            dsp_log("D1 dump',
         'if (tcm && (flags = dsp_lock(), false)) {\n            dsp_tcm_denied(DSP_TCM_DIAG);\n            dsp_log("D1 dump'),
        ('probe', 'hold', 'dsp.c',
         'if (tcm && !dsp_tcm_begin(&flags)) {\n            dsp_tcm_denied(DSP_TCM_DIAG);\n            dsp_log("probe',
         'if (tcm && (flags = dsp_lock(), false)) {\n            dsp_tcm_denied(DSP_TCM_DIAG);\n            dsp_log("probe'),
    )
    for name, case, source, old, new in tcm_mutations:
        trial = case in ('hold', 'tcm-dump')
        build('tcm-mutant', (source, old, new), trial=trial)
        try:
            peer(('d1t-' if trial else '') + case, 'tcm-mutant')
        except subprocess.CalledProcessError as error:
            assert error.returncode == 73 and re.search(r'^STALL addr=[0-9a-f]{8} state=\w+$', error.output, re.M), name
            print(f'PASS: {name} mutation reached {next(line for line in error.output.splitlines() if line.startswith("STALL "))}')
        else:
            raise AssertionError(f'TCM mutation survived: {name}')
    print(f'PASS: {len(tcm_mutations)} TCM mutations reached STALL')

    # The guard must not test the wake grant: a preempted IRQ 7 leaves the bit set while the peer is awake.
    build('grant-mutant', ('dsp.c', '            !dsp_read_byte(SLEEP_REQUEST))\n            return true;',
                           '            !dsp_read_byte(SLEEP_REQUEST) && !(dsp_read(CMU + 0x194) & WAKE_GRANT))\n'
                           '            return true;'), trial=False)
    try:
        peer('tcm-grant-late', 'grant-mutant')
    except subprocess.CalledProcessError as error:
        assert error.returncode != 73 and 'STALL' not in error.output, error.output
        print('PASS: a guard that tests the wake grant leaves the awake peer\'s record unread')
    else:
        raise AssertionError('guard mutation survived: wake grant')

    script = BSP.parent / 'build_nuttx.py'
    assert confirms_refused(script)
    mutant_script = work / 'build_nuttx.py'
    mutant_script.write_text(script.read_text().replace('if options.dsp_trial and options.confirm:', 'if False:'))
    assert not confirms_refused(mutant_script)
    print('PASS: mutation rejected: confirm guard')

    mutations = (
        ('boot', 'trace', 'dsp.c', 'if (!command.queued) {', 'if (false) {'),
        ('release', 'trace', 'dsp.c', 'case 5: return launch();', 'case 5: return 0;'),
        ('busy', 'ok', 'dsp.c', 'if (trial_state == LADDER || trial_state == CAPTURE || trial_state == STOP || trial_state == BANKS24 ||\n'
         '        trial_state == WFI || trial_state == SERVE)',
         'if (false)'),
        ('ladder-while-up', 'trace', 'dsp.c', 'step == DSP_TRIAL_LADDER && needs_stop', 'step == DSP_TRIAL_LADDER && false'),
        ('stop-before-start', 'trace', 'dsp.c', 'step == DSP_TRIAL_STOP && !needs_stop', 'step == DSP_TRIAL_STOP && false'),
        ('capture-before-start', 'trace', 'dsp.c', '(step == DSP_TRIAL_CAPTURE || serve) && !trial.up', 'serve && !trial.up'),
        ('capture-seconds', 'trace', 'dsp.c', 'seconds < 1 || seconds > 20', 'seconds < 0 || seconds > 21'),
        ('failed-ladder-stays-put', 'no-resource', 'dsp.c', 'const char *name = trial_commands[step];',
         'if (step == DSP_TRIAL_LADDER && result) dsp_stop();\n    const char *name = trial_commands[step];'),
        ('restart-reuses-image', 'trace', 'dsp.c', 'case 3: return copy_image(reusable);', 'case 3: return copy_image(false);'),
        ('verified-stop-required', 'no-stop-ack', 'dsp.c', 'else if (step == DSP_TRIAL_LADDER && stopped) result = stop_result;',
         'else if (step == DSP_TRIAL_LADDER && stopped) result = 0;'),
        ('capture-quiesces', 'ok', 'audio_dsp.c', 'int quiesce = audio_dsp_quiesce();', 'int quiesce = 0;'),
        ('capture-removal-fault', 'no-first-stop', 'audio_dsp.c', 'capture_needs_stop = true;', 'capture_needs_stop = false;'),
        ('ordered-stores', 'trace', 'dsp.c', '    dsp_write(CMU + 0x44, 0x0c000000);\n    dsp_write(CMU + 0x14, 0x0c000000);',
         '    dsp_write(CMU + 0x14, 0x0c000000);\n    dsp_write(CMU + 0x44, 0x0c000000);'),
        ('axi-ack-store-fence', 'no-stop-ack', 'dsp.c',
         'if (close.fault) break;', 'if (close.fault && part != 1) break;'),
        ('banks-24-31', 'trace', 'dsp.c', '    if (on) change(PSC + 0x16c, BANK_RETENTION, 0);',
         '    change(AON + 0x94, 0xff00ff00, on ? 0 : 0xff000000);\n'
         '    if (on) change(PSC + 0x16c, BANK_RETENTION, 0);'),
        ('sleep-group-3', 'trace', 'dsp.c', 'PSC + 0x174, 0, BANK_SLEEP', 'PSC + 0x174, 0, BANK_SLEEP | 8'),
        ('retention-group-3', 'trace', 'dsp.c', 'BANK_RETENTION = 0x40004000', 'BANK_RETENTION = 0x60006000'),
        ('sleep-register-order', 'trace', 'dsp.c', 'return sleep_register();', 'return 0;'),
        ('axi-release-order', 'trace', 'dsp.c', 'case 3:\n            close.fault = stop_axi_release();',
         'case 3:\n            stop_doorbells();\n            close.fault = stop_axi_release();'),
        ('regular-axi-release-order', 'trace', 'dsp.c', 'case 3:\n            close.fault = stop_axi_release();',
         'case 3:\n            if (hook) close.fault = stop_axi_release();'),
        ('smf-cleanup-order', 'trace', 'dsp.c', '                smf_finish();', '                (void)0;'),
        ('readback', 'no-stop-readback', 'dsp.c', '    if (!reset_and_banks_off()) close.fault = "stop-readback";',
         '    if (false) close.fault = "stop-readback";'),
        ('sleep-companion', 'sleep', 'dsp.c', 'dsp_write_byte(SLEEP_REQUEST, 0);',
         'dsp_write_byte(SLEEP_REQUEST, 0);\n    dsp_write_byte(0x212fffeb, 0);'),
        ('sleep-count', 'sleep', 'dsp.c', 'wakes++ : trial.sleeps++', 'wakes++ : trial.sleeps'),
        ('sleep-snapshot', 'sleep', 'dsp.c', 'sleep_event(false, cmu1e0, request, action, fault);',
         'sleep_event(false, 0, request, action, fault);'),
        ('sleep-from-interrupt', 'sleep', 'dsp.c', 'if ((sampled || fault) && wake_trial) wake_trial();',
         'if ((sampled || fault) && wake_trial) wake_trial();\n    trial_sleep_lines();'),
        ('sleep-before-power', 'trace', 'dsp.c', 'if (sleep_ram_accessible(aon148, psc180))',
         'if (true)'),
        ('words-before-release', 'trace', 'dsp.c', 'if (step == 5) trial_words_b();', 'if (step == 4) trial_words_b();'),
        ('duplicate-words-after-resource', 'trace', 'dsp.c', '    trial_words();\n    io_sleep_ms(2000);',
         '    if (width == 2 && step == 6) trial_words_b();\n    trial_words();\n    io_sleep_ms(2000);'),
        ('resource-words', 'trace', 'dsp_link.c', 'offsetof(struct resource, ring[1].da));',
         'offsetof(struct resource, ring[1].align));'),
        ('end-count', 'trace', 'dsp.c', '" rungs=" : step == DSP_TRIAL_STOP', '" rung=" : step == DSP_TRIAL_STOP'),
        ('bt-words', 'trace', 'dsp.c', 'dsp_log("words c %.*s\\n", (int)length, bt);', '(void)length;'),
        ('bt-lock', 'trace', 'dsp.c', 'size_t length = bt_trial_words(bt, sizeof bt);',
         'unsigned flags = dsp_lock();\n    size_t length = bt_trial_words(bt, sizeof bt);\n    dsp_unlock(flags);'),
        ('decimal-irq78', 'sleep', 'dsp.c', 'irq78=%lu', 'irq78=%08lx'),
        ('300-ms', 'trace', 'dsp.c', '    io_sleep_ms(300);\n}', '    io_sleep_ms(299);\n}'),
        ('beat', 'trace', 'dsp.c', 'io_sleep_ms(2000);\n    dsp_log("beat', 'io_sleep_ms(1999);\n    dsp_log("beat'),
        ('words-do-not-take-locks', 'trace', 'dsp.c',
         '(unsigned long)dsp_read(CMU + 0x20), (unsigned long)dsp_read(CMU + 0x90),',
         '(unsigned long)dsp_read(AXI_LOCK), (unsigned long)dsp_read(CMU + 0x90),'),
        ('dead-link-count', 'dead', 'dsp.c', 'if (!queued) trial.unsent++;', 'if (!queued) trial.unsent += 0;'),
        ('full-queue-count', 'full', 'dsp.c', 'if (!queued) trial.unsent++;', 'if (!queued) trial.unsent += 0;'),
        ('banks24-order', 'banks24-waiting', 'dsp.c',
         '        change(PSC + 0x16c, 0, 0x20002000);\n        change(AON + 0x90, lower, lower << 16);',
         '        change(AON + 0x90, lower, lower << 16);\n        change(PSC + 0x16c, 0, 0x20002000);'),
        ('banks24-mask', 'banks24-waiting', 'dsp.c', 'const uint32_t lower = 0x0000ff00;', 'const uint32_t lower = 0x0000fe00;'),
        ('banks24-while-up', 'banks24-down', 'dsp.c',
         'else if (step == DSP_TRIAL_BANKS24 && ((trial_state != WAITING && trial_state != DOWN) || needs_stop || stop_fault))',
         'else if (step == DSP_TRIAL_BANKS24 && false)'),
        ('banks24-while-busy', 'banks24-waiting', 'dsp.c', 'trial_state == STOP || trial_state == BANKS24', 'trial_state == STOP'),
        ('banks24-unverified-stop', 'no-stop-ack', 'dsp.c', '|| needs_stop || stop_fault))', '|| needs_stop))'),
        ('banks24-unfinished-ladder', 'no-resource', 'dsp.c', '|| needs_stop || stop_fault))', '|| stop_fault))'),
        ('banks24-extra-store', 'banks24-down', 'dsp.c', '        change(PSC + 0x174, 0, 1u << 3);',
         '        change(PSC + 0x174, 0, 1u << 3);\n        change(AON + 0x148, 0, 1);'),
        ('banks24-semaphore', 'banks24-lock', 'dsp.c', 'bool locked = take(IOMUX_LOCK);\n    if (locked) {\n        change(AON + 0x94',
         'bool locked = true;\n    if (locked) {\n        change(AON + 0x94'),
        ('banks24-300-ms', 'banks24-waiting', 'dsp.c', 'dsp_log("banks24 begin\\n");\n    io_sleep_ms(300);',
         'dsp_log("banks24 begin\\n");\n    io_sleep_ms(299);'),
        ('banks24-beats', 'banks24-waiting', 'dsp.c', 'beat < 5', 'beat < 4'),
        ('banks24-close', 'banks24-down', 'dsp.c', 'const char *name = trial_commands[step];',
         'const char *name = trial_commands[step == DSP_TRIAL_BANKS24 ? DSP_TRIAL_STOP : step];'),
        ('banks24-restore', 'banks24-waiting', 'dsp.c', 'step == DSP_TRIAL_BANKS24 ? previous : trial.up ? UP : DOWN',
         'step == DSP_TRIAL_BANKS24 ? (previous == WAITING ? DOWN : previous) : trial.up ? UP : DOWN'),
        ('no-wfi-before-ladder', 'hold', 'dsp.c', 'static volatile bool no_wfi;', 'static volatile bool no_wfi = true;'),
        ('no-wfi-ordinary', 'trace', 'dsp.h', 'static inline bool dsp_trial_no_wfi(void) { return false; }',
         'static inline bool dsp_trial_no_wfi(void) { return true; }'),
        ('no-wfi-ladder', 'hold', 'dsp.c', 'trial_set_no_wfi(true);\n    trial_words();', 'trial_words();'),
        ('hold-repeats', 'hold', 'dsp.c', 'trial_set_no_wfi(true);\n    trial_words();',
         'trial_set_no_wfi(true);\n    hold_ran = false;\n    trial_words();'),
        ('hold-memory', 'hold', 'dsp.c', 'trial_watch_for(15);', '(void)dsp_memory(DSP_ICS_FIRST);\n    trial_watch_for(15);'),
        ('hold-sleep-byte', 'hold', 'dsp.c', 'trial_watch_for(15);', '(void)dsp_read_byte(SLEEP_REQUEST);\n    trial_watch_for(15);'),
        ('hold-store', 'hold', 'dsp.c', 'trial_watch_for(15);', 'dsp_write(CMU + 0x94, 0x800);\n    trial_watch_for(15);'),
        ('hold-skipped', 'wfi', 'dsp.c', 'if (!hold_ran) dsp_log("hold skipped no sleep irq\\n");', '(void)hold_ran;'),
        ('hold-forwarding', 'hold', 'dsp.c', 'io_sleep_ms(500);\n        trial_sleep_lines();', 'io_sleep_ms(500);'),
        ('watch-pace', 'hold', 'dsp.c', 'io_sleep_ms(500);\n        trial_sleep_lines();', 'io_sleep_ms(499);\n        trial_sleep_lines();'),
        ('watch-new-register', 'hold', 'dsp.c', '(unsigned long)dsp_read(PSC + 0x168)', '(unsigned long)dsp_read(PSC + 0x16c)'),
        ('watch-pending', 'hold', 'dsp.c', '(unsigned)dsp_irq_pending(DSP_WATCHDOG)', '(unsigned)dsp_irq_pending(DSP_WAKE)'),
        ('watch-clock', 'hold', 'dsp.c', 'boot_time_ms() - sleep_samples[0].ms', 'boot_time_ms()'),
        ('watch-count', 'hold', 'dsp.c', '(unsigned long)sleeps,\n            (unsigned long)woken);', '0ul, (unsigned long)woken);'),
        ('watch-words-c', 'hold', 'dsp.c', '(unsigned long)woken);\n    trial_words_c();', '(unsigned long)woken);'),
        ('watch-size', 'hold', 'dsp.c', ' psc16c=%08lx psc174=%08lx aon148=%08lx wdt=%08lx tick=%08lx p7=',
         ' psc16c=%08lx psc174=%08lx aon148=%08lx wdt=%08lx tick=%08lx ' + 'f' * 100 + ' p7='),
        ('probe-order', 'hold', 'dsp.c', '{"control", DSP_CONTROL_FIRST},\n        {"dram", DSP_BUS_DRAM_FIRST}, {"ics", DSP_ICS_FIRST},',
         '{"ics", DSP_ICS_FIRST},\n        {"control", DSP_CONTROL_FIRST}, {"dram", DSP_BUS_DRAM_FIRST},'),
        ('probe-delay', 'hold', 'dsp.c', 'io_sleep_ms(300);\n        bool tcm', 'io_sleep_ms(299);\n        bool tcm'),
        ('probe-ics-state', 'hold', 'dsp.c',
         '        if (address == DSP_ICS_FIRST)\n            dsp_log("probe ics state cmu1e0=%08lx slp=%02x\\n", (unsigned long)cmu, slp);\n',
         '        (void)cmu;\n        (void)slp;\n'),
        ('probe-ics-state-stale', 'hold', 'dsp.c', '            cmu = dsp_read(CMU + 0x1e0);\n            slp = dsp_read_byte(SLEEP_REQUEST);\n            value',
         '            value'),
        ('probe-before-begin', 'hold', 'dsp.c',
         '        if (address == DSP_ICS_FIRST) {\n            uint32_t cmu',
         '        if (address == DSP_ICS_FIRST) {\n            (void)*(const volatile uint32_t *)dsp_memory(address);\n'
         '            uint32_t cmu'),
        ('probe-inaccessible-slp', 'hold-slp-skipped', 'dsp.c',
         'if (byte && !sleep_ram_accessible(dsp_read(AON + 0x148), dsp_read(PSC + 0x180)))', 'if (false)'),
        ('wfi-window', 'wfi', 'dsp.c', 'trial_set_no_wfi(false);', 'trial_set_no_wfi(true);'),
        ('wfi-restore', 'wfi', 'dsp.c', 'trial_watch_for(seconds);\n    trial_set_no_wfi(true);', 'trial_watch_for(seconds);'),
        ('wfi-while-down', 'wfi', 'dsp.c', 'else if (step == DSP_TRIAL_WFI && !released) result = -ENODEV;', ''),
        ('wfi-refusal-line', 'wfi', 'dsp.c', '"wfi done result=refused errno=%d ms=0\\n"', '"wfi done result=error errno=%d ms=0\\n"'),
        ('wfi-size', 'wfi', 'dsp.c', 'seconds > 60', 'seconds > 61'),
        ('line-wake-with-lock', 'hold', 'dsp.c', 'dsp_unlock(flags);\n    if (queued) line_ready();',
         'if (queued) line_ready();\n    dsp_unlock(flags);'),
    )
    d1t_count = len(mutations) + 1
    mutations += (
        ('register-ack', 'trace', 'dsp.c', 'static int sleep_register(void)\n{\n    dsp_write(CMU + 0x94, SLEEP_DOORBELL);',
         'static int sleep_register(void)\n{\n    dsp_write(CMU + 0x94, 0);'),
        ('register-grant-clear', 'trace', 'dsp.c', '    change(CMU + 0x194, WAKE_GRANT, 0);\n    /* A HiFi4 stopped',
         '    change(CMU + 0x194, 0, WAKE_GRANT);\n    /* A HiFi4 stopped'),
        ('register-unlock', 'trace', 'dsp.c', 'dsp_write(IOMUX_LOCK, 1);\n    dsp_unlock(flags);\n    dsp_irq_arm',
         'dsp_unlock(flags);\n    dsp_write(IOMUX_LOCK, 1);\n    dsp_irq_arm'),
        ('register-mask-7', 'trace', 'dsp.c', 'dsp_irq_arm(DSP_SLEEP, sleep_irq);\n    dsp_irq_mask(DSP_WAKE);',
         'dsp_irq_mask(DSP_WAKE);\n    dsp_irq_arm(DSP_SLEEP, sleep_irq);'),
        ('irq-bind-order', 'trace', 'dsp_port.h',
         'dsp_irq_bind(line, handler);\n    dsp_write_byte(0xe000e400 + line, 0xa0);',
         'dsp_write_byte(0xe000e400 + line, 0xa0);\n    dsp_irq_bind(line, handler);'),
        ('irq-priority', 'trace', 'dsp_port.h', 'dsp_write_byte(0xe000e400 + line, 0xa0);',
         'dsp_write_byte(0xe000e400 + line, 0x80);'),
        ('irq-clear-pending', 'sleep', 'dsp_port.h', '    dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));\n    dsp_write(0xe000e100',
         '    dsp_write(0xe000e100'),
        ('irq-enable', 'sleep', 'dsp_port.h', 'dsp_write(0xe000e100 + (line / 32) * 4, 1u << (line % 32));', ''),
        ('irq-priority-order', 'trace', 'dsp_port.h',
         'dsp_write_byte(0xe000e400 + line, 0xa0);\n    dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));',
         'dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));\n    dsp_write_byte(0xe000e400 + line, 0xa0);'),
        ('irq-enable-order', 'sleep', 'dsp_port.h',
         'dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));\n    dsp_write(0xe000e100 + (line / 32) * 4, 1u << (line % 32));',
         'dsp_write(0xe000e100 + (line / 32) * 4, 1u << (line % 32));\n    dsp_write(0xe000e280 + (line / 32) * 4, 1u << (line % 32));'),
        ('sleep-reset-check', 'sleep-in-reset', 'dsp.c', '!(dsp_read(AON + 0xcc) & 0x400) || stopped', 'stopped'),
        ('sleep-pending-check', 'sleep', 'dsp.c', 'if (!(dsp_read(CMU + 0x90) & SLEEP_DOORBELL)) return;', ''),
        ('sleep-ack', 'sleep', 'dsp.c', '    dsp_write(CMU + 0x94, SLEEP_DOORBELL);\n    uint32_t cmu1e0',
         '    uint32_t cmu1e0'),
        ('sleep-mask-order', 'sleep', 'dsp.c', 'dsp_irq_mask(DSP_SLEEP);\n        if (status != SLEEP_STATUS)',
         'if (status != SLEEP_STATUS)'),
        ('sleep-only-full-status', 'sleep-status', 'dsp.c', 'if (status != SLEEP_STATUS)', 'if (false)'),
        ('sleep-request-bit', 'sleep-request', 'dsp.c', 'if (!(request & 0x80)) fault = SLEEP_REQUEST_ERROR;',
         'if (false) fault = SLEEP_REQUEST_ERROR;'),
        ('sleep-aon-retention', 'sleep', 'dsp.c', 'change(AON + 0x144, BANK_MASK << 16, BANK_MASK);', ''),
        ('sleep-psc-retention', 'sleep', 'dsp.c', 'change(PSC + 0x174, BANK_SLEEP, 0);', ''),
        ('sleep-ram-order', 'sleep', 'dsp.c',
         'change(AON + 0x144, BANK_MASK << 16, BANK_MASK);\n        change(PSC + 0x174, BANK_SLEEP, 0);',
         'change(PSC + 0x174, BANK_SLEEP, 0);\n        change(AON + 0x144, BANK_MASK << 16, BANK_MASK);'),
        ('sleep-unlock-order', 'sleep', 'dsp.c', 'change(PSC + 0x174, BANK_SLEEP, 0);\n        dsp_write(IOMUX_LOCK, 1);',
         'dsp_write(IOMUX_LOCK, 1);\n        change(PSC + 0x174, BANK_SLEEP, 0);'),
        ('sleep-mode-4', 'sleep-mode', 'dsp.c', 'else if (request & 0x7e) {', 'else if (false) {'),
        ('sleep-lock-bound', 'sleep-lock', 'dsp.c', 'dsp_read(CMU + 0x288) - start < 6000', 'dsp_read(CMU + 0x288) - start < 12000'),
        ('wake-lock-bound', 'wake-lock', 'dsp.c', 'dsp_read(CMU + 0x288) - start < 6000', 'dsp_read(CMU + 0x288) - start < 12000'),
        ('wake-request-bit', 'wake-request', 'dsp.c', 'if (!request || !(request & 0x80)) {', 'if (!request) {'),
        ('wake-zero-request', 'wake-zero', 'dsp.c', 'if (!request || !(request & 0x80)) {', 'if (request && !(request & 0x80)) {'),
        ('wake-mask', 'sleep', 'dsp.c', 'uint8_t request = dsp_read_byte(SLEEP_REQUEST);\n    dsp_irq_mask(DSP_WAKE);',
         'uint8_t request = dsp_read_byte(SLEEP_REQUEST);'),
        ('wake-rearm-order', 'sleep', 'dsp.c', 'dsp_irq_arm(DSP_SLEEP, sleep_irq);\n    unsigned flags = dsp_lock();',
         'unsigned flags = dsp_lock();\n    dsp_irq_arm(DSP_SLEEP, sleep_irq);'),
        ('wake-clear-clock', 'sleep', 'dsp.c', 'dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CLOCKS);', ''),
        ('wake-clear-control', 'sleep', 'dsp.c', 'dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);', ''),
        ('wake-cmu-second-read', 'sleep', 'dsp.c', 'dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);',
         '(void)dsp_read(CMU + 0x1e0);\n        dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);'),
        ('wake-clear-order', 'sleep', 'dsp.c',
         'dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CLOCKS);\n        dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);',
         'dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);\n        dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CLOCKS);'),
        ('wake-unlock-order', 'sleep', 'dsp.c',
         'dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);\n        dsp_write(IOMUX_LOCK, 1);',
         'dsp_write(IOMUX_LOCK, 1);\n        dsp_write(CMU + 0x1e0, cmu1e0 & ~SLEEP_CONTROL);'),
        ('wake-grant', 'sleep', 'dsp.c', 'change(CMU + 0x194, 0, WAKE_GRANT);', ''),
        ('wake-grant-order', 'sleep', 'dsp.c', 'flags = dsp_lock();\n        change(CMU + 0x194, 0, WAKE_GRANT);\n        dsp_unlock(flags);',
         'flags = dsp_lock();\n        dsp_unlock(flags);\n        change(CMU + 0x194, 0, WAKE_GRANT);'),
        ('wake-during-stop', 'sleep-stop-race', 'dsp.c', 'if (stopped) {\n        dsp_irq_mask(DSP_WAKE);',
         'if (false) {\n        dsp_irq_mask(DSP_WAKE);'),
        ('stop-detach-78', 'sleep', 'dsp.c', 'dsp_irq_disarm(DSP_SLEEP);', 'dsp_irq_mask(DSP_SLEEP);'),
        ('stop-detach-7', 'sleep', 'dsp.c', 'dsp_irq_disarm(DSP_WAKE);', 'dsp_irq_mask(DSP_WAKE);'),
        ('stop-sleep-order', 'sleep', 'dsp.c', 'dsp_irq_disarm(DSP_SLEEP);\n    dsp_irq_disarm(DSP_WAKE);',
         'dsp_irq_disarm(DSP_WAKE);\n    dsp_irq_disarm(DSP_SLEEP);'),
        ('stop-request-byte', 'sleep', 'dsp.c', 'dsp_write_byte(SLEEP_REQUEST, 0);', ''),
        ('stop-wake-grant', 'sleep', 'dsp.c', '        change(CMU + 0x194, WAKE_GRANT, 0);', ''),
        ('stop-check-sleep-bits', 'sleep-reset-stale', 'dsp.c',
         '(dsp_read(PSC + 0x174) & BANK_SLEEP))\n            return true;',
         '(dsp_read(PSC + 0x174) & BANK_SLEEP) &&\n            !(dsp_read(CMU + 0x1e0) & (SLEEP_CONTROL | SLEEP_STATUS)))\n            return true;'),
        ('start-clear-stale', 'sleep-reset-stale', 'dsp.c', '    if (armed & SLEEP_CONTROL) {', '    if (false) {'),
        ('start-clear-order', 'sleep-reset-stale', 'dsp.c',
         '        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CLOCKS);\n        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CONTROL);\n    }\n    dsp_write(IOMUX_LOCK, 1);',
         '        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CONTROL);\n        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CLOCKS);\n    }\n    dsp_write(IOMUX_LOCK, 1);'),
        ('start-clear-unlocked', 'sleep-reset-stale', 'dsp.c',
         '        dsp_write(CMU + 0x1e0, armed & ~SLEEP_CONTROL);\n    }\n    dsp_write(IOMUX_LOCK, 1);\n    dsp_unlock(flags);\n    dsp_irq_arm',
         '    }\n    dsp_write(IOMUX_LOCK, 1);\n    if (armed & SLEEP_CONTROL) dsp_write(CMU + 0x1e0, armed & ~SLEEP_CONTROL);\n    dsp_unlock(flags);\n    dsp_irq_arm'),
        ('wake-sample-count', 'sleep-rounds', 'dsp.c', 'wakes++ : trial.sleeps++', 'wakes : trial.sleeps++'),
        ('wake-sample-before', 'sleep', 'dsp.c', 'sleep_event(true, cmu1e0, request, SLEEP_NONE, locked ? 0 : WAKE_LOCK_ERROR);',
         'sleep_event(true, dsp_read(CMU + 0x1e0), request, SLEEP_NONE, locked ? 0 : WAKE_LOCK_ERROR);'),
        ('wake-watch-count', 'sleep-rounds', 'dsp.c', 'uint32_t woken = wakes;\n    uint32_t elapsed', 'uint32_t woken = 0;\n    uint32_t elapsed'),
        # image 211: an answer to a Set, a pool answer and an unknown message end nothing
        ('smf-unknown-fatal', 'unknown', 'smf.c', '    return 0;\n#else\n    return -ENOTSUP;\n#endif',
         '    return -ENOTSUP;\n#else\n    return -ENOTSUP;\n#endif'),
        ('smf-set-reply', 'ok', 'smf.c', '    case SET + 1:\n', '    case SET + 0x41:\n'),
        ('smf-job', 'job', 'smf.c', '    case JOB:\n', '    case JOB + 0x100:\n'),
        ('smf-free-reply', 'free-reply', 'smf.c', '    case FREE + 1:\n', '    case FREE + 0x41:\n'),
        ('tx-partial-kick', 'tx-partial', 'dsp_link.c',
         'else if (ap_write == before && read != ap_write && !dsp_link_error()) dsp_write(SET, 8);',
         'else (void)before;'),
    )
    for name, case, file, old, new in mutations:
        regular = name in ('regular-axi-release-order', 'no-wfi-ordinary')
        build('mutant', (file, old, new), trial=not regular)
        try:
            out = run(case, 'mutant')
            if regular:
                compare_stop(run(case), case, out)
            elif case in BANK_CASES:
                check_banks24(out, case)
            elif case in WATCH_CASES:
                check_watch_case(out, case)
            elif case in EXCHANGE_CASES:
                check_exchange_case(out, case)
            elif case in CAPTURE_CASES:
                check_capture(out, case)
            elif case in TRACE_CASES:
                check_timing(out, require_writes=case in ('trace', 'sleep'))
                compare_stop(out, case)
                if case == 'trace':
                    check_start(out)
                    assert out.count('D3 image=reused') == 2
                if case == 'sleep':
                    check_sleep(out)
        except subprocess.CalledProcessError as error:
            assert error.returncode == -6, (name, error)
        except AssertionError:
            pass
        else:
            raise AssertionError(f'mutation survived: {name}')
        print(f'PASS: mutation rejected: {name}')
    capture_mutations = (
        ('status Get skipped after failed Set', 'set-send', 'audio_dsp.c',
         'int state = smf_get(rec.id, 1, get, 8, &status_size);',
         'int state = auth ? auth : smf_get(rec.id, 1, get, 8, &status_size);',
         f'D2 licence went on auth={-ENOMEM} state={-ENOMEM} status=ffffffff', False),
        ('nonzero licence status fatal', 'refused', 'audio_dsp.c',
         '    return dsp_link_error();\n}\n\nstatic uint32_t mode_address',
         '    if (status != UINT32_MAX && status) return -EACCES;\n    return dsp_link_error();\n}\n\nstatic uint32_t mode_address',
         f'D2 rung=13 result=refused errno={-EACCES} ', True),
        ('named FIFO Free', 'ok', 'smf.c',
         '    put32(data + 16, address);\n    put32(data + 20, address &',
         '    memcpy(data + 8, recorder_name, 8);\n    put32(data + 16, address);\n    put32(data + 20, address &',
         'FIFO Free name must be zero', True),
        ('FIFO initialized only when zero', 'fifo-dirty', 'audio_dsp.c',
         'if (f[0] != FIFO_MAGIC) {', 'if (!f[0]) {',
         'D2 fifo header magic=a5a5a5a5 ', True),
        ('refused Get treated as a success envelope', 'get-refused', 'smf.c',
         '        if (!(data[7] & SUCCESS)) {\n            param.result = -ECANCELED;\n            return 0;\n        }\n',
         '', f'D2 licence went on auth={-EBADMSG} state=0 status=00000000', False),
        ('500 ms first-frame limit', 'late-first-frame', 'audio_dsp.c',
         'FIRST_FRAME_TIMEOUT = 3000', 'FIRST_FRAME_TIMEOUT = 500',
         f'D2 rung=15 result=timeout errno={-ETIMEDOUT} ', True),
    )
    for name, case, file, old, new, evidence, aborts in capture_mutations:
        build('mutant', (file, old, new))
        try:
            out = run(case, 'mutant', stderr=subprocess.STDOUT)
        except subprocess.CalledProcessError as error:
            assert aborts and error.returncode == -6 and evidence in error.output, (name, error.output)
        else:
            assert not aborts and evidence in out, (name, out)
            try:
                check_capture(out, case)
            except AssertionError:
                pass
            else:
                raise AssertionError(f'capture mutation survived: {name}')
        print(f'PASS: capture mutation rejected: {name}')
    print(f'PASS: {len(capture_mutations)} capture mutations rejected for their expected reasons')
    pace_mutations = (
        ('pace from stamps only', 'slow-pace',
         'uint32_t ap_ms = rec.last_ms - previous_ms, stamp_ms = rec.last_time - previous_stamp;',
         '(void)previous_ms;\n    uint32_t ap_ms = rec.last_time - previous_stamp, stamp_ms = ap_ms;', 'independent AP pace'),
        ('clock sampled twice a second', 'slow-pace',
         'elapsed - clock_ms >= 1000', 'elapsed - clock_ms >= 500', 'clock cadence'),
        ('second Opus format byte zeroed', 'ok',
         'uint8_t byte = i < format ? data[i] : 0;',
         'uint8_t byte = i < format && i != (rec.channels == 2 ? OPUS_HEAD : 0) + 1 ? data[i] : 0;',
         'Opus format head'),
    )
    for name, case, old, new, evidence in pace_mutations:
        build('mutant', ('audio_dsp.c', old, new))
        out = run(case, 'mutant')
        try:
            check_capture(out, case)
        except AssertionError as error:
            assert error.args[0][0] == evidence, (name, error)
        else:
            raise AssertionError(f'capture mutation survived: {name}')
        print(f'PASS: capture mutation rejected: {name} ({evidence})')

    clock_mutations = (
        ('recorder vote after Add', 'ok', 'audio_dsp.c', True,
         '    int result = request_recorder_clock();\n    if (result) return result;\n'
         '    result = set_mode(rec.channels == 1 ? 4 : pickup == AUDIO_AHEAD ? 2 : 3, rec.channels == 2);\n'
         '    if (result) return result;\n    char options[32];\n'
         '    snprintf(options, sizeof options, "upalgop=[opOther0=#0x%08lx]", (unsigned long)mode_address());\n'
         '    result = smf_stream_start(rec.id, options);\n    rec.source = !result;\n',
         '    int result = set_mode(rec.channels == 1 ? 4 : pickup == AUDIO_AHEAD ? 2 : 3, rec.channels == 2);\n'
         '    if (result) return result;\n    char options[32];\n'
         '    snprintf(options, sizeof options, "upalgop=[opOther0=#0x%08lx]", (unsigned long)mode_address());\n'
         '    result = smf_stream_start(rec.id, options);\n    rec.source = !result;\n'
         '    if (!result) result = request_recorder_clock();\n',
         'source Add received before recorder vote'),
        ('recorder vote leaked on failed start', 'no-source', 'audio_dsp.c', False,
         '    audio_codec_dsp_stop();\n    release_recorder_clock();', '    audio_codec_dsp_stop();',
         'recorder vote leaked after capture cleanup'),
        ('recorder vote released before Removes', 'ok', 'audio_dsp.c', True,
         'static int stop_capture(void)\n{\n', 'static int stop_capture(void)\n{\n    release_recorder_clock();\n',
         'recorder vote released before Remove answers'),
        ('trial sysfreq field ignored', 'sysfreq-skip', 'dsp.c', True,
         '        command.skip_sysfreq = skip_sysfreq;', '        (void)skip_sysfreq;\n        command.skip_sysfreq = false;',
         'sysfreq=0 must bypass the recorder request'),
    )
    for name, case, file, trial, old, new, evidence in clock_mutations:
        build('mutant', (file, old, new), trial=trial)
        try:
            (run if trial else peer)(case, 'mutant', stderr=subprocess.STDOUT)
        except subprocess.CalledProcessError as error:
            assert error.returncode == -6 and evidence in error.output, (name, error.output)
        else:
            raise AssertionError(f'capture mutation survived: {name}')
        print(f'PASS: capture mutation rejected: {name} ({evidence})')
    print(f'PASS: {len(pace_mutations) + len(clock_mutations)} pace and recorder vote mutations rejected for their expected reasons')
    print(f'PASS: {len(TRACE_CASES)} stop trace comparisons, {d1t_count} D1-T and {len(mutations) + 1 - d1t_count} D1-S mutations')
    print(f'PASS: {order_mutations} trace deletions and adjacent-store swaps')
