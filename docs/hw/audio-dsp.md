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
| `dsp.c` | image copy and cache sync, RAM banks, resets, CPU release, watchdog line, stop | Part 1 §1 |
| `dsp_link.c` | the BES tunnel as a NuttX `rptun` device (host role); NuttX's rptun and OpenAMP above it | Part 1 §2 |
| `smf.c` | ICS block, script pointer, endpoint, message framing, stream add / remove, GET / SET, device requests, events | Parts 1 §2, 2 §2–3, 3 §3–4 |
| `audio_dsp.c` | staging the libraries, the licence exchange, capture streams and up modes, draining the FIFO | Parts 1 §3–4, 2 §3–5 |
| `audio.c` | as today: the codec, "Alone"; gains the entry the DSP's device request calls | `audio.md` |
| `wake.c` (later) | M33 start, VAD control endpoint, M33 licence, streams 0x18 / 0x1b, events | Part 3 |

Decisions:

- **NuttX rptun + OpenAMP, not a transport of our own.** The DSP's side is NuttX + OpenAMP; the stock AP's side matches
  NuttX 12.10.0's `drivers/rptun` (Part 1). Using the same code on our side removes a class of ring and name-service
  mistakes that we could only find on the glasses. Cost: two source archives more in `build_nuttx.py` (digests
  pinned) and some tens of KiB.
- **SMF is ours.** There is no source; the wire format is in Parts 1–3. Only what the capture and wake paths use.
- **`audio.h` stays the interface.** `audio_start(source, pickup)` keeps its meaning; a backend is chosen at start:
  DSP when it is up and licensed, "Alone" otherwise, and the status says which. `AUDIO_BOTH` = 0x1c, up mode 2
  (ahead) or 3 (around); one channel = 0x1d, up mode 4.
- **Frames.** For the phone: the DSP's Opus frames as they are, which is what the app already decodes from the
  firmware in service. For the lens SDK's microphone capability and for our own measurements: PCM.
- **The script stays the stock's** (`smf.json` at 0x30fd0000 on the glasses). 1.0.7.22's script differs for streams
  we do not use first (0x1e, 0x64); if V026 needs it, the AP can publish a copy of its own, since the DSP takes the
  pointer from the ICS block.
- **Everything has a time limit and a way out.** No wait on the DSP is unbounded; on any failure the DSP is stopped
  (reset set, RAM banks off) and "Alone" serves. A trial image runs the stages as a ladder and logs each rung.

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
| The DSP does not come up, or stops answering | every wait bounded; DSP stopped; "Alone"; the rung and the reason in the log |
| The DSP's watchdog line (IRQ 12) fires | logged, DSP stopped, not restarted in that run |
| The licence is refused | logged with the status; one channel "Alone"; no retry loop |
| A request from the DSP that we do not know | answered as the stock answers an unknown one if that is read, otherwise logged and the stream removed |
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
| 11 | Close rptun, detach IRQs, assert resets and power off both RAM groups | Semaphore waits of up to 100 µs each and up to 10 ms for AXI idle. Reset and bank shutdown continue on timeout |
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
  bytes and the header fields. The stock's `dsp_open` copies 0x400000 bytes, which covers other NOR regions and
  then runs 0x210000 bytes past the end of the 16 MiB NOR at 0x31000000: what the bus gives there on the glasses
  is **UNKNOWN**, and a fault there would cost a trial. **Decision (review, 2026-12-10): we do not read past the
  end of NOR.** Rung 3 copies [0x30e10000, 0x31000000), clears the remaining 0x210000 bytes of the window, and
  compares a runtime NOR CRC of the copied part with the uncached PSRAM CRC. The file's 1,461,920 bytes lie wholly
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
  at zero, and its direct references are the DSP enable and disable functions. D1 uses the fixed banks.
  D1 holds the AP out of deep sleep and acknowledges the DSP sleep IRQ. A full sleep/wake exchange,
  DSP-side watchdog programming and a second start are **UNKNOWN**. The ladder runs once.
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
| 15 | Read the first 240-byte mono 60 ms Opus packet and log its first 32 bytes | 500 ms |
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
  reply. An unsupported request without a known reply ends capture.
