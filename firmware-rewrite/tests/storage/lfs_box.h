/* One littlefs version behind a table of functions, so that two versions can look at the same chip. */
#ifndef LFS_BOX_H
#define LFS_BOX_H

#include <stdbool.h>
#include <stdint.h>

struct box_io
{
  int (*read)(void *ctx, uint32_t page, uint32_t count, void *to);
  int (*program)(void *ctx, uint32_t page, uint32_t count, const void *from);
  int (*erase)(void *ctx, uint32_t block);
  void *ctx;
  uint32_t blocks;
};

enum { BOX_RD = 1, BOX_WR = 2, BOX_CREAT = 4, BOX_TRUNC = 0x20 };

struct box
{
  const char *version;
  uint32_t disk_version;
  int (*format)(const struct box_io *io);
  void *(*mount)(const struct box_io *io, int *error);
  void (*unmount)(void *fs);
  int (*used)(void *fs);                 /* blocks */
  void *(*open)(void *fs, const char *path, int flags, int *error);
  int (*read)(void *file, void *to, uint32_t size);
  int (*write)(void *file, const void *from, uint32_t size);
  int (*sync)(void *file);
  int (*close)(void *file);
  int (*stat)(void *fs, const char *path, bool *folder, uint32_t *size);
  int (*remove)(void *fs, const char *path);
  int (*mkdir)(void *fs, const char *path);
  int (*rename)(void *fs, const char *from, const char *to);
  int (*list)(void *fs, const char *path, int index, char name[257], bool *folder);   /* 1, 0 = end */
};

const struct box *lfs_box_new(void);     /* the version R8 builds with */
const struct box *lfs_box_old(void);     /* the one closest to stock's */

#endif
