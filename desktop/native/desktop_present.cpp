#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <atomic>
#include <cmath>
#include <new>
#include "desktop_present.h"
#include "winui_panel_iid.h"
extern "C" {
#include "frame_clock.h"
}

template<class T> static void release(T *&value) { if (value) { value->Release(); value = nullptr; } }
template<class T> struct Com {
    T *p = nullptr;
    ~Com() { release(p); }
    T *operator->() const { return p; }
};

/* ABI layout from microsoft.ui.xaml.media.dxinterop.h; IID is SDK-generated. */
struct PanelNative : IUnknown { virtual HRESULT STDMETHODCALLTYPE SetSwapChain(IDXGISwapChain *) = 0; };

struct HvDesktopPresenter {
    ID3D11Device *device = nullptr;
    ID3D11Device5 *device5 = nullptr;
    ID3D11DeviceContext *context = nullptr;
    ID3D11DeviceContext4 *context4 = nullptr;
    IDXGISwapChain2 *swapchain = nullptr;
    ID3D11Texture2D *upload = nullptr;
    ID3D11ShaderResourceView *upload_view = nullptr;
    ID3D11VertexShader *vertex = nullptr;
    ID3D11PixelShader *pixel = nullptr;
    ID3D11SamplerState *sampler = nullptr;
    HANDLE frame_ready = nullptr;
    HANDLE cadence_timer = nullptr;
    HvFrameClock clock = {};
    uint32_t clock_n = 0, clock_d = 0;
    uint32_t width = 1, height = 1, upload_width = 0, upload_height = 0;
    float scale_x = 0, scale_y = 0;
    DXGI_FORMAT upload_format = DXGI_FORMAT_UNKNOWN;
    std::atomic<uint64_t> presents{0}, uploads{0}, shared_frames{0};
    std::atomic<int32_t> last_error{0};
    std::atomic<uint32_t> refresh_n{0}, refresh_d{1};
    uint64_t adapter_luid = 0;
    bool shared_fences = false;
    ~HvDesktopPresenter() {
        if (context) { context->ClearState(); context->Flush(); }
        release(upload_view); release(upload);
        release(sampler); release(pixel); release(vertex);
        release(swapchain);
        if (frame_ready) CloseHandle(frame_ready);
        if (cadence_timer) CloseHandle(cadence_timer);
        release(context4); release(context); release(device5); release(device);
    }
    HRESULT result(HRESULT error) { last_error.store(error); return error; }
};

struct HvDesktopSharedImage {
    HvDesktopPresenter *owner = nullptr;
    ID3D11Texture2D *texture = nullptr;
    ID3D11ShaderResourceView *view = nullptr;
    ID3D11Fence *ready = nullptr, *recycled = nullptr;
    uint32_t width = 0, height = 0;
    uint64_t last_ready = 0, last_release = 0;
    ~HvDesktopSharedImage() { release(view); release(texture); release(ready); release(recycled); }
};

static HRESULT shaders(HvDesktopPresenter *p) {
    const char source[] =
        "Texture2D frame:register(t0); SamplerState sampleFrame:register(s0);"
        "struct V{float4 p:SV_Position;float2 uv:TEXCOORD0;};"
        "V vs(uint id:SV_VertexID){V v;v.uv=float2((id<<1)&2,id&2);"
        "v.p=float4(v.uv.x*2-1,1-v.uv.y*2,0,1);return v;}"
        "float4 ps(V v):SV_Target{ return float4(frame.Sample(sampleFrame,v.uv).rgb,1);}";
    Com<ID3DBlob> vs, ps, errors;
    HRESULT hr = D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "vs", "vs_4_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs.p, &errors.p);
    if (FAILED(hr)) return hr;
    release(errors.p);
    hr = D3DCompile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "ps", "ps_4_0",
                    D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps.p, &errors.p);
    if (FAILED(hr)) return hr;
    hr = p->device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &p->vertex);
    if (FAILED(hr)) return hr;
    hr = p->device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &p->pixel);
    if (FAILED(hr)) return hr;
    D3D11_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.MaxLOD = D3D11_FLOAT32_MAX;
    return p->device->CreateSamplerState(&sampler, &p->sampler);
}

