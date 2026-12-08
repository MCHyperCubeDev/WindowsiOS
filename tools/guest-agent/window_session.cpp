#define WIN32_LEAN_AND_MEAN
#include "window_session.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace winrt;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

namespace {
std::string quoted(const WCHAR *value) {
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, nullptr, 0, nullptr, nullptr);
    if (!size) return "\"\"";
    std::string utf8(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, utf8.data(), size, nullptr, nullptr);
    std::string result = "\"";
    for (int i = 0; i < size - 1; ++i) {
        unsigned char c = static_cast<unsigned char>(utf8[static_cast<size_t>(i)]);
        if (c == '"' || c == '\\') { result += '\\'; result += static_cast<char>(c); }
        else if (c < 0x20) {
            char escaped[7]; sprintf_s(escaped, "\\u%04x", c); result += escaped;
        } else result += static_cast<char>(c);
    }
    return result + '"';
}

struct Catalog { std::string windows; unsigned count = 0; DWORD session = 0; };
BOOL CALLBACK enumerate(HWND window, LPARAM opaque) {
    auto &catalog = *reinterpret_cast<Catalog *>(opaque);
    if (catalog.count >= 128 || catalog.windows.size() > 128 * 1024) return FALSE;
    if (!IsWindowVisible(window) || (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    DWORD pid = 0, session = 0;
    GetWindowThreadProcessId(window, &pid);
    if (!pid || !ProcessIdToSessionId(pid, &session) || session != catalog.session) return TRUE;
    WCHAR title[513] = {};
    GetWindowTextW(window, title, static_cast<int>(std::size(title)));
    if (!title[0]) return TRUE;
    RECT rectangle = {};
    if (!GetWindowRect(window, &rectangle) || rectangle.right <= rectangle.left || rectangle.bottom <= rectangle.top) return TRUE;
    char fields[320];
    sprintf_s(fields, "%s{\"probeIndex\":%u,\"pid\":%lu,\"bounds\":[%ld,%ld,%ld,%ld],\"minimized\":%s,\"title\":",
        catalog.count ? "," : "", catalog.count, pid, rectangle.left, rectangle.top,
        rectangle.right, rectangle.bottom, IsIconic(window) ? "true" : "false");
    catalog.windows += fields; catalog.windows += quoted(title); catalog.windows += '}';
    ++catalog.count;
    return TRUE;
}

LRESULT CALLBACK probe_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT) {
        PAINTSTRUCT paint;
        HDC dc = BeginPaint(window, &paint);
        RECT rectangle; GetClientRect(window, &rectangle);
        HBRUSH brush = CreateSolidBrush(GetWindowLongPtrW(window, GWLP_USERDATA) ? RGB(20, 210, 40) : RGB(210, 20, 40));
        FillRect(dc, &rectangle, brush); DeleteObject(brush); EndPaint(window, &paint);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

struct ProbeResult {
    bool supported = false, success = false, hardware = false, focus = false;
    unsigned frames = 0, red = 0, green = 0;
    HRESULT error = S_OK;
    const char *stage = "support";
};

ProbeResult capture_probe() {
    ProbeResult result;
    HWND window = nullptr;
    HWND previous = nullptr;
    try {
        result.supported = GraphicsCaptureSession::IsSupported();
        if (!result.supported) return result;
        result.stage = "d3d_device";
        com_ptr<ID3D11Device> device;
        com_ptr<ID3D11DeviceContext> context;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put());
        result.hardware = SUCCEEDED(hr);
        if (FAILED(hr)) check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
        WNDCLASSW cls = {};
        cls.lpfnWndProc = probe_proc; cls.hInstance = GetModuleHandleW(nullptr); cls.lpszClassName = L"WinanVMFusionProbe";
        if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) throw_last_error();
        /* Only this disposable probe window is activated; user application focus is not changed by catalog refreshes. */
        result.stage = "probe_window";
        previous = GetForegroundWindow();
        window = CreateWindowExW(WS_EX_TOOLWINDOW, cls.lpszClassName, L"WinanVM capture probe",
            WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 360, 240,
            nullptr, nullptr, cls.hInstance, nullptr);
        if (!window) throw_last_error();
        ShowWindow(window, SW_SHOWNORMAL);
        SetWindowPos(window, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        UpdateWindow(window);
        SetForegroundWindow(window);
        result.focus = GetForegroundWindow() == window;
        result.stage = "capture_item";
        auto factory = get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        GraphicsCaptureItem item{nullptr};
        check_hresult(factory->CreateForWindow(window, guid_of<GraphicsCaptureItem>(), put_abi(item)));
        result.stage = "dxgi_interop";
        com_ptr<IInspectable> inspectable;
        check_hresult(CreateDirect3D11DeviceFromDXGIDevice(device.as<IDXGIDevice>().get(), inspectable.put()));
        auto graphics = inspectable.as<IDirect3DDevice>();
        result.stage = "frame_pool";
        auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(graphics,
            DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
        auto capture = pool.CreateCaptureSession(item);
        result.stage = "start_capture";
        capture.StartCapture();
        result.stage = "read_frames";
        ULONGLONG begin = GetTickCount64(), lastPaint = 0;
        while (GetTickCount64() - begin < 4500) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
            ULONGLONG elapsed = GetTickCount64() - begin;
            if (!lastPaint || elapsed - lastPaint >= 200) {
                SetWindowLongPtrW(window, GWLP_USERDATA, static_cast<LONG_PTR>((elapsed / 600) & 1));
                InvalidateRect(window, nullptr, FALSE); UpdateWindow(window); lastPaint = elapsed;
            }
            auto frame = pool.TryGetNextFrame();
            if (!frame) { Sleep(15); continue; }
            ++result.frames;
            auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
            com_ptr<ID3D11Texture2D> source;
            check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), source.put_void()));
            D3D11_TEXTURE2D_DESC desc; source->GetDesc(&desc);
            if (!desc.Width || !desc.Height || desc.Width > 4096 || desc.Height > 4096) throw hresult_error(E_INVALIDARG);
            desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            com_ptr<ID3D11Texture2D> staging;
            check_hresult(device->CreateTexture2D(&desc, nullptr, staging.put()));
            context->CopyResource(staging.get(), source.get());
            D3D11_MAPPED_SUBRESOURCE mapped;
            check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
            const auto pixel = static_cast<const BYTE *>(mapped.pData) +
                static_cast<size_t>(desc.Height / 2) * mapped.RowPitch + (desc.Width / 2) * 4;
            if (pixel[2] > 150 && pixel[1] < 80) ++result.red;
            if (pixel[1] > 150 && pixel[2] < 80) ++result.green;
            context->Unmap(staging.get(), 0);
            frame.Close();
        }
        capture.Close(); pool.Close();
        result.success = result.frames >= 4 && result.red >= 2 && result.green >= 2;
        result.stage = result.success ? "complete" : "frame_content";
    } catch (hresult_error const &error) { result.error = error.code(); }
      catch (...) { result.error = E_FAIL; }
    if (previous && window && GetForegroundWindow() == window) SetForegroundWindow(previous);
    if (window) DestroyWindow(window);
    return result;
}

