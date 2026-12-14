# Reading the backup and the recovery out of the glasses (for firmware 108)

For the firmware agent of rayneo-fe. Stock AP 1.0.4.12 (`.local/StrixOS-1.0.4.12/nuttx_ap.bin`, names from
`.local/stock-symbols.json`). Read from the disassembly; **nothing here was run**. Thumb addresses: add 1 for a call.
PROVEN = the code was read. Everything is read-only.

## 1. NOR 0x30000000..0x3018FFFF: plain memory reads

Cached window 0x10000000 + offset, uncached window 0x30000000 + offset. Use the uncached one.

- The stock's `norflash_api_read` 0x0012C86C is, when nothing is pending, a byte copy from the mapped address
  (loop at 0x0012C94E..0x0012C954). No command goes to the chip. PROVEN
- The stock also loads words from 0x30188000 directly, e.g. `ota_nand_resource_get_active_slot` 0x10196580. PROVEN
- So reading does not stop the AP from executing out of the same NOR: an instruction fetch is the same kind of access. LIKELY

Recommended: check the range in your code, take the stock's lock, `memcpy` a slice of at most 4096 B from
0x30000000 + offset into RAM, release the lock, send from RAM.

| function | address | what it does |
|---|---|---|
| `_norflash_api_mutex_wait()` | 0x0012C2BC | takes the flash API's mutex, waits for ever; returns without it if interrupts are masked |
| `_norflash_api_mutex_release()` | 0x0012C2E0 | gives it back |

Locking, as read:
- `norflash_api_erase` 0x0012CB44 and `norflash_api_write` 0x0012CC78 hold that mutex for the whole operation, and turn interrupts off
  unless the module was registered as asynchronous (`_norflash_api_int_lock` 0x0012C310). PROVEN
- `ota_flag_write_word` 0x1019652C does **not** take the mutex. It keeps interrupts off from its read to its program, so a thread cannot
  see the gap. PROVEN. An interrupt between two of your slices can still change the record: read 0x188000..0x18803F in one slice.
- Do not hold the mutex while sending.

**Do not use** for this:
- `app_flash_read` 0x0012D450 / `app_flash_sync_read` 0x0012D45E: they assert, i.e. the AP stops, when the module is not registered or the
  range is wrong (0x0012D06E, 0x0012D0CC). Module 0x2B covers only 0x30188000..0x3018FFFF.
- `norflash_api_register` for a new module: it changes the stock's table.
- `hal_norflash_read` 0x001013BC: a command to the controller. It must run with interrupts off, as `ota_flag_write_word` does it.

Not known: whether the stock's memory protection allows reads of the whole range. The early table at 0x101968A8 has five regions, none of
them in NOR; tables set later were not searched. The first read of each 64 KB on an emulator shows it there only, so on the glasses begin
with one slice at 0x188000, which the stock reads itself, then 0x40000, then 0.

| offset | length | content | expected |
|---|---|---|---|
| 0x000000 | 0x40000 | first loader | never seen by anyone; the length is inferred from the gap |
| 0x040000 | 0xA0000 | recovery, slot `ota_b` in its own table; runs when `ota_info[4]` is blank | an image linked at 0x10040000 |
| 0x0E0000 | 0xA0000 | recovery, slot `ota` | the same, or blank |
| 0x180000 | 0x8000 | `ota_info`: word +4 = 0xFFFFFFFF or 0x5A5A5A5A selects the slot | |
| 0x188000 | 0x8000 | validation record | below |

Validation record, words from 0x30188000: +0x20 magic 0x4F544156; +0x24 state (0xFFFFFFFF idle, 0x50454E44 PEND, 0x52424B21 RBK!,
0x41444F50 ADOP); +0x28 rollback count; +0x2C, +0x30, +0x34 the `ota_info` words; +0x38 boot attempts; +0x40, +0x44 resource slot.
Details: BOOT-AND-ROLLBACK.md, section 3.

## 2. MD5 of a file, in slices

