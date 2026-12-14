# The stock recovery, run: does it bring a dead AP back?

Runs of recovery images 1.0.7.22 and 1.0.7.15 in the emulator, 2026-12-08. **“The model” refers to those Renode runs.** The later owner readback identifies both recovery slots as 1.0.7.22. (stock-audio part 5, PROVEN) Addresses refer to `nuttx_ota.bin` 1.0.7.22 unless marked “AP” (1.0.4.12).

**In the model a dead AP came back as revision 107 when four things held:** the trial record in NOR was complete (PEND), somebody or something reset the chip, the backup in `/mnt/nand_ota` was complete and correct, and the Bluetooth core's flash chip passed the recovery's check. If one of them fails, section 1 says what happens instead.

## 1. Results

Start image: revision 107 installed and confirmed, the 107 package in `/mnt/nand_ota` as the 1.0.4.12 AP leaves it, one new AP staged in `/mnt/nand_data/ota`, and the request for the recovery written. The new APs are images of ours with a valid header. "Reset by hand" ends the boot and starts the next one with the boot-mode word kept; it stands in for the key-hold reset, which is not modelled.

### The AP is bad, the backup is good

| | scenario | 1.0.7.22 | 1.0.7.15 |
|---|---|---|---|
| b | new AP hangs at its first instruction, reset by hand | **107 back** | **107 back** |
| b3 | the same with a new AP as large as 107 (note 1) | **107 back** | **107 back** |
| c | new AP executes an undefined instruction at once, reset by hand | **107 back** | **107 back** |
| d | new AP runs, never confirms, reset by hand after 30 s | **107 back** | **107 back** |
| b2 | as b, nobody resets for 150 s | nothing came to help for 150 s: no watchdog runs when the AP starts. After the reset by hand **107 back** | not run |
| e8 | as b, `/mnt/nand_data` destroyed, backup intact | **107 back** | not run |

“107 back” means the six backup files were written, the AP matched the 107 image with its boot word and revision 107 reached its shell. Recovery compares mode-1 writes to the source file and checks driver success for mode-2 writes. (stock-audio part 6, PROVEN)

Note 1: the small trial images replace only the first 16 KB of 107, so the rest of it was still in NOR when the rollback began. b3 starts from a partition without any of 107 in it. It is the proof that the whole image comes out of the backup.

### The backup or the second chip is not good

| | scenario | 1.0.7.22 | 1.0.7.15 |
|---|---|---|---|
| e1 | backup empty | **endless loop**, 4 rounds watched | **the same**, 4 rounds |
| e2 | AP file missing, manifest there | **endless loop**, 4 rounds | not run |
| e4 | manifest missing, files there | **endless loop**, 4 rounds | not run |
| e7 | whole NAND blank, block map too | **endless loop**, 3 rounds. The recovery formats the volumes and goes on | not run |
| e6 | backup complete, the Bluetooth core's flash does not pass the check | **endless loop**, 3 rounds. 107 is written, without its boot word (section 4) | **the same**, 3 rounds |
| e3 | backup AP file cut to 4 MB | **dead for good.** Written, "verify ok", boot word set, state cleared. The mixture of 4 MB of 107 and the bad AP then starts at every reset and hangs | not run |
| e5 | one bit wrong in the backup AP file | **accepted.** The damaged image is written and started. It reached its shell, because that bit did not matter there | not run |

e3 and e5 show that the restore uses the file without comparing its size or MD5 to the manifest. The flash-to-file comparison applies to mode 1. Mode 2 relies on driver status and flush. (stock-audio part 6, PROVEN) In these runs a missing file kept `RBK!`, and e3 cleared validation with a dead AP.

### The power fails

The old AP is a small image here, not 107, so that a rollback takes seconds. "Cut" means: the chosen flash operation is done, not done, or half done, then everything stops; the boot-mode word is lost unless noted. The validation block is one sector, and every change of it erases and programs it. After the erase it reads as blank, and blank means "confirmed".

