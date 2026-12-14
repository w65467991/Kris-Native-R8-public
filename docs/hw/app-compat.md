# What our iPhone app needs from the glasses

Read from the app's source on 2026-12-08, not from memory: `lens-native/swift/GlassesKit`, `lens-native/ios/LensCore` (builds 14 and 15 have the same
sources here), the scripts in `lens-native/app-next/src` and `.wt/bundle15`, `lens-native/rig`. "107" is firmware `GLASSLYCFW-IO/107`: its sources in
`lens-native/firmware/patches` and its documents. Nothing in `lens-native` was changed.

**State** is what the image `r8-trial` (commit 4eab48a) did. **Now** says how far this job is:
`host` = written and tested on the Mac; `same` = the complete image in Renode (commit 40058a8, made-up microphones, no motion sensor) gave the same answers or pixels as firmware 107 in Renode to the
same questions. Differences that stay are in section 8.
Nothing in this file has run on real glasses.

## 1. Lens page, business 0xF0

Packet `[options][stream][at most 240 bytes]`; a control packet is `[10][stream][number][arguments]`.

| Message | Who sends it, for what | 107 | State | Now |
|---|---|---|---|---|
| 1 QUERY → 0x11 IDENT | `LensLink.query`, at every link-up. Decides everything else (section 5) | IDENT, then DIAG | IDENT without capability bytes, no DIAG | same, other name |
| 0x15 DIAG | `audio.in.link`, `power.js` (head figures); both only for `lens-rig` and the log | 167 bytes | silent | host: 81 bytes, 167 with microphones |
| 2 PAGE_OPEN → 0x13 | `lens.js`, at link-up and after a lost lease. All of the app's pages | open / busy; black canvases, slots freed, screen rule back to 15 s | open, no rule | same |
| 3 PAGE_CLOSE → 0x13 | 「交还原厂界面」 | closed | same | same |
| 4 KEEPALIVE → 0x13 | shell, every 60 s; lease 120 s. The app does not wait for the answer | `13 01 00` | lease renewed, silent | same |
| record, lens flags 3 (both) | every picture when IDENT says "stereo" | one ACK per lens | NACK | same |
| record, flag 4 (zlib), 8 (new context) | every picture when IDENT says "zlib" | one stream, sync-flushed per record | NACK | same |
| 3 RASTER_BOX, 6 RASTER_FULL, 8 BUNDLE | `present`: changed boxes, at most 12 | drawn, shown once per bundle | shown, left flag and raw only | same |
| 0x83 box with two places | nothing in the app; `lensctl`, suite | a place per eye | NACK | taken when both places are equal, else section 4 |
| 9 COPY, 0x89 | nothing in the app; suite | scroll | NACK | same; 0x89 when both are equal |
| 11 CLEANUP | `closePage` clean-up | black | black | same |
| 1 ACK, 3 NACK | `waitForAcks`, 3 s + 0.05 s/KiB; a NACK leads to a whole picture with a new context | length and CRC of the decoded message | as 107 | same |
| 7 GESTURE | `lens.js`: one press, two presses, hold, crown up / down, head up / down | source = button event | sent, source always 0 | same |

### Screen, control 0xA2 → 0xA9 (`shared/power.js`)

| Op | For what | 107 | State | Now |
|---|---|---|---|---|
| 1 POLICY | "off after N s without crown" from the app's settings | applied, count restarts | silent | same |
| 2 WAKE, with a time | a result, a reminder, Kris answers on a dark lens | lit; refused when folded | silent | same |
| 3 SLEEP | click on the time page, the end of a talk | dark | silent | same |
| 4 QUERY | whether the glasses have a rule at all; counters | 44 bytes | silent | same |
| 5 IGNORE_WEAR | `lens-rig` | wear rule rests | silent | same |
| 6 RAISE | the switch 「抬头亮屏」 | stored, applied | silent | same |
| 7 HEAD | which detector: revision 105 | stock / own / both | silent | same answer; one detector behind all modes |
| change records, op 0 | the app follows the screen: no picture work while dark; folded = put away | cause crown, raise, phone, idle, fold | none | same |
| rules | pictures sent while dark are kept and shown at the wake; the press that wakes is no click; turning on a dark screen does nothing; a hold counts | yes | the press rule, else none | same |
| 7 HEAD_ANGLE (control 7) | raise to wake at the owner's angle | arms the detector, DIAG | silent: fixed 15° | same answer; the sensor only on the glasses |

### Motion, control 0xA4 → 0xAB, 0xAD (`shared/motion.js`)

