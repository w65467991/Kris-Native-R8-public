/*
 * Putting an OTA package where the recovery image finds it, and checking the packages that lie on NAND.
 * Study, stock addresses and open points: docs/hw/storage.md.
 *
 * The checks work in every build. Staging needs boot_may(STORAGE_WRITES), see storage.h, and writes nowhere but
 * /mnt/nand_data/ota. All functions block (a check reads up to 18 MB): call them from one worker thread.
 *
 * Order of a staging run. Until the last step a power cut leaves a folder without OtaFileInfo.json, which the
 * recovery ignores, and the running firmware untouched.
 *   begin    checks everything that can be checked, then empties the folder: manifest first. Files of the new package that
 *            are in it already, size and MD5 right, stay and are not asked for
 *   next     says which bytes to ask the phone for; data takes them; MD5 while receiving and again from NAND
 *   finish   result file, slot marker, all files read again after a remount, manifest last
 *   recovery checks the battery again and the staged package once more from NAND, sets the boot flag, resets. Refused, the
 *            package stays: begin, next = 0, finish and recovery install it later, also after a restart
 */
#ifndef BSP_OTA_STAGE_H
#define BSP_OTA_STAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OTA_STAGE_SLICE       51200u     /* what stock asks for at a time */
#define OTA_STAGE_MIN_BATTERY 30         /* percent. The phone's own limit is 50 */
#define OTA_STAGE_MAX_FILES   64

struct ota_package_report
{
  bool ok;                               /* manifest readable, every file there with its size and MD5, an AP among them,
                                          * the images the recovery can install, no page beyond ECC in the partition */
  bool full;                             /* also holds nuttx_bth, nuttx_apc1, nuttx_audio, smf.json and the VAD library */
  uint8_t files, good;
  char ap_md5[33];                       /* which firmware it is. Empty if the AP is not good */
  char problem[64];                      /* first thing found wrong, for the log or the lens */
};

/* Does /mnt/nand_ota hold a complete package, as a rollback needs it? Reads only. */
bool backup_ok(struct ota_package_report *report);

/* The same for a package staged in /mnt/nand_data/ota. */
bool ota_stage_staged_ok(struct ota_package_report *report);

/* Called from the functions here about every 8 KB read or written: for the watchdog, and to tell the phone that something
 * is still going on. NULL = nobody. */
void ota_stage_set_alive(void (*call)(void));

/* Enough room in nand_data for a package of this size as the phone states it (business 9, kind 3)? */
bool ota_stage_room(uint32_t ota_size);

/* What begin() would refuse whatever the package: -EROFS, -EAGAIN, -EBUSY as below. */
int ota_stage_ready(int battery_percent);

struct ota_stage_env
{
  int battery_percent;                   /* below OTA_STAGE_MIN_BATTERY or unknown (-1): refused */
  const char *language, *os_version, *ota_version;      /* for OtaRuntimeInfo.json; NULL = empty */
  int ota_mode;
  int64_t now_ms;                        /* wall clock, 0 if unknown */
  bool without_backup;                   /* go on although backup_ok() says no: a failed install is then final. It is checked all the same */
};

struct ota_stage_request
{
  const char *name;
  uint32_t start, size;
};

/* `info` is the package list as the phone sends it (business 9, kind 6): an array or {"Files":[...]}.
 * 0, or a negative errno with the reason in ota_stage_problem():
 *   -EINVAL  the list is malformed, or names something the recovery cannot or must not install
 *   -ENOTSUP resource files that neither resource slot already holds: this build does not write that partition
 *   -EAGAIN  battery        -ENOSPC  nand_data too full       -EBUSY  trial boot not confirmed yet, or a run is open
 *   -ENODATA no good backup in /mnt/nand_ota                   -EROFS  boot_may(STORAGE_WRITES) says no, or no block map
 *   -EIO     NAND */
int ota_stage_begin(const char *info, size_t size, const struct ota_stage_env *env);

/* 1 and the next range to ask for, 0 when every file is complete, or a negative errno. */
int ota_stage_next(struct ota_stage_request *request);

/* Bytes of the range last asked for, in order, in pieces of any size. Anything else is -ESTALE and ignored.
 * A file whose MD5 is wrong starts again; the third failure ends the run with -EBADMSG. */
int ota_stage_data(const char *name, uint32_t start, const void *data, uint32_t size);

int ota_stage_finish(int64_t now_ms);

/* Drops an open or finished run and empties the folder again (OtaRuntimeInfo.json stays). Also the clean-up after
 * our own image was confirmed. R8 never copies a package to /mnt/nand_ota: the last good stock package stays there. */
int ota_stage_clear(void);

/* What ota_stage_begin() found in /mnt/nand_ota: "ok", or what is wrong with it. "not checked" before. */
const char *ota_stage_backup(void);

/* Received and expected bytes of the run. */
void ota_stage_progress(uint32_t *received, uint32_t *total);
const char *ota_stage_problem(void);

/* Returns only on refusal, and leaves the staged package as it is: -EAGAIN battery below OTA_STAGE_MIN_BATTERY or unknown (-1) now,
 * -EROFS boot_may(BOOT_ALLOW_RECOVERY) says no. `reset` is boot_enter_installer(). The only register touched
 * here is the boot mode word 0x40080038, plus the reboot parameter 0x20100400; there is no NOR write. */
int ota_stage_enter_recovery(int battery_percent, void (*reset)(void));

#endif
