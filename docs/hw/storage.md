# Storage: NAND, block map, file systems, staging of a package

For `firmware-rewrite/bsp/storage.c|h` and `bsp/ota_stage.c|h`. The boot chain, the installer, the validation block and
the recovery request are in `../BOOT-AND-ROLLBACK.md` (below: BOOT); only what storage adds is here.

Addresses: stock AP 1.0.4.12 (`nuttx_ap.bin`, SHA-256 53afdf52…) unless marked OTA22 = the recovery image of 1.0.7.22.

- **PROVEN**: read in that binary's code or data, or seen in a run of it.
- **LIKELY**: fits everything seen, one step not shown.
- **UNKNOWN**: not shown.

Nothing here was run on the real glasses.

## 1. Rules the code keeps

1. Read-only by default. The chip is changed only if **`boot_may(STORAGE_WRITES)`** says yes: a build with `--nand-writes`, or a trial image that is
   stuck (`boot_stuck()`, `boot.md`): its requests for the old firmware led nowhere, and an update is its only way out. It is asked again at every
   program and erase, in `write_enable()`, the one place that sends the write enable 06; and before that when the chip's own protection is to be
   lifted, before `nand_data` is unmounted, and when the phone starts an update, hands over the list, or the installer is to be started.
   An image that stays and has no `--nand-writes` does not contain the code at all. A trial image does.
2. Where writing is allowed, only `nand_data` is writable, only between `storage_data_writable(true)` and `(false)`; outside
   that the chip is protected. `nand_ota`, the resources and the fonts answer -EROFS always, stuck or not.
3. Nothing formats a file system. Physical block 0 (the block map) is never erased. A map that had to be rebuilt in RAM is
   never saved, and then nothing can be written at all.
4. The stager writes only `/mnt/nand_data/ota`. The manifest, which is what makes the recovery act, is written last.
5. NOR is only read: the resource slot word 0x30188044 and the validation word 0x30188020/24. Factory and calibration data
   (NOR 0x30ffc000) are never touched, not even read.

## 2. The chip and its controller

| fact | source | mark |
|---|---|---|
| SPI NAND, ID C8 81 C8 (GigaDevice), 128 MiB: 1024 blocks x 64 pages x (2048 + 128) bytes | descriptor 0x1829630c; `nandflash_open` 0x1058cbec compares the ID | PROVEN for the numbers; part name GD5F1GM7RE LIKELY |
| on-chip ECC, B0 bit 4; result in C0 bits 5:4, value 2 = beyond repair | `nandflash_open`, page load 0x1058c348 | PROVEN |
| bad mark = first spare byte (column 0x800) of page 0 or 1 not 0xff, or that page beyond ECC | 0x1058c418 | PROVEN |
| stock writes no spare bytes except the bad mark | write page 0x1058c714, mark 0x1058c8d4 | PROVEN |
| controller 2 at 0x40198000, chip buffer visible at 0x34000000 | primitives 0x1016b4..0x101de0 | PROVEN |

Registers as used (names ours): 0x00 command (`op | address<<8`, or with receive `op | 0x100 | count<<13`); 0x04 mode (bit 0 =
argument bytes come from the FIFO, 24:12 = their count); 0x08 TX; 0x0c status (bit 0 busy, bit 3 RX empty, 8:4 RX count,
13:9 free TX entries); 0x10 RX; 0x14 timing (bit 4 quad, bit 5 dual, 15:12 sample delay, 23:16 divider); 0x18 FIFO clear (1 RX,
2 TX); 0x1c (bit 0 NAND, bit 1 / 2 DMA TX / RX, 8:4 and 13:9 thresholds); 0x20 bits 23:16 the read command behind the
window; 0x34 bits 21:18 idle direction of the pads; 0x44 address bytes.

Start, in stock's order, as in `chip_open()`:

1. Clocks and pads: 0x40000010 = 1<<21; `hal_cmu_flash2_io_enable` 0x101958c0: 0x40080154 |= 0x800000; pads 0x1019600c:
   0x40086008 low 24 bits = 0x777777, 0x40086064 and 0x4008606c bits 13:8 = 0; 0x40000000 = 1<<29; out of reset 0x40000048 = 1<<21,
   0x40000038 = 1<<29.
2. Controller to NAND, no DMA, thresholds 8 and 4.
3. Slow clock (0x104488, index 7: 0x40000060 = 0, 0x40000064 = 0x08f80000), divider 8, delay 4; FF, 500 µs; 9F must say C8 81 C8.
4. Fast clock (index 0xf: 0x100000 / 0x08c80000), divider 2; delays 2..9 are tried, the middle of the first good run is taken.
5. A0: stock clears the protection (0x1058c31c). **Ours sets it** unless `nand_data` is writable.
6. B0 |= 1 (quad), window command 6B, B0 |= 0x10 (ECC), one dummy byte.

The supply needs nothing from us: the AP raises three pins before the NAND (`board_later_pre_init` 0x1087901c: 0x1a, 0x1b, 0x0d),
but OTA22 raises none (its counterpart 0x100a25ee returns at once) and mounts the NAND (PROVEN in code). Both ask for the top
system clock during this start only (`hal_sysfreq_req(0x1a, 0x13)`, AP 0x10879548, OTA22 0x100a2678).

**Which clock, and the second PLL.** `hal_cmu_flash2_set_freq` (0x104488) selects the source with bits 27 and 23..19 of 0x40000060 (set) and
0x40000064 (clear), PROVEN in code:

| index | set | clear | who |
|---|---|---|---|
| 0..7 | 0 | 0x08f80000: **no bit of the field left** | stock while it identifies the chip; **ours, always** |
| 8..11 | 0x00200000 | 0x08d80000 | nobody |
| 12..15 | 0x00100000 | 0x08c80000 | stock's working clock (index 0xf) |
| 16..19 | 0x00c00000 | 0x08080000 | nobody |

Stock's AP starts a second PLL that the second stage leaves off (`hal_psc_usbpll_enable` 0x10195248, `boot.md` section 2). Whether the 12..15 source
comes from it is **UNKNOWN**. LIKELY not: the recovery works on the same source, and there that PLL's domain is powered only by
a USB PHY function (0x10044c48), which nothing but a pointer in the USB code refers to (0x100563a0). We do not start the PLL and do not
depend on the answer: `STORAGE_FAST_CLOCK` is 0, the driver stays on the first row with divider 8 and delay 4, and
`storage_status.slow` is 1. The host tests check that no bit of the field is ever set then. With `STORAGE_FAST_CLOCK=1` it takes stock's working clock
and falls back to the first row if the controller does not finish or the data is wrong.

Operations, stock function → ours: page to buffer 0x1058c348 → `page_load`; read 0x1058c494 → `page_read`; program load
0x1058be84 and execute 0x1058c13c → `page_program`; erase 0x1058c164 → `block_erase`; features 0x1058c09c / 0x1058c1f2 →
`feature_get` / `feature_set`; bad mark 0x1058c418 / 0x1058c8d4 → `block_marked_bad` / `block_mark_bad`.

## 3. Partitions and the block map

| partition | logical blocks | mount point | spare pool |
|---|---|---|---|
| `nand_font` | 1..160 | /mnt/nand_font (read-only in stock too) | 1014..1023 |
| `nand_res_a` | 161..240 | /mnt/nand_resource, or ..._backup if slot B is active | 1014..1023 |
| `nand_ota` | 241..384 | /mnt/nand_ota, the rollback package | 1014..1023 |
| `nand_res_b` | 385..464 | the other one | 1014..1023 |
| `nand_data` | 465..1003 | /mnt/nand_data | 1004..1013 |

