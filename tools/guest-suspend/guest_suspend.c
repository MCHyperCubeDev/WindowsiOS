#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <Windows.h>
#include <cfgmgr32.h>
#include <cfg.h>
#include "../../devices/guest_suspend_protocol.h"

static WCHAR pending_path[MAX_PATH], device[MAX_DEVICE_ID_LEN];
static DWORD prepared_request;
static ULONGLONG prepared_at;

void *memset(void *target, int value, size_t size) {
    volatile unsigned char *bytes = target;
    while (size--) *bytes++ = (unsigned char)value;
    return target;
}

void *memcpy(void *target, const void *source, size_t size) {
    volatile unsigned char *output = target;
    const unsigned char *input = source;
    while (size--) *output++ = *input++;
    return target;
}

static CONFIGRET enable_gpu(void) {
    if (!device[0]) {
        HANDLE file = CreateFileW(pending_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (file == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_FILE_NOT_FOUND ? CR_SUCCESS : CR_FAILURE;
        DWORD bytes = 0;
        BOOL valid = ReadFile(file, device, sizeof device, &bytes, NULL) &&
            bytes >= sizeof(WCHAR) && bytes < sizeof device && !(bytes % sizeof(WCHAR));
        CloseHandle(file);
        if (!valid) { device[0] = 0; return CR_INVALID_DATA; }
        device[bytes / sizeof(WCHAR)] = 0;
    }
    if (CompareStringOrdinal(device, 22, L"PCI\\VEN_1AF4&DEV_1050&", 22, TRUE) != CSTR_EQUAL)
        return CR_INVALID_DEVICE_ID;
    DEVINST node;
    CONFIGRET result = CM_Locate_DevNodeW(&node, device, CM_LOCATE_DEVNODE_NORMAL);
    if (result == CR_SUCCESS) result = CM_Enable_DevNode(node, 0);
    if (result == CR_SUCCESS) {
        result = CR_FAILURE;
        for (unsigned attempt = 0; attempt < 150; attempt++) {
            ULONG status, problem;
            if (CM_Get_DevNode_Status(&status, &problem, node, 0) != CR_SUCCESS) break;
            if ((status & DN_STARTED) && !problem) { result = CR_SUCCESS; break; }
            if (problem && problem != CM_PROB_DISABLED) break;
            Sleep(100);
        }
    }
    if (result == CR_SUCCESS) {
        if (!DeleteFileW(pending_path) && GetLastError() != ERROR_FILE_NOT_FOUND) return CR_FAILURE;
        device[0] = 0;
        prepared_request = 0;
    }
    return result;
}

static CONFIGRET prepare_gpu(DWORD request) {
    if (prepared_request) return prepared_request == request ? CR_SUCCESS : CR_FAILURE;
    DWORD flags = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG count = 0;
    CONFIGRET result = CM_Get_Device_ID_List_SizeW(&count, L"PCI", flags);
    if (result != CR_SUCCESS || count > 65536) return CR_FAILURE;
    WCHAR *list = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)count * sizeof(WCHAR));
    if (!list) return CR_OUT_OF_MEMORY;
    result = CM_Get_Device_ID_ListW(L"PCI", list, count, flags);
    unsigned matches = 0;
    if (result == CR_SUCCESS)
        for (WCHAR *entry = list; *entry; entry += lstrlenW(entry) + 1) {
            if (lstrlenW(entry) < 22 ||
                CompareStringOrdinal(entry, 22, L"PCI\\VEN_1AF4&DEV_1050&", 22, TRUE) != CSTR_EQUAL) continue;
            if (lstrlenW(entry) >= MAX_DEVICE_ID_LEN) { result = CR_INVALID_DEVICE_ID; break; }
            lstrcpyW(device, entry);
            matches++;
        }
    HeapFree(GetProcessHeap(), 0, list);
    if (result != CR_SUCCESS || matches != 1) { device[0] = 0; return CR_NO_SUCH_DEVNODE; }
    DEVINST node;
    ULONG status, problem;
    result = CM_Locate_DevNodeW(&node, device, CM_LOCATE_DEVNODE_NORMAL);
    if (result != CR_SUCCESS || CM_Get_DevNode_Status(&status, &problem, node, 0) != CR_SUCCESS ||
        !(status & DN_STARTED)) { device[0] = 0; return CR_FAILURE; }
    HANDLE file = CreateFileW(pending_path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) { device[0] = 0; return CR_FAILURE; }
    DWORD expected = (lstrlenW(device) + 1) * sizeof(WCHAR), written = 0;
    BOOL recorded = WriteFile(file, device, expected, &written, NULL) &&
        written == expected && FlushFileBuffers(file);
    CloseHandle(file);
    if (!recorded) { DeleteFileW(pending_path); device[0] = 0; return CR_FAILURE; }
    result = CM_Disable_DevNode(node, CM_DISABLE_UI_NOT_OK);
    if (result == CR_SUCCESS) {
        result = CM_Get_DevNode_Status(&status, &problem, node, 0);
        if (result == CR_SUCCESS && problem != CM_PROB_DISABLED) result = CR_FAILURE;
    }
    if (result != CR_SUCCESS) { enable_gpu(); return result; }
    prepared_request = request;
    prepared_at = GetTickCount64();
    return CR_SUCCESS;
}

