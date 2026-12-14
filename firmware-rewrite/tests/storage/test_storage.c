/*
 * Host tests of bsp/storage.c, bsp/ota_stage.c and bsp/ota_receive.c. Run with run.py.
 *   test_storage                      all tests
 *   test_storage list <nand.dat>      every file of an emulator snapshot as our driver sees it, with MD5
 *   test_storage stage <nand.dat> <package folder> <out.dat>     stage a package into such a snapshot
 */
#include "../../bsp/boot.h"
#include "../../bsp/ota_receive.h"
#include "../../bsp/ota_stage.h"
#include "../../bsp/storage.h"
#define HOST_FILES_IMPLEMENTATION
#include "host_files.h"
#include "lfs_box.h"
#include "nand_sim.h"
#include "stock_model.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* What bsp/boot.c answers. In a trial build (BOOT_TRIAL) the tests run both ways in one program. */
static bool g_stuck;
bool boot_stuck(void) { return g_stuck; }
bool boot_may(bool on) { return on || (BOOT_TRIAL && g_stuck); }
static bool writes(void) { return boot_may(STORAGE_WRITES); }

const void *host_map(void);
bool host_protected(void);
int host_unlock(void);

static const char *g_test = "";

/* A test that does not come to its end is a failure with a name, not a process that stays. `where`: operation * 10 + kind of cut. */
static uint32_t g_limit_where;

static void hung(int number)
{
  char text[160];
  int size = snprintf(text, sizeof(text), "HUNG %s (%u)\n", g_test, g_limit_where);
  write(STDOUT_FILENO, text, (size_t)size);
  _exit(1);
}

static void limit(unsigned seconds, uint32_t where)
{
  g_limit_where = where;
  signal(SIGALRM, hung);
  alarm(seconds);
}

static int g_checks;