**Firmware 107 as it is on the glasses has none of this** (built with `CFW_MOTION` 0, seen in Renode: it announces 0x21 and is silent on 0xA4). The column "107" below is what its source can do. The app uses these messages only
when IDENT announces slots, so that part of the app has never run on the real glasses. Our image therefore announces 0x21 and is silent, too, unless it is built with `build_nuttx.py --motion` (0x2f; second step on the glasses).

| Op | For what | 107 | State | Now |
|---|---|---|---|---|
| 1 FILL, 2 END, 4 DROP, 5 SLOTS | neighbouring pages sent ahead, so a crown turn answers at once | up to 63 frames of 59,400 bytes | silent | host, pixel by pixel as the original code; only with `--motion` |
| 3 SHOW + DONE record | slides and fades between pages | played by the glasses | silent | the same |
| 6 FOCUS | the ring that glides through a list | yes | silent | the same |
| 7 VOICE | the line while Kris listens, thinks, speaks | yes | silent | the same |
| 8 PARAMS, 9 STATS | `lensctl`, tuning | yes | silent | the same |
| 10–12 sprites | nothing in the app today; announced by 107 | yes | silent | refused, not announced |

### Live fields, control 0xA8 → 0xB1 (`shared/fields.js`)

| Op | For what | 107 | State | Now |
|---|---|---|---|---|
| 1 STRIP, 2 DATA, 3 END, 4 FIELD, 5 SHOW, 6 ZONE, 7 QUERY, 8 DROP | the clock and the battery of the time page are right the moment the lens lights, also while iOS has stopped the app | drawn at every picture and every minute | silent | same: `fields-check` finds the drawn clock equal to the phone's on both |

### Others on 0xF0

| Message | For what | 107 | State | Now |
|---|---|---|---|---|
| 0xA0 op 4 HEARTBEAT → 0xA7 | **not only a test:** a beat every 5 s keeps iOS from stopping the app behind another app | yes | refused | same |
| 0xB3 event 4 | answer to the microphone's options | yes | yes (audio) | section 7 |
| 0x17 ANCS | 通知: the phone's notifications | relayed, after a system pairing | none | section 4 |
| 5 DISPLAY_PROBE, 6 COMPASS, 8 IMU | nothing in the app | yes | silent | stays so, not announced |

## 2. Microphone, business 0x0D

| Message | For what | 107 | State | Now |
|---|---|---|---|---|
| 58 `{"rc":1}`, `{"rc":2}` | Kris, memo, translation: one channel | 60 ms Opus | audio agent: `bsp/audio_stream.c` | section 7 |
| with `flags` | who speaks (revision 106) | fields 5 and 6 | the same | section 7 |
| `ch` 2, `pickup`, `rate`, `lag`, `fast` | 我 and the others apart, build 15 (revision 107) | two channels | the same | section 7 |

## 3. Settings and state, business 0x0F (`shared/device.js`)

On 107 the stock launcher answers all of these. The envelope is `[1 version][2 type][3 JSON][4 empty]`.

| Message | For what | Stock | State | Now |
|---|---|---|---|---|
| 1 `request_general_status` → 1 `generalStatus` | battery and brightness in the phone's panel; `hallStatus`: the microphone is opened only when the temples are open (waits 0.5 s at each opening) | yes | silent | same |
| 4 `request_general_settings` → 4 `generalSettings` | `wakeupConfig`: **without the angle the app never arms raise to wake**; `crownConfig` | yes | silent | same; angle 15 at first, not 20 |
| 2 `brightness_change` 0–10 | brightness slider; read back after 0.4 s, else shown as "read only" | set, automatic off | silent | same |
| 5 `wakeup_config` | 「抬头亮屏」 and its angle, read back | stored | silent | same |
| 5 `crown_config` → 6 | quiet the stock's shortcuts; only with system pairing | stored | silent | same; only remembered |
| 5 `sync_time` | the clock, at every link-up | no answer | no answer, clock set | same |
| 16 `set_ai_voice_wakeup` → 17 | the stock's wake word off; only with system pairing | stored | silent | same; always off |
| 20 `life_log_switch` → 21 | 全天智记 off before a flash | switched | answered | same |
| reports `battery_change`, `brightness_change`, `hall_state`, `screen_status` | battery in the panel, put away, screen | on each change | none | same |
| report `glasses_box_state` | in the charging box = put away | on each change | none | UNKNOWN how the stock knows it; the hinge covers the case |

## 4. What cannot be done, or not yet

1. **通知 (ANCS).** Needs a bond made with our firmware: pairing, its keys in NOR, then a notification client. A trial image writes no flash, and our host refuses new pairings.
   The shipped app has this off (`SYSTEM_PAIRING = 'off'`, inbox.js), so the owner loses nothing he has today; he would when his pairing trial on 107 goes well.
   With a phone already bonded to the stock, reading its keys works in our host tests, never yet with a real key.
