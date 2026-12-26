#include "virtio_gpu_backend.h"

#include <stdlib.h>
#include <string.h>

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <stdio.h>

#define VIRGL_RENDERER_RENDER_SERVER (1 << 9)
#define VIRGL_RENDERER_USE_EGL (1 << 0)
#define VIRGL_RENDERER_THREAD_SYNC (1 << 1)
#define VIRGL_RENDERER_USE_SURFACELESS (1 << 3)
#define VIRGL_RENDERER_USE_GLES (1 << 4)
#define VIRGL_RENDERER_VENUS (1 << 6)
#define VIRGL_RENDERER_NO_VIRGL (1 << 7)
#define VIRGL_RENDERER_ASYNC_FENCE_CB (1 << 8)
#define VIRGL_RENDERER_USE_GUEST_VRAM (1 << 14)
#define VIRGL_RENDERER_NEPTUNE (1 << 15)
#define VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12 (1u << 0)

static void *symbol(void *handle, const char *name) {
    return dlsym(handle, name);
}

#define LOAD_REQUIRED(field, name) do { \
    backend->field = symbol(backend->handle, name); \
    if (!backend->field) goto fail; \
} while (0)

int hv_virtio_gpu_backend_open(HvVirtioGpuBackend *backend, void *cookie,
                               void (*write_fence)(void *, uint32_t),
                               void (*write_context_fence)(void *, uint32_t, uint32_t, uint64_t)) {
    const char *path;
    void (*cleanup)(void *);
    int init_called = 0;
    memset(backend, 0, sizeof *backend);
    const char *protocol = getenv("HV_GPU_PROTOCOL");
    int venus = protocol && !strcmp(protocol, "venus");
    if (protocol && strcmp(protocol, "neptune") && !venus) {
        backend->init_status = HV_GPU_INIT_PROTOCOL;
        fprintf(stderr, "virtio-gpu: unsupported protocol %s\n", protocol);
        return -1;
    }
    backend->capset_id = venus ? HV_GPU_CAPSET_VENUS : HV_GPU_CAPSET_NEPTUNE;
    backend->cookie = cookie;
    backend->callbacks = (HvGpuCallbacks){
        .version = 4, .write_fence = write_fence, .write_context_fence = write_context_fence
    };
    path = getenv("HV_VIRGL_LIBRARY");
    if (!path) path = "libvirglrenderer.so";
    backend->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!backend->handle) {
        backend->init_status = HV_GPU_INIT_LIBRARY;
        fprintf(stderr, "virtio-gpu: %s unavailable: %s\n", path, dlerror());
        return -1;
    }

    enum HvGpuInitStatus failure = HV_GPU_INIT_SYMBOL;
    LOAD_REQUIRED(resource_create, "virgl_renderer_resource_create");
    LOAD_REQUIRED(resource_unref, "virgl_renderer_resource_unref");
    LOAD_REQUIRED(resource_create_blob, "virgl_renderer_resource_create_blob");
    LOAD_REQUIRED(resource_map, "virgl_renderer_resource_map");
    LOAD_REQUIRED(resource_unmap, "virgl_renderer_resource_unmap");
    LOAD_REQUIRED(resource_get_map_info, "virgl_renderer_resource_get_map_info");
    backend->resource_export_blob = symbol(backend->handle, "virgl_renderer_resource_export_blob");
    backend->resource_get_info = symbol(backend->handle, "virgl_renderer_resource_get_info");
    LOAD_REQUIRED(resource_attach_iov, "virgl_renderer_resource_attach_iov");
    LOAD_REQUIRED(resource_detach_iov, "virgl_renderer_resource_detach_iov");
    LOAD_REQUIRED(context_create, "virgl_renderer_context_create");
    LOAD_REQUIRED(context_destroy, "virgl_renderer_context_destroy");
    LOAD_REQUIRED(submit_cmd, "virgl_renderer_submit_cmd");
    LOAD_REQUIRED(transfer_read_iov, "virgl_renderer_transfer_read_iov");
    LOAD_REQUIRED(transfer_write_iov, "virgl_renderer_transfer_write_iov");
    LOAD_REQUIRED(get_cap_set, "virgl_renderer_get_cap_set");
    LOAD_REQUIRED(fill_caps, "virgl_renderer_fill_caps");
    LOAD_REQUIRED(ctx_attach_resource, "virgl_renderer_ctx_attach_resource");
    LOAD_REQUIRED(ctx_detach_resource, "virgl_renderer_ctx_detach_resource");
    LOAD_REQUIRED(create_fence, "virgl_renderer_create_fence");
    LOAD_REQUIRED(context_create_fence, "virgl_renderer_context_create_fence");
    LOAD_REQUIRED(poll, "virgl_renderer_poll");
    LOAD_REQUIRED(reset, "virgl_renderer_reset");
    LOAD_REQUIRED(context_create_with_flags, "virgl_renderer_context_create_with_flags");
    if (!venus) {
        backend->neptune_creation_control = symbol(backend->handle, "virgl_renderer_neptune_creation_control");
        backend->neptune_creation_contract_tag = symbol(backend->handle, "virgl_renderer_neptune_creation_contract_tag");
        if (!backend->neptune_creation_control || !backend->neptune_creation_contract_tag) {
            backend->neptune_creation_control = NULL;
            backend->neptune_creation_contract_tag = NULL;
        }
    }
    {
        int (*init)(void *, int, HvGpuCallbacks *) = symbol(backend->handle, "virgl_renderer_init");
        cleanup = symbol(backend->handle, "virgl_renderer_cleanup");
        if (!init || !cleanup) goto fail;
        init_called = 1;
        int flags = VIRGL_RENDERER_RENDER_SERVER | VIRGL_RENDERER_NO_VIRGL;
        /* Guest-allocated DMA-BUFs need feature 6; Venus uses host blobs until then. */
        flags |= venus ? VIRGL_RENDERER_VENUS | VIRGL_RENDERER_THREAD_SYNC |
                         VIRGL_RENDERER_ASYNC_FENCE_CB :
                         VIRGL_RENDERER_USE_GUEST_VRAM | VIRGL_RENDERER_NEPTUNE;
        failure = HV_GPU_INIT_RENDERER;
        int initialized = 0;
        if (venus) {
            backend->egl = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
            if (backend->egl)
                backend->release_egl_thread = symbol(backend->egl, "eglReleaseThread");
            backend->force_ctx_0 = symbol(backend->handle, "virgl_renderer_force_ctx_0");
            int gl_flags = (flags & ~VIRGL_RENDERER_NO_VIRGL) | VIRGL_RENDERER_USE_EGL |
                VIRGL_RENDERER_USE_GLES | VIRGL_RENDERER_USE_SURFACELESS;
            if (backend->release_egl_thread && backend->force_ctx_0) {
                if (!init(cookie, gl_flags, &backend->callbacks)) {
                    backend->get_cap_set(HV_GPU_CAPSET_VIRGL2, &backend->virgl2_version, &backend->virgl2_size);
                    initialized = backend->virgl2_version && backend->virgl2_size &&
                        backend->virgl2_size <= 65536;
                    if (!initialized && cleanup) cleanup(cookie);
                }
                backend->release_egl_thread();
            }
            if (!initialized) {
                backend->virgl2_size = backend->virgl2_version = 0;
                fprintf(stderr, "virtio-gpu: VirGL2 EGL initialization unavailable; using Venus only\n");
            }
        }
        if (!initialized && init(cookie, flags, &backend->callbacks) != 0) goto fail;
    }
    {
        uint32_t version = 0, size = 0;
        backend->get_cap_set(backend->capset_id, &version, &size);
        failure = HV_GPU_INIT_CAPSET;
        if (size < (venus ? 20u : 8u) || size > 65536) goto fail;
        uint32_t *caps = calloc(1, size);
        if (!caps) {
            failure = HV_GPU_INIT_MEMORY;
            goto fail;
        }
        backend->fill_caps(backend->capset_id, version, caps);
        int supported = venus ? caps[0] == 1 && caps[4] != 0 :
            (caps[1] & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12) != 0;
        free(caps);
        if (!supported) goto fail;
        backend->capset_version = version;
        backend->capset_size = size;
    }
    backend->global_fence_synchronous = !venus;
    backend->available = 1;
    backend->init_status = HV_GPU_INIT_READY;
    fprintf(stderr, "virtio-gpu: protocol=%s capset=%u version=%u size=%u virgl2_size=%u\n",
            venus ? "venus" : "neptune", backend->capset_id,
            backend->capset_version, backend->capset_size, backend->virgl2_size);
    return 0;