static BOOL write_message(HANDLE port, DWORD operation, DWORD request, DWORD error) {
    HvSuspendMessage message = {HV_SUSPEND_MAGIC, operation, request, error};
    OVERLAPPED io = {0};
    io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io.hEvent) return FALSE;
    DWORD sent = 0;
    BOOL ok = WriteFile(port, &message, sizeof message, &sent, &io);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(io.hEvent, 3000) == WAIT_OBJECT_0)
            ok = GetOverlappedResult(port, &io, &sent, FALSE);
        else {
            CancelIoEx(port, &io);
            GetOverlappedResult(port, &io, &sent, TRUE);
        }
    }
    CloseHandle(io.hEvent);
    return ok && sent == sizeof message;
}

static void connected(HANDLE port) {
    BYTE buffer[sizeof(HvSuspendMessage)];
    DWORD have = 0;
    OVERLAPPED io = {0};
    io.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!io.hEvent) return;
    while (write_message(port, HV_SUSPEND_HELLO, 0, 0)) {
        ResetEvent(io.hEvent);
        DWORD received = 0;
        BOOL ok = ReadFile(port, buffer + have, 1, &received, &io);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            DWORD wait;
            while ((wait = WaitForSingleObject(io.hEvent, 1000)) == WAIT_TIMEOUT) {
                if (prepared_request && GetTickCount64() - prepared_at >= 60000) enable_gpu();
                if (!write_message(port, HV_SUSPEND_HELLO, 0, 0)) break;
            }
            if (wait == WAIT_OBJECT_0) ok = GetOverlappedResult(port, &io, &received, FALSE);
            else {
                CancelIoEx(port, &io);
                GetOverlappedResult(port, &io, &received, TRUE);
            }
        }
        if (!ok || received != 1) break;
        if (++have < sizeof buffer) continue;
        HvSuspendMessage message;
        memcpy(&message, buffer, sizeof message);
        if (message.magic != HV_SUSPEND_MAGIC) {
            for (DWORD index = 1; index < have; index++) buffer[index - 1] = buffer[index];
            have--;
            continue;
        }
        have = 0;
        CONFIGRET result;
        if (message.operation == HV_SUSPEND_PREPARE && message.request && !message.error) {
            result = prepare_gpu(message.request);
            if (!write_message(port, result == CR_SUCCESS ? HV_SUSPEND_READY : HV_SUSPEND_ERROR,
                    message.request, result)) break;
        } else if (message.operation == HV_SUSPEND_CONTINUE && !message.request && !message.error) {
            result = enable_gpu();
            if (!write_message(port, result == CR_SUCCESS ? HV_SUSPEND_RUNNING : HV_SUSPEND_ERROR,
                    0, result)) break;
        }
    }
    CloseHandle(io.hEvent);
}

void WINAPI mainCRTStartup(void) {
    DWORD length = GetModuleFileNameW(NULL, pending_path, MAX_PATH);
    if (!length || length >= MAX_PATH - 20) ExitProcess(ERROR_BAD_PATHNAME);
    while (length && pending_path[length - 1] != L'\\') length--;
    pending_path[length] = 0;
    lstrcatW(pending_path, L"gpu-resume.pending");
    CONFIGRET result = enable_gpu();
    for (const WCHAR *argument = GetCommandLineW(); *argument; argument++)
        if (!lstrcmpW(argument, L"--recover")) ExitProcess(result);
    for (;;) {
        HANDLE port = CreateFileW(L"\\\\.\\Global\\AndroidTools", GENERIC_READ | GENERIC_WRITE,
            0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (port == INVALID_HANDLE_VALUE)
            port = CreateFileW(L"\\\\.\\AndroidTools", GENERIC_READ | GENERIC_WRITE,
                0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (port != INVALID_HANDLE_VALUE) {
            connected(port);
            CloseHandle(port);
            enable_gpu();
        }
        Sleep(2000);
    }
}
