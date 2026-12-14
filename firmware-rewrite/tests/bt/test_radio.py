#!/usr/bin/env python3
"""bsp/bt_radio.py: takes the radio program from a package in each form and refuses everything else.

  test_radio.py [PACKAGE]       with the owner's stock package also the real thing; without it only the refusals"""

from pathlib import Path
import sys
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'bsp'))
import bt_radio

PACKAGE = Path(sys.argv.pop(1)) if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else None


class Radio(unittest.TestCase):
    def setUp(self):
        self.folder = Path(self.enterContext(tempfile.TemporaryDirectory())) if hasattr(self, 'enterContext') else None
        if self.folder is None:
            holder = tempfile.TemporaryDirectory()
            self.addCleanup(holder.cleanup)
            self.folder = Path(holder.name)

    def refused(self, package, words):
        with self.assertRaisesRegex(bt_radio.RadioError, words):
            bt_radio.extract(package)

    def test_refusals(self):
        self.refused(self.folder, 'no such package')
        ap = self.folder / 'nuttx_ap.bin'
        ap.write_bytes(bytes(1000))
        self.refused(ap, 'is not the stock')
        ap.write_bytes(bytes(bt_radio.AP_SIZE))
        self.refused(self.folder, 'no 1.0.4.12 radio program')
        with zipfile.ZipFile(self.folder / 'none.zip', 'w') as archive:
            archive.writestr('other.bin', b'x')
        self.refused(self.folder / 'none.zip', '0 files')
        with zipfile.ZipFile(self.folder / 'small.zip', 'w') as archive:
            archive.writestr('a/nuttx_ap.bin', b'x')
        self.refused(self.folder / 'small.zip', 'has 1 bytes')
        with zipfile.ZipFile(self.folder / 'two.zip', 'w') as archive:
            archive.writestr('a/nuttx_ap.bin', b'x')
            archive.writestr('b/nuttx_ap.bin', b'x')
        self.refused(self.folder / 'two.zip', '2 files')

    @unittest.skipUnless(PACKAGE, 'no stock package given')
    def test_package(self):
        program = bt_radio.extract(PACKAGE)
        self.assertEqual(len(program), bt_radio.SIZE)
        ap = bytearray(bt_radio.read_ap(PACKAGE))
        with zipfile.ZipFile(self.folder / 'ota.zip', 'w', zipfile.ZIP_DEFLATED) as archive:
            archive.writestr('package/nuttx_ap.bin', bytes(ap))
        self.assertEqual(bt_radio.extract(self.folder / 'ota.zip'), program)
        ap[100] ^= 1                            # a patched AP still holds the program
        (self.folder / 'nuttx_ap.bin').write_bytes(ap)
        self.assertEqual(bt_radio.extract(self.folder), program)
        ap[bt_radio.OFFSET + 1000] ^= 1         # a patched program is refused
        (self.folder / 'nuttx_ap.bin').write_bytes(ap)
        self.refused(self.folder, 'no 1.0.4.12 radio program')
        out = bt_radio.write(PACKAGE, self.folder / 'new/bt_radio.bin')
        self.assertEqual(out.read_bytes(), program)


if __name__ == '__main__':
    unittest.main()
