# Seventh trial on the real glasses: 208 (117be98, DSP diagnostic), 2026-12-11 14:27–14:47 China time

Facts from the real glasses:
- Package 0b354ce0…b535, AP only, from 110 and back to 110.
- Battery 83 %, no charger.
- Started by rayneo-fe under the owner's standing word. The owner was told to leave a dark lens alone.
- trial.py of branch r208 (94b26bf), default DSP_TRIAL steps.
- The run is in tests/glasses/runs/seventh-208 (git-ignored). The phone's line stream is in ladder-lines.txt.

## Timeline

Glasses time is ms since boot. trial.py met the glasses at about 51 s glasses time, 01:33:24 EST.

| glasses ms | what |
|---|---|
| 55071 | ladder requested; words a/b/c (bt tx 1794) |
| 55378–75407 | rungs 1–7 ok: image, copy, power, script/reset, table and geometry, virtio up (ids 1/2, features 7, status 04) |
| 68427 | from rung 4 on: psca8 4bff → 02f0, sleep byte readable (00) |
| 70756 | rung 5: aonc8 41ad → 45ad |
| 75440 | name service: smf_m55c0_hifi4 at 0x402, result 0 |
| **75452** | **the DSP's first sleep request (IRQ 78): cmu1e0 0000f000 → 0092f492, sleep byte 0x81** |
| 77715 | rung 8 (smf bound) ok; psca8 02f0 → 42f0; bt tx 2035, TX ring idle (free 3, head 0) |
| **79723** | **beat, "rung=09 begin" (smf ready wait): the last line** |
| about 99000 | the phone reports the glasses gone |
| — | no 90 s notice on the lens, no 600 s end, no watchdog reset, no advertising for about 13 minutes |
| 14:47:2x China | the owner's key-hold restart (they went straight to it); advertising at 14:47:27, IDENT GLASSLYCFW-IO/110 at 14:47:53 |
| 14:48:29 China | RAM record read through 110: empty, as with 207 after the key-hold restart |

## What it says

- The start is good up to the point where the HiFi4 runs its own program. Rungs 1–8 all returned ok on the real chip for the first time.
- Everything stopped about 4.3 s after the HiFi4's first sleep request and about 2 s after rung 8. That means the radio, and also the M55:
  - the 90 s link watch (Bluetooth thread, the M55's timer) never fired;
  - the trial's 600 s end never came;
  - the 8 s watchdog never reset the chip.

  So the M55 was not running and its watchdog was not counting. The owner pointed this out during the trial.
- That undoes 207's reading "the AP lived". 207 died at the same place, the end of the ladder at boot, and the same reading fits it.
- Ruled out as the cause: the stop (not run), banks 24–31 (not touched in 208), our HCI TX ring (idle, not stuck), the voice stream (not open).
- Prime suspect: the HiFi4's sleep request and our answer to it. bsp/dsp.c sleep_irq() only clears CMU+0x94 bit 0x800 ("no wake negotiation"); the stock's hal_cmu_hifi4_sleep_register takes a CP wake lock. CMU+0x1e0 looks like per-core sleep votes in 3-bit groups (our deep-sleep path ORs 0x249 = bit 0 of each group; the request set 0x492 and 0x920000). 208 has DEEP_SLEEP=0: the M55 idles with a plain WFI, SLEEPDEEP clear.
- The key-hold restart clears the RAM record. A wake that keeps the record must not need that restart. The phone stream is the record that survives: keep every diagnostic line streamed.

## Next

- The SDK session (固件SDK及开发者公约开发) is asked what the stock does on the HiFi4's sleep request (IRQ 78), and who writes CMU+0x1e0.
- A guard that does not need the M55 awake. The proposal for the next diagnostic (209), main line: while the DSP is up, the M55 idle never executes WFI. If the freeze needs every core idle, it goes away. If the radio still dies, the M55 stays awake to show the notice, and its soft reset keeps the RAM record.
- After the sleep request, a line every 500 ms (cmu1e0, psca8, sleep byte, bt tx) until the next rung.
- One change per trial: no-WFI first, unless the stock's answer is short and clear.
