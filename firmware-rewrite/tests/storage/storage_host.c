/* The driver itself, with the NuttX end of it (mounting) replaced by littlefs linked into the test. */
#define HOST_FILES_IMPLEMENTATION
#include "host_files.h"
#include "../../bsp/storage.c"
#include "lfs_box.h"
#include "nand_sim.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>

static void *g_fs[STORAGE_PARTS];
static bool g_fs_rw[STORAGE_PARTS];
int host_open_files;

static int io_read(void *ctx, uint32_t page, uint32_t count, void *to)
{ return storage_read((enum storage_part)(intptr_t)ctx, page, count, to); }

static int io_program(void *ctx, uint32_t page, uint32_t count, const void *from)
{
#if BOOT_CODE(STORAGE_WRITES)
  if (g_fs_rw[(intptr_t)ctx])
    return storage_program((enum storage_part)(intptr_t)ctx, page, count, from);
#endif
  return -EROFS;
}

static int io_erase(void *ctx, uint32_t block)
{
#if BOOT_CODE(STORAGE_WRITES)
  if (g_fs_rw[(intptr_t)ctx])
    return storage_erase((enum storage_part)(intptr_t)ctx, block);
#endif
  return -EROFS;
}

static int host_mount(int part, bool writable)
{
  struct box_io io = { io_read, io_program, io_erase, (void *)(intptr_t)part, storage_part_blocks(part) };
  int error;
  g_fs_rw[part] = writable;
  g_fs[part] = lfs_box_new()->mount(&io, &error);
  return error;
}

int storage_mount(void)
{
  int first = storage_init();
  if (first)
    return first;

  for (int part = 0; part < STORAGE_PARTS; part++)  /* one that does not mount does not keep the others from it */
    if (!g_fs[part])
      {
        int error = host_mount(part, false);
        first = first ? first : error;
      }

  return first;
}

static int remount_data(bool writable)
{
  if (host_open_files)
    return -EBUSY;
  if (g_fs[STORAGE_DATA])
    lfs_box_new()->unmount(g_fs[STORAGE_DATA]);
  g_fs[STORAGE_DATA] = NULL;
  int result = g_fs_rw[STORAGE_DATA] && !writable ? set_writable(false) : 0;
  forget_damage(STORAGE_DATA);
  if (!result && writable)
    result = set_writable(true);
  int mounted = host_mount(STORAGE_DATA, !result && writable);
  return result ? result : mounted;
}

int storage_data_writable(bool on) { return on && !boot_may(STORAGE_WRITES) ? -EROFS : remount_data(on); }

int storage_data_check(void)
{
  struct storage_status status;
  int result = remount_data(g_fs_rw[STORAGE_DATA]);
  storage_get_status(&status);
  return result ? result : (int)status.uncorrectable[STORAGE_DATA];
}

void host_files_reset(void)
{
  memset(&g, 0, sizeof(g));
  memset(g_fs, 0, sizeof(g_fs));
  memset(g_fs_rw, 0, sizeof(g_fs_rw));
  host_open_files = 0;
  sim_unlock();
}

/* ---------------------------------------------------------------------------------------------- files --- */

static void *find(const char **path)
{
  for (int part = 0; part < STORAGE_PARTS; part++)
    {
      const char *root = storage_part_path(part);
      size_t size = strlen(root);
      if (!strncmp(*path, root, size) && ((*path)[size] == '/' || !(*path)[size]))
        {
          *path += size;
          if (!**path)
            *path = "/";
          return g_fs[part];
        }
    }

  return NULL;
}

static void *g_files[16];

static int fail(int error) { errno = error == -2 ? ENOENT : EIO; return -1; }

