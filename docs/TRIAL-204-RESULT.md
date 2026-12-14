# Third trial on the real glasses: 204 (dcd8edf), 2026-12-10

Real-glasses facts. Package 2b497f39…68d1, AP only, from 109 and back to 109. The glasses were at the owner's home, unplugged at 19:52:41
(battery 100 %); the Mac reached them through the phone over Tailscale.

## Timeline (China time)

| time | what |
|---|---|
| 19:5x | owner's 「同意试跑」 in rayneo-fe's session |
| 19:56:03.274 | link to the glasses lost: reboot into the recovery, then 204 |
| 19:56:39.393 … 20:05:24.333 | eleven times "连接失败：the glasses link closed" (didDisconnect with error nil: iOS hung up itself), each 30.7–30.85 s after the app's connect() |
| 20:06:07.895 | "disconnected: The connection has timed out unexpectedly": the twelfth link, lost when 204 reset at its trial end |
| 20:06:43.678 | "蓝牙已连上" for the first time: 109, after the rollback; the line needs service discovery, so it never appeared under 204 |
| 20:07 | 109 reads the RAM record (lens-native/rig/runs/20261210-070712-trial-204-ram/; copies in the scratchpad third-204-ram/) |

From the reboot to the first possible connection: about 5.6 s (36.1 s − 30.5 s); 203 had the same shape (36.6 s), which supports the reading that
203 was connected for about 30 s, too.

## The log (204's BLE lines, ms since boot)

```
BLE +1458: XTAL 2c10=88ef want=0ef 2c11=4909 slow 0061=2064 sel=0520 006f=0120 vana=4081/8181
BLE +1498: BTC clock hz=32768 raw=73242 cycles=50 pending=0 sca=250 cmu38=1ca8100c
BLE +1499: radio core 0, step 10, program 260907, pmu 065018f0, fuse 00b1, HCI refused=3 timeout=0
BLE +1532: ACL 1005 size=1018 count=6 st=00, 2002 size=260 count=22 st=00
BLE +1535: state 2 (advertising)
BLE +1537: LE 29 st 00 h 0001            then LE 14, LE 12 (adv 11), +1620 LE 07, +1740 LE 04, +2099 LE 0c
BLE +32220: disc h 0001 reason 13 st 00   (iOS hung up 30.7 s after the connection)
BLE +32221: HCI 0e op 2039 st 42
… the same eleven more times; conn 12, disc 11 at the end; MTU 23 throughout; no "ATT first request" line in the whole run
R8-BOOT: reset: trial over (+587293)
```

Lens, crown, motion and battery as on 203; the lens woke 2–3 times for the owner.

## What it shows

1. **Host: fixed.** 0x29 is recognised, every disconnect is followed by advertising again: twelve connections in ten minutes.
2. **ACL data never reached the host.** All events arrived; not one ATT PDU did, so iOS's first request (Exchange MTU) went unanswered and iOS hung up
   after its 30 s ATT timeout, each time.
3. **Cause, PROVEN by two independent readings** (sessions 固件源码工程蓝牙问题 and 固件SDK及开发者公约开发, both of the radio program that runs on the
   glasses): the radio core hands ACL data over from its exchange memory, data = 0x6d01fffb + offset (0x6d020000–0x6d03bfff, often an odd address),
   one descriptor of type 0 at a time (mode 0, descriptor at 0x6800b204). bsp/bt.c bt_poll() accepted data only in 0x68000000–0x687fffff and counted
   everything else as "spurious", without a log line, then gave the list back: the core believed it delivered. The stock's
   hal_intersys_rx_irq_handler (0x105ba610) has no address check, and the stock AP maps {0x6d020000, 0x1c000} with the same attributes as the
   radio's RAM. The emulator had one fixed receive descriptor at 0x68010000, so it never showed this.
4. Not faults: "HCI refused=3" are the 0xFCFF register pages 1–3 (the handler returns the page number as status); 2039 → 0x42 after 203C has removed
   the set (harmless, tolerated). Flow control ruled out (0C33/0C31/0C35 handlers read).
5. The radio core measures its own low-power clock at exactly 32768 Hz; the +576 ppm reading of the AP's slow counter does not apply to it.

## Next image: 205

Accept the exchange window, read it as the stock maps it (or byte by byte), copy before rx_done; log received/spurious counts and the first
rejected descriptor; the emulator's controller delivers ACL from 0x6d02xxxx at odd addresses, one descriptor at 0x6800b204 at a time.
