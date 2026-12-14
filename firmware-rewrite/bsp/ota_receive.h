/*
 * The update receiver: business 9 of the phone link, as our app's installer (lens-native GlassesKit/OTA) and the vendor's app
 * speak it. Messages, stock addresses and open points: docs/hw/storage.md, section 6.
 *
 * What comes in goes through ota_stage.h: checked, staged, then the recovery image is asked to install it. Every refusal is
 * answered, with `Result:false` or with a failure message (kind 10); both carry a "Reason" in words for the app's log.
 *
 * Threads. ota_receive_message() and ota_receive_reset() are for the link thread and return at once; the work
 * (minutes of flash access) is done by a thread of its own.
 */
#ifndef BSP_OTA_RECEIVE_H
#define BSP_OTA_RECEIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OTA_RECEIVE_BUSINESS 9

enum ota_receive_phase
{
  OTA_RECEIVE_IDLE,                      /* nothing going on, or a run ended before its first file */
  OTA_RECEIVE_PREPARING,                 /* the phone has started an update: list, backup and resources are checked */
  OTA_RECEIVE_FILES,                     /* percent is the part received */
  OTA_RECEIVE_CHECKING,                  /* everything is here and is read again */
  OTA_RECEIVE_RESTART,                   /* in 5 s the recovery image takes over */
  OTA_RECEIVE_FAILED                     /* text says why; the running firmware is as it was. See ota_receive_kept() */
};

struct ota_receive_port
{
  /* One message of business 9. May block. 0, or negative: the phone is gone. */
  int (*send)(const void *payload, size_t size);

  /* Percent, or negative if unknown. No stand-in values: the phone and the stager decide by it. */
  int (*battery_percent)(void);

  /* boot_enter_installer(). Returns only if it fails. NULL if this image cannot start the installer, and the same holds while
   * boot_may(BOOT_ALLOW_RECOVERY) says no: an update is then refused when the phone starts it. */
  void (*reset)(void);

  /* Optional, NULL if not there. */
  bool (*idle)(void);                    /* no recording, no call */
  int64_t (*wall_ms)(void);              /* Unix time, 0 if the clock is not set */
  void (*alive)(void);                   /* at least every second while the receiver works */
  void (*show)(enum ota_receive_phase phase, int percent, const char *text);    /* for a page on the lens */

  const char *os_version;                /* "Strix OS 1.0.4.12": the app compares the part behind "Strix OS " */
  const char *language;                  /* "zh", for the record that stock's AP reads after the install */

  /* Accept a package although /mnt/nand_ota holds no good one. A failed install is then final. A stuck image always does. */
  bool without_backup;
};

/* Once, after storage_mount(). `port` must stay. Starts the thread (NuttX). 0 or a negative errno. */
int ota_receive_start(const struct ota_receive_port *port);

void ota_receive_message(const uint8_t *payload, size_t size);

/* The phone is gone or registers anew. An open transfer is dropped; once the package is complete the restart
 * goes on without the phone. */
void ota_receive_reset(void);

/* For the lens, while the phase is OTA_RECEIVE_FAILED: the package is complete and stays, only the battery was too low for the installer.
 * The wearer charges and starts the update in the app again; nothing is transferred a second time, also after a restart. */
bool ota_receive_kept(void);

/* The thread's work, for tests: handles what has arrived and what is due. Returns after how many ms it wants to be called
 * again if nothing arrives. */
uint32_t ota_receive_step(void);

#endif
