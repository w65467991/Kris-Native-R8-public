> Device identifiers in this report are synthetic replacements.

# Second trial on the real glasses: 203 (d250cef), 2026-12-10

Real-glasses facts. Package 309f916f…a797, AP only, from 109 (in service since 12-10 14:22) and back to 109.

## Timeline (China time)

| time | what |
|---|---|
| 16:50 | owner's 「同意」 in rayneo-fe's session; rig checks: 109, battery 77 %, temples open, not charging |
| 16:54:50 | transfer done, install command, reboot; link down 16:55:03 |
| 16:55:03 | phone: connect to its remembered peripheral (120 s timeout) |
| 16:55:39.745 | phone: "连接失败：the glasses link closed", after a clean CoreBluetooth disconnect, with no pairing read, service discovery or encryption recorded |
| 16:55:41 → | phone retries every 2 minutes, all time out. The Mac's scan sees no advertising at all from 16:50:40 to 17:05:44 |
| about 17:00 | owner: the lens shows 203's home page (clock, 会话, Kris) |
| 17:05:44 | the real address advertises again; the phone connects at 17:05:44.8: GLASSLYCFW-IO/109, confirmed |
| 17:06:04 | 109 reads the RAM record (originals in lens-native/rig/runs/20261210-040604-trial-203-ram/, copies in the scratchpad second-203-ram/) |

## Record

Run 2 (203): 600.0 s, stage 8 (healthy), reason trial over, 1199 feeds, PSRAM 10 checks with 0 wrong. Analog: -3 at stage 0, intact, as planned.
Run 1 (201) is still there as the previous record: the RAM survived two resets, two recoveries and 108/109 in between.

## The log of 203, the lines that matter

```
analog: entry cmu60=0081e702 cmu64=0081e702 cmu70=00649000 e4=00000022 aon4c=00e21daf aon184=0000ffef
analog: entry 5051=00000020 5052=00005ab2 phy50=c00000a0 phy58=498d204a
analog: entry 5005/06/25/26=000002b1/000001e0/000002b1/000001e0 5015/16/35/36=000002b1/000001e0/000002b1/000001e0
analog: stage=00000000 err=fffffffd dll reg=00005051 read=00000020 mask=00000040 want=00000040
board: ADC raw 339, 161 mV, version 3 (table), samples 2/2, err 0, cal 3 037f 080c 0c94 0000 0000
max77713: 0c=ad 10=25 11=31 12=92
display: on, id 87 (spi), max bus 2, level 127, columns 8/8, shifts 0/0, rows 10/6, limit 31/31, error 0
sc8315: 02=0c
BLE: wifi1 ok head 0002ba80 crc 3c461315/3c461315 marker ba trim 01/00ef
BLE: factory1 ok head 0002ba80 len 00000000 crc 00000000/00000000 BT fe2d..6a00 LE fe2d..6a00
BLE: identity factory1 crystal wifi1 raw BT 000000ef applied 0ef
BLE: user 1 013500c2/000006a6 013500c2/000006a5 name-tag 8c1a8968 bond 8c1a8968/00 name user1
BLE: RayNeo iO-DE01, factory record, 0 paired phones
BLE: state 1, MTU 0, reason 00, error 00 after 0000
BLE: state 2, MTU 0, reason 00, error 00 after 0000
(then about eight times: max77713 … / display: on … error 0 / screen on 0 / screen off 0, at levels 19, 9, 4; no further BLE line)
R8-BOOT: reset: trial over
```

The full log is in the scratchpad (`second-203-ram/log.txt`); the same six "BLE: analog … the stock has …" lines as in 201.

## What it shows

1. **Lens: fixed.** The board version is 3, so the MAX77713 is on bus 2, and it answers. Panel ID over hardware SPI. The SC8315 answers. So the bus choice was not
   the cause; the stock AP's bus 2 start order was (GPIOs 0x1a/0x1b/0x0d high and 2 ms first, CMU read-back and DSB per write, abort handling: round 2).
2. **Bluetooth identity: fixed.** Both factory copies taken, 02:00:00:00:AA:01, crystal trim 0x0ef applied (new: 201 ran untrimmed at 0x100).
3. **Bluetooth host missed the connection. PROVEN.** The phone log (`lens-native/rig/logs/phone-20261210.log:12563–12582`)
   records “the glasses link closed” at 16:55:39.745. In `CoreBluetoothPipe.swift:242–255` that message comes from
   `didDisconnectPeripheral` with a nil error. `didFailToConnect` and link-loss errors yield different messages.
   `didConnect` starts discovery without logging a connection. BTC `0x6043b908–3a` and `0x6043ba8a–92` select `0x29`
   with bit 40 set in 203's LE mask, then send it at `0x6043ba04` before `0x12` at `0x6043b59c`. Image 203
   handled only `0x01` and `0x0a`, so it never recognised the link or processed ATT on its handle.
   **LIKELY.** iOS sent Exchange MTU when the first connection came up near 16:55:09.7, about 5.8 s into the trial,
   and hung up 30 s later when its ATT request went unanswered. The firmware also ignored Disconnection Complete for the
   unknown handle, so advertising never restarted. The exact ATT opcode was unrecorded.
4. **Analog and slow clock.** The link established with VANA at 1.10 V, BOOT2's six trims, and the factory trim `0x0ef`.
   The AP counter readings of 11712–11713 in 201 and 203 give about 366 fast ticks per slow tick, or
   `24 MHz / 1464 ≈ 16,393.4 Hz` (+576 ppm). A divided 32.768 kHz crystal would give 11718.75. The readings match
   the divided 24 MHz crystal. [Bluetooth hardware notes](hw/bt.md#13-after-the-second-trial-203)

## Next image: 204

Handle `0x29` and `0x12`, recover advertising on termination or disconnect, and re-enable idle advertising every 30 s.
Record milliseconds since boot, the first ATT opcode, negotiated MTU, controller ACL buffers and read-only radio diagnostics.
Keep the recorded LE mask and sleep setup.
