/*
 * Package checks and staging. What stock's receiver and the recovery do, with addresses: docs/hw/storage.md.
 */
#include "ota_stage.h"
#include "boot.h"
#include "ota_json.h"
#include "storage.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef STORAGE_HOST
#  include "storage_port.h"
#  include "host_files.h"                /* open() and the others go to littlefs on the simulated chip */
#else
#  include <nuttx/irq.h>
#  include <sys/statfs.h>
static inline uint32_t port_rd32(uint32_t a) { return *(volatile uint32_t *)(uintptr_t)a; }
static inline void port_wr32(uint32_t a, uint32_t v) { *(volatile uint32_t *)(uintptr_t)a = v; }
#endif

#define BACKUP_DIR     "/mnt/nand_ota"
#define STAGE_DIR      "/mnt/nand_data/ota"
#define MANIFEST       "OtaFileInfo.json"
#define MANIFEST_NEW   ".OtaFileInfo.json.new"
#define RUNTIME_INFO   "OtaRuntimeInfo.json"
#define SLOT_MARKER    "OtaNandResourceUpdate.json"
#define SCRUB_FILE     ".scrub"

#define MAX_INFO       65536u
#define IO_SIZE        8192u             /* one littlefs read unit */
#define MARGIN_BLOCKS  16u               /* of nand_data, kept free beside the package */
#define ATTEMPTS       3

struct ota_file
{
  char name[64];
  char path[128];                        /* resource files: below the resource folder */
  char address[48];
  char md5[33];
  uint32_t size;
  uint8_t mode;                          /* 1 image by name, 2 raw to addresses, 3 resource file */
  bool done;
  uint32_t from, to;                     /* its text in the list */
};

static char g_problem[64];
static void (*g_alive)(void);

static void alive(void)
{
  if (g_alive)
    g_alive();
}

static int refuse(int error, const char *what, const char *why)
{
  snprintf(g_problem, sizeof(g_problem), "%s%s%s", what, *why ? ": " : "", why);
  return error;
}

const char *ota_stage_problem(void) { return g_problem; }
void ota_stage_set_alive(void (*call)(void)) { g_alive = call; }

/* ---------------------------------------------------------------------------------------------- MD5 --- */

struct md5 { uint32_t state[4]; uint64_t size; uint8_t block[64]; };

static void md5_block(uint32_t *state, const uint8_t *data)
{
  static const uint8_t turns[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
  static const uint32_t k[64] =
  {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391
  };

  uint32_t word[16], a = state[0], b = state[1], c = state[2], d = state[3];
  memcpy(word, data, sizeof(word));      /* little endian, like the target and the hosts */
  for (uint32_t i = 0; i < 64; i++)
    {
      uint32_t mix, pick;
      switch (i / 16)
        {
          case 0:  mix = (b & c) | (~b & d); pick = i; break;
          case 1:  mix = (d & b) | (~d & c); pick = 5 * i + 1; break;
          case 2:  mix = b ^ c ^ d;          pick = 3 * i + 5; break;
          default: mix = c ^ (b | ~d);       pick = 7 * i; break;
        }

      uint32_t sum = a + mix + k[i] + word[pick % 16], turn = turns[i / 16 * 4 + i % 4];
      a = d;
      d = c;
      c = b;
      b += sum << turn | sum >> (32 - turn);
    }

  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
}

static void md5_start(struct md5 *md5)
{
  *md5 = (struct md5){ .state = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 } };
}

static void md5_add(struct md5 *md5, const void *data, size_t size)
{
  const uint8_t *from = data;
  size_t used = md5->size % 64;
  md5->size += size;
  while (size)
    {
      if (!used && size >= 64)
        {
          md5_block(md5->state, from);
          from += 64;
          size -= 64;
          continue;
        }

      size_t take = 64 - used < size ? 64 - used : size;
      memcpy(md5->block + used, from, take);
      from += take;
      size -= take;
      used = (used + take) % 64;
      if (!used)
        md5_block(md5->state, md5->block);
    }
}

static void md5_text(struct md5 *md5, char text[33])
{
  static const uint8_t pad[64] = { 0x80 };
  uint64_t bits = md5->size * 8;
  md5_add(md5, pad, 1 + (119 - md5->size % 64) % 64);
  md5_add(md5, &bits, 8);
  for (int i = 0; i < 16; i++)
    snprintf(text + 2 * i, 3, "%02x", (unsigned)((md5->state[i / 4] >> (i % 4 * 8)) & 0xff));
}

/* --------------------------------------------------------------------------------------------- list --- */

