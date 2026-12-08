#ifndef HENGEVM_VIRTIO_GPU_BACKEND_H
#define HENGEVM_VIRTIO_GPU_BACKEND_H

#include <stdint.h>
#include <sys/uio.h>

typedef struct HvGpuBox {
    uint32_t x, y, z, width, height, depth;
} HvGpuBox;

typedef struct HvGpuCreateArgs {
    uint32_t handle, target, format, bind, width, height, depth;
    uint32_t array_size, last_level, nr_samples, flags;
} HvGpuCreateArgs;

typedef struct HvGpuBlobArgs {
    uint32_t res_handle, ctx_id, blob_mem, blob_flags;
    uint64_t blob_id, size;
    const struct iovec *iovecs;
    uint32_t num_iovs;
} HvGpuBlobArgs;

typedef struct HvGpuResourceInfo {
    uint32_t handle, virgl_format, width, height, depth, flags, tex_id, stride;
    int drm_fourcc, fd;
} HvGpuResourceInfo;

#define HV_GPU_BLOB_FD_TYPE_DMABUF 1u
#define HV_GPU_CAPSET_VIRGL2 2u
#define HV_GPU_CAPSET_VENUS 4u
#define HV_GPU_CAPSET_NEPTUNE 7u

/* Also used by the Android performance report. */
enum HvGpuInitStatus {
    HV_GPU_INIT_DISABLED = 0,
    HV_GPU_INIT_READY = 1,
    HV_GPU_INIT_PROTOCOL = 2,
    HV_GPU_INIT_LIBRARY = 3,
    HV_GPU_INIT_SYMBOL = 4,
    HV_GPU_INIT_RENDERER = 5,
    HV_GPU_INIT_CAPSET = 6,
    HV_GPU_INIT_MEMORY = 7,
    HV_GPU_INIT_SHARED_BAR = 8,
};

typedef struct HvGpuGlParams {
    int version;
    _Bool shared;
    int major_ver, minor_ver, compat_ctx;
} HvGpuGlParams;

typedef struct HvGpuCallbacks {
    int version;
    void (*write_fence)(void *cookie, uint32_t fence);
    void *(*create_gl_context)(void *cookie, int scanout, HvGpuGlParams *params);
    void (*destroy_gl_context)(void *cookie, void *context);
    int (*make_current)(void *cookie, int scanout, void *context);
    int (*get_drm_fd)(void *cookie);
    void (*write_context_fence)(void *cookie, uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id);
    int (*get_server_fd)(void *cookie, uint32_t version);
    void *(*get_egl_display)(void *cookie);
} HvGpuCallbacks;

typedef struct HvVirtioGpuBackend {
    void *handle;
    void *cookie;
    HvGpuCallbacks callbacks;
    int available;
    enum HvGpuInitStatus init_status;
    int global_fence_synchronous;
    uint32_t capset_id, capset_version, capset_size;
    uint32_t virgl2_version, virgl2_size;
    void *egl;
    void (*force_ctx_0)(void);
    unsigned (*release_egl_thread)(void);
    int (*resource_create)(HvGpuCreateArgs *args, struct iovec *iov, uint32_t count);
    void (*resource_unref)(uint32_t id);
    int (*resource_create_blob)(const HvGpuBlobArgs *args);
    int (*resource_map)(uint32_t id, void **map, uint64_t *size);
    int (*resource_unmap)(uint32_t id);
    int (*resource_get_map_info)(uint32_t id, uint32_t *info);
    int (*resource_export_blob)(uint32_t id, uint32_t *fd_type, int *fd);
    int (*resource_get_info)(int id, HvGpuResourceInfo *info);
    int (*resource_attach_iov)(int id, struct iovec *iov, int count);
    void (*resource_detach_iov)(int id, struct iovec **iov, int *count);
    int (*context_create)(uint32_t id, uint32_t len, const char *name);
    int (*context_create_with_flags)(uint32_t id, uint32_t flags, uint32_t len, const char *name);
    void (*context_destroy)(uint32_t id);
    int (*submit_cmd)(void *buffer, int ctx_id, int words);
    int (*transfer_read_iov)(uint32_t id, uint32_t ctx_id, uint32_t level,
                             uint32_t stride, uint32_t layer_stride, HvGpuBox *box,
                             uint64_t offset, struct iovec *iov, int count);
    int (*transfer_write_iov)(uint32_t id, uint32_t ctx_id, int level,
                              uint32_t stride, uint32_t layer_stride, HvGpuBox *box,
                              uint64_t offset, struct iovec *iov, unsigned count);
    void (*get_cap_set)(uint32_t id, uint32_t *version, uint32_t *size);
    void (*fill_caps)(uint32_t id, uint32_t version, void *caps);
    void (*ctx_attach_resource)(int ctx_id, int res_id);
    void (*ctx_detach_resource)(int ctx_id, int res_id);
    int (*create_fence)(int fence_id, uint32_t ctx_id);
    int (*context_create_fence)(uint32_t ctx_id, uint32_t flags, uint32_t ring_idx, uint64_t fence_id);
    void (*poll)(void);
    void (*reset)(void);
    /* Optional private Neptune creation-archive ABI, not full GPU snapshots.
     * Called only on the renderer owner thread; fd remains caller-owned. */
    int (*neptune_creation_control)(uint32_t ctx_id, int import, uint64_t tag, int fd);
    uint64_t (*neptune_creation_contract_tag)(void);
} HvVirtioGpuBackend;

int hv_virtio_gpu_backend_open(HvVirtioGpuBackend *backend,
                               void *cookie,
                               void (*write_fence)(void *cookie, uint32_t fence_id),
                               void (*write_context_fence)(void *cookie, uint32_t ctx_id,
                                                           uint32_t ring_idx, uint64_t fence_id));
void hv_virtio_gpu_backend_close(HvVirtioGpuBackend *backend);

static inline void hv_gpu_backend_enter(HvVirtioGpuBackend *backend) {
    if (backend->virgl2_size) backend->force_ctx_0();
}

static inline void hv_gpu_backend_leave(HvVirtioGpuBackend *backend) {
    if (backend->virgl2_size) backend->release_egl_thread();
}

#endif
