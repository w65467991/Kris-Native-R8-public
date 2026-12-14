# Boot, watchdog, trial: the board support of our own AP image

Files: `firmware-rewrite/bsp/boot.h` (the interface, read this first), `boot.c`, `entry.S`, `boot_commit.c`; `firmware-rewrite/board/`
(NuttX chip and board, linker script, configuration); `build_nuttx.py`; `pack_ota.py`; tests in `firmware-rewrite/tests/boot/`.

**PROVEN** = read in code or seen running, with the place. **LIKELY** = one step of reasoning away. **UNKNOWN** = nobody has seen it.
Emulator results prove our code against a model written from the stock's code. They prove nothing about the silicon.

## 1. Build

```sh
cd firmware-rewrite
python3 build_nuttx.py --workdir $SCRATCH/nuttx --out $SCRATCH/ap-trial          # full build: hold the emu-bench lock
python3 build_nuttx.py --workdir $SCRATCH/nuttx --compile audio.c                # one file with the firmware's flags: no lock
python3 build_nuttx.py --release HEAD --workdir $SCRATCH/new --out $SCRATCH/ap   # for the glasses: exactly one commit
```

**The complete trial images are in `firmware-rewrite/build/r8-trial/<commit>/`** (not in git), and `build/r8-trial/IMAGE.txt` says in its first line which one is current. In the folder:
`sim-image/` for the emulator, `ap-nuttx.elf` and the map beside it, the same with acted failures in `test-hooks/`, and the package: `EMULATOR-ONLY-<commit>.zip`, or for the glasses
`kris-r8-trial-1.0.4.12-<commit>.ota.zip` (our app's installer reads the version from the name). Older images stay, so that a running test keeps its file. Build one only if you have changed the sources.
Folders and packages say in their names whether they are for the glasses. **201** (`build/r8-trial/16269a7/`, `KRIS-NUTTX/201`) is the first with everything for a trial: analog supply, trims and PSRAM as the stock
has them (`ANALOG=3`), 600 s, proven as in section 9. **202** is 201 with `--deep-sleep --sleep-test`, the one meant for the first trial (`../FIRST-TRIAL.md`); `build/r8-trial/IMAGE.txt` says which is current.
Everything before 201 is for the emulator only.

Use a `--workdir` of your own: two builds in one directory disturb each other. The first run extracts NuttX there (about 700 MB), later runs
rebuild what changed. Needs `arm-none-eabi-gcc`, `gmake` (both Homebrew) and clang; everything else is fetched once and checked by digest.

| You want | Do |
|---|---|
| your driver in the image | put `name.c` / `name.h` / `name.S` into `bsp/`: every file there is built, there is no list |
| a NuttX option for it | `bsp/name.config` beside `name.c`, lines as in a defconfig. An option NuttX does not take stops the build with its name |
| somebody else's file does not compile | `--without audio.c` (repeatable), or `--head audio.c` for its committed version |
| code that must also build without a driver | `rayneo_release.h` defines `BSP_AUDIO`, `BSP_INPUT`, ... for each `bsp/*.c` in the build |
| no Bluetooth at all | `--no-link`: a thread that only checks in takes its place |
| qualify HiFi4 and serve audio on demand | `--dsp`, marks `DSP=1`. Uses the normal trial profile and PSRAM start test. `--dsp-hold SECONDS` sets the idle hold (5 by default, 0 stops on close, -1 holds indefinitely). [DSP service and trial](audio-dsp.md#d3-what-is-built-what-has-been-shown-where) |
| build AP support for the low-power core | `--bth`, marks `BTH=1`. Requires `--dsp` and light sleep. [D5 first rung](audio-dsp.md#d5-the-low-power-core-bth-m33-under-our-ap-design-of-the-first-rung---bth) |
| a shell on UART0 | `--console`, emulator only. Builds, passes the static checks, starts and prints `nsh>`, **but typed characters get no answer**. With a character typed the UART's receive FIFO is empty and no interrupt is pending (FR 0x90, RIS 0x20, MIS 0); the cause was not found |
| a test program instead of the firmware | `--source my_test.c --config 'CONFIG_INIT_ENTRYPOINT="my_main"'`; `--define NAME=1` for macros |
| the OTA package | `python3 pack_ota.py $SCRATCH/ap/sim-image/nuttx_ap.bin out.zip` with an image of `--release`. Any other image only with `--allow unreleased`, for the emulator |

The last lines of a build name the profile: `PROFILE=TRIAL 300S  WATCHDOG=8000MS`. The same text stands in the image, in the first line of its
log, and in the name of the file beside `sim-image/`: `nuttx_ap-trial-300s.bin`.

**What the image was made of** is the line `SOURCE=` in the same text, in the log and in the phone's report (kind 3, `source`): the commit, `TREE` (the files as they lay there) or `ALTERED`
(`--source`, `--head`, `--define`, `--config`, `--without`, `--no-link` or `--console` was used). Only `--release COMMIT` makes it a commit: it exports that commit with `git archive` into an empty work directory and
builds there with the commit's own `build_nuttx.py`, so nothing that lies about in the tree gets in. `pack_ota.py` refuses the other two.

**`ANALOG=3`** in that text says that the image sets the analog supply and then starts PSRAM from nothing and calibrates it, as the stock does (section 2). `ANALOG=1` (only f568bfb) raised the supply and kept the
second stage's delays; `ANALOG=2` (5690f5e, never built for the glasses) calibrated again but kept PSRAM's state over the change of supply. The glasses have been in neither state. `--no-analog` gives `ANALOG=0`,
for comparison. `pack_ota.py` refuses everything but 3, so also every image from before; for the emulator `--allow no-analog`.

**`BUILD=201`** is the build number, `--ble-revision`, and the phone sees it in the name of IDENT: `KRIS-NUTTX/201`. Images for the glasses count from 201 to 299, one more for each, apart from the
other route's firmware with 101 to 108; `pack_ota.py` refuses other numbers (for the emulator `--allow build-number`; 1 to 99 are left for it). The revision in IDENT stays 105 (107 with
`--lens-revision`): the app reads its features from that one. `test_image.py` checks that the name in the image has the number of the text and no other.

**What the image may do for good are five switches, all off by default** (section 7): `--nand-writes`, `--confirm`, `--recovery`,
`--charge-writes`, `--power-off`. `--commit` is short for all five.

After a build, `python3 tests/boot/test_image.py $SCRATCH/ap-trial` (needs `pip install unicorn capstone pyelftools`) reads the linked image.
The two scripts themselves run on the Mac's own Python 3.9.

### What a driver has to know

- **Watchdog.** It is running when your code starts, 8 s. It is fed only by `boot_alive()` of the UI, input and link loops, and once per new
  `boot_stage()`. A driver that blocks one of these loops for 8 s resets the glasses. That is intended; do not add feeds elsewhere.
- **Threads.** Those of one priority do not take turns (`CONFIG_RR_INTERVAL=0`). The three loops that feed the watchdog have 100. Whatever may compute or wait for a chip for longer runs below, as
  the start of NAND, battery and motion (80): at 100 a slow mount would have reset a stuck image for ever.
- **Never** write NOR or NAND. The NOR controllers are read-only for the MPU: a write is a fault, a fault is a reset.
- **Addresses.** Only `bsp/` (and the chip part of the NuttX port) touches hardware addresses, I2C bus 0 to 2 only through `input.c` and
  `i2c.c` with their locks. `test_image.py` finds offenders in the linked image. **A new pin, interrupt line or I2C device goes into the table of
  section 8**, or the test fails.
- **Delays** `boot_delay_us()` or NuttX's `up_udelay()`: both count the 6 MHz timer. No loops calibrated by hand.
- **Memory.** `.data`, `.bss`, heap: 1.9 MB of uncached RAM without wait states at 0x20100500. Large buffers:
  `__attribute__((section(".psram")))`, not cleared, from 0x1A100000. Other masters (DMA, other cores) see what you write to PSRAM after a
  `DSB` (write-through); what *they* write you read through the uncached alias, address + 0x20000000. The MPU map is fixed in `boot.c`;
  `boot_memory_is()` tells whether a range has the attribute you need.
- **Interrupts**: NuttX number = line + 16, priority 0x80..0xe0. Owners: section 8.
- **Log**: `boot_write()`, `syslog()` and `printf()` go to UART0 and into a 16 KB ring at 0x202E2000 that survives a reset and can be read
  over Bluetooth (section 6).

## 2. What we find at the first instruction, and what we do

The state is BOOT2's, see `../BOOT-AND-ROLLBACK.md` section 1: caches on, MPU off, VTOR at the ROM, no watchdog, NOR and PSRAM running, interrupt
lines off. BOOT2 jumps to 0x10190011 with its own stack (0x202FFFE0 downwards).

| step | where | why |
|---|---|---|
| `ldr r0, [pc]; bx r0`, then `cpsid i` | `entry.S` | the first two instructions have the stock's shape; the emulator's loader and our packer check it |
| watchdog: gate 0x40000194 bits 2 and 3, LOAD, INTCLR, CTRL = 3 | `entry.S`, registers only | 15 instructions after the jump a hang ends by itself. Until then it does not |
| VTOR = our table | `entry.S` | before this a fault goes to the ROM's handler, whose behaviour is UNKNOWN. 22 instructions |
| the pixel supply's pin kept for the record, then driven low | `entry.S`, macro of `display.h` | after a reset that ran none of our code it may be on (section 5) |
| own stack with its limit; line 10 at priority 0 is the only interrupt | `entry.S` | the stack we were given is in RAM we do not use |
| record of the last run moved, a new one begun, both clocks and the core clock measured (2 ms) | `boot.c` | section 6 |
| caches emptied by set and way, MPU table, caches on | `boot.c` | BOOT2's data may still be in the cache when the attributes change |
| `.data`, `.bss`, NOR code to ITCM, UART0, report | `boot.c` | |
| is this really a trial? | `boot_guard()` | section 7 |
| analog supply to 1250 mV, the radio's six trims, PLLs, PSRAM started from nothing and calibrated: what `hal_cmu_setup`, `pmu_open` and `hal_psram_init` of the stock do | `analog()` in `boot.c`, `analog.c` | below |
| `nx_start` | `boot.c` | |

**The analog step.** BOOT2 leaves the analog DC-DC at 1100 mV and the radio with trims for that; the stock's AP changes both at every start, before its radio (`bt.md` section 2). `analog_boot()` (`analog.c`, written and compared with the
stock's code by the Bluetooth side) does the same: PSRAM's controller idle, NOR and the processor on the plain crystal, trims, PSRAM's interface reset and 5089, PLLs, supply, clocks back, then PSRAM started from nothing at the new supply as
`hal_psram_init` 0x10ADA8 does (clocks and resets, PHY at 24 MHz, DLL, controller, the chip's own reset and mode registers, 200 MHz) and its delays searched (`psram_xopi_calib` 0x10B3D4), PSRAM tested from
end to end. Version 2 (5690f5e) kept PSRAM's state over the change of supply and only searched again; the review of 2026-12-09 asked for the stock's way, which is version 3.

- *Where:* behind the guard, because the way back must not depend on it; before `nx_start`, because nobody uses PSRAM yet. An image that is stuck does it too, it needs its radio.
- *Runs from ITCM*, calls nothing outside and reads nothing from NOR but the first 2 KB of the image, as a test (`test_image.py` checks both).
- *The watchdog runs, and its interrupt is not masked.* It is the only one enabled here. A hang then ends through our handler, with its address in the record. With PRIMASK set, as the stock does
  it, only the second expiry would be left. NOR can be read all the time (3.25 MHz at the slowest) but for a few instructions each time its clock changes.
- *It gives up in order:* a PMU that is not type 6, other clocks or other values than BOOT2's: nothing is written, the image goes on without it. A step that fails later: everything is put back as it was, PSRAM is tested,
  the image goes on. A search that finds no window as wide as the stock asks for is such a step. Only if PSRAM is not good after that, `boot_panic()`: on trial this means the old firmware.
- *Not twice:* if it did not end well in the last run of the same image (also: hung in it), the next start leaves it out, and all that follow. Only an image that stays can get there, or one that is stuck.
- *Warm:* the search ran in cold glasses. `boot_memory_check()` tries 64 KB of PSRAM again 20 s after the start and then once a minute, from the thread `memory`, below all others (40): what it wrote a minute ago has to be there, and so has
  something new. A wrong word ends the run with `boot_panic()`; on trial the old firmware is back, and an image that stays leaves the analog step out at its next start (and then only counts). An image that is stuck only counts too.
- *What it did* is in the record: result, stage, DLL word of the PSRAM and clock register before and after, every register it changed with old, new and read value, both clocks measured once more, the DLL's range and the four delays before and
  after, the whole map of the search with its window, how many words were wrong in each test and where, the time it took, and how often the check ran since. Also in the log (`R8-BOOT: analog`) and in the report (kind 3, `analog`;
  -1 in `wrong` = not tried). **`analog.state` is the word to look at first:** `stock`, or `undone` (it gave up, everything is as the second stage left it), `skipped` (left out, see above), `none` (`--no-analog`), `running` or `broken`
  (only in the run before: it ended in there). The radio of a run that does not say `stock` says nothing about this firmware's radio.

Not touched otherwise, on purpose: clock and voltage settings, PSRAM controller, NOR mode, pads (but that one), TCM controls (ITCMCR, DTCMCR) and the RAM bank
registers 0x400800DC, E0, 17C, 198 (recorded only), the other cores. R7's MPS3 start code switched the TCMs off in ITCMCR/DTCMCR and would
have pulled its own RAM away on the silicon; that code is no longer in the image and `test_image.py` looks for those addresses.

**What the stock's AP sets early and we do not** (`emulate.py registers`, first 1.1 s of both in the emulator, writes to device registers; the stock's functions are named from its symbols).
The stock writes 264 registers, 187 of them we do not. Of these 187 the second stage had written 170 before us, with the same values: clocks, PSRAM, PMU pads. The other 17:

| registers | stock function | for us |
|---|---|---|
| 0x40000270, 274, 278, 27C, 1B8, 068 | `hal_cmu_sys_periph_dma_cfg3_req_init` and neighbours: which device asks which DMA line | `audio.c` sets its own line (0x270); nobody else uses DMA0 |
| 0x40080094, 148, 9C, 0EC, 0x4008516C | `hal_psc_init` makes a whole-system RAM call for banks 24–47 at `0x101954f8`. At `0x101954c0–0x101954de` it assigns banks 24–39 to the DSP mask. `hal_psc_sys_dsp_enable` at `0x10195330` uses that mask for its active/sleep calls. (stock-audio part 1, PROVEN) | our core's banks are 0..23 (`hal_psc_m55c0_init_ram_ret_mask`) and stay as they are. The others stay on: some more current, how much is UNKNOWN |
| 0x4008517C, last two steps | `hal_psc_usbpll_enable`: the second PLL | USBPLL stays off in R8. The display uses SYSPLL 1, shared with PSRAM and the high system clock. The dependency of NAND's fast mode on USBPLL remains **UNKNOWN**. The storage driver can fall back to the slow clock. |
| 0x40190004, 014 | NOR driver: read mode and divider | NOR0 XIP inherits BOOT2's mode and sample timing. NOR1 has a separate CMU source field and storage calibrates its own read timing. The rates remain **UNKNOWN**. |
| 0x40080038 bits 3..0, 0A8, 1A0 | clears the hardware boot mode, wake-up vector for deep sleep, JTAG clock | not used |

A model's registers say what both programs write, not whether the silicon needs it.

## 3. Memory

| range | who | use |
|---|---|---|
| 0x10190000 .. 0x10B7FFFF | NOR partition `ap`, 0x9F0000 bytes | the image, runs in place through the cache. 0x20000000 higher: past the cache |
| 0x00100000 .. 0x001FFFFF | ITCM, 1 MB | 4.6 KB: the analog step, the code that writes one block of NOR, and the reset for when NOR does not answer |
| 0x20100000 .. 0x202FFFFF | DTCM of the AP, 2 MB, never cached | 0x20100400: 256 bytes from the loaders, kept |
| 0x20100500 .. 0x202DFFFF | | `.data`, `.bss`, idle stack, heap |
| 0x202E0000 / 1000 / 2000 | | record of this run and the last one / fault stack / log, 16 KB. All outside what `_start` clears |
| 0x202F0000 .. 0x202FFFFF | | stack of the stage before us; not used |
| 0x18000000 .. 0x1B5FFFFF | PSRAM | `.psram` from 0x1A100000; below it fixed addresses of R7 (staging of `rayneo_ota.c` 0x19000000). Dirty at start |
| 0x1B600000 .. | not the AP's (DSP image at 0x1BC00000) | |
| 0x20400000 .. 0x23FFFFFF, 0x60000000 .. 0x6FFFFFFF | other cores' RAM, mailboxes, radio core | uncached / device for us |
| 0x1B5FFFE0 .. 0x1B5FFFFF | D1 PSRAM boundary guard | `--dsp` ends the AP's PSRAM linker and start-test range here |
| 0x1B600000 .. 0x1B6FFFFF and 0x3B600000 .. 0x3B6FFFFF | DSP libraries, from D2 | write-through and uncached views of the same cells |
| 0x1BC00000 .. 0x1BFFFFFF and 0x3BC00000 .. 0x3BFFFFFF | DSP image | write-through copy and uncached readback |
| 0x00880000 .. 0x008FFFFF and 0x20880000 .. 0x208FFFFF | DSP IRAM and DRAM | IRAM read-only on the AP with `--dsp`, DRAM uncached |
| 0x20A80000 .. 0x20AFFFFF | DSP DRAM bus window used by the model | uncached. D1 validates peer-published pointers before using them |
| 0x20AFFFA0 .. 0x20AFFFA7, 0x23C00000 .. 0x23C0032F, 0x23C1D000 .. 0x23C1DFFF | DSP pointer pair, tunnel records and ICS | uncached, in the existing shared map |
| 0x23000000 .. 0x2319FFFF | BTH RAM, including the temporary vector and IPC pair at 0x230DFF00 and 0x230DFFE0 | uncached in the existing shared map, outside the AP linker, heap and memory checks |
| 0x28000000 .. 0x2FFFFFFF | BTH NOR MPU window in every profile. The fitted chip ends at 0x283FFFFF | uncached, read-only |
| 0x50140000 .. 0x50147FFF | BTH NOR controller block in every profile | read-only device memory. With `--bth`, `boot_bth_nor_open()` permits writes inside the reset-checked wake |

Sources: the stock's section table (`_start`: `.data` 0x20100500, ITCM 0x00100000, PSRAM 0x18000000), its stack 0x202FFFE0 region, and what
BOOT2 uses (static data up to 0x201B7AE4, then its stack at the top). PROVEN from code that no loader writes 0x202E0000 .. 0x202E5FFF between
a reset and our start, except the part never seen: **BL and the ROM (UNKNOWN)**. The stock's reset order (below) keeps all RAM banks powered.

**MPU**, 16 regions, none overlapping, default map behind them, off inside HardFault and NMI: NOR and its uncached window read-only; PSRAM
write-through; our RAM and all data not executable; the uncached and the radio's ranges as such, because the default map would cache them;
pages at 0 and around our RAM read-only, so that a null pointer faults. The two NOR controllers, 0x40190000 and 0x50140000, are read-only in
every image; `boot_nor_open()` opens the first for the one function that writes the flash and for the analog step, which changes the clock of the reads. The chip has 16 regions: the stock's `mpu_setup` 0x1059D330
asserts that MPU_TYPE says 16 (PROVEN, code). All 16 are used.
`bt.c`'s `bt_port_map()` finds its ranges already mapped; a driver that needs a new one has to change the table.
With `--dsp`, the DSP IRAM takes the slot for 0x70000000–0x7FFFFFFF, which the AP drivers do not use. Shared
windows are covered by the existing uncached and write-through slots as listed above. `bsp/dsp_windows.h` names the
fixed reservations. The NuttX heap uses AP DTCM. The linker and the analog tests stay below the PSRAM reservation.

## 4. Time

| clock | rate | mark |
|---|---|---|
| 0x40000288 / 28C | 6 MHz, 64 bits. `hal_sys_timer_delay_us` 0x11492C counts 6 a microsecond | PROVEN (code) |
| 0x40080050 | 16384 Hz by the stock's arithmetic, trimmed by `hal_sys_timer_calib` 0x114A9C. 16000 in the emulator | rate on the silicon UNKNOWN until measured |
| SysTick, external source | the slow clock: the stock writes CTRL = 2 (`hal_systick_timer_setup` 0x105DA23C) | PROVEN (code) |
| SP805 watchdog | 16384 Hz (`hal_wdt_set_timeout_ms` 0x105C1478) | PROVEN (code) |
| core | BOOT2 level 11 (0x0b), nominal 52 MHz class | **PROVEN** selector in 1.0.7.22 BOOT2. Measure the actual core frequency at startup |

BOOT2's `hal_cmu_setup` 0x10045e6c asks for level 11 at 0x10045edc in 1.0.7.22. The stock DVFS mapper at
0x1057cd84 assigns nominal classes of 26, 52, 78, 104 and 208 MHz to levels 7, 11, 13, 15 and 19. The recorder also
labels level 19 “192M”. The startup `core` and `clock` counter deltas give MHz as `6 * core / clock`. Both deltas are retained.

Stock `pmu_sys_freq_config` (0x113ab0 / 0x113d34) adds a digital rail demand of 0x08 for levels 13–15,
which use the crystal family. Levels 16–19 use SYSPLL and change that demand to 0x10 or 0x20.
The HiFi4 and APC1 getters also decode the system selector. Their actual clock rates and the LCDC bus margin remain **UNKNOWN**.

### System clock level

`bsp/sysfreq.c` decodes the BOOT2 floor from CMU+0x60, serializes 64 per-user votes, and applies the highest revised level.
A tied vote becomes top. Releasing the top vote rescans in user order. Stock's governor is at 0x114744 / 0x1149c8.
The recorder uses user 0x1d and level 0x13. BOOT2's verified PSRAM hold (SYSPLL user 11) and any inherited NOR PLL selection
keep SYSPLL up. LCDC pixel and command clocks take users 6 and 13 and retain them across gating.

The module never writes the PMU. A raise requires the rail BOOT2 leaves on the owner's glasses, as image 213 read it
(docs/TRIAL-213-RESULT.md): PMU id 18f0/0650, mode 0x43 in 0x4a and 0x15, and 0x0d & 0x0fff = 0x299, 0x46 = 0x4c84,
0x74 & 0xff = 0x84, 0x115 = 0x5a8e, 0x72 & 0x3fff = 0x198e. It also requires the SYSPLL's number (2c6e 9ba6, 2c6f 20c4,
2c70 bit 0 clear, 2c68 0), PSRAM on the PLL, a running timer and the lock. Anything else returns `-EIO` with the two
`sysfreq refused why=profile` lines and changes nothing.

Three of those rail fields equal the stock's row 4, where its AP runs the recorder (PSRAM's standing vote 0x800 wins over the
system's 0x10; stock-audio-study part 19 §2). The digital buck is BOOT2's own type-6 floor 0x84 in both words, where the
stock's AP applies 0x75 after its PMU open. R8 never lowers it: known deviation 18 in audio-dsp.md. 0x84 is above rows 3, 4
and 5, so it covers the level. `tests/sysfreq/compare.py` runs the stock's PMU step with the live trims (da = ds = 0,
module-10 trims 5): on row 4, the recorder's vote and its release change no word, and the step only rewrites 0x0d and 0x72
with the values they hold, which R8 skips. On BOOT2's rail it would lower 0x46 and 0x74 to 0x75.

