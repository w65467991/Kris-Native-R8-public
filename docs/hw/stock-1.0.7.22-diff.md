# Stock 1.0.7.22 (and 1.0.7.15) against 1.0.4.12: the functions we took facts from

Question: did the newer stock change any hardware fact we copied from 1.0.4.12? Read only: disassembly with LLVM 21
(thumbv8.1m.main, cortex-m55), no emulator, nothing on the glasses. Date 2026-12-09.

**PROVEN** = read in both images. **LIKELY** = one step of reasoning away (for example: same constants, body not read line by line).
**UNKNOWN** = not compared. Addresses: 1.0.4.12 from its symbols; 1.0.7.22 found without symbols (see Method). "7.15" = what the
same matcher says for `reference-1.0.7.15/nuttx_ap.bin`.

## Read this first: what touches PSRAM start, supplies or charging

1. **PSRAM start, supply levels, trims, PLLs, clocks: nothing changed.** `pmu_boot_init`, `hal_cmu_setup`, `pmu_rf_ana_init` (with
   `pmu_config_dcdc`, `syspll_*`, `bbpll_pll_update`), `pmu_psram_freq_config`, `pmu_open` (vana 1250 mV, VUSB 0x1b0 + c in steps of 10,
   vcore, LDOs), `pmu_dcdc_ana_set_volt`, `pmu_module_set_volt` / `_ramp_volt`, `hal_psram_init`, `psram_init` 0x10B0C4, `psram_open`,
   `psram_xopi_calib` 0x10B3D4, the DLL range functions, `psramphy_dll_wait_lock`, `find_the_largest_window_of_2d_array`,
   `psram_check_wr_valid`: identical instructions and constants (PROVEN). `pmu_open` differs only in five assert line numbers.
   The SYSPLL number at 0x10191268 is the same 8 bytes. PSRAM sleep and wake (`hal_psram_sleep`, `hal_psram_wakeup` incl.
   0x10AE7C..0x10AEA6, `hal_psram_mc_set_cmd_nop` 0x10A45C, `psram_wakeup_init`) are identical too.
2. **New step before `hal_psram_init`: NOR address remap switched off (PROVEN, also in 7.15).** `BootInit` 0x1019069C now calls a new
   function (7.22 0x113890) between `boot_init_sram_sections` and `hal_psram_init`: interrupts off; if bit 1 of 0x401900B0 (NOR
   controller 0; LIKELY the address remap that `RECOVERY-RUNS.md` section 6 describes for the other recovery slot) is set, invalidate I- and D-cache lines over 0x10040000..0x100E0000
   in 32-byte steps, clear the bit, check it is clear. Our `boot.c` does not look at this bit. It matters only if BOOT2 or the
   recovery ever hands over to the AP with the remap on; then reads in 0x10040000..0x100E0000 would come from the other slot.
   Touches `boot.c` (start state) and `docs/BOOT-AND-ROLLBACK.md`. Looks like a fix (guard).
3. **Charging: values unchanged, write protection made safer (PROVEN, also in 7.15).** Every value we copied is the same: feeding
   0x00 = 0xFFDF, manual mode 0x0B bit 15, 0x28 / 0x2A formulas, 4530 mV / 72 mA and 4300 mV / 120 mA with the 45..60 C step,
   ship mode 0x0B |= 0x80, low battery 2850 mV, shutdown at 55 / -15 C, I2C frames. Changed:
   - `max17335_unlock_wp` / `_lock_wp` are one function now (7.22 0x10675670): 0x61 = (old & ~0xF9) | 0 or 0xF9, written twice,
     **read back and compared under 0xF9, up to three attempts**, a "WP recovered" log. The old unlock was old & 0xFF00 (it also
     cleared bits 1 and 2) and nothing was read back.
   - every read-modify-write of a gauge now holds a per-gauge mutex; `max17335_write_reg` asserts that it is held.
   Our `charge.c` writes the constants 0x0000 / 0x00F9 to 0x61 and does not read them back. Bits 1 and 2 of 0x61 are cleared by our
   unlock as by the old stock. A fix in the stock's sense (verification, serialisation); no value to change in `charge.c`.
4. **Switching off: two more steps (PROVEN, also in 7.15).** In `pmu_sys_ctrl` 0x112188 (7.22 0x112C90), switch-off branch only,
   after 0x05 |= 0x100 and 0x44 &= ~0x80 and before the hundred writes of 0x4f |= 1: for PMU types 4..7 the crown sensor's supply
   "vsensor" (module 13) off, 1 ms, PMU 0x08 |= 0x100, 0x22 slow ticks (the same as `vsensor(false)` in `input.c`); then pins 4 and 5
   (I2C bus 0, the gauges' bus) as GPIO output low. `power.c` `power_pmu_off()` copies part D of 1.0.4.12 and does neither.
   `power.md` section 9 already noted the first of these in the 1.0.7.22 recovery image. LIKELY a fix for current or back-powering
   in the off state.

## Segments and data in RAM (check of 2026-12-09, after a report that the RAM segments were 0x500 too low)

**Result: no "same" in this file changes; none for PSRAM, supplies, trims, charging or the NOR table.** The RAM segments used here were
right. Taken from each image's own copy tables (triples at file offset 0x408 and 0x414, the literal pool of the second copy routine
at about 0x5A0, and `boot_init_psram_sections` 0x101905C8 for PSRAM):

| image | ITCM | ITCM 2 | ITCM 3 | RAM .data 1 | RAM .data 2 | 0x23C00000 | PSRAM 0x18000000 |
|---|---|---|---|---|---|---|---|
| 1.0.4.12 | ..0x115300 @0x6B94 | 0x115300..0x1303E0 @0x1FF84 | ..0x130640 @0x3D5D0 | 0x20100500..0x201045F0 @0x1BE94 | 0x20107980..0x20109EEC @0x3B064 | ..0x23C00330 @0x906DCC | ..0x18379000 @0x3D838 |
| 1.0.7.15 | ..0x1155A0 @0x6BF0 | 0x1155A0..0x1338A0 @0x202AC | ..0x133B00 @0x40BB8 | 0x20100500..0x2010461C @0x1C190 | 0x201079C0..0x20109FCC @0x3E5AC | ..0x23C00330 @0x8C419C | ..0x182945A0 @0x40E20 |
| 1.0.7.22 | ..0x1155A0 @0x6BF0 | 0x1155A0..0x1338A0 @0x202AC | ..0x133B00 @0x40BB8 | 0x20100500..0x2010461C @0x1C190 | 0x201079E0..0x20109FEC @0x3E5AC | ..0x23C00330 @0x8D4278 | ..0x182A0860 @0x40E20 |

`strix-1.0.7.22/work/ap-symbols.json` has exactly these values; it stores them in decimal (537920768 = 0x20100500,
537950688 = 0x201079E0), which may be where 0x20100000 / 0x201074E0 came from. `.local/stock-symbols.json` agrees with 1.0.4.12's
table. The one error found was my own: the 1.0.7.15 PSRAM segment ended at 0x182A0860 (copied from 7.22) instead of 0x182945A0.
Rerun with the right end: all 1.0.7.15 results identical.

How it was checked, besides the tables:

- Every literal pointer from an exactly matched function into RAM .data: 1.0.7.22 255, of which 244 point to equal bytes with the
  placement above and **0 of 255** if the segments were 0x500 lower; the other 11 are function pointers inside structs (relocated),
  an rpmsg name table and the byte 0x201045E0 (1.0.4.12) / 0x2010460C (1.0.7.22): 0x3D -> 0x3F, the user limit of `hal_sysfreq`
  (difference 9). 1.0.7.15: 186 of 194 equal, 0 shifted.
- **PSRAM**: 32 data objects reached from the 101 PSRAM functions (RAM .data among them): all equal. The 0x3D/0x3F byte lies just
  past `psram_open`'s structs (it clears 0x18 + 0x12 + 13 bytes from 0x201045A8; the last is 0x201045DE) and is not PSRAM's. DLL range (3 up to 250 MHz)
  and delay steps (stride = count / 8, chip select = clock - 4) are immediates in code that is identical (`hal_psram_phy_get_init_range`,
  `psram_anaphy_get_init_range`, `hal_psram_phy_dll_range_dyn_config`, `psram_dll_dly_init`, `psram_xopi_calib`).
- **Supplies and trims**: 109 data objects from 234 `pmu_*`, `hal_cmu_*`, `hal_psc_*`, PLL and analog-bus functions: all equal. The two
  flagged are not data: 0x108020 is a constant in `pmu_dig_get_target_volt`, and 0x10191268 + 0xC lies past the 8-byte SYSPLL number.
  The 70-step trim sequence of `pmu_rf_ana_init` is immediates in identical code.
- **Charging**: the gauge and charge functions use no initialised data at all; every value is an immediate (read in both), their state
  is in .bss. Two objects in the PSRAM segment they point to are equal.
- **NOR table**: `norflash_match_chip` (1.0.4.12 0x102E20, 7.15 / 7.22 0x102F28) walks 41 pointers at 0x20100B60 (RAM .data 1), in the same
  order in all three. Entry 6, at 0x201009D4, is the chip of the glasses: `c863173d 4c200000 7c400100 00008000 80f5e409 3f500521` and a
  function pointer (8 MB, 166 MHz): **identical in 1.0.7.15 and 1.0.7.22**. All 41 descriptors (0x2010061C..0x20100A98) are equal apart
  from their function pointers. Read 0x500 lower, entry 6 would be text (`c4010121 c5010068 616c5f69 ...`).

## All differences found, most important first