static bool parse_file(struct text *t, struct ota_file *file)
{
  bool name = false, size = false, md5 = false, path = false;
  uint32_t mode = 0, number;

  memset(file, 0, sizeof(*file));
  peek(t);
  file->from = (uint32_t)(t->at - t->start);
  if (!take(t, '{'))
    return false;
  do
    {
      char key[24];
      bool known = take_string(t, key, sizeof(key));
      if (!known || !take(t, ':'))
        return false;
      if (!strcmp(key, "Name") && !name)
        known = name = take_string(t, file->name, sizeof(file->name));
      else if (!strcmp(key, "Size") && !size)
        known = size = take_number(t, &file->size);
      else if (!strcmp(key, "Md5") && !md5)
        known = md5 = take_string(t, file->md5, sizeof(file->md5)) && strlen(file->md5) == 32;
      else if (!strcmp(key, "BurnMode") && !mode)
        known = take_number(t, &mode) && mode >= 1 && mode <= 3;
      else if (!strcmp(key, "BurnPath") && !path)
        known = path = take_string(t, file->path, sizeof(file->path));
      else if (!strcmp(key, "BurnAddr") && peek(t) == '"')
        known = take_string(t, file->address, sizeof(file->address));
      else if (!strcmp(key, "BurnAddr") && take_number(t, &number))
        snprintf(file->address, sizeof(file->address), "0x%08x", (unsigned)number);
      else
        known = skip_value(t, 0);
      if (!known)
        return false;
    }
  while (take(t, ','));
  file->mode = (uint8_t)mode;
  if (!take(t, '}') || !name || !size || !md5 || !mode)
    return false;
  file->to = (uint32_t)(t->at - t->start);
  return true;
}

/* Moves to the array: the text itself or the member "Files". */
static bool find_files(struct text *t)
{
  if (peek(t) == '[')
    return true;
  if (!take(t, '{'))
    return false;

  struct text files = { 0 };
  do
    {
      char key[32], kind[8] = "files";
      if (!take_string(t, key, sizeof(key)) || !take(t, ':'))
        return false;
      if (!strcmp(key, "PackageType") && (!take_string(t, kind, sizeof(kind)) || strcmp(kind, "files")))
        return false;                    /* "zip" is unpacked by stock's AP, the recovery cannot */
      if (!strcmp(key, "PackageType"))
        continue;
      if (!strcmp(key, "Files") && peek(t) == '[')
        files = *t;
      if (!skip_value(t, 0))
        return false;
    }
  while (take(t, ','));
  if (!files.start)
    return false;
  *t = files;
  return true;
}

/* Returns the number of files, or -EINVAL. *list is the caller's to free. */
static int parse_list(const char *info, size_t size, struct ota_file **list)
{
  struct text t = { info, info, info + size };
  int count = 0;

  *list = NULL;
  if (!find_files(&t) || !take(&t, '['))
    return refuse(-EINVAL, "package list", "not a file list");
  struct ota_file *files = calloc(OTA_STAGE_MAX_FILES, sizeof(*files));
  if (!files)
    return refuse(-ENOMEM, "package list", "no memory");
  do
    {
      if (count == OTA_STAGE_MAX_FILES || !parse_file(&t, &files[count]))
        {
          free(files);
          return refuse(-EINVAL, "package list", "bad entry");
        }

      for (int i = 0; i < count; i++)
        if (!strcasecmp(files[i].name, files[count].name))
          {
            free(files);
            return refuse(-EINVAL, "package list", "same name twice");
          }

      count++;
    }
  while (take(&t, ','));
  if (!take(&t, ']'))
    {
      free(files);
      return refuse(-EINVAL, "package list", "cut off");
    }

  *list = files;
  return count;
}

/* ------------------------------------------------------------------------------- what may be installed --- */

/* The recovery's target tables are at 0x1801580c and 0x180173d8 ff. On BTH NOR the VAD reservation ends at
 * 0x283fe000, where recovery reads a 48-byte interface calibration pattern (stock-audio part 6, PROVEN). */
static const struct { const char *name; uint32_t room; } g_images[] =
{
  { "nuttx_ap.bin",    0x9f0000 },       /* NOR 0x30190000 */
  { "nuttx_apc1.bin",  0x200000 },       /* 0x30c10000 */
  { "nuttx_audio.bin", 0x1d0000 },       /* 0x30e10000 */
  { "nuttx_bth.bin",   0x180000 },       /* 0x28000000, the BTH core's own chip */
};

/* Recovery checks these names at 0x100ad410 and applies registered raw-window lookup (0x100acf10) and
 * fit/alignment checks (0x100acfe0) to all raw targets (stock-audio part 6, PROVEN). */
static const struct { const char *name; uint32_t address, room; } g_raw[] =
{
  { "smf.json",              0x30fd0000, 0x8000 },
  { "smf.json",              0x282fb000, 0x8000 },
  { "pil_algo_vad_demo.dll", 0x2830b000, 0xf3000 },
};