#define CHECK(cond) \
  do { g_checks++; if (!(cond)) { \
    fprintf(stderr, "FAILED %s: %s (line %d; problem \"%s\"; first violation \"%s\")\n", \
            g_test, #cond, __LINE__, ota_stage_problem(), sim_first_violation); \
    exit(1); } } while (0)

/* ------------------------------------------------------------------------------------------- package --- */

struct item { const char *name; uint32_t size; int mode; const char *address, *path; uint8_t *data; char md5[33]; };

static struct item g_small[] =
{
  { "nuttx_audio.bin", 41000, 1, "0", "" },
  { "cb_fw_venus.bin", 4592, 3, "M", "cb_fw_venus.bin" },
  { "nuttx_ap.bin", 333000, 1, "0", "" },
  { "ota_installer_progress.bin", 5616, 3, "M", "ota/ota_installer_progress.bin" },
  { "images.bin", 12345, 3, "M", "/mnt/nand_resource/images.bin" },
  { "nuttx_bth.bin", 51200, 1, "0", "" },
  { "nuttx_apc1.bin", 51201, 1, "0", "" },
  { "smf.json", 23510, 2, "0x30FD0000,0x282FB000", "" },
  { "pil_algo_vad_demo.dll", 33432, 2, "0x2830B000", "" },
};
#define SMALL (int)(sizeof(g_small) / sizeof(g_small[0]))

static struct item *g_items = g_small;
static int g_count = SMALL;

static void digest(const void *data, uint32_t size, char text[33])
{
  uint8_t sum[16];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  CC_MD5(data, size, sum);
#pragma clang diagnostic pop
  for (int i = 0; i < 16; i++)
    snprintf(text + 2 * i, 3, "%02x", sum[i]);
}

static void fill(struct item *item, uint32_t seed)
{
  item->data = malloc(item->size);
  for (uint32_t i = 0; i < item->size; i++)
    item->data[i] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
  if (item->mode == 1)
    memset(item->data, 0xff, 4);
  digest(item->data, item->size, item->md5);
}

/* With white space, as a person might write it; stock's receiver and ours drop it. */
static char *package_info(bool manifest)
{
  size_t used = 0, room = 400 * (size_t)g_count + 10;
  char *text = malloc(room);
  bool first = true;
  used += (size_t)snprintf(text, room, "[");
  for (int i = 0; i < g_count; i++)
    if (!manifest || g_items[i].mode != 3)
      {
        used += (size_t)snprintf(text + used, room - used,
                                 manifest ? "%s{\"Name\":\"%s\",\"Size\":%u,\"Md5\":\"%s\",\"BurnMode\":%d,"
                                            "\"BurnAddr\":\"%s\",\"BurnPath\":\"%s\"}"
                                          : "%s\n  { \"Name\": \"%s\", \"Size\": %u, \"Md5\": \"%s\", \"BurnMode\": %d, "
                                            "\"BurnAddr\": \"%s\", \"BurnPath\": \"%s\" }",
                                 first ? "" : ",", g_items[i].name, g_items[i].size, g_items[i].md5, g_items[i].mode,
                                 g_items[i].address, g_items[i].path);
        first = false;
      }

  snprintf(text + used, room - used, "]");
  return text;
}

static void old_write(int part, const char *path, const void *data, uint32_t size)
{
  int error;
  void *file = lfs_box_old()->open(stock_fs(part), path, BOX_WR | BOX_CREAT | BOX_TRUNC, &error);
  CHECK(file);
  CHECK(lfs_box_old()->write(file, data, size) == (int)size);
  CHECK(!lfs_box_old()->close(file));
}

static bool old_same(int part, const char *path, const void *data, uint32_t size)
{
  int error;
  void *file = lfs_box_old()->open(stock_fs(part), path, BOX_RD, &error);
  if (!file)
    return false;
  uint8_t *got = malloc(size + 1);
  bool same = lfs_box_old()->read(file, got, size + 1) == (int)size && !memcmp(got, data, size);
  lfs_box_old()->close(file);
  free(got);
  return same;
}

static bool old_exists(int part, const char *path)
{
  bool folder;
  uint32_t size;
  return !lfs_box_old()->stat(stock_fs(part), path, &folder, &size);
}

static const char *resource_path(const struct item *item)
{
  return strncmp(item->path, "/mnt/nand_resource/", 19) ? item->path : item->path + 19;
}

static uint8_t g_user[300000];

/* Glasses as stock leaves them: factory bad blocks, all partitions formatted and used by stock's own code, a backup
 * package, both resource slots, user files. */
static void glasses(const uint32_t *bad, int bad_count)
{
  sim_blank();
  sim_power_on();
  host_files_reset();
  sim_violations = 0;
  sim_first_violation[0] = 0;
  for (int i = 0; i < bad_count; i++)
    sim_factory_bad(bad[i]);
  sim_poke(0x30188020, 0x4f544156);
  sim_poke(0x30188024, 0xffffffff);
  sim_poke(0x30188044, 0xffffffff);
  struct stock_boot boot = stock_boot();
  CHECK(boot.map_rebuilt && boot.formatted == 0x1f);

  lfs_box_old()->mkdir(stock_fs(STORAGE_DATA), "ota");
  lfs_box_old()->mkdir(stock_fs(STORAGE_DATA), "syslog");
  lfs_box_old()->mkdir(stock_fs(STORAGE_RESOURCE_A), "ota");
  lfs_box_old()->mkdir(stock_fs(STORAGE_RESOURCE_B), "ota");
  for (uint32_t i = 0; i < sizeof(g_user); i++)
    g_user[i] = (uint8_t)(i * 7 + i / 251);
  old_write(STORAGE_DATA, "memo.bin", g_user, sizeof(g_user));
  old_write(STORAGE_DATA, "syslog/ap.log", g_user, 5000);
  old_write(STORAGE_DATA, "ota/OtaRuntimeInfo.json", "{}", 2);
  old_write(STORAGE_FONT, "font.bin", g_user, 200000);
  for (int i = 0; i < g_count; i++)
    if (g_items[i].mode == 3)
      old_write(STORAGE_RESOURCE_A, resource_path(&g_items[i]), g_items[i].data, g_items[i].size);
    else
      old_write(STORAGE_BACKUP, g_items[i].name, g_items[i].data, g_items[i].size);
  char *manifest = package_info(true);
  old_write(STORAGE_BACKUP, "OtaFileInfo.json", manifest, (uint32_t)strlen(manifest));
  free(manifest);
  stock_shutdown();
  CHECK(!sim_violations);
}

static void power_cycle(void)
{
  stock_shutdown();
  sim_power_on();
  host_files_reset();
}

static const struct ota_stage_env g_env =
{ .battery_percent = 80, .language = "zh", .os_version = "1.0.4.12", .ota_version = "R8", .ota_mode = 2, .now_ms = 1000 };

static int g_asked;                      /* slices, in all runs */

/* Plays the phone. `spoil` damages the data of that many attempts of the AP image. */
static int transfer(int spoil)
{
  struct ota_stage_request ask;
  int result;
  while ((result = ota_stage_next(&ask)) == 1)
    {
      const struct item *item = g_items;
      while (strcmp(item->name, ask.name))
        item++;
      CHECK(ask.size <= OTA_STAGE_SLICE && ask.start + ask.size <= item->size);
      g_asked++;
      uint8_t *slice = malloc(ask.size);
      memcpy(slice, item->data + ask.start, ask.size);
      if (spoil && !strcmp(ask.name, "nuttx_ap.bin") && ask.start + ask.size == item->size)
        {
          slice[ask.size / 2] ^= 1;
          spoil--;
        }

      char name[64];
      snprintf(name, sizeof(name), "%s", ask.name);
      for (uint32_t done = 0; done < ask.size; )
        {
          uint32_t part = ask.size - done < 20003 ? ask.size - done : 20003;
          result = ota_stage_data(name, ask.start + done, slice + done, part);
          if (result)
            {
              free(slice);
              return result;
            }

          done += part;
        }

      free(slice);
    }

  return result;
}

static int stage_as(const struct ota_stage_env *env)
{
  char *info = package_info(false);
  int result = ota_stage_begin(info, strlen(info), env);
  free(info);
  if (!result)
    result = transfer(0);
  return result ? result : ota_stage_finish(61000);
}

static int stage(void) { return stage_as(&g_env); }

/* Another firmware in the same package, and back. */
static void swap_ap(void)
{
  static struct item other = { "nuttx_ap.bin", 300001, 1, "0", "" };
  if (!other.data)
    fill(&other, 4711);
  struct item now = g_items[2];
  g_items[2] = other;
  other = now;
}

static void restart(void)
{
  extern void ota_stage_test_forget(void);
  power_cycle();
#if BOOT_CODE(STORAGE_WRITES)
  ota_stage_test_forget();
#endif
  CHECK(!storage_mount());
}

static void check_untouched(void)
{
  CHECK(old_same(STORAGE_DATA, "memo.bin", g_user, sizeof(g_user)));
  CHECK(old_same(STORAGE_DATA, "syslog/ap.log", g_user, 5000));
}

static void check_staged(bool marker)
{
  for (int i = 0; i < g_count; i++)
    if (g_items[i].mode != 3)
      {
        char path[128];
        snprintf(path, sizeof(path), "ota/%s", g_items[i].name);
        CHECK(old_same(STORAGE_DATA, path, g_items[i].data, g_items[i].size));
      }

  char *manifest = package_info(true);
  CHECK(old_same(STORAGE_DATA, "ota/OtaFileInfo.json", manifest, (uint32_t)strlen(manifest)));
  free(manifest);
  static const char runtime[] =
    "{\"Language\":\"zh\",\"OsVersion\":\"1.0.4.12\",\"OtaVersion\":\"R8\",\"OtaMode\":2,\"OtaTransferResultCode\":0,"
    "\"OtaInstallResultCode\":-1,\"OtaInstallResultCodeString\":\"pending\",\"OtaTransferStartTimestampMs\":1000,"
    "\"OtaTransferDurationMs\":60000,\"OtaInstallStartTimestampMs\":0,\"OtaInstallDurationMs\":0}";
  CHECK(old_same(STORAGE_DATA, "ota/OtaRuntimeInfo.json", runtime, sizeof(runtime) - 1));
  CHECK(old_exists(STORAGE_DATA, "ota/OtaNandResourceUpdate.json") == marker);
  CHECK(!old_exists(STORAGE_DATA, "ota/.OtaFileInfo.json.new") && !old_exists(STORAGE_DATA, "ota/.scrub"));
}

static int g_resets;
static uint32_t g_reset_mode, g_reset_parameter;

/* Comes back, which the real one does not: what it found is what the second stage would see. */
static void fake_reset(void)
{
  g_resets++;
  g_reset_mode = sim_peek(0x40080038);
  g_reset_parameter = sim_peek(0x20100400);
}

/* ---------------------------------------------------------------------------------------------- tests --- */

static void test_start(void)
{
  struct storage_status status;
  struct sim_config normal = sim_config;
  static const uint32_t bad[] = { 5, 300 };
  g_test = "start";
  glasses(bad, 2);
  sim_clock_bits = 0;

  static const struct { uint32_t first, last, expect; } windows[] =
  { { 4, 6, 5 }, { 2, 2, 2 }, { 2, 3, 3 }, { 3, 4, 3 }, { 5, 6, 6 }, { 9, 9, 9 }, { 2, 9, 6 } };
  for (size_t i = 0; i < sizeof(windows) / sizeof(windows[0]); i++)
    {
      sim_config.delay_first = windows[i].first;
      sim_config.delay_last = windows[i].last;
      power_cycle();
      CHECK(!storage_init());
      storage_get_status(&status);
      CHECK(status.slow == !STORAGE_FAST_CLOCK && status.sample_delay == (STORAGE_FAST_CLOCK ? windows[i].expect : 4));
      CHECK(status.map == STORAGE_MAP_LOADED && status.map_slot == 0 && status.bad_blocks == 2);
    }

  for (int depth = 2; depth <= 31; depth += depth < 8 ? 1 : 7)
    {
      sim_config.tx_depth = depth;
      power_cycle();
      CHECK(!storage_init());
    }

  sim_config = normal;
  sim_config.starts_asleep = true;
  power_cycle();
  CHECK(!storage_init());
  CHECK(!storage_sleep());
  uint8_t page[STORAGE_PAGE_SIZE];
  CHECK(!storage_read(STORAGE_DATA, 0, 1, page));
  CHECK(!sim_violations);

  sim_config = normal;
  sim_config.no_pll = true;                         /* the fast source is not running */
  power_cycle();
  CHECK(!storage_init());
  storage_get_status(&status);
  CHECK(status.slow && status.map == STORAGE_MAP_LOADED && !!status.timeouts == STORAGE_FAST_CLOCK);

  sim_config = normal;
  sim_config.delay_first = 12;                      /* no delay works at speed */
  sim_config.delay_last = 12;
  power_cycle();
  CHECK(!storage_init());
  storage_get_status(&status);
  CHECK(status.slow && status.map == STORAGE_MAP_LOADED);

  sim_config = normal;
  sim_config.flip_fast_quad = 1;                    /* ID reads work at speed, data does not: the table tells */
  power_cycle();
  CHECK(!storage_init());
  storage_get_status(&status);
  CHECK(status.slow && status.map == STORAGE_MAP_LOADED);

  sim_config = normal;
  sim_config.dead = true;
  power_cycle();
  CHECK(storage_init() == -ENODEV);
  CHECK(storage_read(STORAGE_DATA, 0, 1, page) < 0);
  sim_config = normal;
  CHECK(sim_programs && !host_open_files);
  CHECK(sim_clock_bits == (STORAGE_FAST_CLOCK ? 0x00100000 : 0));     /* on the slow clock no source is ever selected */
}

static void test_map(void)
{
  struct storage_status status;
  g_test = "map";

  /* What stock 1.0.4.12 itself wrote in the emulator on a chip without bad blocks, at its first start: sequence 1, this checksum. */
  sim_blank();
  sim_power_on();
  host_files_reset();
  CHECK(stock_boot().map_rebuilt);
  uint32_t head[4];
  memcpy(head, stock_map(), sizeof(head));
  CHECK(head[0] == 0x4e414e44 && head[1] == 2 && head[2] == 1 && head[3] == 0x1258a667);
  power_cycle();
  CHECK(!storage_init());
  storage_get_status(&status);
  CHECK(status.map == STORAGE_MAP_LOADED && status.map_seq == 1 && !memcmp(host_map(), stock_map(), 4096));

  for (int round = 0; round < 12; round++)
    {
      uint32_t bad[9];
      for (int i = 0; i < 9; i++)
        bad[i] = 1 + (uint32_t)(round * 7919 + i * 104729) % 1023;
      if (round % 3 == 0)
        bad[0] = 0x3f6, bad[1] = 0x3ec, bad[2] = 0xa1;      /* first spares and a first block */
      sim_blank();
      sim_power_on();
      host_files_reset();
      for (int i = 0; i < 9; i++)
        sim_factory_bad(bad[i]);
      uint32_t programs = sim_programs;
      CHECK(!storage_init());
      storage_get_status(&status);
      CHECK(status.map == STORAGE_MAP_REBUILT && sim_programs == programs);
      CHECK(storage_data_writable(true) == -EROFS);
      uint8_t ours[4096];
      memcpy(ours, host_map(), sizeof(ours));
      CHECK(stock_boot().map_rebuilt);
      CHECK(!memcmp(ours, stock_map(), 8) && !memcmp(ours + 16, stock_map() + 16, 4096 - 16));
      power_cycle();
      CHECK(!storage_init());
      storage_get_status(&status);
      CHECK(status.map == STORAGE_MAP_LOADED && !memcmp(host_map(), stock_map(), 4096));
    }

  CHECK(!sim_violations);
}

static void test_read(void)
{
  struct ota_package_report report;
  static const uint32_t bad[] = { 5, 0xa1, 300, 600, 1000 };
  g_test = "read";
  glasses(bad, 5);
  uint64_t before = sim_digest(0, 1024);
  uint32_t programs = sim_programs, erases = sim_erases;
  power_cycle();
  CHECK(!storage_mount());
  CHECK(host_protected());
  uint8_t got[70000];
  int fd = host_open("/mnt/nand_data/memo.bin", O_RDONLY);
  CHECK(fd > 0);
  for (uint32_t at = 0; at < sizeof(g_user); at += 60000)
    CHECK(host_read(fd, got, 60000) == 60000 && !memcmp(got, g_user + at, 60000));
  CHECK(!host_close(fd));
  for (int i = 0; i < g_count; i++)
    if (g_items[i].mode == 3)
      {
        char path[128];
        snprintf(path, sizeof(path), "/mnt/nand_resource/%s", resource_path(&g_items[i]));
        fd = host_open(path, O_RDONLY);
        CHECK(fd > 0 && host_read(fd, got, sizeof(got)) == (ssize_t)g_items[i].size);
        CHECK(!memcmp(got, g_items[i].data, g_items[i].size) && !host_close(fd));
      }

  CHECK(backup_ok(&report) && report.full && report.files == report.good && report.files == 6);
  for (int i = 0; i < g_count; i++)
    if (!strcmp(g_items[i].name, "nuttx_ap.bin"))
      CHECK(!strcmp(report.ap_md5, g_items[i].md5));
  CHECK(!ota_stage_staged_ok(&report) && !strcmp(report.problem, "OtaFileInfo.json: missing or unreadable"));
  CHECK(sim_digest(0, 1024) == before && sim_programs == programs && sim_erases == erases && !sim_violations);

  /* slot B active: the mount points change places */
  sim_poke(0x30188044, 0x5a5a5a5a);
  CHECK(storage_active_resource_slot() == 1 && !strcmp(storage_part_path(STORAGE_RESOURCE_B), "/mnt/nand_resource"));
  sim_poke(0x30188044, 0xffffffff);
}

/* Every way the backup can be short of what a rollback needs. */
static void test_backup(void)
{
  struct ota_package_report report;
  g_test = "backup";
  for (int kind = 0; kind < 8; kind++)
    {
      glasses(NULL, 0);
      stock_boot();
      void *fs = stock_fs(STORAGE_BACKUP);
      uint8_t *half = malloc(g_items[2].size);
      memcpy(half, g_items[2].data, g_items[2].size);
      half[1000] ^= 0x40;
      switch (kind)
        {
          case 0: lfs_box_old()->remove(fs, "OtaFileInfo.json"); break;
          case 1: lfs_box_old()->remove(fs, "nuttx_bth.bin"); break;
          case 2: old_write(STORAGE_BACKUP, "nuttx_ap.bin", g_items[2].data, g_items[2].size - 1); break;
          case 3: old_write(STORAGE_BACKUP, "nuttx_ap.bin", half, g_items[2].size); break;
          case 4: old_write(STORAGE_BACKUP, "OtaFileInfo.json", "[{\"Name\":", 9); break;
          case 5: old_write(STORAGE_BACKUP, "OtaFileInfo.json", "[]", 2); break;
          case 6: half[0] = 0, half[1000] ^= 0x40; digest(half, g_items[2].size, report.ap_md5); break;
          case 7: break;
        }

      stock_shutdown();
      if (kind == 7)                                /* one page of the file system is beyond ECC */
        sim_age_page(0xf1, 0, SIM_TORN);
      power_cycle();
      storage_mount();
      bool ok = backup_ok(&report);
      static const char *const problems[] =
      { "OtaFileInfo.json: missing or unreadable", "nuttx_bth.bin: missing", "nuttx_ap.bin: wrong size",
        "nuttx_ap.bin: wrong MD5", "package list: bad entry", "package list: bad entry", "", "/mnt/nand_ota: page beyond ECC" };
      CHECK(ok == (kind == 6));
      CHECK(!strcmp(report.problem, problems[kind]));
      free(half);
    }

  CHECK(!sim_violations);
}

#if BOOT_CODE(STORAGE_WRITES)

static void test_stage(void)
{
  struct ota_package_report report;
  static const uint32_t bad[] = { 5, 300, 600, 0x3ec };
  static int resets;
  g_test = "stage";
  for (int standby = 0; standby < 2; standby++)
    {
      glasses(bad, 4);
      if (standby)                                  /* the resources are only in the other slot: marker needed */
        sim_poke(0x30188044, 0x5a5a5a5a);
      uint64_t block0 = sim_digest(0, 1), others = sim_digest(1, 0x1d0), spares = sim_digest(0x3ec, 20);
      for (int again = 0; again < 2; again++)       /* the second run replaces a complete package */
        {
          power_cycle();
          CHECK(!storage_mount());
          CHECK(stage() == 0);
          CHECK(host_protected() && ota_stage_staged_ok(&report) && report.full);
          CHECK(sim_digest(0, 1) == block0 && sim_digest(1, 0x1d0) == others && sim_digest(0x3ec, 20) == spares);
          struct stock_boot boot = stock_boot();
          CHECK(!boot.map_rebuilt && !boot.formatted);
          check_staged(standby);
          check_untouched();
          stock_shutdown();
        }

      power_cycle();
      CHECK(!storage_mount() && !ota_stage_clear() && !ota_stage_staged_ok(&report));
      CHECK(!stock_boot().formatted && old_exists(STORAGE_DATA, "ota/OtaRuntimeInfo.json"));
      CHECK(!old_exists(STORAGE_DATA, "ota/nuttx_ap.bin"));
      stock_shutdown();
      CHECK(!sim_violations);
    }

  (void)resets;
}

static void test_recovery_request(void)
{
  g_test = "recovery request";
  g_resets = 0;
  glasses(NULL, 0);
  power_cycle();
  CHECK(!storage_mount());
  CHECK(ota_stage_enter_recovery(80, fake_reset) == -ENODATA && !g_resets && !sim_peek(0x40080038));
  CHECK(!stage());
  if (!g_stuck)                                     /* whose block says RBK!, and who goes on: test_stuck */
    {
      sim_poke(0x30188024, STORAGE_VALIDATION_PENDING);
      CHECK(ota_stage_enter_recovery(80, fake_reset) == -EBUSY && !g_resets);
    }

  sim_poke(0x30188024, 0xffffffff);
  sim_poke(0x40080038, 0x1003);
  sim_poke(0x20100400, 0x40);
  for (int level = -1; level < OTA_STAGE_MIN_BATTERY; level++)      /* enough when the transfer began, and no longer */
    {
      uint64_t all = sim_digest(0, 1024);
      CHECK(ota_stage_enter_recovery(level, fake_reset) == -EAGAIN && !g_resets && sim_digest(0, 1024) == all);
      CHECK(!strcmp(ota_stage_problem(), level < 0 ? "battery: unknown" : "battery: too low"));
      CHECK(sim_peek(0x40080038) == 0x1003 && sim_peek(0x20100400) == 0x40);
    }

  CHECK(ota_stage_enter_recovery(OTA_STAGE_MIN_BATTERY, fake_reset) == -EIO && g_resets == 1);      /* "returned" */
  CHECK(g_reset_mode == 0x811000 && !g_reset_parameter && !sim_violations);
  CHECK(sim_peek(0x40080038) == 0x1003 && sim_peek(0x20100400) == 0x40);    /* the next reset is an ordinary one */
}

/* A package that waits, as ota_stage_enter_recovery() leaves it: the next run, after a restart too, asks only for what is not there or not right. */
static void test_kept(void)
{
  struct ota_package_report report;
  g_test = "kept package";
  for (int kind = 0; kind < 9; kind++)
    {
      glasses(NULL, 0);
      if (kind == 1)
        sim_poke(0x30188044, 0x5a5a5a5a);           /* with the marker for the other resource slot */
      restart();
      uint64_t others = sim_digest(0, 0x1d1);
      CHECK(!stage() && ota_stage_enter_recovery(OTA_STAGE_MIN_BATTERY - 1, fake_reset) == -EAGAIN);
      CHECK(!stock_boot().formatted);               /* the old firmware and the recovery find the package as ever */
      check_staged(kind == 1);
      int asked = 0;
      uint8_t *half = malloc(g_items[6].size);
      memcpy(half, g_items[6].data, g_items[6].size);
      half[777] ^= 4;
      switch (kind)
        {
          case 2: old_write(STORAGE_DATA, "ota/nuttx_apc1.bin", half, g_items[6].size), asked = 2; break;
          case 3: old_write(STORAGE_DATA, "ota/nuttx_apc1.bin", g_items[6].data, g_items[6].size - 1), asked = 2; break;
          case 4: lfs_box_old()->remove(stock_fs(STORAGE_DATA), "ota/nuttx_apc1.bin"), asked = 2; break;
          case 5:                                   /* what else lies there goes, also under the name of a file that stays */
            old_write(STORAGE_DATA, "ota/nuttx_ota.bin", half, 4000);
            CHECK(!lfs_box_old()->mkdir(stock_fs(STORAGE_DATA), "ota/x"));
            old_write(STORAGE_DATA, "ota/x/nuttx_ap.bin", half, 4000);
            break;
          case 6: swap_ap(), asked = 6; break;      /* another firmware: the AP alone */
          case 7: lfs_box_old()->remove(stock_fs(STORAGE_DATA), "ota/OtaFileInfo.json"); break;      /* as after a power cut */
          case 8: break;
        }

      free(half);
      stock_shutdown();
      restart();
      if (kind == 8)                                /* one page of a file is beyond ECC since */
        {
          uint32_t block = sim_find_block(0x1e0, 3, g_items[2].data + 2048 * 3);
          CHECK(block);
          sim_age_page(block, 3, SIM_TORN);
          asked = 7;
          restart();
        }

      CHECK(ota_stage_staged_ok(&report) == (kind < 2 || kind == 5 || kind == 6));
      if (kind == 0)                                /* still not charged: nothing is touched */
        {
          struct ota_stage_env low = g_env;
          uint64_t all = sim_digest(0, 1024);
          low.battery_percent = OTA_STAGE_MIN_BATTERY - 1;
          CHECK(stage_as(&low) == -EAGAIN && sim_digest(0, 1024) == all && ota_stage_staged_ok(&report));
        }

      g_asked = g_resets = 0;
      CHECK(!stage());
      if (g_asked != asked)
        fprintf(stderr, "kind %d: %d slices asked for, expected %d\n", kind, g_asked, asked);
      CHECK(g_asked == asked && ota_stage_staged_ok(&report) && report.full && host_protected() && !host_open_files);
      CHECK(sim_digest(0, 0x1d1) == others);
      CHECK(ota_stage_enter_recovery(OTA_STAGE_MIN_BATTERY, fake_reset) == -EIO && g_resets == 1);
      struct stock_boot boot = stock_boot();
      CHECK(!boot.map_rebuilt && !boot.formatted);
      check_staged(kind == 1);
      CHECK(!old_exists(STORAGE_DATA, "ota/nuttx_ota.bin") && !old_exists(STORAGE_DATA, "ota/x"));
      check_untouched();
      stock_shutdown();
      if (kind == 6)
        swap_ap();
      CHECK(!sim_violations);
    }
}

static void expect_refusal(const char *info, const struct ota_stage_env *env, int error)
{
  uint64_t before = sim_digest(0, 1024);
  int result = ota_stage_begin(info, strlen(info), env);
  if (result != error)
    fprintf(stderr, "got %d (%s), expected %d for %.80s\n", result, ota_stage_problem(), error, info);
  CHECK(result == error && ota_stage_problem()[0]);
  CHECK(sim_digest(0, 1024) == before && host_protected() && !host_open_files);
  struct ota_stage_request ask;
  CHECK(ota_stage_next(&ask) == -EPERM && ota_stage_finish(0) == -EPERM);
}

static char *replaced(const char *text, const char *from, const char *to)
{
  const char *at = strstr(text, from);
  CHECK(at);
  size_t room = strlen(text) + strlen(to) + 1;
  char *out = malloc(room);
  snprintf(out, room, "%.*s%s%s", (int)(at - text), text, to, at + strlen(from));
  return out;
}

static void test_refusals(void)
{
  g_test = "refusals";
  glasses(NULL, 0);
  power_cycle();
  CHECK(!storage_mount());
  char *info = package_info(false);
  struct ota_stage_env env = g_env;

  env.battery_percent = -1;
  expect_refusal(info, &env, -EAGAIN);
  env.battery_percent = OTA_STAGE_MIN_BATTERY - 1;
  expect_refusal(info, &env, -EAGAIN);
  env = g_env;
  sim_poke(0x30188024, STORAGE_VALIDATION_PENDING);
  expect_refusal(info, &env, -EBUSY);
  sim_poke(0x30188024, 0xffffffff);

  static const struct { const char *from, *to; } edits[] =
  {
    { "nuttx_apc1.bin", "nuttx_ota.bin" },          /* the recovery itself */
    { "nuttx_apc1.bin", "bootloader.bin" },
    { "nuttx_apc1.bin", "../nuttx_ap.bin" },
    { "smf.json", "OtaFileInfo.json" },
    { "smf.json", "nuttx_ap.bin" },                 /* twice */
    { "0x30FD0000,", "0x30FFC000," },               /* factory data */
    { "0x30FD0000,", "0x30188000," },               /* recovery flags */
    { "0x30FD0000,", "0x30FDFFFF," },               /* runs into what follows the audio partition */
    { "0x282FB000", "0x283FFFFF" },
    { "0x2830B000", "0x283FE000" },                 /* 48 bytes of the factory, without which the recovery refuses the rollback */
    { "0x2830B000", "0x283FC000" },                 /* ends behind them */
    { "0x2830B000", "0x28000000" },                 /* free by its size, but not a place the recovery knows for this file */
    { "0x282FB000", "0x2830B000" },
    { "\"pil_algo_vad_demo.dll\"", "\"other.bin\"" },
    { "\"Size\": 33432", "\"Size\": 995329" },      /* one byte more than there is room in front of them */
    { "\"Size\": 23510", "\"Size\": 32769" },
    { "\"Size\": 51200", "\"Size\": 1572865" },     /* nuttx_bth.bin */
    { "\"Size\": 51201", "\"Size\": 2097153" },
    { "\"Size\": 41000", "\"Size\": 1900545" },
    { "0x30FD0000,", "0x30FD0000," "x" },
    { "\"Size\": 333000", "\"Size\": 10420225" },   /* larger than the AP partition */
    { "\"Size\": 333000", "\"Size\": -1" },
    { "\"Size\": 333000", "\"Size\": 3e5" },
    { "\"Size\": 333000", "\"Size\": 99999999999999999999" },
    { "\"BurnMode\": 1", "\"BurnMode\": 4" },
    { "\"BurnPath\": \"cb_fw_venus.bin\"", "\"BurnPath\": \"../x\"" },
    { "\"BurnPath\": \"cb_fw_venus.bin\"", "\"BurnPath\": \"/etc/x\"" },
    { "\"BurnPath\": \"cb_fw_venus.bin\"", "\"BurnPath\": \"\"" },
    { "\"nuttx_ap.bin\"", "\"nuttx_ap.bin\\n\"" },
    { "nuttx_ap.bin", "nuttx_xx.bin" },
    { "]", "" },
    { "[", "" },
  };
  for (size_t i = 0; i < sizeof(edits) / sizeof(edits[0]); i++)
    {
      char *changed = replaced(info, edits[i].from, edits[i].to);
      expect_refusal(changed, &env, -EINVAL);
      free(changed);
    }

  static const struct { const char *from, *to; } largest[] =
  {
    { "\"Size\": 33432", "\"Size\": 995328" },
    { "\"Size\": 23510", "\"Size\": 32768" },
    { "\"Size\": 51200", "\"Size\": 1572864" },
  };
  for (size_t i = 0; i < sizeof(largest) / sizeof(largest[0]); i++)
    {
      char *changed = replaced(info, largest[i].from, largest[i].to);
      CHECK(!ota_stage_begin(changed, strlen(changed), &env) && !ota_stage_clear());
      free(changed);
    }

  expect_refusal("", &env, -EINVAL);
  expect_refusal("[]", &env, -EINVAL);
  expect_refusal("{\"Files\":[],\"PackageType\":\"zip\"}", &env, -EINVAL);

  char *changed = replaced(info, "cb_fw_venus.bin\", \"Size\": 4592", "cb_fw_venus.bin\", \"Size\": 4593");
  expect_refusal(changed, &env, -ENOTSUP);          /* a resource the glasses do not hold */
  free(changed);

  /* random damage to the list must be refused or lead to a run, never to a crash (ASan, UBSan) */
  uint32_t seed = 1;
  size_t size = strlen(info);
  char *copy = malloc(size);
  for (int i = 0; i < 4000; i++)
    {
      memcpy(copy, info, size);
      for (int n = 0; n < 1 + i % 4; n++)
        {
          seed = seed * 1103515245 + 12345;
          copy[seed / 7 % size] = (char)(seed >> 20);
        }

      sim_poke(0x30188024, STORAGE_VALIDATION_PENDING);     /* so that nothing ever starts */
      CHECK(ota_stage_begin(copy, i % 5 ? size : seed % size, &env) < 0);
    }

  free(copy);
  sim_poke(0x30188024, 0xffffffff);

  /* {"Files":[...]} as newer phone versions send it */
  size_t room = size + 100;
  char *wrapped = malloc(room);
  snprintf(wrapped, room, "{\"PackageInfoVersion\":2,\"PackageType\":\"files\",\"Files\":%s,\"More\":{\"a\":[1,{}]}}", info);
  CHECK(!ota_stage_begin(wrapped, strlen(wrapped), &env) && !transfer(0) && !ota_stage_finish(61000));
  CHECK(!stock_boot().formatted);
  check_staged(false);
  stock_shutdown();
  free(wrapped);

  /* no backup: refused unless asked for */
  glasses(NULL, 0);
  stock_boot();
  lfs_box_old()->remove(stock_fs(STORAGE_BACKUP), "nuttx_ap.bin");
  stock_shutdown();
  power_cycle();
  CHECK(!storage_mount());
  expect_refusal(info, &env, -ENODATA);
  env.without_backup = true;
  CHECK(!ota_stage_begin(info, size, &env) && !transfer(0) && !ota_stage_finish(0));

  /* nand_data nearly full */
  glasses(NULL, 0);
  stock_boot();
  uint8_t *big = calloc(1, 131000);
  for (int i = 0; i < 514; i++)
    {
      char path[32];
      snprintf(path, sizeof(path), "syslog/%d", i);
      old_write(STORAGE_DATA, path, big, 131000);
    }

  free(big);
  stock_shutdown();
  power_cycle();
  CHECK(!storage_mount());
  expect_refusal(info, &env, -ENOSPC);
  free(info);
  CHECK(!sim_violations);
}

static void test_transfer_errors(void)
{
  struct ota_stage_request ask;
  g_test = "transfer errors";
  glasses(NULL, 0);
  power_cycle();
  CHECK(!storage_mount());
  char *info = package_info(false);

  CHECK(!ota_stage_begin(info, strlen(info), &g_env));
  CHECK(ota_stage_begin(info, strlen(info), &g_env) == -EBUSY);
  CHECK(ota_stage_next(&ask) == 1 && !strcmp(ask.name, "nuttx_audio.bin") && !ask.start && ask.size == 41000);
  CHECK(ota_stage_data("nuttx_ap.bin", 0, g_user, 100) == -ESTALE);
  CHECK(ota_stage_data("nuttx_audio.bin", 1, g_user, 100) == -ESTALE);
  CHECK(ota_stage_data("nuttx_audio.bin", 0, g_user, 41001) == -ESTALE);
  CHECK(ota_stage_data("nuttx_audio.bin", 0, g_user, 0) == -ESTALE);
  CHECK(ota_stage_finish(0) == -EPERM);
  CHECK(ota_stage_enter_recovery(80, fake_reset) == -EBUSY);
  CHECK(!transfer(2));                              /* the AP fails twice and arrives the third time */
  CHECK(!ota_stage_finish(61000));
  CHECK(!stock_boot().formatted);
  check_staged(false);
  stock_shutdown();

  swap_ap();                                        /* the AP of the last run would not come again */
  free(info);
  info = package_info(false);
  CHECK(!ota_stage_begin(info, strlen(info), &g_env));
  CHECK(transfer(3) == -EBADMSG && !strcmp(ota_stage_problem(), "nuttx_ap.bin: wrong MD5"));
  CHECK(ota_stage_next(&ask) == -EPERM && host_protected() && !host_open_files);
  CHECK(!stock_boot().formatted && !old_exists(STORAGE_DATA, "ota/OtaFileInfo.json"));
  CHECK(!old_exists(STORAGE_DATA, "ota/nuttx_audio.bin"));
  check_untouched();
  stock_shutdown();

  swap_ap();

  /* an image without the head the recovery asks for, MD5 right */
  uint8_t first = g_items[2].data[0];
  g_items[2].data[0] = 0;
  digest(g_items[2].data, g_items[2].size, g_items[2].md5);
  char *wrong = package_info(false);
  CHECK(!ota_stage_begin(wrong, strlen(wrong), &g_env) && transfer(0) == -EBADMSG);
  g_items[2].data[0] = first;
  digest(g_items[2].data, g_items[2].size, g_items[2].md5);
  free(wrong);
  free(info);
  CHECK(!sim_violations);
}

static uint32_t g_used[64];              /* blocks of nand_data that a staging run writes */
static int g_used_count;

static void find_used(void)
{
  glasses(NULL, 0);
  power_cycle();
  CHECK(!storage_mount());
  memset(sim_touched, 0, sizeof(sim_touched));
  CHECK(!stage());
  g_used_count = 0;
  for (uint32_t block = 0; block < 1024; block++)
    if (sim_touched[block] && g_used_count < 64)
      g_used[g_used_count++] = block;
}

/* Blocks that die while we write: at the first page, in the middle, at the erase. */
static void test_worn_blocks(void)
{
  struct storage_status status;
  int remaps = 0;
  find_used();
  g_test = "worn blocks";
  for (int kind = 0; kind < 4; kind++)
    for (int n = 0; n < g_used_count; n++)
      {
        uint32_t block = g_used[n];
        glasses(NULL, 0);
        uint64_t others = sim_digest(1, 0x1d0);
        if (kind < 3)
          sim_fail_program(block, (int[]){ 0, 1, 30 }[kind]);
        if (kind == 3)
          sim_fail_erase(block, true);
        power_cycle();
        CHECK(!storage_mount() && !stage());
        storage_get_status(&status);
        CHECK(status.remapped == status.spares_used[1] && !status.spares_used[0]);
        remaps += (int)status.remapped;
        CHECK(sim_digest(1, 0x1d0) == others);
        struct stock_boot boot = stock_boot();
        CHECK(!boot.map_rebuilt && !boot.formatted && stock_map_slot() == status.remapped);
        CHECK(!memcmp(host_map(), stock_map(), 4096));
        check_staged(false);
        check_untouched();
        stock_shutdown();
        CHECK(!sim_violations);
      }

  printf("  %-32s %d blocks in use, %d remapped in %d runs\n", "", g_used_count, remaps, 4 * g_used_count);
  CHECK(remaps >= 2 * g_used_count);

  /* more than the pool can replace: an error, and the old contents are still there */
  glasses(NULL, 0);
  for (uint32_t block = 0x1e0; block < 0x3ec; block++)
    sim_fail_program(block, 0);
  for (uint32_t block = 0x3ec; block < 0x3f6; block += 2)
    sim_fail_erase(block, true);
  power_cycle();
  CHECK(!storage_mount() && stage() < 0);
  storage_get_status(&status);
  CHECK(status.spares_used[1] && !status.spares_used[0]);
  struct stock_boot boot = stock_boot();
  CHECK(!boot.map_rebuilt && !(boot.formatted & ~(1 << STORAGE_DATA)));
  CHECK(!old_exists(STORAGE_DATA, "ota/OtaFileInfo.json"));
  stock_shutdown();

  /* dying spares on the way */
  glasses(NULL, 0);
  sim_fail_program(g_used[g_used_count / 2], 3);
  sim_fail_erase(0x3ec, true);
  sim_fail_program(0x3ed, 2);
  power_cycle();
  CHECK(!storage_mount() && !stage());
  boot = stock_boot();
  CHECK(!boot.map_rebuilt && !boot.formatted);
  check_staged(false);
  check_untouched();
  stock_shutdown();
  CHECK(!sim_violations);
}

static int g_wiped_by_stock;
static bool g_older;                     /* the folder held a complete package with another AP before the run */

/* After the cut: what does the recovery see, and can we go on? */
static int after_cut(void)
{
  struct ota_package_report report;
  int child, status;

  fflush(NULL);
  if (!(child = fork()))
    {
      limit(60, g_limit_where);
      struct stock_boot boot = stock_boot();
      CHECK(!boot.map_rebuilt && !(boot.formatted & ~(1 << STORAGE_DATA)));
      for (int i = 0; i < g_count; i++)
        if (g_items[i].mode != 3)
          CHECK(old_same(STORAGE_BACKUP, g_items[i].name, g_items[i].data, g_items[i].size));
      if (boot.formatted)
        _exit(2);
      check_untouched();
      if (old_exists(STORAGE_DATA, "ota/OtaFileInfo.json"))
        {
          char *manifest = package_info(true);
          if (g_older && !old_same(STORAGE_DATA, "ota/OtaFileInfo.json", manifest, (uint32_t)strlen(manifest)))
            swap_ap();                              /* not yet taken away */
          free(manifest);
          check_staged(false);                      /* a manifest only ever names a complete package */
        }

      _exit(0);
    }

  waitpid(child, &status, 0);
  if (!WIFEXITED(status) || WEXITSTATUS(status) == 1)
    _exit(1);
  int wiped = WEXITSTATUS(status) == 2;

  sim_power_on();
  host_files_reset();
  CHECK(!storage_mount());
  if (ota_stage_staged_ok(&report))
    CHECK(report.full);
  CHECK(!stage());
  struct stock_boot boot = stock_boot();
  CHECK(!boot.map_rebuilt && !boot.formatted);      /* whatever the cut left behind is gone */
  check_staged(false);
  check_untouched();
  CHECK(!sim_violations);
  return wiped;
}

static void cut_everywhere(const char *name, void (*wear)(void), uint32_t step)
{
  g_test = name;
  glasses(NULL, 0);
  if (wear)
    wear();
  power_cycle();
  CHECK(!storage_mount());
  uint32_t before = sim_programs + sim_erases;
  CHECK(!stage());
  uint32_t total = sim_programs + sim_erases - before;

  glasses(NULL, 0);
  if (wear)
    wear();
  power_cycle();
  fflush(NULL);
  int cuts = 0, wiped = 0, status;
  uint32_t last = 0;
  for (uint32_t at = 1; at <= total; at += step)
    for (int kind = 0; kind < CUT_KINDS; kind++, cuts++)
      {
        pid_t child = fork();                       /* one at a time: the Mac is shared */
        if (!child)
          {
            limit(60, at * 10 + (uint32_t)kind);
            CHECK(!storage_mount());
            sim_cut_kind = kind;
            if (!setjmp(sim_cut_jump))
              {
                sim_cut_at = at;
                stage();
                CHECK(!"the cut did not happen");
              }

            sim_cut_at = 0;
            /* the run in RAM is gone: a fresh process image stands for the reboot */
            extern void ota_stage_test_forget(void);
            ota_stage_test_forget();
            _exit(after_cut() ? 2 : 0);
          }

        CHECK(child > 0 && waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) != 1);
        wiped += WEXITSTATUS(status) == 2;
        if (at >= last + 100)
          {
            last = at;
            printf("    %s: %u of %u operations\n", name, at, total);
          }
      }

  g_wiped_by_stock += wiped;
  g_checks += cuts;
  printf("  %-32s %u chip operations, %d cuts; stock would have wiped nand_data after %d of them\n",
         name, total, cuts, wiped);
}

