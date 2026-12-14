# The first trial on the real glasses

Our image runs once, for a fixed time (it names itself `KRIS-NUTTX/201`, the next ones 202 and on; the other route's are 101 to 108), writes no flash and resets itself; the stock recovery then writes the firmware in service back, today revision 108 of the other route. What we want to know must leave over
Bluetooth meanwhile: `firmware-rewrite/tests/glasses/trial.py` fetches it. On the glasses, 201 ran for 600 s and returned to 108. The phone could read 201’s log only after 108 returned, since 201 advertised the fallback address throughout its run. [Trial 201 result](TRIAL-201-RESULT.md)

## 1. What must be true before

| gate | why | state, 2026-12-09 |
|---|---|---|
| The backup `/mnt/nand_ota` in the glasses was read: manifest and every file, size and MD5 as in the package in service | the rollback checks neither. A file missing: endless recovery loop. A file damaged: dead for good (RECOVERY-RUNS.md, e1 to e5) | **closed 2026-12-09**: read on the glasses: all six files as in the 108 package (READ-BACKUP-AND-RECOVERY.md). In the emulator (hw/storage.md section 11, "Against 108"): our driver finds this backup 6 of 6 in every state of both chains with 201; after the rollback 108's own read finds it 6 of 6 with the package's MD5s |
| The recovery in the glasses was read, and that very image has brought the old firmware back in our emulator: `tests/storage/wayback.py` from the regions read, with the image that goes to the glasses | a rollback was never seen on these glasses | **closed 2026-12-09 for 201** (16269a7). With the package for the glasses, a09dc399…3444 (storage scratch `emu/r201ap-1/handover.txt`): take, 36 slices, only the AP; install, only the AP and the record, PEND; trial 600.4 s, "analog stock", no flash operation by our image; rollback in 19.5 s; 108 starts again, confirmed, and its own reads afterwards pass. Chain 2 with this package: r108 offered during the trial, refused by the app. Before, with the former full package 87b72dab…5f5c (same image): `wayback.py --glasses --loader-remap` from the regions read (loader, both slots, `ota_info` 0x5A5A5A5A, validation block with resource slot B, 108 in service). Chain 1: 108 takes 201 from the app's installer, 1.0.7.22 installs it, the trial runs 600 s without a flash write, the rollback puts 108 back, 108 confirms itself. Chain 2: the same with r108 offered during the trial; the app refuses while the state is pending. Only the expected partitions changed. The remap moves none of our operations (outside 0x40000..0xE0000; PROVEN from the recovery's code, run with and without the bit). Not run: the loader itself |
| The rig takes our package | its trial path: `lens-rig admit-trial` for exactly the package a09dc399…3444, then `lens-rig flash --trial` (battery 60 % or more, temples open, not charging, no restart after the reboot, "check failed" taken as the expected end) | **being built** by rayneo-fe |
| Exactly this image, a release build (`--release COMMIT`), passed `tests/boot/test_image.py`, and `tests/glasses/rehearse.py` with both links | the report names the commit (`source`) | section 5 |
| The package in service is on the Mac and the phone, SHA-256 compared | the way out if our image is stuck (section 3) | on the day |
| Battery 60 % or more, off the cable and out of the case until the end | installation and rollback do not look at the battery; on a cable no current can be measured | on the day |
| The owner has 30 minutes and has read section 4; a second person for ten seconds, if possible | | on the day |