- **Licence.** Part 2's stock AP transmit evidence settles Part 1's **LIKELY** bracketed path in
  favor of `algo/params` plus NUL. D2 uses the selected factory Classic record, prefers a valid
  primary, and reads the 128 licence bytes at 0x30ff2145. It zeroes the two reserved answer spans,
  matching the archived AP transmit. Stock `smf::get_timestamp` uses the slow counter at 0x40080050
  shifted right four. The wire deadline adds 1,000 to that value, while the local wait uses
  monotonic milliseconds. The DSP's actual accepted statuses and reserved-byte interpretation
  are **UNKNOWN**. D2 treats status zero as accepted, consistent with the 1.0.7.22 AP's
  nonzero error branch. Timeouts and missing or refused status end the capture.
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
told by itself): 107 if the app is to ask for two channels, 105 for one. The DSP starts on an open, and every new graph runs the stock
Get/Set/Get licence exchange. After Remove of the sink and source and the codec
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
  with rate 0 (20 ms) when DSP stereo opens. `MicWire.swift` expects bare
  Opus and `OpusCodec.swift` obtains duration from its TOC. Mono uses the
  240-byte headerless 60 ms stock format. DSP frames carry no VPU/VAD claim.

**Faults and levels.** The first DSP fault stays in the microphone status
with its phase and errno until the next firmware boot. A streaming watchdog,
link or codec error, invalid FIFO data, or a 500 ms frame stall skips the
SMF Remove waits, calls `dsp_stop()` and releases the codec before opening
Alone. A licence refusal at graph start takes the same path. For the phone,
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
the opening request to Alone. The app's own Swift parser accepted all 13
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
| `{"d3":"banks24","request":4}` | Apply firmware 207's four APC1 bank changes and sample the radio for ten seconds. Use this as the final step of the trial. The link may end by design. |
| `{"d3":"wfi","request":5,"seconds":15}` | Allow the AP idle loop to use WFI while sampling for 1–60 seconds. The default is 15. Accepted whenever the HiFi4 has been released and not stopped, also after a ladder that failed past the release (the HiFi4 is what the step watches). The link may end by design. |

`trial.state` is `waiting`, `ladder`, `up`, `capture`, `stop`, `down`, `banks24`, or `wfi`. The report includes the last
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

The worker emits `words a`, `words b`, and `words c` before the ladder and after each rung or stop result.
It holds off the phase's stores for 300 ms after each begin marker and waits 2 s after the result
and its snapshot before sending `beat`.

```text
rung=NN begin
rung=NN result=<reason> errno=<n> ms=<n>
words a cmu20= cmu90= cmu94= cmu9c= cmu1e0= cmu1e8= cmu194= cmu1a0= cmu1ac= irq78=
words b cmu1b8= cmu1bc= cmu1c0= cmu284= aonc8= aon90= aon94= aon148= psca8= psc180= psc16c= psc174= slp= rsc=
words c bt rx= tx= spur= free= flags= head= d0=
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

IRQ 78 still acknowledges the DSP sleep doorbell. For the first four requests the handler saves the
boot time, `CMU+0x1e0` and the sleep byte, and wakes the worker. The worker emits
`sleep irq n=%u ms=%lu cmu1e0=%08lx slp=%02x`, including while waiting for the next command. The
boot-wide count continues after the fourth. The stream ends each command with a `ladder done`,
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
watch t=500 cmu1e0=0092f492 cmu194=00000000 cmu90=00000000 psca8=000042f0 psc168=00000000 psc16c=00000000 psc174=00000010 aon148=00000000 wdt=0001e2a4 tick=0013a5c0 p7=0 p12=0 p78=0 n78=1
words c bt rx=12 tx=34 spur=0 free=4 flags=01234567 head=00000000 d0=00000000/00000001/12/abcdef00
```

