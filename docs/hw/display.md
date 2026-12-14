# Display

Driver: `firmware-rewrite/bsp/display.c`, interface `display.h`. Tests: `firmware-rewrite/tests/display/`.
Reference: stock 1.0.4.12, `nuttx_ap.bin`. Addresses are those of its symbols.

- **PROVEN**: the stock code was read, or its register accesses were recorded while it ran.
- **LIKELY**: follows from something proven, not seen itself.
- **UNKNOWN**: nobody looked, or it needs the glasses.

"Recorded" below means the stock's function ran in the processor model and `harness.py` logged its accesses. The first run of our driver
on the real glasses is in [TRIAL-201-RESULT.md](../TRIAL-201-RESULT.md).

## 1. Parts

| Part | What | State |
|---|---|---|
| panel | IV654DSF, one per eye, 540 x 280 pixels, 16 grey levels (4 bits), frame memory in the panel | PROVEN |
| picture | 540 x 220 pixels, shown in panel rows 60..279 | PROVEN |
| bus | shared QSPI with a GPIO chip select per eye. Version 0 has two QSPI routes | PROVEN |
| controller | LCDC at 0x401c0000, interrupt line 27. Register layout as in Marvell's pxa168fb | PROVEN / layout LIKELY |
| pixel supply | MAX77713, I2C bus 1 or 2 by board version, address 0x70, enable pin 0x2b. 1850 mV | PROVEN |
| logic supplies | 1.8 V and 1.2 V, switched by pins | PROVEN |
| tearing signal | no pin or interrupt for it is set up in the paths that were run. The panel takes a frame at any time | PROVEN for these paths |
| temperature | the panel has a sensor (registers 0x14, 0x3a, 0x5a). Only a factory command (`display_get_temp_cmd_handler` 0x1073c0d8) and a shell command use it. No limit depends on it | PROVEN (all callers) |

Pin number = bank * 32 + bit. Banks: 0x40081000, 0x40089000, 0x4008a000.

| Signal | Pin | Level |
|---|---|---|
| pixel supply enable | 0x2b | high = on |
| 1.2 V | 0x2c | high = on |
| 1.8 V | 0x2d | high = on |
| reset left, right | 0x4c, 0x4d | high = running |
| chip select left, right | 0x30, 0x37 | low = selected. Right is 0x58 on board version 0 |
| QSPI clock, data 0..3 | 0x31..0x35 | pad function 2, drive 15. Version 0 uses 0x59..0x5d for the right eye |
| SPI read pins | 0x3c, 0x3f, 0x3e | pad function 2, only during a read |

## Board version

