# Motion sensor, raise to wake, wear detection, folded temples

Driver: `firmware-rewrite/bsp/motion.c`, interface `motion.h`. Tests: `firmware-rewrite/tests/power/`.
Reference: stock 1.0.4.12. Addresses 0x0c...... are in `nuttx_bth.bin` (Bluetooth host processor, no symbols), the others in `nuttx_ap.bin`.
PROVEN, LIKELY, UNKNOWN and "recorded" mean the same as in `power.md`. **Nothing here has run on the real glasses.**

## 1. Where the stock's raise to wake runs

**Not in the sensor, not in the application processor: in a thread of the Bluetooth host processor** (a Cortex-M33 with its own NuttX). PROVEN.
The sensor's own functions (tap, tilt, wake-up, machine learning core) are not used by that thread. It reads plain samples and does the arithmetic itself.
The application processor sends it the mount angles, the angle of the user's setting and on / off, and gets "head up" and "head down" back.

Our firmware does not start that processor. It would need its image, shared memory, `rptun`, a file service and a GPIO service from us, for one sensor.
Instead the application processor reads the same sensor over the same two wires, and `headup_sample()` is **our own code with the stock's rule**.
The owner prefers the stock's detection to a self-made one; this is why nothing in the rule was improved or tuned.

Recorded: the stock's thread and our function got the same 24,234 samples (60 random movements, four angles, 40 different mount angles). The stock sent
453 head-ups and 436 head-downs; **ours decided the same for every sample.**

## 2. The rule (thread 0x0c0c643c, PROVEN)

