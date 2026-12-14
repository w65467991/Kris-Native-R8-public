"""Build and run the first rung against the independent host BTH peer."""

import argparse
import errno
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BSP = ROOT / 'bsp'
WORK = ROOT / 'build/d5b3-host'
SOURCES = ('bth.c', 'bth_link.c', 'bth_endpoints.c', 'bth_kws.c', 'bth_smf.c', 'dsp_licence.c')
KWS = ('kws-ok', 'kws-repeat', 'kws-late', 'kws-short', 'kws-unknown', 'kws-bad-used', 'kws-no-bind',
       'kws-timeout-open', 'kws-timeout-stop', 'kws-auth-status', 'kws-auth-zero', 'kws-burst',
       'kws-bth-first', 'kws-capture-first', 'kws-capture-at-stop', 'kws-bad-codec', 'kws-missing-identity',
       'kws-no-smf', 'kws-no-vad', 'kws-late-send', 'kws-auth-send', 'kws-bad-route', 'kws-bad-length',
       'kws-bad-device', 'kws-bad-action', 'kws-duplicate-device', 'kws-stale-reply', 'kws-bad-event',
       'kws-bad-event-route', 'kws-auth-full', 'kws-control-full', 'kws-event-full', 'kws-refuse',
       'kws-add-refused', 'kws-stream-ended', 'kws-disarm-timeout', 'kws-disarm-send', 'kws-late-packets',
       'kws-late-challenge', 'kws-late-challenge-send', 'kws-link-fault', 'kws-protocol-logs',
       'kws-bad-event-stream', 'kws-bad-event-size', 'kws-bad-add-reply-size')
REFUSALS = {
    'kws-no-bind': ('bind-timeout', errno.ETIMEDOUT),
    'kws-no-smf': ('bind-timeout', errno.ETIMEDOUT),
    'kws-no-vad': ('bind-timeout', errno.ETIMEDOUT),
    'kws-add-refused': ('add-refused', errno.ECANCELED),
    'kws-disarm-timeout': ('add-refused', errno.ECANCELED),
    'kws-disarm-send': ('add-refused', errno.ECANCELED),
    'kws-late-packets': ('add-refused', errno.ECANCELED),
    'kws-late-challenge': ('add-refused', errno.ECANCELED),
    'kws-late-challenge-send': ('add-refused', errno.ECANCELED),
    'kws-timeout-open': ('add-timeout', errno.ETIMEDOUT),
    'kws-stale-reply': ('add-timeout', errno.ETIMEDOUT),
    'kws-missing-identity': ('auth-address', errno.ENODATA),
    'kws-late': ('auth-late', errno.ETIMEDOUT),
    'kws-late-send': ('auth-late', errno.ETIMEDOUT),
    'kws-auth-status': ('auth-status', errno.EACCES),
    'kws-refuse': ('codec2-service', errno.ENOSYS),
    'kws-bad-codec': ('codec2-config', errno.EINVAL),
    'kws-bad-device': ('codec2-config', errno.EINVAL),
    'kws-stream-ended': ('stream-ended', errno.EPIPE),
    **{f'kws-{name}': ('protocol', errno.EBADMSG) for name in (
        'short', 'unknown', 'bad-used', 'bad-route', 'bad-length', 'bad-action', 'duplicate-device',
        'bad-event', 'bad-event-route', 'bad-event-stream', 'bad-event-size', 'protocol-logs', 'bad-add-reply-size')},
    'kws-auth-full': ('protocol', errno.EOVERFLOW),
    'kws-control-full': ('protocol', errno.EOVERFLOW),
}
KWS_FAULTS = {'kws-auth-send': errno.ENOMEM, 'kws-link-fault': errno.ECONNRESET,
              'kws-disarm-timeout': errno.ETIMEDOUT, 'kws-disarm-send': errno.ENOMEM}
RINGS = ('ring-id', 'ring-length', 'ring-address', 'ring-rpmsg', 'ring-changes', 'late-stop', 'rx-burst')
FAILURES = {
    'order': 0, 'hook-false': 0, 'cpu-running': 1, 'slow-timer': 1, 'domain': 1,
    'busy-before': 2, 'busy-after': 2, 'mpu-close': 2, 'read-refused': 3,
    'factory-gate': 4, 'boot-gate': 4, 'crc-refused': 5, 'ipc': 6,
    'open-release': 7, 'release-readback': 7, 'no-geometry': 8, 'bad-da': 8, 'bad-count': 8,
    'rptun': 8, 'no-ready': 8, 'no-neck': 8, 'no-neck-ack': 8, 'late-neck-ack': 8, 'neck-status': 8,
    'no-sensor': 8, 'bad-sensor': 8, 'send-error': 8, 'calibration-error': 8,
}
CALIBRATION = ('calibration-default', 'calibration-silent', 'calibration-status')
NO_RELEASE = set(FAILURES) - {'release-readback'} - {case for case, step in FAILURES.items() if step == 8}
CASES = ('ok', *FAILURES, *CALIBRATION, 'factory-changed', 'misc-changed', 'blank-stop', 'busy-stop', 'stuck-reset',
         'panic', 'wake-running', 'scheduled', 'phone-stop', 'phone-stop-timeout', 'fence-timeout', *RINGS, *KWS)


