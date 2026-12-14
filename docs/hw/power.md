# Battery, charger, supplies, sleep, power off, clock

Drivers: `firmware-rewrite/bsp/power.c` (reads, decides, switches off) and `charge.c` (all writes to the gauges), interfaces `power.h`, `charge.h`. Tests: `firmware-rewrite/tests/power/`.
Reference: stock 1.0.4.12, `nuttx_ap.bin`. Addresses are those of its symbols.

- **PROVEN**: the stock code was read, or its accesses were recorded while it ran in a processor model (Unicorn, `compare.py`).
- **LIKELY**: follows from something proven, not seen itself.
- **UNKNOWN**: nobody looked, or it needs the glasses.

Trial 201 read both battery gauges on the glasses. The revised bus 2 startup awaits a trial.

## 1. What our firmware may and may not do

| | |
|---|---|
| gauges and chargers (2 x MAX17335) | **read only** in a trial that still has its way back. One gate, `charge_allowed()` in `charge.c`, stands in front of the only function that writes; a test counts the writes on the bus and wants 0 |
| charging (0x00, 0x0b bit 15, 0x28, 0x2a, lock 0x61) | an image that stays: only with `CHARGE_WRITES=1`. A trial image: **only while `boot_stuck()`**, without a switch. Only the nine values the stock writes (section 4) |
| ship mode (0x0b bit 7) | only with `POWER_OFF=1`, only when a cell is empty (section 9) |
| `nConfig` `nPackCfg` `nProtCfg` and all else in the chip's permanent memory, the off bits in 0x61 set to 1 | **never** |
| boost converter SC8315 (I2C 2, 0x75) | `input_probe_boost()` reads the voltage register once after the first display start |
| PMU regulators | not by this driver, not for switching off either (section 9). `input.c` switches "vsensor" (its own study) |
| PMU calendar | written when the phone sets the time, with the stock's accesses |
| PMU interrupt, line 23 | `power.c` owns it (section 6) |
| pins | five, section 5 |

## 2. Gauges: two MAX17335, one per cell

MAX77713, named in the recovery image, is the pixel supply of the display, not a battery chip (`display.md`).

| | left | right | state |
|---|---|---|---|
| I2C bus 0, 400 kHz, registers 0x000..0x0ff | 0x36 | 0x76 | PROVEN `max17335_register` 0x10746398 |
| registers 0x100..0x1ff (send the low byte) | 0x0b | 0x4b | PROVEN `max17335_read_reg` 0x10746664 |
| alert pin | 0x56 | 0x57 | PROVEN, we do not use them |
| sense resistor | 20 mOhm | 20 mOhm | PROVEN same place |

Register = 16 bits, low byte first. Read: register number, repeated start, two bytes. A chip that does not answer is skipped; the stock
goes on with the other one, ours too. Meaning of the register names: datasheet knowledge, the numbers are the stock's.

| Register | What | Formula (PROVEN, recorded) |
|---|---|---|
| 0x06 RepSOC | level | 1/256 % |
| 0x1a VCell | cell voltage | mV = (raw * 5 + 32) >> 6 (78.125 uV) |
| 0x1c Current | > 0 = charging | mA = raw * 25 / 320, signed, halves away from zero (78.125 uA) |
| 0x1d AvgCurrent | the same through a filter of the chip | only `power_now()` reads it. The stock has it in its register dump (`max17335_debug_dump_registers` 0x108204b0, table 0x182d89f0); it did not read it in the recorded run |
| 0x1b Temp | cell temperature | degrees = raw / 256, signed, halves away from zero |
| 0x00 Status, 0xd9 ProtStatus | events, protection | bits in section 3 |
| 0x0b Config bit 15 | manual charging | `max17335_set_manual_charge` 0x10744410 changes bit 7 of the high byte |
| 0x61 CommStat bits 8, 9 | charging / discharging switched off by command | `max17335_device_init` 0x10745da8 clears them |

**The percentage the stock shows** (`max17335_batt_report_publish` 0x1081e8c0, PROVEN, recorded with 300 register contents):

```
raw = (left + right) / 2, or the one chip that answered; no chip: nothing is reported
raw >= 95 %  ->  100
else         ->  raw * 99 / 95 % + 1         (so it never shows 0)
```

82 % in both chips shows as 86. Temperature and voltage are the mean of both, current is the sum.

## 3. Limits and protection

| Limit | Stock | Ours, trial | Ours, image that stays, `POWER_OFF=1` |
|---|---|---|---|
| cell voltage without charger | 2850 mV in one cell: ship mode for both chips, then off (0x10744cb0, 0x10744c14) | one cell <= 3300 mV or shown <= 10 %, for 30 s: `boot_reset()`, back to the old firmware | one cell <= **3000 mV** (`POWER_EMPTY`) for 30 s: ship mode, then off |
| cell temperature | >= 55 or <= -15 degrees: off, with a charger too (0x10744ef8) | the same for 30 s: `boot_reset()` | the same for 30 s: off, no ship mode |
| low | - | shown <= 20 %: state `POWER_LOW` | same |

3000 and not 2850 mV: the stock acts on an interrupt of its gauge, ours looks every 10 s. **An image that stays and is built without `POWER_OFF=1` has no limit of
its own**; its start line says `switching off MISSING`.

**A stuck trial image** (`boot_stuck()`: not on trial, and three requests for the old firmware led nowhere) has no way back that a reset could open. `power_end()` therefore resets only with
`BOOT_TRIAL && !boot_stuck()`. Before, it reset every 30 s at a low battery, each time into the same image. Now:

| Battery | Stuck image, default build | Stuck image built with `--power-off` |
|---|---|---|
| low (<= 10 %) | goes on with Bluetooth, the only way out left. The screen lights on a click and while a package arrives, as with a good battery, and says what to do | same |
| empty, 3000 mV | goes on until the cells' own protection cuts (`power: end 4` in the log once). Nothing it could do instead is allowed in a trial | cells cut off, then off. Only a charger starts it |
| >= 55 or <= -15 degrees | screen off, goes on | off; button or charger start it |

Switching off is the better end of the two: it stops the discharge at a known voltage. The image is as stuck after it as before.