One sample every 200 ms, the newest one. Settings: angle T (stock default 20 degrees, the owner's setting is **15**; preference 46; on / off is preference 45).

1. Sensor axes to head axes: `M = Rz(yaw) Ry(pitch) Rx(roll)` with the mount angles (0x0c0c5a54), applied to acceleration `a` and turn rate `w` (rad/s).
2. `A = atan2(ay, az)` is how far the head is up, `B = atan2(-ax, sqrt(ay² + az²))` how far it leans to the side. Both in degrees.
3. `wx`, `sqrt(wy² + wz²)` and `A` go into a ring of three.
4. `A > T` and three samples are there. **Head up** if all of these are true:
   - A grew from the first to the second and from the second to the third sample
   - the mean of `|wx|` is at least 0.04 rad/s (2.3 degrees/s)
   - the largest `wx` (with its sign) is at least as large as the mean of `sqrt(wy² + wz²)`: more nodding than turning
   - `|B| < 20`
   - no head-up is outstanding, and the last one is 2 s ago or more
5. `A <= T`: if a head-up is outstanding, the third such sample sends **head down**. The samples need not follow each other; only a passed check of
   step 4 starts the count again.

What follows from it: a head that is already up, or comes up slowly, does not wake the screen. A nod needs at least 0.4 s of rising.
After a head-up the head must go below T for three samples before the next one.
The stock's "head down" closes its head-up page; it does not darken the screen. Ours is ignored (`INPUT_HEAD_UP` only): the screen goes off by time.

The stock ignores head-ups while the do-not-disturb mode is on (`notifyHeadUpDownEvent` 0x106dd4a8) and leaves a lit screen alone (`headupScreenOn` 0x106dc530).
The second is in `idle_feed()`; the first is for the UI (`motion_raise(false, …)`).

## 3. The sensor

Two kinds are supported by the stock (board start 0x0c07a1c4). **Which one the owner's glasses have is UNKNOWN**; notes about other units say TDK.
`motion.c` asks both, in the stock's order, and writes what it found to the log.

| | TDK ICM45608 | ST LSM6DSR (called lsm6dso32 / lsm6sdr) |
|---|---|---|
| address, identity | 0x68, register 0x72 = 0x81 | 0x6a, register 0x0f (the stock does not ask; ours takes any answer but 0x00 and 0xff) |
| acceleration | 2 g, 50 Hz, register 0x1b = 0x4b | 2 g, 26 Hz, 0x10 = 0x20 |
| turn rate | 1000 degrees/s, 50 Hz, 0x1c = 0x2b | 1000 degrees/s, 26 Hz, 0x11 = 0x28 |
| mode | both low power, 0x10 = 0x0a | both low power, 0x15 bit 4, 0x16 bit 7 |
| filters | inner registers 0xa583, 0xa4ac = 1; 0xa581, 0xa4aa = 0 | - |
| values | acceleration 0x00..0x05, rate 0x06..0x0b (LIKELY: datasheet; **the stock reads them from the FIFO**) | rate 0x22..0x27, acceleration 0x28..0x2d |
| scale | 16384 per g, 32.8 per degree/s | 0.061 mg, 35 mdps |
| driver in the stock | 0x0c09bc14, start 0x0c09ae60 | 0x0c0985a4 -> 0x0c097e84 |

Recorded: after our start every register of either sensor stands as after the stock's start, except those of the FIFO, of the interrupt and of the time stamps, which we do
not use. The stock also removes single wrong turn rates from the FIFO (0x0c09b44a); ours does not. One wrong sample can hide or, together with a real
rise of the angle, trigger one head-up.

## 4. The bus

Pads 0x2e and 0x2f. The Bluetooth host processor reaches them with its controller 0x50007000 (pad function 5), the application processor with
I2C 1 at 0x40007000 (pad function 2 and 0x40086048 bit 2, `hal_iomux_set_sys_i2c1` 0x106828). PROVEN in code for both.
That the application processor really can talk to the sensor is **LIKELY**: the stock looks for its light sensor on this bus, too. It has not been seen.

- Only one processor may use the bus. `motion.c` must not run in a build that starts the Bluetooth host processor.
- The sensor's interrupt is pin 0x11 of the application processor (PROVEN), falling edge. Not used: 5 readings a second need no interrupt.
- Who supplies the sensor is **UNKNOWN**. The Bluetooth host processor switches nothing for it. Candidates: an always-on supply, or the pins 0x1a, 0x1b, 0x0d of `power.md`
  section 5, so `power_init()` comes first.
- A missing sensor costs two short bus errors every 10 s and the state `MOTION_NONE`. Crown and button go on. Ten failed readings start the sensor again.

## 5. Mount angles

The sensor sits at an angle in the temple. Factory data in NOR, read through 0x30ff2000 (PROVEN, `neck_posture_manager_ap_init` 0x106b0c48, `fac_data_register` 0x1054857c):
magic 0x0135011b at +0x1ffc, text "roll,pitch,yaw" at +0x81 (64 characters), text with the rest values of the turn rate at +0xc1 (the thread does not use it, nor do we).
If one angle is missing or more than 15 degrees away from 101, -65, -65, all three are replaced by these defaults. Ours does the same and shows it (`motion_status.factory`).

A check with numbers from worn glasses of another developer (+x up, tilted 26 degrees toward +y): the default angles give A = -1.5 and B = 4.6 degrees, as a level head should.
This supports axes and signs (LIKELY), not more: it is one other unit.

## 6. Wear detection: none

The stock has an event "worn", a topic `sensor_cap` that the application processor reads, and code in the Bluetooth host image (0x0c092424) that opens
`/dev/sx920x`, a capacitive sensor. But **no driver in either image creates that device or that topic**: the path has this one user, and the callers of
`sensor_register` are fold switch, light sensor, charging case and crown in one processor, the motion sensors and a compass in the other (PROVEN for 1.0.4.12;
1.0.7.22 looks the same by its texts). It fits what the real glasses showed: the wear byte never said "on the head" (`lens-native`, SCREEN.md).
(`input.md` names the SX920x as read by the Bluetooth host processor. That is the code at 0x0c092424; it cannot open its device.)
So nothing here sends `INPUT_WEAR`, and "not worn" cannot switch the screen off. The idle time and the fold switch do.

## 7. Folded temples

Hall switch at pin 0x00, high = folded, 164 ms debounce: `input.c` (`input.md` section 4). The stock then darkens the screen and stops the motion sensor
(`notifyHallStatusChange` 0x106d7fa0, `apply_module_config` 0x1077f240). Ours: `motion_pass()` stops the sensor, `idle_feed(IDLE_FOLDED)` the screen.

## 8. Proof

`python3 firmware-rewrite/tests/power/run.py`. Host tests: rule, parser of the factory text, start, missing and wrong chip, sensor that disappears, folded, the whole way from registers to
`INPUT_HEAD_UP`. Comparison with the stock (`compare.py`, `bth.py`): both sensor starts and the rule. The sensors are register files written for the test:
they accept everything, answer at once, and do not know whether a setting makes sense.

**Arithmetic on the glasses.** The image uses NuttX's libm and no floating point unit. NuttX's `atan2f` is not good enough here: its arc sine iterates without a limit, it was wrong by up
to 0.027 degrees and answered NaN once in 2 million ordinary samples (measured on the Mac with its source). `motion.c` therefore has its own arc tangent (worst error 2.3e-5 degrees) and takes only
`sinf`, `cosf`, `sqrtf` and `fmaxf` from libm. The comparison with the stock was run with the Mac's libm and again with NuttX's source of these four: no sample differs in either run.

**Emulator**: the model has an LSM6DSO on the bus of the *Bluetooth host* processor and nothing on I2C 1 of the application processor. Our image therefore finds **no motion sensor in the
emulator**; raise to wake cannot be tried there without a model on that bus.

## 9. First look on the real glasses

1. Start line: `motion: ICM45608 (id 81), mount … (factory)`. "MISSING" = supply or bus, section 4.
2. `motion_status()`: `angle` near 0 with the head level, growing when the head goes up; `tilt` near 0. If `angle` falls instead, the axes of this unit differ.
3. `errors` stays 0, `samples` grows by 5 a second.