static bool address_ok(const char *name, unsigned long address, uint32_t size)
{
  for (size_t i = 0; i < sizeof(g_raw) / sizeof(g_raw[0]); i++)
    if (address == g_raw[i].address && !strcmp(name, g_raw[i].name))
      return size <= g_raw[i].room;
  return false;
}

static int check_rules(struct ota_file *file, bool staging)
{
  if (!file->name[0] || file->name[0] == '.' || strchr(file->name, '/') || strchr(file->name, '\\') ||
      strstr(file->name, "..") || !strncmp(file->name, "Ota", 3))
    return refuse(-EINVAL, file->name, "name not allowed");
  for (const char *c = file->md5; *c; c++)
    if (!strchr("0123456789abcdefABCDEF", *c))
      return refuse(-EINVAL, file->name, "MD5 is not one");

  if (file->mode == 1)
    {
      for (size_t i = 0; i < sizeof(g_images) / sizeof(g_images[0]); i++)
        if (!strcmp(file->name, g_images[i].name))
          return file->size >= 16 && file->size <= g_images[i].room ? 0 : refuse(-EINVAL, file->name, "size");
      if (!staging && !strcmp(file->name, "nuttx_ota.bin"))
        return 0;                        /* may be in stock's backup. We never pass one on: it is the way back */
      return refuse(-EINVAL, file->name, "not an image we install");
    }

  if (file->mode == 2)
    {
      const char *at = file->address;
      do
        {
          char *end;
          unsigned long address = strtoul(at, &end, 16);
          if (end == at || (*end && *end != ',') || !file->size || !address_ok(file->name, address, file->size))
            return refuse(-EINVAL, file->name, "address not allowed");
          at = *end ? end + 1 : end;
        }
      while (*at);
      return 0;
    }

  /* Resource file. Stock strips these prefixes in this way (0x1080b0a4). */
  static const char *const roots[] = { "mnt/nand_resource_backup/", "mnt/nand_resource/" };
  const char *path = file->path + (file->path[0] == '/');
  for (int i = 0; i < 2; i++)
    if (!strncmp(path, roots[i], strlen(roots[i])))
      {
        path += strlen(roots[i]);
        break;
      }

  if (!*path || *path == '/' || strstr(path, "..") || path[strlen(path) - 1] == '/' ||
      (file->path[0] == '/' && path == file->path + 1))
    return refuse(-EINVAL, file->name, "path not allowed");
  memmove(file->path, path, strlen(path) + 1);
  return 0;
}

/* -------------------------------------------------------------------------------------- reading files --- */

/* 0 if the file has exactly this size and MD5 (and, for an image, the head the recovery asks for). */
static int check_file(const char *path, const struct ota_file *file)
{
  int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -ENOENT;

  struct md5 md5;
  uint32_t size = 0;
  int result = 0;
  uint8_t *buffer = malloc(IO_SIZE);
  md5_start(&md5);
  while (buffer)
    {
      ssize_t got = read(fd, buffer, IO_SIZE);
      if (got <= 0)
        {
          result = got < 0 ? -EIO : 0;
          break;
        }

      if (!size && file->mode == 1 && (got < 4 || memcmp(buffer, "\xff\xff\xff\xff", 4)))
        {
          result = -EILSEQ;
          break;
        }

      size += (uint32_t)got;
      md5_add(&md5, buffer, (size_t)got);
      alive();
    }

  if (!buffer)
    result = -ENOMEM;
  free(buffer);
  close(fd);
  if (!result && size != file->size)
    result = -ERANGE;
  if (!result)
    {
      char text[33];
      md5_text(&md5, text);
      result = strcasecmp(text, file->md5) ? -EBADMSG : 0;
    }

  return result;
}

static const char *file_problem(int result)
{
  return result == -ENOENT ? "missing" : result == -ERANGE ? "wrong size" : result == -EBADMSG ? "wrong MD5" :
         result == -EILSEQ ? "head is not FF FF FF FF" : result == -ENOMEM ? "no memory" : "read error";
}

static char *read_text(const char *path, size_t *size)
{
  struct stat st;
  if (stat(path, &st) || st.st_size <= 0 || st.st_size > (off_t)MAX_INFO)
    return NULL;
  int fd = open(path, O_RDONLY);
  char *text = fd < 0 ? NULL : malloc((size_t)st.st_size);
  *size = 0;
  while (text && *size < (size_t)st.st_size)
    {
      ssize_t got = read(fd, text + *size, (size_t)st.st_size - *size);
      if (got <= 0)
        {
          free(text);
          text = NULL;
        }
      else
        *size += (size_t)got;
    }

  if (fd >= 0)
    close(fd);
  return text;
}

