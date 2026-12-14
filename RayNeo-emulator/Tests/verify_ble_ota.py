"""Install a guest-verified BLE upload and reboot from the resulting NOR."""

import argparse
import filecmp
import hashlib
import json
from pathlib import Path
import subprocess
import sys


EMU = Path(__file__).resolve().parents[1]
BOOT = EMU / 'scripts/boot-ap.py'
AP_OFFSET = 0x190000
AP_END = AP_OFFSET + 20352 * 512


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('transfer', type=Path, help='capture produced by --lab-ble --ota-offer --snapshot')
    parser.add_argument('target', type=Path, help='target firmware directory')
    parser.add_argument('--stock-layout', type=Path, required=True)
    parser.add_argument('--installer', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()

    result = json.loads((args.transfer / 'result.json').read_text(encoding='utf-8'))
    events = result['phone_events']
    if not any(event['event'] == 'rnlink_authenticated' for event in events):
        raise ValueError('no RNLink authentication in the BLE capture')
    requested = [event for event in events if event['event'] == 'ota_install_requested']
    if len(requested) != 1 or 'LAB-OTA: BLE image staged, MD5 verified' not in (args.transfer / 'uart0.log').read_text():
        raise ValueError('AP did not validate and request installation')
    flash = args.transfer / 'flash-state'
    upload = flash / 'ble-ap.bin'
    expected = (args.target / 'nuttx_ap.bin').read_bytes()
    if upload.read_bytes() != expected or requested[0]['bytes_offered'] != len(expected):
        raise ValueError('guest-staged AP differs from the OTA candidate')
    print(f'BLE guest upload verified: {len(expected)} bytes, {hashlib.sha256(expected).hexdigest()}', flush=True)

    ms = '3500' if len(expected) < 262144 else '24000'
    subprocess.run([sys.executable, '-B', BOOT, args.stock_layout, '--flash-state', flash,
                    '--lab-recovery', args.installer, '--lab-ap', upload, '--snapshot',
                    '--milliseconds', ms, '--output', args.out], check=True)
    if 'LAB-RECOVERY: commit complete' not in (args.out / 'uart0.log').read_text():
        raise RuntimeError('the independent installer did not commit the AP')
    installed = args.out / 'flash-state'
    actual = (installed / 'nor.bin').read_bytes()
    prior = (flash / 'nor.bin').read_bytes()
    if actual[AP_OFFSET:AP_OFFSET+len(expected)] != bytes.fromhex('1cec57be') + expected[4:]:
        raise ValueError('NOR readback mismatch after installation')
    if actual[:AP_OFFSET] != prior[:AP_OFFSET] or actual[AP_END:] != prior[AP_END:]:
        raise ValueError('unrelated NOR partition changed')
    if (installed / 'bth-nor.bin').read_bytes() != (flash / 'bth-nor.bin').read_bytes():
        raise ValueError('Bluetooth NOR changed during AP-only installation')
    if not filecmp.cmp(installed / 'nand.dat', flash / 'nand.dat', shallow=False):
        raise ValueError('NAND changed during AP-only installation')

    boot = args.out / 'boot-proof'
    is_stock = expected == (args.stock_layout / 'nuttx_ap.bin').read_bytes()
    boot_layout = args.stock_layout if is_stock else args.target
    subprocess.run([sys.executable, '-B', BOOT, boot_layout, '--flash-state', installed,
                    '--milliseconds', '26000' if is_stock else '1500', '--output', boot], check=True)
    uart = (boot / 'uart0.log').read_text(errors='replace')
    markers = ('NuttX-Strix OS 1.0.7', '[Matrix] runtime initialized') if is_stock else ('AP-NUTTX: boot',)
    if not all(marker in uart for marker in markers) or 'Assertion failed' in uart or not (boot / 'frame.pgm').is_file():
        raise RuntimeError(f'target boot did not reach a usable display: {boot}')
    print('PASS: BLE transfer, AP-side validation, independent installation, NOR readback and reboot')


if __name__ == '__main__':
    main()