**A stuck image charges** (coordinator's decision of 2026-12-08). It is the one trial image that does not end by itself, so nobody else will charge for it, and an empty battery would be the end of the
glasses. Plugged in, it does what section 4 says. Its page shows the battery (`stuck_page()` in `rayneo_main.c`).

**Why 10 % and not 1 %**: the end of a trial is a reset, and then the recovery image copies the old firmware back to flash. That needs a battery
that lasts for some minutes. No text about a battery check is in the recovery image (LIKELY it has none). **Start a trial only at 30 % or more.**

**What protects the cells when our firmware does nothing**: the MAX17335 is gauge, charger and protector in one and drives the two switches of its
cell itself. Over- and undervoltage, overcurrent and temperature are its own job, from its own non-volatile settings (LIKELY: datasheet; the
stock only sets alerts and reads the result). What those settings are in the owner's glasses is UNKNOWN; we never touch them.

`0xd9` bits as the stock prints them (PROVEN as text): 0 ship, 1 discharging blocked / too cold, 2 discharge current, 3 undervoltage, 4 too hot to discharge,
5 chip hot, 6 permanent failure, 7 charging blocked, 9 charge quantity, 10 charge current, 11 overvoltage, 12 too cold to charge, 13 full, 14 too hot to
charge, 15 charger watchdog or leak. `0x00`: 1 start of the chip, 2 / 6 current limits, 7 one percent step, 8 / 12 voltage, 9 / 13 temperature, 11 charger, 15 protection.

**What the stock writes at its start and we do not** (recorded, left chip; the right one gets the same):

```
61=0000 twice (unlock)  01=ed8e voltage alerts 2840..4740 mV   02=37f1 temperature alerts -15..55   03=ff00 level alerts off
ac=64ce current alerts  1b0=f217 nConfig in RAM  0b=7007 Config  ab=00c0 Config2  af=0000 00=0000 clear alerts  61=00f9 twice (lock)
```

All of these are alerts and their pins, no charge value. They live in RAM of the chip and stay when our firmware starts after the stock's: the chips
are not reset by a reset of the processor (LIKELY). `max17335_update_shadow_ram` 0x10745b24, which writes charge settings, is called only by a test command (PROVEN).

## 4. Charging

### What the stock does

The MAX17335 charges its cell by itself. The processor gives it voltage, current and, again and again, the permission.

| | | state |
|---|---|---|
| voltage at the contacts | pin 0x54, input, no pull, **low = there** (`cb_vbus_detect_venus_init` 0x1082da98). In at once, out after 1200 ms | PROVEN |
| permission | register 0x00 = 0xffdf (clears only AllowChgB) every **500 ms** (`max17335_battery_feed_watchdog` 0x1074438c, `max17335_charge_feed_worker` 0x1081f40c) | PROVEN, recorded |
| when it stops | the chip sets AllowChgB again after 1.4 s and **blocks charging; discharging goes on**. Datasheet, if `nPackCfg.ParEn` = 1. That this bit is set here is LIKELY (else the feeding is pointless); not read | LIKELY |
| manual charging | 0x0b bit 15 = 1, then voltage 0x2a and current 0x28 count (`max17335_charge_apply_usb_manual_mode` 0x1081fa9c). The chip's protections stay active (datasheet) | PROVEN, recorded |
| below 45 and from 61 degrees | 0x2a = 0xe280 (4530 mV), 0x28 = 0x039a (72 mA) per cell | PROVEN, recorded at every degree from -20 to 80 |
| 45 to 60 degrees | 0x2a = 0xd700 (4300 mV), 0x28 = 0x0600 (120 mA) (`max17335_charge_temp_monitor_worker` 0x1081f8ac) | same |
| every write | 0x61 = 0x0000 twice, the register, 0x61 = 0x00f9 twice (0x10744210, 0x10744280). 1.0.7.22 and 1.0.7.15 (`max17335_set_wp` 0x10675670): 0x61 read, its bits 0xf9 set to 0 or 0xf9 and the rest kept, written twice, read back and compared under 0xf9, at most three tries; every read-modify-write of a gauge under a per-gauge mutex | same; the newer way since 2026-12-09, see below |
| source gone | 0x0b bit 15 = 0 | same |
| a source that talks (case, clip) | "type 2": automatic, the chip's own larger values. Only after messages over the contacts; a silent source is type 1 = the manual mode above | PROVEN |

That 61 degrees and more go back to the *higher* voltage is how the stock's condition is written. It never matters there: the glasses are off from 55 degrees on.

The recovery image 1.0.7.22 charges with a driver of its own and without messages: manual mode, 0x28 = 0x03c0 (75 mA), no voltage, no temperature steps, the same feeding (0x100ac638, 0x100ac920).

### What ours does (`charge.c`)

| Image | Charges |
|---|---|
| trial that still has its way back | never. `charge_pass()` returns at once and `put()`, the only function that writes to a gauge, refuses with `-EPERM` |
| trial, `boot_stuck()` | yes, normal cable charging. No switch |
| image that stays, `CHARGE_WRITES=1` | yes |
| image that stays, without it | the code is not in the image |

The code is therefore in every trial image; what holds it back there is `charge_allowed()` and not the linker. `--charge-writes` without `--confirm` is still refused.

Type 1 for every source, value for value. It can write nine values and no others: `00=ffdf 0b=7007 0b=f007 28=039a 28=0600 2a=d700 2a=e280 61=0000 61=00f9` (for Config: what stands there with
bit 15 changed). Where it differs from the stock, it is on the side of not charging:

| Difference | Why |
|---|---|
| no feeding at >= 55 or <= -15 degrees | the stock relies on being switched off at these temperatures |
| before every permission, in the same turn: the chip must answer, its cell must have 2000 to 5000 mV, and mode and limits must stand. Otherwise no permission, and the chip stops 1.4 s after the last one | nothing is fed blindly |
| in a stuck trial one gauge without a plausible answer stops **both** cells; in an image that stays the other cell goes on | stuck: the careful side. Stays: as the stock |
| the temperature is looked at every 500 ms (stock: 1 to 20 s) | part of the same turn |
| Config is read twice, must be the same and have its always-zero bits 0; otherwise nothing is written | it holds the bit that cuts the cell off |
| the write protection as 1.0.7.22 sets it (read, change only 0xf9, write twice, read back, three tries), but the two off bits of 0x61 always written as 0; the stock keeps them and clears them in extra steps | the same result. `tests/power/wp_compare.py`: 18 cases against 1.0.7.22's own `max17335_set_wp` in Unicorn (opening, closing, other bits, a chip that ignores one or two tries, one that never changes, failing reads and writes): the same reads and writes in the same order and the same result; 7 wrong versions found |
| a gauge whose protection reads back wrong three times is **written to no more** in this run, and gives no good answer (no permission; in a stuck trial the other cell stops too). The log says `charge: gauge N keeps its protection wrong`, `charge_status()` has `locked_out` and `protection_retries` | the coordinator's rule; 1.0.7.22 logs "WP failed" and goes on writing |
| our lock: `gauges_lock()` in `power.c` around every turn of charging, the readings, `power_now()` and the cut-off | 1.0.7.22's per-gauge mutex, one for both |
| manual mode and limits are checked every 500 ms and put back if the chip lost them | a chip that restarted |

Not done: type 2, so charging in the case is as slow as on a silent cable (72 mA a cell; 240 mAh in roughly 2 hours is an ESTIMATE). **What the case does when nobody answers it is UNKNOWN**: it may switch its voltage off.

**A trial image that is not stuck does not charge.** Nobody feeds, so the chips stop 1.4 s after the old firmware has gone (LIKELY, see above), also on the cable. `power_status()` shows a
manual mode that was left on (`cell[].manual`). A trial of 300 s does not need it; start it at 30 % or more.

**Nothing else may touch I2C controller 0 without its lock**, else its bytes could get into one of our writes to Config. The first main program did (the crown driver in `src/best1700_io.c`); it is not linked into
the image any more, the crown comes from `bsp/input.c`.

The charging case talks over the same contacts (`cb_service.c`: pin 0x23 high = talk, low = charge; pin 0x22 high = send). Ours holds 0x23 low, as the stock
does at its start, and does not talk. So: no battery level of the case, no case lid event.

## 5. Pins and supplies (recorded: pads, direction and level end as in the stock)

| Pin | Setting | Stock | What it feeds |
|---|---|---|---|
| 0x1a, 0x1b, 0x0d | output high, pull up, then 2 ms | `board_later_pre_init` 0x1087901c–0x1087904c, called at 0x10879538, delay at 0x1087953c–0x10879540 | UNKNOWN |
| 0x23 | output low | `cb_service_init` 0x1082cfe0, `switch_to_charge_mode` 0x1082b670 | contacts: charge |
| 0x54 | input | section 4 | - |

`io_i2c2_start()` drives the three pulled-up outputs after VSENSOR and waits 2 ms before setting up bus 2. `power_start_hardware()` sets up the contacts and source pins during services startup. The early GPIO setup also runs in builds with the power driver omitted.

SC8315 boost converter is at I2C 2 address 0x75. The stock uses 400 kHz from bus setup and writes register 2 = 12 (3450 mV) at startup (`sc8315_driver_init` 0x108d9bcc). What it feeds is UNKNOWN. [Input and SC8315](input.md)

## 6. Sleep and wake

States of the stock (`state_machine_dispatch` 0x1077f76c, table 0x182d3d04, PROVEN): running, light sleep, deep sleep.

| Event | Goes to |
|---|---|
| folded | light sleep |
| unfolded | running if paired with the phone, else light sleep |
| phone link there, unfolded / gone | running / light sleep |
| folded for a long time (the text says 12 h; the timer was not read) | deep sleep |
| unfolded, key, charging case | out of deep sleep |

Both **system** sleep states switch off crown, motion sensor, voice wake and apps (`apply_module_config` `0x1077f240` → `action_disable_voice_wakeup` `0x1077fb4c`). (stock-audio part 3, PROVEN) While voice wake is armed and the assistant is idle, CPU residency, clock gating and the hardware wake sequence remain open. (stock-audio part 3, UNKNOWN)

Nothing is switched off "when taken off the head":
there is no wear detection (`motion.md` section 6).

### How the stock's processor sleeps

`up_idle` 0x105daf0c asks NuttX's power management for a state, with all interrupts masked by `cpsid i`, and goes one of two ways. PROVEN (code).

| | light | deep |
|---|---|---|
| when | states 0 and 1; and in states 2 and 3 as long as a subsystem lock, a clock user or a DMA is busy | states 2 and 3 otherwise |
| what | `hal_sleep_light_sleep` 0x0012f200 -> `hal_sleep_proc` 0x0012f058: **SCR = 0, DSB, WFI. Nothing else**: no clock, no wake mask is touched | `hal_sleep_enter_sleep` 0x0012f1c4: callbacks of all drivers, PMU, flash, PSRAM and caches put to sleep, `hal_cmu_lpu_sleep` 0x0012e588 |
| wakes | any enabled interrupt | the lines enabled in the NVIC are copied to the wake masks 0x40000084, 0x88, 0x1d4, 0x21c: **every enabled line** |
| clocks | all go on | oscillator and PLL switched; the 6 MHz counter stops, the stock adds the lost time |

So a plain WFI is what the stock does many times a second while its radio and display work. That corrects `boot.md` section 4 and the comment at `up_idle` in `board/chip/best1700_chip.c`
("the stock enters it only inside its sleep code, after setting up clocks").

### Steps for ours, largest saving for the smallest risk first

All numbers are ESTIMATES; the gauges will tell (`power_status().ma`). Step 0 is done here, the others are in files of other owners.

| | Step | Stock | Save and restore | What wakes | What could hang | Estimate |
|---|---|---|---|---|---|---|
| 0 | power thread on events, key on line 23 | interrupts | - | pin 0x54, line 23 | a line that never goes quiet: switched off after 32 empty calls | - |
| 1 | **WFI in `up_idle()`** (done): `SCR = 0; dsb; wfi` | light sleep | nothing | everything, and the 1 ms tick in any case, so a lost wake-up costs 1 ms | with the tick running: nothing known. Not inside a critical section: BASEPRI also holds back the waking | 5..15 mA less |
| 2 | loops to events (section 7; mostly done) | events | - | crown 0x4e, button 0x01, fold 0x00, radio lines 102..105 | a lost event; keep one wait of at most 500 ms for `boot_alive()` | little alone, needed for 5 and 6 |
| 3 | panel and pixel supply off when idle (`struct idle`, section 7) | same | the display driver does it | as 2 | `display.md` | 10..40 mA less than with the picture on |
| 4 | motion sensor: off when folded (done); its FIFO interrupt on pin 0x11 instead of 5 readings a second | FIFO, interrupt | sensor registers | pin 0x11 | a missed edge: read once a second as well | < 1 mA |
| 5 | stock releases its display vote and follows remaining demands; R8 keeps a BOOT2 floor of 0x0b | per-user maximum | stock takes 0x0f before a frame, with a crystal-family selector and PMU demand 0x08 (0x104120 / 0x104228, 0x113ab0 / 0x113d34) | as 2 | BTC keeps radio event timing locally. AP HCI latency and LCDC feed margin can vary with system clock | unmeasured |
| 6 | tickless (`CONFIG_SCHED_TICKLESS`): SysTick as a one-shot on its 16 kHz clock, up to 1000 s; time from the 6 MHz counter | the same (below) | - | as 2, plus SysTick | an interval set too late: a thread sleeps on. The watchdog (8 s) ends it | **0.02..0.1 mA alone**, needed for 7 |
| 7 | deep sleep | see above | CMU 0x40000000 +0, 0x10, 0x60, 0x70, 0x150, 0x160, 0x178; 0x40080004, 0x4c; 0x4000a004, 0x80, 0x88; flash, PSRAM, caches, DMA, UART, watchdog; the counter | enabled lines. The four masks hold 128 lines, so the radio's 102..105 fit (LIKELY); that its call really wakes a deeply sleeping AP, and the RTC alarm, are UNKNOWN | most ways to not wake up of all steps | the rest down to the stock's 1..3 mA |

**The radio at a 30 ms interval.** Our AP is the Bluetooth host itself; the stock's runs on a processor of its own. The radio core keeps the connection alone and calls the AP only with data (lines 104 and 105;
102 and 103 = sent). Steps 1 to 6 leave its clocks and memory alone, so the link survives them (LIKELY). Step 7 must not be taken while a command is open or a packet is queued, and
its wake-up time must stay well below the interval (UNKNOWN). Recommended for the first image that stays: **steps 1 to 5.**

