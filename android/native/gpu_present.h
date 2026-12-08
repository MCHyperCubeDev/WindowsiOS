#ifndef HV_GPU_PRESENT_H
#define HV_GPU_PRESENT_H

#include "fb_display.h"
#include <android/native_window.h>

typedef struct {
    /* Called once after the source is no longer read. Direct DMA-BUF keeps it locked. */
    void (*release_source)(void *);
    void *opaque;
    uint64_t copy_ticks, copy_wait_ticks;
    int busy; /* 1: GLES slots; 2: producer/Vulkan slot. */
} HvGpuDraw;

void hv_android_gpu_surface_changed(void);
int hv_android_gpu_draw(ANativeWindow *window, const HvFbDisplay *fb, HvGpuDraw *draw);
int hv_android_gpu_swap(void);

#endif
