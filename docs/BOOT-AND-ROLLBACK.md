# Boot chain, recovery and rollback (RayNeo iO, BEST1700, NuttX "Strix OS")

## 0. Summary

Recovery can restore a dead AP after a reset if validation still requests rollback and the backup is usable. The owner’s 201 trial entered with a complete record and returned to 108. A cut that erases validation can leave the AP booting normally and dependent on its early guard. (stock-audio part 6, PROVEN) [Trial record](TRIAL-201-RESULT.md)

| condition | state |
|---|---|
| 1. Recovery marks a new AP as on trial | Both owner recovery dumps match OTA22. Trial 201 recorded `OTAV/PEND/1` and returned to 108 after its reset. (stock-audio part 5, PROVEN) |
| 2. `/mnt/nand_ota` has the files needed to restore | The December 9 readback verified the six-file 108 backup. The later 109 adoption recorded an AP-only backup. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) |
| 3. A hung AP gets reset | BOOT2 hands off without a watchdog. R8 sets up its own watchdog and fault handling during early entry. See [boot §7](hw/boot.md#7-what-the-image-may-do-five-switches-and-the-guard). |

**PROVEN from code** (AP 1.0.4.12 and recovery 1.0.7.22, confirmed against the dated recovery dumps)

- With valid `OTAV/PEND`, BOOT2 counts the attempt and allows one trial boot. A subsequent reset with that record intact enters the installer for rollback (§§1.2, 5). (stock-audio part 6, PROVEN)
- At AP entry: clocks, NOR and PSRAM running, caches on, MPU off, interrupts off, vectors in ROM, no watchdog (1.2).
- Confirm = NOR word 0x30188024 to 0xFFFFFFFF. Roll back = the same word to 0x52424B21. Enter recovery = register
  0x40080038 |= 0x810000 and a reset. None needs stock code in the AP (4); not tried on silicon.
- NOR is two chips in parallel: smallest erase 8 KB (4.4).
- **After a false confirm nothing outside the AP brings the glasses back** (5.4).
- The Bluetooth radio core's program is inside the stock AP image; our image must carry it (11).

**Decision table, short** (conditions 1 and 2 true; full version 5.4)

| our AP | comes back by itself? | needs from our code |
|---|---|---|
| hangs before main | only after a reset | watchdog in the first lines |
| hard-faults at once | only after a reset | own vectors, faults call reset |
| runs, never confirms | yes, at the next reset | nothing |
| screen fine, no Bluetooth | yes, at the next reset, if not confirmed | a timed end of the trial |
| confirms falsely, then breaks | **no** | confirm only when the way back is shown to work |

**Rules that follow for the first builds**

1. Do not confirm. With conditions 1 to 3 met, the whole run is then a trial that ends with the old firmware.
2. End the trial ourselves: after a few minutes, reset. Watchdog from the first lines on.
3. Do not write NAND, and write no NOR except, later, the confirm word.
4. Do not copy our package into the backup, and never ship `nuttx_ota.bin`.
5. Confirm only once this same build has shown Bluetooth, the RBK! request and receiving a package.

Open items include the complete first-stage loader path, the ROM’s reaction to a fault and a user-accessible USB or UART recovery entry. (stock-audio part 6, UNKNOWN)

## Marks and sources

**Marks.** PROVEN = read in the code at the quoted address. LIKELY = inferred, the reason is given.
UNKNOWN = no binary or trace available. A fact is PROVEN *for the binary it was read in*, not for the copy in
the glasses.

**Sources.** `AP` = `nuttx_ap.bin` 1.0.4.12 (full symbol table). `OTA22` = `nuttx_ota.bin` 1.0.7.22, the only
recovery image studied in depth (names carried over from the AP by code matching). 1.0.4.12's package has no
recovery image, and the first-stage loader is in no package. So:

- what the AP expects from the recovery: PROVEN;
- what recovery 1.0.7.22 does: PROVEN;
- both recovery copies read from the owner’s glasses on 2026-12-09: byte-for-byte OTA22 (stock-audio part 5, PROVEN).

## 1. Boot chain

```
ROM 0x04020000 -> BL (NOR 0x0..0x3FFFF, no binary) -> BOOT2 = nuttx_ota.bin, slot A or B -> AP 0x10190000
```

| step | evidence | mark |
|---|---|---|
| The recovery image is also the second-stage loader: it contains the jump to the AP | `BootSelect` 0x10045f6c, called from the reset path at 0x1004003a | PROVEN (OTA22) |
| The 1.0.4.12 AP was written for that chain | boot-info names "BL", "OTA", "AP" at 0x182f2b30; `otaboot` shell help 0x1096d8c8 "Configure ota_info[4] to BOOT2A/BOOT2B..." | PROVEN (AP) |
| BL selects the recovery route from `ota_info[4]` | the dated loader dump contains the BOOT2B selection diagnostic, and OTA22 at `0x100830ec` checks the same route word | LIKELY |

At `ota_info` (NOR `0x30180000`), a blank word at byte offset 4 uses the physical slot at `0x40000`. When the word is `0x5a5a5a5a`, OTA22 at `0x100830ec–0x10083128` keeps or enables the remap of physical `0xe0000` into the same XIP window. (stock-audio part 5, PROVEN) [Remap evidence](hw/storage.md#against-108-from-the-nor-of-the-owners-glasses-2026-12-09)

### 1.1 NOR map (PROVEN, table at file offset 0x2d9134 of the AP)

Cached XIP = 0x10000000 + offset, uncached = 0x30000000 + offset.

| partition | offset | length | note |
|---|---|---|---|
| BL | 0x000000 | 0x40000 | no table entry; inferred from the gap |
| ota_b | 0x040000 | 0xA0000 | |
| ota | 0x0E0000 | 0xA0000 | |
| ota_info | 0x180000 | 0x8000 | BOOT2 slot choice |
| ota_flag | 0x188000 | 0x8000 | validation block, section 3 |
| **ap** | 0x190000 | 0x9F0000 | our image |
| rn_log | 0xB80000 | 0x30000 | |
| data | 0xBB0000 | 0x60000 | |
| apc1 | 0xC10000 | 0x200000 | |
| hifi | 0xE10000 | 0x1D0000 | |
| misc / bootinfo / factory | 0xFF8000 / 0xFFA000 / 0xFFC000 | 0x2000 / 0x2000 / 0x4000 | never touch `factory` |

BTH has its own 4 MB flash: 0x28000000 uncached, 0x2C000000 XIP.

### 1.2 What BOOT2 does before the AP (PROVEN, OTA22)

```c
/* BootSelect 0x10045f6c */
if (sw_bootmode & 0x800000) return;                 /* stay in the installer */
if (norflash opens) {
    st = *(u32*)0x30188024;                         /* only if *(u32*)0x30188020 == 'OTAV' */
    if (st == RBK) { sw_bootmode |= 0x800000; return; }
    if (st == PEND) {
        n = *(u32*)0x30188038;
        if (n != 0 && n != 0xffffffff) { sw_bootmode |= 0x800000; return; }  /* second boot: roll back */
        write_word(0x38, 1);                        /* first boot: the single attempt */
    }
}
if (*(u32*)0x30190000 != 0xBE57EC1C) return;        /* no AP: stay in the installer */
mpu_close(); msplim = 0; /* NVIC ICER = all ones x4, SysTick TICKINT off, VTOR = 0x04020000 */
((void (*)(void))0x10190011)();
```

**State at our first instruction** (from the same path: entry 0x10040010 -> `SystemInit` 0x10040648 ->
`BootInit` 0x100409d0 -> `hal_cmu_setup` 0x10045e6c -> `hal_psram_init` 0x1076ac -> `BootSelect`):

| item | state | mark |
|---|---|---|
| interrupts | every NVIC line disabled, SysTick interrupt off, VTOR = ROM 0x04020000 | PROVEN |
| MPU / MSPLIM | off / 0 | PROVEN |
| I- and D-cache | enabled by BOOT2 and not disabled before the jump | PROVEN |
| NOR XIP, clocks, PMU rails for the core | running (BOOT2 executes from them) | PROVEN |
| PSRAM 0x18000000 | initialised; BOOT2 keeps its own data there, so it is usable **and dirty** | PROVEN |
| SP805 watchdog | **not running**: `hal_wdt_start` is called only by BOOT2's NuttX watchdog driver, after `_start`, which this path never reaches | PROVEN |
| PMU watchdog | stopped by BOOT2 (`pmu_wdt_stop` at 0x10042ee2) | PROVEN |
| panel, BTH core, DSP, I2C, NAND | not started on this path | PROVEN for BOOT2, UNKNOWN for BL |

## 2. AP image format (PROVEN)

| where | value |
|---|---|
| +0x00 | 0xFFFFFFFF **in the file**; 0xBE57EC1C once installed |
| +0x04 | 0x00050000 |
| +0x08 | 0 |
| +0x0C | uncached address of the build-info text |
| +0x10 | first instruction (Thumb) |
| last 8 bytes | 0xBE57341D, 0x30190000 |

The installer programs the body first and the magic last (`update_partition_boot_magic`), and its check rejects
a file whose head is not FF FF FF FF ("direct bin boot magic reserve invalid"). A half-written AP is therefore
never started. R7's `link.ld` / `build_nuttx.py` already produce this shape.

## 3. Validation block (`ota_flag`, NOR 0x30188000)

PROVEN in both the 1.0.4.12 AP and OTA22: same offsets, same values.

| offset | meaning |
|---|---|
| +0x20 | magic 0x4F544156 'OTAV' |
| +0x24 | state: 0x50454E44 PEND, 0x52424B21 RBK!, 0x41444F50 ADOP, 0xFFFFFFFF idle |
| +0x28 | rollback counter, written by the installer |
| +0x2C / +0x30 / +0x34 | original `ota_info[0]`, original `ota_info[4]`, target `ota_info[4]` |
| +0x38 | boot attempts, written by **BOOT2** |
| +0x40 / +0x44 | transient NAND target tag `RESA`/`RESB`, then active selector. `0x5a5a5a5a` selects B, and every other value selects A (`0x10040260`, AP `0x10196580`). (stock-audio part 5, PROVEN) |

A stock word update at `0x10040088` reads 4 KiB, edits one word, requests a 4 KiB erase, then programs the saved 4 KiB under an interrupt lock. The OTA22 HAL selects 8 KiB at `0x00100508` and rounds the length at `0x00100526–0x00100548` in dual-chip mode. The erase spans `0x30188000–0x30189fff`, and the stock writer restores only `0x30188000–0x30188fff`. A cut can leave both validation and the selector erased. An erased selector gives A, and with valid AP magic and no explicit installer request, erased validation gives an ordinary AP boot. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN)

Only the installer writes PEND (`ota_validation_mark_pending` 0x100401dc, called at 0x100b2a80 as the last step
of a good install). No AP function that writes PEND was found.

## 4. Recipes for an AP with no stock code

None of these needs a stock function. Registers and order are PROVEN from the quoted code; that they work when
copied into our own image is LIKELY until seen on silicon.

### 4.1 Reset

`hal_cmu_sys_reboot` 0x1061b8 -> `hal_cmu_reset_set(0xd8)` 0x104fb4 -> `hal_psc_ram_ret_during_reset` 0x105b1d78:

```c
void soc_reset(void) {                              /* interrupts off first */
    static const u16 ret[] = {0x88,0x90,0xb0,0xe8,0x24,0x2c,0x16c,0xd4,0x144};
    REG(0x40080084) = 1;
    for (int i = 0; i < 9; i++) REG(0x40080000 + ret[i]) = 0xffff;   /* keep RAM over the reset */
    REG(0x400800c8) = 0x4000;
    for (;;) ;
}
```

The stock reboot runs a long PMU sequence first (`pmu_sys_ctrl(0)` 0x112188: core supplies to boot values, PMU
soft reset by writing 0xCAFE then 0x5FEE to PMU register 0, RTC context saved around it). Its own error path
("pmu shutdown failed!", 0x112508) falls through to the plain reset above. An AP that never changed the PMU
supplies has nothing to put back (LIKELY).

### 4.2 Enter the recovery on purpose

`sys_otaMode_enter` 0x105c1ddc. `sw_bootmode` is 0x40080038 (always-on clock unit).

```c
static void bootmode_set(u32 b) { REG(0x40080038) = (REG(0x40080038) |  b) & ~0xfu; }
static void bootmode_clr(u32 b) { REG(0x40080038) = (REG(0x40080038) & ~b) & ~0xfu; }
void enter_recovery(void) {
    irq_off(); bootmode_set(0x10000); bootmode_set(0x800000);
    REG(0x20100400) = 0;                            /* reboot_param[0] */
    soc_reset();
}
```

A plain restart is the same with `bootmode_clr(0x800000)`. What the recovery then does depends on the validation
state and on the files on NAND, section 5. With no package and state idle it logs "ota file info missing",
clears 0x800000 and starts the AP again (OTA22 0x100b2234 -> 0x100b2836 -> `reboot_to_normal` 0x100adb60).

### 4.3 Confirm and ask for a rollback

```c
confirm():  if (word(0x20) != 'OTAV') write_word(0x20, 'OTAV');
            write_word(0x24, 0xffffffff);  read both back;          /* AP 0x10819690 */
rollback(): if (word(0x20) != 'OTAV') write_word(0x20, 'OTAV');
            write_word(0x24, 0x52424b21);  enter_recovery();        /* AP 0x108195e4 + 0x1081076c */
```

- With surviving `OTAV/PEND` and attempts 1, a reset enters recovery for rollback without an additional AP flash write. (stock-audio part 6, PROVEN)
- `confirm()` leaves +0x2C..+0x34 as the installer wrote them. Keep them so.
- BOOT2 sees RBK! by itself, so setting 0x800000 too is belt and braces.

### 4.4 Writing NOR without the stock driver

Controller at 0x40190000, left initialised by BOOT2. Primitives: 0x1016b4..0x101d74 (`norflaship_*`).

| register | use |
|---|---|
| +0x00 | command: `cmd \| addr << 8`; with receive: `cmd \| 0x100 \| (n << 13)` |
| +0x04 | bit 0 receive phase; bits 4..11 continuous-read mode byte; bits 12..24 block size; bit 25 continuous read |
| +0x08 / +0x10 | TX FIFO (byte) / RX FIFO |
| +0x0C | bit 0 busy; bits 4..8 RX count; bits 9..13 TX space |
| +0x14 / +0x18 | bit 4 quad / write 2 clears the TX FIFO |
| +0x30 / +0x34 | address bits 31..24 / bit 8 holds off memory-mapped reads |
| +0x204 | bit 19 dual chip; bit 21 copy TX data to both chips |

Order (`hal_norflash_erase_int` 0x10095c, `hal_norflash_write_int` 0x100a84, `norflash_erase` 0x102e70,
`norflash_write` 0x102f84, `norflash_pre_operation_suspend` 0x102328, post 0x1023b4):
hold memory reads; wait not busy; set TX copy as in trap 1; leave continuous read if it is on; command 0x06; `0x20 | addr << 8`
(erase) or fill the FIFO and `0x02 | addr << 8` (program; 0x32 or 0xA2 by chip mode); wait not busy; poll status
command 0x05 until bit 0 clears **on both chips**; restore the read mode; release memory reads.

Three traps, all PROVEN:

1. **Two chips in parallel.** The build says FLASH_DUAL_CHIP=1. In that mode the smallest erase is **0x2000**, not
   0x1000 (AP 1.0.4.12 `0x00100980`, OTA22 `0x00100508`, stock-audio part 5, PROVEN), programming needs even addresses and even lengths (AP `0x00100ab0`), and TX copy (+0x204 bit 21)
   must be *on* for an erase and *off* for a whole program operation. A 4 KB driver that assumes one chip destroys the neighbour sector.
2. The code and its data must be in SRAM, interrupts off: XIP does not answer during the operation.
3. APC1 also lives in this NOR (0xC10000). Do not erase while that core runs, or hold it.

Writing 0 over a word needs no erase, so programming +0x24 to 0 would also stop BOOT2 from rolling back (it tests
only for PEND and RBK!). That is not a stock state: keep it as an emergency idea, not as the design.

## 5. Install, validation, backup

### 5.1 State machine

OTA22 `install_ota_files` starts at `0x100b1ae8`. The word at `0x100b1ac0` belongs to the preceding literal pool. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN)