static bool check_package(const char *dir, enum storage_part part, struct ota_package_report *report)
{
  static const char *const all[] =
  { "nuttx_ap.bin", "nuttx_bth.bin", "nuttx_apc1.bin", "nuttx_audio.bin", "smf.json", "pil_algo_vad_demo.dll" };
  char path[128];
  size_t size;
  struct ota_file *files = NULL;
  struct storage_status status;
  unsigned have = 0;

  memset(report, 0, sizeof(*report));
  snprintf(path, sizeof(path), "%s/%s", dir, MANIFEST);
  char *text = read_text(path, &size);
  int count = text ? parse_list(text, size, &files) : refuse(-ENOENT, MANIFEST, "missing or unreadable");
  free(text);

  int first = count < 0 ? count : 0;
  for (int i = 0; i < count; i++)
    {
      int result = check_rules(&files[i], false);
      if (files[i].mode == 3)
        result = refuse(-EINVAL, files[i].name, "resource entry in the manifest");
      if (!result)
        {
          snprintf(path, sizeof(path), "%s/%s", dir, files[i].name);
          result = check_file(path, &files[i]);
          if (result && !first)
            refuse(result, files[i].name, file_problem(result));
        }

      if (result && !first)
        {
          first = result;
          snprintf(report->problem, sizeof(report->problem), "%s", g_problem);
        }

      report->files++;
      report->good += !result;
      for (unsigned n = 0; !result && n < sizeof(all) / sizeof(all[0]); n++)
        if (!strcmp(files[i].name, all[n]))
          {
            have |= 1u << n;
            if (n == 0)
              snprintf(report->ap_md5, sizeof(report->ap_md5), "%s", files[i].md5);
          }
    }

  free(files);
  storage_get_status(&status);
  if (!first && !(have & 1))
    first = refuse(-ENOENT, "nuttx_ap.bin", "not in the package");
  if (!first && status.uncorrectable[part])
    first = refuse(-EIO, dir, "page beyond ECC");
  if (!first && status.map != STORAGE_MAP_LOADED)
    first = refuse(-EIO, "NAND block map", "missing");
  if (first && !report->problem[0])
    snprintf(report->problem, sizeof(report->problem), "%s", g_problem);
  report->ok = !first;
  report->full = !first && have == (1u << sizeof(all) / sizeof(all[0])) - 1;
  return report->ok;
}

bool backup_ok(struct ota_package_report *report)
{
  return check_package(BACKUP_DIR, STORAGE_BACKUP, report);
}

bool ota_stage_staged_ok(struct ota_package_report *report)
{
  return check_package(STAGE_DIR, STORAGE_DATA, report);
}

/* ---------------------------------------------------------------------------------------------- room --- */

static uint32_t blocks_free(void)
{
  struct statfs fs;
  return statfs("/mnt/nand_data", &fs) ? 0 : (uint32_t)((uint64_t)fs.f_bavail * fs.f_bsize / STORAGE_BLOCK_SIZE);
}

/* Where nothing is mounted NuttX answers for the empty folder, with a size of 0. */
static bool data_mounted(void)
{
  struct statfs fs;
  return !statfs("/mnt/nand_data", &fs) && fs.f_blocks;
}

static uint32_t blocks_reclaimable(void)
{
  uint32_t blocks = 0;
  DIR *dir = opendir(STAGE_DIR);
  for (struct dirent *d; dir && (d = readdir(dir)); )
    {
      char path[224];
      struct stat st;
      snprintf(path, sizeof(path), STAGE_DIR "/%s", d->d_name);
      if (d->d_type != DT_DIR && !stat(path, &st))
        blocks += (uint32_t)(st.st_size / STORAGE_BLOCK_SIZE);
    }

  if (dir)
    closedir(dir);
  return blocks;
}

/* Stock asks for twice the size, 16 MiB at most (0x10811ffc): the size is that of the compressed package. What begin()
 * finds in the list decides. */
bool ota_stage_room(uint32_t ota_size)
{
  uint64_t need = 2 * (uint64_t)ota_size < 0x1000000 ? 2 * (uint64_t)ota_size : 0x1000000;
  return blocks_free() + blocks_reclaimable() >= need / STORAGE_BLOCK_SIZE + MARGIN_BLOCKS;
}

/* ------------------------------------------------------------------------------------------- staging --- */

static char g_backup[sizeof(((struct ota_package_report *)0)->problem)] = "not checked";

const char *ota_stage_backup(void) { return g_backup; }

static int read_only(void)
{
  return refuse(-EROFS, "staging", BOOT_TRIAL ? "not while this image is on trial" : "not in this build");
}

#if BOOT_CODE(STORAGE_WRITES)

