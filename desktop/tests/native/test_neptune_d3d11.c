// Validate the actual Neptune generated DirectX layouts against Windows D3D11.
#include "npt_protocol_directx_types.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

typedef HRESULT (NPT_STDMETHODCALLTYPE *create_device_fn)(
    IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *,
    UINT, UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (NPT_STDMETHODCALLTYPE *create_texture_fn)(
    void *, const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **);
typedef HRESULT (NPT_STDMETHODCALLTYPE *create_target_fn)(
    void *, ID3D11Resource *, const D3D11_RENDER_TARGET_VIEW_DESC *, ID3D11RenderTargetView **);
typedef void (NPT_STDMETHODCALLTYPE *clear_target_fn)(void *, ID3D11RenderTargetView *, const FLOAT *);
typedef void (NPT_STDMETHODCALLTYPE *copy_resource_fn)(void *, ID3D11Resource *, ID3D11Resource *);
typedef HRESULT (NPT_STDMETHODCALLTYPE *map_fn)(
    void *, ID3D11Resource *, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE *);
typedef void (NPT_STDMETHODCALLTYPE *unmap_fn)(void *, ID3D11Resource *, UINT);
typedef ULONG (NPT_STDMETHODCALLTYPE *release_fn)(void *);

static FARPROC method(void *object, unsigned slot)
{
    return (*(FARPROC **)object)[slot];
}

static void check(HRESULT result, const char *operation)
{
    if (FAILED(result)) {
        fprintf(stderr, "%s failed: 0x%08lx\n", operation, (unsigned long)result);
        exit(1);
    }
}

int main(void)
{
    HMODULE library = LoadLibraryExW(L"d3d11.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) return 1;
    create_device_fn create = (create_device_fn)GetProcAddress(library, "D3D11CreateDevice");
    if (!create) return 1;
    ID3D11Device *device = NULL;
    ID3D11DeviceContext *context = NULL;
    D3D_FEATURE_LEVEL level = 0;
    check(create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, 7,
                 &device, &level, &context), "native hardware device using Neptune types");
    D3D11_TEXTURE2D_DESC desc = {
        .Width = 32, .Height = 24, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
        .SampleDesc = { .Count = 1 },
        .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET,
    };
    ID3D11Texture2D *target = NULL, *staging = NULL;
    ID3D11RenderTargetView *view = NULL;
    check(((create_texture_fn)method(device, 5))(device, &desc, NULL, &target),
          "create render texture");
    check(((create_target_fn)method(device, 9))(device, (ID3D11Resource *)target, NULL, &view),
          "create render target view");
    FLOAT color[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    ((clear_target_fn)method(context, 50))(context, view, color);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(((create_texture_fn)method(device, 5))(device, &desc, NULL, &staging),
          "create readback texture");
    ((copy_resource_fn)method(context, 47))(context, (ID3D11Resource *)staging, (ID3D11Resource *)target);
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    check(((map_fn)method(context, 14))(context, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped),
          "map readback texture");
    for (UINT y = 0; y < desc.Height; y++) {
        const BYTE *row = (const BYTE *)mapped.pData + y * mapped.RowPitch;
        for (UINT x = 0; x < desc.Width; x++)
            for (UINT c = 0; c < 4; c++)
                if (abs((int)row[x * 4 + c] - (int)lroundf(color[c] * 255)) > 1) {
                    fprintf(stderr, "GPU pixel mismatch at %u,%u channel %u\n", x, y, c);
                    return 1;
                }
    }
    ((unmap_fn)method(context, 15))(context, (ID3D11Resource *)staging, 0);
    ((release_fn)method(staging, 2))(staging);
    ((release_fn)method(view, 2))(view);
    ((release_fn)method(target, 2))(target);
    ((release_fn)method(context, 2))(context);
    ((release_fn)method(device, 2))(device);
    FreeLibrary(library);
    printf("PASS: Neptune generated types call native hardware D3D11, feature=0x%x; all 768 pixels match.\n", level);
    return 0;
}
