#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include "window_session.h"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <wincrypt.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace winrt;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;

namespace {
constexpr size_t MAX_WINDOWS = 16;
std::string quote(const WCHAR *text) {
    int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(bytes > 0 ? bytes : 1), 0), result = "\"";
    if (bytes) WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), bytes, nullptr, nullptr);
    for (unsigned char c : utf8) {
        if (!c) break;
        if (c == '"' || c == '\\') { result += '\\'; result += static_cast<char>(c); }
        else if (c < 32) { char escaped[7]; sprintf_s(escaped, "\\u%04x", c); result += escaped; }
        else result += static_cast<char>(c);
    }
    return result + '"';
}
bool io(HANDLE pipe, void *data, DWORD size, bool sending) {
    BYTE *at = static_cast<BYTE *>(data);
    while (size) {
        DWORD done = 0;
        BOOL ok = sending ? WriteFile(pipe, at, size, &done, nullptr) : ReadFile(pipe, at, size, &done, nullptr);
        if (!ok || !done) return false;
        at += done; size -= done;
    }
    return true;
}
bool send(HANDLE pipe, const std::string &json) {
    if (json.empty() || json.size() > FUSION_REPORT_MAX) return false;
    DWORD bytes = static_cast<DWORD>(json.size());
    BYTE header[4] = {static_cast<BYTE>(bytes >> 24), static_cast<BYTE>(bytes >> 16),
        static_cast<BYTE>(bytes >> 8), static_cast<BYTE>(bytes)};
    return io(pipe, header, 4, true) && io(pipe, const_cast<char *>(json.data()), bytes, true);
}
struct Window {
    HWND hwnd = nullptr;
    DWORD id = 0, pid = 0, frame = 0;
    ULONGLONG created = 0;
    RECT bounds{};
    bool seen = false;
    std::wstring title;
    GraphicsCaptureItem item{nullptr};
    Direct3D11CaptureFramePool pool{nullptr};
    GraphicsCaptureSession capture{nullptr};
    void stop_capture() {
        try { if (capture) capture.Close(); if (pool) pool.Close(); } catch (...) {}
        capture = nullptr; pool = nullptr; item = nullptr;
    }
    ~Window() { stop_capture(); }
};
ULONGLONG process_created(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return 0;
    FILETIME created{}, ended{}, kernel{}, user{};
    BOOL ok = GetProcessTimes(process, &created, &ended, &kernel, &user);
    CloseHandle(process);
    return ok ? (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime : 0;
}
struct Live {
    DWORD session = 0, next_id = 0, selected = 0, buttons = 0;
    unsigned candidates = 0;
    BYTE surface_key[16]{};
    std::string key_hex;
    WCHAR property[96]{};
    std::map<HWND, std::unique_ptr<Window>> windows;
    POINTER_TOUCH_INFO contacts[10]{};
    bool touching[10]{};
    com_ptr<ID3D11Device> device;
    com_ptr<ID3D11DeviceContext> context;
    IDirect3DDevice graphics{nullptr};
    bool touch_supported = false;
    std::string command_error;
    ~Live() {
        release();
        for (auto &pair : windows)
            if (GetPropW(pair.first, property) == reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(pair.second->id)))
                RemovePropW(pair.first, property);
    }
    void release() {
        POINTER_TOUCH_INFO ended[10]{};
        UINT count = 0;
        for (unsigned i = 0; i < 10; ++i) if (touching[i]) {
            ended[count] = contacts[i];
            ended[count++].pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            touching[i] = false;
        }
        if (count) InjectTouchInput(count, ended);
        if (buttons) {
            INPUT input{}; input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            SendInput(1, &input, sizeof(input));
        }
        buttons = 0;
    }
    bool valid(const Window &window) {
        DWORD pid = 0;
        return IsWindow(window.hwnd) && GetWindowThreadProcessId(window.hwnd, &pid) && pid == window.pid &&
            GetPropW(window.hwnd, property) == reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(window.id)) &&
            process_created(pid) == window.created;
    }
    static BOOL CALLBACK enumerate(HWND hwnd, LPARAM opaque) {
        auto &self = *reinterpret_cast<Live *>(opaque);
        if (!IsWindowVisible(hwnd) || hwnd == GetShellWindow() ||
            (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
        WCHAR cls[128]{}, title[513]{};
        GetClassNameW(hwnd, cls, 128);
        if (!wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"Shell_SecondaryTrayWnd") ||
            !wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) return TRUE;
        DWORD cloaked = 0, pid = 0, session = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
        GetWindowTextW(hwnd, title, 513);
        if (!title[0] || !GetWindowThreadProcessId(hwnd, &pid) ||
            !ProcessIdToSessionId(pid, &session) || session != self.session) return TRUE;
        ++self.candidates;
        auto found = self.windows.find(hwnd);
        if (found != self.windows.end() && !self.valid(*found->second)) {
            self.windows.erase(found); found = self.windows.end();
        }
        if (found == self.windows.end()) {
            if (self.windows.size() >= MAX_WINDOWS) return TRUE;
            ULONGLONG created = process_created(pid);
            if (!created || self.next_id == MAXDWORD) return TRUE;
            auto entry = std::make_unique<Window>();
            entry->hwnd = hwnd; entry->pid = pid; entry->created = created; entry->id = ++self.next_id;
            if (!SetPropW(hwnd, self.property, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(entry->id)))) return TRUE;
            found = self.windows.emplace(hwnd, std::move(entry)).first;
            if (IsIconic(hwnd)) ShowWindowAsync(hwnd, SW_RESTORE);
        }
        found->second->title = title; found->second->seen = true;
        return TRUE;
    }
    std::string catalog() {
        for (auto &pair : windows) pair.second->seen = false;
        candidates = 0;
        EnumWindows(enumerate, reinterpret_cast<LPARAM>(this));
        for (auto it = windows.begin(); it != windows.end();) {
            if (!it->second->seen) {
                if (valid(*it->second)) RemovePropW(it->first, property);
                it = windows.erase(it);
            } else ++it;
        }
        std::string json = "[";
        for (const auto &pair : windows) {
            const Window &entry = *pair.second;
            if (json.size() > 1) json += ',';
            json += "{\"id\":" + std::to_string(entry.id) + ",\"pid\":" + std::to_string(entry.pid) +
                ",\"surfaceKey\":\"" + key_hex + "\",\"title\":" + quote(entry.title.c_str()) + "}";
        }
        return json + "]";
    }
    std::string surface(Window &entry) {
        if (!valid(entry)) return {};
        if (!entry.capture) {
            auto factory = get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
            check_hresult(factory->CreateForWindow(entry.hwnd, guid_of<GraphicsCaptureItem>(), put_abi(entry.item)));
            auto size = entry.item.Size();
            if (size.Width <= 0 || size.Height <= 0 || size.Width > 4096 || size.Height > 4096)
                throw hresult_error(E_INVALIDARG);
            entry.pool = Direct3D11CaptureFramePool::CreateFreeThreaded(graphics,
                DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, size);
            entry.capture = entry.pool.CreateCaptureSession(entry.item);
            entry.capture.StartCapture();
            return {};
        }
        auto frame = entry.pool.TryGetNextFrame();
        if (!frame) return {};
        struct FrameClose { Direct3D11CaptureFrame &frame; ~FrameClose() { frame.Close(); } } close{frame};
        auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        com_ptr<ID3D11Texture2D> texture;
        check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), texture.put_void()));
        auto content = frame.ContentSize();
        if (content.Width <= 0 || content.Height <= 0 || content.Width > 4096 || content.Height > 4096)
            return {};
        D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
        if (static_cast<UINT>(content.Width) != desc.Width || static_cast<UINT>(content.Height) != desc.Height) {
            entry.pool.Recreate(graphics, DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, content);
            return {};
        }
        if (!GetWindowRect(entry.hwnd, &entry.bounds)) return {};
        DwmGetWindowAttribute(entry.hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &entry.bounds, sizeof(entry.bounds));
        struct SurfaceTag { DWORD magic, version; BYTE key[16]; DWORD id, sequence; } tag{};
        static_assert(sizeof(tag) == 32, "surface tag ABI");
        tag.magic = 0x31534746; tag.version = 1; tag.id = entry.id; tag.sequence = ++entry.frame;
        memcpy(tag.key, surface_key, 16);
        const GUID publish{0x4a8de41c,0x92ba,0x4d12,{0x84,0xab,0xa9,0xde,0xa1,0x72,0x76,0x60}};
        check_hresult(texture->SetPrivateData(publish, sizeof(tag), &tag));
        return "{\"id\":" + std::to_string(entry.id) + ",\"sequence\":" + std::to_string(entry.frame) +
            ",\"width\":" + std::to_string(content.Width) + ",\"height\":" + std::to_string(content.Height) +
            ",\"surfaceKey\":\"" + key_hex + "\"}";
    }
    void command(const FUSION_COMMAND &command) {
        command_error.clear();
        if (command.action == 0) return;
        if (command.action == 1) return;
        if (command.action == 6) { release(); return; }
        Window *entry = nullptr;
        for (auto &pair : windows) if (pair.second->id == command.window_id) entry = pair.second.get();
        if (!entry || !valid(*entry)) { release(); command_error = "window_expired"; return; }
        if (command.action != 2 && command.action != 7) release();
        if (selected && selected != entry->id) release();
        selected = entry->id;
        if (command.action == 3) { PostMessageW(entry->hwnd, WM_CLOSE, 0, 0); return; }
        if (IsIconic(entry->hwnd)) ShowWindow(entry->hwnd, SW_RESTORE);
        SetForegroundWindow(entry->hwnd);
        if (GetForegroundWindow() != entry->hwnd) { release(); command_error = "focus_denied"; return; }
        if (command.action == 4 || command.action == 5) {
            if (command.key > 65535) return;
            INPUT input[2]{};
            input[0].type = input[1].type = INPUT_KEYBOARD;
            if (command.action == 4) {
                input[0].ki.wScan = input[1].ki.wScan = static_cast<WORD>(command.key);
                input[0].ki.dwFlags = KEYEVENTF_UNICODE;
            } else input[0].ki.wVk = input[1].ki.wVk = static_cast<WORD>(command.key);
            input[1].ki.dwFlags = input[0].ki.dwFlags | KEYEVENTF_KEYUP;
            if (SendInput(2, input, sizeof(INPUT)) != 2) command_error = "input_failed";
        } else if (command.action == 2 || command.action == 7) {
            RECT bounds{}; GetWindowRect(entry->hwnd, &bounds);
            DwmGetWindowAttribute(entry->hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds));
            if (!command.frame || command.frame > entry->frame || entry->frame - command.frame > 2 ||
                !EqualRect(&bounds, &entry->bounds) ||
                command.x < 0 || command.x > 100000 || command.y < 0 || command.y > 100000 ||
                (command.action == 2 && command.buttons > 1)) {
                release(); command_error = "stale_geometry"; return;
            }
            LONG x = bounds.left + static_cast<LONG>(static_cast<LONGLONG>(bounds.right - bounds.left - 1) * command.x / 100000);
            LONG y = bounds.top + static_cast<LONG>(static_cast<LONGLONG>(bounds.bottom - bounds.top - 1) * command.y / 100000);
            if (command.action == 7) {
                if (!touch_supported || command.key < 1 || command.key > 10 ||
                    command.buttons < 1 || command.buttons > 3) {
                    release(); command_error = "touch_unavailable"; return;
                }
                unsigned index = command.key - 1;
                if ((command.buttons == 1 && touching[index]) || (command.buttons != 1 && !touching[index])) {
                    release(); command_error = "touch_sequence"; return;
                }
                auto &touch = contacts[index];
                touch.pointerInfo.pointerType = PT_TOUCH;
                touch.pointerInfo.pointerId = command.key;
                touch.pointerInfo.ptPixelLocation = {x, y};
                touch.touchFlags = TOUCH_FLAG_NONE;
                touch.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_ORIENTATION | TOUCH_MASK_PRESSURE;
                touch.rcContact = {x - 2, y - 2, x + 2, y + 2};
                touch.orientation = 90; touch.pressure = 512;
                touching[index] = true;
                POINTER_TOUCH_INFO packet[10]{};
                UINT count = 0;
                for (unsigned i = 0; i < 10; ++i) if (touching[i]) {
                    packet[count] = contacts[i];
                    packet[count].pointerInfo.pointerFlags = i == index && command.buttons == 3 ? POINTER_FLAG_UP :
                        POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT |
                        (i == index && command.buttons == 1 ? POINTER_FLAG_DOWN : POINTER_FLAG_UPDATE);
                    ++count;
                }
                if (!InjectTouchInput(count, packet)) {
                    release(); command_error = "touch_injection_failed"; return;
                }
                if (command.buttons == 3) touching[index] = false;
                return;
            }
            SetCursorPos(x, y);
            if (buttons != command.buttons) {
                INPUT input{}; input.type = INPUT_MOUSE;
                input.mi.dwFlags = command.buttons ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
                if (SendInput(1, &input, sizeof(input)) != 1) command_error = "input_failed";
                else buttons = command.buttons;
            }
        }
    }
};
}