fail:
    if (init_called && cleanup) {
        hv_gpu_backend_enter(backend);
        cleanup(cookie);
        hv_gpu_backend_leave(backend);
    }
    if (backend->egl) dlclose(backend->egl);
    dlclose(backend->handle);
    memset(backend, 0, sizeof *backend);
    backend->init_status = failure;
    return -1;
}

void hv_virtio_gpu_backend_close(HvVirtioGpuBackend *backend) {
    if (!backend) return;
    if (backend->handle) {
        void (*cleanup)(void *) = symbol(backend->handle, "virgl_renderer_cleanup");
        hv_gpu_backend_enter(backend);
        if (cleanup) cleanup(backend->cookie);
        hv_gpu_backend_leave(backend);
        dlclose(backend->handle);
    }
    if (backend->egl) dlclose(backend->egl);
    memset(backend, 0, sizeof *backend);
}

#else

int hv_virtio_gpu_backend_open(HvVirtioGpuBackend *backend, void *cookie,
                               void (*write_fence)(void *, uint32_t),
                               void (*write_context_fence)(void *, uint32_t, uint32_t, uint64_t)) {
    (void)cookie;
    (void)write_fence;
    (void)write_context_fence;
    memset(backend, 0, sizeof *backend);
    return -1;
}

void hv_virtio_gpu_backend_close(HvVirtioGpuBackend *backend) {
    if (backend) memset(backend, 0, sizeof *backend);
}

#endif