int host_open(const char *path, int flags, ...)
{
  void *fs = find(&path);
  int box = (flags & O_ACCMODE) == O_RDONLY ? BOX_RD : (flags & O_ACCMODE) == O_WRONLY ? BOX_WR : BOX_RD | BOX_WR;
  int error = -2;
  box |= (flags & O_CREAT ? BOX_CREAT : 0) | (flags & O_TRUNC ? BOX_TRUNC : 0);
  for (int fd = 3; fs && fd < 16; fd++)
    if (!g_files[fd])
      {
        g_files[fd] = lfs_box_new()->open(fs, path, box, &error);
        if (!g_files[fd])
          break;
        host_open_files++;
        return fd;
      }

  return fail(error);
}

ssize_t host_read(int fd, void *to, size_t size)
{ int got = lfs_box_new()->read(g_files[fd], to, (uint32_t)size); return got < 0 ? fail(got) : got; }
ssize_t host_write(int fd, const void *from, size_t size)
{ int put = lfs_box_new()->write(g_files[fd], from, (uint32_t)size); return put < 0 ? fail(put) : put; }
int host_fsync(int fd) { int r = lfs_box_new()->sync(g_files[fd]); return r ? fail(r) : 0; }

int host_close(int fd)
{
  int result = lfs_box_new()->close(g_files[fd]);
  g_files[fd] = NULL;
  host_open_files--;
  return result ? fail(result) : 0;
}

int host_stat(const char *path, struct stat *st)
{
  void *fs = find(&path);
  bool folder;
  uint32_t size;
  int result = fs ? lfs_box_new()->stat(fs, path, &folder, &size) : -2;
  if (result)
    return fail(result);
  memset(st, 0, sizeof(*st));
  st->st_size = size;
  st->st_mode = folder ? S_IFDIR | 0755 : S_IFREG | 0644;
  return 0;
}

int host_statfs(const char *path, struct statfs *out)
{
  void *fs = find(&path);
  int used = fs ? lfs_box_new()->used(fs) : -1;
  if (used < 0)
    return fail(used);
  memset(out, 0, sizeof(*out));
  out->f_bsize = STORAGE_BLOCK_SIZE;
  out->f_blocks = 539;
  out->f_bfree = out->f_bavail = (uint64_t)(539 - used);
  return 0;
}

static int on_path(const char *path, int (*call)(void *, const char *))
{ void *fs = find(&path); int r = fs ? call(fs, path) : -2; return r ? fail(r) : 0; }
int host_unlink(const char *path) { return on_path(path, lfs_box_new()->remove); }
int host_rmdir(const char *path) { return on_path(path, lfs_box_new()->remove); }
int host_mkdir(const char *path, mode_t mode) { (void)mode; return on_path(path, lfs_box_new()->mkdir); }

int host_rename(const char *from, const char *to)
{
  void *a = find(&from), *b = find(&to);
  int result = a && a == b ? lfs_box_new()->rename(a, from, to) : -2;
  return result ? fail(result) : 0;
}

struct host_dir { void *fs; char path[256]; int index; struct dirent entry; };

DIR *host_opendir(const char *path)
{
  void *fs = find(&path);
  bool folder = false;
  uint32_t size;
  if (!fs || lfs_box_new()->stat(fs, path, &folder, &size) || !folder)
    return fail(-2), NULL;
  struct host_dir *dir = calloc(1, sizeof(*dir));
  dir->fs = fs;
  snprintf(dir->path, sizeof(dir->path), "%s", path);
  return (DIR *)dir;
}

struct dirent *host_readdir(DIR *p)
{
  struct host_dir *dir = (struct host_dir *)p;
  char name[257];
  bool folder;
  if (lfs_box_new()->list(dir->fs, dir->path, dir->index++, name, &folder) != 1)
    return NULL;
  snprintf(dir->entry.d_name, sizeof(dir->entry.d_name), "%s", name);
  dir->entry.d_type = folder ? DT_DIR : DT_REG;
  return &dir->entry;
}

int host_closedir(DIR *dir) { free(dir); return 0; }

const void *host_map(void) { return &g_map; }
bool host_protected(void) { return !g.writable; }
int host_unlock(void) { return set_writable(true); }       /* the driver's own lock, without the one in front of it */