### Tickless idle: the plan (8 December 2026, no code yet)

**Recommendation: not alone, and not before the first trial has measured real currents.** It removes nearly all the work of an idle processor, but that work costs hardly any current. It pays only as the first half of deep sleep (step 7).

**What the tick does today.** Measured: ten seconds of the trial image 5e7f54a in the emulator, screen off, every instruction recorded (`cpu CreateExecutionTracing`). The model has no radio and no motion sensor.

| | in 10 s |
|---|---|
| wake-ups from WFI | 10,666 |
| of them only the tick, nothing to do | 10,602 = 99.4 %, 290 or 330 instructions each |
| with work | 64: pages 25, radio thread 20, main loop 20 (5 of them together with the pages), power 3, motion 1 |
| instructions | 3.58 million, 97 % of them in the 10,602. 54 % of all are 64-bit divisions: three in each tick (`boot_time_us()` twice, `tick()` once) |

**How much it saves: ESTIMATE.** 330 instructions are roughly 10 to 15 us at 52 MHz, 1024 times a second: the processor is awake 1 to 1.5 % of the time. With 2 to 5 mA more while awake than in WFI that is **0.02 to 0.1 mA**, against 4 to 12 mA that are
left after the easy steps. Wake-ups fall from 1024 to about 7 a second, on the glasses plus 5 for the motion sensor while unfolded and one for each packet of the radio. That is what deep sleep needs: 80 to 150 ms in one piece. Taking the divisions out of the tick
would halve its instructions without any risk, and save just as little.

**Which timer: SysTick as an alarm, on its slow clock. The stock does exactly that** (PROVEN, code):

| | Stock | Ours |
|---|---|---|
| alarm | `bes_oneshot_start` 0x105dc924: counts = (us * 16 + 999) / 1000 + 1, then `hal_systick_timer_start` 0x105da1fc: off, pending bit cleared, reload, current = 0 twice, on | the same sequence. 16 counts a ms on a clock of 16384 Hz rings up to 2.3 % early on long waits and about 0.1 ms late on waits of a few ms; an early alarm only costs one more wake-up, because NuttX looks at the time and sets the rest |
| longest sleep | 24 bits = 1024 s (`bes_oneshot_max_delay` 0x105dc838) | **500 ms**, see below |
| time | the 16384 Hz counter (`hal_sched_freerun_timer_get` 0x1057a30c -> `hal_sys_timer_get` 0x114900), which runs on in deep sleep and which the stock calibrates (`hal_sys_timer_calib` 0x114a9c) | the 6 MHz counter as now: 64 bits, exact. It stops in deep sleep, so step 7 must add the lost time from the slow one |
| NuttX | `arch_alarm.c` over a driver `bes_oneshot` | no driver layer: five functions |

NuttX's own SysTick driver (`arm_systick.c`) does not fit: it measures time with the current value of the timer, which on this clock changes only every 61 us, also after a write.

**What changes.** All of it in files of the boot agent:
- `board/chip/Kconfig`: `select ARCH_HAVE_TICKLESS`.
- `defconfig`: `SCHED_TICKLESS`, `SCHED_TICKLESS_ALARM`, `SCHED_TICKLESS_TICK_ARGUMENT`, `SCHED_TICKLESS_LIMIT_MAX_SLEEP`. `USEC_PER_TICK=1000` must stay written out: its default becomes 100, and every `MSEC2TICK(x) + 1` of the drivers counts on it.
- `board/chip/best1700_chip.c`, about 60 lines instead of `tick()`: `up_timer_initialize` (also sets `g_oneshot_maxticks` = 500), `up_timer_gettick`, `up_timer_gettime`, `up_alarm_tick_start`, `up_alarm_tick_cancel`, and an interrupt that calls `boot_tick()` and
  `nxsched_alarm_tick_expiration()`.

**What breaks, and what is done about it:**

| | Why | Then |
|---|---|---|
| **the end of a trial** | `boot_tick()` runs in every tick today and resets after 300 s by either clock. Without ticks and without a waiting thread nobody would call it | the alarm is never off: at most 500 ms, also when NuttX wants none and after `up_alarm_tick_cancel()`. `boot_alive()` and the watchdog stay as they are. A test must stop each of the two clocks and see the trial end |
| the 6 MHz counter stands still | NuttX's time stands still, no wait ends. Today too | the alarm goes on (other clock) and `boot_tick()` ends the trial by the slow counter; an image that stays is ended by the watchdog, because its loops stop |
| SysTick is no one-shot | it starts again by itself | every interrupt sets it anew |
| an alarm in the past or in less than one count | a missed event would wait for the next alarm | at least 1 count, as the stock |
| a lost wake-up | costs 1 ms today, then up to 500 ms | no known case: an interrupt that readies a thread switches to it at once, and the idle loop polls nothing. Drivers that miss an edge of a pin would show it: crown, button, fold, charger, radio |
| after a halt | `tick()` drops more than a second today | all waits that are over end at once. Harmless for our loops; `idle` and the trial count real time anyway |
| round robin, processor load, profiling | need ticks | all off in our configuration |
| 16000 Hz in the emulator, 16384 Hz on the chip | the model hides the early alarm | host test of the handler with both |

**Order and proof, when it is wanted:** (1) the first trial reads `power_status().ma` with the screen on, off and folded; (2) the lower clock (step 5), by estimate at least twenty times as much; (3) tickless behind a build option, host tests of the five functions (time forwards only, alarm at most 0.2 ms late, never off, both frequencies,
both clocks stopped), then the recording above again: about 70 wake-ups in 10 s and no scenario of `tests/power`, `tests/boot`, `tests/display` and `tests/audio` different; (4) the same with the radio connected at 30 ms, and only then deep sleep. Stop and go back to the tick if one wait anywhere ends more than 2 ms later than before.

### Deep sleep as the stock does it: the plan (9 December 2026)

The owner's wish: 「深睡你按照原厂的样子写出来」. Branch `deep-sleep`, behind `build_nuttx.py --deep-sleep`, off by default: without the switch an image does not change. Step 3 (panel and pixel supply off when idle) is
done: `rayneo_main.c` calls `display_power(false)` when the screen rule says off.

