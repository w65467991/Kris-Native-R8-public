# Bluetooth: radio core, HCI transport, BLE host, RNLink

Driver `firmware-rewrite/bsp/bt.c` (interface `bt.h`, values `bt_tables.h`, key store `bt_bonds.c`, radio program `bt_radio.py` and `bt_radio.S`).
Host `nuttx/rayneo_ble.c`, frames and dispatch `nuttx/rayneo_link.c`. Tests `tests/bt/`.

Reference: stock 1.0.4.12. Addresses are functions of its AP image unless "APC1" or "BOOT2" stands before them.
PROVEN = read in the code or seen in a recording. LIKELY = fits everything seen, not shown. UNKNOWN = not known.
The first run on real glasses is recorded in [Trial 201](../TRIAL-201-RESULT.md).

## 1. Which core does what, and the radio program

| Core | Image | Job | Needed for our BLE |
|---|---|---|---|
| AP | `nuttx_ap.bin` | starts the radio core, RNLink, UI | that is us |
| BTC (radio) | **inside** `nuttx_ap.bin` on 1.0.4.12 | controller: everything below HCI | yes |
| APC1 | `nuttx_apc1.bin` | the stock's BLE and classic **host** | no, we have our own |
| BTH (M33) | `nuttx_bth.bin` | sensor hub and audio server. Streams `0x18` and `0x62` run first-stage VAD and fast keyword detection and supply the shared `vad` PCM ring. (stock-audio part 3, PROVEN) | no, see below |

**The program** (`bt_controller_open` 0x1059dc4c, PROVEN): file offset 0x86DC00, 625,364 bytes, SHA-256 `0060cc36…65a0c6`, copied to 0x68400000.
The radio core sees that memory at 0x60400000. It starts at 0x60486FBD with stack 0x6800C258. 1.0.7.22 has another program
(`bt_controller.bin` on NAND, 613,996 bytes, entry 0x60483A75); it does not fit the variables in section 2, step 12.

Flashing our AP overwrites the stock's AP and the program in it. So `build_nuttx.py --stock PACKAGE` cuts it out of the owner's package with
`bt_radio.extract()`: position, trailer and SHA-256 are checked, the output goes to the ignored build directory. The bytes are never in git and never run on the AP.
Every package of the stock AP works as a source as long as these bytes are the same; our patched 106 / 107 APs were tried too.

