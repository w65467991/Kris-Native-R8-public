> Device identifiers in this report are synthetic replacements.

# First trial on the real glasses: 201, 2026-12-10

Image 201 (commit 16269a7, package a09dc399…3444, AP only) ran once on the owner's glasses. These are **real-glasses facts**, not emulator results.

## Timeline (China time)

| time | what |
|---|---|
| 12:00 | rig checks: 108, battery 100 %, not charging, temples open, out of the case, Kris idle |
| ~12:03 | owner's yes in rayneo-fe's session; `lens-rig flash --trial` |
| 12:02:57 (phone clock) | transfer 100 %, install command; link lost 12:03:09 |
| 12:03–12:14 | 201 runs. Lens dark the whole time (owner). The phone never reconnects |
| 12:08:54 | Mac scan: "RayNeo iO-DE01", connectable, scan response `1657 06 524e00000001 11 00 000000000000 01`: our fallback address 52:4E:00:00:00:01 |
| 12:14:05 | Mac scan: the same name with `1657 06 02000000aa01 11 00 000000000000 01`, classic address 02:00:00:00:AA:01. Apart from the address, every byte equals what 201 sent |
| 12:14:18 | phone connected: IDENT GLASSLYCFW-IO/108, OtaValidationConfirmed true |
| 12:14:31 | 108 read the RAM record (`lensctl storage --only trial`), read-only |

The RAM record and the log survived the chip reset, the recovery and 108's start. The originals are in `lens-native/rig/runs/20261209-231431-trial-201-ram/`; copies are in the scratchpad (`first-201-ram/`). They stay on this Mac.

## The record (0x202E0000)

| field | value | meaning |
|---|---|---|
| magic, version, boots | 0x52384252, 6, 1 | valid |
| stage | 8 | HEALTHY: every part reported at least once |
| reason | 2 | trial over |
| entry_slow → end_slow | 0x2d4c → 0x962d54 | 600.0 s |
| feeds | 1201 | watchdog fed throughout |
| flag | OTAV / PEND / attempts 1 | as planned |
| notes | PMU 0x18f00650, NOR remap 0x3 | PMU type 6, **metal 0** (register 0 = 0x18f0); remap bit 1 set (slot B), as read by 108 |
| entry_pins | 0, 0, 0xffffffff | pixel supply pin low at entry |
| counters | 11712 | slow-to-fast ratio as in the emulator |
| analog | result **-3** (ANALOG_OTHER_CLOCKS), stage 0, intact 1, dll 0x20 / 0x20, clock 0x40000060 = **0x0081e702** / same | refused before it wrote anything; PSRAM stayed as BOOT2 left it |
| memory | 10 checks, 0 wrong | PSRAM good for 600 s on BOOT2's settings |

## The log (0x202E2000, 0x8a4 bytes, complete)

```
R8-BOOT: TRIAL 600S, 16269a7e8d0e373c279757b5d2202b4260b92485 boot 00000001 state 50454e44 attempts 00000001 mode 00010002 clock 00002dc0 core 00016e39 pins 00000000 00000000 ffffffff
R8-BOOT: analog undone fffffffd stage 00000000 clock 00002dc1 core 00016e39
AP-NUTTX: boot
AP-NUTTX: key-hold reset 0
pmu 18f0 0650, error 0
input: sensor supply corrected by -5 steps, fuse 09a5, error 0
input: crown ok (id b1, i2c0), light ok (i2c0), vsensor on, pmu 18f0/0650, sc8315 -5, locks missed 0
AP-NUTTX: crown and button 0
display: no pixel supply, id 87 (soft spi), level 127, columns 8/8, shifts 0/0, rows 10/6, limit 31/31, error -5
AP-NUTTX: display -5
input: event 6 value 0
AP-NUTTX: brightness 14
power: left ok 4446 mV, right ok 4449 mV, 100 %, 24 C, no charger; charging OFF, switching off ends the trial
AP-NUTTX: battery 0
motion: LSM6DS (id 6b), mount 101 -65 -63 (factory)
AP-NUTTX: motion 0
BLE: radio core 0, step 10, program 260907, pmu 065018f0, fuse 00b1
BLE: VUSB was 1aa, is 1aa: as the stock; fuse word 19 09a5 agrees
BLE: analog 2c16 is 09d4, the stock has 1000 in bits 3e00
BLE: analog 2c18 is 4842, the stock has 8200 in bits f380
BLE: analog 2c2b is 0444, the stock has 0888 in bits 0fff
BLE: analog 2c2a is 0000, the stock has 0124 in bits 01ff
BLE: analog 2c15 is 40d8, the stock has 8000 in bits f000
BLE: analog 2c28 is 0444, the stock has 0888 in bits 0fff
BLE: RayNeo iO-DE01, NO RECORD, 0 paired phones
BLE: state 1, MTU 0, reason 00, error 00 after 0000
BLE: state 2, MTU 0, reason 00, error 00 after 0000
AP-NUTTX: settings 0
AP-NUTTX: report 0
AP-NUTTX: microphones 0
AP-NUTTX: brightness 7
AP-NUTTX: update receiver 0
power: state 1, 100 %, 4447 mV, -9 mA, 24 C, no charger
AP-NUTTX: screen off 0
display: no pixel supply, id 87 (soft spi), level 19, columns 8/8, shifts 0/0, rows 10/6, limit 31/31, error -5
AP-NUTTX: screen on -5
input: event 4 value 1
AP-NUTTX: screen off 0
display: no pixel supply, id 87 (soft spi), level 19, columns 8/8, shifts 0/0, rows 10/6, limit 31/31, error -5
AP-NUTTX: screen on -5
input: event 4 value 2
AP-NUTTX: brightness 5
AP-NUTTX: brightness 7
AP-NUTTX: screen off 0
R8-BOOT: reset: trial over
```

