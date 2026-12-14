# Stock audio study

These six reports came from the Codex readers’ `stock-audio-study` session on 2026-12-10. Imported 2026-12-11, they preserve the readings and addresses from the maker’s firmware. This directory contains the reports as written and includes no firmware or DLL files. Some report links point to evidence in the original session’s workspace.

- [Part 1 · DSP startup](part1-dsp-start.md)
- [Part 2 · Microphone capture](part2-capture.md)
- [Part 3 · Wake word](part3-wake-word.md)
- [Part 4 · Wake libraries](part4-wake-libraries.md)
- [Part 5 · Resource updates and rollback](part5-resource-update.md)
- [Part 6 · M33 VAD library writes](part6-m33-library-write.md)

## Notes on the original reports

- Part 4 resolves Part 3’s M33 score mapping. Columns 0 and 1 use strict `>0.9f` and return indices 3 and 4, which the wrapper sends as u32 events 8 and 9. Columns 2–5 share index 5 at strict `>0.85f`, which the wrapper discards. All three decisions trigger a 20-block hold-off. A negative process return sends u32 event 7. The HiFi4 mapping remains open. (stock-audio part 4, PROVEN) (stock-audio part 4, UNKNOWN)
- Part 6 resolves the load timing left open in Part 3 §2. The stock M33 graph loads and relocates the VAD DLL on the first filter open through `0x2c00971c`, `0x2c00b2cc` and `0x2c00a7d0`. The optional preload branch at `0x2c00b50e` is unused by this configuration. (stock-audio part 6, PROVEN)
- The wake brief’s supposedly new hooks already appear in 1.0.4.12. The resource brief’s NAND switch covers the up and wakeup DLLs. The VAD DLL uses mode 2 at `0x2830b000` on BTH NOR. The M33 library-write brief conflates BTH with the separate BTC controller and APC1 host. OTA link survival after a BTH fault remains open. (stock-audio part 3, PROVEN) (stock-audio part 5, PROVEN) (stock-audio part 6, PROVEN) (stock-audio part 6, UNKNOWN)
- Part 5 cites `0x00100980` for the physical erase rounding. That address selects `0x2000` in AP 1.0.4.12. In OTA22, LLVM shows the erase driver entering at `0x001004e4`, selecting `0x2000` at `0x00100508` and rounding at `0x00100526–0x00100548`. OTA22’s `0x00100980` tests the calibration return. The 8 KiB erase and 4 KiB restore conclusion is confirmed. (stock-audio part 5, PROVEN)
