/* The POSIX calls of bsp/ota_stage.c, answered by littlefs on the simulated chip. */
#ifndef HOST_FILES_H
#define HOST_FILES_H

#include <dirent.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>

int host_open(const char *path, int flags, ...);
ssize_t host_read(int fd, void *to, size_t size);
ssize_t host_write(int fd, const void *from, size_t size);
int host_fsync(int fd);
int host_close(int fd);
int host_stat(const char *path, struct stat *st);
int host_statfs(const char *path, struct statfs *fs);
int host_unlink(const char *path);
int host_rmdir(const char *path);
int host_mkdir(const char *path, mode_t mode);
int host_rename(const char *from, const char *to);
DIR *host_opendir(const char *path);
struct dirent *host_readdir(DIR *dir);
int host_closedir(DIR *dir);
void host_files_reset(void);             /* after a power cut: forget everything open or mounted */
extern int host_open_files;

#ifndef HOST_FILES_IMPLEMENTATION
#  define open host_open
#  define read host_read
#  define write host_write
#  define fsync host_fsync
#  define close host_close
#  define stat(path, st) host_stat(path, st)
#  define statfs(path, fs) host_statfs(path, fs)
#  define unlink host_unlink
#  define rmdir host_rmdir
#  define mkdir host_mkdir
#  define rename host_rename
#  define opendir host_opendir
#  define readdir host_readdir
#  define closedir host_closedir
#endif

#endif
