# Tenth trial on the real glasses: 211 (289a1ba, audio-dsp D1-B), 2026-12-11 23:08–23:12 China time

Facts from the real glasses:
- Package 646a2131…e5fd, AP only, from 110 and back to 110 by itself. No freeze, no long press.
- Battery 95 % at the start, no charger, temples open.
- Started by rayneo-fe under the owner's standing word.
- trial.py of the same tree (copy Kris-Native-R8-v211), default DSP_TRIAL order: log, ladder, capture, stop, ladder2, wfi, stop2, battery, link, picture, quiet, banks24.
- The run is in tests/glasses/runs/tenth-211 (git-ignored, 540 stream lines). The console is kept beside it as the session's scratch real-trial.log.

What 211 adds to 210 (docs/TRIAL-210-RESULT.md):
- The stop's readback without the CMU+0x1e0 term (the stock never clears the HiFi4's field in its stop).
- At a start, if CMU+0x1e0 & 0x20492 is set, the stock's own two stores from its IRQ 7 restart path, under IOMUX, before the release (deviation 5 in docs/hw/audio-dsp.md).
- trial.py: 'capture' right after the first ladder, the microphones through the running DSP.

## Result

Every step but capture passed. For the first time on the real glasses:
- **A stop that verifies**, twice; the first found the HiFi4 asleep (cmu1e0 0092f492).
- **A second start in the same boot**: the clear ran at rung 4 (cmu1e0 0092f492 → 0000f000) and rungs 5–10 followed as in the first start.
- **The M55 in WFI for 15 s with the HiFi4 up**: the HiFi4 slept and woke about 46 times meanwhile (n78 116 → 162, n7 114 → 160), all handled.
- **The phone-style microphone open after two stops**: 106 messages in 6 s, none lost (path Alone).

**Capture was refused**: during the capture start the HiFi4 sent SMF service 095, id 0x1d, action 01, flags 20, len 212, which our side does not handle, so the capture ended before its first frame (rung 13 "unsupported", errno -138). No freeze. That message is the next thing to read in the stock.

## Timeline (glasses ms)

| ms | what |
|---|---|
| 48709–68749 | rungs 1–7 ok |
| 68806–70765 | sleep irq n=1..4 (act=ret) and wake irq n=1..4, cmu1e0 0092f492, slp 81 |
| 70762–85911 | the 15 s hold |
| 86212–87416 | probes: slp ok 81, tunnel ok 3, control asleep, dram asleep, ics ok be5be5be (state 0092f492/81) |
| 87719–93370 | rungs 8, 9 ok; rung 10 none |
| 95380 | ladder done ok ms=46979, sleeps 69 |
| 97590 | D2 codec id=0 rate=16000 bits=16 ch=5 map=3d000 result=0 |
| 97823–97824 | D2 rungs 11, 12 ok |
| **97854** | **D2 unsupported smf=095 id=1d action=01 flags=20 len=212** |
| 97855 | D2 licence get=64 set=176 crc=bc25cd65 status_bytes=0 status=ffffffff; rung 13 unsupported -138 |
| 97887 | rung 20 ok; capture done result=unsupported errno=-138; mic.dsp up=1, frames=0, licence=-1 |
| 100030–113891 | stop parts 1–6 ok: stop done result=ok (cmu1e0 0092f492 throughout: the HiFi4 was asleep) |
| 116420–128911 | second start, rungs 1–3 ok; cmu1e0 still 0092f492 |
| 132325 | rung 4 ok; then cmu1e0 0000f000, cmu20 fc1ffffd → f01ffffd: the clear ran |
| 134655–147270 | rungs 5–9 ok, rung 10 none |
| 149280 | ladder done ok ms=33168, sleeps 107 |
| 151390–166539 | wfi 15 s with the HiFi4 up: ok; sleeps 162 at its end |
| 168670–182530 | second stop: ok parts=6, sleeps 169 |
| — | battery ok (94 %), link ok (40 of 40, 154 notifications/s), picture drawn and right in memory (the owner did not press), quiet ok (106 messages, 0 lost, path Alone), banks24 ok |
| about 10:12:20 EST | 110 back by itself |

words d ended at denied=4 rx=0 ret=0 launch=0 fifo=0 diag=4: no refusal inside one of the stock's windows; all denials were diagnostics.

## Next

- The SDK session reads the stock's handling of SMF 095 id 0x1d action 01 during the capture start (the whole exchange, not an acknowledge-only answer); that image is 212.
- Then the capture's two measures ("D2 frames" lines, 15 to 18 frames per second, no gaps) and the licence status are the core function's first numbers.