**110 entered service on 2026-12-10 at 22:37 China time** after an AP-only install and confirmation. The earlier 109 adoption (14:22) is the recorded AP-only backup with only `nuttx_ap.bin`. The 206 rehearsal modeled an AP-only return to 110. The six-file 108 backup is the dated December 9 readback. (stock-audio part 6, PROVEN) The current NAND backup still needs a fresh readback to establish its exact contents. (stock-audio part 6, UNKNOWN) [Boot and trial records](hw/boot.md#9-what-has-been-shown-and-what-has-not)

"108" below is the firmware in service, whichever it is on the day (109 from 2026-12-10 14:22, 110 from 22:37). `trial.py` knows it by the name `GLASSLYCFW-IO/`.

## 2. The run

1. On the Mac, at the same time: the rig's `lens-rig admit-trial` and `lens-rig flash --trial` for the package, and (from `Kris-Native-R8/firmware-rewrite/tests/glasses`)

       python3 trial.py 47801 runs/first-201 --real-glasses --image ../../build/r8-trial/16269a7/kris-r8-trial-1.0.4.12-16269a7.ota.zip

   `runs/first-201` must not exist yet (it is ignored by git). Until the rig's line that `trial.py` may talk, the rig turns it away and it tries again every second; then it is in at once.
   It waits up to 30 minutes and asks only that very image: `KRIS-NUTTX/201`, its profile and its commit. If the installation failed it meets 108, says so and leaves.
2. Before that line the phone's check of the flash ends in 「刷完了，但核对没通过」 ("check failed"). **That is right**: a trial image does not confirm itself. It costs 30 to 60 s of the trial (from the code, not timed).
3. The steps run by themselves. After a break a step is done again; one that does not fit into the time left is skipped. "At most" is for a wearer who does nothing.

| step | at most | good | otherwise: what it means, what we do |
|---|---|---|---|
| record | 3 s | IDENT `KRIS-NUTTX/201`; block `4f544156 50454e44 00000001`, `source` the commit we built | third word not 1: the second stage counts differently; the trial runs and ends in the recovery all the same (hw/boot.md, 7) |
| analog (with the record) | - | `state` is `stock`, `lost` 0 | any other state: `trial.py` says so before the first step. The trial goes on, but **rssi, rate, range and drops say nothing** about our radio. `lost`: wrong words in PSRAM, which end the trial |
| log, battery | 15 s | start result 0 for each driver; two cells, 3.3 to 4.6 V | the line names driver and error; its study in `hw/` has supply, bus and identity |
| link | 12 s | 40 of 40 replies, none damaged; as with 107: 30 ms, about 100 notifications/s | fewer: first `radioFull`, `inFlightMax`, `phyTx`, then `rssi` |
| picture | 22 s | right in memory, **and** the wearer presses once | right in memory only: panel or its supply. Wrong in memory: link or drawing |
| quiet, wearer | 24 s | `alive` 31, nothing lost, `load` below 800, bone microphone 20 dB above quiet | a missing bit in `alive`: a dead microphone line. Load: a cheaper encoder first |
| crown | 32 s | five steps each way, "up" one way, "down" the other | `counts_per_click` replaces our 375 a step (107 has 600) |
| dark | 36 s | screen off, head up lights it | no `chip`: supply or bus. `angle` falls when the head rises: other axes |
| other | 16 s | bone minus air at least 10 dB lower than for the wearer | channel 4 is not the bone microphone: compare the five `rms` |
| presses, light | 34 s | double and hold arrive; lux falls under the hands | press time; bus or place of the sensor |
| fold | 48 s | folded and open are seen | reversed: the sensor's polarity |

4. It says good-bye on the lens, ends the trial, waits for 108 and **lets go of the port as soon as 108 answers** (at the latest 15 minutes after the trial ended; counted from the rig's line, the trial's 600 s at most plus those 15 minutes make about 25 minutes, and the rig's deadline is set to that plus its own check). The rig's port takes one client at a time, so only then does the rig
   check 108 itself (`OtaValidationConfirmed`), within its own wait of about 20 minutes. `draws` has current and processor load with the screen on, dark and folded; above 40 mA in the dark, sleep comes before everything else (power.md, 6).

The folder has `results.json`, `frames.jsonl` (all that came), `glasses-log.txt` and three recordings (`sound.py FOLDER` makes .wav files).

**Abort** if the glasses get hot or smell, or the panel flickers or is painfully bright: the owner holds the crown for 12 s (LIKELY a reset; our image sets it up), or on the Mac stop `trial.py`
and start it again with `--steps log` and a new folder, which ends the trial (with the same port and `--image`). Both lead to the rollback. A failed step, a dark lens or no link is no reason: the trial ends by itself.

## 3. Is 108 back?

The return is visible when `trial.py` ends with `back ok`, the app connects and the usual home page returns. In the 201 run, the phone saw confirmed 108 at 12:14:18 after the 600 s trial. The roughly 20 s restore times below are from the emulator. [Trial 201 result](TRIAL-201-RESULT.md)

| seen | it is | do |
|---|---|---|
| `KRIS-NUTTX/201` again: three short dark starts, then its page 「没能回到原来的系统 / 请用手机重新安装固件。」 with code and battery stays | "stuck": the second stage did not act on three requests for the rollback. It stays up, charges and takes a package | the app's installer sends the 108 package (about 4 minutes in the emulator); the recovery installs it (about 20 s), 108 starts and confirms itself while the phone is connected. The owner needs the app open beside the glasses, Bluetooth and 30 % battery; nothing has to be opened (hw/boot.md, 7) |
| the update picture again and again, no Bluetooth | the loop: backup not usable, or the radio core's flash refused | we know no way out from outside. **The first two gates are there for this** |
| dark for 10 minutes, no Bluetooth | a hang without a reset | hold the crown for 12 s, wait 4 minutes; then 45 s (the recovery sets 40 s); then charge for half an hour and once more |
| 108 is back with a different resource set | A lost or torn selector decodes to A unless it reads exactly `0x5a5a5a5a`. The later inventory shows different SDK, three plugins, `spare_mod.bin` and generated manifest on A. The reported pictures, animations and both NAND audio DLLs match. (stock-audio part 5, PROVEN) | The observed resource differences are listed in the [slot inventory](hw/stock-audio/part5-resource-update.md#6-owners-slot-contents-and-fallback-today) |
| 108 earlier than planned (`early end`) | our image ended itself: PSRAM, battery, heat, a fault or a hang. Its record is gone with the restart | the last lines of `glasses-log.txt` and the last board report; no second trial before we know |
| 108, but `trial.py` never met `KRIS-NUTTX/201` | it failed before Bluetooth, or was never installed | its record and log were in RAM (0x202E0000, 0x202E2000) when 108 started; only a firmware in service that saves them first could tell |

What the failures we could act out look like (emulator: 201 against 108, started from the owner's NOR with the loader's remap bit; times are emulated). Each ends with 108 and asks nothing of the owner:

| 201 ... | the owner sees | reset after | then |
|---|---|---|---|
| hangs without a crash | the home page freezes, the crown does nothing | about 11 s (16 to 19 s if only the watchdog's second expiry acts) | about 20 s dark (the recovery), then 108's own screen |
| faults at every start | dark from the start | 0.4 s; there is no second start, the trial allows one | about 20 s dark, then 108 |
| finds PSRAM bad before and after the analog step | dark | 1.3 s | about 20 s dark, then 108 |

**Power cuts** with the package for the glasses (a09dc399), each followed by a cold start until it settles (storage agent, emulator, 201 against 108 from the owner's NOR; hw/storage.md section 11).
What the owner sees: the recovery is the update picture (glasses icon, three dots), dark before its reset; 201 is its home page (clock, 会话, Kris); 108 is "Pair with the Glassly App";
201 asking for the rollback at 0.4 s is still dark. These model runs settled with the AP-only package. In the full-package run, a cut during audio left the old AP magic valid and 108 repeatedly crashed. The installer’s mode-1 pass follows manifest order (`0x100b089c`), and the full list puts audio before AP. (stock-audio part 6, PROVEN)

| cut while ... | then | end |
|---|---|---|
| install (5.2 s), before its first write | 108 starts | 108, at once |
| install: an erase or half a program of the AP, data without the boot word, the boot word half written | the recovery again, installs again | 201 on trial, about 6 s |
| install: boot word written, no record yet | 201 finds idle, asks for the rollback | 108, about 20 s |
| install: 1st or 7th erase of the record (*) | 201 finds a blank block, asks for the rollback | 108, about 20 s |
| install: the record's last program half, or after the last write | - | 201 on trial, at once |
| rollback (about 20 s): before its first write; audio, AP, Bluetooth core, apc1, `ota_info`; after its last write | the recovery again, rolls back again | 108, about 20 s |
| rollback: 1st or 2nd erase of the record (*) | 201 starts with a blank block, asks for the rollback | 108, about 21 s |
| rollback: erase of the final record (*) | 108 starts with a blank block | 108, at once |

(*) In the modeled blank-block cases the current guard writes `RBK!` without filling the saved route words. OTA22 then writes their erased values to live `ota_info` at `0x100ad2c8`, changing the BOOT2 route in the model. Both recovery images matched in the owner’s readback. The NAND selector has its own offset `+0x44` in the erased validation block and falls back to A. The planned guard copies the still-valid live route when constructing `RBK!` from blank validation. The old NAND selector cannot be recovered from those route fields. (stock-audio part 5, PROVEN) (stock-audio part 5, LIKELY)

With valid AP magic and blank validation, BOOT2 can enter the new AP through its normal path (`0x10045fb2–0x10045fcc`). The “asks for the rollback” rows depend on the early guard running. The full 108 backup used by these rehearsals restores six files. A 109-style AP-only backup restores only the AP. AP-only rollback leaves any damaged VAD bytes in place. (stock-audio part 6, PROVEN)

The resource toggle requires the staged NAND marker. A retry with the marker still present can invert the current selector again, even after an earlier rollback toggle. The guard’s planned route-word change does not address this case. (stock-audio part 5, PROVEN) [Guard analysis](hw/boot.md#after-the-stock-audio-study-2026-12-11)

## 4. For the owner, to be sent before

> 这次让眼镜**临时**跑几分钟我们自己写的系统，跑完它自己换回现在的版本。请留出 30 分钟，电量 60% 以上，全程不插线、不放进盒子。
>
> 1. **安装，约 10 分钟。** 和以前升级一样，手机上的 App 不要关。
> 2. **手机会说「刷完了，但核对没通过」。** 这是正常的。戴上眼镜，等一会儿。
> 3. **试跑，约 4 分钟。** 镜片上会一句一句告诉你做什么，比如「按一下旋钮」「从一数到十」。没做到也没关系，它会自己往下走。中间会故意黑屏十几秒。
> 4. **自动重启，约 1 到 4 分钟。** 眼镜会黑，可能出现升级画面。这时不要按、不要插线、不要合上。
> 5. **看到平时的主页，就结束了。**
>
> 只有眼镜发烫、有怪味，或者屏幕乱闪、亮得刺眼时才要动手：按住旋钮，数到十二再松开，然后告诉我。

## 5. How long: 600 s, not 300; and what the rehearsal showed

Build with `--release COMMIT --trial-seconds 600` and let `trial.py` end it when it is done. 30 to 60 s are gone before we may talk, the steps need up to 4 minutes, a break costs 10 to 60 s: in 300 s the last steps
would fall away, and another try costs another flash. A good run is as short as before. The price: if Bluetooth never comes up, the owner waits 10 minutes instead of 5. A hang is ended by the watchdog after 8 to 16 s.

**Rehearsal, emulator, 2026-12-09, on the file for the glasses:** 201, `build/r8-trial/16269a7/`, image SHA-256 `a7ea7082...`. **The package for the glasses is `kris-r8-trial-1.0.4.12-16269a7.ota.zip`, SHA-256 `a09dc399...3444`**: only `nuttx_ap.bin` (exactly this image) and the stock's resources. The former full package `87b72dab...` is renamed `OLD-WHOLE-PACKAGE-NOT-FOR-THE-GLASSES`: a power cut while the recovery writes its first image, audio, leaves 108 in a loop. `trial.py --image` prints both SHA-256.
It answered `KRIS-NUTTX/201` with commit 16269a7 and passed with a good link (113 s from our first answer to the end), a bad one (rig busy for 40 s, 8 KiB/s, three breaks: 192 s, three steps done twice,
none lost) and without a wearer (36 s). The wearer there is a script that answers at once. **Not rehearsed:** raising the head, real voices, currents, panel, radio; `analog.state` "stock", which needs
the second stage (shown by `tests/boot/together.py` on the same file); and the return of the old firmware, which is acted there (`wayback.py` is for that).

## 6. Later: deep sleep, in an image of its own

Not in 201: its tick is 1 ms and it never sleeps deeply. Deep sleep comes in a later image built differently (SysTick for the scheduler as in the stock, the timer only for the wake-up),
with the owner's word, after 201 has measured `draws` with the screen on, dark and folded. `trial.py` already does that trial; the steps below run only when the image offers them, that is when
`--image` says `SLEEP=DEEP-TEST`. With 201 they are left out.

The basic steps run first, with deep sleep off: their `draws` are the figures without it. Then the lens says 「屏幕会黑一分钟左右」, `trial.py` arms the test (report kind 7), darkens the lens and sends
nothing. The next deep sleep may be woken only by the watchdog (line 10) or by a timer at 30 s (line 59). 40 s later it reads the record's `sleep_test`: `5357` + 0x8000 if the watchdog woke it + the seconds asleep.

| `trial.py` says | it means | then |
|---|---|---|
| `watchdog`: answers again after up to 8 s | the watchdog counts in deep sleep and wakes the core | `trial.py` switches deep sleep on (kind 7 `{"deep_sleep":1}`; the image refuses unless its own note says watchdog) and measures dark (20 s) and folded again: both currents from one flash |
| `reset`: our image gone, 108 back | the watchdog counts and reset the chip (as NMI after 8 s, or by its second expiry) | the backstop works; the figures with deep sleep are missing |
| `timer`: answers again after about 30 s | the watchdog stands still in deep sleep: nothing would end a sleep that never wakes | `trial.py` ends the trial at once. **No deep sleep on the glasses** until there is a backstop that counts |
| `neither`: no answer 75 s after the test began | asleep for good | `trial.py` prints the sentence for the owner; he holds the crown for 12 s, the recovery brings 108. Then as `timer` |
| `no test sleep` | something held deep sleep back (`refused` in the board) | nothing lost. It stays armed; if it sleeps later, the last look reads the note |

With deep sleep on, good is: `deep_sleep.times` grows dark and folded, `ma` lower than without, every step as before. Otherwise `refused` and the record's `sleep` note say where
(`R` RAM lost, `L` the PSRAM's delay moved; either switches deep sleep off for the run). In 600 s: up to 60 s before we may talk, up to 240 s for the basic steps, up to 190 s for the test and
the two measurements, so about 100 s are left for breaks.

The lens is dark during the test, so the owner cannot tell a sleep that never ends from the recovery's dark. **Only `trial.py` says when to hold the crown**, and only after `neither`.
For the owner, before that trial, in place of point 3 and the last sentence of section 4:

> 3. **试跑，约 6 分钟。** 镜片上会一句一句告诉你做什么。中间会故意黑屏几次：前面十几秒，后面一次大约一分钟，最后还会请你再合上一次镜腿。黑屏时什么都不用按。
>
> 只有两种情况要你动手，都是按住旋钮，数到十二再松开：
> - 我们告诉你「它没醒」的时候（那一分钟的黑屏之后，电脑会判断，你自己看不出来）；
> - 眼镜发烫、有怪味，或者屏幕乱闪、亮得刺眼的时候，按完告诉我。

**Rehearsed** (emulator, 2026-12-09, on images built from 9b83b8a with the power agent's models; the switch-on came after): watchdog woke the test sleep after 7 s, all steps ran; with the watchdog
held, the timer after 29 to 30 s and the trial ended at once; `rehearse.py --neither` acts the case where nothing wakes it.
