#include "fb_display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __ANDROID__
#include "gpu_trace.h"
#include <errno.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t frame_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t frame_changed;
static pthread_once_t frame_once = PTHREAD_ONCE_INIT;
static uint64_t frame_sequence;
static int frame_init_error;

static void init_frame_event(void) {
    pthread_condattr_t attributes;
    frame_init_error = pthread_condattr_init(&attributes);
    if (frame_init_error) return;
    frame_init_error = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    if (!frame_init_error) frame_init_error = pthread_cond_init(&frame_changed, &attributes);
    pthread_condattr_destroy(&attributes);
}

uint64_t hv_fb_display_sequence(void) {
    pthread_mutex_lock(&frame_mutex);
    uint64_t result = frame_sequence;
    pthread_mutex_unlock(&frame_mutex);
    return result;
}

void hv_fb_display_wake(void) {
    pthread_once(&frame_once, init_frame_event);
    pthread_mutex_lock(&frame_mutex);
    frame_sequence++;
    if (!frame_init_error) pthread_cond_broadcast(&frame_changed);
    pthread_mutex_unlock(&frame_mutex);
}

int hv_fb_display_wait(uint64_t sequence, unsigned timeout_ms) {
    pthread_once(&frame_once, init_frame_event);
    if (frame_init_error) return -1;
    if (timeout_ms > 100) timeout_ms = 100;
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline)) return -1;
    deadline.tv_nsec += (long)timeout_ms * 1000000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&frame_mutex);
    int error = 0;
    while (frame_sequence == sequence && !error)
        error = pthread_cond_timedwait(&frame_changed, &frame_mutex, &deadline);
    int changed = frame_sequence != sequence;
    pthread_mutex_unlock(&frame_mutex);
    return changed ? 1 : error == ETIMEDOUT ? 0 : -1;
}
#endif

/* RAMFBCfg written by EDK2 QemuRamFbDxe via fw_cfg DMA to "etc/ramfb" (28 bytes, big-endian):
   struct RAMFBCfg {
       uint64_t addr;
       uint32_t fourcc;
       uint32_t flags;
       uint32_t width;
       uint32_t height;
       uint32_t stride;
   } __attribute__((packed));
*/

static uint32_t be32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

static uint64_t be64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}

#define RAMFB_CONFIG_SIZE 28

enum FrameSource { RAMFB_UPDATE, RAMFB_FALLBACK, VIRTIO_2D, VIRTIO_BLOB };

static int set_frame(HvFbDisplay *fb, uint64_t fb_pa, const uint8_t *pixels,
                     uint32_t w, uint32_t h, uint32_t stride, uint32_t fourcc,
                     enum FrameSource source, int boot_console, int dma_fd, uint32_t dma_offset);

static const uint8_t *ramfb_pixels(HvFbDisplay *fb, uint64_t addr, uint32_t width,
                                   uint32_t height, uint32_t *stride) {
    if (width < 64 || width > 8192 || height < 64 || height > 8192) return NULL;
    if (*stride == 0) *stride = width * 4;
    if (*stride < width * 4 || *stride > 65536) return NULL;

    uint64_t total_bytes = (uint64_t)*stride * (height - 1) + (uint64_t)width * 4;
    return hv_phys_ptr(fb->m, addr, total_bytes);
}

static int set_ramfb(HvFbDisplay *fb, const uint8_t *data, enum FrameSource source) {
    uint64_t addr = be64(data);
    uint32_t fourcc = be32(data + 8), width = be32(data + 16), height = be32(data + 20), stride = be32(data + 24);
    const uint8_t *host_ptr = ramfb_pixels(fb, addr, width, height, &stride);
    if (!host_ptr) {
        fprintf(stderr, "winvm: ramfb ignored invalid PA 0x%llx (%ux%u stride %u)\n",
                (unsigned long long)addr, width, height, stride);
        return -1;
    }
    return set_frame(fb, addr, host_ptr, width, height, stride, fourcc,
                     source, be32(data + 12) == HV_RAMFB_BOOT_CONSOLE, -1, 0);
}

#ifdef __ANDROID__
int hv_fb_display_ramfb_image(HvFbDisplay *fb, HvFbImage *image) {
    const uint8_t *data = fb->ramfb_config;
    if (!data) return -1;
    image->width = be32(data + 16);
    image->height = be32(data + 20);
    image->stride = be32(data + 24);
    image->fourcc = be32(data + 8);
    image->pixels = ramfb_pixels(fb, be64(data), image->width, image->height, &image->stride);
    return image->pixels ? 0 : -1;
}
#endif

static void on_ramfb_write(void *opaque, const uint8_t *data, uint32_t len) {
    if (len >= RAMFB_CONFIG_SIZE) set_ramfb(opaque, data, RAMFB_UPDATE);
}

HvFbDisplay *hv_fb_display_create(HvMachine *m, HvFwCfg *fw_cfg) {
    HvFbDisplay *fb = calloc(1, sizeof *fb);
    fb->m = m;
#ifdef __ANDROID__
    fb->dma_fd = -1;
#endif
    pthread_mutex_init(&fb->mu, NULL);
    if (fw_cfg) {
        int index = hv_fw_cfg_add_writable_file(fw_cfg, "etc/ramfb", RAMFB_CONFIG_SIZE, on_ramfb_write, fb);
        if (index >= 0) fb->ramfb_config = fw_cfg->files[index].data;
    }
    return fb;
}

