/*
 * The drivers inside NuttX, for the emulator. Not part of the firmware: nuttx_image.py builds images that start here.
 * storage_test_main prints what it finds on the NAND; with a package in PSRAM (emulator.py --pack) and STORAGE_WRITES=1 it
 * stages that first.
 */
#include <nuttx/config.h>

#include <crypto/md5.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <unistd.h>

#include "boot.h"
#include "ota_stage.h"
#include "storage.h"

#define IO_SIZE 8192
#define printf(...) syslog(LOG_INFO, __VA_ARGS__)

#define PACK ((const uint32_t *)0x18800000)         /* 'PACK', files, offset and size of the list, {name[48], offset, size}.. */
#define PACK_MAGIC 0x4b434150u

struct packed { char name[48]; uint32_t offset, size; };

static uint32_t g_files, g_bytes;

static void list(const char *path, int depth)
{
  DIR *dir = opendir(path);
  if (!dir)
    {
      printf("FILE - - %s cannot be opened (%d)\n", path, errno);
      return;
    }

  for (struct dirent *d; (d = readdir(dir)); )
    {
      char entry[256];
      struct stat st;
      if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
        continue;
      snprintf(entry, sizeof(entry), "%s/%s", path, d->d_name);
      if (d->d_type == DT_DIR)
        {
          if (depth < 6)
            list(entry, depth + 1);
          continue;
        }

      MD5_CTX md5;
      char text[33] = "unreadable";
      uint8_t *buffer = malloc(IO_SIZE), sum[16];
      int fd = open(entry, O_RDONLY);
      ssize_t got = -1;
      md5init(&md5);
      while (fd >= 0 && (got = read(fd, buffer, IO_SIZE)) > 0)
        {
          md5update(&md5, buffer, (size_t)got);
          g_bytes += (uint32_t)got;
        }

      if (!got)
        {
          md5final(sum, &md5);
          for (int i = 0; i < 16; i++)
            snprintf(text + 2 * i, 3, "%02x", sum[i]);
        }

      if (fd >= 0)
        close(fd);
      free(buffer);
      if (stat(entry, &st))
        st.st_size = -1;
      printf("FILE %s %ld %s\n", text, (long)st.st_size, entry);
      g_files++;
    }

  closedir(dir);
}

static void report(const char *name, bool ok, const struct ota_package_report *r)
{
  printf("%s ok %d full %d files %u good %u ap %s problem \"%s\"\n", name, ok, r->full, r->files, r->good, r->ap_md5, r->problem);
}

static void status(void)
{
  struct storage_status s;
  storage_get_status(&s);
  printf("STATUS id %02x%02x%02x slow %d delay %u map %d slot %u seq %lu bad %u spares %u %u corrected %lu "
         "uncorrectable %lu %lu %lu %lu %lu timeouts %lu remapped %lu\n", s.id[0], s.id[1], s.id[2], s.slow, s.sample_delay, s.map,
         s.map_slot, (unsigned long)s.map_seq, s.bad_blocks, s.spares_used[0], s.spares_used[1], (unsigned long)s.corrected,
         (unsigned long)s.uncorrectable[0], (unsigned long)s.uncorrectable[1], (unsigned long)s.uncorrectable[2],
         (unsigned long)s.uncorrectable[3], (unsigned long)s.uncorrectable[4], (unsigned long)s.timeouts,
         (unsigned long)s.remapped);
}

static const uint8_t *packed(const char *name)
{
  const struct packed *files = (const struct packed *)(PACK + 4);
  for (uint32_t i = 0; i < PACK[1]; i++)
    if (!strcmp(files[i].name, name))
      return (const uint8_t *)PACK + files[i].offset;
  return NULL;
}

static void stage_pack(void)
{
  struct ota_stage_env env = { .battery_percent = 80, .language = "zh", .os_version = "1.0.4.12", .ota_version = "R8",
                               .ota_mode = 2, .now_ms = 1000, .without_backup = true };
  struct ota_stage_request ask;
  int result = ota_stage_begin((const char *)PACK + PACK[2], PACK[3], &env);
  while (!result && (result = ota_stage_next(&ask)) == 1)
    {
      char name[64];
      const uint8_t *data = packed(ask.name);
      strlcpy(name, ask.name, sizeof(name));
      result = data ? ota_stage_data(name, ask.start, data + ask.start, ask.size) : -ENOENT;
    }

  if (!result)
    result = ota_stage_finish(61000);
  printf("STAGE %d \"%s\"\n", result, result ? ota_stage_problem() : "");
}

/* This image has none of the threads that feed the watchdog. */
static void *feed(void *arg)
{
  for (;;)
    {
      boot_alive(BOOT_PART_UI);
      boot_alive(BOOT_PART_INPUT);
      boot_alive(BOOT_PART_LINK);
      usleep(200000);
    }

  return arg;
}

int storage_test_main(int argc, char **argv)
{
  struct ota_package_report r;
  pthread_t feeder;
  struct sched_param high = { .sched_priority = 120 };
  boot_stage(BOOT_STAGE_MAIN);
  pthread_create(&feeder, NULL, feed, NULL);
  pthread_setschedparam(feeder, SCHED_RR, &high);

  uint32_t begin = boot_time_ms();
  int result = storage_mount();
  printf("MOUNT %d writes %d, %lu ms\n", result, STORAGE_WRITES, (unsigned long)(boot_time_ms() - begin));
  status();
  if (STORAGE_WRITES && PACK[0] == PACK_MAGIC)
    stage_pack();
  begin = boot_time_ms();
  for (int part = 0; part < STORAGE_PARTS; part++)
    list(storage_part_path(part), 0);
  printf("READ %lu files %lu bytes, %lu ms\n", (unsigned long)g_files, (unsigned long)g_bytes,
         (unsigned long)(boot_time_ms() - begin));
  report("BACKUP", backup_ok(&r), &r);
  report("STAGED", ota_stage_staged_ok(&r), &r);
  status();
  printf("STORAGE TEST DONE\n");
  for (;;)
    sleep(1000);
}