static struct
{
  bool open;
  struct ota_file *files;
  int count, current, fd, attempts;
  char *manifest;                        /* the text that will go to flash */
  uint32_t received, asked;              /* in the current file: bytes taken, end of the range asked for */
  uint32_t total, complete;
  struct md5 md5;
  bool switch_slot;
  int64_t started_ms;
  int ota_mode;
  char language[16], os_version[48], ota_version[48];
} g_run = { .fd = -1 };

static int write_file(const char *path, const char *text)
{
  size_t size = strlen(text), done = 0;
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return -EIO;
  while (done < size)
    {
      ssize_t put = write(fd, text + done, size - done);
      if (put <= 0)
        break;
      done += (size_t)put;
    }

  int synced = fsync(fd);
  int closed = close(fd);
  return done == size && !synced && !closed ? 0 : -EIO;
}

static bool exists(const char *path)
{
  struct stat st;
  return !stat(path, &st);
}

static int remove_file(const char *name)
{
  char path[128];
  snprintf(path, sizeof(path), STAGE_DIR "/%s", name);
  return exists(path) && unlink(path) ? -EIO : 0;
}

/* A file of the open run that an earlier one has left complete, see keep_files(). */
static bool kept(const char *name)
{
  for (int i = 0; i < g_run.count; i++)
    if (g_run.files[i].mode != 3 && g_run.files[i].done && !strcmp(name, g_run.files[i].name))
      return true;
  return false;
}

static int remove_tree(const char *path, int depth, const char *keep)
{
  for (;;)
    {
      char entry[224] = "";
      bool folder = false;
      DIR *dir = opendir(path);
      if (!dir)
        return -EIO;
      for (struct dirent *d; !entry[0] && (d = readdir(dir)); )
        if (strcmp(d->d_name, ".") && strcmp(d->d_name, "..") && (!keep || strcmp(d->d_name, keep)) && (depth || !kept(d->d_name)))
          {
            snprintf(entry, sizeof(entry), "%s/%s", path, d->d_name);
            folder = d->d_type == DT_DIR;
          }

      closedir(dir);
      if (!entry[0])
        return 0;
      if (folder && (depth > 4 || remove_tree(entry, depth + 1, NULL) || rmdir(entry)))
        return -EIO;
      if (!folder && unlink(entry))
        return -EIO;
      alive();
    }
}

/* What is in the folder with the size and the MD5 of the list need not come again: a package that waited for the battery, a run that a power
 * cut ended, or the files two packages have in common. */
static void keep_files(void)
{
  for (int i = 0; i < g_run.count; i++)
    {
      char path[128];
      struct ota_file *file = &g_run.files[i];
      struct stat st;
      snprintf(path, sizeof(path), STAGE_DIR "/%s", file->name);
      if (file->mode == 3 || stat(path, &st) || st.st_size != (off_t)file->size || check_file(path, file))
        continue;
      file->done = true;
      g_run.complete += file->size;
    }
}

/* The manifest goes first: from then on there is nothing to install. */
static int empty_folder(const char *keep)
{
  if (!exists(STAGE_DIR))
    return mkdir(STAGE_DIR, 0755) ? -EIO : 0;
  int result = remove_file(MANIFEST);
  if (!result)
    result = remove_file(SLOT_MARKER);
  if (!result && g_run.open)
    keep_files();
  return result ? result : remove_tree(STAGE_DIR, 0, keep);
}

/* A power cut during a write can leave a page beyond ECC in a metadata block of the folder. Our mount copes, stock's
 * and the recovery's does not and formats the partition. littlefs erases such a block when the pair it belongs to
 * has been rewritten twice, so the folder gets some traffic until a fresh mount sees no such page. */
static int scrub(void)
{
  int damaged = storage_data_check();
  for (int round = 0; damaged > 0 && round < 8; round++)
    {
      for (int i = 0; i < 64; i++)
        if (write_file(STAGE_DIR "/" SCRUB_FILE, "x") || remove_file(SCRUB_FILE))
          return refuse(-EIO, STAGE_DIR, "write error");
        else
          alive();
      damaged = storage_data_check();
    }

  return damaged ? refuse(-EIO, "nand_data", "the recovery could not mount it") : 0;
}

static int resource_slots(void)
{
  int result = 0;
  for (int slot = 0; slot < 2; slot++)
    {
      bool all = true;
      for (int i = 0; all && i < g_run.count; i++)
        if (g_run.files[i].mode == 3)
          {
            char path[224];
            snprintf(path, sizeof(path), "/mnt/nand_resource%s/%s", slot ? "_backup" : "", g_run.files[i].path);
            result = check_file(path, &g_run.files[i]);
            if (result)
              {
                refuse(-ENOTSUP, g_run.files[i].name, "resource is not on the glasses");
                all = false;
              }
          }

      if (all)
        {
          g_run.switch_slot = slot;
          return 0;
        }
    }

  return result == -ENOMEM ? result : -ENOTSUP;
}