A lowering reads nothing first, as the stock's does. A bad inherited level returns `-EIO`. Masked or interrupt context
returns `-EBUSY`. The AP verifies the lock before moving the mux, and uses a full local IRQ mask for the ITCM stores and
readback. A transition is held to the NOR clock fields as they are when it begins. A mux that does not verify rolls back
at once; an unverified rollback resets through the retained fault path.
The optional deep-sleep admission check excludes an in-flight change, a vote above the floor or a non-standing PLL holder.

The DSP log prefixes the module's lines with `D2`. `sysfreq init` records the inherited selector and ownership.
`sysfreq refused why=profile` reports PMU identity, mode, live codes, fuse words, clock registers and the SYSPLL words.
`sysfreq mux` records selector, divider and PSRAM source readback. `sysfreq clock khz=… level=…` reports DWT cycles over
32 nominal 16,384 Hz AON ticks at init and after a clock change. Zero indicates that the sample could not establish a rate.

The system tick is a SysTick interrupt about every millisecond that asks the 6 MHz counter how many ticks are due. So NuttX's time is right
whatever the slow clock does. R7 counted core clocks with a reload for 16 kHz: on the silicon that is an interrupt every 16 core cycles.

**Idle** (`up_idle`): SCR = 0, DSB, WFI. That is the stock's light sleep, read in the code: `up_idle` 0x105DAF0C -> `hal_sleep_light_sleep` 0x12F200 ->
`hal_sleep_proc` 0x12EB38, which, with any clock user, DMA or lock busy, comes to 0x12F058: SCR = 0, DSB, WFI, and touches no clock and no wake
mask (PROVEN). Any enabled interrupt ends it, at the latest the tick. The idle loop feeds no watchdog, and the watchdog counts on in WFI (the
stock relies on it as well: LIKELY).

## 5. Hangs, faults, resets

- **Watchdog**: SP805 at 0x40082000, 8 s. First expiry: interrupt on line 10 at priority 0, which NuttX's critical sections (BASEPRI 0x80)
  do not mask. It writes the record and resets. Second expiry, 8 s later: the hardware's own reset, for a core that takes no interrupts.
  That the second expiry is wired to the chip reset is the stock's assumption too (CTRL = 3); **nobody has seen it on the glasses.**
- **Feeding** (`boot_alive`): the UI loop, the input loop and the link loop each report one round of their work. When all three have
  reported since the last feed, the one that came last feeds. No timer and no idle loop feeds. A part that hangs, dies or starves resets the
  glasses after 8 s at most from the last feed; the record's `seen` names the missing one. During start-up each new `boot_stage()` feeds once.
- **Every fault** (all fault vectors, NMI, unused system vectors) goes to `boot_exception`: own stack, registers into the record, reset. Faults
  are not handled by NuttX at all.
- **A fault inside the fault handler** resets at once, because memory, bus and usage faults are enabled at priority 0 (`entry.S`): the second one
  becomes a HardFault, comes to `boot_exception` again and finds `BOOT_BUSY` set. Until the first emulator runs they were not enabled, every
  fault was a HardFault, and a second one **locked the core up**: 16 s until the watchdog's second expiry, if that resets at all. The test in Unicorn
  had not shown it, Unicorn knows no lockup.
  With interrupts off (PRIMASK) the first fault still is a HardFault. There, data bus errors are ignored (`CCR.BFHFNMIGN`, set by the
  handler; by the architecture manual, not shown by a run) and the MPU is off. **Left is a bad instruction in our handler after a fault with interrupts off**:
  lockup, then the second expiry (run `masked-fault-in-fault`).
- **Every NuttX assertion**: the linker sends `_assert` to `boot_panic` (`--wrap`). NuttX's own would let a failed thread die alone.
- **Panel off first.** The panels' pixel supply must not stay on while nobody drives them. So every end that still runs code (fault, assertion,
  first expiry of the watchdog, end of the trial, restart, recovery, rollback) calls `display_emergency_off()` after the record is written and
  before the reset. It is register writes and three waits of 1 ms that end by either of two clocks; it takes no lock and works if the display
  was never started (read in `display.c`). The reset does not depend on it: a fault inside resets at once, with the exception above, and before the call the
  watchdog is set to 1/4 s, twice that until the hardware resets. Only a watchdog whose second expiry does not reset *and* a hang in this function
  would leave the glasses hanging.
