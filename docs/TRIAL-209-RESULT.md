# Eighth trial on the real glasses: 209 (7cda7a1, second DSP diagnostic), 2026-12-11 16:55–17:04 China time

Facts from the real glasses:
- Package 6313e77d…673c, AP only, from 110 and back to 110.
- Battery 72 %, no charger.
- Started by rayneo-fe under the owner's standing word.
- trial.py of the same tree (copy Kris-Native-R8-v209), default DSP_TRIAL order: log, ladder, stop, ladder2, wfi, stop2, battery, link, picture, quiet, banks24.
- The run is in tests/glasses/runs/eighth-209 (git-ignored). The console is kept beside it as the session's scratch real-trial.log.

What 209 adds to 208 (docs/TRIAL-208-RESULT.md):
- From the first ladder request on, the M55 idles without WFI.
- After the HiFi4's first sleep request: a 15 s hold with watch lines every 500 ms, then one-read probes of HiFi4-side memory.
- The "wfi" request: 15 s of WFI with the DSP up.

## Timeline (glasses ms)

| ms | what |
|---|---|
| 58525 | first ladder request: no-WFI on |
| 58532–78864 | rungs 1–7 ok (the same as 208 to the ms, within a few) |
| 78895 | name service smf_m55c0_hifi4 at 0x402 |
| **78907** | **the HiFi4's first sleep request: cmu1e0 0000f000 → 0092f492, sleep byte 0x81 (mode 1, retention)**; its wake masks m0=0 m1=10000080 m2=00009040 m3=0 |
| 80874–96020 | the hold: 30 watch lines, all alike (see below); the radio's TX counter climbs from 2190 to 2374; the watchdog is counted and fed; tick runs at 16384/s |
| 96022 | hold end; probe sleep byte 0x212fffe9: ok, 0x81 |
| 96323 | probe tunnel slot 0x23c00220: ok, 3 |
| **96625** | **"probe control addr=20afffa0 begin": the last line** |
| about 115000 | the phone reports the glasses gone (16:56:10.73 China) |
| — | no advertising, no notice, no reset for 7 minutes |
| 17:03:15 China | the owner's long press (they went straight to it) |
| 17:03:32 China | first advertisement; 17:03:35.35 IDENT GLASSLYCFW-IO/110; 17:03:59 RAM record read: empty (the long press clears it, as in 207 and 208) |

The watch line through the hold: cmu1e0=0092f492, cmu194=00007a0e, cmu90=0, psca8=000042f0, psc168=0000ffc1, psc16c=03ff0000, psc174=000e31bf, aon148=0, p7=1 (IRQ 7, the HiFi4's wake, pending all along and never served), p12=0, p78=0, n78=1.

## What it says

- **Not time.** The radio and the M55 lived 17.7 s past the request; in 208 the death came 4.3 s after it.
- **The read.** The chip stopped at the instant the M55 read HiFi4 memory (the control block, 0x20afffa0) while the HiFi4 slept in mode 1. The M55 never set that memory up for retention (banks 32–39: AON+0x144 high bits, PSC+0x174 group bit) and never served the wake (IRQ 7). 208 died at the same read: rung 9's snapshot reads the tunnel slot, then 0x20afffa0, then ICS, with no line in between, so its last line "rung=09 begin" hides the same stall (the SDK session, after reading 117be98's trial_ladder). 207 died at the end of the ladder at boot, the same place.
- **WFI not needed.** The freeze came with the M55 spinning. The wfi step was never reached, so 209 neither proves nor rules out a second, WFI-borne way. The first way is enough to explain 207, 208 and 209.
- **Nothing ends a stalled read.**
  - The watchdog was counting right up to it, and yet 208 and 209 never reset (13 and 7 minutes).
  - A load that never completes holds the M55, so line 10 is never taken, and the SP805's second expiry does not reset this chip, or its reset needs the bus.
  - So no guard that runs on the M55 or through its bus can end this. The rule has to be that the read never happens.
- Which mechanism is open: (A) banks 32–39 powered down because retention was never set, or (B) the HiFi4's side of the bus clock-gated in its sleep whatever the RAM setting. The stock sets retention only inside its IRQ 78 handler, after the HiFi4 already sleeps, which speaks for (B); under (B) retention alone cures nothing.
- IRQ 7 (the HiFi4's wake) was pending from 2.4 s after the request to the end: the HiFi4 wanted to wake at once and stayed parked only because nobody served it. With the exchange it will wake and ask for sleep again whenever it idles, at moments we do not choose.
- The stock reading (the SDK session, stock-audio-study parts 13–14) has the stock M55, at a mode-1 request, set retention for banks 32–39 and arm IRQ 7. At the wake it clears its bits in CMU+0x1e0 and sets CMU+0x194 bit 10. Ours did none of that.

## Next

- The image after 209: the SDK session's full sleep/wake exchange as the stock does it:
  - retention at the request;
  - the IRQ 7 wake service with the two CMU+0x1e0 clears and CMU+0x194 bit 10;
  - the IRQ 79 re-ring rule.
- The other half of the same fix: no M55 access to HiFi4 memory or ICS while the HiFi4 is asleep, without a race (it can fall asleep between a test and a read). Candidate: AON semaphore 0 with interrupts masked (the HiFi4 takes it before it arms its sleep bits), test CMU+0x1e0 & 0x920492 == 0, access, release; asleep → defer or ring and wait. To be confirmed by the SDK session's reading part 15 (every stock access to HiFi4 memory and what keeps the HiFi4 awake there) before any image.
- Open for that image:
  - which block backs ICS (0x23c1d000): unknown; no read of it after a sleep request has completed or failed. It sits in the 0x23c00000 aperture, whose slot and radio descriptors read fine during the sleep, right after the 16 KiB the stock ties to shared block 0. PSC+0x168 read 0000ffc1 (not the stock's mode 2 for block 0, item C4 of part 14), so C4 is neither implicated nor cleared; ICS reads go behind the same rule until a run shows them safe;
  - the two other start-up items, C5 and C9.
- The wfi step stays in the order: once reads are safe, it measures the WFI side.
- Both 208 and 209 came back only by the owner's long press (13 and 7 minutes): nothing on the chip resets it from a stalled read.