extern "C" int fusion_window_live(HANDLE pipe) {
    bool apartment = false;
    int result = 0;
    try {
        init_apartment(apartment_type::multi_threaded); apartment = true;
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        Live live;
        live.touch_supported = InitializeTouchInjection(10, TOUCH_FEEDBACK_DEFAULT) != FALSE;
        HCRYPTPROV provider = 0;
        check_bool(CryptAcquireContextW(&provider, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT));
        BOOL random = CryptGenRandom(provider, sizeof(live.surface_key), live.surface_key);
        CryptReleaseContext(provider, 0); check_bool(random);
        for (BYTE value : live.surface_key) { char hex[3]; sprintf_s(hex, "%02x", value); live.key_hex += hex; }
        if (!ProcessIdToSessionId(GetCurrentProcessId(), &live.session) || !live.session) throw hresult_error(E_ACCESSDENIED);
        FILETIME created{}, exited{}, kernel{}, user{};
        check_bool(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user));
        swprintf_s(live.property, L"WinanVMFusion-%lu-%08lx%08lx", GetCurrentProcessId(), created.dwHighDateTime, created.dwLowDateTime);
        char epoch[64];
        sprintf_s(epoch, "%08lx%08lx-%lu", created.dwHighDateTime, created.dwLowDateTime, GetCurrentProcessId());
        check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, 7, live.device.put(), nullptr, live.context.put()));
        com_ptr<IInspectable> inspectable;
        check_hresult(CreateDirect3D11DeviceFromDXGIDevice(live.device.as<IDXGIDevice>().get(), inspectable.put()));
        live.graphics = inspectable.as<IDirect3DDevice>();
        unsigned cursor = 0;
        for (;;) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
            std::string catalog = live.catalog(), frame, error;
            if (!live.windows.empty()) {
                cursor %= static_cast<unsigned>(live.windows.size());
                auto it = live.windows.begin(); std::advance(it, cursor);
                try { frame = live.surface(*it->second); }
                catch (hresult_error const &failure) { error = std::to_string(static_cast<LONG>(failure.code())); }
                if (!frame.empty() || !error.empty()) {
                    it->second->stop_capture();
                    ++cursor;
                }
            }
            std::string report = "{\"protocolVersion\":2,\"type\":\"LIVE\",\"sessionEpoch\":\"" + std::string(epoch) +
                "\",\"transport\":\"gpu_surface\",\"touchSupported\":" + (live.touch_supported ? "true" : "false") +
                ",\"taskbarHidden\":false,\"candidateCount\":" +
                std::to_string(live.candidates) + ",\"limit\":16,\"windows\":" + catalog +
                ",\"captureError\":\"" + error + "\",\"commandError\":\"" + live.command_error + "\"";
            if (!frame.empty()) report += ",\"frame\":" + frame;
            report += "}";
            if (!send(pipe, report)) break;
            FUSION_COMMAND command{};
            if (!io(pipe, &command, sizeof(command), false) || command.action == 99) break;
            live.command(command);
            Sleep(33);
        }
    } catch (hresult_error const &error) { result = static_cast<int>(error.code()); }
      catch (...) { result = ERROR_UNHANDLED_EXCEPTION; }
    if (apartment) uninit_apartment();
    return result;
}