Table 0x18321064, PROVEN. The active slot is the NOR word 0x30188044 (0x5a5a5a5a = B).

**The map** (PROVEN: 0x10960e14..0x109613e0, OTA22 0x100b6c14..): physical block 0 holds 32 slots of two pages. A table:

| offset | content |
|---|---|
| 0x000 | magic 0x4e414e44, version 2, sequence, checksum over the 4096 bytes with this field as 0 (below), blocks 1024, partitions 5, two zero words |
| 0x020 | five partition rows of 24 bytes: name[12], first, count, two bytes that are 1 for `nand_data` only, zeros |
| 0x098 | two spare pools: first, count, used, 0. Pool 0 = 1014 + 10, pool 1 = 1004 + 10 |
| 0x0a8 | bad bits, 1024 |
| 0x128 | physical block of logical 1..1003, u16 each; rest 0xff |

**The checksum is not CRC-32.** `nand_crc32` (0x10960e2c, OTA22 0x100b69a4) has the form of one, but 90 of the 256 values in its table (0x18320c64) are
wrong. The same table is in AP 1.0.4.12, 1.0.7.15 and 1.0.7.22 and in recovery 1.0.7.15 and 1.0.7.22, so it belongs to the format; it is in
`bsp/storage_crc.h`, and `run.py` compares it with stock's image. Seen in the emulator: stock 1.0.4.12 writes 0x1258a667 into its first table on a
chip without bad blocks, which is this sum and not CRC-32. Our driver first had the right CRC-32, found no valid table on a NAND written by stock and,
with writing compiled in, refused to stage; after a failed block it would have saved a table that stock throws away.

The valid slot with the highest sequence counts. A bad block is replaced by the first spare of its pool that is neither bad nor
used; the new table goes to the next slot with sequence + 1. After slot 31 stock erases block 0 and starts again: a power cut in
between loses the table (stock hazard). Without any valid table stock and OTA22 scan the bad marks, build a fresh one and
save it.

Ours: loads by the same rule, checks the partition rows against the table above (-EPROTO if they differ: nothing is
mounted), rebuilds in RAM without saving. When a write fails it copies the block to a spare, saves the table into the next
*blank* slot, reads it back, and only then marks the old block bad. Stock marks (erases) first and loses the contents. More than
20 replacements cannot happen (20 spares), so slot 31 is not reached by us; if it were, -ENOSPC.

## 4. littlefs

Parameters of the stock (superblock and `lfs_config` set-up, PROVEN): read 8192, program 2048, block 131072, cache 8192, block
cycles 200, lookahead from the size, name_max 256, file_max 2147483647, attr_max 1022, **disk version 2.1**. Library version LIKELY 2.6.x.

- NuttX's default littlefs (v2.5.1, disk 2.0) refuses disk 2.1: do not use it. R8 uses **v2.11.3**, unpatched.
- Files that we create have none of the attributes NuttX's patched version adds. `littlefs_stat` 0x1086e868 takes a missing one
  as zeros, mode 0777 (PROVEN).
- Configuration: `board/glasses/configs/rayneo/defconfig`; `storage.c` does not compile with other limits or sizes. Seen in the emulator: the
  partitions stock formatted say name_max 256, and littlefs with its own default of 255 refuses them with -22.
- `storage_mount()` mounts with "ro", the writable mount with an option NuttX does not know: both never format (`littlefs_bind`
  formats only for "autoformat" and "forceformat").

**Pages beyond ECC.** Stock's and OTA22's MTD return -74 for such a page, littlefs then fails to mount, and
`nandflash_mount_all_partitions` 0x108f7b5c (OTA22 0x100b3e76) **formats the partition**. A power cut during a program can leave such a
page in a metadata block. So a cut during *any* write to `nand_data`, stock's own included, can cost the whole partition at
the next stock or recovery boot (PROVEN in code; how often a torn page is beyond ECC on this chip is UNKNOWN). Ours hands the
page to littlefs as it is, littlefs' own checksums reject the torn commit, and the previous state stays. `nand_data` is only
logs, settings and the staging folder; the backup is another partition that we never write.

The stager leaves no such page behind: before the manifest is written, it remounts, and if any block with a torn page was seen
it writes and removes small files until littlefs has moved off it, else the run fails (`scrub()`).

## 5. A staged package

What stock's receiver does (`OtaTransferRnLinkMsgProcessor`, PROVEN in code):

| step | function |
|---|---|
| list from the phone, kind 6; names and BurnPath checked | 0x10812f80; 0x1080a854, 0x1080b0a4, 0x1080b2d0 |
| battery and space queries | 0x10811f0c, 0x10811ffc |
| empties `ota/`. For each listed resource it checks both slots by path, size and MD5. It keeps matching standby data, copies a matching active file when standby differs, or downloads when both differ | 0x10810d94, 0x108101ec–0x108102ba (stock-audio part 5, PROVEN) |
| writes `ota/OtaFileInfo.json` **first**: unformatted array with the BurnMode 1 and 2 entries only | 0x1080bb38 |
| asks for slices of 51200 bytes, kind 7; MD5 while receiving and again from the file; 3 attempts | 0x10812804, 0x108145cc; 0x1080fbd0, 0x1080fcc4 |
| images to `/mnt/nand_data/ota/<Name>`, resources to `/mnt/nand_resource_backup/<BurnPath>` | 0x10810d94 |
| verifies all listed standby bytes and writes the standby manifest. Publishes `ota/OtaNandResourceUpdate.json` only when a listed file differs from active and the planner kept a matching standby copy or requested a download. A copy-only list can update standby and its manifest with the switch flag clear | 0x1081060a–0x10810654, 0x108102d8, 0x108104dc–0x108104f0 (stock-audio part 5, PROVEN) |
| `ota/OtaRuntimeInfo.json` | 0x1080f138 |
| recovery request | 0x1081076c → BOOT 4.2 |

