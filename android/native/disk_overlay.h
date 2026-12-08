#ifndef HV_ANDROID_DISK_OVERLAY_H
#define HV_ANDROID_DISK_OVERLAY_H

#include "disk.h"

int hv_snapshot_io(int fd, uint64_t offset, void *data, size_t size, int write);
struct HvDiskOverlay *hv_disk_overlay_open(const HvDisk *disk, const char *directory);
void hv_disk_overlay_close(struct HvDiskOverlay *overlay);
int hv_disk_overlay_sync(struct HvDiskOverlay *overlay);
int hv_disk_overlay_io(HvDisk *disk, uint64_t offset, void *data, uint64_t size, int write);
int hv_disk_overlay_snapshot(struct HvDiskOverlay *overlay, int fd, uint64_t offset, int write);

#endif