**1. What the stock does.** PROVEN (code) where nothing else is said. Everything from `hal_sleep_proc` on runs from RAM (0x0012xxxx).

- **When.** The system states of the table above switch modules off; the processor sleeps by itself in every state, decided anew on each pass of the idle loop. `up_idle` 0x105daf0c asks NuttX's power management (greedy governor,
  `pm_greedy_governor_initialize`: the deepest state that nobody holds). Holders: I2C and SPI transfers, USB, the messages to the other cores (`rptun_pm_action`), the application's wake locks (`os_wake_lock_acquire` ->
  `bes_wl_pm_evt_cnt_inc` -> `pm_stay`), and `pm_activity` with a timeout on serial input and flash writes. States 0 and 1: `hal_sleep_light_sleep`; 2 and 3: `idle_do_sleep` 0x105daea0. Both after a frequency vote
  of the idle loop (`bes_dvfs_set_freq` 0x105db084).
- **Light or deep** (`hal_sleep_proc` 0x12eb38). No sleep at all, the loop goes round, while a CPU wake lock is held (0x201072c4), the low-power clock switch is busy (`hal_cmu_sys_lpu_busy` 0x103f84: CMU 0x8c) or one of four
  sleep hooks (0x201072dc) says no. **WFI with SCR = 0 and nothing else** while a bus wake lock is held (0x201072c0: messages to the radio and the other cores, crystal calibration), a clock user is registered
  (`hal_sysfreq_busy` 0x109d44, 16 slots: display, NAND, USB, audio and more) or a DMA channel runs. Otherwise deep.
- **Deep, in this order.** `idle_do_sleep`: stop SysTick if it has more than 2 counts left, and no deep sleep if less than 124 us are left (`hal_sched_timer_sleep` 0x105da298); `hal_sleep_enter_sleep` 0x12f1c4 on the main
  stack. Then five deep-sleep hooks (0x201072c8) may say no; the drivers' notifications in reverse order of registration (0x20107288, count 0x201072ba; I2C, NAND, links to the other cores, frequency, watchdog, battery
  statistics, console); `analog_sleep`, `hal_gpadc_sleep` and `pmu_sleep` 0x10f9fc (only without a subsystem lock 0x201072bc: PMU 0x508b bit 6 off, voltage ramps); `hal_wdt_sleep`, `hal_dma_sleep`, `hal_uart_sleep`,
  `hal_l2cache_sleep`, `hal_cache_sleep`, `hal_psram_sleep` 0x10ae04 (waits for writes, auto low power off, power-down command, waits for state 2 in 0x40320404), `hal_norflash_sleep` 0x1014ac (deep power-down of the
  NOR), `hal_spi_sleep`, `hal_fast_timer_sleep`; a last look for a pending interrupt (ICSR VECTPENDING, `hal_sleep_irq_pending` 0x12eae8); `hal_cmu_lpu_sleep(mode)` 0x12e588. On the way back all of it in reverse,
  the notifications in order.
- **Mode.** 0 while a subsystem lock is held (the ADC); otherwise from byte 0x20104592, which is 2 in the image and written by nobody: **mode 4**. The DSP (0x212fffe8) and the second M55 core (0x212fffe9) may ask for less;
  both bytes are cleared at start (`hal_cmu_module_init_state` 0x101960a4). **So the stock on these glasses never takes mode 1** (hardware review): "as the stock does it" means the stock's own code for mode 1,
  not a way the stock has been seen to sleep on this board.
- **Mode 4, the stock's usual one** (`hal_cmu_lpu_sleep_pd` 0x12e324): RAM of the core to retention, NVIC saved (`NVIC_PowerDownSleep` 0x12d484), CMU registers saved, then `hal_sleep_core_power_down` 0x12f554 pushes
  all registers, FPU, both stack limits, PRIMASK, BASEPRI, FAULTMASK and CONTROL, keeps SP at 0x2012b548 and switches the core's power off (PSC 0x40085000). The core starts again at the wake-up vector, whose reset entry
  `hal_cmu_module_init_state` set to `hal_sleep_core_power_up` 0x12f59c: it takes SP back and pops everything.
- **Modes 0 and 1** (rest of `hal_cmu_lpu_sleep`): keeps CMU 0x00, 0x10, 0x60, 0x70, 0x150, 0x160, 0x178, AON 0x40080004 and 0x4c, and the PMU's SPI 0x4000a004, 0x80, 0x88; system on the slow clock (CMU 0x70 |= 0x600000,
  0x150 = 0, 0x14, 0x17c, 0x04 = 0x20040040); **copies the NVIC's enable words 0..3 into the wake masks 0x40000084, 0x88, 0x1d4, 0x21c, so every enabled line wakes**; oscillator and PLLs off (0x58, 0x60, 0x64, 0xe8);
  AON 0x4c bit 0 off; SCR = SLEEPDEEP in mode 1, 0 in mode 0; DSB; WFI. Back the same way, with waits of 2 to 50 us for oscillator and PLLs.
- **Time.** No timer is armed for the deep sleep: SysTick is stopped, and the pointer that `hal_wakeup_timer_stop` 0x1057a2fc would stop is never set. **The stock's deep sleep ends only with an interrupt**; a timer that
  came due meanwhile is served then (`wakeup_irq_handler` 0x105da2f8). The time runs on the 16384 Hz counter 0x40080050 (`hal_sched_freerun_timer_get` 0x1057a30c), which the stock calibrates against the crystal
  (`hal_sys_timer_calib` 0x114a9c); the 6 MHz counter stops.
- **Watchdog: the stock stops it for deep sleep**, twice: its notification pauses it (`hal_pm_notify` 0x105db46c -> `bes_pause`), and `hal_wdt_sleep` 0x105c14f6 gates its clock (0x40000194 bits 2 and 3). Both are
  undone after the wake-up. **A deep sleep of the stock that never ends is ended only by the PMU's key hold (10 s).**

**2. Where ours differs, and why**

| | Stock | Ours | Why |
|---|---|---|---|
| who decides | NuttX PM and wake locks | `up_idle()` itself, with sleep locks that the drivers take; the same checks: locks, clock users, DMA, pending interrupt | our NuttX has no PM (`CONFIG_PM` off); fewer parts |
| mode | 4: core powered off, back through the wake-up vector | **1**: SLEEPDEEP, the core keeps its state. Mode 4 later, as a step of its own | the stock's own code for clocks, masks, NOR and PSRAM, without a resume path through the boot ROM that nothing of ours has run. Cost: the core's leakage, ESTIMATE 0.05 to 0.3 mA |
| Bluetooth host | on its own core; the AP holds a bus lock while it sends | on the AP: a lock while a command or packet waits for the radio core, or a sent one is not yet confirmed (lines 102, 103); lines 104 and 105, data from the radio core, in the wake masks | the radio core keeps the link alone; what it sends waits in shared memory until the AP takes it (LIKELY, `bt.md`) |
| timer | none | no SysTick at all: a tickless NuttX (step 6); the alarm itself is the stock's `hwtimer` hardware, the second channel of the SP804 at 0x40083000 (registers at 0x40083020, slow clock, line 59): it also wakes a deep sleep | the trial's end, the feeding of the watchdog and the link need timed wake-ups; the stock's other cores call it often enough (LIKELY) |
| watchdog | stopped | **keeps running**: no pause, gate left on, its line 10 in the masks; no sleep longer than 2 s | a sleep that never ends must end in a reset, in a trial in the old firmware |
| code | sleep code in RAM | the clock part (`hal_cmu_lpu_sleep`) in ITCM, because the NOR controller's clock changes with it; PRIMASK holds every handler until the clocks are back | our code runs from NOR |
| other cores | HiFi4 and APC1 may request a shallower mode | Image 212 runs HiFi4 and BTC with AP plain WFI. HiFi4 exercises the LPU mailbox and `SLEEP_DSP` hold. The Bluetooth host is on APC0 | Optional deep sleep also checks for a sysfreq transition, a vote above 0x0b or a non-standing SYSPLL holder |
| clock with the panel off | votes of each driver | step 5: level 7 or 11 while the panel is off and nothing streams; 15 or more before a frame | as before in this section |

**3. Risks, and how each ends**