| | cut | 1.0.7.22 |
|---|---|---|
| f11, f12, f13 | while the install writes the AP | install repeated, trial, **old AP back** |
| f16 | before the first erase of the block at the end of the install: the AP has its boot word, there is no trial record yet | **bad AP starts for good** |
| f1 to f7 | after each of the seven erases that write the trial record | **bad AP starts for good**, each of the seven |
| f17 | before BOOT2's erase for "attempt 1" | **old AP back** |
| f18, f8 | in the middle of that erase, or after it | **bad AP starts for good** (f8 with 1.0.7.15 too) |
| f19 | while "attempt 1" is programmed | **old AP back** |
| f9, f10 | after the first or second erase at the start of the rollback | **bad AP starts for good** |
| f14, f15 | while the rollback writes the AP | rollback repeated, **old AP back** |

So the writing of the AP itself survives a power cut. The short moments in which the validation block is blank do not. "For good" means: at both resets that followed the bad AP was started, in state idle or blank. An AP that looks at the block itself and asks for the rollback closes these gaps as long as it runs at all; ours does that (`hw/boot.md`, "The guard", run by the boot agent).

### The AP takes part

| | scenario | 1.0.7.22 |
|---|---|---|
| a | new AP confirms (writes idle) | stays through two more resets; the recovery does not run again |
| g1 | the AP asks for the recovery, a package is staged | the recovery installs it, trial, the new AP confirms and stays. The request alone writes nothing to the flash |
| g2 | a confirmed AP writes RBK! and resets | **107 back** from `/mnt/nand_ota`, without a trial before it |
| g3 | the AP asks for the recovery, nothing staged | the recovery finds nothing to install and resets; the same AP starts again, its partition unchanged |

Dropped, because the boot agent has shown the same on our real trial image with these tools: the AP's own watchdog (w) and the AP that resets itself (d2). See `hw/boot.md`, section 9.

For every run `runs/recovery/<batch>/<version>/<scenario>/` holds the serial log, the flash and reset events, the validation block before and after each boot and the SHA-256 of the AP partition (`result.json`). `recovery-run/summary.py <batch folder>` prints them. The folder is not in git. `batch2` to `batch5` count, except e3 in `batch2`: its small trial image left the rest of 107 in NOR, so the short file looked like a full restore (repeated in `batch3`). `1.0.7.22/` beside them is older and partly from an earlier model.

## 2. The chain as it ran (scenario b)

| boot | validation block before | what ran | after |
|---|---|---|---|
| 1 install | idle | installer writes the AP, then its boot word, then the trial record in seven separate erase and program cycles | PEND, attempts 0 |
| 2 trial | PEND, 0 | BOOT2 writes attempts = 1, **then** jumps to the AP, which hangs | PEND, 1 |
| 3 after the reset | PEND, 1 | BOOT2 does not start the AP; the installer restores audio, AP, BTH, APC1, smf.json, VAD, then writes the boot words of AP, BTH, APC1, then clears the state | idle, attempts 1 |
| 4 | idle | BOOT2 starts revision 107; serial log up to `NuttShell (NSH) NuttX-Strix OS 1.0.4` | idle |

SHA-256 of the AP partition (0x190000, 0x9F0000 bytes) after boot 3 and after boot 4: `ce097ce7...15b7f5` in b, c and d, `6a11265a...8cfc9515` in b3, the same with both recovery versions. The two differ because the recovery erases only as much as the image needs, so behind it lies what was there before. The image itself is in both cases byte for byte the 107 AP with the boot word set.

The installer keeps its result in `/mnt/nand_data/ota/OtaRuntimeInfo.json`: code 16, "post boot health rollback". Revision 107 had removed that file 20 s after its start, so on the glasses it would have to be read early. `/mnt/nand_data/syslog/otainstalllog.lz4` stayed.

## 3. What needs only BOOT2 and NOR, and what needs a good NAND

