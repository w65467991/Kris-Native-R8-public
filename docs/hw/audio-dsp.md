# Audio through the stock DSP: design and stages (branch `audio-dsp`)

Owner's decision of 2026-12-10 (R8-CONTRACT.md, "What stays binary"): the microphones work as the stock's do, through
the audio DSP and the maker's algorithm; the algorithm library is the newest one (1.0.7.22's V026); the wake word is
"Hey Kris", on the low-power core. `audio.md` section 6 called this way "Through the DSP" and built the other one
("Alone"). This document is the plan for "Through the DSP". "Alone" stays: as the fallback when the DSP does not come
up, and as the way to the raw microphones.

Nothing here has run on the glasses. Nothing here can run in our emulator past the AP's side of the mailbox: Renode
has no HiFi4. So every stage ends in a **trial on the glasses**, and every stage is built to say in the trial log
how far it came.

## 1. What it rests on

Six readings of the stock (1.0.4.12 primary, 1.0.7.22 as second witness, every statement graded), in
`~/Project/RayNeo/stock-audio-study/`:

| Part | File | What it gives |
|---|---|---|
| 1 | `part1-dsp-start.md` | DSP image, power and reset sequence, the BES tunnel under rptun, the ICS block, library staging, the licence exchange |
| 2 | `part2-capture.md` | capture streams 0x1c / 0x1d, message layouts, option strings, up modes, the frames coming back, VAD / VPU events |
| 3 | `part3-wake-word.md` | the wake word across M33, HiFi4 and AP: arming, events, buffers, conditions |
| 4 | `part4-wake-libraries.md` | the library container, where the models sit, how they are run and scored; JSON descriptions of the models |
| 5 | `part5-resource-update.md` | NAND resource slots A/B: planner, switch, rollback (not needed by R8, see section 3) |
| 6 | `part6-m33-library-write.md` | the M33 library at 0x2830B000: lazy load, the recovery's raw write, what a cut leaves |

Checked by disassembly by the session that wrote this plan (the rest is the readers'): `dsp_open` 0x1059da14 (copy of
0x400000 bytes NOR 0x30e10000 → 0x1bc00000); the licence transform's constants (0x10550a2c, 0x10550abc);
`rayneo_audio_main`'s two library reads (0x108dcf48–0x108dcf6a); the BTH branch of `smf_message_callback` 0x108ad7c4
(events 2, 3, 4, 6, 8, 9 all call `rayneo_audio_bth_vad_ready_notify`); the M33's `smf_config_from_json(0x282FB000)`
(BTH 0x2c00797c); both `OtaFileInfo.json`; the `dlv3` entries and stream 0x18 of `smf.json`; the import names of the
two VAD libraries; the TensorFlow Lite models inside the libraries.

## 2. The stock's arrangement in one page

- **HiFi4 DSP**: image `nuttx_audio.bin` in NOR at 0x30e10000 (identical in both stock versions; on the glasses). The
  AP copies a 4 MiB window to PSRAM 0x1bc00000, powers the DSP's RAM banks (32–39), releases resets and the CPU.
- **Mailbox**: a BES tunnel (control array at 0x20afffa0, records in 0x23c00000–0x23c00330, doorbell 0x40000090/94,
  IRQs 76 and 79) under plain NuttX rptun and OpenAMP: the AP is the RPMsg host, two rings of 8 buffers of 512 bytes
  (LIKELY), name service, endpoint `smf_m55c0_hifi4`.
- **SMF**, the maker's media framework: an ICS block at 0x23c1d000 that all cores read (magic, ready masks, the
  pointer to the script `smf.json` at 0x30fd0000), 8-byte message heads, streams added and removed by id, GET / SET
  of parameters, and requests from the DSP to the AP ("start the codec with 5 channels").
- **Libraries**: the DSP runs what stands at two PSRAM addresses named in the script: 0x3b600000 (`wakeup`) and
  0x3b650000 (`up`, the Elevoc microphone algorithm). The stock AP fills them from NAND files with a plain read.
- **Licence**: after a capture stream starts, the AP answers a challenge (GET selector 1) with 176 bytes built from the
  128 factory licence bytes (NOR 0x30ff2145), the Bluetooth address and constants (SET), and reads a status (GET).
- **Capture**: source stream 0x1d (one channel) or 0x1c (two channels: LIKELY 0 = wearer, 1 = others; up mode 2
  "ahead", 3 "around"), recorder sink 0x12 on HiFi4 and AP, frames through a shared FIFO: Opus (240 bytes, with an
  8-byte head for two channels) or PCM (`enc=[keys=pcm,imin=#2400]`, the stock's factory path).
- **Wake word**: the M33 (stock `nuttx_bth.bin`) samples front microphone + VPU itself (stream 0x18), runs Elevoc
  VAD and a first hotword model in `pil_algo_vad_demo.dll` (raw NOR 0x2830B000, loaded at the first stream open),
  keeps 1.2 s of PCM in a ring and raises an event; the AP then starts HiFi4 stream 0x1b, whose `wakeup` library
  runs a second model on the ring. Both models are ordinary TensorFlow Lite Micro flatbuffers stored as data; the
  libraries carry a CRC-32, no signature.

## 3. What we build, and what we do not write

**No write to the glasses' storage is needed for the HiFi4 side.** Our AP is the one that fills 0x3b600000 and
0x3b650000, so the two libraries travel inside our image as data, as the radio core's program does: taken at build
time from the owner's stock packages (`pil_algo_up_demo_nand.dll` of 1.0.4.12 and of 1.0.7.22,
`pil_algo_wakeup_dll_nand.dll`), checked by SHA-256, never committed, named in the image text. A trial image stays
write-free; the NAND resource slots and the firmware in service are not touched; going back to 109 / 110 is the way
back. The image grows by about 0.8 MiB (513,132 + 287,560 bytes) plus OpenAMP; it stays far below the AP's room
(0x9f0000). At today's 75 s per 1.8 MB the transfer becomes about 110 s.