int32_t hv_desktop_present_create(HvDesktopPresenter **out, void **swapchain) {
    if (!out || !swapchain) return E_POINTER;
    *out = nullptr; *swapchain = nullptr;
    HvDesktopPresenter *p = new(std::nothrow) HvDesktopPresenter;
    if (!p) return E_OUTOFMEMORY;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, D3D11_SDK_VERSION, &p->device, nullptr, &p->context);
    Com<IDXGIDevice> dxgi;
    Com<IDXGIAdapter> adapter;
    Com<IDXGIFactory2> factory;
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = desc.Height = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 3;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    Com<IDXGISwapChain1> chain;
    if (SUCCEEDED(hr)) hr = p->device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi.p);
    if (SUCCEEDED(hr)) hr = dxgi->GetAdapter(&adapter.p);
    if (SUCCEEDED(hr)) hr = adapter->GetParent(__uuidof(IDXGIFactory2), (void **)&factory.p);
    if (SUCCEEDED(hr)) {
        DXGI_ADAPTER_DESC info = {};
        hr = adapter->GetDesc(&info);
        p->adapter_luid = (uint64_t)(uint32_t)info.AdapterLuid.LowPart |
                         (uint64_t)(uint32_t)info.AdapterLuid.HighPart << 32;
    }
    if (SUCCEEDED(hr)) hr = factory->CreateSwapChainForComposition(p->device, &desc, nullptr, &chain.p);
    if (SUCCEEDED(hr)) hr = chain->QueryInterface(__uuidof(IDXGISwapChain2), (void **)&p->swapchain);
    if (SUCCEEDED(hr)) hr = p->swapchain->SetMaximumFrameLatency(1);
    if (SUCCEEDED(hr)) {
        p->frame_ready = p->swapchain->GetFrameLatencyWaitableObject();
        if (!p->frame_ready) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (SUCCEEDED(hr)) hr = shaders(p);
    if (SUCCEEDED(hr)) {
        p->cadence_timer = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!p->cadence_timer && GetLastError() == ERROR_INVALID_PARAMETER)
            p->cadence_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!p->cadence_timer) hr = HRESULT_FROM_WIN32(GetLastError());
    }
    if (FAILED(hr)) { delete p; return hr; }
    if (SUCCEEDED(p->device->QueryInterface(__uuidof(ID3D11Device5), (void **)&p->device5)) &&
        SUCCEEDED(p->context->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&p->context4)))
        p->shared_fences = true;
    *swapchain = p->swapchain; // Borrowed; presenter owns the reference.
    *out = p;
    return S_OK;
}

