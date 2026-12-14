"""D1-T's command state, stock store trace and mutation checks against the host peer."""
from errno import EINVAL, EIO, ENODEV, ETIMEDOUT
import os
from pathlib import Path
import re
import resource
import subprocess
import sys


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
TRACE_CASES = ('trace', 'map', 'power', 'no-resource', 'watchdog', 'reset-low', 'no-stop-ack', 'no-axi-semaphore',
               'no-iomux-stop', 'no-iomux-island', 'no-stop-readback', 'reset-stuck', 'no-axi-release', 'no-stop-fence',
               'sleep')


def stores(output):
    return [(int(address, 16), int(value, 16), lock)
            for address, value, lock in (line.split()[2:] for line in output.splitlines() if line.startswith('store '))]


def stop_trace(output):
    return output.split('trace begin\n', 1)[1].split('trace end\n', 1)[0]


def hexword(value):
    assert re.fullmatch('[0-9a-f]{8}', value), value
    return int(value, 16)


def words(line, kind):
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
        if line == 'capture trace begin':
            capture = True
        elif line == 'capture trace end':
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
                    assert previous == BT_WORDS, previous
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
                assert snapshots == list('abc'), (phase, snapshots)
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
        ipc += [(0x40000094, 0x249, 'irq'), (0x20afffa0, 0, 'irq')]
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
    reset += [(0xe000e188, 0x4000, 'none'), (0xe000e288, 0x4000, 'none'),
              (0xe000e180, 0x80, 'none'), (0xe000e280, 0x80, 'none')]
    if live:
        reset += [(0x212fffe9, 0, 'none'), (0x212fffeb, 0, 'none')]
    if case == 'no-iomux-stop':
        return ipc + reset, 2, 'iomux-semaphore', -ETIMEDOUT
    reset += [(0x40000194, 0, 'iomux'), (0x40080100, 1, 'iomux')]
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
                 (0x40080100, 1, 'iomux'), (0xe000e188, 0x4000, 'none'), (0xe000e288, 0x4000, 'none'),
                 (0xe000e44e, 0xa0, 'none'), (0xe000e108, 0x4000, 'none'),
                 (0xe000e180, 0x80, 'none'), (0xe000e280, 0x80, 'none')]
    assert stores(power) == expected, (stores(power), expected)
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
    assert len(wire) == 15 and wire[0][1] == 'banks24 begin', wire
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
    assert wire[5] == (wire[4][0] + 2000, 'beat'), wire
    for sample in range(6, 14, 2):
        assert wire[sample] == (wire[sample - 1][0] + 2000, radio)
        assert wire[sample + 1] == (wire[sample][0], 'beat')
    elapsed = wire[-1][0] - at
    assert 10300 <= elapsed < 15000
    assert wire[-1][1] == f'banks24 done result={reason} errno={error} ms={elapsed}', wire[-1]


def check_sleep(output):
    wire = [line.split(' ', 3) for line in output.splitlines() if line.startswith('wire ')]
    events = [re.fullmatch(r'sleep irq n=(\d+) ms=(\d+) cmu1e0=(\w+) slp=(\w+)', row[3])
              for row in wire if row[3].startswith('sleep irq ')]
    assert [event.group(1, 3, 4) for event in events] == [(str(i), f'{0x900000+i:08x}', f'{0x80+i:02x}') for i in range(1, 5)]
    assert all(int(events[i][2]) <= int(events[i + 1][2]) for i in range(3))
    assert max(words(row[3], 'a')['irq78'] for row in wire if row[3].startswith('words a ')) == 6