bool write_all(HANDLE pipe, const void *data, DWORD bytes) {
    auto cursor = static_cast<const BYTE *>(data);
    while (bytes) {
        DWORD written = 0;
        if (!WriteFile(pipe, cursor, bytes, &written, nullptr) || !written) return false;
        cursor += written; bytes -= written;
    }
    return true;
}
}

extern "C" int fusion_window_report(char **json, DWORD *bytes, BOOL probe) {
    if (!json || !bytes) return ERROR_INVALID_PARAMETER;
    *json = nullptr; *bytes = 0;
    try {
        init_apartment(apartment_type::multi_threaded);
        struct Apartment { ~Apartment() { uninit_apartment(); } } apartment;
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        Catalog catalog;
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &catalog.session) || !catalog.session)
            return ERROR_NO_SUCH_LOGON_SESSION;
        EnumWindows(enumerate, reinterpret_cast<LPARAM>(&catalog));
        ProbeResult capture;
        if (probe) capture = capture_probe();
        else {
            try { capture.supported = GraphicsCaptureSession::IsSupported(); }
            catch (hresult_error const &error) { capture.error = error.code(); }
        }
        char header[768];
        sprintf_s(header, "{\"protocolVersion\":1,\"type\":\"CAPABILITIES\",\"sessionId\":%lu,"
            "\"captureSupported\":%s,\"captureVerified\":%s,\"probePerformed\":%s,"
            "\"hardwareDevice\":%s,\"probeFrames\":%u,\"redFrames\":%u,\"greenFrames\":%u,"
            "\"focusVerified\":%s,\"captureHresult\":%ld,\"captureStage\":\"%s\",\"windowCount\":%u,\"windows\":[",
            catalog.session, capture.supported ? "true" : "false", capture.success ? "true" : "false",
            probe ? "true" : "false", capture.hardware ? "true" : "false", capture.frames,
            capture.red, capture.green, capture.focus ? "true" : "false", capture.error, capture.stage, catalog.count);
        std::string report = header + catalog.windows + "]}";
        if (report.size() >= FUSION_REPORT_MAX) return ERROR_BUFFER_OVERFLOW;
        *json = static_cast<char *>(malloc(report.size() + 1));
        if (!*json) return ERROR_NOT_ENOUGH_MEMORY;
        memcpy(*json, report.c_str(), report.size() + 1);
        *bytes = static_cast<DWORD>(report.size());
        return 0;
    } catch (hresult_error const &error) { return static_cast<int>(error.code()); }
      catch (...) { return ERROR_UNHANDLED_EXCEPTION; }
}