static void wear_program(void)
{
  sim_fail_program(g_used[0], 5);
  sim_fail_program(g_used[g_used_count / 2], 7);
}

static void wear_erase(void)
{
  sim_fail_erase(g_used[g_used_count / 2], true);
  sim_fail_program(0x3ec, 10);
}

/* The same package waits in the folder; nothing of it is asked for. */
static void wait_same(void)
{
  restart();
  CHECK(!stage());
  stock_shutdown();
}

static void wait_older(void)
{
  swap_ap();
  wait_same();
  swap_ap();
}

#endif /* BOOT_CODE(STORAGE_WRITES) */

/* ------------------------------------------------------------------------------------------- receiver --- */

/* The app's installer (lens-native, GlassesKit/OTA/OTAInstaller.swift) as far as the glasses can tell: the same questions in
 * the same order, the same checks on every answer, the same envelope with an empty field 4. */
enum { APP_VERSION = 1, APP_BATTERY, APP_SPACE, APP_START, APP_OTA_VERSION, APP_LIST, APP_SLICE, APP_PROGRESS, APP_INSTALLING,
       APP_FAILED, APP_IDLE };

static struct
{
  int step;                              /* number of the question that waits for its answer, 0 = transfer runs, -1 = over */
  int slices, repeats, installing, failed, progress;
  uint32_t served;
  char last[800], end[200], first[400], backup[80];        /* first: the answer to kind 1 */
  uint64_t heard_ns, silence_ns;
  int silent_from, silent_for;           /* slices the phone swallows */
  int spoil, shorten, twice;
  char *list;
  const char *version;
} g_app;

