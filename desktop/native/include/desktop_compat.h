#ifndef HV_DESKTOP_COMPAT_H
#define HV_DESKTOP_COMPAT_H
#include <sys/types.h>
#include <fcntl.h>
#include <stddef.h>
#include <unistd.h>
#include <time.h>

ssize_t hv_win_pread(int fd, void *buffer, size_t length, off_t offset);
ssize_t hv_win_pwrite(int fd, const void *buffer, size_t length, off_t offset);
int hv_win_ftruncate(int fd, off_t size);
int hv_win_fsync(int fd);
int hv_win_open(const char *path, int flags, ...);
#define pread hv_win_pread
#define pwrite hv_win_pwrite
#undef ftruncate
#define ftruncate hv_win_ftruncate
#define fsync hv_win_fsync
#define open hv_win_open
/* Winpthreads' default condition variables use realtime absolute deadlines. */
#define pthread_cond_timedwait_monotonic_np pthread_cond_timedwait
#endif