/* Blocks of nand_data for what is still to come, littlefs's own pointers and folder blocks included. */
static uint32_t blocks_needed(void)
{
  uint32_t blocks = MARGIN_BLOCKS;
  for (int i = 0; i < g_run.count; i++)
    if (!g_run.files[i].done)
      blocks += g_run.files[i].size / (STORAGE_BLOCK_SIZE - 64) + 1;
  return blocks;
}

/* The entries with BurnMode 1 and 2, whole and in their order, without white space: what stock's receiver writes
 * (0x1080bb38). An entry with BurnMode 3 would make the recovery keep the resource slot. */
static char *manifest_text(const char *info)
{
  size_t room = 3, used = 0;
  for (int i = 0; i < g_run.count; i++)
    room += g_run.files[i].to - g_run.files[i].from + 1;
  char *text = malloc(room);
  if (!text)
    return NULL;
  text[used++] = '[';
  for (int i = 0; i < g_run.count; i++)
    {
      bool quoted = false;
      if (g_run.files[i].mode == 3)
        continue;
      if (used > 1)
        text[used++] = ',';
      for (uint32_t at = g_run.files[i].from; at < g_run.files[i].to; at++)
        {
          char c = info[at];
          if (quoted && c == '\\')
            text[used++] = info[at++], c = info[at];
          else if (c == '"')
            quoted = !quoted;
          if (quoted || !strchr(" \t\r\n", c))
            text[used++] = c;
        }
    }

  text[used++] = ']';
  text[used] = 0;
  return text;
}

static void copy_plain(char *to, size_t size, const char *from)
{
  size_t used = 0;
  for (; from && *from && used + 1 < size; from++)
    if ((unsigned char)*from >= 0x20 && *from != '"' && *from != '\\')
      to[used++] = *from;
  to[used] = 0;
}

static void drop_run(void)
{
  if (g_run.fd >= 0)
    close(g_run.fd);
  free(g_run.files);
  free(g_run.manifest);
  memset(&g_run, 0, sizeof(g_run));
  g_run.fd = -1;
}

static int end_run(int result)
{
  if (g_run.open)
    {
      char problem[sizeof(g_problem)];
      memcpy(problem, g_problem, sizeof(problem));
      ota_stage_clear();
      memcpy(g_problem, problem, sizeof(problem));
    }

  drop_run();
  return result;
}

static bool low_battery(int percent)
{
  return percent < OTA_STAGE_MIN_BATTERY && refuse(-EAGAIN, "battery", percent < 0 ? "unknown" : "too low");
}

int ota_stage_ready(int battery_percent)
{
  struct storage_status status;
  if (!boot_may(STORAGE_WRITES))
    return read_only();
  storage_get_status(&status);
  if (status.map != STORAGE_MAP_LOADED)
    return refuse(-EROFS, "NAND block map", "missing");
  if (low_battery(battery_percent))
    return -EAGAIN;
  if (storage_validation_state() && !boot_stuck())      /* a stuck image has asked for the rollback in vain */
    return refuse(-EBUSY, "this firmware", "still on trial");
  return 0;
}

int ota_stage_begin(const char *info, size_t size, const struct ota_stage_env *env)
{
  struct ota_package_report backup;
  bool ap = false;

  if (!boot_may(STORAGE_WRITES))
    return read_only();
  if (g_run.open)
    return refuse(-EBUSY, "staging", "already running");
  if (size > MAX_INFO)
    return refuse(-EINVAL, "package list", "too long");
  g_problem[0] = 0;
  g_run.count = parse_list(info, size, &g_run.files);
  if (g_run.count < 0)
    return end_run(g_run.count);
  for (int i = 0; i < g_run.count; i++)
    {
      int result = check_rules(&g_run.files[i], true);
      if (result)
        return end_run(result);
      ap |= !strcmp(g_run.files[i].name, "nuttx_ap.bin") && g_run.files[i].mode == 1;
      if (g_run.files[i].mode != 3)
        g_run.total += g_run.files[i].size;
      else
        g_run.files[i].done = true;
    }

  if (!ap)
    return end_run(refuse(-EINVAL, "nuttx_ap.bin", "not in the package"));
  int result = ota_stage_ready(env->battery_percent);
  if (result)
    return end_run(result);
  bool good = backup_ok(&backup);
  snprintf(g_backup, sizeof(g_backup), "%s", good ? "ok" : backup.problem);
  if (!good && !env->without_backup)
    {
      refuse(-ENODATA, "backup", backup.problem);
      return end_run(-ENODATA);
    }

  result = resource_slots();
  if (result)
    return end_run(result);
  if (!data_mounted())
    return end_run(refuse(-ENODEV, "nand_data", "damaged, does not mount"));
  if (blocks_free() + blocks_reclaimable() < blocks_needed())
    return end_run(refuse(-ENOSPC, "nand_data", "too full"));
  g_run.manifest = manifest_text(info);
  if (!g_run.manifest)
    return end_run(refuse(-ENOMEM, "package list", "no memory"));

  result = storage_data_writable(true);
  if (result)
    {
      storage_data_writable(false);
      return end_run(refuse(result, "nand_data", "not writable"));
    }

  g_run.open = true;
  result = empty_folder(NULL);
  if (result)
    return end_run(refuse(result, STAGE_DIR, "cannot be emptied"));
  result = scrub();
  if (result)
    return end_run(result);
  if (blocks_free() < blocks_needed())
    return end_run(refuse(-ENOSPC, "nand_data", "too full"));

  copy_plain(g_run.language, sizeof(g_run.language), env->language);
  copy_plain(g_run.os_version, sizeof(g_run.os_version), env->os_version);
  copy_plain(g_run.ota_version, sizeof(g_run.ota_version), env->ota_version);
  g_run.ota_mode = env->ota_mode;
  g_run.started_ms = env->now_ms;
  return 0;
}

