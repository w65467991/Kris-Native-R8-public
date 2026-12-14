/* Stands in for the Bluetooth host and link in a build with --no-link: a thread that only says it is alive. */
#include <unistd.h>

#include "boot.h"
#include "kris_lens.h"
#include "kris_ui.h"
#include "rayneo_link.h"

/* What the pages send goes nowhere. */
void rayneo_lens_reply(const uint8_t *data, size_t size)
{
  (void)data;
  (void)size;
}

void rayneo_kris_send(uint8_t business, const uint8_t *payload, size_t size)
{
  (void)business;
  (void)payload;
  (void)size;
}

bool rayneo_lens_room(void)
{
  return false;
}

bool rayneo_link_registered(void)
{
  return false;
}

int rayneo_link_zone(void)
{
  return 0;
}

void *rayneo_ble_start(void *arg)
{
  (void)arg;
  boot_stage(BOOT_STAGE_LINK);
  for (;;)
    {
      boot_alive(BOOT_PART_LINK);
      usleep(100000);
    }
}