| function | address | arguments |
|---|---|---|
| `md5_init` | 0x10778328 | `(ctx)`; the context is 0x58 B |
| `md5_update` | 0x107789EC | `(ctx, data, length)` |
| `md5_final` | 0x10778A8C | `(out16, ctx)`: **output first**. Clears the context |
| `open` / `read` / `close` | 0x10863524 / 0x108639CC / 0x10861CAC | the stock opens for reading with flag **1** |
| `md5_file` | 0x10778B2C | `(path, out16)`; 0 or a negative errno. Works, but cannot be cancelled |

`md5_file` shows the order (1024 B from `malloc`, read, update, final, close). For a cancel and a busy answer do the same loop yourself: 4096 B
per read, look at cancel / microphone / OTA after each, sleep for a tick every few slices, so that lower threads run too. It needs no lock
of ours; the file system has its own. **Count the bytes read and report that as the size**: it needs no size field from the listing.
A read error must give an error, never an MD5: `md5_file` writes a digest even then.

## 3. `/mnt/nand_ota` as it should be

LittleFS, 144 blocks (18 MB), mounted by the stock at boot. It is written only after a confirmed update ("adopt", worker 0x1080D8DC), from
`/mnt/nand_data/ota`. The manifest is written last, through `.OtaFileInfo.json.adopting`.

The table records the full 107 package used as the original reference. For the owner’s verified 108 readback, see §7. (stock-audio part 6, PROVEN)

| file | size | MD5 |
|---|---|---|
| nuttx_ap.bin | 9570356 | 56303dc2e3b1f9159593af9f233250a2 |
| nuttx_audio.bin | 1461920 | 48875f980a99b02cc4604e7713f43a52 |
| nuttx_apc1.bin | 1420248 | 38873f2d0faf496f19d1967a7a1efb41 |
| nuttx_bth.bin | 1160160 | 489c4b5ec6ca1d56d3888aaf0ead2182 |
| pil_algo_vad_demo.dll | 433432 | 42f8be3a5c68057fb48ea05e4a44893a |
| smf.json | 23510 | 034143a8ce874eb018217be74d2be63a |
| OtaFileInfo.json | not fixed | the package's list cut down to the rows with BurnMode 1 and 2: read it whole |

Sizes and MD5s are from the manifest of `rayneo-io-glassly-cfw-1.0.4.12-r107.ota.zip`; 14,069,626 B together.

How to judge it:
- good: the list parses, names these six, and each has the size and MD5 that the list gives **and** that this table gives;
- `.OtaFileInfo.json.adopting` there, or no `OtaFileInfo.json`: the copy was cut short. A rollback then loops for ever (emulator, recovery 1.0.7.22);
- a file shorter than the list says: recovery 1.0.7.22 does not notice (emulator). This is why the hash is needed and the listing is not enough.

The owner’s December 9 readback under 108 verified all six files against its manifest. The later recorded 109 adoption used an AP-only package and left only `nuttx_ap.bin` in the backup manifest. Recovery writes the entries it finds there (`0x100b0724`, `0x100b07ce–0x100b084a`), so a return to 109 from that backup leaves the raw VAD library in place. (stock-audio part 6, PROVEN) A fresh readback would establish the current manifest and digests. (stock-audio part 6, UNKNOWN)

## 4. Use of the dumps

They stay on this Mac, in the rig's run folder. They are the vendor's code: never in a repository with a remote, never published.
We run the recovery from the glasses in our emulator with `RayNeo-emulator/recovery-run/`, and compare it with 1.0.7.15 and 1.0.7.22.

## 5. One more fixed answer: which chips are in these glasses

Added after the hardware review of 2026-12-08. Our own firmware writes to the power chip with a frame whose length depends on its type, and
we do not know the type in these glasses. The stock has it in RAM. All of it is a plain read of memory, no bus access, no call that can fail:

| what | where | how it is made |
|---|---|---|
| power chip (PMU) type, 1 byte | 0x2010731A | `pmu_get_chip_type` 0x1019276C returns it |
| its metal version, 1 byte | 0x20107319 | `pmu_get_metal_id` 0x10192778 returns it |
| long register frames in use, 1 byte, 1 only for PMU 0x18F | 0x201073B3 | set in `hal_analogif_open` 0x10196130 |
| NOR chip IDs, 3 bytes each, devices 0 to 2 | 0x2010461A + 0x3C x device | `hal_norflash_get_id` 0x100F88 copies from there |

