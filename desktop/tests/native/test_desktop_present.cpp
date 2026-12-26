/* Readback is used only in this test to verify the GPU's actual output pixels. */
#define HV_PRESENT_TEST 1
#include "../../native/desktop_present.cpp"
#include <cassert>
#include <cstdio>
#include <vector>
#include <limits>

static void check(HRESULT hr, const char *operation) {
    if (FAILED(hr)) {
        std::fprintf(stderr, "%s: HRESULT 0x%08lx\n", operation, (unsigned long)hr);
        std::exit(1);
    }
}

static void verify_pixels(HvDesktopPresenter *p, ID3D11Texture2D *buffer,
                           uint8_t red, uint8_t green, uint8_t blue) {
    D3D11_TEXTURE2D_DESC desc = {};
    buffer->GetDesc(&desc);
    desc.BindFlags = desc.MiscFlags = 0;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    Com<ID3D11Texture2D> readback;
    check(p->device->CreateTexture2D(&desc, nullptr, &readback.p), "test staging texture");
    p->context->CopyResource(readback.p, buffer);
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    check(p->context->Map(readback.p, 0, D3D11_MAP_READ, 0, &mapped), "test readback");
    const uint8_t *pixel = (uint8_t *)mapped.pData + desc.Height/2 * mapped.RowPitch + desc.Width/2 * 4;
    if (pixel[0] != blue || pixel[1] != green || pixel[2] != red || pixel[3] != 255) {
        std::fprintf(stderr, "wrong GPU pixel: BGRA %u %u %u %u; expected %u %u %u 255\n",
                     pixel[0], pixel[1], pixel[2], pixel[3], blue, green, red);
        std::exit(1);
    }
    p->context->Unmap(readback.p, 0);
}

static uint8_t expected_red, expected_green, expected_blue;
static void inspect(HvDesktopPresenter *p) {
    Com<ID3D11Texture2D> buffer;
    check(p->swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&buffer.p), "test rendered backbuffer");
    verify_pixels(p, buffer.p, expected_red, expected_green, expected_blue);
}

