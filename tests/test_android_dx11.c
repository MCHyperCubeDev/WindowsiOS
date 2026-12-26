#define COBJMACROS
#define INITGUID
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_3.h>
#include <directx-native/dxn_shared.h>

#include <dlfcn.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <linux/dma-buf.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

typedef HRESULT (*D3D11CreateDeviceFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE,
    UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
    D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

static int check(int condition, const char *name, HRESULT result) {
    printf("%s: %s (HRESULT=0x%08x)\n", condition ? "PASS" : "FAIL", name, (unsigned)result);
    return !condition;
}

static int android_dx11_rasterizer_test(ID3D11Device *device) {
    ID3D11Device1 *device1 = NULL;
    HRESULT result = ID3D11Device_QueryInterface(device, &IID_ID3D11Device1, (void **)&device1);
    int failed = check(SUCCEEDED(result) && device1, "query DX11.1 rasterizer interface", result);
    if (failed) return failed;

    D3D11_RASTERIZER_DESC1 description = {
        .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE
    };
    const UINT sample_counts[] = {0, 1, 2, 4, 8, 16};
    for (unsigned index = 0; index < sizeof sample_counts / sizeof sample_counts[0]; index++) {
        description.ForcedSampleCount = sample_counts[index];
        ID3D11RasterizerState1 *state = NULL;
        result = ID3D11Device1_CreateRasterizerState1(device1, &description, &state);
        failed += check(SUCCEEDED(result) && state, "create forced-sample rasterizer state", result);
        if (state) {
            D3D11_RASTERIZER_DESC1 actual;
            ID3D11RasterizerState1_GetDesc1(state, &actual);
            printf("Rasterizer ForcedSampleCount requested=%u actual=%u\n",
                description.ForcedSampleCount, actual.ForcedSampleCount);
            failed += check(actual.ForcedSampleCount == description.ForcedSampleCount,
                "DX11.1 rasterizer preserves forced sample count", S_OK);
            ID3D11RasterizerState1_Release(state);
        }
    }
    description.ForcedSampleCount = 3;
    ID3D11RasterizerState1 *invalid = NULL;
    result = ID3D11Device1_CreateRasterizerState1(device1, &description, &invalid);
    failed += check(result == E_INVALIDARG && !invalid,
        "DX11.1 rasterizer rejects invalid forced sample count", result);
    if (invalid) ID3D11RasterizerState1_Release(invalid);
    ID3D11Device1_Release(device1);
    return failed;
}

static int android_dx11_msaa_flush_test(ID3D11Device *device,
    ID3D11DeviceContext *context, int completion_fd) {
    ID3D11DeviceContext3 *context3 = NULL;
    ID3D11Texture2D *texture = NULL;
    ID3D11RenderTargetView *view = NULL;
    D3D11_TEXTURE2D_DESC description = {
        .Width = 16, .Height = 16, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {4, 0},
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET
    };

    HRESULT result = ID3D11DeviceContext_QueryInterface(context,
        &IID_ID3D11DeviceContext3, (void **)&context3);
    if (SUCCEEDED(result))
        result = ID3D11Device_CreateTexture2D(device, &description, NULL, &texture);
    if (SUCCEEDED(result))
        result = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)texture, NULL, &view);
    int failed = check(SUCCEEDED(result), "create 4x MSAA target and Flush1 context", result);
    if (!failed) {
        const FLOAT color[4] = {1.0f, 0.25f, 0.5f, 1.0f};
        ID3D11DeviceContext_OMSetRenderTargets(context, 1, &view, NULL);
        ID3D11DeviceContext_ClearRenderTargetView(context, view, color);
        ID3D11DeviceContext3_Flush1(context3, D3D11_CONTEXT_TYPE_ALL, (HANDLE)(intptr_t)completion_fd);
        // Do not resolve or poll GetData: either can trigger a separate flush.
        struct pollfd completion = {.fd = completion_fd, .events = POLLIN};
        int signaled = poll(&completion, 1, 5000) == 1 && (completion.revents & POLLIN);
        failed = check(signaled, "Flush1 completes with an unresolved MSAA target",
            signaled ? S_OK : E_FAIL);
        ID3D11DeviceContext_OMSetRenderTargets(context, 0, NULL, NULL);
    }
    if (view) ID3D11RenderTargetView_Release(view);
    if (texture) ID3D11Texture2D_Release(texture);
    if (context3) ID3D11DeviceContext3_Release(context3);
    return failed;
}