| step | needs |
|---|---|
| count the trial (attempts 0 to 1) | BOOT2 and NOR sector 0x30188000. Seen running |
| refuse a second start of an unconfirmed AP, enter the installer | BOOT2 and the same sector. Seen running |
| obey RBK! | the same. Seen running (loop of e4) |
| **write the old AP back** | **NAND: `/mnt/nand_ota` mounts, its `OtaFileInfo.json` is valid, every file it names is there.** There is no second copy of the AP in NOR |
| finish the full image rollback | BTH NOR for the three writes to device 1 (§4). Case e8 shows the full restore can complete without `nand_data`. The staged marker on `nand_data` controls the separate resource toggle. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) |

So NOR alone can stop a bad AP from starting again. It cannot bring the old one back. The files in the NAND are taken as they are (e3, e5).

## 4. The BTH flash can stop a full rollback half-way

Three files in the full 107 backup target device 1: `nuttx_bth.bin`, the second copy of `smf.json` and the VAD library. Recovery drives BTH NOR directly through controller `0x50140000`. An AP-only restore requests no device-1 writes. Recovery’s initial module registration can still stop on invalid geometry (`0x100b1cb0–0x100b1cf8`). (stock-audio part 6, PROVEN)

- Device-1 read-delay calibration compares 12 words at `0x283fe000` with the table at `0x20100ab4` (`0x00102600`, address selected at `0x001027ae`). If calibration fails in the modeled case, opening fails with code 7. (stock-audio part 6, PROVEN)
- The chip then reports block size 0, and each try ends with “invalid flash geometry mod=42”. Module 42 (`0x2a`) is the BTH image, table row `0x1801744c`. The VAD library is module 36 (`0x24`), table row `0x1801740c`. (stock-audio part 6, PROVEN)
- The restore stops at that file. By then audio and AP are written, but **the boot words are written only after all files**, so the AP has none. The state becomes RBK! and the recovery resets into itself. Nothing in the loop repairs the chip.

The VAD reservation ends at `0x283fe000`, before the calibration pattern. BTH factory data is in the following sector at `0x283ff000`. The model includes the calibration bytes because this full restore writes device 1. (stock-audio part 6, PROVEN)

For the glasses: the 107 package held `nuttx_bth.bin` and its install ended with the trial state. If the recovery there makes the same check, the chip passed it that night. That is an inference. **Our AP must never write to the Bluetooth core's flash.**

The panel is different: in the model it does not answer, the recovery logs "Failed to init rayneo panel" and goes on. A dead panel did not stop a rollback.

## 5. What the user would see in the endless loop

From the serial logs of e1 and e4: every round loads the "installing" pictures from the NAND resources, draws the first of three, logs "validated ota backup not found" (code 15) and "keep validation rollback state and retry", and resets into itself. A round took 4 to 6 s in the model, in e6 18 to 22 s; real flash is slower. The frame the recovery left after an install shows a small glasses icon with three progress dots, drawn once per eye. The panel itself does not answer in the model, so whether the real one lights up was not seen.

On the glasses that would be: an update picture that starts again and again, no Bluetooth, no old firmware. The recovery sets the key-hold reset to 40 s in each round, and such a reset only starts the next round. I found nothing in the loop that gets out of it without writing `/mnt/nand_ota` or the state word from outside. In e6 each round also writes the whole AP again, about 22,000 flash operations.

## 6. Corrections to the study

1. **A power cut in the validation block is not harmless.** The study says: blank = idle = normal boot. With a bad AP in place, that "normal boot" starts the bad AP for good (f8, f9). The gap is short but it exists in BOOT2's first write and again at the start of every rollback.
2. **The recovery runs from 0x40000, not from 0xE0000, when `ota_info[4]` is blank.** The image is linked at 0x10040000, and its table calls that slot `ota_b` and the other `ota`. Only 0x5A5A5A5A turns on the address remap by 0xA0000 (read in the code; the model ran only the first case).
3. **The loop has one exit**, for a package without any BurnMode 1 or 2 file: no backup manifest, a staged manifest that is an empty list, and the resource marker set (0x100b1ed4 to 0x100b2046, read only). It does not help us.
4. `/mnt/nand_ota/OtaFileInfo.json` is the package manifest **reduced to the BurnMode 1 and 2 rows**: the AP builds the reduced list when it stages the package (AP 0x1080bb38) and the backup is a plain copy of it.
5. The restore uses file length and skips manifest size and MD5 comparisons (e3, e5). Mode 1 compares flash against the file at `0x100b10e4–0x100b11be`. Mode 2 uses driver results at `0x100b1974–0x100b19a4` and performs no flash-to-file comparison. (stock-audio part 6, PROVEN)
6. Confirmed by running: one trial, counted by BOOT2 before the AP's first instruction; no watchdog at AP entry; restore order and the loop on a missing manifest.

