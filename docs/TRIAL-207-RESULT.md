# Fifth trial on the real glasses: 207 (0992f57), 2026-12-11 11:45–11:54 China time: FAILED

These are facts from the real glasses. The package was 9c3420f7…78d5, AP only, from 110 and back to 110. Battery 96 %, no charger, temples open. The trial was started by
rayneo-fe under the owner's standing word (「以后都不用我同意，你们自动就好了」, typed in rayneo-fe's session). The owner had chosen to skip 206 and try 207 directly
(「等207一起呗」), so this run was meant to cover 206's steps and the DSP's d3 step at once.

## Timeline (China time; glasses' ms since boot from the heartbeat frames)

| time | boot + | what |
|---|---|---|
| 11:45:4x | | flash done, reboot into 207 |
| 11:46:07.4 | 4.6 s | phone connected. IDENT KRIS-NUTTX/207 rev 107, DIAG "boot 4 s, 1.02 MiB free", OTA type 1 Confirmed false |
| 11:46:07.5 | 4.7 s | the app asks for the plain mono voice stream (`{"rc":1}`). **No mic packet ever came** |
| 11:46:12.4 / 17.4 | 9.6 / 14.6 s | heartbeats 0xA7, lens lit |
| 11:46:19.0 | 16.2 s | lens off, 0xA9 cause 4 (idle; nobody touched it) |
| 11:46:22.4 | 19.6 s | heartbeat 3. **The last frame from the glasses** |
| 11:46:27.7 / 37.7 | 24.9 / 34.9 s | OTA queries, no answer. Heartbeat 4 (24.6 s) never came |
| 11:46:44.5 | 41.7 s | link lost (supervision). No advertising afterwards (Mac scans at 11:50:49 and 11:51:40 heard nothing) |
| about 11:54 | | the owner folded the temples and held the button (PMU key-hold reset), thinking the glasses were dead |
| 11:54:33–35 | | 110 advertises and connects. Rig DONE, OtaValidationConfirmed true |

trial.py never met 207. The rig held the port until the link was already dead. 110 found **no trial record in RAM**, because the key hold had cut the power.

## What it shows

- The radio died between boot+19.6 s and +24.6 s, and the AP lived. The 8 s watchdog (fed by three threads) did not fire in the following 7+ minutes, and the
  600 s trial timer had not yet come due when the owner reset it.
- 206 (fca8ea2), with the same crown and OTA code but without the DSP, ran the full 10 minutes on the same glasses right afterwards, radio and lens fine
  ([TRIAL-206-RESULT.md](TRIAL-206-RESULT.md)). The app asked 207 for mono, not for two channels. So the cause is 207's DSP start.
- In every emulator run, rung 2 stopped the ladder at once (the emulator's NOR holds no real DSP image). On the glasses, rungs 3–11 ran for the first time.
- The SDK session (固件SDK及开发者公约开发) gives these times from the code: ladder from about boot+4.5 s; CPU release (rung 5) at about +9 to +12 s; rung 6's
  10 s table wait or the later rungs end at about +19 to +22 s, which is where the stop (rung 11) runs. Its ranking, first: the stop path, specifically the
  sleep-deregister words CMU+0x94 = 0xfc0, CMU+0x1e8 = 0xfc0, CMU+0x9c = 0x00300030. If the radio core's doorbells to the AP share those registers, a cleared
  pending bit loses a transport event, and the host waits forever with the AP alive. Then the clock-off/reset words, CMU+0x20 left at 0x0c000000, and
  a hardware lock (AON+0x100, CMU+0xc0) left taken by the DSP at its reset. The stock analysis is Part 11 (in work).
- No mic packet before the link died: this is by construction. The D3 worker serves no voice request before the ladder has qualified, so it is not a symptom.

## What changes

- 207 is not flashed again. `--dsp` stays what 207 was until the cause is known.
- The next DSP image (`--dsp-trial`, audio-dsp) does nothing of the DSP at boot. trial.py asks for the ladder (`{"d3":"ladder"}`) after its log step,
  then for the stop (`{"d3":"stop"}`) as a separate step in four streamed parts. Each rung and part sends "begin" before its first store, its result,
  the shared words, then a 2 s pause and a beat. So the last line the phone has names the step that killed the link.
- Main, behind `--dsp`: after the d3 step has begun, no phone link for 90 s ends the trial early, with 「试用中断，正在回到原来的系统」 on the lens.
- Before every trial the owner is told: a dark lens with no link is part of the 10 minutes and is to be left alone.
