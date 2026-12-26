#include "display_sources.h"

_Static_assert(HV_DISPLAY_RAMFB == 2, "Keep ScreenSelection.RAMFB in sync with native display IDs");

HvFbDisplay *hv_display_source(HvVirtioGpu *gpu, HvFbDisplay *ramfb, unsigned id) {
    if (id < HV_GPU_SCANOUTS) return hv_virtio_gpu_output(gpu, id);
    if (id != HV_DISPLAY_RAMFB || !gpu || !gpu->fb) return NULL;
    if (pthread_mutex_trylock(&gpu->vio.m->dev_mu) != 0) return ramfb;
    if (pthread_mutex_trylock(&ramfb->mu) != 0) {
        pthread_mutex_unlock(&gpu->vio.m->dev_mu);
        return ramfb;
    }
    HvFbImage image = {0};
    int active = hv_fb_display_ramfb_image(gpu->fb, &image) == 0;
    if (ramfb->active != active || ramfb->fb_host != image.pixels ||
        ramfb->width != image.width || ramfb->height != image.height ||
        ramfb->stride != image.stride || ramfb->fourcc != image.fourcc)
        ramfb->generation++;
    ramfb->active = active;
    ramfb->fb_host = active ? image.pixels : NULL;
    ramfb->width = image.width;
    ramfb->height = image.height;
    ramfb->stride = image.stride;
    ramfb->fourcc = image.fourcc;
    pthread_mutex_unlock(&ramfb->mu);
    pthread_mutex_unlock(&gpu->vio.m->dev_mu);
    return ramfb;
}

int hv_display_source_active(const HvFbDisplay *fb, unsigned id) {
    return fb && fb->active && fb->fb_host && fb->width && fb->height &&
        (id == HV_DISPLAY_RAMFB || (id < HV_GPU_SCANOUTS && fb->virtio_scanout));
}