```
AP: package in /mnt/nand_data/ota + OtaFileInfo.json, then enter_recovery()
 installer: state RBK! or PEND? -> roll back (5.2)
            no OtaFileInfo.json -> reboot_to_normal
            preflight -> mode 1 images -> mode 2 raw items -> boot magics -> resource switch if requested -> PEND -> reboot_to_normal
 BOOT2:     PEND, attempts 0   -> attempts = 1, start the AP      <- the one trial
 AP:        healthy            -> state = idle  (confirm)
            any reset before   -> BOOT2: PEND, attempts 1 -> installer -> roll back
```

- With an intact PEND record, BOOT2 counts before the AP starts. The installer commits AP magic at `0x100b23ca` before the seven PEND word rewrites at `0x100401dc` (offsets `+0x2c, +0x30, +0x34, +0x28, +0x38, +0x20, +0x24`). A cut between those steps or during the attempt write can start the new AP without a trial. (stock-audio part 6, PROVEN)
- What the stock counts as healthy: Bluetooth advertising has started. `on_advertising_start_cb` 0x10770418 ->
  `rayneo_ota_validation_notify_system_health_ready` 0x1080f828 -> confirm. It also arms a 10 s timer
  (`armOtaValidationHealthTimeout` 0x10815c60) that asks for the rollback itself. Both are AP code we do not have.
