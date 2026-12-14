# Twelfth trial on the real glasses: 213 (5138590, audio-dsp D2-D), 2026-12-12 14:46–14:50 China time

Facts from the real glasses:
- Package 210313bd…e465, AP only. Flashed from 111 and back to 111 by itself at 14:51:05 (IDENT GLASSLYCFW-IO/111, OtaValidationConfirmed true). No freeze, no long press.
- Battery 79 % in the battery step, no charger, temples open.
- Started by rayneo-fe under the owner's standing word, right after its three 111 clock snapshots (14:43: idle, in a voice stream, after it).
- Rig flash report: lens-native/rig/runs/20261212-015105-flash/report.md (Mac clock 01:45–01:51 EST).
- trial.py of the same tree (copy Kris-Native-R8-v213), DSP order: log, ladder, capture0, capture, stop, ladder2, wfi, stop2, battery, link, picture, quiet, banks24.
- The RAM log, read through 111 by rayneo-fe (rig run 20261212-015116-trial-213-ram), ends cleanly with "R8-BOOT: reset: trial over" after banks24. Its ring has wrapped: it holds the end of ladder2 onwards, so the stream is the record for both captures and the supply reads.
- The run is in tests/glasses/runs/twelfth-213 (git-ignored, 575 stream lines; n=82 and n=394 missing from the stream). The console is kept beside it as the session's scratch real-trial.log.

What 213 adds to 212 (docs/TRIAL-212-RESULT.md): bsp/sysfreq.c in place, writing nothing to the clock.
- The recorder asks for level 0x13 before its source Add, as the stock does. The module reads and logs what it would check, then refuses every raise (SYSFREQ_PROFILE_KNOWN 0, deviation 15).
- capture0 is 212's capture without the request ("sysfreq":0, deviation 17), with new lines: the first descriptor, D2 clock once a second, D2 pace and D2 rounds.
- The display's SYSPLL users go through the module's mask; the PLL is never powered down by us.
- ISPI, IOMUX and BTH polls are bounded by timers.

## Result

Every step ran as designed. The clock service behaved as built: it read, logged and wrote nothing.

**Boot**:
- "D2 sysfreq init cmu60=0081e702 floor=11 psram=1 norpll=1 profile=0".
- "D2 sysfreq clock khz=48015 level=11": the AP at the floor, measured with DWT. That fits the doubled crystal (SDK session).
- The lens lit through the PLL mask (display on, id 87, error 0).

**capture0** (no clock request) is the same as 212:
- First part: 35 frames in 4000 ms (8.7 fps), gaps 0, ts_gaps 6, fifo_high 1. Rung 16 gave readback -5 (the 15–18 fps rule).
- Second part: 8 frames in 1004 ms (7.9 fps). Rung 19 gave readback -5.
- First frame after 91 and 90 ms; codec 16000/16/ch5; licence status 00000000 both times.
- **D2 pace n=35 ap_ms=101/111/126 stamp=60/105/323 slow=35** (min/mean/max).
  - Corrected 2026-12-12, from the second look (stock-audio-study part 20, checked in the bytes by the SDK session): the stamps are the source's media position, not a HiFi4 clock. 29 steps of 60 ms and 6 of 322.5 ms give the mean of 105; the 322.5 ms steps are the source dropping half of its 525 ms input ring (smf.json mic1: 2400 × 35 bytes at 160,000 B/s; HiFi4 +0xbe71–73 halves it; "data lost(%u), %s" at +0xfb394). ts_gaps 6 and 1 are exactly those skips.
  - So the microphones delivered at real time, and the HiFi4 processed 2.1 s of the 3.7 s. The HiFi4's processing is the slow side, as first written, but the stamps do not show its clock.
- **D2 rounds irq78=0 irq7=0** in both parts: the HiFi4 neither slept nor woke during the capture. The SDK's first candidate for 212's pace (sleep/wake round trips through the AP) is ruled out on the glasses.
- **D2 clock** once a second through the capture: cmu60=0001e702 cmu70=00649000 cmua8=00002000 cmue4=00000022 level=11. The NOR1 field (0x00800000) cleared after init by storage.c, as the SDK found for df19f18; nothing else moved.

**capture** (with the request) refused as predicted:
- "D2 sysfreq refused why=profile known=0 read=1 pmu=18f0/0650 mode=43/43 live=a299/4c84/4084/5a8e/198e trim=0000/2ca1/24e0/0284/4000"
- "D2 sysfreq refused why=profile aon4c=00e21daf aon184=0000ffff cmu60=0001e702 cmu70=00649000 cmua8=00002000 cmue4=00000022"
- "D2 sysfreq request result=-5 level=11 cmu60=0001e702"; rung 11 readback -5; capture done -5 in 9 ms.

**The rail is not on row 4 everywhere.** live = PMU 0x0d, 0x46, 0x74, 0x115, 0x72 (masks 0fff, ffff, 00ff, ffff, 3f00), against the row-4 targets of P19 §2:

