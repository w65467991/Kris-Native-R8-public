#ifndef RAYNEO_NUTTX_OTA_H
#define RAYNEO_NUTTX_OTA_H

#include <stddef.h>
#include <stdint.h>

/* Entry of the link's table: both in the link thread, only after the registration. */
#define RAYNEO_OTA_BUSINESS 9
void rayneo_ota_receive(const uint8_t *payload, size_t size);
void rayneo_ota_reset(void);

#endif
