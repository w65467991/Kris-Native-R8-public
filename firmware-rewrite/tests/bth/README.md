# D5 checks

Run from `firmware-rewrite/` with the pinned source archives, local Renode
launcher and 1.0.4.12 package already available. Use fresh work directories
for the reproducibility comparison. NuttX's incremental board archive may
keep the older member order when new source files are added.

```sh
mkdir -p build/d5b3-tmp
TMPDIR="$PWD/build/d5b3-tmp" build/venv/bin/python -B tests/bth/run.py --mutations
build/venv/bin/python -B tests/glasses/test_trial.py --bth-only
build/venv/bin/python -B tests/glasses/test_trial.py --kws-only
build/venv/bin/python -B tests/glasses/test_trial.py --d3-only
build/venv/bin/python -B tests/dsp/run.py

export MAKEFLAGS=KCONFIG_OLDDEFCONFIG=olddefconfig
export TMPDIR="$PWD/build/d5b3-tmp"
build/venv/bin/python -B build_nuttx.py --workdir build/d5b3-default-work --out build/d5b3-default
build/venv/bin/python -B build_nuttx.py --dsp --lens-revision 107 \
  --workdir build/d5b3-dsp-work --out build/d5b3-dsp
build/venv/bin/python -B build_nuttx.py --bth --dsp --lens-revision 107 \
  --workdir build/d5b3-final-a-work --out build/d5b3-final-a
build/venv/bin/python -B build_nuttx.py --bth --dsp --lens-revision 107 \
  --workdir build/d5b3-final-b-work --out build/d5b3-final-b
cmp build/d5b3-final-a/sim-image/nuttx_ap.bin build/d5b3-final-b/sim-image/nuttx_ap.bin
build/venv/bin/python -B tests/boot/test_image.py build/d5b3-final-a \
  Everywhere.test_mpu_and_dsp_windows Everywhere.test_bth_windows Everywhere.test_dsp_capture_memory_and_libraries \
  Everywhere.test_sections Everywhere.test_vectors Everywhere.test_branches_stay_inside \
  Everywhere.test_nothing_calls_the_rom_or_a_stock_address Everywhere.test_only_the_boot_code_holds_the_watchdog \
  Everywhere.test_only_the_boot_code_resets_and_moves_the_vectors Everywhere.test_only_the_drivers_know_hardware_addresses \
  Everywhere.test_one_module_has_the_first_i2c_bus Everywhere.test_everything_has_one_owner Everywhere.test_bth_ownership \
  Everywhere.test_the_analog_set_up_needs_no_flash Everywhere.test_nothing_masks_faults_sleeps_or_moves_the_tcm \
  Switches.test_the_profile_is_the_one_in_the_code Switches.test_what_the_lens_page_announces \
  Switches.test_confirm Switches.test_charging_and_switching_off Switches.test_recovery \
  Switches.test_boot_mode_word Switches.test_nor Switches.test_nand
```

The C peer derives its addresses and packet layout from Parts 8 and 9. It
runs the AP code and a small OpenAMP-facing model. It rejects a controller
store while its MPU row is closed, or any NOR read or controller store from
CPU release through verified reset. Each mutation compiles in
`build/d5b3-host/mutation`. The peer verifies one stop-ended callback per stop that touched the block,
after the power-off sequence and `board_bth_stopped()` on verified stops, and with the block still powered
when reset verification fails.

The second-rung peer drives the checked BTH receive ring and the two new endpoint handlers. It
uses the HiFi4 test's independent licence reference with synthetic input. The board-service model
shares a codec count between SMF messages for `0x1c` and `0x18` in both open orders. The peer also models the
board service's `-ENOSYS` return. Every arm refusal checks the reason and errno. The peer checks head, hall
and sensor traffic after disarm, verified stop after disarm fails, and late messages and challenges. It also
checks repeated authorization, the bounded diagnostics, the 40-event burst and `other` when the table fills.
The scripted phone cases check keyword skips on refusal before and during the keyword step.

The emulator modes use these test-hook images and the existing D3
checks. The local Renode launcher should put its history, temporary files
and config inside the worktree.

```sh
export MAKEFLAGS=KCONFIG_OLDDEFCONFIG=olddefconfig
export RENODE="$PWD/build/d5b3-renode"

build/venv/bin/python -B build_nuttx.py --bth --dsp --lens-revision 107 --test-hooks \
  --define D3_EMULATOR_REQUEST=1 --define D5_EMULATOR_READY=1 \
  --workdir build/d5b3-ready-work --out build/d5b3-ready
build/venv/bin/python -B tests/bth/emulator.py ready build/d5b3-ready build/d5b3-emu-ready
build/venv/bin/python -B tests/bth/emulator.py table build/d5b3-ready build/d5b3-emu-table

build/venv/bin/python -B build_nuttx.py --bth --dsp --lens-revision 107 --test-hooks \
  --define D3_EMULATOR_REQUEST=1 --workdir build/d5b3-board-work --out build/d5b3-board
build/venv/bin/python -B tests/bth/emulator.py board build/d5b3-board build/d5b3-emu-board

build/venv/bin/python -B build_nuttx.py --bth --dsp --lens-revision 107 --test-hooks \
  --define D3_EMULATOR_REQUEST=1 --define D5_EMULATOR_WAITING=1 \
  --workdir build/d5b3-waiting-work --out build/d5b3-waiting
build/venv/bin/python -B tests/bth/emulator.py waiting build/d5b3-waiting build/d5b3-emu-waiting

build/venv/bin/python -B build_nuttx.py --bth --dsp --lens-revision 107 --test-hooks \
  --define D5_EMULATOR_READY=1 --define D5_EMULATOR_MPU_PROBE=1 \
  --workdir build/d5b3-mpu-work --out build/d5b3-mpu
build/venv/bin/python -B tests/bth/emulator.py mpu build/d5b3-mpu build/d5b3-emu-mpu
```

`ready` should reach step 7, time out at step 8, verify reset and show equal
CRC pairs. Its audit should print `NOR reads=270338/0/270336 controller stores=2/0/2`.
`board` is the image with no switch: the board's own `board_ready_for_bth()` decides. In the emulator it
says yes, so the run must look like `ready`. `waiting` (the test-image switch `D5_EMULATOR_WAITING=1`, which
does nothing without `--test-hooks`) should refuse at step 0 after ten seconds, with zero accesses.
Both should pass the D3 fallback and phone-style stereo open. `table` publishes
the stock ring geometry and initial notify values. Expect real BTH rptun
startup, distinct assigned notify IDs, and a step 8 timeout on CPU 6 readiness. `mpu` should
print that the closed-row store faulted. The probe image is for Renode only.
The audit is independent of the MPU's behavior. Every mode checks that the keyword code stays idle
when the first rung cannot reach `up`. Renode has no second core to complete Add.

For the firmware order, trial procedure and hardware questions see the
[D5 section](../../../docs/hw/audio-dsp.md#d5-first-rung-what-is-built-what-has-been-shown-where).