static int g_battery;
static bool g_busy;
static int g_shown[8];

static void app_send(int kind, const char *json, const void *data, uint32_t size)
{
  size_t length = strlen(json), used = 0;
  uint8_t *message = malloc(length + size + 24);
  message[used++] = 8, message[used++] = 1, message[used++] = 0x10, message[used++] = (uint8_t)kind;
  for (int field = 0; field < 2; field++)
    {
      uint32_t count = field ? size : (uint32_t)length, left = count;
      message[used++] = field ? 0x22 : 0x1a;
      for (; left > 127; left >>= 7)
        message[used++] = (uint8_t)(left | 0x80);
      message[used++] = (uint8_t)left;
      if (count)
        memcpy(message + used, field ? data : json, count);
      used += count;
    }

  uint8_t *exact = malloc(used);                    /* so that a read beyond the end is seen */
  memcpy(exact, message, used);
  ota_receive_message(exact, used);
  free(exact);
  free(message);
}

static uint32_t app_number(const char *name)
{
  char key[32];
  snprintf(key, sizeof(key), "\"%s\":", name);
  const char *at = strstr(g_app.last, key);
  CHECK(at);
  return (uint32_t)strtoul(at + strlen(key), NULL, 10);
}

static void app_over(const char *why)
{
  g_app.step = -1;
  snprintf(g_app.end, sizeof(g_app.end), "%s", why);
}