**Is `nuttx_bth.bin` needed for BLE? No (PROVEN by code).** Its image has no HCI transport; the radio program has no address in its memory or registers;
`btdrv_start_bt` never touches its processor. Two limits: its power domain and clock are on anyway (BOOT2 and the stock's start code switch them on), and
nobody has seen the silicon run with the BTH processor held in reset. LIKELY fine.

On the stock AP the BTH start at `0x0012bbac` is separate from BTC start at `0x105905b0`. A fatal BTH fault can still send panic token `0xffffff40` and make the stock AP assert at `0x0012bc68–0x0012bc8e`. Whether the in-service AP keeps its OTA link after a given VAD fault is open. (stock-audio part 6, PROVEN) (stock-audio part 6, UNKNOWN)

## 2. Start of the radio core

`btdrv_start_bt` 0x105905b0, ours `bt_start()`. All steps PROVEN by code and compared access by access (section 8). "clr / set" are read-modify-writes.

| # | Step | Registers |
|---|---|---|
| 1 | the radio core may use the analog bus | 0x40086048 clr 0x3000 |
| 2 | antenna switch pins | 0x23c19000 set 2; 0x4008600c clr 0x0f000000; 0x40086064, 0x4008606c clr 0x400000; 0x40081000, then 0x40081004 = 0x400000 |
| 3 | coexistence block empty | 32 zero bytes at 0x23c1ffe0 |
| 4 | RAM kept in sleep | 0x40085174, 0x400800b0, 0x400800e8, 0x40085168, 0x40080028 / 30 / 24 / 2c: `power_on()` |
| 5 | power domain | 0x40085030 = 0xcafe03f7, 02f7 (1 ms each), 02f3, 02f1, 02f0; 0x40085004 = 0 |
| 6 | clocks on, resets off | 0x40080180 = 0x10, 0x40080004 = 0x100, 0x400800a0 = 0x2000; 0x40080194 = 0x10, 0x400800cc = 8, 0x40000000 = 0x40000038 = 0x800000 |
| 7 | radio clock unit | 0x6e030008 set 0x200; 0x6e03002c set 0x1c0; 0x4008001c set 0x80000; 0x40080018 set 0x2000000 |
| 8 | memory to the radio, copy of the program | 0x40080098 = 0x554 in mask 0xffc |
| 9 | go | {stack, entry} at 0x6800c180; 0x40080168 = that address; 0x400800cc = 0x80; then **100 ms** |
| 10 | debug access, HCI through the mailbox, PCM clock | 0x6e102000 = 1, 0x6e102004 = 2; byte 1 at 0x68004090; 0x6e0300a8 set 1 |
| 11 | radio supply, 2 ms | its voltage (below), then PMU 0x0c set 0x7c00 |
| 12 | radio tuning | 227 analog registers `rf_setup`, crystal trim, digital registers `digital_setup`, calibration from the fuses, vendor commands, variables inside the running program |

- **The stock asks for a faster CPU clock first** (`hal_sysfreq_req`). Ours runs at the boot code's fixed clock. Nothing in the sequence depends on it except time.
- **Per device there are only two values**: the crystal trim (factory record, section 4) and the output stage's bias (fuse word 0x32).
- **Fuse reads.** The stock raises the core supply for them (PMU 0x46, 0x74, 0x72, 0x115). Ours leaves the supplies alone, reads twice and uses the word only if both agree; else the default stays. The reader is
  `io_fuse()` in input.c, with a lock, for all drivers; the word is in the log (`fuse`).
- **Chip revision.** `btdrv_bt_modem_config` 0x1058e308 has a branch for revision 0. `read_hw_metal_id` 0x101912c0 never returns 0, so only the other branch is real. Ours has that one.
- **No demand on the core voltage.** Bluetooth is not among the users that raise it (PROVEN).

### What BOOT2 leaves different from the stock AP

The stock's own start code has run long before its Bluetooth starts. Ours comes straight from BOOT2, which has other values in its version of those functions. **The owner's glasses** (firmware 108, 2026-12-08): power chip type 6, metal 1, long frames. **Corrected 2026-12-10:** PMU register 0 reads 0x18F0 on the owner's glasses (201, direct read). The stock's derived 'metal version 1' (read_hw_metal_id) is this same chip, not register 0x18F1. So the metal 1 there comes from the fuse branch of `read_hw_metal_id` below, not from register 0. Metal is bits 0–3 of PMU register 0, or, if those are 0, fuse word 0x15 bits 12–14 (`read_hw_metal_id` 0x101912c0); the chip's own metal,
which decides VUSB in BOOT2, is bits 0–2 of that word. Until this was known `analog.c` took only 0x18f0 and would have refused 0x18f1 (-2); now 0x18fX, like the stock and the other drivers. All three ways to metal 1 were run, BOOT2 from its first instruction, the stock, ours:
the same writes in the same order and the same values; bt.c raises VUSB from 0x170 + c. The model had stored BOOT2's write of 5fee to PMU register 0 and answered it as the chip's number afterwards; the glasses read type 6 after BOOT2, so it keeps the number now.

Everything here is for power chip type 6 (0x18fX / 0x0650,
"1806P"), PROVEN by running the start code of the stock and of BOOT2 1.0.7.22 and 1.0.7.15 (both the same) in a CPU emulator, if nothing else is said. **Which BOOT2 the glasses carry is UNKNOWN.**

**Candidate 1 (7361cef) changes none of this: its analog supply stays at 1.10 V where the stock has 1.25 V, and its VUSB ignores the chip's own correction. It is proof for the emulator and does not go onto the glasses.**

| Register | Bits | BOOT2 | Stock | What it is | Ours |
|---|---|---|---|---|---|
| 0047, 0075 | all; low byte | 84 + c | ae + c | **`vana`, the analog DC-DC: 1100 mV → 1250 mV** (names and millivolts from the stock's own `pmu_info_print`), about 3.6 mV a step. c = correction of this chip, at most ±15: fuse word 8, bits 6–9, sign bit 10 | `analog.c` |
| 2c16, 2c18, 2c2b | 3e00, f380, 0fff | 0800, 4000, 0444 | 1000, 8200, 0888 | trims beside crystal, PLLs and radio in the same chip, LIKELY for the higher `vana` | `analog.c` |
| 2c2a, 2c15, 2c28 | 01ff, f000, 0fff | 0000, 4000, 0444 | 0124, 8000, 0888 | the same | `analog.c` |
| 008a, 008b, 0073 | 01ff; bits 5–13 | 170 + c, or 1b0 + c with chip revision 4 and later | 1b0 + c | **VUSB, the radio's supply** (module 5). c = fuse word 0x19, bits 6–10, sign bit 11, at most ±31. Chip revision: fuse word 0x15 bits 0–2, BOOT2 asks for it at 0x10043cc6 | `bt.c`, below |
| 0046 / 0074, 0072 / 0115 | | | lower, or equal | core supplies; the stock moves them with demand | left: higher is safe |
| 0119, 011a | | | +3, 20 | of the second core supply `vcore_l`. 011a bits 4–5: 1 → 2 at 0x10194030, **after** the bypass of `vcore_l` was taken away (0x10193bfa); then 1.8 ms. Meaning UNKNOWN. We change nothing about `vcore_l` | left |
| 0007, 0071 | 03ff; 001f | | e7; 7 | level of the **analog LDO** (module 0, by the review), the stand-in for `vana`'s DC-DC, not of the digital core as this file said: 0x10192b2c. Off in BOOT2's state and in ours. Whoever uses it (`pmu_mode_change(1)` 0x10f830: the stock's restart and power-off) has to set this level first | left |
| 7010 | 0100 | | set | bypass of `vcore_l` in another chip, 0x10192930; later changed by `pmu_itn_vcore_l_bypass_enable` 0x113258 | left |
| 000d | f03f | | on, 19 | the digital LDO, 0x10192cfa | left |
| 0197 | 0800 | | set | reason of the start, no supply | left |
| 5089 | 1f00 | not set | 0f00 | chip 5 is the **PSRAM PHY**. The last write of `pmu_rf_ana_init` (0x10191242); meaning UNKNOWN. The stock writes it before PSRAM is started from nothing | `analog.c` |
| 700d, 0x4008517c | 0408; bits 3, 8 | | pulse | `pmu_itn_reset_psram_itf` 0x101948b2: the PSRAM interface held in reset (700d 0400) and let go (0008), with two bits of the memory's power domain cleared in between. The stock does it at every start, in `pmu_rf_ana_init` as the USB PLL's domain goes on (`hal_psc_usbpll_enable` 0x1019526c); `hal_psc_mem_enable` has the same | `analog.c` |
| 600d–6049, 700d, 2c0f bit 3 | | off | on | the USB PLL. BOOT2 never starts it: whoever selects a clock from it must start it | left |

The corrections: BOOT2 and the stock read the same fuse word and add it to their own number, so the stock's `vana` is always BOOT2's + 0x2a. Its VUSB is BOOT2's + 0x40, or the same with chip revision 4 and later. The ranges do not overlap
(`vana` 75–93 / 9f–bd, VUSB 151–18f / 191–1cf). Tried with both signs, the ends, values between, random contents of all fuse words, and all revisions of the chip and of the power chip: trims and `vana` do not depend on them.
What the independent review found in this table (VUSB and the revision, 0007, 011a, 7010, 000d) is in it, with the places, which I have looked at.

**`analog_boot()` in `bsp/analog.c`** does the first three rows of that table, 5089 and the reset of the PSRAM interface before the kernel starts, at the moment of the stock and in its order: `hal_cmu_setup` 0x10196384,
then `hal_psram_init` 0x10ada8, which starts PSRAM from nothing.

| # | Step | From |
|---|---|---|
| 0 | look: bus, power chip, clocks, PSRAM controller, values. Anything but BOOT2's state ends here, without a write | ours |
| 1 | wait until the PSRAM controller is idle; reads only. The stock does not put PSRAM to sleep here, and neither does ours: it is started from a reset afterwards | ours |
| 2 | NOR: divider 8, sample delay 4, plain crystal | `hal_norflash_set_boot_freq(7)` 0x101524 |
| 3 | PSRAM's clock to the crystal, SYSPLL off; processor to the crystal, 26 MHz; doublers off | `hal_cmu_mem_set_freq` 0x104328, `hal_cmu_sys_set_freq(7)` 0x104120, `hal_cmu_sys_module_init` 0x10195b72 |
| 4 | the six trims and the 64 other writes to the same chip around them. These rewrite what is there; among them are the PLLs' numbers (below) and the pulses that start their calibration (LIKELY: 2c50 = 500 and 2c75 = 409 stand to each other like 480 and 393 MHz). Then the reset of the PSRAM interface and 5089 | `pmu_rf_ana_init` 0x10190ad0 |
| 5 | doublers on, 50 µs, processor as it was | `hal_cmu_osc_x2_enable` 0x10196052, `_x4_` 0x1019606c |
| 6 | `vana` up in one write, as the stock does; 2 ms | `pmu_dcdc_ana_set_volt` 0x10c804 from `pmu_open` |
| 7 | NOR as BOOT2 had it; 2 KB of our image must read as before | `hal_cmu_sys_flash0_set_freq` 0x1142b8 |
| 8 | PSRAM started from nothing (below) | `psram_init` 0x10b0c4 up to its calibration |
| 9 | PSRAM's delays found anew (below) | `psram_xopi_calib` 0x10b3d4 |
| 10 | the controller's priorities, power-down by itself, its clock gates open; PSRAM tested (below) | `hal_psram_mc_priority_config` 0x10a86c, the end of `hal_psram_init`; the test is ours |

On the way back the supply goes down before step 4, not after it: the new trims at 1100 mV are a state that every start of the stock goes through, BOOT2's trims at 1250 mV are not (found by the review).

**PSRAM after the supply: started from nothing, as the stock does.** Asked by the coordinator after e4cd193, which went on with BOOT2's delays. PROVEN by the code and by running it from BOOT2's state: `BootInit` 0x1019069c calls `hal_psram_init` 0x10ada8 without any condition,
after `hal_cmu_setup`. That raises `vana`, takes controller, PHY and PSRAM out of reset and calibrates. So 1250 mV with BOOT2's delays has never existed on these glasses. The first version of this (bc364c9) kept PSRAM's state and only calibrated again;
the review found three questions in that (how PSRAM wakes after a long power-down, 5089 changing under a chip that keeps its state, going on without a reset after a failed search), and the coordinator decided: the stock's way, all of it. So step 8 is the stock's,
write for write (`tests/bt/analog.py` compares every write and wait):

1. The memory's power domain, the steps not yet done (`hal_psc_mem_enable` 0x10195130; with BOOT2's state usually none). PSRAM's clocks and resets on (`hal_cmu_psram_clock_enable` 0x10420c), the controller's clock gates closed.
2. PSRAM's clock to the crystal, 24 MHz. The PHY's clock and its analog part (`hal_cmu_psram_phy_init(1)`, `psramphy_ana_bypass_bg_config` 0x105b0ec8: nine registers of chip 5), 1 ms.
3. The DLL started in range 3 at 24 MHz and given 2 ms to lock (it may not: the stock goes on either way), then all delays half of its count (`psram_dll_dly_init` 0x10aef2). `dll_slow` in the record is that word.
4. PHY and controller set up (`hal_psram_phy_init` 0x10a2a8, `hal_psram_mc_init` 0x10a8b4, default parameters, the timing for 24 MHz), then the chip: no-operation, clock on and off, its reset, its three mode registers for 200 MHz (8 = 43, 0 = 1c, 4 = 98), the timing for 200 MHz.
5. PSRAM's clock to SYSPLL, 200 MHz.

Then the calibration (step 9):

1. The DLL counts how many of its steps make one clock: 5051 bits 0–5, at most 31 are used. Up to 250 MHz it begins with range 3, the last there is, so nothing has to be searched there. No lock: the stock stops, ours goes back.
2. Stride = an eighth of the count, at least 1. For every pair (clock delay, receive delay) from 0 to the count: the chip select's delay is the clock's less 4 (if that is more than 4), then 256 words each at 0x38000000 and 0x38100000 are written and read.
3. `find_the_largest_window_of_2d_array` 0x105aa6e0: the largest square of pairs that worked, made longer in the direction in which it can become longer. Less than three pairs wide: the stock stops ("dqs window is too small"), ours goes back.
4. The middle of it into 5005, 5025 (chip select, clock), 5006, 5026 (receive) and the same registers 10 higher.

The way back is the same with BOOT2's values: supply down, BOOT2's trims, the interface reset, BOOT2's 5089, PSRAM started from nothing again, then BOOT2's DLL range (it must lock) and its eight delay words instead of a search, then the test.
No path goes on with PSRAM that was not started from a reset: a failed test there resets the chip. Nothing in PSRAM has to survive (asked of the boot agent; .psram is neither loaded nor cleared, and nothing before `analog_boot()` uses PSRAM).

**The test** (`memory_good()`), before the first change, after the calibration and after a way back. Through the window past the cache, at the one clock PSRAM has with us (the 200 MHz setting; BOOT2 chose it and we never change it). Everything is written before any of it is read.

| Where | When | Patterns |
|---|---|---|
| 16 KB at 0x1a100000 and the last 16 KB below 0x1b600000 | all three times | four: pairs of words opposite in every bit; the two halves of a word opposite, so that every line of the 16-bit bus changes with every transfer; both turned round. Written as bursts of 16 bytes and read as words, and the other way round. The address is in the data |
| 32 bytes in every 2 KB of 0x18000000 to 0x1b600000, 27,648 places: every address from bit 11 up, so every row and bank, however the chip divides them (its page size is not known to us; 1 or 2 KB is usual) | after the calibration and after a way back | two of them |

A test that fails after the way back, or at the very start, is not `intact`: the chip resets. Later, in the running system, `analog_check()` tries 64 KB of its own again (what it wrote the last time must still be there, then something new); the boot code calls it
20 s after the start and then every minute from a thread of low priority, and a wrong word ends the trial. The stock has no such thing.

**The PLLs' numbers.** One 64-bit number each, bits 0–15 in the first register, 16–31 in the second, bit 32 in bit 0 of a third. Both PLLs keep the frequency BOOT2 gave them; a wrong number here would have moved them.

| PLL | Function | Frequency | Number = f × 2^24 / 24 MHz, rounded | Registers | Values |
|---|---|---|---|---|---|
| BBPLL | `bbpll_pll_update` 0x10190a60 | 480 MHz | 20 × 2^24 = 0x14000000 | 2c48, 2c49, 2c4a bit 0 | 0000, 1400, 0 |
| SYSPLL | `syspll_pll_update` 0x10190998, number at 0x10191268 | 786.432 MHz = 2 × 393.216 | 32.768 × 2^24 = 0x20c49ba6 | 2c6e, 2c6f, 2c70 bit 0 | 9ba6, 20c4, 0 |
| USB PLL, not ours | `usbpll_freq_pll_config` 0x10194ab8 | 960 MHz | 40 × 2^24 = 0x28000000 | 603c, 603d | 0000, 2800 |

Calculated by hand, written by the stock in Renode (another emulator, with the Armv8.1-M instructions; run of 2026-12-08, every call of `hal_analogif_reg_write` logged) and ours: all equal. In the same Renode run all 70 steps of the table in
`analog.c` agree with the stock in register, order and value under their mask, and it writes `vana` aeae / 40ae and VUSB 1b0 (no fuses there).
In that run the stock also calibrates PSRAM (`hal_psram_init`, DLL count 0x10, every pair works in Renode). Its 502 writes to the PHY from the first delay on are ours, in the same order; where a value differs, only in bits that write does not set and that came from before
(the stock's PSRAM comes out of a reset, ours from BOOT2's delays); the end state is the same. Before the search the stock sets default delays from the DLL count at 24 MHz (`psram_dll_dly_init`), which ours does not need: the search overwrites them.
The formula is in `usbpll_freq_pll_config` (PROVEN there); that the other two constants come from it is LIKELY, they fit it to the last bit. So the crystal has 24 MHz, whatever the stock's names say ("26M"): 26 and 52 MHz in this file are those names. **The first version of `analog.c` had 2c49 = 0000 and 2c6f = 9ba6**, because the CPU emulator and
the listing both read the stock's 64-bit shift as something else (section 8). The boot agent found it with BOOT2 in Renode, before anything was committed. Since then step 0 also calculates what the table would leave in every register outside the trims
and refuses (-4) if that is not what BOOT2 left; the two pulse registers 2c4e and 2c73 are left out of it.

Each trim, 5089, both `vana` registers and PSRAM's delays are read back; old, new and read-back value are in the boot record. If one is refused, NOR reads wrong, the DLL does not lock or PSRAM fails, **all of it runs once more with BOOT2's values**, and the image goes on with those
(`intact`). Only if that fails, too, the chip resets. Every wait ends by a count if the timer stands.

Found while writing it: **NOR does not run from the plain crystal when BOOT2 hands over**, as this file's author believed, but from the crystal × 4, divided by 2 (0x40000060 = 0x1e702, 0x40190014 = 0x00025010 with a chip pair that answers; the
sample delay in bits 12–15 is calibrated). The first model had no flash chip that answers its number, and BOOT2 falls back to its slow setting then. Stopping the doublers without step 2 would have stopped the processor on its next instruction from NOR.
PSRAM controller after BOOT2: 0x40320024 = 0x0a (wakes by itself), 0x403200a4 = 0x7d0, 0x403200e8 = 0; anything else ends at step 0.

**Reading the report of the first trial** (`struct analog_boot`, `analog.h`). It is the only look at the real chip.

| Field | What it says |
|---|---|
| `dll_slow` | register 5051 at 24 MHz, before the controller is set up; half its count are the delays until the search |
| `dll` | register 5051 before and after: bit 6 locked, bits 0–5 the count. Equal: `vana` does not feed the PHY or it regulates it away. Different: the delays had to move, and e4cd193 would have run beside its window |
| `works`, `stride`, `side` | the map of the search: row = clock delay / stride, bit = receive delay / stride. A good chip has one block with room around its middle |
| `window`, `delay` | edges of the chosen block; registers 5005 5006 5025 5026 before and after |
| `wrong`, `wrong_at` | wrong words and the first one's address: at the start, after the calibration, after the way back. 0xffffffff = that test was not made |
| `result`, `stage`, `intact` | which way it ended; 0 = as the stock. -10 = no window as wide as the stock asks for, -9 = the window was good but the test was not |

### After the first trial (201)

**PROVEN.** Trial 201 passed the entry memory test and refused at step 0 on `5051 = 0020`. The retained record has -3, stage 0 and intact 1. The ten running checks over 600 s also passed on BOOT2's settings. [Trial report](../TRIAL-201-RESULT.md)

**PROVEN.** Bit 6 is the lock status the stock samples during DLL calibration. AP 1.0.4.12 `psramphy_is_dll_lock` reads `5051` at 0x105b16a2–0x105b16ae and extracts bit 6 at 0x105b16b2. The next two helpers extract bits 7 and 8 at 0x105b16ce and 0x105b16ea. The count is masked with `0x3f` at 0x105b1798. The wait checks bit 6 again at 0x105b1764–0x105b1768 and returns 3 on timeout at 0x105b177e. AP 1.0.7.22 repeats the same extraction at 0x104dcb72 and timeout at 0x104dcc24–0x104dcc3e. `5052` holds the two-bit range at bits 11–12, inserted at AP 0x105b170e and BOOT2 0x1007d7d2.

**PROVEN.** AP 1.0.4.12 branches to `hal_psram_init` at 0x101906be via 0x10196800. `psram_init` at 0x10b0c4 sets up power and clocks, runs `psram_open` at 0x10b0fe and switches to 200 MHz at 0x10b106. The first DLL poll follows the reset, range, clock and reset release at 0x10a3bc–0x10a3d4 in the 24 MHz start. The next instruction at 0x10a3d8 discards the wait result. At 200 MHz `psram_xopi_calib` calls the range routine at 0x10b3e2, which checks for timeout and asserts at 0x10a120–0x10a134. There is no DLL lock precondition on entry to AP PSRAM initialization.

**PROVEN.** BOOT2 1.0.7.22 copies the code at flash 0x10046564 to ITCM 0x100000 at 0x10040726. Its call at 0x100409ee reaches ITCM 0x1076ac through 0x10046060 before the AP jump at 0x10045fcc. It switches back to 200 MHz at 0x107982 and calls calibration at 0x107988. The XOPI routine at 0x107c48 calls the range routine at 0x107c56. The range routine asks for 2 ms at 0x106b48 and asserts on timeout at 0x106b50–0x106b64. The wait reaches BOOT2 flash 0x1007d7e4 through ITCM 0x10fdd0. It reads bit 6 at 0x1007d776 and checks it again at 0x1007d828–0x1007d82c. After the poll, 0x106b2a and 0x106b2e clear the two software overrides in `0x40328050` via 0x106ab4–0x106ab8 and 0x106ac4–0x106ac8. Calibration then writes the chosen delays at 0x107d5c–0x107da8. BOOT2 enables automatic memory power-down at 0x1076b8–0x1076be and opens the controller gates at 0x1076c2.

**UNKNOWN.** The override release gives control back to the PHY. The instructions do not establish the silicon lock readback after that, whether idle power-down drops it, or whether the count word resets to `0020`. BOOT2 selects the 200 MHz PSRAM path and calibrates with a lock. The entry refusal stays until a lock-clear handoff state and its restore requirements are established. The memory test proves that the saved settings work at entry. Restore retriggers a DLL lock and tests memory after replaying the saved range and delays, so it has no software dependency on the old lock sample. It still depends on the saved mode being one that this restart and replay can reproduce.

**PROVEN.** Bit 23 of `0x40000060` belongs to the second AP NOR clock selector. The AP's `hal_cmu_sys_flash1_set_freq` (`hal_cmu_flash2_set_freq`) selects bits 22–23 together for PLL clock levels 16–19 at 0x1044a4, sets them at 0x1044ca, and clears that field on slower choices using the mask at 0x104504. BOOT2 does the same at 0x103428 and 0x10344e/0x103450. The 200 MHz memory path instead sets bit 23 of **AON** `0x4008004c` at BOOT2 0x1032d0 and 0x103332. **UNKNOWN** where the lone second NOR bit seen on the glasses comes from. It is outside the clock checks and writes of this driver.

`analog_boot()` records the entry CMU and AON words, raw `5051` and `5052`, the PHY overrides and all eight saved delays in the retained console log. Bounded failures have a line with the step, error and raw values. Stages `0x100` and up are the way back. A timeout from the 24 MHz DLL wait, the SYSPLL lock poll or a delay timer can appear on a run that continues. The report layout and reset path stay the same.
| `us` | the whole step, by the 16 kHz timer 0x40080050 |

If it was undone or left out, the radio starts all the same, at 1100 mV with BOOT2's trims (the coordinator's decision: a weak link that brings the report is worth more than none). **Such a run says nothing about the radio**, and the report says so in plain words.
The stock never runs its radio like that. I know of no harm and found nothing in the code that would cause one, but what transmitter and synthesiser do at 1100 mV with the stock's radio settings is UNKNOWN.