- **After a reset without our code** (second expiry of the watchdog, the PMU's key hold) nobody has switched the pixel supply off, and BOOT2 does not touch its
  pin (0x2B, high = on). UNKNOWN whether such a reset clears the pin's registers; `display.md` section 12 has what is known. So `entry.S` switches it off itself,
  `display_pixel_off`, three register writes ten instructions after the watchdog: behind our vectors, because a fault there must have our handler. The stock's panel start
  would *not* do it first: it sets 1.8 V and 1.2 V low before the pixel supply. The three registers as we found them (0x40089000, 0x40089004, 0x40086018) are in the record,
  the first log line (`pins`) and the report over Bluetooth: the first restart with a picture on shows what a chip reset keeps (bit 11, bit 11, bits 12 to 15).
- **Stack overflow**: `PSPLIM` per thread and `MSPLIM`, so on an Armv8-M core it is a usage fault at the moment it happens. Every context switch loads
  the right limit (seen in the emulator), but **Renode does not enforce it**: there the stack runs through heap and `.bss` until it leaves our RAM,
  and the MPU stops it. So the limit itself is shown by nothing yet.
- **Reset** (`boot_reset_chip`): the stock's `hal_cmu_reset_set(0xD8)` 0x104FB4, register for register (the test runs both): keep the RAM banks
  powered, then 0x4000 to 0x400800C8. Before it, as `system_reset` 0x105C1D50 does: boot mode 0x40080038 gets bit 16, loses bit 23 (recovery),
  and word 0x20100400 = 0. If the chip is still there after a while: AIRCR.SYSRESETREQ, then the watchdog.
- **Key-hold reset** by the PMU: `input_hold_reset(10)` in our first thread. Before that the value is whatever BOOT2 left (UNKNOWN).

## 6. What is left after a run

`struct boot_record` (`boot.h`) at 0x202E0000 for this run, the one before right behind it: stage, reason, who was missing, fault registers,
assertion text, what we found at the entry (validation words, boot mode, clocks, MPU size, the pixel supply's pin), the two identity words of the PMU, what the analog step did. Plus the log at
0x202E2000, which goes on over several runs. Both are printed on UART0 at the next start of *our* image.

**Over Bluetooth** (`nuttx/rayneo_report.h`), because there is no wire: business 0xF3, after the registration as guest.

| kind | ask | answer |
|---|---|---|
| 3 | any text | `{"profile":..,"left":..,"now":{..},"last":{..}}`: the two records |
| 4 | `{"from":0}` | `{"from":F,"size":N,"more":1}` and N bytes of the log as data; go on from F + N |
| 5 | any text | the board at this moment, one object of integers: time asleep, heap, both gauges, screen, light, crown, head angle (keys in `rayneo_report.h`). Not in the images up to 9be12ed |
| 6 | `{"end":1}` | `{"end":1}`, then the trial ends now instead of after its time, the same way. `{"end":0}` and nothing else from an image that is stuck or may stay. Not in the images up to 9be12ed |

(Kind 1 is the link's own report, kind 2 the microphones'.) Our phone app does not ask for these yet.

After a rollback the old firmware runs and nobody prints anything: a firmware in service that can read memory should look at 0x202E0000 (magic
`R8BR`) and 0x202E2000 (magic `R8LG`, byte count, text) on its first start after a trial. That is the only way to learn from a trial that failed
before Bluetooth was up.

**It lasts.** In the emulator second stage and recovery change nothing of it, with a rollback between. The stock's AP does not use this RAM either (PROVEN from its code): its one `malloc` heap
is in PSRAM, 0x19D85560 .. 0x1B600000 (`up_allocate_heap` 0x105DA1E4, no second region is added), its small pools too; in our 2 MB it has its static data up to 0x20294D24, its own records up to 0x202A3980
and the start stack from 0x202FF3E0. No instruction loads an address between. All RAM banks of the AP stay on and are kept in light sleep (`hal_psc_m55c0_init_ram_ret_mask`).
It was also run: firmware 107 behind a rollback, the area 0x202A3A00 .. 0x202FEFFF filled with a pattern beforehand, radio and phone attached, 297 s emulated: a page with pictures, 60 s of microphone,
a file listing and all 362 questions of the app. Record, log and pattern: not one word changed (PROVEN in the emulator). Firmware 108 can read both ranges in place.
UNKNOWN: whether the RAM keeps its content over a chip reset on the silicon, and what BL and the ROM do.

## 7. What the image may do: five switches, and the guard

| switch of `build_nuttx.py` | macro | on | off (default) |
|---|---|---|---|
| `--nand-writes` | `STORAGE_WRITES` | `storage.c` programs and erases `nand_data`, the update receiver stages packages | an image that stays has no such function. **A trial image has it and may use it only while `boot_stuck()`**; otherwise the receiver answers the app `Result:false` with a reason |
| `--confirm` | `BOOT_ALLOW_CONFIRM` | `boot_confirm()` exists; the image does not end by itself | not in the image. It resets after 300 s (`--trial-seconds`), by whichever clock says so first; checked in the tick and in every `boot_alive`, and after it nothing feeds |
| `--recovery` | `BOOT_ALLOW_RECOVERY` | `boot_enter_installer()` works (the end of an update), `boot_request_rollback()` exists | `boot_enter_installer()` does nothing, except in a trial image that is stuck; the other is not in the image |
| `--charge-writes` | `CHARGE_WRITES` | an image that stays charges the cells (`charge.c`, `power.md` section 4). Refused without `--confirm` | an image that stays has no charging code. **A trial image has it, but writes to a gauge only while `boot_stuck()`**: `charge_allowed()` asks `boot_may()` before every write. Then it charges as the stock does on a plain cable (4530 mV / 72 mA a cell, 45 to 60 degrees 4300 mV / 120 mA), no fast mode, not from 55 or down to -15 degrees, and it stops both cells when one gauge gives no plausible answer |
| `--power-off` | `POWER_OFF` | `power_off()`, called with an empty battery or at 55 / -15 degrees (`power.md` section 9) by an image that stays, and by a trial that is stuck. A trial that still has its way back resets instead | a trial ends instead; a stuck one goes on until the cells' own protection cuts |

All off = **trial**. Nothing calls `boot_request_rollback()` yet. `boot_confirm()` is called by `stay()` in `rayneo_main.c`, in an image built with `--confirm`, `--nand-writes` and `--recovery`,
once all of this is true: the receiver started without an error, the NAND's block map is there, a registered phone has asked the receiver something since the start and the answer
went out (our app does that after each installation, six times within 30 s, and wants to hear "confirmed" by then), 20 s have passed, and the battery is known and above the limit at which a trial ends. Without the other two switches an image never confirms itself:
it could not be replaced. **This shows less than `BOOT-AND-ROLLBACK.md` asks for** (the same build has also received a package and made the rollback request): that stays the owner's
condition for putting such an image on the glasses at all.

`boot_may(switch)` is the one gate at run time: the switch is on, or the image is stuck. The source asks it at every NAND write enable, before the chip's write protection is
lifted, before a package is staged, before the installer is started and before every write to a gauge. `tests/boot/test_image.py` reads the linked bytes for that: every command
the NAND driver can send and from which function, that the one with the write enable asks, who writes the NOR controller and who can reach that, who asks for the
recovery. What is switched off without exception (`boot_confirm`, `boot_request_rollback`, `power_off`) is not in the image: source (`#if`), linker script and the same test, each
on its own. `pack_ota.py` reads the profile in the image and packs one with a switch on only if `--allow nand-writes` and so on names each.

### The guard: a trial image does not believe that it is on trial

The normal way back starts with `OTAV`, `PEND` and one start used in NOR at `0x30188000`. A reset then enters recovery, which needs a usable backup. BOOT2 writes the count by erasing and programming the block. A cut can leave it blank. With valid AP magic and no explicit installer request, BOOT2 starts the new AP as an ordinary boot (`0x10040150`, `0x10045f6c–0x10045fcc`). The timed end alone would restart the same AP. (stock-audio part 6, PROVEN)

So `boot_guard()` (`boot_commit.c`), in every image without `--confirm`, before NuttX and before any other core runs:

1. Reads the three words until two readings in a row agree. Exactly `OTAV`, `PEND`, 1: go on. `OTAV`, `PEND` and another count: below. **Anything else** (blank, idle, `ADOP`, `RBK!`, another magic): not on trial.
2. Checks by reading: the installer's mark 0xBE57EC1C at 0x30190000, the controller in two-chip mode.
3. Writes `OTAV` and `RBK!` (BOOT-AND-ROLLBACK 4.3) and the count of the round, everything else in the sector kept. In a blank or idle block only ones become zeros, so there is **no
   erase** and no new gap for a power cut, and what is right already is sent as ones; otherwise, or if it does not read back, sector erase and program. The sector is read three times before. If the
   readings differ, it was cut off in an erase: every bit is taken as most of the readings say, and it is erased first. From ITCM, interrupts off, controller
   opened in the MPU for just this, read back.
4. Reset into the recovery with boot-mode bits 16 and 23.
5. After three rounds that led back here, or if the write failed twice: no more tries, the image is **stuck**.

**The count** is in the surviving record and, in case RAM does not survive, in the block: word +0x100, one more zero from the right for each round (0xFFFFFFF8 = three). The stock
1.0.4.12 and the recovery 1.0.7.22 use no word from +0x48 on and write the block word by word with the rest kept (`ota_flag_write_word` 0x10040088, PROVEN), so
a recovery that only clears the state leaves our word. The larger of the two counts. Why three and not one, when `RBK!` at our entry already says that somebody passed
over it: the first time may have been a matter of the moment (a cut before the boot mode was set, a read error in the recovery), another round costs seconds and one bit,
and the count no longer needs the RAM. Only 0xFFFFFFFF, FE, FC and F8 are ours. If another value stands there, it is kept, and one passed-over request is enough; in a record whose magic or state is none
of the known ones it is nobody's, and the count begins anew. If the write fails, the next start could not know
of this one, so it stays up at once instead of resetting. Left is a loop only if the RAM *and* the whole block are lost at every reset.

**`PEND` with an unexpected count.** BOOT2 1.0.7.22 turns 0 or 0xFFFFFFFF into 1 before it starts us (BootSelect `0x10045f6c`). The two owner recovery dumps match that image, and 201 recorded `OTAV/PEND/1` on the glasses. (stock-audio part 5, PROVEN) This fallback initially leaves `OTAV/PEND` in place and requests recovery through boot mode:

1. First start: the boot mode is set to "recovery" (bits 16 and 23) at once, and **the trial takes place**. The boot mode outlives every reset but a power cut, so each end of the run leads to the recovery, also one
   without our code (the watchdog's second expiry). `boot_reset()`, which clears that bit in a normal trial, leaves it here. Why not go to the recovery at once: it is the same way, only earlier. The glasses
   lose nothing by the trial, and we learn everything from it.
2. Started again: the recovery was asked by the boot mode alone and has not rolled back, or the power was cut. Straight there once more, the record still as it was.
3. Started again: `RBK!`, now with an erase, and from there the three rounds as above.

Where it is in this row is in the surviving record (`pending`) and, in case RAM does not survive, in the block: word +0x104, one more zero for each start. That is a single page program of ones and one
zero, tried once; if it fails nothing is lost. The word may be of an earlier trial on the same glasses, because a rollback by such a recovery need not clear it. So by the word alone the trial takes place three
times, not once, and then 2 and 3 follow. The rounds at +0x100 are not looked at while the state is `PEND`: an earlier trial's three rounds must not make the next one stuck at its first start, as they did before.

**Stuck** (`boot_stuck()`): NuttX starts, the run has no timed end, the lens says what to do (`stuck_page()`), Bluetooth comes up. The image may then do two things it may not do
otherwise, because otherwise this would be a dead end:

- **take a package** from our app and have the recovery install it. A recovery that passes over `RBK!` still does normal installations: that is how 107 got onto the glasses. Nothing else
  than `nand_data` is written, `nand_ota` never. A missing or bad backup is no reason to refuse here, it is the likeliest reason for being stuck. At the end
  `boot_enter_installer()` writes **idle** into the block and sets the same two boot-mode bits as the stock (`sys_otaMode_enter` 0x105C1DDC). Idle, because the
  recovery 1.0.7.22 rolls back instead of installing when it finds `RBK!` or `PEND` (0x100B1B00). To BOOT2 idle also means "confirmed"; if the installation does not happen, the next start finds
  no trial, and the guard begins again: by the count in RAM it is stuck at once, without RAM after three rounds. If the block cannot be written, the image goes to the recovery all
  the same: one that knows `RBK!` and `PEND` rolls back, one that does not installs, and both lead out. Not possible: without a valid block map, with a `nand_data` that does
  not mount, below 30 % battery, with resource files neither slot holds (`storage.md`).
- **charge** (`power.md` section 4).

These are the only NOR writes of a trial image: one function (`nor_rewrite`), one address in it, `boot_guard()` with `RBK!` or the one zero at +0x104 and `boot_enter_installer()` with idle, the second only while stuck.
`test_image.py` shows who can reach them, and runs the linked image's own start against a model of the two chips: on trial no access to the controller, blank block = the request, at 0x188000
and nowhere else. The battery and the backup are not checked first: the drivers for that are not up, and waiting for them would be one more thing to fail.

For others' emulator runs: `boot-ap.py` starts an AP without BOOT2. It now puts the three words of a trial into the flash for our images (profile text in the
file), else every plain run would ask for the rollback. For a stuck image from the first start on: `OTAV`, `RBK!` and +0x100 = 0xFFFFFFF8.

`boot_commit.c`: `boot_confirm()` writes idle (AP 0x10819690), `boot_request_rollback()` writes `RBK!` and resets (0x108195E4). The flash code runs from ITCM with interrupts off and
rewrites one 8 KB sector, the smallest the two chips side by side can erase. Between the erase and the last page (0.1 to 0.3 s, LIKELY) a power
cut loses the block; an empty block reads as idle, so a confirmed image stays and one on trial is caught by the guard. It has been run against a
small model of the two chips only, never on a chip.

**Quad mode during an erase.** The stock leaves it for some NOR chips (`norflash_erase` 0x102E70, at 0x102E98): for those with bit 19 in the flags at +0x14 of their entry in the table of known chips
(0x20100B60, 41 entries; `norflash_match_chip` 0x102E20 compares all three ID bytes, a chip that is not listed is not opened). **No entry has that bit**, in the stock AP 1.0.4.12 and in the recoveries 1.0.7.15
and 1.0.7.22 alike (PROVEN by reading all 123). The glasses run that AP, so their chip is one of the 41, and our code does what the stock does with it. The stock also sets another clock divider for
commands; for all 41 it is the same as for reading or a faster one, so staying with the divider for reading is never too fast.

**Open for an image that stays**, not for the trial: (1) whoever registers over Bluetooth counts as the phone, also a stranger's. A check of the bond in the stuck state could close the only way out, so there is
none now; an image that stays needs one, with an exception for the stuck state. (2) Only the stuck page shows how an update goes, and that the battery was too low for it (`ota_receive_kept()`). The normal
pages show nothing of it.

**The update receiver** (`nuttx/rayneo_update.c`) is started by `rayneo_main.c` in a thread of its own: battery first, then, once the link is up, the
NAND is mounted read-only and the receiver takes business 9 over from R7's `rayneo_ota.c`.

## 8. Who owns what

`test_image.py` reads this table and compares it with what the linked code asks for (`io_pad`, `io_irq_attach`, `io_nvic_attach`, `io_i2c_*` with a number it
can see, and the drivers' pin arrays). A number that is missing here, stands here twice or is used by another file fails the test. Columns: kind, number, file of
`bsp/`, use.

| kind | number | file | use |
|---|---|---|---|
| line | 2 | input | GPIO bank, shared by `io_irq_attach()` |
| line | 7 | dsp | HiFi4 wake signal, kept masked during D1 |
| line | 10 | boot | watchdog, first expiry |
| line | 12,78 | dsp | HiFi4 watchdog and sleep signal with `--dsp` |
| line | 23 | power | PMU: power key |
| line | 27 | display | LCDC, frame sent |
| line | 76,79 | dsp_link | HiFi4 BES mailbox receive and transmit acknowledgment with `--dsp` |
| line | 94,96 | bth_link | BTH BES mailbox transmit acknowledgment and receive with `--bth` |
| line | 102,103,104,105 | bt | radio core: sent, received |
| device | 0:0x74 | input | crown sensor |
| device | 0:0x48,1:0x48 | input | light sensor, on either bus |
| device | 0:0x36,0:0x76 | power, charge | battery gauges |
| device | 1:0x74 | input | crown sensor of another board revision |
| device | 1:0x68,1:0x6a | motion | motion sensor |
| device | 2:0x70 | display | pixel supply |
| device | 2:0x75 | input | SC8315 converter; one register read at the start, never written |
| pin | 0x00 | input | fold |
| pin | 0x01 | input | button |
| pin | 0x4e,0x51 | input | crown sensor: motion, reset |
| pin | 0x4f | input | BOARD_ID: switches the board-version divider to the ADC (GPADC channel 3), left an output, low, as `adc_service_init` |
| pin | 0x04,0x05,0x2e,0x2f,0x1e,0x1f | input | I2C 0, 1, 2 |
| pin | 0x2b | display, input | pixel supply (display); `input.c` only reads its level (`io_read`) for the bus 2 snapshot line |
| pin | 0x2c,0x2d | display | supplies: 1.2 V, 1.8 V |
| pin | 0x4c,0x4d | display | panel resets |
| pin | 0x30,0x37,0x58 | display | panel selects; 0x58 is the right one on board version 0 |
| pin | 0x31,0x32,0x33,0x34,0x35 | display | QSPI |
| pin | 0x3c,0x3e,0x3f | display | SPI for reading the panel |
| pin | 0x1a,0x1b,0x0d | power | supplies, high as in the stock |
| pin | 0x23 | power | charging contacts |
| pin | 0x54 | power, charge | voltage at the contacts |
| pin | 0x42,0x43,0x44,0x45,0x46,0x47 | audio | digital microphones |

Not seen by the test, by reading the drivers:

| what | owner |
|---|---|
| DMA0 0x401A0000, one free channel of 0..5 while the microphones run; its request line 8 (switch 0x40000270 bits 23..18) | audio |
| LCDC's own DMA | display |
| PMU bus 0x4000A000 | `input.c` (`io_pmu_*`), `audio.c` for other slaves; each transfer under the hardware lock 0x400000C8 |
| NAND controller 0x40198000 | storage |
| mailboxes and shared RAM of the radio core | bt |
| SysTick | the chip part of the NuttX port |
| UART0 0x4000B000, pads as BOOT2 set them | boot |

## 9. What has been shown, and what has not

The firmware in service on the owner's glasses is **110 from 2026-12-10 22:37** (China time; AP-only package, confirmed; only the crown rule differs from 109), 109 from 14:22 that day, 108 before; "108" in the sections on 201 below is the firmware of that day.

### 207 (0992f57), 2026-12-10

**Emulator and host only, nothing on the glasses.** 207 is 206 (fca8ea2; main 49e1b8a adds only tests and docs) with the audio branch (563051e) merged: audio through the
stock HiFi4 DSP behind `--dsp` (`audio-dsp.md`). The AP copies the HiFi4 image from the glasses' own NOR into PSRAM and checks it, stages both stock 1.0.4.12 libraries
(`pil_algo_wakeup_dll_nand.dll`, `pil_algo_up_demo_nand.dll`, carried inside the image, checked by SHA-256, named in the image text) and climbs the ladder; at the first failed
rung it stops the DSP, proves the microphones alone and serves them alone. Nothing is written to the glasses' storage. The image tells the app `LENS=107` (two microphone
channels; 206 said 105). For an image with `DSP=1`, `trial.py` runs only the steps `log` and `d3` (the D3 trial of `audio-dsp.md`). The firmware in service is 110.

Image `build/r8-trial/0992f57/sim-image/nuttx_ap.bin`, 2,673,344 bytes, SHA-256 `dface18d...c506`; three release builds (`--release 0992f57 --trial-seconds 600
--ble-revision 207 --dsp --lens-revision 107 --stock StrixOS-1.0.4.12`, two by the coordinator, one here) with the same bytes, ELF too; test hooks `16439c74...5514`; package
(AP only) `kris-r8-trial-1.0.4.12-0992f57.ota.zip`, 2,996,154 bytes, SHA-256 `9c3420f7...78d5`. The commit profile refuses `--dsp` ("--dsp needs the write-free trial
profile"), so the image with all five switches is built without it, as 206's was: 1,842,336 bytes, `d6bbe63e...e55b`. **Without `--dsp`, 0992f57 and main 49e1b8a build
the same bytes** (1,842,672, `df6a278d...0cde`): the audio branch changes nothing outside the switch. The DSP emulator's hook image (`--test-hooks --define
D3_EMULATOR_REQUEST=1`) is `d40d11d5...13fb`. The tests came from 0992f57. Nothing in the repository was changed for this proof; the scratch copies of tests named below
were evidence only.

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on the DSP trial, the commit image and the default build; `test_boot.py` | 25, 25 and 25 (206: 23; two new checks for the DSP); 70 |
| DSP ladder and service on the host | `tests/dsp/run.py --compare <default 49e1b8a> <default 0992f57> --reproducible <img-a> <img-b>` | `PASS: 55 ladder and 5 runtime fault cases`, every review case, the AddressSanitizer runs; `test_sound: 18097 checks passed`; default byte identity and DSP reproducibility pass |
| stock licence | `tests/dsp/licence.py`, Unicorn and `--renode` | 256 transforms and 256 complete licence answers equal to stock 1.0.4.12, both ways |
| DSP on the board model | `tests/dsp/emulator.py` with the hook image | rungs 1-10 ok, D2 Add refused with -125, the DSP stopped (`psc=cafe03ff`), 160 samples alone, `D3 service path=Alone`, `D3 phone path=Alone open=1 ch=2 packets=2`; a cold start of 13,293 ms with a full copy, 26 watchdog feeds, longest slice 26,800 us: PASS |
| audio on the host | `tests/audio/run.py --host-only`; `tests/glasses/test_trial.py`, and `--d3-only` | test_sound 18,075 and test_stream 47,547 checks, the app's own parser: pass; test_trial: pass; `PASS: 3 scripted D3 phone cases` |
| the decoder | `test_armv81m.py --renode` | 5 pass; 162 cases, 400 sets of operands each, equal to Renode |
| Bluetooth start against the stock | `tests/bt/registers.py` | every line the same as on 206's tree |
| analog step against the stock | `tests/bt/analog.py`, both second stages, `--jobs 3`, alone | byte for byte r203's saved output, "good". It builds `analog.c` without `BSP_DSP`; with it only the end of the PSRAM test moves below the DSP's window, which the emulator rows above ran |
| analog step, radio, phone, microphones at once | `together.py` behind 1.0.7.22 and 1.0.7.15; `--entry-201` behind both; 1.0.7.22 with register 0 = 0x18F1 | result 0, stage 11 behind both; from 201's entry -3 at stage 0, runs on; 0x18F1 the same; no error at the phone |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal, the same 9 as 206; `lensctl` OK. Under load 30-37 first 329 (below) |
| ACL from exchange RAM | `emulator.py --acl-rx` | passes, MTU 515 |
| ATT timeout | `emulator.py --att-timeout --rounds 4 --app` | the phone hangs up after 30.0 s, the next connection registers, IDENT `KRIS-NUTTX/207`, four drops answer again; 352 of 362, the same ten as 206 (`brightness 7`) |
| rehearsals as they are | `rehearse.py` good link, bad link, nobody wearing, `--old 110` | `trial.py` takes the D3 path: record, log, `d3`, end, `GLASSLYCFW-IO/110` back. `d3` fails (the emulator has no DSP, below); rehearse.py still checks the steps of 206 and stops with `KeyError: 'dark'`: **fail, a gap in the test** |
| rehearsals with the steps of 206 | a scratch copy of `rehearse.py` that names them to `trial.py` (`--steps log battery link picture quiet wearer crown dark other presses light fold`) | all three pass, every step and every lens page, `GLASSLYCFW-IO/110` at the end (the good link alone; under load one lens page came a step late); crown forward is "up", forward 4 steps of 5 reports (the first only arms, as in 206's rehearsals), with the bad link 5 (second attempt), back 5 "down" |
| a whole trial with the DSP image | `emulate.py trial-end` | reset 600.1 s after the entry, record "trial over"; the ladder ran: HiFi4 image checked (crc `6cfdcdbf`), copied and checked in PSRAM, libraries staged, script, table, virtio, ICS, rungs 1-10 ok; D2 Add refused (-125: the emulator's DSP never answers), stop verified by the banks, `D3 service path=Alone`; log 9,788 bytes |
| stuck way out | the app's installer sends 107 to the stuck image | 107 installed and confirmed with the phone (`idle`, confirmed); pages 1 %, 47 %, 80 %, "固件已收到，正在重启安装". The last step first ran out of its lane's turn under load, then passed alone |
| chains against 110 | `wayback.py` chain 1 and 2 from 206's 110 state (owner's NOR regions, 108 → 109 → 110), AP-only package of 207 | every step ok in both; reset 600.4 s after the entry with the DSP image, on trial 207 answers type 1 `pending`, `OtaValidationConfirmed: false`; after the rollback 110 answers `idle`, confirmed; reads pass (IDENT 110); 110 took 207's package (only `nuttx_ap.bin` asked for, 2,673,344 B) |
| power scenarios | `tests/power/emulator.py` | 43 checks, 0 failed |
| pages, crown, button, fold, brightness | `emulator_ui.py` | pass, wheel steps `++-+` |
| microphones in the emulator | `tests/audio/emulator.py` | **fails as it is**: `ahead-mono`, `silence`, `pace`, `display`; the default build of 0992f57 (no DSP) fails `display` alone. With the codec model's events one start later and one small arming turn in `display` (scratch copies), 207 passes every case (below) |

**Two gaps in the tests, not in the image** (not changed here: no fact of the real glasses says so; for the owner of the tests):
- `tests/audio/emulator.py` numbers the codec model's events (`SilentStart`, `Pace`) by codec starts from the boot. 207 makes one more at the boot: when the ladder stops
  it proves the microphones alone (`D1 fallback ... samples=160`; on this platform the HiFi4 image is missing, rung 2 -8). Every event then lands one case early: `ahead-mono`
  gets the restart meant for `silence`, `silence` the sixth of the samples meant for `pace` (`wrong` 2666), `pace` times out. With the numbers one start later, all of them pass.
  `display` wakes the screen with one crown report of 400; since 206 the first report after the start only arms (the stock's rule, as in aef7d48 for `emulator_ui.py`), so
  the screen stays off (`a90100000000`, the pictures match 0.53/0.62) on 206's code and on 207 alike; with one small arming report first it passes (1.0/1.0).
- `rehearse.py` has no D3 mode: for a `DSP=1` image it checks steps that `trial.py` leaves out. The D3 step itself needs a DSP that answers, which no emulator here has.

**Load.** Spotlight was indexing and another session ran two Renode processes beside three lanes (load 30-37): the app's questions gave 329 of 362 (answers late, in the
next case's window), the good-link rehearsal saw one lens page a step late, and the stuck way out's last step ran out of its turn. Each passed alone, as in the table.

**Size of the log.** A whole trial: 9,788 bytes; a chain trial with controller and phone: 10,798 bytes of 16,376 (65.9 %; 206: 4,403). The DSP lines take 6.3 KB of it,
4.7 KB the two register dumps after rungs 6 and 9 (26 lines each). On the glasses the rest is 5.6 KB for: crown lines (at most about 4.2 KB), the D3 lines of a live DSP (at
most 30 `D3 levels` lines, about 1.4 KB, a `D3 trial=` line for each state, frame lines) and one more dump of 2.4 KB if a rung fails after the DSP was released. A trial
with all of these would wrap the ring and lose its first lines (boot, analog entry, Bluetooth identity, MAX77713, the ladder). The lines of the three fixes of 201 are all
there and the same as 206's: `BLE +…: wifi1/wifi2/factory1/factory2 ok`, identity, device, user; `analog: entry …`, `analog: stage=…`; `i2c2: …`, `max77713: R 0c err -5 …`.

**Size and slots.** 2,673,344 bytes (206: 1,842,744) is 25.7 % of the AP partition (0x9f0000 = 10,420,224), which `pack_ota.py` (`PARTITION`) and our receiver
(`ota_stage.c`, the recovery's table) check. An AP-only adoption keeps only `nuttx_ap.bin` in `nand_ota` (144 blocks, 18 MB); staging is `nand_data` (539 blocks, with its
free-space check); the app sets no limit and asks for space with 10 MB. Only `nuttx_ap.bin` travels. Transfer: about 107 s at the emulator bench's 24.3 KiB/s (205's
admission run: 1,841,040 B in 74 s), about 124 s at 206's take in the emulator (21.1 KiB/s), 201 s in 207's own take under load; the phone's real flash of 110 moved
9,573,248 B in 144 s (64.9 KiB/s), which would be about 40 s if a trial's transfer reached that rate (not measured).

**What the emulator cannot show for 207:** a running DSP (no HiFi4 core: D2 Add is refused, so the D3 trial's levels and draws, the licence on the real chip, the wake
word and the stereo DSP path stay unshown; the host peer of `tests/dsp/run.py` is the only DSP that answers); on the AP-only platform of the rehearsals and the Bluetooth
and audio tests the HiFi4 region is empty and the ladder stops at rung 2. For the three faults of 201, the same as for 206.

### 206 (fca8ea2), 2026-12-10

**Emulator and host only, nothing on the glasses.** 205 passed its trial on the glasses but for the crown (`../TRIAL-205-RESULT.md`). 206 adds the crown as the stock:
motion read after the edge, the set-up verified, small reports summed before the noise filter (d05f260), and the stock's exact step and direction (fca8ea2: 375 counts, the
sum dropped after a step, 200 ms gap, 120 ms cooldown; direction from preference 0x24 in NOR user data, else the stock's default 1, positive X is next); and the OTA type 1
answer reports the real validation state, false on a trial, as the stock. The firmware in service is **110 since 2026-12-10 22:37** (only the crown rule differs from 109):
the chains and rehearsals run against it.

Image `build/r8-trial/fca8ea2/sim-image/nuttx_ap.bin`, 1,842,744 bytes, SHA-256 `351cec06...9ba8`; two release builds (`--release fca8ea2 --trial-seconds 600 --ble-revision 206`)
with the same bytes, ELF too; test hooks `6644408b...0955`, all five switches `89b702e8...1236`; package (AP only) `kris-r8-trial-1.0.4.12-fca8ea2.ota.zip`, SHA-256 `2b66acc2...9019`.
The tests came from fca8ea2 and then from each test commit below as it came; every row a fix concerns ran again after it. Acted failures and power-cut tables were not run again.

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on trial and commit image; `test_boot.py` | 23 and 23; 70 |
| the new decoder (LLVM) | `test_armv81m.py --renode` | 5 pass; 162 cases, 400 sets of operands each, equal to Renode's Cortex-M55 in all registers and flags |
| Bluetooth start against the stock | `tests/bt/registers.py` | every line the same as on 205's tree (old decoder); after 06ea566 also the last, "5649 different 32-bit instructions executed, all known" |
| analog step against the stock | `tests/bt/analog.py`, both second stages, `--jobs 3` | every line the same as r203's saved output (analog.c and analog.py unchanged since), "good" |
| **MVE in the stock's memcpy/memset** | a hook at each address (`count_mve.py` in the proof scratch) | the new decoder named `vdup.8` and `wlstp.8`: the stock's own MVE memset (entry, AP 0x1000b8, BOOT2 0x100018) and memcpy (+2, AP 0x1000a2, BOOT2 0x100002). Both suites replace these functions at their entries; executions without a stub: 0 (registers.py: BOOT2's pair in blocks that ran, reached 0 times; analog.py: 0x1000b8 reached 148 times, each time a stub). Both encodings are undefined on the model's M33 (llvm `<unknown>`, Unicorn invalid instruction): had one run, the run would have ended with Unknown. `armv81m.left()` now leaves out what the model refuses (06ea566) |
| analog step, radio, phone, microphones at once | `together.py` behind 1.0.7.22 and 1.0.7.15; `--entry-201` behind both; 1.0.7.22 with register 0 = 0x18F1 | `stock`, result 0, stage 11, the nine registers; from 201's entry -3 at stage 0, nothing written, runs on |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal (the known 9); `lensctl` OK. Before ed3d002: 347, crown up/down never reached the firmware (below) |
| ACL from exchange RAM | `emulator.py --acl-rx` | passes, MTU 515 |
| ATT timeout | `emulator.py --att-timeout --rounds 4 --app` | the phone hangs up after 30 s, the next connection registers, IDENT `KRIS-NUTTX/206`, four drops answer again; 352 of 362 (`brightness 7`, as for 204 and 205) |
| rehearsals | `rehearse.py` good link, bad link, nobody wearing, `--old 110` | all three pass, `GLASSLYCFW-IO/110` at the end; crown forward 5 steps "up", back 5 "down", 400 counts a step, forward is "up": positive X is next |
| a whole trial | `emulate.py trial-end` | reset 600.1 s after the entry, PSRAM 10 checks, 0 wrong words, 107 back; log 3,393 bytes |
| stuck way out | the app's installer sends 107 to the stuck image | 107 installed and confirmed with the phone (after 8da20e3, below); the installer is not stopped by the new type 1 answer; stuck page looked at: 0 %, 63 %, "固件已收到，正在重启安装" |
| chains against 110 | `wayback.py` chain 1 and 2, from the owner's NOR regions with 108 that took and adopted 109, then 110 | every step ok in both; on trial 206 answers type 1 `pending`, `OtaValidationConfirmed: false`; after the rollback 110 answers `idle`, confirmed; its reads pass (IDENT 110) |
| power scenarios | `tests/power/emulator.py` | 43 checks, 0 failed |
| pages, crown, button, fold, brightness | `emulator_ui.py` | pass, wheel steps `++-+` (after aef7d48, below; alone) |

**Test harness on the way**, each its own commit: 06ea566 (above); ed3d002, lens-native's bench now turns the crown with `i2c0.ots Turn 25 175 400`, which this repository's
`MixoOts` did not have, so Renode refused it and no image got those turns: `Turn()` as in lens-native's model, both platforms; 8da20e3, `receive.py` took the flash 20 s after
"update: restart", which since 642dc5a shows at once, before the stuck image's reset into the recovery: it now waits for "R8-BOOT: reset"; aef7d48, `emulator_ui.py` sends one
small arming turn first. The stock's rule (1.0.4.12, 0x1082086c-0x10820886): the first nonzero sample after the start only stores its time and gives no step. On the glasses a
turn is dozens of small reports and only its first counts are lost; in the emulator a turn of that test is one report of 400 and vanished.

**Crown lines** (chain and rehearsal runs): `crown: cfg 06/0d/0e/19=00/20/20/04 read=f want=20 pin=1 mux=0 dir=0 rc=0` (the four set-up registers read back, the resolution
0x20 as wanted), then for activity, at most one a second and 60 in all: `crown: irq=2 pin=1 st=80 n=2 xy=400/0 sum=800 acc=0 steps=+ err=0` and the like, `-` for the other way.

**Size of the log.** A whole trial of 600 s with controller and phone: 4,403 bytes of 16,384 (26.9 %); the crown lines add at most about 4.2 KB.

### 205 (ff86836), 2026-12-10

**Emulator and host only, nothing on the glasses.** 204 ran on the glasses (`../TRIAL-204-RESULT.md`): the host recognised all twelve connections, but no ACL packet ever reached it.
The radio program hands ACL over from its exchange RAM (data = 0x6d01fffb + offset, inside 0x6d020000-0x6d03bfff, often at an odd address), and 204's `bt_poll()` dropped that as
spurious. 205 takes the exchange window and copies those packets byte by byte before `rx_done`; descriptors and event data are still accepted anywhere in 0x68000000-0x687fffff.
New log lines: `RX received=N spurious=N` once a minute and at each disconnect, the first rejected descriptors, each connection's first ACL packet. The emulator's radio
(`BesBluetooth.cs`, both `.repl` files, `bes_ble.py`) now delivers ACL from exchange RAM as the real one, so every connection below goes that way.

Image `build/r8-trial/ff86836/sim-image/nuttx_ap.bin`, 1,841,040 bytes, SHA-256 `fff4c433...a43c`; two release builds (`--release ff86836 --trial-seconds 600 --ble-revision 205`)
with the same bytes, ELF too; test hooks `b32bfc88...3f3a`, all five switches `bdefcb40...4904`; package (AP only) `kris-r8-trial-1.0.4.12-ff86836.ota.zip`, SHA-256 `e02857d9...5a23`.
Tests from an export of ff86836; `--acl-rx` from 20b22f3 (below). The rows the radio and the host reach ran again; the acted failures and the power-cut tables did not, they do not
reach the changed code (`bsp/bt.c`, `bsp/bt.h`, `nuttx/rayneo_ble.c`).

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on trial and commit image; `test_boot.py` | 23 and 23; 70 |
| analog step, radio, phone, microphones at once | `together.py` behind 1.0.7.22 and 1.0.7.15; `--entry-201` behind both; 1.0.7.22 with register 0 = 0x18F1 | `stock`, result 0, stage 11, the nine registers; from 201's entry -3 at stage 0, nothing written, runs on; the phone's first ACL `pb=2 len=7 data=03000400020302`, `ATT first request op=02`, `ATT MTU 515` |
| **ACL from exchange RAM** | `tests/bt/emulator.py --acl-rx` | 205 passes: the descriptor `0x6800B204 ... data 0x6D0349EF` published, `ACL first h=0200 pb=2 len=7 data=03000400020f02`, `ATT first request op=02`, `ATT MTU 515`, the phone has 515 |
| **the same with 204's image** (dcd8edf) | `--acl-rx`, and a plain run of 200 s | fails as on the glasses: connected (`LE 29`), the descriptor published, no ATT request reaches the host, the phone never registers. In the plain run: connected, Exchange MTU unanswered, the phone gives up after 15 s (its own MTU timeout; iOS waits 30 s), advertising again, seven times in 120 s. So the model now catches 204's fault |
| ATT timeout, as on 203's trial | `emulator.py --att-timeout --rounds 4 --app` | the phone hangs up after 30.0 s, the next connection registers, MTU 515, IDENT `KRIS-NUTTX/205`, four more drops each answer again; the app's questions 352 of 362 equal (the extra one `brightness 7`, as for 204) |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal (the known 9); `lensctl` OK |
| rehearsals | `rehearse.py` good link, bad link, nobody wearing, `--old 109` | all three pass, `KRIS-NUTTX/205`, `GLASSLYCFW-IO/109` at the end |
| a whole trial | `emulate.py trial-end` | reset 600.1 s after the entry, PSRAM 10 checks, 0 wrong words, 107 back; log 3,319 bytes (no radio controller there) |
| stuck way out | the app's installer sends 107 to the stuck image | 107 installed and confirmed with the phone; stuck page looked at: 0 %, 63 %, "固件已收到，正在重启安装" |
| chains against 109 | `wayback.py`, chain 1 and chain 2 | every step ok in both: take, install (AP only), trial 600 s without a flash operation by our image, rollback, 109 back and confirmed, its reads pass |
| power scenarios | `tests/power/emulator.py` | 43 checks, 0 failed |
| pages, crown, button, fold, brightness | `emulator_ui.py` | pass |

**The test harness on the way** (642dc5a, 20b22f3): `--acl-rx` reads `uart0.log` about 10 s into a run, but `boot-ap.py` wrote that file without immediate flush; it was still
empty, so 205 failed the check with MTU 515 answered, and 204's failure was partly the empty file. The file is now written at once (as `chain.py` does); it holds the lines of
the log in RAM. The check now takes any Exchange MTU request (this phone asks 527, wayback's 515) and wants the answer min(asked, 515) in the host's log and at the phone; and
204's failure must show the connection (`LE 29`) and no `ATT first request` in a log that is not empty.

**The new lines and the size of the log** (chain 1's trial, controller and phone): `BLE +1766: ACL first h=0200 pb=2 len=7 data=03000400020302`, `ATT first request op=02`,
`ATT MTU 515`, then `BLE +61991: RX received=148 spurious=0` once a minute (`+542031: RX received=156 spurious=0` the last), no rejected descriptor. A whole trial of 600 s:
4,329 bytes of 16,384 (26.4 %); the RX lines add about 0.36 KB in 600 s.

### 204 (dcd8edf), 2026-12-10

**Emulator and host only, nothing on the glasses.** 203 ran on the glasses at 17:00 (`../TRIAL-203-RESULT.md`): lens lit, address right, but the host ignored the LE event
0x29 (Enhanced Connection Complete v2), so iOS hung up after its ATT timeout and the host never advertised again. 204 is 203 plus the host fix (0d3a03f, dcd8edf): LE subevents
0x29 and 0x12 handled, advertising again after a failed or unseen connection and an enable every 30 s while idle, and read-only log lines with ms since boot. The slow-clock trim
and the FC77 fallback of d010fea are not in it (d010fea was never built). The emulator's controller now sends 0x29 (34 bytes) and then 0x12 when the host's LE event mask has
bit 40, as the real chip does (`RayNeo-emulator/scripts/bes_ble.py`), so every connection below goes through 0x29.

Image `build/r8-trial/dcd8edf/sim-image/nuttx_ap.bin`, 1,840,584 bytes, SHA-256 `a43627d3...cfaf`; two release builds (`--release dcd8edf --trial-seconds 600 --ble-revision 204`)
with the same bytes, ELF too; test hooks `e11ea480...75ab`, all five switches `5b3ca57e...13e0`; package (AP only) `kris-r8-trial-1.0.4.12-dcd8edf.ota.zip`, SHA-256
`2b497f39...68d1`. The rows that the radio and the host can affect ran again; the acted failures and the power-cut tables did not, they do not reach the changed code
(`bsp/bt.c`, `bsp/bt.h`, `nuttx/rayneo_ble.c`).

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on trial and commit image; `test_boot.py` | 23 and 23; 70 |
| analog step, radio, phone, microphones at once | `together.py` behind 1.0.7.22 and 1.0.7.15; `--entry-201` behind both; 1.0.7.22 with register 0 = 0x18F1 | `stock`, result 0, stage 11, the nine registers; from 201's entry -3 at stage 0, nothing written, runs on; the phone through 0x29 each time |
| **ATT timeout, as on the glasses** | `tests/bt/emulator.py --att-timeout --rounds 4 --app` | connection by 0x29, the first Exchange MTU withheld, the phone hangs up after 30.0 s (reason 0x13); 5 ms later the host enables advertising again, the phone connects a second time (handle 0201), MTU 515, IDENT `KRIS-NUTTX/204`, encryption, 51,200-byte frames both ways; four more drops (idle, receiving, sending, vanish) each connect and answer again; the app's questions after it: 352 of 362 equal, the one more than usual is `brightness 7`, which now first reports `screen_status 1` because the screen had gone off in the long run before |
| **the same with 203's image** (d250cef) | `--att-timeout --rounds 0` | fails as on the glasses: 0x29 and 0x12 arrive, the phone hangs up after 30 s (Disconnection Complete 0x13), and 203's host never enables advertising again; the phone sees nothing for 90 s, `TimeoutError`. So the model now catches the real fault |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal (the known 9); `lensctl` OK |
| rehearsals | `rehearse.py` good link, bad link, nobody wearing, `--old 109` | all three pass, `KRIS-NUTTX/204`, `GLASSLYCFW-IO/109` at the end; bad link turned away 40 times |
| a whole trial | `emulate.py trial-end` | reset 600.1 s after the entry, PSRAM 10 checks, 0 wrong words, 107 back; log 3,319 bytes (no radio controller in these runs: the host stops at `state 4 ... error 01 after 2002`, as for 201) |
| stuck way out | the app's installer sends 107 to the stuck image | 107 installed and confirmed with the phone; stuck page looked at: 0 %, 66 %, "固件已收到，正在重启安装" |
| chains against 109 | `wayback.py`, chain 1 and chain 2 (109's package offered during the trial) | every step ok in both: take, install (AP only), trial 600 s without a flash operation by our image, rollback, 109 back and confirmed, its reads pass |
| power scenarios | `tests/power/emulator.py` | 43 checks, 0 failed |
| pages, crown, button, fold, brightness | `emulator_ui.py` | pass |

**The new log lines** (chain 1's trial, the controller and a phone attached): `BLE +1571: XTAL 2c10=0100 want=100 2c11=0000 slow 0061=2064 sel=0120 006f=0000 vana=40ae/aeae`,
`BLE +1598: BTC clock hz=0 raw=0 cycles=1 pending=0 sca=0 cmu38=00001000` (the model has no clock there), `HCI fc8f status 01` (unknown to the model), `HCI fc77 status 00`,
`ACL 1005 size=1023 count=10 st=00, 2002 size=27 count=20 st=00`, `LE 29 st 00 h 0200`, `LE 12 st 00 h 0200 adv 11 n 2`, `state 3 ... conn 1 disc 0`, `ATT first request op=02`,
`ATT MTU 515`, then `LE 04`, `LE 03`, `LE 0c` for the link's updates; after a disconnect `state 2, ..., reason 13, ..., conn 1 disc 1`. Every BLE line carries the ms since boot.

**Size of the log.** A whole trial of 600 s: 3,901 bytes with controller and phone (chain 1), 3,319 without a controller (`emulate.py`); the ring has 16,384. The enable every
30 s while idle writes no line (`advertising_enable()` only sends the command); the one periodic line is `HCI suppressed`, at most once in 30 s and only when its count changed.

### 203 (d250cef), 2026-12-10: ran on the glasses at 17:00 (`../TRIAL-203-RESULT.md`)

**Emulator and host only.** d250cef changes only `bsp/display.c` against d2c7b8e: the bus on which the MAX77713 answered is kept for later starts (`d.pixel_home`), and 0x11/0x12
are written only for board version > 0 on bus 2, as the stock does. Image `build/r8-trial/d250cef/sim-image/nuttx_ap.bin`, 1,838,976 bytes, SHA-256 `fde5a025...12e0`, two release builds
with the same bytes (ELF too); test hooks `8c0b67b7...253e`, all five switches `c7e3148d...e715`; package (AP only) `kris-r8-trial-1.0.4.12-d250cef.ota.zip`, SHA-256 `309f916f...a797`.
Tests from 4418f62 (d250cef plus the wayback judge below). Only the rows that the display can affect ran again; the acted failures, the power cuts and the power scenarios did not:
they do not reach the changed lines of `display.c`. Everything else stands as for d2c7b8e below.

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on trial and commit image; `test_boot.py` | 23 and 23; 70 |
| analog step, radio, phone, microphones at once | `together.py` behind 1.0.7.22 and 1.0.7.15; `--entry-201` behind both; 1.0.7.22 with register 0 = 0x18F1 | as for d2c7b8e: `stock`, result 0, stage 11, the nine registers; from 201's entry -3 at stage 0, nothing written, runs on |
| pages, crown, button, fold, brightness | `emulator_ui.py` | pass; `board: ... version 4 (table)`, MAX77713 on bus 2 with 0x11/0x12 written |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal (the known 9); `lensctl` OK |
| a whole trial | `emulate.py trial-end` | reset 600.1 s after the entry, PSRAM 10 checks, 0 wrong words, 107 back; log 3,023 bytes; without a MAX77713 one i2c2 snapshot, seven `max77713` lines, `max bus none (fallback)` |
| stuck way out | the app's installer sends 107 to the stuck image | 107 installed and confirmed with the phone; stuck page looked at: 0 %, 74 %, "固件已收到，正在重启安装" |
| rehearsal, good link | `rehearse.py` | pass, `KRIS-NUTTX/203`, `GLASSLYCFW-IO/109` at the end |
| chain 1 against 109 | `wayback.py` from 109 as the glasses have it | take, install (AP only), trial 600.4 s without a flash operation by our image, rollback 14.7 s, 109 back and confirmed; every step ok |

The wayback judge (4418f62): at `take` a rewrite of the resource manifest with the same files is no longer an error (109 has the manifest since its own install), and `adopt` is
judged against the package it adopted. Re-judged without the emulator, d2c7b8e's chain 1 and the 108 -> 109 adopt now pass every step.

### 203 (commit d2c7b8e), 2026-12-10

**Emulator and host only, nothing on the glasses.** Image `build/r8-trial/d2c7b8e/sim-image/nuttx_ap.bin`, 1,838,952 bytes, SHA-256 `c5fbf7d7...62c4`; package (AP only, `pack_ota.py`
of the commit) `kris-r8-trial-1.0.4.12-d2c7b8e.ota.zip`, SHA-256 `ad8deca4...294e`. Two release builds (`--release d2c7b8e --trial-seconds 600 --ble-revision 203`) in separate empty work
directories gave the same bytes, ELF included; test hooks `81ada694...`, all five switches `4b8ea5a8...`. 203 is 201 with the three fixes after trial 201 (fix-btid; fix-analog, which keeps
the gate; fix-display rounds 1 to 3, round 3 picking the MAX77713's bus by the board version from the ADC) and boot.h's PRIMASK asm for the ARM target only. Against 9f46480, the
commit before that last change, only the two commit strings differ (74 bytes). The tests ran from an export of d2c7b8e, in three lanes, at most three emulators at a time; one pause of
another session stopped them once, and those runs were made again.

What the model now has from 201 on the glasses (5d2856c): PMU register 0 = **0x18F0** (201 read it directly; 108's "metal version 1" is the stock's derived value, the same chip).
The recovery model had 0x18F1 from c012d7d; one run behind 1.0.7.22 with 0x18F1 gave the same as with 0x18F0. And `--entry-201` for `emulate.py` and `together.py`: 0x40000060 =
0x0081e702 and DLL word 0x5051 = 0x20 at our second instruction, as 201 met them.

**The firmware in service is 109 since 2026-12-10** (AP-only package, confirmed; the recovery's backup holds 109's AP-only list). The chains below start from the owner's NOR regions
with 108; 108 takes 109's AP-only package from the app's installer, the recovery installs it, 109 confirms itself and copies its package to `nand_ota`, which then lists only
`nuttx_ap.bin` (MD5 324c663f..., as the glasses). That is `wayback.py ... take install adopt`; adopt's own checks expect the package to be the old firmware and do not apply here, the
state was checked by hand (109's AP in NOR, block idle, `OtaValidationConfirmed: true`). 203's chains start from there with `--old` = 109.

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on trial and commit image; `test_boot.py` | 23 and 23 pass; 70 pass. On the way: the owner table got pin 0x2b for input (read only), 0x4f (BOARD_ID) and 0x58 (right panel select on version 0), and FLASH_BITS 0x0400001f is allowed as a mask in `look()` (4039874, 5955947); `test_boot.py` did not compile on the Mac until d2c7b8e |
| analog step, PSRAM started from nothing, radio, phone, microphones at once | `tests/boot/together.py` behind BOOT2 1.0.7.22 and 1.0.7.15 | state `stock`, result 0, stage 11, the nine registers, delays 0104/0100, window 0-8/0-8, 0 wrong words, 0.28 s; the phone through, 60 sound frames without a gap |
| **201's entry state** | `together.py --entry-201` behind both; `emulate.py --entry-201 normal trial-end` | refused at the DLL test: result -3, stage 0, intact, DLL 0x20 / 0x20, clock 0x0081e702 / same, nothing written, `undone` to the phone; runs on, phone and sound as usual; a whole trial of 600.1 s, PSRAM checked 10 times on BOOT2's settings, 0 wrong words, 107 back |
| microphones | `tests/audio/emulator.py` | 13 of 13; IDENT `KRIS-NUTTX/203` |
| acted failures | `emulate.py`, all 17, "no window", uncounted second stage | all 29 verdicts as they should be; PSRAM bad in both states and a bad minute check: panic, reset, 107 back (2337 of 2337 pages) |
| a whole trial | `emulate.py trial-end` | reset 600.1 s after the entry; PSRAM checked 10 times, 0 wrong words; 107 back; log in RAM 3,023 bytes of 16,384 (18.5 %) |
| guard: blank block, three rounds stuck (RAM kept, lost, recovery knowing only PEND), uncounted second stage | `emulate.py` | as for 201: each fourth start stays up, nothing else written |
| stuck way out | the app's installer sends 107 to the stuck image, recovery installs it, 107 starts with phone | 107 confirmed, `OtaValidationConfirmed: true`, its package in `nand_ota`; stuck page looked at: 1 %, 28 %, 66 %, 95 %, "固件已收到，正在重启安装" |
| package refused on trial, installed, rolled back | `emulate.py package`, `pushed` | installed as built, runs, 107 back; refused three times, 1,838,952 bytes sent, 12,143 NAND pages before and after, all equal |
| clock on the home page | `push.py` pictures | looked at: UTC until a zone, China, India across midnight with the new date, Newfoundland |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal (the known 9); `lensctl` OK |
| pages, crown, button, fold, brightness | `tests/display/emulator_ui.py` | pass, under the load of three lanes |
| **chains against 109** from the owner's NOR regions, AP-only package of 203 | `tests/storage/wayback.py` | 109 takes 203 from the app's installer (36 slices), recovery installs only the AP and the record, PEND; trial 600.4 s with `analog stock`, no flash operation by our image; rollback in 14.7 s from 109's AP-only backup; 109 starts again, confirmed, and its own reads afterwards pass (IDENT 109, our record in RAM, the backup as its list). Chain 2: 109's package offered during the trial, refused while pending, our image wrote nothing; 109 back, confirmed, its reads pass |
| power cuts against 109 | `tests/storage/cuts.py`, a sample of 4 install and 4 rollback cuts (the whole table takes more than an hour) | as with 201 against 108, never a loop: install, before its first write: 109 at once; AP erase, AP program torn, record program torn: ours on trial (PEND); rollback, before its first write, AP erase, AP program torn, `ota_info` erase: the recovery again, 109 after about 15 s |
| rehearsals | `tests/glasses/rehearse.py`, good link, bad link, nobody wearing; the old firmware answers as 109 (`--old`, d37bef7) | all three pass; `KRIS-NUTTX/203`, `analog undone` (no second stage there), `GLASSLYCFW-IO/109` at the end; bad link: turned away 40 times, three steps done twice |
| power scenarios | `tests/power/emulator.py` | 43 checks, 0 failed |

One judge line failed in each chain and is not 203's: at `take` 109 rewrites three pages of the resource slot's file system with the same files (`OtaNandResourceManifest.json`
exists since 109's own install); `wayback.py` excuses that only when the manifest is new.

**Failure cases against 109** (`fail109.py` in the proof scratch, from chain 1's state after `install`, the loader's remap bit at every start; times emulated):

| case | the owner sees | settled after | end |
|---|---|---|---|
| hang without a crash (UI thread) | the home page frozen, then about 15 s dark, then 109 | reset 19.4 s after the start (the second expiry, as for 201), recovery 14.7 s | 109, block idle |
| fault at every start | dark from the start, 15 s dark, 109 | reset after 0.4 s, recovery 14.7 s | 109, block idle |
| PSRAM bad in both states | dark, 15 s dark, 109 | panic after 1.3 s, recovery 14.7 s | 109, block idle |
| second stage that forgets three requests (stuck) | three short dark starts, then the stuck page | the app's installer sends 109's AP-only package (222 s), recovery 14.3 s; without a phone 109 asks for the rollback after 21.6 s, with the phone there it confirms itself | 109, confirmed |

The recovery takes about 15 s against 109 where it took 20 s against 108: 109's backup lists only `nuttx_ap.bin`.

**The new log lines in the emulator's RAM log** (`0x202E2000`), from the runs above:

- Bluetooth identity: `BLE: wifi1/wifi2 ok ...`, `BLE: factory1/factory2 ok head 0002ba80 len 00000264 crc .../... BT 0100..5202 LE 0100..52f2`, `BLE: identity factory1 crystal default
  raw BT 00000000 applied 100`, `BLE: device ...`, `BLE: user magic ... name factory1`. The model's factory record is a whole one (length 0x264), so it shows the lines, not the case of the
  glasses: there the record has length 0 and stored CRC 0, which `tests/bt/test_device.c` now holds (e5f9521) and 203 takes. With the model's radio controller the address commands
  answer `BLE: identity HCI fc72 LE status 01` (unknown command); the link works all the same.
- Analog: `analog: entry cmu60=... cmu64=... cmu70=... e4=... aon4c=... aon184=...`, `analog: entry 5051=... 5052=... phy50=... phy58=...`, the eight delay words, and one line per failure.
  From 201's entry: `analog: stage=00000000 err=fffffffd dll reg=00005051 read=00000020 mask=00000040 want=00000040`, then `R8-BOOT: analog undone fffffffd stage 00000000`. From the
  model's own state there is one line `analog: stage=00000008 err=fffffff8 pll reg=400000e4 read=00000002 ...`: the model has no lock bit for that PLL, the code goes on without it as
  the stock does, and the step ends `stock`.
- Board and display: `board: ADC raw 0, 18 mV, version 4 (table), samples 1/2, err -11, cal d 0000 ...`: the model's GPADC gives no sample, so the version comes from the table at
  18 mV, and the MAX77713 lands on bus 2 (`display: on, id 87 (spi), max bus 2, ...` with the plain registers of `emulator_ui.py`). Without them (the `emulate.py` and chain runs)
  bus 2 gives one snapshot `i2c2: st 86 raw 0154 abrt 00000001 con 65 tar 70 ...`, seven `max77713: R 0c err -5 ...`, and `display: no pixel supply, ..., max bus none (fallback)`;
  then `sc8315: R 02 err -5 ...`.

**Size of the log.** A whole trial of 600 s: 3,023 bytes from the model's state, 3,378 from 201's entry, against 2,212 of 201 on the glasses; the ring has 16,384. A start of the
display that fails costs about 0.6 KB; on the glasses each screen-on tries again, so about 20 of them fit before the first lines are overwritten. 201 had two.

**What the emulator still cannot show for the three faults.** Display: which bus and board version the glasses have, what their GPADC reads, and whether the MAX77713 answers there
at all; the model answers wherever a part is placed. Bluetooth: the real factory record was parsed on the Mac with 203's code (02:00:00:00:AA:01), but the model has neither those
bytes nor the real controller's answer to the address commands. Analog: 203 keeps the gate, so on the glasses it will LIKELY refuse again with `undone` (DLL 0x20), and the six radio
analog lines will again differ from the stock; whether the step would work if it acted is not known.

### 201 (commit 16269a7), 2026-12-09

**Emulator and host only, nothing on the glasses.** Image `build/r8-trial/16269a7/sim-image/nuttx_ap.bin`, 1,831,352 bytes, SHA-256 `a7ea7082...`, package `87b72dab...`. Two release builds in
separate work directories gave the same bytes. Since c012d7d the model has the glasses' chips: NOR C8 63 17, PMU register 0 = 0x18F1 (metal 1; **corrected 2026-12-10:** PMU register 0 reads 0x18F0 on the owner's glasses (201, direct read). The stock's derived 'metal version 1' (read_hw_metal_id) is this same chip, not register 0x18F1. 201's runs here used 0x18F1); the glasses' recovery is exactly 1.0.7.22, the one used here.
The proof ran in four lanes at once; where a run waits by the Mac's clock (the UI test), it failed under a load of 59 and passed again alone.

| what | how | result |
|---|---|---|
| static checks, host tests | `test_image.py` on trial and commit image; `test_boot.py` | 23 and 23 pass; 70 pass |
| analog step, PSRAM started from nothing, radio, phone, microphones at once | `tests/boot/together.py` behind BOOT2 1.0.7.22 and 1.0.7.15 | state `stock`, result 0, stage 11, the nine registers, delays 0104/0100, window 0-8/0-8, 0 wrong words, 0.28 s; 60 sound frames without a gap |
| microphones | `tests/audio/emulator.py` | 13 of 13 |
| acted failures | `emulate.py`, all 18 plus "no window": see the table below | all end as they should; the three new ones: no window -> `undone`, runs on; PSRAM bad in both states and a bad minute check -> panic, reset, 107 back (2337 of 2337 pages) |
| a whole trial | `emulate.py trial-end` | reset 600.1 s after the entry; PSRAM checked 10 times, 0 wrong words; 107 back |
| guard: blank block, three rounds stuck (RAM kept, lost, recovery knowing only PEND), uncounted second stage | `emulate.py` | as for E below |
| stuck way out | the app's installer sends 107 to the stuck image, recovery installs it, 107 starts with phone | 107 confirmed, `OtaValidationConfirmed: true`; stuck page looked at: 0 %, 52 %, 96 %, "固件已收到，正在重启安装" |
| package refused on trial, installed, rolled back | `emulate.py package`, `pushed` | as for E |
| clock on the home page | `push.py` pictures | looked at: UTC until a zone, China, India across midnight, Newfoundland |
| app's 362 questions, `lensctl` checks | `tests/bt/emulator.py` | 353 of 362 equal (the known 9); `lensctl` OK |
| pages, crown, button, fold, brightness | `tests/display/emulator_ui.py` | pass (alone; failed under load, see above) |
| chains against 108 from the owner's NOR regions (storage agent) | `tests/storage/wayback.py` | 108 takes 201 from the app's installer, recovery installs, trial of 600.4 s with `analog stock`, ends by itself |
| rehearsals (trial agent) | `tests/glasses/rehearse.py` | good link, bad link, nobody wearing: pass; `KRIS-NUTTX/201` |
| power scenarios (power agent) | `tests/power/emulator.py` | 43 checks, 0 failed |

**Failure cases against 108, the firmware in service** (from the storage agent's state after the installation, the owner's NOR regions, the loader's remap bit at every start; `fail108.py` in the
boot scratch; times emulated):

| case | the owner sees | settled after | end |
|---|---|---|---|
| hang without a crash (UI thread) | the home page frozen, then about 20 s dark, then 108 | reset 11 s after the start by our handler (19.3 s by the second expiry where the model has no interrupt), recovery 20.4 s | 108, block idle |
| fault at every start | dark from the start, 20 s dark, 108 | reset after 0.4 s; no second start, BOOT2 counted the one; recovery 20.4 s | 108, block idle |
| PSRAM bad in both states | dark, 20 s dark, 108 | panic after 1.3 s, recovery 20.4 s | 108, block idle |
| second stage that forgets three requests (stuck) | three short dark starts, then the stuck page "请用手机重新安装固件。" | the app's installer sends 108's package (250 s), recovery 20.1 s, 108 confirms itself while the phone is there | 108, confirmed |

Without the phone's radio link, 108 on trial asks for the rollback after 21 s (not run further: the recovery would restore its backup).

Early registers against the stock's AP (`emulate.py registers`, the first 1.5 s): 25 written only by the stock with another value or never by the second stage, against 17 for E. E on today's model
still gives its 17. With a window of 3 s all ten new ones vanish (PROVEN): the PSRAM start (0.28 s) and the crown reset (0.3 s) only push the rest of the start later. 0x40080024, 28, E8 and 0x40085168
are written by `bt_start`, 0x40086008 by `io_pad`. 0x4000026C, 280, 284, 1BC, 1C0 (the stock's DMA settings) we never write: they were hidden before by a flaw of the comparison, which keys registers by
their offset in the device, and our display driver writes its own registers at those offsets. Gone from the list: 0x40190014 and 0x4008517C, which the analog step now writes as the stock does.

### Earlier images

State of 2026-12-08, 20:00 (Mac clock). **Emulator and host only, nothing on the glasses.** The images:

- **E**, the current one, `build/r8-trial/7361cef-EMULATOR-ONLY/`: trial of 600 s, SHA-256 `6a03e2dd...`, 1,818,648 bytes = 18 % of the AP partition.
- **D**: commit 9be12ed, `66f584e0...`, 1,794,432 bytes.
- **C**: commit 5e7f54a, `35afdafb...`. Not published: its stuck page could not bring an installation to its end (below). Between C and D: `boot_enter_installer()`, the stuck page over the phone's
  page, and the test machine.
- **B**: commit 4eab48a, `7af0b733...`, 1,781,616 bytes, kept in `build/r8-trial/`. **A**: commit 45b1a39, `cf019c50...`.

Everything in the table ran on E, unless it says otherwise.

| what | how | result |
|---|---|---|
| complete build three times, each from its own export in an empty directory, one of them by another agent | `build_nuttx.py --release 7361cef --trial-seconds 600` | the same SHA-256 |
| static checks | `tests/boot/test_image.py`, trial image and the one with all five switches | 22 pass on each |
| host tests | `tests/boot/test_boot.py` | 62 pass. Eighteen ways to break the guard on purpose were tried: all that mattered were found, the two that were not led to simpler code |
| start behind the stock's second stage 1.0.7.22 | `emulate.py normal` | last stage reached and still running 19.6 s after the entry, no flash operation by the AP |
| the image with all five switches | one start | starts, no flash operation by the AP. Never confirmed itself in a run |
| pages, crown, button, fold, light, battery | `tests/display/emulator_ui.py` | passes. Only with the two modelled parts for pixel supply and light sensor |
| acted failures | `emulate.py` with the test-hooks image | all 14 end in a reset: see the table below |
| **a second stage that does not count the starts of a trial** | `emulate.py uncounted`: BOOT2 patched so that it starts us with the count 0; once also a recovery that knows only `RBK!` | the trial takes place, one page program without an erase. Ended by the watchdog's second expiry, without our code: the recovery brings 107 back. Passed over: second start straight back, third asks with `RBK!`, 107 is back |
| guard, blank validation block | `emulate.py blank` | one page programmed at 0x188000, no erase, reset 0.05 s after the entry; the stock recovery brings revision 107 back |
| guard, three rounds without help | `emulate.py stuck`, `stuck-ram`, `stuck-lost`: RAM kept, RAM lost at every reset, and a recovery patched so that it knows only `PEND` | three rounds each, the fourth start stays up, nothing else written |
| end of the trial | `emulate.py trial-end` | reset 600.1 s after our entry, no flash operation by the AP; the stock recovery brings revision 107 back |
| **installed, tried, rolled back** | `emulate.py package`: the files lie in the NAND as revision 107's AP stages them (put there by the test), the stock recovery 1.0.7.22 installs, our AP runs on trial, reset after 20 s as by the key (RAM lost), recovery | our AP installed as built; runs; revision 107 is back |
| a package sent to a trial that is not stuck | `emulate.py pushed`: the app's installer (`lensctl`) over the modelled radio asks in all three modes, then `push.py` sends the whole package against the refusal | refused three times, "staging: not while this image is on trial"; 1,818,648 bytes sent; 14353 NAND pages before and after, all equal |
| the program for the first trial | `tests/glasses/rehearse.py` (38ae19d), run by its author: bad link, good link, nobody wears them | all three pass, 113 s from the first answer to the end with a good link |
| our app's questions, against what 107 answers | `tests/bt/emulator.py --app` | passes, 353 of 362 answers equal, the others are the known ones (`app-compat.md`). The turn was stopped before `lensctl`'s checks; those ran on d7e164e |
| **a package sent to a stuck image** | the same installer sends revision 107, the unchanged recovery goes on from that flash (`emulate.py installed`) | sent in 273 s of host time; block idle with a fresh round word; 107 installed, block `PEND`. From that flash 107 then started with a radio and a phone (`tests/storage/wayback.py`, step `final`, 150 s): it confirmed itself, told the phone `OtaValidationConfirmed: true`, and put its own package into `nand_ota`, which was empty before |
| the clock on the home page | `push.py` with `PICTURES`, as the app sets the time | looked at: "UTC" beside the date until a phone has said its zone; China; India 23:59 to 0:00 with the new date while the page is open; Newfoundland (-3:30) |
| early registers against the stock's AP | `emulate.py registers` | the same 17 as in section 2 |
| OTA package | `pack_ota.py` with the Mac's Python 3.9 | only `nuttx_ap.bin` and its size and MD5 differ from the stock package; test-hooks image refused |

**How "revision 107 is back" is judged.** The AP of 107 has 2337 pages of 4 KB in NOR, ours 439. The recovery writes the whole image, but a comparison after it shows nothing about the pages that
our small image never replaced. So the test fills the partition behind our image with a pattern first: 0 of 2337 pages are 107's before the rollback, all 2337 after it. The runs on A and B
did not do that, their result was weaker than it read.

**107 needs its Bluetooth to stay.** Started from the same flash without a radio controller, 107 wrote `RBK!` and reset 29 s after its entry: its health timer waits for advertising
(`../BOOT-AND-ROLLBACK.md` section 5.1). In a model that is a missing part. On glasses whose radio does not start, with no backup, it would be the endless loop of `../RECOVERY-RUNS.md`.

**What failed on the way to D** (nothing failed on E)**.** On C the stuck image took all of 107 (14,069,626 bytes) and then stayed where it was: `R8-BOOT: the request for the rollback cannot be taken back, no installation`,
`update failed: reset: returned (2)`. The machine with the phone starts our AP without BOOT2, and BOOT2 sets the two-chip bit (19) of the flash controller's register +0x204 that our NOR code
insists on. The machine now sets it as BOOT2 does. That the glasses hold it at our entry is LIKELY, not seen. The image was wrong too: staying is a dead end, so it now goes to the recovery whether
or not the block could be written.

| acted failure | ends by | after |
|---|---|---|
| hang before NuttX; UI, link or input thread hangs | first expiry of the watchdog, our handler | 8 s after the last feed |
| hang with interrupts off, early or later | the watchdog's second expiry, **by the model's wiring** | 16 s |
| bad instruction, null pointer, write to the NOR controller, jump into data, stack overflow | our fault handler | at once |
| fault inside the fault handler | our fault handler, second entry | at once |
| the same with interrupts off | lockup, the watchdog's second expiry, **by the model's wiring** | 16 s |
| restart asked for | chip reset | at once |

Start result of each driver in the emulator: crown, button, key hold, PMU, battery, NAND and update receiver 0; display 0 with the modelled supply, -5 without; motion -19, the model has
no sensor on our bus; microphones only registered; Bluetooth: radio core started, in these runs the **host is not up** (`error fe after 2002`), because no radio controller is attached to the model. With one (`tests/storage/receive.py`, `tests/bt/`) phone and image are connected, as the two package runs above show.

## 10. Ways in which this image would not come back on the real glasses

1. The watchdog's second expiry does not reset the chip. Then a hang with interrupts off, and a bad instruction in our fault handler after a fault with interrupts off, stay until
   the key-hold reset of the PMU, and that one is set only with power chips of type 6 and 7 (`input.md`; the glasses' type was never read).
2. A fault in the first 22 instructions, before VTOR is ours: the ROM's handler decides (UNKNOWN).
3. A missing or damaged NAND backup can stop restoration. With a full backup, a BTH NOR write can also fail. The 2026-12-09 owner readback verified all six 108 files. The later recorded 109 adoption replaced the backup with just `nuttx_ap.bin`. 110 is reported in service after an AP-only install and confirmation. A fresh 110 backup readback remains open. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) (stock-audio part 6, UNKNOWN) [Owner readback](../READ-BACKUP-AND-RECOVERY.md#7-read-from-the-owners-glasses-firmware-108-2026-12-09-around-1212-china-time)
4. An unexpected or lost attempt count goes through the guard in §7. The first `0x83320` bytes of both 2026-12-09 owner recovery dumps match the complete OTA22 image. On the glasses, 201 entered with attempts 1, ran 600 s and returned to 108. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) [Trial record](../TRIAL-201-RESULT.md)
5. The guard cannot write its request, or three requests lead back here: the image is stuck (section 7). The way out is then a package over Bluetooth and the recovery's normal
   installation. It is closed if Bluetooth does not work, the battery stays below 30 %, the NAND has no valid block map or a `nand_data` that does not mount, or if the recovery does not install either.
6. RAM *and* the whole validation block are lost at every reset: each start looks like the first, and the image resets for ever. RAM alone no longer matters for the way back; but
   a failure then leaves no trace.
7. Image 201 booted and returned to 108. The remap bit was set when 108 read NOR after the return. The newer stock AP clears bit 1 of `0x401900b0` before PSRAM initialization (1.0.7.22 `0x00113890`). OTA22 uses the remap for the physical recovery image at NOR offset `0xe0000`, visible through `[0x10040000, 0x100e0000)`. AP magic and entry (`0x30190000`, `0x10190011`), live `ota_info` and the validation block lie outside that window. (stock-audio part 5, PROVEN) Other BL or ROM refusal paths remain open. (stock-audio part 6, UNKNOWN) [Trial record](../TRIAL-201-RESULT.md) · [Remap evidence](storage.md#against-108-from-the-nor-of-the-owners-glasses-2026-12-09)
8. PSRAM, clocks or pads differ from what the AP’s analog step expects. The 201 record shows a DLL lock-bit refusal with PSRAM still working for 600 s on BOOT2’s settings. [Trial record](../TRIAL-201-RESULT.md)
   The analog step (section 2) does nothing then and the radio may be weak, which costs the trial, not the way back. If it does act and PSRAM stays away, or a load hangs on the bus, the
   chip resets, in the second case only by the watchdog's second expiry (1.). **Its code has never run on silicon, nor has the search for PSRAM's delays.** In Renode every pair of delays
   works, so the edges of the window were seen only in the Bluetooth side's host test, where the stock's `psram_xopi_calib` and ours run on the same made-up PSRAM. A pair of delays
   that makes the controller hang instead of reading wrong data is again only the second expiry. Delays found cold that fail warm: the check once a minute ends the trial (way back);
   if the wrong words are rare, a minute can pass with them, and what they hit in between (heap, pictures, Bluetooth buffers) can fail in other ways first, which also ends in a reset.
9. Code that writes the NAND is now in the trial image. What keeps it from running is a question at run time (`boot_may`) and the chip's own block protection, no longer its absence. A
   wild jump into it on a trial that is not stuck still meets both.
10. The pixel supply stays on from a bare hardware reset until our twentieth-odd instruction (section 5): no loss of the way back, but a risk for the panel.
11. After a stuck image has asked for the installation, the validation block says "confirmed". If the installation fails and RAM is lost, our image starts again and needs its three rounds again.
12. A cut during a validation rewrite can erase the saved BOOT2 route and NAND selector. The current guard can request rollback but leaves the lost words blank. An erased or torn selector selects A unless it reads exactly `0x5a5a5a5a`. The later inventory reports different SDK, three plugins, `spare_mod.bin` and generated manifest on A. The reported pictures, animations and both NAND audio DLLs match. (stock-audio part 5, PROVEN) [Slot inventory](stock-audio/part5-resource-update.md#6-owners-slot-contents-and-fallback-today)
13. A full package writes `nuttx_audio.bin` before the AP (OTA22 `0x100b23be` → `0x100b089c`, mode passes and manifest order). A cut there can leave valid old AP magic with damaged DSP data. The 108 crash loop was observed in the model. An AP-plus-VAD list contains no DSP write and programs VAD after loss of AP magic, with AP magic committed after the raw pass. The normal trial package carries the AP and resource rows, with no DSP or raw VAD write. (stock-audio part 6, PROVEN) [Cut results](storage.md#power-cuts-during-the-install-and-the-rollback-against-108-2026-12-09)

### After the stock-audio study (2026-12-11)

- **Trial entry.** OTA22 commits image boot words at `0x100b23ca`, then writes PEND in seven separate rewrites at `0x100401dc`. With the installer request clear, a blank tag makes `0x10040164` return idle. BOOT2 skips PEND and RBK! and jumps to the AP if its magic matches (`0x10045fb2–0x10045fcc`). A cut during BOOT2’s attempt write can leave the same state. On that entry, the early R8 guard is what requests rollback. (stock-audio part 6, PROVEN)
- **Planned blank-block fix.** For an AP-only trial that left the recovery route alone, save live `ota_info[0]` and `ota_info[4]` from `0x30180000` at validation offsets `+0x2c` and `+0x30`. Put the same current route at `+0x34` as the target. Include these words with `OTAV/RBK!` in the guard’s no-erase program and readback before reset. OTA22 reads the first two words and restores them at `0x100ad2ce–0x100ad2e6`. Current images leave them erased in this case. The proposed fix preserves a still-valid live route. The original route after a recovery-slot update would require independent evidence. (stock-audio part 5, PROVEN) (stock-audio part 5, LIKELY)
- **NAND selector.** The stock writer requests 4 KiB, physically erases 8 KiB in dual-chip mode and restores the first 4 KiB (`0x10040088`, `0x00100508`, `0x00100526–0x00100548`). An erased `+0x44` selects A. Recovering the former selector would require a separately saved value. The staged resource marker controls the post-boot toggle of the *current* selector at `0x100ad314`. A second rollback entry after that toggle and before validation clear and marker removal can toggle it again (`0x100b21fa–0x100b221c`). Which torn words survive a real cut remains open. (stock-audio part 5, PROVEN) (stock-audio part 5, UNKNOWN)
- **Restore scope.** The dated 109 AP-only backup can restore the AP while leaving damaged raw VAD or DSP bytes in place. The normal AP-only trial avoids those writes. A raw-VAD trial would need a VAD-bearing backup for automatic VAD restoration. (stock-audio part 6, PROVEN)

## 11. Stock code that ran in Unicorn, and the 64-bit shifts

The stock is built for the Cortex-M55. Unicorn (2.1.4) has no such core. Its Cortex-M33 and M7 take LSLL, LSRL and ASRL, with a number or a register as the count, and the saturating and rounding
shifts for an ORRS with the program counter or the stack pointer and **go on with a wrong number**; Capstone prints them the same way (`orrs.w r3, r2, pc, lsr #16` is `lsrl r2, r3, #16`). Everything else of
Armv8.1-M that was tried (CSEL and its kin, the loops, CLRM, 21 forms of MVE) ends the run there. So a comparison from before 2026-12-08, 21:00 can only be wrong where it met a long shift.

It was found because the linked image behind BOOT2 in Renode wrote two other PLL words than the table in `analog.c` expected: the table had 0000 in 2C49 and 9BA6 in 2C6F, the stock writes 1400 and 20C4
(480 MHz and 786.432 MHz from 24 MHz). With the wrong two the image would have moved both PLLs on the glasses. Renode runs these instructions rightly.

`tests/armv81m.py` carries them out now, and whatever it does not know ends the run. `tests/test_armv81m.py` runs 162 pieces of code with 400 sets of operands each on Unicorn's M33 and M7 and on Renode's
Cortex-M55: the same registers and flags. Two other versions, written independently for Bluetooth and power, agree with it over all encodings. `armv81m.py IMAGE BASE` lists the shifts of an image: 367 in the stock's AP 1.0.4.12,
47 in BOOT2 / recovery 1.0.7.15 and 1.0.7.22 each, 91 in APC1, none in the Bluetooth host (a scan of the whole file; a few may be data).

| area | stock code whose run we rely on | long shifts it met | repeated with the helper |
|---|---|---|---|
| boot, `tests/boot/test_boot.py` | `hal_cmu_reset_set`, `hal_wdt_set_timeout_ms` with 8000 ms, `hal_wdt_start`, `hal_wdt_ping`, `nuttx_uart_open`, `hal_sys_timer_delay_us` | none (the watchdog's is for 262 s and more) | yes, the same |
| display, `tests/display/compare.py`, `stock_logic.py` | start, stop, brightness and pictures of both panels, crown, light sensor (`display.md`, `input.md`) | one, `clock_systime_timespec` 0x105C2D9A, not in a compared value | yes, the same line by line |
| display, `boot2_pins.py` | BOOT2 1.0.7.15 and 1.0.7.22 from entry to jump: the pins | five: both PLL words, RAM banks (twice), a timeout | yes, the same |
| power, `tests/power/compare.py`, `bth.py` | the battery driver, charger, PMU; in the Bluetooth host the motion sensor | seven, in `max17335_battery_get_current_ma`, `_get_charging_current_ma`, `_set_charging_current_limit` | yes, the same: it had replaced them in these three since its first commit. By hand, from the datasheet and from the whole stock in Renode: 72 mA = 039A, 120 mA = 0600 |
| audio, `tests/audio/registers.py` | start and stop of the codec, DMA | none | yes, the same. Its pace check runs `analog_aud_freq_pll_config` and `syspll_pll_update`: 20C49BA6, as by hand |
| Bluetooth and the analog step, `tests/bt/registers.py`, `analog.py`; the whole list is in `bt.md` section 8 | BOOT2 1.0.7.15 and 1.0.7.22 from entry to jump | the same five | yes. **Changed: 2C49 = 1400, 2C6F = 20C4.** Trims, supply, clocks, NOR and PSRAM settings are the same |
| | the stock's start up to the radio: `hal_cmu_setup`, `pmu_rf_ana_init`, `pmu_open`, `psram_init`'s parts, `hal_cmu_mem_set_freq`, `hal_cmu_sys_set_freq`, `hal_norflash_set_boot_freq` | 0x101909AC, 0x10190A74 (PLL words), 0x10194ADE (USB PLL), 0x105B1732 (a time limit) | yes. Changed: the same two words, and 603D of the USB PLL, which we leave alone. The PLL words also by hand and from the whole stock in Renode |
| | `btdrv_start_bt`, power chips 1, 2, 4 to 7, all fuse sets | 0x105DA1A6 (a time stamp) | yes, the same |
| storage | none: its tests run our code against models in C, and the whole stock in Renode. Of the stock's functions it read, only `nand_elapsed_us`, `norflash_elapsed_us` and `littlefs_monitor_elapsed_us` (statistics) have one | - | not needed |
| whole images (`emulate.py`, `wayback.py`, the emulators of the areas) | Renode | right there | not needed |

What was **read** in a listing, not run, was looked through for functions with such a shift that our sources or documents name: besides those above `hal_sleep_proc`, `pmu_open`, `psramphy_dll_wait_lock`
(times only), `bes_oneshot_start` and `max17335_charge_feed_worker` (`power.md`), `hal_cmu_sys_ram_active_cfg` (its mask is an argument of the call, read there).