2. **Different pictures for the two eyes.** The panel can do it, `display_present()` takes one picture for both. No code of the app draws one, so IDENT does not say "stereo"; the
   app then sends each picture for one lens and waits for one ACK, and both eyes show it. Records for "both" are taken and acknowledged twice, as 107 does.
3. **Wear sensor.** The stock has none that works (docs/hw/motion.md); PANEL says "not known" instead of 107's stale bit.
4. **Settings live in RAM** until an image may write flash: brightness, raise to wake and its angle are the defaults after each start. The app sends its angle at each page opening.
5. **The stock's own pages** after 「交还原厂界面」 are our home page.
6. **Reading files of the glasses** (0xA0 op 7–9): for `lens-rig` only; refused.

## 5. IDENT: our own name, and only what works

Settled with the app's session on 2026-12-08. The layout is 107's.

| Field | Value | Rule |
|---|---|---|
| name | `KRIS-NUTTX/<build>` | our own. Never `GLASSLYCFW-IO/` |
| revision (u16) | **105** in the first image, 107 with `build_nuttx.py --lens-revision 107` (build text `LENS=`, checked by `test_image.py`) | the highest revision of `firmware/docs/PROTOCOL.md` whose messages this image answers **completely**; the bits say what is missing below it |
| flags | 0x01 zlib, 0x02 raw, 0x04 ready, 0x10 raster, 0x20 microphone, 0x40 head | no 0x08 stereo, no 0x80 IMU |
| after the name | line height 0, test ops 0x07, motion ops **0x21** (with `--motion` 0x0f and 0x2f) | a bit only when its function is in this image. The build text says `MOTION=`, `test_image.py` compares it with the byte, `pack_ota.py` wants `--allow motion` for 0x2f. `isLensNative` becomes true for us, so the app believes the test-op byte |

**107 is ready for the second image.** Type 58 with `flags`, `ch`, `pickup`, `rate`, `lag` and `fast` and the 167 bytes of DIAG were tried in an image of commit a563fce that says 107 (section 7), in Renode with
made-up microphones. The real codec has not been heard through this image. 105 stays the default until the first trial has shown the link and the display.

**Why not 107 at once.** Some checks of the app have no bit behind them; the revision alone decides:

| Place | From | What the app then does |
|---|---|---|
| `shared/power.js:301, 411` | 102 | sends PANEL QUERY and follows the answer |
| `shared/power.js:315` | 105 | may send PANEL op 7, the head mode |
| `apps/mic.js:166` `capable()`, `apps/who.js:59`, `MicWire.swift:82`, `GlassesMicSource.swift:125` | 106 | asks for `flags` |
| `apps/mic.js:168` `twoOk()`, `MicWire.swift:85`, `GlassesMicSource.swift:126` | 107 | asks for two channels with `pickup`, `rate`, `lag`. An image that does not answer that stays silent |

With a bit behind them: `lens.js:62` and `power.js:78` (102, panel), `lens.js:222` (101, heartbeat), `fields.js:42` (102, fields), `motion.js:55` (103, slots), `LensWire.swift:102, 109`.

**Change in the app, two places, in the build after 15.** `LensWire.swift:100`: `isGlassly` is true for either prefix, `GLASSLYCFW-IO/` or `KRIS-NUTTX/`. `GlassesSetup.swift:42`: ask
`ident.isGlassly` instead of its own copy of the prefix. Until then the app says that there is another firmware and opens no page.

### What must survive a restart later

In RAM only today. When an image may write flash: raise to wake on / off and its angle, brightness and whether it is automatic, the crown's direction and its two shortcuts, the stock wake word's switch
(always off here), the zone of the last time message.

## 6. Only for `lens-rig` and the suite

| Message | 107 | Plan |
|---|---|---|
| 0xA0 op 1, 2, 5 screen CRC and dump | what the panel shows | yes: it is how pictures are compared (section 7) |
| op 3 inject a press or turn | yes | yes: the app's rules can be tried without a hand |
| op 6 hold the motion clock | yes | yes: single pictures of a slide can be compared |
| op 7–9 files | read-only NAND | refused |
| op 10 microphone gate, 11 light, 12 brightness, 13 microphone result | bench only | refused |
| scene and cache messages (modes 4, 5, 7, 10, 12 …), shapes, strings, images | the Glassly phone app's | NACK; our app has no encoder for them |

## 7. Proof

