> Device identifiers in this report are synthetic replacements.

# Bluetooth identity after trial 201

PROVEN. Stock 1.0.4.12 opens both records at 0x30FFC000 / 0x30FFE000
from the uncached AP NOR window (0x105471AC / 0x105471D8). The physical
8 MB chips form a 16 MB pair. Stock accepts any v2 CRC length up to 0x264
(0x10546FCC–0x105470A8) and copies the address bytes without testing them
(v1 at 0x10546F9E / 0x10546FB0, v2 at 0x1054711C / 0x1054712C).
Stock 1.0.7.22 does the same at 0x10471D9C and uses the same CRC at
0x104BC570 (1.0.4.12 at 0x10591318).

LIKELY. The trial parser's 0x144 v2 minimum or its blank-address test
discarded the real record. UNKNOWN which check failed, which copy 108
uses, the boot name's source, and the real LE address. 108 showed classic
02:00:00:00:AA:01. Its factory RPC feeds FC72 (AP 0x105469C0 /
0x105469DE, APC1 0x10CB6390 / 0x10CB63D4). Scan response reverses the
cached classic bytes at 0x108324F4 (7.22 0x108A066C).

In bsp/bt.c, factory_bt and identity_parse accept stock lengths and
address bytes, read both versions' names and select the valid records.
factory_wifi uses stock's CRC, trim flag and calibrated backup preference.
device_data and user_data log their magic and the selected name source.
rayneo_ble.c logs refused address commands. The existing FC72, advertising
and GATT paths use the selected bytes.

Example boot lines from the short-record fixture (LE bytes are synthetic).
  BLE: wifi1 magic head ffffffff crc ffffffff/a4b55457 marker ff trim ff/ffff
  BLE: wifi2 magic head ffffffff crc ffffffff/a4b55457 marker ff trim ff/ffff
  BLE: factory1 ok head 0002ba80 len 00000112 crc 63b9878e/63b9878e BT fe2d..6a00 LE 0102..52f2
  BLE: factory2 ok head 0001ba80 len 00000120 crc 7e655068/7e655068 BT 0102..5202 LE 0102..52f2
  BLE: identity factory1 crystal factory1 raw BT 00000143 applied 143
  BLE: device ok magic 0135011b
  BLE: user magic ffffffff/ffffffff ffffffff/ffffffff name-tag 00000000 bond 00000000/00 name factory1
  BLE: identity HCI fc72 LE status 12 (example of a refusal)

Tests from the worktree root, all offline.
  python3 firmware-rewrite/tests/bt/run.py passed 5 suites, 0 failures.
  Checks: link 19535, host 482160, device 678, inflate 20621, app 26800.
  python3 firmware-rewrite/tests/bt/test_radio.py ../.local/StrixOS-1.0.4.12
  passed 2 tests, 0 failures. build_nuttx.py --help passed.
  python3 firmware-rewrite/build_nuttx.py --workdir /tmp/r8-btid/nuttx
    --out /tmp/r8-btid/ap-final --trial-seconds 600 passed (201, SOURCE=TREE).
  Fresh Kconfig hit a sandbox /dev/fd/62 denial. Escalation returned "approval
  request failed". NuttX olddefconfig with KCONFIG_WARNING= expanded the same
  config locally. The linker warned about __start and used 0x10190400.
  ../.local/tools/bin/python firmware-rewrite/tests/bt/emulator.py
    /tmp/r8-btid/ap-final /tmp/r8-btid/renode --rounds 1 --port 47918 --limit 90
  stopped at its port check. A direct loopback bind returned EPERM.
  The shared Git index denied writes and escalation failed. The commit is
  on fix-btid in /tmp/r8-btid/commit-repo with fix-btid.patch beside it.

Risks. Short CRCs can leave fields outside the checksum, as in stock.
An unusable LE address could still be refused by the controller. There
was no new silicon run or NOR dump. The driver keeps 52:4E:00:00:00:01
when both BT copies fail and leaves NOR read-only. Stock's factory reset
(0x105473A0) can write a shared 55:44:33:22:11:00 for both addresses, and
APC1's compiled defaults are shared too.