void hv_desktop_present_destroy(HvDesktopPresenter *p) { delete p; }
void *hv_desktop_present_wait_handle(HvDesktopPresenter *p) { return p ? p->frame_ready : nullptr; }
int32_t hv_desktop_present_wait(HvDesktopPresenter *p, void *cancel_event) {
    if (!p || !cancel_event) return E_INVALIDARG;
    HANDLE handles[2] = {(HANDLE)cancel_event, p->frame_ready};
    DWORD status = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    if (status == WAIT_OBJECT_0) return S_FALSE;
    if (status != WAIT_OBJECT_0 + 1) return p->result(HRESULT_FROM_WIN32(GetLastError()));
    uint32_t numerator = p->refresh_n.load(), denominator = p->refresh_d.load();
    if (!numerator || !denominator || (uint64_t)numerator > 120ull * denominator) {
        numerator = 120; denominator = 1;
    }
    LARGE_INTEGER now, frequency;
    QueryPerformanceCounter(&now);
    if (p->clock_n != numerator || p->clock_d != denominator) {
        QueryPerformanceFrequency(&frequency);
        if (hv_frame_clock_init(&p->clock, frequency.QuadPart, numerator, denominator, now.QuadPart))
            return p->result(E_INVALIDARG);
        p->clock_n = numerator; p->clock_d = denominator;
    }
    if ((uint64_t)now.QuadPart < p->clock.next) {
        uint64_t remaining = p->clock.next - now.QuadPart;
        LARGE_INTEGER due;
        due.QuadPart = -(LONGLONG)(remaining * 10000000ull / p->clock.frequency + 1);
        if (!SetWaitableTimer(p->cadence_timer, &due, 0, nullptr, nullptr, FALSE))
            return p->result(HRESULT_FROM_WIN32(GetLastError()));
        handles[1] = p->cadence_timer;
        status = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (status == WAIT_OBJECT_0) return S_FALSE;
        if (status != WAIT_OBJECT_0 + 1) return p->result(HRESULT_FROM_WIN32(GetLastError()));
        QueryPerformanceCounter(&now);
    }
    hv_frame_clock_advance(&p->clock, now.QuadPart);
    return S_OK;
}
int32_t hv_desktop_present_attach(void *panel_unknown, void *swapchain) {
    if (!panel_unknown) return E_POINTER;
    Com<PanelNative> panel;
    GUID panel_iid;
    HRESULT hr = IIDFromString(HV_WINUI_PANEL_IID, &panel_iid);
    if (SUCCEEDED(hr)) hr = ((IUnknown *)panel_unknown)->QueryInterface(panel_iid, (void **)&panel.p);
    return FAILED(hr) ? hr : panel->SetSwapChain((IDXGISwapChain *)swapchain);
}

int32_t hv_desktop_present_output(HvDesktopPresenter *p, void *window) {
    if (!p || !window) return E_INVALIDARG;
    MONITORINFOEXW monitor = {};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow((HWND)window, MONITOR_DEFAULTTONEAREST), &monitor))
        return p->result(HRESULT_FROM_WIN32(GetLastError()));
    /* QueryDisplayConfig preserves 120000/1001; EnumDisplaySettings rounds it. */
    for (int attempt = 0; attempt < 3; attempt++) {
        UINT32 paths_count = 0, modes_count = 0;
        LONG status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths_count, &modes_count);
        if (status) return p->result(HRESULT_FROM_WIN32(status));
        DISPLAYCONFIG_PATH_INFO *paths = new(std::nothrow) DISPLAYCONFIG_PATH_INFO[paths_count];
        DISPLAYCONFIG_MODE_INFO *modes = new(std::nothrow) DISPLAYCONFIG_MODE_INFO[modes_count];
        if (!paths || !modes) { delete[] paths; delete[] modes; return p->result(E_OUTOFMEMORY); }
        status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths_count, paths, &modes_count, modes, nullptr);
        uint32_t numerator = 0, denominator = 1;
        if (!status) for (UINT32 i = 0; i < paths_count; i++) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME name = {};
            name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            name.header.size = sizeof(name);
            name.header.adapterId = paths[i].sourceInfo.adapterId;
            name.header.id = paths[i].sourceInfo.id;
            if (!DisplayConfigGetDeviceInfo(&name.header) && !wcscmp(name.viewGdiDeviceName, monitor.szDevice)) {
                numerator = paths[i].targetInfo.refreshRate.Numerator;
                denominator = paths[i].targetInfo.refreshRate.Denominator;
                break;
            }
        }
        delete[] paths; delete[] modes;
        if (status == ERROR_INSUFFICIENT_BUFFER) continue;
        if (status) return p->result(HRESULT_FROM_WIN32(status));
        if (!numerator || !denominator) return p->result(DXGI_ERROR_NOT_FOUND);
        p->refresh_n = numerator; p->refresh_d = denominator;
        return S_OK;
    }
    return p->result(HRESULT_FROM_WIN32(ERROR_RETRY));
}

