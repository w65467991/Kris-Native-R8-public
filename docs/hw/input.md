# Crown, button, fold sensor, light sensor, automatic brightness

Driver: `firmware-rewrite/bsp/input.c`, interface `input.h`. Tests: `firmware-rewrite/tests/display/` (one set for display and input).
PROVEN, LIKELY, UNKNOWN and "recorded" mean the same as in `docs/hw/display.md`. Reference: stock 1.0.4.12.
Trial 201 exercised the crown probe, button, light sensor and VSENSOR on the glasses. Trials 203 and 204 confirmed the crown probe and button separately from rotation.

`input.c` also holds the helpers that other areas use: pads, GPIO and its interrupt, I2C, PMU registers, milliseconds, locks (`io_*`).

## 1. Pins and buses

| Signal | Pin | Setup in the stock | Interrupt |
|---|---|---|---|
| fold sensor (hall) | 0x00 | input, no pull. High = folded | level, 164 ms debounce |
| crown button | 0x01 | input, pull **down**. Low = pressed, so the board drives it high | level low, debounced |
| crown motion | 0x4e | pad not touched. Low = motion waiting | falling edge |
| crown reset | 0x51 | output. High = running | - |
| I2C bus 0 | 4, 5 | function 2, pull up | polled |
| I2C bus 1 | 0x2e, 0x2f | function 2, pull up, 0x40086048 bit 2 | polled |
| I2C bus 2 | 0x1e, 0x1f | function 4, pull up | polled |

All PROVEN. GPIO interrupts of all three banks share line 2 (NuttX 18). `io_irq_attach()` registers handlers for the shared dispatcher.
I2C is the usual DesignWare block (LIKELY from its register layout) at 0x40006000, 0x40007000 and 0x40075000; 400 kHz. Register and pad layout: top of `input.c`.

**Reads of more than one byte** (`hal_i2c_mst_read` 0x1095b0, PROVEN): empty the receive FIFO, then send read commands ahead while fewer than 8 bytes are open, then
fetch. A byte may come in only when the next command is there. The first version of `io_i2c_read()` waited for each byte before the next command; in
the emulator the light sensor's read timed out, one byte stayed in the FIFO, and every later read on the bus was shifted, so a turn of the crown counted as
a turn the other way. Whether the real controller holds the byte back too is UNKNOWN; the stock's order is right either way.

**After a timeout** (5 ms) the controller is set up again at the next use. That holds for every kind of transfer, also for `io_i2c_send()` in `i2c.c`, which
the battery gauges and the motion sensor use: all of them begin with `io_i2c_begin()` and end with `io_i2c_end()`.

### Hardware locks

Reading 1 takes one, writing 1 gives it back, whoever holds it. The stock waits for ever (`iomux_lock` 0x114330, `hal_analogif_reg_read` 0x106c1c).
Ours waits 5 ms, then looks once more, counts `input_status().lock_misses`, and **never gives back a lock it does not hold**.

| Lock | For | If it does not come free |
|---|---|---|
| 0x400000c8 | bus to the PMU | `-EAGAIN`. Neither the bus nor the lock is touched, because a transfer of somebody else may be under way. Without the PMU: no sensor supply, no hold reset, the button at its pin still works |
| 0x40080100 | pads | the pads are changed all the same. Every holder keeps this lock for a few register accesses with its interrupts off, so after 5 ms it is dead and writes nothing in between. A pad left as it was would be worse: the panels could get one supply and not the next |

`io_analog_read()` / `io_analog_write()` (for deep sleep, `bsp/sleep.c`) use the same bus and lock for chip 1 (codec) and chip 5 (PSRAM PHY) only, chip select
0x802 | chip << 7 as `hal_ispi_activate_cs` 0x107dbc writes it, registers 0..0x3ff; anything else is refused before the bus is touched. Chip 2 would need the radio's
lock 0x40080108 as well. PROVEN in the host tests (`test_faults.py`), with refused chips and registers and a lock that never comes free.

PROVEN in the host tests: with the pad lock held for ever, the screen comes on and goes off with the same writes in the same order.

## 2. Crown rotation

Mixo OTS, address 0x74, on bus 0, else bus 1 (`rayneo_mixo_ots_init` 0x108dc700). IDs 0xa1, 0xb1, 0xc1. PROVEN.

- **Supply**: 3.3 V from the PMU, module 13 "vsensor" (section 5). Pin 0x51 is high when the sensor runs.
- **Setup**: the table of `mixo_ots_init` 0x1095c388, with the resolution from the factory data (+0x141, 1..254, else 0x20).
- **Hard reset** (0x108dc660): supply off, 2 ms, pin low 150 ms, high 3 ms, supply on, 3 ms. Ours does it when the sensor is missing at the
  start and after five failed readings in a row.
