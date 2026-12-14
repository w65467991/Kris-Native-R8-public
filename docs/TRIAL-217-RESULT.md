# Sixteenth trial on the real glasses: 217 (c58c509, the window follows the phone), 2026-12-13 17:54–18:02 China time

Facts from the real glasses:
- Package 0aaaf0dd…e922, AP only, lens revision 107. nuttx_ap.bin b2fb36d3…039e, KRIS-NUTTX/217, TRIAL 600S.
- Flashed from 111 at about 17:54. KRIS-NUTTX/217 answered at 17:55:22 with 571 s left. The trial ended by itself at 18:01:01. 111 was back at 18:01:43. No freeze, no fault, no long press.
- Battery 80 % at the flash, off the charger, temples open; 73 % at the battery step. App 19, bundle 2026.12.12-3 (rayneo-fe).
- trial.py: branch r217-run 5a7390f = c58c509 + b9bdfd0 (the lens asks for a video from another phone, never a second person). Order: log, ladder, capture0, stop, ladder2, capture, serve, wfi, stop2, battery, link, picture, quiet, banks24.
- The run is in tests/glasses/runs/sixteenth-217 (git-ignored). No sound reached the Mac: the 113 sound frames are logged as size and kind only, with no bytes.
- The glasses' log (glasses-log.txt) holds the lines sent while trial.py was away. It also holds the end of 216's boot ahead of 217's `R8-BOOT` line (line 175).
- The RAM log was read through 111 by rayneo-fe (rig run 20261213-050453-trial-217-ram). After `banks24 done` its last line is `R8-BOOT: reset: trial over`: the end the trial asked for. It has no fault, panic, assert or watchdog text.
- The phone's local phase at 18:01:45 (connect, voice open, Hey Kris) is the app's own return to 111. trial.py's last contact was the IDENT read at 18:01:43, which opens no microphone.

What 217 adds to 216:
- The serve window follows the phone. Every open for another kind, pickup or rate stops the graph in force (verified) and starts the asked one.
- The two-channel graph runs at the app's rate: rate 2 gives 60 ms packets, 16.7 a second.
- The set reply is printed per graph start.

## Result

**The window switched from mono to two channels on the phone's open and fed the app 632 two-channel packets with no loss. The owner did not record, so there is no listening verdict and no level comparison.**

1. The window opened at 17:57:17.7 (`D3 serve window open ms=143818`). Hey Kris's mono open attached 0.9 s later. A second mono open followed 2 s after that.
2. At 82 s into the window, the app closed mono and opened two channels (pickup around, rate 2). It was not the owner: the app's all-day recorder (全天智记) did it when a 5-minute mono rest ended. 111 had answered OPTIONS 5 just before the flash, and the bundle took that as a refusal (rayneo-fe).
   - `D3 serve detach n=2 packets=1306 ms=225347`
   - `D3 serve switch n=1 from=1 to=2 pickup=around ms=225650`
   - `D3 serve rate n=1 rate=2 frame_ms=60`
   - `D2 set reply id=1c selector=01 flags=00 len=44` (the Mode Set's answer, first time on the glasses), then `D2 set reply id=1c selector=01 flags=20 len=212`
   - `D3 first frame len=248 hex=000000f0214862685f41…`: the head's second word is 21486268 (01000000 in 216's 20 ms graph), and the TOC is 0x5f (config 11, stereo, code 3), as the SDK session expected. odd=0.
   - `D3 serve switched n=1 ch=2 took=232 result=0 ms=225880`, `D3 serve attach n=3 ms=225885`: 535 ms from the close to the attach.
3. The window ended on time during the two-channel part: `D3 serve end why=time ms=263819`. There was no switch back to mono.
   - Part 1, mono: 81,834 ms, 1363 frames (1364 due), 1339 handed, 24 drained (before the first attach), stamps 60/60/60.
   - Part 2, two channels: 37,941 ms, 632 frames (632 due at 60 ms), 632 handed, stamps 59/60/61, ap 53/59/67.
   - Total: 1995 frames, 1971 handed, opens 3, overrun 0, gaps 0, ts_gaps 0, waits 0, slow 0.
   - `D3 serve takeover alone ms=263857 result=0`: Alone took over a two-channel stream after a switch (first time).
4. Losses side by side (trial.py's `losses`): serve queue overrun 0, link soundDropped 0 (soundFramesMax 1), stream gaps 0. On the phone (rayneo-fe), per 10 s: 163, 167 ×7 mono packets, then 158 (the switch), then 168, 167, 166 two-channel packets. No sequence hole, no decode failure, no refusal, no mono fallback, no "sick" line in the window.
5. The owner was told at 17:57:35 but had not started Kris by the window's end. The recorder held 37.3 s of two channels; the app did not keep it ("说话太少"). So there is no who.file, and no level comparison per part. The owner gave no press after the window, and none on the picture page.

**Other steps:**
- **ladder:** ok, 47 s; one missing line, n=83.
- **capture0:** at 0x0b, 35 + 9 frames, then readback -5, as in 214–216.
- **stop:** ok, 6 parts.
- **ladder2:** ok, 28.7 s; one missing line, n=401.
- **The raise:** khz 196575, fast 11717, cmu60 0001ff02.
- **capture under the hold:** 66 frames in 4002 ms, stamps 60/60/60.
- **wfi:** ok, 15.1 s with the HiFi4 up.
- **stop2:** ok, 6 parts; the hold was released to 0x0b (cmu60 0001e702).
- **battery:** 73 %.
- **link:** 40 of 40 replies, 115 notifications/s, 77.1 kB/s.
- **picture:** drawn and right in memory; no press.
- **quiet:** 107 messages, 0 lost; Alone path.
- **banks24:** ok.
- **analog:** undone (-3), as since 212.

**New, small:** the clock line after the lowering read `khz=0 fast=0`. In 214–216 it read about 48,000 kHz. The mux sample shows the switch (0001ff02 → 0001e702) and the release returned 0. sysfreq_measure_khz returns 0 when 32 slow ticks do not fit within 30,000 fast counts, or when a read falls past the 32nd tick. A preemption during the measurement would do that. Every later step kept its timing (quiet: mic rates 16,009/16,001/16,015 Hz). It is a diagnostic line, and I will read it again in the next run.

## What it settles, first time on the glasses

- A graph switch inside a serve window, on the phone's own open: stop verified, 0x1c started at rate 2, the first frame taken, switched in 232 ms.
- The Mode Set's answer on 0x1c.
- The HiFi4's 60 ms two-channel packets, all handed and all on the phone in sequence. That is 16.7 a second through R8's link on the app's own connection, for 38 s.
- Alone taking over a two-channel stream after a switch.

## Not settled

- **The owner's listening and which slot is the wearer:** no recording was made.
- **A mono start after two channels in the same HiFi4 boot:** the window ended before 停止录音. stop2 and banks24 after it were fine.
- **The two-channel load for longer than 38 s.**

## Next

Flash the same 217 package again for the listening (trial 17). The image needs no change: every step on the glasses' side was right, and the window cannot be longer than 120 s without a new build (bsp/dsp.c caps it).

Before that flash, on rayneo-fe's side:
- The app clears a rest set by an earlier firmware's answer when a new IDENT arrives.
- The owner has Kris open and knows the steps before the flash, so that the whole 120 s go to their recording: about 10 s of their own voice, about 10 s of a video from another phone, then 停止录音.
