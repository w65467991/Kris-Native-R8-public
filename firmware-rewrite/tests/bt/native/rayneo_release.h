/* What build_nuttx.py writes for an image with these drivers. */
#define RAYNEO_BLE_REVISION "native"
#define RAYNEO_KRIS_LENS 1
#define BSP_DISPLAY 1
#define BSP_POWER 1
#define BSP_MOTION 1
#define APP_SETTINGS 1
#include <pthread.h>
#include <sys/types.h>
#include <time.h>
#ifdef __APPLE__
static inline int pthread_cond_clockwait(pthread_cond_t *c, pthread_mutex_t *m, clockid_t clock, const struct timespec *until)
{
    struct timespec now, left;
    clock_gettime(clock, &now);
    left.tv_sec = until->tv_sec - now.tv_sec;
    left.tv_nsec = until->tv_nsec - now.tv_nsec;
    if (left.tv_nsec < 0) { left.tv_sec--; left.tv_nsec += 1000000000; }
    if (left.tv_sec < 0) left = (struct timespec){0, 0};
    return pthread_cond_timedwait_relative_np(c, m, &left);
}
#endif
#define section(name) unused            /* rayneo_main.c puts a text where the loader looks for it; Mach-O names sections otherwise */
