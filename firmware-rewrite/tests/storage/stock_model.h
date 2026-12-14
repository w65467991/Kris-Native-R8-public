/* What stock 1.0.4.12 and the recovery do with the chip, written from their code (not from ours), with
 * the littlefs version closest to theirs. */
#ifndef STOCK_MODEL_H
#define STOCK_MODEL_H

#include <stdbool.h>
#include <stdint.h>

struct stock_boot
{
  bool map_rebuilt;                      /* no valid table in block 0 */
  int formatted;                         /* bit per partition it could not mount and wiped */
};

struct stock_boot stock_boot(void);      /* load the map, mount all five partitions, format what fails */
void stock_shutdown(void);
void *stock_fs(int part);                /* littlefs handle for lfs_box_old() */
uint32_t stock_map_slot(void);
const uint8_t *stock_map(void);          /* 4096 bytes as on flash */

#endif