Only the first stage of the wake word (the M33's library) needs a raw NOR write, through the recovery. It is the last
stage here and has its own conditions (section 6).

Layers and files (`bsp/`, one owner per file, own code written from the readings; no stock AP code is linked,
patched, hooked or called):

| File | Does | From |
|---|---|---|
| `dsp.c` | write-through image staging and uncached readback, RAM banks, resets, CPU release, sleep and wake IRQs, watchdog and stop | Part 1 §1 |
| `dsp_link.c` | the BES tunnel as a NuttX `rptun` device (host role); NuttX's rptun and OpenAMP above it | Part 1 §2 |
| `smf.c` | ICS block, script pointer, endpoint, message framing, stream add / remove, GET / SET, device requests, events | Parts 1 §2, 2 §2–3, 3 §3–4 |
| `audio_dsp.c` | staging the libraries, the licence exchange, capture streams and up modes, draining the FIFO | Parts 1 §3–4, 2 §3–5 |
| `audio.c` | as today: the codec, "Alone"; gains the entry the DSP's device request calls | `audio.md` |
| `wake.c` (later) | M33 start, VAD control endpoint, M33 licence, streams 0x18 / 0x1b, events | Part 3 |

Decisions:

- **NuttX rptun and OpenAMP.** Stock hands the live rings to OpenAMP. R8 uses NuttX 12.10.0's
  `drivers/rptun` and OpenAMP with validated private ring mirrors and coalesced kicks when the physical ring
  fills. IRQ 79 repeats a kick while physical records remain (`0x105bd378` / `0x104e8a20`). The two source
  archives are pinned in `build_nuttx.py`.
- **SMF is ours.** There is no source; the wire format is in Parts 1–3. Only what the capture and wake paths use.
- **`audio.h` stays the interface.** `audio_start(source, pickup)` keeps its meaning; a backend is chosen at start:
  DSP when it is up and licensed, "Alone" otherwise, and the status says which. `AUDIO_BOTH` = 0x1c, up mode 2
  (ahead) or 3 (around); one channel = 0x1d, up mode 4.
- **Frames.** For the phone: the DSP's Opus frames as they are, which is what the app already decodes from the
  firmware in service. For the lens SDK's microphone capability and for our own measurements: PCM.
- **The script stays the stock's** (`smf.json` at 0x30fd0000 on the glasses). 1.0.7.22's script differs for streams
  we do not use first (0x1e, 0x64); if V026 needs it, the AP can publish a copy of its own, since the DSP takes the
  pointer from the ICS block.
- **Bounded waits and verified stop.** The service attempts to reset and power down a failing DSP. It opens
  Alone after verifying the hardware stop. A trial image runs the stages as a ladder and logs each rung.

The fixed windows (Part 1 §§1–2) are PSRAM 0x1bc00000–0x1bffffff and 0x1b600000–0x1b6fffff with their uncached
aliases, ICS 0x23c1d000–0x23c1dfff, tunnel records 0x23c00000–0x23c0032f, the channel pointer pair at 0x20afffa0,
and the DSP's IRAM and DRAM windows. D1 owns banks 32–39 for the ladder. Early AP startup keeps BOOT2's
RAM bank settings. [Boot §2](boot.md#2-what-we-find-at-the-first-instruction-and-what-we-do)

Review of 2026-12-10 (owner of `boot.c`), to be built in:

- **The PSRAM boundary applies to the linker and both memory tests.** The cached library address 0x1b600000
  is the existing upper boundary of AP PSRAM. With D1, a 32-byte guard just below that boundary belongs to the
  ladder. The minute check uses its own linker-allocated 64 KiB block below it. The NuttX heap uses DTCM.
  `dsp_windows.h` is shared by boot, analog, DSP and the linker, and `test_image.py` checks the linked map.
- **MPU entries do not overlap** (Armv8-M regions cannot; `test_image.py` checks the map). Changes to `boot.c` are
  proposed on this branch and reviewed at the merge.
- **The two OpenAMP archives are pinned by digest** in `build_nuttx.py` like NuttX itself, and a release build stays
  reproducible: two builds give the same bytes, and the proof checks that.
- **Power is measured** in D2 and D3 the way `trial.py`'s `draws` does today (lens on, dark, folded), so the price of a
  running DSP stands beside 205's 3.4–11 mA.
- The six study parts go to `docs/hw/stock-audio/` at the merge (addresses and readings, none of the maker's bytes);
  the reading tools stay outside the repository.

## 4. Stages

Each stage is one trial image (or one step of a ladder in one image). "Shown" means: read in the trial log from the
real glasses.

| Stage | What | Shown when |
|---|---|---|
| D0 | **No code of ours.** Ground truth from the firmware in service through the rig (read-only RAM reads while a stock capture runs): the resource record 0x23c00220–0x23c0032f, 0x20afffa0–a7, the two control blocks, the ICS block, the licence scratch after an exchange, the heads at 0x3b600000 / 0x3b650000. Settles Part 1's open items 1 and 2 before code rests on them. Firmware 110 can read only fixed names from RAM; the six ranges are on rayneo-fe's list for revision 111 (lens-native 059d099, `firmware/docs/TEST-OPS.md`). **D1 does not wait for it**: its ladder logs the resource record, pointer pair and ICS head for comparison. | rayneo-fe's rig has the dumps (with 111) |
| D1 | DSP alive: copy, power, release; tunnel; both ring addresses published; OpenAMP up; endpoint bound; ICS ready bit 0x10. No sound. Then stop, and "Alone" still works. | log: each step with its time; ready within the stock's limits |
| D2 | One channel through the DSP with the **1.0.4.12** `up` library: libraries staged, stream 0x1d added, the DSP's codec request served, licence GET / SET / GET, recorder 0x12, frames arriving; stop and start again. | log: licence status, frames per second, no loss; the sound is listened to |
| D3 | Two channels (0x1c), ahead and around, PCM beside Opus; behind `audio.h`; to the phone. The wearer / others test with a video as the other speaker; power while it runs, measured the stock's way. | channel levels for wearer-only and other-only; listening |
| D4 | The **1.0.7.22** `up` library (V026) in place of 1.0.4.12's, same tests, both recordings kept for comparison. | as D2 and D3 |
| D5 | Wake word, second stage only: M33 started, SMF towards it, VAD control endpoint and its licence, stream 0x18; our AP starts 0x1b on the M33's voice event. First with the stock `wakeup` library and a stock phrase (proves the path), then with our model. | events in the log for the phrase and none for other speech; power while idle and while someone talks |
| D6 | (on the Mac, beside D1–D5) The "Hey Kris" model: the stock graph byte for byte in structure, only constants of equal size replaced, CRC and MD5 recomputed; trained and measured off the glasses with the stock's own front end. | false accepts per hour and misses on recordings, before any trial |
| D7 | Wake word, first stage: the M33's library with our model at 0x2830B000. Only under section 6. | "Hey Kris" wakes the glasses with AP and HiFi4 asleep |

Off the glasses we can test: the tunnel and SMF framing against a peer written from the same readings (host tests,
as `tests/` does for storage and Bluetooth), the licence transform against vectors, the library staging, the FIFO
reader. That finds our own mistakes; it cannot find a wrong reading. D0 is there for the readings.

## 5. What can go wrong, and what the image does then

| Case | Guard |
|---|---|
| The DSP does not come up, or stops answering | Bounded waits and a logged attempt to stop the peer. Alone requires a verified hardware stop. |
| The DSP's watchdog line (IRQ 12) fires | Stock logs, clears and masks it (`0x1059d9e4` / `0x104c8c3c`). R8 masks and clears it and latches an error for the worker. |
| The licence is refused | From D2-C, as the stock: logged with the status (`D2 licence went on`), the capture goes on through the DSP; no retry loop. What the algorithm delivers after a refusal is not read. |
| A request from the DSP that we do not know | From D2-C, as the stock (read in part 16): logged (`D2 unsupported`, first eight) and dropped; nothing ends. |
| Our reservations collide with what the DSP uses (Part 1: its MPU and heap are not read) | D1 checks patterns around the reserved windows before and after; a changed pattern stops the ladder |
| The image does not confirm itself | unchanged: trial images reset after their time and BOOT2 returns to the old firmware |

## 6. The first stage (D7): conditions

The M33's library is raw NOR, one copy. From Part 6: the recovery writes AP body, then this file, then the AP's boot
word, then the trial record; a cut before the boot word is retried from the staged package; the raw write has no
readback compare; the backup after an AP-only adoption does not hold this file, so the way back is a package with the
stock 1.0.4.12 file; the M33 loads the library only at the first open of a VAD stream and checks nothing; a fault
there makes the M33 send a panic to the AP.

So before D7: (1) the bytes at 0x2830B000 on the glasses read back and compared with the 1.0.4.12 file; (2) the
recovery's AP + raw-file package run in the emulator with cuts, as far as the emulator has the BTH NOR; (3) the
model already proven in D5 / D6; (4) in our AP a latch: a VAD stream start that did not come back keeps the stream
closed at the next start, so a bad library costs the wake word, not the glasses; (5) the firmware in service must
cope with the changed file (it opens the VAD stream by its own policy): rayneo-fe's decision; (6) the owner's yes in
rayneo-fe's session, as for every write.

## 7. Open, from the readings

Most important for this plan: the live resource-table bytes and ready sequence (D0 / D1); whether the DSP accepts our
licence answer (D2); which output channel is the wearer (D3); whether V026 runs with 1.0.4.12's script and DSP-side
parameters (D4); what the M33 needs from the AP besides the VAD control endpoint to run its audio server (D5);
whether the HiFi4 loader reads the wake-word library's CRC (D5); the armed-idle power (D5, D7).

Answered since (Part 7B of the stock study, decoded with the HiFi instruction tables of Renode's Xtensa translator):
the HiFi4 wrapper reads two score columns, each a hit only strictly above 0.5; column 1 gives 400 + percent
(event 4), column 0 gives 300 + percent (event 3); after a hit the next 20 successful classifier calls decide
nothing; event 6 comes at accepted block 100. Still open there: how much of the pre-roll ring is really replayed,
when the AP re-arms the M33 after a time-out, and whether the DSP's arithmetic gives the Mac's scores.

## D1: what is built, what has been shown where

`--dsp` marks the trial `DSP=1`. The services thread runs the ladder once after link and microphone
registration, below the watchdog-feeding threads. The microphone worker proves fallback by obtaining a frame
from Alone, or by observing a frame already delivered for an active stream. It uses the existing DMA and codec
path. The ladder runs behind the normal trial guard.

| Rung | Check | Bound |
|---|---|---|
| 1 | MPU attributes and PSRAM canaries beside the library and image windows | Three 32-byte patterns, written and read through the uncached view |
| 2 | Installed DSP header and package CRC | One CRC over 1,461,916 bytes and a boot-word/header check |
| 3 | Copy NOR 0x30e10000 up to the end of NOR (0x1f0000 bytes) with write-through stores, clear the rest of the 4 MiB window, a DSB, then verify past the cache | One copy, one clear, two CRCs over the copied part, the cleared part read back as zero |
| 4 | Power banks 32–39, PSC, clocks and peripheral reset release | IOMUX semaphore 100 µs, two waits of 16 slow ticks with a 2 ms ceiling each |
| 5 | Validate the script, seed ICS and RPMsg resources, release the CPU and kick the peer | Script CRC over 23,510 bytes, 100 µs IOMUX wait and the stock's 2 ms CPU delay |
| 6 | Find the slot and the two published DAs, validate the live table | 10,010 ms, at 10 ms intervals |
| 7 | Start NuttX rptun in host mode and create both virtqueues | One host start, no peer wait |
| 8 | Receive name service, bind and send the private ICS offer | 1,000 ms, at 5 ms intervals. NS and ICS send calls return if there is no TX buffer |
| 9 | See the ICS ready bit 0x10 | 1,000 ms, at 5 ms intervals |
| 10 | **An observation, not a condition** (review, 2026-12-10): does the DSP send an ordinary SMF message before the AP has asked for anything? One that comes is logged with its first bytes; none within the limit is logged as `result=none` and the ladder goes on. The readings prove the private messages only. A link error or the DSP's watchdog still ends the ladder here | 1,000 ms, at 5 ms intervals. Private messages have their own log entry |
| 11 | Close rptun, detach IRQs, assert resets and power off HiFi4 banks 32–39 | Semaphore waits of up to 100 µs each and up to 10 ms for AXI idle. A hardware stop fault aborts the remaining phases. |
| 12 | Recheck the canaries and get an Alone frame | Three 32-byte reads, up to 300 ms for the worker, one 60 ms audio read |

The first failure ends the DSP portion of the ladder, including a watchdog interrupt on line 12 or peer panic.
The failure still reaches rung 11 and the fallback probe. UART and the trial's RAM log use
`D1 rung=NN result=… errno=… ms=…`, `D1 dump=NN addr=… hex=…` and `D1 fallback guards=… alone=… samples=…`.
The snapshots each cover 0x110 bytes at 0x23c00220, 8 at 0x20afffa0 and 0x200 at 0x23c1d000. The ladder
saves them at resource publication, at ready, and on a post-release failure. Before CPU release the dump is
marked unavailable. The raw ranges total 792 bytes per snapshot and about 2.4 KB as hex with addresses.
The largest host log was 8,143 bytes. The ladder fits under 9 KiB, and the existing 16 KiB ring has 16,376
text bytes. Rungs record elapsed time including earlier logging. `tests/glasses/trial.py` saves the same log.

**Readings used in D1**

- **Image identity.** `nuttx_audio.bin` provides 0x164ea0 bytes. The installer fills its first word with
  0xbe57ec1c. Rung 2 allows that word or the erased package word and checks the CRC of the remaining packaged
  bytes and the header fields. Stock `dsp_open` (`0x1059da14` / `0x104c8c6c`) copies 0x400000 bytes and synchronizes L1 explicitly
  (`0x11453c` / `0x1147c0`). Its copy covers other NOR regions and
  then runs 0x210000 bytes past the end of the 16 MiB NOR at 0x31000000: what the bus gives there on the glasses
  is **UNKNOWN**, and a fault there would cost a trial. **Decision (review, 2026-12-10): we do not read past the
  end of NOR.** Rung 3 copies [0x30e10000, 0x31000000), clears the remaining 0x210000 bytes of the window, and
  compares a runtime NOR CRC of the copied part with the uncached PSRAM CRC after write-through stores and a DSB. The file's 1,461,920 bytes lie wholly
  inside the copied part; what follows in the window is the DSP's own data and heap. If the DSP does not start in
  the first trial, what the stock has in that part of the window (firmware 111's RAM reads) is the first thing to
  compare.
- **Resource layout.** `boot_init_sram_sections` at 0x1019048a copies initialized tunnel records from
  0x10a96dcc. The AP-to-DSP record starts at 0x10a96fec in the 1.0.4.12 load image. It establishes tag 3, a
  header word 0x02003d01, table version 1, trace and vdev offsets 0x18 and 0x48, features 7, a 0x40-byte vdev
  config, two rings, and ring 1's initial alignment 8, count 8 and 512-byte buffers. The BES header word's
  meaning is **UNKNOWN**. D1 constructs those fields and publishes its own bus address for ring 1. The DSP
  publishes ring 0's DA. D1 reads and logs live values, fills missing geometry with 8/8/512 and lets
  OpenAMP assign unspecified notify IDs. The log records the fallback mask and resulting IDs. The live DA,
  geometry, trace location and negotiated features on the glasses remain **UNKNOWN**.
- **Doorbell.** The stock callback table at 0x18299620 uses RX suspend and RX done. The initial
  `hal_rmt_ipc_start_recv` skips resume while the receive list is empty. D1 bounds each IRQ by its producer
  index snapshot and resumes if the producer advanced during acknowledgment. TX record word 0 is sent as
  zero. D1 checks the published bus pointers against the DSP memory windows. The model uses the peer bus
  view at 0x20a80000–0x20afffff. Exact DSP heap and bus aliases on silicon are **UNKNOWN**.
- **Power.** The DSP RAM assignment is banks 32–39. The stock shared-SRAM mask at 0x20107380 starts
  at zero. IRQ 78 in both releases ACKs, selects the retained banks and arms IRQ 7. IRQ 7 clears the clock
  controls and grants wake (`0x104c14` / `0x104d1c`, `0x104acc` / `0x104bd4`). D1-S implements this path for modes
  0 and 1 and keeps the AP out of deep sleep. The cause and timing of the 208 stall and DSP-side watchdog
  programming remain **UNKNOWN**.
- **ICS and SMF.** The full packaged script is checked by CRC at 0x30fd0000. ICS publishes the stock
  nominal length 0x5000. AP ready means the D1 publication is complete. D1 waits for CPU 4. The first media
  message, its arrival time, and dependencies on other cores' ready bits are **UNKNOWN**. D1 logs up to
  four received messages, each with at most the first 16 bytes.
- **AP allocations.** `smf_project_memory` registers the 0x5000-byte pool at 0x39d3ace0 locally. The GET
  sends the AP output pointer 0x39d3fe00 for the response to echo, then the AP copies the returned bytes.
  The SET copies the 0x39d3fe40 record inline. The Add options carry 0x39d85544 as the up-mode byte
  address. All four can move with the AP's allocations in D2.

**Shown on the host.** The C peer drives the actual mailbox, resource validation, SMF and ladder code.
The target build links NuttX rptun and the pinned OpenAMP and libmetal. Two `--dsp` builds produced the same
raw AP image. The default output equals the pre-change trial byte for byte.

**Shown in Renode.** With the installed resources and the board's synthetic audio peer, the ladder
reached name service and ICS ready and saw no ordinary message at rung 10 (the model runs no HiFi4 program;
at D1's commit this still ended the ladder as a timeout). Rung 11 completed and Alone read
160 samples. The rung 9 resource record differs from the archived stock AP's `MEM 23c00220` dump in
`../.local/media-pool/renode.log` by one word, the AP's ring-1 bus address at slot offset 0xb8
(0x21111ef0 → 0x2115c400). Fresh MMIO traces agreed for the 19 ordered CMU writes from DSP reset clear
through the initial BES kick. Before that block, the stock model had PSC status bits set by
`hal_psc_init` and ran the five conditional PSC writes. The D1 model started with those status bits
zero. The bank and PSC RMWs kept each startup's unrelated bits. Renode ran the AP code with modeled
transport and codec. Behind BOOT2, the full 300 s trial reached its scheduled reset with zero AP flash
operations, five clean PSRAM checks and 11,556 log bytes. Recovery restored all 2,337 pages of the
emulated 107 AP backup. D1 has yet to run on the glasses.

## D2: what is built, what has been shown where

`--dsp --lens-revision 107 --dsp-up 1.0.4.12` adds the two checked DLLs from the owner's package. The build text names
`pil_algo_wakeup_dll_nand.dll 1.0.4.12 287560 d1594cb8` and
`pil_algo_up_demo_nand.dll 1.0.4.12 504388 e266726f`. `dsp_libraries.S` carries them as read-only
data. `audio_dsp.c` clears the uncached MiB starting at 0x3b600000, copies both DLLs, and checks
each byte, including the cleared space between and after them. The codec and phone services are
already registered when the ladder runs. Staging precedes CPU release and the HiFi4 media service.
The default image is 1,842,032 bytes and equals the pre-D2 build byte for byte. Two DSP builds
from independent work directories are identical at 2,662,560 bytes, about 111 s at 75 s per 1.8 MB.

| Rung | Check | Bound |
|---|---|---|
| 00 | Stage and read back both libraries between D1 rungs 3 and 4 | One MiB clear, two copies, one MiB readback |
| 11 | Add source `0x1d mic1` with the shared up-mode byte set to 4 | 1 s for AddResponse |
| 12 | Receive and serve `0x0f3` for internal codec capture | 1 s for the request, and the codec driver's bounded setup |
| 13 | Authorize through GET / SET / GET, selector 1, and check status | 1 s per GET and one nonblocking SET send |
| 14 | Add `0x12 arec2` on HiFi4 and open the AP FIFO sink by name | 1 s each for the pool and recorder responses, with both requests in flight |
| 15 | Read the first 240-byte mono 60 ms Opus packet; log its length and format byte (no coded sound) and the time it took | 3 s from D2-C (was 500 ms) |
| 16 | Measure rate, bytes, sequence gaps, timestamp gaps and FIFO high-water mark | 3 s, with a 500 ms inter-packet limit |
| 17 | Remove the DSP sink, free the AP's FIFO reference, remove the source and observe codec stop | 1 s each for two RemoveResponses and the codec stop |
| 18–19 | Repeat the start, authorization and recorder setup, then measure again | Same start bounds, 1 s measurement |
| 20–22 | Remove the second graph, run `dsp_stop()`, then check the guards and read Alone samples | Same graph stop bounds, D1 shutdown bounds, up to 300 ms for the fallback worker |

A failure skips the remaining capture rungs and enters teardown. D1's numbered lines and fallback
proof remain in the log. D2 records only the lengths, answer CRC-32 and status during authorization.
The Bluetooth start-up log is unchanged (review, 2026-12-10: its address fragments are the Bluetooth side's diagnostics).

**Codec and phone.** Stock `smf_device_start_intcodec` configures 16-bit capture at 16 kHz with
DMIC inputs 0, 2, 3, 4 and 5. HiFi4 owns the transfer from 0x5030001c on this path. The AP reserves
the codec under an interrupt lock and skips AP DMA0 setup and the DMA0 sample wait. The driver uses
the same AP clock, reset, pad and ADC settings as Alone, including the independently designed FIR
already used by this repository. The 1.0.4.12 AP calls `hal_cmu_codec_dma_ack_select(0x3f,1)` then
`(2,0)` during codec clock enable for the DSP device too. An in-progress Alone recording keeps the
codec. Mono opens during D2 wait for the first licensed packet and can receive the DSP's headerless
Opus directly as business 0x0D type 59. `tests/audio/app.swift` expects precisely that mono packet
shape and derives the 960 samples from the Opus packet. The existing stream restarts with Alone when
D2 ends. Stereo opens wait for the codec to return to Alone. The phone's microphone report carries
`stream.path` with `DSP` or `Alone`. A tagged DSP stream carries the sequence and has no speech-mode
field. The speech detector is a later stage.

**Readings used in D2**

- **Library load and graph order.** DSP loading on Add and internal start/stop ordering are **LIKELY**.
  The AP stages both DLLs and starts the source before authorization. It handles the device request
  while waiting for AddResponse or after the response. DSP eager relocation and DLL failure status
  are **UNKNOWN**. The capture rungs distinguish source Add, codec request, authorization and recorder.
- **Device and messages.** The exact wire ID and flags sent by real HiFi4 are **UNKNOWN**. The AP
  dispatcher uses index 0 for main-codec capture. `StreamClient::Device` has no wire response and
  reads its body after the documented extensions. D2 accepts the five-channel format with the
  explicit `0x3d000` map from the graph. The new reader uses `0x0ff` event headers for diagnostics
  and uses replies and frame arrival for progress. Add/Remove reply body echo is **LIKELY** and D2
  only needs the matched head. Requests with a documented failure-response envelope get a failed
  reply. From D2-C an unsupported message is logged and dropped, as the stock drops it (image 211 ended on one).
- **Licence.** Part 2's stock AP transmit evidence settles Part 1's **LIKELY** bracketed path in
  favor of `algo/params` plus NUL. D2 uses the selected factory Classic record, prefers a valid
  primary, and reads the 128 licence bytes at 0x30ff2145. It zeroes the two reserved answer spans,
  matching the archived AP transmit. Stock `smf::get_timestamp` uses the slow counter at 0x40080050
  shifted right four. The wire deadline adds 1,000 to that value, while the local wait uses
  monotonic milliseconds. The DSP's actual accepted statuses and reserved-byte interpretation
  are **UNKNOWN**. D2 treats status zero as accepted, consistent with the 1.0.7.22 AP's
  nonzero error branch. From D2-C none of these ends the capture: part 16 read that the stock's recorder discards
  the results of both licence wrappers in both versions.
- **FIFO.** The linked AP pool and up-mode byte use uncached aliases. `arec2` is allocated by name
  on HiFi4, and D2 validates the returned address before using it. The peer heap choice and lifetime
  on silicon are **UNKNOWN**. It accepts D1's known peer RAM windows, including the uncached view
  of DSP PSRAM. The AP acknowledges the media generation and publishes read position and frame
  index in stock order. It checks descriptor size, byte position, wrap and Opus TOC. D2 assumes the
  encoder preserves incrementing descriptor IDs and treats a sequence gap as a failed measurement.
  The DSP timestamp unit is **LIKELY** milliseconds and is logged separately. FIFO/DMA behavior on real overruns and
  the audio content of mode 4 are **UNKNOWN**. The target keeps the boot clock policy and uses its
  codec block controls directly in place of the stock AP's BTH media-readiness dependency.
- **Stop.** The stock posts Remove asynchronously. D2 waits for completion before starting again
  to avoid opening a second recorder on a live FIFO. It sends Remove before releasing the local
  sink reference. The two starts exercise graph restart under one release of the DSP core.
  A full physical restart and the peer's progress after removal remain **UNKNOWN**.

**Shown on the host.** The fake DSP exercises the unchanged D1 transport with two full D2 captures,
plus failures at every rung. It independently checks authorization, writes the FIFO across the
byte-ring boundary, verifies the AP's read positions, and tests refusal, a lost sequence, a stall,
a FIFO overrun and malformed or headed Opus. With 50 frames in 3 s and 16 in 1 s, it observed
12,000 and 3,840 bytes and a FIFO high-water mark of 1 in both windows. The host phone worker
passed 65 DSP packets through type 59 and delivered two Alone packets after reset. The largest
ladder log across the host cases was 8,250 bytes of the 16,376-byte text capacity. The register
model also checks that DSP ownership leaves AP DMA0 alone and that Alone can reacquire the codec.
The Unicorn test uses 256 synthetic licence inputs against the stock AP transform and full
reply builder. This environment faults in Unicorn's memory mapping before the oracle runs.

**Shown in Renode.** The separate stock oracle ran the 1.0.4.12 AP's own transform and answer
builder on a Cortex-M55. All 256 transforms and all 256 full replies matched, including the two
factory section formats. The board model verified staging, logged `none` at D1 rung 10, got no answer
to the Add (D2 rung 11: the model answers without the success flag, errno -125; the stop path ran), and reached
`D1 fallback guards=0 alone=0 samples=160`. HiFi4 capture and sound were exercised by the host peer.
An earlier D2 build ran behind BOOT2 through the 300.1 s trial reset with zero AP flash operations,
five clean PSRAM checks and 11,610 log bytes. The recovery restored all 2,337 AP backup pages.

**To settle on the glasses.** Confirm DLL load and the first SMF message, capture the device and
recorder exchanges including both RemoveResponses, confirm DSP licence acceptance and the FIFO's
address, counters and timing, listen to an actual mode-4 packet stream on the phone, and verify
that Alone serves immediately afterward. Measure current with the lens on, dark, and folded
using the same settings as `tests/glasses/trial.py` and compare the 205 figures. D2 has yet to run
on the glasses.

## D3: what is built, what has been shown where

`--dsp` runs D1, D2 and D3 before handing microphone requests to the service.
A `--dsp` build must name `--lens-revision` (review, 2026-12-10: the switch does not change what the app is
told by itself): 107 if the app is to ask for two channels, 105 for one. Starting source `0x1c` or `0x1d` uses the stock Get/Set/Get licence exchange with stricter validation and failure
handling and a different sequence of Add and codec waits. The 4.12 caller ignores the results
(`0x108ac1d8–e2`), and 7.22 dispatches by stream or mode (`0x1095dab8`, `0x10555e78` / `0x10555ee4`). After Remove of the sink and source and the codec
stop, the service holds HiFi4 up for 5 s by default. `--dsp-hold 0` stops after
graph removal and `--dsp-hold -1` holds until reset, a fault, or an explicit trial
stop. The microphone report (business 0xf3, kind 2) also accepts
`{"d3":"hold","seconds":N}` to set the hold for this firmware run. The worker
polls every 50 ms in hold and sleeps on its work semaphore when down.

**Start and restart.** D1 first checks the installed package. Its cold copy
writes 2,031,616 bytes from NOR and clears 2,162,688 bytes in PSRAM, then checks
both views. A later full start first checks the retained copy through uncached
PSRAM, using the CRC from D1 and checking the zero tail. Any difference causes
a fresh copy. The fresh read of NOR must still match the D1 window CRC. Both
libraries are staged and read back again before CPU release. The same NuttX
rptun device and worker are used across STOP and START, with fresh BES records,
OpenAMP queues, endpoint and ICS publication. A warm open during hold skips this
boot sequence and still authorizes the new graph. Peer readiness and PSRAM
retention after a real stop remain **UNKNOWN**.

In Renode at 40 MIPS, D1 recognized the installed package in 295 ms, then spent
254 ms writing the window and 1,185 ms checking it. DLL staging added about
526 ms. The ICS ready bit appeared at 2,280 ms from ladder start. The extra
second in rung 10 is diagnostic and the on-demand service skips it. Renode
refused the ensuing Add, so these figures cover AP boot work through readiness.
The host peer exercised both retained-image reuse and a recopy after a changed
byte. Its virtual clock does not charge for copy or CRC instructions.

**What opens.** `audio_start` opens the factory PCM format
`enc=[keys=pcm,imin=#2400]`. The phone uses `audio_start_opus` through the same
capture ownership. The stock `arec2` sink is exclusive. With Opus open,
a PCM open returns busy and the DSP path supplies no `audio_read` samples.
With PCM open, an additional Opus open returns busy. Alone can take over the
current open after HiFi4 has stopped. `audio_read` provides 10 ms per read,
including when one PCM descriptor spans several reads or a read spans
descriptors. The implementation reads signed 16-bit little-endian interleaved
PCM and accepts descriptor sizes on whole sample boundaries, up to the byte
ring capacity. Stock's `imin` fixes the requested minimum. Delivery sizes and
PCM layout on silicon remain **LIKELY** from the factory path.

- `AUDIO_BOTH` uses `0x1c mic0`. Ahead selects up mode 2, around selects mode 3.
  The running `audio_set_pickup()` path updates the uncached byte and sends
  selector 1 to `algo/params` with the two words from `rayneo_algo_set_up_mode`.
  It retains the same source, recorder and licence. The application of a Set
  to DSP processing blocks remains **LIKELY** from the readings.
- `AUDIO_BONE` and `AUDIO_ARRAY` both use `0x1d mic1`, up mode 4. They receive
  the same single processed Elevoc output from the five-input graph. Alone
  provides bone-conduction and an air microphone mix as separate choices.
  The content of mode 4 and the identity of stereo slots 0 and 1 are **UNKNOWN**.
- Stereo Opus comes from the stock encoder preset as a 248-byte FIFO frame
  with an 8-byte prefix and a 240-byte, 20 ms packet. The AP uses the FIFO
  boundary and strips the prefix as the stock AP Record and Translate readers
  do. Neither prefix word is interpreted. Type 59 carries the same 240 Opus
  bytes in field 4, the existing sequence in field 5, and stereo and pickup
  in field 6. A request for 40 or 60 ms receives the existing OPTIONS answer
  with rate 0 (20 ms) when DSP stereo opens (trial builds from image 217 give the
  rate asked). `MicWire.swift` expects bare
  Opus and `OpusCodec.swift` obtains duration from its TOC. Mono uses the
  240-byte headerless 60 ms stock format. DSP frames carry no VPU/VAD claim.

**Faults and levels.** The first latched DSP fault stays in the microphone status
with its phase and errno until the next firmware boot. IRQ 12 latches the error for the worker. A streaming watchdog,
link or codec error, invalid FIFO data, or a 500 ms frame stall skips the
SMF Remove waits, calls `dsp_stop()` and releases the codec before opening
Alone after a verified hardware stop. A stop failure can abort before reset or PSC cleanup and leaves the
codec blocked. A licence refusal at graph start took the same path until D2-C; it is now logged and the DSP path stays. A verified mode-4 stop permits another DSP
start on the next demand. For the phone,
the open, channel count, pickup, frame rate and type-59 sequence carry across
the handoff. Status exposes the last licence result, descriptor count, bytes,
sequence gaps and timestamp gaps. Stereo PCM accumulates squared signed samples
over 16,000 samples per channel and reports the last whole second as slots 0
and 1. The first 30 stereo PCM seconds across the boot also go to the trial log.

| D3 rung | Check |
|---|---|
| 01 | Start stereo Opus in mode 2 and measure 3 s |
| 02 | Set mode 3 on the same open and measure 2 s |
| 03 | Remove Opus, open stereo PCM and measure 2 s |
| 04 | Remove PCM and release the codec before the D1 final stop |
| 05 | After that stop and the Alone probe, reopen on demand and measure PCM for 1 s |
| 06–07 | Close, hold for 1 s for this self-test, then verify stop |

The largest D1 + D2 + D3 qualification log in the host suite was 8,418 bytes
of 16,376 text bytes, leaving 7,958 bytes. The host modeled 150 and 100 stereo
packets in the two Opus windows and 54 PCM descriptors in the 2 s window, with
zero gaps. Its synthetic PCM levels were 1,000,000 and 4,000,000. It delivered
four Alone stereo frames within 92 ms of a watchdog or link fault and within
587 ms of a modeled stall, using the same phone open. A refused licence routed
the opening request to Alone (until D2-C: the phone stream now stays on the DSP path with the status in the report). The app's own Swift parser accepted all 13
frames across the live mode change and fallback. Local libopus decoded all 13
to 320 samples per channel. This Mac's AudioToolbox returned `fmt?` when
opening Opus, including in the pre-existing audio suite.

The default trial matches the clean export of `7f0da69` byte for byte at
1,842,032 bytes. Two independent DSP builds matched byte for byte at
2,668,576 bytes. The linked image checks cover the DSP service, hold setting,
libraries, MPU windows and trial switches.

In Renode the model refused the Add with errno -125 and qualification stayed
on Alone. A test image injected a type-58 request through the registered
microphone handler after qualification. The AP opened stereo and emitted
two type-59 packets through its usual microphone worker. Renode runs the AP
and models the transport and codec. The actual DSP output, current draw and
channel assignment remain to be measured on the glasses.

An earlier D3 build also reached its scheduled trial reset behind BOOT2 at
300.1 s, with zero AP flash operations, five clean PSRAM checks and 9,675 RAM
log bytes. The modeled recovery restored all 2,337 pages of the old AP.

## D4: the 1.0.7.22 algorithm library (V026)

`--dsp --dsp-up 1.0.7.22` carries `pil_algo_up_demo_nand.dll` of 1.0.7.22 (513,132 bytes, SHA-256 8c375d56…,
taken from the owner's 1.0.7.22 package under `.local/rayneo-ota/downloads/Strix-OS-1.0.7.22-original/`) in place
of 1.0.4.12's (504,388 bytes). Nothing else changes: the DSP image and the `wakeup` library are identical in both
packages, the script is the one on the glasses (1.0.4.12's), and the AP's side of the capture path is the same in
both stock versions for the streams we use (Part 2 §8: the record options builder, the device start and the PCM
path are identical but for relocations; the differences are streams 0x1e and 0x64 and mode 6, which we do not use).
The image text names the library: `DSP_UP=pil_algo_up_demo_nand.dll 1.0.7.22 513132 8c375d56`.

Shown on the Mac: the image builds reproducibly (2,677,320 bytes, two builds identical; 1.0.4.12's library gives
2,668,576), `tests/boot/test_image.py` finds the named library with its digest inside the image and passes on
both, and in Renode the staging rung reads the library back and the rest behaves as with 1.0.4.12's. **Whether the
DSP of 1.0.4.12 with 1.0.4.12's script runs V026, and whether V026 accepts the same licence answer, only the
glasses can show.** So the order of trials stays: 1.0.4.12's library first; when sound has come through it, the same
trial with `--dsp-up 1.0.7.22`, and both recordings are kept for comparison. If V026 does not run with 1.0.4.12's
script, the next thing to try is our AP publishing 1.0.7.22's script through the ICS pointer (plan, section 3).

## D5: the low-power core (BTH, M33) under our AP: design of the first rung (`--bth`)

Design agreed with the owner of the R8 main line on 2026-12-10. It rests on Parts 8, 9 and 9b of
the stock study and on my own disassembly of the points marked (own). Nothing of this has run on the glasses.

**Order on the glasses stays:** review fixes → re-review → 206 → 207 (`--dsp` only) → the first `--bth` image.

### The switch

`--bth` needs `--dsp` and light sleep. The image text says `BTH=1`. Both other profiles keep their previous bytes.

### What the stock does (1.0.4.12, the version on the glasses)

`bt_host_open` (AP 0x10589350, own) releases the core in this order: `hal_psc_bth_enable` →
`hal_cmu_bth_clock_enable` → `hal_cmu_bth_reset_clear` (0x400800cc = 0x100) → 2 ms → `hal_cmu_bth_ram_cfg` →
flash id of 0x28000000 → `hal_norflash_force_wakeup` if the id is not 0 → `subsys_check_boot_struct` (word 0 of
0x28000000 must be 0xbe57ec1c; entry = +0x10, Thumb) → `hal_rmt_ipc_open(3, channel 0)` → receive started →
`hal_cmu_bth_start_cpu` (0x103b9c, own: MSP 0x230dffe0; V = (MSP − 0x80) & ~0x7f written to 0x400800b8 with its low
seven bits kept; MSP and entry stored at V; 0x400800cc = 0x200).

The flash wake (own): `hal_norflash_force_wakeup` 0x10149a = `norflash_force_wakeup` 0x103162 +
`norflaship_busy_wait` 0x1017c4. The id is not read from the chip: a static table (AP file 0x1bf64 windows, 0x1bfa4
controllers) maps 0x28000000 to device 1, controller C = 0x50140000. Sequence: wait while C[+0x0c] bit 0;
C[+0x04] &= ~1; C[+0x00] = 0x000000ab; wait while C[+0x0c] bit 0. No delay.

### What the core does by itself once released (Parts 9, 9b)

- Board late init (BTH 0x2c07a1c4, own), unconditionally: rptun, GPIO, DMA, I2C port 1 (0x50007000, pads 0x2e / 0x2f,
  nine-pulse recovery) and port 2, probes of the ST motion sensor 0x6a, the magnetometer 0x30, and the TDK 0x68 only
  if the ST failed. **It owns the motion sensors from then on.**
- Its own watchdog (SP805 at 0x50001000): 60 s, fed by itself every 30 s.
- A worker (0x2c0334f8, own) parked on thread flags: ≤ 0 or bit 2 → PMU shutdown, bit 3 → reboot. Who raises them
  is UNKNOWN. Every known trigger ends in a chip reset or power-off, which a counted trial rolls back.
- `factory_section_init` (0x2c028128, own): reads u32[0x283ff000] and compares it with 0x0002ba80; if unequal it
  erases and programs [0x283ff000, 0x28400000). **This is the one flash write we can foresee, and the gate below
  exists to rule it out.** LIKELY otherwise: no flash-array write from boot to idle or with stream 0x18 armed;
  opening the flash may send status-register commands (0x01 / 0x31 after 0x50 / 0x06); `/misc` (LittleFS,
  [0x283bf000, 0x283ff000)) is mounted without autoformat; its panic record goes to retained SRAM only.
- Early BTH boot asserts the codec reset (0x50000000 bit 15) and gates clocks. The audio thread finishes the one BTH
  release attempt before it starts HiFi4 for the first time, which also puts the attempt before capture. An earlier
  HiFi4 start in the same boot prevents BTH release. The codec gate has one counted owner while the core runs.
- The stock starts BTH and then HiFi4 from `rc.sysinit`, before `rcS` starts `bluetoothd`. R8 finishes radio bring-up
  before releasing BTH because the radio is proven on the glasses and the two boot paths write some of the same
  pad and retention words. Matching the stock's radio order is a later rung. (Parts 8C and 9, ranked clash 4.)
- LIKELY: it needs no file, clock, log or flash service from the AP to reach idle.

### What our image does (first rung)

| Step | What | If it fails |
|---|---|---|
| 0 | Wait for the R8 hook "AP ready for BTH release": radio core up, BOARD_ID read, no audio started yet | no release; logged |
| 1 | Domain on as the stock: psc enable, clock enable, reset clear (0x400800cc = 0x100), 2 ms, RAM configuration | no release; logged |
| 2 | Flash wake on C = 0x50140000 as the stock, **each busy wait bounded to 10 ms** (the one deviation from the stock, whose waits are unbounded) | no release; the log names the wait and the last C[+0x0c] |
| 3 | Read and log u32[0x283ff000] and u32[0x28000000] with both poll counts ("wake done"; no chip id) | — |
| 4 | **Gate:** 0x0002ba80 and 0xbe57ec1c | no release; the value is logged; the trial carries on without the core |
| 5 | CRC-32 of [0x283fe000, 0x28400000) and of `/misc` [0x283bf000, 0x283ff000), CRC only in the log | — |
| 6 | Tunnel 1 open (16 descriptors × 0x400, AP is host; IRQ 96 RX, 94 TX ack), receive started | core kept in reset |
| 7 | CPU release as `hal_cmu_bth_start_cpu` | — |
| 8 | Ready bit in the ICS block (CPU 6, `m33c0`), endpoints bound | bounded; on time-out the stop below |

While the CPU is released, the AP reads nothing in `[0x28000000, 0x28400000)` and stores nothing in
`[0x50140000, 0x50148000)`. Both MPU rows are inherited in full. The NOR row is uncached and read-only, so
both CRC passes read through to the chip. The controller row is read-only device memory and a store to it
while the CPU runs faults by construction. `boot_bth_nor_open()` opens that row only inside the reset-checked
wake. The routine closes it on both busy-wait failures and on success. Release reads back the MPU enable,
base, access and limit before it writes the CPU reset-clear bit.

Stop (also the way out of every failure after step 7), in the stock's close order as far as the domain stays on:
tunnel closed → `hal_cmu_bth_reset_set` (0x1200 to 0x400800c8, 0xffffffff to 0x50000138, then 0x1300) → subsystem and CPU reset bits verified at AON +0xc8
→ board stop hook → flash wake (bounded) → the two CRCs again (all 0xff: "NOR not readable after stop", no further command) → clock
off, psc off → `board_bth_stop_ended(true)`. If reset read-back fails, the stop ends with
`board_bth_stop_ended(false)` while the block is still powered. The start and end CRCs side by side in the
log answer whether the core wrote its flash.

A panic token from the core (0xffffff40): logged, core held in reset, the trial carries on. RAM only: no crash log
is written to flash.

### What changes in R8 for it (the main line's owner makes these on this branch when D5 code starts)

1. `motion.c` is not started and the bus-1 fallbacks in `input.c` go: the core owns the sensors.
2. On a miss on the AON lock 0x40080100, the AP writes after its bound and logs the miss.
3. The release hook of step 0.
4. Shallow idle only while the core runs.
5. The codec gate only through the counted device service while the core runs.

### What the AP serves towards the core (mine)

6. `NECK_MONITOR_RPMSG_EPT_NAME` sends Start 0 and waits up to 5 s for ack 1. Events 0x17 and 0x18 have
   24-byte bodies. The AP logs the time and two angles, counts up and down, and calls `input_head_event()`.
   Before the Start, at every bind, the AP sends the calibration command 0x20 as the stock does (study Part 9C):
   32 bytes on the wire (u16 0x20, u16 0, u32 used 0x18, six little-endian f32: roll, pitch, yaw, bias 0–2). The
   numbers come from `board_neck_calibration()` (the factory's when they parse and pass the 15-degree check, else
   the stock's defaults 101, −65, −65; the bias is kept either way), read once per bind in thread context. The
   Start follows at once: the core's answer 0x21 is logged when it comes and never waited for. A calibration that
   cannot be sent is a link fault, and no Start follows it.
7. Hall (fold): endpoint `"rayneo-rpmsg-ept"` (16 bytes, command at +4): the core sends 4, the AP answers 3 on the
   stock's condition (folded). If the query arrives while open, R8 retains it until a fold. This covers the
   stock's separate sleep-transition send as read in Part 9 §3.
8. `"rn-sns-ap2bth-ept"` sends the 0x88-byte sensor type query 0x14 at bind and logs the validated 0x15 answer.
   The three endpoint names form the first rung's BTH bind list.

### After the first rung (same switch, later rungs of the ladder)

The second rung arms `Vad:0` on CPU 6 after the first rung reaches `up`. The third rung will use event 8
to open HiFi4 stream `0x1b`, first with the stock model and a stock phrase, then with ours (D6).

### Tests on the Mac before any trial

- Count AP reads in `[0x28000000, 0x28400000)` and AP stores in `[0x50140000, 0x50148000)` from
  release through verified reset in the host model and Renode. Check a deliberate closed-row controller store
  in a separate test-hook image.
- Exercise the readiness refusal, wrong gate words, timeouts before and after release, and verified stop.
- Compare the linked MPU rows, endpoint literals, baseline profiles and independent `--bth` builds.

### Stock commands the image accepts (for the image notes)

The AP sends only flash wake (0xab) while BTH is in reset. The core's own driver may send status-register
commands at open. The gate rules out the factory repair identified in the stock read. Part 9b grades the
absence of other autonomous array writes LIKELY. Equal CRCs answer whether the sampled bytes changed.

## D5 first rung: what is built, what has been shown where

The services thread calls BTH at the first DSP start point and proceeds to the DSP ladder after the result.
An earlier DSP start latches an out-of-order refusal. An ordinary `--bth` image releases the core when the
board's readiness hook says it is ready. If readiness stays false for ten seconds, the refusal touches no BTH
registers or flash. A test-hook build can force readiness with `D5_EMULATOR_READY=1` or force refusal with
`D5_EMULATOR_WAITING=1`. Both overrides require `--test-hooks`.

Tunnel 1 uses the same `dsp_link.c` source as HiFi4, instantiated with its own queues, timers, callback,
notify-ID state and IRQs 96 and 94. AP and BTH publish separate physical control records. BTH's advertised
ring 0 must fit its own SRAM off the handoff vector, IPC pointer pair and physical records. The AP-owned
ring 1 and shared control records use the stock fixed SRAM placement. The AP demands the 1.0.4.12
16 × 0x400 geometry and alignment 8. It snapshots the table and accepts only checked fields for its
private OpenAMP rings. The host allocates distinct notify IDs because the stock's initial ring-0 ID is
zero and the stock's final IDs are unknown. The AP publishes the ICS header once, with CPU 6 readiness separate from HiFi4
readiness. It allows 10.010 s for geometry, 1 s for CPU 6 and 15 s for the endpoints. The neck ack has its
own 5 s limit. The stop fence masks and detaches both lines, then allows 200 ms for the rptun worker to
drain. A stalled worker keeps its private rings allocated. CPU reset still runs. An unverified CPU reset
prevents the second wake and CRC pass. The runtime monitor services hall and panic and starts the stop
eight seconds before the earlier counted clock expires. The phone's END, low battery and radio restart
request the same stop while the scheduler is available.

The host peer models the flash controller, both gate words, shared SRAM and the three endpoint exchanges.
It exercises both directions of the head callback, folded hall behavior, type reply, panic, timeouts,
changed CRCs, all-FF post-stop flash and ring faults. The checked-ring, late-stop and receive-return cases
also run under AddressSanitizer. The short successful host trace uses about 1.5 KB of the 16,376-byte RAM
log. Forty head events take the host trace to 3,003 bytes. The phone drains the circular log periodically
during D3 and D5. A long disconnected run can wrap its head-event history. The stop line repeats both
CRC pairs, so the last log read has the comparison even after a wrap.

Renode runs the AP with the BTH CPU halted. With the readiness override, the AP reaches CPU release and
times out waiting for the resource table. Reset read-back succeeds, the two CRC pairs match, and the
existing DSP fallback and stereo phone open still pass. The memory hook counts zero NOR reads and zero
controller stores during the release interval. The deliberate closed-row store raises a MemManage fault
in Renode. The hook-false image reaches the DSP ladder after ten seconds, with zero BTH NOR reads or
controller stores. The model supplies the BOOT2 reset bits and two synthetic gate words. Its separate
table-publication run reaches real NuttX rptun startup for BTH before timing out on CPU 6 readiness,
then starts the DSP worker alongside the stopped BTH worker. The product endpoints run against the
host peer only.

The normal counted trial uses the inherited rollback guard in [Boot §7](boot.md#7-what-the-image-may-do-five-switches-and-the-guard).
An unexpected validation record can cause that guard to program AP NOR before NuttX starts. A stuck
image can stage an update. The review kept these recovery paths.

## D5 second rung: what is built, what has been shown where

The BTH monitor attaches `smf_m55c0_m33c0` and `"rn-vadctrl-ap2bth-ept"` after the first rung is up. It
instantiates the same SMF framing and transaction code used by HiFi4. The two instances have independent
state and share the ICS header. The monitor sends selector 3 then adds stream `0x18`, using the name from
the 1.0.4.12 package's SMF row. Authorization uses the device's existing AP factory data and the D2
licence builder. Each challenge has its own one-second deadline. The first-rung flash rules apply through
release, authorization, device requests, disarm and stop.

The monitor gives both endpoint announcements 15 s and gives Add 5 s. Arm completes after the codec2 request
succeeds, the licence response is sent and the matching AddResponse succeeds. The monitor logs the time of
each step. The first four device requests, rejected media messages, unexpected notifications and unknown VAD
headers of each kind go into the board log. VAD diagnostics use command, status, used count and length only.

The board-owned `audio_codec2_start()` currently returns `-ENOSYS`. R8 records `codec2-service`, follows the
stock no-reply path and disarms. Other arm refusals include `bind-timeout`, `add-refused`, `add-timeout`,
`auth-address`, `auth-late`, `auth-status`, `codec2-config`, `stream-ended` and `protocol`. The monitor gives
Remove one second if Add went out, sends switches 2 and 4 if switch 3 went out, and drops any outstanding
codec2 reference. It then keeps serving head, hall and sensor traffic. A failed disarm or a transport fault
ends in verified stop. The monitor drops and counts later keyword packets and still answers valid licence
challenges unless the refusal was `auth-address`. Each boot gets one arm attempt.

The board report includes the refusal reason and errno, disarm error, late and answer counts, and total and
per-value event counts. `other` counts events with unseen values once the table fills. Each event log shows
the time, the English-only preference decision and a distinct touch label for value 6. Keyword events have
no effect on the UI or HiFi4 graph. The host peer exercises the two open orders for shared codec2 and HiFi4
capture, all refusal reasons, first-rung traffic after refusal, and stop-hook order. Renode runs the original
BTH timeout paths with the second core halted. [Part 10](stock-audio/part10-bth-vad-arm.md)

A capture open during a stop of the core is cut. It has to be reopened. The board's stop-ended hook marks
the point after power-off where the main line can restart an open capture.

## A trial of `--bth`: what the owner does and what the log answers

Use the flashed image with `tests/glasses/trial.py --image`. The script selects the log, BTH and D3 steps.
Once BTH is up, lower and raise your head once at the first prompt. At the second prompt remove the
glasses, fold them for about ten seconds, then reopen and put them on for D3. The script samples current
while the glasses are folded, the screen is dark and BTH is up, when the trial has time for it.

The board report contains the release step, status, the two gate words and both CRC pairs, reset
verification, head-up/down and hall-query/reply counts, and sensor type. The script collects the stop
report and log before it asks for reset. With `--keep`, it watches for the automatic stop. A failed
or missing BTH response leaves the normal D3 and rollback steps available. Nothing in D5 has run on the glasses.

Use the first-rung image from `b3c6ce7` for the first BTH trial. In the second-rung image the keyword step
requires the board report to say `armed` and enough time before rollback. Say **Hey RayNeo** three times,
about three seconds apart. Talk about something else for 30 seconds, then stay quiet during the six-second
current sample. The script expects at least three hits of value 3 or 8 during the phrase period, and zero
keyword hits in the following periods. It reports the raw deltas for every value, including generic wake
and touch, and the armed current. A refusal skips the keyword step with its reason recorded and the rest of
the trial continues.

**To settle on the glasses.** Verify head events and calibration on the first trial, the folded hall reply,
sensor type, idle current and both CRC pairs. For the second rung, compare endpoint order, AddResponse flags,
the licence timing and result, and the first device route, layout and config against Part 10. Once codec2 is
available, check bias and clocks with `0x18` alone and alongside a HiFi4 capture, repeated licence challenges,
the three phrase hits and quiet current. Observe the capture interruption during a BTH stop, then reopen it.

## A trial of `--dsp`: what the owner does and what the log answers

1. At the first prompt, speak continuously for 10 seconds.
2. At the next prompt, play a video with speech for 10 seconds while staying quiet.
3. At the last prompt, fold the glasses and leave them folded.

Run the D3 step with `tests/glasses/trial.py` and the image supplied as
`--image`. It selects `log` and `d3` by default for a DSP image.
The microphone report drives one 20 s hold for each measurement with the
lens page open, screen dark and glasses folded. The five `draws` entries
cover down, idle, mono Opus, stereo Opus and Alone stereo encoding.
The streams are drained locally for these measurements. The script samples the
usual board and battery reports, drops the first two seconds and saves the
backend for each draw. The wearer and video steps save the two per-second
levels for mode 3 in `levels`, with no wearer label assigned to either slot.
The log also answers whether the Add and licence worked, whether mode 3
continued on the same stream, and whether stop and CRC-checked restart worked.
Mode 2 channel assignment, real FIFO heads and timing, power in the five states
and phone playback remain part of the glasses trial.

## D1-T: the ladder on request

Build with `--dsp --dsp-trial --lens-revision 107`. The profile contains `DSP=1` and `DSP_TRIAL=1`.
The build refuses `--bth` and `--confirm` with this switch. Alone serves phone voice from boot. The
DSP worker runs on request at `DSP_COLD_PRIORITY` (95), below all three watchdog feeders. Image and
library work continues to yield between 64 KiB slices. The ordinary voice worker runs at priority 110.

Send REPORT / MICROPHONES (business `0xf3`, kind `2`) with a new unsigned 32-bit `request` ID.
Send a report without `d3` to read progress.

| Body | Work |
|---|---|
| `{"d3":"ladder","request":1}` | Rungs 1–10 below. At rung 10, observing no message succeeds. The DSP stays up with the AP sleep hold. A failed rung leaves the hardware for a separate stop. |
| `{"d3":"stop","request":2}` | Up to six paced parts. A verified stop allows another ladder if IPC also shut down cleanly. Rung 3 reuses the retained image when its CRC and zero tail match. |
| `{"d3":"capture","request":3,"seconds":4}` | Optional D2 mono capture (stream 0x1d, mode 4), with 1–20 seconds across two starts. The second measures one second, or both measure half a second when `seconds=1`. The worker removes and quiesces the streams and keeps the DSP up. If removal fails, stop the DSP before another capture. An existing Alone capture takes precedence. A new voice open interrupts measurement at the next SMF poll and waits for bounded codec teardown. |
| `{"d3":"serve","request":6,"seconds":120}` | From image 215: the capture graph is held for 1–120 seconds and its packets go to the phone's microphone stream; see “Image 215”. Only under the level hold. Optional `"ch":1|2` and, with two channels, `"pickup":"ahead"|"around"`. |
| `{"d3":"banks24","request":4}` | Apply firmware 207's four APC1 bank changes and sample the radio for ten seconds. Use this as the final step of the trial. The link may end by design. |
| `{"d3":"wfi","request":5,"seconds":15}` | Allow the AP idle loop to use WFI while sampling for 1–60 seconds. The default is 15. Accepted whenever the HiFi4 has been released and not stopped, also after a ladder that failed past the release (the HiFi4 is what the step watches). The link may end by design. |

`trial.state` is `waiting`, `ladder`, `up`, `capture`, `serve`, `stop`, `down`, `banks24`, or `wfi`. The report includes the last
begun `trial.rung` and `trial.part` (zero before the first), the latest `trial.request` and its
`trial.error`, plus boot-wide `trial.unsent` and `trial.sleeps` counts. `mic.dsp.stage` follows the
state. `trial.stop_fault` gives the latched hardware shutdown reason. An unverified stop blocks
new codec claims and DSP starts until reset. A request during a queued or running step is busy.
A new ladder also needs the preceding ladder's separate stop, including after a failed rung.
Capture requires an up DSP. Invalid capture durations and unknown steps produce `-EINVAL`.
Refused commands perform no step work. An accepted command arms the link watch, which ends a
counted trial after 90 seconds without a phone frame.

The phone receives unsolicited REPORT / MICROPHONES messages of the form
`{"ladder":{"n":1,"ms":5302,"line":"words a cmu20=00000000 ..."}}`. `n` counts all lines in this
boot, including lost lines. The envelope's `ms` is boot time and the result's `ms` is elapsed
command time. Each line has up to 224 characters and occupies one REPORT frame. Lines also go to
the board log. A down link or a full 32-line queue adds to
`trial.unsent` while the DSP worker continues.

The worker emits `words a`, `words b`, `words c`, and `words d` before the ladder and after each rung or stop result.
It holds off the phase's stores for 300 ms after each begin marker and waits 2 s after the result
and its snapshot before sending `beat`.

```text
rung=NN begin
rung=NN result=<reason> errno=<n> ms=<n>
words a cmu20= cmu90= cmu94= cmu9c= cmu1e0= cmu1e8= cmu194= cmu1a0= cmu1ac= irq78=
words b cmu1b8= cmu1bc= cmu1c0= cmu284= aonc8= aon90= aon94= aon148= psca8= psc180= psc16c= psc174= slp= rsc=
words c bt rx= tx= spur= free= flags= head= d0=
words d tcm denied=%lu rx=%lu ret=%lu launch=%lu fifo=%lu diag=%lu
beat
```

Registers and both addresses in `rsc=da0/da1` use eight lowercase hex digits. `slp` uses two hex
digits. `irq78` and the radio's counts use decimal. The radio's descriptor fields are
`d0=<next>/<type>/<length>/<data>`, with decimal length and eight hex digits for the other fields.
`slp` is `--` until the HiFi4 bank and island registers permit a read of `0x212fffe9`. `rsc` is
`--` until the DSP link slot ID exists. The DA values are the two raw table fields, so a zero
or an address from the preceding link may appear around a restart. The snapshots use plain reads
and leave AON `+0x100` through `+0x10c` and CMU `+0xc0` to code that takes those semaphores.
`aon90` and `aon94` show the APC1 bank words. The extra `words b` immediately before
`rung=05 begin` and the full snapshot immediately after the rung 6 result bracket the HiFi4's
DMA-routing stores. `bt_trial_words()` reads the radio's AP registers and always-on RAM in
the worker thread with `dsp_lock` released. The worker truncates its text to fit `words c`.
The five site counts in `words d` and their total accumulate across the boot. The worker samples them again before `ladder done`.

The handlers save the first four sleep and wake samples. The worker emits
`sleep irq n=%u ms=%lu cmu1e0=%08lx slp=%02x act=ret|stop|none` and
`wake irq n=%u ms=%lu cmu1e0=%08lx slp=%02x`, including while waiting for the next command.
The wake sample captures `CMU+0x1e0` before its clears. Both counts continue across the boot. The stream ends each command with a `ladder done`,
`stop done`, `capture done`, `banks24 done` or `wfi done` line with `result`, `errno` and `ms`. The first two also report
`rungs=N` (up to ten) or `parts=K` (up to six), the number begun before success or failure.

| Last ladder `begin` before silence | Work to inspect |
|---|---|
| 01, 02, 03 | 01 checks the windows and writes boundary guards. 02 checks the NOR image. 03 writes the PSRAM copy or checks the retained CRC and zero tail. |
| 04 | Stage the two libraries, enable banks 32–39, power the island, set the clock and reset-clear words and register sleep IRQ 78. |
| 05 | Prepare ICS and IPC, set the CPU vector, release the CPU and send its first doorbell. |
| 06, 07 | 06 waits for the two resource DAs. 07 starts rptun, publishes the virtqueues and rings the doorbell. |
| 08, 09, 10 | Wait for SMF bind and ICS ready, then observe the first ordinary message. `result=none errno=0` at 10 is a completed observation. |

### Image 209 sleep diagnostics

`dsp_trial_no_wfi()` starts false and becomes true before the first ladder's first rung. It stays true across
stop, restart, capture and `banks24`. The AP idle loop can call it to select spinning idle. The inline getter
in other build profiles returns false. The stream records each change as `no-wfi on` or `no-wfi off`.

After a rung's usual result, snapshots and `beat`, the first observed IRQ 78 triggers a hold once per boot.
`hold begin seconds=15` is followed by 30 samples, one every 500 ms. Each sample forwards any IRQ records
already captured by the handler, then emits these two lines.

```text
watch t=500 cmu1e0=0092f492 cmu194=00000000 cmu90=00000000 psca8=000042f0 psc168=00000000 psc16c=00000000 psc174=00000000 aon148=00000000 wdt=0001e2a4 tick=0013a5c0 p7=0 p12=0 p78=0 n78=1 n7=0
words c bt rx=12 tx=34 spur=0 free=4 flags=01234567 head=00000000 d0=00000000/00000001/12/abcdef00
```

Before `hold begin` one line `dsp wake masks m0= m1= m2= m3=` gives CMU `+0x154`, `+0x158`, `+0x15c`, `+0x220`: the wake sources the HiFi4 registered before its WAITI. `tick` is the free-running slow counter at AON `+0x50` (16384 Hz, the clock the HiFi4 times its wake by). `wdt` is the VALUE register of the M55's own watchdog (SP805, `0x40082004`, counts down at 16384 Hz and jumps back when fed): a value that no longer moves from line to line while the lines' times do means its clock is gated. `t` is milliseconds since the boot's first IRQ 78. `n78` is the cumulative IRQ 78 count. Both are decimal
and read zero before the first IRQ. `n7` counts handled IRQ 7 entries. The eight hex words are CMU `+0x1e0`, `+0x194`, `+0x90`, PSC `+0xa8`,
`+0x168`, `+0x16c`, `+0x174` and AON `+0x148`. `p7`, `p12` and `p78` are the NVIC pending bits for DSP wake,
watchdog and sleep. The sampling loop reads registers and the radio's existing `words c` data as above.
It issues no DSP stores and touches no DSP or mailbox RAM. The IRQ handlers continue exchanging sleep and wake. A ladder that ends before any IRQ 78 streams `hold skipped no sleep irq` before `ladder done`.

After `hold end`, the worker probes one address at a time. `probe <name> addr=<hex> begin` precedes a 300 ms
pause, a single read and `probe <name> ok value=<hex>`. The order is `slp` at `212fffe9` (one byte), `tunnel`
at `23c00220`, `control` at `20afffa0`, `dram` at the AP-bus alias `20a80000`, and last `ics` at `23c1d000`
(one word each). The two guarded reads come before ICS so that the guard's evidence is in the stream before
the one read that is taken as the stock takes it, without a guard, and that is unproven while the HiFi4 sleeps. `probe slp skipped` means the bank and island check precluded reading the sleep byte.
`probe ics addr=23c1d000 begin cmu1e0=%08lx slp=%02x` includes the sleep state before the pause. After its
`ok` line comes `probe ics state cmu1e0=%08lx slp=%02x`: the same two values sampled with interrupts masked just
before the load, so that a load that returned says whether the HiFi4 slept at that moment (status `0x900000`
set and request bit 7). A stream that ends at the ICS begin line means the load did not return.
A refused TCM access emits `probe control asleep` or `probe dram asleep` after the same pause.
`probes end` precedes the next rung. The hold and probes stay consumed across `stop` and `ladder2`.

`wfi begin seconds=N` precedes `no-wfi off`, then two samples per second in the same format as the hold.
The worker restores `no-wfi on` before `wfi done result=ok errno=0 ms=…`. This request uses the ordinary
link-watch arm and runs no probes. A HiFi4 that was never released, or was stopped, gives `wfi done result=refused errno=-19 ms=0`. The flag
only affects idle once the main line uses the getter.

| Where the trial goes silent | What the outcome points to |
|---|---|
| During the hold | The timing hypothesis. A failure about 4.3–5.6 seconds after the first IRQ 78 can occur while the ladder is paused, without a diagnostic read of DSP memory. |
| After a probe's `begin` and before its `ok` | The named memory access is suspect. `ics` reads the same initial word used by rung 9's `smf_ready()`. |
| During `wfi` after `no-wfi off` | The idle WFI hypothesis, on an image whose idle loop uses the getter. |
| Nowhere | The failure from 208 did not recur in the observed windows. The last successful lines show which checks ran. |

1. Image 209 logged sleep request `0x81` at 78,907 ms and completed the 15 s hold.
2. It read the AP request byte and tunnel slot, then streamed `probe control addr=20afffa0 begin` at 96,625 ms.
3. The word load never reported completion. The AP had survived the elapsed-time window with bare WFI disabled.
4. HiFi4 bank power loss and a gated TCM slave port both fit the evidence.
5. The run stopped before reading ICS. The failing instruction in image 208 remains unverified.

### Image 210: the exchange and the access rule on the glasses

Image 210 (source `7b6d9f6`, D1-S + D1-A) ran on the owner's glasses on 2026-12-11. No freeze, no long press; firmware
110 came back by itself.

1. The ladder completed: `ladder done result=ok errno=0 ms=46967 rungs=10`. Four sleep requests and four wakes were
   served (`cmu1e0=0092f492 slp=81 act=ret`); the 15 s hold lived, with 79 and 78 interrupts by its end.
2. Probes while the HiFi4 slept: `slp ok value=81`, `tunnel ok value=00000003`, `control asleep`, `dram asleep`,
   `ics ok value=be5be5be` with `probe ics state cmu1e0=0092f492 slp=81`. ICS is readable while the HiFi4 sleeps. This
   settles the open point of D1-A: ICS needs no guard.
3. `words d tcm denied=3 rx=0 ret=0 launch=0 fifo=0 diag=3`: the guard refused three diagnostic reads and nothing
   inside a stock window.
4. The stop passed parts 1–5 and failed part 6: `D3 stop reason=stop-readback errno=-5`. `CMU+0x1e0` read `0092f492`
   before the stop, `0002f492` after the reset and `0092f492` with the island off. Every other term of the readback was
   met. The cause is the term described under “Stop from retained sleep”: a check of ours that the stock does not have,
   resting on modelled hardware behaviour. This is a new fault, not the one of 207–209.
5. Knock-on, no freeze: the second ladder and second stop were refused, the phone-style open read `Error`, and `wfi`
   ran with the DSP in reset. An M55 WFI while the HiFi4 is in retained sleep has not been exercised.
6. At stop part 1 the RAM log holds OpenAMP's `freeing non-empty virtqueue` twice. That is its notice for a live link
   closed with buffers lent to the peer; the stock closes its IPC first in the same way.

Not yet run on the glasses after 210: a verified stop from sleep, a second start in the same boot (deviation 5), the
capture command (microphones through the running DSP), an M55 WFI during retained sleep.

### Image 211: stop, second start and WFI on the glasses; the first capture through the real HiFi4

Image 211 (source `289a1ba`, D1-B) ran on the owner's glasses on 2026-12-11. No freeze; firmware 110 came back by
itself. The stream is in the main line's `tests/glasses/runs/tenth-211/ladder-lines.txt`.

1. First ladder ok (46,979 ms). `stop done result=ok parts=6`, with `cmu1e0=0092f492` before and after: the stop
   found the HiFi4 asleep and verified.
2. Second ladder: `cmu1e0=0092f492` after rung 3, `0000f000` after rung 4. The clear of deviation 5 ran and the HiFi4
   came up a second time in the same boot (rungs 5–10 ok, 33,168 ms).
3. `wfi done result=ok` with the HiFi4 up: 46 sleep and wake rounds were served while the M55 sat in WFI.
4. Second stop ok. The phone-style open after two verified stops delivered 106 messages in 6 s on the Alone path.
5. `words d tcm denied=4 … rx=0 ret=0 launch=0 fifo=0 diag=4`: no refusal inside a stock window.
6. The capture ended at rung 13 without a frame:

   ```
   D2 codec id=0 rate=16000 bits=16 ch=5 map=3d000 result=0
   D2 rung=11 result=ok   D2 rung=12 result=ok
   D2 unsupported smf=095 id=1d action=01 flags=20 len=212
   D2 licence get=64 set=176 crc=… status_bytes=0 status=ffffffff
   D2 rung=13 result=unsupported errno=-138
   ```

   The source Add, the codec request and the challenge Get are real. `0x095` is the HiFi4's answer to our licence
   Set. `receive_media` had no case for it and made every unknown message fatal; the status Get was never sent. The
   host model had never sent that answer: it was built from an archive of a run without a real DSP.

### D2-C: the capture exchange as the stock speaks it (image 212)

`stock-audio-study/part16-capture-exchange.md` reads the whole exchange in both stock versions (addresses below are
1.0.4.12 / 1.0.7.22) and audits every check of ours that can end a capture. What changed:

| Point | Stock | Ours from D2-C |
|---|---|---|
| Answer to a Set `0x095` | The server always answers (`StreamServer::Process` `0x1056d7f4 / 0x104987c4` → `MsgClientBase::Response` `0x1056163c / 0x1048c60c`; DSP `+0x53704`, `+0x536dc–e7`). The client takes it and does nothing: `StreamClient::Process` `0x1056e604 / 0x104995d4`, table entry x5 = return 1. | Taken, first four logged as `D2 set reply id= selector= flags= len=`. |
| `0x031`, `0x033`, `0x023` | Taken without action (`0x1056e67c / 0x1049964c`; pool client `0x10565ede / 0x10490eae` → `DefaultProcess` `0x10561344 / 0x1048c314`). The HiFi4's normal Free sends no answer (DSP `+0x24bf0`). | Taken. |
| Unknown message | Dropped: `MsgService::ProcessAsync` `0x1057069c / 0x1049b66c` gets −1 from every service, `Process` `0x10570744 / 0x1049b714` queues it, `ProcessSync` `0x1057064c / 0x1049b61c` ends in `DefaultProcess`. | First eight logged (`D2 unsupported …`, line unchanged), then dropped. Nothing ends. |
| Licence exchange | Challenge Get, Set, status Get; the status Get always runs; the recorder discards both results (`smf_elevoc_hs_auth2hifi` `0x10550ac8 / 0x1047ba94`, `smf_elevoc_get_auth_state` `0x10550b9c / 0x1047bb68`, callers `0x108ac1d8–e2`, `0x1095bc68`, `0x1095db1a–2a`, `0x1095d972–a2`). 1.0.7.22 also records local event `0x1812` on a nonzero status (`0x10515b38`), nothing on the wire. | The same three operations; neither a missing answer nor a nonzero status ends the start. `D2 licence went on auth= state= status=` when anything was off. Only a dead link or a cancelled trial ends it. |
| Refused Get | The request comes back, 60 bytes, bit 5 clear, the path still at +48. | Read as a refusal before the layout checks; nothing copied. |
| Pool Free | 24 bytes with a zero name (`ShmFifo::Close` `0x10562dfc / 0x1048ddcc` → `0x1056608c / 0x1049105c`). | Zero name (ours had sent `arec2`). |
| FIFO header | A block whose magic differs is initialised (`0x10561fac / 0x1048cf7c`). | The same (ours had initialised only a zero word). A header that still does not fit logs `D2 fifo header magic= total= slots= capacity= data= descriptors=`. |
| A refused frame | The stock reader has none of these checks; they keep our AP inside the block. | The first refusal of a capture logs its descriptor: `D2 frame refused why=size|order|place|map|opus bytes= id= direct= start= offset= previous=`; an occupancy overrun logs `D2 fifo overrun read= write=`. No coded sound in any line: `D2 first frame … hex=` shows the format bytes only. |
| First frame | No fatal limit (media wait `0x10561ea4 / 0x1048ce74`, reader `0x10562e1c / 0x1048ddec`). | 3 s (was 500 ms), `D2 first frame after ms=`. Deviation 8. |
| Trial measure | — | A failed verdict (gaps or rate) fails its rung and the capture goes on through the stop and the second start. |
| A message our checks refuse | The stock trusts lengths and echoes (part 16 §5). | Still refused where the check decides an address or a copy. Each refusal now leaves a line with the header fields only: `D2 refused smf= id= action= flags= len= errno=` (a queued message), `D2 invalid smf= length= size= errno=` (a length that ends the link). The name echoed in a pool answer decides nothing: a different one is logged (`D2 pool reply name differs`) and taken. |

Still unknown until a capture has run on the glasses: the pool's address (outside our windows it is refused at rung 14,
`D3 fifo addr= kind=` says where it is), the real descriptor and frame layout, the status value and what the algorithm
does after a refusal.

### Image 212 on the glasses: the first frames from the HiFi4, at half pace

Image 212 (source `a6e1526`, real glasses, 2026-12-11; the main line's `docs/TRIAL-212-RESULT.md`) ran the whole
exchange above. What the glasses showed:

| Point | On the glasses |
|---|---|
| Licence | Status 0 at both starts (`status_bytes=64 status=00000000`). |
| Pool | Bus `0x1bd73680`, AP `0x3bd73680`, 9216 bytes, in PSRAM; the header as the stock initialises it. |
| Frames | 240 bytes, TOC `0x5b` (SILK wideband, 60 ms, mono, code 3), ids consecutive, no gap. |
| Stop, second start, final stop | All answered; no refusal line, no unknown message, no event. |
| Pace | 35 frames in 4002 ms and 9 in 1003 ms: one 60 ms frame per 111 to 114 ms, 52 to 54 % of real time. The reader never fell behind (`fifo_high=1`). The measure verdict failed for the rate, as designed. |

The cause, as far as reading goes (`stock-audio-study/part17-capture-pace.md`, `part18-recorder-operating-point.md`):
the stock's buffer recorder asks for system level `0x13` before its source Add and gives it back after the stop
(`hal_sysfreq_req(0x1d, 0x13)` at `0x108ab59a–9e / 0x1095b3f4–f8`, release `0x108ab9e6–ea / 0x1095b866–6a`, rollback
`0x108ab5ea–ee / 0x1095b45a–5e`). The HiFi4 decodes the same selector `CMU+0x60` (its getter, DSP `+0xe5bd4`), and so
does the second M55. Our AP never left the level BOOT2 hands over (`0x0b`), so the HiFi4 ran the maker's algorithm and
the encoder on the doubled crystal. Graded LIKELY: the HiFi4's real cycles per second at either level are not
measured. Ruled out by the code and the counters of 212: a wait of the producer on our reader per frame, a sleep
round per packet (IRQ 78 rose by 20 in 12.8 s around the capture), a command missing after the sink Add. Still
possible beside it when this was written: the codec feeding the HiFi4's DMA short (the stock's
`pmu_rs_adc_freq_config` `0x10fdfc / 0x10ff64` at codec start is not in ours). Image 213 and part 19 took that away:
the HiFi4's own descriptor stamps are 105 ms apart (the slow side is its computing, not our reader or the feed), and
that PMU call sets its vote bit `0x80` only for a resampler rate of at least 96,000,000 (`0x10ff76`, threshold
`0x05b8d800`); for this capture it clears the bit and re-applies a rail that PSRAM's vote already holds.

This item was in the deviation table below as "Capture performance vote" with the consequence "less AP timing
margin". That consequence was wrong: another core runs on what the row called an AP matter. Part 18 §6 re-grades
every deviation row whose stated consequence is margin, performance, timing or policy by asking which other core or
peripheral shares the thing left out.

### D2-D: the recorder's operating point, and what a capture logs (image 213)

One theme: the capture runs at the stock's operating point. The frequency service itself (`bsp/sysfreq.c`: votes,
the digital rail, the shared SYSPLL user mask, the mux switch from ITCM) is the main line's; this branch calls it.

| Point | Stock | Ours from D2-D |
|---|---|---|
| Request | `hal_sysfreq_req(0x1d, 0x13)` after the recorder stream is found free and before the input configuration (`0x108ab59a–9e / 0x1095b3f4–f8`). The governor returns 0 whatever happened. | `sysfreq_request(SYSFREQ_USER_RECORDER, SYSFREQ_LEVEL_RECORDER)` first in `source_start`, before the mode Set and the source Add, from thread context outside every lock and guard. `D2 sysfreq request result= level= cmu60=`. A refusal ends the start at rung 11 (deviation 15). |
| Release | After the stop has sent its Removes (`0x108ab9e6–ea / 0x1095b866–6a`); rollback of a failed start (`0x108ab5ea–ee / 0x1095b45a–5e`). | After the Removes are answered and the codec has stopped; after a failed start or stop, when the DSP is released (`audio_dsp_release`). `D2 sysfreq release level= cmu60=` (deviation 16). |
| Second start in one command | Each start asks, each stop releases. | The same. |

What a capture logs from 213 on, all new lines (the earlier ones are unchanged byte for byte):

- `D2 first descriptor bytes= id= stamp= direct= start= offset= previous=` once per start (`D3` on the PCM paths).
- `D2 first frame … hex=` now shows the whole format head of a code-3 Opus packet: TOC, the count byte with its VBR
  and padding flags, and up to four padding length bytes (RFC 6716 §3.2.5). 212 showed the TOC only, which hid the
  count byte. The coded sound stays zero.
- `D2 clock t= cmu60= cmu70= cmua8= cmue4= level=` at the start of every measure window and once a second in it.
- `D2 pace n= ap_ms=min/mean/max stamp=min/mean/max slow=` after each `frames` line: the interval between frames by
  our clock and by the HiFi4's stamps, and how many of ours exceeded 90 ms.
- `D2 rounds irq78= irq7=`: the HiFi4's sleep requests and wakes inside the window.

Trial only: the capture command takes `"sysfreq":0`, which skips the request and the release for that command
(`D2 sysfreq request skipped`); any other value is refused. The main line's trial runs `capture0` (the field) and
then `capture` (no field) in one flash, so the two paces are measured minutes apart on the same glasses, and the
first is in the stream before the clock is ever switched.

On the Mac: the host model implements the four functions (level `0x0b` without a vote), checks that the request
precedes the source Add and that the release follows the last Remove answer and the codec stop, and runs
`sysfreq-refused`, `sysfreq-skip`, `slow-pace` (frames every 112 ms: the verdict fails as on the glasses and the pace
line shows it), `pace-rounds` and `empty-window`; seven mutations are rejected for their own reasons. Nothing of this
has run on the glasses.

From image 214 the level itself is no longer raised by this request: it is held from before the HiFi4's start
(section "Image 214"), and the recorder's request stays as what it is on the stock, a tie.

### Image 213 on the glasses: the clock service read-only, R8's live rail, the stock's live votes

Run on the owner's glasses 2026-12-12 14:46–14:50 China, image `KRIS-NUTTX/213` from `5138590`; the main line's
write-up is `docs/TRIAL-213-RESULT.md`, the stream `firmware-rewrite/tests/glasses/runs/twelfth-213/ladder-lines.txt`.
The image was read-only on purpose (`SYSFREQ_PROFILE_KNOWN 0`): the request reads, logs and refuses.

| What | Line on the glasses | Reading |
|---|---|---|
| Start | `D2 sysfreq init cmu60=0081e702 floor=11 psram=1 norpll=1 profile=0`, `D2 sysfreq clock khz=48015 level=11` | BOOT2's level `0x0b` is the doubled crystal, measured. |
| `capture0` (no request) | `D2 frames ms=4000 frames=35 fps=8.7`, `D2 pace n=35 ap_ms=101/111/126 stamp=60/105/323 slow=35`, `D2 rounds irq78=0 irq7=0`; `D2 clock … cmu60=0001e702 cmu70=00649000 cmua8=00002000 cmue4=00000022 level=11` each second | The pace of 212 again. The stamps are media position, not a HiFi4 clock (corrected 2026-12-12, section "Image 214"): 29 steps of 60 ms and 6 of 322.5 ms, the six that `ts_gaps=6` counts, each one the HiFi4's source dropping half of its input ring. The microphones ran at real time and the HiFi4 processed 2.1 s of 3.7 s. No sleep round was counted inside the two measure windows. |
| First packet | `D2 first frame len=240 hex=5b41b5…` | TOC `0x5b`, code 3, one frame, padding flag, 181 bytes of padding. |
| `capture` (request) | `D2 sysfreq refused why=profile known=0 read=1 pmu=18f0/0650 mode=43/43 live=a299/4c84/4084/5a8e/198e trim=0000/2ca1/24e0/0284/4000`, `… aon4c=00e21daf aon184=0000ffff cmu60=0001e702 cmu70=00649000 cmua8=00002000 cmue4=00000022`, `D2 sysfreq request result=-5 level=11`, rung 11 `readback -5` | Refused as designed; no PMU, PLL or mux store. |

**R8's rail against the stock's.** `live=` is PMU `0x0d, 0x46, 0x74, 0x115, 0x72`. The stock's target comes from its
vote word, read live on firmware 111 (stock 1.0.4.12 AP) as `0x01000810` in four snapshots (temples folded; open and
idle; 2 s into a voice stream; 4 s after it): bit `0x800` is PSRAM's standing vote (`pmu_psram_freq_config` `0x10194854`, 200 MHz at `psram_init`), which
selects the fourth mask `0x002c0fc4` of `pmu_dig_get_target_volt` (`0x1137ac / 0x113a30`; masks in order `0x00010000`,
`0x00108020`, `0x00420000`, `0x002c0fc4`, `0x00805013`), for a type-6 PMU buck `0x75` and VCORE_L `0x89`
(`0x113a50–58 / 0x113cd4–dc`). The trims that enter are read live too: `pmu_dcdc_dig_set_volt` `0x10c754` adds the
bytes at `0x20106d5f` (active) and `0x20106d5a` (sleep), both 0 (the active byte is a copy of the sleep byte:
`pmu_open` `0x101933ee`, both versions); module 10 adds 5; the efficiency byte is 0.

| PMU field | Stock at its row 4 (calculated) | R8 on the glasses (213) |
|---|---|---|
| `0x0d[11:0]` | `0x299` | `0x299` |
| `0x115` | `0x5a8e` | `0x5a8e` |
| `0x72[13:0]` | `0x198e` (low byte under a mask of `0xff`, `0x10193022–50`) | `0x198e` |
| `0x46` | `0x4c75` | `0x4c84` |
| `0x74[7:0]` | `0x75` | `0x84` |
| mode, `0x4a` and `0x15` | mask `0x43` set | `0x43` set |

The buck's `0x84` is BOOT2's. BOOT2 (`nor-ota.bin` of the glasses' NOR backup, "Strix OS 1.0.7" build 22) has its
own copy of the target function at file offset `0x153a4` with the same masks and type-6 rows, and a last step the AP
does not have: on type 6 a buck value of `0x83` or less becomes `0x84` (`0x1566c`, `0x155c8–ca`, `0x155f4`). The AP's
last step for type 6 only forces the LDO to `0x19` (`0x1139d4 / 0x113c58`), so the stock's AP lowers the buck to
`0x75` when it applies its own target. R8 has no store to PMU `0x46` or `0x74` and keeps BOOT2's. By the order of the
table's own rows (`0x5a` with no vote, `0x6e`, `0x75`, `0x83`, `0x91` for the highest demand) `0x84` is the higher
setting. So the rail R8 runs on is the stock's on three fields and above it on the buck, and the stock's request
for `0x13` selects no other row on these glasses: PSRAM holds row 4 at every level (a changed vote word can still
make the stock rewrite module 6's fields with the values they hold; no store was traced). The main line ran the
stock's own step (`pmu_dig_set_volt` `0x10f01c`) on BOOT2's words in Unicorn: it writes `0x46 = 0x4c75` and
`0x74 = 0x4075`, the calculated target. Not measured: the stock's PMU words themselves (they are behind the analog
interface; rayneo-fe adds a read-only PMU read to its next CFW build).

**The stock's live votes** (firmware 111, temples open, lens lit; idle / 2 s into a voice stream / 4 s after it):
recorder user `0x1d` = `00 / 13 / 00`; users `0x34` and `0x39` `0x13` only during the stream; `0x0f, 0x14, 0x1a, 0x2a`
at `0x13` and `0x17` at `0x0f` throughout. `CMU+0x60 = 0x0011fb02`, `+0x70 = 0x00641000`, `+0xa8 = 0x00002000`,
`+0xe4 = 0x22`, `AON+0x4c = 0x00e21daf`, `AON+0x184 = 0x0000ffff` in all three. The system bits of `+0x60` read
`0x1b00` there and will read `0x1f00` after our raise from `0x700`: `hal_cmu_sys_set_freq` `0x104120 / 0x104228`
stores `+0x60 = 0x20, 0x1000, 0x1b00` and `+0x64 = 0x02000020` for `0x10–0x13` and never touches bit 10. Which
earlier store cleared it on the stock is not established (Part 20 names the low-power entry as one candidate). `+0x70[17:15]` is the GPU clock field
(`hal_cmu_gpu_set_mhz` `0x1053c4`): 0 on the stock, BOOT2's 1 under R8; not on this path.

**What 214 does with it** (the main line's module, `fd27081`, `4260617`, `18def43`): the profile is BOOT2's rail
exactly as read above, `0x72` with its whole field; with it the raise is the SYSPLL system user and the mux, and the
module has no PMU store at all; the NAND clock field of `CMU+0x60` is compared before and after the same transition,
not with the start-up copy (`df19f18`), because `storage.c` clears it when the update receiver starts, after the
audio start; the clock line carries `fast=`, the 6 MHz counter over the same 32 slow ticks (11,719 expected at both
levels), because every delay of ours and the NuttX tick count rest on that counter keeping its rate. When the raise
happens is this branch's part: the next section.

### Image 214: the level is raised before the HiFi4 starts and held until it has stopped

**The second look.** At the owner's request the half-pace problem and the plan for 214 were read a second time,
independently, by codex gpt-6.3-astra (`stock-audio-study/part20-second-look-capture-pace.md`; the note at its top
lists what was re-checked in the bytes afterwards and what was not). Three results carry this section.

1. *What 213 measured.* The descriptor stamp is the media time of the frame (the time of the source's last DMA
   position minus what is queued ahead of the reader), not a reading of the HiFi4's clock. The source `mic1` is
   2400 bytes x 35 blocks at 160,000 bytes a second in both stream tables: a ring of 525 ms. When the reader has
   fallen a ring behind, the source logs `data lost(%u), %s` and seeks forward by half the ring (HiFi4 image
   `+0xbe71` loads the ring size, `+0xbe73` halves it, string at `+0xfb394`): 262.5 ms of sound are dropped and the
   next stamp is 322.5 ms after the last. 213's numbers are exactly that: 29 x 60 + 6 x 322.5 = 3675 (mean 105,
   `ts_gaps=6`) in the first window, 7 x 60 + 322.5 = 742.5 (mean 92, `ts_gaps=1`) in the second. So the input side
   ran at real time and the HiFi4 could not process it at level `0x0b`.
2. *The stock's recorder request is a tie.* `hal_sysfreq_req` compares the request with the level in force and on
   equality stores the vote and the owner and returns (`0x1147bc / 0x114a40` to `0x11481c / 0x114aa0`: statistics,
   unlock, return 0; no PMU or mux call). On the live stock users `0x0f`, `0x14`, `0x1a` and `0x2a` stand at `0x13`
   in every sample. The HiFi4 on the stock therefore runs at `0x13` from its first instruction and never sees the
   selector move at a recording. A raise under a running HiFi4, which D2-D asked for and 213 refused, is a
   transition the stock does not make. From the reading only: the HiFi4 measures its own frequency once at start
   (`calc_cpu_freq`, `+0x13dc20`) and keeps it.
3. *No message about the clock passes between the cores.* The AP's `rpmsg-sysfreq-ept` server (`0x10473cfe`,
   `sysfreq_cb` `0x10473db0`) has no client in the HiFi4 image; on the glasses the HiFi4 announced only
   `smf_m55c0_hifi4`; the AP's stream table has `"sysfreq": 0` in both versions.

**What the image does** (D2-E, `bsp/dsp.c`, `bsp/audio_dsp.c`):

| Point | Ours in 214 | Line |
|---|---|---|
| Before a start | `sysfreq_request(SYSFREQ_USER_DSP, 0x13)` as the first action of every start (boot ladder, on-demand start, trial ladder): before `begin()`, the image copy and anything of the HiFi4. In trial builds 300 ms pass between the request line and the request, so the line is out over the link before the switch. | `D2 sysfreq hold request user=62 level=19`, the module's `D2 sysfreq mux …` and `D2 sysfreq clock khz= fast= level=19`, `D2 sysfreq hold result=0 level=19 cmu60=` |
| The image at the high level | The copy or the reuse check of the 2 MB image and its CRC through the uncached alias run after the raise. A PSRAM that misreads at `0x13` ends the start with the HiFi4 still in reset. | `D1 copy …`, `D3 image=…` as before |
| A refused hold | The start ends before rung 1 (boot ladder: `D1 rung=00`; trial: `ladder done … rungs=0`; service: Alone). `begin()` has not run. | `D2 sysfreq refused why=…`, `D2 sysfreq hold result=-5 level=11 cmu60=` |
| The recorder's request | Made only under the hold, where it is a tie as on the stock; without the hold it is skipped. | `D2 sysfreq request result=0 level=19 cmu60=` or `D2 sysfreq request skipped` |
| After a stop | Released only when stop part 6 has read back good; the module lowers to `0x0b` when it was the last vote. | `D2 sysfreq hold release result=0 level=11 cmu60=` |
| A stop that faults, a lowering that fails | The hold stays (the HiFi4 may still run; the level is never lowered under it). A ladder that fails before the power-up releases at once; one that fails after it keeps the hold for the stop that follows. | `D2 sysfreq hold kept fault=…`, `D2 sysfreq hold release result=-5 …` |
| Every interval of a measure window | The interval of each frame by our clock and by its stamp, 16 a line, up to 64 (times only, no sound). The skips can be counted and the input rate computed without reading the HiFi4's DMA registers, which the second look asked for and which the M55 will not read. | `D2 steps ap=101,112,…`, `D2 steps stamp=60,60,323,…`, `D2 steps more=` |

**The trial** (the main line's `trial.py`): `ladder` and `capture0` with `"sysfreq":0` (no hold, no request: 213's
pace again, the low arm, in the stream before any switch), `stop`, then `ladder` without the field (the raise with
the HiFi4 in reset, then the whole start at `0x13`), `capture`, `wfi`, `stop` (the release after part 6), and the
rest as in 213. Expected in the high arm: 66 or 67 frames in 4 s (`fps` 15 to 18), every stamp step 60, `ts_gaps=0`.
`D2 rounds irq78` may be above 0 there: at `0x13` the HiFi4 has idle time between frames and may ask to sleep, which
image 210's exchange serves. If the pace is right, the clock was the cause; whether the processor or the memory
behind it was the slow part stays open (Part 20 §3).

**For the first time on the glasses in 214** (all of it ran on 2026-12-12, next section)**:** the mux stores (from ITCM, interrupts masked) and both PLL user
transitions; the read of the four SYSPLL words before the raise (`io_syspll_read`, the page path `bt.c` uses at every
boot; with a live link it is new for R8, and it is the stock's own kind of access: the stock AP writes these
registers, chip 2 page 3 `0x6e`, `0x6f`, `0x70` and `0x6d`, at run time at every codec and I2S stream set-up
(1.0.7.22: `0x1019099c`, reached from `0x104db9a4` with its seven callers in `hal_codec_adc1/adc2` set-up and
`hal_i2s_setup_stream`) through its bus function, which for chip 2 takes the `AON+0x108` lock, then MEMSC 2,
selects the page, and restores page 0 before giving both back (`0x106e98`; 1.0.4.12 `0x106c1c`), the order ours
follows. That the radio core takes the same lock is inferred from the lock's existence, not read in its code); the HiFi4's whole start, the link, the lens and the rest of R8 at `0x13` for about 100 s (the main line
audited every wait that is paced by a loop count; this branch's `dsp.c`, `dsp_link.c`, `audio_dsp.c` and `smf.c`
wait on the two counters, and `power_up`, `stop_reset` and `stop_island` are the stock's stores with no waits
between them, which the stock runs at `0x13`); the lowering after a stop.

**Not yet compared with the stock:** the PSRAM controller's and PHY's words and NOR0's timing words at `0x13`. The
clock words that feed them equal the live stock's (`AON+0x4c`, `AON+0x184`, `CMU+0xe4`, `CMU+0xa8`), and the PSRAM
clock does not move with the system selector. From 214 `analog.c` logs these words once at boot; rayneo-fe reads
the same list on firmware 111 in its next build. 213's analog result `-3` was the PHY's DLL word `0x5051` reading
`0x20` with the lock bit clear; what it reads on the running stock is not known. On the glasses BOOT2's words are the stock
table's 200 MHz set (next section).

**On the Mac:** the host model can refuse a raise and fail a lowering; `run.py` has five clock cases (the request
precedes the first store of each of the three starts; a refusal leaves the HiFi4 untouched; no hold means no
recorder request; one release after part 6 and none after a faulted stop; a failed lowering keeps the hold), the
steps lines with their split, clip and `more`, and the ladder's field (0, absent, 1, a string). The Renode test
demands the raise before every start and accepts a refusal only in its own mode (`emulator.py --clock-refused`, one
rail word handed over wrong). The main line gave the platform what the switch needs on 2026-12-12 (`709c74d`: `CMU+0x60`
as a set and clear pair, pages on the analog model, BOOT2's hand-over as 213 read it), and with it the image raises in
Renode: `D2 sysfreq mux cmu60=0001e702->0001ff02 …`, `D2 sysfreq clock … level=19`, `D2 sysfreq hold result=0 level=19
cmu60=0001ff02` before each of the two starts (boot ladder and the hook's cold start), the whole start after it, the
recorder's request as a tie, and `level=11` again after each stop. Renode has no clock speeds: this proves the order
and the stores, not the pace. In the linked image `mux_switch` (ITCM `0x10229c`) calls only `clock_fault` and through
it `boot_reset_chip_itcm`, both in ITCM, and reads its constants from its own pool and its state from RAM: nothing of
the switch is fetched from flash.

### Image 214 on the glasses: real-time capture, the level was the cause

Run on the owner's glasses on 2026-12-12 (flash 17:32 China, `KRIS-NUTTX/214` from `6679e7d`, battery 100 %; lines
relayed by the main line from the trial's stream as they came). Both arms are in one flash.

| | Low arm (`"sysfreq":0`, level `0x0b`) | High arm (the hold, level `0x13`) |
|---|---|---|
| Before the start | `D2 sysfreq hold skipped` | `D2 sysfreq hold request user=62 level=19`, `D2 sysfreq mux cmu60=0001e702->0001ff02 cmu70=00649000->00649000 aon4c=00e21daf->00e21daf`, `D2 sysfreq clock khz=196604 fast=11718 level=19`, `D2 sysfreq hold result=0 level=19 cmu60=0001ff02` |
| The start | rungs 1 to 10 ok | rung 1 ok (613 ms), rung 2 ok (image crc `6cfdcdbf`, 3125 ms), the copy and rungs to 10 ok, all at `0x13` |
| The recorder's request | `D2 sysfreq request skipped` | `D2 sysfreq request result=0 level=19 cmu60=0001ff02`, the tie |
| First window | `frames=35 fps=8.7 gaps=0 ts_gaps=6`, `ap_ms=101/111/127 stamp=60/105/323`, rung 16 readback -5 | `D2 frames ms=4002 frames=66 fps=16.4 bytes=15840 gaps=0 ts_gaps=0 fifo_high=1`, `D2 pace n=66 ap_ms=56/59/61 stamp=60/60/60 slow=0`, rung 16 ok for the first time |
| Steps lines | ap 101 to 127; stamp 60 with 322 or 323 about every fifth | ap 56 to 62; every stamp 60 over 64 values and `more=2` |
| Second start | 9 frames in 1002 ms, stamp 60/89/322, `ts_gaps=1`, rung 19 -5 | ap 59 to 62, every stamp 60, rung 18 ok |
| First frame after the Add | 114 ms and 109 ms | 73 ms and 66 ms |
| `D2 rounds` | `irq78=0 irq7=0` | `irq78=0 irq7=0` |

After the capture: the recorder's release reads `D2 sysfreq release level=19` (the hold keeps the level, deviation
16); the M55's WFI at `0x13` with the HiFi4 up passes (15,118 ms, 160 sleeps); stop parts 1 to 6 ok, then
`D2 sysfreq mux cmu60=0001ff02->0001e702 …`, `D2 sysfreq clock khz=48008 fast=11721 level=11`,
`D2 sysfreq hold release result=0 level=11 cmu60=0001e702`. No freeze, no reset, the link stayed up through both
switches. Licence status 0 in both arms.

**What it settles.**

- The level is the cause of the half pace: same flash, same image, same start, and only the level differs between
  35 frames with six half-ring skips and 66 frames with none. The stamps and the steps lines agree with the second
  look's account (Part 20): at `0x0b` the HiFi4 processes about 2.1 s of every 3.7 s and drops the rest in blocks of
  262.5 ms; at `0x13` nothing is dropped.
- The switch, on the glasses: 196.6 MHz (786.432 MHz / 4) after the mux stores from ITCM; the 6 MHz counter keeps its
  rate (`fast=` 11722 at the floor, 11718 at `0x13`, 11721 after the lowering), so our delays and the NuttX tick did
  not move; `io_syspll_read` with a live link returned the hand-over words; the lowering after a verified stop works.
- PSRAM at `0x13`: the 2 MB image was copied and its CRC read back through the uncached alias at `0x13`, the HiFi4
  ran from it, and a second start reused it. The boot lines added in this image show why: BOOT2 leaves the PSRAM
  controller on the stock table's 200 MHz timing set (`mc50-6c = 0c/00/06/06/06/06/06/14`,
  `mc70-8c = 320/190/0c/0c/7530/0c/9c40/00`, `mc224 = 1009030a`; PHY `5051 = 0x20`, `5052 = 0x5ab2`). The same words
  on the running stock are still to be read by rayneo-fe; the DLL lock bit reads clear here as in 213 and the memory
  works with it.
- The HiFi4 did not ask to sleep in the high arm either (`irq78=0`), within the windows the measure counts.
- Rung 3's copy checksum differs from 213's (`7d4fdb50`, `061eed82`) and that is expected at every flash: the line is
  a CRC over NOR `0x30e10000` to `0x31000000`, which holds misc and bootinfo behind the audio file, and every flash
  rewrites bootinfo (211 `2c4efd63`, 212 `b3ddb853`). The file's own CRC is `6cfdcdbf` in all four.

**What it does not settle.** What the frames hold: the measure counts frames and times and reads no sound (D3 and
D4 are the stages for that). The level R8 idles at and the rail (deviations 18 and 19) are as before. Whether the
processor or the memory behind it was the slow part at `0x0b` stays open and no longer matters for the design: the
stock never runs the HiFi4 below `0x13`.

### Image 215: the HiFi4's sound served to the phone (trial step `serve`)

214 showed the frames at real time and judged nothing of what they hold. D2's last check is that the sound is
listened to. The trial build had no way for that: in it every phone open goes to Alone. The new step `serve` keeps
the capture graph up for a window and hands its packets to the phone's ordinary microphone stream, so that the owner
can record in the app and play it back. One channel (`0x1d`, mode 4, as the capture step) in this image; the step
already takes two channels for the image after it.

**The command.** `{"d3":"serve","seconds":N,"request":R}`, optionally `"ch":1|2` and, with two channels,
`"pickup":"ahead"|"around"`. It is parsed as the other steps are (the first `"d3"` names the step, unknown keys are
ignored). Refused as the capture step refuses a bad `seconds`: `seconds` absent or outside 1 to 120, `ch` not 1 or
2, a `pickup` with one channel. Refused with `D3 serve refused why=hold` when the level hold is not in force (the
low arm): the step runs only at `0x13`.

**The window.** The start is the capture step's (rungs 11 to 15, cancellable by a waiting phone open as there).
Then `D3 serve window open ms=…` and for N seconds every packet read from the FIFO goes into a queue of 8 packets
(480 ms) when a phone stream is attached, and is counted as `drained` when none is. The trial's `part` shows where
the step is: 1 window open and nobody attached, 2 a phone attached, 3 closing. The window ends by time (`why=time`),
by a phone open the window cannot serve (`why=channels` until image 216; from 217 such an open switches the graph,
see "Image 217"; `why=phone` when an open was waiting before the window opened) or by a fault (`why=fault`: the link, the HiFi4 stopping the codec, a bad descriptor). Then the graph is
removed as in the capture step (rung 17, rung 20) and the step ends.

**The phone's side.** An open with the window's channel count while the window is open attaches to it
(`D3 serve attach n=… ms=…`): nothing is started and the codec is not touched, the stream thread only takes packets
from the queue under `dsp_lock`. A close detaches (`D3 serve detach n=… packets=… ms=…`); so does a lost link,
through the stream's reset. On a stream that is already open, a second open or a change of the channel count is
answered by `audio_stream.c` and never reaches this code: the window goes on. A pickup change while attached is
ignored (`D3 serve pickup ignored`, once). A first open with another channel count ends the window and is served by
Alone after the removal (215 and 216; in 216 this ended the window on the app's first open, and 217 changes it). While the lens's own consumer of the microphone (`rayneo_audio_local`) holds the stream,
an open does not attach and no packet of the HiFi4 goes to it. A stream that is still attached when the window ends
is taken over by Alone once the graph is removed and the codec released: `D3 serve takeover alone ms=… result=…`;
the stream thread then goes on with Alone's encoder (`listen_dsp`, `-ENOTSUP`). Any other failed read closes the
stream and the phone is told (`CLOSED`).

**Lines.** New, all `D3 serve …` (they are forwarded to whoever is registered at that moment, the step's own
requester or not, and counted `unsent` otherwise): `begin seconds= ch= pickup=`, `window open ms=`,
`attach n= ms=`, `detach n= packets= ms=`, `pickup ignored`, `wait n= ms=`, `end why= ms=`,
`takeover alone ms= result=`, `reader gave up ms=`, `refused why=hold`, and the result
`D3 serve frames= handed= drained= overrun= bytes= gaps= ts_gaps= opens= fifo_high=` followed by the capture step's
`D3 pace`, `D3 steps` and `D2 rounds` lines. Two more for the guards below: `D3 alone refused why=unverified ms=`,
`D3 alone refused why=busy ms=`. No line and no report field carries a byte of sound.

**The report.** The link drops and another client connects during the step, so its result is kept until the next
serve and is part of the microphone report in trial builds:
`"serve":{"n","why","error","open_ms","attach_ms","end_ms","window_ms","frames","handed","drained","overrun",
"bytes","gaps","ts_gaps","opens","takeover","ap":[min,mean,max],"stamp":[min,mean,max],"slow","waits"}`. `n` counts
serve steps since boot and `why` is `"none"` before the first and `"open"` while the window is open, with live
counters; times are on the boot clock; `takeover` is 1 when none was needed, 0 when Alone took the stream over, a
negative errno when it could not.

**The link watch.** `dsp_trial_serving()` is true from the window's opening until the graph is removed, and never
longer than the window's seconds plus 10 s after its opening, so that a stuck step cannot keep the main line's 90 s
watch quiet for ever. It takes `dsp_lock` for a compare and nothing else.

**What the independent review changed** (codex 6.3 astra read the two coding passes; findings checked in the code
before they were fixed):

1. *One latch for an unverified removal.* A Remove that fails forces the local codec release and cannot tell
   whether the HiFi4 still owns its source. From this image `stop_capture` sets a latch on any failed removal, for
   the capture step and for serve alike, and every way into Alone refuses with `-EIO` and
   `D3 alone refused why=unverified ms=…` until the `stop` step has verified the HiFi4's stop. Up to 214 a phone
   open after a failed capture removal started Alone. The latch replaces the capture step's older rule that any
   failed capture needs a stop before the next one: a capture that failed for another reason and removed its graph
   no longer blocks a later capture or serve (214 showed a second graph in the same HiFi4 run, rung 18).
2. *No unbounded wait on the stream thread.* A phone open that has to wait for the trial worker (a capture or a
   serve that is being removed) waits at most 7 s for the step to end and the service lock together: two removal
   passes of three 1 s waits each, 500 ms of FIFO set-up, 500 ms of margin. After that the open is refused
   (`D3 alone refused why=busy ms=…`, `-EBUSY`) and nothing is started. The wait for the announcing line is at most
   1 s. An attached reader gives up at the watch's own bound (`D3 serve reader gave up ms=…`, `-EIO`, no Alone).
   The takeover and the close use a try-lock and never sleep on the worker.
3. *The end reason.* `phone` and `channels` only when a phone open was really waiting; a refused Add
   (`-ECANCELED` from `smf.c`) is `fault` with its errno.
4. *A pause is not an end.* The capture step ends on 500 ms without a frame (deviation 8). The serve window does
   not: the stock logs the 500 ms media wait and keeps reading, and the glasses have shown no capture longer than
   5 s. Each 500 ms without a frame is counted (`"waits"`, `D3 serve wait n=… ms=…` for the first 8) and the window
   goes on to its time end. `why` then stays `time`; the step's error is `-EIO` when the whole window had no frame
   or a sequence gap was counted.

**First time on the glasses with 215.**

1. A HiFi4 capture of 120 s (5 s so far): the FIFO over two minutes, the HiFi4's own sleep requests in a long
   capture, messages we do not handle (dropped and logged as the stock's `DefaultProcess` drops them), the ICS
   timestamp that is published once and not resynchronised (table B, ICS static fields and RTC).
2. Two threads on the capture's data: the trial worker fills the queue, the phone's stream thread empties it.
3. The link dropped and remade inside a step, with lines unsent while nobody is registered.
4. The stock encoder's packets in the phone app (TOC `0x5b`, 240 bytes, as firmware 111 sends them).
5. Alone at level `0x13` with the HiFi4 up and idle, for the seconds between the window's end and the script's
   reconnect. In 211 and 214 the phone-style open came after the verified stop.
6. `dsp_trial_serving()` called from the main line's link watch.

**What was shown on the Mac.** The host model's 28 serve cases (attach, detach, reopen, relink, mismatch, early
open, overrun, five hang cases with their bounds, failed removal, refusal, pause, silence, an empty window, the
report's maximum length of 1,395 bytes in its 1,536-byte buffer), each with its complete trace checked line by
line, under the address and undefined-behaviour sanitisers; four mutations of the code (Alone before the release, a
packet handed twice, a missed deadline, an unexpected line) each fail a case. The default, `--dsp` and
`--dsp --bth` images are byte for byte as before; the trial image grows by 4,240 bytes. Renode boots the trial image
idle and runs the injected ladder to the missing audio file with the level raised and lowered around it. Nothing of
the step has run on the glasses, and Renode has no phone and no HiFi4 program.

### Image 215 on the glasses: two minutes of the HiFi4's sound on the phone, heard clear

Run on the owner's glasses on 2026-12-12 (21:09 to 21:17 China, `KRIS-NUTTX/215` built by the main line from
`084f48e` with `--lens-revision 105`; its `--release` variant with this branch's arguments is byte for byte this
branch's `6498afaf…592e`; `trial.py` from `537ebe6`; lines and the report relayed by the main line). 111 came back
by itself at the end of the trial.

| Step | What the glasses gave |
|---|---|
| Low arm (`"sysfreq":0`) | 33 frames in 4003 ms, stamp 60/115/323, `ts_gaps=7`; 8 frames in 1004 ms; readback -5. As 213 and 214. |
| Raise before the second ladder | `clock khz=196616 fast=11720 level=19`, `hold result=0`; copy checksum `15fa2039` (differs at every flash, as explained under 214). |
| Capture under the hold | 66 frames in 4002 ms, stamp 60/60/60, slow 0, rung 16 ok; 16 frames in 1003 ms, stamp 59/60/61. As 214. |
| Serve, the start | `D3 serve begin seconds=120 ch=1 pickup=ahead`, the recorder's tie, rungs 11 to 15 ok, licence 0, first frame after 59 ms, `D3 serve window open ms=149569` (21:12:25.5 China). |
| Serve, the report | `"serve":{"n":1,"why":"time","error":0,"open_ms":149569,"attach_ms":151005,"end_ms":269571,"window_ms":120002,"frames":2000,"handed":1977,"drained":23,"overrun":0,"bytes":480000,"gaps":0,"ts_gaps":0,"opens":1,"takeover":0,"ap":[48,60,70],"stamp":[59,60,61],"slow":0,"waits":0}` |
| WFI with the HiFi4 up | ok, 15,119 ms. |
| Second stop | parts 1 to 6 ok (13,851 ms), then `mux cmu60=0001ff02->0001e702`, `clock khz=47994 fast=11717 level=11`, `hold release result=0 level=11`. As 214. |
| Afterwards | battery 85 %, link 40/40, the quiet step 98 messages and none lost on Alone, `banks24` ok. |
| The owner | one press for clear; in their words 「我按了一下了，能听清楚」. |

**What it settles.**

- *A long capture holds real time.* 2000 frames in 120,002 ms, every stamp 59 to 61 ms, no pause of 500 ms
  (`waits` 0), no sequence gap, no stamp jump. The first HiFi4 capture longer than 5 s behaves as the 4 s ones.
- *Two threads on the packets.* 1977 packets handed and 23 drained make the 2000 read; the 23 are the 1436 ms
  before the app's open. `overrun` 0: the stream thread never fell 480 ms behind the worker.
- *The link remade inside the step.* The script let the link go at the window's opening, the app connected and its
  one plain open attached 1.4 s later (`opens` 1), and the script came back after the window and read the kept
  report. The main line's 90 s watch did not end the trial during the 120 s.
- *The stock encoder's packets on the phone.* The app decoded them and the owner heard speech: 2028 packets of
  240 bytes received, none undecodable (1977 from the window and 51 from Alone in the three seconds after it), six
  sentences transcribed, one speaker (rayneo-fe's numbers from the phone; `docs/TRIAL-215-RESULT.md` on the main
  line, `86c51e3`).
- *What the owner heard was the HiFi4's sound.* The app's own times put the recording at 21:13:08.0 to 21:13:42.2
  China, inside the span between the attach (21:12:27.0) and the window's end (21:14:25.5). With that D2's last
  check, the sound is listened to, is passed for one channel.
- *Alone after the HiFi4's graph.* `takeover` 0: after the verified removal Alone took the still-open stream over,
  at level `0x13` with the HiFi4 up and idle, until the script's reconnect dropped the app's link. The WFI step,
  the stop and the lowering after it ran as in 214.

**What it does not settle.**

- How good the sound is beyond one listener's ear: no levels in this image, one channel (mode 4) only, no
  comparison with firmware 111's sound, nothing on the algorithm's effect. D3 (two channels, levels) is the stage
  for that.
- Loss on the link by sequence numbers. The open was the plain one-channel `{"rc":1}`, and `audio_message`
  writes the sequence (field 5) only for a tagged stream (flags or two channels), so these packets had none. The
  count above is the evidence for 215; a two-channel stream carries the field.

**A fault it showed, ours.** The lines logged while the script was away (n = 529 to 547: the attach at
`ms=151005`, the end, the result, `takeover alone ms=269593 result=0`, `serve done` after 120,211 ms) are in the RAM
log, and one of them is broken: the stream thread's takeover line stands in the middle of one of the worker's
`D3 steps ap=…` lines. `dsp_log` hands whole lines to the trial stream under the lock, but writes the board log
through `boot_write`, which appends character by character, so a thread of higher priority can cut into a line.
No memory is at risk; a line reader can misread the log. From the next image `dsp_log` serialises its board-log
write in trial builds. Before 215 I had judged the logging safe for two threads from `dsp_log` alone, without
reading `boot_write`'s body.
- `pickup=ahead` in the begin line with one channel is the default label of an unused argument (the graph is the
  capture step's, mode 4). The next image prints it for two channels only.

**The verification behind the image.** `v27` on `dd56ace` (this branch with the main line's link watch): 17
builds, pairs identical, the default, `--dsp` and `--dsp --bth` images byte for byte as `v26`
(`7b39ebf9…`, `a3d8c9d5…`, `7752312e…`), the trial image 2,690,328 bytes (`93282da0…`). Every suite ended with 0
(both host suites, the image checks of three images, the BTH host cases, display, audio host, the four scripted
phone suites, the licence in Unicorn and in Renode, six Renode modes of the DSP path, sysfreq, power, five Renode
modes of the BTH path) except the image check of the trial image, which still expected the phone stream's two
entries only in the service build; `084f48e` corrects that expectation (tests only) and all four image checks
pass. Release images of `084f48e`: trial at lens revision 105 `6498afaf…592e`, at 107 `661d2ea1…b223`, `--dsp`
`97fb55ce…c4b7`, `--dsp --bth` `42f5572a…a201`.

### Image 216: two channels through the serve step

215 passed D2's last check for one channel. 216 runs the same step with the two-channel stream, as the app at
lens revision 107 opens it: `{"d3":"serve","seconds":120,"ch":2,"pickup":"around"}` (the app's open is
`{"rc":1,"ch":2,"pickup":"around","fast":0,"lag":500,"rate":2}`; facts from rayneo-fe). The graph is source `0x1c`
and the recorder with the stock's stereo preset; by the readings a FIFO frame is 248 bytes, an 8-byte prefix and
one 240-byte 20 ms Opus packet with the stereo bit. The stream answers the app's open with result 0 and rate 0
(20 ms), whatever rate was asked (`open_stream`; from image 217 a trial build gives the rate asked: "The rate"
under "Image 217").

The mode reaches the HiFi4 twice, as in the stock: `source_start` stores 3 in the shared mode byte, whose address
the Add's options carry (`upalgop=[opOther0=#…]`), and sends the Mode Set (`0x094` on `0x1c`, selector 1, the
words `MODE` and 3, 44 bytes) before the Add. The stock's setter (`0x10555d44` in 1.0.7.22, checked by me: it
returns on an unchanged value with "mode is same", else stores the byte and for 2 or 3 sends the Set when
`smf_stream_check(0x1c)` passes, which tests the number's range and not whether `mic0` runs) does the same on a
change of mode, so the Set of a first recording precedes its Add there too. What the HiFi4 answers to a Set for
a stream that is not there yet is not known from the glasses; the AP takes either answer and logs it
(`D2 set reply id=1c selector=01 flags=… len=44`; not printed in 216, whose four reply lines of the boot were
used up before the serve step: see "Image 216 on the glasses"). A two-channel stream is tagged, so
its type-59 messages carry the sequence (field 5) and the mode (field 6) and the phone can count what the link
lost. The owner speaks for about ten seconds, then another voice speaks for about ten seconds; the app's own
levels per channel (`db0`, `db1`) over the two parts say which slot is the wearer.

What changes in the firmware, trial half only:

- *The queue* between the worker and the stream thread holds 480 ms of sound for either kind: 24 packets of
  20 ms with two channels, 8 packets of 60 ms with one, as in 215.
- *Content checks do not end a two-channel serve window.* The byte stream of the stereo preset (an 8-byte head,
  a 240-byte packet, and so on) is what the stock AP's recorder thread reads on the real glasses in the firmware
  in service (it reads 248 bytes and drops 8; lens-native `firmware/docs/MIC-MODES.md`, and the owner's
  two-channel recordings since firmware 107). What our own reader has not met is how the HiFi4 cuts that stream
  into FIFO descriptors. So inside a two-channel serve window (`serve_tolerant`: from the graph's start to the
  last poll, read from the window's own state, no flag to forget) a frame of another size, or one whose Opus
  header does not fit (stereo bit, 20 ms), is consumed and counted (`"odd"`), not handed on, and the first 8 are
  logged as `D3 serve odd n=… why=size bytes=… id=…` or `D3 serve odd n=… why=opus toc=… id=…`. A frame of the
  wrong size is not read at all. Only a frame inside the FIFO is passed over: the `order` and `place` checks
  stay fatal, and an odd frame that points outside the FIFO (a direct descriptor, whose offset no check covers
  and whose end would become the shared read position) is refused by its size as before. One channel, the
  capture step and the service build keep deviation 12 as it is.
- *The first-frame line* (`D3 first frame len=248 hex=…`: the head's 8 bytes and the packet's format bytes, the
  coded sound as zeros) is owed until a frame is accepted, so odd frames at the start do not lose it.
- *The serve loop rests* 5 ms after 16 frames without an empty poll, so that a writer which never leaves the FIFO
  empty cannot keep the threads below the worker from running for the whole window.
- *What the link did not take.* `"refused"` in the report counts, from our end, the window's packets that
  `rayneo_link_send_sound` pushed out of its queue or failed to send; a send that ends just after the window has
  closed is not counted, so the number can be short by the last packets. The link's own `soundDropped`, which
  the main line's script reads before and after the window, is the whole count. Nothing on R8's link has carried
  50 sound packets a second so far (Alone sends about 17 to 19 messages a second), and in the window the phone
  app's own connection carries them.
- *The report* ends with `"ch"`, `"odd"`, `"refused"`. The begin line prints `pickup=-` with one channel.
- *One line at a time in the board log.* `dsp_log` and the two other writers in `dsp.c` hold the scheduler
  (`sched_lock`) around `boot_write`: no other thread runs until the line is out, about 2.4 ms for the longest
  line at 921600 baud. 215's broken line was two threads in `boot_write`. A mutex was the first version; this
  NuttX configuration has no priority inheritance, so the stream thread (110) could have waited on the worker
  (95) for as long as threads between them kept running. Interrupts are served as before, and lines of other
  modules that call `boot_write` themselves are outside it.

Not in 216: a pickup change on the running graph (Mode Set `0x094`; a change from the app is still ignored with
its line), PCM and levels of our own, mode 2. The app falls back to one channel for five minutes when no
two-channel packet comes within 2 s of its open, when more than 5 % of the due frames are missing over 30 s, or
when the stream is more than 3 s behind for 10 s: the first is met by the attach when frames are accepted (the
next packet follows within 20 ms), the second is what the link decides. If every frame were odd the phone would
get no sound: an app that then closes and opens one channel ends the window with `why=channels` and Alone
serves it; an app that stays is served nothing until `why=time` with error -5. Either way the first eight
`D3 serve odd` lines say what the frames were.

**First time on the glasses with 216.**

1. The Mode Set before the Add and its answer; the Add of `0x1c` and its licence exchange on the real HiFi4;
   the stereo recorder preset, its frame layout and its pace at level `0x13` (6000 frames in 120 s are due).
   Whether mode 3 is in force is not read back (the stock does not either); the levels of the two parts are the
   evidence.
2. 50 packets of about 250 bytes a second through R8's link, on a connection the phone app made.
3. Alone taking a still-open two-channel stream over at the window's end (Alone's two channels have run in every
   trial's quiet step, but not as a takeover).
4. The scheduler held for each board-log line of `dsp.c`.

**How the code came to be.** The changes were written by codex gpt-6.3-astra; its run was ended by its provider's
content filter after the firmware part and most of the tests. It was not retried. By hand after that: the
board-log serialisation, and the first-frame line put back to its head and format bytes for an accepted frame
(the run had blanked it to the TOC alone).

**What the independent review changed** (a second codex gpt-6.3-astra run, reading only; its nine points checked
against the code before acting on them):

1. An odd frame outside the FIFO was passed over and its unchecked end published as the read position: now
   refused by its size (case `serve-bad-direct`, and a broken build that passes it over fails).
2. The board-log mutex could hold the stream thread up behind lower threads (no priority inheritance): replaced
   by holding the scheduler for one line; the host suite now compiles the device's own `log_write` and a build
   that leaves the scheduler held fails.
3. `toc=` of an odd frame and the first-frame head rest on the head being 8 bytes: left as they are, on the
   evidence above that the real glasses' stream has that head; the byte printed for an odd frame is the one
   that failed the header test, which is the point of printing it.
4. A writer that floods descriptors could starve lower threads: the loop rests (above). No test drives it.
5. An all-odd window on the real phone: described above.
6. `refused` can miss the last sends: described above; `soundDropped` is the whole count.
7. Odd frames at the start lost the first-frame line: now owed until an accepted frame (case `serve-odd-size`).
8. One channel had changed beyond its begin line (queue of 24, tolerance): the queue is 8 again with one
   channel (case `serve-overrun-mono`: 8 of 16 lost) and tolerance is for two channels only. No case feeds a
   malformed one-channel frame into a serve window.
9. Test blind spots: the tolerance is no longer a flag that a path could leave set; the first-frame pattern
   now names the head bytes and the TOC.

**The verification behind 216.** `v28` on `a92b639` (this branch with the main line's `trial.py` for 216 and its
test stub for the phone app's build 19), tree clean before and after: 17 builds, the pairs identical; default,
`--dsp` and `--dsp --bth` build to the bytes they had before 216 (`7b39ebf9…`, `a3d8c9d5…`, `7752312e…`); the
trial image from the tree is 2,690,912 bytes (`47447e54…`, 584 bytes more than 215's). Release images of
`a92b639`: trial at lens revision 107 `24737a06350d1298b75e91dedfe87c080b224e62e1c67a5cbf33fb03b5a7b7fa`
(2,690,984 bytes, the variant for 216), trial at 105 `5f4e547c…`, `--dsp` `6d435411…`, `--dsp --bth`
`4f224e0d…`. Every suite passed: the host model (18,097 checks; the trial half with 39 serve cases, eleven
two-channel stream cases again under ASan and UBSan, 147 trace mutations and the broken builds that must fail),
the four image tests, the BTH host suite, display, the audio host test with the phone app's own decoder, the
scripted phone cases, the licence in Unicorn and Renode, and Renode for the DSP start, the refused clock hold,
both trial modes, the clock, power and the five BTH modes. Nothing of 216 has run on the glasses.

### Image 216 on the glasses: two channels at real time, and a window that my rule ended after 2.6 s

Run on the owner's glasses on 2026-12-12, 23:37 to 23:41 China time: build commit `a92b639`, release image for
lens revision 107 (`24737a06…`), phone app build 19 with bundle 2026.12.12-3. The main line's account is
`docs/TRIAL-216-RESULT.md` (`b1473bb` on main); the phone's side is rayneo-fe's. The owner recorded nothing and
heard nothing: the window was over before a recording could start.

| Step | What the glasses said |
| --- | --- |
| Low arm (`capture0`) | 35 frames in 4000 ms, stamps 60/112/323, `ts_gaps` 7; 8 frames in 1004 ms: as in 214 and 215 |
| Raise and hold | `khz=196557 fast=11715 level=19`, hold result 0, copy `b801447e = b801447e` |
| Capture under the hold (one channel) | 66 frames in 4002 ms, stamps 60/60/60, slow 0; 16 frames in 1002 ms; `capture done result=ok ms=5456` |
| Serve start (two channels) | `D3 serve begin seconds=120 ch=2 pickup=around`; codec ok; Add of `0x1c` acknowledged; licence status 0; FIFO at `1bd73880` |
| First frame | `D3 first descriptor bytes=248 id=0 stamp=30 direct=00000000 start=400`; head `000000f0 01000000`; TOC `0xbc`; first frame 35 ms after the start |
| Window | `D3 serve window open ms=148486`, `D3 serve end why=channels ms=151083` |
| Summary | `frames=130 handed=0 drained=130 overrun=0 bytes=32240 gaps=0 ts_gaps=0 opens=0 fifo_high=1`; `D3 pace n=130 ap_ms=11/19/37 stamp=20/20/20 slow=0`; rungs 17 and 20 ok; `serve done result=error errno=-125 ms=2805` |
| After the window | Alone served the app's one-channel stream for 93.5 s (phone: 1559 packets, none undecodable, field 6 on all) |
| End | `trial: no link for 90 s after d3, ending`, `R8-BOOT: reset: trial over`; firmware 111 came back by itself. No fault, panic, assert or watchdog line |

**Why the window ended (my fault).** The app, when it connects, opens the microphone for its wake word first:
`{"rc":1,"flags":1}`, one channel, at 23:39:27.1. The recorder's two-channel open comes only when the owner starts
a recording, as a close and a new open. The step's rule ended a two-channel window on a one-channel open
(`why=channels`). Both facts were known before the image went out (rayneo-fe had described the order for 215, and
this document's own text for 216 names the rule); the app's real sequence was not walked through the rule and the
host model had no case for it. Since then the host model replays the app's sequence as its session gives it.

**Why the glasses reset (the main line's watch).** After the window `dsp_trial_serving()` is false and the trial's
link watch counts from the phone's last ATT write. The app only listened, so 90 s later the watch ended the trial
although the link was up. Fixed by the main line (`b0850d7`, merged here as `f9cbe3d`): completed packets count as
the phone's life.

**A log line I announced and that could not come.** `D2 set reply` is printed for the first four Set answers of a
boot. Each capture step starts its graph twice and each start has one licence Set, so the two capture steps
before the serve step use all four; the serve start's answers (the Mode Set's and its licence Set's) were not
printed, in 215 neither. I had counted two. What the HiFi4 answered to the Mode Set before the Add is therefore
not known from this run and cannot be recovered from it. From 217 the count starts anew with every graph start
(trial builds).

**What 216 settles.**

- The Add of `0x1c`, its licence exchange and the stock's stereo recorder preset on the real HiFi4, after a Mode
  Set sent before the Add (whatever its answer was, the start went through).
- The frame layout, seen by our own reader for the first time: a descriptor of 248 bytes, an 8-byte head
  `000000f0 01000000` (240 as a big-endian length, then a word not named yet) and a 240-byte Opus packet whose TOC
  `0xbc` is configuration 23: CELT, wideband, 20 ms, stereo, one frame. 130 frames, none odd.
- The pace under the hold at level `0x13`: 130 frames in 2597 ms, every stamp 20 ms, no gap, FIFO never above one
  frame.
- The verified stop and quiesce of the two-channel graph (rungs 17 and 20), and Alone running for 93.5 s after it
  with the HiFi4 up.
- The board-log lines of `dsp.c` came out whole (the scheduler is held for each).

**What it does not settle.** Nothing of two channels reached the phone: the link at 50 packets a second, the
takeover of a two-channel stream, the levels of the two channels (which one is the wearer, whether mode 3 is in
force) and the listening are all open. They are 217's.

### Image 217: the serve window follows the phone

216 showed that a window fixed to one kind of stream does not fit the phone app. 217 changes one thing: a serve
window serves whatever the phone opens, and switches the HiFi4's graph when the phone asks for the other kind.

**The app's sequence** (App build 19 with bundle 2026.12.12-3; read by me in `GlassesMicSource.swift` and
`apps-mic.js` of lens-native at `f72c421`, and given step by step by rayneo-fe):

1. At a connection, after the IDENT, the wake word opens one channel: `{"rc":1,"flags":1}`.
2. The owner types 开始录音. Kris' conversation holds the same stream; the recorder asks for two channels, which
   wait until Kris has hung up (1.2 s after his words, 12 s at most).
3. Then `{"rc":2}`, a wait until no frame has come for 0.3 s (2 s at most; it does not wait for the CLOSED
   report), and `{"rc":1,"ch":2,"pickup":"around","fast":0,"lag":500,"rate":2}`.
4. A frame with the stereo bit and that pickup must come within 2 s of the open, else every holder falls back to
   one channel (a close and `{"rc":1,"flags":1}`) and the two channels are tried again after 60 s.
5. While two channels run: an OPTIONS answer other than 0, more than 5 % of the frames due missing over 30 s, or
   more than 3 s behind for 10 s put the stream back to one channel for five minutes.
6. The owner types 停止录音: the stream stays two channels while Kris' conversation holds it, then `{"rc":2}`,
   0.3 s, `{"rc":1,"flags":1}`.
7. After that change fewer than a quarter of the frames due within 3 s make the app close, wait 1.5 s and open
   once more.
8. On any stream: fewer than half of the frames due in two 10 s windows in a row (the first 3 s after an open are
   not judged) and the microphone counts as sick: every new hold is refused, the standing holders let go, and
   after 60 s one more open is tried.

Rule 8 is why a first idea for 217, to leave the one-channel open attached without sound until the recorder's
open came ("parked"), was dropped before any code: about 23 s after such an open the app would refuse the
recorder's hold. The stream must never be silent.

**The rule.** `ch` and `pickup` of the step's command say which graph the window starts with. An open that asks
for the graph in force attaches, as before. An open that asks for another one (the other kind, or with two
channels another pickup or another rate) while no stream is attached makes the worker switch: the verified stop of the running
graph, the start of the asked one and its first frame, the same pair the capture step runs between its two
measurements. The open waits for it (4 s at most, then it takes the old way to Alone, which ends the window with
`why=phone`). `why=channels` is gone. A switch is not begun after the window's time; a failed one ends the window
with `why=fault`.

No new message goes to the HiFi4: every start stores the mode in the shared byte (4 for one channel, no Set; 2 or
3 and the Mode Set before the Add for two channels), as since 216. By 216's own log a start and a stop together
took 208 ms, so a switch should take 0.2 to 0.3 s of the app's 2 s.

**The rate.** The app's two-channel open carries `"rate":2`: 60 ms packets, 16.7 a second (rate 1 = 40 ms, rate
0 = 20 ms; a packet is 240 bytes at every rate). It asks so because the stock-based firmware could not carry the
stock stereo preset's 50 packets a second (there the glasses sent 50 and the phone received 23 to 28: lens-native
`firmware/docs/MIC-MODES.md` §12.1), and revisions 107 to 111 answer it by adding the recorder with other `br` and
`dms` values. Until image 216 R8's HiFi4 path ignored the rate, answered rate 0 and sent the preset's 50 packets;
whether R8's own link carries them was not asked before 216, where nothing of two channels reached the phone.
The facts, collected before 217 went out:

- R8's sender has no limit per connection event (`send_data()` in `nuttx/rayneo_ble.c` hands packets to the
  controller while it has credits: 22 buffers of 260 bytes); on the glasses the link is interval 24 (30 ms), MTU
  515, 2M PHY, data length 251 (the main line).
- Bursts of 27 kB went through at 34.8 to 69.2 kB/s in the link steps of 213 to 215 (the main line), each under
  a second. Sustained, the phone has never counted more than 5.7 kB/s from R8 in any 10 s, and the two sound
  streams R8 has carried (215: 2028 packets, 216: 1559) were 16.7 packets a second, about 4.1 kB/s, without a
  loss (rayneo-fe). 50 packets a second are about 13 kB/s.

So 4 kB/s is shown for minutes and 13 kB/s for no longer than a second, and a miss costs the owner a broken
recording (the app goes back to one channel after 30 s with more than 5 % missing). 217 therefore gives the rate
the app asks, in trial builds:

- The stream thread passes the open's rate to the HiFi4 path (`audio_dsp_serve_rate()`, taken by the next
  `audio_start_opus()` of the same thread); the rate is part of the graph in force beside the pickup, so a
  two-channel open with another rate switches. The step's own two-channel start is rate 0, as in 216.
- The recorder is added with the strings revisions 107 to 111 pass (lens-native `firmware/patches/mic.c`; only
  `br` and `dms` differ from the preset): rate 1 `…br=#48000,dms=#400,ch=#2,haveHead=#1,application=#2048`, rate 2
  `…br=#32000,dms=#600,ch=#2,haveHead=#1,application=#2048`, rate 0 the preset.
- The OPTIONS answer carries result 0, the rate in force and the bound in frames of that length (`"lag":500`: 25,
  13 or 9).
- The reader takes the packet's length from the rate: the Opus header check, the late count and the queue between
  the worker and the stream thread (480 ms: 24, 12 or 8 packets).
- What rate 2 looks like on these glasses was measured on revision 111 before the image went out (rayneo-fe, 153
  packets, format bytes only): every packet 240 bytes, config 11 (SILK wideband, 60 ms) with the stereo bit, as
  TOC `0x5f` with count byte `0x41` (one padded frame; about two in three), `0x5f` with `0x01` (about one in
  five) or `0x5c` (code 0; about one in six); one packet per 60 ms; the first 362 ms after the open. The reader
  accepts all three, and the host model sends these three. Rate 1 has never been measured on the glasses (the
  app does not ask it); its packets in the model are an analogy and marked so.
- Because the reader has not met these frames on R8, a check of ours must not make the window silent: in a
  serve window a frame of the right size whose Opus header is not the expected one is counted and logged as
  before and then handed on to the phone, which reads each packet's length from its own TOC. A frame of another
  size is still dropped (row 28).

The non-trial `--dsp` build still answers rate 0 with the preset (row 32); its bytes did not change.

The one-channel stream from the HiFi4 carries field 5 when flags are asked and never field 6: that path has no
voice flag, and field 6 with bit 2 would say "reported and silent". The app then hears as on revision 105
(rayneo-fe checked its gate: `noFlags` passes the sound through). Two-channel packets always carry field 6
(`0x28` around, `0x18` ahead) and field 5.

**What the stock does here, and where we differ.** The stock AP runs one recording at a time and does not wait:
a two-channel close only queues a message for its record thread, a one-channel open runs at once, and when the
old recording still runs the new one fails without a report and the stream stays mute (lens-native
`firmware/docs/MIC-MODES.md` §12.12, 1.0.4.12 AP). Ours stops the running graph and checks the stop before it
starts the next. This is in the deviations list.

**New lines and report keys.** Existing lines keep their text; a window without a switch logs what 216's did,
apart from the reply lines below.

- `D3 serve switch n=%u from=%u to=%u pickup=%s ms=%lu` when a switch begins (`pickup=-` for one channel).
- `D3 serve part n=%u ch=%u ms=%lu frames=%lu handed=%lu drained=%lu overrun=%lu gaps=%lu ts_gaps=%lu ap_ms=%u/%u/%u stamp=%u/%u/%u slow=%u`
  for the part that ends there, and for the last part of a window that had switches. A part runs from its graph's
  first frame; that frame is read by the start and not counted, as before.
- `D3 serve rate n=%u rate=%u frame_ms=%u` before a two-channel start made for an open (after the verified
  stop), and `D3 serve odd2 n=%u toc=%02x count=%02x id=%lu` beside a `D3 serve odd … why=opus` line whose packet
  is code 3 (the count byte on record).
- `D3 serve switched n=%u ch=%u took=%lu result=%d ms=%lu` when it ends: `took` is the time from the phone's open
  to the new graph's first frame.
- The final `D3 serve frames=…` line holds the window's totals; the final `D3 pace` and steps lines hold the last
  part, because parts of different packet lengths cannot share one statistic.
- The report keeps `"ch"` as what the step was asked to start with and gains, after `"refused"`:
  `"kind"` (the graph in force, 1 or 2), `"switches"` (finished attempts, failed ones included), `"two_ms"`,
  `"two_frames"`, `"two_handed"` (the two-channel parts), `"one_ms"` (the one-channel parts) and `"two_rate"` (the
  rate of the two-channel graph last in force; 0 when none ran); the times run live. A part's time starts at its first frame, so `one_ms + two_ms` is the window less the switching time. The
  longest report is 1499 bytes of 1536.
- `D2 set reply` is printed for the first four Set answers of every graph start in trial builds (of a boot in the
  others). A one-channel start has one (the licence Set), a two-channel start two (the Mode Set and the licence
  Set).

Lines with a limit, counted against 216's real log: `D3 serve wait` and `D3 serve odd` print their first eight of
a window; the first-descriptor, first-frame, codec, licence and FIFO lines print once per graph start; the lines
for messages our handler does not know (`D2 event` 8, `D1 smf` 4, `D2 job` 4, unsupported 8, invalid 4, refused 4
per boot) were not used at all in 215's and 216's logs, so a new message at a switch would be printed.

**How the code came to be.** Written by codex gpt-6.2-sol from the brief
`stock-audio-study/briefs/D3U-window-follows-phone.md`; the report key `one_ms` was added by hand (asked for by the
main line's `trial.py`, which judges one-channel frames against `one_ms/60` and two-channel frames against
`two_ms` over the packet length that `two_rate` gives). Read line by line by me, then by a second, independent reviewer (codex gpt-6.3-astra, read-only,
brief `D3U-review.md`), then fixed by codex gpt-6.2-sol (`D3U-fix.md`).

**The rate, a second round.** After the review a question came up that should have been asked before 216: does
R8's link carry the two-channel stream at all ("The rate" above). The change was written by codex gpt-6.2-sol from
`stock-audio-study/briefs/D3V-rate.md` and read by me; two things in it were changed by hand: it let go of the
service lock around the new `D3 serve rate` line between the verified stop and the start (the line is now printed
like the lines beside it, with the service lock held, so nothing else can take the graph in between), and it had
rewritten a test of the build script's `--confirm` guard that has nothing to do with the rate (put back).

**What the second independent review found (the rate).** Read by codex gpt-6.3-astra, read-only, from the brief
`D3V-review.md`; fixed from `D3V-fix.md`. Nothing that must change for the app's sequence. The hand-off of the
rate, the graph's ownership across switches, the options strings (equal to the ones in service, all of one
length), the reader at 20, 40 and 60 ms, the queue's arithmetic and the lock rules checked out; Alone's takeover
after a rate-2 graph gives 60 ms packets (three 20 ms frames in one packet), as the stream's status says.

Changed after it:

1. *The first frame's line and an unknown layout.* Since an unexpected header is handed on, such a frame also
   reached the line that prints a frame's first bytes, and that line prints the first eight bytes of a two-channel
   frame as the recorder's prefix. With the layout the glasses have shown that is right; with another layout
   those bytes could be coded sound. Now a frame whose header is not accepted and whose first eight bytes are not
   `00 00 00 f0 01 00 00 00` gets the same line with all-zero hex.
2. *Tests added*: that prefix case; Alone's packet length after a takeover at rate 2 and at rate 0; a second
   window in the same boot after a rate-2 graph; the late count at 60 ms; which packets an overrun keeps.

Known and left as they are:

- *A pickup change on a running two-channel stream* changes the label only: field 6 follows the request while
  the HiFi4 graph keeps the mode it was started with (row 27), and OPTIONS answers 5, which the app takes as a
  refusal and answers with one channel for five minutes. Revisions 107 to 111 answer 5 as well. Not in the
  trial's flow: only live translation asks `ahead`, and the recorder's stream comes by a fresh open (rayneo-fe).
  The cure is the Mode Set on the running graph, a later image.
- *Losses before the sequence number.* Field 5 is given when a packet leaves the queue between the reader and
  the stream thread; packets that queue drops (`overrun`) leave no hole in the phone's sequence. A result names
  `overrun`, the main line's `soundDropped` and the phone's gaps side by side.
- *A window with two rates.* `two_ms` and `two_frames` add up over all two-channel parts and `two_rate` names
  the last one, so `trial.py`'s count holds for a window with one rate only. 217's run has one.
- *A report taken during a switch* can show the stream's status from before beside counts from after (the
  status is copied without a lock; the main line's code).
- *Rate 1* has not been measured on the glasses; the app does not ask it.
- Not shown by any test: that the phone decodes what R8 hands on, and the real link. The run shows both.

**What the independent review found.** Nothing that hangs or freezes on the ordinary paths; no log, sleep or
wake-up inside `dsp_lock`; the mode handling right for every start a switch makes; the totals, the 32-bit formats
and the report's size right; the phone script in the host model equal to the app's requests, order and gaps.

Changed after it:

1. *An abandoned switch.* The waiting open cleared the switch state when it gave up after 4 s, whatever the worker
   was doing. With a verified stop that took longer (it cannot be cancelled), the old kind was still named in the
   report while no such graph existed, and the app's queued one-channel open could attach and then be fed the
   new, two-channel graph's packets under a one-channel label. Now only the worker ends a running switch: an open
   that gives up leaves the state running and marks it abandoned, and any open that arrives while a switch runs
   takes the way to Alone, which ends the window with `why=phone`.
2. *The part's end time* is taken inside the same `dsp_lock` section that ends the part, so a report read during
   a switch cannot count the part further than its line says.
3. *Tests added*: the abandoned switch; another FIFO address at every graph start, the old block poisoned; one
   channel → `around` → `ahead`; which source and pickup Alone is started with after switches; the first
   one-channel stream's packets; a source Add that is never acknowledged.

Known and left as they are:

- *A graph that stalls after its first frame.* The worker counts 500 ms waits and the window goes on to its time,
  as since 215; an attached stream gets nothing until Alone takes over. The app marks the microphone sick after
  about 23 s of that (rule 8). A switch makes one more start per recording, so one more chance of it. If it
  happens the wait lines say so, and the app's state ends with the trial (the glasses reboot into 111).
- *A lens page that takes the microphone locally* during a switch (while the phone's stream is not open yet) can
  queue its own open and close behind the phone's and so close the phone's stream. The arbitration in
  `nuttx/rayneo_audio.c` is the main line's and unchanged; a switch widens that moment from nothing to about
  0.3 s. Not reachable in 217's flow (the main line's answer): the only local taker is `kris_ui.c`, on the
  phone's VOICE_UPDATE "listen" or a FEATURE_ACK, and app build 19 sends neither to a KRIS-NUTTX; `trial.py`'s
  pages do not use the microphone. It becomes real when R8 counts as ours for the lens.
- *A cancel while the FIFO is being allocated* (an open that gives up after 4 s, or an open before the window) can
  leave an allocation on the HiFi4 that the AP does not free. Inherited from 215; the block is asked for by name.
- *An explicit `{"rc":2}` gets no CLOSED report* from R8's stream (never did); the app does not wait for one.
- *Limits per boot* remain on the lines for messages our handler does not know; 215's and 216's logs used none of
  them.

**First time on the glasses with 217.**

1. A switch from the one-channel graph to the two-channel one inside a window, on the phone's request: Remove of
   `0x1d`, Mode Set, Add of `0x1c`, first frame, with the app's 2 s running.
2. Two-channel packets to the phone, and the two-channel recorder added with other values than the stock
   preset on R8: 60 ms packets (rate 2), 16.7 a second of about 250 bytes, the app's own checks on them (rule
   5), its levels per channel. The same HiFi4 program has made such packets for revisions 107 to 111; R8 has
   not asked for them before.
3. A one-channel start after a two-channel graph in the same HiFi4 boot (mode byte back to 4, no Set).
4. The Mode Set's answer in the log (`D2 set reply id=1c …`), now that every start prints its own.
5. Alone taking the stream over at the window's end after switches.

**What the owner does.** When the lens says so: type 开始录音 to Kris on the phone, speak for about ten seconds,
let another voice speak for about ten seconds (a person or a video), type 停止录音, play the recording back, and
press the crown once if both parts are clear.

**How to read the levels** (rayneo-fe, measured on revisions 107 to 111): the array channel is 20 to 40 dB above
the bone channel whenever anyone speaks; the wearer shows the smaller gap (about +23 dB), another voice the
larger one (+28 to +41). The owner's part must show the smaller gap. The other way round means the channels are
swapped.

### The 1.0.4.12 live stop

The reference is `rptun_ops_ap2dsp_stop` (`0x12be04`), which calls IPC close and `dsp_close`
(`0x1059dbb0`). CMU is `0x40000000`, AON is `0x40080000` and PSC is `0x40085000`. The table
lists ordered hardware and peer-shared stores on the open, live path. For local IRQ masking,
IOMUX also holds AON semaphore 0 and MEMSC also holds CMU semaphore 0. RMW preserves every
bit outside the stated fields. The stock table follows the 1.0.4.12 instruction addresses.

| Part | Address | Store or mask | Stock instruction | Lock |
|---:|---|---|---|---|
| 1 | `0xe000e188` | `0x1000`, `0x1000`, `0x8000` (stop RX, then mask RX and TX on close) | `0x105bdaf8`, `0x105bd97c`, `0x105bd9a2` | none |
| 1 | CMU `+0x94` | `0x9` (channel-0 init) | `0x105b2218` | none |
| 1 | CMU `+0x1a0`, `+0xc0` | RMW set `0x80`, then unlock with `1` | `0x103b10`, `0x1146e2` | MEMSC |
| 2 | AON `+0xc8` | `0x400` (CPU reset) | `0x103df4` | none |
| 2 | CMU `+0x20` | RMW set `0x0c000000` | `0x103e02` | IRQ |
| 2 | CMU `+0x44`, `+0x14` | `0x0c000000` to each, in order | `0x103e10`, `0x103e12` | none |
| 2 | CMU `+0x170`, `+0x44`, `+0x3c` | `0x80000`, `0x80`, `0x10000010` | `0x103e16`, `0x103e1a`, `0x103e1c` | none |
| 2 | CMU `+0x164`, `+0x14`, `+0x0c` | `0x80000`, `0x80`, `0x10000010` | `0x103e1e`, `0x103e22`, `0x103e24` | none |
| 2 | `0xe000e188`, `0xe000e180` | `0x4000`, `0x80` (mask sleep IRQ 78 and wake IRQ 7) | `0x10614e`, `0x104908` | none |
| 2 | `0x212fffe9` | byte `0` (sleep request) | `0x106162` | none |
| 2 | CMU `+0x194`, AON `+0x100` | RMW clear `0x400`, unlock with `1` | `0x1049d8`, `0x114706` | IOMUX |
| 3 | CMU `+0x1a0`, `+0xc0` | RMW clear `0x80`, unlock with `1` | `0x103b8a`, `0x1146e2` | MEMSC |
| 4 | CMU `+0x94`, `+0x1e8`, `+0x9c` | `0xfc0`, `0xfc0`, `0x00300030` | `0x103e34`, `0x103e38`, `0x103e40` | none |
| 5 | PSC `+0x180` | RMW clear `0xa` | `0x10195410` | IRQ |
| 5 | PSC `+0xa8` | OR one snapshot with `0xcafe02f1`, `0xcafe02f3`, `0xcafe02f7`, `0xcafe03f7`, `0xcafe03ff` | `0x10195420`, `0x10195428`, `0x10195430`, `0x10195448`, `0x1019544c` | none |
| 5 | AON `+0x148` | RMW clear `0x000007f8`, set `0x07f80000` | `0x113bf0` | IOMUX |
| 5 | PSC `+0x16c` | RMW OR the disabled active groups, HiFi4 contributes `0x40004000` | `0x113c66` | IOMUX |
| 5 | AON `+0x144` | RMW clear `0x000007f8`, set `0x07f80000` | `0x113d60` | IOMUX |
| 5 | PSC `+0x174` | RMW OR the wholly sleep-disabled groups, HiFi4 contributes `0x10` | `0x113de2` | IOMUX |
| 5 | AON `+0x100` | unlock with `1` | `0x114706` | IOMUX |
| 5 | `0x23c002c4` through `0x23c002d7` | zero the first resource-ring record after close succeeds | `0x12be8a` (`memset`) | none |
| 6 | — | R8 reads back reset, isolation, bank controls and retention. This part has no hardware store. | — | none |

`hal_cmu_dsp_clock_disable` (`0x103dd8`) returns immediately. Reset set performs all the clock-off
stores above. The disassembly places sleep deregistration before AXI release and doorbell clearing
after it. Part 2 therefore includes deregistration, part 3 releases AXI and part 4 clears doorbells.
Part 5 covers island isolation, banks and the shared ring record. Both DSP profiles execute the
same six parts. The CPU is already held in reset when part 3 releases AXI, which permits release
before isolation and read-back. Only the diagnostic profile adds per-part output and pauses. In the saved trace, a last
`stop=K begin` with no result identifies the first group of operations to inspect. A result shows
the group returned. Compare the snapshots before and after it. A last snapshot without `beat`
places the loss in the observation interval. A gap in `n` can also be a queue drop. Use UART or
recovered board logs to confirm the last completed marker. Repeat the ladder and stop to see if
the failure follows the same group of stores.

R8 bounds semaphore acquisition to 100 µs and the AXI ACK to 10 ms with the semaphore and local
lock already released. Stock asserts on missing ACK. R8 ends after part 1 with `axi-idle`, preserves
the request bit and sleep hold, and leaves reset to the trial script. There is no CPU reset, clock,
doorbell cleanup, PSC or shared-state cleanup store after the missing ACK. A semaphore timeout
also truncates the stop at its phase and latches the fault. If the ladder never released
the CPU, the stop skips the AXI request and release. The previous R8 stop gated writes to both sleep bytes
on the HiFi4 bank and island readbacks. D1-S matches stock deregistration (`0x10613c` / `0x10627c`) and
clears the request `0x212fffe9` in the AP DTCM device alias after CPU reset. It preserves the companion
`0x212fffeb`, which the DSP sets to zero before WAITI (`+0xe6545`). R8 detaches both vectors using
NuttX's vector-table critical section. The mask stores leave NVIC pending bits for the next registration
to clear. Timer cancellation and the stock
CP and bus vote bytes belong to the stock sleep policy. If the DSP power-down timer is the active
head, `hwtimer_stop` also clears `0x80` at `0x40083028`, acknowledges at `0x4008302c=1` and
clears NVIC IRQ 59 pending at `0xe000e284=0x08000000` (`0x1099ae`, `0x1099c6`, `0x1099f0`)
under the local IRQ lock before either NVIC mask in part 2. If another
timer follows, it reloads `0x40083020=max(2, ticks)-1` and sets `0x80` at `0x40083028`
(`0x109bb0`, `0x109cbe`). R8 does not arm the DSP power-down timer. It uses its existing AP sleep hold. The plain
read-back in part 6 retains the 10 ms bound and learns reset-bit polarity at release.

The R8 IPC implementation retains the stop fence, private-ring teardown and notify-ID handling.
It detaches and clears the pending RX/TX lines, clears `0x249` at CMU `+0x94`, and detaches
the watchdog IRQ 12 before requesting AXI idle. Both channel pointer words remain in HiFi4 TCM until the next start.
Stock's IPC bookkeeping uses its own records, callback and vote state, and leaves watchdog IRQ 12
alone on this path. Both profiles clear the ring record in part 5 after successful IPC close and
isolation, then run `smf_finish()` before the final read-back. A stop that reaches isolation still
finishes SMF if IPC reported an error. A hardware fault through part 5 skips that shared-state cleanup.

### Start and bank scope

`hal_psc_init` sets the APC1 low word at `0x101954cc` and the HiFi4 high word at `0x101954de`,
assigning HiFi4 the mask `0x000000ff00000000`. Both DSP profiles select banks 32–39, entirely in
group 4. The active control selects `0x07f8` and its high copy in AON `+0x148`. The sleep control
clears `0x07f8` and sets its high copy at `+0x144`. `PSC+0x16c` changes bits 14 and 30, the two
active-retention controls for group 4. Both transitions use sleep mode 1. The stock sleep bitmap
then contains all eight HiFi4 banks and contributes only bit 4 to the enabled sleep-group word
at `PSC+0x174`. R8 applies this contribution and preserves the other groups' live hardware bits.
The stock helpers recompute groups from their global software bitmaps. Ordinary DSP starts and
stops leave the APC1 bank words and their retention bits alone. The DSP's stock shared-RAM bank
mask is zero, so its shared-bank helper produces no hardware store.

| Stock start sequence | Ordered stores verified against 1.0.4.12 |
|---|---|
| `hal_psc_sys_dsp_enable` (`0x10195330`) | Under IOMUX, clear group 4 at PSC `+0x16c` (`0x113cd8`), clear both HiFi4 copies at AON `+0x148` (`0x113bf0`), set its sleep mode at AON `+0x144` (`0x113d60`) and PSC `+0x174` (`0x113de2`), unlock. From one PSC `+0xa8` snapshot, bits 3, 8, 2, 1, 0 select `0xcafe03f7`, `0xcafe02f7`, `0xcafe02f3`, `0xcafe02f1`, `0xcafe02f0` (`0x1019536e`, `0x10195386`, `0x101953a0`, `0x101953aa`, `0x101953ba`). Under the local IRQ lock, RMW PSC `+0x180` clear `0xa`, set `8` (`0x101953d4`). |
| `hal_cmu_dsp_reset_clear` (`0x103e54`) | Under the local IRQ lock set `0x0c000000` in CMU `+0x20` (`0x103e68`). Offset/value pairs `10/0c000000`, `48/0c000000`, `160/00080000`, `10/00000080`, `08/10000010`, `174/00080000`, `48/00000080`, `40/10000010` (`0x103e78`–`0x103e8c`). Under the local IRQ lock clear `0x0c000000` in CMU `+0x20` (`0x103e9e`). |
| `hal_cmu_hifi4_sleep_register` (`0x106118`) | CMU `+0x94=0x800` (`0x106122`). Under IOMUX clear `0x400` in CMU `+0x194` (`0x1049d8`), unlock. Set IRQ 78 priority, clear pending and enable (`0x104a50`, `0x104a58`, `0x104a5c`). Mask IRQ 7 (`0x104908`). |
| `hal_cmu_dsp_cpu_reset_clear` (`0x103eb4`) | Store the image vector at AON `+0x164` (`0x103ebc`). Under local IRQ lock set `4` in AON `+0x1a4`, then `2` in `+0x160` (`0x103ecc`, `0x103ed8`). After unlocking, AON `+0xcc=0x400` (`0x103ee4`). |
| `hal_cmu_dsp_start_cpu` (`0x103ef0`) and return to `dsp_open` | After `osDelay(2)`, under local IRQ lock clear `1` in AON `+0x160`, then `4` in `+0x1a4` (`0x103f00`, `0x103f0c`). Set priority, clear pending and enable watchdog IRQ 12 (`0x1059db28`, `0x1059db30`, `0x1059db34`). |

R8 bounds the 16-tick PSC delays to 2 ms each. The stock loop uses the slow counter. Nominally
16 ticks are about 0.98 ms at 16,384 Hz. The live rate remains to be measured. R8 checks and
stages the NOR image into PSRAM as described in D1, uses the image's vector, waits 2 ms in the
worker, and probes reset polarity. The watchdog helper adds a mask/pending clear, and the existing
watchdog attach runs under the local lock with the final AON changes. R8 prepares the private
IPC and SMF state before releasing the peer. Stock's `dsp_open` opens the CPU before its separate
IPC open. R8 shares the physical doorbell words and uses validated private rings. D1-S uses the
retained-sleep exchange below. The early HiFi4
stores at image `0xe5ba0`, `0xe5ba8`, `0xe5bb0`, `0xe5bc9` target CMU `+0x1b8`, `+0x1bc`,
`+0x1c0`, `+0x284[11:6]`. Stock AP startup already writes `0x180c2040`, `0x071a3899`, `0x2d261104`
and `0x800` under mask `0xfc0` at `0x10195afa–0x10195b20` in both releases. BOOT2 (`0x10045616–32`)
writes `0x248e2860`, `0x29a279a5`, `0x30b6caea` and `0xc00` under `0xfc0`. R8 inherits those four BOOT2 fields
until the DSP's stores. Early AP DMA users and live effects remain unknown.

In 1.0.7.22 the traced sequences agree at relocated addresses. Reset set/clear are at
`0x103ee4`/`0x103f5c`, CPU clear/start at `0x103fbc`/`0x103ff8`, sleep register/deregister at
`0x106258`/`0x10627c`. The PSC enable/disable entries stay at `0x10195330`/`0x10195400`.
PSC init's instructions match in both releases. Its three RAM literals move from `0x20107398/88/90` to
`0x201073d8/c8/d0`. The apparent byte-store offset change decodes literal-pool data as Thumb instructions.
Both stock APs shut down unused banks 24–47 in the active and sleep modes (`0x101954f8`, `0x10195502`) and
apply mode 2 to shared block 0 (`0x1019550e`). The referenced DSP programs are byte-identical across releases.
See the stock study [Part 11](../../../stock-audio-study/part11-dsp-stop-and-radio.md).

### The final banks24 step

This step tests whether firmware 207's APC1 bank changes took away memory used by the radio's
transmit path. It is accepted in `waiting` or after a verified stop in `down`. A failed ladder
that still needs a stop and an unverified hardware stop both cause `-EBUSY`. The report shows
`banks24` while the step is queued or running and restores the preceding state when it finishes.

After the begin marker and 300 ms without a store, the worker applies these read-modify-writes in
the order of 207's `banks(false)` at `563051e`. It uses the caller's local IRQ lock and AON
IOMUX semaphore 0. A bounded semaphore failure reports `iomux-semaphore` with errno `-110`.

| Order | Word | Change |
|---:|---|---|
| 1 | AON `+0x94` | Clear both copies of `0xff00` and set the high copy. |
| 2 | PSC `+0x16c` | Set `0x20002000`. |
| 3 | AON `+0x90` | Clear `0xff00` and set `0xff000000`. |
| 4 | PSC `+0x174` | Set bit 3. |

The result and all three `words` lines follow the stores. After two seconds the worker emits
`beat`. It then waits two seconds and emits `words c` and `beat` four more times before
`banks24 done result=ok errno=0 ms=…`. The command takes about 10.3 seconds. A lost link may
prevent the phone from receiving the closing line. The board log continues through the last sample.
The step changes only APC1's bank fields. This image leaves those settings in place until reset,
including if a subsequent ladder starts HiFi4 again.

The host compares both real stop profiles and the diagnostic start with the table, including
lock scope, refusals, truncated stops, reset polarity, restart, IRQ 78 and pacing. It checks
the four APC1 stores against 207's sequence and checks the banks24 report and sample timing.
The Renode audit distinguishes
BTC's `PSC+0x174` write from the HiFi4 writes and checks the bank transitions on both starts and
stops of the regular test-hook image. The diagnostic image also boots to microphone service in
Renode with zero DSP bank stores or CPU releases before a request. With the modeled ACK, a
scratch build queued a ladder and stop, completed all six parts, then issued the four APC1
stores and logged five radio snapshots in 10.308 seconds. Suppressing the ACK ended the stop
in part 1 with the request set and no reset or PSC stores.
The radio-loss boundary, negotiated supervision timeout, HiFi4 progress and sleep state, and
behavior of AXI release and island isolation remain to be measured on the glasses.

## D1-S retained sleep and wake

Both DSP profiles use the same IRQ handlers. Stock addresses below give AP 1.0.4.12 / 1.0.7.22 in that order.
IOMUX means local interrupts are masked and AON semaphore 0 is held. Each RMW preserves the unrelated fields.

| Order | Registration and IRQ 78 | Stock instruction or entry | Lock |
|---:|---|---|---|
| 1 | At reset clear, acknowledge via `CMU+0x94 = 0x800`. | `0x106122` / `0x106262` | — |
| 2 | Clear `0x400` at `CMU+0x194`, then release IOMUX with `AON+0x100 = 1`. | `0x1049d8` / `0x104ae0`, `0x114706` / `0x11498a` | IOMUX |
| 3 | Attach IRQ 78, then write priority byte `0xa0` to `0xe000e44e`, `0x4000` to `0xe000e288`, and `0x4000` to `0xe000e108`. | Attach `0x104a48` / `0x104b50`, stores `0x104a50/58/5c` / `0x104b58/60/64` | — |
| 4 | Mask IRQ 7 via `0xe000e180 = 0x80`, DSB and ISB. | `0x104908` / `0x104a10` | — |
| 5 | IRQ 78 checks `AON+0xcc[10]`. A core in reset masks IRQ 78 through `0xe000e188 = 0x4000`, DSB and ISB, and returns. Otherwise check `CMU+0x90[11]` and acknowledge a set bit through `CMU+0x94 = 0x800`. | `0x104c14/26/46` / `0x104d1c/2e/4e` | — |
| 6 | If `CMU+0x1e0 & 0x900000` is zero, return. With `0x900000`, mask IRQ 78, then read `0x212fffe9` and require bit 7. | `0x104c4e–52` / `0x104d56–5a`, `0x104c7e` / `0x104d86` | — |
| 7 | For `0x80` and `0x81`, write `AON+0x144 = (old & ~0x07f80000) \| 0x07f8`. Stock next clears banks 32–39 in its sleep bitmap (`0x20107328` / `0x20107368`). Then clear `PSC+0x174[4]` and release IOMUX. The DSP's shared mask is zero. | `0x113d60` / `0x113fe4`, bitmap `0x113df0` / `0x114074`, PSC `0x113de2` / `0x114066`, unlock `0x114706` / `0x11498a` | IOMUX |
| 8 | Attach IRQ 7, then write priority byte `0xa0` to `0xe000e407`, `0x80` to `0xe000e280`, and `0x80` to `0xe000e100`. | Attach `0x104a74` / `0x104b7c`, stores `0x104a7c/82/86` / `0x104b84/8a/8e` | — |

The prior registration masked and cleared IRQ 78 before attach, used generic priority and enable handling,
and also cleared IRQ 7 pending when masking it. The dedicated helpers now clear the pending bit after
attaching and setting priority. The start registers these handlers before CPU release
(`0x103ea8` / `0x103fb0`). Stock `dsp_open` (`0x1059da14` / `0x104c8c6c`) adds no request or companion
write. The stock AP zeros all four peer bytes once at initialization (`0x101960c4/c8` in both releases).
The available BOOT2 images already zero them (`0x10045bd6/da`), which is where R8 gets the initial values.

| Order | IRQ 7, modes 0 and 1 | Stock instruction or entry | Lock |
|---:|---|---|---|
| 1 | Read `0x212fffe9`. A zero byte masks 7 and returns. A nonzero byte requires bit 7. | `0x104ad0` / `0x104bd8` | — |
| 2 | Mask IRQ 7 via `0xe000e180 = 0x80`, DSB and ISB. Re-arm IRQ 78 with the same attach, priority, pending clear and enable as registration. | `0x104908` / `0x104a10`, `0x104b20` / `0x104c28` | — |
| 3 | Read `v = CMU+0x1e0` once, store `v & ~0x492`, then `v & ~0x20492`. Release IOMUX. | `0x104b28/3c/40` / `0x104c30/44/48`, unlock `0x114706` / `0x11498a` | IOMUX |
| 4 | Set `CMU+0x194[10]`. The DSP clears the request byte and then the grant after WAITI. | `0x104b98` / `0x104ca0`, DSP `+0xe65af–0xe65e3` | IRQ |

The DSP publishes its four wake masks, request and zero companion before the two sleep-control stores
(`+0xe6525–0xe6580`, same DSP image in both versions). It then rings IRQ 78 and enters WAITI.
The mode-0/1 wake path leaves the RAM retention selection programmed. The AP handler returns immediately
after setting the grant.

| Surrounding operation | Stock finding and R8 behavior |
|---|---|
| Stop from retained sleep | Stock `dsp_close` (`0x1059dbb0` / `0x104c8e08`) takes the same path awake or asleep. It forces AXI idle and asserts reset via `0x103df4` / `0x103efc`, then executes the clock and reset stores in the D1-T stop table. It never calls the wake handler. Deregistration masks IRQ 78, masks IRQ 7, zeroes just the request byte, executes a DSB, and clears the grant under IOMUX (`0x10614e–6a` / `0x10628e–aa`). AXI release, doorbell clears and island/bank shutdown follow (`0x103e2c–40` / `0x103f34–48`, `0x10195400` both). There is no software store to `CMU+0x1e0` on this path. R8 follows that reset sequence, detaches both vectors and fences handlers from stop entry. Image 210 on the glasses showed what the field does: `0092f492` asleep, `0002f492` after the reset (the reset drops the status `0x900000` alone), `0092f492` again with the island off. The HiFi4's controls `0x20492` stay set after a stop from sleep, in the stock as in ours. Up to image 210 R8's stop readback required the field clear; that term came from the host model, not from the stock, and failed on the glasses (`stop-readback`). It is removed (D1-B). The host model now behaves as the glasses did. |
| Start after a stop from sleep | In both stock versions the only stores to the HiFi4's field of `CMU+0x1e0` are the IRQ 7 handler's (`0x104b3c`, `0x104b40` / `0x104c44`, `0x104c48`). The other stores at that offset are APC1's handler (`0x1060ae/b2` in 1.0.7.22, bits `0x924` and `0x40924`) and the AP's own `0x249` (`0x12eddc` in 1.0.7.22). The HiFi4 image holds the address once (literal at file offset `0xe64b8`, the sleep-arm routine): its boot does not clear the field. The stock opens its DSP once per boot from a field of zero (ROMFS `rptun start /dev/rptun/audio`; no `rptun stop` in the image). Where it lets a HiFi4 run again in the same boot, the IRQ 7 handler for a non-retained request (`request & 0x7e`), the two clearing stores precede the reset pulse and the release (`0x104b52–86` / `0x104c56–8e`: `CMU+0x20 \|= 0x0c000000`, `CMU+0x10 = CMU+0x48 = 0x0c000000`, `CMU+0x20 &= ~0x0c000000`, `AON+0xcc = 0x400`). R8 makes the same two stores in the sleep registration of a start, CPU in reset, IOMUX held, only when `0x20492` is set (deviation 5). A first start reads the field clear and stores nothing; its trace equals the stock's. |
| IPC send while asleep | The stock send publishes the AP-local record and producer cursor, reads back the cursor, executes DSB and rings `CMU+0x90 = 8` (`0x105bdb14` / `0x104e91bc`, store `0x105b2238` / `0x104dd6f8`). The separate panic notification has an explicit delayed wake (`0x12bd7c` / `0x12c474`). Before D1-A, R8 could write the HiFi4 TCM mirror of ring 0 before publishing an ordinary send. D1-A confines outbound messages to ring 1 and AP-local records, then lets IRQ 7 service the wake. A send with ring space completes on publication. |
| IRQ 79 completion | Stock compares the physical cursors on completion and kicks again if the peer left records unread (`0x105bd43a–54` / `0x104e8ae2–fc`). R8 validates the consumer index and uses its own producer index. A newly published coalesced record already rings the doorbell. Otherwise IRQ 79 repeats the kick if records remain. |
| Ladder waits | Resource publication at rung 6 follows the launch kick. Rung 8 bind follows the virtqueue doorbell and can wake a parked DSP. Rung 9 readiness and rung 10's observation can also depend on a peer timer or an already queued IPC exchange. The existing 10,010 ms and 1,000 ms waits allow the IRQ handlers to run and retain their peer-error checks. Rung 10 treats no unsolicited message by its deadline as an observation. |
| SMF waits | Add, Remove, GET/SET, FIFO allocate/free and codec event waits use the same IPC. Add/Remove and allocation replies, GET replies and subsequent device events can depend on a doorbell wake. The 1 s reply and codec waits poll at 5 ms, with 2 ms polls for allocation. Frame waits depend on DSP progress and its own scheduled sources. The exact wake routing and MMIO accessibility during retained sleep still require silicon evidence. |

## HiFi4 memory while the HiFi4 may sleep

In the stock exchange two HiFi4 votes cover accesses from the AP. A physical TX record sets sleep bit 5 in
the DSP (`+0xe7306–0xe7355`). TX completion clears it after the AP's ACK and drain
(`+0xe6b68–0xe6bb3`). The DSP separately sets rptun sleep bit 6 on ring-0 TX notify
(`+0x144d72–0x144da7`, `+0x145a44`). It clears that vote when the AP's return kick arrives and
`count - uint16(avail.idx - used.idx)` reaches zero (`+0x14545a–0x1454e9`, `+0x145a6c`).
The stock AP channel config `+0xc=0` means it takes no physical TX busy vote of its own.
The DSP wake masks include controller enable words and directly mapped Xtensa lines
(`+0xe6814`, `+0x13cffc–0x13d057`). That includes timer IRQ 70 through the controller,
even though its mapping table entry is Xtensa line 8.

Stock IRQ 76 enters via `0x105b22a0 / 0x104dd760` and the generic wrapper
`0x105bdc48 / 0x104e92f0`. The channel handler `0x105bd210 / 0x104e88b8` checks pending and clears the
data doorbell first (`CMU+0x94 = 0x200` at `0x105b22de / 0x104dd79e`, with readback).
It loads `a4` on a cache miss, reads the channel geometry and cursor pair, reads the record and invokes the
rptun callback. It then stores the consumer, rereads the producer and repeats for a newly published record
(`0x105bd312/314 / 0x104e89ba/bc`). It ACKs only after the last producer read
(`CMU+0x90 = 1` at `0x105b2264 / 0x104dd724`). Clearing before the final producer read preserves
a fresh data doorbell if publication races the end of the drain.

R8 keeps the stock IRQ 78/7 exchange. The transport copies each validated RX buffer to AP memory before
the physical ACK. Returns stay private until they can be published before their ring-0 kick.
The TCM guard covers the DRAM and IRAM windows in both AP-bus and HiFi4-local forms. ICS and tunnel
records use the shared aperture, and ring 1 uses AP DTCM.

The guard masks local interrupts, takes AON semaphore 0 at `0x40080100` with a 100 µs bound,
and requires powered, released and outside stop, `CMU+0x1e0 & 0x920492 == 0` and a zero
`0x212fffe9` request. The DSP posts the byte before it takes
the same semaphore for the two sleep-arm stores (`+0xe654b–0xe656f`). While R8 holds the semaphore the DSP
can post a request and spin awake, but cannot arm sleep. The request byte also covers the
interval after the wake handler clears the clock controls and before the DSP finishes resume: the DSP zeroes it
only once it runs again and has seen the doorbell acknowledged (`+0xe6583–0xe65b2`). The wake grant
`CMU+0x194[10]` is deliberately not a condition. The DSP retires it right after the request byte
(`+0xe65cd`), and nothing waits for it; if R8's IRQ 7 handler (priority `0xa0`) is preempted between its
clock-control stores and its grant store, the grant lands after the DSP's clear and stays set, with the DSP
awake, until the next wake. A guard that tested it would acknowledge that DSP's records unread (host case
`tcm-grant-late`, and the mutation that puts the test back). R8 executes
DSB before releasing the semaphore and restoring local interrupts. The section budget is about 100 µs
with bounded pieces for copies. Callers leave the section before logging, waiting or waking a thread.
The predicate follows the observed software protocol. Silicon port visibility at that predicate remains unmeasured.

| R8 site | TCM access and refusal behavior |
|---|---|
| IRQ 76 | Guard the peer control, list, records, cursor updates and ring-0 used entries, descriptors and payload. Clear and ACK an unread stale or spurious interrupt. |
| Ring-0 return | Publish only a nonempty private batch, up to eight buffers per section. Complete the stores before the kick. A refusal retries next tick and latches `tcm-asleep` after 2 s. |
| Ring-1 send and IRQ 79 | AP DTCM, shared configuration and MMIO. The ordinary doorbell is a wake source. |
| Launch | Release and delay, then guard the `a0` store and read-back, followed by DA publication, ring clears and the ring-0 seed. Clear ring 0 and its pool in up to 512-byte pieces. Each refused section gets three attempts spaced by 1 ms. |
| Stop | Gate IRQ and worker activity, leave both pointer words alone, then idle, reset and isolate. The HiFi4 boot rewrites `a4` and the AP republishes `a0` during the next launch. |
| Recorder FIFO and direct payload | Log the reported address, size and memory kind from the pointer. Guard the FIFO metadata, cursor stores and TCM payload in pieces of up to 512 bytes. A refusal yields no data in that poll. |
| Dumps and probes | Read up to 32 bytes per guarded dump line. Emit `unavailable=asleep` for a refused line and `asleep` for a refused control or DRAM probe. |

## Known deviations from the stock (HiFi4 path)

The first four rows describe the D1-S policy. Rows 5 and 6 follow from image 210, rows 7 to 14 from the capture audit after image 211 (part 16), rows 15 to 17 from image 212 (parts 17 and 18), row 18 from image 213 (part 19), rows 19 to 22 and the changes to 15 to 18 from the second look before image 214 (part 20). Rows 23 to 27 belong to the serve step of image 215, rows 28 and 29 to image 216, rows 30 to 32 to image 217. Audit rows follow in the order of Tables A and B.
Stock addresses are AP 1.0.4.12 / 1.0.7.22. A single address marked “both” is common to both.

| What | Stock (both versions) | Ours | Why | Cost or risk |
|---|---|---|---|---|
| 1. AP deep-sleep vote | CP vote 1 drops on sleep and returns on wake (`0x1049e4/0x104aec`, `0x104a9c/0x104ba4`). AP LPU selects peer modes, then reports the reached mode (`0x12e588/0x12ece4`, `0x12e2dc/0x12ea38`). | `SLEEP_DSP` stays held through retained sleep and wake. | Main-line peer-aware LPU admission and companion reporting are open. | Higher AP idle power. Joint sleep states are excluded while the DSP is up. |
| 2. Mode 4 and other non-retained requests | Gates/reset, PSC auto power-down and a four-tick wake callback, then restart on wake (`0x104cd2/0x104dda`, `0x12d94c/0x12e0a8`, `0x104a98/0x104ba0`). | Retain the fixed banks, mask both lines and hand `sleep-mode` to the worker for full stop. Next demand can start after a verified stop. | The verified idle caller requests modes 0 and 1. The full stop already owns isolation, reset and reinitialization. | Loses the live peer session and adds the full startup cost on demand. |
| 3. IRQ IOMUX arbitration | Spins with interrupts masked (`0x114330/0x1145b4`). | Bounded at 1 ms by the 6 MHz counter, with the slow counter (18 ticks of 16,384 Hz) as a second deadline. Up to image 212 the second bound was a count of 6000 reads, which ends sooner at a higher core clock; from 213 it is time. `sleep-lock` or `wake-lock` masks the relevant lines and hands off to the worker. | Bound the ISR even if the peer holds the semaphore. | A prolonged lock hold can stop the peer. The bound needs one of the two counters running and MMIO completing. |
| 4. Malformed status or request | Asserts on a partial sleep status or invalid request flag (`0x104c14/0x104d1c`, `0x104acc/0x104bd4`). | Latches `sleep-status`, `sleep-request` or `wake-request` and lets the worker attempt a stop. | Keep the AP running and record the fault. | Peer service ends. A failed hardware stop can block codec reuse. |
| 5. HiFi4 sleep field before a second start | One open per boot from a field of zero. The stop stores nothing in `CMU+0x1e0`. A HiFi4 that runs again in the same boot gets `v & ~0x492`, then `v & ~0x20492` before its reset and release, in the IRQ 7 handler (`0x104b3c–86/0x104c44–8e`). | The same two stores from one read in the sleep registration of a start, under IOMUX with the CPU in reset, only when `0x20492` is set. | R8 starts again after a stop: mode 4 (deviation 2), a link error, the idle stop (deviation 6), a trial's second ladder. Image 210 showed that the field survives the stop; without the clear the guard of D1-A refuses the launch. | None for a first start (no store). A second start in one boot has not run on the glasses before image 211. |
| 6. Stop when idle, start on demand | The DSP starts at boot and stays up; the HiFi4 sleeps by itself between uses (retained sleep, seen on the glasses in image 210). | Boot qualification stops it after 1 s. The service stops it `DSP_HOLD_SECONDS` (5 s) after the last close and starts it at the next open (`--dsp-hold -1` keeps it up). | My design of D3. It is not derived from the stock and no stock behaviour needs it. | Every use after an idle period pays a full start, and each one is a restart from sleep. To be taken out of the product path before a `--dsp` image is proposed: one start, then keep, as the stock. The trial image's steps do not use it. |
| 7. Waits before the licence exchange | The source Add is sent and the challenge Get follows at once; neither the Add answer nor the Device start is awaited (part 16 §4; Start `0x108ad708 / 0x1095dab8`). | Up to 1 s for `0x091`, then up to 1 s for the codec to run. | Each failure has its own rung. | Both passed on the glasses in image 211 (253 ms). A slower start would end here where the stock goes on. |
| 8. First-frame limit, frame watchdog | No fatal limit: the 500 ms media wait is logged and the reader sleeps on an empty FIFO (`0x10561ea4 / 0x1048ce74`, `0x10562e1c / 0x1048ddec`). | 3 s for the first frame; later 500 ms without a frame ends the capture (service: Alone). | A trial step needs an end; the service must notice a dead stream. | Ours, not the stock's. Not yet seen on the glasses. |
| 9. Notify subtype 3 | `StreamClient::Notify` `0x1056e53c / 0x1049950c` calls `StopWithSeqNO` `0x1056e4c8 / 0x10499498` on a matching sequence and the callbacks for every subtype. | Logged as `D2 event`, no stop. | No producer of subtype 3 was found for a continuous mode-4 capture. | A stream that the HiFi4 ends by itself is noticed only by the watchdog. |
| 10. Local sink graph | A CPU-1 Add for `0x12` with a `src-shm` reader; the start waits for both Add answers (`0x108ab53c / 0x1095b384`, `0x1056ebcc / 0x10499b9c`); the local close sends the Free. | The AP reads the FIFO itself: one Add answer, allocation from our own open, Free after the sink Remove. | R8 has no SMF graph on the AP. | The order of allocation, remote Add and Free differs from the stock's. |
| 11. Job, hooks, config service | `StreamClient::Job` `0x1056f894 / 0x1049a864`; hook client and server `0x1055fdf4 / 0x1048adc4`, `0x10560410 / 0x1048b3e0`; `MsgClient::Process` `0x10561a3c / 0x1048ca0c`. | Job taken and logged; `0x031/0x033` taken; hook and config requests are logged as unknown and dropped. | None is needed for a mode-4 capture by the stock's code. | A HiFi4 that asks for a hook gets no answer. |
| 12. Stricter receive and FIFO checks | The stock trusts lengths, echoed pointers and FIFO metadata (part 16 §5). | Exact lengths, echoes, address windows and extents are checked; a refusal ends the capture with a line that says what was seen. | They keep the AP from reading or writing a wrong address. | A real layout that differs from the read one ends a capture until it is read from that line. |
| 13. Waits in the stop | Removes and Free are sent without waiting (`0x1056ec98 / 0x10499c68`). | Each Remove answer and the codec stop are awaited (1 s each). | The DSP is stopped or reused only after a verified capture stop. | A missing answer makes the stop fail where the stock goes on. |
| 14. Licence event | 1.0.7.22 records local event `0x1812` on a nonzero status (`0x10515b38`). | One log line. | R8 has no event log. | None on the wire. |
| 15. A refused clock request | The stock's request cannot fail: `hal_sysfreq_req` `0x114744 / 0x1149c8` returns 0 even when its PLL poll expires, and has no check of the rail (part 18 §1). | The frequency service refuses when the rail, the PLL words, the PLL lock or a readback does not qualify; the level stays where it was. From 214 the request that can be refused is the hold before a start (deviation 19): the start ends before rung 1, nothing of the HiFi4 touched (service: Alone). Under the hold the recorder's request is a tie and changes nothing. | No core is run at the high clock on a supply that was not verified. The source of the check is a reading on the glasses at that moment, not the host model. | Where the stock goes on, ours reports and stops. A qualification that is too strict costs the DSP path until it is read from the log. |
| 16. When the clock request is given back | With the stop, after its Removes are sent, without waiting (`0x108ab9e6–ea / 0x1095b866–6a`). | After the Remove answers and the codec stop (deviation 13); after a failed start or stop, when the DSP is released. | One owner of the request through the whole teardown. | The recorder's vote is held some hundred milliseconds longer, and until the DSP stop after a failed capture stop. From 214 it decides no level: the hold does (deviation 19). |
| 17. `"sysfreq":0` on the trial's capture and ladder commands | — | Trial builds only. On a capture: no request and no release for that command. On a ladder (from 214): that start takes no hold, and a capture after it is skipped too. | An A/B of the pace on the glasses in one flash: the low arm is in the stream before any switch. | None outside a trial image; every other start takes the hold. |
| 18. The digital buck stays at BOOT2's setting | The AP applies its own target after BOOT2: buck active `0x75` at row 4 (`pmu_dig_set_volt` `0x10f01c / 0x10f184`; no floor in the AP's last step, `0x1139d4 / 0x113c58`). | PMU `0x46 = 0x4c84`, `0x74[7:0] = 0x84` as BOOT2 leaves them (its floor for type 6); the other rail fields equal the stock's row 4. Nothing of ours writes the rail. | A rail change belongs to a boot-time item of the main line, not to a capture. | The buck sits above the stock's row 4, the row its live vote word `0x01000810` selects at every level: some efficiency lost. Only row 2 (`0x91`) is above `0x84`, and none of its votes is in the live word. The stock's own PMU words are calculated (and reproduced by running its step in Unicorn), not yet measured. |
| 19. Who holds the level while the HiFi4 runs | Users `0x0f` (DVFS), `0x14`, `0x1a`, `0x2a` stand at `0x13` in every live sample of 1.0.4.12 (folded, idle, stream, after); the AP starts the HiFi4 at that level and the recorder's request is a tie (`0x1147bc / 0x114a40`). How the stock's level moves while it idles awake was not sampled. | R8's AP idles at BOOT2's `0x0b`. A vote of ours (`SYSFREQ_USER_DSP`, `0x3e`) takes `0x13` first in every start and gives it back after stop part 6 has read back good. | The HiFi4 must run at the stock's level from its first instruction and never see the selector move. Raising R8's idle level is a later item of the main line. | Two mux switches for every start and stop (with deviation 6, for every use after an idle period). The AP at 192 MHz while the DSP is up. AP deep sleep is excluded meanwhile, as under deviation 1. |
| 20. The recorder's vote only under the hold | Always asked (`0x108ab59a / 0x1095b3f4`). | Skipped, with its line, when the hold is not in force (the trial's low arm). | A request without the hold would be an edge under a running HiFi4, which the stock never makes. | None in a product image: every start takes the hold or ends. |
| 21. A failed stop keeps the level | The stock does not stop its HiFi4 in ordinary life (deviation 6), so it has no such case. | After a stop that ends with a fault, or a lowering that fails, the hold stays until the next boot. | The level is never lowered under a HiFi4 that may still run. | `0x13` and no AP deep sleep until a reboot, after a fault that already ends the DSP path. |
| 22. A pause before the switch, trial builds only | — | 300 ms between the hold's request line and the request. | The line must be out over the link before the switch, so that a freeze at the switch can be told from a refusal. | None outside a trial image. |
| 23. The phone's stream from the HiFi4 as a trial step | The AP's reader takes the recorder's FIFO for as long as the app's stream is open (the reader of row 8, `0x10561ea4 / 0x1048ce74`, `0x10562e1c / 0x1048ddec`). | Trial builds only: the step `serve` holds a graph for a window of at most 120 s (from image 217 the graph the phone's open asks for: row 30), a queue of 8 packets (24 with two channels from image 216, 12 or 8 at the longer packets of image 217: 480 ms of sound every way) stands between the trial worker and the stream thread, and at the window's end the graph is removed and Alone takes a stream that is still open. | In a trial image every HiFi4 operation is a step that the stream shows; the service build's on-demand path is a later image. | None in a product image. In the trial the phone's stream changes its source at the window's end. |
| 24. No Alone after an unverified removal | The stock has one owner of the codec and removes its streams without waiting (row 13). | A failed Remove sets a latch; Alone and every later capture or serve are refused until the `stop` step has verified the HiFi4's stop. A plain phone open then gets no event (as in firmware 107). | Two owners of the codec must never overlap. Our own design, shown in the host model only. | The phone has no microphone until the stop. It cannot end a HiFi4 sequence: it only refuses the phone. |
| 25. Bounds on the stream thread's waits | — (one thread model does not exist in the stock in this form). | 7 s for a step to end before an open is refused, 1 s for the announcing line, the window's seconds plus 10 s for an attached reader. | A stuck trial worker must not take the microphone thread with it. Our own design, host model only. | An open inside a removal that takes longer than 7 s is refused and logged; the HiFi4 sequence goes on. |
| 26. A pause inside the serve window | The 500 ms media wait is logged and the reader goes on (as row 8). | The same: counted (`waits`), the first 8 logged, the window goes on. The capture step keeps row 8's fatal limit. | A limit of ours must not cut a listening window the glasses have not shown yet. | A HiFi4 that stops sending keeps the window open to its time end. |
| 27. Pickup and levels while serving | The stock sets the pickup mode on the running two-channel graph (modes 2 and 3 of stream `0x1c`). | 215 one channel, 216 two channels in the mode the step was started with, 217 the kind, mode and rate the phone's open asks for (set at the start made for that open): a pickup change on the running graph is ignored with a line while the packets' field 6 follows the request, no levels of our own. | One theme per image; the Mode Set on a running graph is a later image. | The phone's pickup setting has no effect during the window, and a change asked on a running stream is labelled as done though it is not. |
| 28. Frame content in a two-channel serve window | The stock trusts the frame (row 12). | In a two-channel serve window a frame inside the FIFO of another size is counted and dropped, and one of the right size with another Opus header is counted and, from image 217, handed on to the phone (until 216 dropped as well); the window goes on; the address checks stay fatal, and an odd frame outside the FIFO is refused. Elsewhere row 12 holds. | Our reader has not met the stereo recorder's descriptors; a check of ours must not end a first listening window on its first frame. | A size that differs gives a silent window and the sizes in the log; a header that differs reaches the phone's decoder, with the TOC (and the count byte of a code-3 packet) in the log. |
| 29. Mode Set at every two-channel start | The setter sends nothing for an unchanged mode (`0x10555d44`: "mode is same"); a second recording in the same mode gets the mode from the shared byte alone. | `source_start` forgets the mode at each start, so every two-channel start sends the Set before its Add. | Written so with the service half; the first two-channel start after a boot, which is what a trial runs, is the stock's exchange; in 217 every two-channel start follows a one-channel start (mode 4) or asks for another pickup, which is a change of mode for the stock's setter too. Left as it is in 216 to keep the `--dsp` image's bytes. | A repeated Set of the same value: none known. |
| 30. A change of graph waits for the verified stop | The stock AP (1.0.4.12; not re-read in 1.0.7.22) runs one recording at a time and does not wait: a two-channel close only queues a message for its record thread, a one-channel open runs at once, and when the old recording still runs the new start fails (`smf_media_graph_start`, `0x108accd4`), the call still answers 0 and the stream stays mute until a close and a new open (lens-native `firmware/docs/MIC-MODES.md` §12.12, seen on the bench). | Trial builds, from image 217: a phone open that asks for another graph than the one in force (the other kind, or another pickup with two channels) makes the trial worker remove the running graph with the verification of row 24, start the asked one and take its first frame; then the open attaches. `why=channels` is gone. | The app opens one channel at connect and two channels only for a recording; a window fixed to one kind ended on the first open (image 216). Two graphs must never overlap, and a stream must never stay mute: the app refuses further opens after about 23 s without packets. | No sound for the time of a switch (a start and a stop took 208 ms together in 216's log; a switch itself has run in the host model only). The mode is set as at every start (row 29). |
| 31. The open waits for the switch | — (the stock's open does not wait: row 30). | The stream thread waits inside the open for at most 4 s. After that the open takes the way to Alone, which cancels the worker's waits and ends the window (`why=phone`); a switch the worker is still in stays the worker's until it ends, and no open attaches meanwhile. | A stuck trial worker must not take the microphone thread with it (as row 25), and an open must never attach to a graph that is being replaced. Our own design, host model only. | A switch that takes longer than 4 s ends the listening window; the phone still gets its stream, from Alone. |
| 32. The app's rate on the HiFi4 path | The stock's own recorder always uses its stereo preset (`br=#96000,dms=#200`, 50 packets a second). The rate is ours: revisions 107 to 111 (our module on the stock firmware) add the recorder with `br=#48000,dms=#400` or `br=#32000,dms=#600` when the app asks rate 1 or 2, the HiFi4 program being the stock's. | Trial builds from image 217 do the same in the serve window and answer OPTIONS with the rate in force. The non-trial `--dsp` build still adds the preset and answers rate 0 whatever is asked. | The app asks rate 2 because 50 packets a second did not fit the stock-based link; R8's link has carried 16.7 a second for minutes and 50 for no longer than a second. The product path follows once the glasses have shown rate 2 on R8. | Trial: a two-channel recorder with values the stock AP never sends, shown on these glasses by revisions 107 to 111 only. Product path: three times the packets the app asked for, on a link not shown to carry them. |
| A. Early supply, clocks, PSRAM | `0x10196384` and `0x1019069c` both, PSRAM init `0x10ada8/0x10af10`. | Inherit BOOT2 and use R8's analog/PSRAM policy on configured paths. | AP bring-up owns global rails and clocks. | DSP release operating point and rail margin remain unknown. |
| A. System CMU and LPU startup | `0x10195b40`, `0x10195b68–70` and `0x101959f4` both. | R8 startup inherits much of BOOT2's state. Early DSP DMA selectors are main line, asked. | AP initialization is outside this DSP change. | Early DMA routing and LPU state can differ. |
| A. Main-module sleep defaults and TCM decode | `0x10195dd0`, `0x10195818` and `0x10195878` both. BOOT2 `0x1004591e–54`. | Inherit the matching selectors from the checked BOOT2 handoff. | BOOT2 supplies the TCM decode. | An alternate warm handoff may deliver different state. |
| A. Shared-RAM ownership and boot clear | `0x10195d70/dbc/dc6/d30` both, BOOT2 `0x10045848/888/8d4/8e2`. | Inherit block 0 ownership and its clear. BT/BTH handle their own fields. | The HiFi4 shared sleep mask is zero. | Exact radio, tunnel and ICS block boundaries are unknown. |
| A. PSC defaults and unused bank shutdown | `0x101954a0`, `0x101954f8`, `0x10195502` and `0x1019550e–32` both. BOOT2 `0x100450f0` and `0x10045060`. | AP-wide shutdown of unused banks and shared block 0 mode 2 are main line, asked. | AP startup owns the other banks and shared-block policy. | Unused banks keep loader settings. Current draw and shared visibility are unresolved. |
| A. Initialize AP, APC1 and HiFi4 retention policy | `0x101960a6`, `0x1019563a/628`, `0x101955c0/5f4/590` both. | D1-S adds the HiFi4 group-4 retention stores. Global bitmap and APC1 policy stay open. | R8 updates only its assigned group. | Other groups rely on their owners and inherited settings. |
| A. AP wake vector for LPU power-down | `0x101960a4`, `0x10196090` and `0x101900d0` both, restore `0x12f59c/0x12fcf4`. | Standard AP vectors. | R8 does not implement AP LPU power-down return. | AP mode-4 restoration is unavailable. |
| A. Boot zero of sleep mailboxes | `0x101960c4/c8` both, BOOT2 `0x10045bd6/da`. | Inherit BOOT2's zeroing. D1-S fixes stop to zero the DSP request. | Stock open itself makes no mailbox writes. | Alternate handoff could leave stale bytes. |
| A. Boot registration and when the peer starts | `0x10879480/0x10925628` → `0x12bfcc/0x12c6c4`, ROMFS `+0x3217fc/+0x2aeeb8`, SMF restart `0x1054ecb0/0x10479c7c`. | Boot qualification plus demand start. BTH has a separate rendezvous. | R8 qualifies the DSP before serving live capture. | First start and restart depend on the local ladder. |
| A. Stage DSP libraries | `0x108dcf14/0x10996064`, reader `0x108dcdf0/0x10995f40`. | Embed checked DLLs, stage before release and zero gaps. | Avoid writing NAND and verify staging. | Mixed-library behavior outside supported requests is unknown. |
| A. Open guard, image copy and checks | `0x1059da14/0x104c8c6c` and `0x11453c/0x1147c0`. | 0x1f0000 NOR bytes, zero tail, write-through plus DSB, uncached CRC and boundary guards. | Limit reads to the NOR decode and verify the copy. | Stock tail bytes and their DSP consumers are unknown. |
| A. Open system and DSP RAM banks | `0x10195330` both, `0x113b6c/0x113df0`, `0x113cec/0x113f70`, `0x1140d8/0x11435c`. | Same group-4 stores, bounded lock and no global bitmap. | Keep other bank owners' live fields intact. | Whole-system recomputation can differ when another peer transitions. |
| A. Open PSC island | `0x10195330` both, delay `0x114918/0x114b9c`. | Same stores and 16-tick wait, with a 2 ms ceiling. | Bound startup when the slow tick fails. | An absent or delayed tick can refuse release. |
| A. Register IRQ 78 and mask IRQ 7 | `0x106118/0x106258`, `0x104a40/0x104b48`, `0x104904/0x104a0c`. | D1-S removes the extra NVIC clears and matches the attach, byte priority, clear and enable order. The start IOMUX acquire remains bounded. | Match the stock line sequence and bound startup. | Lock failure can refuse release. |
| A. CP and in-flight TX votes | `0x104a9c/0x104ba4`, `0x1049e4/0x104aec`, `0x105bd1dc/0x104e8884`. | Blanket AP hold per deviation 1. DSP IPC user 5 is inactive in both. | Shared AP deep-sleep admission is open. | Higher idle power. |
| A. CPU vector, reset and release | `0x103eb4/0x103fbc`, `0x103ef0/0x103ff8`, delay `0x1057b214/0x104a648c`. | Same stores, added reset polarity readbacks and local timed sleep. | Verify subsequent reset when the readback has meaning. | Scheduling delay and silicon readback semantics can differ. |
| A. Watchdog IRQ 12 attach and open state | `0x1059db20–3e/0x104c8d78–96`. | Clear pending before final CPU start stores and record released state locally. | Existing release and watchdog bookkeeping. | Slightly different early watchdog window. |
| A. Open physical IPC, IRQ 76/79 | Open writes and reads back `a0` (`0x105bd7a4` and `0x105bd8d2` / `0x104e8e4c` and `0x104e8f7a`). First RX lookup dereferences `a4` (`0x105bd280 / 0x104e8928`). | Prepare local SMF and slot before release. Open uses private controls and a different attach order. D1-A guards the `a0` store and read-back. | The AP validates and mirrors the wire rings. | Ordering can matter if the peer rings during publication. |
| A. Attach inventory | Stock channel-0 descriptor `0x18299620/0x181de308`, IPC wrapper via `0x12ff38/0x133688`. IRQ 7 arm `0x104a6c/0x104b74` and mode-4 timer `0x104a98/0x104ba0`. | D1-S adds IRQ 7. Mode-4 timer is covered by deviation 2. | Only channel 0 and retained DSP modes are implemented. | No in-place mode-4 restart. |
| A. Publish and validate resource table | `0x12bfcc/0x12c6c4`, `0x10549054/0x1047400c`, `0x105494a0/0x10474458`. | Validate windows and geometry, own private rings, use immediate first check and omit stock trace mapping. | Keep unvalidated peer records out of OpenAMP. | Can reject otherwise usable geometry and owns mirrored-ring progress. |
| A. Initial kick and ordinary wire TX | `0x12beb4/0x12c5ac`, `0x105bdb14/0x104e91bc`, `0x10548f9e/0x10473f56`. | Own producer index, private staging and coalesced kicks for full-ring backpressure. | Bound the AP work and keep queue indexing private. | A coalesced kick can delay virtqueue progress. |
| A. IRQ 76 RX | `0x105bdc48/0x104e92f0` and `0x105bd210/0x104e88b8`. | SAME order. Clear data first, validate and drain, reread the producer, then ACK. | The physical TX vote protects accesses through the ACK. | Local copies and short guards add IRQ work. |
| HiFi4 TCM guard | Ordinary stock TCM sites use the transport's votes and ordering. | EXTRA. AON semaphore 0 and the sleep-state predicate protect every R8 TCM access. | The 208 and 209 failures required the owner's key reset. A software deadline cannot recover a stalled load. | Sections of up to about 100 µs mask AP IRQs. The HiFi4 spins if it needs the semaphore meanwhile. A refused RX is acknowledged unread. |
| Ring-0 return bound | The DSP's outstanding rptun credit holds its vote through the return kick. | Retry refusals each tick. After 2 s, latch `tcm-asleep` and let the audio service stop the DSP and fall back to Alone. | Preserve locally queued credits while the peer can still resume. | Persistent refusal ends the DSP session. |
| Ring-0 return timing | LIKELY: the stock's rptun thread returns a received buffer to ring 0 and kicks in the same pass, as the OpenAMP receive path it is built on does (`rpmsg_virtio_return_buffer`, then `virtqueue_kick`); the AP's kick store is `0x12beb4/0x12c5ac`. Not re-read instruction by instruction in the stock image. | R8 queues the return privately and publishes it from the 1 ms tick once the rptun thread rests (up to eight buffers per guarded section), then kicks. | One place writes ring 0, always with a buffer to return and inside a guarded section. | A return reaches the DSP 1 to 2 ms later; the DSP stays awake for that long (its rptun vote). |
| A. IRQ 79 TX completion | `0x105bd378/0x104e8a20`, repeat rule `0x105bd43a–54/0x104e8ae2–fc`. | D1-S removes the missing repeat kick, using validated cursors. Coalescing, the private producer and link-error handling stay. | Recover partial drains while keeping cursor validation. | No host partial-ACK stall. Live race timing remains unmeasured. |
| A. DSP early DMA selectors | `0x10195aac` both and DSP `+0xe5ba0/ba8/bb0/bc9`. | AP seed main line, asked. | AP startup owns the four selectors. | BOOT2 routing persists until DSP convergence. |
| A. SMF name service and private messages | `0x1054f804/0x1047a7d0`, `0x1054f394/0x1047a360`, `0x1054f5e4/0x1047a5b0` and `0x1054f668/0x1047a634`. | Validate the ICS pointer and bind the supported peer. Peer brokerage and disconnect are absent. | Current service scope is capture. | Cross-core graph dependencies remain unverified. |
| A. ICS publish and wait | `0x1054dbd0/0x10478b88`, `0x1056b708/0x104966d8`, `0x1054dd30/0x10478ce8`. | Publish the AP subset and require bind and CPU 4 ready within their bounds. | Qualification treats missing readiness as a failure. | A readiness difference can refuse start, and an unretired bus load can block a software deadline. |
| A. Capture performance vote | `0x108ab53c/0x1095b384`; request `hal_sysfreq_req(0x1d, 0x13)` at `0x108ab59a–9e / 0x1095b3f4–f8`, release `0x108ab9e6–ea / 0x1095b866–6a`, rollback `0x108ab5ea–ee / 0x1095b45a–5e`. | From 213: asked before the source Add and given back after the stop, through the main line's `bsp/sysfreq.c` (section D2-D, deviations 15 to 17). Up to 212 it was never asked. From 214 the level is taken before the HiFi4 starts (deviations 19 to 21) and this request is the stock's tie. | — | Up to 2026-12-11 this row said "less AP timing margin at lower frequency". That was wrong: the HiFi4 and the second M55 decode the same selector `CMU+0x60`, and the capture of image 212 ran at 52 to 54 % of real time. |
| A. Source Add and codec owner | `0x108ac0a8/0x1095c014`, `0x1056f8a8/0x1049a878`, owner wait `0x1054e594/0x10479560`. | Open, List C 7. Local codec ownership and a wait order for 1c/1d. | Retain current codec interlock and supported source scope. | Shared codec readiness or unsupported source configuration can prevent capture. |
| A. Authorize processed source | `0x106111e8/0x10555e78`, `0x10611258/0x10555ee4`, `0x10550ac8/0x1047ba94`, `0x10550b9c/0x1047bb68`. | Same exchange for 1c/1d, with strict correlation, result checks and zero-fill. | Accept only the supported response. | Accepted stock status, padding or source modes can differ. |
| A. Recorder, allocation and FIFO drain | `0x108ab53c/0x1095b384`, `0x10562b80/0x1048db50`, `0x10561fac/0x1048cf7c`, `0x108ac5a8/0x1095c504`. | AP-owned checked FIFO setup and direct delivery. | Keep the FIFO inside validated windows and use local delivery. | Burst latency, live headed Opus details and failure outcomes can differ. |
| A. Pickup, competing media and BTH requests | `0x1061111c/0x10555d44`, `0x108dd5ec/0x1088b368`, `0x108ae31c/0x1095e814`, `0x108ae4ec/0x1095e9e0`. | One local capture delivery and separately scoped BTH service. | Product focus and HiFi4 Ready wake graphs are outside D1-S. | Stock media coexistence is unavailable. |
| A. Other SMF graphs | `0x1056e864/0x10499834`, `0x1056ec98/0x10499c68`, `0x108aa6b8/0x1095ad60`, `0x108ae0cc/0x1095e57c`. | Capture subset only. | Other playback, bridge and call graphs are outside current scope. | Those routes cannot open through this service. |
| A. Other peer control and notifications | `0x1056d7f4/0x104987c4`, `0x1056e53c/0x1049950c`, `0x108ad7c4/0x1095dbe8`, `0x10560cd4/0x1048bca4`. | Serve capture traffic and reject unsupported requests. | Limit the accepted control surface to known graphs. | Untraced requests could affect a real session. |
| A. SMF background traffic | `0x10560ba4/0x1048bb74`, `0x10560998/0x1048b968`, `0x1056beac/0x10496e7c`. | One RTC publication, no BGNotify, and a private ring return timer. | Scope to capture and account for returned private buffers. | Timer or worker latency can delay offers. A required heartbeat is unproven. |
| A. IRQ 78 admission | `0x104c14/0x104d1c`. | D1-S removes ACK-only behavior. Deviations 1, 3 and 4 cover the vote, lock and faults. | Match reset, pending, status and request validation while keeping AP service bounded. | Faults stop the peer, and silicon wake timing is unverified. |
| A. IRQ 78 retained modes | `0x105b2024/0x104dd4e4` and `0x104a6c/0x104b74`. | D1-S adds RAM retention and IRQ 7 arming. A global sleep bitmap is still absent. | The AP programs the DSP's one owned group directly. | Other groups keep their live policy. |
| A. IRQ 78 power-down branch | `0x105b1fc4/0x104dd484`, `0x104cd2/0x104dda`, `0x12d94c/0x12e0a8`. | Worker stops and later demand restarts, per deviation 2. | Bound and reuse the verified close path. | In-place mode-4 resume is unavailable. |
| A. IRQ 59 timer expiry | `0x105c16e4/0x104ecd8c`, `0x109ca0/0x109e08`, `0x105c1550/0x104ecbf8`, `0x104a98/0x104ba0`. | No mode-4 timer under deviation 2. | The full close uses the ordinary restart path. | Four-tick in-place wake is unavailable. |
| A. IRQ 7 wake | `0x104acc/0x104bd4` and mode-4 restore helper `0x105b2014/0x104dd4d4`. | D1-S adds the retained path. Deviations 1–4 cover policy and fault handling. | Resume state-preserving modes and keep the worker responsible for teardown. | Actual IRQ routing and first wake source remain unverified on silicon. |
| A. DSP WAITI return | DSP `+0xe6525–e6580` and `+0xe6583–e65e3`, identical image. | D1-S provides IRQ 78 ACK and IRQ 7 grant. The host models their hardware effects. | Let the installed DSP complete its own return. | The model cannot establish silicon isolation or ACK timing. |
| A. AP idle and bare WFI | `0x105daf0c/0x105069b8`, `0x12eb38/0x12f294`, `0x12f05c–62/0x12f7b8–be`. | Local idle admission and trial no-WFI control. | AP startup and policy are outside D1-S. | Idle admission differs. The 208 failure cause is unknown. |
| A. AP admitted LPU and wake masks | `0x12e588/0x12ece4`, AP banks `0x12db0c/0x12e268`, mode 4 `0x12e324/0x12ea80`. | Deviation 1. No peer-mode selection during the DSP hold. | Peer-aware AP sleep is a main-line change. | Higher idle power and no stock joint-mode coverage. |
| A. AP LPU companion report | `0x12e2dc/0x12ea38`, DSP companion store `0x12e318/0x12ea74`. | Deviation 1. D1-S also removes the AP stop-time companion clear. | No DSP-live AP LPU transition to report. | Any other DSP observer of the companion remains unverified. |
| A. AP LPU notifications and watchdog gating | `0x12eb38/0x12f294`, `0x12ef24/0x12f680`, `0x12f012/0x12f76e`, `0x103f9a/0x1040a2`. | Local watchdog and PM policy. No DSP IPC PM hook in either checked path. | AP sleep implementation owns watchdog clock policy. | Counts and reset behavior can differ in LPU. |
| A. AP watchdog initialization and feed | `0x105db4d0/0x10506f7c`, `0x108ba834/0x10969a40` and `0x105c1464/0x104ecb0c`. | Boot entry arms an 8 s default timeout and feeds on a worker quorum. | Local boot and timeout reporting policy. | Different expiry timing and reset behavior. |
| A. IRQ 12 HiFi4 watchdog | `0x1059d9e4/0x104c8c3c`. | Mask, clear and latch error, then the service may stop the DSP. | Preserve the AP and protect the codec. | Stop may fail against a crashed peer. |
| A. IPC crash/panic | `0x12bf7c–a2/0x12c674–9a` and `0x12aec6/0x12b5be`. | Latch peer error, mask IPC and attempt isolation. | Local fallback protects AP operation. | Faulted AXI or semaphore can trap an incomplete stop. |
| A. AP outbound panic | `0x12bd7c/0x12c474` and explicit wake `0x106184/0x1062c4`. | Local boot panic path. | Panic propagation is outside ordinary IPC and D1-S. | DSP state across AP panic or reboot is unknown. |
| A. Stream removal and PowerOff | `0x108acf84/0x1095cf60`, `0x1056ec98/0x10499c68`, `0x10560c60/0x1048bc30`, `0x10560b24/0x1048baf4`. | Recorder Remove, FIFO free, source Remove and codec stop plus local idle hold. | The local service owns its graph lifetime. | Stop time and interleaving with DSP and radio can differ. |
| A. Rptun close and endpoints | `0x12ac5e/0x12b356`, `0x10878032/0x109241da`, `0x12be04/0x12c4fc`, `0x105bd94c/0x104e8ff4`. | SAME handling of both TCM pointer words. R8 masks earlier, clears local pending, detaches the watchdog, fences the worker and retires private IDs. | Prevent old OpenAMP work from accessing released state. | A fence timeout disables restart. |
| A. Shutdown, reboot and abrupt exit | `0x108c53e4/0x109751d8` and `0x105c1d50/0x104ed3f8`. | Local AP reset path. | Boot recovery owns AP-wide reset. | Peer state after interrupted stop remains unverified. |
| A. Close AXI quiesce | `0x1059dbb0/0x104c8e08`, `0x103ae8/0x103bf0` and `0x103ddc/0x103ee4`. | Open, List C 6. Poll with existing bounds, stop at a fault and keep the AP alive. | Report incomplete shutdown and retain the codec interlock. | AXI force can remain set while the peer is powered. |
| A. Close reset and sleep deregistration | `0x103ddc/0x103ee4` and `0x10613c/0x10627c`. | D1-S removes pending clears, the DSP-bank guard and the extra companion clear. R8 detaches both vectors and fences running handlers. | Match mailbox stores and own teardown during an IRQ race. | Stop-time wake is suppressed and next attach clears stale NVIC pending. |
| A. Close AXI auto, doorbells and PSC | `0x103b68/0x103c70`, `0x103dd8/0x103ee0` and `0x10195400` both. | Same ordered group-4 MMIO subset, bounded waits and local fault policy. | Preserve other groups and bound teardown. | Interrupted stop and global bitmap state can differ. |
| A. Shared record clear, stop verification and restart | `0x12be04/0x12c4fc` and `0x12b574/0x12bc6c`. | Clear private/SMF state with existing fence, verify reset and banks, and check that HiFi4 CMU bits cleared. | Gate codec reuse and restart on verified stop. | Persistent status or control bits can refuse restart. Hardware clearing is unverified. |
| B. `CMU+0x194` grant and watchdog | Grant `0x104b98/0x104ca0`, clear `0x1049d8/0x104ae0`, watchdog `0x103f9a/0x1040a2` and `0x103fb8/0x1040c0`. | D1-S adds the wake grant. AP watchdog gating still follows the local policy. | AP LPU gating is outside this change. | Watchdog behavior may differ during AP LPU. |
| B. `CMU+0x1e0` | DSP clears `0x104b3c/0x104c44` and `0x104b40/0x104c48`, AP path `0x12e680/0x12eddc`. | D1-S adds the paired HiFi4 clears. AP bits are conditional on the local LPU path. | Preserve other bits and the AP hold. | Whole-chip LPU behavior can differ. |
| B. AP wake masks `CMU+0x84/+0x88/+0x1d4/+0x21c` | `0x12e696–a2/0x12edf2–fe`. | Optional local LPU only, blocked by the DSP hold. | Deviation 1. | No DSP-live AP LPU wake-mask behavior. |
| B. AP LPU clock and selector fields | `0x12e640–cc/0x12ed9c–0x12ee28` and `0x12e324/0x12ea80`. | BOOT2 baseline, optional local mode-1 path. | AP power policy is outside D1-S. | Clock selection and restore scope differ. |
| B. AP sleep fields `AON+0x88/+0x90/+0x144` | `0x10195e00–1c` both, `0x12db0c/0x12e268` → `0x12da98/0x12e1f4`. | Inherit BOOT2 on bare idle. AP0 retention is set by the optional local LPU path. | Deviation 1. | DSP-live AP0 retention transition is absent. |
| B. DSP fields `AON+0x144/+0x148` | `0x10195330` and `0x10195400` both, `0x105b2024/0x104dd4e4`. | D1-S removes the retained-sleep difference. Both leave retention selected after wake until full stop. | Preserve HiFi4 TCM. | Live accessibility during retained sleep remains unverified. |
| B. APC1 banks and other spare RAM | `0x101954f8` and `0x10195502` both, `0x105b1f44/0x104dd404`. | Main line, asked. DSP uses banks 32–39 exclusively. | AP startup owns unused system banks. | Initial active state and current draw can differ. |
| B. `PSC+0x16c` active groups | `0x113b6c/0x113df0`, active bitmap `0x20107330/0x20107370`. | Apply group 4's two bits directly. | Preserve other owners' fields. | Stock can recompute additional bits. |
| B. `PSC+0x174` sleep groups | `0x101954f0` both, `0x113cec/0x113f70`, sleep bitmap `0x20107328/0x20107368`. | D1-S adds the group-4 clear at IRQ 78. Global accounting and AP selective updates remain different. | Apply only the HiFi4 group and avoid AP LPU while live. | Non-DSP groups may differ. |
| B. Shared block 0 subfields | `0x1019550e` both, `0x1140d8/0x11435c`, BOOT2 `0x10045130`. | Main line, asked. | HiFi4's shared mask is zero. | Adjacent ICS or radio accessibility remains unverified. |
| B. DSP island `PSC+0xa8/+0x180` | `0x10195330/0x10195400` both, mode 4 `0x12d94c/0x12e0a8`. | Normal open and close match. Auto power-down omitted under deviation 2. | Ordinary stop owns mode-4 teardown. | In-place mode-4 wake is unavailable. |
| B. AXI force and ACK | `0x103ae8/0x103bf0`, `0x103b68/0x103c70`. | Normal control stores match. Incomplete stop disposition is open, List C 6. | Preserve failure evidence and codec interlock. | A timeout can leave the force bit set. |
| B. DMA selectors `CMU+0x1b8/+0x1bc/+0x1c0` | `0x10195afa/b00/b10` both, BOOT2 `0x10045616/1c/22`. | Main line, asked. DSP boot later writes its own values. | AP startup owns DMA routing. | Other DMA users can see BOOT2 selectors until DSP convergence. |
| B. DMA field `CMU+0x284` | `0x10195b20` both, DSP `+0xe5bc9`, BOOT2 `0x10045610/32`. | Main line, asked. Upper field currently inherits BOOT2 until DSP store. | Same AP ownership as the other three selectors. | Live routing and the full word remain unverified. |
| B. Sleep request and companion bytes | Remap `0x12e4f0/0x12ec4c`, LPU `0x12e2dc/0x12ea38`, deregister `0x106162/0x1062a2`. | D1-S matches stop request cleanup and preserves the companion. AP LPU reporting remains open. | Deviation 1. | DSP-only behavior matches the byte ownership. Joint-sleep status is absent. |
| B. AP PSRAM and shared mappings | `0x1059d330/0x104c8588`, `0x1059da14/0x104c8c6c`, `0x1054dbd0/0x10478b88`. | Local MPU contract, write-through staging and guards. | Bound image and graph allocations. | DSP internal mapping, DMA extents and exact backing remain unknown. |
| B. Resource slot and physical IPC pointers | `0x12bfcc/0x12c6c4` and `0x105bd468/0x104e8b10`. | Private backing and validated mirrors. Both pointer words survive close, as in stock. | Keep AP ownership of its bounds and lifecycle. | Publication interleaving differs. |
| B. ICS static fields and RTC | `0x1056b708/0x104966d8`, `0x1056b69c/0x1049666c`, `0x10550770/0x1047b73c`. | Match the static header and initial ready bits. Publish one fast-counter-derived timestamp. | Existing local capture control plane has no RTC resync. | Timestamp units and update timing can differ. |
| D1-S wake evidence | The zero-byte branch masks IRQ 7 and returns at `0x104ad4–da/0x104bdc–e2`. The malformed branch asserts. | Read `CMU+0x1e0` on these early exits. The diagnostic worker forwards the bounded sample. | Record the word seen on the IRQ before taking any wake action. | One extra AP register read on these exceptional paths. |

[Stock AP sleep handlers](../../../stock-audio-study/part12-hifi4-sleep-request.md) ·
[HiFi4 sleep path and wake evidence](../../../stock-audio-study/part13-hifi4-side-of-sleep.md) ·
[Stock deviation audit](../../../stock-audio-study/part14-deviations-dsp-path.md)

## Review of 2026-12-10: findings and what was changed

The review of HEAD db192c6 (`stock-audio-study/REVIEW-audio-dsp-db192c6.md`) raised ten findings. Findings 1, 2 and 10
were left as decided (the trial behaviour, the boot guard, the stuck-image policy and the Bluetooth log are unchanged).
Findings 3–9 were each confirmed in the code as described and fixed as below. Each test below was shown to fail on a
scratch copy of the tree with that one fix taken out. The tests are run on the host (`tests/dsp/run.py`,
`tests/audio/run.py`, `tests/glasses/test_trial.py`) and in Renode (`tests/dsp/emulator.py`); none of it has run on
the glasses.

**Finding 3: the DSP's ring data reached OpenAMP unchecked.** OpenAMP read the used ring, descriptor IDs, lengths and
RPMsg headers straight from shared memory, through the resource table and address aliases we gave it. Now OpenAMP
runs on two AP-private copies of the virtqueues (`private_ring` in `bsp/dsp_link.c`), and its resource table
(`local_table`) is built from checked geometry; it is given no pointer into DSP memory at all. On each DSP doorbell,
`import_completions` accepts a used entry only under all of these conditions:
- its ID is below the queue size and was offered and not yet returned;
- the wire descriptor still equals the one the AP published (`published`);
- its length is within that buffer;
- on ring 0, the bytes are copied out first, the RPMsg length fits them, and a name announcement is exactly 40 bytes
  with its name terminated.

Ring 1's returned length is replaced by the slot size. Only after that import is rptun woken. `publish_offers` copies
OpenAMP's offers out to the wire in the DSP's addresses. A violation is a link error: the DSP is stopped and Alone
takes over. We chose a copy over a validating wrapper because, with no pointer to the wire, no path is left that
could skip the check. Tests: `ring-id`, `ring-address`, `ring-length`, `ring-rpmsg` (each a clean stop with nothing
dispatched) and `ring-changes` (the peer rewrites the wire after validation; OpenAMP's copy is unchanged), all also
under AddressSanitizer. Without the import checks, `ring-id` ends in an AddressSanitizer fault and the other three
reach the fake OpenAMP with bad data.

**Finding 4: rptun's receive work could outlive the stop.** `dsp_link_stop` now:
1. clears `live` under the IRQ lock while detaching IRQs 76 and 79 (late doorbells, kicks, `smf.c` receive and
   announce become no-ops);
2. waits at most 200 ms until NuttX's `rptun` thread rests on its receive semaphore, with nothing running and
   nothing queued;
3. only then lets `rptun_poweroff` free the virtqueues.

The thread and its semaphore are learned once through the public TCB interface (`nxsched_foreach`,
`nxsched_get_tcb`, `waitobj`); NuttX is not patched. If the wait times out, nothing is freed, and the link stays off
for the rest of the run (`D1 rptun stop errno=-110, no restart in this run`). Test: `late-stop`, 50 cycles, each with
one message queued for the worker just before the stop and another one ringing as IRQ 76 is detached. The 50 late
messages are dropped. Without the wait, the fake rptun frees its state with work queued (assertion); with the wait
but without `live`, the late messages are dispatched.

**Finding 5: notify IDs were not given back.** `remoteproc_shutdown` keeps the remoteproc's ID bitmap. The
remoteproc is now taken from the `device_created` callback, and only if it runs on our table. After each poweroff,
and after a start that failed past `remoteproc_config`, `release_ids` brings it to OFFLINE and empties the bitmap
under its own lock. An unknown remoteproc stops further starts in this run. Test: `late-stop` checks that the same
IDs (vdev 0, rings 2 and 3) come back on all 50 cycles, that the bitmap is empty and no rptun object is left after
each stop, and that the endpoint is bound and then unbound. In Renode, `D1 rptun ids=00000007 heap=108800` logs the
bitmap and heap in use after a start. Without the release, the second start fails.

**Finding 6: the cold start held the processor above the watchdog's feeders.** The changes:
- `dsp_start` lowers its thread to `DSP_COLD_PRIORITY` (95) for its whole duration: below the UI, input and link
  threads (100), above rptun (85). The worker returns to 110 for streaming afterwards.
- The image copy, clear and dirty check, every CRC, and the library staging and read-back run in slices of
  `DSP_SLICE_BYTES` (64 KiB) with a 1 ms sleep after each.
- The stream service pumps one PCM descriptor per tick and sleeps 1 ms after each DSP packet.

At the emulator's 40 MIPS, the longest slice held the processor for 26.8 ms. 16 KiB slices were tried first and made
a cold start too slow for the 1 s fallback limit of the service tests. Tests:
- Host `slices`: at most 64 KiB of CRC between two sleeps, at least the number of sleeps the copy, clear, CRCs,
  staging and read-back need, and on-demand starts at 95 with the priority restored.
- Renode: the hook image makes one cold start from the audio worker with a full copy:
  `D3 cold-start feeds=27 ms=13292 priority=110/95 slice_bytes=65536 max_slice_us=26800`. A feed needs the UI, input
  and Bluetooth link threads to have checked in.

With one 4 MiB slice, or without the priority change, `slices` fails.

**Finding 7: Alone could take the codec after an unverified stop.** `dsp_stop` now reads back, for up to 10 ms, the
CPU reset, the island isolation, the HiFi4 bank group and its retention. The stock never reads the reset register, so
what a read of its bit means is learned at each release (the bit just before and just after): if the two differ, the
stop must read the first again; if they do not, the bit says nothing on this chip and is left out of the check, in
both directions, and the isolation, bank and retention read-backs alone verify the stop (they are what keeps a DSP
from running). The log line `D1 reset bit ... before release, ... after` says which it was. If the AXI
idle check, the IOMUX semaphore or this read-back fails, the cause is latched in `dsp_stop_fault`, and the ladder
does not start Alone. `claim_codec` and `audio_start` refuse the codec to everyone for the rest of the run. The
report shows `"path":"Error"` with the reason, and the log line is `D3 stop reason=... codec=blocked`. A link
teardown failure blocks only further DSP starts. Tests: `no-stop-ack`, `no-iomux-stop`, `no-stop-readback` (banks
that stay on) and `reset-stuck` (a readable reset bit that never falls): no sound, no DSP, reason in the status and
the log; `reset-low` (a readable bit, stop verified against it) passes; plus the codec-owner model in
`tests/audio/test_sound.c`. Without
the check, Alone is started on a DSP that is still powered.

**Finding 8: the FIFO reply was accepted anywhere in DSP RAM.** `smf_fifo_alloc` now refuses a reply, and logs it
with `D3 fifo refused at=...`, unless:
- it is at least our size and aligned;
- through `dsp_fifo_ram`, all of it lies in one of the DSP's own RAM windows and on none of the link's regions.

What the review asked for is that a reply cannot land on the link: the AP writes a FIFO header through the address,
and a reply on the live ring would overwrite it. That is the exclusion of the link's regions. Ring 0 with its
buffers, the DSP's channel control and its record list are recorded as they are accepted; the control array, the
tunnel records, ICS, the libraries and AP RAM lie outside both windows by static assertions.

The two windows: the HiFi4's PSRAM (`DSP_FIFO_FIRST`/`END` in `bsp/dsp_windows.h`), where the FIFO is expected,
because smf.json declares it cacheable and PSRAM is the HiFi4's only cached memory; and the HiFi4's local DRAM
below the channel pointer pair. The second is taken because the first is LIKELY, not proven: the stock heap's
address is not read (Part 2 §5), and a first version of this fix that took PSRAM only would have turned a wrong
inference into a trial with no DSP sound, for no gain in safety. A FIFO in the DSP's DRAM off every link region
can cost the DSP its own memory, never the link or the AP.

Tests: `fifo-ring`, `fifo-ring-psram`, `fifo-ics`, `fifo-outside` (across the PSRAM window's end), `fifo-control`
(the last bytes of the DRAM, over the channel pointer pair), `fifo-unaligned` and `fifo-small`, each refused at
rung 14 by the address check (`D3 fifo refused`) with nothing written there, also under AddressSanitizer;
`dram-fifo` (in DRAM, off every region) is accepted and gives the same rung results as `ok`, sound through it.
With HEAD's "any DSP RAM" check the suite fails at `fifo-ring`: the reply on ring 0 passes the address check, and
only the ring's own non-zero first word keeps `open_fifo` from writing its header there. With the PSRAM-only
window of the first version, `dram-fifo` fails. If the glasses' reply is refused, the trial log shows its
address, and the DSP path falls back to Alone.

**Finding 9: the D3 step could take an earlier answer for a new one and overrun its time.** Each `d3` command now
carries a random request number. The firmware echoes it as `trial.request` in the report, and `trial.py` accepts
only an answer with its own number. The step takes every wait from one budget (`D3_BUDGET`, 160 s, never past the
point the rollback check needs). The command is sent once, and the final `end` is sent only while time is left.
Test: `tests/glasses/test_trial.py --d3-only`, with a scripted phone that gives a late error from the previous
command, no answer, and a slow answer at the end of the budget. Without the number check the first case fails;
without the budget the third does.

**What these fixes rest on, for the reviewer.**
- The rptun wait (finding 4) reads two TCB fields of NuttX 12.10.0 (`task_state`, `waitobj`). A NuttX upgrade must
  re-check them; `late-stop` models them on the host and Renode runs the real ones.
- `release_ids` (finding 5) writes `rproc->bitmap` itself: OpenAMP has no call that gives the IDs back after
  `remoteproc_shutdown`.
- Ring 1's returned length is replaced by the slot size (finding 3): the DSP's own figure for a buffer it has only
  read is not used.
- Renode's cold start (finding 6) ends in `-110`: the model's DSP does not publish its tunnel a second time. The run
  shows the slices, the priority and the watchdog feeds of a full copy, not a second working link.
- In Renode the reset bit reads 0 before and after the release (`D1 reset bit 0 before release, 0 after`), the case
  in which finding 7's check leaves it out. What the glasses show is in the first trial's log.

## Re-review of f3a90e7: what it found and what was changed

The same reviewer read f3a90e7 (`stock-audio-study/REVIEW-audio-dsp-f3a90e7.md`): findings 4 and 9 fixed, 3, 5, 6, 7
and 8 partly. The owner of the R8 main line classed four points as to be fixed before image 207 and accepted the
rest as residual. Host and Renode only; none of it has run on the glasses.

**R1: values the DSP can rewrite were read twice or used unchecked.**
- IRQ 76 checked the depth of the DSP's channel in `peer_channel` and then read it again for the loop. The depth is
  now part of what is fixed when the channel is first seen (`peer_depth`, with the mapped record list
  `peer_records`): a DSP that changes it is a link error, and the loop bound and the record address are never read
  from the DSP a second time.
- `send_token` took the index into the AP's own records from the AP's channel block, which the DSP can write. The
  index is now the AP's private copy (`ap_write`), and a read index outside the ring is a link error.

Tests: `peer-depth` (depth changed to another valid one after first sight: link error, nothing dispatched) and
`ap-index` (a scribbled write index is ignored and the token lands in the right record; a read index of 200 is a
link error), both also under AddressSanitizer.

**R2: the DSP ran out of buffers after a ring's worth of its own messages.** OpenAMP's receive path gives a buffer
back by putting it on the private avail ring. In NuttX 12.10.0's `rpmsg_virtio.c` the kick that should follow cannot
be reached (in `rpmsg_virtio_rx_callback` it stands under `if (!next_hdr)` inside the branch taken only when
`next_hdr` is set), and the mirror published offers only on a kick. Now the link makes that kick up: when rptun has
been woken for the DSP, a NuttX watchdog timer looks every tick (every 10 after the first 16) until rptun's thread
rests, then publishes ring 0's returns to the wire and rings the DSP as a kick on ring 0 does. It ends by itself
when the thread rests or the link is no longer live, and `dsp_link_stop` cancels it. NuttX and OpenAMP are not
patched. The host model's worker had hidden the fault by kicking after every return; it no longer kicks. Test:
`rx-burst`, forty DSP messages over a ring of eight with no AP send, three whole rings at once and sixteen one at a
time, also under AddressSanitizer.

**R5: a DSP that kept ringing after a link error could hold up the cleanup.** Every link error found in
`dsp_link.c` now masks IRQs 76 and 79 at the NVIC in the same breath (`link_fault`), and an error found elsewhere
(the DSP's watchdog line, a thread) masks them at the next entry of either handler, before anything is processed.
Tests: the four `ring-*` cases assert both lines masked when the interrupt that found the error returns;
`service-link` asserts that the first doorbell after an error from outside is the last and dispatches nothing.
The masking does not outlast the link: `dsp_link_kick` clears what is pending on both lines, attaches them and
enables them again (`io_nvic_attach`), and `dsp_start` clears the error. Test: `link-restart`, a link error, the
DSP ringing into the masked line and once more after the stop, then a new start: nothing pending at the attach,
both lines enabled, and a message of the new link dispatched. (The stream service itself does not start the DSP
again in the same run after a runtime error; this is the link's own behaviour.)

**R3, AXI release order.** This review originally kept the port forced idle through isolation and
read-back. The D1-T stop table supersedes that order for both DSP profiles. The CPU is held in
reset before the port is released. A failure before release preserves the force request if it was
set. A late read-back failure still blocks codec use and a DSP restart.

**Accepted as residual by the owner of the main line.**
- R3, the deeper point: there is no independent acknowledgement of the isolation or of the power-off; the stock has
  none either. The line `D1 reset bit X before release, Y after` of the first trial says what the bit does on
  silicon.
- R4: nothing establishes that the FIFO reply points into the DSP's allocator; the stock trusts its DSP, and our
  check is stricter. Changed all the same: the record-list exclusion now covers the largest depth we accept
  (`PEER_MAX_DEPTH`) where that much is DSP memory, and the depth cannot change after first sight (R1).
- Finding 5, the rest: a first start that fails before `rpmsg_device_created` gives no remoteproc to bring back;
  the DSP is then not started again in that run and Alone serves. It is now logged
  (`D1 rptun start errno=..., ids not released: no DSP restart in this run`).

**N1 of the short pass on 743cda0: two interrupts could send a token at once.** The short pass (an independent
reviewer, the diff f3a90e7..743cda0) found the four points fixed and the image fit for a first `--dsp` trial, with
one new point. `returns_check` runs in the tick, whose priority (0x80) pre-empts the link's interrupts (0xa0), and
`tx_irq` drained pending notifications through `send_token` without the lock. A tick inside that send could put two
tokens into one record or step the write index back; the DSP would lose or replay a notification (AP memory was not
at risk). `tx_irq` now drains inside `dsp_lock`. Test: `tx-race`: with the AP's channel full and a notification
pending, the DSP acknowledges and the tick lands between the record and the write index of `tx_irq`'s send, with a
returned buffer to announce; both tokens get their own record and the write index ends two further on. The host
port now counts the lock and lets an armed pre-emption run at a barrier only outside it, or when the lock is let go.

Each new test was shown to fail on a scratch copy with its fix taken out.

The made-up kick (R2) rests on the same two TCB fields as the stop fence (finding 4) to know that rptun's thread
rests, and on `wd_start` running its callback in the timer interrupt; the Renode run executes both.
