# R8: the firmware from source, on the real glasses

Owner, 2026-12-08: 「你这个会话就是用源码把固件写出来，而不是去接原厂。」 The application processor (AP)
image is built entirely from this source tree: NuttX, our board support, our services, our UI. No stock
AP code is linked, patched, hooked or called. (An earlier draft of this file put the UI inside the
patched stock firmware as "revision 201"; the owner rejected that, it is gone.)

Goal, unchanged: can it replace the lens picture projected by the phone. Codex's R7 is the start: UI,
0xF1 protocol, BLE / OTA skeleton. What R7 lacks is real board support: it was written against the
Renode model, which accepts far less than the silicon needs.

## What stays binary, and why

Other processors on the chip run their own images in their own flash partitions: the Bluetooth
controller (BTH), the audio DSP, APC1. There is no source for them outside the vendor. We do not modify
them; our AP starts them and talks to them over the mailboxes we studied. One correction to "own
partitions": the program of the Bluetooth **radio** core is stored inside the stock 1.0.4.12 AP image
(625,364 B at file offset 0x86DC00, copied to 0x68400000, BOOT-AND-ROLLBACK.md section 11). Flashing our AP
overwrites it, so our image carries these bytes as data: taken from the owner's stock package at build time,
checked by SHA-256, never committed, never executed by the AP core. The bootloader and the
recovery image also stay as they are on the glasses: the recovery image is the way back.

**Audio DSP and its libraries (owner's decision, 2026-12-10).** Microphones go through the stock audio DSP image and the
maker's algorithm libraries, as the stock does: our AP starts the DSP, loads the libraries and talks to it, all written by us
from reading. The libraries are the newest ones (1.0.7.22). The wake word must be "Hey Kris", which the maker's wake-word
model does not know. The one exception to "we do not modify them": a copy of the maker's wake-word libraries may carry **our
own model data** (a TensorFlow Lite Micro model of the same inputs, state, outputs and operators) in the place of theirs. Their
code, front end and runtime stay byte for byte the maker's. New files in the NAND resource area are written only by a package
planned with rayneo-fe, and only after the owner's yes in rayneo-fe's session. The work is done by the session
固件SDK及开发者公约开发 on branch `audio-dsp`, reviewed and merged here.

## Target

The glasses in use: stock 1.0.4.12 layout (BTH, DSP, APC1, NAND and partitions of 1.0.4.12). R7 was laid
out for 1.0.7.15. 1.0.4.12 has a full AP symbol table, so it is the main reference; 1.0.7.22 is read for
comparison and because it contains a recovery image (`nuttx_ota.bin`).

## Source layout (`firmware-rewrite/`)

`bsp/<area>.c|h`, one owner per area, own code, no shared edits:
`boot` (entry, clocks, PSRAM, cache / MPU, PMU, watchdog, reset, validation state),
`display` (panel power, init, LCDC, brightness), `input` (crown, button, light sensor, wear / fold),
`bt` (controller start, HCI transport), `storage` (NAND, littlefs, OTA staging, recovery request),
`audio` (DSP start, streams), `power` (battery, charger, sleep).
Each header states the API; nothing outside `bsp/` touches a hardware address.
Studies: `docs/hw/<area>.md`: registers, order, delays, and for every step the stock function and address
it was read from, marked PROVEN (code read or trace seen), LIKELY, UNKNOWN.

## How a driver counts as right before it has seen the glasses

Passing in the emulator is not enough, because the model ignores most registers. So for each driver:
1. the stock's own register accesses for the same job are recorded in the emulator (stock 1.0.4.12);
2. our driver's accesses are recorded the same way;
3. the two are compared; every difference is removed or explained in the study.
Accesses the model answers with made-up values are listed as open.

## Order, by what must never go wrong

1. **The way back.** Boot, watchdog, rollback or recovery entry, and receiving + staging a package over
   Bluetooth. Until a flashed AP that fails is shown to come back (from code and from the recovery image
   running in the emulator), nothing of ours is flashed on the real glasses.
2. Screen and crown. 3. Link to our app (RNLink guest, MTU, 0xF0 / 0xF1, 0x0D microphone messages).
4. Light sensor and brightness. 5. Bone-conduction and array microphones. 6. Battery, wear, raise to wake,
   sleep, clock.

## Rules for the first images on the real glasses (from BOOT-AND-ROLLBACK.md)

- A new AP is on trial: one boot, and a reset before it confirms brings the old firmware back, **if** the
  recovery in the glasses behaves as the studied one and the backup on NAND is complete. Both LIKELY, not shown.
- Watchdog and own fault vectors in the first instructions. No confirm. The image ends its own trial with a
  reset after a few minutes. No NAND writes. Never ship `nuttx_ota.bin`. Never copy our package to the backup.
- A NAND partition that fails to mount is formatted by the stock and by the recovery, so a wrong write of ours
  could erase the backup: no NAND write on the glasses before the driver is shown equal to the stock's.

- Start a trial only with 30 % battery or more and off the cable and the case: the rollback rewrites flash and no
  battery check was found there, and charging needs constant feeding that our image does not do yet (docs/hw/power.md).
- Independent switches, all off in a trial image: NAND writes, confirming the running AP, requesting recovery.

## Before an image may stay on the glasses (confirm)

A trial of minutes is one thing, a day of use another. All of these first:
1. A real rollback and a flash back to the firmware in service have been seen on the glasses.
2. Power-off and a low-voltage cut-off of our own; charging on the cable and in the case works as with the stock.
3. Idle current near the stock's. Estimate today: 15–40 mA with the screen off against 1–3 mA, i.e. 6–16 hours until
   empty. So the processor must sleep between events, and nothing may poll every few milliseconds (R7's threads do).
4. 24 hours of use without a watchdog reset.

Wear detection: not planned. The stock has no working one either (no driver creates the sensor; the real glasses never
reported "on the head" while worn: lens-native/firmware/docs/SCREEN.md lines 97–103). Fold switch and idle time turn the
screen off.

## Acceptance (the owner's list 0–8)

0 Bluetooth, 1 screen, 2 button and crown, 3 automatic brightness, 4 bone-conduction microphone,
5 array microphone, 6 our app, 7 flashing this build with our flash path, 8 flashing back from this build
to the firmware in service; plus the rest of the list in order item 6. Each with a recorded proof, emulator
and real glasses reported separately.