A fixed list in the firmware is enough; no address from the phone. Twelve bytes in one answer, for example at the end of DIAG or as its own op.

## 6. What our image leaves in RAM after its trial

If a trial of ours dies before Bluetooth is up, its record is only in RAM. In the emulator it survives the rollback: after the trial, the second
stage, the recovery and its reset, and 26 s of running 107 without a phone, not one byte of it had changed. On the glasses it also needs the RAM
to keep its content over the chip reset; not known.

| from | length | what |
|---|---|---|
| 0x202E0000 | 0x2000 | the records of the last run and of the one before. Valid if the first word is 0x52384252 |
| 0x202E2000 | 0x4008 | the log: magic, count, 16 KB ring |

Reading them **in place** is right by the stock's code (1.0.4.12, read by the boot agent, 2026-12-08): its only malloc heap is in PSRAM
(0x19D85560..0x1B600000, `up_allocate_heap` 0x105DA1E4), and so are its four small pools. In this RAM (0x20100000..0x202FFFFF) it uses static data up to
0x20294D24, its own records up to 0x202A3980 and the start stack from 0x202FF3E0; no instruction loads an address between the last two. The banks stay
powered, also in light sleep. So no copy at boot is needed, as long as 108's own code puts nothing there. Checked in the emulator, too: 107 behind a
rollback, 297 s with radio and phone, page, pictures, 60 s of microphone and all 362 questions of the app: 0 bytes of both ranges changed. Not covered: hours of
real use, sleep in the case, a crash inside 107.
Give the ranges out only if the first word is right.

## 7. Read from the owner's glasses (firmware 108, 2026-12-09 around 12:12 China time)

Reported by the session that runs 108; the files themselves stay in the rig's run folder on this Mac.

| item | value | meaning for us |
|---|---|---|
| PMU type | 0x06 | the type our image was written and tested for (0x18F). The analog step of candidate 2 runs only with it |
| metal version | 1 | **Corrected 2026-12-10:** PMU register 0 reads 0x18F0 on the owner's glasses (201, direct read). The stock's derived 'metal version 1' (read_hw_metal_id) is this same chip, not register 0x18F1. (Read earlier as "register 0 reads 0x18f1".) analog.c accepted only 0x18f0 and would have done nothing; fixed to accept 0x18fX as the stock does. The chip's own metal (fuse word 0x15) was not read; both of its branches are handled |
| long register frames | 1 | as expected with type 6 |
| NOR IDs, devices 0 to 2 | c8 63 17, 00 00 00, 00 00 00 | the stock driver's three flash IDs; only device 0 is the AP's NOR. Entry 6 of the stock's table (8 MB, up to 166 MHz). The stock is built for two chips side by side, so LIKELY two of these. Our NOR code needs no change for it (boot agent, 2026-12-09) |
| crash record | from 2026-12-04 14:25:31 | the self-reboot of 07:26 left none: LIKELY the watchdog's second stage |
| our RAM record | "no record" | right: nothing of ours has run there |
| backup, nuttx_audio.bin | 1,461,920 B, MD5 48875f98…43a52 | as its list and as the package |
| backup, all six files (read 2026-12-09 15:21 to 15:24) | nuttx_audio 1,461,920 B; nuttx_ap 9,572,912 B, efc8280d…; nuttx_bth 1,160,160 B; nuttx_apc1 1,420,248 B; smf.json 23,510 B; pil_algo_vad_demo.dll 433,432 B | every MD5 as the list and as the 108 package: a rollback brings 108 back |
| recovery, both slots (NOR 0x40000, 0xE0000) | identical to each other; the first 537,376 bytes are byte for byte 1.0.7.22's nuttx_ota.bin | the recovery our way-back runs used most. 1.0.7.15's differs |
| validation block | +0x20: OTAV, then ffffffff, 00000000, ffffffff | no trial pending |
| ota_info | word 1 = 0x5A5A5A5A | the second slot is run through the remap |

Copies of the regions: rig run folder `20261209-022139-nor-backup` (rayneo-fe's, read only for us) and our scratch folder.
Gates 1 and 2 of FIRST-TRIAL.md: the facts are in. They close when the chains against 108, started from these very regions, have passed with the image that goes to the glasses.
