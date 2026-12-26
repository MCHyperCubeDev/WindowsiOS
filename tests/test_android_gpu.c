#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#ifdef WINDOWS_ANDROID_HAS_VKD3D_HEADERS
#define COM_NO_WINDOWS_H
#define COBJMACROS
#define INITGUID
#include "vkd3d_windows.h"
#include "vkd3d_d3d12.h"

#include <unistd.h>
#endif

#ifdef WINDOWS_ANDROID_HAS_VIRGL_HEADERS
#include "drm-uapi/virtgpu_drm.h"
#include "neptune_hw.h"
#include "virglrenderer.h"
#endif

typedef struct HvGuid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
} HvGuid;

typedef int32_t (*D3D12CreateDeviceFn)(void *adapter, uint32_t feature_level,
                                       const HvGuid *interface_id, void **device);
typedef uint32_t (*AbiVersionFn)(void);
typedef uint32_t (*ComReleaseFn)(void *object);

typedef struct HvComObject {
    void **vtable;
} HvComObject;

#ifdef WINDOWS_ANDROID_HAS_DXVK_HEADERS
int android_dx11_test(void);
#endif

static int check(int condition, const char *name) {
    printf("%s: %s\n", condition ? "PASS" : "FAIL", name);
    return !condition;
}

static void *load_symbol(void *handle, const char *name) {
    void *symbol = dlsym(handle, name);
    if (!symbol)
        fprintf(stderr, "dlsym(%s): %s\n", name, dlerror());
    return symbol;
}

#ifdef WINDOWS_ANDROID_HAS_VIRGL_HEADERS
static void *reset_renderer_thread(void *opaque) {
    void (*reset)(void) = opaque;
    reset();
    return NULL;
}

