# Thirteenth trial on the real glasses: 214 (6679e7d, audio-dsp D2-E), 2026-12-12 17:33–17:37 China time

Facts from the real glasses:
- Package eafacd48…4d4c, AP only.
- Flashed from 111 at 17:32 and back to 111 by itself (back step at 17:37:36, IDENT GLASSLYCFW-IO/111). No freeze, no long press.
- Battery 100 %, off the charger since 17:29, temples open.
- Started by rayneo-fe under the owner's standing word.
- trial.py of the same tree (copy Kris-Native-R8-v214), order: log, ladder, capture0, stop, ladder2, capture, wfi, stop2, battery, link, picture, quiet, banks24.
- The RAM log, read through 111 by rayneo-fe (rig run 20261212-043801-trial-214-ram), ends cleanly with "R8-BOOT: reset: trial over" after banks24. Its ring holds the capture at level 19 onwards and agrees with the stream.
- The run is in tests/glasses/runs/thirteenth-214 (git-ignored; 637 stream lines; n=83 and n=401 missing from the stream). The console is kept beside it as the session's scratch real-trial.log.

What 214 adds to 213 (docs/TRIAL-213-RESULT.md): the first image that changes the AP's system clock while running.
- The HiFi4's lifetime vote (SYSFREQ_USER_DSP 0x3e, level 0x13) is taken before its start and given back after its stop. On the stock, 0x13 is held whenever the AP is awake.
- The raise checks BOOT2's rail exactly as 213 read it, and the SYSPLL words. It writes no PMU register.
- The trial runs two arms in one flash: ladder and capture0 with "sysfreq": 0 (no vote, 213's level 0x0b), a stop, then ladder2 under the vote, capture, wfi and stop2.
- Deviations 15–22 are in docs/hw/audio-dsp.md at 6679e7d.

## Result

**The capture runs at real time for the first time.** It does so under the vote for 0x13, in the same flash where the low arm reproduced 213's half pace. So the system clock level was the cause.

| | capture0 (0x0b, no vote) | capture (0x13, under the vote) |
|---|---|---|
| first part | 35 frames in 4001 ms, 8.7 fps, ts_gaps 6 | **66 frames in 4002 ms, 16.4 fps, ts_gaps 0** |
| pace (min/mean/max) | ap_ms 101/111/127, stamp 60/105/323 | **ap_ms 56/59/61, stamp 60/60/60, slow 0** |
| steps | ap 101–127; stamp 60 with 322/323 about every fifth | ap 56–62; **every stamp 60** |
| second part | 9 frames in 1002 ms, stamp 60/89/322, ts_gaps 1 | **16 frames in 1002 ms, 15.9 fps, stamp 60/60/60** |
| measure's own rule (15–18 fps) | readback -5 (rungs 16, 19) | **ok (rungs 16, 19)** |
| first frame after | 114 / 109 ms | 73 / 66 ms |
| licence status | 0 / 0 | 0 / 0 |
| rounds irq78 / irq7 | 0 / 0 | 0 / 0 |

So nothing was skipped: every 60 ms frame of the microphones came through the HiFi4. The frames' sound has not been listened to; the Mac gets only counts.

**The switch, both ways**, as the module prints it:
- Boot: "D2 sysfreq init cmu60=0081e702 floor=11 psram=1 norpll=1 profile=1", "D2 sysfreq clock khz=48014 fast=11722 level=11".
- First ladder: "D2 sysfreq hold skipped"; capture0: "D2 sysfreq request skipped".
- ladder2, before rung 1:
  - "D2 sysfreq hold request user=62 level=19"
  - "D2 sysfreq mux cmu60=0001e702->0001ff02 cmu70=00649000->00649000 aon4c=00e21daf->00e21daf"
  - **"D2 sysfreq clock khz=196604 fast=11718 level=19"**: 196.6 MHz = 786.432 / 4. The 6 MHz counter kept its rate (11,719 expected), so every delay and NuttX's tick kept theirs.
  - "D2 sysfreq hold result=0 level=19 cmu60=0001ff02"
- Capture: "D2 sysfreq request result=0 level=19" (a tie, no mux line), "D2 sysfreq release level=19" (the hold keeps 0x13).
- stop2, after part 6:
  - "D2 sysfreq mux cmu60=0001ff02->0001e702 …"
  - "D2 sysfreq clock khz=48008 fast=11721 level=11"
  - "D2 sysfreq hold release result=0 level=11 cmu60=0001e702"

**At 0x13 on the glasses for the first time**, for about 70 s, all ok:
- The image copy and CRC: rung 3, nor = psram 7d4fdb50, write 253 ms and check 1784 ms (569 and 3763 at 0x0b).
- The whole HiFi4 start: rungs 1–10, ladder done ok, 28729 ms (46972 ms at 0x0b).
- The capture.
- 15 s of WFI with the HiFi4 up (ok, 15118 ms, sleeps 160).
- The stop (parts 1–6 ok).
- The BLE link: no damage, 40 of 40 afterwards.
- The lens, crown, battery and codec.

**The copy checksum differs at every flash**, as the SDK session expected: 211 2c4efd63, 212 b3ddb853, 213 061eed82, 214 7d4fdb50. The line is a CRC over the whole copied NOR range, including the bootinfo and misc records that every flash and 111 rewrite. The image's own crc (6cfdcdbf) is unchanged.

**BOOT2's memory words**, logged at boot for the first time (RAM log, nine "analog: entry" lines):
- nor14/380 = 02022090/004444ff.
- The PSRAM controller's timing words are the stock table's 200 MHz set (mc50–8c = 0c/0/6/6/6/6/6/14/320/190/c/c/7530/c/9c40/0, mc224 1009030a…).
- PHY 04/20/40/44/48/4c = 3a0/200ae/bd40/8080/0320000a/02bc0064.
- 5051 = 0x20 (lock bit clear, as in 213).
- The image ran from PSRAM at 0x13 twice. The comparison with the running stock (rayneo-fe's read on 111, later) is a confirmation now, not a gate.

The rest of the run:
- Both stops verify (parts=6).
- battery 100 %; link 40 of 40, 120 notifications/s, 60.5 kB/s, no damaged frames.
- picture: drawn and right in memory, no press.
- quiet: 113 messages, 0 lost, path Alone.
- banks24.

analog is still undone (-3, the DLL word), as in 212 and 213: no result about rssi, range, rate or drops from this run.

## Counters

IRQ 78 total (the "words a" irq78=):
- 67 before capture0 and 88 after it and stop=1.
- 88 through the second ladder's copy and start, 108 at its end, 166 after wfi and through stop2.
- D2 rounds counts 0 inside both captures.

The trial state's sleeps= were 70, 80, 88, 112, 119, 160 and 166 at the ladder, capture0, stop, ladder2, capture, wfi and stop2 reports.

## Timeline (glasses ms)

| ms | what |
|---|---|
| 34655 | D2 sysfreq hold skipped; rungs 1–10 at 0x0b, ladder done ok 81627 (46972 ms) |
| 83948–90111 | capture0: request skipped; 35 frames in 4001 ms, 9 in 1002 ms; readback -5 |
| 92946–106504 | stop parts 1–6 ok |
| 108935 | **hold request user=62 level=19** |
| 109239 | **mux 0001e702->0001ff02; clock khz=196604 fast=11718 level=19; hold result=0** |
| 109547–137664 | rungs 1–10 at 0x13; copy 7d4fdb50 = 7d4fdb50 at rung 3; ladder done ok (28729 ms) |
| 139984 | request result=0 level=19 (the tie) |
| 144184 | **66 frames in 4002 ms, 16.4 fps, ts_gaps 0; pace ap 56/59/61, stamp 60/60/60**; rung 16 ok |
| 145410 | 16 frames in 1002 ms, stamp 60/60/60; rung 19 ok; capture done ok |
| 148143–163261 | wfi 15 s at 0x13 with the HiFi4 up: ok |
| 165994–177533 | stop2 parts 1–6 ok |
| 179543 | **mux 0001ff02->0001e702; clock khz=48008 fast=11721 level=11; hold release result=0** |
| — | battery ok (100 %), link ok, picture drawn (no press), quiet ok, banks24 ok (219635) |
| 17:37:36 China | 111 back by itself |

## Next

- The SDK session's proposal for the next image, one theme: the sound itself. A trial step makes the phone's ordinary open with the DSP as the source, for a few seconds. The counts (packets, bytes, gaps, the two channels' levels as numbers) come to the Mac; the owner listens on the phone. The audio stays on the phone.
- Later, not in that image: R8's standing clock level policy (the stock sits at 0x13 whenever awake); the buck at BOOT2's 0x84 (deviation 18); the I2C bus 0/1 retarget parity; a codec path that would set a 44.1 kHz family SYSPLL word (the raise would refuse it).
