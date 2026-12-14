# Trial 201 analog result

PROVEN. Step 0 refused because bit 6 of `0x5051` was clear in `0x0020`.
The entry test passed, and PSRAM passed ten running checks in 600 s on BOOT2's settings.
AP 1.0.4.12 reads lock at 0x105b16b2 and count at 0x105b1798.
AP 1.0.7.22 reads lock at 0x104dcb72 and count at 0x104dcc58.
AP startup calls PSRAM init at 0x101906be. At 0x10a3bc–0x10a3d4
it starts the DLL before polling it. It discards the 24 MHz poll result
at 0x10a3d8 and requires lock for 200 MHz calibration at 0x10a120–0x10a134.

PROVEN. BOOT2 1.0.7.22 requires lock for its 200 MHz calibration too.
It polls bit 6 at 0x1007d776, checks timeout at 0x106b50–0x106b64,
then releases the two PHY software overrides at 0x106b2a/0x106b2e.
It enables controller power-down at 0x1076b8–0x1076be.
CMU bit 23 at `0x40000060` is part of the second AP NOR clock's PLL
selection, set with bit 22 at AP 0x1044a4/0x1044ca and BOOT2 0x103428/0x10344e.
BOOT2 sets the memory PLL select separately at AON `0x4008004c`, 0x1032d0/0x103332.

UNKNOWN. The code does not establish the handoff lock readback on silicon
after the override release, or the source of the lone NOR clock bit.
The saved range and delays are replayed after a new DLL lock on the way back.
The initial memory test proves those settings work at entry. It cannot
prove that restarting the PHY will reproduce the saved state.
Kept the entry gate, the restore sequence and the reset on failed restore.

`analog.c` logs entry clocks, raw 5051/5052, PHY 50/58 and eight delay words
in `look()`. Failed waits, register readbacks, clock/supply checks, lock,
window and memory failures give one line per kind per stage, capped at 16
failure lines. `boot.c` and `boot.h` share the retained log writer so
`analog.c` can log from ITCM while NOR clocks change. The record ABI is unchanged.
Example: `analog: stage=00000000 err=fffffffd dll reg=00005051 read=00000020 mask=00000040 want=00000040`

`analog.py` uses the trial values in a separate working-PSRAM case.
It checks the refusal, no setting changes and four log lines. It also
checks fault logs and includes a gate-removal mutation. The normal model is unchanged.
With no silicon rerun, lock timing, automatic power-down, the real range
and delays, and whether they can be restored remain open.

Verification
- `python3 firmware-rewrite/build_nuttx.py --help` passed.
- Offline image build passed with `--workdir /tmp/r8-fix-analog/nuttx --out
  /tmp/r8-fix-analog/ap-final --trial-seconds 600 --no-link --jobs 2`.
  The default build embeds the stock radio program, so this was a source-only
  image. The initial configure hit a denied `/dev/fd/62`. Running NuttX
  `gmake olddefconfig KCONFIG_WARNING=` in the work tree restored configuration.
  The linker warned about missing `__start` and used 0x10190400.
- The reduced, full and test-hook analog objects linked, 3 passed, 0 failed.
  LLVM verified 454 immediate branches stayed inside the linked analog ITCM.
- A native fixture with stand-ins for MMIO, SPI and ARM memory instructions
  passed 5 checks, 0 failed. The trial case produced the four expected log lines.
- `python3 firmware-rewrite/tests/bt/analog.py AP SYMBOLS BOOT2_722 BOOT2_715
  --jobs 1 --show` and `python3 firmware-rewrite/tests/bt/registers.py AP SYMBOLS
  BOOT2_722 --jobs 1` both stopped with SIGILL in Unicorn `mem_map` before
  any case ran. The tool rejected the outside-sandbox approval requests.
- The offline Renode fixture stopped on sandbox denial writing
  `~/Library/Application Support/renode/history` with
  `renode --config /tmp/r8-fix-analog/renode/config --disable-gui --console
  --plain -e 'include @run.resc; quit'`. Zero cases ran.
- Git could not create the linked worktree's `index.lock`. The approval
  request failed, so the changes are in the worktree pending commit.