static int neptune_renderer_test(void *handle) {
    typedef int (*VirglInitFn)(void *, int, struct virgl_renderer_callbacks *);
    typedef void (*VirglCleanupFn)(void *);
    typedef void (*VirglGetCapSetFn)(uint32_t, uint32_t *, uint32_t *);
    typedef void (*VirglFillCapsFn)(uint32_t, uint32_t, void *);
    typedef int (*VirglContextCreateFn)(uint32_t, uint32_t, uint32_t, const char *);
    typedef void (*VirglContextDestroyFn)(uint32_t);
    typedef int (*VirglCreateBlobFn)(const struct virgl_renderer_resource_create_blob_args *);
    typedef void (*VirglResourceUnrefFn)(uint32_t);

    VirglInitFn init = (VirglInitFn)load_symbol(handle, "virgl_renderer_init");
    VirglCleanupFn cleanup = (VirglCleanupFn)load_symbol(handle, "virgl_renderer_cleanup");
    VirglGetCapSetFn get_cap_set =
        (VirglGetCapSetFn)load_symbol(handle, "virgl_renderer_get_cap_set");
    VirglFillCapsFn fill_caps =
        (VirglFillCapsFn)load_symbol(handle, "virgl_renderer_fill_caps");
    VirglContextCreateFn create_context =
        (VirglContextCreateFn)load_symbol(handle, "virgl_renderer_context_create_with_flags");
    VirglContextDestroyFn destroy_context =
        (VirglContextDestroyFn)load_symbol(handle, "virgl_renderer_context_destroy");
    VirglCreateBlobFn create_blob =
        (VirglCreateBlobFn)load_symbol(handle, "virgl_renderer_resource_create_blob");
    VirglResourceUnrefFn resource_unref =
        (VirglResourceUnrefFn)load_symbol(handle, "virgl_renderer_resource_unref");
    void (*reset)(void) = load_symbol(handle, "virgl_renderer_reset");
    int failed = 0;

    failed += check(init && cleanup && get_cap_set && fill_caps &&
        create_context && destroy_context && create_blob && resource_unref && reset,
        "Neptune renderer entry points are exported");
    if (failed)
        return failed;

    struct virgl_renderer_callbacks callbacks = {.version = 1};
    int cookie = 0;
    int result = init(&cookie, VIRGL_RENDERER_NEPTUNE |
        VIRGL_RENDERER_RENDER_SERVER | VIRGL_RENDERER_NO_VIRGL |
        VIRGL_RENDERER_USE_GUEST_VRAM, &callbacks);
    failed += check(result == 0, "Neptune renderer initializes");
    if (result != 0)
        return failed;

    uint32_t max_version = 0;
    uint32_t max_size = 0;
    get_cap_set(VIRTGPU_DRM_CAPSET_NEPTUNE, &max_version, &max_size);
    failed += check(max_size == sizeof(struct virgl_renderer_capset_neptune),
        "Neptune capset has the expected size");

    struct virgl_renderer_capset_neptune caps;
    memset(&caps, 0, sizeof caps);
    if (max_size == sizeof caps)
        fill_caps(VIRTGPU_DRM_CAPSET_NEPTUNE, 0, &caps);
    failed += check((caps.caps_flags & VIRGL_RENDERER_CAPSET_NEPTUNE_CAP_D3D12) != 0,
        "Neptune capset advertises D3D12");

    const char *name = "android-gpu-test";
    result = create_context(1, VIRTGPU_DRM_CAPSET_NEPTUNE,
        (uint32_t)strlen(name), name);
    failed += check(result == 0, "Neptune D3D12 context creates");
    if (result == 0) {
        const struct virgl_renderer_resource_create_blob_args blob = {
            .res_handle = 1,
            .ctx_id = 1,
            .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
            .blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE,
            .size = 2101248,
        };
        result = create_blob(&blob);
        failed += check(result == 0,
            "Neptune creates the guest HOST3D transport blob");
        if (result == 0)
            resource_unref(blob.res_handle);
        destroy_context(1);
    }
    pthread_t reset_thread;
    int thread_result = pthread_create(&reset_thread, NULL, reset_renderer_thread, reset);
    failed += check(thread_result == 0, "start reset on a separate vCPU-equivalent thread");
    if (thread_result == 0) {
        failed += check(pthread_join(reset_thread, NULL) == 0,
            "Neptune reset succeeds outside its initialization thread");
        result = create_context(2, VIRTGPU_DRM_CAPSET_NEPTUNE,
            (uint32_t)strlen(name), name);
        failed += check(result == 0, "Neptune context creates after cross-thread reset");
        if (result == 0)
            destroy_context(2);
    }
    cleanup(&cookie);
    return failed;
}
#endif

#ifdef WINDOWS_ANDROID_HAS_VKD3D_HEADERS
static int command_submission_test(void *raw_device) {
    ID3D12Device *device = raw_device;
    D3D12_COMMAND_QUEUE_DESC queue_desc = {
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        D3D12_COMMAND_QUEUE_PRIORITY_NORMAL,
        D3D12_COMMAND_QUEUE_FLAG_NONE,
        0
    };
    ID3D12CommandQueue *queue = NULL;
    ID3D12CommandAllocator *allocator = NULL;
    ID3D12GraphicsCommandList *command_list = NULL;
    ID3D12Fence *fence = NULL;
    int failed = 0;

    HRESULT result = ID3D12Device_CreateCommandQueue(device, &queue_desc,
        &IID_ID3D12CommandQueue, (void **)&queue);
    failed += check(SUCCEEDED(result) && queue != NULL, "create D3D12 command queue");
    if (FAILED(result))
        goto cleanup;

    result = ID3D12Device_CreateCommandAllocator(device,
        D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
        (void **)&allocator);
    failed += check(SUCCEEDED(result) && allocator != NULL,
        "create D3D12 command allocator");
    if (FAILED(result))
        goto cleanup;

    result = ID3D12Device_CreateCommandList(device, 0,
        D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL,
        &IID_ID3D12GraphicsCommandList, (void **)&command_list);
    failed += check(SUCCEEDED(result) && command_list != NULL,
        "create D3D12 graphics command list");
    if (FAILED(result))
        goto cleanup;

    result = ID3D12GraphicsCommandList_Close(command_list);
    failed += check(SUCCEEDED(result), "close empty D3D12 command list");
    if (FAILED(result))
        goto cleanup;

    result = ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE,
        &IID_ID3D12Fence, (void **)&fence);
    failed += check(SUCCEEDED(result) && fence != NULL, "create D3D12 fence");
    if (FAILED(result))
        goto cleanup;

    ID3D12CommandList *lists[] = {(ID3D12CommandList *)command_list};
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, lists);
    result = ID3D12CommandQueue_Signal(queue, fence, 1);
    failed += check(SUCCEEDED(result), "submit command list and signal fence");
    if (FAILED(result))
        goto cleanup;

    UINT64 completed = 0;
    for (int attempt = 0; attempt < 200 && completed < 1; attempt++) {
        completed = ID3D12Fence_GetCompletedValue(fence);
        if (completed < 1)
            usleep(10000);
    }
    failed += check(completed >= 1, "D3D12 fence reaches submitted value");

