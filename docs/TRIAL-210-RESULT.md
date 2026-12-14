# Ninth trial on the real glasses: 210 (7b6d9f6, audio-dsp D1-A), 2026-12-11 21:39–21:42 China time

Facts from the real glasses:
- Package 5b69399d…bb5, AP only, from 110 and back to 110 by itself. No long press.
- Battery 80 % at the start, no charger, temples open.
- Started by rayneo-fe under the owner's standing word.
- trial.py of the same tree (copy Kris-Native-R8-v210), default DSP_TRIAL order: log, ladder, stop, ladder2, wfi, stop2, battery, link, picture, quiet, banks24.
- The run is in tests/glasses/runs/ninth-210 (git-ignored). The console is kept beside it as the session's scratch real-trial.log; the RAM log was read through 110 by rayneo-fe (rig run 20261211-084238-trial-210-ram).

What 210 adds to 209 (docs/TRIAL-209-RESULT.md): the SDK session's D1-A, the fix for the freeze of 207–209.
- The stock's exchange at the HiFi4's sleep request and at its wake.
- No M55 access to HiFi4 memory while it may sleep: interrupts masked, AON semaphore 0, CMU+0x1e0 & 0x920492 == 0, request byte zero; a refusal returns at once.
- Probes after the hold in the order slp, tunnel, control, dram, ics; ICS read unguarded, as the stock does, then its state line.

## Result

**The freeze of 207–209 is fixed.** The DSP's whole start ran on the real glasses for the first time, the HiFi4 slept and woke 79 times, every guarded access that met a sleeping HiFi4 was refused without harm, and the chip stayed up to the trial's end.

**ICS is settled.** "probe ics ok value=be5be5be" then "probe ics state cmu1e0=0092f492 slp=81": the load returned while the HiFi4 slept (status 0x900000 and bit 7 of the sleep byte set). ICS needs no fence.

**New finding: the stop fails its readback** (no freeze). See below; it is the SDK session's to read in the stock.

## Timeline (glasses ms)

| ms | what |
|---|---|
| 55920 | first ladder request: no-WFI on; tcm denied=0 |
| 56229–76260 | rungs 1–7 ok; rung 2 image crc 6cfdcdbf as wanted, entry 1bc00460 |
| 76305–77624 | sleep irq n=1..4 (act=ret) and wake irq n=1..3 alternate; cmu1e0=0092f492 slp=81 on each line |
| 78274 | hold begin (15 s); wake irq n=4 at 78276 |
| 93422 | hold end: the 15 s with a sleeping HiFi4 lived, as in 209 |
| 93722 | probe slp ok 81 |
| 94023 | probe tunnel ok 00000003 |
| **94324** | **probe control asleep** (209 froze here with a plain read) |
| 94625 | probe dram asleep |
| **94927** | **probe ics ok be5be5be; state cmu1e0=0092f492 slp=81** |
| 95228 | rung 8 ok; words d tcm denied=2 rx=0 ret=0 diag=2 |
| 97567 | rung 9 ok (smf_ready, snapshot 9: control block "unavailable=asleep", ICS dumped in full) |
| 100879 | rung 10 result=none (no message in its wait) |
| 102889 | ladder done result=ok ms=46967 rungs=10; trial record sleeps=69 |
| 105030–116901 | stop parts 1–5 ok; part 6 stop-readback errno=-5 |
| 118910 | stop done result=stop-readback errno=-5 parts=6 |
| 121170–136321 | wfi: 15 s of WFI with the HiFi4 still voted asleep (cmu1e0 0092f492, p7=1, n7=78, n78=79 constant): ok |
| — | ladder2 refused -5, stop2 refused -19, banks24 refused -16 (the DSP stays down after the failed stop) |
| — | battery ok (78 %), link ok (40 of 40, 84 notifications/s), picture drawn and right in memory (the owner did not press: "no answer"), quiet: mic path Error, DSP down -19, 0 messages |
| 08:41:35 EST | the phone loses the glasses: the trial's own end |
| 08:42:20 EST | 110 connected; 08:42:38 RAM record read |

words d stayed rx=0 ret=0 for the whole run: no refusal inside one of the stock's windows. All three denials were diagnostics (diag=3).

## The stop readback

Part 6 printed "D3 stop reason=stop-readback errno=-5 codec=blocked reset=000041ad/0/400 banks=ffff0000/07f80000/43ff4000 axi=free".

Each term of reset_and_banks_off() against the values of the stream (glasses ms 114575 and 116907):

| term | value | |
|---|---|---|
| PSC+0x180 & 0xa == 0 | 000110f5 | ok |
| AON+0x148 banks 32–39 | 07f80000 | ok |
| AON+0x144 banks 32–39 | ffff0000 | ok |
| PSC+0x16c retention | 43ff4000 | ok |
| PSC+0x174 bit 4 | 000e31bf | ok |
| **CMU+0x1e0 & (0x20492 \| 0x900000) == 0** | **0092f492** | **fails** |
| AON+0xc8 bit 10 vs reset_held | 000041ad | not judged here |

cmu1e0 read 0092f492 in all six stop parts: the HiFi4 was asleep when the stop began, and once it is in reset no wake comes to clear its votes and status. Either the stock clears CMU+0x1e0 in its stop (or wakes the HiFi4 first), or the readback expects too much of a HiFi4 that was asleep. The RAM log adds, at stop part 1, "rx_vq: freeing non-empty virtqueue" and "tx_vq: freeing non-empty virtqueue" (the trial record has unsent=1).

## Next

- The SDK session reads the stock's stop for a sleeping HiFi4 and fixes the stop; that image is 211.
- Then the microphones through the DSP (quiet) and the second start (ladder2, stop2) can be tried; banks24 last as before.