- **Reset at every start, new in 1.0.7.22 and 1.0.7.15** (`board_late_initialize` 0x10925628, the branch at 0x109257f2 that runs when its IO expander opens,
  before any I2C bus is registered; read with LLVM and run in Unicorn): pins 4 and 5 (both lines of I2C bus 0) and 0x51 latched low; 4 and 5 as GPIO
  outputs without pull; 0x51 output; **150 ms**; 0x51 high; **150 ms**; 4 and 5 back to I2C with pull-up (`hal_iomux_set_sys_i2c0`, at 0x106950).
  1.0.4.12 only set 0x51 high there. Ours does the same first thing in `input_start_hardware()` (`crown_start_reset()`), under the mutex of bus 0, and has the
  controller set up again afterwards. PROVEN equal in registers (section 9). What it is for is not written anywhere; LIKELY a sensor that a warm restart left
  hanging, or that held the bus, starts clean, and with the lines low nothing feeds it through them. The battery gauges on the same bus are first read later,
  in `power_init()` (agreed with the power area); a read during the 300 ms waits for the mutex. The start is 300 ms longer.
- **Before switching off, also new in 1.0.7.22** (`pmu_sys_ctrl` 0x112c90 at 0x112fa2..0x112fb2): `input_power_off()`, called by `power.c` with the interrupts
  held. For PMU type 6: register 0x08 = (old & ~0x1a00) | 0x2400 (`pmu_module_config(13, 1, 0, 1, 0)` with the tables of `pmu_open`), 1000 us, 0x08 |= 0x100,
  0x22 slow ticks; then pins 4 and 5 as GPIO outputs, low, no pull. 1.0.7.22 does the supply part for types 4 to 7; ours not for 7, whose table has no bits for
  this supply, and cannot for 4 and 5 (other frame). It takes no mutex and always ends: a lock that is not free costs 5 ms. PROVEN equal in registers.