cleanup:
    if (fence)
        ID3D12Fence_Release(fence);
    if (command_list)
        ID3D12GraphicsCommandList_Release(command_list);
    if (allocator)
        ID3D12CommandAllocator_Release(allocator);
    if (queue)
        ID3D12CommandQueue_Release(queue);
    return failed;
}
#endif

int main(void) {
    int failed = 0;
#ifdef WINDOWS_ANDROID_HAS_DXVK_HEADERS
    failed += android_dx11_test();
#endif
    void *virgl = dlopen("libvirglrenderer.so", RTLD_NOW | RTLD_LOCAL);
    failed += check(virgl != NULL, "load libvirglrenderer.so");
    if (virgl) {
        failed += check(load_symbol(virgl, "virgl_renderer_resource_create_blob") != NULL,
            "virgl_renderer_resource_create_blob is exported");
#ifdef WINDOWS_ANDROID_HAS_VIRGL_HEADERS
        failed += neptune_renderer_test(virgl);
#else
        failed += check(load_symbol(virgl, "virgl_renderer_init") != NULL,
            "virgl_renderer_init is exported");
#endif
        dlclose(virgl);
    } else {
        fprintf(stderr, "dlopen(libvirglrenderer.so): %s\n", dlerror());
    }

    void *d3d12 = dlopen("libvkd3d-proton-d3d12.so", RTLD_NOW | RTLD_LOCAL);
    failed += check(d3d12 != NULL, "load libvkd3d-proton-d3d12.so");
    if (!d3d12) {
        fprintf(stderr, "dlopen(libvkd3d-proton-d3d12.so): %s\n", dlerror());
        return 1;
    }

    AbiVersionFn abi_version = (AbiVersionFn)load_symbol(d3d12, "vkd3d_native_abi_version");
    D3D12CreateDeviceFn create_device =
        (D3D12CreateDeviceFn)load_symbol(d3d12, "D3D12CreateDevice");
    failed += check(abi_version != NULL, "vkd3d native ABI entry is exported");
    failed += check(create_device != NULL, "D3D12CreateDevice is exported");
    if (abi_version)
        failed += check(abi_version() == 1u, "vkd3d native ABI version is 1");

    static const HvGuid iid_d3d12_device = {
        0x189819f1, 0x1db6, 0x4b57,
        {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}
    };
    void *device = NULL;
    int32_t result = create_device ? create_device(NULL, 0xb000, &iid_d3d12_device, &device) : -1;
    char result_name[80];
    snprintf(result_name, sizeof result_name,
        "D3D12CreateDevice succeeds (HRESULT=0x%08x)", (uint32_t)result);
    failed += check(result >= 0 && device != NULL, result_name);
    if (device) {
#ifdef WINDOWS_ANDROID_HAS_VKD3D_HEADERS
        failed += command_submission_test(device);
#endif
        HvComObject *object = (HvComObject *)device;
        ComReleaseFn release = object->vtable ? (ComReleaseFn)object->vtable[2] : NULL;
        failed += check(release != NULL, "D3D12 device exposes IUnknown::Release");
        if (release)
            release(device);
    }
    dlclose(d3d12);
    return failed ? 1 : 0;
}
