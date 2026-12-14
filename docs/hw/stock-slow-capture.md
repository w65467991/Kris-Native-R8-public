# The stock's microphone stream at a sixth of its pace

What can make the capture of firmware 1.0.4.12 (and 107, 108 on top of it) slow and silent, what speaks for and against each cause, and which values firmware 108 can read to
tell them apart. Everything here is reading of code and of the stock's configuration file `smf.json`; nothing was run, nothing was tried on the glasses. The measurements come from
the other session.

**PROVEN** = read in the code. **LIKELY** = fits what was read, one link is missing. **UNKNOWN** = not read or not readable (much of the DSP's program is in instruction bundles
that could not be decoded). All addresses are for 1.0.4.12, AP side, unless said otherwise.

## 1. What was measured

- Spacing of the 60 ms frames over two minutes, per 10 s: 376.7, 383.3, 382.2, 382.2, 376.7, 382.2, 384.4, 383.3, 396.9, 390.0, 398.1, 391.2 ms. Healthy: 59.8 to 60.2.
  That is 6.3 to 6.6 times too slow, not constant, and slowly getting worse.
- A proper close, 1.5 s without a frame, a new open: first frame after 3.9 s, then one per 3.1 s (about 52 times too slow). Further closes and opens gave nothing.
- Then the glasses stopped answering and rebooted about 90 s later.
- Before it: restarted by hand at 07:11, stream opened at about 07:21.

## 2. The short answer

1. **The audio DSP needs far longer than real time, and the state that causes it lives in the DSP across a close and an open.** First place now. Which of the ways in
   section 4 it was is not decided; the values of section 5 decide it.
2. **The filter in the codec (a factor of 6 applied twice), my first candidate before these measurements, does not fit any more:** it would give exactly 360 ms, constant, and a
   proper close would have cured it.
