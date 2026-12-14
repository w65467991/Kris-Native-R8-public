/* Compiled once per littlefs version into a library of its own. The parameters are stock's, read from
 * littlefs_bind 0x1086ed60 and equal to what NuttX 12.10 computes with the options in docs/hw/storage.md. */
#include "lfs_box.h"
#include "lfs.h"

#include <stdlib.h>
#include <string.h>

struct fs { lfs_t lfs; struct lfs_config cfg; struct box_io io; };
struct file { struct fs *fs; lfs_file_t file; };

static int bd_read(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, void *to, lfs_size_t size)
{
  struct box_io *io = c->context;
  return io->read(io->ctx, block * 64 + off / 2048, size / 2048, to);
}

static int bd_prog(const struct lfs_config *c, lfs_block_t block, lfs_off_t off, const void *from, lfs_size_t size)
{
  struct box_io *io = c->context;
  return io->program(io->ctx, block * 64 + off / 2048, size / 2048, from);
}

static int bd_erase(const struct lfs_config *c, lfs_block_t block)
{
  struct box_io *io = c->context;
  return io->erase(io->ctx, block);
}

static int bd_sync(const struct lfs_config *c) { (void)c; return 0; }

static struct fs *new_fs(const struct box_io *io)
{
  struct fs *fs = calloc(1, sizeof(*fs));
  fs->io = *io;
  fs->cfg = (struct lfs_config)
  {
    .context = &fs->io, .read = bd_read, .prog = bd_prog, .erase = bd_erase, .sync = bd_sync,
    .read_size = 8192, .prog_size = 2048, .block_size = 131072, .block_count = io->blocks, .block_cycles = 200,
    .cache_size = 8192, .lookahead_size = (io->blocks + 63) / 64 * 8,
  };
  return fs;
}

static int box_format(const struct box_io *io)
{
  struct fs *fs = new_fs(io);
  int result = lfs_format(&fs->lfs, &fs->cfg);
  free(fs);
  return result;
}

static void *box_mount(const struct box_io *io, int *error)
{
  struct fs *fs = new_fs(io);
  *error = lfs_mount(&fs->lfs, &fs->cfg);
  if (!*error)
    return fs;
  free(fs);
  return NULL;
}

static void box_unmount(void *p) { struct fs *fs = p; lfs_unmount(&fs->lfs); free(fs); }
static int box_used(void *p) { return (int)lfs_fs_size(&((struct fs *)p)->lfs); }

static void *box_open(void *p, const char *path, int flags, int *error)
{
  struct file *file = calloc(1, sizeof(*file));
  int lfs_flags = flags & 3;
  file->fs = p;
  if (flags & BOX_CREAT)
    lfs_flags |= LFS_O_CREAT;
  if (flags & BOX_TRUNC)
    lfs_flags |= LFS_O_TRUNC;
  *error = lfs_file_open(&file->fs->lfs, &file->file, path, lfs_flags);
  if (!*error)
    return file;
  free(file);
  return NULL;
}

static int box_read(void *p, void *to, uint32_t size)
{ struct file *f = p; return lfs_file_read(&f->fs->lfs, &f->file, to, size); }
static int box_write(void *p, const void *from, uint32_t size)
{ struct file *f = p; return lfs_file_write(&f->fs->lfs, &f->file, from, size); }
static int box_sync(void *p) { struct file *f = p; return lfs_file_sync(&f->fs->lfs, &f->file); }

static int box_close(void *p)
{
  struct file *f = p;
  int result = lfs_file_close(&f->fs->lfs, &f->file);
  free(f);
  return result;
}

static int box_stat(void *p, const char *path, bool *folder, uint32_t *size)
{
  struct lfs_info info;
  int result = lfs_stat(&((struct fs *)p)->lfs, path, &info);
  if (!result)
    {
      *folder = info.type == LFS_TYPE_DIR;
      *size = *folder ? 0 : info.size;
    }

  return result;
}

static int box_remove(void *p, const char *path) { return lfs_remove(&((struct fs *)p)->lfs, path); }
static int box_mkdir(void *p, const char *path) { return lfs_mkdir(&((struct fs *)p)->lfs, path); }
static int box_rename(void *p, const char *a, const char *b) { return lfs_rename(&((struct fs *)p)->lfs, a, b); }

static int box_list(void *p, const char *path, int index, char name[257], bool *folder)
{
  struct fs *fs = p;
  struct lfs_info info;
  lfs_dir_t dir;
  int result = lfs_dir_open(&fs->lfs, &dir, path);
  if (result)
    return result;
  do
    result = lfs_dir_read(&fs->lfs, &dir, &info);
  while (result == 1 && index-- > 0);
  if (result == 1)
    {
      strcpy(name, info.name);
      *folder = info.type == LFS_TYPE_DIR;
    }

  lfs_dir_close(&fs->lfs, &dir);
  return result;
}

#define TEXT2(a) #a
#define TEXT(a) TEXT2(a)

__attribute__((visibility("default"))) const struct box *BOX_NAME(void)
{
  static const struct box box =
  {
    TEXT(LFS_TAG), LFS_DISK_VERSION, box_format, box_mount, box_unmount, box_used, box_open,
    box_read, box_write, box_sync, box_close, box_stat, box_remove, box_mkdir, box_rename, box_list
  };
  return &box;
}