static int android_dx11_shared_test(int linear, DXGI_FORMAT format, UINT size, int clear_only) {
    printf("DX11 shared-texture layout: %s, format=%u, size=%u, clear_only=%d\n",
        linear ? "linear scanout" : "default compositor", format, size, clear_only);
    setenv("DXVK_WSI_DRIVER", "Headless", 1);
    void *library = dlopen("libd3d11.so", RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "FAIL: load DX11 backend: %s\n", dlerror());
        return 1;
    }
    int failed = 0;
    int completion_fd = -1;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Texture2D *texture = NULL, *staging = NULL;
    ID3D11Texture2D *imported = NULL;
    ID3D11Device *consumer_device = NULL;
    ID3D11DeviceContext *consumer_context = NULL;
    ID3D11Texture2D *consumer_staging = NULL;
    IDXGIResource *shared_resource = NULL;
    ID3D11RenderTargetView *view = NULL;
    D3D11CreateDeviceFn create = (D3D11CreateDeviceFn)dlsym(library, "D3D11CreateDevice");
    uint32_t (*abi_version)(void) = dlsym(library, "dxvk_native_abi_version");
    int abi_matches = create && abi_version && abi_version() == 1;
    failed += check(abi_matches,
        "DX11 entry point and native ABI match Neptune", abi_matches ? S_OK : E_FAIL);
    if (failed) goto cleanup;

    const D3D_FEATURE_LEVEL requested = D3D_FEATURE_LEVEL_11_0;
    D3D_FEATURE_LEVEL actual = 0;
    HRESULT result = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
        &requested, 1, D3D11_SDK_VERSION, &device, &actual, &context);
    failed += check(SUCCEEDED(result) && device && context && actual >= requested,
        "create DX11 hardware device at feature level 11_0", result);
    if (failed) goto cleanup;
    if (linear) {
        failed += android_dx11_rasterizer_test(device);
        completion_fd = eventfd(0, EFD_CLOEXEC);
        failed += check(completion_fd > 0, "create Flush1 completion event",
            completion_fd > 0 ? S_OK : E_FAIL);
        if (completion_fd > 0)
            failed += android_dx11_msaa_flush_test(device, context, completion_fd);
    }
    if (failed) goto cleanup;

    D3D11_TEXTURE2D_DESC description = {
        .Width = size, .Height = size, .MipLevels = 1, .ArraySize = 1,
        .Format = format,
        .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_DEFAULT,
        .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
        .MiscFlags = D3D11_RESOURCE_MISC_SHARED | (linear ? DXN_MISC_LINEAR_EXPORT : 0)
    };
    result = ID3D11Device_CreateTexture2D(device, &description, NULL, &texture);
    failed += check(SUCCEEDED(result) && texture, "create DX11 render target", result);
    if (failed) goto cleanup;
    result = ID3D11Texture2D_QueryInterface(texture, &IID_IDXGIResource, (void **)&shared_resource);
    failed += check(SUCCEEDED(result) && shared_resource, "query shared DX11 texture", result);
    if (failed) goto cleanup;
    HANDLE shared_handle = NULL;
    result = IDXGIResource_GetSharedHandle(shared_resource, &shared_handle);
    const dxn_shared_texture *shared = shared_handle;
    failed += check(SUCCEEDED(result) && shared &&
        shared->magic == DXN_SHARED_TEXTURE_MAGIC &&
        shared->version == DXN_SHARED_VERSION && shared->struct_size == sizeof *shared &&
        shared->fd >= 0 && (!linear || shared->drm_modifier == 0) && shared->plane_count >= 1 &&
        shared->planes[0].pitch >= size * 4, "export Neptune-compatible dma-buf texture", result);
    if (failed) goto cleanup;
    printf("Shared modifier=0x%llx planes=%u pitch=%llu\n", (unsigned long long)shared->drm_modifier,
        shared->plane_count, (unsigned long long)shared->planes[0].pitch);
    result = create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0,
        &requested, 1, D3D11_SDK_VERSION, &consumer_device, &actual, &consumer_context);
    failed += check(SUCCEEDED(result) && consumer_device && consumer_context,
        "create independent DX11 shared-texture consumer", result);
    if (failed) goto cleanup;
    result = ID3D11Device_OpenSharedResource(consumer_device, shared_handle,
        &IID_ID3D11Texture2D, (void **)&imported);
    failed += check(SUCCEEDED(result) && imported, "import shared DX11 texture", result);
    if (failed) goto cleanup;
    result = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)texture, NULL, &view);
    failed += check(SUCCEEDED(result) && view, "create DX11 render target view", result);
    if (failed) goto cleanup;
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    result = ID3D11Device_CreateTexture2D(device, &description, NULL, &staging);
    failed += check(SUCCEEDED(result) && staging, "create DX11 readback texture", result);
    if (failed) goto cleanup;

    const FLOAT color[] = {0.25f, 0.5f, 0.75f, 1.0f};
    ID3D11DeviceContext_ClearRenderTargetView(context, view, color);
    D3D11_MAPPED_SUBRESOURCE mapped;
    const int expected[] = {
        format == DXGI_FORMAT_B8G8R8A8_UNORM ? 191 : 64, 128,
        format == DXGI_FORMAT_B8G8R8A8_UNORM ? 64 : 191, 255
    };
    int pixels_match;
    if (clear_only) {
        D3D11_QUERY_DESC completion_desc = {.Query = D3D11_QUERY_EVENT};
        ID3D11Query *completion = NULL;
        result = ID3D11Device_CreateQuery(device, &completion_desc, &completion);
        failed += check(SUCCEEDED(result), "create shared clear completion query", result);
        if (FAILED(result)) goto cleanup;
        ID3D11DeviceContext_Flush(context);
        ID3D11DeviceContext_End(context, (ID3D11Asynchronous *)completion);
        ID3D11DeviceContext_Flush(context);
        for (unsigned attempt = 0; attempt < 5000; attempt++) {
            result = ID3D11DeviceContext_GetData(context, (ID3D11Asynchronous *)completion, NULL, 0, 0);
            if (result != S_FALSE) break;
            usleep(1000);
        }
        ID3D11Query_Release(completion);
        failed += check(result == S_OK, "wait shared clear GPU completion", result);
        if (result != S_OK) goto cleanup;
    } else {
        ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)staging, (ID3D11Resource *)texture);
        result = ID3D11DeviceContext_Map(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
        failed += check(SUCCEEDED(result), "map completed DX11 GPU readback", result);
        if (FAILED(result)) goto cleanup;
        pixels_match = mapped.pData && mapped.RowPitch >= size * 4;
        for (UINT row = 0; pixels_match && row < size; row++) {
            const unsigned char *pixels = (const unsigned char *)mapped.pData + row * mapped.RowPitch;
            for (UINT column = 0; column < size; column++)
                for (int channel = 0; channel < 4; channel++)
                    if (abs(pixels[column * 4 + channel] - expected[channel]) > 1)
                        pixels_match = 0;
        }
        ID3D11DeviceContext_Unmap(context, (ID3D11Resource *)staging, 0);
        failed += check(pixels_match, "DX11 GPU clear and readback pixels match", S_OK);
    }
    if (linear) {
    void *shared_pixels = mmap(NULL, shared->size, PROT_READ, MAP_SHARED, shared->fd, 0);
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    int sync_started = shared_pixels != MAP_FAILED && ioctl(shared->fd, DMA_BUF_IOCTL_SYNC, &sync) == 0;
    pixels_match = sync_started && shared->planes[0].offset <= shared->size &&
        shared->size - shared->planes[0].offset >= (size - 1) * shared->planes[0].pitch + size * 4;
    for (UINT row = 0; pixels_match && row < size; row++) {
        const unsigned char *pixels = (const unsigned char *)shared_pixels +
            shared->planes[0].offset + row * shared->planes[0].pitch;
        for (UINT column = 0; column < size; column++)
            for (int channel = 0; channel < 4; channel++)
                if (abs(pixels[column * 4 + channel] - expected[channel]) > 1)
                    pixels_match = 0;
    }
    if (sync_started) {
        sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
        if (ioctl(shared->fd, DMA_BUF_IOCTL_SYNC, &sync) != 0) pixels_match = 0;
    }
    if (shared_pixels != MAP_FAILED) munmap(shared_pixels, shared->size);
    failed += check(pixels_match, "exported scanout dma-buf contains completed GPU pixels", S_OK);
    }

    result = ID3D11Device_CreateTexture2D(consumer_device, &description, NULL, &consumer_staging);
    failed += check(SUCCEEDED(result) && consumer_staging,
        "create independent consumer readback texture", result);
    if (FAILED(result)) goto cleanup;
    /* The producer's query or Map completes its GPU work before this read. */
    ID3D11DeviceContext_CopyResource(consumer_context, (ID3D11Resource *)consumer_staging,
        (ID3D11Resource *)imported);
    result = ID3D11DeviceContext_Map(consumer_context, (ID3D11Resource *)consumer_staging,
        0, D3D11_MAP_READ, 0, &mapped);
    failed += check(SUCCEEDED(result), "map imported texture on independent device", result);
    if (SUCCEEDED(result)) {
        pixels_match = mapped.pData && mapped.RowPitch >= size * 4;
        for (UINT row = 0; pixels_match && row < size; row++) {
            const unsigned char *pixels = (const unsigned char *)mapped.pData + row * mapped.RowPitch;
            for (UINT column = 0; column < size; column++)
                for (int channel = 0; channel < 4; channel++)
                    if (abs(pixels[column * 4 + channel] - expected[channel]) > 1)
                        pixels_match = 0;
        }
        ID3D11DeviceContext_Unmap(consumer_context, (ID3D11Resource *)consumer_staging, 0);
        failed += check(pixels_match, "independent device reads producer GPU pixels", S_OK);
    }

