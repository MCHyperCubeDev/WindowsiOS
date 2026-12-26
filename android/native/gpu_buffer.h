#ifndef WINDOWS_ANDROID_GPU_BUFFER_H
#define WINDOWS_ANDROID_GPU_BUFFER_H

#include "fb_display.h"
#include <android/hardware_buffer.h>

#define HV_GPU_BUFFER_COUNT 3

typedef struct {
    AHardwareBuffer *buffer;
    uint64_t copy_ticks, wait_ticks;
} HvGpuBufferFrame;

/* The caller must retire the slot's GLES fence before reuse and retain the
 * source for the duration of this call. Returns 1 after the Vulkan copy has
 * completed, 0 when the producer/slot is busy (skip), -1 for upload fallback.
 * The returned buffer is borrowed until this slot is reused or reset. */
int hv_gpu_buffer_copy(const HvFbDisplay *fb, unsigned slot, HvGpuBufferFrame *frame);
void hv_gpu_buffer_reset(void);

#endif
