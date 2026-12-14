# Seventeenth trial on the real glasses: 217 again (c58c509), 2026-12-14 15:53–16:01 China time

Facts from the real glasses:
- **Package:** the same as the sixteenth trial: 0aaaf0dd…e922, AP only, lens revision 107.
  - nuttx_ap.bin b2fb36d3…039e, KRIS-NUTTX/217, TRIAL 600S.
- **A refused first attempt.** At 15:47 the rig refused the flash: the phone said the glasses were in the charging box (rig run 20261214-025030-flash).
  - trial.py waited, met 111 at 172 s and stopped: "nothing to do here". That run's folder, runs/seventeenth-217, holds only the lens pages.
  - The refusal did not use the admission. The rig marks it used only when the phone accepts.
- **Timeline of the second attempt** (rig run 20261214-030438-flash):
  - 15:53:14 the phone started the transfer.
  - 15:54:24 the glasses rebooted into 217.
  - 15:55:11 the phone's own check failed, as expected for a trial image, and the port opened for trial.py.
  - 15:55:12 trial.py was on the link. KRIS-NUTTX/217 answered with 571 s left.
  - 16:01:03 the link went down: the trial ended by itself.
  - 16:01:37 111 was back. The rig confirmed 111 at 16:04:38, OtaValidationConfirmed true.
  - No freeze, no fault, no long press.
- **Battery:** 88 % at the flash, off the charger, temples open, out of the case. 87 % at the battery step.
- **The app:** app 19, bundle 2026.12.13-1 (b440994, rayneo-fe). A first refusal of an open now gets one ordered reopen, and a rest ends on a new IDENT.
- **trial.py:** branch r217-run 5a7390f, as in the sixteenth trial. Same order of steps.
- **The run's files:** tests/glasses/runs/seventeenth-217-2 (git-ignored).
  - No sound reached the Mac. The 118 sound frames (business 0d) are logged as size and kind only. The 1060 frames logged with data are the control and log businesses 10, f0, f3 and 0f.
- **The RAM log:** read through 111 by rayneo-fe (rig run 20261214-030515-trial-217c-ram). Its newest entry is `R8-BOOT: reset: trial over`, the end the trial asked for. It has no fault, panic, assert or watchdog text.
  - `tcm denied=4 diag=4` is the same as in the sixteenth trial.

## Result

**The serve window ran two channels for 118 s at 60 ms. All 1969 packets were handed to the app, and the phone got them all in sequence. The owner did not record, so there is still no listening verdict.**

1. **The window opened** at 15:57:06.6: `D3 serve window open ms=143983`.
2. **The switch to two channels**, 1.6 s later, came from the phone's open: the all-day recorder (全天智记) with Hey Kris, pickup around, rate 2. No mono open came first. This time the first open was answered with 0, with no refusal, no rest and no fallback (rayneo-fe).
   - `D3 serve switch n=1 from=1 to=2 pickup=around ms=145624`
   - `D3 serve part n=1 ch=1 ms=1644 frames=27 handed=0 drained=27`: the mono graph's 27 frames before any open were drained, as designed.
   - `D3 serve rate n=1 rate=2 frame_ms=60`
   - `D2 set reply id=1c selector=01 flags=00 len=44`, then `flags=20 len=212`: the Mode Set's answer, as in the sixteenth trial.
   - `D3 first frame len=248 hex=000000f07e967c005f41…`: the head's second word is 7e967c00, a third value after 01000000 (216) and 21486268 (217's first run), so it changes per start. Nothing tests it (SDK session). TOC 0x5f41, as before.
   - `D3 serve switched n=1 ch=2 took=221 result=0 ms=145843`, then `D3 serve attach n=1 ms=145847`.
   - On the phone (rayneo-fe): mic open at 15:57:08.283, OPTIONS answer 0 at 15:57:08.542, first packet 402 ms after the open.