- Preflight (`0x100afd48`) checks targets and actual lengths and requires the reserved FF head for mode 1. Mode 1 compares programmed data to the file. Mode 2 checks bounds, alignment and driver status. The AP checks manifest MD5 during staging. AP-only and AP-plus-VAD lists use the mode 1 then mode 2 loop at `0x100b089c` without a required companion image. (stock-audio part 6, PROVEN)
- With the staged resource marker present and no mode-3 row in the recovery manifest, recovery picks the opposite of the decoded current NAND slot. It writes the `RESA/RESB` target at `+0x40`, the selector at `+0x44`, then clears the tag in three separate rewrites (`0x100b2b34–0x100b2b4a`, `0x100402cc`, `0x100402f0`). Readback checks the decoded slot. An aborted commit can leave a changed selector or a tag. (stock-audio part 5, PROVEN)
- The installer **does not look at the backup before it overwrites the AP**: `/mnt/nand_ota/OtaFileInfo.json` is
  referenced only from rollback code (0x100aee90, 0x100b0724, 0x100b098c, 0x100b1ece, 0x100b2052).

### 5.2 Rollback

The restore at `0x100b0724` writes the mode-1 images and mode-2 raw files named in `/mnt/nand_ota/OtaFileInfo.json`. After restore, recovery writes the saved BOOT2 route from validation `+0x2c` and `+0x30` back to `ota_info` (`0x100ad2c8`). It then calls the resource rollback helper at `0x100ad314`. If the staged resource marker is present, the helper toggles the *current* NAND selector. A retry that reaches the helper with the marker still present can toggle it again. On success recovery clears validation, removes the marker and cleans staging (`0x100b21f2–0x100b2224`). (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN)