Before `hold begin` one line `dsp wake masks m0= m1= m2= m3=` gives CMU `+0x154`, `+0x158`, `+0x15c`, `+0x220`: the wake sources the HiFi4 registered before its WAITI. `tick` is the free-running slow counter at AON `+0x50` (16384 Hz, the clock the HiFi4 times its wake by). `wdt` is the VALUE register of the M55's own watchdog (SP805, `0x40082004`, counts down at 16384 Hz and jumps back when fed): a value that no longer moves from line to line while the lines' times do means its clock is gated. `t` is milliseconds since the boot's first IRQ 78. `n78` is the cumulative IRQ 78 count. Both are decimal
and read zero before the first IRQ. The eight hex words are CMU `+0x1e0`, `+0x194`, `+0x90`, PSC `+0xa8`,
`+0x168`, `+0x16c`, `+0x174` and AON `+0x148`. `p7`, `p12` and `p78` are the NVIC pending bits for DSP wake,
watchdog and sleep. The sampling loop reads registers and the radio's existing `words c` data as above.
It issues no DSP stores and touches no DSP or mailbox RAM. IRQ 78 continues its existing acknowledgment and
sampling. A ladder that ends before any IRQ 78 streams `hold skipped no sleep irq` before `ladder done`.

After `hold end`, the worker probes one address at a time. `probe <name> addr=<hex> begin` precedes a 300 ms
pause, a single read and `probe <name> ok value=<hex>`. The order is `slp` at `212fffe9` (one byte), `tunnel`
at `23c00220`, `control` at `20afffa0`, `ics` at `23c1d000`, and `dram` at the AP-bus alias `20a80000`
(one word each). `probe slp skipped` means the bank and island check precluded reading the sleep byte.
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
the CPU, the stop skips the AXI request and release. It accesses the two sleep bytes only when the
banks and island are accessible. With a live stop, it zeroes the DSP's companion byte
`0x212fffeb` beside the request byte as required for this trial. Stock's AP deregistration stores
only `0x212fffe9`. The DSP supplies the companion at image offset `0xe6545`. The sleep and wake
IRQ helpers clear NVIC pending bits as well as masking the lines. Timer cancellation and the stock
CP and bus vote bytes belong to the stock sleep policy. If the DSP power-down timer is the active
head, `hwtimer_stop` also clears `0x80` at `0x40083028`, acknowledges at `0x4008302c=1` and
clears NVIC IRQ 59 pending at `0xe000e284=0x08000000` (`0x1099ae`, `0x1099c6`, `0x1099f0`)
under the local IRQ lock before either NVIC mask in part 2. If another
timer follows, it reloads `0x40083020=max(2, ticks)-1` and sets `0x80` at `0x40083028`
(`0x109bb0`, `0x109cbe`). R8 does not arm the DSP power-down timer. It uses its existing AP sleep hold. The plain
read-back in part 6 retains the 10 ms bound and learns reset-bit polarity at release.

The R8 IPC implementation retains the stop fence, private-ring teardown and notify-ID handling.
It detaches and clears the pending RX/TX lines, clears `0x249` at CMU `+0x94`, zeroes the AP's
channel pointer at `0x20afffa0`, and detaches the watchdog IRQ 12 before requesting AXI idle.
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
worker, and probes reset polarity. The IRQ helpers add masks/pending clears, and the existing
watchdog attach runs under the local lock with the final AON changes. R8 prepares the private
IPC and SMF state before releasing the peer. Stock's `dsp_open` opens the CPU before its separate
IPC open. Both use the same startup bits and doorbell protocol. R8 relies on its AP sleep hold
rather than the stock CP wake vote. It observes and acknowledges sleep requests. Stock's
`hifi4_sleep_handler` (`0x104c14`) can change RAM sleep state, gate clocks and reset the HiFi4,
with timer or wake IRQ 7. `hifi4_wakeup_handler` (`0x104acc`) restores the state and can grant
wake at CMU `+0x194[10]`. That negotiated transition remains future work. The early HiFi4
stores at image `0xe5ba0`, `0xe5ba8`, `0xe5bb0`, `0xe5bc9` target CMU `+0x1b8`, `+0x1bc`,
`+0x1c0`, `+0x284[11:6]`. Which live R8 DMA channels depend on those fields remains unknown.

In 1.0.7.22 the traced sequences agree at relocated addresses. Reset set/clear are at
`0x103ee4`/`0x103f5c`, CPU clear/start at `0x103fbc`/`0x103ff8`, sleep register/deregister at
`0x106258`/`0x10627c`. The PSC enable/disable entries stay at `0x10195330`/`0x10195400`.
The PSC init keeps both bank allocations and changes its three software owner-byte fields from
structure offset `0xe` to `0xf`. The referenced DSP programs are byte-identical across releases.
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