int ota_stage_next(struct ota_stage_request *request)
{
  if (!g_run.open)
    return refuse(-EPERM, "staging", "not running");
  while (g_run.current < g_run.count && g_run.files[g_run.current].done)
    g_run.current++;
  if (g_run.current == g_run.count)
    return 0;

  const struct ota_file *file = &g_run.files[g_run.current];
  uint32_t left = file->size - g_run.received;
  request->name = file->name;
  request->start = g_run.received;
  request->size = left < OTA_STAGE_SLICE ? left : OTA_STAGE_SLICE;
  g_run.asked = request->start + request->size;
  return 1;
}

int ota_stage_data(const char *name, uint32_t start, const void *data, uint32_t size)
{
  char path[128];
  if (!g_run.open)
    return refuse(-EPERM, "staging", "not running");
  if (g_run.current >= g_run.count || strcmp(name, g_run.files[g_run.current].name) || !size ||
      start != g_run.received || size > g_run.asked - g_run.received)
    return -ESTALE;

  struct ota_file *file = &g_run.files[g_run.current];
  snprintf(path, sizeof(path), STAGE_DIR "/%s", file->name);
  if (g_run.fd < 0)
    {
      g_run.fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
      if (g_run.fd < 0)
        return end_run(refuse(-EIO, file->name, "cannot be created"));
      md5_start(&g_run.md5);
    }

  for (uint32_t done = 0; done < size; )
    {
      ssize_t put = write(g_run.fd, (const uint8_t *)data + done, size - done);
      if (put <= 0)
        return end_run(refuse(-EIO, file->name, "write error"));
      done += (uint32_t)put;
      alive();
    }

  md5_add(&g_run.md5, data, size);
  g_run.received += size;
  if (g_run.received < file->size)
    return 0;

  char text[33];
  int synced = fsync(g_run.fd), closed = close(g_run.fd);
  g_run.fd = -1;
  g_run.received = g_run.asked = 0;
  if (synced || closed)
    return end_run(refuse(-EIO, file->name, "write error"));
  md5_text(&g_run.md5, text);
  int result = strcasecmp(text, file->md5) ? -EBADMSG : check_file(path, file);
  if (!result)
    {
      file->done = true;
      g_run.complete += file->size;
      g_run.attempts = 0;
      return 0;
    }

  refuse(result, file->name, file_problem(result));
  if (unlink(path) || ++g_run.attempts == ATTEMPTS || result == -EILSEQ)
    return end_run(-EBADMSG);
  return 0;                              /* ota_stage_next() asks for it from the start */
}