| # | Function (1.0.4.12) | 1.0.7.22 | What changed | Our file | Fix? | Mark |
|---|---|---|---|---|---|---|
| 1 | `BootInit` 0x1019069c | 0x1019069c, new callee 0x113890 | NOR remap off before PSRAM init (above, item 2) | `boot.c` | yes (guard) | PROVEN |
| 2 | `max17335_unlock_wp` 0x10744210, `_lock_wp` 0x10744280 | 0x10675670 | read-back, 3 attempts, mask 0xF9 (item 3) | `charge.c` | yes | PROVEN |
| 3 | `pmu_sys_ctrl` 0x112188 | 0x112c90 | vsensor off and I2C0 pins low before power off (item 4) | `power.c`, `input.c` | LIKELY | PROVEN |
| 4 | gauge accessors (feed, limits, manual, ship, DISOff, write_reg) | 0x10675xxx, 0x106780a4 | per-gauge mutex; values equal | `charge.c` | yes (race) | PROVEN |
| 5 | `board_late_initialize` 0x10879480 | 0x10925628 | new at start: pins 4, 5 and 0x51 low, pins 4/5 reconfigured (0x14004, 0x14005), 0x51 output, 150 ms, 0x51 high, 150 ms: crown sensor reset and I2C0 lines at every start (also in 7.15) | `input.c` (crown reset, vsensor) | LIKELY | PROVEN |
| 6 | `bt_controller_open` 0x1059dc4c, `btdrv_start_bt` 0x105905b0 | 0x104c9054, 0x104bb7dc | radio program read from `/mnt/nand_resource/bt_controller.bin` (613,996 bytes) instead of linked in; new build (commit 0f29f5c7 Jul 23 -> 5fb84826 Nov 9, the same in 7.15); start failure now asserted. Power, clock, reset, delays, DMA copy, start: same | `bt_radio.py`, `bt_radio.S`, `bt.c` | the check | PROVEN |
| 7 | `bt_drv_reg_op_global_symbols_init` 0x105907c0 | 0x104bba10 | addresses inside the radio program (follow the new build). Ours belong to our (1.0.4.12) program | `bt.c` | no | LIKELY |
| 8 | `check_sysfreq_boost` 0x12f354 (called by `up_idle`) | 0x12fabc | release of boost user 0x17 rewritten: tick deadline compared wrap-safe, and a stale request is released when no deadline is set | none (we never ask for a level) | yes | PROVEN |
| 9 | `hal_sysfreq_req` 0x114744 | 0x1149c8 | highest user 0x3c -> 0x3e (7.15: 0x3d); logic equal. User numbers quoted in our notes (11 display, 0x1d recorder) may have moved | notes only | no | PROVEN |
| 10 | `smf_media_ids_stop_all` 0x108ad678 | 0x1095d9dc | Locks and per-stream ownership, with early exit at the first failed stop. (stock-audio part 2, PROVEN) | `stock-slow-capture.md` (study) | LIKELY | PROVEN |
| 11 | NAND `program_load`, `program_execute`, `erase_raw_block`, `nandflash_open` | 0x104b716c, 0x104b7630, 0x104b75c8, 0x104b7df8 | commands (0x06, 0xD8, 0x10, 0x13, 0xEB), status bits and controller clock setup identical; new calls to a page-cache / trace hook (0x10976b68) | none | no | PROVEN |
| 12 | `rayneo_lcdc_panel_init` 0x10754b9c | 0x1068d230 | same order; one added call sets a "boot logo shown" flag | none | no | PROVEN |
| 13 | `mixo_ots_init` 0x1095c388 | not delimited | message "...on I2C1 or I2C0" became "...on the probed I2C ports": probe changed; chip IDs 0xA1/0xC1 equal | `input.c` probe | ? | UNKNOWN |

Data compared besides code: the radio's analog register tables (136 and 91 entries, 0x18296fc6 / 0x18296da4) are present byte for
byte in 7.22 and 7.15; the vendor command table (0x182967a0: first 40 entries, headers and parameter bytes) and the list of
retained registers (0x1829662c) are equal; the SYSPLL number is equal. Every literal pointer of an exactly matched function was
followed: strings must be equal, the first 48 bytes of pointed data must be equal (data that turned out to be other variables
was checked by hand: the `hal_sysfreq` byte next to `psram_open`'s structs, `pmu_dig_get_target_volt`'s constant 0x108020).
RAM data was read through the segments in the section above.

## Counts

The totals record the December 9 comparison. The later audio and OTA readings are marked in the tables below.

Functions named in `docs/hw/*.md`, `docs/*.md`, `firmware-rewrite/bsp/*`, `board/chip/*.c` (and the deep-sleep worktree's
`sleep.c` / `power.md` for the sleep functions): **484**.

| result | count |
|---|---|
| same, PROVEN | 374 |
| same, LIKELY | 25 |
| DIFFERENT: behaviour changed (read) | 8 |
| different: lock added, table size, addresses of a new program; values equal (read), or probe text changed | 9 |
| found, code changed, not compared (UNKNOWN; app level) | 41 |
| not found | 25 |
| veneer blocks, not functions | 2 |

Not found are mostly C++ OTA methods and services that were rewritten (their log texts changed). Outside OTA: `rayneo::service::launcher::InputEventMonitor::notifyHallStatusChange`, `rayneo::service::launcher::SysStateMonitor::headupScreenOn`, `rayneo::service::launcher::SysStateMonitor::notifyHeadUpDownEvent`, `park_dev_info_exchange_msg`, `w1161_read_light`, `w1160_thread`, `littlefs_stat`, `bt_avrcp_control_set_volume`.
None of them writes a supply, clock, PSRAM, codec or panel register.

## Method

- Matching: the bytes of each 1.0.4.12 function with BL/B.W targets, address literals, MOVW/MOVT address pairs and jump tables
  masked, searched in the whole 1.0.7.22 image. A unique hit = **identical code** (constants compared exactly, only addresses may
  differ). Then every callee was checked to be the matched function, and every pointed string / data was compared. Several hits
  (tiny functions) are tied by an exact caller.
