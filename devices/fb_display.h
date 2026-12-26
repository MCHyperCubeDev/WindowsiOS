#ifndef WINVM_FB_DISPLAY_H
#define WINVM_FB_DISPLAY_H

#include <pthread.h>
#include <stdint.h>

#include "fw_cfg.h"
#include "machine.h"
#include "pcie.h"

/* Set in the bundled Android EDK2's RAMFB config, which has no VirtIO GOP. */
#define HV_RAMFB_BOOT_CONSOLE 0x57494f53u
#define HV_FB_AR24 0x34325241u /* BGRA8 in memory */
#define HV_FB_XR24 0x34325258u /* BGRX8 */
#define HV_FB_AB24 0x34324241u /* RGBA8 */
#define HV_FB_XB24 0x34324258u /* RGBX8 */
#define HV_FB_AB30 0x30334241u /* RGB10A2, red in the low bits */

/* Linear framebuffer display supporting QEMU `ramfb` (etc/ramfb in fw_cfg, used by
   EDK2 ArmVirtQemu GOP -> winload.efi -> Windows 11 BasicDisplay.sys + DWM)
   as well as optional VBE/bochs scanout. Zero MMIO exits per pixel write! */

typedef struct HvFbDisplay {
    HvMachine *m;
    pthread_mutex_t mu;

    /* Active scanout geometry (protected by mu) */
    uint64_t fb_pa;
    const uint8_t *fb_host;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t fourcc; /* DRM fourcc, e.g. XR24 / AR24 (32-bit BGRX) */
    int active;
    int virtio_scanout;
    int ramfb_boot_console;
    uint8_t *ramfb_config; /* Owned by fw_cfg and included in VM checkpoints. */
#ifdef __ANDROID__
    int dma_fd; /* Owned by the active frame, protected by mu. */
    uint32_t dma_offset;
    uint64_t generation;
    uint64_t updates;
    int blob_waiting_for_flush;
#endif

    /* Metal presenter handle (created lazily by fb_metal.m) */
    void *metal;
} HvFbDisplay;

HvFbDisplay *hv_fb_display_create(HvMachine *m, HvFwCfg *fw_cfg);
/* Thread-safe snapshot of current scanout pointer and dimensions; returns 0 if active, -1 if not yet set. */
int hv_fb_display_get_frame(HvFbDisplay *fb, const uint8_t **pixels, uint32_t *w, uint32_t *h, uint32_t *stride);
int hv_fb_display_set_frame(HvFbDisplay *fb, uint64_t fb_pa, const uint8_t *pixels,
                            uint32_t w, uint32_t h, uint32_t stride, uint32_t fourcc);
#ifdef __ANDROID__
typedef struct {
    const uint8_t *pixels;
    uint32_t width, height, stride, fourcc;
} HvFbImage;

int hv_fb_display_ramfb_image(HvFbDisplay *fb, HvFbImage *image);
uint64_t hv_fb_display_sequence(void);
void hv_fb_display_wake(void);
/* Monotonic, bounded wait; a notification between capture and wait is not lost. */
int hv_fb_display_wait(uint64_t sequence, unsigned timeout_ms);
/* Takes ownership of fd only on success. */
int hv_fb_display_set_dma_frame(HvFbDisplay *fb, const uint8_t *pixels, uint32_t w,
                               uint32_t h, uint32_t stride, uint32_t fourcc,
                               int fd, uint32_t offset);
void hv_fb_display_flush_blob(HvFbDisplay *fb);
#endif
void hv_fb_display_clear_frame(HvFbDisplay *fb);
void hv_fb_display_use_ramfb(HvFbDisplay *fb);
void hv_fb_display_reset(HvFbDisplay *fb);

/* Metal layer presentation & PNG screenshot helpers (implemented in devices/fb_metal.m) */
void hv_fb_metal_set_layer(HvFbDisplay *fb, void *ca_metal_layer);
uint64_t hv_fb_metal_frames(HvFbDisplay *fb);
int hv_fb_save_png(HvFbDisplay *fb, const char *path);

#endif