## What worked on the real glasses

Boot behind the real loader, recovery slot B and BOOT2; the trial timer; the watchdog; the PSRAM checks; the crown, button and light sensor; the
sensor supply; the battery gauge (both cells); the motion sensor with its factory mount; the radio core with its program; advertising; settings,
report, microphones and update receiver came up without errors; the wear/head events reached the UI; the trial ended by itself and 108 came back.

## The three faults

1. **Display: no pixel supply.** The panel answers (id 87, over the soft SPI), its set-up passes, then `pixel_supply_on()` (`bsp/display.c`)
   fails: MAX77713 at bus 2, address 0x70, one of its reads, writes or read-backs. The log does not say which. The lens stays dark.
2. **Bluetooth identity: NO RECORD.** `bt_identity_parse()` (`bsp/bt.c`) found no usable factory record in either copy (0x30FFC000, 0x30FFE000),
   so it advertised 52:4E:00:00:00:01 and the phone, which connects by its remembered identifier, never found it. The name "RayNeo iO-DE01" did come
   from the flash: either the user data, or a v2 factory record whose CRC passed while an address failed `usable()` (the name is copied before that test).
   108's classic address is 02:00:00:00:AA:01. Its LE address is not known. 108 itself advertises state 00 (no bond) as well, so "0 paired phones" matches the stock's view.
3. **Analog step refused: ANALOG_OTHER_CLOCKS.** At entry 0x40000060 = 0x0081e702 (the emulator's BOOT2 leaves 0x0001e702; bit 23 is new, but it
   is outside CORE_BITS, DOUBLER_BITS and FLASH_BITS, so these checks passed). `out->dll` is written only after the clock, AON and PSRAM-controller
   checks, and it holds 0x20: so the refusal is the last test of step 0, `!(dll & 0x40)`: the PSRAM PHY's DLL word 0x5051 reads count 0x20 with
   bit 6 ("locked") clear, while PSRAM works for 600 s on BOOT2's settings. Nothing was written. The six radio analog registers differ from the stock's values (log lines "BLE: analog …") because this step did not run.

None of the three crashed or hung the image; each took the safe path that was planned for it.

## Next image: 203

Fixes from the stock's code (1.0.4.12, checked against 1.0.7.22), each with log lines that name the failing step and its values, so that a second trial
answers the question even if a fix is wrong. 202 stays reserved for the deep-sleep build that is not for the glasses.

## Confirmed on the real NOR tail (2026-12-10, read by 109)

rayneo-fe's 109 read the NOR tail 0x30FEE000–0x30FFFFFF twice, a minute apart (`lens-native/rig/runs/20261210-012011-nor-tail/`, stays on this Mac).
Both factory copies are identical in both reads. The two reads differ only in four bytes of the user-data copies: the stock rewrites those while running.

| | copy 1 | copy 2 |
|---|---|---|
| head | 0x0002ba80 (v2) | 0x0002ba80 (v2) |
| length field, CRC stored / computed | 0, 00000000 / 00000000 | 0, 00000000 / 00000000 |
| classic and LE address (stored order) | 01 AA 00 00 00 02 | the same |

**The cause of fault 2 is PROVEN.** The real record says length 0. 201's parser required at least 0x144 bytes and refused it. The stock accepts any
length up to 0x264, so a length of 0 passes with CRC 0. Parsing this very file:
- **201's parser** (16269a7): no record, 52:4E:00:00:00:01, which is what the glasses advertised.
- **203's parser** (r203): record found, classic = LE = **02:00:00:00:AA:01** in display order, which is exactly 108's address. Also name
  "RayNeo iO-DE01" (from the user data), serial 02000000aa01708, model 6, colour 1, lens data yes, crystal trim 0x0ef, not bonded.
The LE address equals the classic one, so the phone's remembered identifier should find 203.