extern "C" void fusion_window_free(char *json) { free(json); }

extern "C" int fusion_window_session(const WCHAR *name, DWORD server_pid) {
    const WCHAR prefix[] = L"\\\\.\\pipe\\WinanVMFusion-";
    if (!name || wcsncmp(name, prefix, std::size(prefix) - 1) || !server_pid) return ERROR_INVALID_PARAMETER;
    if (!WaitNamedPipeW(name, 10000)) return static_cast<int>(GetLastError());
    HANDLE pipe = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return static_cast<int>(GetLastError());
    ULONG actual = 0;
    if (!GetNamedPipeServerProcessId(pipe, &actual) || actual != server_pid) { CloseHandle(pipe); return ERROR_ACCESS_DENIED; }
    BYTE command = 0; DWORD read = 0;
    if (!ReadFile(pipe, &command, 1, &read, nullptr) || read != 1 || command > 2) {
        CloseHandle(pipe); return ERROR_INVALID_DATA;
    }
    if (command == 2) {
        int error = fusion_window_live(pipe);
        CloseHandle(pipe);
        return error;
    }
    char *json = nullptr; DWORD bytes = 0;
    int error = fusion_window_report(&json, &bytes, command == 1);
    BYTE header[4] = { static_cast<BYTE>(bytes >> 24), static_cast<BYTE>(bytes >> 16), static_cast<BYTE>(bytes >> 8), static_cast<BYTE>(bytes) };
    if (!error && (!write_all(pipe, header, sizeof(header)) || !write_all(pipe, json, bytes))) error = ERROR_WRITE_FAULT;
    if (!error) {
        BYTE accepted = 0;
        if (!ReadFile(pipe, &accepted, 1, &read, nullptr) || read != 1 || accepted != 1) error = ERROR_READ_FAULT;
    }
    fusion_window_free(json); CloseHandle(pipe);
    return error;
}

extern "C" int fusion_window_self_test(void) {
    char *json = nullptr; DWORD bytes = 0;
    int error = fusion_window_report(&json, &bytes, TRUE);
    if (error) { fprintf(stderr, "Window probe failed: %d\n", error); return error; }
    fwrite(json, 1, bytes, stdout); putchar('\n');
    bool success = strstr(json, "\"captureVerified\":true") != nullptr;
    fusion_window_free(json);
    return success ? 0 : 1;
}
