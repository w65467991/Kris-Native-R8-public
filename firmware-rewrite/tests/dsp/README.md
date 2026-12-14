# DSP trial and service tests

Run from `firmware-rewrite/` with the pinned archives in `build/nuttx-sources/`
and the owner's 1.0.4.12 stock package. The Kconfig setting selects the local
tool directly on hosts where the shell cannot reopen a process substitution.

```sh
MAKEFLAGS=KCONFIG_OLDDEFCONFIG=olddefconfig python3 -B build_nuttx.py \
  --dsp --lens-revision 107 --workdir build/d3-work --out build/d3
build/venv/bin/python -B tests/dsp/run.py
build/venv/bin/python -B tests/boot/test_image.py build/d3
```

The host peer runs the real ladder, BES mailbox, SMF and capture service. It
checks mono and headed stereo, the live mode Set, PCM slot order, warm opens,
all three hold settings, CRC reuse and recopy, and the same phone open across
a watchdog, link failure or frame stall. It also checks a refused licence.
It runs the codec register model and compiles the app's Swift wire parser and
Opus code from the adjacent `lens-native` tree. Expect
`PASS: 55 ladder and 5 runtime fault cases` and `test_sound: 18097 checks passed`.

The cases for the review of 2026-12-10 (`docs/hw/audio-dsp.md`, last section)
print their own `PASS:` lines: four unverified stops (`no-stop-ack`,
`no-iomux-stop`, `no-stop-readback` with banks that stay on, `reset-stuck`
with a readable reset bit that never falls: no Alone, no DSP, reason logged), the
slice and priority count (`slices`: at most 64 KiB of work between sleeps,
on-demand starts at priority 95), 50 link start/stop cycles with a message
queued and another ringing at the stop (`late-stop`: same notify IDs, no rptun
object left, late messages dropped), and seven refused FIFO replies (`fifo-*`:
ring 0 in DRAM and in PSRAM, ICS, across the PSRAM window's end, the end of the
DSP's DRAM over the channel pointer pair, unaligned, too small; nothing written
there). `dram-fifo`, a FIFO in the DSP's DRAM off every link region, is
accepted and carries sound like `ok`. The cases of the re-review run a link of
their own after the ladder: `rx-burst` (forty DSP messages over a ring of
eight with no AP send: the transport gives the kick OpenAMP owes), `peer-depth`
and `ap-index` (channel values the DSP can rewrite are fixed at first sight or
kept privately), and `link-restart` (after a link error has masked the link's
lines, the next start clears a pending one, enables both and carries a
message), and `tx-race` (a tick that lands inside `tx_irq`'s send waits for
it); they also run under AddressSanitizer. The four `ring-*`
defects, `late-stop`, the FIFO replies and `ring-changes` run again under
AddressSanitizer. The host rptun model keeps a notify-ID bitmap, heap state
freed by its stop, and a worker that runs when its caller sleeps.
Use `--libopus /path/to/libopus.dylib` to decode the emitted phone fixture
independently when the system Opus codec is unavailable.

The stock licence oracle uses synthetic inputs and the AP and symbols in
`RAYNEO_LOCAL`. The Renode runner also compares both complete licence
operations on hosts where Unicorn's JIT is unavailable.

```sh
RAYNEO_LOCAL=~/Project/RayNeo/.local build/venv/bin/python -B tests/dsp/licence.py
RENODE="$PWD/build/d1-renode" build/venv/bin/python -B tests/dsp/licence.py --renode
```

For the board-level run, use the test-hook image below. The launcher uses a
Renode config with `[general] history-path` inside `build/`. The runner loads
the stock NOR resources and the existing codec model. Expect a refused
D2 Add with errno -125, the D1 stop and 160-sample Alone proof, then
`D3 service path=Alone` and `D3 phone path=Alone open=1 ch=2 packets=2`.
Before the phone open, the hook image makes one cold on-demand start from the
audio worker with a full image copy; expect `D3 cold-start feeds=N ms=M
priority=110/95 slice_bytes=65536 max_slice_us=U` with at least one watchdog
feed per second (a feed needs the UI, input and Bluetooth link threads), and
`D3 emulator cold start result=-110 stop=0 fault=none` (the model never
publishes the tunnel a second time). UART and Renode logs are in the output's
`machine/` directory.

```sh
MAKEFLAGS=KCONFIG_OLDDEFCONFIG=olddefconfig python3 -B build_nuttx.py \
  --dsp --lens-revision 107 --test-hooks --define D3_EMULATOR_REQUEST=1 \
  --workdir build/d3-hook-work --out build/d3-hook
RENODE="$PWD/build/d1-renode" build/venv/bin/python -B tests/dsp/emulator.py build/d3-hook build/d3-renode
```

The D1-T host cases compare the diagnostic start and stop stores with the
1.0.4.12 disassembly, check each fault boundary, and run the source mutations.
The Renode runner audits the bank stores during the regular test-hook run above.
For a `--dsp-trial` image, `--trial-idle` checks startup before any requests.

```sh
build/venv/bin/python -B tests/dsp/run.py --trial --scratch build/d1t-p2-host
RENODE="$PWD/build/d1-renode" build/venv/bin/python -B tests/dsp/emulator.py \
  build/d1t-p2-verified-trial-a build/d1t-p2-renode-trial --trial-idle
```

For byte identity, pass the default build from a clean export of `7f0da69`
with the ordinary `SOURCE=TREE` profile, and a default build of this tree.
The reference is 1,842,032 bytes and its SHA-256 is
`9a6e984e3263a05d5709a6a5b5527f965a5d125108987da1ad4c8390a8089615`.
For reproducibility, build twice with the same `--dsp` options and toolchain
in separate work directories.

```sh
build/venv/bin/python -B tests/dsp/run.py --compare build/d3-reference-tree build/d3-default \
  --reproducible build/d3 build/d3-repeat
```