static void app_next(void)
{
  static const int order[] = { APP_VERSION, APP_BATTERY, APP_SPACE, APP_IDLE, APP_START };
  char json[64] = "";
  if (order[g_app.step - 1] == APP_SPACE)
    snprintf(json, sizeof(json), "{\"OtaSize\":%u}", 300000);
  else if (order[g_app.step - 1] == APP_START)
    snprintf(json, sizeof(json), "{\"Mode\":2}");
  app_send(order[g_app.step - 1], json, NULL, 0);
}

static void app_slice(void)
{
  char name[64];
  CHECK(sscanf(g_app.last, "{\"Name\":\"%63[^\"]\"", name) == 1);
  uint32_t start = app_number("Start"), size = app_number("Size");
  const struct item *item = g_items;
  while (strcmp(item->name, name))
    CHECK(++item < g_items + g_count);
  CHECK(item->mode != 3 && size && size <= 51200 && start + size <= item->size);
  int number = ++g_app.slices;
  if (number >= g_app.silent_from && number < g_app.silent_from + g_app.silent_for)
    return;
  uint8_t *data = malloc(size);
  memcpy(data, item->data + start, size);
  if (g_app.spoil && !strcmp(name, "nuttx_apc1.bin"))
    {
      g_app.spoil--;
      data[size / 2] ^= 0x20;
    }

  char json[160];
  snprintf(json, sizeof(json), "{\"Name\":\"%s\",\"Start\":%u,\"Size\":%u}", name, start, size);
  if (g_app.shorten && number == g_app.shorten)
    app_send(APP_SLICE, json, data, size / 2);
  else
    for (int i = 0; i < (number == g_app.twice ? 2 : 1); i++)
      app_send(APP_SLICE, json, data, size);
  g_app.served += size;
  free(data);
}

/* The app shows the number or the text that stands there. */
static void app_failed(void)
{
  const char *at = strstr(g_app.last, "\"errcode\":");
  CHECK(at);
  g_app.failed = atoi(at + 10 + (at[10] == '"'));
  app_over(g_app.last);
}

static int app_hear(const void *payload, size_t size)
{
  const uint8_t *at = payload;
  if (g_app.step < 0)
    return -ENOTCONN;
  CHECK(size >= 4 && at[0] == 8 && at[1] == 1 && at[2] == 0x10);
  int kind = at[3];
  size_t length = 0;
  g_app.last[0] = 0;
  if (size > 4)
    {
      CHECK(at[4] == 0x1a);
      length = at[5] & 0x7f;
      size_t head = 6;
      if (at[5] & 0x80)
        length |= (size_t)at[head++] << 7;
      CHECK(head + length == size && length < sizeof(g_app.last));
      memcpy(g_app.last, at + head, length);
      g_app.last[length] = 0;
    }

  if (g_app.step == 0 && sim_ns - g_app.heard_ns > g_app.silence_ns)
    g_app.silence_ns = sim_ns - g_app.heard_ns;
  g_app.heard_ns = sim_ns;
  if (g_app.step > 0 && g_app.step < 5)
    {
      static const int order[] = { APP_VERSION, APP_BATTERY, APP_SPACE, APP_IDLE };
      CHECK(kind == order[g_app.step - 1]);
      if (kind == APP_VERSION)
        snprintf(g_app.first, sizeof(g_app.first), "%s", g_app.last);
      if (kind == APP_VERSION &&                    /* OTAWire.swift, isSettled: what is missing does not stop the app */
          ((strstr(g_app.last, "\"OtaValidationState\":") && !strstr(g_app.last, "\"OtaValidationState\":\"idle\"")) ||
           strstr(g_app.last, "\"OtaValidationConfirmed\":false")))
        app_over("validation pending");
      else if (kind == APP_VERSION)
        CHECK(strstr(g_app.last, "\"PackageTypes\":[\"files\"]") && strstr(g_app.last, "\"OsVersion\":\"Strix OS 1.0.4.12\""));
      else if (kind == APP_BATTERY && !strstr(g_app.last, "BatteryLevel"))
        app_over("battery unknown");
      else if (kind == APP_BATTERY && app_number("BatteryLevel") < 50)
        app_over("battery low");
      else if (kind != APP_BATTERY && !strstr(g_app.last, "\"Result\":true"))
        app_over(kind == APP_SPACE ? "no space" : "not idle");
      if (g_app.step > 0)
        {
          g_app.step++;
          app_next();
        }

      return 0;
    }

  switch (kind)
    {
      case APP_START:
        if (!strstr(g_app.last, "\"Result\":true"))
          app_over(g_app.last);
        else
          g_app.step = g_app.progress = 0;
        break;

      case APP_OTA_VERSION:
        CHECK(!length);
        app_send(APP_OTA_VERSION, g_app.version, NULL, 0);
        break;

      case APP_LIST:
        CHECK(!strcmp(g_app.last, g_app.version));
        app_send(APP_LIST, g_app.list, NULL, 0);
        break;

      case APP_SLICE:      app_slice(); break;
      case APP_PROGRESS:
        CHECK((int)app_number("Progress") >= g_app.progress && app_number("Progress") <= 100);
        if (strstr(g_app.last, "\"Backup\":\""))
          snprintf(g_app.backup, sizeof(g_app.backup), "%s", strstr(g_app.last, "\"Backup\":\"") + 10);
        g_app.progress = (int)app_number("Progress");
        break;

      case APP_INSTALLING: g_app.installing++; app_over("installing"); break;
      case APP_FAILED:     app_failed(); break;
      default:             CHECK(!"a message the app does not know");
    }

  return 0;
}

