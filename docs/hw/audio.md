# Microphones: codec, bone conduction, array, the stream to the phone

Driver `firmware-rewrite/bsp/audio.c` (interface `audio.h`), stream `bsp/audio_stream.c`, encoder `bsp/audio_opus.c` (made by `audio_opus.py`),
on our link `nuttx/rayneo_audio.c`. Tests `tests/audio/`.

Reference: stock 1.0.4.12. Addresses are functions of its AP image unless another core stands before them.
PROVEN = read in the code or seen in a comparison. LIKELY = fits everything seen, not shown. UNKNOWN = not known.
**Nothing here has run on the real glasses.** Section 14 is the first test there.

## 1. Which core does what in the stock

| Core | Job | State |
|---|---|---|
| AP | handles inbound SMF device requests for the HiFi4 graph and configures its codec (`smf_device_start_intcodec` 0x1054e594, stop 0x1054e4b4) | (stock-audio part 2, PROVEN) |
| HiFi4 DSP, `nuttx_audio.bin`, NOR 0xE10000 | captures by DMA, runs Elevoc `up` for processed capture and encodes Opus. Wake stream `0x1b` consumes the BTH `vad` ring and issues its own confirmations | (stock-audio part 3, PROVEN) |
| BTH (M33) | samples `codec2` by DMA. Stream `0x18` uses front mic and VPU for first-stage voice processing and fast keyword detection. Stream `0x62` adds the left mic for LifeLog. Both write the shared `vad` ring | (stock-audio part 3, PROVEN) |
| APC1 | nothing with the microphones | PROVEN |

In 1.0.4.12, DSP streams `0x1c–0x1e` process **five inputs**, map `0x3d000`, at 16 kHz and 16 bit. Their `up` outputs have two, one and two channels respectively. Stream `0x1f` reads only the raw VPU channel, map `0x20000`. In 1.0.7.22, `0x1e` uses four air mics, map `0x1d000`, and one `up` output. See the shipped `smf.json`, 1.0.4.12 lines 488–512 and 710–721. (stock-audio part 2, PROVEN) (stock-audio part 3, PROVEN)

The AP preloads the NAND `wakeup` and `up` DLLs during audio-service startup. The M33 `vad` DLL comes from raw NOR at `0x2830b000`. The separate `up` licence exchange follows a successful source-start call for selected IDs `0x1c–0x1e` in 1.0.4.12. The source Add is asynchronous. (stock-audio part 1, PROVEN) (stock-audio part 2, PROVEN)

## 2. The five microphones