**Questions** (`firmware-rewrite/tests/bt/app.py`): everything above as the app sends it, 362 cases, each answer written down; after every picture the CRC-32 of what the panel shows, for both eyes. Firmware 107 in Renode was
asked the same (2026-12-08, `GLASSLYCFW-IO/107`, the package `r107.ota` of the bench). `app.py --compare` shows the differences without times and counters.

**The app's own code**: `lensctl` from a copy of GlassesKit in which `LensWire.swift:100` accepts our name.

| What | 107 in Renode | Ours as a Mac process | Ours as an image in Renode |
|---|---|---|---|
| pictures: whole, plain, zlib with its context over records, boxes in a bundle, two records in one stream, copy, clean-up, wrong CRC, box outside, too long a run, no lens, sent while dark | 15 cases, both eyes | the same CRC in all 15 | the same CRC in all 15 |
| answers to all 362 questions; 132 of them 107 answers or draws | – | 116 of the 132 equal | 352 of the 362 equal. The ten: four with the time of day in them, name and revision, two first settings, the box report, the unknown kind, byte 3 of the microphone's event (equal since a563fce) |
| `bench-probe`, `snapshot`, `inject`, `heartbeat` | not run; the same questions are among the 132 | pass | pass |
| `panel-check` (12 points), `fields-check` (5) | pass | pass | pass |
| `fold-check` (12) | pass | passes but for the three microphone points: no microphone there | all 12 |
| `bright-check` | passes | does not apply: it reads the stock's light switch (test ops 11 and 12) | – |
| `motion-frames` | not announced | with `--motion`: 14 pictures equal to the app's own model of the slide | the image with `--motion`: both eyes equal in all of them |
| slides, focus ring, voice line in random scenes (`tests/bt/motion.py`) | – | 17,584 pictures equal to `lens-native/firmware/patches/motion.c` on the Mac | – |
| microphone: type 58 with all keys (`app.py … microphone`, 45 cases) | answers, hardly any sound (41 packets: its recorder is too slow in Renode) | – | events 2, 3 and 4 equal in all 20 cases that have one, but for the counter of opens (section 8); sound for every open that was taken, no number missing |
| `mic-check` | passes, 4 packets and 50 pictures in 8 s | – | passes, 103 packets and 392 pictures in 8 s; made 6.2 s of sound by its own clock in that time, none lost: the emulator is slower than real time |
| two channels, `rate` 2, beside pictures as fast as they are acknowledged (`app.py`, `together`; small boxes of about 40 bytes) | not run | – | 10 s: 167 packets (16.7 a second), none missing or dropped, 253 pictures. Encoding takes 40 % of the emulated processor, which is not a figure for the real one |

Raise to wake cannot be tried in Renode (no motion sensor there). In the Mac process a raised head lights the screen with cause "raise", and does not when the wearer has switched it off.

## 8. Where our answers differ from 107's, on purpose

| Question | 107 | Ours | Why the app does not mind |
|---|---|---|---|
| QUERY, HEAD_ANGLE | two DIAGs, one per eye | one | it is only logged |
| DIAG | 167 bytes | 81 without microphones, else 167; fields that only the stock has are 0 | as above |
| `headupDegree` at first | 20 | 15, the owner's own setting | the app sends its angle |
| brightness at first | 8, manual | automatic | the app shows what it reads |
| PANEL, wear byte | bit 0 "worn", an old value | 0, not known | the app looks at bit 2 and 3, the fold |
| unfold | also type 77 `glasses_box_state` | none | 107 sends `inBox: false` there; the hinge says the same |
| message of an unknown kind in a record | a "reply" 0x05 and an ACK | NACK | the app has no such message |
| a bundle that is refused half way | the boxes before the fault are drawn (read in its source, not tried) | nothing is drawn | the app sends a whole picture after a NACK |
| pictures for one eye only, sprites, fill of a slot from the other eye | yes | refused | IDENT does not announce them |
| a slide's pictures | every 33 ms | every 16 ms | smoother; the pictures at a given time are the same |
| crown: one step | 600 counts | 375 counts, then 120 ms pause | our crown driver (input.md) |
| `brightness_change` | 0–10 of the app and the stock's 0–17 | the same; our panel has no 0, it is our darkest step | – |
| report `brightness_change` | with `{"lux":0}` | empty | the app does not read it |
| 2 channels without `rate` | 20 ms packets | 60 ms packets | the app always sends `rate` 2, `lag` 500 |
| microphone event 1 and its counter of opens | at every `{"rc":1}` that is not folded, also when a stream runs already or the options are refused | only when a stream really opens | it counts event 1 for the log and reads only event 4 |
| DIAG, the keys of the last open | of the last request, also one that was refused | of the running stream | it is only logged |
