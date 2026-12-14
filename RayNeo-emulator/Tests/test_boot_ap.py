import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import shutil
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / 'scripts' / 'boot-ap.py'
placements = runpy.run_path(str(SCRIPT))['placements']


class BootAPTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='RayNeo AP ')
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        base = 0x30190000
        # Freestanding Thumb program: load UART0 address, enable UART/TX,
        # write 'A' to DR, then loop. This is not a vendor firmware fixture.
        image = bytearray(256)
        struct.pack_into('<4I', image, 0, 0xffffffff, 0x50000, 0, base + 128)
        image[16:20] = bytes.fromhex('14480047')
        image[20:34] = bytes.fromhex('034a044b136341201060fee700bf')
        struct.pack_into('<II', image, 36, 0x4000b000, 0x101)
        struct.pack_into('<II', image, 100, 0x10190015, 0x20300000)
        info = b'\nCHIP=best1700\n\x00'
        image[128:128+len(info)] = info
        struct.pack_into('<II', image, 248, 0xbe57341d, base)
        self.rows = []
        self.payload('nuttx_ap.bin', image, 1, '0')

    def payload(self, name, data, mode, address):
        (self.folder / name).write_bytes(data)
        self.rows.append(dict(Name=name, Size=len(data), Md5=hashlib.md5(data).hexdigest(),
                              BurnMode=mode, BurnAddr=address))
        (self.folder / 'OtaFileInfo.json').write_text(json.dumps(self.rows))

    def test_duplicate_deployment_addresses(self):
        self.payload('smf.json', b'{}', 2, '0x30fd0000,0x282fb000')
        segments, pc, sp = placements(self.folder)
        self.assertEqual([start for start, _, _ in segments], [0x282fb000, 0x30190000, 0x30fd0000])
        self.assertEqual((pc, sp), (0x10190010, 0x20300000))

    def test_reject_overlap(self):
        self.payload('smf.json', b'{}', 2, '0x30190080')
        with self.assertRaisesRegex(ValueError, 'overlapping'):
            placements(self.folder)

    def test_reject_damaged_ap(self):
        (self.folder / 'nuttx_ap.bin').write_bytes(bytes(256))
        with self.assertRaisesRegex(ValueError, 'digest mismatch'):
            placements(self.folder)

    def test_real_cpu_to_uart(self):
        run = self.folder / 'run with spaces'
        subprocess.run([sys.executable, str(SCRIPT), str(self.folder), '--output', str(run),
                        '--milliseconds', '1'], check=True)
        self.assertEqual((run / 'uart0.log').read_bytes(), b'A')
        report = json.loads((run / 'result.json').read_text())
        self.assertGreater(report['instructions'], 0)
        self.assertEqual(report['pc'], '0x1019001e')
        self.assertEqual(report['checkpoints'], [])

    def test_board_memory_timer_and_stereo_scanout(self):
        run = self.folder / 'board'
        subprocess.run([sys.executable, str(SCRIPT), str(self.folder), '--output', str(run),
                        '--milliseconds', '1'], check=True, capture_output=True)
        script = (run / 'boot.resc').read_text().split('cpu SP', 1)[0]
        script += '''
sysbus WriteDoubleWord 0x23003a48 0x4a094b08
sysbus WriteDoubleWord 0x40190004 0x4000
sysbus WriteByte 0x40190008 0x12
sysbus WriteByte 0x40190008 0x34
sysbus WriteDoubleWord 0x40190000 6
sysbus WriteDoubleWord 0x40190000 0x00800032
sysbus WriteByte 0x40190008 0x56
sysbus WriteByte 0x40190008 0x78
python "b=monitor.Machine.SystemBus; print('TEST values: %08x %08x' % (b.ReadDoubleWord(0x03003a48), b.ReadDoubleWord(0x30008000)))"
python "ots=monitor.Machine['sysbus.i2c0.ots']; ids=ots.Read(2); print('Callisto ID: %02x %02x' % (ids[0], ids[1]))"
panelPins WriteDoubleWord 4 0x810000
display WriteDoubleWord 0x284 2
display WriteDoubleWord 0x288 0x002a0000
display WriteDoubleWord 0x28c 0x65006500
display WriteDoubleWord 0x280 0x373
sysbus WriteByte 0x18000000 0xab
display WriteDoubleWord 0xf4 0x18000000
display WriteDoubleWord 0xfc 302
display WriteDoubleWord 0x104 0x1005a
display WriteDoubleWord 0x224 1
python "import System; d = System.Environment.GetEnvironmentVariable('RAYNEO_RUN'); System.IO.File.Copy(System.IO.Path.Combine(d, 'frame.pgm'), System.IO.Path.Combine(d, 'window.pgm'), True)"
display WriteDoubleWord 0x104 0x118005a
display WriteDoubleWord 0x224 1
slowTimer1 WriteDoubleWord 8 0x23
slowTimer1 WriteDoubleWord 0 15
slowTimer1 WriteDoubleWord 8 0xa3
cpu SP 0x20300000
cpu PC 0x10190011
emulation RunFor "0.002"
python "print('TIMER expired: %d %d' % (b.ReadDoubleWord(0x40083024), b.ReadDoubleWord(0x40083034)))"
'''
        (run / 'verify.resc').write_text(script)
        root = SCRIPT.parents[1]
        app = Path('Renode.app/Contents/MacOS/renode')
        exe = os.environ.get('RENODE') or shutil.which('renode') or next(
            str(p) for p in [root / '.local/renode' / app, Path('/Applications') / app] if p.is_file())
        proc = subprocess.run([exe, '--disable-gui', '--console', '--plain', '-e', 'include @verify.resc; quit'],
                              cwd=run, env=dict(os.environ, RAYNEO_RUN=str(run)), stdin=subprocess.DEVNULL,
                              capture_output=True, text=True, timeout=40)
        self.assertIn('TEST values: 4a094b08 78563412', proc.stdout, proc.stderr)
        self.assertIn('TIMER expired: 0 1', proc.stdout, proc.stderr)
        self.assertIn('Callisto ID: 58 5b', proc.stdout, proc.stderr)
        # A row window is the firmware's screen: the frame holds only its rows.
        magic, size, depth, frame = (run / 'window.pgm').read_bytes().split(b'\n', 3)
        self.assertEqual((magic, size, depth, len(frame)), (b'P5', b'1080 1', b'255', 1080))
        for eye in (0, 540):
            self.assertEqual(frame[eye:eye+2], b'\xaa\xbb')
        # A full-panel transfer (boot screens) shows all 280 rows again.
        magic, size, depth, frame = (run / 'frame.pgm').read_bytes().split(b'\n', 3)
        self.assertEqual((size, len(frame)), (b'1080 280', 1080 * 280))
        for eye in (0, 540):
            self.assertEqual(frame[eye:eye+2], b'\xaa\xbb')
            self.assertEqual(frame[1080 + eye:1080 + eye+2], b'\0\0')


if __name__ == '__main__':
    unittest.main()