A missing backup manifest has a resource-only fallback when the marker exists and the staged `OtaFileInfo.json` parses as an empty array. It restores the BOOT2 route and uses the same toggle (`0x100b1ece–0x100b1f48`, `0x100b2002–0x100b208e`). Otherwise a missing or invalid backup, a restore failure or failed selector readback causes recovery to retain or reassert `RBK!` and reboot into itself (`0x100b2088`, `0x100b20be`, `0x100b21ea`). (stock-audio part 5, PROVEN)

Ordinary install failure after attempted writes takes a separate backup-restore branch (`0x100b2bf6`) and deletes staging (`0x100b28de`). This branch has no inverse NAND toggle. If the restore leaves AP magic missing, BOOT2 stays in recovery and the staged package is gone. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN)

### 5.3 Who fills the backup

The **AP**, after it confirmed ("adopt" worker, AP 0x1080c5e8, manifest parser 0x1080c250). It takes the package still
lying in `/mnt/nand_data/ota`, keeps BurnMode 1 and 2 files, removes the old backup manifest, deletes files the new
manifest does not name, copies, and commits the manifest last through `.OtaFileInfo.json.adopting`.

Consequences for us:

- An AP that **confirms but does not adopt** leaves the previous, known-good package in `/mnt/nand_ota`. RBK! then
  brings that one back at any later time. **We should not write an adopt step**: it would replace the way back with
  our own image.
- The 1.0.4.12 adoption worker preserves the image backup for a pure resource update. An empty recovery manifest returns success at `0x1080c74e–0x1080c774` before backup replacement. (stock-audio part 5, PROVEN)
- The verified December 9 backup held all six 108 files. The recorded later 109 AP-only adoption left only `nuttx_ap.bin`. A rollback from that manifest restores the AP and leaves the VAD bytes in place. (stock-audio part 6, PROVEN)

### 5.4 Decision table

The rollback rows assume a counted trial with an intact validation record and a usable backup. Blank validation with valid AP magic instead takes the ordinary boot path. (stock-audio part 6, PROVEN)

