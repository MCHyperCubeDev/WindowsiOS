#ifndef HV_ANDROID_DISPLAY_SOURCES_H
#define HV_ANDROID_DISPLAY_SOURCES_H

#include "virtio_gpu.h"

/* Keep VirtIO output IDs unchanged; RAMFB is a separate host-side view. */
#define HV_DISPLAY_RAMFB HV_GPU_SCANOUTS
#define HV_DISPLAY_SOURCES (HV_GPU_SCANOUTS + 1)

/* The RAMFB view must have an initialized mutex and dma_fd = -1.
 * Returns its previous snapshot if the device lock is busy. */
HvFbDisplay *hv_display_source(HvVirtioGpu *gpu, HvFbDisplay *ramfb, unsigned id);
/* Call with the returned framebuffer's mutex held. */
int hv_display_source_active(const HvFbDisplay *fb, unsigned id);

#endif