int main(void) {
    HvDesktopPresenter *p = nullptr;
    void *chain = nullptr;
    check(hv_desktop_present_create(&p, &chain), "hardware presenter");
    assert(hv_desktop_present_redraw(p) == E_INVALIDARG);
    check(hv_desktop_present_resize(p, 256, 256, 1, 1), "resize");
    assert(hv_desktop_present_resize(p, 0, 1, 1, 1) == E_INVALIDARG);
    assert(hv_desktop_present_resize(p, 256, 256, 0, 1) == E_INVALIDARG);
    assert(hv_desktop_present_resize(p, 256, 256, 1, std::numeric_limits<float>::infinity()) == E_INVALIDARG);
    for (float scale : {1.0f, 1.25f, 1.5f, 2.0f}) {
        // Same pixel size must still update the transform when DPI alone changes.
        check(hv_desktop_present_resize(p, 256, 256, scale, scale + 0.25f), "DPI-only resize");
        DXGI_MATRIX_3X2_F matrix = {};
        check(p->swapchain->GetMatrixTransform(&matrix), "composition matrix");
        assert(std::fabs(matrix._11 * scale - 1) < 0.00001f);
        assert(std::fabs(matrix._22 * (scale + 0.25f) - 1) < 0.00001f);
        assert(matrix._12 == 0 && matrix._21 == 0 && matrix._31 == 0 && matrix._32 == 0);
    }
    check(hv_desktop_present_resize(p, 256, 256, 1, 1), "restore scale");
    HWND window = CreateWindowExW(0, L"STATIC", L"WindowsiOS native GPU self-test", WS_OVERLAPPEDWINDOW,
                                  100, 100, 320, 320, nullptr, nullptr, nullptr, nullptr);
    assert(window);
    check(hv_desktop_present_output(p, window), "physical display refresh query");
    HANDLE cancel = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    assert(cancel);
    check(hv_desktop_present_wait(p, cancel), "frame wait");
    inspect_rendered_frame = inspect;
    expected_red = 0x33; expected_green = 0x55; expected_blue = 0x77;
    std::vector<uint32_t> pixels(64*64, 0xff335577);
    check(hv_desktop_present_ram(p, pixels.data(), 64, 64, 256, 0x34325241), "RAMFB presentation");
    check(hv_desktop_present_wait(p, cancel), "cached frame wait");
    check(hv_desktop_present_redraw(p), "cached RAMFB pixels without upload");
    check(hv_desktop_present_resize(p, 320, 240, 1.25f, 1.25f), "resize cached frame");
    check(hv_desktop_present_wait(p, cancel), "resized cached frame wait");
    check(hv_desktop_present_redraw(p), "cached RAMFB survives resize without upload");

    /* Independent producer device, as used by a Neptune rendering context. */
    Com<IDXGIDevice> dxgi;
    Com<IDXGIAdapter> adapter;
    check(p->device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi.p), "adapter device");
    check(dxgi->GetAdapter(&adapter.p), "adapter");
    Com<ID3D11Device> producer;
    Com<ID3D11DeviceContext> producer_context;
    check(D3D11CreateDevice(adapter.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
          nullptr, 0, D3D11_SDK_VERSION, &producer.p, nullptr, &producer_context.p), "independent producer");
    Com<ID3D11Device5> producer5;
    Com<ID3D11DeviceContext4> producer4;
    check(producer->QueryInterface(__uuidof(ID3D11Device5), (void **)&producer5.p), "producer fences");
    check(producer_context->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&producer4.p), "producer queue");
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = desc.Height = 64;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    Com<ID3D11Texture2D> source;
    check(producer->CreateTexture2D(&desc, nullptr, &source.p), "shared GPU texture");
    Com<IDXGIResource1> resource;
    check(source->QueryInterface(__uuidof(IDXGIResource1), (void **)&resource.p), "shared resource");
    HANDLE texture = nullptr, ready = nullptr, recycled = nullptr;
    check(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &texture), "texture handle");
    Com<ID3D11Fence> ready_fence, release_fence;
    check(producer5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void **)&ready_fence.p), "ready fence");
    check(producer5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), (void **)&release_fence.p), "release fence");
    check(ready_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &ready), "ready handle");
    check(release_fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &recycled), "release handle");
    HvDesktopSharedImage *image = nullptr;
    check(hv_desktop_present_import(p, texture, ready, recycled, &image), "import GPU image once");
    CloseHandle(texture); CloseHandle(ready); CloseHandle(recycled);
    Com<ID3D11RenderTargetView> rtv;
    check(producer->CreateRenderTargetView(source.p, nullptr, &rtv.p), "producer render target");
    for (unsigned i = 1; i <= 3; i++) {
        if (i > 1) check(producer4->Wait(release_fence.p, i-1), "GPU recycle wait");
        const float color[4] = {i/4.0f, 0.0f, 1.0f, 1.0f};
        producer_context->ClearRenderTargetView(rtv.p, color);
        check(producer4->Signal(ready_fence.p, i), "producer GPU signal");
        producer_context->Flush();
        check(hv_desktop_present_wait(p, cancel), "shared frame wait");
        expected_red = (uint8_t)(i * 255/4.0f + 0.5f); expected_green = 0; expected_blue = 255;
        check(hv_desktop_present_shared(p, image, i, i), "shared GPU presentation");
    }
    assert(hv_desktop_present_shared(p, image, 3, 4) == E_INVALIDARG);
    SetEvent(cancel);
    assert(hv_desktop_present_wait(p, cancel) == S_FALSE);
    HvDesktopPresentStats stats = {};
    check(hv_desktop_present_stats(p, &stats), "stats");
    assert(stats.uploads == 1 && stats.shared_frames == 3 && stats.presents == 6);
    std::printf("hardware=1 shared_fences=%u display=%u/%u Hz; RAMFB pixel + 3 shared GPU pixels + recycle fences + cancellation passed\n",
                stats.shared_fences, stats.output_hz_numerator, stats.output_hz_denominator);
    hv_desktop_present_release_image(image);
    hv_desktop_present_destroy(p);
    CloseHandle(cancel);
    DestroyWindow(window);
}
