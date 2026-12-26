#ifndef HV_ANDROID_LIVE_SNAPSHOT_H
#define HV_ANDROID_LIVE_SNAPSHOT_H

#include "winvirt.h"

#define HV_PAUSE_SLOT "paused"
#define HV_SNAPSHOT_GPU_BACKEND 1u
#define HV_SNAPSHOT_GPU_RESUME 2u
#define HV_SNAPSHOT_GPU_VENUS 4u
#define HV_SNAPSHOT_GPU_CONTEXTS 8u
#define HV_SNAPSHOT_GPU_FLAGS 15u

int hv_live_snapshot_settings(const char *directory, const char *name, uint64_t *memory_mb, int *cores,
                             uint32_t *gpu_flags);
int hv_live_snapshot_valid_name(const char *name);
void hv_live_snapshot_cleanup(const char *directory);
int hv_live_snapshot_consume_pause(const char *directory);
typedef void (*HvSnapshotProgress)(const char *stage, uint64_t done, uint64_t total);

/* Private same-version checkpoints. Restore returns -2 if RAM was partially replaced. */
int hv_live_snapshot(HvWinVirt *b, HvDisk *disk, const char *directory, const char *name,
                     uint64_t media_id, int save, HvSnapshotProgress progress);

#endif
