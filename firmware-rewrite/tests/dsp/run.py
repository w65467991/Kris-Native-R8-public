"""Compile the BSP against a host HiFi4 peer and check the ladder and on-demand capture."""
import argparse
import ctypes
from contextlib import nullcontext
import hashlib
from pathlib import Path
import os
import random
import shutil
import re
import struct
import sys
import subprocess
import tempfile
import zlib


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BSP = ROOT / 'bsp'


def compare(paths, dsp):
    raw = [(path / 'sim-image/nuttx_ap.bin').read_bytes() for path in paths]
    assert all((b'\nDSP=1\n' in data) == dsp for data in raw), paths
    assert raw[0] == raw[1], paths
    print(f'PASS: {"DSP reproducibility" if dsp else "default byte identity"}, '
          f'{len(raw[0]):,} bytes, SHA-256 {hashlib.sha256(raw[0]).hexdigest()}')


def peer_auth(key, nonce):
    """Independent arithmetic for the fake DSP's challenge verification."""
    word = 2 ** 32
    encrypted = bytearray()
    for left, right in struct.iter_unpack('<II', key):
        for iteration in range(1, 33):
            step = iteration * 0x9e3679b9 % word
            left = (left + ((right * 16 + 0x6b0be26b) % word ^ (right + step) % word ^ (right // 32 + 0xf038c8df))) % word
            right = (right + ((left * 16 + 0xc3ce894e) % word ^ (left + step) % word ^ (left // 32 + 0x9a6a7c38))) % word
        encrypted.extend(struct.pack('<II', left, right))
    return (b'htua' + struct.pack('<I', nonce ^ 0x63728456) + bytes(32) +
            bytes.fromhex('6f5e4d23bc1a') + encrypted + bytes(2))


def decode_fixture(path, library):
    """Decode every packet from the same phone fixture with a local libopus."""
    opus = ctypes.CDLL(str(library))
    opus.opus_decoder_create.argtypes = [ctypes.c_int32, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
    opus.opus_decoder_create.restype = ctypes.c_void_p
    opus.opus_decode.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int32,
                                 ctypes.POINTER(ctypes.c_int16), ctypes.c_int, ctypes.c_int]
    opus.opus_decoder_destroy.argtypes = [ctypes.c_void_p]
    error = ctypes.c_int()
    decoder = opus.opus_decoder_create(16000, 2, ctypes.byref(error))
    assert decoder and not error.value
    messages, at, count = path.read_bytes(), 0, 0
    pcm = (ctypes.c_int16 * 640)()
    try:
        while at < len(messages):
            size, = struct.unpack_from('<H', messages, at)
            start = at + 2
            message = messages[start:start + size]
            assert message[:7] == bytes.fromhex('0801103b22f001')
            assert opus.opus_decode(decoder, message[7:247], 240, pcm, 320, 0) == 320
            at, count = start + size, count + 1
    finally:
        opus.opus_decoder_destroy(decoder)
    print(f'PASS: libopus decoded {count} stereo packets, 320 samples per channel each')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compare', type=Path, nargs=2, metavar=('BEFORE', 'AFTER'))
    parser.add_argument('--reproducible', type=Path, nargs=2, metavar=('FIRST', 'SECOND'))
    parser.add_argument('--libopus', type=Path, help='also decode the phone fixture with a local libopus library')
    parser.add_argument('--trial', action='store_true', help='run the D1-T steps, store traces and mutations')
    parser.add_argument('--scratch', type=Path, help='keep the test tools and fixtures in this directory')
    args = parser.parse_args()
    if args.scratch or args.trial:
        scratch = (args.scratch or ROOT / 'build/d1t-host').resolve()
        scratch.mkdir(exist_ok=True)
        directory = nullcontext(scratch)
    else:
        directory = tempfile.TemporaryDirectory(prefix='r8-dsp-', dir=ROOT / 'build')
    with directory as folder:
        work = Path(folder)
        # Synthetic fixtures with the installed-format header and a nontrivial
        # tail in the copy window. The suite does not need the stock package.
        image = bytearray(b'\xa5' * 0x400000)
        struct.pack_into('<13I', image, 0, 0xbe57ec1c, 0x00050000, 0, 0, 0x1bc00460, 0x880000,
                         0x900000, 0x20880000, 0x20900000, 0, 0, 0x1bc00000, 0x1c000000)
        script = b'{"m55c0":{},"hifi4":{}}'
        (work / 'image').write_bytes(image)
        (work / 'script').write_bytes(script)
        key = random.Random(0x12).randbytes(128)
        (work / 'licence').write_bytes(key)
        (work / 'answers').write_bytes(b''.join(peer_auth(key, 0x85d7ca61 ^ n) for n in range(16)))
        (work / 'dsp_identity.h').write_text(
            f'#define DSP_IMAGE_FILE_SIZE {0x164ea0}u\n'
            f'#define DSP_IMAGE_FILE_CRC {zlib.crc32(image[4:0x164ea0])}u\n'
            f'#define DSP_SCRIPT_FILE_SIZE {len(script)}u\n'
            f'#define DSP_SCRIPT_FILE_CRC {zlib.crc32(script)}u\n'
            '#define DSP_WAKEUP_SIZE 287560u\n#define DSP_UP_SIZE 504388u\n')
        command = [os.environ.get('CC', 'clang'), '-std=c99', '-Wall', '-Wextra', '-Werror',
                   '-O2', '-DDSP_HOST=1', '-DBSP_DSP=1', '-I', str(work), '-I', str(BSP)]
        sources = ('dsp.c', 'dsp_link.c', 'smf.c', 'audio_dsp.c', 'dsp_licence.c', 'audio_stream.c')
        subprocess.run([*command, '-w', '-DBSP_HOST', '-c', BSP / 'audio_opus.c', '-o', work / 'opus.o'], check=True)
        fixture = work / 'dsp.messages'
        def peer(case, binary='peer'):
            return subprocess.check_output([work / binary, case, *(work / name for name in ('image', 'script', 'licence', 'answers')),
                                            fixture], text=True, timeout=10)
        if args.trial:
            from trial_checks import run_trial_checks
            run_trial_checks(work, command, sources, peer)
            return
        subprocess.run([*command, HERE / 'peer.c', *(BSP / p for p in sources), work / 'opus.o',
                        '-lm', '-o', work / 'peer'], check=True)
        subprocess.run([*command, '-DBSP_BTH=1', HERE / 'peer.c', *(BSP / p for p in sources), work / 'opus.o',
                        '-lm', '-o', work / 'peer-bth'], check=True)
        bth_capture = 'PASS: BTH capture query follows DSP, idle hold and Alone'
        assert bth_capture in peer('ok', 'peer-bth')
        print(bth_capture)
        expectations = {
            'ok': (None, 'ok'), 'fallback-geometry': (None, 'ok'),
            'map': (1, 'layout'), 'image': (2, 'image'), 'copy': (3, 'readback'), 'copy-tail': (3, 'readback'),
            'power': (4, 'busy'), 'script': (5, 'script'), 'no-resource': (6, 'timeout'),
            'bad-da': (6, 'layout'), 'no-virtio': (7, 'error'), 'no-name': (8, 'timeout'),
            'no-ready': (9, 'timeout'), 'no-message': (None, 'ok'),      # rung 10 is an observation: logged as none, the ladder goes on
            'bad-message': (10, 'layout'), 'watchdog': (6, 'watchdog'),
            'pattern': (12, 'readback'),
            'no-samples': (12, 'timeout'),
            'reset-low': (None, 'ok'),          # a reset register that reads back reset_n: the stop is verified by what release saw
            'dram-fifo': (None, 'ok'),          # the recorder FIFO in the DSP's local RAM, off every link region: taken, sound comes through it
            # the re-review of f3a90e7: after the ladder, a link of their own with the defect in it
            'rx-burst': (None, 'ok'), 'peer-depth': (None, 'ok'), 'ap-index': (None, 'ok'), 'link-restart': (None, 'ok'),
            'tx-race': (None, 'ok'),
        }
        capture_cases = {
            'stage': (0, 'readback'), 'no-source': (11, 'timeout'), 'unknown': (11, 'unsupported'),
            'no-codec': (12, 'timeout'), 'codec-error': (12, 'readback'),
            'no-challenge': (13, 'timeout'), 'set-send': (13, 'error'), 'no-status': (13, 'timeout'), 'refused': (13, 'refused'),
            'no-recorder': (14, 'timeout'), 'no-pool': (14, 'timeout'), 'bad-fifo-address': (14, 'layout'),
            **{f'fifo-{case}': (14, 'layout') for case in ('ring', 'ring-psram', 'ics', 'outside', 'control', 'unaligned', 'small')},
            'no-first-frame': (15, 'timeout'), 'bad-head': (15, 'layout'), 'headed-packet': (15, 'layout'),
            'overrun': (15, 'overrun'), 'gap': (16, 'readback'), 'stall': (16, 'timeout'),
            'no-first-stop': (17, 'timeout'), 'no-second-start': (18, 'timeout'),
            'no-second-frames': (18, 'timeout'), 'second-stall': (19, 'timeout'), 'no-second-stop': (20, 'timeout'),
        }
        largest = ladder_bytes = 0
        for case in (*expectations, *capture_cases):
            failure, reason = expectations.get(case, (None, 'ok'))
            out = peer(case)
            largest = max(largest, len(out))
            ladder = out.split('D3 service ', 1)
            footprint = len(ladder[0]) + len(ladder[1].splitlines()[0]) + len('D3 service \n')
            ladder_bytes = max(ladder_bytes, footprint)
            rows = {int(step): (result, int(ms)) for step, result, ms in
                    re.findall(r'^D1 rung=(\d+) result=(\w+) errno=-?\d+ ms=(\d+)$', out, re.M)}
            expected_steps = list(range(1, 4 if case == 'stage' else 13 if failure is None else failure + 1))
            if 11 not in expected_steps:
                expected_steps.append(11)
            assert list(rows) == expected_steps, (case, out)
            step = failure or 12
            quiet = {10: 'none'} if case == 'no-message' else {}
            assert all(result == quiet.get(rung, reason if rung == step else 'ok')
                       for rung, (result, _) in rows.items()), (case, out)
            expected_ms = {6: 10010, 8: 1000, 9: 1000, 10: 1000}
            if case.startswith('no-') and step in expected_ms:
                assert rows[step][1] - rows[step - 1][1] == expected_ms[step], (case, out)
            assert 'D1 fallback guards=' in out, (case, out)
            assert 'samples=160' in out if case != 'no-samples' else 'samples=0' in out
            if failure is None and case != 'stage':
                # the peer's unasked first message; 'no-message' is the DSP that waits to be spoken to
                assert ('kind=private type=000 len=5 hex=0000d0c123' in out) == (case != 'no-message'), out
                assert ('kind=media type=0f3 len=8 hex=f340081001020100' in out) == (case != 'no-message'), out
            d2 = {int(n): (result, int(ms)) for n, result, ms in
                  re.findall(r'^D2 rung=(\d+) result=(\w+) errno=-?\d+ ms=(\d+)$', out, re.M)}
            if case in ('pattern', 'no-samples'):
                assert d2[22][0] == reason, (case, out)
            if case == 'ok':
                ok_rungs = {n: result for n, (result, _) in d2.items()}
            if case in ('rx-burst', 'peer-depth', 'ap-index', 'link-restart', 'tx-race'):
                assert out.splitlines()[-1].startswith('PASS: '), (case, out)
                print(out.splitlines()[-1])
            if case == 'dram-fifo':
                assert 'D3 fifo refused' not in out and 'PASS: dram-fifo reply 20aa0000 accepted, ' in out, out
                assert {n: result for n, (result, _) in d2.items()} == ok_rungs and ok_rungs[14] == 'ok', out
            if case.startswith('fifo-') or case == 'bad-fifo-address':
                # Finding 8: refused by the window check, logged with its address, before the AP wrote a byte there
                assert re.search(r'^D3 fifo refused at=[0-9a-f]{8} size=\d+$', out, re.M), (case, out)
                assert case == 'bad-fifo-address' or f'PASS: {case} reply ' in out, (case, out)
            if case in capture_cases:
                n, problem = capture_cases[case]
                assert d2[n][0] == problem, (case, out)
                assert list(d2) == ([0, 22] if n == 0 else [0, *range(11, n + 1), *range(max(20, n + 1), 23)]), (case, out)
                assert d2[22][0] == 'ok' and (n == 0 or d2[21][0] == 'ok'), (case, out)
                print(f'{case}: D2 rung {n} {problem} at {d2[n][1]} ms')
            else:
                print(f'{case}: D1 rung {step} {reason} at {rows[step][1]} ms')
            if case in ('ok', 'fallback-geometry'):
                assert 'a0=8 n0=8 id0=00000002 a1=16 n1=8 id1=00000003' in out if case == 'ok' else 'fallback=3f' in out
                assert list(d2) == [0, *range(11, 23)] and all(result == 'ok' for result, _ in d2.values()), out
                assert out.count('D2 licence get=64 set=176') == 4 and out.count('D2 first frame') == 1, out
                assert len(re.findall(r'^D2 frames .*gaps=0 ts_gaps=0 fifo_high=1$', out, re.M)) == 2, out
                if case == 'ok':
                    print('\n'.join(line for line in out.splitlines() if line.startswith(('D2 frames', 'D3 frames', 'D3 levels', 'D3 rung=', 'service:'))))
            assert b'htua'.hex() not in out and key.hex() not in out and '1abc234d5e6f' not in out, case
            assert largest < 16376, case
        faults = ('watchdog', 'link', 'stall', 'licence', 'pcm-stall')
        for fault in faults:
            out = peer('service-' + fault)
            print(next(line for line in out.splitlines() if line.startswith('service:')))
        # Finding 7: a stop that cannot be verified leaves no sound in this run, with its reason logged.
        for case, reason in (('no-stop-ack', 'axi-idle'), ('no-iomux-stop', 'iomux-semaphore'),
                             ('no-stop-readback', 'stop-readback'), ('reset-stuck', 'stop-readback')):
            out = peer(case)
            assert re.search(rf'^D3 stop reason={reason} errno=-\d+ codec=blocked ', out, re.M), (case, out)
            assert re.search(r'^D1 fallback guards=0 alone=-\d+ samples=0$', out, re.M), (case, out)
            print(out.splitlines()[-1])
        for case in ('slices', 'late-stop'):
            print(peer(case).splitlines()[-1])
        # Findings 3, 4 and 8 again under AddressSanitizer: every defect the peer writes ends in a clean stop, and late
        # work at stop touches nothing freed.
        asan = [*command, '-g', '-fsanitize=address', '-fno-omit-frame-pointer']
        subprocess.run([*asan, '-w', '-DBSP_HOST', '-c', BSP / 'audio_opus.c', '-o', work / 'opus-asan.o'], check=True)
        subprocess.run([*asan, HERE / 'peer.c', *(BSP / p for p in sources), work / 'opus-asan.o',
                        '-lm', '-o', work / 'peer-asan'], check=True)
        for case in ('ring-id', 'ring-address', 'ring-length', 'ring-rpmsg', 'late-stop', 'rx-burst', 'peer-depth', 'ap-index', 'link-restart', 'tx-race'):
            print(peer(case, 'peer-asan').splitlines()[-1] + ' (ASan)')
        fifo = ('fifo-ring', 'fifo-ring-psram', 'fifo-ics', 'fifo-outside', 'fifo-control', 'fifo-unaligned', 'fifo-small')
        for case in fifo:
            out = peer(case, 'peer-asan')
            assert 'D2 rung=14 result=layout' in out and 'D3 fifo refused at=' in out and f'PASS: {case} reply ' in out, case
        print(f'PASS: {len(fifo)} refused FIFO replies, nothing written to them (ASan)')
        assert 'D1 rung=12 result=ok' in peer('ring-changes', 'peer-asan')
        print('PASS: OpenAMP-facing snapshot survived peer changes after validation (ASan)')
        print(f'D1 + D2 + D3 ladder maximum {ladder_bytes} bytes, {16376 - ladder_bytes} bytes left')
        print(f'PASS: {len(expectations) + len(capture_cases)} ladder and {len(faults)} runtime fault cases, largest log {largest} bytes')
        sys.path.insert(0, str(HERE.parent / 'audio'))
        from run import APP_FILES
        if shutil.which('swiftc') and all(f.exists() for f in APP_FILES):
            audio = HERE.parent / 'audio'
            (work / 'main.swift').write_bytes((audio / 'app.swift').read_bytes())
            subprocess.run(['swiftc', '-O', '-suppress-warnings', '-module-cache-path', work / 'swift-cache',
                            '-o', work / 'app', work / 'main.swift',
                            audio / 'app_rest.swift', *APP_FILES], check=True)
            subprocess.run([work / 'app', work, 'dsp'], check=True)
        else:
            print('app.swift: NOT RUN, needs swiftc and the app sources')
        if args.libopus:
            decode_fixture(fixture, args.libopus)
        subprocess.run([*command, '-DBSP_HOST', '-DBSP_TEST', '-Wno-missing-field-initializers',
                        HERE.parent / 'audio/test_sound.c', '-lm', '-o', work / 'codec'], check=True)
        subprocess.run([work / 'codec'], check=True)
    if args.compare:
        compare(args.compare, dsp=False)
    if args.reproducible:
        compare(args.reproducible, dsp=True)


if __name__ == '__main__':
    main()
