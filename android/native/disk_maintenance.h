#ifndef WINDOWS_DISK_MAINTENANCE_H
#define WINDOWS_DISK_MAINTENANCE_H
#include "disk_files.h"

int disk_image_copy(const char *source, const char *destination, DiskFileProgress progress, void *context);
int disk_ntfs_resize(const char *program, const char *image, int64_t offset, int64_t length,
    int64_t target, int check, int lock, const char *log_path);

#endif
