# Fifteenth trial on the real glasses: 216 (a92b639, two channels), 2026-12-12 23:36–23:41 China time

Facts from the real glasses:
- Package e7a7341b…42bf, AP only, lens revision 107.
- Flashed from 111 at 23:35:52. Back to 111 by the trial's own end at about 23:41:02, the reboot; seen at 23:41:41. No freeze, no long press.
- Battery 74 %, no charger, temples open. The app is App 19 (0.8.4 (19)), checked by rayneo-fe from its connect.
- trial.py of the same tree. Order: log, ladder, capture0, stop, ladder2, capture, serve; the rest did not run (see below).
- The run is in tests/glasses/runs/fifteenth-216 (git-ignored). No sound reached the Mac: sound frames logged as size and kind, no .messages.
- The RAM log was read through 111 by rayneo-fe (rig run 20261212-104451-trial-216-ram), and the phone's own log has the lines sent while trial.py was away.

What 216 adds to 215: two channels. At lens revision 107, App 19 takes KRIS-NUTTX/ for ours. The serve window {"d3":"serve","seconds":120,"ch":2,"pickup":"around"} uses the HiFi4's stereo source 0x1c: Mode Set before the Add, 248-byte FIFO frames, 20 ms packets, 50 a second.

## Result

**The window ended 2.6 s in, by our own rule, and the trial ended 95 s later, also by our own rule. Nothing faulted.**

1. At the window's open the app's only mic holder was Hey Kris (voice). So its open was {"rc":1,"flags":1}, mono with flags, at 23:39:27.104. The two-channel open comes only when the recorder holds the mic, as a close and reopen. The owner had not been told the window was open, and had typed nothing.
   - A one-channel open in a two-channel window ended the window: "D3 serve end why=channels ms=151083".
   - The summary: frames=130 handed=0 drained=130 overrun=0 bytes=32240 gaps=0 ts_gaps=0 opens=0; pace ap_ms 11/19/37, stamp 20/20/20, slow 0.
   - Then "serve done result=error errno=-125 ms=2805".
   - Alone took the app's mono stream over.
2. From then on dsp_trial_serving() was false. The trial's 90 s link watch counted from the app's last ATT write (23:39:27.1), because a listening app writes nothing. The BLE RX counter kept rising (3765 → 5783 between +182 s and +242 s).
   - The RAM log: "trial: no link for 90 s after d3, ending", then "R8-BOOT: reset: trial over".
   - No fault, panic, assert or watchdog text.
   - Packets stopped at 23:41:02.2 and the link dropped at 23:41:08.9.

**What it settles, first time on the glasses:**
- The stereo source 0x1c starts under the 0x13 hold (licence status 0) and runs at real time: 130 frames in 2.6 s, every stamp 20 ms, no gap.
- Its FIFO frames are 248 bytes, no odd frame among the 130. The head is 000000f0 01000000, then the Opus packet with TOC 0xbc (config 23, CELT wideband 20 ms, stereo, code 0). The first frame came 35 ms after the start.
- Alone served the app's tagged mono stream for 93.5 s at 0x13 with the HiFi4 up: 1559 packets, 0 undecodable, all with field 6.
- 214's two arms again:
  - capture0: 35 frames in 4 s;
  - the raise: khz 196557, fast 11715;
  - capture under the hold: 66 frames in 4002 ms, stamps 60/60/60.

**Not settled:**
- any two-channel packet on the phone;
- the link at 50 packets a second;
- the takeover of a two-channel stream;
- which slot is the wearer;
- the owner's ear on two channels;
- the HiFi4's answer to the Mode Set before the Add. smf.c logged only the first four Set answers of a boot, and the two capture steps used them up. Fixed in 217: a count per graph start.

## Fixes for 217

- **Mine (b0850d7, branch sysfreq):** the link watch also counts the controller's Number Of Completed Packets for our handle as the phone's life. A listening app's link layer acknowledges our notifications; a gone phone completes nothing. tests/bt has the case, which fails without the change.
- **The SDK session's:** a one-channel open in a two-channel window is "parked" and the window goes on. The stream is open and answered but gets no packets. A close detaches it, and the recorder's two-channel open attaches as before. The cost while the window is open: Hey Kris hears nothing, for at most 120 s; typed requests to Kris work.
- **The prompt:** rayneo-fe tells the owner the moment the app reconnects in the window. The lens page is already shown before trial.py lets go.