int32_t hv_desktop_present_resize(HvDesktopPresenter *p, uint32_t width, uint32_t height,
                                   float scale_x, float scale_y) {
    if (!p || !width || !height || width > 16384 || height > 16384 ||
        !std::isfinite(scale_x) || !std::isfinite(scale_y) || scale_x <= 0 || scale_y <= 0)
        return E_INVALIDARG;
    HRESULT hr = S_OK;
    if (width != p->width || height != p->height) {
        p->context->OMSetRenderTargets(0, nullptr, nullptr);
        hr = p->swapchain->ResizeBuffers(3, width, height, DXGI_FORMAT_UNKNOWN,
                                        DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT);
        if (FAILED(hr)) return p->result(hr);
        p->width = width; p->height = height;
    }
    if (scale_x != p->scale_x || scale_y != p->scale_y) {
        // XAML scales DIPs to pixels; cancel it for this already pixel-sized swapchain.
        DXGI_MATRIX_3X2_F matrix = {1.0f / scale_x, 0, 0, 1.0f / scale_y, 0, 0};
        hr = p->swapchain->SetMatrixTransform(&matrix);
        if (SUCCEEDED(hr)) { p->scale_x = scale_x; p->scale_y = scale_y; }
    }
    return p->result(hr);
}

static HRESULT draw(HvDesktopPresenter *p, ID3D11ShaderResourceView *source, uint32_t width, uint32_t height) {
    Com<ID3D11Texture2D> back;
    Com<ID3D11RenderTargetView> target;
    HRESULT hr = p->swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back.p);
    if (FAILED(hr)) return hr;
    hr = p->device->CreateRenderTargetView(back.p, nullptr, &target.p);
    if (FAILED(hr)) return hr;
    float scale_x = (float)p->width / width, scale_y = (float)p->height / height;
    float scale = scale_x < scale_y ? scale_x : scale_y;
    D3D11_VIEWPORT viewport = {((float)p->width-width*scale)/2, ((float)p->height-height*scale)/2,
                               width*scale, height*scale, 0, 1};
    const float black[4] = {0,0,0,1};
    p->context->ClearRenderTargetView(target.p, black);
    p->context->OMSetRenderTargets(1, &target.p, nullptr);
    p->context->RSSetViewports(1, &viewport);
    p->context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    p->context->VSSetShader(p->vertex, nullptr, 0);
    p->context->PSSetShader(p->pixel, nullptr, 0);
    p->context->PSSetShaderResources(0, 1, &source);
    p->context->PSSetSamplers(0, 1, &p->sampler);
    p->context->Draw(3, 0);
    source = nullptr;
    p->context->PSSetShaderResources(0, 1, &source);
    p->context->OMSetRenderTargets(0, nullptr, nullptr);
    return S_OK;
}

#ifdef HV_PRESENT_TEST
static void (*inspect_rendered_frame)(HvDesktopPresenter *) = nullptr;
#endif
static HRESULT present(HvDesktopPresenter *p) {
#ifdef HV_PRESENT_TEST
    if (inspect_rendered_frame) inspect_rendered_frame(p);
#endif
    HRESULT hr = p->swapchain->Present(1, 0);
    if (hr == S_OK) p->presents++;
    return p->result(hr);
}

int32_t hv_desktop_present_ram(HvDesktopPresenter *p, const void *pixels, uint32_t width,
                               uint32_t height, uint32_t stride, uint32_t fourcc) {
    if (!p || !pixels || !width || !height || width > 16384 || height > 16384 ||
        stride < width * 4) return E_INVALIDARG;
    DXGI_FORMAT format;
    switch (fourcc) {
    case 0x34325241: case 0x34325258: format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case 0x34324241: case 0x34324258: format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
    case 0x30334241: format = DXGI_FORMAT_R10G10B10A2_UNORM; break;
    default: return p->result(DXGI_ERROR_UNSUPPORTED);
    }
    HRESULT hr;
    if (!p->upload || p->upload_width != width || p->upload_height != height || p->upload_format != format) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width; desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format; desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        Com<ID3D11Texture2D> upload;
        Com<ID3D11ShaderResourceView> view;
        hr = p->device->CreateTexture2D(&desc, nullptr, &upload.p);
        if (SUCCEEDED(hr)) hr = p->device->CreateShaderResourceView(upload.p, nullptr, &view.p);
        if (FAILED(hr)) return p->result(hr);
        release(p->upload_view); release(p->upload);
        p->upload = upload.p; upload.p = nullptr;
        p->upload_view = view.p; view.p = nullptr;
        p->upload_width = width; p->upload_height = height; p->upload_format = format;
    }
    p->context->UpdateSubresource(p->upload, 0, nullptr, pixels, stride, 0);
    p->uploads++;
    hr = draw(p, p->upload_view, width, height);
    return FAILED(hr) ? p->result(hr) : present(p);
}

