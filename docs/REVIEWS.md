# Independent reviews of the image for the first trial (201)

Two reviewers read our code against the stock's without writing it: one asked "can it fail to come back", the other "can it harm the hardware".
They read code only; none of this has run on the real glasses.

| Review | Commit(s) | Result | What followed |
|---|---|---|---|
| Can it fail to come back | 99179af | no path by which a healthy trial writes flash, confirms itself or outlives its time | points 2, 5, 7 in 278d426; 3, 4 in 12fb2b4; 8 (mount priority) with the storage commit. Point 6 (a stranger's phone can register) open, for an image that stays |
| Can it harm the hardware | 99179af | nothing that should damage panels, cells or the wearer | PMU frame length and analog trims d7e164e, d4cd576; locks, I2C, fuse function, SC8315 reading e1ecc5f; clock retries 4e68c0e |
| Analog supply and trims | e4cd193 | nothing blocking | way back lowers the supply first, 0075 compared in 16 bits, VUSB only from a plausible level (bc364c9) |
| Analog + PSRAM, second reading | e4cd193, bc364c9, 5690f5e | nothing blocking; three low-rated points A, B, C, all from keeping PSRAM's state across the supply change | PSRAM now started from nothing after the supply, as the stock does (709d8aa, 16269a7) |
| PSRAM start, third reading | 709d8aa, 16269a7 | nothing blocking; every write, wait and table value of `psram_init` / `hal_psram_init` recomputed by hand from the stock and found equal | suggestion: compare the DLL count after a way back with the one before; both are in the report |
| Deep sleep (not in 201) | e5b8949 .. e342c73 | two bugs and one ordering problem found and fixed; "nothing further" | merged behind `--deep-sleep`, off by default; not in 201 |

## Open points for the first trial (all need the real glasses)

- The radio at the real 1.25 V analog supply with the stock's trims; the real PSRAM window at 1.25 V; the time of the PSRAM start on the chip.
- Whether RAM keeps our record over the chip reset (108 reads it if it does).
- The loader before BOOT2 was never run in a model; the remap is modelled by two equal slots.
- No write of ours has reached a real NAND; a healthy trial writes none.
- A power cut inside the erase of the trial record during install or rollback brings 108 back with NAND resource slot A active (content never read): pictures may differ. Fix planned for the next image.
- Idle current is several times the stock's (no deep sleep in 201); irrelevant for a trial of minutes.
- Not reviewed by anyone: the meaning of PMU 5089 and PSC 17c, the clock source of every peripheral.
