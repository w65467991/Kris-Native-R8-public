/* The glasses have no serial line for us: what bsp/boot.c keeps in RAM over a reset, over the link. */
#ifndef RAYNEO_NUTTX_REPORT_H
#define RAYNEO_NUTTX_REPORT_H

#include <stddef.h>
#include <stdint.h>

struct boot_record;

/* Attaches four kinds of RAYNEO_LINK_REPORT, for our app. Call after rayneo_link_start().
   3, any text: {"profile":"TRIAL 300S","left":271,"now":{...},"last":{...} or null}, the records of this run and of the one before.
     Numbers are decimal, words in quotes hexadecimal.
   4, {"from":0}: {"from":F,"size":N,"more":0 or 1} and N bytes of the log as data, at most 1024; `from` counts the bytes ever
     written, F is later if those are gone. Ask again from F + N while more is 1.
   5, any text: the board at this moment, one JSON object of integers; tests/glasses/trial.py reads it. Parts this image has no driver for are missing.
     {"ms","left","idle","wakes","heap":[free,largest], "battery":{...}, "screen":{...}, "input":{...}, "motion":{...}}
     battery: what the power thread last read (every 10 s), and "now", read for this answer: {"ua":[l,r],"average":[l,r],"mv":[l,r],"source"}, null = no
     such cell, or {"error":N}
   6, {"end":1}: ends a trial now instead of after its time. Answers {"end":1}, then resets; the second stage brings the old firmware back. Any other image, or
     one that is stuck, answers {"end":0} and goes on. */
int rayneo_report_start(void);

size_t rayneo_report_record(char *out, size_t size, const struct boot_record *record);  /* 0: did not fit */

#endif