- **Reading**: the falling edge of 0x4e schedules I2C work. Read until motion status bit 7 clears. See [After trials 203 and 204](#after-trials-203-and-204).
- **Steps and direction** follow the traces under [After trial 205](#after-trial-205). Stock's 375-count step is a UI threshold. Counts per mechanical detent remain UNKNOWN.
- **To measure it**, take the difference in `input_status().counts` or in the RAM log's `sum` across a known number of detents in one direction.
  This counts raw X before the noise filter, step threshold and direction preference. Use slow turns to stay within the signed 12-bit range of each report.

### After trials 203 and 204

The owner reported that rotation did nothing in both trials. The RAM logs show type 6 PMU `18f0/0650`, VSENSOR on, zero missed locks, and a B1 crown on bus 0.
Clicks and double clicks produced event 4 with values 1 and 2. Neither log contains event 1. The **cause on the glasses is UNKNOWN** because these builds
recorded neither the IRQ count nor the live OTS configuration and deltas. The traces below were read with LLVM for Cortex-M55. Addresses are AP runtime addresses.

**Startup and resolution.** In 1.0.4.12 `rayneo_mixo_ots_init` (0x108dc700) votes VSENSOR on at 0x108dc71a, opens bus 0 then 1 at 0x108dc72a–0x108dc738
and tries register 0x1b up to three times on each bus at 0x108dc758–0x108dc7a4. It accepts A1, B1 or C1 and registers the OTS at 0x108dc794.
The first device open calls `mixo_ots_init` at 0x108dc83e. It reads 0x1b again at 0x1095c396 and dispatches those IDs to the same setup at 0x1095c3a6–0x1095c3b4.
In 1.0.7.22 the corresponding entries are 0x10995230, 0x10995c64 and 0x109b92d0. Bus 0 and 1 use 7-bit 0x74 at 400 kHz in both AP paths
(1.0.4.12 address byte 0x18375034 and speed word 0x108c5b80, 1.0.7.22 address byte 0x1829f464 and speed word 0x10975988).

| Stage | Register operations | 1.0.4.12 | 1.0.7.22 |
|---|---|---|---|
| Software reset | W 09=a5, R 06, W 06=old\|80, wait 10 ms | 0x1095c228–0x1095c252, 0x1095c266–0x1095c26e | 0x109b8e6c–0x109b8ede, 0x109b90b6–0x109b90f0 |
| Unlock and check identity | W 09=5a, 3c=ac, 09=a5, 6d=39, R 00=58 and 01=5b | 0x1095c27a–0x1095c2b4 | 0x1828c511, 0x109b9116–0x109b9148 |
| Check reset state | R 06, require bits 7 and 3 clear | — | 0x109b9168–0x109b9186 |
| Setup table | W 19=04, 3e=73, 48=2f, 1f=fe, 73=08, 68=67, 7d=60, 60=00, 0d=20 | 0x1095c2b6–0x1095c2fa | 0x1828c4ff, 0x109b9188–0x109b9194 |
| Set X resolution | W 0e from factory data | 0x1095c2fe–0x1095c330, 0x1095c350–0x1095c354 | 0x109b9196–0x109b91be |
| Verify and clear | R 19 in 1.0.4.12. In 1.0.7.22 require 0e=written, 19=04, 0d=20. R 02 twice to clear | 0x1095c334–0x1095c364, 0x1095c208–0x1095c226 | 0x109b91d8–0x109b9270 |

`fac_data_get` (0x10548710) reads the 8 KiB factory sector mapped at 0x30ff2000. Both APs check the word at +0x1ffc for 0x0135011b and
load the **little-endian 32-bit** value at +0x141. Unsigned value minus 1 must be at most 0xfd (0x1095c306–0x1095c322 and 0x109b919e–0x109b91be).
Both NOR tail reads described in [Trial 201](../TRIAL-201-RESULT.md#confirmed-on-the-real-nor-tail-2026-12-10-read-by-109)
have the correct magic and bytes `20 00 00 00` at +0x141. **PROVEN** that r205 requested the same 0x20 as either stock version for these glasses.
Whether that write took effect in 203 and 204 is UNKNOWN.

**GPIO and scheduling.** The 1.0.4.12 registration passes 0x4e at 0x108dcb68. At 0x108dca90–0x108dcab4 it applies IO expander option 2
with values 0 then 10 and attaches the ISR. Option 2 only edits interrupt flags in `bes_io_option` (0x105dcc76–0x105dccc0).
`nuttx_hal_gpio_setup_irq` (0x1057ca28–0x1057ca54) converts the resulting zero trigger bits to an enabled falling edge with debounce off.
The attach path inherits pad mux, direction and pull settings. At 0x105b92bc–0x105b92fa and 0x105b9330–0x105b934c, 0x4e maps to
bank 2 bit 14. The table at 0x1829a354 gives bank 2 base 0x4008a000. Setup at 0x105b9764–0x105b97b8 writes edge +0x38, low polarity +0x24 and
debounce off +0x28, clears +0x4c, unmasks +0x1c and enables +0x30. The PSC tables at 0x182995a4 give wake 0x400851c8 and pending 0x400851cc.
All banks share NVIC line 2, NuttX IRQ 18 (0x105b9770, 0x105b979a–0x105b97ac, 0x1057c8da). The handler reads PSC status, acknowledges bank +0x4c
and dispatches the set bits (0x105b936c–0x105b93ea). The 1.0.7.22 pin and options agree at 0x10995cc0–0x10995cc2 and 0x109956ec–0x10995710.
Its options and trigger conversion are at 0x10508710–0x105087a0 and 0x104a7ca0–0x104a7ccc.

The ISR increments its counter, requests a CPU-frequency boost and queues work with delay zero (0x108dc970–0x108dc9aa and
0x109953ee–0x10995408, 0x1099544c–0x10995466). There is no periodic OTS read in either stock path. The worker starts with 0x02 and
tests bit 7 independent of the pin level. It repeats until bit 7 clears, then reads 0x02 twice (0x108dc9f6–0x108dca14,
0x108dca66–0x108dca6c, 0x109959a4–0x109959b6 and 0x10995a64–0x10995a8a).

**Motion counts and steps.** With motion pending, read 0x12 first. In 1.0.4.12 the low bytes are individual reads of 0x03 then 0x04
(0x1095c124–0x1095c166). In 1.0.7.22 0x109b8f9e–0x109b8fd4 reads 0x12 then two consecutive bytes from 0x03, using a
repeated start (0x10994faa–0x10994fd2). The high nibble is X and the low nibble is Y (0x1095c170–0x1095c1cc and 0x109b8fde–0x109b903a).
Both axes are signed 12-bit. Both APs compare the sign-extended result to positive 0x800, so wire value 0x800 is delivered as −2048
(0x1095c1a4–0x1095c1be and 0x109b9012–0x109b902c). A magnitude of 2047 on either axis causes two extra 0x02 reads at
0x1095c1c0–0x1095c1f0 and 0x109b902e–0x109b905e. The physical meaning of wire value 0x800 is UNKNOWN.

The UI's treatment of the X counts is traced under [After trial 205](#after-trial-205).

| Grade | Difference relevant to 203/204 | Change |
|---|---|---|
| **PROVEN** code, **LIKELY** failure path | r205 required pin 0x4e still low when the input thread ran. Both stock workers read 0x02 as soon as work runs after an edge, at 0x108dc9f8 and 0x109959a8. A pulse that ended before thread service could leave a report unread. | Latch IRQs in the dispatcher and drain based on the latched IRQ or low pin. |
| **PROVEN** code, **LIKELY** failure path | r205 could report success after a write ACK from 0x0e or 0x0d and a 0x19 read of 04. Stock 1.0.7.22 retries at 0x109b90cc–0x109b90ea and checks 0x06/0x0e/0x19/0x0d at 0x109b9168–0x109b924e. A stuck reset or ignored write could leave counts absent or scaled incorrectly. | Verify the four registers and retry the full setup up to three times, with 10 ms between retries. Retain the existing hard-reset recovery. |
| **PROVEN** code, device effect **UNKNOWN** | r205 used individual low-byte reads as in 1.0.4.12. 1.0.7.22 uses one X/Y transfer at 0x109b8fd4. r205 also cleared saturation for X alone and discarded wire value 0x800. | Use the 1.0.7.22 transfer, signed decoding and clearing for either axis. Retry failed status/high-byte reads, with bus 1 pin restoration as at 0x109b8f44–0x109b8f60 and 0x109b8fa6–0x109b8fc4. |
| **PROVEN** code, **LIKELY** failure path | r205 applied the ±7 filter to each report. 1.0.7.22 adds reports at 0x10995a4e–0x10995a60 before the UI filter at 0x10889964–0x10889968, so a train of small reports can accumulate to a step. | d05f260 batches X over 20 ms. Image 206 adds the 17 ms read cadence and follows the stock's first-sample rule. |
| **PROVEN** code, device effect **UNKNOWN** | Stock requests a frequency boost in the ISR at 0x108dc990–0x108dc994 and 0x1099544c–0x10995450. r205 wakes its input thread without a vote. A timing effect on the glasses is UNKNOWN. | IRQ delivery and elapsed motion are observable in the log. |
| **PROVEN** code, device effect **UNKNOWN** | The stock controller waits up to 0x4000 slow ticks for progress (0x109674–0x10967e and 0x1096f6–0x109700). The shared r205 bus 0/1 path waits about 5 ms. The trials have no motion I2C trace. | A failed motion read retries in the worker. The `err` field reports errors that reach the worker's recovery path. |

### After trial 205

**PROVEN** on the glasses. Trial 205 recorded −1995 toward the lens and +1656 away, with zero steps. The r205 noise filter ran on each raw report before
summing and discarded reports of magnitude 7 or less. The owner clarified that the turns covered a large amplitude and the five reported movements each way
cannot be used as five mechanical detents. The owner requested the stock 375-count behavior after firmware 109's 600-count setting felt slow to follow the hand.
[Trial 205](../TRIAL-205-RESULT.md)

**PROVEN** from LLVM for Cortex-M55. All addresses are AP runtime addresses.

| Operation | 1.0.4.12 | 1.0.7.22 |
|---|---|---|
| Produce and read samples | Worker publishes each report at 0x108dca3c–0x108dca58. `rayneo_wheel_read` at 0x108207fc reads one 16-byte message at 0x10820818. | Compare time since the window's first report against 20,000 µs at 0x109959c4–0x109959d8. Accumulate X/Y at 0x10995a4e–0x10995a60 and store the latest report time at 0x10995a2a. The delayed worker publishes at 0x1099592a–0x10995942 and 0x10995912–0x1099591e. Reader 0x10889818 reads up to eight 16-byte messages at 0x1088982c–0x1088983c, then sums them and uses the last timestamp at 0x10889840–0x1088987c. |
| Zero and first nonzero X | 0x1082085a–0x1082085c returns on zero. 0x1082086c–0x10820886 stores the first nonzero sample's timestamp and returns zero steps, before filtering noise. | 0x108898aa and 0x1088990e–0x1088992e do the same. |
| Gap and noise | 0x108208aa–0x108208ca clears sum and sign if the elapsed whole milliseconds exceed 200. 0x108208da–0x108208ec rejects −7 through +7 without updating the clock. | 0x10889930–0x10889952 and 0x10889964–0x10889972. Zero skips the gap check as well. |
| Cooldown | 0x108208ee–0x10820946 drops qualifying motion in the first 120 ms since the last step and clears sum and sign. It records this sample's timestamp for the gap check. The cooldown still runs from the last step. | 0x10889974–0x108899bc. Samples at exactly 120 ms may count. |
| Sign change, threshold, remainder | Reset on a sign change at 0x10820958–0x10820982, then add X at 0x10820982–0x1082098c. Compare the absolute running sum with 375 at 0x108209ae–0x108209c0 (word 0x1832d314). Emit one signed step, zero both sum and sign, and save the step timestamp at 0x108209c2–0x10820a06 and 0x10820a26–0x10820a36. | Same at 0x108899d0–0x10889a08, 0x10889a24–0x10889a36 (word 0x1829abcc), and 0x10889a38–0x10889a76 / 0x10889a92–0x10889aa6. The entire overshoot is discarded. |

The caller installs the encoder reader at 0x10820b32 / 0x10889bba. The UI timer period is 17 ms (0x10661d52–0x10661d56 / 0x105ab432–0x105ab436),
with callbacks at 0x10663088 / 0x105acb0c.
In 1.0.4.12 the sign leads to focus previous at 0x10662fc0–0x10662fd2 or focus next at 0x10662fe8–0x10662ff8. Raw listeners are a separate path
(0x10820838 and 0x1088988a–0x1088989e), and may animate the list from raw deltas (0x1079a344–0x1079a364).

A fully accepted 331-count movement from an empty sum yields zero steps. Another 44 same-sign counts can finish it within the gap, provided the samples
pass the noise and cooldown rules. A repeat of 331 counts after a gap of at least 201 ms starts over. There is no half-step or first-step shortcut.
Stock therefore gives no one-step-per-detent guarantee, and its actual steps per physical detent on these glasses are UNKNOWN.

**Direction, PROVEN.** 1.0.4.12 `DeviceStatusManager::getCrownDirection` passes preference ID 0x24 and default 1 at 0x106e1818–0x106e1828. A missing
entry returns the default (0x106e05d8–0x106e05ee). The setter writes the wheel driver byte at +9 (0x106e1888–0x106e188c and 0x10746c46–0x10746c52).
Both readers branch on that byte at the step (0x108209c4–0x108209d6 and 0x10820a26–0x10820a32, 0x10889a3c–0x10889a4c and 0x10889a92–0x10889a9e).
Value 0 gives negative X → next, and value 1 gives positive X → next. The 1.0.4.12 getter treats other stored values as 1.

The preference lives in the two NOR user-data sectors at 0x30fee000 and 0x30ff0000. `user_data_init` reads them at 0x10548afa–0x10548b18, checks
magic at 0x10548b2e–0x10548b3e and 0x10548b86–0x10548b8c, and picks the higher generation (primary on a tie) at 0x10548be8–0x10548c32.
`preference_init` checks the v4 header and copies the 500 eight-byte entries from sector +0x0c at 0x107d6a0a–0x107d6a74. `preference_read`
checks the entry's active byte and ID and returns the word at entry +4 (0x107d6734–0x107d6756 and 0x107d6cbc–0x107d6cce).
In the owner's read-only NOR tail both headers and sector magics pass. The selected copy at 0x30fee000 is generation 1689. The primary is 1688.
The entry at 0x30fee12c is inactive, as is its counterpart at 0x30ff012c. The owner's saved preference is absent. Image 206 does what the stock
does: the stored entry if there is one, else the stock's default 1, positive X → next (the owner's decision, 2026-12-10: the stock's numbers,
nothing tuned by us). On these glasses, turning toward the lens gives negative X, so with the default it is "back", as on the stock.

Image 206 uses the 1.0.7.22 window, cadence and step rules in the input thread. The worker and reader share a thread, and the reader skips empty polls.
Their scheduling under real load and the owner's physical detent counts remain UNKNOWN.

The startup line `crown: cfg 06/0d/0e/19=… read=… want=… pin=… mux=… dir=… rc=…` includes a mask of successful readbacks in register order
(least significant bit first). The activity line `crown: irq=… pin=… st=… n=… xy=… sum=… acc=… steps=… err=…` gives the cumulative
IRQ count, sampled level, motion status, report count and last signed X/Y for the interval, raw X sum since boot and filtered accumulator.
Each step has a `+` or `-` in order, with `F` or `B` for a full event queue and `.` for no step. Activity lines are spaced by at least one second
and stop after 60 per boot. The startup line is separate. An IRQ with zero reports is visible, as is activity collected from a low pin with a zero IRQ count.

The input fault test uses a B1 model that answers its ID before setup, ignores the first resolution write and delivers motion only after the full register
sequence and a combined X/Y read. With the pin back high before each worker pass, the test expects 144 reports of ±6 X counts to yield one step in each
direction and a net raw sum of zero. The same test checks the startup readbacks and the 60-line limit.

## 3. Button and power key

The crown button is seen twice: at pin 0x01 and as the power key of the PMU (register 0x5e bit 9). Ours joins them to one button.

| Time | Stock | Ours |
|---|---|---|
| press must be stable | 60 ms | 60 ms |
| release must be stable | 30 ms | 30 ms |
| longer than this is not a click | 400 ms | 400 ms |
| clicks are counted until | 400 ms after the last release | same |
| hold events | 1, 3, 5, 8 s | same |
| five clicks and a 3 s hold | factory reset | not there, on purpose |
| reset without help from the processor | 10 s, 40 s during an update | `input_hold_reset()` |

- A button that is already down at the start is ignored until it is released: that press switched the glasses on.
- **Key interrupt**: line 23 is shared with calendar, charger and ADC. Its owner calls `input_power_key_interrupts()` once and
  `input_power_key_irq()` from the handler. Until somebody does, the key is polled every 40 ms, which costs power. **Open.**
- **Hold reset** (`pmu_power_key_hw_reset_enable`): 0x10a = 0x7ffe, 0x10c = (old & 0x1ff) | seconds << 10 | 0x200. The PMU forgets it at every start, so the
  main program sets it first (`rayneo_main.c` calls `input_hold_reset(10)`). The same for types 6 and 7; others are refused.

## 4. Fold sensor

Pin 0x00, high = folded, stable for 164 ms (stock: 0x666 ticks). One event at the start and one at each change. PROVEN in the stock.
After each change the level interrupt is armed for the other level, so a folded pair costs nothing.

## 5. PMU

Registers behind the internal SPI 0x4000a000, shared with the other processors through the hardware semaphore 0x400000c8.

- **Type**: the stock asks for register 0 with a 29-bit word. 0x18f means type 6 (register 1 = 0x0650) or 7 (0x1050). Any other answer makes it switch to
  an older 25-bit word for types 0 to 5 (`hal_analogif_open` 0x10196130). PROVEN.
- **Ours speaks the 29-bit word only.** With another ID it writes nothing, does not read the key (nonsense could look like a key held for ever) and sets no hold
  reset; the button at pin 0x01 still works. The sensor supply is driven for **type 6 only**: for type 7 the stock has no voltage and no enable bits in its
  table and never switches it on (recorded from four starting contents).
- **Type in the glasses: UNKNOWN, LIKELY 6.** This stock can supply the crown sensor on types 4, 5 and 6, so it is one of these if the sensor needs the supply.
  The other types are LIKELY out anyway: the stock stops in `pmu_open` with types 0 and 3 (`bt.md` section 2), and BOOT2 1.0.7.22 and 1.0.7.15 reach the jump to us in Unicorn with type 6
  and not with type 7 (seen; why was not read, and the PMU is a model).
  The log line of `input.c` shows the type: `pmu 18f0/0650`. With 4 or 5 the crown may not turn, and the 25-bit word of `bt.md` section 2 has to be added to `pmu_transfer()`.
- **vsensor**: target 0x1bc = 3300 mV, about 4.7 mV per step, plus the **correction of this chip** from its fuses: word 0x19, bits 0 to 4 = steps,
  bit 5 = down (`pmu_get_ldo_dig_calib_value` 0x10f228). Registers 0x85 (active), 0x86 (low power), 0x87; up in steps of 10.
  Switch: register 0x08. PROVEN (recorded, from three starting contents).

### Fuses

`io_fuse()` is the only function for them, also for `bt.c`: one mutex, the sequence of `hal_pmu_get_efuse` 0x114174 twice, an error if the two readings
differ in any bit. Only this processor reads fuses; the others ask it (`_amp_pmu_efuse_read_handler` 0x10c150).

**The stock raises the core voltage for a fuse read, ours does not.** Reading twice alone would not be enough: a word that is wrong the same way twice passes.
It is enough here because of the voltage we start with. Voltages as the value of PMU register 0x115, for type 6:

| Who | When | Value |
|---|---|---|
| BOOT2 | its last three fuse reads | 0x9e (and back to 0x6a) |
| BOOT2 | at the jump to us | **0x8d** |
| stock, our processor | its first ten fuse reads, word 0x19 for the sensor supply among them: **it does not raise anything here**, because bit 16 of 0x20107314 is set | **0x8d** |
| stock, later | word 0x32 for Bluetooth and others | asks for 0x9a + 4 |
| stock, idle | - | 0x66 + 4: LIKELY the reason why it raises the voltage later on |

PROVEN in Unicorn with a model of the PMU: BOOT2 1.0.7.22 and 1.0.7.15 up to the jump, then `pmu_boot_init` and `pmu_open` of the stock from that state. The + 4
is the difference between BOOT2's values and the stock's table (`pmu_dig_get_target_volt` 0x1137ac). Our image writes none of these registers (0x0d, 0x46, 0x72,
0x74, 0x115), so the voltage stays.

- **Word 0x19**: read under the same conditions as the stock reads it. A wrong word could move the 3.3 V by 31 steps, 0.15 V, at most. The log shows word and steps.
- **Word 0x32** (Bluetooth): read one level lower than in the stock, at the level at which the stock trusts ten other words. LIKELY right.
- **Whoever lowers the core voltage one day** (slower clocks, sleep) has to raise it in `io_fuse()` first.

### GPADC and BOARD_ID

**PROVEN** in 1.0.4.12 by LLVM. The service at 0x1074d3bc calls the ADC lower half at 0x1074d3ce. Its channel-name array
at 0x18330168 has `BOARD_ID` in slot 3 and `BATT_ID` in slot 2. The name index becomes the GPADC channel byte at
0x108791e4 and 0x10879244. Only BOARD_ID appears in the hardware-version table at 0x182cf7e4, so the BATT_ID path
at 0x1074d434 is unused for the version. BOARD_ID enables GPIO 0x4f (0x1074d510–0x1074d522 and 0x1074d250–0x1074d254),
settles for 50 ms (0x1074d278), requests the averaged ADC ioctl 0xb01 (0x1074d288 and 0x1074d296), and lowers the enable
via 0x1074d150. The service takes two such reads at 0x1074d34c and 0x1074d36a, averages the successful integer mV readings
at 0x1074d374–0x1074d39e, and defaults if both fail.

- The lower half at 0x108790a0–0x1087912c asks for a blocking one-shot with no callback. VREF functions at 0x1057cd7c–0x1057cd82
  are stubs, so its 1 ms wait still runs (0x108790aa–0x108790b8). The open at 0x108790c4 waits 200 µs before polling at
  0x108790da. The loop requests open ten times, but open rejects an already enabled channel at 0x105b900c–0x105b9016.
  The single open stays active until close at 0x108790f6. A conversion must exceed 10 mV to reach the service (0x108790e0–0x108790ec).
- PMU transactions use slave 0 of the internal SPI. For channel 3, the divider helper at 0x112954 leaves the divider alone.
  HAL open calls `hal_cmu_dcdc_clock_enable(0)` at 0x105b909c–0x105b909e. On type 6 the bandgap helper
  at 0x10f93c–0x10f9a8 can set 0x03 bits 0xf0 and 0x50 bits 0x3000 before the clock vote at 0x103f34–0x103f3a
  (AON +0x04, bit 9). HAL open sets bit 3 of PMU 0x27 and clears pending bit 3 at 0x105b90b0–0x105b90d2.
  The clear is write-one-to-clear in 0x52 for type 6 (0x1129f0–0x112a0a and 0x105b895c–0x105b896e).
  ATP sets 0x1f bit 12 and 0x23 to 0x7a at 0x105b88b8–0x105b88de. PMU channel enable sets bit 3 of 0x24
  at 0x105b8908–0x105b893c, then the start sets bit 5 of 0x4f at 0x105b90de–0x105b9100.
- Poll 0x52 bit 3, clear it and read 0x56 + 3 = 0x59 (0x105b8f20–0x105b8f60). The timeout is 0x2ee0 fast ticks,
  2 ms at 6 MHz (0x105b8f88–0x105b8fa4). Type 6 uses 12 bits, type 7 uses 15 (0x110818–0x110832).
  Close drops channel and start, pulses the reset field of 0x1e and releases the clock at 0x105b91b4–0x105b9244.
- `hal_gpadc_adc2volt` at 0x105b8adc uses the three-point curve for channel 3 (channel mask 0x62 at 0x105b8aee–0x105b8b00).
  Fuse words 0x10, 0x11 and 0x12 give codes at **400, 900 and 1400 mV** (0x105b8b1c–0x105b8b30 and 0x105b8bce–0x105b8c26).
  Use the low segment through the 900 mV code and the high segment above it. For a segment with codes `a,b` and
  voltages `A,B`, slope = `(B-A)/(b-a)`, intercept = `(A*b-B*a)/(b-a)`, mV = `slope*raw+intercept`.
  The stock uses single-precision coefficients and a fused multiply-add, truncates to integer, clamps negative results to
  zero and returns a halfword (0x105b8b76–0x105b8baa, 0x105b8c82–0x105b8c8a).
  If any three-point word is zero, use fuse 3 at 800 mV and fuse 4 at 1050 mV. Substitute `428 << (bits-10)`
  or `565 << (bits-10)` for absent codes (0x105b89ec–0x105b8ab6).

`match_hw_version` at 0x1074d084 rejects equality at either edge (0x1074d0a0–0x1074d0bc). Entries are 900 ±150 for 0,
600 ±150 for 1, 300 ±70 for 2, 160 ±70 for 3, and 17 +70/-17 for 4, all in mV. The default byte is 0xff at 0x1832d4a4.
Init stores it on no match at 0x1074d456–0x1074d45a and the getter sign-extends it at 0x1074d170.

**Second witnesses.** AP 1.0.7.22 matches from 0x10554804 and recovery from 0x100abe0c, with identical tables
at 0x1820a004 and 0x18014d60 respectively. Their default bytes at 0x18299944 and 0x180173c9 are 0xff.
The channel-name arrays at 0x1829ec04 and 0x180170f8 also put BOARD_ID at index 3. Their averaged ioctls start at
0x10925248 and 0x100b99b4, with status/data reads at 0x104e4558–0x104e457c and 0x1007f0c0–0x1007f0e4.
Their conversion routines at 0x104e4114 and 0x1007ec7c use the same calibrations and millivolt formula.

`board_version_init()` performs the same BOARD_ID conversions at startup with the existing PMU and fuse accessors.
It restores GPIO direction and latch, ADC controls and any clock vote it added, including after a timeout. The ADC pipeline is
shared, so it defers a conversion when another conversion is active. Equal fuse endpoints use the fallback curve.
The log reports the mean raw code, mV, version and table/default source, plus the number of accepted samples and last error.
The owner's actual readings are UNKNOWN. See [Display board version](display.md#board-version).

### Converter SC8315

I2C bus 2, address 0x75. Stock enables VSENSOR at 0x108794f6, sets the three GPIOs at 0x10879538, waits 2 ms at 0x1087953c and registers bus 2 at 0x10879568. Its SC8315 call at 0x108795c6 follows the display startup call at 0x1087958c. `sc8315_driver_init` (0x108d9bcc) reads register 2, writes 0x0c (2850 + 50 * 12 = 3450 mV) and rereads it.

`input_start_hardware()` enables VSENSOR and brings up the input devices. `rayneo_main()` runs `io_i2c2_start()` for the pins, settle time and controller, reads BOARD_ID, and starts the display before `input_probe_boost()`. The probe performs the same first read as stock. The result is in the `sc8315:` line and `input_status().boost` (negative on error). A value of 12 is consistent with the last stock setting. The first bus 2 error has a register snapshot described in [display.md](display.md).

**What it feeds: UNKNOWN.** What the code says:

- In 1.0.4.12 only this one function talks to the chip. No pin switches it, and it is not touched for screen off, sleep or switching off. 1.0.7.15 and 1.0.7.22 have the same
  functions by name.
- If it does not answer, the stock writes a log line and goes on.
- The recovery image (`nuttx_ota.bin` 1.0.7.22 and 1.0.7.15) has the driver of the pixel supply and none for this chip. So both panels, NAND, crown button and
  whatever else the recovery uses LIKELY work with the chip's default.
- No string and no call connects it to speaker, status LED, light or motion sensor either.
- No data sheet was found.

## 6. Light sensor

**It hangs on the application processor's own I2C bus**, not on another processor: W1160 / W1161, address 0x48, bus 0, else bus 1
(`w1160_driver_uorb_init` 0x1081da74). PROVEN. ID register 0x3e = 0xe6.

- **Start**: 0x80 = 1, 5 ms, ID, the 13 registers of `light_setup()`. **Stop**: 0x00 = 0. Off with the screen.
- **Reading** (`w1161_read_light` 0x1081dc3c): register 0x10 bit 7 = ready, then 5 bytes from 0x13.
  lux = channel 0 * 0.0113, or * 0.00855 when channel 1 / channel 0 >= 3 (lamp light).
- `light_manager_thread_entry` 0x10743a50 has nothing to do with it: that is the status LED.

## 7. Automatic brightness

| lux from | 0 | 1 | 3 | 10 | 300 | 600 | 1000 | 4000 | 5000 |
|---|---|---|---|---|---|---|---|---|---|
| step | 1 | 3 | 5 | 7 | 9 | 11 | 13 | 16 | 17 |
| level | 2 | 4 | 9 | 19 | 36 | 61 | 96 | 192 | 255 |

Edges: `w1160_light_scene_from_lux` 0x1081d9b8. Steps: table 0x1832e280. PROVEN.

**Against flicker**, as in the stock:

1. A reading every 300 ms. Three readings in the same range are needed (`w1160_thread` 0x1081dd6c).
2. No change between the two darkest ranges, nor between 300..600 and 600..1000 lux (`light_message_callback` 0x107479e4).
3. Then one second in which the new range must stay (`update_brightness_timer_cb` 0x10747cdc).
4. The level moves through the ramp of `display.md`, one entry every 16 ms.

When the screen comes on, the first reading counts at once.

**The thread sleeps until something is due**: the next reading, the end of that second, or the panel check once a second. In the test that is 4 passes a second with
the screen on, where it was 20 (`test_faults.py`); the levels are the same as with a pass every 5 ms. Host test only, not yet in the emulator.

**Manual level.** The stock drops a level set by hand at the next change of light. The owner saw that and did not want it. Ours holds it until
`brightness_set_auto()`, over any number of screen off / on. The curve goes on behind it, so the return to automatic shows the right level at once.
The level is not stored over a restart; the settings of the UI have to set it again. **Open for the UI.**

## 8. Worn, raised head

| What | Where it comes from in the stock | Here |
|---|---|---|
| folded | pin 0x00 of this processor | section 4 |
| worn | nowhere, as far as `docs/hw/motion.md` section 6 shows: the Bluetooth host image has code for a capacitive sensor SX920x, but no driver creates its device or the topic `sensor_cap` that this processor reads | event `INPUT_WEAR` exists, nobody sends it |
| raised head | motion sensor and the "neck monitor" on the Bluetooth host processor, over the RPMsg link `neck_monitor_rpmsg` (`neck_monitor_rpmsg_ap_init` 0x106aff88) | event `INPUT_HEAD_UP`, sent by `motion.c`, which reads the sensor itself: `docs/hw/motion.md` |

PROVEN is the side of this processor. The link's messages are `{u16 type, u32 length at +4, data at +8}`; type 0x20 carries the mount angles.
The other types are not studied, because our image does not start that processor.

## 9. Comparison with the stock

`python3 tests/display/run.py`.

| Job | Result |
|---|---|
| sensor supply on, type 6, three starting contents | 276, 12 and 234 PMU accesses, identical |
| hold reset, types 6 and 7 | 3 accesses, identical |
| light sensor start, reading, stop | 16, 6 and 1 bus accesses, identical |
| crown setup | 25 accesses and pauses in 1.0.4.12. Our trace adds the reset delay and the three 1.0.7.22 readbacks before clearing motion |
| wheel logic against executable models of both stock readers | 12,038 UI samples for 1.0.4.12 and 14,562 for 1.0.7.22, across both direction settings, zero differences |
| light formula, ranges | 3000 readings, 520 values, no difference |
| reset of crown sensor and bus 0 at the start, against 1.0.7.22's own code (class `Stock722` in `harness.py`) | 27 writes to pins and pads and the waits, identical from four starting contents |
| sensor supply off and bus 0 low before switching off, against 1.0.7.22 (`pmu_open` run first) | 4 PMU accesses and 11 writes and waits, identical; five starting contents, register 8 also with bits our start does not leave |
| fuse read against `hal_pmu_get_efuse`, 4 words | the stock's 8 accesses twice, identical; no wait shorter than the stock's |
| SC8315, first reading | identical on the bus; the stock's write and second reading are left out |
| automatic brightness: thread, message handler and timer of the stock in a row | 8000 readings, 806 changes, no difference |

**Differences that stay**

| Ours | Why |
|---|---|
| pin 0x51 goes high without a short low before | the level is set before the direction |
| debounce in software, 10 ms while something moves | the stock uses the debounce of the GPIO block; the times are equal |
| manual level holds | section 7 |
| no factory reset by the button | section 3 |

## 10. Where the emulator is looser than the glasses

| The emulator | The stock does |
|---|---|
| crown sensor answers without supply, reset or setup; motion clears when register 4 is read | sections 2 and 5 |
| no light sensor. `emulator_ui.py` adds `LightSensor.cs`, which has the right ID and data registers and ignores the setup | section 6 |
| PMU answers with a type chosen to please the stock; the levels are plain memory | section 5 |
| no model of the fuses is known at 0x4008e000: the correction is whatever the bus answers, LIKELY 0 | section 5 |
| no SC8315: its reading fails and counts as one bus error (`i2c_errors` 1, `boost` -5) | section 5 |
| locks are always free | section 1 |
| GPIO has no pulls and no debounce; pin 0 starts low, pin 1 high | section 1. The pull-down at the button is never tested |
| the slow counter runs at 16000 Hz, the chip's at 16384 Hz | all our times are 2.4 % longer there |
| I2C has no clock stretching, no lost arbitration, no stuck bus | `input_status().i2c_errors`; a stuck bus is not freed by extra clocks, in the stock neither as far as read |

## 11. Open

- Crown counts per mechanical detent and 206's step output on the real glasses.
- The owner of interrupt line 23 (section 3), else 25 wake-ups a second.
- Wear detection: no source known.
- Storing the manual brightness.