static int app_battery(void) { return g_battery; }
static bool app_idle(void) { return !g_busy; }
static int64_t app_clock(void) { return 1000; }
static void app_show(enum ota_receive_phase phase, int percent, const char *text)
{
  CHECK(percent >= 0 && percent <= 100 && text);
  g_shown[phase]++;
}

static const struct ota_receive_port g_receiver =
{
  .send = app_hear, .battery_percent = app_battery, .reset = fake_reset, .idle = app_idle, .wall_ms = app_clock,
  .show = app_show, .os_version = "Strix OS 1.0.4.12", .language = "zh",
};

/* The app from the start, to a receiver that goes on as it is. */
static void app_again(void)
{
  free(g_app.list);
  memset(&g_app, 0, sizeof(g_app));
  memset(g_shown, 0, sizeof(g_shown));
  g_battery = 80;
  g_busy = false;
  g_resets = 0;
  g_app.step = 1;
  g_app.list = package_info(false);
  g_app.version = "{\"OtaVersion\":\"Strix OS 1.0.4.12\"}";
  g_app.heard_ns = sim_ns;
}

static void app_begin(void)
{
  app_again();
  CHECK(!ota_receive_start(&g_receiver));
}

/* Lets the receiver run until the app is through and nothing is left to wait for. Returns the simulated seconds. */
static double app_run_on(void)
{
  uint64_t begin = sim_ns;
  for (int i = 0; i < 2000; i++)
    {
      uint32_t wait = ota_receive_step();
      if (g_resets || (wait == UINT32_MAX && g_app.step < 0))
        return (double)(sim_ns - begin) / 1e9;
      if (wait == UINT32_MAX)
        continue;
      CHECK(wait <= 20000);
      if (!g_app.silent_for || g_app.step < 0)
        sim_ns += wait * 1000000ull;
      else
        sim_ns += (wait < 1000 ? wait : 1000) * 1000000ull;
    }

  CHECK(!"the receiver does not come to an end");
  return 0;
}

static double app_run(void)
{
  app_next();
  return app_run_on();
}

static void check_installed(void)
{
  CHECK(g_app.installing == 1 && g_resets == 1 && (g_reset_mode & 0x810000) == 0x810000 && !sim_peek(0x40080038));
  CHECK(g_app.progress == 100 && !sim_violations);
  CHECK(!stock_boot().formatted);
  check_untouched();
  for (int i = 0; i < g_count; i++)
    if (g_items[i].mode != 3)
      {
        char path[128];
        snprintf(path, sizeof(path), "ota/%s", g_items[i].name);
        CHECK(old_same(STORAGE_DATA, path, g_items[i].data, g_items[i].size));
      }

  char *manifest = package_info(true);
  CHECK(old_same(STORAGE_DATA, "ota/OtaFileInfo.json", manifest, (uint32_t)strlen(manifest)));
  free(manifest);
  stock_shutdown();
}

static void check_nothing_staged(void)
{
  CHECK(!g_resets && !sim_violations && !stock_boot().formatted);
  CHECK(!old_exists(STORAGE_DATA, "ota/OtaFileInfo.json") && !old_exists(STORAGE_DATA, "ota/nuttx_ap.bin"));
  check_untouched();
  stock_shutdown();
}

static void fresh_glasses(void)
{
  glasses(NULL, 0);
  power_cycle();
  CHECK(!storage_mount());
  sim_poke(0x40080038, 0);
  app_begin();
}

#if BOOT_CODE(STORAGE_WRITES)

static void receive_and_install(void)
{
  uint32_t images = 0;
  for (int i = 0; i < g_count; i++)
    images += g_items[i].mode == 3 ? 0 : g_items[i].size;

  fresh_glasses();
  app_run();
  CHECK(g_app.served == images && !g_app.failed);
  check_installed();
  CHECK(g_shown[OTA_RECEIVE_PREPARING] == 1 && g_shown[OTA_RECEIVE_CHECKING] == 1 && g_shown[OTA_RECEIVE_RESTART] == 1 &&
        g_shown[OTA_RECEIVE_FAILED] == 1);          /* only because fake_reset() returns */

  /* Answers that get lost, come twice, come too short: the transfer still ends well. */
  for (int variant = 0; variant < 4; variant++)
    {
      fresh_glasses();
      if (variant == 0)
        g_app.silent_from = 4, g_app.silent_for = 3;
      else if (variant == 1)
        g_app.shorten = 5;
      else if (variant == 2)
        g_app.twice = 3;
      else
        g_app.spoil = 2;
      app_run();
      check_installed();
      CHECK(g_app.silence_ns < 30000000000ull);     /* the app gives up after 60 s */
    }

  /* A phone that never answers again: four questions, 20 s each, then kind 10 with stock's number. */
  fresh_glasses();
  g_app.silent_from = 4, g_app.silent_for = 1000;
  double took = app_run();
  CHECK(g_app.failed == 8 && strstr(g_app.end, "no answer") && g_app.slices == 7 && took >= 80 && took < 90);
  check_nothing_staged();

  /* Contents that stay wrong: three attempts, then stock's number for it. */
  fresh_glasses();
  g_app.spoil = 100;
  app_run();
  CHECK(g_app.failed == 2 && strstr(g_app.end, "nuttx_apc1.bin: wrong MD5"));
  check_nothing_staged();

  /* The phone goes away in the middle, comes back and starts again. */
  fresh_glasses();
  app_next();
  while (g_app.slices < 6)
    ota_receive_step();
  ota_receive_reset();
  CHECK(ota_receive_step() == UINT32_MAX && g_shown[OTA_RECEIVE_FAILED] == 1);
  g_app.step = 1;
  g_app.slices = g_app.progress = 0;
  g_app.served = 0;
  app_run();
  CHECK(g_app.served == images);
  check_installed();

  /* It starts again without going away, as the app does after its own timeout. */
  fresh_glasses();
  app_next();
  while (g_app.slices < 6)
    ota_receive_step();
  g_app.progress = 0;
  app_send(APP_START, "{\"Mode\":2}", NULL, 0);
  for (int i = 0; i < 2000 && !g_resets; i++)
    {
      uint32_t wait = ota_receive_step();
      sim_ns += g_app.installing && wait != UINT32_MAX ? wait * 1000000ull : 1000000;
    }

  check_installed();

  /* The phone leaves after kind 9: the install goes on. */
  fresh_glasses();
  app_next();
  while (!g_app.installing)
    ota_receive_step();
  ota_receive_reset();
  uint32_t wait = ota_receive_step();
  CHECK(wait > 4000 && wait <= 5000 && !g_resets);
  sim_ns += 5001000000ull;
  ota_receive_step();
  check_installed();

  /* The battery is too low when the package is complete, or gets too low after kind 9. Nothing is installed, the package stays, and the next start,
   * after charging, brings not one slice: at once, or after a restart. */
  for (int variant = 0; variant < 6; variant++)
    {
      bool late = variant % 3 == 1, again = variant >= 3;
      struct ota_package_report report;
      fresh_glasses();
      app_next();
      while (late ? !g_app.installing : g_app.slices < 6)
        ota_receive_step();
      g_battery = variant % 3 == 2 ? -1 : OTA_STAGE_MIN_BATTERY - 1;
      app_run_on();
      for (int i = 0; late && i < 2; i++)
        {
          ota_receive_step();
          sim_ns += 5001000000ull;
        }

      CHECK(!g_resets && !sim_peek(0x40080038) && g_shown[OTA_RECEIVE_FAILED] == 1 && ota_receive_kept());
      CHECK(g_app.installing == late && (late || (g_app.failed == 2 && strstr(g_app.end, "固件已收好") && strstr(g_app.end, "package kept"))));
      CHECK(ota_receive_step() == UINT32_MAX && host_protected() && ota_stage_staged_ok(&report) && report.full);
      if (again)
        {
          restart();
          app_begin();
        }

      uint64_t all = sim_digest(0, 1024);
      app_again();
      CHECK(ota_receive_kept() == !again);          /* for the lens, until the next update begins */
      g_battery = 20;                               /* a phone that does not care, and glasses that are not charged yet */
      g_app.step = 5;
      app_run();
      CHECK(strstr(g_app.end, "battery: too low") && sim_digest(0, 1024) == all && ota_stage_staged_ok(&report));
      CHECK(ota_receive_kept() == !again);
      app_again();
      app_run();
      CHECK(!g_app.slices && !g_app.failed && !ota_receive_kept());
      check_installed();
    }

  /* Lists that must not be installed are answered, not dropped. */
  static const struct { const char *from, *to, *reason; int code; } lists[] =
  {
    { "nuttx_apc1.bin", "nuttx_ota.bin", "not an image we install", 5 },
    { "nuttx_ap.bin", "nuttx_xx.bin", "not an image we install", 5 },
    { "0x30FD0000,", "0x30FFC000,", "address not allowed", 5 },
    { "cb_fw_venus.bin\", \"Size\": 4592", "cb_fw_venus.bin\", \"Size\": 4593", "resource is not on the glasses", 5 },
    { "]", "", "cut off", 5 },
    { "[", "", "not a file list", 5 },
  };
  for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++)
    {
      fresh_glasses();
      char *changed = replaced(g_app.list, lists[i].from, lists[i].to);
      free(g_app.list);
      g_app.list = changed;
      app_run();
      CHECK(g_app.failed == lists[i].code && strstr(g_app.end, lists[i].reason) && !g_app.slices);
      check_nothing_staged();
    }

  fresh_glasses();
  g_app.list[0] = 0;
  app_run();
  CHECK(g_app.failed == 5);

  fresh_glasses();
  g_app.version = "{}";
  app_run();
  CHECK(g_app.failed == 4);

  /* No backup */
  glasses(NULL, 0);
  stock_boot();
  lfs_box_old()->remove(stock_fs(STORAGE_BACKUP), "nuttx_ap.bin");
  stock_shutdown();
  power_cycle();
  CHECK(!storage_mount());
  app_begin();
  app_run();
  if (g_stuck)
    check_installed();
  else
    {
      CHECK(g_app.failed == 2 && strstr(g_app.end, "backup"));
      check_nothing_staged();
    }


  /* The app would stop at these itself; a phone that does not is refused at the start. */
  fresh_glasses();
  g_battery = 29;
  g_app.step = 5;
  app_run();
  CHECK(strstr(g_app.end, "battery: too low") && !g_app.slices);
  fresh_glasses();
  g_busy = true;
  g_app.step = 5;
  app_run();
  CHECK(strstr(g_app.end, "recording"));
  fresh_glasses();
  struct ota_receive_port stays = g_receiver;
  stays.reset = NULL;
  CHECK(!ota_receive_start(&stays));
  g_app.step = 5;
  app_run();
  CHECK(strstr(g_app.end, "cannot start the installer") && !g_app.slices);
  check_nothing_staged();
}