| Risk | Ends with |
|---|---|
| **never wakes**: a mask wrong, the timer not armed, a clock that does not come back | the watchdog, 8 s after the last feed: its first expiry is a wake-up source and our handler resets; its second expiry resets by hardware (wiring UNKNOWN, as for every hang, `boot.md`). In a trial the old firmware follows. **UNKNOWN until the glasses: whether the watchdog counts in deep sleep with its gate left on.** If it does not, nothing but the key hold (10 s) ends such a sleep, as in the stock. The first test on the glasses is exactly this, below |
| wakes, but PSRAM does not | a fault on the first access; our handler resets. NOR stays in standby, so a reset always finds it readable (below) |
| an interrupt lost while the clocks stop | the NVIC keeps a pending bit; the last look before WFI, as in the stock; data of the radio core stays in shared memory |
| link lost because the AP wakes too slowly | ESTIMATE 0.1 to 0.5 ms against 30 ms; shown in Renode with the app's 362 questions, the microphone stream and 20 reconnects |
| the trial ends late | the alarm is never later than the trial's end: within 600 s plus 2 s |
| `tests/boot/test_image.py` forbids SLEEPDEEP | allowed only in an image whose text says `DEEP-SLEEP` |
| PSRAM loses the memory check's 64 KB | the stock's command keeps the content (LIKELY: the stock's heap lives there); the check runs on |
| the record in DTCM | mode 1 powers no RAM down |

**First test on the glasses, when it comes** (a step of its own in a later trial, for an image built with `--deep-sleep --sleep-test`; `trial.py` step `sleeptest`, the trial agent's section 6 of `FIRST-TRIAL.md`; armed by report kind 7, not at the start): the image sleeps once, with only two lines in the
masks: the watchdog's, and the AON timer's, armed for 30 s. Its record says which one ended the sleep. A reset after 8 or 16 s: the watchdog counts in deep sleep, the backstop works. A wake-up at 30 s: it does not,
but the timer wakes, and the switch stays off until that is settled. Only if both fail is the key hold needed. Then the normal sleep, then the current with the gauges (`power_now()`).

**4. Order of work.** Tickless (step 6) as planned above; the lower clock (step 5); deep sleep in mode 1 (step 7); each behind `--deep-sleep`. Proof: our sleep and wake-up against the stock's in Unicorn with
`tests/armv81m.py` (same writes, same order, wrong versions found); Renode with a model whose clocks stop and that only the masks wake (radio data, crown, button, fold, charger, timer, and one source left out on
purpose that ends in the watchdog); the link over sleep; the five power scenarios and the chain; an estimate of the current per state.

### Deep sleep: what is built (branch `deep-sleep`, `build_nuttx.py --deep-sleep`)

Nothing of it has run on the glasses. Without the switch an image is as before: `sleep_hold()` is an empty function, the tick and `up_idle()` are unchanged.

| Part | Where | What |
|---|---|---|
| tickless (step 6) | `board/chip/best1700_chip.c` | no SysTick. One alarm on the stock's hardware timer 0 (SP804 channel at 0x40083020, slow clock, line 59), counts as `bes_oneshot_start` computes them (16 a ms + 1: on the chip's 16384 Hz up to 2.3 % early, then only set again). Never off: at most 2 s apart, also when NuttX wants none, so `boot_tick()` ends a trial within 600 s + 2 s. Time stays on the 6 MHz counter |
| deep sleep (step 7) | `bsp/sleep.c`, called by `up_idle()` | the stock's mode 1, as in the table above, **without the deep power-down of NOR and NAND** (below); the clock part in ITCM. Refused, and a plain WFI instead, while: a driver holds it (`sleep_hold`: screen in `display_power()` under the display lock, microphones in `begin()`/`audio_stop()`, NAND in `storage.c`'s lock), `bt_idle()` says something is under way with the radio, the start is not complete (`BOOT_STAGE_HEALTHY`), the alarm is less than 2 ms away, or the stock's checks (low-power clock switch, DMA, serial output, pending interrupt) say no. `bt_resume()` after each wake-up (`hal_intersys_pm_notif_handler`) |
| time over a deep sleep | `boot_time_slept()` in `bsp/boot.c` | the 6 MHz counter stands still in deep sleep; the slow counter does not. What it missed (slow minus fast, never below 0) is added to `boot_time_us()`. The stock instead reloads the counter (`hal_fast_timer_wakeup` 0x12f4c0), which would lose the carry of our 64-bit time |
| analog chips | `io_analog_read/_write` in `bsp/input.c` | the PMU's bus for chip 1 (codec's analog part, register 0x22 bit 4) and chip 5 (the PSRAM's PHY, by the Bluetooth agent's reading; 0x8b bit 6), with the PMU's own lock and framing. The radio core does not use this bus (PROVEN for every address its program holds, `bt.md` section 2) |
| test of the backstops | `--sleep-test` | the first deep sleep wakes only for the watchdog (line 10) and the alarm at 30 s (line 59); note `ST` in the record before, `SW` + seconds after. The image's text says `SLEEP=DEEP-TEST` |
| lower clock (step 5) | **not built** | deep sleep switches the system to the slow clock between events by itself; what step 5 would add is the time awake with the panel off, ESTIMATE 0.1 to 0.3 mA. It touches the clock votes of display, audio and radio, so it waits for the gauges |

**Shown:**