**VUSB.** `btdrv_start_bt` only switches it on; its voltage comes from the stock's `pmu_open` (0x10193a52), long before. Ours raises it as the stock does, in the same steps, while it is off, reads it back, then switches it on: `radio_supply()`.
The target comes from BOOT2's level alone (the reviewer's rule, the coordinator's decision): BOOT2 has added the same correction from the fuses, so its level 0x151–0x18f means the stock's is 0x40 higher, 0x191–0x1cf (chip revision 4 and later) means it is
the stock's already; both registers must agree. Anything else stays as it is, is switched on, and the report says `other`. Fuse word 0x19 is still read, twice, but only to say whether its correction gives the same
(`vusb` in the link's report: before, then, `stock` or `other`, the fuse word, `agrees`, `disagrees` or `unread`).
Candidate 1 goes to the middle value and ignores the fuse: up to 31 steps off, in either direction, because the comparison had run with empty fuses only.

| Type | Registers | BOOT2 | Stock and ours |
|---|---|---|---|
| 6 (0x18fX / 0x0650), the owner's | 8a active, 8b low power, 73 bits 5–13 | 0x170 + c; chip revision 4 and later 0x1b0 + c | 0x1b0 + c in steps of 10 |
| 7 (0x18f0 / 0x1050) | the same | sets none: BOOT2 1.0.7.22 stops with its crash output before that, at the same place as with the types it refuses. So LIKELY no glasses have it | 0x1a7, no correction |
| 4, 5 (0x189, 0x18a) | the same | 0x17e + c; chip revision 4 and later 0x1be + c | 0x1be + c |
| 1, 2 (0x185, 0x186) | 0c bits 5–9 and 0–4, 73 bits 5–9 | 0x12; chip revision 4 and later 0x15 | 0x15 in steps of 2, no correction |

With another type than 6 `analog_boot()` writes nothing: the radio then runs with BOOT2's `vana` and trims.

### Types of power chip, and the two frame lengths

The analog bus has chips 0 and 3 (the power chip), 2 (crystal, PLLs, radio), 5 (PSRAM PHY), 6 (USB PLL) and more. The stock speaks 29-bit frames to all of them only if register 0 of the power chip says 0x18f. Otherwise chips 0 and 3 take **25-bit** frames with
another layout, the others still 29 (`hal_analogif_open` 0x10196130, `_reg_read` 0x106c1c, `_reg_write` 0x106d30; PROVEN, recorded with each type):

| | 29 bits | 25 bits |
|---|---|---|
| controller +0 | 0x1c0100 | 0x180100 |
| frame | read = bit 28, register bits 18–27, value bits 2–17 | read = bit 24, register bits 16–23, value bits 0–15 |
| page | address bits 10–11 | address bits 8–9 |

A frame of the wrong length would reach another register. Until 2026-12-08 `bt.c` wrote 0x0c in 29 bits with every type; an independent review found it. Now `bus_begin()` alone decides the length, and the controller is back at 29 bits
before the lock is given back, because `input.c` and `audio.c` expect that. With types 0 and 3 (0x183, 0x188) the stock AP itself stops: `!(pmu_type == PMU_CHIP_TYPE_1803 || pmu_type == PMU_CHIP_TYPE_1808)` in `pmu_open`. BOOT2 has the same assertion.
Those and unknown ones end our start with `BT_OTHER_PMU` (-9) before anything was written. The other drivers write to types 6 and 7 only (`pmu_type()` in input.c, `pmu_here()` in power.c, the check at the start of
`switch_on()` in audio.c); the first thing written on this bus by our image is in `input_hold_reset()`, behind that check.

### Flash chips: neither our code nor the radio program reaches one to change it

A full rollback writes the BTH core’s own flash chip (`0x28000000` uncached, `0x2c000000` XIP, controller `0x50140000`). Recovery uses the 48 bytes at `0x283fe000` to calibrate the read interface for device 1. An AP-only rollback requests no writes to device 1. (stock-audio part 6, PROVEN) [Recovery runs §4](../RECOVERY-RUNS.md#4-the-bth-flash-can-stop-a-full-rollback-half-way)

| Question | Answer |
|---|---|
| Does `bt.c` touch that chip, its controller or anything on the BTH core's side? | **No, PROVEN**: no access to 0x28…, 0x2c… or 0x5xxxxxxx in the whole start (`registers.py` fails on one). The BTH core's own bits (power 0x40085044, clock 0x80 and 0x11000, reset 0x100 and 0x1300 in 0x400800cc / c8) are not among the bits written. |
| Does the radio program? | **No, PROVEN for every address it contains** (`tests/bt/radio_addresses.py`: 581,586 of 625,364 bytes followed, the rest is text and tables): no flash window, no flash controller, neither of this chip nor of the AP's or the NAND. One number looks like one, 0x2814000a; it is four default settings. |
| What does it reach outside its own blocks? | 0x40000144 and 0x500000a4 / 0x5000007c: mailbox flags to the AP or, with another setting than ours, to the BTH core. 0x40080008 = 0x4000: gives up its own clock vote before it sleeps (LIKELY; the stock AP leaves that bit alone when it sleeps itself). 0x40080168: its own start address. 0x40081000 = 1: a debug pin, only if a vendor command switched it on. 0x40085098 / 9c: in the handler of a vendor command we do not send. |
| Through an address the host sends it? | Only vendor commands can; ours are fixed (`bt_tables.h`), and the 93 registers it saves over sleep are all 0x6d… or 0x6e…. A phone cannot send HCI commands. PROVEN |
| Can it change the chip's supply? | It has no way to the PMU: its analog window 0x6e0b0000 takes a 10-bit register number and a page, no chip select (LIKELY the radio part only). `bt.c` writes only VUSB's registers of the PMU (0x0c, 0x8a, 0x8b, 0x73), with the stock's values. Which supply feeds the flash chip is UNKNOWN. |
| Can it leave the chip in a state a reset does not clear? | It would need the controller, the window or the pins; it has none (PROVEN for controller and window, LIKELY for the pins). The same program runs in the stock at every start beside a BTH core that executes from that very chip. |

The limit of this: addresses calculated at run time are covered by their base. All fifteen places that load one of the five shared bases were read; their offsets are the ones named above.

### Temperature

`bt_temperature_comp_handler` 0x1058fffc, every 10 s, from the PMU's temperature. Below 5 °C (back at 10 °C) it changes 21 analog settings, among them the crystal's drive: `bt_temperature()`, called
by the host with the temperature of the cells. **Not there, and not for the first trial:** the correction of the transmit power below 0 °C and above 40 °C (`btdrv_compensate_txpower`). Without it the transmitter is a little
weaker or stronger than the stock's outside that range; a trial indoors does not get there.

### Crash and reset

The stock has no restart of the radio core alone. If it does not wake up (9 tries of 0.5 ms) or stops answering, `btdrv_btc_fault_dump` writes its registers to the log and the whole chip resets (PROVEN).
Ours: no answer to a command for 2 s, or no wake-up within 4.5 ms, ends the session and calls `boot_reset(BOOT_RESTART)`, not within the first minute and only if the radio had worked in this boot. Without
other traffic a question goes out once a minute to notice it. A radio that never
worked does not cause a reset loop: the image stays up without Bluetooth, `bt_status.stage` says how far it came, and the trial's own time limit ends it.

## 3. Transport

"Intersys": lists in shared memory and flags at 0x40000140 (`hal_intersys_*` 0x105b9ed4–0x105ba734). Channel 0 carries HCI (type byte first), channel 1 wake messages. PROVEN.

| What | Where |
|---|---|
| receive list | 0x68004000 + 8·ch holds the address of the first descriptor, in the radio's RAM |
| transmit list | 0x68004004 + 8·ch holds the address of **our** list head |
| descriptor | next, type (0 HCI, 1 audio), length, data. AP transmit descriptors add an in-use byte in a fifth word |
| flags, write 0x40000140 | 0x10 << ch tell the radio; 0x100 << ch let "received" interrupt; 0x1000 << ch let "sent" interrupt |
| flags, read | 0x01000000 << ch received; 0x10000000 << ch sent; 0x10 << ch not yet taken |
| write 0x40000144 | 1 << ch "sent" seen; 0x100 / 0x1000 << ch hold the interrupts back |
| receive list done | 0x6e030054 = 0x40000 << ch |
| interrupts | 102 + ch sent, 104 + ch received, priority 0xa0 |

- Our transmit memory is at the stock AP's addresses in always-on RAM (heads 0x23c0b248, descriptors 0x23c0b158, data 0x23c06838, three buffers of 0x618 bytes per channel): the radio core can read it there, for sure.
- The receive IRQ masks its flag and wakes the host thread. `bt_poll()` walks the list, copies exchange-RAM packets into AP RAM with byte loads, and acknowledges the list after the callbacks return. See [After the third trial (204)](#after-the-third-trial-204).
- **Wake messages.** Before the AP touches the radio's RAM or registers it sends message 1 on channel 1 and waits until the core is awake, afterwards message 2 (`bt_hold`, `bt_release`). HCI traffic needs neither.
- **Cache and memory attributes.** 0x68000000–0x687fffff and 0x23c00000–0x23c1ffff must not be cached and 0x6d000000–0x6effffff must be device memory. In Armv8-M's default map 0x6xxxxxxx is *cached RAM*. The boot code's MPU map covers all three; `bt_start()` asks it (`boot_memory_is`) and returns `BT_NOT_MAPPED` before the first access if not.

## 4. Who the device is

All read only, at the uncached alias of the NOR (PROVEN by code; the layout was tried on data built by the test and on the emulator's flash, **not on a dump of real glasses**).

| Data | Where | Used for |
|---|---|---|
| factory record, two copies | 0x30ffc000, 0x30ffe000 | classic address, LE address, factory name, crystal trim |
| device data | 0x30ff2000 (magic 0x0135011b at +0x1ffc) | product string +0xf: model 6 or 7 ("EU"), colour "-2A" 1, "-2B" 3, "-2C" 2; serial +0x32; lens flag +0x1e5 |
| user data, two copies | 0x30ff0000, 0x30fee000 (magic 0x013500c2 at +0x1ef4, versions at +0x1eec / +0x1ef0) | owner's name +0x1d70; bond record +0x1cec: state +0x10 (2 = bonded), phone id +0xa |

Without a valid Bluetooth record ours advertises 52:4E:00:00:00:01 and says "NO RECORD". A valid Wi-Fi trim can still set the crystal.

### After the first trial (201)

**PROVEN:** the stock accepts records that 201 rejected. At 1.0.4.12 `0x10546f64`–`0x10546f82` the magic is the halfword 0xba80 and the
version is the next halfword, 1 or 2. At `0x10546f84` the v1 CRC covers 0x120 bytes from +8, stored at +4. At `0x10546fcc`–`0x105470a8`
the v2 length at +0x12c has only upper bounds (end at or below +0x1000 and length at or below 0x264). The CRC at +0x130 covers exactly that
length from +0x134. The backup repeats these tests at `0x10547014`–`0x10547048` and `0x105470ba`–`0x1054718c`. Both CRC calls pass 0.
`crc32_c` at `0x10591318` complements the seed and result and uses the reflected table at `0x18297648` (0xedb88320). 1.0.7.22 has the same
tests at `0x10471d9c`, CRC routine at `0x104bc570` and table at `0x181dc330`.

| Bytes, relative to the BT record | v1 | v2 |
|---|---|---|
| Classic / LE, 6 each, HCI order | +0x10c / +0x114 | +0x238 / +0x240 |
| Classic name, NUL terminated | +0x10 | +0x13c |
| Crystal word | +0x124 | +0x250 |

The v1 loads at `0x10546f9e` and `0x10546fb0`, and the v2 loads at `0x1054711c` and `0x1054712c`, copy the bytes without testing their
values. The getters at `0x105476b4`, `0x105476d8`, `0x105478a8` and `0x10547a9c` use the offsets above. **LIKELY:** 201's 0x144 minimum
or its all-zero/all-FF address test caused "NO RECORD". The real record's length, CRCs, name source and LE bytes are **UNKNOWN**.

`factory_section_init` registers NOR 0 modules 9 and 10 at `0x10547514`–`0x10547570`, with the fixed base from `0x10547664`
and 0x2000 bytes each. The opens load `0x30ffc000` and `0x30ffe000` directly through the uncached alias (BT literals `0x105471ac`,
`0x105471d8` and 7.22 `0x10471ff4`, `0x10472020`). Two 8 MB NOR chips are in parallel on the AP controller (boot map, section 4.4
of [Boot and rollback](../BOOT-AND-ROLLBACK.md)). No offset is derived from the chip ID or looked up in a partition at read time.

Stock opens Wi-Fi first, then BT (`0x1054759a`, `0x1054759e`), choosing primary then backup independently. Wi-Fi at +0x800 checks
the same magic and versions and compares CRC(+8, 0x2c0) to +4 (`0x10547238`–`0x10547278`, `0x10547292`–`0x105472d4` and 7.22
`0x10472064`). The +0x19 flag must be 1 to use the +0xe trim (`0x1059d9d0`–`0x1059d9d8`). The radio otherwise tries the BT trim,
where a raw zero means unavailable, then 0x100 (`0x1058face`–`0x1058fafa`, `0x10593430`; 7.22 `0x104bacfa`–`0x104bad26`).
Stock also repairs whole sectors at `0x1054760c` or `0x10547620`, preferring the calibrated copy when Wi-Fi's +0x18 is 0xba/0xff in one
and another value in the other (`0x10546f20`). We select valid records in memory and leave both sectors alone. If both sectors fail,
the stock reset can write `00 11 22 33 44 55` for both radios (`0x105473a6` from `0x1828dab7`, stores at `0x105473ea`, `0x105473f8`).
APC1 keeps its defaults on a failed read (`0x10cfa2ac`, `0x10cfa2c0` skip NULL). These are `1e 57 34 45 56 67` and
`be 99 34 45 56 67` in HCI order (APC1 file offsets 0x5a8b6 / 0x5a8bc and 0x5dd8e / 0x5dd94 in 7.22).

AP factory RPC reads both addresses at `0x105469c0` / `0x105469de` (7.22 `0x10471808` / `0x10471826`). APC1 requests operations
0x20 / 0x21 at `0x10c6b1d8` / `0x10c6b1f4` and stores the replies at `0x10c6b22c` / `0x10c6b232`. The FC72 builders at
`0x10cb6390` / `0x10cb63d4` copy the cached bytes as-is after selector 0 (classic) or 1 (LE). In 7.22 APC1's readers are
`0x10c6e6b8` / `0x10c6e6d4` and the builders are `0x10cba84c` / `0x10cba890`. Scan response takes the adapter's classic address
cached by `local_device_info_init` at
`0x107631d8`–`0x107631de`, then reverses it at `0x108324f4`–`0x10832502` (7.22 `0x1069de88`–`0x1069de8e`,
`0x108a066c`–`0x108a067a`). GATT status does the same at `0x10760984`–`0x107609a8` (7.22 `0x1069aec8`–`0x1069aef0`).
This address path uses the NOR factory record.

Device and user registration literals are at `0x10548628`, `0x10548cb8`–`0x10548cc4` (7.22 `0x104735e0`, `0x10473c70`–`0x10473c7c`).
`fac_data_get` and `user_data_init` copy via `app_flash_sync_read` at `0x12d45e`, then `0x12d0ce` to `0x12cad4`, which reads the registered
uncached addresses into RAM. Device magic is checked at `0x1054873e` and again before the advertising product copy at `0x10832732`.
User magic and version select the copy at `0x10548b30`–`0x10548bf4` and 7.22 `0x10473ae8`–`0x10473bac`. The primary wins ties.
The name tag is checked at `0x10763070`–`0x1076307c`. The factory name is used when the saved name is absent and passes
`is_factory_bt_name_available` at `0x10762e58` (7.22 `0x1069dad4`), which rejects NULL, empty and "cust_bt".

## 5. Commands after the start

The host sends what the stock's host sent in the recording, without the classic part (`next_step()` in `rayneo_ble.c`):

`0C03` reset, `1005` and `2002` buffer sizes, `0C33` our buffers (6 × 1700), `0C31 01` controller-to-host flow control, vendor `FC72` LE address and classic address, `0C01` and `2001` event masks, vendor `FC8F 33 03 00 01`,
`0C6D 01 00`, `2005` LE address, vendor `FC77 01 01 D0 07 32 00 00 00`, `2024 fb00 9042` default data length 251, then four times `2018` for random numbers and the advertising commands. Read-only questions of the stock (versions, features) are left out.

- **Addresses.** The controller gets both with `FC72`. Advertising uses the public LE address.
- `FC77` configures controller sleep and slow-clock measurement. `FC8F` writes controller settings whose full meaning is UNKNOWN. The stock uses `FC0F` to seed its native Bluetooth clock. See section 13 for their decode. A refused command ends the start only if there is no link without it (reset, buffer size, LE event mask, advertising).
- **The radio's buffers for us**: whatever `2002` says. The emulator says 20 × 27 bytes; **the real value is UNKNOWN** and is in our counters (`aclSize`, `aclCount`).
- **Flow control both ways.** Our side returns credits with `0C35` only while the frame buffer has room for six full packets, so a slow module slows the phone down and nothing is lost.

### Advertising, byte for byte as the stock

`build_adv_packet` 0x10832460, 0x108324c0, and the recorded trace. PROVEN.

- Data: `02 01 00`, `n+1 09 name` (at most 18 characters), `03 03 1D B8`.
- Scan response: `13 FF 16 57`, model, classic address in display order (6), colour | 0x10, state, phone id (6, only if bonded), lens flag. State = bond state | 0x10 if new phones are allowed.
- Extended commands (`2036`–`2039`, set 0x11) with legacy packets, 30 ms, public address, 0 dBm, all three channels, for ever. After a connection the set is removed (`203C`), as the stock does; on a disconnect it is made anew and advertising begins again at once.
- Difference: the stock stops after 180 s if it was never bonded. Ours does not: without advertising the owner could not flash back.

### Connection

- **Parameters as the stock asks** (`gatt_conn_param_on_data_activity` 0x10772cb4): 30 ms, latency 0, timeout 5 s on the first data; 120 ms after 30 s of silence. `rayneo_ble_fast(true)` asks for 15 to 30 ms while something is streamed. The iPhone did not grant 15 ms (measured); anything in the range counts as granted, so ours does not ask again and again.
- **MTU** up to 515: that is 512 bytes in a notification, the longest attribute value there is. Our app's phone reports 515 with the stock too.
- **Data length** 251 is proposed as the controller's default; if the link is still at 27 after 1 s, ours asks (`2022`). **PHY**: the stock asks for nothing. Ours only reads what is in use (`2030`) and reports it.

See [section 13](#13-after-the-second-trial-203) for connection failure and advertising recovery.

## 6. Attribute table

The same handles, UUIDs and properties as the stock (PROVEN in Renode: the same phone read all 16 services, characteristics and descriptors of both, no difference). An iPhone keeps the table of a bonded device; because it is equal, a change of firmware back and forth needs no "service changed" and breaks no cached handle.

| Handles | What |
|---|---|
| 0001–001f, 1800 | 0003 name, 0005 appearance, 0007 central address resolution, 0009 preferred parameters |
| 0020–003f, 1801 | 0022 service changed (CCC 0023), 0025 / 0027 / 0029 robust caching: they exist and answer error 0x85, as the stock's |
| 8000–80ff, B81D | 8002 notify `7DB3E235-…EA4B` (CCC 8003); 8005 write `EA8B70D5-…C4F9`, with and without response, reads "Hello RAYNEO!"; 8007 pairing information `EA8B60C5-…C5F9` |

Pairing information, 20 bytes: classic address in display order, state, phone id if bonded, zeros. Writing it with a response needs an encrypted link, else error 5: iOS then starts pairing.
Deliberate differences: reading CCC 8003 hangs the stock's server; ours answers. For appearance, address resolution and preferred parameters the stock sends leftover memory (Renode: `00000000`, `50`, `a8c87b1bd4af751b`); ours sends valid values. Handles and properties are equal, compared with the stock's table read in Renode.

**Read by blob, find by type, queued writes, requests too short or with impossible handles** answer with the error the specification asks for (482,019 checks in `test_host.c`, with a fuzzer).

## 7. Pairing keys

The stock's host keeps them in `/data/bt_config.conf` on littlefs in NOR (offset 0xBB0000, 384 KB). 3,638 bytes: 8 records of 0x1bb bytes from +0x5a; in each the identity address, LTK + random + EDIV at +0x150,
IRK at +0x1a4. PROVEN in the code of APC1; the size, the file name and the file system's layout also from a file the stock wrote in Renode. No key was in that file (the simulated pairing failed at its DHKey check), so **our reading of a key has never met a real one**. That is the **AP's main NOR chip**, seen at 0x30bb0000, not the BTH core's. `bt_bonds()` only reads it, once
at the start, through a memory-mapped device whose write and erase functions return "read-only" and a littlefs mount with `ro`, which never formats. There is no code that writes a key; what we use of them is in RAM and gone with the power. The file is cleared from
the heap after parsing. So there is nothing to switch off in a trial image. The host answers the phone's key request from it, so a phone that is bonded with the stock
stays bonded when it meets our firmware. Byte order of the IRK: LIKELY (tried only against test data).

**Who needs a key at all.** Only an iPhone that has a system pairing with the glasses; it then asks for encryption with its stored key. Our app does not make one: it registers as a guest over an
unencrypted link, and system pairing is off in builds 14 and 15 (`SYSTEM_PAIRING = 'off'` in inbox.js; `lens-native/firmware/docs/ANCS-BOND.md`, "why the iPhone never bonds with the glasses").
The stock's own app may have made one earlier; whether the owner's phone has one is UNKNOWN. So a real key is **not needed for the first trial**; notifications (ANCS) are what needs it.

**No new pairing** (decision): a new bond would have to be written to that file, and a first image writes no flash. Pairing requests get "not supported". The phone must have been paired with the stock before.
Our app's own channel (guest registration) does not need encryption. What iOS does when a bonded device refuses its key: it asks the user to forget the device. `keysMissing` in the report counts that case.

## 8. Comparison with the stock, and what it cannot show

`tests/bt/registers.py STOCK SYMBOLS BOOT2`: the stock's own start code and our `bt_start()`, compiled for the target, run in a CPU emulator against the same registers: once all zero, else random and equal for both sides,
and beginning with the analog registers as BOOT2 leaves them.
Result 2026-12-08, for every type of power chip that the stock runs with, zeros and up to three random sets each, **and with fuse words that hold a correction**: both signs, the ends (±31), ±1, values between and random contents of all words.
BOOT2 1.0.7.22 with types 1, 2 and 4 to 7, BOOT2 1.0.7.15 with type 6. 1,480 to 1,685 accesses of the stock, **0 unexplained** of ours, VUSB's voltage written in the stock's steps and inside the range it can reach, no frame of the wrong length, the bus left at 29 bits,
and no radio register ends up different. For type 6 ours begins with the trims and `vana` that `analog_boot()` leaves, for the others with BOOT2's, and the trims differ there. Types 0 and 3: refused without a write.
Type 7 starts from what BOOT2 leaves for type 6, because BOOT2 itself stops with it (section 2). Also with chip revision 4, where BOOT2 leaves the stock's VUSB already, with the owner's metal 1 in each of its three places, and 25 more: the fuse word read wrong (one step, the sign, zero, all ones too many) or not at all, where VUSB is still raised as the stock does and the status says that the fuse disagrees or was not read; and BOOT2 levels outside both ranges or two registers that differ, where VUSB stays as it is, is switched on and the status says `other`. Faults put in on purpose are found: a trim written, only long frames, VUSB without its correction (as it was until 2026-12-08) or with the wrong sign.

The differences that are allowed (counted by the tool, type 6):

| Count | Difference |
|---|---|
| 148–222 | the stock raises the core supply around each fuse read |
| 44 | ours raises VUSB's voltage; the stock did at its own start |
| 8 | ours reads the trims and `vana` for the report (section 2) |
| 24–36 | fuse words and waits: the stock's reader is in this run, ours is `io_fuse()`, compared in `tests/display/compare.py` |
| 9 | ours opens the analog bus and checks that the right chips answer |
| 4 | the stock closes both channels at the end, its host on APC1 opens channel 0 again; ours stay open |
| 3–4 | the stock reads the chip numbers again for its log |
| 2 | wake messages: the stock sends one before each block of memory, ours one for all |

**The emulator's processor.** Stock, BOOT2 and our image are built for Armv8.1-M, Unicorn has only a Cortex-M33. It takes the 64-bit shifts (`lsll`, `lsrl`, `asrl`) for an `orrs` with pc or sp and goes on with a wrong number; Capstone lists them the same way.
Until the evening of 2026-12-08 these comparisons ran so. Now `tests/armv81m.py` carries them out, stops at what it does not know, and a disassembler is asked afterwards whether anything else was executed that the two cores read differently. Everything in this file
that came from running code was repeated. My own version of the same handling and this helper give the same trace, access by access, for BOOT2's whole start, the stock's start and its radio start (types 1, 5, 6, two states). What had been wrong because of it:

| Came from | Shifts met | Changed |
|---|---|---|
| BOOT2 1.0.7.22 and 1.0.7.15 from the first instruction to the operating system | 10040c7c, 10040d44 (the PLLs' numbers), 10f2b4, 10f2de, 1007d7f6 | **2c49 0000 → 1400, 2c6f 9ba6 → 20c4.** No device register. Trims, `vana` 84, VUSB 170, clocks, NOR and PSRAM settings stand |
| stock: `hal_cmu_setup`, `pmu_boot_init`, `pmu_open`, `psram_init` | 101909ac, 10190a74 (the same two), 10194ade (USB PLL), 105b1732 (a time limit) | the same two words, and 603d 0000 → 2800 |
| stock: `btdrv_start_bt` and all it calls, types 1, 2 and 4 to 7, all fuse sets | 105da1a6 (`up_early_gettime_us`, a time stamp) | nothing: every line of the result is the one from before |
| the radio program (`radio_addresses.py`, from a listing) | none in its 625,364 bytes | nothing |
| the 159 stock functions named in this file and the sources | `hal_sleep_proc` 12ed8e, `pmu_open` 10194508, `psramphy_dll_wait_lock` 105b1732: each turns ticks into a time for a log or a limit | nothing |

### The analog part before the kernel: `tests/bt/analog.py STOCK SYMBOLS BOOT2...`

Both tools take `--jobs N`: their independent parts (BOOT2 versions, sets of fuses, kinds of PSRAM, metal places, the checks from one state, maps, the 72 wrong versions) run in N processes, and the lines are the same, in the same order. The default is one process, because other
runs may need the cores; `--jobs 8` takes about a fifth of the 35 minutes of `analog.py`.

BOOT2's whole start code runs first, with a NOR pair and a PSRAM that answer; its end state is where the stock's functions and our `analog_boot()` (compiled for the target) both begin. The model has rules that end in a finding: NOR read with a clock or timing that does not fit,
PSRAM used while it sleeps or has no clock, a doubler or PLL stopped under somebody, the new supply together with one of BOOT2's trims, code or data of ours in NOR.

Its PSRAM keeps a word only if the delays were good when it was written and are when it is read, for each half of the bus. Which pairs are good is a window that differs from chip to chip and with the supply: place, width, height, slant, holes near the edge,
and the count of the DLL. BOOT2 calibrates on it first, so every run begins with the delays BOOT2 would have found on that chip.

| What | How |
|---|---|
| the same writes and waits as the stock, in the same order, in ten blocks (PSRAM idle, NOR slow, clocks down, trims, clocks up, supply, NOR fast, PSRAM start, search, PSRAM up). Every single write, also of values that are there already, except in "clocks up" and "NOR fast": there the stock also writes clear bits that are clear, so the changes are compared | access by access, both BOOT2 versions, ten kinds of PSRAM with DLL counts from 5 to 63 (and 8 1/3 times that at 24 MHz), a chip with a correction and other contents of the registers nobody sets, and a memory power domain that is not all on |
| same values at the end, clocks as found | 13 sets of fuse words (none, ±15, ±1, +7, −9, +5, random, all ones, chip revisions 1, 2, 4 and 7, revisions of the power chip 1, 2 and 7), the owner's metal 1 in each of its three places (also in order), and 3 random states, both versions; also from a BOOT2 that ran after the stock had left its values |
| PSRAM's calibration | 40 more windows at random against the stock's whole `hal_psram_init`: the same delays, or both refuse (26 taken, 14 refused by both). The search for the largest window alone against the stock's function on 600 maps. The map in the record is the model's |
| the test of PSRAM | one wrong word, an address line that does not work (bits 11 to 25), a memory that stops working for good; later: a bit that was lost between two calls, or is lost at once |
| any other state than BOOT2's: nothing written | 26 states (one trim different, supply outside the range, other clocks, a PLL on another frequency, other PLLs, PSRAM that cannot wake, all new but 5089) and the seven other types of power chip |
| something breaks on the way: back to BOOT2's values, delays and 5089 included, PSRAM started from nothing again, or the right error | bus without room or for ever busy from any of ten places on (then no frame goes out any more, because the page select before it may be lost), trim, supply, 5089 or a delay refused, 0075 read wrong once, PLL or DLL does not lock, no window or one that is too narrow, the PHY never ready, PSRAM controller, NOR or PSRAM wrong, timers stand still |
| the test sees mistakes | 72 wrong versions of `analog.c`, each must be found; among them ignoring the entry lock bit, the two wrong PLL words, no interface reset, no chip reset, another mode register, the timing of the other clock, a register left out, no wait for the PHY, delays not from the DLL, no 200 MHz |

The trial 201 case supplies `5051 = 0020` and CMU `60 = 0081e702` with working PSRAM. It checks that the entry memory test passes, step 0 refuses without changing the clock or analog settings, and the retained log gives both measured words and the other PHY and delay words. These inputs are specific to the trial case. The model's usual BOOT2 handoff and post-restart lock behavior still come from the existing model. Failure cases also check that the retained log records the returned error within the log budget.

**What it cannot show:** a voltage, how long a supply takes to settle, how wide PSRAM's window is at 1.25 V, what the DLL counts at 24 MHz, whether the stock's order is needed or only usual. The model's PSRAM controller answers every wait at once.
**Time, estimated:** the model counts about 11.3 million instructions for the whole step, 10 million of them the test of 27,648 places, 0.6 million the search, and waits of about 5 ms (1 ms and 2 ms in PSRAM's start). At the 48 MHz the processor has then, with 0.3 to 0.5 µs for an access to PSRAM (assumed): about 0.4 s, twice that with a way back.
The record has the real time. The watchdog has 8 s and is not fed in between. The order in which the ten blocks follow one another is the stock's with the two exceptions named at the top of `analog.c`.

### The same in Renode, 2026-12-08

The stock 1.0.4.12 and our complete trial image, each with its register log from the first to the last instruction of the radio start (stock `btdrv_start_bt`, 5,943 writes; ours `bt_start`, 5,645). Both started from what
their own boot left, and other threads ran. Every write that only one side makes was traced to its function:

| Unit | Only the stock | Only ours |
|---|---|---|
| mailbox 0x40000000 + 1000 / 1004 in the model | `hal_intersys_close` at the end and its interrupt handling (table above); the 123 writes of ours are all in the stock's, in the same order | none |
| modem and radio 0x6d…, 0x6e… | 7 fuse accesses (`hal_pmu_get_efuse`, chip revision). Otherwise 159 of 159 equal, in the same order | none |
| 0x40080000 | same registers, other bits: +b0, +e8, +24, +2c, +98, +18, +1c are changed bit by bit, and the stock's own start had set more bits before | the same |
| 0x40085000 | 6 writes of the radio's power domain | **not logged on our side**; equal in the CPU emulator |
| analog bus | supply raised around each fuse read; other threads | opening the bus, the seven settings of section 2 (no longer written); the microphone codec's and the PMU driver's threads |
| clocks, pins, GPIO | flash clock and flash pins (`hal_cmu_sys_flash1_set_freq`, `hal_iomux_set_flash2_qspi`): another thread of the stock, not the radio start | input and display drivers |

So nothing new turned up. What it cannot show is the same as before: the model accepts any value in these registers.

### Where the emulator is looser than the silicon

A pass in Renode says nothing about these:

1. No power, clock, reset or program is needed; the controller program never runs. RootCanal answers instead.
2. 0x6d04xxxx, 0x6e05xxxx, 0x6e10xxxx (modem, radio, debug) and the fuses are not modelled; the analog bus answers with made-up ids and tuning has no effect. The state BOOT2 leaves behind does not matter there.
3. No cache and no memory attributes: a cached receive list would work there and fail on the glasses.
4. Transmit data may lie anywhere and "sent" and "awake" are immediate. The receive model uses BTC's mode-0 descriptor and exchange RAM for ACL.
5. Interrupt masks are not needed for polling, and the order of acknowledgements does not matter.
6. Most vendor commands are refused (status 1) and it works all the same; the address comes from elsewhere, `FC72` is not needed.
7. The virtual phone models controller-to-host credits using `0C31`, `0C33` and `0C35`, independently of mailbox acknowledgements.
8. No air: no interval, no lost packets, always 1M, no data length change. Throughput in the emulator is not throughput on the glasses.
9. The buffers are RootCanal's (20 × 27), not the chip's.

## 9. Notifications per second, and why the stock falls to one per event

Measured on the glasses (firmware 107, `lens-native/rig/runs/20261208-112507-uplink`, `…112657-uplink`): interval 30 ms, latency 0, timeout 5 s, MTU 509 to 515; 95 to 105 notifications/s, about 20 kB/s, three per
connection event. The evening before: about 27/s, one per event, with the same interval.

What the stock does (PROVEN unless marked):

- **One at a time on the AP.** `send_next_transport_fragment` 0x1076b414 hands one fragment to the host core; the next goes only when `gatt_send_data_done` 0x1076f068 has come back through a message queue. Never two under way.
- **What the rate then is.** The "done" comes when the host core handed the packet to the radio, not when the phone has it (LIKELY, APC1 0x10ca9bfe). So the rate is one round trip between the cores, about 10 ms, until the radio's buffers are full. From then on a "done" comes with each packet the air takes.
- **27-byte packets while a call is up.** `bta_gatts_send_ind_or_ntf` (APC1 0x10ce8048) sends LE Set Data Length with **27 bytes** before each notification while a classic voice link exists, and a 3 s timer sets 251 again. A 200-byte notification then needs eight radio packets. This is the only place found that slows the link on purpose. **Whether it was the cause that evening is UNKNOWN.**
- The stock asks for no 2M PHY. Set PHY exists only as an unused function (APC1 0x10c7a008).

Other explanations that the logs cannot separate: the phone gave the link less air time (music, Wi-Fi, watch), or distance.

**Ours.** No classic Bluetooth, so no voice link. Several packets under way, up to the radio's own buffers; they are counted back by "Number Of Completed Packets" and nothing waits for a single one. Notifications
are filled to the MTU, also across frames. Two queues: replies and display answers (16 KB, the sender waits) before sound (bounded in frames, the oldest is dropped and counted); whole frames never mix.
At 27/s it still works: replies go first and sound is dropped in whole frames.

**Reading the first run on the glasses.** Business 0xF3, kind 1 answers with JSON (`rayneo_link_report()`, also in the log):

| What it shows | Case |
|---|---|
| `dataTx` 27 | no data length extension: eight times as many radio packets |
| `radioFull` rising, `inFlight` = `aclCount` | the air or the phone is the limit, not us |
| `radioFull` still, `replyBytes` > 0 | we hand over too slowly: look at the host thread |
| `completed` / `completions` near 1, interval 24 (30 ms), low rate | one packet per event: the phone gives no more |
| `soundDropped` rising, `interval` 24 | sound needs more than the link has: lower its rate |
| `keysMissing` > 0 | the phone's key was not found in the store |
| `trims` | 2c16, 2c18, 2c2b, 2c2a, 2c15, 2c28, 0075, 0047 when the radio started (section 2). After `analog_boot()`: `1000 8200 0888 0124 8000 0888 xxae aeae` in the bits named there, the last two ± this chip's correction; with BOOT2's values `0800 4000 0444 0000 4000 0444 xx84 8484` |
| `rssi` | how loud the phone is, dBm, one question old. 127 = not known: the first answer of a connection, or a radio core that does not know HCI Read RSSI (LIKELY it does: the stock host has a function for it) |

## 10. RNLink

Frame: `AA55`, length, sequence, flags, options, business, payload, CRC-16/XMODEM, all big endian (`lens-native/firmware/docs/PROTOCOL.md`). A request for a receipt gets `55AA`.

- **Large frames.** Up to 65,524 bytes; one 51,200-byte update slice fits into the ring while the one before is being handled. The host thread only fills the ring, modules run in the link thread.
- **Bad input.** A wrong checksum or length costs one frame: the search goes on at the next possible beginning inside the same bytes. A beginning that never becomes complete is given up when 300 ms pass without a byte and a whole frame lies behind it, or after 5 s.
- **Registration** as our app does it as a guest (commands 17, 24, 25, SHA-256 with the app's salt). The hello answer has the same fields as the stock's (`park_dev_info_exchange_msg` 0x10761524). Glasses bound to another phone do not answer its hello; the stock cuts the connection instead.
- **No handler before the registration.**

### Attaching a module

`rayneo_link_attach(business, kind, receive, reset)`: one function per kind of message, or `RAYNEO_LINK_REST` for everything else of that business. `receive` runs in the link thread and may send.

| Message | Default without a module | Who should attach |
|---|---|---|
| 0x09 update, kinds 3, 4, 11 | `{"Result":false}` | storage: `rayneo_update_start()` does |
| 0x0D 58 microphone, with options | B3 event 4, result 6 "refused" | audio. Sound goes out with `rayneo_link_send_sound_message(0x0d, 59, …)` |
| 0x0D 58 without options | silence: the app falls back after 2 s without sound | audio |
| 0x0F 5 `sync_time` | the link sets `clock_set_unix()` (no PMU write) and keeps the zone for `rayneo_link_zone()` | **UI: the home page does not read either yet** and shows "--:--" with our app, which never sends the 0xF1 clock message |
| 0x0F 5 other settings (brightness …) | silence, the app expects none | UI; it then takes over `sync_time` too (`rayneo_link_time()`) |
| 0x0F 20 life log | 21 with value 0 for "off", 255 for "on" | nobody |
| 0xF0 PAGE_OPEN, KEEPALIVE | PAGE "closed, busy" | `kris_lens.c`: PAGE_OPEN yes, **KEEPALIVE not yet** |
| 0xF0 test operations | A1, status 1 | UI, for what it has |
| 0xF0 DISPLAY_PROBE, COMPASS, HEAD_ANGLE, IMU | silence | UI, motion |
| 0xF3 1 report | answered by the link itself | - |

### What our app checks in IDENT before it uses something

`IDENT` is the answer to 0xF0 QUERY and belongs to the UI (`kris_lens.c`). The app's checks (GlassesKit and LensCore, read 2026-12-08):

| Announced | Effect in the app | May we announce it? |
|---|---|---|
| name `GLASSLYCFW-IO/<rev>` | without it the app calls the glasses "another module" and does **not** use the screen | **No.** That is the patched stock's name; with revision 101+ it also promises microphone modes and test operations that we do not have |
| flag 0x01 zlib | compressed pictures | only when the lens decoder has inflate. Not today |
| flag 0x08 stereo | both lenses in one record (0x03), one ACK per lens | only with both. Not today: 0x03 is refused |
| flag 0x10 raster | needed for any picture | yes |
| 0x02, 0x04 | shown in a list only | as R7 does |
| 0x20, 0x40, 0x80 | shown only | no |

So with an honest name the **app has to learn it**: `isGlassly` (`LensScreen.swift`, `GlassesSetup.swift`, `MicWire.swift`) should become "name known, then look at the flags". Until then our app connects, registers, flashes and
shows the battery, and refuses to draw. That change is not in this repository.

## 11. Why a host of our own

NuttX 12.10 has a BLE host (`wireless/bluetooth`); R7 used it. Read in its source:

- Its packet buffers have room for 70 bytes (`BLUETOOTH_MAX_MTU` in `include/nuttx/net/bluetooth.h`), and the ATT server offers the phone only what fits. All read and write callbacks of attributes have a `uint8_t` length, so no value can have 256 bytes or more. An MTU of 515 means changing the stack's interfaces.
- There are no commands for data length, PHY and extended advertising.
- It keeps pairing keys in its own list in RAM; answering with the stock's keys means changes there too.
- R7 needed a patch for "write without response" and after a disconnect its second connection never got an ATT answer (`docs/R7-BASELINE.md`); the cause was not searched.
- It cannot run outside NuttX, so 200 reconnects, fuzzing and malformed packets could be tried only in the emulator.

Ours is one file for one phone in one role, without NuttX headers in its main part; `tests/bt/` runs the same source on the Mac with address and undefined-behaviour checks.

## 12. State

| Shown | How |
|---|---|
| framing, registration, dispatch, malformed input | `tests/bt/run.py link`, 19,535 checks |
| start sequence, advertising bytes, attribute table, MTU, several packets under way, 51,260 bytes in and 60,003 out, queues and drops, credits, 200 reconnects incl. in mid-transfer and after a timeout, keys, fuzzing | `run.py host`, about 482,000 checks (the number depends on thread timing) |
| parsing of the flash records and the key file | `run.py device`, 678 checks, including fixtures with 108's observed classic address and both possible invalid LE values |
| radio program from package, zip, folder, patched AP; wrong bytes refused | `test_radio.py PACKAGE` |
| register sequence equal to the stock's, no access to a flash controller or the BTH core | `registers.py`, section 8 |
| trims, analog supply and PSRAM's calibration before the kernel as the stock does it, or left alone, or undone | `analog.py`, section 8. In Renode: see `docs/hw/boot.md`. **Not on silicon** |
| no flash address in the radio program | `radio_addresses.py PACKAGE`, section 2 |
| host and link layer against a second, independent Bluetooth stack (Bumble as the phone, RootCanal as the controller): found by its advertising, attribute table read, MTU 515, registration, encryption with a key prepared on both sides, eight frames of 51,200 bytes in, 60 replies out; drops while idle, receiving, sending, and one supervision timeout, each followed by a new registration | `emulator.py native OUT --rounds 4`: the source as a Mac process (`native.c`), **not** `bsp/bt.c`, NuttX or Renode. Four rounds, not twenty |
| our app's link library connects, registers, sets the time and reads IDENT | `lensctl bench-probe` on the same set-up. It ends with an error at PAGE_OPEN: this process has no screen module |
| no unlocked sharing between the two threads but the counters of the report | the same with `--sanitize thread`, three rounds: eight reports, seven of them the counters; the eighth (the session number) is atomic since then, not run again |
| the real source compiles for the target with the firmware's flags | `build_nuttx.py --compile bt.c …` |

**In Renode, with the complete trial image** (`build/r8-trial`, SHA-256 7af0b733…, built from 4eab48a; `tests/bt/emulator.py IMAGE OUT --rounds 20 --lensctl … --probe …`, 2026-12-08):

| Shown | Result |
|---|---|
| radio core started by `bt_start()`, host up | yes. Without a controller attached to the model the start ends at LE Read Buffer Size (the model refuses the command): seen as `state 4 … error fe after 2002` |
| found by advertising, attribute table, MTU 515, registration, encryption with a key from a made-up key file in NOR | yes; the table is the same as in the native run |
| 20 rounds: 5 idle, 5 while receiving, 5 while sending, 5 supervision timeouts (reason 8) | 20 of 20; connected again 0.1 to 0.3 s after the link was available |
| `lensctl bench-probe` of our app's link library | exit 0, before (run r3) and after the rounds (r4): one picture, acknowledged after 232 and 297 ms, right on both lenses in the snapshot of r3 |
| the messages of `docs/R7-BASELINE.md`, table 6 | answered: QUERY, PAGE_OPEN, PAGE_CLOSE, raster left, 0x09 version, 0xF1 HELLO. NACK: raster with lens flag 0x03. Silence: KEEPALIVE, DISPLAY_PROBE, COMPASS, HEAD_ANGLE, IMU, settings, and microphone open (handler attached, no sound within 3 s, cause not looked into) |
| rate in the model | 90 kB/s in, 73 kB/s and 144 notifications/s out. It says nothing about the glasses |

**Not shown:** `sync_time` in an image (added after this one), sound over the link in Renode, the slow link of 27 notifications/s on the complete image.

**What would most likely fail on the glasses**, in this order:

1. `analog_boot()` finds another state than the model's BOOT2 leaves and writes nothing (-2 to -4), or PSRAM's start waits for something that does not come (-5), has no window (-10) or fails the test (-9), and everything goes back: the radio then runs at 1.10 V with BOOT2's trims. A failed test after the way back resets the chip and the old firmware comes back. Or a wait without a time limit in the bus hangs: the watchdog resets. All of it is in the boot record.
2. The radio core does not start, does not answer or is weak: something BOOT2 leaves different that no register comparison shows (clock source, the CPU clock). Shows as `BT_NO_ANSWER`, stage 8.
3. It answers but the radio is off frequency or weak, because the factory record is not where the emulator's is, or because of the settings written while the PLL runs. Shows as advertising that no phone sees.
4. The phone is bonded with the stock and our key lookup misses: iOS cuts the link again and again. `keysMissing`.
5. The radio core sleeps and a message meets it asleep in a way the model does not have.

## 13. After the second trial (203)

Trial 201 saw advertising with the fallback address and trim `100`. Trial 203 used the factory address and trim `0ef`.
**PROVEN link establishment and clean disconnect.** At 16:55:39.745 the phone recorded “连接失败：the glasses link closed”
(`lens-native/rig/logs/phone-20261210.log`, lines 12563–12582). In
`swift/GlassesKit/Sources/GlassesKit/Transport/CoreBluetoothPipe.swift:242–255`, `didConnect` starts discovery without
logging a connection. Only `didDisconnectPeripheral` with a nil error produces `linkClosed`. A failed connect produces
“connect failed: …”, and a lost link with a CoreBluetooth error produces “disconnected: …”.
[Trial 201](../TRIAL-201-RESULT.md) · [Trial 203](../TRIAL-203-RESULT.md)

**LIKELY ATT timeout.** Subtracting the 30 s ATT transaction timeout puts the first connection near 16:55:09.745, about
5.8 s into the trial. The most likely first request was Exchange MTU. Trial 203 dropped the connection event and had no
handle for ATT or the eventual disconnect, so it stayed in state 2 and never re-enabled advertising. The exact first ATT
opcode and timeout were unrecorded. The link ran with VANA at 1.10 V, BOOT2's six analog trims, the factory crystal trim
and the existing slow clock.

The addresses below are runtime addresses. AP, APC1 and BTC identify the three images. BTC starts at `0x60400000` in both versions. All instruction readings in this section used LLVM's Cortex-M55 decoder.

### Connection reporting and recovery

**PROVEN host defect.** Trial 203's host had no handler for `29`, `12` or a disconnect with an untracked handle.
In stock 1.0.4.12 the AP owns the advertising policy and APC1 owns raw HCI.

- APC1 `0x10c7ffc4` registers `0x10c7ed64`. It loads the HCI event byte at `0x10c7ed70`, branches on `0x3e` at `0x10c7eda8`,
  and loads the jump-table entry indexed by subevent minus one at `0x10c7eff4`. The table at `0x10c7eff8` sends `01`, `0a` and `29` to `0x10c7f542`.
- `0x10c7f544` reads the connection status. On failure, the role byte selects the peripheral advertiser path `0x10c7b86c` or the initiating path `0x10c7d3c4`.
  The peripheral path checks for a pending advertiser, releases it at `0x10c7b8f6` and calls its stop callback with the failure at `0x10c7b902`.
  On success, `0x10c7f5ba` reads the enhanced timing and `0x10c7f600` selects the v2 suffix. It reads the advertising byte at HCI event offset 33
  (`0x10c7f61e`) or the sync halfword at offset 34 (`0x10c7f60c`), counting from the event code and excluding H4.
- `12` jumps to APC1 `0x10c7f132`, which looks up the advertiser by its handle. Status zero looks up the connection at `0x10c7f15c` and logs a
  missing handle at `0x10c7f17a`. The known advertiser is retired and its stop callback runs via `0x10c7f214`. AP `on_advertising_stopped_cb` clears
  the matching advertiser at `0x107705cc` and retries an unexpected stop at `0x107705e0` if that slot still wants advertising.
- HCI `05` jumps to APC1 `0x10c7ef76`. It looks up the handle, returns on a miss at `0x10c7ef82`, and cleans up a known link at
  `0x10c7ef86`–`0x10c7efd2`. The AP's GATT disconnect callback reaches its connection-state handler at `0x10897536`.
- APC1 `0x10c8477e`–`0x10c84790` builds the `2001` payload from `0xffffffff` and `0x001fffff`, enabling all four subevents.
  The separate APC1 writer at `0x10cb64ae–0x10cb64d4` also sends `2001`, with `ff ff ff ff ff 01 00 00`. Both masks enable bit 40 for `29`.
  Image 204 retains `ff ff ff ff ff ff 1f 00` from the recorded HCI traffic. 1.0.7.22 has the matching writers at `0x10c880a6` and
  `0x10cba97e–90`, meta jump table at `0x10c82708` and unknown-disconnect return at `0x10c82692`.

**PROVEN controller event ordering.** BTC `0x60476638–52` subtracts one from the subevent number, reads the mask byte and
returns zero when the corresponding bit is set. In the 1.0.4.12 peripheral path, `0x6043b908–10` tests `0a`. If that bit is
clear, `0x6043ba8a–92` tests `29` before falling back to `01`. If either enhanced bit is enabled, `0x6043b914–28` allocates
and clears 34 bytes and `0x6043b92c–3a` writes `29` for bit 40 set or `0a` otherwise. In the v2 report,
`0x6043b93c–48` writes `ff` at offset 31 and `ffff` at 32. The handle and timing are populated before
`0x6043ba04` queues Connection Complete. The advertiser path writes `12`, status, advertising handle, connection handle
and event count at `0x6043b586–9a`, and queues it at `0x6043b59c`. The packed layouts at `0x60494d04` and
`0x60494c64` give wire lengths of 34 and 6 bytes including the subevent. BTC 1.0.7.22 repeats the selection at
`0x6043a348–7a`, sends Connection Complete at `0x6043a444` and builds Advertising Set Terminated at
`0x60439fa6–dc`. Trial 203 enabled bit 40 and handled only `01` and `0a`. The phone's disconnect establishes that
the connection reached the link layer. The exact HCI status is **UNKNOWN**.

Our host accepts all three connection-complete formats. A failed attempt, a termination for set `11` while unconnected, or an untracked disconnect
while unconnected queues a disable, configuration and enable. An arriving connection cancels that pending restart. Every 30 s while idle the host
reissues `2039 01 01 11 00 00 00`. Core 5.4 permits enabling an already enabled set and restarts its duration and event counters.
An unknown advertising identifier triggers re-creation. [Bluetooth Core 5.4, Vol 4, Part E, §§7.7.65 and 7.8.56](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html)

Every retained BLE line has milliseconds since boot (`BLE +5812: …`). The host records the first reassembled ATT
request opcode per connection, the agreed MTU on exchange, and the raw `1005` and `2002` ACL size and count once after
HCI setup. LE subevents, disconnects, post-start command errors and hardware errors share the 40-line cap. The suppressed
count is reported at most every 30 s. The state line includes connection and disconnection counts, including a link that
came and went within one poll.

The RootCanal model now reports the 34-byte BES `29` with the same suffix, followed by the backend's six-byte `12` for
the advertising set. With bit 40 clear it keeps the backend's `0a` or `01`. Run `tests/bt/emulator.py IMAGE OUT --att-timeout`
to withhold the first MTU request, wait for the peer's 30 s ATT timeout, and verify a fresh advertisement, MTU 515 and
registration on the second link. The test checks the event order, size, suffix and matching handle on both connections.

### Slow oscillator, calibration and wake margins

**PROVEN AP sequence.** On PMU type 6, `pmu_external_crystal_init` sets `007d |= 01c0` (`0x101927d6–ea`), tests `0061` bit 5 (`0x101927ee–7fe`), and, if it is clear, configures and enables the oscillator (`0x10192834–4c`, `0x10192856–70`). `pmu_open` at `0x10194446` calls the source switch at `0x11205c`: after approximately 300 ms from oscillator enable (`0x1332` AP slow ticks), types 6 and 7 select `001b[9:8] = 01` at `0x112080–a4`. 1.0.7.22 AP repeats the init and the call at the same flash addresses, with the switch at ITCM `0x1121c4`. BOOT2 1.0.7.15 and 1.0.7.22 already initialize the oscillator (`0x10042ede` calls `0x10042b88`) and switch to it (`0x100446e6` through `0x100461c8` to ITCM `0x10da9c`, stored at flash `0x10054000`).

**PROVEN AP trim and placement.** AP 1.0.4.12 starts BTC at `0x105c1c24` via `0x1057cd6a` and `0x105905f0`.
`bt_controller_open` calls the start veneer at `0x1059dcd6`. `hal_cmu_btc_start_cpu` writes the start words, executes a DSB and
releases the BTC CPU reset at `0x10483c–46` and `0x104818`.
The AP finishes the radio setup, including the initial sleep-off command at `0x10590648`, then starts a thread at `0x105c1c2e`.
`0x105c1c3e` calls `0x10941608` → `0x1125e4` in the wrapper's boot loop. `0x105c1c32/4c/84–9e` gives the loop 21 calls
and accepts an error at most 0.1 Hz before the bounded loop expires. 1.0.7.22 starts BTC at `0x104ed2cc` and calls the trim routine
at `0x104ed2e6` → `0x1086c2e0` → `0x1122f0`. The stock AP can run the loop alongside other startup. The trace gives no
barrier relative to the later APC1 sleep enable.

| AP 1.0.4.12 instructions | Operation |
|---|---|
| `0x112620–34`, `0x112652–7e` | Open the sample and allow 200 ms. The slow clock gives the wait in ticks at nominal 16,384 Hz. |
| `0x11494a–5c`, `0x114982–9a`, `0x1149a0–de` | On consecutive reads of `0x40080050`, wait for an edge, then capture `0x40000288` after ISB. Compute `6,000,000 × Δslow / Δfast` (literal `0x114a80`). Valid windows are 480 to `0x78000` slow ticks. |
| `0x11269e–a8`, `0x112168–7a` | Read the measured frequency and the current unsigned trim in `006f[8:0]`. |
| `0x11270e–32`, `0x112764–76`, `0x112904/908/914` | Compare with 16,384 Hz using a 0.1 Hz tolerance. The external source selected by PMU `001b[9:8]=01` is twice that rate. |
| `0x112806–4e`, `0x112856–78`, `0x112130–4a` | Raise the cap by 16 if fast and lower by 16 if slow, clamping to 511 or 1. The setter preserves bits 9–15 of `006f`. Allow 300 ms for the next sample. |
| `0x112780–7e8` | On crossing the target, keep the closer of the two codes and restore the previous code if it was closer. |

**PROVEN BOOT2 versus recovery.** In both loader packages the BOOT2 stage starts and selects the crystal as above. At
`0x10045ed4` → `0x100460d0` → `0x10fd10` it takes two counter readings 480 slow ticks apart; `0x10fc80–0x10fd0a`
writes the resulting software frequency using `0x40080050` and `0x40000288`. This path has no `006f` write. On PMU type 6
the crystal initializer skips the fixed-cap call at `0x10042bd0`, which serves types 2, 4 and 5. The normal AP jump at
`0x10045fcc` bypasses the recovery runtime entry at `0x10040062`. The capacitor loop is present in the same image, called by the
recovery wrapper at `0x10083206` → `0x100bb570` → `0x10dbc8`, with the trim insertion at `0x10db7e–8a`.
The exact BOOT2 revision and the cap code it leaves on the glasses are **UNKNOWN**. A cap value may already be close to target.

**PROVEN trial counter arithmetic.** The 201 and 203 logs show 11712–11713 fast ticks per 32 slow ticks. At
366 fast ticks per slow tick, the AP's `0x40080050` counter runs at `24 MHz / 1464 ≈ 16,393.4 Hz` (+576 ppm).
A divided 32.768 kHz crystal would give 11718.75 fast ticks over that window. The readings match the divided 24 MHz
crystal. Reaching the stock's 16,384 Hz cap-trim target requires the 32.768 kHz source selected by `pmu_external_crystal_enable`.
The 204 source leaves the BOOT2 value of `001b` and issues no cap calibration. The expected BTC measurement at twice
the AP rate is about 32,787 Hz and a raw count near 73,200 for 50 cycles with a 48 MHz reference. That BTC reading awaits
a trial.

**PROVEN `FC77` decode and acceptance.** The stock AP initially sends `00 01 d0 07 32 00 00 00` from its vendor table at `0x182967a0` via `0x1058f012–24`, as does `bt.c`. The APC1 wrapper at `0x10cb6348–82` loads the defaults through its callback and sets payload byte 0 to the caller's sleep enable. The later host command from the stock trace is `01 01 d0 07 32 00 00 00`. The 1.0.7.22 APC1 wrapper is `0x10cba804–3e`. The vendor dispatch entry at BTC `0x60497f1c` points to `0x6047ff18`. The handler unconditionally acknowledges status zero
at `0x6047ff52–5e`, with no advertising-state test. 1.0.7.22 has the same zero-byte branch at `0x6047ca3a–66`.

| Bytes | Controller use in 1.0.4.12 |
|---|---|
| `01` at +0 | Nonzero clears sleep inhibit bit `0x20` at `0x68009fac` via `0x60486dac` → `0x6048573c`. Zero sets it via `0x60486de4` → `0x60485618` and cancels timer `0402` at `0x6047ff60–66`. The scheduler reads the inhibition word at `0x604858e6–ee`. |
| `01` at +1 | Selects the `0x50000` sleep-duration cap and clears `6d040030[31]` in that routine. Zero selects `0x4000` and sets the bit. The cap is used in the sleep scheduler at `0x60485b78–82`. The physical oscillator mux meaning of `6d040030[31]` is UNKNOWN. |
| `d0 07` at +2 | Unsigned 2000 ms, passed to kernel timer `0402` at `0x6047ff46–4e`. `0x6047eb10–24` adds it to the timestamp divided by 1000 at `0x6047eabc–ec`. The inverse at `0x6047e9de–f4` multiplies the delay by 1000, then `0x60486212–32` converts the timestamp delta into native half-slots at 625 half-microseconds each. |
| `32 00 00 00` at +4 | Unsigned 50 low-power clock cycles. `0x60486d50–60` programs 49 in `6e030044[7:0]`. The separate start routine at `0x60486d32–3e` uses `6e030024[2]` and `6e030048 = 1`. |

The interrupt routine pointer is at BTC `0x60400058` in each image. `0x60486c94–cba` reads the count from `6e030048[30:0]`, clears the pending byte, calculates `48,000,000 × cycles / count`, and caches the count and frequency at `0x68009fa8` and `0x6800a348`. Its text is `CT:lpclk=%d,cnt=%d` at `0x604960d8`. The first sample replaces the 32,000 Hz default (`0x60486996–9e`). After that it accepts a change up to 500 **Hz** (`0x60486cc0–d0`). A successful HCI reply only acknowledges the setup. At 32.768 kHz, 50 cycles take about 1.53 ms and the expected count is about 73,242 with a 48 MHz reference. BTC 1.0.7.22 has the same routine at `0x60483738–a6` and the same default at `0x6048343a–42`.

Timer `0402` dispatches via the entry at `0x604981e4` to `0x60480eac`, which rearms and restarts a measurement only when the byte from `0x60486c50` differs from 1. `FC71` derives that byte from parameter +10 bit 1 (`0x6047ff72–98`, `0x60486c44–4a`). The AP sends `FC71` with +10 = `02` at `0x1058f044–52`, and ours sends the same payload. Periodic remeasurement through that timer is therefore suppressed with this configuration if the byte survives HCI Reset. Controller init and HCI Reset also have local measurement calls (`0x604850da`, `0x60484f8c`). The live calibration can be checked independently of that timer.

**PROVEN SCA and wake margins.** The controller reads a two-byte setting (key `07`) with a fallback of 250 ppm at `0x60486a6c–80` (1.0.7.22 `0x60483510–24`). It maps thresholds 20/30/50/75/100/150/250 ppm to BLE SCA enum 7 through 1, with enum 0 above 250, at `0x60486b94–ba0` and `0x60486bd6–c06`. The 250 ppm fallback is enum 1. The first connection window uses the local value (`0x60485e54–5a`), the *central's* SCA from the request, and the table at `0x60495c8e` (`0x6043b850–89e`). The HCI connection event reports the central's enum. For later LL clock-accuracy exchange the controller reads its local enum at `0x6044c2a0` and `0x6044c3ac` and transmits `LL_CLOCK_ACCURACY_REQ/RSP` (`0x6044c1e8–216`). The local value actually loaded on the glasses is UNKNOWN. AP `FC71` also supplies the three wake margins of 60 ticks. BTC `0x6047ff72–7a` loads the three halfwords and `0x6048692a–48` packs them into `6d04003c` and stores their maximum. The scheduler uses that maximum at `0x60485ae8–af6`. These are about 1.83 ms apiece at 32.768 kHz. The wake calculation converts time using the measured frequency (`0x60485284–96`, `0x604852bc–d0`).

**PROVEN BTC timing input.** For LE sleep conversion the controller takes its independently measured rate at `0x6800a348`
(`0x60485288`, `0x604852c2`), starting from 32,000 Hz. BTC also decodes `0x6e030038[8:7]` at `0x60486e04–2e`.
AP `0x1058f132–40` clears both bits. BTC uses this field to index a 24/48/96 MHz table in its delay loop
(`0x60486e34–5e`, table `0x6049615c`). The field therefore reports a fast clock setting.
The `BLE +…: BTC clock` line reports raw count, frequency, cycles, pending, SCA and CMU state. It reads the controller
registers and cached values during the existing RF tuning hold, after the BSP vendor setup and before the host enables
sleep. The existing `bt_release()` runs before the line is written. Controller init starts its clock measurement at
`0x604850da`. The `XTAL` line reads the RF capacitor and drive registers, PMU clock selection, trim and VANA.

### RF crystal, six analog trims and VANA

**PROVEN fast crystal sequence.** The stock calls `bt_controller_open` at `0x105905f0`, waits 100 ms at `0x10590608–0c`, enables VUSB at `0x10590634` and tunes at `0x10590638–40`. `btdrv_rf_init` runs the RF tables and TX power setup (`0x1058fb74–8a`), then calls `0x1058fa78` at `0x1058fb8e`. The Wi-Fi record wins when its calibrated flag is set (`0x1059d9ca–d8`), else the BT record, else `100`. `0x1058faa4–c4` accumulates each set bit from low to high with 16 slow ticks of delay per bit. `0x1058f532–56` inserts the unsigned nine-bit capacitor code into `2c10[8:0]`, with no scaling or sign conversion. 1.0.7.22 writes the same field at `0x104ba75e–82`; its order is `0x104bb81c`, `0x104bb84e–52`, `0x104bb87a–86`, `0x104badba`. This matches `tune_radio(0x0ef)` on 203. An RF frequency-per-code slope and the sign of the frequency shift require a physical measurement. The `XTAL 2c10=… want=0ef 2c11=…` line distinguishes a failed register write from use of the correct trim. Trial 201 had `100` and did not test a connection to the correct address, so it cannot isolate the trim's link effect.

**PROVEN analog difference.** Both stock APs write the following in `pmu_rf_ana_init`, before PSRAM and before starting BTC. Both BOOT2 versions use the lower values. The earlier VANA and VUSB discussion in section 2 describes the voltage codes and corrections. With a type 6 PMU, the AP takes the `ae` VANA branch at `0x101938de`, writes corrected codes via `0x10c804` (`0047` at `0x10c840`, `0075` after `0x10c852`). BOOT2 takes `84` at `0x10043b56`. 203's DLL check left BOOT2's values intact. VUSB read back `1aa`, the correct independent radio supply setting for this sample.

| Register | Mask | BOOT2 → stock AP | BOOT2 write | AP write, both releases |
|---|---:|---:|---:|---:|
| `2c16` | `3e00` | `0800 → 1000` | `0x10040f74` | `0x10190bbc` |
| `2c18` | `f380` | `4000 → 8200` | `0x10040fc2` | `0x10190c0a` |
| `2c2b` | `0fff` | `0444 → 0888` | `0x10040fe6` | `0x10190c2e` |
| `2c2a` | `01ff` | `0000 → 0124` | `0x10041006` | `0x10190c52` |
| `2c15` | `f000` | `4000 → 8000` | `0x1004102a` | `0x10190c76` |
| `2c28` | `0fff` | `0444 → 0888` | `0x1004104e` | `0x10190c9a` |

The code does not identify what each of these six bitfields controls. The stock applies them before the shared PLL and
PSRAM setup and writes `5089` at `0x10191242–60` before BT starts. The DLL gate in 203 kept BOOT2's values, and the
phone established a link with those settings. Image 204 retains the analog gate and the original host command
`FC77 01 01 d0 07 32 00 00 00`.

### Other startup differences checked

- **PROVEN RF and modem path.** The two RF tables, TX power, crystal trim, digital/AGC setup, fuse PA bias, vendor setup and in-RAM thresholds follow the order at AP `0x10590634–50`. The second AP witness has the sequence at `0x104bb87a–96`. The old AP calls the 1M, 2M and ECC threshold writers at `0x10590eb6–be`, RSSI thresholds at `0x10590ec2`, and the playback trigger at `0x10590ecc`. The controller itself installs the first per-link radio state at BTC `0x6045384c–539de`; it receives the peer's timing and channel parameters from the advertiser path at `0x6043b788–818`. No separate AP per-channel calibration call appears in the traced startup.
- **PROVEN temperature difference.** `0x1059056e–9c` registers a 10 s PMU temperature monitor/timer. `0x10590008` uses PMU NTC, followed by TX compensation outside 0–40 °C and restoration inside 5–35 °C (`0x10590066–98`, `0x10590284–a0`). `0x1059012a` and `0x1058fc94–cd8` show the cold thresholds and crystal start drive at `2c11`. Our code uses the battery temperatures for the cold transitions and omits the TX/PMU path. The batteries reported 31 °C on 203. The die NTC sample is UNKNOWN.
- **PROVEN `FC8F` partial decode.** BTC `0x604806ee–8071e` stores payload +3 at `0x68008c80` and +0 at `0x68004e50` via `0x60407b88`. With low nibble 3 it passes +1 to the setter at `0x60407b74`. That setter accepts values 0–7. 1.0.7.22 matches at `0x6047d1e6–212`. The stores have consumers at `0x6042db7a–96` and `0x60407040–50`; full feature semantics and any effect on the first ACL event are UNKNOWN. The `HCI fc8f status …` and `fc77` lines in the BLE log expose rejection.
- **PROVEN `FC0F` omission.** APC1 `0x10cea72a–73a` generates a pseudorandom native-clock seed masked to `0x1f000` (PRNG at `0x10d0fbf0–34`) and sends it before `0C6D`; 1.0.7.22 does the same at `0x10cf0b1e`. BTC `0x6047f7cc–d2` passes it to `0x604854c4`, which writes the low 28 bits with trigger bit 30 to `6d040100`, waits for completion and refreshes the clock snapshot. The equivalent 1.0.7.22 handler starts at `0x6047c2c8`. Whether the initial native-clock value matters to this LE peripheral is UNKNOWN. No fixed seed follows from the stock's algorithm.
- **PROVEN link sequencing.** Initial legacy advertising and the connection it announces use LE 1M. A peripheral takes the initial data-channel map and timing from the connection request. Stock `2024` default length is guarded by controller features at APC1 `0x10c79f48–66`. Our command uses the recorded payload and is allowed to fail; it affects data length negotiation after the link. `2022`, any PHY change and encryption similarly need a connection handle.

The radio startup line counts refused HCI setup commands and timeouts, including failures of the retained-register and vendor setup.

## After the third trial (204)

**PROVEN transport defect.** The 1.0.4.12 controller puts the LE ACL H4 header and payload in exchange RAM. Image 204's `bt_poll()`
rejects the data pointer before it calls `rayneo_ble_packet()`. Event bytes allocated in BTC SRAM pass the same check. **LIKELY cause on
the glasses.** Trial 204 recorded 12 connections with MTU 23 and zero `ATT first request` lines. It recorded 11 completed disconnects
with reason 13, about 30.5 s after each connection. The trial timer ended the twelfth. The retained log contains no mailbox counters or
descriptors, so the exact first offered ACL and the number of dropped descriptors are **UNKNOWN**. The timing fits the central's ATT timeout.

### Controller-to-host instructions

Addresses below are runtime addresses decoded by LLVM for Cortex-M55. BTC is the program loaded by AP `0x1059dcc0–0x1059dcd6`
from the image bytes at file offset `0x86dc00` into the radio's `0x60400000` code mapping.

| Code | Operation |
|---|---|
| BTC `0x60497d5c–0x60497d60` → `0x604459c8` | LE data indication `0x0214` dispatches here. At `0x60445a04–0x60445a22` it allocates message `0x1106` and writes the 12-bit connection handle with PB 2 for a start or PB 1 for a continuation. `0x60445a52–0x60445a5c` stores the ACL length and the existing exchange-buffer offset and queues the message. |
| BTC `0x60477068–0x60477082` → `0x60477024–0x60477042` | Message `0x1106` writes the four ACL header bytes into `0x6d01fffc + offset`, immediately ahead of the payload at `0x6d020000 + offset`. |
| BTC `0x60477264–0x60477270` → `0x604772d4–0x604772f0`, then `0x6047729a–0x604772a6` → `0x6048301c` | The sender passes kind 2, the exchange-memory header pointer and the 16-bit ACL length plus four. `0x60483028` writes H4 byte `02` one byte before that header. `0x60483070–0x60483098` hands the transport that starting pointer and the length plus the H4 byte. Event dispatch at `0x6047727c–0x60477286` instead uses bytes in the controller's message allocation and H4 kind 4. |
| BTC `0x604885e6`, `0x6048860c–0x60488612`, `0x60484ec4–0x60484eda` | The RAM-image startup sets transport mode 0 in `0x68004060` and opens HCI instance 0 through the table at `0x60496168`. The table's write entry is `0x6048b128`, which calls the mailbox writer at `0x6048b190`. The AP's separate byte at `0x68004090` selects the interrupt route, read at `0x6048adfa–0x6048ae22`. |
| BTC `0x6048ad0c–0x6048ad28` → `0x6048ace0–0x6048acfc` | Mode 0 writes a single 16-byte descriptor at `0x6800b204` for channel 0. The words are next=0, type=0, full H4 length, and the original pointer. `0x6048adec` publishes the pointer at `0x68004000`. `0x6048ae1a–0x6048ae22` signals the AP. The in-flight byte at `0x6048adc6` gates another publish until the AP acknowledges and BTC clears it at `0x6048b68a–0x6048b694`. |
| BTC `0x6048ac88–0x6048acd2`, `0x6048ac1c–0x6048ac74` | The alternate mode-2 writer can link two static descriptors per channel. Mode 1 can chain heap descriptors with copied payloads. Each descriptor is one complete H4 packet. An L2CAP PDU can span H4 ACL packets with PB 2 then PB 1. |
| AP `0x105ba72e` → `0x105ba610` | Channel 0 checks the receive bit at `0x105ba686–0x105ba690`, clears its interrupt mask at `0x105ba652` and loads the head at `0x105ba660–0x105ba666` via the table starting at `0x1829a524`. `0x105ba6a0–0x105ba6c6` dispatches by the low byte of descriptor type (0 or 1) and passes the pointer and length directly. `0x105ba6c8–0x105ba6fa` follows next or saves the remainder if the callback consumes only part. |
| AP `0x105ba5d4` | Once the list is consumed, `0x105ba606` writes `0x40000` to `0x6e030054` for channel 0. `0x105ba5ea–0x105ba5f6` barriers and reads back before restoring the interrupt mask through `0x105b9ef8` (`0x105b9f2e` selects `0x100` for channel 0). |
| AP `0x10590516–0x1059051c`, literal `0x10590548` | The AP's controller setup opens type 0 with `btdrv_rx` at `0x10590710`. It handles controller setup and diagnostics and returns the consumed length at `0x10590750`. The stock production host is on APC1. Its intersys dispatch at `0x10d000a0–0x10d000c6` likewise passes pointer and length. `0x10cba694–0x10cba69c` installs `hci_rx_data_isr` at `0x10cb9fe4`. It dispatches on the H4 byte at `0x10cb9ffc`, reads the ACL length, 12-bit handle and continuation bit at `0x10cba096–0x10cba0b2`, and copies received bytes at `0x10cba196–0x10cba1a8`. |

The second witness has the same host-side dispatch and acknowledge at AP 1.0.7.22 `0x104e5cd8–0x104e5d30` and
`0x104e5c0c–0x104e5c40`. Its BTC ACL sender uses the same exchange-memory header base in literal `0x60473d24`,
loaded by `0x60473cba` before `0x60473cc2–0x60473cd4`.

### Receive ranges and flow control

BTC `0x604870f2–0x604870fa` clears the `0x1c000`-byte exchange-RAM aperture at `0x6d020000`.
`0x604002e8–0x6040031e` reserves nine `0x404`-byte BR/EDR RX slots from exchange offset `0x109c8` and seven
`0x400`-byte TX slots after them. `0x60437c88–0x60437cc0` uses that end offset `0x149ec` for ten LE RX slots
of `0x108` bytes and then 22 LE TX slots. `0x60437d08–0x60437d16` and `0x60437d6c–0x60437d76` install each
LE payload at slot +8. The H4 start is five bytes earlier, `0x6d0349ef + slot × 0x108`, with the RX pool ending at
`0x6d03543c`. The emulated controller uses those slots and presents the same HCI packet boundary flags.

The AP checks that the aligned descriptor's four words fit either the channel-0 static slots `[0x6800b204, 0x6800b224)`
or a controller heap region. BTC allocator initialization at `0x60485036–0x6048505e` and `0x60484e90` gives
`[0x68001b5c, 0x68004000)`, `[0x6800b508, 0x6800b614)`, `[0x68015000, 0x68016000)` and
`[0x68016000, 0x68018000)`. The full data span must fit a heap or the exchange aperture. Exchange memory
has Device attributes in the AP MPU, so the driver uses byte loads into normal AP memory before invoking the host.
The callback receives a complete H4 packet and the acknowledgement follows the last callback.

**PROVEN HCI flow-control behavior.** BTC dispatches `0C31`, `0C33` and `0C35` from the table at
`0x60496938–0x6049694c`. APC1 sends `0C33 a4 06 ff 06 00 06 00` through `0x10c846f6–0x10c84714`
with literal `0x10c84844`, followed by `0C31 01` at `0x10c84716–0x10c84724`. Image 204 sends these same values.

- Reset clears the controller-to-host flow state at `0x604792f4–0x604792fa`. `0C33` at `0x604033e8–0x60403416` checks that both packet counts are nonzero. `0x60479304–0x60479310` requires ACL size above 1020 and stores the ACL count. The trial's size 1700 and count 6 satisfy both checks.
- `0C31` at `0x604033a4–0x604033de` accepts values 0 through 3. Bit 0 enables ACL credit accounting via `0x60479324–0x6047935c`, which checks controller connection slots before accepting a change. `0x604793d0–0x604793ec` returns unlimited credits with ACL flow control off, or the configured count minus outstanding packets with it on. The scheduler gates the ACL queue on this result at `0x60477208–0x60477216`.
- Completion of the mailbox transfer returns the exchange buffer and increments the enabled ACL outstanding count at `0x60476c46–0x60476c5c` and `0x60479378–0x60479384`. Host `0C35` sums completed counts per transport at `0x60403418–0x60403482`, subtracts the ACL total with a floor of zero at `0x604793a0–0x604793b0` and reschedules. The two acknowledgements serve separate purposes. Dropping a descriptor below HCI still returns the mailbox buffer and leaves its HCI credit outstanding.
- The controller path preserves the packet handle and PB bits. The trial host's handle mask and its PB 2/PB 1 reassembly apply after the transport filter. The receive fix preserves the stock HCI flow-control configuration.

### Retained log and emulator case

- `RX received=… spurious=…` once a minute of a connection and `RX disconnect received=… spurious=…` on disconnect. The counts are cumulative since boot.
- Up to four `RX reject d=… type=… len=… data=…` lines per boot. An unsafe descriptor pointer gives dashes for the unread fields.
- `ACL first h=… pb=… len=… data=…` once per connection, with up to eight bytes after the ACL header. The existing `ATT first request` line confirms arrival at ATT.

Run the same Renode case for image 204 and the fixed AP using the bench Python environment. Choose a fresh output directory each time.

```sh
python3 firmware-rewrite/tests/bt/emulator.py /path/to/nuttx_ap.bin /tmp/r205-acl-fixed --acl-rx
```

The controller trace must show descriptor `0x6800b204`, type 0, next 0 and data `0x6d0349ef` for the first ACL. The host test
requires the Exchange MTU request at ATT and MTU 515. With 204 the expected failure is a published descriptor followed by an ATT timeout.
The Renode run and the glasses retest are pending.