| our AP... | what happens | needs AP code R7 lacks? |
|---|---|---|
| hangs before main | nothing, until something resets the chip; that reset rolls back. No watchdog runs at AP entry | **Yes: the reset.** Without our own watchdog only the key-hold reset or an empty battery remains |
| hard-faults at once | before we set VTOR the fault goes to the ROM vectors at 0x04020000: result UNKNOWN, treat as a hang. After: our handler must call `soc_reset()`, then rollback | Yes: vector table and fault handler |
| runs, never confirms | keeps running; the next reset of any kind rolls back | No. This is the safe way to try a build |
| healthy screen, no Bluetooth | same as above while unconfirmed. The stock would roll back after 10 s, ours only at a reset | Yes: a health timer, or a fixed end of the trial |
| confirms falsely, then breaks | state is idle: **BOOT2 starts the broken AP forever**. Only AP code (RBK! or 0x800000) leads out | Yes, and it is the one case nothing outside the AP can repair |
| any of these with a bad backup | endless recovery loop (5.2) | not repairable by AP code |

## 6. Early init: what is ours, what BOOT2 already did

Stock AP order (PROVEN): 0x10190010 -> `hal_cmu_boot_setup_sp_ram` 0x101960f8 -> MSP 0x202FFFE0, MSPLIM 0x202FF3E0 ->
`NVIC_InitVectors` 0x10190090 (0x88 vectors at 0x20100000) -> `SystemInit` 0x10190314 -> `BootInit` 0x1019069c (MPU,
caches, `hal_cmu_setup` 0x10196384, `hal_psram_init` 0x10ada8) -> `_start` 0x105c1bc8 -> `nx_start` 0x105c2dc4.

**The stock AP repeats everything BOOT2 did.** Comparing the two images function by function: `SystemInit` identical
(32 of 32 steps); `hal_cmu_sys_module_init` (AP 0x10195b40, BOOT2 0x1004565c) the same 75 register steps;
`hal_cmu_setup` the same sequence (the AP only adds JTAG pads). `pmu_boot_init` (AP 0x1019287c, BOOT2 0x10042c3c) has
the same purpose, but the two versions differ in detail.

| step | in our AP | why |
|---|---|---|
| clocks, PLLs, PMU start-up, NOR timing | **leave as BOOT2 set them** | the installer itself runs its screen, I2C and NAND after exactly this init. LIKELY enough; PROVEN for the installer |
| PSRAM controller 0x40320000 | leave; do not re-run the calibration from PSRAM | same. The stock re-inits it from ITCM: `psram_init` 0x10b0c4, 200 MHz |
| interrupts off, MSP / MSPLIM, CONTROL = 0 | **ours**, first instructions | BOOT2 passes MSPLIM = 0 and its own stack |
| vector table, VTOR, fault handlers that call `soc_reset()` | **ours**, at once | VTOR points to ROM |
| FPU / MVE: CPACR \|= 0xF00000; fault enables in SHCSR | **ours** | `SystemInit` values |
| MPU | ours, optional | off at entry. Stock regions at 0x101968a8 (5 entries of base, size, attribute) |
| caches | on at entry. Clean and invalidate around anything another master reads | PROVEN on |
| copy .data, clear .bss | **ours**; PSRAM and SRAM are dirty | |
| watchdog, key-hold reset | **ours**, before anything that can hang | section 7 |
| SysTick | external clock (CSR bit 2 = 0: `hal_systick_timer_setup` 0x105da23c writes 2). The model uses 16 kHz; measure it | PROVEN source, LIKELY rate |

**Memory we may use** (from the literal loads in the stock code):

| range | stock use |
|---|---|
| 0x20100000..0x202FFFFF | AP SRAM: vectors, stack, frame buffers |
| 0x20100400..0x201004FF | hand-over data (`reboot_param`, `bl_rayneo_param`, `full_boot_info`), meant to survive a reset. **Keep free** |
| 0x00100000..0x0013063F | code in ITCM |
| 0x18000000..0x1B5FFFFF | AP PSRAM; heap 0x19D85560..0x1B600000 (`up_allocate_heap` 0x105da1e4) |
| 0x1BC00000, 4 MB | DSP image (`dsp_open` 0x1059da14) |
| 0x23000000.., 0x23C00000.. | BTH and shared RAM |

**R7 does not fit this.** It is linked for 4 MB at 0x20000000 and its first stack pointer is **0x20029D6C**. I found no
stock segment, stack or buffer below 0x20100000 or above 0x202FFFFF. Whether RAM answers there is UNKNOWN; if not, R7
dies at its first push. Link for 0x20100500..0x202FFFFF.

## 7. Watchdog and key-hold reset

**At AP entry no watchdog runs** (PROVEN for BOOT2 1.0.7.22, 1.2). The stock arms its own in `board_early_initialize`
0x10879470 -> `bes_wdt_initialize` 0x105db4d0 -> `watchdog_register` 0x108ba834. Everything before that is
unprotected in the stock too.

SP805 at 0x40082000, 16384 Hz (`hal_wdt_set_timeout_ms` 0x105c1478, `_wdt_load` 0x105c13c0, `hal_wdt_start` 0x105c13f4):

```c
void wdt_start(u32 ms) {
    REG(0x40082c00) = 0x1acce551;
    REG(0x40082000) = ms * 16384ull / 1000 - 1;
    REG(0x4008200c) = 1;  REG(0x40082008) = 3;      /* clear, interrupt + reset enable */
    REG(0x40082c00) = 1;
}                                                    /* feed = unlock, write LOAD, lock */
```

