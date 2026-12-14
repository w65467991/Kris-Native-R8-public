# Sixth trial on the real glasses: 206 (fca8ea2), 2026-12-11 12:01–12:05 China time

Facts from the real glasses:
- Package 2b66acc2…9567019, AP only, from 110 and back to 110.
- Battery 94 %, 34 °C, no charger.
- Run right after 207's failure ([TRIAL-207-RESULT.md](TRIAL-207-RESULT.md)), to split 206's code from 207's DSP start.
- Started by rayneo-fe under the owner's standing word. The owner was told to leave a dark lens alone.

## Timeline (China time)

| time | what |
|---|---|
| 12:01:49 | phone connected, IDENT KRIS-NUTTX/206 rev 105; trial.py takes the glasses 112 s after its own start |
| 12:01:5x–12:04:2x | every step (below) |
| 12:04:2x | trial.py asks 206 to end the trial; RAM log ends with `R8-BOOT: reset: trial over` |
| 12:04:59–12:05:00 | 110 back: link, IDENT GLASSLYCFW-IO/110, rig DONE, OtaValidationConfirmed true |

## Results of trial.py (runs/fifth-206/results.json)

| step | result |
|---|---|
| record | ok: 206, TRIAL 600S, commit fca8ea2, 569 s left when met |
| battery | ok: 94 %, cells 4411/4415 mV, 35/33 °C, no charger |
| link | ok: 40 of 40 replies, MTU 515, 2M PHY both ways, 147 notifications/s, 74.9 KB/s, 0 damaged frames |
| picture | ok: drawn and right in memory; 8.6 mA with the lens on (6.6–11.2) |
| quiet | ok: 97 messages, 0 lost |
| wearer | ok: 157 messages, 0 lost |
| crown | **no**: toward the lens −1465 counts in 5 clicks (about −293 each), 0 steps; back +1794 (about +359 each), 2 steps (see below) |
| dark | ok: lens off, head raise seen (−35° → 57°), 4.3 mA |
| other | skipped: nobody else there |
| presses | ok: double click and hold |
| light | ok: 8.7 → 1.6 lux under the hands, brightness one step down |
| fold | no: folded seen, opened not seen within the step (the owner had been told not to fold; no fault shown) |
| analog | "undone" as designed |
| back | ok: GLASSLYCFW-IO/110 |

The radio and the lens were fine for the whole trial. So 207's death is its DSP start, not 206's crown or OTA code.

## The crown

The RAM log's crown lines show the accumulator: −57, −94, −321, −270 toward the lens, never reaching −375, and cleared between the clicks.
Back, two clicks gave steps. 206 uses the stock's rule ([input.md, After trial 205](hw/input.md#after-trial-205)):
- a step needs 375 counts within one movement;
- the sum is cleared after a pause of more than 200 ms, on a sign change, and in the 120 ms after a step.

A single gentle click of about 300 counts therefore gives no step. That is the stock's code, so 110 should behave the same.

trial.py's crown step asks for five single clicks, and that test cannot pass the stock rule. A continuous turn would produce steps.

Open: does one gentle click move the list on 110? The owner has been asked. If it does, 206 differs from the stock somewhere, and the crown is looked at again. If it does not, the crown is done and the trial step changes to a continuous turn.