OTA22 uses the staged file’s actual length and target bounds. Mode 1 checks the reserved `ff ff ff ff` head and compares programmed bytes to the staged file (`0x100af86e`, `0x100b10e4–0x100b11be`). Mode 2 checks alignment and rounded fit and relies on erase, program and flush return codes (`0x100b17c8–0x100b18d0`, `0x100b1974–0x100b19a4`). Manifest MD5 is checked by the AP stager before flash. (stock-audio part 6, PROVEN) A mode-3 row in the recovery manifest disables the slot switch. The stock AP filters the list to modes 1 and 2. (stock-audio part 5, PROVEN) [Install sequence](../BOOT-AND-ROLLBACK.md#5-install-validation-backup)

**Ours** (`ota_stage.c`), where it differs and why:

| stock | ours | reason |
|---|---|---|
| manifest first | manifest last, as `.OtaFileInfo.json.new` and renamed; an old one is removed first | a cut at any step leaves nothing the recovery would install |
| every file checked after it was received | and all of them again after a remount, and once more in `ota_stage_enter_recovery()` | OTA22 relies on the stager for manifest MD5 (stock-audio part 6, PROVEN) |
| resources written to the standby slot | not written. Every resource file of the package must already be in the active slot (no marker) or all of them in the standby slot (marker). Else -ENOTSUP | writing is limited to `nand_data/ota` |
| takes any list | refuses `nuttx_ota.bin`, unknown images, raw files (BurnMode 2) with another name or address than in the table below, files longer than their target, images with another head, a package without an AP | a wrong list must not reach the installer |
| empties `ota/` | removes the manifest, then keeps each file that the new list has with the same size and MD5, read from the NAND; everything else goes | nothing comes twice: after a wait for the battery, a power cut, or between two packages with the same other cores |
| battery left to the phone | below 30 % or unknown: refused at the start, and again when the package is complete and right before the installer. There the package stays, see below | the transfer takes minutes, and the recovery then rewrites the AP |
| | refused while the validation word is not idle, and without a good backup unless the caller says `without_backup` | a failed install is repaired only from the backup |
| | 2 MiB of `nand_data` stay free | littlefs needs room to move |

Targets of the recovery 1.0.7.22 (PROVEN: table 0x180173d8 ff., names and lengths of the raw files 0x1801580c, check `ota_validate_flash_file_region` 0x100ad410). Ours are the same:

| file | target | room |
|---|---|---|
| `nuttx_ap.bin`, `nuttx_apc1.bin`, `nuttx_audio.bin` | 0x30190000, 0x30c10000, 0x30e10000 | 0x9f0000, 0x200000, 0x1d0000 |
| `nuttx_bth.bin` | 0x28000000, BTH M33 NOR (stock-audio part 6, PROVEN) | 0x180000 |
| `smf.json` | 0x30fd0000 and 0x282fb000 | 0x8000 each |
| `pil_algo_vad_demo.dll` | 0x2830b000 | 0xf3000: ends at 0x283fe000 |

The 48 bytes at `0x283fe000` calibrate recovery’s device-1 read interface (`0x00102600`, device-1 address selected at `0x001027ae`). They lie beyond the VAD reservation. Recovery applies the name-specific address check to the two known raw names at `0x100ad410`. All raw names still go through registered-window lookup at `0x100acf10` and fit/alignment checks at `0x100acfe0`. Our stager additionally requires a known name/address pair. (stock-audio part 6, PROVEN)

**Battery too low at the end.** The phone hears kind 10, the lens can ask `ota_receive_kept()`, the complete package stays in `ota/`, and no boot mode is set. Started again in the app
after charging, the list arrives, every file is found right on the NAND, not one slice is asked for, and the installer is entered. That works from what is on the NAND, so a restart in
between changes nothing. The package may wait for long: the recovery installs it only when it is asked to (boot mode bit 0x800000), and the backup in `nand_ota` is not touched. Our app
shows of kind 10 only what stands in `errcode`, so here that is a text instead of stock's number: "2，电量不到 30%，固件已收好。充电后再刷一次，不用重传". In its details the app then says that
not all requested files were sent ("否"), because it was asked for none.

**Consequence to know**: a stock package can go back on from R8 as long as its resource files are the ones lying in one
of the two slots. R8 itself does not change them, so "back to the version we came from" works. A stock version with other
resources does not (-ENOTSUP), until writing the standby slot is allowed.

**No format, ever.** littlefs in NuttX formats only for the mount options `autoformat` and `forceformat` (`littlefs_bind`, NuttX 12.10
`fs/littlefs/lfs_vfs.c`); `mount_part()` passes `ro`, or `noformat` while staging. A partition that does not mount stays as it is, `storage_mount()`
returns the first error (-14 is littlefs's "corrupt") and mounts the others. A lost block map is rebuilt in RAM only; then nothing is written and
`backup_ok()` says "NAND block map: missing".

`backup_ok()` reads `/mnt/nand_ota` the same way: manifest, sizes, MD5 of every file, heads, an AP among them, and no block with a
page beyond ECC. `full` says whether the other three images and the two BurnMode 2 files are there too.

## 6. The receiver: what the phone and the glasses say

Business 9 of the phone link. Each message is protobuf: `08 01`, `10 <kind>`, `1a <length> <JSON>`, `22 <length> <bytes>`.
PROVEN in stock's code; the order also in the log of a transfer in the emulator (`runs/baseline/`, run `stock-recv`).
The phone's side is our app's installer, `lens-native/swift/GlassesKit/Sources/GlassesKit/OTA`.

| kind | who asks | content | stock |
|---|---|---|---|
| 1 | phone | version, validation state, `PackageTypes`, `PackageInfoVersions` | 0x10811ca0, names of the states 0x1080a6a0 |
| 2 | phone | `{"BatteryLevel":n}` | 0x10811f0c |
| 3 | phone | `{"OtaSize":n}` → `{"Result":bool}`; wants min(2 × size, 16 MiB) free | 0x10811ffc |
| 11 | phone | `{"Result":bool}`: nothing is in the way | |
| 4 | phone | `{"Mode":1..3}` → `{"Result":bool}`, then the glasses lead, 1 s later | 0x108124b8 |
| 5 | glasses | `{"OtaVersion":…}` of the package | |
| 6 | glasses | the package list, 14 entries | 0x10812f80 |
| 7 | glasses | `{"Name","Start","Size"}` → the bytes, 51200 at a time | 0x10812804, 0x108145cc |
| 8 | glasses tell | `{"Progress":n}` after each slice | |
| 9 | glasses tell | installing; reset 5 s later | 0x10812940 |
| 10 | glasses tell | `{"errcode":n}`: 1 transport, 2 storage or MD5, 4 version, 5 list, 6 slice, 8 no answer | 0x108116f4 |

An answer may take 20 s, then stock asks again, three times (0x1080e47c, 0x10812c00).

### Type 1 during a trial (image 206)

**PROVEN** in 1.0.4.12. Dispatch at 0x10815448 calls `handleGetGlassOsVersion` (0x10811ec0), which calls the reply builder at 0x10811ee2.
The builder reads the validation state at 0x10811d0a. `rayneo_ota_validation_get_state` reads the NOR magic at block offset +0x20 and state at +0x24
(0x1081959c–0x108195be, mapped at 0x30188020/24). In the initial `PEND` trial state, 0x10811d7c–0x10811da6 leaves the Boolean zero.
At 0x10811d40–0x10811d46 it writes `OtaValidationConfirmed:false`, alongside the numeric state and the `pending` string from 0x1080a6a0.
An idle block takes the true branch at 0x10811d0e–0x10811d1a. A separate byte at 0x19c7720f lets the reply become idle and true for
`PEND` or `ADOP` after the in-session confirmation path sets the byte at 0x108159c4–0x108159c6.

GlassesKit's `OTAWire.swift` treats false as validation pending in a new install precheck. `OTAClient.verifyInstalled` requires a matching version and true.
The iOS `FlashController` makes up to six checks five seconds apart and reports an unconfirmed install after those attempts. The rig's `PhoneFlash.swift`
accepts this outcome once a trial reaches reboot or verification. `Trial.swift` opens the relay for `trial.py` and requires true only after the return IDENT
has answered, so the trial window and rollback check can proceed with an honest answer.

`rayneo_update_start` replaces the initial `rayneo_ota.c` business 9 handler with `ota_receive.c`. Image 206 reports false from either handler for a trial
or an unconfirmed validation block. The full receiver's recovery path for a stuck image omits the Boolean and state string so the app can send a rescue package.

**Ours** (`ota_receive.c`) takes the same messages in the same order. The differences:

| ours | why |
|---|---|
| announces `["files"]` and `[1]`; stock also `"zip"` and `2` | the app unpacks zip packages on the phone and always sends files |
| a thread of its own (priority 80) with a queue; the link thread only copies | checking a package takes seconds, and the link thread feeds the watchdog |
| battery below 30 % when the package is complete: kind 10 instead of kind 9, with a text as `errcode`; the package stays (section 5) | the app shows only `errcode` |
| every refusal says why, in an extra key `"Reason"` next to `Result` or `errcode` | the app ignores unknown keys and writes them to its log |
| kind 2 comes from the battery callback; unknown → no `BatteryLevel`, but a reason | no stand-in value: the app refuses below 50, the stager below 30 |
| the number of kind 8 comes every 5 s also while files are checked | the app gives up after 60 s of silence |
| read-only build: kind 4 is answered with `Result:false` and the reason | never silence |
| once kind 9 is out, the restart no longer needs the phone | the package is complete |
| an image without `--recovery` refuses at kind 4 | otherwise the phone sends 14 MB for nothing |
| the first kind 8 has an extra key `"Backup"`: `ok`, or what is wrong with `nand_ota`; the same is in the log | whoever flashes should know whether a failed install can be repaired. Today's app reads only `Progress` and does not show it; that the key arrives is shown by the host test only, the emulator's logs do not contain kind 8 |

**Stuck** (`boot_stuck()`): the receiver works as in an image with all switches. The differences:

| | why |
|---|---|
| kind 1 has no `OtaValidationState` and no `OtaValidationConfirmed`, but the true `OtaValidationStateCode` and a `Reason` | the block says `RBK!`. The app sends nothing if the state is there and is not idle, or if the confirmation is false (`OTAWire.swift`, `isSettled`), and calls an update done only if it is true. Without the two fields it sends the package, and never takes a stuck image that comes back for a success |
| the validation word does not stop the update | same reason. The recovery would roll back on `RBK!`: `boot_enter_installer()` sets idle just before the reset |
| a missing or damaged backup does not stop it | it is the likeliest reason for being stuck. It is checked and reported all the same |

What stops it even then: no valid block map, a `nand_data` that does not mount (nothing here formats), a battery below 30 % or unknown, and a package whose
resource files are in neither slot. For a stuck image each of these is the end of the way over Bluetooth.

**Connected** in `firmware-rewrite/nuttx/rayneo_update.c` (link, battery, clock, reset); `rayneo_main.c` calls `rayneo_update_start()` once the
link is up. It reports itself as `Strix OS 1.0.4.12`, the version of the package it is built into; whoever releases R8 decides whether that
stays.

### The name "Strix OS 1.0.4.12"

Our image says it in kind 1 (`rayneo_update.c`, `.os_version`). It is the version of the stock package our AP is packed into, and firmware 107 says the same. Read in the code,
nothing was run with another name.

| who reads it | what for | with another name |
|---|---|---|
| our app, after a flash (`OTAClient.verifyInstalled`) | `OsVersion` must be the version of the package, without "Strix OS ", and `OtaValidationConfirmed` true | **"flashed, but the check failed"**, unless the package has the same new version |
| our app, choosing a package (`inferFirmwareVersion`, `FirmwareTab.select`) | takes four numbers with dots from the *file name* of the package | a name without four numbers: the field stays empty until somebody types the version; with other text than the image reports, the check fails |
| our app, kind 5 and 6 during the transfer (`OTAInstaller.transfer`) | the glasses must ask for the version the phone has named | nothing: our receiver and the stock one send back what they were told |
| our app, same-version notice (`isSameVersionFlash`) | 107 and ours have the same number, so the app says that the check cannot tell them apart | the notice goes away, the check means more. The one gain of another name |
| `lens-rig flash` on the Mac (`Flash.swift`) | flashes only a file in `verified.json`, with the version its emulator suite has seen; checks that version afterwards for 3 minutes | the suite must see the same name; a file that was not through the suite is refused, whatever its name |
| firmware 107 as receiver (`handleGlassGetOtaVersion` 0x10813c4c) | copies any text of up to 255 characters, compares nothing. PROVEN | nothing |
| firmware 107 after its start (`handleStartupOtaUiAfterAppInit` 0x108155f0) | compares the target in `OtaRuntimeInfo.json` with its own version, for the result page and the statistics. Its confirmation (0x108158d0) looks at the state alone | after a rollback the result page "failed" comes from the code, not from the name. Nothing else |
| recovery 1.0.7.22 (`update_ota_runtime_info_install_result` 0x100af498) | adds empty `OsVersion` and `OtaVersion` if they are missing, never compares. PROVEN | nothing |
| RayNeo's own phone app and its server | UNKNOWN, not looked at | it might offer an update, or none |

So the installation and the way back do not depend on the name; the app's messages do. A change means three places at once: `.os_version`, the file name of the package, and
the four-number form.

## 7. Where the driver does other things than stock

| ours | why |
|---|---|
| page data copied from the window 0x34000000 by the CPU; stock uses a DMA channel and the read command 6B, and the window only if no channel is free (0x1058c494) | no dependence on a DMA driver. Same bytes; speed on silicon UNKNOWN |
| the window's cache lines are dropped before every copy | 0x34000000 is cacheable in the default memory map and the loader hands over with the D-cache on. An MPU region without cache is better; then this is harmless |
| every wait has a limit; after a timeout nothing more is written, and the next call resets the controller (0x40000034 / 0x40000044, then 38 / 48; `hal_cmu_reset_set` 0x104fb4) and starts again | stock waits for ever |
| AB (wake) if the ID is wrong at start | after a crash in sleep the chip can still be in power-down |
| the chip is never put into deep power-down (B9) in system sleep; stock does it (`nandflash_sleep` 0x1058cb14, because bit 11 of word +0x20 of the descriptor is set for this chip: 0x9d7) and sends AB on resume | recovery 1.0.7.22 opens the NAND (0x100754de) with FF and the ID read only, never AB, and its sleep handler (0x10075498) sleeps the controller, not the chip. PROVEN from code. A reset while the chip is powered down would leave it unable to read the package or the backup. Saving given up: tens of µA, ESTIMATE |
| slow clock if no delay works, or if the block map cannot be read on the fast one | a wrong delay must not look like "no table" |
| protection on outside writing | section 1 |
| bad mark of a block read once per boot and only before writing; stock reads it before every page (`nand_map_get_valid_phys_block` 0x108f6088) | half the reads. A block that goes bad later reports a failed program |
| in the write path a torn page 0 or 1 is not a bad mark; when a table is rebuilt it is, as in stock | a power cut must not cost spare blocks |
| a page goes into the TX FIFO by the CPU, one **byte** per entry, instead of by DMA | stock does exactly this for every NOR page (`norflash_write` 0x102f84, PROVEN). Its way for words without DMA (`norflaship_write4_txfifo_cont` 0x1016dc) is only a way out for pieces below 64 bytes or without a DMA channel; what silicon does with such a word is UNKNOWN, and the emulator takes one byte of the four. Ours first wrote words: every page in `nand_data` came out wrong, littlefs read each one back, tried the next block, and staging was refused; all files stayed readable |
| interrupts off while a page goes into the chip: LIKELY about 1.4 ms on the slow clock (24 MHz / 8, four lines), 90 µs on stock's | the FIFO has to stay fed; what the controller does on an empty one is UNKNOWN |
| if the reset after the recovery request does not come, boot mode and reboot parameter get their old values back | a later reset would otherwise end in the recovery unasked |
| no key log, no flash write around the recovery request; stock's `pmu_sys_ctrl` 0x112188 saves one | |

## 8. Host tests

`firmware-rewrite/tests/storage/run.py` (`quick` = every 7th power cut, `fast` = none) compiles the three files with
address and undefined behaviour checks against `nand_sim.c`, a controller and chip that stop the test on anything the real ones
would not forgive. The other side of the interoperability checks is `stock_model.c`: stock's map and MTD rules with littlefs v2.6.1,
formatting what it cannot mount.

One process at a time; every test has a limit of 120 s, every power cut one of 60 s, and a test that does not end is reported as `HUNG`.

Five builds: an image that stays and cannot write; a trial image, first not stuck, then stuck; one that may write but cannot start the installer; the
writing one on both clocks. Full run of 2026-12-08 with the sources of 12fb2b4: 6745, 32076, 710, 27456 (fast clock, without power cuts) and 41276 checks (slow
clock, 1160 + 1264 + 1252 + 28 + 704 power cuts), all passed, no test hit a limit. The power cuts run in the writing build only, not in the stuck trial image.

- **Read-only build**: no program, no erase, the digest of the whole chip is the same before and after.
- **Trial image, not stuck**: a complete package from the app, from a phone that skips the questions, and straight into the stager and the driver, with
  idle, `PEND` and `RBK!` in the validation word: no program, no erase, the protection never lifted, the same digest of the chip.
- **The same image, stuck**, with `RBK!` in the word and a good, incomplete, empty and unmountable `nand_ota`: staged and the installer asked for; only `nand_data`
  changed. With the gate shut again in the middle of a transfer: nothing more reaches the chip.
- Each lock taken out on its own (ten changes in a copy of the sources) makes one of these tests fail.
- **Battery and kept package**: too low or unknown when the package is complete, and after kind 9; started again at once and after a restart: not one slice, then the installer. With one file
  damaged, shortened, missing or with a page beyond ECC only that one is asked for, with another AP only the AP; foreign files in the folder go. Eleven changes in a copy of the sources (battery
  check at either place, MD5 of a kept file, each limit, manifest removed last, ...) each make a test fail.
- **Start**: wrong ID, chip asleep, dead fast clock, every delay pattern, a controller that hangs.
- **Map**: the same table as the stock model for random factory-bad blocks and after random failures.
- **Backup check**: complete, missing manifest, missing file, short file, wrong contents, damaged list.
- **Staging**: twice in a row, with and without the slot marker, then mounted and read by the stock model.
- **Refusals**: each rule of section 5; 4000 damaged package lists.
- **Blank and damaged NAND**: a chip that was never used; and block map, fonts, either resource slot, backup or `nand_data` erased, full of
  noise or unreadable. On each the whole installer conversation and the stager alone, told not to want a backup. Nothing is formatted, in
  either build: where an update is refused no block is programmed or erased and the chip is the same afterwards; where it is allowed (damaged
  fonts, damaged standby slot, or damaged backup with `without_backup`) only `nand_data` changes.
- **Worn blocks**: programs and erases that fail in 36 runs, 29 replacements; then until the spares are gone.
- **Power cuts**: before, in the middle of, and after every one of 290 to 316 chip operations of a staging run (1160 + 1264 + 1252
  cuts), also in runs with failing programs and erases; in a run that finds its package in the folder (7 operations, 28 cuts) and in one that replaces another AP (176, 704). After each cut: table valid, other partitions unchanged, the user's files there,
  either no manifest or the complete package, and the next staging run works. If **stock or the recovery** had booted
  instead, it would have formatted `nand_data` after 18 cuts of each of the first three series, 7 of the 28 and 10 of the 704 (section 4).

Not modelled: how a torn page really looks (the model makes it random bits or a weak page), retention, read disturb.

## 9. Where the emulator is kinder than the chip

`RayNeo-emulator/platform/BesFlashController.cs`. Everything in the left column is therefore **not** shown by an emulator
run; the right column says what covers it.

| the model | covered by |
|---|---|
| is never busy, OIP is never set, status is a constant plus the RX bits | `nand_sim.c` is busy for a while after every command and fails the test if a register is written meanwhile |
| FIFOs have no size | 16 entries in `nand_sim.c`; overrun and underrun are failures, and so is a word without DMA |
| no ECC result, no failed program or erase, no bad blocks | all three in `nand_sim.c`, random and placed |
| ignores protection A0, and starts with it cleared | `nand_sim.c` starts protected and refuses writes |
| ignores quad enable, clock source, divider, sample delay, window command, dummy byte | each must be set right in `nand_sim.c` or the data is wrong. The right values are stock's; that they work is shown on silicon only by stock |
| a program over a programmed page ANDs, no page order | both are failures in `nand_sim.c` |
| no deep power-down, reset takes no time | both in `nand_sim.c` |
| clock unit and pads answer with stored values | order and values compared with stock's, section 10; their effect is open |
| memory has no cache | code only; open |

## 10. Register accesses compared with stock's

Done on 2026-12-08 in the emulator with `emulator.py boot … --trace` and `emulator.py shapes`. Stock 1.0.4.12: first boot on an empty NAND (it
formats and writes) and second boot on its own NAND. Ours: the read-only image, and the writing image staging a small package of 14 files.
Every access to the controller and to the NAND's bits in the clock unit and the pads is in the traces.

| step | stock | ours | difference |
|---|---|---|---|
| clocks, resets, pads of the NAND | 0x40000010 / 00 / 48 / 38, 0x40080154 bit 23, pads 0x40086008 to 777777 | the same values in the same order | stock's trace has the pads of other drivers in between |
| controller set-up and chip reset FF | 43 accesses | **the same 43, value for value** | none |
| chip ID 9F | once on the slow clock, then 8 times on the fast one for the delays 2..9 | once | we stay on the slow clock (section 2) |
| clock source 0x40000060 / 64 | 0 / 8f80000, then 100000 / 8c80000 | 0 / 8f80000, **once each; nothing else is ever written** | the same; this is the proof that we select no PLL |
| features | A0 = 00, B0 = 11, B0 = 11 | A0 = 38, B0 = 11, B0 = 11; the writing image also A0 = 00 before writing and A0 = 38 after it | protection stays on outside writing (section 1) |
| page load 13 | 13, then C0, F0, C0 | 13, then C0, C0, F0 | order of two status reads; both are reads of the chip |
| page data | 6B with DMA (0x1c = 4, 20004) | window 0x34000000 by the CPU, command 6B behind it | section 7 |
| write enable 06 | once before every 32 and D8 | the same; TX FIFO cleared before a load, as in stock | no DMA bit (0x1c = 2) |
| program load 32 | 2048 bytes, quad, by DMA | 2048 bytes, quad, byte by byte | section 7 |
| program 10, erase D8 | 10 / D8, then C0 polls, then C0 for the result | the same | the unused byte count in 0x04 is what the last command left; stock itself sends 13 with both values |

Not compared: timing (the emulator has none, section 9), and the sleep command, which stock's two boots did not use.

## 11. Interoperability in the emulator

Runs of 2026-12-08 on this start state: stock 1.0.4.12's resources and a complete backup in `nand_ota` (`emulator.py glasses`), then one boot of
stock 1.0.4.12, so that block map, file systems and logs are stock's own. The emulator has no bad blocks and no ECC errors (section 9).

| step | result |
|---|---|
| 1. our read-only image on a NAND stock has written | map of stock loaded (slot 0, sequence 1), all files read, backup complete (6 of 6 files), **no page changed** |
| 2. our writing image stages r107, the package in service (14 files, 14 MB to write) | staged; **only `nand_data` changed** (6893 pages); files there have the package's MD5s; backup still complete |
| 3. stock 1.0.4.12 boots on that NAND | nothing formatted, 47 pages of its own files in `nand_data` changed, everything else the same |
| 4. recovery 1.0.7.22 finds it (`emulator.py recover`); AP, APC1, audio and BTH images in NOR all zero before | all four installed, equal to the package from byte 4 on (the first word is the boot mark the installer sets last); validation state `OTAV` `PEND`; it ends with its reset |
| 5. staging ended by the emulator after 60 s, then stock 1.0.4.12 | nothing formatted, 39 pages in `nand_data` changed; the recovery finds no package and installs nothing |
| 6. stock's own receiver stages a package over Bluetooth, our read-only image reads it | map, files and package complete; `OtaFileInfo.json` and `OtaRuntimeInfo.json` have the same keys, order and spelling as ours |
| 7. damaged NAND with a package to stage | `nand_data` with noise in its first blocks: refused, **no page changed**, nothing formatted. Blank chip, and a chip whose block map is gone: refused with "NAND block map: missing", **no page changed** |

The app's own installer against our firmware (`receive.py`; image with all switches; step 8 with sources before the gate for stuck images, step 9 with the gate, built at 7c5e8a0
plus open changes of others in `nuttx/` and `board/`; the start state of step 2; the
phone is Bumble with a simulated radio, so seconds and rates say nothing about the glasses):

| step | result |
|---|---|
| 8. a small package: 14 entries, 6 of them sent, 0.7 MB | the questions of kind 1, 2, 3, 11, 4 answered; 18 slices, none asked for twice; kind 9; the tool ends with 0 after 52 s; our image resets with the mode of the recovery. On the NAND: the six files with the package's MD5s, the manifest, the backup as before, only `nand_data` changed (364 pages) |
| 9. the r107 zip (the firmware in service) | 277 slices, 14069626 B, none asked for twice; kind 9; the tool ends with 0 after 296 s; log "backup in nand_ota: ok"; reset with the mode of the recovery. Only `nand_data` changed (6893 pages), no sector of the NOR |
| recovery 1.0.7.22 on that NAND | installs: AP, APC1, audio and BTH were zero before and are equal to r107 from byte 4 on afterwards; state `OTAV` / `PEND`. It started from a prepared NOR (images wiped, validation idle, boot mode set), not from the one our image left |
| 10. the trial image 9be12ed, run by the boot agent (his `emu9-pushed`, `emu9-flash`), compared by me from the files | **on trial** (`PEND`, 1): modes 1, 2 and 3 refused with "staging: not while this image is on trial", 1,794,432 bytes sent all the same: no page and no NOR sector changed. **Stuck** (`RBK!`): r107 taken (277 slices, none twice), only `nand_data` changed (6893 pages), one NOR sector, the validation block from `RBK!` to idle; reset with the mode of the recovery. The unchanged recovery then installed it |

### The whole way there and back, one state from step to step

`firmware-rewrite/tests/storage/wayback.py`, on the runner of the recovery study (`RayNeo-emulator/recovery-run`). Each step is one boot from the first instruction of the stock second
stage to a reset of the chip. Both NOR chips, the NAND, 2 MB of RAM and the boot mode word go into the next step as the last one left them, checked by SHA-256. Made by hand is only the very
beginning: 107 installed and confirmed, its package in `nand_ota`. After each step all of both NORs and the NAND is compared with the step before, by partition and by file.

**Chain 1: 107, our trial image, 107 again** (package 9be12ed, SHA-256 35a6fdf6…0de1, AP 66f584e0…b4ce; 2026-12-08; every step as expected). Times are the emulator's.

| step | who runs, how it ends | what is different afterwards. Nothing else is |
|---|---|---|
| `settle` | 107, 60 s, to its shell | its settings and logs, its first block map |
| `take` | 107; the app's installer sends our package over Bluetooth. 126 slices, 6.3 MB, none twice; kind 9; after 134 s a reset with the boot mode of the recovery (0x810000) | `nand_data/ota`: the 6 files of our package, manifest and record, all right; `nand_resource_b`: a list of what is in it; 107's settings and logs |
| `install` | recovery 1.0.7.22, 11 s, reset | partition `ap`: ours (440 sectors); validation block idle → `PEND` 0; `nand_data`: its record and log; the block map a second time (below) |
| `trial` | our image, 300.4 s, its own reset "trial over". The phone connects and is told `pending` | validation block `PEND` 0 → 1, by the second stage. **No flash operation while our AP ran** |
| `rollback` | recovery, 20 s, reset | partition `ap`: 107 again; block `PEND` 1 → idle; the package in `nand_data/ota` is gone |
| `again` | 107, 90 s, to its shell; the phone connects and is told idle, confirmed | its settings and logs |

**Chain 1 again with candidate 1** (7361cef, trial of 600 s, for the emulator only; package SHA-256 038dfe83…993e, AP 6a03e2dd…5dcd; it contains 12fb2b4): the same in all six steps. The trial ended
by itself after 600.4 s, again without a flash operation of ours, and the NAND after it has the same SHA-256 as before it. The package for the glasses will be another build; this chain has to
run with that very file before it is sent.

**Chain 2: 107, our image that stays, 107 sent to it** (built with `--release 7361cef --commit`, AP f2e996f5…e3a7, for the emulator only; 2026-12-08; every step as expected). `settle`, `take` and
`install` are as in chain 1, with this package.

| step | who runs, how it ends | what is different afterwards. Nothing else is |
|---|---|---|
| `stay` | our image, 294 s. The phone asks for the version every 15 s: pending, pending, then idle and confirmed. The app's installer then sends r107: 187 slices, 9,570,356 bytes, none twice, **only the AP**, because the other five files were there from `take`. Kind 9, reset with the boot mode of the recovery | validation block `PEND` → idle, by our image; `nand_data/ota`: manifest, record and `nuttx_ap.bin` of r107 (4684 pages). No NOR sector but the validation block |
| `reinstall` | recovery 1.0.7.22, 20 s, reset. **Its NOR, NAND, RAM and boot mode are what our image left**, not a state prepared for it | partition `ap`: 107 (444 sectors); block idle → `PEND` 0; its record and log |
| `final` | 107, 150 s, to its shell; the phone connects and is told idle, confirmed | block `PEND` → idle, by 107; `nand_data/ota` is empty; 107's settings and logs. `nand_ota` has the same pages as before: 107 had the same package there |

**Branch of chain 2: the battery gets too low during the transfer** (same image, from the state after `install`; both gauges fall from 82 to 20 raw, 21 % in our count, at 61 % of the package).

| step | who runs, how it ends | what is different afterwards. Nothing else is |
|---|---|---|
| `low` | our image, 263 s, then switched off by the test. The transfer goes on to the end (187 slices). Then kind 10: "2，电量不到 30%，固件已收好。充电后再刷一次，不用重传", Reason "battery: too low, package kept". No kind 9, no reset, no boot mode for the recovery | as `stay`: the block, and r107 complete in `nand_data/ota` |
| `charged` | our image again, gauges at 82. The phone sends the same package: **0 slices**, kind 9 after 84 s on the Mac's clock (it reads and checks the files; the phone sees progress all the time), reset with the boot mode of the recovery | 7 pages: the manifest and the record, written again |
| `late` | recovery 1.0.7.22, 20 s, reset | as `reinstall` |

In all three the backup in `nand_ota` is the same at every step, and our driver finds 6 of 6 files good in each. 107 was not booted once more after `late`; the NOR is the same there as after
`reinstall`, byte for byte.

### Against 108, from the NOR of the owner's glasses (2026-12-09)

108 is on the owner's glasses since 2026-12-09. Its package (`rayneo-io-glassly-cfw-1.0.4.12-r108.ota.zip`, SHA-256 ade31f16…d5e4) differs from 107's only in `nuttx_ap.bin` and the list.
The runs start from what rayneo-fe read out of the glasses (`wayback.py --glasses`): loader, both recovery slots, `ota_info` and the validation block, byte for byte; 108 installed and
confirmed, its package as the backup. The model has the glasses' chips (c012d7d: NOR C8 63 17, PMU 0x18F1; since 5d2856c 0x18F0). **Corrected 2026-12-10:** PMU register 0 reads 0x18F0 on the owner's glasses (201, direct read). The stock's derived 'metal version 1' (read_hw_metal_id) is this same chip, not register 0x18F1.

What the words say (layout of BOOT-AND-ROLLBACK.md section 3):

| where | glasses | meaning |
|---|---|---|
| `ota_info` +4 | 5A5A5A5A | the loader starts BOOT2B (0xE0000) through the remap by 0xA0000. The loader says so itself: "[BL-REMAP] BOOT2B selected, remap before jump" |
| validation +0x20 / +0x24 | OTAV / idle | normal boot, nothing pending |
| +0x28 / +0x38 | 0 / 1 | no rollback yet; one start counted by BOOT2, then 108 confirmed itself |
| +0x2C / +0x30 / +0x34 | ffffffff / 5A5A5A5A / 5A5A5A5A | the last install kept the slot choice |
| +0x40 / +0x44 | ffffffff / 5A5A5A5A | no resource update under way; the active NAND resource slot is **B** |

After a whole chain 1 (trial and rollback) the block differs from the glasses' in +0x28 alone (0 -> 1, one rollback).

**The remap.** The model has none: it keeps the register, it moves no address. What the recovery 1.0.7.22 does with it, PROVEN from its code:
- at its start (0x100830EC) it reads `ota_info[4]`. 5A5A5A5A and the remap bit (0x401900B0 bit 1) on: it keeps the loader's remap. Bit off: it sets the same remap itself
  (0x110E98, 0x110224: region 0x40000, length 0xA0000, offset 0xA0000). Other value: it switches the remap off;
- `_flash_remap_pre` / `_post` (0x1102C0, 0x1101B0) act on device 0 only, and only for an operation that lies wholly in 0x40000..0xE0000: they switch the remap around it.
  An operation across the edge of that window or of its shifted copy is an assert. Everything else passes untouched;
- on our paths it writes `ap`, `apc1`, `audio`, `smf`, `ota_flag` and the Bluetooth core's chip, and reads `ota_info`: all at 0x180000 or above, or on the other chip.
So nothing on our paths depends on the slot. `--loader-remap` sets the bit at the start of every step, as the loader leaves it. The same install from the same state, once with the bit and
once without: NOR and the Bluetooth core's chip byte-identical, in NAND only the timestamp of the install in `OtaRuntimeInfo.json` and the install log. Both slots are byte-identical
(1.0.7.22 and, behind it from 0x84000 to 0x97C0F, the rest of a longer older image, which the recovery does not read), so the instruction fetches find the same bytes either way.

**The loader** was never run by the model: every step begins at BOOT2's first instruction. Its region as read (`nor-loader.bin`) is not a copy: every byte has the high nibble F;
taking the low nibbles of two bytes as one byte gives the BES boot magic 1CEC57BE, the strings above and code up to 0x1E91B, so the file holds the first 128 KiB of the loader
in 256 KiB. 108's read in the model returns the model's NOR byte for byte, so the doubling comes from reading that region on the glasses, not from 108's copy. The loader's
flash start sends AB (wake from deep power-down), 40 µs, as the recovery's `norflash_reset` does. Open: what else the loader does at every start besides choosing the slot and the remap.
Nothing of ours writes below 0x180000, and every step checks that, so it finds the same bytes at every start.

| run | result |
|---|---|
| chain 1, f568bfb (emulator only) | every step as with 107. 108 differs from 107 in one place: it writes its resource manifest at `take` into slot **A**, the standby slot on these glasses. Trial 600.4 s without a flash operation of ours; rollback; 108 confirmed |
| chain 2, staying f568bfb | it took r108 from the app's installer (187 slices, only the AP; the other five files were there from `take`), the recovery installed it, 108 confirmed itself |
| **chain 1, candidate 201** (16269a7, package 87b72dab…5f5c, AP a7ea7082…ebe1), `--loader-remap` | settle; `take`: 126 slices, none twice, kind 9; install (AP 448 sectors, PEND 0); trial 600.4 s, "analog stock", "reset: trial over", **no flash operation of ours**, PEND 0 -> 1; rollback (AP back, `ota/` emptied); 108 confirmed; 108's reads. Every step as expected |
| **chain 2, candidate 201**, `--loader-remap` | as chain 1, but during the trial the app's installer is given r108: it refuses before it sends a byte ("the glasses still validate an earlier update (pending, confirmed false)"). The trial ends as always, rollback, 108 confirmed, 108's reads. So on this path the trial image's own refusal is not even reached |
| 108's reads after both | `lensctl storage` (108's read-only test ops): IDENT GLASSLYCFW-IO/108; our record in RAM (first word 52384252) still there after the rollback; the backup 6 of 6 with the 108 package's MD5s; the NOR regions as they are in the model |