- First expiry: interrupt, the stock asserts (`bes_wdt_rest` 0x105db2a0). **Second expiry: reset.** So a hang lasts up
  to twice the load value.
- Stock values: 60 s load (0xEA60 ms), fed every 30 s by a kernel timer (300 000 ticks of 100 us,
  `watchdog_automonitor_wdog` 0x108ba800). Hang to reset: up to 120 s.
- Clock gate: 0x40000194 bits 2 and 3 must be 1 (`hal_cmu_wdt_wakeup` 0x103fb8). Both images set them at start.
- Feed from the task that proves the system works, not from a timer. A timer keeps a dead UI alive.

The other watchdogs: PMU (register 0x10C or 0x6B, bits 0x180), stopped by BOOT2 and the AP; the DSP's, interrupt 12,
only after the DSP is started; the charger's (`max17335_battery_feed_watchdog` 0x1074438c), only for manual charging.

**Key-hold reset in the PMU** works without any CPU: `pmu_power_key_hw_reset_enable(s)` 0x112ddc writes 0x7FFE to
register 0x10A, then register 0x10C = (old & 0x3FF) | s << 10 | 0x200, at most 60 s; `pmu_power_key_long_press(1)`
0x112ec4 sets bit 3 of register 0x11. (PMU types 0 and 3: 0x69 / 0x6B; type 2 skips the first part on early chips, and
only type 2 uses register 0x11.) The type byte is 0x2010731A; which one the glasses have is UNKNOWN.

- The stock sets **40 s** while an OTA is received or installed and restores **10 s** after it (AP `setLongPressReset`
  0x1099ecc8; OTA22 0x100b1c0a and 0x100adb10).
- BOOT2 soft-resets the PMU at each start, so the setting probably does not last into the AP. The value at our first
  instruction is UNKNOWN. Set it ourselves, early.
- "Restore" suggests 10 s is the normal value, and it suggests a key the user can hold (LIKELY, both).

## 8. Is the recovery in the glasses the one described here?

