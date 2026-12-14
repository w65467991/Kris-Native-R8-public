# Fourteenth trial on the real glasses: 215 (084f48e, the serve step), 2026-12-12 21:10–21:16 China time

Facts from the real glasses:
- Package 0ed44ef6…f1d8, AP only, lens revision 105.
- Flashed from 111 at 21:08:55 and back to 111 by itself. No freeze, no long press.
- Battery 86 % at the flash, 85 % in the battery step, no charger, temples open.
- Started by rayneo-fe under the owner's standing word, with --trial-grace 180.
- trial.py from 537ebe6 (tests/glasses only; the image is 084f48e). Order: log, ladder, capture0, stop, ladder2, capture, serve, wfi, stop2, battery, link, picture, quiet, banks24.
- The run is in tests/glasses/runs/fourteenth-215 (git-ignored; 652 stream lines). n=83 and n=401 are missing as before, and n=529–547 are missing because trial.py was away for the serve window. The console is kept beside it as the session's scratch real-trial.log.
- **No sound reached the Mac.** The rig's SoundMask (live since 18:23) zeroes the bytes of every type-59 frame. trial.py 256f922 and later writes sound frames as size and kind only (112 in frames.jsonl, none with bytes), and writes no NAME.messages.

What 215 adds to 214 (docs/TRIAL-214-RESULT.md): the owner listens on the phone (their choice, 2026-12-12).
- After capture, under the 0x13 hold, the step {"d3":"serve","seconds":120,"ch":1} feeds the phone's ordinary mono open for 120 s. The packets are the HiFi4's 240-byte 60 ms Opus packets (TOC 0x5b, as 111's).
- trial.py lets go of the port after "D3 serve window open". The rig hands the glasses to the app in local mode, and Hey Kris opens {"rc":1}.
- The owner types 开始录音 / 停止录音 to Kris on the phone, plays the note back in 记忆, and answers with one press after trial.py has come back.
- The trial's 90 s link watch counts the window as alive (dsp_trial_serving(), dd56ace).

## Result

**The owner heard the HiFi4's sound on the phone and called it clear**: one press, and in their own words via rayneo-fe 「我按了一下了，能听清楚」.

The serve report, read after trial.py came back:

| field | value |
|---|---|
| why, error | time, 0 (the window ran its 120 s; the removal was verified) |
| window_ms | 120,002 |
| frames | **2000**: 60.0 ms a frame for two minutes |
| handed / drained / overrun | **1977** to the app's stream / 23 before the app's open / 0 |
| gaps, ts_gaps, waits | 0, 0, 0 |
| opens, takeover | 1; 0 (Alone took the still-open stream over after the window, as designed) |
| ap ms (min/mean/max) | 48 / 60 / 70 |
| stamp ms | 59 / 60 / 61, slow 0 |
| open_ms, attach_ms, end_ms | 149569, 151005, 269571 (glasses ms) |

- "D3 serve window open" reached the Mac at 2026-12-12T08:12:25.540-05:00 (21:12:25.5 China).
- The app attached 1436 ms later, at about 21:12:27.0 China. rayneo-fe's log has the app's reconnect at 21:12:26.9 and Hey Kris's open at 21:12:28.5.
- The window ended at about 21:14:25.5.
- So the DSP's sound reached the phone from about 21:12:27.0 to 21:14:25.5 China. Anything recorded later came from Alone.
- **The owner's recording lies inside that span.** who.file (rayneo-fe, numbers only) gives rec-20261212-211308:
  - start 21:13:08.028 China by the phone's clock, started through Kris;
  - end 21:13:42.224, so 37.2 s, one channel;
  - 372 steps of 100 ms: 155 above -50 dB, 172 below -90; the long silent run at steps 15–70 is before the owner spoke.
  - The phone's transcription found 6 sentences and 1 speaker (text not read), so the sound decodes as speech end to end.
  So what the owner called clear is the HiFi4's sound, through the stock's own encoder.
- Phone side (rayneo-fe):
  - the app's mic opened at 21:12:27.163, with the first packet 131 ms later;
  - it closed at 21:14:30.359, when trial.py's return took the link back;
  - 2028 packets of 240 B, none undecodable. The phone's "no sequence gaps" proves nothing here: a plain {"rc":1} stream carries no field 5 (the SDK session), so completeness comes from the count, 2028 = 1977 handed + 51 from Alone.
  The 51 packets beyond handed=1977 are the end of the window to the hand-back, about 3 s: Alone's takeover, as designed (its own packets, not the HiFi4's).

**The rest repeats 214**, on the real glasses again:
- capture0 at 0x0b: 33 frames in 4003 ms, stamp 60/115/323, ts_gaps 7; 8 in 1004 ms. readback -5.
- The raise before ladder2: mux 0001e702->0001ff02, "khz=196616 fast=11720 level=19", hold result=0. The copy at 0x13 is 15fa2039 = 15fa2039.
- capture under the hold: 66 frames in 4002 ms, stamp 60/60/60, slow 0, rung 16 ok; 16 in 1003 ms, stamp 59/60/61. capture done ok.
- wfi at 0x13 with the HiFi4 up: ok, 15119 ms.
- stop2 parts 1–6 ok, then the lowering: mux 0001ff02->0001e702, "khz=47994 fast=11717 level=11", hold release result=0.
- battery 85 %; link 40 of 40, 52 notifications/s, 34.8 kB/s, no damaged frames; picture drawn and right in memory, no press within the step; quiet 98 messages, 0 lost, path Alone; banks24.
- The trial state's sleeps=: 69, 81, 90, 112, 119, 139, 182 and 188 at the ladder, capture0, stop, ladder2, capture, serve, wfi and stop2 reports.

**First time on the glasses, all without a fault:**
- a 120 s HiFi4 capture;
- two threads on its packets;
- the link remade inside a step;
- the app connected to R8 in local mode (its connect messages taken as R8 was built to take them);
- the stock encoder's packets decoded by the phone;
- Alone at 0x13 with the HiFi4 up, for the seconds before trial.py came back;
- the link watch quiet through the window.

analog is still undone (-3, the DLL word), as in 212–214. BOOT2's PSRAM delays read 2b1/1a0 at this boot, against 2b1/1e0 in 213 and 214: its own calibration at each boot.

## Not settled yet

- ~~who.file~~: in, see above.
- The phone's transcript of the recording is empty (「整理：转写 0 句」): the owner typed 开始录音 and 停止录音 in one Kris conversation that stayed open, and the recorder leaves out what is said during a Kris conversation. rayneo-fe is changing that in the app (Kris ends the conversation after starting a recording).
- ~~The RAM log lines n=529–547~~: read through 111 by rayneo-fe (rig run 20261212-081948-trial-215-ram).
  - The sequence is "D3 serve attach n=1 ms=151005" … "D3 serve end why=time ms=269571", rungs 17 and 20 ok, and the summary as in the report.
  - Then "D3 pace n=2000 ap_ms=48/60/70 stamp=59/60/61 slow=0", the steps lines, "D3 serve takeover alone ms=269593 result=0" and "serve done result=ok errno=0 ms=120211".
  - One fault in the log itself: the takeover line was written into the middle of a steps line (two writers, one line). Reported to the SDK session.
- The sound beyond one listener's ear: one channel, no level numbers in this image.

## Next

The SDK session's next image, inside the approved plan (D3 proper):
- two channels (source 0x1c) through the same serve step, with a PCM levels step;
- lens revision 107, so that the app asks for two channels.
The design comes before any code, as for 215.