3. **A brake on the AP side** (the reader of the recorder's socket stalls) looks the same from outside and has to be excluded by counters. It is possible by the code.

## 3. The chain, and why a slow DSP looks like this

PDM microphones → codec 0x50300000 → DMA of the DSP → source with a ring of 525 ms (35 blocks of 15 ms) → algorithm "up" → `1xN-pcm` → Opus, 60 ms → shared buffer (16 frames,
8192 bytes) → AP, `src-shm` → `smf_media_audio_recorder_callback` 0x108ac5a8 → `send()` on a local socket → recorder service → link.

- On the DSP one thread does source, algorithm and all sinks, the encoder included (PROVEN by `smf.json`). If one round takes 380 ms instead of 60, the ring overruns; the source
  then writes "data lost(%u)", throws half of the ring away and sends a "reset" down the chain (PROVEN in the copy of the same file in the BTH image, 0x2c00bd24). So the
  pace seen outside **is the time the DSP needs for 60 ms of sound**. Silence needs one more step: the algorithm mutes after each reset (UNKNOWN).
- **A close does not restart the DSP** (PROVEN: no power entry for it in `smf.json`, `dsp_open` 0x1059da14 runs once). Whatever is left over in it stays until the AP restarts.
- **A close does not wait for the DSP** (PROVEN, `StreamClient::Stop` 0x1056ec98): the AP sets its count to 0, sends a message and goes on. The open of the capture stream does not
  wait either. The recorder stream `0x12` Add waits up to 1000 ms at `0x108ab644`. On failure `0x108ab5ee` starts the frequency rollback. (stock-audio part 2, PROVEN) With a slow DSP a new open queues behind
  the removal that has not been done, and an open whose answer takes longer than 1 s fails. That fits "first frame after 3.9 s" and "further opens gave nothing".
- **The end fits as well** (LIKELY): the AP has 8 message buffers towards the DSP. If all are in use, each send waits for up to 15000 steps of at least 1 ms
  (`rpmsg_virtio_get_tx_payload_buffer` 0x12a530, limit at 0x12a536). Every AP thread that talks to the DSP then hangs for 15 s or more per message. The DSP's own watchdog does
  not restart it: `dsp_wdt_irq_handler` 0x1059d9e4 only prints and masks its interrupt (PROVEN).

## 4. What can make the DSP slow within one boot

| Way | Verdict | Speaks for it | Speaks against it |
|---|---|---|---|
| **Work left over, or a second algorithm beside the capture** | LIKELY, first | Not cured by a close; worse after each reopen; no fixed factor | One extra instance makes it perhaps twice as slow, not six times: several must have piled up |
| **Clock not raised** | possible, second | The factor 6.4 fits exactly one level, 24 MHz (192 / 6.4 = 30) | Every open asks again; 52 times slower does not fit 24 MHz |
| **PSRAM slow, or cache setting of the DSP** | UNKNOWN, third | Code and data of the algorithm are in PSRAM, so any factor is possible | PSRAM clock changes only after a deep sleep, which cannot happen while the DSP is awake |
| **Message queue to the AP full** | a symptom | It explains the hang at the end | It does not make a running stream slower |
| **Heap of the DSP** | UNKNOWN | - | Exhaustion gives failed opens, not a slow stream |

### 4.1 Left-over work and a second algorithm

- **Beside the recorder the same DSP can run** (PROVEN, `smf.json`): stream 0x1b (wake word: a further sink with the library `wakeup` and an encoder) and 0x61 (recording for the
  voice detection: **a second instance of the same "up" algorithm**, with an encoder). The always-on voice detection itself (0x18, 0x62) runs on the m33, not on the DSP.
- **Shared streams are counted** (PROVEN, `StreamClient::Start` 0x1056e864): type 1 and the "ready" state of the wake word both use capture stream 0x1d; the second start only
  counts up and its parameters are ignored, a stop only counts down. If one user never stops, the capture runs on.
- **Who frees an instance:** the stream's server on the DSP, in its own thread, after the last remove message. The AP's copy of that class does it so (PROVEN, Remove 0x1056cff8); for the
  DSP's `arserver` it is LIKELY. Nobody on the AP checks that it happened.
- **How a remove can get lost on the AP** (PROVEN possible, not shown): `smf_media_ids_stop_all` 0x108ad678 gives up at the first stream whose stop fails, and
  `smf_media_audio_recorder_stop` 0x108ab9a0 ignores the result. The streams behind it stay open.

### 4.2 The clock

- **Who asks:** only the AP. `hal_sysfreq_req(user, level)` 0x114744 keeps one byte per user, the highest wins. The recorder is user 0x1d and asks for level 0x13 (192 MHz) at every start
  (0x108ab59e). The DSP reads the clock register but never writes it, and the service by which other processors ask for a clock is not in its image (PROVEN by its constants and strings).
  That the DSP's core really runs on this clock is LIKELY: its own "get my frequency" (DSP 0x1bce5bd4) reads the same register, and the stock's log says
  "start record, set freq:192M!".
- **If two requests cross:** there is no counting inside one user, so a release by one recorder ends the request of another.
  - Two buffer recorders cannot cross: there is only stream 0x12, the second gets "stream unavailable" and touches nothing (PROVEN).
  - The voice recorder (stream 0x14, call recording) can: its stop clears user 0x1d, although its start never asked (0x108ab86c, 0x108ab9a0). The taking back of a failed start
    can do the same (PROVEN possible, not shown).
  - If no other user holds a high level at that moment, the clock falls while the stream runs. The wake word (user 0x1c), the screen (0x2a) and others usually hide it.
- **The governor can be wrong about the hardware:** it writes the clock register only if the highest level changes. If the register was changed in another way, a new request for the same level
  repairs nothing (PROVEN). No such writer was found, except at a reboot.
- **Load-dependent clocking is off** (PROVEN: `"sysfreq": 0`, and `smf::set_cpu_freq` 0x1055077a is empty on the AP).
- **Voltage** follows the same call (`pmu_sys_freq_config` 0x113ab0) and would cause faults, not slowness.

### 4.3 PSRAM and cache after the restart

- The PSRAM clock is changed at run time only by `hal_psram_dyn_freq_select` 0x10ac80, reached only when the AP wakes from deep sleep. While the DSP is awake the AP holds a lock against that
  sleep, and any clock request does the same (PROVEN, `hal_sleep_proc` 0x12eb38). A wrong value from before the capture would stay, though.
- The AP copies the DSP’s 4 MiB NOR window on DSP open (`0x1059da14`) and stages the two HiFi4 libraries during audio-service startup (`0x108dcf14`). The distributed DSP file is 1,461,920 bytes. (stock-audio part 1, PROVEN) So no stale
  program and no stale library after the restart at 07:11.
- The DSP's own cache settings were not read: UNKNOWN. Nothing on the AP shows them.

### 4.4 The brake on the AP side

- The callback sends each frame with a plain `send()` on a blocking socket (type 0x80001) with a send buffer of 32 KiB (PROVEN, 0x108acb5e to 0x108acc52). If the reader stalls, the socket
  fills, then the shared buffer, then the DSP's sink sleeps 5 ms and tries again (0x10562ea8), and the DSP's only thread stands.
- The 32 KiB hold many seconds of Opus, so this begins some 10 to 20 s **after** the reader became slow. A stream that is slow from its first second is not this.

## 5. What firmware 108 can read

All are plain reads without a call. Read each once before the stream opens, 2 s after its first frame, then every 10 s; counters need two samples. "Capture" means type 1, mono.

| # | Address | Size | Healthy during a capture | Another value means | |
|---|---|---|---|---|---|
| 1 | 0x19d0e2c4 | u32 | Socket send attempts: +16.7 a second (0 after a stop) | +2.6 a second suggests a slow producer or a blocked callback. A normal rate with few frames at the phone calls for checking send results and the downstream reader | The callback at `0x108ac5a8` increments after `send`, including failed or partial sends. (stock-audio part 2, PROVEN) |
| 2 | 0x2010791d | u8 | 0x13: the recorder's clock request | 0: request never made or cleared by somebody else | PROVEN |
| 3 | 0x201045e0 | u8 | Top user U, 0 to 0x3c | 0x3d: nobody asks for anything | PROVEN |
| 4 | 0x20107900 + U | u8 | 0x13: the level in force | below 0x10: no PLL, the DSP is too slow | PROVEN |
| 5 | 0x40000060 | u32 | bits 11 and 12 set: 192 MHz and more | see "decoding" below; differs from 4: the governor is wrong about the hardware | PROVEN |
| 6 | 0x201073ae | u16 | bits 0 and 11 set (PLL used by system clock and PSRAM) | bit 0 clear: system clock not on the PLL; bit 11 clear: PSRAM not on the PLL | PROVEN |
| 7 | 0x4008004c | u32 | & 0x67800000 = 0x00800000: PSRAM on its PLL | 0x02000000, 0x01000000, 0, 0x20000000, 0x60000000: at most 104, 52, 26, 13, 6 MHz | PROVEN |
| 8 | 0x40320200 | u32 | bit 9 clear: PSRAM controller for 200 MHz | set: set for 48 MHz | PROVEN |
| 9 | 0x20111f72 and 0x20111f8a | u16, u16 | Messages sent to the DSP and taken by it: equal, for moments 1 apart | apart for seconds: the DSP does not take messages; 8 apart: full, AP threads hang | LIKELY |
| 10 | 0x20106798 | u8 | bit 1 set: DSP awake | clear: it sleeps during a capture | PROVEN |
| 11 | 0x23c1d00f | u8 | bit 4 set: the DSP's media service is ready | clear: it never came up | PROVEN |
| 12 | O + 0xc6, O + 0xf2 | u8, u8 | Users of 0x12 and of 0x1d: 1 and 1; 0x1d is 2 if the wake word is ready too | more, or not 0 after the close: a user never stopped | PROVEN |
| 13 | O + 0xea, O + 0x202, O + 0xce | u8 each | Users of 0x1b, 0x61, 0x14: 0 | not 0: wake word, voice detection recording (second "up"), call recording run beside it | PROVEN |
| 14 | O + 0xc4 | u8 | Recorder stream: low nibble = answers needed (2), high nibble = answers received: 0x22 | high below low for over 1 s: DSP (or AP) has not answered the start or stop | PROVEN |
| 15 | 0x19d0e2c8 + 4 × id | u32 | Owner of a stream: not 0 for 0x12 (0x19d0e310) and 0x1d (0x19d0e33c) | not 0 after a close: the recorder forgot that stream | PROVEN |
| 16 | 0x1832cca4 | u8 | 4: mode of the algorithm for type 1 | 5: voice detection recording took over; 2 or 3: two-channel recorder | PROVEN |
| 17 | F + 0x144 and F + 0x44 | u32, u32 | Frames written by the DSP and read by the AP: 0 or 1 apart | 16 apart, or about 8192 bytes waiting: **the AP is the brake**. 0 apart at a slow pace: the DSP is | LIKELY |
| 18 | 0x20107065, if 0x20107067 is not 0 | u8 | Percent of time the AP's core slept | near 0: the AP itself is overloaded | PROVEN |

**O** = the word at 0x184d1154. Use it only if it is aligned, inside the AP's heap, and the word at O is 0x18292ea0 (its method table). Per stream there are 4 bytes at O + 0x7c + 4 × id: answers,
sequence number, users, state.

**F** = the shared buffer of the recorder. It has no fixed address. LIKELY it is in the block of 0x4b000 bytes whose address is at 0x184cfdd4: look there once per open, in steps of 64 bytes, for the word
0x55aa5a5a with 16 at +8 and 0x2000 at +0x10. The wake word's buffer looks the same: take the one whose +0x144 moves. If there is none, leave row 17 out.

**Decoding 0x40000060** (as `hal_cmu_axi_sys_get_freq` 0x114268): bit 25, or bits 11 and 12 = 192 MHz level; bit 11 without 12 = 104 MHz if bits 0 and 1 of 0x400000a8 are 0, less
otherwise; without bit 11 the field of bits 9 and 10: 2 = 104 MHz, 3 = 52 MHz; otherwise bit 8 set = **24 MHz**, clear = lowest.

**Do not read:** the DSP's own RAM (0x2088xxxx to 0x208fxxxx), where its log and the other half of the message channel are. If it is powered down the read may hang the AP. A heartbeat or a load figure of the DSP in
shared memory does not exist: "hifi4 alive:%d", "data lost(%u)", "[%u]timeout:" and the load line only go to its log. Address and size of that log are at 0x184c4d04 and 0x184c4d08; the stock's
crash path saves it (section 6), which is the better way.

### What the values together say

| Rows | Result |
|---|---|
| 1 normal, few frames at the phone | Not the capture: the link, or the service behind the socket |
| 17 full | Brake on the AP side (4.4) |
| 2 or 4 too low | Clock not asked for, or cleared by a crossing release (4.2). Asking again for user 0x1d, level 0x13, should cure it within the running stream: a cure is the proof |
| 4 right, 5 wrong | Governor and hardware disagree. Asking again does not help, releasing all and asking again would |
| 7 or 8 wrong | PSRAM slow (4.3) |
| 2 to 8 right, 17 empty, 12 or 13 above the healthy value | Second user or second algorithm (4.1), and the row names it |
| 2 to 8 right, 17 empty, 12 and 13 healthy | Something inside the DSP that the AP does not know of: an instance whose remove was not done. Only its log helps further |
| 9 apart for seconds | The DSP is stuck or cannot keep up with messages: no further open will help, only a restart |

If only six values fit into a report: rows 1, 2, 4, 5, 9 and the three bytes of row 13.

## 6. All candidates, in the corrected order

1. **DSP too slow or stuck:** sections 3 and 4.
2. **The AP as the brake:** 4.4.
3. **Filter and converter rate disagree. The measurements speak against it.** For 16 kHz the stock runs the converters at 96 kHz and divides by 6 in a filter (row 16000 of table 0x18299d34). Converter
   bits left at 0 mean 16 kHz directly (`hal_codec_set_adc_down` 0x105b2d5c); behind them the filter gives 2.67 kHz, exactly one frame per 360 ms.
   - It could arise if a set-up is followed by a close without a stop: `hal_codec_setup_stream` 0x105b49c0 skips bits, coefficients and factor if flag 0x184f655d is set and the rate index 0x184f6560 is
     unchanged (0x105b5060 to 0x105b5068). Only `hal_codec_stop_interface` 0x105b5c70 clears the flag; `hal_codec_close` 0x105b3a14 does not.
   - The flag is in .bss: it never survives a restart.
   - Against it: not 360 but 377 to 398 ms, rising, and a close and open did not cure it.
4. **A timeout that hands on empty buffers:** not in the capture source (0x2c00bd24 gives a frame only when the DMA has moved). On the AP the waits are 5, 10, 50, 500 and 1000 ms. The DSP's `1xN-pcm` (DSP 0x1bc08034)
   has a "[%u]timeout:" message; its length is UNKNOWN.
5. **A reset that does not reset the codec:** possible, not shown. `hal_codec_open` 0x105b374c only clears the codec's reset; only the close sets it.
6. **Wrong clock source of the codec after a warm restart:** unlikely. The source is a constant (0x20100d1a = 1, the crystal) written at every open (0x1039f0). Correction: the divider
   (0x50300070 bits 20 to 23) is **not** written at a set-up. With the crystal the stock jumps over that call (0x105b501a to 0x105b504e) and relies on the value after the codec's reset. A leftover there
   would be a constant wrong pace, which the measurements do not show.
7. **Supply or bias of the microphones off:** does not fit. It gives silence at full pace, because clock and DMA go on. Opus leaving out silent frames is unlikely: the stock's options have no such key, and silent
   frames of about 16 bytes arrive in the log of `VOICE-GATE.md` 9.3.
8. **Stale program or library of the DSP:** excluded, both are copied at each AP start (4.3).

### How to tell them apart without firmware 108

1. **Fetch the crash file of that reboot first** (`/mnt/nand_data/syslog/rn_crash_*.lz4`): the crash path also saves the DSP's log (0x1087979c). "data lost" = the DSP is too slow (1). "[..]timeout:" = 4. "malloc fail" or "!buf" = its heap.
   No file = a watchdog or hardware reset.
2. If it happens again:

| Check | DSP slow (1) | AP brake (2) | Filter (3) | Timeout (4) | Supply (7) |
|---|---|---|---|---|---|
| Spacing of frames | irregular, may get worse | normal for the first 10 to 20 s, then that of the reader | 360 ms, constant | multiples of the wait | 60 ms |
| Close and reopen | stays or gets worse | cured if the reader is well again | cured if the stop ran | UNKNOWN | stays |
| Two-channel recorder | slow, another factor | the same | also a sixth | UNKNOWN | silent, full pace |
| "ADC1 DSF SETUP" in the log at the start | present | present | missing | present | present |

   Whether that log line reaches the saved system log is UNKNOWN. Registers for the filter: 0x50300084 to 0x50300094 must have bits 0x60 set; 0x50300608, 0x503000e4, 0x503000f0 are worth saving too.

## 7. What survives which restart

- A software restart (`system_reset` 0x105c1d50) and the reboot after a crash (end of `board_reset` 0x108c56e4, at 0x108c589a) both end in `pmu_reboot` 0x1125dc → `pmu_sys_ctrl(0)` 0x112188, which soft-resets the
  power chip in the same way (PROVEN). So if "by hand" was a software restart, **no register survives one of them and not the other**: the fault arose within that boot, in the ten minutes before the stream was opened or with it.
- In the part of `pmu_sys_ctrl` that was read, the codec's analog block (0x1000) is not reset.
- Resets by a held key or a watchdog were not read, and which kind the two restarts were is not known.
- Within one boot, a close and an open reset: the codec (if the stop ran), the AP's counts, the clock request. Not: the DSP, its heap, its instances, its libraries, the PSRAM clock.

## 8. Our own driver

- It cannot meet 1, 2, 3 or 4: no DSP, no flag "already set up", and it writes converter bits, factor and all coefficients at every start. Microphones, filters and encoder are on the processor that also sends.
- It could meet 5 and 6. What it does about it (reset before the first start, a check of the pace) is in `audio.md`.