#endif /* BOOT_CODE(STORAGE_WRITES) */

static void test_receive(void)
{
  g_test = "receiver";
#if BOOT_CODE(STORAGE_WRITES)
  if (writes())
    receive_and_install();
#endif
  if (!writes())
    {
      fresh_glasses();
      app_run();
      CHECK(strstr(g_app.end, BOOT_TRIAL ? "validation pending"
                                         : "{\"Result\":false,\"Reason\":\"staging: not in this build\"}"));
      CHECK(strstr(g_app.first, BOOT_TRIAL ? "\"OtaValidationConfirmed\":false" : "\"OtaValidationConfirmed\":true"));
      check_nothing_staged();
    }

  fresh_glasses();
  g_battery = -1;
  if (BOOT_TRIAL)
    g_app.step = 2;
  app_run();
  CHECK(!strcmp(g_app.end, "battery unknown"));
  fresh_glasses();
  g_battery = 42;
  if (BOOT_TRIAL)
    g_app.step = 2;
  app_run();
  CHECK(!strcmp(g_app.end, "battery low"));
  fresh_glasses();
  g_busy = true;
  if (BOOT_TRIAL)
    g_app.step = 4;
  app_run();
  CHECK(!strcmp(g_app.end, "not idle"));
  fresh_glasses();
  sim_poke(0x30188024, STORAGE_VALIDATION_PENDING);
  app_run();
  if (!g_stuck)                                     /* else it has gone on and installed: test_stuck */
    CHECK(!strcmp(g_app.end, "validation pending") && strstr(g_app.last, "\"OtaValidationStateCode\":1346719300"));
  sim_poke(0x30188024, 0xffffffff);

  /* Random bytes and damaged messages at any moment */
  fresh_glasses();
  app_over("");
  uint32_t seed = 5;
  static const uint8_t sample[] = "\x08\x01\x10\x04\x1a\x0a{\"Mode\":2}\"\x00\x1a\x05{\"a\":\x22\x03xyz";
  for (int i = 0; i < 20000; i++)
    {
      uint8_t bytes[sizeof(sample)];
      size_t size = 1 + (seed = seed * 1103515245 + 12345) / 65536 % sizeof(bytes);
      memcpy(bytes, sample, size);
      for (int n = 0; n < i % 4; n++)
        {
          seed = seed * 1103515245 + 12345;
          bytes[seed / 65536 % size] = (uint8_t)(seed >> 11);
        }

      uint8_t *exact = malloc(size);
      memcpy(exact, bytes, size);
      ota_receive_message(exact, size);
      free(exact);
      if (i % 3 == 0)
        ota_receive_step();
      if (i % 101 == 0)
        ota_receive_reset();
    }

  ota_receive_reset();
  ota_receive_step();
  CHECK(!sim_violations);
  free(g_app.list);
  g_app.list = NULL;
}

#if STORAGE_WRITES && !BOOT_ALLOW_RECOVERY

/* May write, but cannot start the installer: refused before the phone sends 14 MB for nothing. */
static void test_no_installer(void)
{
  g_test = "no installer";
  fresh_glasses();
  uint32_t programs = sim_programs;
  app_run();
  CHECK(strstr(g_app.end, "cannot start the installer") && !g_app.slices && sim_programs == programs);
  check_nothing_staged();
  power_cycle();
  CHECK(!storage_mount() && !stage() && ota_stage_enter_recovery(80, fake_reset) == -EROFS && !g_resets && !sim_peek(0x40080038));
}

#endif

#if BOOT_TRIAL

/* A trial image has the writing code in it. While the old firmware can still come back, a complete package must not change one page, whoever
 * sends it and whatever the validation block says, and the chip's own protection must never be taken off. */
static void test_on_trial(void)
{
  static const uint32_t states[] = { 0xffffffff, STORAGE_VALIDATION_PENDING, 0x52424b21 };
  struct ota_package_report report;
  struct ota_stage_request ask;
  static uint8_t page[STORAGE_PAGE_SIZE];
  g_test = "trial, not stuck";
  g_stuck = false;
  for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++)
    for (int pushy = 0; pushy < 2; pushy++)         /* the app; a phone that asks nothing and starts */
      {
        fresh_glasses();
        sim_poke(0x30188024, states[i]);
        uint64_t all = sim_digest(0, 1024);
        uint32_t programs = sim_programs, erases = sim_erases, unlocks = sim_unlocks;
        if (pushy)
          g_app.step = 5;
        app_run();
        CHECK(g_app.end[0] && !g_app.slices && !g_resets && !g_app.installing);
        CHECK(pushy || strstr(g_app.first, "\"OtaValidationConfirmed\":false"));
        CHECK(!pushy || strstr(g_app.end, "on trial"));

        /* Messages of a transfer that never was started, and the functions below the receiver */
        app_send(APP_OTA_VERSION, g_app.version, NULL, 0);
        app_send(APP_LIST, g_app.list, NULL, 0);
        app_send(APP_SLICE, "{\"Name\":\"nuttx_ap.bin\",\"Start\":0,\"Size\":2048}", page, sizeof(page));
        ota_receive_step();
        struct ota_stage_env bold = g_env;
        bold.without_backup = true;
        CHECK(ota_stage_ready(80) == -EROFS && stage_as(&bold) == -EROFS && ota_stage_next(&ask) < 0 && ota_stage_finish(0) < 0);
        CHECK(ota_stage_data("nuttx_ap.bin", 0, page, sizeof(page)) < 0 && ota_stage_clear() == -EROFS);
        CHECK(ota_stage_enter_recovery(80, fake_reset) == -EROFS && !g_resets && !sim_peek(0x40080038));
        uint32_t loads = sim_loads;
        CHECK(storage_data_writable(true) == -EROFS && sim_loads == loads);         /* refused before anything is unmounted */
        CHECK(host_unlock() == -EROFS && storage_data_check() == 0);
        for (int part = 0; part < STORAGE_PARTS; part++)
          CHECK(storage_program(part, 64, 1, page) == -EROFS && storage_erase(part, 1) == -EROFS);
        CHECK(backup_ok(&report) && !ota_stage_staged_ok(&report));
        CHECK(sim_digest(0, 1024) == all && sim_programs == programs && sim_erases == erases && sim_unlocks == unlocks && host_protected());
        CHECK(!sim_violations);
        check_nothing_staged();
      }

  sim_poke(0x30188024, 0xffffffff);
}

/* The same image after its requests for the rollback led nowhere: the update is the only way out. */
static void test_stuck(void)
{
  g_test = "trial, stuck";
  g_stuck = true;
  for (int backup = 0; backup < 4; backup++)        /* good, a file missing, empty, does not mount */
    {
      glasses(NULL, 0);
      stock_boot();
      if (backup == 1 || backup == 2)
        for (int i = 0; i < g_count; i++)
          if (g_items[i].mode != 3 && (backup == 2 || i == 2))
            lfs_box_old()->remove(stock_fs(STORAGE_BACKUP), g_items[i].name);
      if (backup == 2)
        lfs_box_old()->remove(stock_fs(STORAGE_BACKUP), "OtaFileInfo.json");
      stock_shutdown();
      if (backup == 3)
        CHECK(!sim_raw_erase(0xf1) && !sim_raw_erase(0xf2));
      power_cycle();
      CHECK(!storage_mount() == (backup != 3));
      sim_poke(0x40080038, 0);
      sim_poke(0x30188020, 0x4f544156);
      sim_poke(0x30188024, 0x52424b21);             /* RBK!, as boot_guard() leaves it */
      uint64_t front = sim_digest(0, 0x1d1), spares = sim_digest(0x3ec, 20);
      app_begin();
      app_run();
      CHECK(strstr(g_app.first, "\"OtaValidationStateCode\":1380076321") && strstr(g_app.first, "\"Reason\":\"no way back"));
      CHECK(!strstr(g_app.first, "OtaValidationConfirmed") && !strstr(g_app.first, "\"OtaValidationState\":"));
      CHECK(g_app.installing == 1 && g_resets == 1 && (g_reset_mode & 0x810000) == 0x810000);
      static const char *const said[] = { "ok\"", "nuttx_ap.bin: missing", "OtaFileInfo.json: missing", "OtaFileInfo.json: missing" };
      CHECK(!strncmp(g_app.backup, said[backup], strlen(said[backup])));
      CHECK(sim_digest(0, 0x1d1) == front && sim_digest(0x3ec, 20) == spares);      /* nand_ota is as it was */
      CHECK(host_protected() && !sim_violations);
      CHECK(sim_peek(0x30188024) == 0x52424b21);    /* taking that back is the boot code's, in reset() */
      struct ota_package_report report;
      power_cycle();
      storage_mount();
      CHECK(ota_stage_staged_ok(&report) && report.full);
      if (backup < 3)                               /* stock formats a nand_ota that does not mount */
        check_installed();
    }

  /* The gate is asked at every write: shut in the middle of a transfer, nothing more reaches the chip, and the protection comes back. */
  fresh_glasses();
  app_next();
  while (g_app.slices < 6)
    ota_receive_step();
  uint32_t programs = sim_programs, erases = sim_erases;
  CHECK(programs);
  g_stuck = false;
  app_run_on();
  CHECK(sim_programs == programs && sim_erases == erases && host_protected() && !g_resets && g_app.failed == 2);
  CHECK(!sim_violations && !stock_boot().formatted && !old_exists(STORAGE_DATA, "ota/OtaFileInfo.json"));
  check_untouched();
  stock_shutdown();
  g_stuck = true;
  sim_poke(0x30188024, 0xffffffff);
}

#endif /* BOOT_TRIAL */

/* ----------------------------------------------------------------------------------- emulator images --- */