| What | How | Result |
|---|---|---|
| our sleep and wake-up = the stock's `hal_sleep_proc` in mode 1 | `tests/power/sleep_compare.py` in Unicorn with `tests/armv81m.py`: four contents of all registers | every write to the clock units, power switches, PSRAM controller and the PMU's bus, the analog accesses by chip, register and value, in the stock's order; SLEEPDEEP at the WFI; the way back as long (22 slow counts when 0x8c bit 5 is clear). Left out with reasons: watchdog gate, counter reload, PMU 0x84 and 0x164, the bus's framing, the NOR's deep power-down |
| the comparison finds mistakes | 17 wrong versions | all found: a mask, SLEEPDEEP, the wait after the wake-up, oscillator, RAM kept, PSRAM, PMU bus, codec bit, the order of the PLL writes, the test's masks, the DLL not read after the wake-up, an unlocked DLL let through, lost RAM not noted, PSRAM woken by an access alone, a PSRAM that does not answer let through, the PSRAM word not compared, the PSRAM word written after the power-down |
| PSRAM's wake-up the glasses' way | same | after each deep sleep PSRAM is woken as the stock does in mode 4, the only one these glasses take (`hal_psram_wakeup` 0x10ae7c): 0x80 cleared if it slept more than 3 slow counts, the NOP command, 0x80 back, 200 us; then the mode-1 tail. The record's `PW` note has the microseconds to the controller's done. No done within 2 ms: reset. Then, after chip 5's 0x8b is set back as in the stock's order, the DLL gets up to 2 ms to lock (as `psramphy_dll_wait_lock` allows), and only then the word written to PSRAM before its power-down is read back past the cache: wrong, reset |
| the record | `notes[]` of the boot record has four words: PMU, NOR remap (boot), `sleep_test` (`ST`/`SW`), and one `sleep` note: bits 31..24 the state (`O` on, `F` switched off again, `R` RAM lost, `L` DLL moved; 0 never on), 23..12 the second of the last switch-on, 11..0 deep sleeps since then in sixteens (for R and L what failed). The last PSRAM wake-up time is in kind 5 (`psram_us`) | report kind 3 |
| after the wake-up (hardware review) | same | the PSRAM's DLL (chip 5 register 0x51) is read before the first deep sleep and after each one: unlocked ends in a reset, a moved count is noted (`DL`) and deep sleep stays off for the run; two canary words (.bss and the spare RAM behind the records) changed: noted (`RL`), deep sleep off |
| the test of the backstops | same, built with `DEEP_SLEEP_TEST=1` | masks hold only lines 10 and 59, alarm at 30 s, note `SW` afterwards |
| the boot test | `tests/boot/test_image.py`, on the deep-sleep image and on main's f568bfb | passes: SLEEPDEEP and a second WFI only in `asleep()`, only with `SLEEP=DEEP` in the image's text; NOR is not touched |
| deep sleep in the complete image | `tests/power/emulator.py IMAGE OUT sleeping`, Renode with `Battery.cs`: `DeepSleep` lets only lines in the four masks end a WFI with SLEEPDEEP and stops the 6 MHz counter meanwhile; `PsramWithSleep` has the power-down state; `SleepWatchdog` counts on | on the final code (317858e, image on 5690f5e = 201): 44 deep sleeps in 10 quiet seconds, each ended by the timer; key (PMU, line 23), charger, fold, button and crown (GPIO, line 2) each end one; the watchdog never expires; no reset, no panic |
| the link over deep sleep | `tests/power/link_sleep.py` = `tests/bt/emulator.py` with the sleep models, `--rounds 20 --app --microphone` (the Bluetooth agent's references of 107) | 20 of 20 reconnects (idle, receiving, sending, vanish), 352 of 362 of the app's answers as 107's, the microphone stream with 0 frames missing, `lost` 0; 1071 deep sleeps in the run, 667 ended by the radio's data line 104. The same image without `--deep-sleep`: 20 of 20, 352 of 362, 0 missing. The model's radio has no timing: the 30 ms interval itself is not tested, only that every packet arrives over deep sleep. While the microphones stream, deep sleep is held off |
| the five power scenarios on the deep-sleep image | `tests/power/emulator.py` | low, warm, stuck, refuel and idle: all their checks as on the image without it (final code: 54 checks, 0 failed). An image that stays (`--confirm --charge-writes --power-off --deep-sleep`): charge and fails as before, and the same deep sleeps |
| a line left out of the masks ends in the backstop | image built with `--define SLEEP_LEAVE_OUT=59` (`emulator.py IMAGE OUT backstop`) | it sleeps with the timer left out; the watchdog's first expiry 8.0 s later wakes it, our handler resets the chip, before any second expiry |
| `--sleep-test` | `emulator.py IMAGE OUT` (`test`, `test-stopped`) | armed by the report's kind 7 (trial.py, after it has met the image), the next deep sleep has only lines 10 and 59. Watchdog counting: its first expiry wakes the core after 8.0 s, is taken back (`boot_sleep_test_watchdog()`), the note says `SW` with bit 15 and 8 s, the run goes on and tells it over the link. Watchdog held in deep sleep (model switch): the timer wakes it after 30.0 s, note `SW` 30, no reset. The second expiry, if the first does not wake the core, still resets by hardware |

**From the hardware review (2026-12-09)**, besides the above: the stock's mode 1 trusts the PSRAM's DLL to lock again after the PLLs were off; it starts the PHY anew only in mode 4. Whether mode 1 keeps all of our
RAM (DTCM up to 0x202e6000, the records, ITCM) is not shown: the 24 blocks are what the stock needs, DTCM has a configuration of its own (AON 0xdc, 0xe0, 0x17c, 0x198) that nobody decoded. Both are watched on
the glasses by the checks above. The time over a sleep takes the slow count at the ratio the record measures at the start (`counters`), and a 6 MHz counter that went back is made good from the slow count alone
(`boot_time_us()` is computed signed). The PSRAM controller's waits end after 2 ms by the slow counter. With PRIMASK held, the PMU bus's lock may make one pass wait up to 4 x 5 ms when another processor keeps it.

**In the first trial's image (202, coordinator's decision 2026-12-09).** Built with `--deep-sleep --sleep-test`: deep sleep is **off at the start**
and nothing switches it on by itself. `trial.py` runs the basic steps first (their currents are the figures without deep sleep), then asks for the
test sleep (kind 7 `{"sleep_test":1}`); then `{"deep_sleep":1}` switches it on, which the image grants only when the test's note says the watchdog
woke it (a backstop that counts), and refuses after RAM or the PSRAM DLL failed. `{"deep_sleep":0}` switches it off again. Kind 5 says `on`,
`on_ms` and counts deep sleeps and refusals from that moment; the record's `sleep` note keeps the state (`O`, `F`, `R`, `L`), the second of the
switch-on and the deep sleeps in sixteens over a reset. Shown: `sleep_compare.py` (switch refused before the test and after the timer's wake-up,
granted after the watchdog's, then a usual deep sleep; no register touched while off; 22 wrong versions found) and Renode, below.

**NOR and NAND stay in standby, not in deep power-down** (coordinator's decision, 2026-12-09). The stock sends both chips 0xb9 around every deep sleep and wakes them with 0xab. A reset inside that window, by our watchdog, the trial's end or the key, then meets chips that do not answer:
the recovery 1.0.7.22 never sends 0xab to the NAND (`storage.md` section 7), and whether the boot ROM sends it to the NOR before it reads the second stage is UNKNOWN: nobody has read the ROM. The stock may avoid this by stopping its
watchdog for the sleep. **The price, ESTIMATE from GigaDevice datasheets of the same family** (the part that answers `c8 63 17` was not identified): standby 1..15 uA typical, up to about 40 uA, against 0.1..1 uA in deep power-down, per chip.
For the two NOR chips about 5..50 uA more, and tens of uA for the NAND: below 3 % of the 1.5..3.5 mA estimated below. Deep power-down of the NOR can come back as a step of its own once the ROM's start path is known.

**Current per state with deep sleep: ESTIMATES, to be replaced by the gauges (`power_now()`).**

| State | Without deep sleep (steps 1 to 4) | With it | Why |
|---|---|---|---|
| screen on, link | 40..80 mA | the same | the screen holds it off |
| screen off, unfolded, link at 30 ms | 4..12 mA | **1.5..3.5 mA** | between events the system runs on the slow clock with oscillator and PLLs off. Left: the radio core's own connection, ~0.5..1 mA; about 10 wake-ups a second (timers, motion sensor at 5 Hz, radio data) of 2..3 ms each at ~15 mA, ~0.4 mA; motion sensor ~0.5 mA; PMU, PSRAM in power-down, NOR and NAND in standby, the core's leakage in mode 1, together 0.2..0.7 mA |
| folded, link | 4..12 mA | 1..2.5 mA | as above without the motion sensor and its wake-ups |
| folded, no phone | 4..12 mA | 0.5..1.5 mA | the radio only advertises |
| the stock, screen off | 1..3 mA | - | mode 4 saves the core's leakage on top, ESTIMATE 0.05..0.3 mA |

### PMU interrupt, line 23

`power_start_key()` attaches it as `pmu_set_irq_unified_handler` 0x0010ff4c does (old request cleared, priority 0xa0) and calls `input_power_key_interrupts()`. The handler follows `pmu_general_irq_handler` 0x0010c9bc: register 0x5e
bits 0x0c00 = key, passed to `input_power_key_irq()`; bits 0x0018 (calendar) and the events in 0x53 are only acknowledged. With it, `input.c` no longer asks the PMU every 40 ms. Types 6 and 7 only. **Key events
reach the program only when `input_init()` has started the input thread**, which the main program does not do yet.

## 7. Idle behaviour of the first image

`struct idle` in `power.h` (no hardware, tested on the host):

- on: crown or button; raised head, if wanted and the screen is off; a message that wants to be seen
- off: 15 s after the last of these (`timeout_ms`); folded: at once; `POWER_END` or `POWER_TEMPERATURE`: at once
- folded: nothing switches it on. Unfolding does not switch it on either (stock: `notifyHallStatusChange` 0x106d7fa0)
- the crown step or press that switched it on does nothing else (`idle_feed()` returns true)
- off means `display_power(false)`: panels and pixel supply off. The motion sensor runs on at 5 readings a second, and sleeps when folded

**Wiring in the main loop** (`rayneo_main.c`, the integration's). A stuck image uses `POWER_EMPTY` instead of `POWER_END`, so that its page can be seen at a low battery:

```c
power_init(); motion_init(); motion_raise(true, 15);              /* after input_init() */
idle_init(&idle, io_ms(), 15000);
/* input events */ INPUT_FOLD: idle_feed(&idle, now, value ? IDLE_FOLDED : IDLE_OPEN);
                   INPUT_HEAD_UP: idle_feed(&idle, now, IDLE_RAISE);
                   all others: if (idle_feed(&idle, now, IDLE_USE)) drop the event;
/* every 10 s */   power_status(&p); idle_feed(&idle, now, p.state >= POWER_END ? IDLE_POWER_BAD : IDLE_POWER_GOOD);
/* every pass */   if (idle_screen(&idle, now) != lit) display_power(lit = !lit);
```

### Who polls today

State of 8 December 2026, 15:50 (Mac clock), paths under `firmware-rewrite/`. The main program waits for events since 96101c7; the loops that are left only to call `boot_alive()` stay.

| File and line | What | Period | |
|---|---|---|---|
| `board/chip/best1700_chip.c:113` | system tick | about 1 ms, ends each WFI | step 6 |
| `nuttx/rayneo_main.c:265`, `:89` | main loop, pages | event, at most 500 ms | the watchdog wants it |
| `nuttx/kris_lens.c:268` with `kris_ui.c:557` | timers of the pages | event; 20 ms while a tap may become two, 60 ms after a change, 100 ms on the voice page, 10 ms with sound | pages only |
| `nuttx/rayneo_ble.c:996`, `nuttx/rayneo_link.c:719` | radio and link thread | event, at most 500 ms; link 300 ms while a frame is incomplete | stays |
| `bsp/input.c:1196` | crown, button, fold, key | events. 10 ms while the button is held, a click is open or the fold changes; key 40 ms on PMU types other than 6 and 7 | line 23 is connected |
| `bsp/input.c:944` | light and brightness, **screen on only** | when something is due, about 4 times a second (was: every 50 ms) | done by its owner, 9088e05 |
| `bsp/audio.c:871` | `audio_read()`, microphone on only | once or twice a block of 10 ms (was: every 2 ms) | done by its owner, a32a6ba |
| `bsp/motion.c` | motion sensor | 200 ms as the stock; **none while folded or not wanted** (`motion_raise()` wakes it later) | done; called by the main program since be43d92. While unfolded: the rule needs five samples a second, an interrupt would not save a wake-up |
| `bsp/power.c` | gauges | 10 s, and pin 0x54; 500 ms while charging | done |
| `bsp/bt.c:868`, `bsp/display.c:1130` | short waits during a start, a wake message, a frame | 0.1..1 ms | stays |

**What is left in the emulator** (trial image 5e7f54a with all changes above; `tests/power/emulator.py`, `idle`): 358,000 instructions a second with the screen off and 373,000 with it on and nothing changing, of the 24 million that the model
can do: 1.5 %. 97 % of that is the tick of 1 ms (measured, section 6, "Tickless idle"); all threads together run 6 times a second. Making the polling loops rarer still would save nothing more. The model counts instructions, not current.

Image 7361cef: 542,000 a second, with the same number of wake-ups (10,667 in 10 s). 99 % of the difference is the idle loop's measurement of its own waiting time (`up_idle()`, since 97b86cc): two more 64-bit divisions in each wake-up. It stays, because
it tells on the real glasses how long the processor sleeps, and costs next to nothing (ESTIMATE: less than 0.1 mA). Besides that the home page is drawn again when the minute changes, also with the screen off (`kris_ui_clock()`): 1.3 million instructions once a
minute, 0.1 % of the time of the model. `idle` starts with the Mac's time of day, so it shows 540,000 or 610,000, depending on whether a new minute falls into its 20 s.

**Expected current: ESTIMATES, nothing was measured.** 240 mAh and about 48 h of typical use (the maker's numbers) make 5 mA on average for the stock.

| | stock | ours, first image |
|---|---|---|
| screen off, waiting | 1..3 mA | 15..40 mA: no processor sleep, clocks on, radio core on. After steps 1 to 5 of section 6: 4..12 mA |
| screen on | 15..30 mA | 40..80 mA |
| motion sensor, both halves at 50 Hz, low power | < 1 mA | same |
| a trial of 300 s | - | 1..7 mAh = 1..3 % |
| a night unfolded, screen off | some % | **empty in 6..16 h** |

The gauges measure the real value, and the first trial replaces this table.

**How to measure it: `power_now()`** (`power.h`) reads voltage, current and average current of both gauges in the caller's thread. Nothing else sees the reading: not `power_status()`, not the 30 s that end a trial. It only reads. It shares a lock with the power thread (a gauge
takes a write only after two unlocking writes in a row, so nobody may talk to it in between) and gives up with `-EBUSY` after 0.2 s. The glasses draw the sum of both cells. What limits the numbers (datasheet of the MAX17335, not measured here):

- The chip measures every 0.35 s. Asking more often than about three times a second gives the same value again.
- If its hibernate mode is switched on (`nHibCfg`, UNKNOWN here) and the current is low, it measures only every 1.4 s or more rarely. Then a value can be older than the reading, most likely folded and dark.
- 0x1c is one measurement of a current that jumps with every picture and every radio event: take the mean of the values of a state, without its first 2 s.
- 0x1d has a time constant of 5.6 s as delivered (`nFilterCfg`, UNKNOWN here). 20 s after a change it still contains 3 % of the old state, after 10 s 17 %. So use it only at the end of a state, as a check of the mean.
- The zero can be off by 0.4 mA per cell (7.5 uV at 20 mOhm; typical 0.08 mA), so by 0.8 mA in the sum. Good enough for 4 to 80 mA, not for the stock's 1 to 3 mA.
- Only without a charger: on the cable the cells take current, or give none.

## 8. Clock

- The time of day is a **calendar in the PMU** that runs through resets (PROVEN): UTC, the zone is a setting of the stock. The phone sends it.
- Read (`pmu_rtc_calendar_get` 0x10dff0): 0x180 year, 0x17f weekday (15..13, Sunday = 7), month, day, 0x17e hour, 0x17d minute and second, all BCD.
- Set (`pmu_rtc_calendar_set` 0x10dcec): read-modify-write of 0x17c, 0x17b, 0x17a, 0x179 in the same layout, then 0x178 |= 1, then 100 us.
- Ours does the same accesses in the same order for **PMU types 6 and 7** (recorded, 24 cases). Types 4 and 5 reach these registers by another way
  (a page switch in registers 0, 0x5f, 0x60, seen while recording): there, and on unknown types, our clock runs in RAM only and needs the phone after each start.
- The emulator claims type 6. The type in the real glasses is UNKNOWN; `power.c` reads it (registers 0 and 1) before it touches the calendar.
- `clock_unix()` reads the calendar once and then counts with our own timer. If the bus of the PMU is busy (`-EAGAIN`) or does not answer, the next two calls ask again. A calendar before 2024 counts as "not set".
- The first start of the calendar (`pmu_rtc_calendar_init` 0x10d2e8) is not done by us: it has been running since the stock started it (LIKELY).

## 9. Switching off (`POWER_OFF=1`)

### The stock's way

`board_power_off` 0x108c53e4 -> `system_sw_shutdown` 0x105c1d88 -> `pmu_shutdown` 0x1125d4 -> `pmu_sys_ctrl(1)` 0x112188. Recorded for type 6: 992 PMU accesses in one run, 292 in another (the ramps are as long
as the regulators are away from their default). PROVEN (code and recording):

| Part | What | Needed to be off? |
|---|---|---|
| A | `save_key_log_to_flash` | no; a flash write |
| B | clock level 7, ramps of the regulators to their defaults | only because of C, which would let them jump (LIKELY) |
| C | soft reset of the PMU's registers (0xcafe, 0x5fee), 0x1b and 0x17 put back, calendar saved and put back | no: **the restart, `pmu_sys_ctrl(0)`, does A to C too**. It brings the PMU to its defaults for the next start |
| D | `pmu_wdt_stop` 0x00113b20: 0x10c &= ~0x0180. Then 0x05 \|= 0x0100, 0x44 &= ~0x0080, and 0x4f \|= 1 a hundred times, 4.94 ms apart | **yes: the only part that is done for off and not for restart** |
| E | still running: `hal_cmu_sys_reboot` | the way out |

The recovery image 1.0.7.22 has the same long sequence plus two steps (0x0010e378: module 13 off, 0x08 |= 0x100). In BOOT2 no switching off on a flag was found. **So there is no shorter one to copy.**

**StrixOS 1.0.7.22 and 1.0.7.15 add two steps to part D** (`pmu_sys_ctrl` 0x112c90, at 0x112fa2..0x112fb2, `docs/hw/stock-1.0.7.22-diff.md` item 4), after 0x44 and
before the hundred writes of 0x4f: (1) for PMU types 4..7, with interrupts held, the crown sensor's supply "vsensor" off (0x112c3c: `pmu_module_config(13, 1, 0, 1, 0)`,
which for type 6 writes 0x08 = (value & ~0x1a00) | 0x2400; 1000 us; 0x08 |= 0x100; 0x22 slow ticks); (2) the pins of I2C bus 0, 4 and 5, to GPIO without pull,
output low (0x106b50). LIKELY against current through the sensor and the gauges' bus in the off state. **Ours does both since 2026-12-09** through
`input_power_off()` of `input.c` (the display agent's, 1d35826): `tests/power/compare.py` runs 1.0.7.22's own piece from its read of 0x05 to its read of 0x4f in Unicorn
(loaded by its copy table, after its own `hal_analogif_open` and `pmu_open`) and finds the same PMU accesses, pad and GPIO writes in the same order as ours, from three
register contents; the rest is 1.0.4.12's sequence as before. Type 7: ours sets only the pins (no bits known for that supply there; our glasses are type 6).

With an empty battery the stock first puts both gauges into **ship mode** (`max17335_enter_ship_mode` 0x107442f0: 0x0b |= 0x80). The chip disconnects its cell some seconds later (datasheet: 2.8 to 45 s by its setting), and
draws almost nothing after that. Only voltage at the contacts ends it, not the button (`nConfig` = 0xf217 has the button off).

### Ours

`power_off(empty)`: panel off, `charge_cut_off()` if empty, part D, part E. No regulator is written, no soft reset, so the calendar runs on. Nothing is sent to a gauge after its ship command: traffic would wake it.

- Switched off by the user or by temperature: **button or charger** start the glasses (LIKELY: the state after D is the stock's).
- Switched off because empty: **charger only.**
- PMU of another type than 6 or 7: part D is refused, and it ends in E.

**UNKNOWN without the glasses: whether D alone is enough**, and the current in the off state, because without C the regulators keep the voltages of running. The first trial of it: call `power_off(false)` in a
trial image with the cable at hand; if it goes wrong, the next start is the old firmware.

| Fails | Then |
|---|---|
| ship command refused by one cell | tried twice, then the PMU goes on. One cell cut off, the other supplies the glasses until the PMU is off |
| ship command refused by both | off by the PMU alone. The cells' own undervoltage protection is the last limit (its threshold is UNKNOWN) |
| PMU bus does not answer, or another core keeps its lock for more than 5 ms (`-EAGAIN`) | every access has a limit; reset, which should free such a lock too (LIKELY). Our image starts again and tries again after 10 minutes. If the cells took the ship command, they cut the supply meanwhile |
| part D runs through and the glasses are still on | reset after half a second. The next start sees from the boot record that the last run ended in a restart, and tries again after **10 minutes** instead of 30 s, until the cells protect themselves |
| processor hangs in it | the watchdog resets after 8 s |

- **Trial**: `boot_reset(BOOT_RESTART)` is still the way out at a low battery: the old firmware comes back and is switched off as usual. The stock's 10 s key hold works too (`input.md`).

## 10. Proof

`python3 firmware-rewrite/tests/power/run.py` (`--host-only` needs only a C compiler).

| Shown | How |
|---|---|
| formulas, percentage, states with their margins, missing and nonsense chips, calendar 2024..2099, clock over the wrap of the counter, idle rule | host tests with address and undefined-behaviour checks |
| charging: steps at every degree from -30 to 80, no gap in ten minutes, bad contact, unplugging, hanging thread, missing and restarting chip, every n-th transfer failing, 3 hours of random faults; no value outside the set, no write past the lock, never ship mode | `test_charge.c`: a model of the chip **written from the datasheet**, not a chip |
| cut-off, part D, refusal on other PMU types, line 23 with an interrupt that does not stop | same |
| a trial that still has its way back writes nothing to a gauge | `test_gate()` in `test_power.c` counts the writes at the I2C controller: 0 in 3000 turns with the charger going in and out, with a low battery and a manual mode left on, and 0 from `charge_cut_off()`. Then the same image is made stuck: the counter goes up |
| no permission after a missing or impossible answer (no chip, 0, 2000, 5001, 5120 mV) | `test_charge.c`, built as a stuck trial (both cells stop) and as an image that stays (the other goes on without a gap) |
| which code is in which image | `nm`, six combinations of switches; a trial with `--charge-writes` must not build |
| what we show = what the stock publishes | 300 register contents, stock function against our driver on a bus model: equal |
| only reads on the gauge bus in normal operation; which registers (00 06 0b 1a 1b 1c 61 d9) | same run |
| `power_now()`: exact values at both ends of the register, a missing and a nonsense chip, gives up when the lock is taken, no write, changes neither `power_status()` nor the count that ends a run | `test_now()` in `test_power.c` |
| charging = the stock | its functions and ours in two processor models: after plug in, 208 temperatures and plug out the same registers stand in both chips; the feeding is equal transfer by transfer |
| cut-off and part D = the stock | transfer by transfer; our 107 PMU accesses are the last 107 of the stock's, types 6 and 7, three register contents each |
| five pins as after the stock's start | recorded from three register fillings |
| calendar get and set | access by access, types 6 and 7 |
| the tests can fail | 9 changes to the gate, the plausibility check and the stop of both cells were each found. Before that, 22 changes put into copies of `charge.c` and `power.c` were each found (6 more in the reading code and `motion.c` in the first round) |

All of this ran with the I2C read of commit fa949fe.

### The linked image in the emulator (8 December 2026)

`tests/power/emulator.py IMAGE OUT` runs the complete image with all its threads in Renode. `Battery.cs` replaces the emulator's gauges and PMU by models **written from the datasheet and from our reading of the stock**. A pass
says that the linked program does what it should on these models, and nothing about the silicon. Both images are from commit 5e7f54a: the trial image of the boot agent (SHA-256 35afdafb...bc7d), and one that stays, built with
`--confirm --charge-writes --power-off`. The five trial scenarios passed again on the trial image of 7361cef (SHA-256 6a03e2dd...5dcd, for the emulator only). It is the first one with the new end of a write to a gauge (e1ecc5f), three tries for the
calendar (4e68c0e) and the battery started in a thread of lower priority. The times in the table changed by a few ms.

| Scenario | Seen |
|---|---|
| `low`: trial, key, charger, low battery | start line `left ok 4000 mV, right ok 4000 mV, 86 %, 25 C`; a key press that only the PMU reports arrives as a click through line 23, and nobody asks the PMU in between; a calendar event is acknowledged; the gauges are read 20 ms after pin 0x54 changes; at 8 % no reset in 45 s on the charger, and the reset 28 s after it was unplugged; **no write to a gauge** |
| `warm`: trial | one cell at 54 degrees for 45 s: nothing. At 56 degrees: reset after 30 s |
| `stuck`: trial without a way back | 60 s at 8 % and 60 s at 2950 mV: no reset, `power: end 4` once, no write to a gauge. A click at 8 % lights the panel (`screen on 0`, with a model of the pixel supply) and shows the page with the battery and 请接充电器; with empty cells it does not. **The image of 14:40, from before the fix, fails here**: it resets 26 s after the battery is low |
| `refuel`: stuck, then the charger | 20 permissions a cell in 10 s, longest gap 515 ms; 4530 mV / 72 mA, at 50 degrees 4300 mV / 120 mA; the left gauge says 0 mV: no more permissions for both, and they go on when it is good again; manual charging off 1.5 s after unplugging. Only the nine values |
| `charge`: image that stays | the same charging; at 56 degrees no permission from the next turn on; nothing on the bus without a charger; one cell at 2950 mV: both cells cut off after 25 s, then the PMU, then nothing more |
| `charge` with `now_image.c` (commit 303f257): a second thread calls `power_now()` every millisecond | more than 36,000 questions, none failed; the charging, the steps and the cut-off as above, no write refused, nothing on the bus after the cut-off. **Without the lock** the same run fails: the left gauge is read after its ship command. A read between the two unlocking writes did not happen in either run, so for that case the lock is only right by its construction |
| `fails`: image that stays, PMU that does not switch off | 100 tries in 0.5 s, then a reset. 56 degrees: off, but no cell is cut off |

### All traffic on I2C bus 0: the whole stock beside ours

`tests/power/traffic.py` runs the complete stock 1.0.4.12 and our image that stays in the emulator, gives both the same events (charger in, 50 degrees, 25 degrees, charger out) and records every transfer on the bus. Seen on 8 December 2026:

| | Stock | Ours |
|---|---|---|
| values written to the gauges | 17 different: the nine of section 4 and the alerts of section 3 | the nine. **None that the stock did not write in the same run** |
| charger in | manual mode, 4530 mV, 72 mA after 17 to 42 ms, first permission after 524 ms | the same values after 21 to 43 ms, first permission after 43 ms |
| permission | every 512 ms | every 514 ms |
| 50 degrees | 4300 mV, 120 mA after 0.5 s in this run | after 0.06 s in this run |
| back to 25 degrees | 4530 mV, 72 mA after 6.3 s | after 0.2 s |
| charger out | two more permissions, the last after 0.8 s; manual mode off after 1256 and 1268 ms | two more, the last after 0.9 s; off after 1418 and 1430 ms |
| level and voltage read | only when something happens: start, charger in, charger out | every 10 s, and at those events |
| registers read | 06 0b 1a 1b 1c 21 28 2a 61 ab d9 f1 | 00 06 0b 1a 1b 1c 28 2a 61 d9. The stock reads 0x00 (Status) when a gauge raises its alert (`max17335_process_interrupt` 0x107451d4), which did not happen here |
| crown sensor | 16 writes | the same values |
| light sensor | 14 writes | the same values and `00=00` first |
| LED driver 0x30 | 61 writes | not touched |

The stock needs a model of its UART to the charging case (0x40011000): it opens it when the charger goes, and without the model it ends there with an assertion (`start_recv_dma_with_mask` 0x105be458). The first run did.

**What this does not show**: the fast charging of the case ("type 2"), because nobody answers on that UART; alerts of the gauges, because the model raises none; and the silicon. Elsewhere in this file "recorded" means single functions
of the stock in a processor model.

**The charging limit and the current do not rest on one tool.** Unicorn and Capstone misread the 64-bit shifts of the Cortex-M55 (`lsll`, `lsrl`, `asrl`), without an error: run that way, the stock's code seems to write 0x7fff (2560 mA) for 72 as for 120 mA, and to read 1 mA
for 40. The stock calculates with them in `max17335_battery_get_current_ma`, `max17335_battery_get_charging_current_ma` and `max17335_set_charging_current_limit`, and in no other function that `compare.py` runs. Our values stand on:

- the code, by hand: raw = (((mA * 20) << 4) + 12) / 25 (0x10744642..0x1074466e; the 20 mOhm: 0x10746476). 72 mA = 922 = 0x039a, 120 mA = 1536 = 0x0600
- the datasheet: 1.5625 uV over 20 mOhm = 78.125 uA a step, so 72.0 and 120.0 mA
- the whole stock in Renode, which knows these instructions: it wrote 0x039a and 0x0600 itself (table above)
- `compare.py`, which has put the shifts right in these functions since its first version, and now in all code through `tests/armv81m.py`. Its part `scale` checks limits up to 2 A and readings over the whole range against the datasheet's step

**Answers of the emulator model (`platform/BoardI2cDevices.cs`, `platform/*.resc`) that are made up**, so a correct display in the emulator says nothing about them:

| Model | Answers | Real |
|---|---|---|
| both gauges | 82 % (shown: 86), 4.0 V | - |
| temperature | 25 degrees sit in register 0x08; the stock and ours read 0x1b: **0 degrees** | - |
| current | 0 | never 0 |
| all other gauge registers | 0: no protection, not locked, no manual charging | - |
| PMU identity | 0x18f0 / 0x0650, type 6 | UNKNOWN |
| calendar | starts with the Mac's UTC | - |
| pin 0x54 | whatever the GPIO model returns | - |
| SC8315, charging case, supplies behind 0x1a 0x1b 0x0d | not there | - |