## 7. Recovery comparison and the owner’s readback

Versions 1.0.7.15 and 1.0.7.22 were compared byte for byte. The first 0x22666 bytes, with `BootSelect` and the code for the validation block, differ only in a handful of bytes that are addresses or build marks. In the installer, 104 of 117 functions have identical instructions. The main function has the same length and differs only where its constants lie; the other twelve were not gone through one by one.

Both versions were run in b, b3, c, d, e1, e6 and f8 and did the same. Where section 1 says "not run" for 1.0.7.15, only the comparison of the code speaks for it.

Both owner recovery dumps dated 2026-12-09 match all `0x83320` bytes of OTA22 (MD5 `7b65e94f1086c84b6f7c6c45ef1ef0ea`). That readback verified the six-file 108 backup. The later 109 record gives a distinct AP-only backup. Trial 201 ran on the glasses with `OTAV/PEND/1` and returned to 108. The failure and cut timings above come from the model. (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) [Readback](READ-BACKUP-AND-RECOVERY.md#7-read-from-the-owners-glasses-firmware-108-2026-12-09-around-1212-china-time) · [Trial record](TRIAL-201-RESULT.md)

## 8. The model, and why each part is there

`RayNeo-emulator/platform-recovery/` is a copy of `platform/`; the original is unchanged. **The recovery image is not patched.** Hooks only write log lines.

| added | reason |
|---|---|
| fast timer at 0x40002000, lines 66 and 67 | the recovery's timer table (0x20103178, interrupt bytes 3A 3B 42 43 at 0x201010D4). The AP uses 0x40005000. **This alone was what stopped the earlier attempt**: without it the main thread never ends its first wait |
| chip reset: 0x400800C8 = 0x4000 ends the boot | `hal_cmu_reset` in both images; nothing after it is meant to run |
| `sw_bootmode` 0x40080038 kept over a reset, lost at a power cut | kept: the AP's request for the recovery works only that way. Lost: an assumption |
| register 0 of the analog chips always reads as the ID | the recovery writes the key 0x5FEE there, then starts the AP, whose `hal_analogif_open` (AP 0x10196158) still wants the ID |
| watchdog SP805 at 0x40082000 | ARM DDI 0270; the stock driver uses exactly these registers (0x10082a5c, 0x10082a90) |
| PMU power-off, register 0x4F bit 0 written many times | the stock shutdown writes it 100 times |
| every erase and program counted, power cut before, in the middle of, or after any of them | test tool, not a device |
| 48 bytes at 0x283FE000 in the start image | section 4 |

Not modelled: the first-stage loader (the runner starts BOOT2 itself), the time flash needs, bad blocks and ECC, the panel's answers (the frame in RAM can be looked at), the key-hold reset as such, and the ROM's reaction to a fault. Scenario c therefore says nothing about what the ROM does with a fault on the glasses.

## 9. Run it

```
RENODE=... ~/Project/RayNeo/.local/companion/bin/python \
  RayNeo-emulator/recovery-run/scenarios.py b --batch <new name> --work <folder for the large images> [--recovery 1.0.7.15]
```

Without `RAYNEO_OTA` (an extracted package) the runner unpacks revision 107 from `lens-native/firmware/build` into `RayNeo-emulator/.local`. `tiny_ap.c` holds the failing APs; they are for the emulator only. The runner writes the process number of its own Renode to `renode.pid`; stop only that one, other benches use the same command line.