**PROVEN** in stock 1.0.4.12. Board startup calls `adc_service_init` at 0x10879574, between I2C registration (0x1087955c–0x10879568)
and display registration (0x1087958c). `adc_service_get_hardware_version` sign-extends the version byte at 0x1074d16e–0x1074d170.
`rayneo_init_dual_qspi_device` reads it at 0x10755412 and stores it at 0x1075541a. See [GPADC and BOARD_ID](input.md#gpadc-and-board_id).

| Version | MAX77713 at 0x70 | Registers 0x11/0x12 | Panel path |
|---|---|---|---|
| -1 (default) | bus 1 | skipped | shared QSPI, GPIO reads |
| 0 | bus 2 | skipped | dual QSPI safe state and routing, GPIO reads |
| 1–2 | bus 2 | configured | shared QSPI, GPIO reads |
| 3–4 | bus 2 | configured | shared QSPI, SPI-controller reads |

- `max77713_prepare_dev` compares with -1 at 0x10822d0a and selects bus 2 or 1 at 0x10822d14–0x10822d18. The address is stored
  at 0x10822d98–0x10822d9e. The signed `ble` at 0x10822ea6 skips the 0x11/0x12 accesses for versions at or below zero.
  Bus 1's table entry at 0x20101338 names controller 0x40007000 and pad function 0x106848. The descriptors at 0x20100e83
  select 0x2e/0x2f and the init at 0x106832–0x10683a sets IOMUX +0x48 bit 2. Our `io_i2c_byte()` uses the same
  bus 1 mutex as other clients, from address selection through STOP, error handling and release.
- `iv_lcdc_power_on` calls the additional safe state only at version 0 (0x1074fbde–0x1074fbe2 → 0x10754f54).
  The right CS moves to 0x58 at 0x10750f5a–0x10750f64, right GPIO reads use 0x59/0x5a/0x5b (0x1075140c–0x10751428,
  0x107572ce–0x107572fc), and QSPI0 mux descriptors at 0x182cf928 select 0x59–0x5d. LCDC +0x2a8 selects the right port
  with 0x4701 and the left port with 0x4702 (0x10755318–0x1075533a). Our version 0 setup uses both routes
  and sends commands and frames separately per eye.
- `iv_lcdc_power_on` calls `lcdc_spi_init` only above version 2 at 0x1074fbfa–0x1074fbfe.
  The ID read makes the same signed comparison at 0x10751a0c–0x10751a1c, with the GPIO command and read at
  0x10751234–0x10751254. The GPIO paths use the panel clock and data pins, and the SPI path uses controller 0x40009000.

**Second witnesses.** In the 1.0.7.22 AP, ADC init at 0x1092573a precedes display at 0x10925752.
MAX77713 bus selection is at 0x1088f5ea–0x1088f5f8, address 0x70 at 0x1088f678 and the skip at 0x1088f780–0x1088f786.
The panel tests version 0 at 0x106878da–0x106878de and version >2 at 0x106878f4–0x106878fa, with the ID dispatch
at 0x1068984c–0x1068985c. In recovery 1.0.7.22, 0x100a2690 initializes the ADC, 0x100a2694 reads the version and
0x100a26ae starts display. Bus selection is at 0x100b91c6–0x100b91d4, address 0x70 at 0x100b9254 and the skip
at 0x100b9360–0x100b9366. Its panel tests are at 0x100b7636–0x100b763a and 0x100b7650–0x100b7656, with ID dispatch
at 0x100b87dc–0x100b87ec. Recovery's pre-init at 0x100a25ee returns zero. The working recovery on the owner's glasses
therefore establishes that the AP's three extra GPIO assertions are unnecessary for the recovery display path.

**Trial 201.** The hardwired bus 2 and the unconditional 0x11/0x12 sequence were differences from stock for version -1.
**LIKELY** the MAX77713 belongs on bus 1 on these glasses, given bus 2 trouble and a GPIO-only ID. **UNKNOWN** the measured
version, the MAX77713 acknowledgment on bus 1 on these glasses, and which 201 transfer or read-back failed.
The startup line reports the actual read path and the bus that acknowledged 0x0c. If the selected bus never answers that read
through the usual retries and EN cycle, the driver makes one split read of 0x0c on the other bus and logs `(fallback)`.
Each attempt qualifies its bus with the read before writing any MAX77713 register.

## 2. Panel registers

Write: QSPI command 0x18 with `[register, value]`. Read: 0x19 `[register]` through the board version's read path.
Row window: command 0x02 with `00 2A 00 first(2) last(2)`, high byte first. PROVEN.

| Register | Meaning | Values we write |
|---|---|---|
| 0x34 | ID, 0x87 | read only |
| 0x36 | mirror, left eye | 1, left eye only |
| 0x17 | mirror, right eye | 2, right eye only |
| 0x0b | bits 0..2 = pixel format, 4 = 4 bits; bit 3 = mode, 0 | low half 4, high half as read |
| 0x35 | column offset << 2 | 0x00..0x40 |
| 0x18 | row offset / 2 | 0..8 |
| 0x3d | 0x31 = **"restrict pixel current"**, the only limit the stock sets (`iv_lcdc_restrict_pixel_current` 0x10751e94 and the same for the right eye 0x10751ebc). What it limits inside the panel is UNKNOWN | 0x31, nothing else is allowed |
| 0x3e | pixel current = brightness | 0..255 |
| 0x30 | luminance | never: the stock does not write it on board versions above 0 |

`panel_set()` is the only function that writes panel registers. It refuses any other register and any value outside this table.

## 3. Switching on

`rayneo_lcdc_panel_init` 0x10754b9c, `iv_lcdc_power_on` 0x1074fbac, `iv_lcdc_init_reg` 0x1074ffa0. Order and pauses PROVEN (recorded).

| Step | Stock | Ours |
|---|---|---|
| 1 | pads safe: chip selects up, QSPI pads down, all inputs; 100 ms | same, after pixel supply enable = low |
| 2 | supplies and resets low, chip selects high; 1 ms | same |
| 3 | resets high, 1 ms; 1.8 V, 1 ms; 1.2 V, 1 ms | same |
| 4 | resets low, 5 ms; high, 5 ms | same |
| 5 | Set up the SPI controller for version >2, wait 160 ms, read the ID from the left eye | same |
| 6 | display clocks and LCDC; 100 ms | same |
| 7 | 36=01 left; 17=02 right; 0b=x4; 35; 18; **3d=31**; 3e; 1 ms | same |
| 8 | read back 36, 17, 0b, 35, 18 | same, format and offsets from both eyes. Also 3d, only for the log: whether it can be read is UNKNOWN |
| 9 | 3d=31 again | same |
| 10 | pixel supply (section 4), then 2 ms | same after the ID, mirror and format checks pass |
| 11 | layer, interrupt, first frame: 280 black rows | same, with a row window before it |

Later starts (`iv_panel_screen_on` 0x10750b30) are the same without steps 1, 2, 6 and the layer.

**Switching off** (0x1074fa14): pixel supply enable low, 1 ms, 1.8 V off, 1 ms, 1.2 V off, 1 ms, resets low, chip selects low, clocks off.
Ours is access for access the same.

**When the setup fails.** PROVEN (code). At the first start `iv_lcdc_init` 0x10750cb8 does not enable the pixel supply if step 7 or 8 failed. At every later
start `iv_panel_screen_on` 0x10750b30 ignores the result and enables it anyway. Ours refuses in both cases.

## 4. Pixel supply

MAX77713, function at 0x10822e10. Register reads have a STOP between the register number and the data. PROVEN (code).

1. Open the bus. Enable pin low, then high, 10 ms.
2. Read 0x0c. For version >0 read 0x11 and 0x12 too.
3. For version >0 set 0x11 = (old & ~0x1f) | 0x11 and 0x12 = old | 0x10, with read-backs.
4. Read 0x10, write 0x25 = 1850 mV, read back.
5. 0x0c = old | 1: the converter starts. Read back.

Each access gets three tries, 5 ms apart (0x10822c02–0x10822c26 and 0x10822cc8–0x10822ce8). At 0x10823012–0x10823020 the stock drives enable
low for 10 ms and starts again. It leaves the pin where it is after the second failure (0x1082327e). Ours drives it low.

### After the first trial (201)

**Cause UNKNOWN.** The three starts had ID 0x87 by GPIO and current limits 0x31 in both eyes. All three passed our panel setup, then reported
`-5` from pixel setup. The earlier SC8315 read at 0x75 on bus 2 also gave `-5`, which `io_i2c_read` returned only for TX abort.
A bus 2 transfer failure at the MAX77713 is LIKELY. The old pixel code used `-5` for bus errors and failed value checks, so the log
cannot tell which MAX77713 access or check failed.

**Bus setup PROVEN.** The stock registers bus 2 during board startup at 0x10879566–0x10879568, through 0x108c5c1a to
`bes_i2cbus_initialize` 0x108c5a30. The first open selects 400000 at 0x108c5a9c and calls `bes_hal_i2c_open` at 0x108c5b1c.
The latter passes mode/flags 0x0701 at 0x1057c992 and calls `hal_i2c_open` 0x1090ec. Later opens take the existing bus reference
(0x108c5a68–0x108c5a74). The stock calls display registration at 0x1087958c, which calls panel init at 0x10756e62. Its SC8315 call comes
later at 0x108795c6. Image 201 set up bus 2 on its SC8315 read before `display_power`.

| Part | Stock instructions and values | Our driver |
|---|---|---|
| Pads | `hal_i2c_open` at 0x1091b2–0x1091bc calls the entry for bus 2 in the table at 0x20101344. Its function 0x106858 goes to 0x10684c. The two descriptors at 0x20100e7b select pins 0x1e/0x1f, logical functions 0x7f/0x80, pull-up 1. The tables at 0x20100fa6 and 0x20101132 give mux value 4 (0x106292–0x106320). The pad writes at 0x1062d0–0x1062ec set 0x40086010 bits 24..31 to 0x44. At 0x1063b0 and 0x1063a0–0x1063aa the pulls use 0x40086064 / 0x4008606c bits 30–31. | Same pinmux and pulls. The voltage-domain call at 0x106434 returns without a write for these pads (0x10634c–0x106360). |
| Clocks and resets | The same bus entry gives controller 0x40075000 and clock IDs 0x5b/0x34. Calls at 0x1091c8–0x1091de write the clock gates at CMU +0x10 and +0x08 (0x104e14, 0x104e00) and release reset at +0x48 and +0x40 (0x1050d0, 0x1050be), with bit 30 for 0x5b and bit 21 for 0x34. Each gate write branches to the load from 0x40000000 at 0x104de0 and `DSB SY` at 0x104de2. Each reset write reaches the same load at 0x105156 and `DSB SY` at 0x105158. | Same writes, readback and barrier after each bus 2 write. |
| Speed | `hal_i2c_setup` 0x1088b8 uses 24 MHz (literal at 0x108b3c). 0x108940 calls 0x10395a with 0, clearing CMU +0x74 mask 0x02000038. The calculation at 0x1089de–0x108a54 and 0x1080ec gives HCNT 0x14, LCNT 0x1f, spike length 1 and hold 0x0f. At 0x108a36–0x108a40, stock clears CON bits 2:1 and sets `0x04`. | Same divider, timing and field replacement on bus 2. Renode kept the old speed on the initial CON zero write, so setting only bit 2 produced CON `0x67` before this change. The SC8315 descriptor says 200 kHz (0x108d9c22). `bes_i2c_transfer` 0x108c595e–0x108c59e2 uses address, flags, buffer and length. The controller runs at 400 kHz. |
| Address and STOP | `max77713_prepare_dev` 0x10822cfc selects bus 2 unless the board version is -1 (bus 1). It puts 0x70 and 100000 in the device at 0x10822d98–0x10822da6. The adapter leaves the configured 400 kHz in effect. The address goes unshifted into TAR at 0x1083ce, with 10-bit mode cleared at 0x1083dc–0x1083e6. The read builds two 1-byte messages at 0x10822c56–0x10822c7c, flags 0 and 1. The adapter passes STOP and RESTART for each message at 0x108c595e–0x108c5974 and 0x108c59aa–0x108c59e2. | Same 7-bit address and STOP between messages with `IO_SPLIT`. Writes send the register and value in one message. |
| Controller recovery | `hal_i2c_mst_write` 0x109454–0x10946e and `hal_i2c_mst_read` 0x1095fc–0x109616 wait for empty TX and inactive bus before changing TAR. 0x1094b2, 0x10953c, 0x1096fc and 0x10972a use a one-second limit. The error helper reads RAW at 0x108818, tests mask 0x4b at 0x10881c, reads TX_ABRT_SOURCE at 0x108822, and reads CLR_TX_ABRT at 0x108826. The shift by 22 at 0x108828 tests abort bit 9 (START byte while RESTART is disabled). If set, 0x10882c–0x108844 sets CON bit 5 and clears TAR bits 11 and 10, then 0x108844 reads CLR_TX_ABRT again. 0x108852 reads CLR_INTR. | Same wait, bit test and recovery sequence on bus 2. RAW flags RX_UNDER, RX_OVER and TX_OVER give `-EPIPE`, `-EOVERFLOW` and `-ENOBUFS` respectively. TX_ABRT alone gives `-EIO`. The raw mask retains every asserted flag. |

**Pixel sequence PROVEN.** `iv_lcdc_power_on` 0x1074fbac tries the panel logic and ID sequence up to five times at 0x1074fbce–0x1074fc2c.
The pin setup, logic power and ID check are called at 0x1074fbf0, 0x1074fbf4 and 0x1074fc08, with 100 ms before pin setup and 160 ms before the ID.
`iv_lcdc_init` branches on panel setup at 0x10750cda–0x10750cdc and calls `iv_panel_vom_en` at 0x10750cf8. The latter calls the MAX77713 at
0x1074fb94, then waits 2 ms at 0x1074fb9a–0x1074fb9c. `iv_panel_screen_on` at 0x10750b90–0x10750b98 ignores the return from panel setup.
Our driver uses the board version's read path, checks the panel on every start and keeps its setup gate before applying pixel power.

| Read-back | Stock branch in `max77713_driver_init` | Our driver |
|---|---|---|
| 0x11 | Writes `(old & ~0x1f) \| 0x11` at 0x10822f60–0x10822f84. Checks bits 1:0 equal 1 at 0x10822fb8–0x10822fdc, then bits 4:2 equal 4 at 0x10823022–0x10823048. | Same checks. Other differences go in the log. |
| 0x12 | Writes `old \| 0x10` at 0x10823064–0x1082307e and checks bit 4 at 0x108230b4–0x108230da. | Same check. Other differences go in the log. |
| 0x10 | The old value is read at 0x1082317a. Writes 0x25 from 1850 mV at 0x108231a0–0x108231b2. The branch at 0x108231fc checks only the transfer result. | Writes only 0x25. Logs any difference and refuses a higher reading because it could overdrive the panels. |
| 0x0c | Reads first at 0x10822e7e and uses that byte OR 1 at 0x10823206–0x10823212. The branch at 0x10823246 checks only the transfer result. | Same. A changed byte goes in the log and the final line gives the four raw read-backs. |

At 0x10822ea0–0x10822ea6 the stock skips 0x11 and 0x12 for board versions at or below 0. Our driver follows the same branch.

**Startup-order difference PROVEN.** LLVM shows the following path in 1.0.4.12:

1. At 0x108794f6, board startup calls crown init 0x108dc700. The call at 0x108dc71a reaches 0x112f10 through veneer 0x10941570 to set and enable VSENSOR.
2. At 0x10879538 it calls 0x1087901c. The literal at 0x10879054 is 0x1481a. The three `bes_configgpio` calls at 0x10879024, 0x10879034 and 0x10879044 configure pulled-up outputs 0x1a, 0x1b and 0x0d, each followed by a high write at 0x1087902e, 0x1087903e and 0x1087904c. At 0x1087953c–0x10879540 the board waits 2000 µs, then registers bus 2 at 0x10879566–0x10879568.
3. The display path at 0x1087958c reaches 0x10750cf8 and 0x1074fb94. MAX77713 raises GPIO 0x2b at 0x10822ddc–0x10822de4, sleeps 10 ms at 0x10822e72–0x10822e74, then reads register 0x0c at 0x10822e78–0x10822e7e.
4. The SC8315 init call at 0x108795c6 reads register 2 at 0x108d9c2c via 0x108d9b58, sends `02 0c` at 0x108d9c3a–0x108d9c7a and rereads through 0x108d9ca0.

`rayneo_main` runs `input_init()` for VSENSOR and the input devices, raises and settles the pins and sets up bus 2 in `io_i2c2_start()`, reads BOARD_ID, starts the display when built, and calls `input_probe_boost()` for the read-only SC8315 probe. In 201 the SC8315 read came first, the MAX77713 came second and `power_init()` raised the pins later. The two later display starts still failed with the pins already driven high. The function of the pins and their physical voltage are UNKNOWN.

The first failed transfer in a boot adds one `i2c2:` line to the device's short error line. `st`, `raw` and `abrt` are read before clearing, with `con`, `tar`, `en` and `ens` (ENABLE_STATUS at +0x9c). `clk` and `rst` give the bits for clock IDs 0x5b then 0x34. The stock status helpers load CMU +0x14/+0x0c (0x104f56/0x104f46) and +0x44/+0x3c (0x105246/0x105236). `mux` packs the 0x1e function in the low nibble and 0x1f in the high nibble. `pu` and `pd` pack the respective pulls in the same pin order, least significant bit first. `gpio` gives sampled levels in order 0x1e, 0x1f, 0x1a, 0x1b, 0x0d, 0x2b via each bank's +0x50 input register (stock read at 0x105b966c). Later transfer failures emit only the short device line.

**Second witness.** In the 1.0.7.22 AP, the crown init call at 0x109256b4 precedes the GPIO setup call at 0x109256f6 (target 0x109251c4) and the 2000 µs wait at 0x109256fa–0x109256fe. Bus registration reaches 0x10975838 from 0x1092572c–0x1092572e and 0x10975a22. Display init is called at 0x10925752, before SC8315 init at 0x1092578c, whose first register read is at 0x1098ce20.
Bus 2's entry 0x20101344 points to the same controller, clock IDs and pad descriptors via 0x106990. The HAL open, setup, write and read at
0x109254, 0x108a20, 0x109568 and 0x109718 have the same settings and transfer steps. CON speed replacement is at 0x108b9e–0x108ba8. The MAX77713 init at 0x1088f6f0 has the same field checks
(0x1088f8ba, 0x1088f926, 0x1088f9b8), delays and return tests (0x1088fadc, 0x1088fb26). The cold panel ID path starts at 0x106878a8.
Cold init at 0x10688a80 checks setup before the supply (0x10688a9e–0x10688ac0), and the later start at 0x106889a0 calls it anyway (0x10688a00–0x10688a04).

## 5. Clocks, power domain, LCDC

All writes PROVEN (recorded); the meaning of single bits is LIKELY. CMU = 0x40000000.

- **Shared SYSPLL** (PLL 1): LCDC takes pixel user 6 and QSPI command user 13. PSRAM holds user 11. Stock disables a departing selector and drops its user (pixel 0x104bd8 / 0x104ce0, QSPI 0x104bf6 / 0x104cfe). SYSPLL stays powered while any holder remains. R8 takes the same display users through `sysfreq.c` and retains them across display clock gating.
- **Power domain** 0x400850bc (key 0xcafe in the upper half): the stock steps only the bits that are set, with 1 ms pauses. LIKELY the
  domain is off after a reset of the chip.
- **Clock selection** CMU +0x100 / +0x104 (set / clear): pixel clock = PLL / 17, bus 48 MHz for frames, slower for commands.
- **Gates** CMU +0x000, +0x038, +0x160, +0x178, +0x18c on; their partners +0x004, +0x034, +0x164, +0x17c, +0x188 off. On before every
  frame, off in the frame interrupt, as in the stock.
- **LCDC setup**: the two tables in `lcdc_setup()` and `lcdc_layer()`, in the stock's order. At the end 95 registers hold the same values
  as with the stock, from four different starting contents.

**System frequency.** Around each transfer the stock asks for frequency level 15 (`hal_sysfreq_req` 0x114744, user 11). PROVEN.
Levels 12–15 share the crystal-family selector and differ in the system divider (0x104120 / 0x104228). Levels 13–15 also assert digital rail demand 0x08 (0x113ab0 / 0x113d34). The frame vote protects LCDC bus feeding. Delivered rates and frame margins remain **UNKNOWN**.
Ours does not ask for anything: the frequency that BOOT2 left applies. **Open for the power area:** it must not go below that level while
`display_wait()` says a frame is running. A starved LCDC sets error bits in +0x1c4; `display_status().errors` counts them.

## 6. Frame

- **Format**: 4 bits per pixel, two pixels per byte, the left one in the high half. 270 bytes of picture per row.
- **Scan buffer**: 302 bytes per row, 280 rows, two of them in `display.c`. The 32 extra bytes are the room for the parallax (section 7).
  The LCDC counts a row as 90 words of 24 bits. PROVEN.
- **Address**: LCDC +0x0c0 = address + 0x01000000 (the bus alias of the SRAM, 0x211xxxxx). PROVEN for the SRAM the stock uses.
- **Where it may live**: AP RAM 0x20100000..0x202fffff. The stock treats it as not cached. `display.c` still cleans the cache over the rows it
  sends, so it stays right if the memory map changes. PSRAM as a scan source is UNKNOWN and not used.
- **Start**: window command, then +0x224 = 1 with the eyes selected.
- **End**: interrupt line 27 (NuttX 43). Status +0x1c4 bit 20 together with any bit of 0xcc004c00. Cleared by writing the status without
  the bits. Chip selects high, clocks off.
- **Time**: about 4 ms for 220 rows, LIKELY (48 MHz, 4 lines). Not measured.
- **No torn frame**: `display_present()` copies the rows into the buffer that is not on its way, waits for the frame before, then sends.
  The caller may draw at once. The panel itself has no signal that says when it refreshes (section 1), in the stock either.
- **A frame that does not end in 200 ms** (the stock waits 1000 ms) is a fault: everything off. `display_check()` starts again, at most three times.

## 7. Where the picture sits

Factory data: 0x30ff2000, 0x2000 bytes, valid when the word at +0x1ffc is 0x0135011b. Only read. PROVEN.

| Field | Content | Use |
|---|---|---|
| +0x325, 127 bytes | `Y,L,R,distance` three times (near, middle, far), version | horizontal shift of each eye, -16..16 pixels. Middle is the default |
| +0x101, 31 bytes | older `L,R` | used when the one above is not valid |
| +0x265, 31 bytes | `L,R` | row offset, 0..16, even |
| +0x2a5, 127 bytes | `Y,`, 6 numbers left, 6 right, `L` or `R`, maximum | brightness of the two eyes |

- A shift is split: the panel's column register does multiples of 4 up to 8, the start address in the buffer does the rest in steps of two
  pixels (`rayneo_display_split_depth_shift` 0x1075580c). PROVEN.
- If the two eyes need different start addresses, the frame goes out twice: left, 100 us, right.
- Mirror: the eyes are mirrored by registers 0x36 and 0x17. There is no rotation.
- **280 rows against 220**: the picture starts at row 60 by default. `display_set_row(0..60)` moves it, for a wearer who sits high or low.
- The strings in the owner's glasses are UNKNOWN. Every string that is not valid gives the stock's normal position.

## 8. Brightness

- Register 0x3e, 1..255 in each eye, with a table per eye so that both look the same: `iv_lcdc_set_lum_calibration` 0x107522ac.
- 17 steps to level: 2, 3, 4, 5, 9, 13, 19, 27, 36, 46, 61, 77, 96, 127, 157, 192, 255 (table 0x182cf9bd).
- The table needs powers with a real exponent. `display.c` has its own `power_of()` (worst error 4e-15 over 1.9 million values against the Mac's libm):
  NuttX's logarithm approaches its result in steps of 1, hundreds of rounds for each of some hundred calls, and only on glasses that have a calibration.
- Changes go through a ramp of 33 levels, one every 16 ms (`rayneo_fb_update_disp_config` 0x10756b68).
- The automatic brightness is in `docs/hw/input.md`.
- **Limits of the stock**: level 255 is allowed for any time. No code that lowers it by temperature, time or lifetime was found. PROVEN for the
  paths read; a limit inside the panel is UNKNOWN.

## 9. Check for a panel that lost its setup

`rayneo_fb_check_panel` 0x10757074: after one second without a frame the stock reads 0x36 and 0x17. If they are wrong twice, 33 ms apart, it
switches off, waits 20 ms, switches on and clears. `display_check()` does the same; the input thread calls it once a second.

## 10. Comparison with the stock

`python3 tests/display/run.py` (needs the stock image). The register comparisons use a version 3 board and run from four starting contents.
The board tests exercise -1 and 0–4 through the GPADC, check the stock table at its edges, and run the bus/ID conditions of trial 201
with a simulated version -1 board. They also exercise one alternate-bus probe in each direction.

| Job | Result |
|---|---|
| switch off, frame of 20 rows, frame with a different shift per eye, brightness, check | the accesses that reach panel, supplies and pins are identical |
| first start | 26 supply steps in the same order, no pause shorter; every other difference is in the list below |
| second start | as the first start |
| end state | 95 registers compared from four starting contents. 5 to 7 differ, all explained: the row window of our first frame, and a GPIO latch behind a pad that belongs to the LCDC |
| factory strings, 1019 for the columns and 10 for the rows | no difference |
| luminance tables, 400 random calibrations (60 in the normal run) | no difference |

**Differences that stay, and why**

| Ours | Why |
|---|---|
| pixel supply enable goes low before anything else | it must be off whatever state the last program left |
| ID read at every start; format and offsets read from both eyes | the gate in front of the pixel supply |
| 0x0b written once, read by SPI | the stock writes it in two halves and reads it by GPIO before each; the result is the same |
| 0x3e written to both eyes at once when the value is equal | one command instead of two |
| row window also before the first frame | after a restart the panel may still hold another window |
| column offsets written directly | the stock writes 8 first and the middle distance a moment later |
| brightness written by the thread | the stock writes it in the frame interrupt. Ours waits for the frame first |
| 200 ms frame timeout | 1000 ms would freeze the UI for a second |
| frame-scoped level 0x0f vote omitted | The stock raises its system divider and digital rail demand for LCDC bus service. R8 shares SYSPLL ownership through the pixel and QSPI users. See §5 |
| pads and SPI controller are not written again at each start | they keep their values |

**The same from a whole boot.** `emulator_compare.py` records a boot of the stock 1.0.4.12 and of our image in the emulator and compares the two logs:

- **LCDC**: at the start of the first frame, 36 registers, no difference (the address of the buffer is left out).
- **Supplies and resets**: 15 pin writes each, the same order. Two differences: the stock sets the left reset low once more, early in its board
  setup; ours sets the pixel supply low before anything else, the stock only in step 1 of section 4.
- **Panel bytes**: the same commands apart from the list above.
- **Pixel supply**: 12 accesses each, no difference.
- **Crown and light sensor**: the same traffic, apart from a second reading of the crown's ID by the stock.

One answer is added for the stock: it reads the format register by pins (`0b`), the emulator does not answer that, and the stock would give up before the
pixel supply. The script returns the value the stock has just written. Run of 2026-12-08, 15:21 (Mac clock), with the drivers of the trial image built from 4eab48a.

`compare.py` runs the stock's functions with their arguments, not a whole boot. Delays are compared as the sum of the calls.

## 11. Where the models are looser than the glasses

**The emulator** (`BesDisplay.cs` and the models around it)

| The emulator | The stock does |
|---|---|
| shows a frame with every supply off and the panels in reset | section 3 |
| has no MAX77713 on I2C bus 2. `emulator_ui.py` adds plain registers that accept anything | section 4 |
| ignores SYSPLL lock behavior, the gates, the power domain and the clock selection | section 5; the domain register reads 0 = already on, so our steps for it never run there |
| ignores pads and drive strength | section 1 |
| shows the picture for +0x224 bit 0 with any layer setup | the layer table of `lcdc_layer()` |
| ends a frame at once, a command too | about 4 ms; our timeouts and the two buffers are not exercised |
| has one set of panel registers for both eyes, answers without a chip select | one set per eye |
| does not answer a read by pins: ff | stock uses GPIO reads for versions -1 through 2. The 4eab48a emulator comparison used SPI for our driver |
| always answers 0x87 as ID | the gate in front of the pixel supply is only tested by `test_faults.py` |
| no error bits | +0x1c4 bits 0x2201a200 |

**The harness** (`harness.py`) has a set of registers per eye, checks chip select, reset and both logic supplies before the panel answers, and lets a
test stop a frame. It does not model: the time a supply needs to rise, the temperature, whether the PLL locks, real bus timing.

## 12. What could damage the panel

| Danger | What prevents it |
|---|---|
| pixel supply on while the panel is not set up or not powered | enable is the last step. It needs the ID, and mirror and format read back from both eyes |
| too much voltage | one constant, 1850 mV. A read-back above that prevents starting the converter |
| wrong order when switching off | one function `supplies_off()`, used by every path: power off, fault, emergency |
| wrong register or value | `panel_set()` refuses everything outside section 2 |
| a picture that stands still after a crash | every end that still runs our code calls `display_emergency_off()` before the reset: `boot_quiet()` in `boot.c` |
| pixel supply still on after a reset without our code | below: three register writes in our first instructions (`entry.S`, step 3) |
| too much current | register 0x3d = 0x31 before the pixel supply comes on and again at the end of the setup, in both eyes, as in the stock. 0x3e stays on the stock's scale, 0..255. The log shows what 0x3d reads (`limit 31/31`) |
| too much light for too long | the stock has no limit by time or temperature, ours neither |
| endless restarts | three tries per start, three restarts by `display_check()`, then it stays off until `display_power(true)` |

### After a bare chip reset

Second expiry of the watchdog, or the PMU's key hold: nobody has called `display_emergency_off()`.

**What holds the supplies**

| What | Where it sits | After a reset |
|---|---|---|
| 1.8 V, 1.2 V, enable of the pixel supply | three GPIO pins (0x2d, 0x2c, 0x2b). No PMU bit and no PMU type is involved. PROVEN (code) | depends on the GPIO latches (0x40089000) and the pads (0x40086018) |
| converter running, 1850 mV | registers 0x0c and 0x10 of the MAX77713 | a chip reset does not reach them. They do nothing while the enable pin is low: that pin alone is how the stock switches off (`max77713_disbale` 0x10822df4). PROVEN (code) |

**Does the reset clear latches and pads? UNKNOWN.** They sit in the always-on part. LIKELY that part keeps its power over a commanded reset: the boot mode word
0x40080038 in it carries the request for the recovery over the reset (PROVEN, code), and installations on the real glasses went that way. Whether the reset line
clears the pin registers beside it is in no code. The same word has a flag for a watchdog reset (`pmu_boot_cause_init` 0x10190774), so LIKELY the same holds
for it. The key hold is a reset by the PMU; LIKELY the whole chip starts anew and the pins are cleared.

**What BOOT2 does. PROVEN for 1.0.7.22 and 1.0.7.15** (`boot2_pins.py` runs both from their entry to the jump to the AP): no write to any GPIO bank, to I2C bus 2 or
to the LCDC. It gives a pull-down to every pad whose function is 15, "not in use", and leaves the others alone. So at our first instruction:

| The reset | pixel supply pin |
|---|---|
| keeps latches and pads | **driven high: the supply is on** |
| clears the pads | pulled low since BOOT2's first steps |
| clears only the latches | not driven, no pull. Whether the board pulls it is UNKNOWN |

UNKNOWN: ROM and first loader, which come before. Nobody has them.

**How long, if it stays on.** ROM and first loader (UNKNOWN), then BOOT2 (its waits add up to about 0.3 s in the model, without the time of the flash), then
our first instructions. Before that the watchdog's two periods of 8 s, if its first expiry did not get through.

**The stock has the same exposure, for longer. PROVEN (code)**

- In a crash it never switches the panel off. `_assert` 0x108b4fc0 goes to `board_reset` 0x108c56e4, which waits three times 1 s for the other processors and then
  resets. Nothing is registered for a panic; the two reboot notifiers are those of the battery gauge and the file system.
- A hang lasts up to 120 s until its watchdog resets.
- Its restart (`system_reset` 0x105c1d50) and its way into the recovery (`sys_otaMode_enter` 0x105c1ddc) do not switch the panel off either. Whether the
  program that asks for them does so before was not looked at.
- Then come the same reset and the same BOOT2. At its next start it sets 1.8 V and 1.2 V low *before* the pixel supply. If the pins survive a reset, the
  stock itself runs the order that must not be. Ours never does: pixels first, always.

So whatever the pins do, a stock crash with the picture on is at least as hard on the panel. That these two panels have been through one is LIKELY, not known.

**What our entry does about it.** `display_pixel_off` in `display.h`, an assembler macro for `entry.S`:

```
0x4008900c = 0x800        latch low
0x40089004 = 0x800        output
0x40086018 &= ~0xf000     pad = GPIO
```

- Two processor registers, no stack, no clock, no PMU. BOOT2 sets the clocks of the always-on part exactly as the stock's own start does, and the stock
  then uses these blocks without enabling anything.
- The order matters: with the pad first, a kept latch would drive the pin high for a moment.
- The stock takes a hardware semaphore for the pads, because the Bluetooth processor changes some too. BOOT2 has not started it at this point
  (`BOOT-AND-ROLLBACK.md`, 1.2).
- 1.8 V and 1.2 V may stay on: panel powered, pixels off is the state of every start before section 4. `display_power()` switches them.
- Tested behind both BOOT2 versions, in all four combinations of kept and cleared: driven low after three writes, never high on the way, no other pin changed.
  Two wrong versions of the macro (no latch; pad first) fail the test. **Not run on the glasses.**

**How to find out.** `entry.S` keeps 0x40089000, 0x40089004 (bit 11 each) and 0x40086018 (bits 12 to 15) at `BOOT_PINS` before the macro. The first restart with a
picture on says what a commanded reset keeps.

## 13. Open

- The bus 2 error and the MAX77713 read-backs on the next trial. 201 read `limit 31/31` on each start.
- Board version, factory strings and the state of the power domain after BOOT2 on the owner's glasses.
- System frequency during a transfer (section 5).
- What a reset leaves of the pins of the supplies (section 12): the three words that `entry.S` keeps, from the first restarts.