cleanup:
    if (consumer_staging) ID3D11Texture2D_Release(consumer_staging);
    if (view) ID3D11RenderTargetView_Release(view);
    if (staging) ID3D11Texture2D_Release(staging);
    if (imported) ID3D11Texture2D_Release(imported);
    if (shared_resource) IDXGIResource_Release(shared_resource);
    if (texture) ID3D11Texture2D_Release(texture);
    if (context) {
        ID3D11DeviceContext_ClearState(context);
        ID3D11DeviceContext_Flush(context);
        ID3D11DeviceContext_Release(context);
    }
    if (device) ID3D11Device_Release(device);
    if (completion_fd >= 0) close(completion_fd);
    if (consumer_context) {
        ID3D11DeviceContext_ClearState(consumer_context);
        ID3D11DeviceContext_Flush(consumer_context);
        ID3D11DeviceContext_Release(consumer_context);
    }
    if (consumer_device) ID3D11Device_Release(consumer_device);
    dlclose(library);
    return failed;
}

int android_dx11_test(void) {
    return android_dx11_shared_test(1, DXGI_FORMAT_R8G8B8A8_UNORM, 2, 0) +
        android_dx11_shared_test(0, DXGI_FORMAT_R8G8B8A8_UNORM, 2, 0) +
        android_dx11_shared_test(0, DXGI_FORMAT_B8G8R8A8_UNORM, 64, 1);
}