static void list_folder(const char *path, int depth)
{
  DIR *dir = host_opendir(path);
  for (struct dirent *d; dir && (d = host_readdir(dir)); )
    {
      char entry[400];
      if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, ".."))
        continue;
      snprintf(entry, sizeof(entry), "%s/%s", path, d->d_name);
      if (d->d_type == DT_DIR)
        {
          if (depth < 8)
            list_folder(entry, depth + 1);
          continue;
        }

      struct stat st;
      if (host_stat(entry, &st))
        continue;
      uint8_t *data = malloc((size_t)st.st_size + 1);
      int fd = host_open(entry, O_RDONLY);
      ssize_t got = fd < 0 ? -1 : host_read(fd, data, (size_t)st.st_size);
      char md5[33] = "unreadable";
      if (got == st.st_size)
        digest(data, (uint32_t)got, md5);
      if (fd >= 0)
        host_close(fd);
      printf("%s %9lld %s\n", md5, (long long)st.st_size, entry);
      free(data);
    }

  if (dir)
    host_closedir(dir);
}

static int open_image(const char *path)
{
  struct storage_status status;
  sim_blank();
  sim_power_on();
  if (!sim_load(path))
    {
      fprintf(stderr, "%s: not a NAND snapshot\n", path);
      return 1;
    }

  int result = storage_mount();
  storage_get_status(&status);
  printf("# mount %d, map source %d slot %u seq %u, bad %u, spares %u %u, uncorrectable %u %u %u %u %u\n", result, status.map,
         status.map_slot, status.map_seq, status.bad_blocks, status.spares_used[0], status.spares_used[1],
         status.uncorrectable[0], status.uncorrectable[1], status.uncorrectable[2], status.uncorrectable[3],
         status.uncorrectable[4]);
  return 0;
}

static int list_image(const char *path)
{
  struct ota_package_report report;
  if (open_image(path))
    return 1;
  for (int part = 0; part < STORAGE_PARTS; part++)
    list_folder(storage_part_path(part), 0);
  backup_ok(&report);
  printf("# backup: ok %d full %d files %u good %u ap %s problem \"%s\"\n", report.ok, report.full, report.files, report.good,
         report.ap_md5, report.problem);
  ota_stage_staged_ok(&report);
  printf("# staged: ok %d full %d files %u good %u ap %s problem \"%s\"\n", report.ok, report.full, report.files, report.good,
         report.ap_md5, report.problem);
  printf("# violations %u %s\n", sim_violations, sim_first_violation);
  return sim_violations != 0;
}

#if BOOT_CODE(STORAGE_WRITES)
static int stage_image(const char *path, const char *folder, const char *out)
{
  char name[1024];
  struct stat st;
  snprintf(name, sizeof(name), "%s/OtaFileInfo.json", folder);
  int fd = open(name, O_RDONLY);
  if (fd < 0 || fstat(fd, &st) || open_image(path))
    return 1;
  char *info = calloc(1, (size_t)st.st_size + 1);
  if (read(fd, info, (size_t)st.st_size) != st.st_size)
    return 1;
  close(fd);
  struct ota_stage_env env = g_env;
  env.without_backup = true;
  int result = ota_stage_begin(info, (size_t)st.st_size, &env);
  struct ota_stage_request ask;
  while (!result && (result = ota_stage_next(&ask)) == 1)
    {
      char wanted[64];
      static uint8_t slice[OTA_STAGE_SLICE];
      snprintf(wanted, sizeof(wanted), "%s", ask.name);
      snprintf(name, sizeof(name), "%s/%s", folder, ask.name);
      fd = open(name, O_RDONLY);
      if (fd < 0 || pread(fd, slice, ask.size, ask.start) != (ssize_t)ask.size)
        return 1;
      close(fd);
      result = ota_stage_data(wanted, ask.start, slice, ask.size);
    }

  if (!result)
    result = ota_stage_finish(61000);
  printf("# stage %d \"%s\", %u programs, %u erases, %.1f s on the simulated chip, violations %u %s\n", result,
         result ? ota_stage_problem() : "", sim_programs, sim_erases, sim_ns / 1e9, sim_violations, sim_first_violation);
  return result || sim_violations || !sim_save(out);
}
#endif

/* Blank and damaged NANDs, with everything we have let loose on them. Nothing of ours formats: the chip is afterwards as it was, except
 * nand_data when that, the map and what staging needs are whole. */
static void test_damaged(void)
{
  static const struct { const char *name; uint32_t block; } parts[] =
    { { "font", 1 }, { "resource_a", 0xa1 }, { "ota", 0xf1 }, { "resource_b", 0x181 }, { "data", 0x1d1 }, { "map", 0 } };
  enum { ERASED, GARBAGE, UNREADABLE, KINDS };
  g_test = "damaged";
  uint32_t seed = 1;
  int staged = 0;
  for (int at = -1; at < 6; at++)                   /* -1: a chip that was never used */
    for (int kind = 0; kind < KINDS; kind++)
      for (int caller = 0; caller < 2; caller++)    /* the app; the stager alone, told not to want a backup */
        {
          static char place[64];                    /* g_test keeps pointing to it */
          snprintf(place, sizeof(place), "damaged %s, kind %d, caller %d", at < 0 ? "all" : parts[at].name, kind, caller);
          g_test = place;
          glasses(NULL, 0);
          if (at < 0)
            sim_blank();
          else
            for (uint32_t block = parts[at].block; block < parts[at].block + (parts[at].block ? 2 : 1); block++)
              {
                CHECK(kind == UNREADABLE || !sim_raw_erase(block));
                for (uint32_t page = 0; page < 64 && kind != ERASED; page++)
                  {
                    uint8_t noise[2048];
                    for (int i = 0; i < 2048; i++)
                      noise[i] = (uint8_t)((seed = seed * 1103515245u + 12345u) >> 16);
                    if (kind == GARBAGE)
                      CHECK(!sim_raw_program(block, page, 0, noise, sizeof(noise)));
                    for (int n = 0; kind == UNREADABLE && n < 8; n++)       /* an empty superblock has 52 bytes in use: one round of flips can miss */
                      sim_age_page(block, page, SIM_TORN);
                  }
              }

          power_cycle();
          sim_poke(0x40080038, 0);
          uint64_t all = sim_digest(0, 1024), front = sim_digest(0, 0x1d1), spares = sim_digest(0x3ec, 20);
          uint32_t programs = sim_programs, erases = sim_erases;
          int mounted = storage_mount();
          CHECK(!mounted == (at == 5));             /* a lost map is rebuilt in RAM, the file systems are whole */
          struct ota_package_report report;
          CHECK(backup_ok(&report) == (at >= 0 && at != 2 && at != 5));       /* without a saved map it does not vouch for anything */
          app_begin();
          if (caller == 0)
            app_run();
          else
            {
              struct ota_stage_env bold = g_env;
              bold.without_backup = true;
              g_resets = writes() && !stage_as(&bold);
            }

          bool may = writes() && at == 0;     /* the fonts have nothing to do with an update */
          may |= writes() && at == 3;         /* nor has the standby slot, when the active one holds all files */
          may |= writes() && at == 2 && (caller || g_stuck);     /* without the backup: who was told to, or who is stuck */
          CHECK(may == (g_resets > 0));
          if (writes() && at == 4 && caller)
            CHECK(strstr(ota_stage_problem(), "does not mount"));
          staged += may;
          CHECK(sim_digest(0, 0x1d1) == front && sim_digest(0x3ec, 20) == spares);
          if (!may)
            CHECK(sim_digest(0, 1024) == all && sim_programs == programs && sim_erases == erases && (caller || g_app.end[0]));
          CHECK(!sim_violations && host_protected());
        }

  g_test = "damaged";
  CHECK(!writes() || staged >= 12);
}

int main(int argc, char **argv)
{
  setvbuf(stdout, NULL, _IOLBF, 0);
  for (int i = 0; i < SMALL; i++)
    fill(&g_small[i], 77u + (uint32_t)i);
  if (argc == 3 && !strcmp(argv[1], "list"))
    return list_image(argv[2]);
#if BOOT_CODE(STORAGE_WRITES)
  if (argc == 5 && !strcmp(argv[1], "stage"))
    return stage_image(argv[2], argv[3], argv[4]);
#endif

  printf("littlefs: ours %s (disk %x), stock's side %s (disk %x); writes %s\n", lfs_box_new()->version,
         lfs_box_new()->disk_version, lfs_box_old()->version, lfs_box_old()->disk_version,
         STORAGE_WRITES ? "compiled in" : BOOT_TRIAL ? "compiled in, only if stuck" : "compiled out");
  printf("clock: %s\n", STORAGE_FAST_CLOCK ? "stock's working clock" : "the slow one");
#define RUN(test) do { limit(120, 0); test(); alarm(0); printf("  %-32s ok\n", g_test); } while (0)
  RUN(test_start);
  RUN(test_map);
  RUN(test_read);
  RUN(test_backup);
#if BOOT_TRIAL
  RUN(test_on_trial);
  RUN(test_receive);
  RUN(test_damaged);
  RUN(test_stuck);
  RUN(test_stage);
  RUN(test_recovery_request);
  RUN(test_kept);
  RUN(test_transfer_errors);
  RUN(test_receive);
  RUN(test_damaged);
  RUN(test_worn_blocks);
#elif STORAGE_WRITES && !BOOT_ALLOW_RECOVERY
  RUN(test_no_installer);
#elif STORAGE_WRITES
  RUN(test_stage);
  RUN(test_recovery_request);
  RUN(test_kept);
  RUN(test_refusals);
  RUN(test_transfer_errors);
  RUN(test_receive);
  RUN(test_damaged);
  RUN(test_worn_blocks);
  uint32_t step = argc == 2 && !strcmp(argv[1], "quick") ? 7 : 1;
  if (argc == 2 && !strcmp(argv[1], "fast"))
    return printf("passed without the power cuts, %d checks\n", g_checks) < 0;
  cut_everywhere("power cut", NULL, step);
  cut_everywhere("power cut, program failures", wear_program, step);
  cut_everywhere("power cut, erase failures", wear_erase, step);
  cut_everywhere("power cut, package kept", wait_same, 1);             /* a handful of operations */
  g_older = true;
  cut_everywhere("power cut, older package", wait_older, step);
#else
  struct ota_stage_request ask;
  g_test = "read-only build";
  CHECK(ota_stage_begin("[]", 2, &g_env) == -EROFS && ota_stage_next(&ask) == -EROFS && ota_stage_finish(0) == -EROFS);
  CHECK(ota_stage_data("x", 0, "x", 1) == -EROFS && ota_stage_clear() == -EROFS && ota_stage_enter_recovery(80, NULL) == -EROFS);
  CHECK(storage_data_writable(true) == -EROFS && !sim_unlocks);
  RUN(test_receive);
  RUN(test_damaged);
#endif
  printf("all passed, %d checks\n", g_checks);
  return 0;
}