def check_watch(rows, began, seconds, first_irq=None, count=0):
    kept = [(ms, body) for ms, body in rows if not body.startswith('sleep irq ')]
    assert len(kept) == 4 * seconds
    for index in range(0, len(kept), 2):
        ms, body = kept[index]
        assert ms == began + (index // 2 + 1) * 500 and len(body) <= 224
        assert kept[index + 1] == (ms, MAX_BT_WORDS)
        tag, *parts = body.split()
        fields = dict(part.split('=', 1) for part in parts)
        assert tag == 'watch' and list(fields) == ['t', *WATCH_WORDS, 'p7', 'p12', 'p78', 'n78'], body
        assert fields['t'] == str(0 if first_irq is None else ms - first_irq)
        assert fields['n78'] == str(count)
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
    check_watch(rows[start + 1:end], rows[start][0], 15, rows[irq][0], 1 + len(forwarded))
    assert rows[end][0] - rows[start][0] == 15000
    probes = [('slp', '212fffe9', 'ff'), ('tunnel', '23c00220', 'ffffffff'), ('control', '20afffa0', 'ffffffff'),
              ('ics', '23c1d000', 'ffffffff'), ('dram', '20a80000', 'ffffffff')]
    tail = output.split(' hold end\n', 1)[1].split('\nprobes end\n', 1)[0]
    trace = [line for line in tail.splitlines() if line.startswith(('wire ', 'probe read '))]
    if case == 'hold-slp-skipped':
        assert trace.pop(0).endswith(' probe slp skipped')
        probes.pop(0)
    assert len(trace) == len(probes) * 3
    for pos, (name, address, value) in enumerate(probes):
        begin, read, ok = trace[pos * 3:pos * 3 + 3]
        assert begin.endswith(f' probe {name} addr={address} begin') and ok.endswith(f' probe {name} ok value={value}')
        read_at = int(begin.split()[2]) + 300
        assert read == f'probe read {read_at} {address}' and int(ok.split()[2]) == read_at
    assert bodies[bodies.index('probes end') + 1] == 'rung=09 begin'


def confirms_refused(script):
    result = subprocess.run([sys.executable, '-B', script, '--dsp', '--dsp-trial', '--lens-revision', '107', '--confirm'],
                            env={**os.environ, 'PYTHONPATH': str(BSP.parent)}, capture_output=True, text=True, timeout=10)
    return result.returncode == 2 and '--dsp-trial cannot be used with --confirm' in result.stderr


def run_trial_checks(work, command, sources, peer):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    def build(output, mutation=None, trial=True):
        paths = [BSP / path for path in sources]
        include = []
        if mutation:
            name, old, new = mutation
            original = BSP / name
            source = original.read_text()
            assert source.count(old) == 1, (name, old)
            amended = work / ('mutant-' + name)
            amended.write_text(source.replace(old, new))
            if original.suffix == '.h':
                include = ['-include', amended]
            else:
                paths[paths.index(original)] = amended
        subprocess.run([*command, f'-DBSP_DSP_TRIAL={int(trial)}', '-DBSP_TEST=1', '-Wno-unused-function',
                        *include, HERE / 'peer.c', *paths, work / 'opus.o', '-lm', '-o', work / output], check=True, timeout=60)

    def run(case, binary='trial'):
        return peer('d1t-' + case, binary)

    build('trial')
    build('regular', trial=False)
    for case in ('ok', 'capture-short', 'capture-long', 'no-recorder', 'no-first-stop', 'no-message', 'dead', 'full'):
        out = run(case)
        if case not in ('dead', 'full'):
            check_timing(out)
        if case == 'no-message':
            assert 'rung=10 result=none errno=0' in out
        if case == 'ok':
            assert out.count('D3 image=copied') == 4 and out.count('ladder done result=ok') == 4  # board and wire, twice
        print(out.splitlines()[-1])

    for case in TRACE_CASES:
        out = run(case)
        check_timing(out, require_writes=case in ('trace', 'reset-low', 'no-stop-fence', 'sleep'))
        count = compare_stop(out, case, run(case, 'regular'))
        if case == 'trace':
            check_start(out)
            assert out.count('D3 image=reused') == 2
        if case == 'sleep':
            check_sleep(out)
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

    script = BSP.parent / 'build_nuttx.py'
    assert confirms_refused(script)
    mutant_script = work / 'build_nuttx.py'
    mutant_script.write_text(script.read_text().replace('if options.dsp_trial and options.confirm:', 'if False:'))
    assert not confirms_refused(mutant_script)
    print('PASS: mutation rejected: confirm guard')

    mutations = (
        ('boot', 'trace', 'dsp.c', 'if (!command.queued) {', 'if (false) {'),
        ('release', 'trace', 'dsp.c', 'case 5: return launch();', 'case 5: return 0;'),
        ('busy', 'ok', 'dsp.c', 'if (trial_state == LADDER || trial_state == CAPTURE || trial_state == STOP || trial_state == BANKS24 || trial_state == WFI)',
         'if (false)'),
        ('ladder-while-up', 'trace', 'dsp.c', 'step == DSP_TRIAL_LADDER && needs_stop', 'step == DSP_TRIAL_LADDER && false'),
        ('stop-before-start', 'trace', 'dsp.c', 'step == DSP_TRIAL_STOP && !needs_stop', 'step == DSP_TRIAL_STOP && false'),
        ('capture-before-start', 'trace', 'dsp.c', 'step == DSP_TRIAL_CAPTURE && !trial.up', 'step == DSP_TRIAL_CAPTURE && false'),
        ('capture-seconds', 'trace', 'dsp.c', 'seconds < 1 || seconds > 20', 'seconds < 0 || seconds > 21'),
        ('failed-ladder-stays-put', 'no-resource', 'dsp.c', 'const char *name = trial_commands[step];',
         'if (step == DSP_TRIAL_LADDER && result) dsp_stop();\n    const char *name = trial_commands[step];'),
        ('restart-reuses-image', 'trace', 'dsp.c', 'case 3: return copy_image(reusable);', 'case 3: return copy_image(false);'),
        ('verified-stop-required', 'no-stop-ack', 'dsp.c', 'else if (step == DSP_TRIAL_LADDER && stopped) result = stop_result;',
         'else if (step == DSP_TRIAL_LADDER && stopped) result = 0;'),
        ('capture-quiesces', 'ok', 'audio_dsp.c', 'int quiesce = audio_dsp_quiesce();', 'int quiesce = 0;'),
        ('capture-removal-fault', 'no-first-stop', 'audio_dsp.c', 'capture_needs_stop = result != 0;', 'capture_needs_stop = false;'),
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
        ('sleep-companion', 'sleep', 'dsp.c', 'dsp_write_byte(SLEEP_COMPANION, 0);', '(void)SLEEP_COMPANION;'),
        ('sleep-count', 'sleep', 'dsp.c', 'unsigned at = trial.sleeps++;', 'unsigned at = trial.sleeps;'),
        ('sleep-snapshot', 'sleep', 'dsp.c', 'sleep_sample[at].cmu1e0 = dsp_read(CMU + 0x1e0);',
         'sleep_sample[at].cmu1e0 = 0;'),
        ('sleep-from-interrupt', 'sleep', 'dsp.c', 'if (wake_trial) wake_trial();',
         'if (wake_trial) wake_trial();\n        trial_sleep_lines();'),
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
        ('watch-clock', 'hold', 'dsp.c', 'boot_time_ms() - sleep_sample[0].ms', 'boot_time_ms()'),
        ('watch-count', 'hold', 'dsp.c', '(unsigned long)sleeps);\n    trial_words_c();', '0ul);\n    trial_words_c();'),
        ('watch-words-c', 'hold', 'dsp.c', '(unsigned long)sleeps);\n    trial_words_c();', '(unsigned long)sleeps);'),
        ('watch-size', 'hold', 'dsp.c', ' psc16c=%08lx psc174=%08lx aon148=%08lx wdt=%08lx tick=%08lx p7=',
         ' psc16c=%08lx psc174=%08lx aon148=%08lx wdt=%08lx tick=%08lx ' + 'f' * 100 + ' p7='),
        ('probe-order', 'hold', 'dsp.c', '{"ics", DSP_ICS_FIRST}, {"dram", DSP_BUS_DRAM_FIRST},',
         '{"dram", DSP_BUS_DRAM_FIRST}, {"ics", DSP_ICS_FIRST},'),
        ('probe-delay', 'hold', 'dsp.c', 'io_sleep_ms(300);\n        uint32_t value', 'io_sleep_ms(299);\n        uint32_t value'),
        ('probe-before-begin', 'hold', 'dsp.c',
         '        dsp_log("probe %s addr=%08lx begin\\n", probes[i].name, (unsigned long)address);\n'
         '        io_sleep_ms(300);\n        uint32_t value = byte ? dsp_read_byte(address) : *(const volatile uint32_t *)dsp_memory(address);',
         '        uint32_t value = byte ? dsp_read_byte(address) : *(const volatile uint32_t *)dsp_memory(address);\n'
         '        dsp_log("probe %s addr=%08lx begin\\n", probes[i].name, (unsigned long)address);\n        io_sleep_ms(300);'),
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
    print(f'PASS: {len(TRACE_CASES)} stop trace comparisons and {len(mutations) + 1} D1-T mutations')
