#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <cstdio>
#include <cstring>

static void print_text(const WCHAR *value) {
    char utf8[1024] = {};
    WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8, sizeof utf8, NULL, NULL);
    std::putchar('"');
    for (const unsigned char *p = reinterpret_cast<unsigned char *>(utf8); *p; ++p) {
        if (*p == '"' || *p == '\\') std::putchar('\\');
        if (*p < 32) std::printf("\\u%04x", *p);
        else std::putchar(*p);
    }
    std::putchar('"');
}

static void print_guid(const GUID &value) {
    std::printf("\"%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x\"",
        value.Data1, value.Data2, value.Data3, value.Data4[0], value.Data4[1],
        value.Data4[2], value.Data4[3], value.Data4[4], value.Data4[5], value.Data4[6], value.Data4[7]);
}

static const char *codec_name(const GUID &profile) {
    if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_H264_VLD_NOFGT)) return "h264";
    if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_HEVC_VLD_MAIN)) return "hevc-main";
    if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10)) return "hevc-main10";
    if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0)) return "vp9-profile0";
    if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_VP9_VLD_10BIT_PROFILE2)) return "vp9-profile2";
    return "other";
}

int main(void) {
    IDXGIFactory1 *factory = NULL;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory));
    if (FAILED(hr)) {
        std::printf("{\"error\":\"CreateDXGIFactory1\",\"hr\":\"0x%08lx\"}\n", static_cast<ULONG>(hr));
        return 1;
    }
    unsigned adapters = 0, supported = 0, errors = 0;
    for (UINT index = 0; index < 32; ++index) {
        IDXGIAdapter1 *adapter = NULL;
        hr = factory->EnumAdapters1(index, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) { ++errors; break; }
        DXGI_ADAPTER_DESC1 description = {};
        hr = adapter->GetDesc1(&description);
        if (FAILED(hr)) { adapter->Release(); ++errors; continue; }
        if (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) { adapter->Release(); continue; }
        ++adapters;
        ID3D11Device *device = NULL;
        ID3D11DeviceContext *context = NULL;
        D3D_FEATURE_LEVEL level;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
        hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, &level, &context);
        HRESULT video_create = hr;
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0,
                levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, &level, &context);
        }
        std::printf("{\"adapter\":%u,\"name\":", index);
        print_text(description.Description);
        std::printf(",\"video_create_hr\":\"0x%08lx\",\"device_hr\":\"0x%08lx\"",
            static_cast<ULONG>(video_create), static_cast<ULONG>(hr));
        ID3D11VideoDevice *video = NULL;
        UINT count = 0;
        if (SUCCEEDED(hr)) {
            hr = device->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void **>(&video));
            if (SUCCEEDED(hr)) count = video->GetVideoDecoderProfileCount();
        }
        std::printf(",\"video_interface_hr\":\"0x%08lx\",\"profile_count\":%u}\n",
            static_cast<ULONG>(hr), count);
        if (count > 1024) { ++errors; count = 0; }
        for (UINT profile_index = 0; profile_index < count; ++profile_index) {
            GUID profile;
            hr = video->GetVideoDecoderProfile(profile_index, &profile);
            if (FAILED(hr)) { ++errors; continue; }
            std::printf("{\"adapter\":%u,\"codec\":\"%s\",\"profile\":", index, codec_name(profile));
            print_guid(profile);
            const DXGI_FORMAT formats[] = {DXGI_FORMAT_NV12, DXGI_FORMAT_P010};
            for (DXGI_FORMAT format : formats) {
                BOOL available = FALSE;
                UINT configs = 0;
                HRESULT format_hr = video->CheckVideoDecoderFormat(&profile, format, &available);
                D3D11_VIDEO_DECODER_DESC descriptor = {profile, 1920, 1080, format};
                HRESULT config_hr = S_OK;
                if (SUCCEEDED(format_hr) && available)
                    config_hr = video->GetVideoDecoderConfigCount(&descriptor, &configs);
                if (FAILED(config_hr)) configs = 0;
                if (configs) ++supported;
                std::printf(",\"%s_1080p_configs\":%u", format == DXGI_FORMAT_NV12 ? "nv12" : "p010", configs);
            }
            std::puts("}");
        }
        if (video) video->Release();
        if (context) context->Release();
        if (device) device->Release();
        adapter->Release();
    }
    factory->Release();
    std::printf("{\"summary\":true,\"hardware_adapters\":%u,\"decode_1080p_configurations\":%u,"
                "\"errors\":%u,\"actual_decode_tested\":false}\n", adapters, supported, errors);
    return errors || !adapters ? 1 : 0;
}
