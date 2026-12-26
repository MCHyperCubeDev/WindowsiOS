#ifndef WINDOWS_DISK_FILES_H
#define WINDOWS_DISK_FILES_H
#include <stdint.h>

typedef struct DiskFiles DiskFiles;
typedef int (*DiskFileEntry)(void *context, const char *name, int directory, int64_t size);
typedef int (*DiskFileProgress)(void *context, int64_t done);

DiskFiles *disk_files_open(const char *image, int writable, const char *pause_file);
int disk_files_select(DiskFiles *disk, int64_t offset, int64_t length);
int disk_files_list(DiskFiles *disk, const char *path, DiskFileEntry entry, void *context);
int disk_files_export(DiskFiles *disk, const char *path, int output, DiskFileProgress progress, void *context);
int disk_files_import(DiskFiles *disk, const char *path, int input, DiskFileProgress progress, void *context);
int disk_files_mkdir(DiskFiles *disk, const char *path);
int disk_files_delete(DiskFiles *disk, const char *path);
int disk_files_rename(DiskFiles *disk, const char *path, const char *destination);
int disk_files_close(DiskFiles *disk);

#endif