int hv_fb_display_get_frame(HvFbDisplay *fb, const uint8_t **pixels, uint32_t *w, uint32_t *h, uint32_t *stride) {
    if (!fb) return -1;
    pthread_mutex_lock(&fb->mu);
    if (!fb->active || !fb->fb_host || !fb->width || !fb->height) {
        pthread_mutex_unlock(&fb->mu);
        return -1;
    }
    *pixels = fb->fb_host;
    *w = fb->width;
    *h = fb->height;
    *stride = fb->stride;
    pthread_mutex_unlock(&fb->mu);
    return 0;
}

static int set_frame(HvFbDisplay *fb, uint64_t fb_pa, const uint8_t *pixels,
                     uint32_t w, uint32_t h, uint32_t stride, uint32_t fourcc,
                     enum FrameSource source, int boot_console, int dma_fd, uint32_t dma_offset) {
    if (!fb || !pixels || w < 64 || h < 64 || stride < w * 4u ||
        (uint64_t)stride * (h - 1) + (uint64_t)w * 4 > UINT32_MAX)
        return -1;
    pthread_mutex_lock(&fb->mu);
    if (source == RAMFB_UPDATE && fb->virtio_scanout) {
        pthread_mutex_unlock(&fb->mu);
        return 0;
    }
    fb->virtio_scanout = source == VIRTIO_2D || source == VIRTIO_BLOB;
#ifdef __ANDROID__
    fb->blob_waiting_for_flush = source == VIRTIO_BLOB;
#endif
    fb->fb_pa = fb_pa;
    fb->fb_host = pixels;
    fb->width = w;
    fb->height = h;
    fb->stride = stride;
    fb->fourcc = fourcc;
    fb->active = 1;
    if (!fb->virtio_scanout) fb->ramfb_boot_console = boot_console;
#ifdef __ANDROID__
    if (fb->dma_fd >= 0) close(fb->dma_fd);
    fb->dma_fd = dma_fd;
    fb->dma_offset = dma_offset;
    fb->generation++;
    if (source == VIRTIO_2D) fb->updates++;
    GPU_TRACE(SCANOUT, fb->generation, fb->updates, source, w, h, fourcc);
#else
    (void)dma_fd;
    (void)dma_offset;
#endif
    pthread_mutex_unlock(&fb->mu);
#ifdef __ANDROID__
    hv_fb_display_wake();
#endif
    return 0;
}

int hv_fb_display_set_frame(HvFbDisplay *fb, uint64_t fb_pa, const uint8_t *pixels,
                            uint32_t w, uint32_t h, uint32_t stride, uint32_t fourcc) {
    return set_frame(fb, fb_pa, pixels, w, h, stride, fourcc, VIRTIO_2D, 0, -1, 0);
}

#ifdef __ANDROID__
int hv_fb_display_set_dma_frame(HvFbDisplay *fb, const uint8_t *pixels, uint32_t w,
                               uint32_t h, uint32_t stride, uint32_t fourcc,
                               int fd, uint32_t offset) {
    return set_frame(fb, 0, pixels, w, h, stride, fourcc, VIRTIO_BLOB, 0, fd, offset);
}

void hv_fb_display_flush_blob(HvFbDisplay *fb) {
    pthread_mutex_lock(&fb->mu);
    fb->blob_waiting_for_flush = 0;
    fb->updates++;
    GPU_TRACE(FLUSH, fb->generation, fb->updates, 0, 0, 0, 0);
    pthread_mutex_unlock(&fb->mu);
    hv_fb_display_wake();
}
#endif

void hv_fb_display_clear_frame(HvFbDisplay *fb) {
    if (!fb) return;
    pthread_mutex_lock(&fb->mu);
    fb->active = 0;
    fb->virtio_scanout = 0;
    fb->ramfb_boot_console = 0;
    fb->fb_host = NULL;
#ifdef __ANDROID__
    if (fb->dma_fd >= 0) close(fb->dma_fd);
    fb->dma_fd = -1;
    fb->blob_waiting_for_flush = 0;
    fb->generation++;
    GPU_TRACE(CLEAR, fb->generation, fb->updates, 0, 0, 0, 0);
#endif
    pthread_mutex_unlock(&fb->mu);
#ifdef __ANDROID__
    hv_fb_display_wake();
#endif
}

void hv_fb_display_use_ramfb(HvFbDisplay *fb) {
    if (fb && (!fb->ramfb_config || set_ramfb(fb, fb->ramfb_config, RAMFB_FALLBACK)))
        hv_fb_display_clear_frame(fb);
}

void hv_fb_display_reset(HvFbDisplay *fb) {
    if (fb && fb->ramfb_config) memset(fb->ramfb_config, 0, RAMFB_CONFIG_SIZE);
    hv_fb_display_clear_frame(fb);
}