int ota_stage_finish(int64_t now_ms)
{
  char text[512], path[128];
  struct ota_stage_request request;

  int result = ota_stage_next(&request);
  if (result < 0)
    return result;
  if (result)
    return refuse(-EPERM, request.name, "not complete");

  int64_t took = g_run.started_ms > 0 && now_ms > g_run.started_ms ? now_ms - g_run.started_ms : 0;
  snprintf(text, sizeof(text),
           "{\"Language\":\"%s\",\"OsVersion\":\"%s\",\"OtaVersion\":\"%s\",\"OtaMode\":%d,"
           "\"OtaTransferResultCode\":0,\"OtaInstallResultCode\":-1,\"OtaInstallResultCodeString\":\"pending\","
           "\"OtaTransferStartTimestampMs\":%lld,\"OtaTransferDurationMs\":%lld,"
           "\"OtaInstallStartTimestampMs\":0,\"OtaInstallDurationMs\":0}",
           g_run.language, g_run.os_version, g_run.ota_version, g_run.ota_mode,
           (long long)g_run.started_ms, (long long)took);
  result = write_file(STAGE_DIR "/" RUNTIME_INFO, text);
  if (!result && g_run.switch_slot)
    result = write_file(STAGE_DIR "/" SLOT_MARKER, "{\"NandResourceUpdate\":true}");
  if (result)
    return end_run(refuse(result, STAGE_DIR, "write error"));

  /* From here on everything is judged by what a fresh mount reads from the chip. */
  result = scrub();
  if (result)
    return end_run(result);
  for (int i = 0; i < g_run.count; i++)
    if (g_run.files[i].mode != 3)
      {
        snprintf(path, sizeof(path), STAGE_DIR "/%s", g_run.files[i].name);
        result = check_file(path, &g_run.files[i]);
        if (result)
          {
            refuse(result, g_run.files[i].name, file_problem(result));
            return end_run(-EBADMSG);
          }
      }

  if (write_file(STAGE_DIR "/" MANIFEST_NEW, g_run.manifest) ||
      rename(STAGE_DIR "/" MANIFEST_NEW, STAGE_DIR "/" MANIFEST))
    return end_run(refuse(-EIO, MANIFEST, "write error"));
  result = scrub();
  if (result)
    return end_run(result);

  drop_run();
  result = storage_data_writable(false);
  return result ? refuse(result, "nand_data", "cannot be remounted") : 0;
}

int ota_stage_clear(void)
{
  if (!boot_may(STORAGE_WRITES))
    {
      drop_run();
      storage_data_writable(false);
      return read_only();
    }

  drop_run();
  int result = storage_data_writable(true);
  if (!result && exists(STAGE_DIR))
    result = empty_folder(RUNTIME_INFO);
  int back = storage_data_writable(false);
  return result || back ? refuse(result ? result : back, STAGE_DIR, "cannot be emptied") : 0;
}

void ota_stage_progress(uint32_t *received, uint32_t *total)
{
  *received = g_run.complete + g_run.received;
  *total = g_run.total;
}

/* Stock: sys_otaMode_enter 0x105c1ddc. The recovery looks at bit 0x800000 and at the files; no NOR is written. */
int ota_stage_enter_recovery(int battery_percent, void (*reset)(void))
{
  enum { BOOT_MODE = 0x40080038, REBOOT_PARAM = 0x20100400, MODE_OTA = 0x810000 };
  struct ota_package_report staged;

  if (!boot_may(BOOT_ALLOW_RECOVERY))
    return refuse(-EROFS, "this image", "cannot start the installer");
  if (g_run.open)
    return refuse(-EBUSY, "staging", "still running");
  if (storage_validation_state() && !boot_stuck())
    return refuse(-EBUSY, "this firmware", "still on trial: a reset rolls back");
  if (low_battery(battery_percent))      /* again: it was enough when the transfer began, and what the recovery does now takes the most */
    return -EAGAIN;
  if (!ota_stage_staged_ok(&staged))
    {
      refuse(-ENODATA, "staged package", staged.problem);
      return -ENODATA;
    }

  uint32_t mode = port_rd32(BOOT_MODE), parameter = port_rd32(REBOOT_PARAM);
  port_wr32(BOOT_MODE, (mode | MODE_OTA) & ~0xfu);
  port_wr32(REBOOT_PARAM, 0);
  bool accepted = (port_rd32(BOOT_MODE) & MODE_OTA) == MODE_OTA;
  if (accepted)
    reset();
  port_wr32(BOOT_MODE, mode);            /* still here: a later reset must not end in the recovery unasked */
  port_wr32(REBOOT_PARAM, parameter);
  return accepted ? refuse(-EIO, "reset", "returned") : refuse(-EIO, "boot mode", "not accepted");
}

#else /* BOOT_CODE(STORAGE_WRITES) */

int ota_stage_ready(int battery_percent) { return read_only(); }

int ota_stage_begin(const char *info, size_t size, const struct ota_stage_env *env) { return read_only(); }
int ota_stage_next(struct ota_stage_request *request) { return read_only(); }
int ota_stage_data(const char *name, uint32_t start, const void *data, uint32_t size) { return read_only(); }
int ota_stage_finish(int64_t now_ms) { return read_only(); }
int ota_stage_clear(void) { return read_only(); }
void ota_stage_progress(uint32_t *received, uint32_t *total) { *received = *total = 0; }
int ota_stage_enter_recovery(int battery_percent, void (*reset)(void)) { return read_only(); }

#endif