def references():
    spec = importlib.util.spec_from_file_location('hifi4_peer', HERE.parent / 'dsp/run.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    nonces = (0xb097a13d, 0xb097a13d)
    vectors = [module.peer_auth(bytes(range(128)), nonce) for nonce in nonces]
    (WORK / 'kws_reference.h').write_text(
        'static const uint32_t reference_nonces[] = {' + ','.join(map(hex, nonces)) + '};\n'
        'static const uint8_t reference_answers[][176] = {\n' +
        '\n'.join('{' + ','.join(map(str, answer)) + '},' for answer in vectors) + '\n};\n')
    (WORK / 'bth_stream.h').write_text('#define BTH_STREAM_NAME "vad"\n')
    (WORK / 'dsp_identity.h').write_text('#define DSP_SCRIPT_FILE_SIZE 1u\n#define DSP_SCRIPT_FILE_CRC 0xd202ef8du\n')
    subprocess.run([os.environ.get('CC', 'clang'), '-std=c99', '-Wall', '-Wextra', '-Werror', '-O2',
                    '-DDSP_HOST=1', '-DBSP_DSP=1', '-I', BSP, '-I', WORK, '-c', BSP / 'smf.c',
                    '-o', WORK / 'hifi4-smf.o'], check=True, timeout=30)


def compile_peer(path, source=BSP, extra=()):
    command = [os.environ.get('CC', 'clang'), '-std=c99', '-Wall', '-Wextra', '-Werror', '-O2',
               '-DDSP_HOST=1', '-DBSP_BTH=1', '-DBSP_DSP=1', '-DD5_EMULATOR_READY=1', *extra,
               '-I', source, '-I', BSP, '-I', WORK, HERE / 'peer.c', *(source / name for name in SOURCES),
               WORK / 'hifi4-smf.o', '-o', path]
    subprocess.run(command, check=True, timeout=30)


def crc_proof(status, case):
    data = bytearray(b'\xff' * 0x41000)
    data[:4] = bytes.fromhex('78563412')
    data[0x40000:0x40004] = bytes.fromhex('80ba0200')

    def pair():
        return [f'{zlib.crc32(part):08x}' for part in (data[-0x2000:], data[:-0x1000])]

    assert status['crc'] == pair()
    if case == 'factory-changed':
        data[0x40004] ^= 1
    if case == 'misc-changed':
        data[0x1000] ^= 1
    if case == 'blank-stop':
        data[:] = b'\xff' * len(data)
    assert status['end_crc'] == pair()


def check(binary, case, label=None):
    # A case takes about 10 ms. The limit is wide because the first launch of a new binary can take seconds on a busy Mac.
    out = subprocess.check_output([binary, label or case], text=True, timeout=20, stderr=subprocess.STDOUT)
    status = json.loads(next(line for line in out.splitlines() if line.startswith('{"state"')))
    summary = out.splitlines()[-1]
    numbers = {key: int(value) for key, value in re.findall(r'(\w+)=(\d+)', summary)}
    assert 'live=0/0' in summary, out
    if case in FAILURES:
        step = FAILURES[case]
        assert status['state'] == 'failed' and status['step'] == step and status['error'] < 0, out
        assert numbers['start'] == (case not in NO_RELEASE), out
        rows = re.findall(r'^D5 step=(\d+) result=(\S+) errno=(-?\d+) ms=(\d+)$', out, re.M)
        assert [int(row[0]) for row in rows] == list(range(step + 1)) and all(row[1] == 'ok' for row in rows[:-1]), out
    if case in ('hook-false', 'waiting-override'):
        # The board's hook is polled 1,000 times in 10 s; a test image that forces the refusal never asks it.
        polls = 1000 if case == 'hook-false' else 0
        assert numbers['ms'] == 10000 and numbers['hook'] == polls and numbers['stores'] == numbers['reads'] == 0, out
        assert status['state'] == 'failed' and status['step'] == 0 and not numbers['start'], out
    if case == 'cpu-running':
        assert status['error'] == -errno.EBUSY and 'D5 domain ' not in out, out
    if case == 'late-neck-ack':
        assert 'start-ack len=8 status=0 errno=' in out and status['error'] == -errno.ETIMEDOUT, out
    if case == 'rptun':
        assert status['error'] == -errno.ENOMEM, out
    if case == 'order':
        assert 'out-of-order' in out and numbers['hook'] == 0, out
    if case in ('busy-before', 'busy-after', 'busy-stop'):
        row = next(line for line in out.splitlines() if re.match(r'D5 wake (before|after) ', line))
        before, after = (int(i) for i in re.search(r'pre=(\d+) post=(\d+)', row).groups())
        assert 990 <= max(before, after) <= 1010 and (after <= 1) == (case != 'busy-after'), out
        assert numbers['closed'] == (2 if case == 'busy-stop' else 1), out
    for timeout, limit in {'no-geometry': 10144, 'no-ready': 1144, 'no-neck': 15144,
                           'no-neck-ack': 5164, 'no-sensor': 15144, 'fence-timeout': 714}.items():
        if case == timeout:
            assert numbers['ms'] == limit, out
    if case in ('ok', 'hook-override', *CALIBRATION):
        assert status['state'] == 'stopped' and status['head'] == [1, 1] and status['hall'] == [1, 1], out
        assert status['sensor'] == 2 and status['verified'], out
        assert 'h2r=1024 r2h=1024' in out, out
        # Command 0x20 once, before the Start, with the board's six numbers; its answer 0x21 is recorded and never awaited.
        default = case == 'calibration-default'
        sent = ('D5 neck calibration len=32 source=default errno=0 mdeg=101000/-65000/-65000 '
                'bits=42ca0000/c2820000/c2820000/3f000000/be800000/3e000000' if default else
                'D5 neck calibration len=32 source=factory errno=0 mdeg=96500/-70250/-61000 '
                'bits=42c10000/c28c8000/c2740000/3f000000/be800000/3e000000')
        assert out.count('D5 neck calibration len=') == 1 and sent in out, out
        assert out.index(sent) < out.index('D5 neck start len=8 errno=0'), out
        answer = 'D5 neck calibration answer len=8 status=%u' % (case == 'calibration-status')
        assert out.count('D5 neck calibration answer') == (case != 'calibration-silent'), out
        assert case == 'calibration-silent' or answer in out, out
        assert 'D5 head up=1 us=123456 mdeg=18000/-15250' in out, out
        assert numbers['hook'] == (case != 'hook-override'), out
    if case in ('ok', 'factory-changed', 'misc-changed', 'blank-stop'):
        crc_proof(status, case)
        wanted = {'ok': 'match', 'blank-stop': 'unreadable'}.get(case, 'changed')
        assert f'status={wanted}' in out and numbers['wake'] == 2, out
    if case == 'blank-stop':
        assert not status['after'] and status['stop_error'] < 0 and 'NOR not readable after stop' in out, out
    if case == 'stuck-reset':
        assert not status['verified'] and status['stop_error'] < 0 and numbers['wake'] == 1, out
    if case == 'panic':
        assert 'D5 panic token=ffffff40' in out and status['state'] == 'failed' and status['verified'], out
    if case == 'wake-running':
        assert 'wake reason=reset-or-mpu' in out and numbers['wake'] == 2, out
    if case == 'scheduled':
        assert numbers['ms'] == 292066 and status['verified'], out
    if case == 'fence-timeout':
        assert status['verified'] and status['stop_error'] < 0, out
    if case in ('ring-id', 'ring-length', 'ring-address', 'ring-rpmsg'):
        assert status['state'] == 'failed' and status['verified'], out
    if case in KWS:
        assert status['verified'] and status['crc'] == status['end_crc'], out
        kws = status['kws']
        fault = KWS_FAULTS.get(case, 0)
        assert status['state'] == ('failed' if fault else 'stopped') and status['error'] == -fault, out
        if case in REFUSALS:
            reason, error = REFUSALS[case]
            assert (kws['state'], kws['reason'], kws['error']) == ('refused', reason, -error), out
            times = re.findall(fr'^D5 kws arm refused reason={reason} errno=-{error} ms=(\d+)$', out, re.M)
            assert len(times) == 1, out
            if reason == 'bind-timeout':
                assert 15000 <= int(times[0]) < 15040 and 'D5 kws switch' not in out and 'D5 kws remove' not in out, out
            elif reason == 'add-timeout':
                assert 5000 <= int(times[0]) < 5040, out
            if fault:
                assert kws['close_error'] == -fault and 'kws model first rung still up' not in out, out
                if case == 'kws-disarm-timeout':
                    assert 1000 <= numbers['ms'] < 1300, out
            else:
                assert not kws['close_error'] and 'kws model first rung still up' in out, out
                assert status['head'] == [1, 1] and status['hall'] == [2, 1] and status['sensor'] == 3, out
        elif fault:
            assert kws['state'] == 'failed' and kws['answers'] == 0 and not kws['reason'], out
        else:
            assert 'D5 kws armed stream=18' in out and kws['state'] == 'closed', out
            assert re.search(r'^D5 kws add response flags=20 ms=\d+$', out, re.M), out
            assert re.search(r'^D5 kws codec2 start errno=0 ms=\d+$', out, re.M), out
            assert kws['answers'] == (2 if case == 'kws-repeat' else 1), out
            assert kws['close_error'] == (-errno.ETIMEDOUT if case == 'kws-timeout-stop' else 0), out
            if case == 'kws-timeout-stop':
                assert 1000 <= numbers['ms'] < 1300, out
            expected = {'kws-burst': [[6, 10], [8, 10], [9, 10], [65536, 10]],
                        'kws-event-full': [[value, 1] for value in range(48)]}.get(case, [[8, 1]])
            other = int(case == 'kws-event-full')
            assert kws['counts'] == expected and kws['other'] == other, out
            assert kws['events'] == sum(count for _, count in expected) + other, out
            if case == 'kws-burst':
                assert len(re.findall(r'^D5 kws event=', out, re.M)) == 40, out
                assert re.search(r'^D5 kws event=6 .*english=1 kind=touch$', out, re.M), out
                assert re.search(r'^D5 kws event=9 .*english=0 kind=voice$', out, re.M), out
        if case == 'kws-late-packets':
            assert kws['late'] == 4 and not kws['events'] and kws['answers'] == 1, out
        if case in ('kws-late-challenge', 'kws-late-challenge-send', 'kws-missing-identity'):
            assert kws['answers'] == {'kws-late-challenge': 2, 'kws-late-challenge-send': 1, 'kws-missing-identity': 0}[case], out
            assert kws['late'] >= 1, out
        if case == 'kws-add-refused':
            assert kws['late'] == 1 and 'D5 kws remove errno=0' in out, out
            assert re.search(r'^D5 kws add response flags=00 ms=\d+$', out, re.M), out
        if case == 'kws-protocol-logs':
            assert out.count('D5 kws device id=2 action=1 rate=16000 bits=16 ch=2 map=30000 len=24') == 4, out
            assert len(re.findall(r'^D5 kws smf type=0f3 id=02 action=01 flags=00 len=24 hex=[0-9a-f]{48}$', out, re.M)) == 4, out
            assert len(re.findall(r'^D5 kws smf kind=notify type=0ff id=18 action=11 flags=00 len=136 hex=[0-9a-f]{48}$', out, re.M)) == 4, out
            assert len(re.findall(r'^D5 kws vad command=7 status=0 used=4 len=264$', out, re.M)) == 4, out
        if case == 'kws-refuse':
            assert re.search(fr'^D5 kws codec2 start errno=-{errno.ENOSYS} ms=\d+$', out, re.M), out
    return summary, numbers['log']


def endpoint_names(source):
    names = set(re.findall(r'"(?:\\"|[^"\n])*"', source.split('names[ENDPOINTS] = {')[1].split('};', 1)[0]))
    assert names == {'"NECK_MONITOR_RPMSG_EPT_NAME"', '"\\"rayneo-rpmsg-ept\\""',
                     '"\\"rn-sns-ap2bth-ept\\""'}, names

    source = (BSP / 'bth_kws.c').read_text()
    header = (BSP / 'bth_kws.h').read_text()
    names = source.split('names[CHANNELS] = {')[1].split('};', 1)[0].split(', ')
    assert [re.search(fr'^#define {name} (.*)$', header, re.M)[1] for name in names] == [
        '"smf_m55c0_m33c0"', '"\\"rn-vadctrl-ap2bth-ept\\""']


# Each row describes a single removal or inversion in a fixed scratch copy.
MUTATIONS = (
    ('order', 'bth.c', 'if (dsp_started) {', 'if (false) {', ('order',)),
    ('hook', 'bth.c', 'return board_ready_for_bth() ? 0 : 1;', 'return 0;', ('hook-false',)),
    ('hook-limit', 'bth.c', 'HOOK_MS = 10000', 'HOOK_MS = 20000', ('hook-false',)),
    ('hook-scope', 'bth.c', '#if BOOT_TEST_HOOKS && defined(D5_EMULATOR_READY)', '#if defined(D5_EMULATOR_READY)', ('hook-false',)),
    ('cpu-held', 'bth.c', 'if (!cpu_held()) return -EBUSY;', 'if (false) return -EBUSY;', ('cpu-running',)),
    ('slow-timer', 'bth.c', 'if (!slow_delay()) return -ETIMEDOUT;', 'if (!slow_delay()) (void)0;', ('slow-timer',)),
    ('domain', 'bth.c', 'if (power & 0x10f) return -EIO;', 'if (power & 0x10f) (void)0;', ('domain',)),
    ('busy-bound', 'bth.c', '< FLASH_MS * 6000', '< FLASH_MS * 12000', ('busy-before', 'busy-after', 'busy-stop')),
    ('mpu-close', 'bth.c', 'wait = "close";\n        result = -EACCES;', 'wait = "close";', ('mpu-close',)),
    ('gate-read', 'bth.c', 'if (!cpu_held() || !controller_access(false)) return -EPERM;\n        uint32_t factory',
     'uint32_t factory', ('read-refused',)),
    ('factory-gate', 'bth.c', 'state.factory == 0x0002ba80 && ', '', ('factory-gate',)),
    ('boot-gate', 'bth.c', ' && state.image == 0xbe57ec1c', '', ('boot-gate',)),
    ('crc-check', 'bth.c', 'if (!cpu_held() || !controller_access(false)) return -EPERM;\n    bool blank',
     'bool blank', ('crc-refused',)),
    ('ipc', 'dsp_link.c', 'return dsp_read(LINK_CONTROL) == BTH_IPC_CONTROL ? 0 : -EIO;', 'return 0;', ('ipc',)),
    ('release-mpu', 'bth.c', 'bool closed = controller_access(false),', 'bool closed = true,', ('open-release',)),
    ('release-readback', 'bth.c', 'if (after & (DOMAIN | CPU)) result = -EIO;\n        else result',
     'result', ('release-readback',)),
    ('table-bound', 'bth.c', 'TABLE_MS = 10010', 'TABLE_MS = 20010', ('no-geometry',)),
    ('table-address', 'dsp_link.c', 'if (i == 0) mapped[i] = peer_ram(q->da, bytes[i]);',
     'if (i == 0) mapped[i] = q->da;', ('bad-da',)),
    ('table-count', 'dsp_link.c', 'q->count != EXPECT_COUNT || ', '', ('bad-count',)),
    ('rptun-error', 'bth.c', 'result = bth_link_start();', 'result = bth_link_start();\n    result = 0;', ('rptun',)),
    ('ready', 'bth.c', 'if (!(block[0xf] & 0x40)) return 1;', 'if (!(block[0xf] & 0x40)) return 0;', ('no-ready',)),
    ('endpoint-bound', 'bth.c', 'ENDPOINT_MS = 15000', 'ENDPOINT_MS = 30000', ('no-neck', 'no-sensor')),
    ('ack-bound', 'bth_endpoints.c', 'NECK_START_MS = 5000', 'NECK_START_MS = 6000', ('no-neck-ack',)),
    ('ack-cutoff', 'bth_endpoints.c', 'elapsed >= NECK_START_MS ? -ETIMEDOUT :',
     'false ? -ETIMEDOUT :', ('late-neck-ack',)),
    ('ack-status', 'bth_endpoints.c', ': status ? -ECANCELED : 0;', ': 0;', ('neck-status',)),
    ('sensor-range', 'bth_endpoints.c', ' || type > 3', '', ('bad-sensor',)),
    ('send-error', 'bth_endpoints.c', 'if (result != (int)size) return result < 0 ? result : -EIO;',
     '(void)result;', ('send-error',)),
    ('head', 'bth_endpoints.c', 'input_head_event(up);', '(void)up;', ('ok',)),
    ('hall', 'bth_endpoints.c', 'if (input.folded) {', 'if (!input.folded) {', ('ok',)),
    ('head-event-lock', 'bth_endpoints.c', '            dsp_unlock(flags);\n            /* Outside the lock:',
     '            input_head_event(up);\n            dsp_unlock(flags);\n            /* Outside the lock:', ('ok', 'rx-burst')),
    ('calibration', 'bth_endpoints.c', '        result = send_calibration();\n', '', ('ok',)),
    ('calibration-order', 'bth_endpoints.c', '        if (!result) {\n            const uint8_t start[HEADER] = {0};',
     '        {\n            const uint8_t start[HEADER] = {0};', ('calibration-error',)),
    ('calibration-used', 'bth_endpoints.c', '{0x20, [4] = 4 * CALIBRATION}', '{0x20, [4] = 4}', ('ok',)),
    ('crc-stop', 'bth.c', 'if (!result) result = checksum(true);', 'if (!result) result = 0;', ('factory-changed', 'misc-changed')),
    ('blank-stop', 'bth.c', 'if (after && blank) bth_log', 'if (false) bth_log', ('blank-stop',)),
    ('reset-readback', 'bth.c', 'if ((dsp_read(SET_RESET) & (CPU | DOMAIN)) == (CPU | DOMAIN)) return true;',
     'if (true) return true;', ('stuck-reset',)),
    ('panic', 'dsp_link.c', 'else if (token == (PREFIX | 0x40))\n                    link_fault(-ECONNRESET);',
     'else if (token == (PREFIX | 0x40))\n                    (void)token;', ('panic',)),
    ('wake-running', 'bth.c', 'if (!cpu_held() || !controller_access(false)) {', 'if (!controller_access(false)) {', ('wake-running',)),
    ('phone-stop', 'bth.c', '    cancel = true;\n    dsp_unlock(flags);', '    cancel = false;\n    dsp_unlock(flags);', ('phone-stop',)),
    ('phone-stop-bound', 'bth.c', 'END_MS = 1500', 'END_MS = 2000', ('phone-stop-timeout',)),
    ('trial-margin', 'bth.c', 'STOP_MARGIN_S = 8', 'STOP_MARGIN_S = 2', ('scheduled',)),
    ('ring-id', 'dsp_link.c', 'if (entry.id >= count || !queue[i].outstanding[entry.id]) return -EBADMSG;',
     'if (false) return -EBADMSG;', ('ring-id',)),
    ('ring-length', 'dsp_link.c', 'entry.size > expected.size', 'false', ('ring-length',)),
    ('ring-address', 'dsp_link.c', 'descriptors[entry.id].address != expected.address || ', '', ('ring-address',)),
    ('ring-rpmsg', 'dsp_link.c', 'length > entry.size - RPMSG_HEADER', 'false', ('ring-rpmsg',)),
    ('ring-changes', 'dsp_link.c', 'void *dsp_host_private_ring(unsigned i) { return private_ring[i]; }',
     'void *dsp_host_private_ring(unsigned i) { '
     'if (running && i == 0) memcpy(private_ring[0] + queue[0].ring_size, '
     '(const void *)(queue[0].wire + queue[0].ring_size), queue[0].count * queue[0].buffer_size); '
     'return private_ring[i]; }', ('ring-changes',)),
    ('late-stop', 'dsp_link.c', 'registered && !worker_resting()', 'false', ('late-stop', 'fence-timeout')),
    ('ids', 'dsp_link.c', 'dsp_host_rptun_release_ids(); return 0;', 'return 0;', ('late-stop',)),
    ('returns', 'dsp_link.c', 'if (running) returns_watch();', 'if (false) returns_watch();', ('rx-burst',)),
    ('kws-deadline', 'bth_kws.c', 'AUTH_MS = 1000', 'AUTH_MS = 2000', ('kws-late',)),
    ('kws-exact-size', 'bth_kws.c', '    if (size != PACKET || used != 4 || command != 1) {',
     '    if (used != 4 || command != 1) {', ('kws-short',)),
    ('kws-command', 'bth_kws.c', '    if (size != PACKET || used != 4 || command != 1) {',
     '    if (size != PACKET || used != 4) {', ('kws-unknown',)),
    ('kws-used', 'bth_kws.c', '    if (size != PACKET || used != 4 || command != 1) {',
     '    if (size != PACKET || command != 1) {', ('kws-bad-used',)),
    ('kws-status', 'bth_kws.c', '        if (status) queue_refusal(AUTH_STATUS, -EACCES);', '', ('kws-auth-status',)),
    ('kws-bind-bound', 'bth_kws.c', 'BIND_MS = 15000', 'BIND_MS = 30000', ('kws-no-bind',)),
    ('kws-open-bound', 'bth_kws.c', 'OPEN_MS = 5000', 'OPEN_MS = 7000', ('kws-timeout-open',)),
    ('kws-close-bound', 'bth_kws.c', 'CLOSE_MS = 1000', 'CLOSE_MS = 4000', ('kws-timeout-stop',)),
    ('kws-codec-config', 'smf.c', 'rate != 16000 || ', '', ('kws-bad-codec',)),
    ('kws-close-balance', 'bth_kws.c', '    bth_smf_codec_release();\n', '', ('kws-timeout-stop',)),
    ('kws-event-filter', 'bth_kws.c', 'value != 4 && value != 9', 'value != 4', ('kws-burst',)),
    ('kws-vad-bind', 'bth_kws.c', 'vad_bound && !bth_smf_bound()', '!bth_smf_bound()', ('kws-no-vad',)),
    ('kws-smf-bind', 'bth_kws.c', 'vad_bound && !bth_smf_bound()', 'vad_bound', ('kws-no-smf',)),
    ('kws-auth-send-time', 'bth_kws.c', '        late = boot_time_ms() - challenge.at >= AUTH_MS;\n',
     '', ('kws-late-send',)),
    ('kws-auth-send-error', 'bth_kws.c', '        if (sent && phase != REFUSED) return sent;\n', '', ('kws-auth-send',)),
    ('kws-smf-length', 'smf.c', 'if (length != size || size > RPMSG_PAYLOAD || data[1] >> 4 != PEER',
     'if (size > RPMSG_PAYLOAD || data[1] >> 4 != PEER', ('kws-bad-length',)),
    ('kws-route', 'smf.c', '|| data[1] >> 4 != PEER || data[3] >> 4 != AP)\n',
     '|| data[3] >> 4 != AP)\n', ('kws-bad-event-route',)),
    ('kws-codec-device', 'smf.c', '    if (id != CODEC2) return -EINVAL;\n', '', ('kws-bad-device',)),
    ('kws-codec-action', 'smf.c', ' || action > 1) return -EBADMSG;', ') return -EBADMSG;', ('kws-bad-action',)),
    ('kws-codec-duplicate', 'smf.c', 'if (codec_running || codec_error) return -EBADMSG;',
     'if (codec_error) return -EBADMSG;', ('kws-duplicate-device',)),
    ('kws-reply-counter', 'smf.c', 'data[4] == r->counter && ', '', ('kws-stale-reply',)),
    ('kws-notify-family', 'smf.c', '|| data[6] != VAD_EVENT ||', '||', ('kws-bad-event',)),
    ('kws-auth-queue', 'bth_kws.c', 'auth_count == CHALLENGES', 'auth_count > CHALLENGES', ('kws-auth-full',)),
    ('kws-fault-fence', 'bth_kws.c', '        if (fault) return fault;\n', '', ('kws-link-fault',)),
    ('kws-control-queue', 'smf.c', '    if (count == RX_COUNT) result = -EOVERFLOW;',
     '    if (count > RX_COUNT) result = -EOVERFLOW;', ('kws-control-full',)),
    ('kws-event-count-limit', 'bth_kws.c', 'if (index == EVENT_VALUES)', 'if (index > EVENT_VALUES)', ('kws-event-full',)),
    ('kws-send-lock', 'bth_kws.c', '    return bth_host_kws_send(channel, data, size);',
     '    unsigned flags = dsp_lock();\n    int result = bth_host_kws_send(channel, data, size);\n'
     '    dsp_unlock(flags);\n    return result;', ('kws-ok',)),
    ('kws-codec-lock', 'smf.c', '    codec_error = audio_codec2_start(rate, bits, channels, map);',
     '    unsigned flags = dsp_lock();\n    codec_error = audio_codec2_start(rate, bits, channels, map);\n'
     '    dsp_unlock(flags);', ('kws-ok',)),
    ('stop-ended-before-off', 'bth.c', '    power_off();\n    board_bth_stop_ended(true);',
     '    board_bth_stop_ended(true);\n    power_off();', ('ok',)),
    ('stop-ended-unverified', 'bth.c', '        board_bth_stop_ended(false);\n', '', ('stuck-reset',)),
    ('stop-ended-twice', 'bth.c', '    board_bth_stop_ended(true);\n',
     '    board_bth_stop_ended(true);\n    board_bth_stop_ended(true);\n', ('ok',)),
    ('kws-refusal-stops-core', 'bth_kws.c', '    return bth_kws_disarm();',
     '    bth_kws_disarm();\n    return error;', tuple(case for case in REFUSALS if case not in KWS_FAULTS)),
    ('kws-disarm-fault', 'bth_kws.c', '    return bth_kws_disarm();',
     '    bth_kws_disarm();\n    return 0;', ('kws-disarm-timeout', 'kws-disarm-send')),
    ('kws-add-refused', 'smf.c', '                return stream.result;', '                return 0;', ('kws-add-refused',)),
    ('kws-add-reply-size', 'smf.c', '        if (size != (command == ADD + 1 ? ADD_BYTES : REMOVE_BYTES)) return -EBADMSG;\n',
     '', ('kws-bad-add-reply-size',)),
    ('kws-stream-ended', 'smf.c', 'return ended ? -EPIPE : 0;', 'return 0;', ('kws-stream-ended',)),
    ('kws-notify-stream', 'smf.c', 'data[5] != SMF_VAD || ', '', ('kws-bad-event-stream',)),
    ('kws-notify-size', 'smf.c', ' || get16(data + body + 2) != 4)', ')', ('kws-bad-event-size',)),
    ('kws-late-media', 'bth_kws.c', '    if (done && channel == MEDIA) return 0;\n', '', ('kws-late-packets',)),
    ('kws-late-vad', 'bth_kws.c', '    if (late && (channel == VAD || done)) bth_kws_late();',
     '    if (done && channel == MEDIA) bth_kws_late();', ('kws-late-packets',)),
    ('kws-late-challenge', 'bth_kws.c', '    if (done && channel == MEDIA) return 0;', '    if (done) return 0;', ('kws-late-challenge',)),
    ('kws-late-challenge-error', 'bth_kws.c', 'if (sent && phase != REFUSED) return sent;',
     'if (sent) return sent;', ('kws-late-challenge-send',)),
    ('kws-log-limit-smf', 'smf.c', 'bool show = *logged < MAX_LOGGED;', 'bool show = true;', ('kws-protocol-logs',)),
    ('kws-log-limit-vad', 'bth_kws.c', 'if (vad_logged < MAX_LOGGED)', 'if (true)', ('kws-protocol-logs',)),
)


def phone_mutations(scratch):
    trial = HERE.parent / 'glasses/trial.py'
    test = trial.with_name('test_trial.py')
    run = """
import runpy, sys, types
from pathlib import Path
source, trial, test, mode = sys.argv[1:]
sys.path.insert(0, str(Path(trial).parent))
module = types.ModuleType('trial')
module.__file__ = trial
sys.modules['trial'] = module
exec(compile(Path(source).read_text(), trial, 'exec'), module.__dict__)
sys.argv = [test, mode]
runpy.run_path(test, run_name='__main__')
"""
    source = trial.read_text()
    cases = (
        ('current', "result['current'] = cost(rows)", "result['current'] = {}", '--bth-only'),
        ('refusal', "None if status['state'] == 'not-built' else False", "True", '--bth-only'),
        ('rollback-budget', 'min(time.monotonic() + D5_BUDGET, self.ends - TAIL)', 'time.monotonic() + D5_BUDGET', '--bth-only'),
        ('CRC', "status.get('crc') == status.get('end_crc')", 'True', '--bth-only'),
        ('kws-budget', 'min(time.monotonic() + D5_KWS_BUDGET, self.ends - TAIL)',
         'time.monotonic() + D5_KWS_BUDGET', '--kws-only'),
        ('kws-phrase-count', "result['phrase'].get(8, 0)) >= 3", "result['phrase'].get(8, 0)) >= 2", '--kws-only'),
        ('kws-background', "for phase in ('talk', 'quiet'))", "for phase in ('quiet',))", '--kws-only'),
        ('kws-refusal-skips', "ok=None, report=status, skipped=status.get('reason') or 'arm refused'",
         "ok=False, report=status, skipped=status.get('reason') or 'arm refused'", '--kws-only'),
    )
    for case, old, new, mode in cases:
        assert source.count(old) == 1
        file = scratch / 'trial.py'
        file.write_text(source.replace(old, new))
        try:
            result = subprocess.run([sys.executable, '-B', '-c', run, file, trial, test, mode],
                                    capture_output=True, text=True, timeout=4)
        except subprocess.TimeoutExpired:
            assert case == 'rollback-budget', case
        else:
            assert case != 'rollback-budget' and result.returncode != 0 and (
                'AssertionError' in result.stderr or 'KeyError' in result.stderr), (case, result)
        print(f'PASS: phone mutation {case} rejected', flush=True)
    return len(cases)


def mutations():
    scratch = WORK / 'mutation'
    scratch.mkdir(exist_ok=True)
    for name, filename, old, new, cases in MUTATIONS:
        for source in (*SOURCES, 'dsp_link.c', 'smf.c'):
            shutil.copyfile(BSP / source, scratch / source)
        path = scratch / filename
        code = path.read_text()
        assert code.count(old) == 1, (name, old)
        path.write_text(code.replace(old, new))
        binary = scratch / 'peer'
        compile_peer(binary, scratch, ('-fsanitize=address', '-Wno-unused-function', '-Wno-unused-variable'))
        for case in cases:
            try:
                check(binary, case)
            except (AssertionError, subprocess.CalledProcessError):
                print(f'PASS: mutation {name} rejected by {case}', flush=True)
            else:
                raise AssertionError(f'mutation {name} survived {case}')
    source = (BSP / 'bth_endpoints.c').read_text()
    try:
        endpoint_names(source.replace('NECK_MONITOR_RPMSG_EPT_NAME', 'unlisted-endpoint'))
    except AssertionError:
        print('PASS: endpoint-name mutation rejected')
    else:
        raise AssertionError('endpoint-name mutation survived')
    return sum(len(row[-1]) for row in MUTATIONS) + 1 + phone_mutations(scratch)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutations', action='store_true')
    args = parser.parse_args()
    WORK.mkdir(parents=True, exist_ok=True)
    references()
    endpoint_names((BSP / 'bth_endpoints.c').read_text())
    print('PASS: five literal endpoint names', flush=True)
    binary = WORK / 'peer'
    compile_peer(binary)
    logs = []
    for case in CASES:
        summary, count = check(binary, case)
        print(summary, flush=True)
        logs.append(count)
    asan = WORK / 'peer-asan'
    compile_peer(asan, extra=('-g', '-fsanitize=address', '-fno-omit-frame-pointer'))
    for case in (*RINGS, *KWS):
        print('ASan ' + check(asan, case)[0], flush=True)
    hooks = WORK / 'peer-hooks'
    compile_peer(hooks, extra=('-DBOOT_TEST_HOOKS=1',))
    print(check(hooks, 'hook-override', 'hook-false')[0], flush=True)
    # D5_EMULATOR_WAITING: with test hooks it refuses although the board says yes; without them it changes nothing.
    switch = ('-UD5_EMULATOR_READY', '-DD5_EMULATOR_WAITING=1')
    waiting = WORK / 'peer-waiting'
    compile_peer(waiting, extra=('-DBOOT_TEST_HOOKS=1', *switch))
    print(check(waiting, 'waiting-override', 'ok')[0], flush=True)
    inert = WORK / 'peer-waiting-inert'
    compile_peer(inert, extra=switch)
    print(check(inert, 'ok')[0], flush=True)
    proofs = mutations() if args.mutations else 0
    print(f'PASS: {len(CASES) + 3} BTH cases, {len(RINGS) + len(KWS)} under ASan, '
          f'{proofs} mutation proofs, largest log {max(logs)} bytes')


if __name__ == '__main__':
    main()