3. **The window ended on time** at 15:59:06.6, inside the two-channel part: `D3 serve end why=time ms=263988`, window 120,005 ms.
   - Part 2, two channels: 118,148 ms; 1969 frames, which is 1969 due at 60 ms; 1969 handed. Stamps 59/60/61, ap 48/59/72.
   - Total: 1996 frames, 1969 handed, 27 drained. opens 1, overrun 0, gaps 0, ts_gaps 0, waits 0, slow 0, odd 0, refused 0.
   - The bytes add up: 27 × 240 + 1969 × 248 = 494,792, the report's `bytes` (checked by the SDK session too).
   - `D3 serve takeover alone ms=264026 result=0`.
4. **Losses side by side** (trial.py's `losses`):
   - serve queue overrun 0;
   - link soundDropped 0 (soundFramesMax 1);
   - stream gaps 0 and ts_gaps 0.
   - **On the phone** (rayneo-fe): 2019 packets in 121.1 s, steady 166–168 per 10 s, no sequence hole. The close line reports nothing missing (缺), with no decode failure and no sick line.
   - The 2019 packets are the window's 1969 plus about 50 from Alone. Alone took over at 15:59:06.6, and the relay switch came at 15:59:09.8: 3.2 s at 16.7 a second.
5. **No recording kept.** The owner was called at 15:54:47, on the first IDENT after the reboot. That was before the serve step, so the window passed before they acted (rayneo-fe).
   - The all-day recorder held a 112.7 s segment and dropped it by its own rule. It counted 7 s of speech, and counted the glasses as not worn, because R8 sends no wear state.
   - So who.file has nothing for this window.
6. **Before trial.py's relay** (15:54:46–15:55:12), the app had 25 s on 217's own path: answer 0, 424 packets in 25.4 s, and a mono → voice reopen at the switch. This was outside the serve step.

**Other steps:**
- **ladder:** ok, 47.0 s; one missing line, n=83.
- **capture0:** at 0x0b, then readback -5, as in 214–217.
- **stop:** ok, 6 parts.
- **ladder2:** ok, 28.7 s; one missing line, n=401.
- **The raise:** khz 196,629, fast 11,720, cmu60 0001ff02.
- **capture under the hold:** ok, stamps 60.
- **wfi:** ok, 15.1 s with the HiFi4 up.
- **stop2:** ok, 6 parts.
- **The lowering:** `D2 sysfreq clock khz=47989 fast=11716 level=11`, cmu60 0001e702, release result 0. The sixteenth trial's `khz=0` did not come back. It was one interrupted measurement, and sysfreq_measure_khz needs no change.
- **battery:** 87 %.
- **link:** 40 of 40 replies, 50 notifications/s, 33.8 kB/s, no damaged frame.
- **picture:** drawn and right in memory; no press.
- **quiet:** 109 messages, 0 lost; Alone path; mic rates 16,003/16,003/16,016 Hz.
- **banks24:** ok.
- **analog:** skipped (`analog_skipped` 1). The sixteenth trial's start ended it `undone`, and the boot rule leaves the step out after a start that had not ended well (bsp/boot.c:698). The radio is not set as the stock's in either case, so the run gives no result about rssi, range, rate or drops.

## What it settles, first time on the glasses

- **The two-channel load:** 118 s of the HiFi4's 60 ms two-channel packets through R8's link on the app's own connection, with no loss anywhere. That is the whole window less the 1.6 s before the phone's open. The sixteenth trial ran it for 38 s.
- **A first open that is two channels:** the window started mono, switched once, and stayed on two channels to the end.
- **The app fix b440994 on our image:** answer 0 on the first open, so no rest.

## Not settled

- **The owner's listening and which slot is the wearer:** no recording was kept, again.
- **A mono start after two channels in the same HiFi4 boot:** the window ended before any 停止录音.

## Next

The image needs no change for the listening. rayneo-fe will start the recording from the Mac at the window's start, so the owner only has to speak and play the video. That needs a new admit-trial for the same package.

Two things to settle before that flash:
- **When to call the owner:** call them when `D3 serve window open` arrives, not on the first IDENT after the reboot. trial.py streams that line live, and I pass it to rayneo-fe.
- **The wear state:** the all-day recorder drops a segment when the glasses count as not worn. R8 sends no wear state. If the Mac-started recording goes through the same recorder, it needs to keep the segment regardless, or R8 has to report the wear state. rayneo-fe decides which on the app side.