The model answers 108's chip question with metal version 0; the glasses said 1. PMU register 0 reads 0x18F0 on the owner's glasses (201, direct read). The stock's derived 'metal version 1' (read_hw_metal_id) is this same chip, not register 0x18F1.

Our driver finds the backup 6 of 6 in every state of these runs (the made start has no block map yet; 108 writes it in `settle`).

### Power cuts during the install and the rollback, against 108 (2026-12-09)

`firmware-rewrite/tests/storage/cuts.py`: 201 against 108 from the owner's NOR regions with the loader's remap bit, as in the chains above. The power goes at one flash operation of the
recovery (the model's `CutPower`: done, half done or not done). Power-on is cold: boot mode and RAM are gone. Every boot that ends in a reset of the chip passes boot mode and RAM to the
next, as the chip does. A boot has settled when 108 runs with its shell after 120 s, or our image runs on trial. Anything else that runs into its time counts as reset by the watchdog,
whose second expiry comes after about 120 s. Times are the emulator's; real flash is slower. Results in `scratchpad/storage/emu/cuts201/cuts.txt` (stock package) and `cutsap/cuts.txt` (AP only).

What the lens shows, from the frames at the end of the boots: the recovery shows its update picture (a pair of glasses, three dots) and turns dark before its reset. Our image shows its
home page (clock, 会话, Kris) after a few seconds; when it asks for the rollback at 0.4 s it has shown nothing yet. 108 shows "RayNeo iO Glassly CFW v108 / Pair with the Glassly App".
108 with a broken audio image shows the RayNeo bird and stays there.

**The stock package (all six images).** 1.0.7.22 installs in this order: its record and log in `nand_data`, **audio first**, then the AP, the Bluetooth core's image, apc1, smf, the
Bluetooth core's raw files, the three boot words, the trial record (seven erases), its log. 11 s.

| cut | what follows | end |
|---|---|---|
| before the first write | 108 starts at once (block idle, AP whole); the package stays staged | 108 |
| **audio: after its first erase** | block idle and 108's AP whole, so BOOT2 starts 108; 108 asserts in `dsp_check_and_startup` within 2 s ("ap force panic audio"), no Bluetooth, the watchdog; again at every start | **loop**: 108's logo, a restart every ~2 min. Nothing brings it back that we know of: the recovery is entered only on boot mode, a pending or rollback state or a bad AP boot word, all of which are gone; the key resets; the app needs Bluetooth |
| apc1, half written | AP without boot word: recovery, installs again | 201 on trial |
| boot words written, no record yet | 201 finds idle/1, its guard asks for the rollback at 0.4 s, recovery 19.8 s | 108 |
| after the 1st or the 7th erase of the record | 201 finds a blank block, guard, rollback | 108; `ota_info[4]` FFFFFFFF, resource slot word lost (below) |
| the record's last program, half | BOOT2 counts the trial | 201 on trial |
| after the last write | | 201 on trial |

The audio window lasts from the first audio erase to the first AP erase: 1.7 s of the 11 s in the model. It is in every stock install, also of 108 itself.

**Only the AP** (the boot agent's `pack_ota.py` since 38e01a0: `nuttx_ap.bin` and the BurnMode 3 rows; the other images are byte-identical to 108's). 108's receiver and the app's installer
take it (36 slices, only the AP). The recovery writes its record and log, the AP (28 erases, 3578 programs, the boot word last) and the trial record. 5.2 s.

| cut | what follows | end |
|---|---|---|
| before the first write | 108 at once | 108 |
| after the 1st, 14th or last (28th) AP erase; AP program 1800 of 3578 half written; all data but no boot word; boot word half written | no boot word: recovery, installs again (5.2 s) | 201 on trial |
| boot word written, no record yet | 201 finds idle/1, guard, rollback (19.1 s) | 108 |
| after the 1st or the 7th erase of the record | blank block, guard, rollback | 108; `ota_info[4]` FFFFFFFF, resource slot word lost |
| the record's last program, half; after the last write | | 201 on trial |

So from the first AP erase to the boot word every cut leads back into the recovery. No loop.

**The rollback** restores all six images from the backup in the same order, audio first, then its route word in `ota_info` and the record. Its own state (PEND/1, then RBK!) brings every cut
back into the recovery, so the audio window does not hurt here.

| cut (stock package R, AP only B) | what follows | end |
|---|---|---|
| before the first write (R, B) | recovery again, rollback 20.4 s | 108 |
| after the 1st or 2nd erase of the record (R, B) | the block is blank and 201 still installed: 201 starts, its guard asks for the rollback | 108; `ota_info[4]` FFFFFFFF, resource slot word lost |
| audio after its first erase (R, B); AP after erase 70 (R, B); AP program 9000 half (R, B); before the Bluetooth core's image (R, B); apc1 half (R, B); `ota_info` after its erase (R, B), half programmed (R, B) | recovery again, the rollback runs once more (about 20 s) | 108 |
| after the last write (B) | | 108 |
| after the erase of the final record (B) | blank block, 108's AP whole: 108 starts | 108; resource slot word lost |

**Both chains with the very package for the glasses** (the boot agent's AP-only 201, `ap-only.zip`, SHA-256 a09dc399…3444, AP a7ea7082…ebe1), against 108 from the owner's NOR with
the loader's remap bit: chain 1 (take 36 slices, install 5.2 s, trial 600.4 s without a flash write, rollback 19.5 s, 108 confirmed, 108's reads: our RAM record, the backup 6 of 6, NOR
as the glasses') and chain 2 (r108 offered during the trial and refused by the app, then the same) passed every step. Our driver finds the backup 6 of 6 in every state.

**The blank-record windows.** The stock word writer at `0x10040088` erases 8 KiB in dual-chip mode and restores 4 KiB. A cut can lose the saved BOOT2 route (`+0x2c..+0x34`) and NAND selector (`+0x44`). Our current guard leaves those blank when it writes `RBK!`. Recovery reads `+0x2c` and `+0x30` and writes them back to live `ota_info` at `0x100ad2c8`. The erased route selects the other BOOT2 slot in the modeled run. The two dated recovery images are identical. The resource decoder selects B only for exact `0x5a5a5a5a` (`0x10196580`, OTA22 `0x10040260`), so an erased selector falls back to A. (stock-audio part 5, PROVEN)

The 2026-12-10 inventory reported 15 paths per slot. A differed from B in the SDK, three plugins, `spare_mod.bin` and the generated manifest. The reported image and animation files and both NAND audio DLLs matched. The planned guard change saves the live route for a blank record. It has no source for a lost NAND selector. (stock-audio part 5, PROVEN) [Inventory evidence](stock-audio/part5-resource-update.md#6-owners-slot-contents-and-fallback-today) · [Guard analysis](boot.md#after-the-stock-audio-study-2026-12-11)

**After a confirmed AP-only update** (108 repacked with only its AP: installed, 108 confirms itself, adopts) `/mnt/nand_ota` holds only `nuttx_ap.bin` and a one-row list. The adopt deleted
the other five. A trial and rollback from there (201 AP only) restores only the AP (14.7 s): NOR is the whole 108 again byte for byte, because nothing else had changed. With such a
backup the way back covers the AP alone. Our `backup_ok()` calls it ok but not full, and staging is not refused. The later 109 adoption is the recorded AP-only backup on the owner’s glasses. Returning to it leaves raw VAD and the other non-AP images in place. (stock-audio part 6, PROVEN)

**BurnMode in the recovery** (preflight 0x100AF774, PROVEN): 1 an image by name, 2 raw at `BurnAddr`, 3 skipped (108 puts those files into the NAND resource slot itself). Anything else
fails the install. Every BurnMode 1/2 file is erased and programmed, also when identical: the stock package's audio, byte-identical to what was there, was written in full. So no value
keeps a file in package and backup without writing it.

- **The recovery writes the block map again** when it meets one of 107: next slot, sequence + 1, the same 1003 blocks. Only the bytes behind the last block are others than 0xff. Our driver, our image
  and 107 take it.
- **The first attempt failed, and not because of 107**: the phone of the Bluetooth tests asks for an MTU of 527. 107 agrees in the emulator and then keeps 514 bytes of each write, so the package list
  arrived with holes and 107 gave up with error 8 after four attempts. The owner's phone has 515 (512 bytes in a write), and the script now uses that.

## 12. Open points

Only the real chip can show these. Reading comes first on the glasses (`backup_ok()`, read-only image); every row from "write" on needs a decision before it.

| open | consequence |
|---|---|
| the package meant for the glasses has not been through the chain of section 11 (9be12ed and 7361cef have) | `wayback.py` with that file, steps `start settle take install trial rollback again`, before it is sent |
| **no write of ours has ever reached a real chip**: the byte feed of the page program, the wait for 10 and D8, the lifting of the protection are stock's sequences by code and by trace, but the emulator has no timing, no busy chip and no protection (section 9) | a program that fails in silicon is seen: littlefs reads back, the files are read again before the manifest, and without the manifest the recovery does nothing. The first real write can be the one of a stuck image |
| interrupts are off for LIKELY 1.4 ms per page (section 7) | the link and the picture have to bear that during an update; in the emulator the transfer ran without a repeat |
| what the controller does when its TX FIFO runs empty | as above, seen by the checks; staging would fail again and again |
| speed of the window and of writing the FIFO by the CPU, on silicon | staging and `backup_ok()` take longer than stock's; the receiver keeps telling the phone |
| whether stock's working clock needs the second PLL | none while `STORAGE_FAST_CLOCK` is 0 |
| an MPU region without cache for 0x34000000 | until then the driver drops the cache lines itself |
| which recovery version is in the owner's glasses; studied and run is 1.0.7.22 | must be known before the first write on the glasses |
| a package with other resource files than the two slots hold is refused (-ENOTSUP) | such a stock version cannot be installed from R8 |
| `nand_data` that does not mount, or no valid block map | no update over Bluetooth, also when stuck. We never format; stock and the recovery do |
| stock formats `nand_data` when a power cut tears certain pages and stock boots before our next staging run (18 cuts of each series) | user files in `nand_data` are lost; the backup in `nand_ota` is another partition and was whole after every cut |
