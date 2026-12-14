# Eleventh trial on the real glasses: 212 (a6e1526, audio-dsp D2-C), 2026-12-12 01:12–01:16 China time

Facts from the real glasses:
- Package b5922735…3fb6, AP only, from 110 and back to 110 by itself. No freeze, no long press.
- Battery 90 % at the start, no charger, temples open.
- Started by rayneo-fe under the owner's standing word.
- trial.py of the same tree (copy Kris-Native-R8-v212), default DSP_TRIAL order: log, ladder, capture, stop, ladder2, wfi, stop2, battery, link, picture, quiet, banks24.
- The RAM log, read through 110 by rayneo-fe (rig run 20261211-122128-trial-212-ram), ends cleanly with "R8-BOOT: reset: trial over" after banks24. Its ring holds only the wfi step onwards; the capture had been overwritten, but the stream had all of it.
- The run is in tests/glasses/runs/eleventh-212 (git-ignored, 556 stream lines; n=82 and n=375 missing from the stream). The console is kept beside it as the session's scratch real-trial.log.

What 212 adds to 211 (docs/TRIAL-211-RESULT.md): the inbound SMF messages are taken as the stock takes them.
- 095, 0x023 and Job are taken with no action; an unknown message is logged and dropped.
- The licence status is logged and the start goes on.
- Pool free with a zero name. FIFO header as the stock.
- Every refusal writes a line saying what it saw.
- Trial only: a failed measure verdict is reported and the capture goes on.

Ours, not the stock's: deviations 7 to 14 in docs/hw/audio-dsp.md.

## Result

Every DSP step ran to its end. For the first time on the real glasses, **sound frames came out of the HiFi4**:
- **Licence**: status 00000000 both times; the answer we compute is accepted by the real DSP.
- **Pool**: in PSRAM at 1bd73680 (AP alias 3bd73680), 16 slots, header accepted.
- **First frame**: after 85 ms in the first capture, 115 ms in the second. It is 240 bytes, first byte 0x5b: an Opus TOC for SILK wideband, 60 ms, mono, code 3. That is one 60 ms frame padded to a constant size, 32 kbit/s, as our options ask.
- **Frames**: 35 in 4002 ms and 9 in 1003 ms. Ids are consecutive (gaps=0), with ts_gaps 7 and 1, and FIFO occupancy never above 1.

**The pace is wrong**: one frame every 111–114 ms where real time is 60 ms, so the sound arrives at about 54 % of real time.
- The measure's own rule (15–18 frames a second) gave readback -5 at rungs 16 and 19. Nothing was refused, and the capture went on to the stop as designed.
- The SDK session reads this as a real fault on the HiFi4 side. It is not the half of a halved clock (that would be 120.0 ms and 33 frames), and our reader is not the slow side.

The rest of the run:
- Both stops verify (parts=6).
- The second start: the clear ran at rung 4 (cmu1e0 0092f492 → 0000f000).
- 15 s of WFI with the HiFi4 up.
- The phone-style microphone open after two stops: 106 messages, none lost.
- banks24.

These are the same results as 211.

## Counters around the capture

IRQ 78 count (the "words a" irq78=):
- 67 at 90457, before the capture; 87 at 103280, after the capture and stop=1. That is 20 in 12.8 s, about 1.6/s.
- In the wfi step with the HiFi4 idle: 104 → 171 in 21.8 s, about 3.1/s.

At the idle rate, the time outside the capture alone accounts for about 20, so the HiFi4 slept close to never during the capture. That argues against "each period waits on the AP's sleep/wake handling" as the cause of the slow pace. The trial state's sleeps= agrees: 70, 80, 87 at the ladder, capture and stop reports.

cmu1a0=00000080 / cmu1ac=80000080 show up after stop=1 and are gone after stop=3. The same happens at stop2, after the wfi step, where no capture ran, so they come from our stop, not from the capture.

## Timeline (glasses ms)

| ms | what |
|---|---|
| 45805–65838 | rungs 1–7 ok |
| 65882–67854 | sleep irq n=1..4 (act=ret) and wake irq n=1..4, cmu1e0 0092f492, slp 81 |
| 67851–83000 | the 15 s hold |
| 83000–84505 | probes: slp ok 81, tunnel ok 3, control asleep, dram asleep, ics ok be5be5be (state 0092f492/81) |
| 84807–90455 | rungs 8, 9 ok; rung 10 none |
| 92466 | ladder done ok ms=46968, sleeps 70 |
| 94716 | D2 codec id=0 rate=16000 bits=16 ch=5 map=3d000 result=0 |
| 94949–94950 | D2 rungs 11, 12 ok |
| 94980 | D2 set reply id=1d selector=01 flags=20 len=212 (211's refused message, now taken) |
| 94980 | D2 licence get=64 set=176 crc=9b9c0010 status_bytes=64 status=00000000; rung 13 ok |
| 94996–95075 | D3 fifo addr=1bd73680 size=9216 kind=psram; D2 fifo bus=1bd73680 ap=3bd73680 slots=16 bytes=8192; rung 14 ok |
| 95160 | **D2 first frame len=240 hex=5b00…, after ms=85**; rung 15 ok |
| 99164 | **D2 frames ms=4002 frames=35 fps=8.7 bytes=8400 gaps=0 ts_gaps=7 fifo_high=1**; rung 16 readback -5 |
| 99220 | rung 17 ok (sink Remove, Free, source Remove, codec stop) |
| 99237–99707 | second capture start: codec, set reply, licence status 0, the same pool; first frame after 115 ms; rung 18 ok |
| 100710 | **D2 frames ms=1003 frames=9 fps=8.9 bytes=2160 gaps=0 ts_gaps=1 fifo_high=1**; rung 19 readback -5 |
| 100766 | rung 20 ok; capture done result=readback errno=-5 ms=6069 |
| 102976–116831 | stop parts 1–6 ok: stop done result=ok ms=13854 |
| 118974–131727 | second start, rungs 1–3 ok |
| 135138 | rung 4 ok; then cmu1e0 0000f000: the clear ran |
| 137467–150083 | rungs 5–9 ok, rung 10 none |
| 152093 | ladder done ok ms=33126, sleeps 108 |
| 154307–169453 | wfi 15 s with the HiFi4 up: ok; sleeps 164 at its end |
| 171586–185441 | second stop: ok parts=6, sleeps 171 |
| — | battery ok (90 %), link ok (40 of 40, 179 notifications/s), picture drawn and right in memory (no press), quiet ok (106 messages, 0 lost, path Alone), banks24 ok |
| 12:16:06 EST | 110 back by itself |

words d ended at denied=4 rx=0 ret=0 launch=0 fifo=0 diag=4: no refusal inside one of the stock's windows; all denials were diagnostics.

## Next

The SDK session reads the stock for the pace. Their candidates, in order:
1. The HiFi4's sleep/wake round trips through the AP during a stream. The counters above argue against it.
2. The HiFi4's CPU clock is lower than the stock's while the algorithm runs: something the stock AP grants that we don't.
3. The codec delivers to the HiFi4's DMA differently from what its source expects.

213 is to be one theme: the HiFi4 at real-time pace during a capture. A few words-a/words-b lines during the capture (irq78, cmu20, cmu1b8/1bc/1c0, psc*), one a second, would separate 2 from 3 on the glasses.