int32_t hv_desktop_present_redraw(HvDesktopPresenter *p) {
    if (!p || !p->upload_view) return E_INVALIDARG;
    HRESULT hr = draw(p, p->upload_view, p->upload_width, p->upload_height);
    return FAILED(hr) ? p->result(hr) : present(p);
}

int32_t hv_desktop_present_import(HvDesktopPresenter *p, void *texture_handle,
    void *ready_handle, void *release_handle, HvDesktopSharedImage **out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!p || !texture_handle || !ready_handle || !release_handle ||
        ready_handle == release_handle) return E_INVALIDARG;
    if (!p->shared_fences) return p->result(DXGI_ERROR_UNSUPPORTED);
    HvDesktopSharedImage *image = new(std::nothrow) HvDesktopSharedImage;
    if (!image) return p->result(E_OUTOFMEMORY);
    HRESULT hr = p->device5->OpenSharedResource1(texture_handle, __uuidof(ID3D11Texture2D), (void **)&image->texture);
    if (SUCCEEDED(hr)) hr = p->device5->OpenSharedFence(ready_handle, __uuidof(ID3D11Fence), (void **)&image->ready);
    if (SUCCEEDED(hr)) hr = p->device5->OpenSharedFence(release_handle, __uuidof(ID3D11Fence), (void **)&image->recycled);
    if (FAILED(hr)) { delete image; return p->result(hr); }
    D3D11_TEXTURE2D_DESC desc = {};
    image->texture->GetDesc(&desc);
    if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1 || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
        hr = DXGI_ERROR_UNSUPPORTED;
    if (SUCCEEDED(hr)) hr = p->device->CreateShaderResourceView(image->texture, nullptr, &image->view);
    if (FAILED(hr)) { delete image; return p->result(hr); }
    image->owner = p; image->width = desc.Width; image->height = desc.Height;
    *out = image;
    return S_OK;
}

void hv_desktop_present_release_image(HvDesktopSharedImage *image) { delete image; }

int32_t hv_desktop_present_shared(HvDesktopPresenter *p, HvDesktopSharedImage *image,
    uint64_t ready_value, uint64_t release_value) {
    if (!p || !image || image->owner != p || ready_value <= image->last_ready ||
        release_value <= image->last_release) return E_INVALIDARG;
    HRESULT hr = p->context4->Wait(image->ready, ready_value);
    if (SUCCEEDED(hr)) hr = draw(p, image->view, image->width, image->height);
    /* Signal after sampling finishes; the producer can recycle before vsync. */
    if (SUCCEEDED(hr)) hr = p->context4->Signal(image->recycled, release_value);
    if (FAILED(hr)) return p->result(hr);
    image->last_ready = ready_value; image->last_release = release_value;
    p->shared_frames++;
    return present(p);
}

int32_t hv_desktop_present_stats(HvDesktopPresenter *p, HvDesktopPresentStats *out) {
    if (!p || !out) return E_POINTER;
    *out = {p->presents.load(), p->uploads.load(), p->shared_frames.load(), p->adapter_luid,
            p->refresh_n.load(), p->refresh_d.load(), p->last_error.load(), 1, p->shared_fences};
    return S_OK;
}