- No hit: anchors (exact 10-byte runs) voted for a start; or the function's own log strings were found and their code references
  followed (7.22's NAND, gauge, display and radio drivers moved by 0xC0000..0xD5000). Then a normalised instruction diff and a
  byte diff that separates relocations from real changes. Assert/log line numbers (MOVW before `__assert` / `syslog`) are not
  counted as changes.
- Segments: from each image's own copy tables (section "Segments and data in RAM"); the symbol files agree with them.
- Tools (scratch, not in the repo): `$TMPDIR/lens-native/stockdiff/tools/` (`match.py`, `run.py`,
  `review.py`, `bytediff.py`, `tabcmp.py`); per-function diffs in `.../stockdiff/diffs/`.
- Limits: tables reached only through a pointer were compared over 48 bytes unless named above; app-level functions marked "not read"
  were found but not compared; for those, nothing is claimed.


## Table, by area

`exact` = unique identical match; `copy` = identical code, tied by caller; `hand` = located and compared by hand; `found by ...` =
located by anchors or strings, not compared. 7.15 column: `exact`, `multi` (identical copy), `fuzzy` / `none` (changed or moved).

### Start: supplies, clocks, PLLs, PSRAM, NOR clock, analog bus

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `memchr` | 0x100000 | 0x100000 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_norflash_set_boot_freq` | 0x101524 | 0x10162c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_dsp_start_cpu` | 0x103ef0 | 0x103ff8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_wdt_wakeup` | 0x103fb8 | 0x1040c0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_pll_disable` | 0x104050 | 0x104158 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_set_freq` | 0x104120 | 0x104228 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_psram_clock_enable` | 0x10420c | 0x104314 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_psram_select_pll` | 0x1042f8 | 0x104400 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_psram_set_freq` | 0x104328 | 0x104430 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_psram_phy_init` | 0x104484 | 0x10458c | hand | multi | same | PROVEN | 4-byte function, identical at the address psram_anaphy_open calls |
| `hal_cmu_bt_clock_enable` | 0x1047d0 | 0x1048d8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_bt_sys_reset_clear` | 0x1047f0 | 0x1048f8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_btc_start_cpu` | 0x104824 | 0x10492c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_bt_module_init` | 0x104850 | 0x104958 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_btpcm_sel_cfg` | 0x104880 | 0x104988 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_reset_set` | 0x104fb4 | 0x1050bc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_ispi_set_freq` | 0x105dbc | 0x105efc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_reboot` | 0x1061b8 | - | copy | multi | same | LIKELY | identical code |
| `hal_iomux_set_sys_i2c0` | 0x106818 | - | copy | multi | same | LIKELY | identical code |
| `hal_iomux_set_sys_i2c4` | 0x10686c | - | copy | multi | same | LIKELY | identical code |
| `hal_analogif_rawwrite` | 0x106bd4 | 0x106d3c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_analogif_reg_read` | 0x106c1c | 0x106d84 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_analogif_reg_write` | 0x106d30 | 0x106e98 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_spi_dma_send_id_prt` | 0x107654 | 0x1077bc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_i2c_open` | 0x1090ec | 0x109254 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_timer_common_setup.constprop.0` | 0x109a04 | 0x109b6c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_timer_setup` | 0x109ca0 | - | copy | multi | same | LIKELY | identical code |
| `hal_psram_mc_init_complete` | 0x10a0a0 | 0x10a208 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_phy_get_init_range` | 0x10a0b0 | 0x10a218 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_phy_dll_set_range` | 0x10a0d0 | 0x10a238 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_phy_dll_range_dyn_config` | 0x10a108 | 0x10a270 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_anaphy_set_dly` | 0x10a17a | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_psram_anaphy_set_dly_1` | 0x10a210 | 0x10a378 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_phy_init` | 0x10a2a8 | 0x10a410 | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_anaphy_get_init_range` | 0x10a384 | 0x10a4ec | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_anaphy_dll_range_init` | 0x10a3b0 | 0x10a518 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_freq` | 0x10a3e6 | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_psram_mc_clock_gate_disable` | 0x10a3ec | 0x10a554 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_mgr_ch` | 0x10a434 | 0x10a59c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_cmd_rst` | 0x10a48c | 0x10a5f4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_default_param` | 0x10a53c | 0x10a6a4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_timing` | 0x10a604 | 0x10a76c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_priority_config` | 0x10a86c | 0x10a9d4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_auto_lowpower_disable` | 0x10a898 | 0x10aa00 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_init` | 0x10a8b4 | 0x10aa1c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_init` | 0x10ada8 | 0x10af10 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_enable_dyn_freq` | 0x10adcc | 0x10af34 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_sleep` | 0x10ae04 | 0x10af6c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_wakeup` | 0x10ae68 | 0x10afd0 | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_dll_dly_init` | 0x10aef2 | 0x10b05a | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_open` | 0x10afd8 | 0x10b140 | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_init` | 0x10b0c4 | 0x10b22c | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_xopi_mr_set` | 0x10b320 | 0x10b488 | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_xopi_set_dly` | 0x10b39a | 0x10b502 | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_xopi_calib` | 0x10b3d4 | 0x10b53c | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_dcdc_ana_set_volt` | 0x10c804 | 0x10c96c | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_module_ramp_volt` | 0x10ef78 | 0x10f0e0 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_mode_change` | 0x10f32c | 0x10f494 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_ldo_vusb_enable` | 0x112a5c | 0x112768 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_power_key_hw_reset_enable` | 0x112ddc | 0x112ae8 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_power_key_long_press` | 0x112ec4 | 0x112bd0 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_mixo_ots_power_vsensor` | 0x112f10 | 0x112c1c | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_itn_vcore_l_bypass_enable` | 0x113258 | 0x113428 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_sys_freq_config` | 0x113ab0 | 0x113d34 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_pll_enable` | 0x1141cc | 0x114450 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_flash0_set_freq` | 0x1142b8 | 0x11453c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_memsc_lock` | 0x1146c4 | 0x114948 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sysfreq_req` | 0x114744 | 0x1149c8 | hand | fuzzy | different | PROVEN | user table grows: highest user 0x3c -> 0x3e (7.15: 0x3d), arrays 0xf4 -> 0xfc bytes. Request logic unchanged. User numbers above the insertion may have moved; ours: none (we do not call it); display.md / stock-slow-capture.md quote user numbers 11 and 0x1d; fix: no |
| `hal_sys_timer_delay_in_sleep` | 0x114918 | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_sys_timer_delay_us` | 0x11492c | 0x114bb0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sys_timer_calib` | 0x114a9c | 0x114d20 | exact | exact | same | PROVEN | identical (relocations only) |
| `rptun_ops_ap2apc1_start` | 0x12b8c4 | - | copy | multi | same | LIKELY | identical code |
| `rptun_ops_ap2bth_start` | 0x12bbac | - | copy | multi | same | LIKELY | identical code |
| `up_rptun_init_ap2bth` | 0x12bcb8 | - | copy | multi | same | LIKELY | identical code |
| `____assert_veneer` | 0x130638 | - | hand | fuzzy | n/a | - | veneer block, not a function |
| `Boot_Loader` | 0x10190010 | 0x10190010 | exact | exact | same | PROVEN | identical (relocations only) |
| `NVIC_InitVectors` | 0x10190090 | 0x10190090 | exact | exact | same | PROVEN | identical (relocations only) |
| `SystemInit` | 0x10190314 | 0x10190314 | exact | exact | same | PROVEN | identical (relocations only) |
| `BootInit` | 0x1019069c | 0x1019069c | hand | none | DIFFERENT | PROVEN | new call between boot_init_sram_sections and hal_psram_init (7.22 0x113890, 7.15 0x11388c): with interrupts off, if NOR controller 0x40190000 has bit 1 of +0xB0 set (address remap), invalidate I- and D-cache lines 0x10040000..0x100E0000 and clear that bit; status word 1 = nothing to do, 2 = cleared; ours: boot.c (first state after BOOT2), docs/BOOT-AND-ROLLBACK.md; fix: yes: guards against a remap BOOT2/recovery left on |
| `syspll_pll_update` | 0x10190998 | 0x1019099c | exact | exact | same | PROVEN | identical (relocations only) |
| `bbpll_pll_update` | 0x10190a60 | 0x10190a64 | hand | fuzzy | same | PROVEN | identical, 4 bytes later (BootInit grew by one call) |
| `pmu_rf_ana_init` | 0x10190ad0 | 0x10190ad0 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_efuse_ctrl_config` | 0x10191278 | 0x10191278 | exact | exact | same | PROVEN | identical (relocations only) |
| `read_hw_metal_id` | 0x101912c0 | 0x101912c0 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_get_chip_type` | 0x1019276c | - | copy (caller) | multi | same | PROVEN | identical code |
| `pmu_get_metal_id` | 0x10192778 | - | copy (caller) | multi | same | PROVEN | identical code |
| `pmu_boot_init` | 0x1019287c | 0x1019287c | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_open` | 0x10192d90 | 0x10192d90 | hand | fuzzy | same | PROVEN | identical; only five assert line numbers (movw 0x35a2->0x35c3, 0x3fa2->0x3fc8, 0x3f73->0x3f99, 0x341a->0x343b). vana, VUSB steps, vcore, LDO values unchanged |
| `pmu_itn_reset_psram_itf` | 0x101948b2 | 0x101948b2 | exact | exact | same | PROVEN | identical (relocations only) |
| `usbpll_freq_pll_config` | 0x10194ab8 | 0x10194ab8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_mem_enable` | 0x10195130 | 0x10195130 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_usbpll_enable` | 0x10195248 | 0x10195248 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_btc_ram_ret_sleep` | 0x1019563e | 0x1019563e | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_bt_enable` | 0x10195660 | 0x10195660 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_module_init` | 0x10195b40 | 0x10195b40 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_btc_ram_cfg` | 0x10195dc6 | 0x10195dc6 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_osc_x2_enable` | 0x10196052 | 0x10196052 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_osc_x4_enable` | 0x1019606c | 0x1019606c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_boot_setup_sp_ram` | 0x101960f8 | 0x101960f8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_analogif_open` | 0x10196130 | 0x10196130 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_setup` | 0x10196384 | 0x10196384 | exact | exact | same | PROVEN | identical (relocations only) |
| `__hal_sys_timer_delay_us_veneer` | 0x10196860 | - | hand | fuzzy | n/a | - | veneer block, not a function |
| `nuttx_freq2besindex` | 0x1057cd84 | 0x104a7ffc | exact | exact | same | PROVEN | identical (relocations only) |
| `mpu_setup` | 0x1059d330 | 0x104c8588 | exact | exact | same | PROVEN | identical (relocations only) |
| `dsp_open` | 0x1059da14 | 0x104c8c6c | hand | fuzzy | same | PROVEN | constants identical (0x30E10000, 0x20880000, 0x20900000, NVIC); line numbers only |
| `psram_check_wr_valid` | 0x105aa660 | 0x104d5b20 | exact | exact | same | PROVEN | identical (relocations only) |
| `find_the_largest_window_of_2d_array` | 0x105aa6e0 | 0x104d5ba0 | exact | exact | same | PROVEN | identical (relocations only) |
| `psramphy_ana_bypass_bg_config` | 0x105b0ec8 | 0x104dc388 | exact | exact | same | PROVEN | identical (relocations only) |
| `psramphy_dll_wait_lock` | 0x105b1720 | 0x104dcbe0 | exact | exact | same | PROVEN | identical (relocations only) |
| `psramphy_dll_dly_in_get` | 0x105b1786 | 0x104dcc46 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_ram_ret_during_reset` | 0x105b1d78 | 0x104dd238 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_uart_open_internal` | 0x105beae0 | 0x104ea188 | exact | exact | same | PROVEN | identical (relocations only) |
| `_wdt_load` | 0x105c13c0 | 0x104eca68 | exact | exact | same | PROVEN | identical (relocations only) |
| `_start` | 0x105c1bc8 | 0x104ed270 | exact | exact | same | PROVEN | identical (relocations only) |
| `system_reset` | 0x105c1d50 | 0x104ed3f8 | exact | exact | same | PROVEN | identical (relocations only) |
| `clock_systime_timespec` | 0x105c2d54 | 0x104ee3fc | exact | exact | same | PROVEN | identical (relocations only) |
| `nx_start` | 0x105c2dc4 | 0x104ee46c | exact | exact | same | PROVEN | identical (relocations only) |
| `up_early_gettime_us` | 0x105da194 | 0x10505c40 | exact | exact | same | PROVEN | identical (relocations only) |
| `up_allocate_heap` | 0x105da1e4 | 0x10505c90 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_systick_timer_setup` | 0x105da23c | 0x10505ce8 | exact | exact | same | PROVEN | identical (relocations only) |
| `bes_oneshot_start` | 0x105dc924 | 0x105083d4 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::service::launcher::InputEventMonitor::longPressAndEnterFactory` | 0x106d7780 | 0x105ddae4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hall_driver_init` | 0x1073ff04 | 0x10671264 | exact | exact | same | PROVEN | identical (relocations only) |
| `md5_init` | 0x10778328 | 0x106b5438 | exact | exact | same | PROVEN | identical (relocations only) |
| `md5_update` | 0x107789ec | 0x106b5afc | exact | exact | same | PROVEN | identical (relocations only) |
| `md5_final` | 0x10778a8c | 0x106b5b9c | exact | exact | same | PROVEN | identical (relocations only) |
| `md5_file` | 0x10778b2c | 0x106b5c3c | exact | exact | same | PROVEN | identical (relocations only) |
| `cb_sensor_init` | 0x10857320 | 0x108ebbc8 | exact | exact | same | PROVEN | identical (relocations only) |
| `close` | 0x10861cac | 0x1090d8ec | exact | exact | same | PROVEN | identical (relocations only) |
| `open` | 0x10863524 | 0x1090f588 | exact | exact | same | PROVEN | identical (relocations only) |
| `read` | 0x108639cc | - | copy (caller) | multi | same | PROVEN | identical code |
| `board_later_pre_init` | 0x1087901c | 0x109251c4 | exact | exact | same | PROVEN | identical (relocations only) |
| `board_early_initialize` | 0x10879470 | - | copy (caller) | multi | same | PROVEN | identical code |
| `watchdog_automonitor_wdog` | 0x108ba800 | 0x10969a0c | exact | exact | same | PROVEN | identical (relocations only) |
| `watchdog_register` | 0x108ba834 | 0x10969a40 | exact | exact | same | PROVEN | identical (relocations only) |
| `board_button_initialize` | 0x108c6374 | 0x1097617c | exact | exact | same | PROVEN | identical (relocations only) |
| `sc8315_driver_init` | 0x108d9bcc | 0x1098cdc0 | exact | exact | same | PROVEN | identical (relocations only) |

### Watchdog, idle, light and deep sleep, PSRAM sleep and wake

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_cmu_sys_lpu_busy` | 0x103f84 | 0x10408c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_clock_gate_enable` | 0x10a3fc | 0x10a564 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_cmd_pd` | 0x10a44c | 0x10a5b4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_mc_set_cmd_nop` | 0x10a45c | 0x10a5c4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_trace_busy` | 0x10ba2c | 0x10bb94 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_sleep` | 0x10f9fc | 0x10fb64 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_wakeup` | 0x10fa60 | 0x10fbc8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_ram_sleep_cfg` | 0x113cec | 0x113f70 | exact | exact | same | PROVEN | identical (relocations only) |
| `iomux_lock` | 0x114330 | 0x1145b4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_memsc_aon_lock` | 0x1146e8 | 0x11496c | exact | exact | same | PROVEN | identical (relocations only) |
| `NVIC_PowerDownSleep` | 0x12d484 | 0x12dbe0 | exact | exact | same | PROVEN | identical (relocations only) |
| `psram_wakeup_init` | 0x12d6d4 | 0x12de30 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_core_ram_ret_sleep` | 0x12db0c | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_cmu_lpu_sleep_pd.constprop.0` | 0x12e324 | 0x12ea80 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_lpu_sleep` | 0x12e588 | 0x12ece4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sleep_irq_pending` | 0x12eae8 | 0x12f244 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sleep_proc` | 0x12eb38 | 0x12f294 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sleep_enter_sleep` | 0x12f1c4 | 0x12f920 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sleep_light_sleep` | 0x12f200 | 0x12f95c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sleep_core_power_down` | 0x12f554 | 0x12fcac | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sleep_core_power_up` | 0x12f59c | 0x12fcf4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_core_init_ram_ret_mask` | 0x1019563a | 0x1019563a | hand | multi | same | PROVEN | identical at the address hal_cmu_module_init_state calls |
| `hal_wdt_set_nuttx_irq_callback` | 0x1057c8f4 | 0x104a7b6c | exact | exact | same | PROVEN | identical (relocations only) |
| `analog_codec_lp_vcm` | 0x105b09b4 | 0x104dbe74 | exact | exact | same | PROVEN | identical (relocations only) |
| `analog_sleep` | 0x105b09f8 | 0x104dbeb8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_dma_busy` | 0x105b781c | 0x104e2cdc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_wdt_start` | 0x105c13f4 | 0x104eca9c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_wdt_set_timeout_ms` | 0x105c1478 | 0x104ecb20 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_wdt_sleep` | 0x105c14f6 | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_sched_timer_sleep` | 0x105da298 | 0x10505d44 | exact | exact | same | PROVEN | identical (relocations only) |
| `wakeup_irq_handler` | 0x105da2f8 | 0x10505da4 | exact | exact | same | PROVEN | identical (relocations only) |
| `idle_do_sleep.isra.0` | 0x105daea0 | 0x1050694c | exact | exact | same | PROVEN | identical (relocations only) |
| `up_idle` | 0x105daf0c | 0x105069b8 | exact | exact | same | PROVEN | identical (relocations only) |
| `bes_dvfs_set_freq` | 0x105db084 | 0x10506b30 | exact | exact | same | PROVEN | identical (relocations only) |
| `bes_wdt_rest` | 0x105db2a0 | 0x10506d4c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_pm_notify` | 0x105db46c | 0x10506f18 | exact | exact | same | PROVEN | identical (relocations only) |
| `bes_wdt_initialize` | 0x105db4d0 | 0x10506f7c | exact | exact | same | PROVEN | identical (relocations only) |

### Charging, gauges, power off, PMU calendar

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_sysfreq_busy` | 0x109d44 | 0x109eac | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_rtc_calendar_init` | 0x10d2e8 | 0x10d450 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_rtc_calendar_set` | 0x10dcec | 0x10de54 | hand | fuzzy | same | PROVEN | identical; one assert line number |
| `pmu_rtc_calendar_get` | 0x10dff0 | 0x10e158 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_sys_ctrl` | 0x112188 | 0x112c90 | hand | fuzzy | DIFFERENT | PROVEN | switch-off branch (r5 != 0), after 0x05 /= 0x100 and 0x44 &= ~0x80, before the hundred writes 0x4f /= 1: (a) for PMU types 4..7, IRQs off: pmu_module_config(13 "vsensor", manual, off), 1 ms, PMU 0x08 /= 0x100, 0x22 slow ticks; (b) pins 4 and 5 (I2C bus 0) to GPIO, output low. Restart branch and the rest unchanged (0x4f loop 100 x 0x51 ticks); ours: power.c power_pmu_off(); input.c vsensor(); fix: yes: LIKELY leak/back-power fix for the off state |
| `pmu_shutdown` | 0x1125d4 | 0x1130f0 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_reboot` | 0x1125dc | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_sys_timer_get_in_sleep` | 0x114900 | 0x114b84 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_fast_timer_wakeup` | 0x12f4c0 | 0x12fc18 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_module_init_state` | 0x101960a4 | 0x101960a4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_wakeup_timer_stop` | 0x1057a2fc | 0x104a5574 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_sched_freerun_timer_get` | 0x1057a30c | - | copy | multi | same | LIKELY | identical code |
| `start_recv_dma_with_mask` | 0x105be458 | 0x104e9b00 | exact | exact | same | PROVEN | identical (relocations only) |
| `system_sw_shutdown` | 0x105c1d88 | 0x104ed430 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_systick_timer_start` | 0x105da1fc | 0x10505ca8 | exact | exact | same | PROVEN | identical (relocations only) |
| `bes_oneshot_max_delay` | 0x105dc838 | 0x105082e8 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::service::launcher::InputEventMonitor::notifyHallStatusChange` | 0x106d7fa0 | - | no reliable anchor (weak candidate 0x109e3304) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::launcher::SysStateMonitor::headupScreenOn` | 0x106dc530 | - | no reliable anchor (weak candidate 0x105e2fd0) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `max17335_unlock_wp` | 0x10744210 | 0x10675670 | hand | fuzzy | DIFFERENT | PROVEN | unlock and lock are one function set_wp(0/1) now: 0x61 = (old & ~0xF9) / (0 or 0xF9), written twice as before, then read back and compared under mask 0xF9; up to 3 attempts, "WP recovered" log; runs with the gauge mutex held. Old unlock: old & 0xFF00 (also cleared bits 1-2); old lock: old / 0xF9; no read-back; ours: charge.c (lock words 0x0000 / 0x00F9, no read-back); fix: yes: verification and retry |
| `max17335_lock_wp` | 0x10744280 | 0x10675670 | hand | fuzzy | DIFFERENT | PROVEN | see max17335_unlock_wp: same new function with argument 1; ours: charge.c; fix: yes |
| `max17335_enter_ship_mode` | 0x107442f0 | 0x10675b54 | hand | fuzzy | different | PROVEN | 0x0B /= 0x80 between unlock and lock, unchanged; now inside the gauge mutex; ours: charge.c charge_cut_off(); fix: yes: serialised |
| `max17335_battery_feed_watchdog` | 0x1074438c | 0x10675bf4 | hand | fuzzy | different | PROVEN | value unchanged (0x00 = 0xFFDF between unlock and lock); now inside the gauge mutex; ours: charge.c (feeding); fix: yes: serialised |
| `max17335_set_manual_charge` | 0x10744410 | 0x10675c80 | hand | fuzzy | different | PROVEN | 0x0B bit 15 read-modify-write unchanged; now inside the gauge mutex; ours: charge.c; fix: yes: serialised |
| `max17335_set_disoff` | 0x107444a0 | 0x10675d1a | hand | fuzzy | different | PROVEN | 0x61 bit 9 set/clear unchanged; now inside the gauge mutex; ours: charge.c (never writes it); fix: yes: serialised |
| `max17335_set_charging_current_limit` | 0x10744610 | 0x10675ea8 | hand | none | different | PROVEN | formula and register unchanged (0x28 = (mA x Rsense x 16 + 12) / 25, max 0x7FFF); now inside the gauge mutex; ours: charge.c; fix: yes: serialised |
| `max17335_reboot_notifier_handler` | 0x10744c14 | 0x10676540 | found by fuzzy 3/5 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max17335_handle_low_battery_event` | 0x10744cb0 | 0x106765dc | hand | fuzzy | same | PROVEN | same flow and limit 2850 mV (0xB22) with no USB -> flag, analytics, boardctl poweroff, ship mode if that fails; two helpers inlined |
| `max17335_request_shutdown.part.0` | 0x10744ef8 | 0x10676898 | hand | none | same | LIKELY | temperature limits 55 and -15 C unchanged; the low-battery confirmation branch of 1.0.4.12 is gone (its text is no longer referenced) |
| `max17335_process_interrupt` | 0x10745198 | 0x10676898 | found by strings(20 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max17335_update_shadow_ram` | 0x10745b24 | 0x1067746c | found by strings(8 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max17335_check_and_clear_chgoff` | 0x10745c64 | 0x106775b0 | found by strings(6 votes) | none | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max17335_device_init` | 0x10745da8 | 0x106776fc | hand | fuzzy | same | LIKELY | same size class, constants equal apart from log line numbers (alert values not re-derived) |
| `max17335_register` | 0x10746398 | 0x10677d14 | hand | fuzzy | same | LIKELY | 400 kHz, alert pins 0x56/0x57 and other constants equal; struct offsets moved |
| `max17335_read_reg` | 0x10746664 | 0x10678034 | hand | fuzzy | same | PROVEN | same I2C frame (register, repeated start, 2 bytes; 0x0B/0x4B above 0xFF); device struct offsets moved |
| `max17335_write_reg` | 0x107466d4 | 0x106780a4 | hand | fuzzy | different | PROVEN | same I2C frame; now asserts that the gauge mutex is held; ours: charge.c; fix: yes: serialised |
| `apply_module_config` | 0x1077f240 | 0x10694a64 | exact | exact | same | PROVEN | identical (relocations only) |
| `state_machine_dispatch` | 0x1077f76c | 0x1069502c | found by strings(3 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max17335_batt_report_publish` | 0x1081e8c0 | 0x1088559c | hand | fuzzy | same | LIKELY | percentage mapping in the unchanged part; only the voltage-imbalance diagnostics changed (other dump calls) |
| `max17335_charge_set_manual_mode_if_needed` | 0x1081eea4 | 0x10885b90 | hand | fuzzy | same | PROVEN | identical apart from log line numbers |
| `max17335_charge_configure_manual_limits` | 0x1081f030 | 0x10885d1c | hand | fuzzy | same | PROVEN | identical apart from log line numbers |
| `max17335_charge_feed_worker` | 0x1081f40c | 0x108860f8 | hand | fuzzy | same | LIKELY | same size and constants; one log line number and one unread word differ |
| `max17335_charge_temp_monitor_worker` | 0x1081f8ac | 0x10886768 | hand | fuzzy | same | PROVEN | identical apart from log line numbers: 45..60 C -> 4300 mV / 120 mA, else 4530 mV / 72 mA |
| `max17335_charge_apply_usb_manual_mode` | 0x1081fa9c | 0x10886958 | exact | exact | same | PROVEN | identical (relocations only) |
| `charger_set_charge_source_present` | 0x1081fbbc | 0x10886a78 | found by strings(10 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max17335_debug_dump_registers` | 0x108204b0 | 0x108873d8 | found by strings(2 votes) | none | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `switch_to_charge_mode` | 0x1082b670 | 0x1089907a | exact | exact | same | PROVEN | identical (relocations only) |
| `cb_service_init` | 0x1082cfe0 | 0x1089ac94 | found by strings(16 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `cb_vbus_detect_venus_init` | 0x1082da98 | 0x1089b8f0 | hand | fuzzy | same | LIKELY | pin 0x54 input (0x10054), same steps; line numbers |
| `board_power_off` | 0x108c53e4 | 0x109751d8 | exact | exact | same | PROVEN | identical (relocations only) |

### Radio start (BT core, its program, tables)

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_iomux_ispi_access_enable` | 0x106660 | 0x106798 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_iomux_set_rf_switch` | 0x10694c | 0x106a84 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_spi_enable_id` | 0x106e18 | 0x106f80 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_spi_recv_id` | 0x107990 | 0x107af8 | exact | exact | same | PROVEN | identical (relocations only) |
| `factory_section_bt_open` | 0x10546f54 | 0x10471d9c | exact | exact | same | PROVEN | identical (relocations only) |
| `factory_section_wifi_open` | 0x1054721c | 0x10472064 | exact | exact | same | PROVEN | identical (relocations only) |
| `factory_section_init` | 0x105474e0 | 0x10472328 | exact | exact | same | PROVEN | identical (relocations only) |
| `fac_data_get` | 0x10548710 | 0x104736c8 | exact | exact | same | PROVEN | identical (relocations only) |
| `user_data_init` | 0x10548ae0 | 0x10473a98 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_cpudump_enable` | 0x1058d5fc | 0x104b8828 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_tester_cmd_receive_evt_analyze` | 0x1058d98c | 0x104b8bb8 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_oper_btcore_with_rsp` | 0x1058db20 | 0x104b8d4c | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_bt_modem_config` | 0x1058dc90 | 0x104b8ebc | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_fast_ack_config` | 0x1058edd4 | 0x104ba000 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_afh_monitor_config` | 0x1058edf8 | 0x104ba024 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_hci_set_poweron_reg` | 0x1058ee58 | 0x104ba084 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_hciprocess` | 0x1058f000 | 0x104ba22c | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_digital_init` | 0x1058f094 | 0x104ba2c0 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_rf_pa_sel` | 0x1058f178 | 0x104ba3a4 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_rf_register_init` | 0x1058f480 | 0x104ba6ac | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_tx_pwr_init` | 0x1058f994 | 0x104babc0 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_rf_init_xtal_fcap` | 0x1058fa78 | 0x104baca4 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_rf_init` | 0x1058fb10 | 0x104bad3c | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_pa_bias_current_calib_by_efuse` | 0x1058fbd4 | 0x104bae00 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_xtal_mankick_en_compensate` | 0x1058fc7c | 0x104baea8 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_temperature_comp_handler` | 0x1058fffc | 0x104bb228 | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_start_bt` | 0x105905b0 | 0x104bb7dc | hand | fuzzy | DIFFERENT | PROVEN | bt_controller_open() result now checked: "BTC firmware startup failed: %d" and assert. Banner: radio program commit 0f29f5c7 (Jul 23) -> 5fb84826 (Nov 9); 7.15 the same as 7.22; ours: bt_radio.py / bt_radio.S (our radio program is 1.0.4.12's); bt.c; fix: partly: error check added |
| `bt_drv_reg_op_global_symbols_init` | 0x105907c0 | 0x104bba10 | hand | fuzzy | different | LIKELY | table of addresses inside the radio program; follows the new program build; ours: bt.c variables inside the running program (ours match our program); fix: no |
| `bt_drv_reg_op_init_rssi_setting` | 0x10590cf4 | 0x104bbf4c | exact | exact | same | PROVEN | identical (relocations only) |
| `btdrv_reg_op_play_trig_mode_set` | 0x10590d68 | 0x104bbfc0 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_reg_op_ble_rx_gain_thr_tbl_set` | 0x10590d98 | 0x104bbff0 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_reg_op_ble_rx_gain_thr_tbl_2m_set` | 0x10590de4 | 0x104bc03c | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_reg_op_ecc_rx_gain_thr_tbl_set` | 0x10590e30 | 0x104bc088 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_reg_op_sel_btc_intersys` | 0x10590e7c | 0x104bc0d4 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_drv_reg_op_init` | 0x10590e8c | 0x104bc0e4 | exact | exact | same | PROVEN | identical (relocations only) |
| `coex_cfg_init` | 0x1059d94c | 0x104c8ba4 | exact | exact | same | PROVEN | identical (relocations only) |
| `bt_controller_open` | 0x1059dc4c | 0x104c9054 | hand | none | DIFFERENT | PROVEN | radio program no longer linked in the AP: read from /mnt/nand_resource/bt_controller.bin (613,996 bytes) into PSRAM, checked, then copied by DMA as before. Power domain, clock, 1 ms, reset, module init, 2 ms, RAM config, DMA, start: same order and values; ours: bt.c, bt_radio.py (program and its variable addresses are 1.0.4.12's, consistent with each other); fix: no (packaging) |
| `hal_psc_bt_enable_auto_power_down` | 0x105b1dd0 | 0x104dd290 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_peer_irq_set.part.0.isra.0` | 0x105b9ed4 | 0x104e550c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_open.part.0` | 0x105b9f44 | 0x104e557c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_pm_notif_handler` | 0x105ba140 | 0x104e5778 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_tx_irq_handler` | 0x105ba16c | 0x104e57a4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_send` | 0x105ba498 | 0x104e5ad0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_rx_done` | 0x105ba5d4 | 0x104e5c0c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_rx_irq_handler` | 0x105ba610 | 0x104e5c48 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_intersys_get_wakeup_flag` | 0x105ba734 | 0x104e5d6c | exact | exact | same | PROVEN | identical (relocations only) |
| `park_dev_info_exchange_msg` | 0x10761524 | - | no reliable anchor | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `is_factory_bt_name_available` | 0x10762e58 | 0x1069dad4 | found by fuzzy 3/5 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `send_next_transport_fragment.isra.0` | 0x1076b414 | 0x106a7228 | found by fuzzy 7/7 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `gatt_send_data_done` | 0x1076f068 | 0x106aaf6c | exact | exact | same | PROVEN | identical (relocations only) |
| `on_advertising_start_cb` | 0x107703e4 | 0x106ac1f4 | found by strings(10 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `gatt_conn_param_on_data_activity` | 0x10772cb4 | 0x106af6c4 | exact | exact | same | PROVEN | identical (relocations only) |
| `build_adv_packet` | 0x10832460 | 0x108a05d8 | exact | fuzzy | same | PROVEN | identical (relocations only) |
| `build_scan_rsp_packet` | 0x108324c0 | 0x108a0638 | found by fuzzy 14/16 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `start_ble_advertising` | 0x108325a8 | 0x108a0720 | found by strings(36 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `bt_avrcp_control_set_volume` | 0x109fd8ea | - | no reliable anchor | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |

### Codec, microphones, DSP, capture path

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_cmu_codec_dma_ack_select` | 0x1039b4 | 0x103abc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_codec_clock_enable` | 0x1039f0 | 0x103af8 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_codec_clock_disable` | 0x103a58 | 0x103b60 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_codec_reset_set` | 0x103a7c | 0x103b84 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_codec_reset_clear` | 0x103a94 | 0x103b9c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_dsp_clock_enable` | 0x103dcc | 0x103ed4 | call sites and instructions | multi | same | PROVEN | Reads `0x40080000` and returns. Reset handling performs the CMU writes. (stock-audio part 1, PROVEN) |
| `hal_cmu_dsp_reset_clear` | 0x103e54 | 0x103f5c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_dsp_cpu_reset_clear` | 0x103eb4 | 0x103fbc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_codec_bth_clock_enable` | 0x104d94 | 0x104e9c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_iomux_set_dig_mic` | 0x1066a4 | 0x1067dc | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psram_dyn_freq_select` | 0x10ac80 | 0x10ade8 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_codec_clock_buf_config` | 0x10e274 | - | copy (caller) | multi | same | PROVEN | identical code |
| `pmu_codec_mic_bias_noremap_enable` | 0x10fb28 | 0x10fc90 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_codec_mic_bias_set_volt` | 0x10fc18 | 0x10fd80 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_rs_adc_freq_config` | 0x10fdfc | 0x10ff64 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_gpio_pin_dir` | 0x110f6c | 0x1110d4 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_psc_ana_enable` | 0x113010 | 0x1131e0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_get_freq` | 0x114268 | 0x1144ec | exact | exact | same | PROVEN | identical (relocations only) |
| `rpmsg_virtio_get_tx_payload_buffer` | 0x12a530 | 0x12ac28 | exact | exact | same | PROVEN | identical (relocations only) |
| `rptun_ops_ap2dsp_start` | 0x12beb4 | 0x12c5ac | exact | exact | same | PROVEN | identical (relocations only) |
| `addr_remap_cpu_to_dev_internal` | 0x12e4f0 | 0x12ec4c | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_usbpll_codec_clock_buf_config` | 0x10191270 | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_psc_bth_enable` | 0x10194e38 | - | copy (caller) | multi | same | PROVEN | identical code |
| `hal_psc_codec_enable` | 0x10194ef0 | 0x10194ef0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_codec_disable` | 0x10194f64 | 0x10194f64 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_psc_sys_dsp_enable` | 0x10195330 | 0x10195330 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_bth_clock_enable` | 0x101958e4 | 0x101958e4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_bth_reset_clear` | 0x10195944 | 0x10195944 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_periph_dma_cfg3_req_init` | 0x10195aac | 0x10195aac | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_main_module_init` | 0x10195dd0 | 0x10195dd0 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::smf_device_stop_intcodec` | 0x1054e4b4 | 0x10479480 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::smf_device_start_intcodec` | 0x1054e594 | 0x10479560 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::set_cpu_freq` | 0x1055077a | 0x1047b746 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::ShmFifoElement::receiveFrame` | 0x10562ea8 | 0x1048de78 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::ssvc::StreamServer::Remove` | 0x1056cff8 | 0x10497fc8 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::ssvc::StreamClient::Start` | 0x1056e864 | 0x10499834 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf::ssvc::StreamClient::Stop` | 0x1056ec98 | 0x10499c68 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf_ics_sync_ready` | 0x10570b34 | 0x1049bb04 | call sites and instructions | multi | same | PROVEN | Relocations only. The AP still waits for HiFi4, APC1 and BTH in that order. (stock-audio part 1, PROVEN) |
| `dsp_wdt_irq_handler` | 0x1059d9e4 | 0x104c8c3c | exact | exact | same | PROVEN | identical (relocations only) |
| `dsp_hifi4_ipc_open` | 0x1059dbd4 | 0x104c8e2c | exact | exact | same | PROVEN | identical (relocations only) |
| `codec_int_open` | 0x105ab0e0 | 0x104d65a0 | exact | exact | same | PROVEN | identical (relocations only) |
| `analogext_aud_adc_chan_init` | 0x105af480 | 0x104da940 | exact | exact | same | PROVEN | identical (relocations only) |
| `analog1700_aud_osc_clk_enable` | 0x105b0038 | 0x104db4f8 | exact | exact | same | PROVEN | identical (relocations only) |
| `analog_aud_freq_pll_config` | 0x105b04e4 | 0x104db9a4 | exact | exact | same | PROVEN | identical (relocations only) |
| `analog_aud_pll_open` | 0x105b0614 | 0x104dbad4 | exact | exact | same | PROVEN | identical (relocations only) |
| `analog_open` | 0x105b0b54 | 0x104dc014 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_set_adc_gain_value` | 0x105b272c | 0x104ddbec | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_set_adc_down.isra.0` | 0x105b2d5c | 0x104de21c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_adc_set_div` | 0x105b3100 | 0x104de5c0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_open` | 0x105b374c | 0x104dec0c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_close` | 0x105b3a14 | 0x104deed4 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_stop_stream` | 0x105b3b6c | 0x104df02c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_start_interface` | 0x105b3dac | 0x104df26c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_setup_stream` | 0x105b49c0 | 0x104dfe80 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_codec_stop_interface` | 0x105b5c70 | 0x104e1130 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_dma_init_desc` | 0x105b6f10 | 0x104e23d0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_dma_sg_2d_start` | 0x105b7060 | 0x104e2520 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_dma_get_chan` | 0x105b74cc | 0x104e298c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_dma_open` | 0x105b78c8 | 0x104e2d88 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_algo_set_up_mode` | 0x1061111c | 0x10555d44 | call sites and instructions | fuzzy | diagnostics | PROVEN | Three logging line numbers change. The live mode 2/3 Set still uses the stream-ID range check, which permits Set before Add. (stock-audio part 2, PROVEN) |
| `rayneo_algo_up_auth2hifi` | 0x106111e8 | 0x10555e78 | call sites and instructions | fuzzy | changed | PROVEN | Mode 6 now targets `0x1e`. Mode 7 sends challenge/SET to `0x1c` and status goes to `0x1d` through `0x10555ee4`. (stock-audio part 1, PROVEN) |
| `bes_global_shmem_get_audio_syslogbuffer` | 0x1087979c | 0x109259a8 | exact | exact | same | PROVEN | identical (relocations only) |
| `smf_media_audio_recorder_buffer_start` | 0x108ab53c | 0x1095b384 | call sites and instructions | fuzzy | changed | PROVEN | Initializes per-graph counters and adds clock reporting and cleanup changes. Keeps the `0x12` Add wait and 192 MHz vote. `0x1095b250` is URL start. (stock-audio part 2, PROVEN) |
| `smf_media_audio_recorder_voice_rec_start` | 0x108ab86c | 0x1095b6e8 | call sites and instructions | fuzzy | changed | PROVEN | Adds count, arming and cleanup changes. Still opens `0x14` and has the same PCM fallback. (stock-audio part 2, PROVEN) |
| `smf_media_audio_recorder_stop` | 0x108ab9a0 | 0x1095b820 | call sites and instructions | fuzzy | changed | PROVEN | Adds clock reporting and updated source cleanup. (stock-audio part 2, PROVEN) |
| `smf_media_audio_input_config` | 0x108ac0a8 | 0x1095c014 | call sites and instructions | fuzzy | changed | PROVEN | Moves the shared mode byte, adds managed-source start and auth callbacks. The old candidate `0x1095be66` is a different audio function. (stock-audio part 2, PROVEN) |
| `smf_media_audio_recorder_callback` | 0x108ac5a8 | 0x1095c504 | call sites and instructions | fuzzy | changed | PROVEN | An armed per-graph count before socket send replaces the global send-attempt count. (stock-audio part 2, PROVEN) |
| `smf_media_graph_prepare` | 0x108acab4 | 0x1095ca70 | call sites and instructions | fuzzy | diagnostics | PROVEN | Nine log-line immediates differ after relocation. (stock-audio part 2, PROVEN) |
| `smf_media_ids_stop_all` | 0x108ad678 | 0x1095d9dc | call sites and instructions | fuzzy | changed | PROVEN | Uses locks and per-ID ownership. A stop failure can still end traversal early. (stock-audio part 2, PROVEN) |
| `venus_vad_prepare_record` | 0x108afc8c | 0x10960174 | exact | exact | same | PROVEN | identical (relocations only) |
| `venus_vad_prepare_ready` | 0x108afc9e | 0x10960186 | exact | exact | same | PROVEN | identical (relocations only) |
| `venus_select_capture_stream` | 0x108afcac | 0x10960194 | call sites and instructions | exact | changed | PROVEN | Modes 0–8 map to `1d 1d 1c 1c 1d 64 1e 1c 1d` (hex), then default to `0x3a`. The raw override table is unchanged. (stock-audio part 2, PROVEN) |
| `board_reset` | 0x108c56e4 | 0x109754ec | exact | exact | same | PROVEN | identical (relocations only) |
| `mic_ldo_enable_driver_open` | 0x108d9d04 | 0x1098ae74 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_audio_load_dll_to_buf` | 0x108dcdf0 | 0x10995f40 | call sites and instructions | fuzzy | diagnostics | PROVEN | Six log-line constants change. Both versions require positive size within capacity and a full `fread`. (stock-audio part 4, PROVEN) |

The DSP open at `0x1059da14` → `0x104c8c6c` changes four assertion line numbers. Its close and watchdog counterparts are `0x104c8e08` and `0x104c8c3c`, with relocation-only changes. The HiFi4 image and wakeup DLL are byte-identical. The 1.0.7.22 audio-service entry `0x10996064` changes later initialization and keeps the staging calls and addresses. (stock-audio part 1, PROVEN) [DSP startup comparison](stock-audio/part1-dsp-start.md#6-10722-comparison)

`smf_media_ids_start_with_auth` at `0x1095dab8` routes `0x1c–0x1e` through `0x1095bc68` and `0x64` through its own auth callback at `0x1095bc5c`. The managed source group also covers `0x61`. It releases the previous source with a one-second deadline before starting the next, via `0x1095d85c` and the callbacks at `0x1095d6b4`. The new `0x1e` graph uses four air inputs and a mono output, and Translate reopens when crossing mode 6 (`0x1067d6a2–0x1067d736`). On-device stereo/VAD coexistence remains open. (stock-audio part 2, PROVEN) (stock-audio part 2, UNKNOWN) [Capture comparison](stock-audio/part2-capture.md#8-changes-in-stock-10722)

The BTH switch and its diagnostic already exist in 1.0.4.12. The 1.0.7.22 BTH adds command 4 for authentication status (`0x2c054464` → AP receive `0x1051786c`), and its VAD DLL adds the status-report import. Both releases keep BTH `0x18/0x62`, HiFi4 Ready `0x1b` and direct VAD record `0x61`. The new Ready path and worker at `0x1095e9e0` and `0x10514640` add stream coordination. (stock-audio part 3, PROVEN)

`syncElevocVadTarget` (`0x107ef4e4` → `0x107d0140`) adds pending/outcome tracking and reporting. `startMfiWakeupPreroll` (`0x106b88d8` → `0x105b68bc`) adds an availability check and retains the 50 × 240-byte ring. Both entry points were already present in 1.0.4.12. (stock-audio part 3, PROVEN) [Wake comparison](stock-audio/part3-wake-word.md#8-10722-differences)

### Display, pixel supply, panel

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `pmu_boot_cause_init` | 0x10190774 | 0x10190778 | exact | exact | same | PROVEN | identical (relocations only) |
| `display_get_temp_cmd_handler` | 0x1073c0d8 | 0x1064a7b4 | exact | exact | same | PROVEN | identical (relocations only) |
| `adc_service_get_hardware_version` | 0x1074d164 | 0x105548e4 | exact | exact | same | PROVEN | identical (relocations only) |
| `iv_panel_pin_init` | 0x1074f980 | 0x10687420 | hand | none | same | LIKELY | same size class; not read line by line |
| `iv_panel_power_on` | 0x1074f9b8 | 0x10687458 | hand | none | same | PROVEN | reset low, 1.8 V, 1.2 V, reset high/low/high with the same delays |
| `iv_panel_screen_off` | 0x1074fa14 | 0x106874b4 | hand | none | same | PROVEN | pixel supply off, 1 ms, 1.8 V off, 1 ms, 1.2 V off, 1 ms, resets low, chip selects low |
| `iv_lcdc_power_on` | 0x1074fbac | 0x106878a8 | hand | fuzzy | same | LIKELY | same size, constants equal apart from line numbers |
| `iv_lcdc_init_reg` | 0x1074ffa0 | 0x10687ddc | hand | fuzzy | same | LIKELY | immediates equal apart from log line numbers and two extra "mov #1"; tables behind pointers not compared; ours: display.c lcdc_setup() tables |
| `iv_panel_screen_on` | 0x10750b30 | 0x106889a0 | hand | fuzzy | same | LIKELY | same size, constants equal apart from line numbers |
| `iv_lcdc_init` | 0x10750cb8 | 0x10688768 | found by strings(6 votes) | none | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `iv_rst_off` | 0x10750ed6 | - | copy | multi | same | LIKELY | identical code |
| `iv_lcdc_restrict_pixel_current` | 0x10751e94 | 0x10689cd4 | exact | exact | same | PROVEN | identical (relocations only) |
| `iv_lcdc_restrict_right_pixel_current` | 0x10751ebc | 0x10689cfc | exact | exact | same | PROVEN | identical (relocations only) |
| `iv_lcdc_check_pwr_on` | 0x10751f88 | 0x10689dc8 | exact | exact | same | PROVEN | identical (relocations only) |
| `iv_lcdc_set_lum_calibration` | 0x107522ac | 0x1068a0ec | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_lcdc_panel_init` | 0x10754b9c | 0x1068d230 | hand | fuzzy | same | PROVEN | same order (LCDC power on, init, memory, pan display, low power, first frame, 1000 ms wait); one added call sets a "boot logo shown" flag |
| `rayneo_lcdc_qspi_init` | 0x1075509c | 0x1068d734 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_display_split_depth_shift.constprop.0` | 0x1075580c | 0x1068de24 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_fb_update_disp_config` | 0x10756b68 | 0x1068f4c8 | found by fuzzy 36/42 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo_fb_check_panel` | 0x10757074 | 0x1068f778 | found by strings(2 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `max77713_en` | 0x10822dc4 | 0x1088f6a4 | exact | exact | same | PROVEN | identical (relocations only) |
| `max77713_disbale` | 0x10822df4 | 0x1088f6d4 | exact | exact | same | PROVEN | identical (relocations only) |
| `max77713_driver_init` | 0x10822e10 | 0x1088f6f0 | exact | exact | same | PROVEN | identical (relocations only) |
| `_assert` | 0x108b4fc0 | 0x1096408c | exact | exact | same | PROVEN | identical (relocations only) |

### NOR and NAND commands, file systems

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_norflash_erase_int` | 0x10095c | 0x100a64 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_norflash_write_int` | 0x100a84 | 0x100b8c | exact | exact | same | PROVEN | identical (relocations only) |
| `_norflash_open` | 0x100bec | 0x100cf4 | hand | fuzzy | same | PROVEN | identical; two assert line numbers only |
| `hal_norflash_get_id` | 0x100f88 | 0x101090 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_norflash_sleep` | 0x1014ac | 0x1015b4 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflaship_write_txfifo_cont` | 0x1016b4 | 0x1017bc | exact | exact | same | PROVEN | identical (relocations only) |
| `norflaship_write4_txfifo_cont` | 0x1016dc | 0x1017e4 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflaship_cs1_samdly` | 0x101d74 | 0x101e7c | exact | exact | same | PROVEN | identical (relocations only) |
| `norflaship_rclk_dly_disable` | 0x101dc8 | 0x101ed0 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflash_pre_operation_suspend` | 0x102328 | 0x102430 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflash_post_operation_suspend` | 0x1023b4 | 0x1024bc | exact | exact | same | PROVEN | identical (relocations only) |
| `norflash_status_WIP_1_wait` | 0x1025d8 | 0x1026e0 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflash_match_chip` | 0x102e20 | 0x102f28 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflash_erase` | 0x102e70 | 0x102f78 | exact | exact | same | PROVEN | identical (relocations only) |
| `norflash_write` | 0x102f84 | 0x10308c | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_flash1_set_freq` | 0x104488 | 0x104590 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_cmu_sys_flash1_io_enable` | 0x101958c0 | 0x101958c0 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_iomux_set_flash2_qspi` | 0x1019600c | 0x1019600c | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_program_load` | 0x1058be84 | 0x104b716c | hand | fuzzy | same | PROVEN | NAND commands and sequence identical (two line numbers); new calls to a page-cache/trace hook 0x10976b68 |
| `nandflash_read_reg_ex.constprop.0.isra.0` | 0x1058c09c | 0x104b7384 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_program_execute` | 0x1058c13c | 0x104b7630 | hand | none | same | PROVEN | 0x10, busy wait, OIP wait, status bit 3 -> -0x14: identical; hook calls before and after |
| `nandflash_erase_raw_block` | 0x1058c164 | 0x104b75c8 | hand | none | same | PROVEN | die select, 0x06, 0xD8 (row = block << 6), busy, OIP, status bit 2 -> -0x13: identical; hook calls before and after |
| `nandflash_write_reg.constprop.0.isra.0` | 0x1058c1f2 | 0x104b7470 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_set_block_protection.constprop.0` | 0x1058c31c | 0x104b759c | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_start_page_read` | 0x1058c348 | 0x104b7678 | hand | fuzzy | same | LIKELY | command 0x13 with the same order; body reorganised, not read line by line |
| `nandflash_raw_block_is_bad` | 0x1058c418 | 0x104b7954 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_read_raw_page` | 0x1058c494 | - | hand | fuzzy | same | LIKELY | read-from-cache command 0xEB still the only one sent (7.22 0x104b78ca); function not delimited |
| `nandflash_write_page_offset` | 0x1058c714 | 0x104b7a68 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_mark_bad_block` | 0x1058c8d4 | 0x104b7c28 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_sleep` | 0x1058cb14 | 0x104b7d14 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_open` | 0x1058cbec | 0x104b7df8 | hand | fuzzy | same | PROVEN | controller setup identical (source clock 7, divider 8, sample delay 4, idle IO direction); one added call to the page-cache hook (invalidate all) |
| `littlefs_stat` | 0x1086e868 | - | no reliable anchor | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `bes_nand_initialize` | 0x108c69b0 | 0x10976de8 | found by strings(5 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `nand_map_get_valid_phys_block` | 0x108f6088 | 0x10997820 | exact | exact | same | PROVEN | identical (relocations only) |
| `nandflash_mount_all_partitions` | 0x108f7b5c | 0x109992ec | exact | exact | same | PROVEN | identical (relocations only) |
| `bbt_set` | 0x10960e14 | 0x109b9474 | exact | exact | same | PROVEN | identical (relocations only) |
| `nand_crc32` | 0x10960e2c | - | copy (caller) | multi | same | PROVEN | identical code |
| `nand_map_get_part_map` | 0x10960ea4 | 0x109b9560 | exact | exact | same | PROVEN | identical (relocations only) |
| `nand_map_load` | 0x10960ef0 | 0x109b95ac | found by strings(2 votes) | none | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `nand_map_init_default` | 0x1096128c | 0x109b9a38 | found by fuzzy 15/24 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `aes_gen_tables` | 0x109613e0 | 0x108fa508 | exact | none | same | PROVEN | identical (relocations only) |

### Crown, light sensor, LED, pins at start

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_i2c_mst_read` | 0x1095b0 | 0x109718 | exact | exact | same | PROVEN | identical (relocations only) |
| `_amp_pmu_efuse_read_handler` | 0x10c150 | 0x10c2b8 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_get_ldo_dig_calib_value` | 0x10f228 | 0x10f390 | exact | exact | same | PROVEN | identical (relocations only) |
| `pmu_dig_get_target_volt` | 0x1137ac | 0x113a30 | exact | exact | same | PROVEN | identical (relocations only) |
| `hal_pmu_get_efuse` | 0x114174 | 0x1143f8 | exact | exact | same | PROVEN | identical (relocations only) |
| `neck_monitor_rpmsg_ap_init` | 0x106aff88 | 0x10697e04 | exact | exact | same | PROVEN | identical (relocations only) |
| `light_manager_thread_entry` | 0x10743a50 | 0x10674db0 | exact | exact | same | PROVEN | identical (relocations only) |
| `light_message_callback` | 0x107479e4 | 0x10678ce0 | found by strings(3 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `update_brightness_timer_cb` | 0x10747cdc | 0x10679178 | found by strings(2 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `w1160_light_scene_from_lux` | 0x1081d9b8 | - | copy | multi | same | LIKELY | identical code |
| `w1160_driver_uorb_init` | 0x1081da74 | 0x10884010 | found by strings(3 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `w1161_read_light` | 0x1081dc3c | - | no reliable anchor | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `w1160_thread` | 0x1081dd6c | - | no reliable anchor (weak candidate 0x1088440c) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo_wheel_read` | 0x108207fc | 0x10889818 | found by strings(2 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `board_late_initialize` | 0x10879480 | 0x10925628 | hand | fuzzy | DIFFERENT | PROVEN | new at the start, when the IO expander is there: pins 4, 5 (I2C bus 0) and 0x51 (crown sensor reset) written low, pins 4 and 5 reconfigured (0x14004/0x14005), pin 0x51 output, 150 ms, pin 0x51 high, 150 ms. Pins 0x1a/0x1b/0x0d part unchanged; ours: input.c (crown sensor reset and supply), power.md section 5 pins; fix: yes: LIKELY crown-sensor / bus recovery at start |
| `aw21104_init` | 0x108da344 | 0x1098b1d8 | found by strings(22 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `mixo_ots_hardware_reset` | 0x108dc660 | 0x10995190 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_mixo_ots_init` | 0x108dc700 | 0x10995230 | exact | exact | same | PROVEN | identical (relocations only) |
| `mixo_ots_init` | 0x1095c388 | - | hand | fuzzy | different | UNKNOWN | message "Failed to detect OTS sensor on I2C1 or I2C0" became "... on the probed I2C ports"; chip IDs 0xA1/0xC1 unchanged; not read further; ours: input.c crown sensor probe |

### Motion sensor

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_iomux_set_sys_i2c1` | 0x106828 | 0x106960 | exact | exact | same | PROVEN | identical (relocations only) |
| `fac_data_register` | 0x1054857c | 0x10473534 | exact | exact | same | PROVEN | identical (relocations only) |
| `parse_float_array` | 0x106b0b84 | 0x10698a00 | exact | exact | same | PROVEN | identical (relocations only) |
| `neck_posture_manager_ap_init` | 0x106b0c48 | 0x10698ac0 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::service::launcher::SysStateMonitor::notifyHeadUpDownEvent` | 0x106dd4a8 | - | no reliable anchor (weak candidate 0x105e4270) | none | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `action_disable_imu` | 0x1077fc10 | 0x1069550a | found by strings(6 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |

### OTA transfer and app-level services (facts for ota_stage.c, ota_receive.c, boot docs)

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `ota_flag_write_word` | 0x1019652c | 0x10196574 | exact | exact | same | PROVEN | identical (relocations only) |
| `ota_nand_resource_get_active_slot` | 0x10196580 | 0x101965c8 | exact | exact | same | PROVEN | identical (relocations only) |
| `sys_otaMode_enter` | 0x105c1ddc | 0x104ed484 | exact | exact | same | PROVEN | identical (relocations only) |
| `?` | 0x1080a6a0 | - | no reliable anchor (weak candidate 0x1085b650) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `?` | 0x1080a854 | 0x10857c7c | exact | exact | same | PROVEN | identical (relocations only) |
| `?` | 0x1080b0a4 | 0x10857d00 | exact | exact | same | PROVEN | identical (relocations only) |
| `?` | 0x1080b2d0 | 0x1085821c | exact | exact | same | PROVEN | identical (relocations only) |
| Recovery manifest filter | 0x1080bb38 | 0x10863878 | call sites and instructions | exact | changed | PROVEN | Rebuilt for specially rooted paths and delete records. The earlier candidate `0x10858cd0` is a string destructor. (stock-audio part 5, PROVEN) |
| `?` | 0x1080c1f4 | 0x10858ed4 | exact | exact | same | PROVEN | identical (relocations only) |
| `?` | 0x1080c250 | - | no reliable anchor (weak candidate 0x10867136) | exact | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `?` | 0x1080c5e8 | - | no reliable anchor (weak candidate 0x10858964) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| Adoption worker | 0x1080d8dc | 0x108603a0 | call sites and instructions | fuzzy | changed | PROVEN | Changes adoption/cleanup after success. The standalone backup copy counterpart remains open. (stock-audio part 5, PROVEN) (stock-audio part 6, UNKNOWN) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::armPeerR` | 0x1080e47c | 0x1085a654 | found by fuzzy 12/17 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::writeOta` | 0x1080f138 | 0x1085b650 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_ota_validation_notify_system_health_ready` | 0x1080f828 | 0x1085bd80 | found by fuzzy 3/3 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::verifyCu` | 0x1080fbd0 | 0x1085c15c | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::verifyFi` | 0x1080fcc4 | 0x1085c250 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::prepareN` | 0x10810070 | 0x1085c584 | call sites and instructions | fuzzy | changed | PROVEN | Adds telemetry and sized path helpers. The three-way keep/copy/download decision and switch rule remain at `0x1085c776–0x1085c848`. (stock-audio part 5, PROVEN) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::writeSta` | 0x108102d8 | 0x1085c868 | call sites and instructions | fuzzy | changed | PROVEN | Changes manifest object/array error handling and keeps the output fields and own-path exclusion. (stock-audio part 5, PROVEN) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::doOtaReb` | 0x1081076c | 0x108601f8 | call sites and instructions | none | changed | PROVEN | Adds state and package gates before the same reboot request at `0x108602de`. (stock-audio part 5, PROVEN) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::prepareO` | 0x10810d94 | 0x1085f8f4 | call sites and instructions | exact | changed | PROVEN | Adds a NAND-space gate and an alternate cache path for specially rooted resources. The ordinary path still calls the planner and writes the recovery manifest. (stock-audio part 5, PROVEN) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::notifyOt` | 0x108116f4 | - | no reliable anchor (weak candidate 0x1085d91c) | none | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::sendGlas` | 0x10811ca0 | 0x1085dfb0 | found by strings(5 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleGe` | 0x10811f0c | - | no reliable anchor (weak candidate 0x1085e324) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleGe` | 0x10811ffc | - | no reliable anchor (weak candidate 0x10684c70) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleSt` | 0x108124b8 | 0x1085ed34 | found by strings(2 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::requestS` | 0x10812804 | 0x1085e9bc | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::sendGoTo` | 0x10812940 | 0x108605c8 | found by strings(2 votes) | none | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handlePe` | 0x10812c00 | - | no reliable anchor (weak candidate 0x1085f228) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleGe` | 0x10812f80 | 0x108677b8 | found by strings(3 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleGl` | 0x10813c4c | - | no reliable anchor (weak candidate 0x1085f5a8) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleGe` | 0x108145cc | 0x10861104 | found by strings(3 votes) | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleSt` | 0x108155f0 | - | no reliable anchor (weak candidate 0x10862644) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::handleSy` | 0x108158d0 | - | no reliable anchor (weak candidate 0x10861ff8) | fuzzy | not found | UNKNOWN | strings and code rebuilt; no candidate good enough to compare |
| `rayneo::service::ota_transfer::OtaTransferRnLinkMsgProcessor::armOtaVa` | 0x10815c60 | 0x108624c8 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_ota_validation_request_rollback` | 0x108195e4 | 0x10869014 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo_ota_validation_confirm` | 0x10819690 | 0x1086910c | exact | exact | same | PROVEN | identical (relocations only) |
| `otaboot_cmd_usage` | 0x1096d8c8 | 0x109c0e50 | exact | exact | same | PROVEN | identical (relocations only) |
| `rayneo::app::ota::ViewManager::setLongPressReset` | 0x1099ecc8 | 0x109e0638 | found by fuzzy 3/5 | fuzzy | not read | UNKNOWN | code differs (app level, rebuilt); not compared instruction by instruction |

### Other

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | what changed, our file, fix |
|---|---|---|---|---|---|---|---|
| `hal_fast_sys_timer64_get` | 0x12f436 | 0x12fb8e | exact | exact | same | PROVEN | identical (relocations only) |

### Extra rows (named in the task, not by address in our files)

| function | 1.0.4.12 | 1.0.7.22 | how | 7.15 | result | mark | note |
|---|---|---|---|---|---|---|---|
| `pmu_module_set_volt` (VUSB, vsensor levels) | 0x10e690 | 0x10e7f8 | exact | exact | same | PROVEN | identical incl. jump table |
| `syspll_set_dig_div` | 0x10190a04 | 0x10190a08 | hand | - | same | PROVEN | one assert line number |
| `pmu_config_dcdc` | 0x10191394 | 0x10191394 | hand | - | same | PROVEN | one assert line number |
| `check_sysfreq_boost` | 0x12f354 | 0x12fabc | hand | same as 7.22 | DIFFERENT | PROVEN | see difference 8 |
| `hal_cmu_wdt_sleep`, `hal_cmu_wdt_wakeup`, `hal_wdt_stop`, `hal_wdt_wakeup` | 0x103f9a, 0x103fb8, 0x105c1430, 0x105c14fe | 0x1040a2, 0x1040c0, 0x104ecad8, 0x104ecba6 | exact | exact | same | PROVEN | `hal_wdt_sleep` 0x105c14f6 only calls the first |
| radio analog tables (`btdrv_rf_register_init`) | 0x18296fc6, 0x18296da4 | present byte for byte | content | present | same | PROVEN | 544 + 364 bytes |
| vendor commands (`btdrv_hciprocess`) | 0x182967a0 | 0x181db488 | hand | - | same | PROVEN | 40 entries with parameters |
| retained registers (`btdrv_hci_set_poweron_reg`) | 0x1829662c | 0x181db314 | hand | - | same | PROVEN | 512 bytes |
| NOR chip table, entry 6 = c8 63 17 (`norflash_match_chip`) | 0x20100b60 / 0x201009d4 | 0x20100b60 / 0x201009d4 | hand | same | same | PROVEN | 41 descriptors equal apart from function pointers |