The 2026-12-09 owner readback matched all `0x83320` bytes of OTA22 in both recovery slots (MD5 `7b65e94f1086c84b6f7c6c45ef1ef0ea`). The same readback verified all six files of the 108 backup. The recorded later adoption of 109 left an AP-only backup. 201’s counted trial returned to 108 on the glasses. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) [Owner readback](READ-BACKUP-AND-RECOVERY.md#7-read-from-the-owners-glasses-firmware-108-2026-12-09-around-1212-china-time) · [Trial record](TRIAL-201-RESULT.md)

### Evidence collected before the readback

| evidence | points to |
|---|---|
| the 1.0.4.12 AP uses the same block, offsets, states, ADOP, resource A/B slots and BOOT2A/B words | yes: PROVEN that it was written for such a recovery |
| `nuttx_ota.bin` 1.0.7.15 holds the same constants (PEND, RBK!, magic, 0x10190011) next to each other | the scheme is stable across versions |
| the 1.0.4.12 AP is from Sep 17 2026, the studied recoveries from Nov 27 and Nov 30 2026 | the one in the glasses may be older and differ in detail |
| the AP reads a boot-info record at 0x20100480 whose writer can be "OTA"; OTA22 has no reference to it | they do differ in detail |
| `OtaValidationConfirmed: true` in our logs | nothing: it only means "state idle or just accepted" |

> **Checked against the phone logs (main session, 2026-12-08): these files are empty on the owner's glasses.**
> `otainstalllog.lz4`, `otatransfer.lz4` and `otatransfer.1.lz4` were listed with 2 bytes on 12-07 10:59 and with 0 bytes
> on 12-08 19:48 (`lens-native/rig/logs/phone-*.log`), after several installs. So the two logs below settle nothing.
> Next candidates, also under `/mnt/nand_data/`: `ota/OtaRuntimeInfo.json` (written by the recovery) and the folder `ota/`,
> read before and after the next flash of the main line. Conditions 1 and 2 stay LIKELY until then.

> **Evidence from the owner's glasses (revision 107 installed 2026-12-09 00:19 China time, read by session rayneo-fe):**
> `/mnt/nand_data/ota` was empty before the flash (on 106). About 25 s after the first answer of the new boot it held the package and the file
> **`OtaValidationConfirmed`** (`lens-native/rig/runs/20261208-111211-ota-files-before/`, `...-112021-ota-files-after/`).
>
> - AP 1.0.4.12 creates that file at one place, 0x10815a24, in `handleSystemHealthReadyForOtaValidationInternal`. It gets there
>   only if the state word in NOR was PEND or ADOP (0x10815902..0x1081591e) and `rayneo_ota_validation_confirm` succeeded.
>   (The other way in, the retry flag 0x19c77211, is set after a failed confirm on the same path; its other users were not read.)
>   The validation and OTA transfer code of 106 and 107 is byte-identical to stock (compared).
> - No AP code that writes PEND or ADOP was found. So **the recovery in these glasses put the new AP on trial: shown.**
> - The `idle` in all type 1 answers is no contradiction: the confirm runs when advertising starts, before a phone connects.
> - The backup copy ("adopt", worker 0x1080d8dc) runs after the confirm. **Only after a successful copy** does it empty the folder and
>   remove the marker (0x1080d99a; the failure branch 0x1080dad6 leaves both). Other cleaners run only for a transfer that
>   starts, fails or loses its link. So an empty folder on 107 with no transfer since means: `/mnt/nand_ota` holds the 107 package.
>   **Read again at 00:24:44, still on 107: the folder is empty** (`...-112444-ota-files-after2/listing.txt`; rayneo-fe reports no
>   reboot and no transfer in between). By this reading the copy succeeded. The files in `/mnt/nand_ota` themselves were not read.
>   Checked for another cause: between the two reads the phone app reconnected and sent only OTA types 1, 2, 3 and 11 (phone log).
>   Type 3, the space query, is `handleGetGlassHasEnoughNandFlash` 0x10811ffc, which is not among the callers of the functions that empty the folder,
>   and two such queries before the 00:20:21 read had left the files in place.
> - At that point, neither BOOT2’s attempt count nor a rollback had been observed on the glasses.

The initial plan was to inspect two logs with the FILE_READ op (it allows
`/mnt/nand_data/`):

1. `/mnt/nand_data/syslog/otainstalllog.lz4`, written by the installer itself. The line "ota validation pending:
   original ota_info[0]=..." proves this recovery sets PEND. Its texts also show which version it is close to.
2. `otatransfer*.lz4` in the same folder, written by the AP. "validation health ready: state=..." with PEND proves the
   trial boot; "validation adopt completed: succeeded=1" proves that `/mnt/nand_ota` was filled.

`/mnt/nand_ota` itself is outside the folder that op allows.

## 9. NAND, as far as the way back needs it

PROVEN from the AP: partition table at file offset 0x323b8c, `nand_map_init_default` 0x1096128c, `nand_map_load`
0x10960ef0. 1024 blocks of 64 pages of 2048 bytes = 128 MB. Pages are logical; the block map translates them.

| partition | first page | pages | blocks | mount point |
|---|---|---|---|---|
| nand_font | 64 | 10240 | 160 | /mnt/nand_font |
| nand_resource_a | 10304 | 5120 | 80 | /mnt/nand_resource or ..._backup, by the active slot |
| **nand_ota** | 15424 | 9216 | 144 | /mnt/nand_ota (the backup, 18 MB) |
| nand_resource_b | 24640 | 5120 | 80 | the other of the two |
| nand_data | 29760 | 34496 | 539 | /mnt/nand_data (staging, logs) |

- **Physical block 0 holds the block map**: 4 KB records of two pages, magic 0x4E414E44 'NAND', version 2, sequence
  number at +8, checksum at +0xC; the highest valid sequence wins. If no record is valid, the stock builds a default
  map **and saves it**, which can move blocks away from their data.
- File system: littlefs. **A partition that does not mount is formatted**: `nandflash_mount_all_partitions` 0x108f7b5c
  mounts with "forceformat" on failure, and OTA22 has the same code (0x100b3e76). One bad write of ours to nand_ota or
  to block 0 can make the recovery erase the backup it needs.

**Rule: no build of ours writes NAND until the driver, including the block map and ECC, has been compared with the
stock.** Reading is enough for the first stages; the rollback needs no NAND access from us.

Staging an install: files in `/mnt/nand_data/ota/`, and `OtaFileInfo.json` there, an array of
`{"Name","Size","Md5","BurnMode","BurnAddr","BurnPath"}`. BurnMode 1 = whole image, target chosen by name (`nuttx_ap.bin`,
`nuttx_bth.bin`, `nuttx_apc1.bin`, `nuttx_audio.bin`, `nuttx_ota.bin`); 2 = raw copy to the `BurnAddr` list; 3 = a
resource file the AP has placed itself. Sync, read back, check MD5, then `enter_recovery()`.

The stock also receives ZIP packages but unpacks them in the AP. Neither studied recovery has ZIP code.

## 10. Ways in for the user

| way | mark |
|---|---|
| hold the key until the PMU resets the chip. With an unconfirmed AP that means rollback | code PROVEN; that the crown / button is wired to this PMU input is LIKELY |
| a key combination read by BOOT2 that forces recovery | none: `BootSelect` tests only `sw_bootmode`, the validation state and the AP magic. PROVEN for OTA22 |
| the long press that resets the glasses in the stock UI | AP code (`longPressAndEnterFactoryReset` 0x106d7780). Gone with our AP |
| USB or UART download mode of the ROM / BL | UNKNOWN. `sys_bootloader_enter` and hardware boot-mode bits exist in the AP, the code that acts on them is in BL or ROM |
| shell on the recovery's serial console | `nsh` is in OTA22; whether its pins are reachable without opening the glasses is UNKNOWN |

## 11. Peripherals: stock functions to read next

Addresses are in the 1.0.4.12 AP. R7 drives only what the model asks for: UART, GPIO, LCDC, I2C0, and Bluetooth through
the model's mailbox. **OTA22 is the best second reference**: a small NuttX that powers the panel, reads the gauge and
mounts NAND, with far less around it (board init 0x100a25cc).

| area | read | facts already seen | R7 |
|---|---|---|---|
| board order | `board_late_initialize` 0x10879480, `board_later_pre_init` 0x1087901c | expander pin 0x51 high first; then three GPIOs high, 2 ms, NAND, I2C 0-2, gauge, panel | none of it |
| panel supply | `max77713_driver_init` 0x10822e10, `max77713_en` 0x10822dc4 (GPIO 0x2B) | on I2C; 10 ms after enable; registers 0x0C, 0x10, 0x11, 0x12 | nothing |
| panel | `iv_lcdc_power_on` 0x1074fbac, `iv_panel_pin_init` 0x1074f980, `iv_panel_power_on` 0x1074f9b8, `iv_lcdc_init_reg` 0x1074ffa0, `iv_lcdc_check_pwr_on` 0x10751f88 | pins safe, 100 ms; GPIO 0x4C and 0x4D (reset) high; 0x2D (1.8 V) high; 0x2C (1.2 V) high, 1 ms apart; reset low 5 ms, high 5 ms; 160 ms; read the ID | no power-up, no ID |
| LCDC / QSPI | `rayneo_lcdc_panel_init` 0x10754b9c, `rayneo_lcdc_qspi_init` 0x1075509c | two QSPI links, one per eye; registers at 0x401C0000 | 0x401C0000 without clocks or pads |
| I2C pads | `hal_iomux_set_sys_i2c0..4` 0x106818..0x10686c, `hal_i2c_open` 0x1090ec | | controller only |
| crown | `mixo_ots_hardware_reset` 0x108dc660, `pmu_mixo_ots_power_vsensor` 0x112f10, `mixo_ots_init` 0x1095c388 | PMU sensor supply off, expander 0x51 low 150 ms, high 3 ms, supply on 3 ms | reads it as if powered |
| button / fold | `board_button_initialize` 0x108c6374, `hall_driver_init` 0x1073ff04 | | raw GPIO |
| **Bluetooth radio core** | `btdrv_start_bt` 0x105905b0, `bt_controller_open` 0x1059dc4c, `hal_psc_bt_enable` 0x10195660, `hal_cmu_btc_start_cpu` 0x104824 | see below | none |
| BTH host core | `rptun_ops_ap2bth_start` 0x12bbac -> `bt_host_open`; `up_rptun_init_ap2bth` 0x12bcb8 | message 0xFFFFFF10 starts the link | model mailbox |
| APC1 | `rptun_ops_ap2apc1_start` 0x12b8c4 -> `cp_subsys_open` | | none |
| audio DSP | `dsp_open` 0x1059da14, `hal_cmu_dsp_start_cpu` 0x103ef0 | 4 MB copied from 0x30E10000 to 0x1BC00000, then power, clock, reset, start | none |
| NAND | `bes_nand_initialize` 0x108c69b0, `nandflash_open` 0x1058cbec, `nand_map_*` 0x10960ea4.. | section 9 | none; its OTA stage is RAM at 0x19000000 |
| gauge / charger | `max17335_register` 0x10746398, `sc8315_driver_init` 0x108d9bcc, `cb_vbus_detect_venus_init` 0x1082da98 | | none |
| light, LED, sensors | `w1160_driver_uorb_init` 0x1081da74, `aw21104_init` 0x108da344, `cb_sensor_init` 0x10857320 | | none |

**The Bluetooth radio core's program is inside the stock AP image**, not in a partition of its own (PROVEN):
`bt_controller_open` copies 0x98AD4 bytes from 0x309FDC00..0x30A966D4 (file offset 0x86DC00 of `nuttx_ap.bin`) to
0x68400000 and starts it at 0x60486FBD with stack 0x6800C258. The BTH partition holds another core's image. Our AP
overwrites the partition this program is in, so **our image must carry those 625 364 bytes as data**, or there is no
Bluetooth. That needs a decision: `R8-CONTRACT.md` says the other cores' images sit in their own partitions.

## 12. What the 1.0.4.12 AP expects from its recovery

PROVEN from its code: start by `sw_bootmode` 0x800000; input in `/mnt/nand_data/ota` with `OtaFileInfo.json`; a result in
`OtaRuntimeInfo.json` (install result code); the validation block with PEND; rollback on RBK!; a backup in
`/mnt/nand_ota`; NAND resource slots by +0x40 / +0x44; two recovery slots. It names no recovery version and has no text
"nuttx_ota" or "OtaInstallResume", so the two-stage update of the recovery itself belongs to the installer alone.

**Never ship `nuttx_ota.bin` in a package of ours.** A backup without that image takes the direct restore branch at `0x100b20c6–0x100b20ce` and skips the recovery-image write. After a successful restore, the common path at `0x100b21f2` still rewrites the live BOOT2 route from the saved validation words. (stock-audio part 5, PROVEN) [Guard analysis](hw/boot.md#after-the-stock-audio-study-2026-12-11)

## 13. R7 against this document

| R7 | effect on the glasses |
|---|---|
| RAM at 0x20000000, stack 0x20029D6C | may fault at the first push (section 6) |
| no watchdog, no fault reset, no key-hold setting | a hang stays a hang |
| never writes the validation block, but answers `"OtaValidationConfirmed":true` (`nuttx/rayneo_ota.c:259`) | the phone is told the install is final; the next reset rolls it back. Report the real state |
| receives an update into PSRAM 0x19000000 | nothing reaches NAND: no second flash from R7 |
| no radio core program | no Bluetooth |

## 14. Open

1. The physical torn-write states and their recovery outcomes remain open. (stock-audio part 5, UNKNOWN)
2. Backup contents after subsequent adoptions need a dated readback. (stock-audio part 6, UNKNOWN)
3. The complete path through BL, including watchdog handling and rejection of a bad BOOT2, is still open. (stock-audio part 6, UNKNOWN)
4. ROM reaction to a fault with VTOR = 0x04020000.
5. PMU type, key-hold time at AP entry, which key it is.
6. RAM below 0x20100000 and above 0x202FFFFF.
7. See [the recovery runs](RECOVERY-RUNS.md) for the modeled counted-trial and empty-backup outcomes.
