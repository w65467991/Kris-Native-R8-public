#ifndef RAYNEO_NUTTX_UPDATE_H
#define RAYNEO_NUTTX_UPDATE_H

#include <stdbool.h>

#include "ota_receive.h"

/* Puts the update receiver (bsp/ota_receive.h) on business 9 of the link, in place of R7's rayneo_ota.c, which keeps a package in RAM.
   Mounts the NAND, read-only. Call once, after rayneo_link_start() and power_init(). 0 or a negative errno; also after an error
   of the NAND the receiver runs and tells the phone why it refuses. */
int rayneo_update_start(void);
enum ota_receive_phase rayneo_update_phase(int *percent);       /* for the page of a stuck image */
/* This image can be replaced: it may write the NAND and start the installer, the block map is there, and since the start a registered phone has
   asked the receiver something and the answer went out. Not shown by it: that a package arrives whole and the recovery installs it. */
bool rayneo_update_possible(void);

#endif