| register | live (masked) | row 4 | |
|---|---|---|---|
| 0x0d | 0x299 | 0x299 | equal |
| 0x46 | 0x4c84 | 0x4c75 | **differs** |
| 0x74 [7:0] | 0x84 | 0x75 | **differs** |
| 0x115 | 0x5a8e | 0x5a8e | equal |
| 0x72 [13:8] | 0x19 | 0x19 | equal |

Both DCDC words read code 0x84 where row 4 is 0x75. So 214 must not take "the live rail already equals row 4" as given: a raise that writes no PMU register would be the stock's step only if these two words match. What 0x84 is, and who writes it at boot (BOOT2, our power code or the reset value), is the question for the SDK session before 214.

Against the stock's live registers (111 snapshots, decoded by the SDK session):
- aon184 0000ffff and aon4c 00e21daf equal the stock.
- cmua8 0x2000 and cmue4 0x22 equal the stock.
- cmu70 bit 15 (0x8000) is set here and clear on the stock; its writer is still unknown.

The rest of the run, the same results as 212:
- Both stops verify (parts=6).
- The second start; the clear ran at rung 4 (cmu1e0 0092f492 → 0000f000).
- 15 s of WFI with the HiFi4 up.
- battery: 79 %.
- link: 40 of 40, 137 notifications/s, 69.2 kB/s, no damaged frames.
- picture: drawn and right in memory, no press within the step.
- quiet: 113 messages, 0 lost, path Alone.
- banks24.

analog is still undone (result -3), as in 212: no result about rssi, range, rate or drops from this run.

## Counters around the capture

IRQ 78 total (the "words a" irq78=):
- 66 at 79291, before the capture; 94 at 95049, after the capture and stop=1.
- D2 rounds counts 0 inside each capture window, so those 28 come from the start and stop around it.

## Timeline (glasses ms)

| ms | what |
|---|---|
| 34328–54672 | rungs 1–7 ok |
| 54704–57186 | ns smf_m55c0_hifi4; sleep irq n=1..4 (act=ret), wake irq n=1..4, cmu1e0 0092f492, slp 81 |
| 56685–71831 | the 15 s hold |
| 71832–73337 | probes: slp ok 81, tunnel ok 3, control asleep, dram asleep, ics ok be5be5be |
| 73638–79289 | rungs 8, 9 ok; rung 10 none |
| 81299 | ladder done ok ms=46972, sleeps 69 |
| 83679 | D2 sysfreq request skipped (capture0) |
| 83691–84051 | codec, rungs 11–13 (set reply id=1d, licence status 0), FIFO 1bd73680 16 slots, rung 14 |
| 84144 | **D2 first frame after ms=91**; rung 15 ok |
| 84145–87154 | D2 clock t=0..3008: cmu60 0001e702, level 11 |
| 88146 | **D2 frames ms=4000 frames=35 fps=8.7**; **D2 pace ap_ms=101/111/126 stamp=60/105/323**; **D2 rounds irq78=0 irq7=0**; rung 16 readback -5 |
| 88214–88677 | rung 17 ok; second start: skipped request, codec, licence status 0; first frame after 90 ms; rung 18 ok |
| 89683 | D2 frames ms=1004 frames=8 fps=7.9; pace 107/113/120; rounds 0/0; rung 19 readback -5 |
| 89757 | rung 20 ok; capture done result=readback errno=-5 ms=6081 |
| 92261–92265 | capture: the two refusal lines, request result=-5, rung 11 readback -5, capture done -5 ms=9 |
| 95047–108605 | stop parts 1–6 ok: stop done ms=13858 |
| 111345–123801 | second start, rungs 1–3 ok |
| 127215 | rung 4 ok; then cmu1e0 0000f000: the clear ran |
| 129544–142164 | rungs 5–9 ok, rung 10 none |
| 144174 | ladder done ok ms=33137, sleeps 114 |
| 146706–161853 | wfi 15 s with the HiFi4 up: ok; sleeps 169 |
| 164527–178086 | second stop: ok parts=6, sleeps 176 |
| — | battery ok (79 %), link ok, picture drawn (no press), quiet ok, banks24 ok (218916) |
| 14:51:05 China | 111 back by itself |

## Next

- 214's order, agreed with the SDK session after the second look: the HiFi4's lifetime vote (SYSFREQ_USER_DSP 0x3e) is taken before its start and released after its stop. The stock holds 0x13 whenever it is awake, its recorder request moves nothing physically (hal_sysfreq_req 0x1147bc: equal level, no PMU or mux call), and the HiFi4 measures its own frequency once at start. A raise under a running HiFi4 is not done.
- The pace: with sleep/wake round trips ruled out, the SDK session's remaining candidates are the system clock level (the stock holds 0x13 for the recorder, the 111 snapshots show user 0x1d at 0x13 exactly while a stream runs) and the codec's delivery.
- 214 (the clock switch) waits for the rail answer above. If 0x84 is a higher voltage than row 4 written at boot, the boot item comes first and the clock step is built on the corrected profile. If it is below, no clock work at all until boot is fixed.
- df19f18 (the NOR field compared as the snapshot before the switch) goes into 214.
