#ifndef HENGEVM_VIRTIO_GPU_H
#define HENGEVM_VIRTIO_GPU_H

#include <stdint.h>

#include "fb_display.h"
#include "virtio_gpu_backend.h"
#include "virtio.h"

#define HV_GPU_MAX_BACKING (64u * 1024u)
#define HV_GPU_SCANOUTS 2

typedef struct {
    HvFbDisplay *fb;
    uint32_t resource, pending;
    uint32_t x, y, width, height;
    uint32_t pending_x, pending_y, pending_width, pending_height;
} HvGpuScanout;

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint32_t padding;
} HvGpuBacking;

typedef struct HvVirtioGpuResource {
    struct HvVirtioGpuResource *next;
    uint32_t id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint8_t *shadow;
    uint8_t *readback;
    uint32_t shadow_size;
    uint32_t nbacking;
    HvGpuBacking *backing;
    struct iovec *iov;
    int backend;
    int backend_3d;
    int mapped;
    uint64_t map_offset;
    uint64_t map_size;
    void *map_ptr;
    uint64_t blob_size;
    uint32_t blob_flags;
    void *scanout_ptr;
    uint64_t scanout_size;
    int scanout_mapped;
} HvVirtioGpuResource;

typedef struct HvGpuContext {
    struct HvGpuContext *next;
    uint32_t id, flags, nlen;
    char name[64];
    /* Transient restore archive: fd is borrowed, valid only when tag != 0. */
    int archive_fd;
    uint64_t archive_tag;
} HvGpuContext;

typedef struct HvGpuPending HvGpuPending;

typedef struct HvVirtioGpu {
    HvVirtio vio;
    HvFbDisplay *fb;
    HvVirtioGpuBackend backend;
    HvVirtioGpuResource *resources;
    HvGpuContext *contexts;
    int checkpoint_dirty;
    const HvGpuContext *worker_contexts;
    int worker_restore_contexts, worker_restore_contexts_result;
    int worker_archive, worker_archive_result, worker_archive_import, worker_archive_fd;
    uint32_t worker_archive_id;
    uint64_t worker_archive_tag;
    pthread_mutex_t resource_mu, map_mu, worker_mu;
    pthread_cond_t worker_cv;
    pthread_t worker;
    int worker_started, worker_ready, worker_stop, worker_paused, worker_idle;
    unsigned worker_kicks;
    int worker_restore, worker_busy, worker_fences;
    int backend_context_used;
    uint64_t epoch, worker_epoch, worker_features;
    uint64_t worker_commands, worker_polls, worker_resets, worker_stale;
    pthread_mutex_t fence_mu;
    HvGpuPending *pending, *pending_tail;
    uint32_t next_fence;
    uint64_t fence_delivered, fence_failed;
    uint32_t diag_active_cmd, diag_stages, diag_rejected_capset, diag_context_capsets;
    uint64_t diag_last_error;
    uint64_t readback_frames, readback_errors;
    uint32_t readback_resource;
    int readback_error;
    uint32_t scanout_resource;
    uint32_t pending_scanout_resource;
    int edid_queried;
    int logged_attach_failure, logged_large_attach;
    HvGpuScanout outputs[HV_GPU_SCANOUTS];
    uint32_t preferred_width[HV_GPU_SCANOUTS], preferred_height[HV_GPU_SCANOUTS];
    uint32_t preferred_refresh_hz;
} HvVirtioGpu;

HvVirtioGpu *hv_virtio_gpu_create(HvMachine *m, HvPcie *bus, HvFbDisplay *fb);
uint16_t hv_virtio_gpu_subsystem(const HvVirtioGpu *gpu);
int hv_virtio_gpu_poll(HvVirtioGpu *gpu);
int hv_virtio_gpu_start_worker(HvVirtioGpu *gpu);
void hv_virtio_gpu_pause_worker(HvVirtioGpu *gpu, int pause);
int hv_virtio_gpu_snapshot_check(HvVirtioGpu *gpu);
/* Paused owner-thread call. fd remains caller-owned. Export fills contract tag.
 * Import requires the exact nonzero tag. Returns 0 or -1/errno. */
int hv_virtio_gpu_context_archive(HvVirtioGpu *gpu, uint32_t id, int import,
                                  int fd, uint64_t *tag);
/* Caller retains contexts and archive FDs. Worker must be paused; destination
 * contexts/resources empty. Pristine Neptune contexts may carry CTX2 archives;
 * create/import is transactional and runtime contexts retain no borrowed FDs.
 * Submitted sessions remain unsupported. Returns 0 or -1/errno. */
int hv_virtio_gpu_restore_contexts(HvVirtioGpu *gpu, const HvGpuContext *contexts);
void hv_virtio_gpu_stop(HvVirtioGpu *gpu);
#ifdef __ANDROID__
int hv_virtio_gpu_pending_image(HvVirtioGpu *gpu, HvFbImage *image);
int hv_virtio_gpu_copy_2d_backing(HvVirtioGpu *gpu, HvVirtioGpuResource *resource, uint8_t *pixels);
#endif
void hv_virtio_gpu_destroy(HvVirtioGpu *gpu);
HvFbDisplay *hv_virtio_gpu_output(HvVirtioGpu *gpu, unsigned id);
void hv_virtio_gpu_restore_outputs(HvVirtioGpu *gpu);
int hv_virtio_gpu_resize(HvVirtioGpu *gpu, unsigned id, uint32_t width, uint32_t height);

#endif