All five, **the bone conduction sensor too**, are PDM microphones on the codec. The sensor has no I2C or SPI bus and no registers of its own (PROVEN: the stock's only path to it is the codec map).

| Channel of the codec | Digital input | Microphone (names of the stock's test streams) | Stock |
|---|---|---|---|
| 0 | 0 | left | used |
| 1 | 2 | right | used |
| 2 | 3 | right 2 | captured and given to the sound algorithm with the others. Its contribution to the output is UNKNOWN |
| 3 | 4 | front | used |
| 4 | 5 | VPU = bone conduction | used |

Pads (`hal_iomux_set_dig_mic` 0x1066a4, PROVEN): clocks 0x42, 0x44, 0x46, data 0x43, 0x45, 0x47, function 1, no pull. Six inputs on three data lines: two microphones share a line, one per clock edge (LIKELY).
PROVEN is the numbering in the software. That "left" is the left temple is LIKELY, and section 14 checks it.

BTH clears initial DMA payloads and decrements `muteindex` at `0x2c00bec4–0x2c00befc`. (stock-audio part 2, PROVEN) HiFi4 configures `muteindex=2` on the five-channel processed graph and contains the same diagnostic at DSP file offsets `0xfb3c3` and `0xfb3eb`. Two muted 15 ms blocks on HiFi4 are inferred from that evidence. (stock-audio part 2, LIKELY)

## 3. Switching them on

Ours does the steps of this table in this order (`switch_on()`), the same values as the stock unless noted.

For stock HiFi4 capture, the AP sends the source Add at `0x108ac152` before codec setup. The graph requests the device through SMF `0x0f3`, which the AP dispatches at `0x1056e65e` to `0x1056f8a8` for start or stop. The graph’s DMA source transfers samples, and the M33 graphs source their own `codec2` stream. (stock-audio part 2, PROVEN) (stock-audio part 3, PROVEN) The exact HiFi4 ordering of DMA activation, the device request and AddResponse remains open. (stock-audio part 2, UNKNOWN)

| # | Step | Stock function | State |
|---|---|---|---|
| 1 | identity of the power chip, registers 0 and 1 = 0x18f0, 0x0650 | type byte 0x2010731a | the emulator's answer; **the real one is LIKELY the same, UNKNOWN until read** |
| 2 | block that holds the codec (power domain 0x40085044, clock, reset). Already on after the boot path | `hal_psc_bth_enable` 0x10194e38, `hal_cmu_bth_clock_enable` 0x101958e4, `hal_cmu_bth_reset_clear` 0x10195944 (from `hal_cmu_main_module_init` 0x10195dd0) | steps PROVEN; on at our entry LIKELY |
| 3 | microphone supply voltage 2.2 V, resting state of the analog parts | `pmu_open` 0x10193ac6, `pmu_codec_mic_bias_set_volt` 0x10fc18, `analog_open` 0x105b0b54 | PROVEN; the stock does it once at boot |
| 4 | **the end of a close**: reset of the codec set, clocks off, power domain off, crystal buffer off. Ours at every start, see below | `hal_codec_close` 0x105b3a14: `hal_cmu_codec_reset_set` 0x103a7c, `hal_cmu_codec_clock_disable` 0x103a58, `hal_psc_codec_disable` 0x10194f64 | PROVEN, the place is ours |
| 5 | codec clock in its block, crystal buffer, power domain 0x4008506c, clocks, reset, "this side takes the samples" | `hal_cmu_codec_bth_clock_enable` 0x104d94, `hal_psc_codec_enable` 0x10194ef0, `hal_cmu_codec_clock_enable` 0x1039f0, `hal_cmu_codec_dma_ack_select` 0x1039b4, `hal_cmu_codec_reset_clear` 0x103a94 | PROVEN |
| 6 | codec set-up, five channels, microphone to channel, 96 kHz inside, filter to 16 kHz, +12 dB | `codec_int_open` 0x105ab0e0, `hal_codec_open` 0x105b374c, `hal_codec_setup_stream` 0x105b49c0, `hal_codec_set_adc_gain_value` 0x105b272c | PROVEN |
| 7 | microphone supply on (power chip 0x3b, 0x39), 1 ms; analog converter block 0x31xx | `pmu_codec_mic_bias_noremap_enable` 0x10fb28, `pmu_psc_ana_enable` 0x113010 | PROVEN |
| 8 | DMA, then the clock lines, pads, converters, sample queue emptied, go | `hal_codec_start_interface` 0x105b3dac | PROVEN |

**The reset before the first start.** The stock's open only *releases* the codec's reset; what has *set* it is the close before. In the stock that is enough, because it always closes what it opened. Our first start follows
whatever ran before: after a restart out of another firmware the codec could still be on, with that firmware's values in registers which the stock's set-up does not write (the divider in 0x50300070 bits 20 to 23 is one of them, and it
makes the pace). So every start of ours begins with the stock's own close from its first switch on, in its order: 0x40000188 = 0x400, 0x400800c8 = 2 (reset), 0x4000017c = 0x400, 0x400800a4 = 0x0e (clocks), the five steps of domain
0x4008506c, the crystal buffer, then the two switches of the codec in its block. The stock has no wait inside this sequence and none between a close and the next open; the reset stays set until the domain is up again, which takes two
waits of 16 slow ticks, so the registers start from their reset values in any case. One difference: the steps of the domain are done only if they are open, as the stock's own *enable* does it. On a domain that is off, the first step of the
stock's *disable* would switch it on for a moment.

**The divider is read, not written.** On the crystal the stock never writes 0x50300070 bits 20 to 23 and takes what the reset leaves there; neither does ours (both change only bits 26 to 31 of that register). Its value after the reset is UNKNOWN,
LIKELY 0: in the stock's table the rows for the crystal (0x18299d8c, 24,000,000) have divider 1, which `hal_codec_adc_set_div` 0x105b3100 would write as 0; the rows for a PLL have 8, written as 14. `div` in the report is what was found; the pace
check judges it.

Off is the way back: `hal_codec_stop_interface` 0x105b5c70, `hal_codec_stop_stream` 0x105b3b6c, `hal_codec_close` 0x105b3a14, supply, domain, clocks.

Analog bus (`hal_analogif_reg_read` 0x106c1c, `_write` 0x106d30): address = slave << 12 | page << 10 | register; pages are selected by writing 0xa000 | page << 4 to register 0. Hardware lock 0x400000c8,
for the radio's slave also 0x40080108. Ours takes both with a limit and gives up after three failed transfers.

**Pin 0x4d** is "mic LDO" in the stock's driver table (`mic_ldo_enable_driver_open` 0x108d9d04). In the board's code it is the reset line of the right panel, so this is LIKELY a leftover
from another board. Ours leaves it to the display driver. If it is the supply after all, the microphones die with the screen: step 7 of section 14.

From the display side, read in the code (PROVEN): `mic_ldo_enable_driver_open` runs once, from `board_late_initialize`, and only sets the pin high. Nothing under that name ever sets it low. In
the recorded start of the stock the panel code had set it high before, so the call changed nothing. The panel code does set it low: for 5 ms at each screen on, and from each screen off
(`iv_panel_screen_off` 0x1074fa14, `iv_rst_off` 0x10750ed6) to the next screen on. A microphone supply at this pin would therefore be off in the stock too whenever the screen is. Whether
the stock ever records with the screen off was not found in its strings, so this makes the leftover more LIKELY and no more.

### Clocks: is anything here fed by the second PLL?

No. Our image never starts the stock's second PLL (`docs/hw/boot.md` section 1, `docs/hw/bt.md` section 2), so each clock was followed to its source:

| Clock | Source | State |
|---|---|---|
| converters, PDM clock lines, filter | the crystal. `analog_aud_pll_open` 0x105b0614 (first call of `hal_codec_open`) goes to the crystal path if byte 0x20100d1a is not 0; it is 1 in the stock's initial data, and the only functions that name it read it. The same byte chooses the crystal's switch 0x0e over 0x16 at 0x400800a0 | PROVEN (code and data) |
| which codec path | crystal: analog 0x1006 bits 0x140. The PLL path would set 0x1006 bit 0x400, 0x101b bits 0x30 and start PLL 1 through 0x400000e4; neither the stock's start nor ours does | PROVEN, recorded |
| bus of the block that holds the codec | 0x50000060. The boot code sets 0xa000 there, the gates of the doubled and quadrupled crystal; the PLL has other bits (17, 18), which only the second processor's program sets, and we do not start it. What the block's own divider stands at after a reset is the crystal | bits PROVEN, the divider LIKELY |
| from the crystal to 16 kHz | the crystal has 24.000 MHz, the codec's rates are made for 24.576. A resampler in the codec makes up for it: 0x503000f0 = 0x3e800000 = 24.000 / 24.576 in Q30, exactly. Inside 96 kHz, divided by 6 in the filter. No value of a PLL is in this chain: the stock jumps over `analog_aud_freq_pll_config` 0x105b04e4 and over the divider behind it if byte 0x20100d1a is not 0 (0x105b501a to 0x105b504e) | PROVEN |
| metal of the power chip | the owner's glasses: **corrected 2026-12-10:** PMU register 0 reads 0x18F0 on the owner's glasses (201, direct read). The stock's derived 'metal version 1' (read_hw_metal_id) is this same chip, not register 0x18F1. `pmu_get_metal_id` 0x10192778 is asked only by the external-codec drivers of PMU types 4 and 5 (`analog_open` picks the driver by type: 6 takes the table 0x18299430, whose functions do not ask) and by `analog_aud_pll_open` / `_close`, but only on their PLL path, where the stock stops with "CODEC NOT SUPPORT PLL SEL" (`_close` with metal 1, `_open` with any metal). From the crystal both go to `analog_aud_osc_clk_enable` before. So nothing in the stock's recording depends on it, and `audio.c` accepts every metal of 0x18fX | PROVEN in the CPU emulator: boot, start and stop write the same with metal 0 and 1 |
| DMA0 | the processor's bus; `hal_dma_open` 0x105b78c8 switches no clock | PROVEN |
| processor and buses | 52 MHz = level 11 of `hal_cmu_sys_set_freq` 0x104120: the doubled crystal, no PLL | register values PROVEN, that the level stands at 11 LIKELY (`docs/hw/boot.md` section 4) |

One thing that the stock does when it starts that PLL is for the codec by its name: `pmu_usbpll_codec_clock_buf_config` 0x10191270 switches a second crystal buffer on (analog 0x2c0f bit 3; bit 1 is
the codec's own). BOOT2 does not. What it feeds is UNKNOWN; the stock never runs the codec without it, so ours sets both bits and, like the stock, leaves them on. No PLL is started by that.
`registers.py` fails if our start or stop writes any switch or selection of a PLL.

## 4. How the samples reach memory

| | | State |
|---|---|---|
| sample register | 0x5030001c, one halfword per channel in turn: 0, 1, 2, 3, 4, 0 … | PROVEN |
| controller | **DMA0, 0x401a0000**, this processor's own (the stock uses the DSP's). Channels 0 to 5 only, as `hal_dma_get_chan` 0x105b74cc | channel rule PROVEN |
| request | the codec is request code 0 in the switch 0x40000270 (`hal_cmu_sys_periph_dma_cfg3_req_init` 0x10195aac). Ours lends it line 8 (bits 23..18), the second UART's, which nobody uses | code 0 for the codec LIKELY |
| descriptors | 16 of 800 halfwords in a ring, control 0x08248320, configuration line << 1, peripheral to memory, bit 19; made like the stock's (`hal_dma_init_desc` 0x105b6f10, `hal_dma_sg_2d_start` 0x105b7060) | PROVEN |
| addresses | the DMA sees SRAM at +0x01000000 (`addr_remap_cpu_to_dev_internal` 0x12e4f0) | PROVEN |
| format | 16 kHz, signed 16 bit, 160,000 bytes/s; ring 160 ms in uncached SRAM | from the stock's configuration |
| no interrupt | the driver reads the destination register of the channel; a read waits at most as long as the caller says | ours |

If the codec's small queue overflows, the channels LIKELY shift and stay shifted until the next start, which empties the queue. While the DMA runs it should not overflow; nobody has tried.

## 5. How the stock starts the DSP (study, not used)

1. The distributed `nuttx_audio.bin` is 1,461,920 bytes. `dsp_open` at `0x1059da14` copies a 4 MiB NOR window from `0x30e10000` to PSRAM at `0x1bc00000`, synchronizes the AP cache at `0x1059da3a` and checks the header’s TCM bounds. The header supplies vector `0x1bc00460`. (stock-audio part 1, PROVEN)
2. PSC powers the DSP at `0x10195330`. The clock-enable helper at `0x103dcc` reads `0x40080000`. The CMU writes are in reset handling at `0x103e54` and CPU-vector setup at `0x103eb4`. The AP requests a 2 ms delay, releases the CPU at `0x103ef0` and installs watchdog IRQ 12. (stock-audio part 1, PROVEN)
3. The AP opens BES IPC channel 0 from `0x12beb4`, publishes its control-array address at `0x20afffa0` (`0x105bd798–0x105bd7a6`) and uses doorbell `0x40000090`. Its resource-table pointer is `0x23c00260`. The AP waits for both ring addresses, then brings up OpenAMP and binds `smf_m55c0_hifi4`. Media readiness is a later ICS check at `0x10570b34` and `0x1056ba28`: bit 4 for HiFi4 in `ICS+0xf`, checked alongside APC1 (CPU 2) and BTH (CPU 6). (stock-audio part 1, PROVEN)

[DSP startup and transport](stock-audio/part1-dsp-start.md)

## 6. Which way, and why

**The default image reads the codec Alone.** The optional D2 trial also runs a mono capture through HiFi4.
In that mode the AP configures the same codec, and HiFi4 owns the DMA from its sample FIFO. [D2](audio-dsp.md#d2-what-is-built-what-has-been-shown-where)

| | Through the DSP | Alone |
|---|---|---|
| needs | DSP startup and SMF readiness from §5. At audio-service startup `0x108dcf14` stages `wakeup` at `0x3b600000` and `up` at `0x3b650000` from active NAND. The normal auth hook follows source start. (stock-audio part 1, PROVEN) | about 220 register steps, all the stock's own on this processor |
| bone conduction | only as input of the algorithm, or the raw stream 0x1f alone | raw, at the same time as the others |
| array | the algorithm's output | ours: section 7 |
| risk | many parts, none of them ours; the DSP's program is the stock's | the DMA request line is LIKELY, not PROVEN (section 4) |

In 1.0.4.12 the selected stream gates normal auth, and the mode byte independently chooses the challenge/SET/status target at `0x106111e8` and `0x10611258`. Modes 2/3 use `0x1c`, mode 5 uses `0x61`, and other modes use `0x1d`. Direct VAD recording has its own hook at `0x108afc7e`. In 1.0.7.22, mode 6 uses `0x1e` and mode 7 sends challenge/SET to `0x1c` and reads status from `0x1d`. (stock-audio part 1, PROVEN)

The stock HiFi4 path configures the codec through the AP and transfers samples through the DSP. The DMA0 request match for our path is LIKELY from the AP request switch (§4).

## 7. The driver

`audio_start(AUDIO_BONE | AUDIO_ARRAY | AUDIO_BOTH, AUDIO_AHEAD | AUDIO_AROUND)`, `audio_read()` 10 ms at a time, `audio_set_pickup()` while it runs, `audio_stop()`, `audio_status()`.

- **Bone** = channel 4 after a 100 Hz high pass, nothing else. Not filtered further: what the sensor gives is what the app gets.
- **Array, around** = the loudest of left, right and front (2 dB louder for 100 ms to change, 10 ms cross-fade). Adding them up would cancel pitches of a voice from the side.
- **Array, ahead** = left + right, minus what an adaptive filter (24 taps, learns only while the sides are loud) finds in left − right. The front and the wearer's own mouth are equal on both sides and stay.
  **Limit**: it learns only while the sides have at least a quarter of the front's energy. Two people who talk without any pause at the same time: the side one stays until the front one pauses (seen in the host test of `emulator.py`'s signal).
- **Right 2** is measured, not used. This is our choice: what the stock does with it is UNKNOWN (section 2).
- **Voice flags** `wearer` (bone channel) and `someone` (array): 9 dB above the quietest of the last seconds, above −60 dBFS, for 30 ms. The thresholds are guesses until real levels are known.
- **Errors** (`audio_status.error`): 1 bus to the power chip, 2 another power chip, 3 block has no power, 4 codec, 5 DMA, 6 no sample within 50 ms, 7 samples stopped, 8 wrong pace. Every failure switches everything off again and the next start works.
- **Pace**: the samples are counted against the 6 MHz counter 0x40000288, second by second, all the time. `hz` in the report is [the last second, the slowest, the fastest since the start]; 16000 = 100 frames a second. So a drift shows in the numbers.
  - The **first second** after a start decides: below 14400 or above 17600 the microphones go off and on once, completely (about 15 ms; the stream's numbers go on, its first second holds wrong sound). `wrong` in the report keeps what that second was; 0 = it was not needed.
  - If the first second after that is wrong too: error 8, everything off, the stream closes and is not tried a third time. The next request starts anew.
  - Later seconds never switch anything off. A reader that comes late by 80 ms or more each time gives no numbers: the ring may have gone round.
  - Why this counter: it comes from the crystal, as the codec's clock, and NuttX's time is made from it. The rate of the slow counter behind `io_ms()` is UNKNOWN on the chip (`boot.md`); a check that can switch the microphones off must not rest on it. With the slow one the
    emulator gave 16384, because its slow counter has 16000 Hz and not 16384. The 6 MHz counter stands still in deep sleep (`power.md`): our image has none so far, and later not while the microphones are on. A crystal with a wrong frequency is not seen, it is the same for both.
  - What it is for: `stock-slow-capture.md`. In the stock a capture at a sixth of its pace went on without any error.
- **No hang**: every wait has a limit, a block without power is asked with the bus fault masked, at most three tries on a dead analog bus. A bus access that never ends (not a fault) would end in the watchdog.
- One owner: the stream of section 8. R7's `kris_audio.c` (its pages, business 0xF2) now takes its packets from the same stream. It used the emulator's DSP model, which on the glasses is memory without power.

## 8. The stream to the phone

Messages as the app knows them: business 0x0D, type 58 opens, type 59 carries one Opus packet; fields, answers and keys in `audio_stream.h` and `lens-native/firmware/docs/PROTOCOL.md`.

- **60 ms packets (16.7/s) unless `rate` says otherwise**, one notification each. With 27 notifications/s that leaves room for replies; `rate` 0 (50/s) needs the faster link measured on 2026-12-08 (about 100/s).
- **The queue has a bound** (`lag`, 2 s without the key), **drops the oldest** and counts, and replies overtake it. This is `rayneo_link_send_sound()`'s contract: `audio_stream.h`, `audio_stream_port.sound`.
  Seen: 27/s and 20 ms packets for 60 s: 1620 sent, 1355 dropped, nothing older than 500 ms with `lag` 500; with 60 ms packets no drop.
- **`{"rc":1}`** gives one channel: the array, "ahead". Two channels: 0 = bone, 1 = array.
- Microphones that go dead are started again up to three times; the numbers go on.
- A fold closes the stream, as in firmware 107.

**The encoder is CELT, the frequency half of Opus, not SILK.** Every Opus decoder takes it (the app's is the system's). Reasons, all measured on the Mac with the same speech-like signals:

| | SILK, complexity 0 | CELT, ours |
|---|---|---|
| processor, two channels, 60 ms | 67.7 M instructions/s | 18.5 M (20.1 at 40 ms, 23.0 at 20 ms) |
| processor, one channel | 34.1 M | 11.5 M |
| quality, bone / array, 60 ms, two channels (dB, band-weighted) | 6.3 / 13.6 | 20.3 / 21.8 |
| delay of the codec | not measured | 2.5 ms |

Our packet is 239 or 240 bytes: 20 ms one Opus frame, 40 ms two, 60 ms three, constant size. Each packet starts without prediction from the one before, so a lost packet costs only itself.
Source: libopus 1.5.2 (BSD), only the parts used, generated by `audio_opus.py` from the release archive with its checksum. Mixing costs 3.5 to 7.3 M more.

In stock 1.0.4.12, Translate requests 248 bytes and forwards the data from byte 8 with the actual read length minus eight (`0x1074c7ac`). The AP strips both prefix words without decoding them. (stock-audio part 2, PROVEN) The words’ values and the stock stereo assignment of wearer and others to sample slots remain open. (stock-audio part 2, UNKNOWN)

**Processor budget.** Two channels with "ahead", mixing and encoding together (`cost.py`): 26 M instructions/s with 60 ms packets, 27 M with 40 ms, 30 M with 20 ms. That is 50, 53 and 58 % of 52 MHz if every instruction took one cycle; it takes more, so these are lower bounds. 52 MHz are LIKELY (`docs/hw/boot.md` section 4; measured at every start). The real
number is in the report: `stream.load` and `mic.load` are thousandths of real time. Above about 800 together, sound gets lost; then the stream needs `rate` 2 (the cheapest) or a faster clock, which is the boot side's to give.

Two things the first run of the whole image brought to light, both repaired:

- The encoder in the image had none of the Cortex-M55's DSP multiplications: our condition asked for a macro GCC does not define, and `cost.py` counted a build that had them. Now 428; `run.py` compiles the file as NuttX does and fails below 300.
- The audio thread goes before the link and the user interface. A processor that could not keep up left them nothing, not even the request that closes the stream. Now a packet made without a single wait for sound is followed by a pause of a sixth of its length;
  `stream.late` counts them, `mic.lost` the sound that did not fit.

## 9. Why the stock's voice detection is silent beside the 2-channel recorder

On the glasses with 107, voice flags worked beside mono capture and no voice frame arrived beside the two-channel recorder.

- The 1.0.4.12 stereo recorder uses mode 2 or 3, which selects `0x1c`. VAD Ready sets mode 4 and uses the same ordinary selector at `0x108afcac` to open `0x1d`, which can share a mono recorder’s existing source. LifeLog sets mode 5 and starts `0x61` directly at `0x108ae750–0x108ae826`, consuming BTH’s `vad` ring. Ordinary mode 5 selects raw left (`0x3a`) in 1.0.4.12 and `0x64` in 1.0.7.22. The 1.0.7.22 LifeLog call still starts `0x61` at `0x1095ecd6`. (stock-audio part 2, PROVEN) (stock-audio part 3, PROVEN)
- Contention between two HiFi4 sources on the main codec could explain the Ready or recorded-output symptom. The cause of the disappearance of results 16–19 from the BTH VAD/VPU path is still open. (stock-audio part 2, LIKELY) (stock-audio part 2, UNKNOWN)
- AP result enums are downstream of the M33 stream callback. The DLL emits raw u32 8 or 9 for the two qualifying keyword decisions and 7 on a negative process return. (stock-audio part 4, PROVEN)

The M33 VAD switch endpoint and its `0x18/0x62` streams are separate from HiFi4 capture. The live pickup-mode setter at `0x1061111c` checks the `0x1c` ID range through `0x1056df2a`, which permits a mode-2/3 Set before Add. (stock-audio part 2, PROVEN)

Our capture computes voice flags from the same buffers it encodes.

## 10. What was shown, and how

| Claim | Shown by | Where |
|---|---|---|
| our start and stop write what the stock writes, in its order, with at least its waits | `tests/audio/registers.py`: the stock's functions and ours, compiled for the target, in a CPU emulator (Unicorn), with four different contents of the untouched registers. 135 registers equal after the start, 138 after the stop. **Start:** the stock's side is its boot, the end of its own stop (section 3, "the reset before the first start") and its start. With the codec left on before: our 221 steps among the stock's 357, all switches the same; with the codec off: 220 among 356, without the five steps of the domain. No PLL switched or selected. **Stop:** 34 of 34 steps among 101 | CPU emulator |
| the CPU emulator runs the stock's code as its Cortex-M55 does | it has no 64-bit shifts of its own and took them for an `orrs` without an error. `tests/armv81m.py` does them, and the run stops at an instruction it does not know. None of them is in the stock's start, stop and DMA; as a check the stock's `analog_aud_freq_pll_config` (not used, section 3) gives the words calculated by hand: 0x20c49ba6 for 24.576 MHz x 16, 0x1e1b089a for 22.5792 MHz x 16 | CPU emulator |
| … with the owner's power chip | the comparison runs with register 0 = 0x18f0 and the derived metal 1, as on the owner's glasses; the stock's side with the derived metal 0 writes the same (`pmu_get_metal_id` returns the derived value; register 0x18f1 until 2026-12-10). The main chip's own metal (`hal_get_chip_metal_id`, asked 24 times by `pmu_module_set_volt`) 0 or 5: the same writes | CPU emulator |
| the DMA is set up as the stock's driver does | 16 descriptors and 9 registers of the channel equal to the stock's own driver | CPU emulator |
| every failure ends with the right error, everything off, and the next start works | ten faults (dead bus, bus locked, other power chip, no power, codec silent, no channel, no samples, samples stop), the longest 101 ms until everything is off. Wrong pace, a sixth and the double: one restart after 1.0 s; wrong again: off after 2.0 s with error 8, and the next start works | CPU emulator |
| the pace check | `test_sound.c`: 1/52, 1/6, 0.5, 0.88, 1.12, 2 and 6 times the pace, once and twice, with the pickup changed meanwhile; 0.92 to 1.08 with readers late by 0 to 120 ms: no false alarm; nothing at all after the restart: error 6; half the pace and a slow drift later: only in the report | Mac |
| the test finds errors | four altered versions of `audio.c`, all four reported as failures (13, 13, 13 and 5 lines) | CPU emulator |
| filter, mixing, voice flags, levels, fixed-point arithmetic | `test_sound.c`, 17,953 checks with address and undefined-behaviour checks | Mac |
| request parser, messages, bound, drops, restarts, folding | `test_stream.c`, 47,547 checks | Mac |
| the app reads our packets | `app.swift`: the app's own files `MicWire.swift` and `OpusCodec.swift` decode our messages: every field as meant; distance to what went in 24.0 dB (one channel), 28.2 / 25.0 dB (two, 20 ms), 15.1 / 16.1 dB (60 ms); the other microphone below −62 dB; after a lost packet no worse than before it | Mac |
| focus | an artificial room without echo: a voice at the side 14 dB lower "ahead" than "around", the front one unchanged | Mac |
| the parts work together in the image: sound | `tests/audio/emulator.py`, the complete trial image (commit 6af96b8 and the pace check, 1,818,976 bytes, SHA-256 e47b6951…), the made-up codec of section 11, our messages over the link of `tests/bt`, decoded by the app's own files. Four kinds of stream, 12 s each: 16.6, 24.9 and 49.8 packets/s, none lost; `hz` 16000 to 16016. Channel 0 holds the wearer's tone at −24 dBFS and every other tone below −76; channel 1 the front one at −30 and the wearer below −92. The tone from the left: −30 "around", −65 "ahead" | Renode |
| … samples stop in the middle | the driver starts the codec again once, 80 packets without a gap in their numbers | Renode |
| … wrong pace | a start with 2667 samples/s: the driver starts the codec again after the first second, then 16000, `wrong` 2667, 60 packets without a gap in their numbers. 32000 twice: error 8, everything off, the stream closed, no restart by the stream; the next request gets 16000 | Renode |
| … start and stop | 20 times in turn through the four kinds: first packets right, everything off after each | Renode |
| … disconnect in the middle of a stream | by the phone and by a timeout: microphones off, nothing sent to the next connection, which can open the stream again | Renode |
| … display beside two channels in 20 ms packets | 12 full pictures, each acknowledged after about 0.13 s and equal on both lenses a second later; 833 sound packets in that time, none missing. The test asks for a screen that stays on, as the app does: without it the screen goes off after 15 s and the twelfth picture is not shown | Renode |
| … fold | closes the stream, a request while folded is refused, it opens again afterwards | Renode |
| … no codec | three requests, three times error 4, everything off, the link goes on | Renode |
| … processor too slow (24 M instructions/s) | two channels, 20 ms, "ahead": a quarter of the sound is lost and counted, the link answers within 0.5 s (the first answer, the others 0.06 s) and the stream closes; one channel loses nothing | Renode |

`python3 tests/audio/run.py` runs all but the Renode rows; `cost.py` gives the processor numbers of section 8. The Renode runs had 40 M instructions/s (a guess: 52 MHz with a quarter of the cycles lost to the memories); encoding two channels took 40 to 51 % of that, mixing 8 to 14 %.

## 11. What the models make up

Everything that passes against these proves nothing about the chip:

- **Registers (Unicorn)**: a table that keeps what was written. No codec, no microphones, no supply. An address the stock does not touch reads as a fill value.
- **Power chip and analog bus**: answers with the identity 0x18f0 / 0x0650 and keeps every register; the locks are always free; the second processor is always "ready".
- **Power domains**: start switched off and come on at once.
- **DMA**: the destination moves at 160,000 bytes/s from the start (or at the pace that a test asks for); nothing is checked against a request line.
- **Renode**: the emulator has no codec at all. `Microphones.cs` (test only) gives tones because our driver sets the bits it looks at (enable bits, microphone clock, request code 0 on line 8) and puts them where the DMA points, in the order
  our driver expects. Its power, clocks and supply are always there. The emulator's own DSP model (`BesAudioIpc.cs`) is not used.
- **The link in Renode**: no air, no interval, no loss.

## 12. Differences to the stock

| Ours | Why |
|---|---|
| no core voltage steps (0x0d, 0x46, 0x72, 0x115, low byte of 0x74) | the stock sets them again at every start, to the same value (`pmu_rs_adc_freq_config` 0x10fdfc); the supplies belong to the power driver |
| the resting values of the analog parts at every start, not only at boot | nobody else writes them; the same values |
| the end of a close before every start | section 3: the codec may be as another firmware left it |
| one restart if the first second has the wrong pace, then an error | section 7: the stock does not look at the pace |
| block that holds the codec: its steps again, without its processor | the boot path has done it (LIKELY) |
| filter from 96 to 16 kHz: our own curve, same length | the stock's is not ours to copy. ±0.00 dB to 6 kHz, −5.0 dB at 7 kHz, −66 dB from 8 kHz |
| DMA0 and line 8 | section 4 |
| no DSP, no second processor | section 6 |
| sound from this processor's mixer | section 7 |

## 13. Open, and what could go wrong on the glasses

1. **The power chip is another one** (error 2, its identity in the report). The settings are for 0x18f0 / 0x0650 only; then the values for the other must be taken from the stock.
2. **No samples** (error 6): the request code or the line is wrong, or the DMA has no clock. First thing to try: `LINE` and the code in `audio.c`.
3. **Wrong pace** (error 8, or `wrong` not 0): the clock is not what section 3 says. `hz` names the factor: 15625 = the resampler does not work (no error, the sound is 2.4 % too high), 2667 = the filter divides by 6 behind converters that are at 16 kHz already, a half, a third, a quarter … = the divider (`div` in the report, LIKELY 0 is right; write the number down also when all is well).
4. **Channel order or polarity**: if the codec starts with another channel, every microphone has the wrong name. Section 14, steps 3 to 6.
5. **The microphones die with the screen** (pin 0x4d, section 3).
6. **Levels**: gain, noise and the bone sensor's sensitivity are unknown; so are the thresholds of the voice flags.
7. **Processor time** (section 8).
8. **The second processor** must never start the codec's second input while ours runs (our image does not start it).
9. **R7's phone side** for business 0xF2 was tried against the emulator's DSP model; in R8 that model is no longer used, so R7's emulator audio test no longer passes.

### Needed from others

- **IDENT and the app** (`app-compat.md`, "Settled with the app's session"): the app asks for two channels only from revision 107 on. Until the image says so, it sends only `{"rc":1}`: **the array, no bone conduction**. The condition
  from this side is met: type 58 with `flags`, `ch`, `pickup`, `rate` and `lag` was answered by the complete image (section 10). Open there: the 167 bytes of DIAG, and the app's build after 15, which accepts the name `KRIS-NUTTX/`.
- `rayneo_main.c` calls `rayneo_audio_start()` after the link has started (it does, when `rayneo_audio.c` is in the image).
- Nobody else uses DMA0 line 8 or its channel 5 while a stream runs; the driver takes the first free channel from 5 down and gives up with an error if none is free.

## 14. First test on the real glasses

It asks one question first: **does channel 4 hear the wearer's bones and the other channels the air?** The numbers below are in `report.mic.rms`, tenths of dBFS, channels `[left, right, right 2, front, bone]`, over the last whole second.
"Report" means: ask business 0xF3, kind 2, with any text; the answer is `{"mic":{…},"stream":{…}}`.

Wear the glasses. Open the stream with type 58 on business 0x0D, text `{"rc":1,"ch":2,"pickup":"around","rate":2}`, and ask for the report every second.

| # | Do | Must appear |
|---|---|---|
| 1 | open the stream | the report says `"on":1,"error":0,"pmu":"065018f0","alive":31`. `alive` 31 = all five microphones give changing values. Other numbers: sections 7 and 13 |
| 2 | 5 s quiet | five levels that stand still; write them down as Q. `frames` grows by 100 a second, `lost` stays 0, **`hz` is 15950 to 16050 three times, `wrong` is 0**; write `div` down |
| 3 | wearer counts aloud from one to ten | `rms[4]` (bone) at least **20 dB above Q[4]**, `wearer` = 1 |
| 4 | another person, 1 m in front, counts as loudly, the wearer is silent | `rms[0]`, `[1]` and `[3]` at least 10 dB above Q, and **`rms[4] − max(rms[0], rms[1], rms[3])` at least 10 dB lower than in step 3**. If it is the same, channel 4 does not hear bones (section 13, point 4) |
| 5 | tap the left temple of the frame five times with a fingertip, then snap your fingers 30 cm in front of the face | tapping: `peak[4]` the highest of all, above −20 dBFS. Snapping: `peak[4]` at least 15 dB below the highest of the others |
| 6 | rub softly beside the hole of one air microphone after the other | the channel of that microphone is the loudest. Left, right, right 2 and front must come out in this order |
| 7 | leave the stream open, let the screen go off, then on | `alive` still 31, `error` still 0, levels as before (section 3, pin 0x4d) |
| 8 | the app's side: save 10 s from the phone while step 3 is done | channel 0 is the wearer, channel 1 the array; no gap in field 5. `stream.load` + `mic.load` below 800 |

If step 1 fails, the glasses are safe to use further: the driver has switched everything off, and the error number names the step (section 7).
Thresholds 10, 15 and 20 dB are expectations, not measurements: the number that counts is the **difference** between steps 3 and 4.
