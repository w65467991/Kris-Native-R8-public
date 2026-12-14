# Fourth trial on the real glasses: 205 (ff86836), 2026-12-10 21:24–21:29 China time

Real-glasses facts. Package e02857d9…5a23, AP only, from 109 and back to 109; the glasses at the owner's home, battery 90 %, not charging.
The first trial in which the phone and trial.py talked to our firmware.

## Timeline (China time)

| time | what |
|---|---|
| ~21:24 | owner's 「同意试跑」 in rayneo-fe's session |
| 21:25:49.910 | phone: "蓝牙已连上，每次最多写 512 字节"; 21:25:50.572 IDENT "KRIS-NUTTX/205, revision 105, protocol 105, 540×220 …" |
| 21:26:17 | trial.py takes the glasses through the rig's relay (82 s after its start) |
| 21:28:23 | trial.py has run every step; it asks 205 to end the trial |
| 21:28:33 | link lost (205 resets; supervision timeout on the phone) |
| 21:29:06–07 | 109 back: link, IDENT GLASSLYCFW-IO/109 |

## Results of trial.py (runs/fourth-205/results.json)

| step | result |
|---|---|
| record | ok: 205, TRIAL 600S, commit ff86836 |
| battery | ok: 89 %, both cells 4348/4351 mV, 25/22 °C, no charger |
| link | ok: 40 of 40 replies, MTU 515, 2M PHY both ways, data length 251, 123 notifications/s, 58.2 KB/s, 0 damaged frames |
| picture | ok: the owner confirmed the frame; 11.0 mA average with the lens on (3.8–18.2) |
| quiet | ok: both microphone channels, 0 lost, about −65 dBFS |
| wearer | ok: counting aloud, 0 lost, bone channel 34.9 dB above quiet |
| crown | **no**: no steps; raw counts forward (toward the lens) −1995 for 5 clicks (−399 per click), back +1656 for 5 clicks (+331 per click) |
| dark | ok: lens off, head-up seen (−27° → 22°), 3.4–4.1 mA |
| other | skipped: nobody else there |
| presses | ok: double click and hold |
| light | ok: 8.5 → 2.0 lux under the hands, brightness one step down |
| fold | ok: folded and opened, about 4 mA folded |
| analog | "undone" as designed (the radio's six analog registers stay at BOOT2's values) |
| back | ok: GLASSLYCFW-IO/109 |

## The RAM log (read by 109 at 21:29; the ring had wrapped, read from count % 16384)

```
BLE +1714: LE 29 st 00 h 0001
BLE +2512: ACL first h=0001 pb=2 len=7 data=03000400020f02      (the iPhone's Exchange MTU request)
BLE +2513: ATT first request op=02
BLE +2513: ATT MTU 515
BLE +61753: RX received=2022 spurious=0
BLE +121796: RX received=2819 spurious=0
R8-BOOT: reset: trial over
```

So the exchange-RAM fix (bt_poll() takes ACL from 0x6d020000–0x6d03bfff) is confirmed on the glasses.

## Open after 205

1. **Crown turning.** The sensor delivers counts; 205's step logic makes none of them a step (each small report ≤ 7 counts is dropped as noise
   before summing; fix in branch fix-crown d05f260). Measured on these glasses: about 400 counts per click forward and 330 back, forward negative.
   With the stock's step of 375 a backward click would often not reach a step; the step and the direction need to be settled from the stock and
   these numbers (206).
2. **The OTA answer** of our image says `"OtaValidationConfirmed":true` unconditionally (rayneo_ota.c); a trial image is not confirmed.
3. **Analog step** still refused (DLL-lock gate); the radio works without it (this trial).
