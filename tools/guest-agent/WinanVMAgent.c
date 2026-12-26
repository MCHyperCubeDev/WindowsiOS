#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winsvc.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <wchar.h>
#include "window_session.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "userenv.lib")

#define SERVICE_NAME L"WinanVMAgent"
#define SERVICE_TITLE L"WinanVMAgent"
#define SERVICE_DESCRIPTION L"Runs commands queued by the WinanVM Android debug bridge."
#define LEGACY_SERVICE_NAME L"WindowsiOSDebugAgent"
#define LEGACY_DATA_DIRECTORY L"WindowsiOSDebugAgent"
#define LEGACY_BOOTSTRAP_FILE L"windowsios-agent.cmd"
#define SELF_UPDATE_TASK L"WinanVMAgentSelfUpdate"
#define LEGACY_UPDATE_TASK L"WindowsiOSDebugAgentSelfUpdate"
#define LEGACY_PROBE_TASK L"WindowsiOSInteractiveProbe"
#define AGENT_VERSION L"1.7.0"
#define UPDATE_MUTEX L"Global\\WinanVMAgentUpdate"
#define MAX_OUTPUT (1024 * 1024)
#define MAX_RESPONSE (2 * 1024 * 1024)
#define MAX_VALUE 4096
#define APPEND_LITERAL(buffer, literal) buffer_append((buffer), (literal), sizeof(literal) - 1)

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} BUFFER;

typedef struct {
    WCHAR base_url[1024];
    WCHAR token[128];
    WCHAR directory[MAX_PATH * 2];
    WCHAR work[MAX_PATH * 2];
    WCHAR config[MAX_PATH * 2];
    WCHAR log[MAX_PATH * 2];
} AGENT_CONFIG;

static SERVICE_STATUS_HANDLE service_status_handle;
static SERVICE_STATUS service_status;
static HANDLE stop_event;
static volatile LONG update_scheduled;
static AGENT_CONFIG agent_config;
static __declspec(thread) DWORD interactive_failure_stage;
static __declspec(thread) DWORD interactive_token_session_id;
static BOOL load_config(void);
static BOOL wait_for_service_state(SC_HANDLE service, DWORD desired, DWORD timeout_ms);
static DWORD WINAPI cleanup_thread(void *unused);

static void log_line(const WCHAR *format, ...)
{
    WCHAR message[2048];
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(message, _countof(message), _TRUNCATE, format, args);
    va_end(args);

    SYSTEMTIME now;
    GetLocalTime(&now);
    HANDLE file = CreateFileW(agent_config.log, FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    char utf8[6144];
    char line[6400];
    int length = WideCharToMultiByte(CP_UTF8, 0, message, -1, utf8, sizeof(utf8), NULL, NULL);
    if (length <= 0) {
        CloseHandle(file);
        return;
    }
    int line_length = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "%04u-%02u-%02u %02u:%02u:%02u %s\r\n",
        now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, utf8);
    if (line_length > 0) {
        DWORD written;
        WriteFile(file, line, (DWORD)line_length, &written, NULL);
    }
    CloseHandle(file);
}

static BOOL buffer_reserve(BUFFER *buffer, size_t additional)
{
    size_t required = buffer->length + additional + 1;
    if (required <= buffer->capacity) return TRUE;
    size_t capacity = buffer->capacity ? buffer->capacity : 4096;
    while (capacity < required) capacity *= 2;
    char *data = (char *)realloc(buffer->data, capacity);
    if (!data) return FALSE;
    buffer->data = data;
    buffer->capacity = capacity;
    return TRUE;
}

static BOOL buffer_append(BUFFER *buffer, const char *data, size_t length)
{
    if (!buffer_reserve(buffer, length)) return FALSE;
    memcpy(buffer->data + buffer->length, data, length);
    buffer->length += length;
    buffer->data[buffer->length] = 0;
    return TRUE;
}

static BOOL buffer_append_char(BUFFER *buffer, char value)
{
    return buffer_append(buffer, &value, 1);
}

static void buffer_free(BUFFER *buffer)
{
    free(buffer->data);
    memset(buffer, 0, sizeof(*buffer));
}

static void append_utf8_codepoint(BUFFER *buffer, unsigned int codepoint)
{
    char encoded[4];
    int length;
    if (codepoint <= 0x7F) {
        encoded[0] = (char)codepoint;
        length = 1;
    } else if (codepoint <= 0x7FF) {
        encoded[0] = (char)(0xC0 | (codepoint >> 6));
        encoded[1] = (char)(0x80 | (codepoint & 0x3F));
        length = 2;
    } else {
        encoded[0] = (char)(0xE0 | (codepoint >> 12));
        encoded[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        encoded[2] = (char)(0x80 | (codepoint & 0x3F));
        length = 3;
    }
    buffer_append(buffer, encoded, (size_t)length);
}

static int hex_value(char value)
{
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    if (value >= 'A' && value <= 'F') return value - 'A' + 10;
    return -1;
}

static BOOL json_string(const char *json, const char *key, char *output, size_t capacity)
{
    char pattern[128];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "\"%s\"", key);
    const char *position = strstr(json, pattern);
    if (!position) return FALSE;
    position += strlen(pattern);
    while (*position == ' ' || *position == '\t' || *position == '\r' || *position == '\n') position++;
    if (*position++ != ':') return FALSE;
    while (*position == ' ' || *position == '\t' || *position == '\r' || *position == '\n') position++;
    if (*position++ != '"') return FALSE;

    BUFFER decoded = {0};
    while (*position && *position != '"') {
        unsigned char value = (unsigned char)*position++;
        if (value == '\\') {
            char escaped = *position++;
            switch (escaped) {
                case '"': buffer_append_char(&decoded, '"'); break;
                case '\\': buffer_append_char(&decoded, '\\'); break;
                case '/': buffer_append_char(&decoded, '/'); break;
                case 'b': buffer_append_char(&decoded, '\b'); break;
                case 'f': buffer_append_char(&decoded, '\f'); break;
                case 'n': buffer_append_char(&decoded, '\n'); break;
                case 'r': buffer_append_char(&decoded, '\r'); break;
                case 't': buffer_append_char(&decoded, '\t'); break;
                case 'u': {
                    unsigned int codepoint = 0;
                    int valid = 1;
                    for (int index = 0; index < 4; index++) {
                        int digit = hex_value(position[index]);
                        if (digit < 0) {
                            valid = 0;
                            break;
                        }
                        codepoint = (codepoint << 4) | (unsigned int)digit;
                    }
                    if (!valid) {
                        buffer_free(&decoded);
                        return FALSE;
                    }
                    position += 4;
                    append_utf8_codepoint(&decoded, codepoint);
                    break;
                }
                default:
                    buffer_free(&decoded);
                    return FALSE;
            }
        } else {
            buffer_append_char(&decoded, (char)value);
        }
    }
    if (*position != '"') {
        buffer_free(&decoded);
        return FALSE;
    }
    if (decoded.length + 1 > capacity) {
        buffer_free(&decoded);
        return FALSE;
    }
    if (decoded.length) memcpy(output, decoded.data, decoded.length);
    output[decoded.length] = 0;
    buffer_free(&decoded);
    return TRUE;
}

static int json_integer(const char *json, const char *key, int fallback)
{
    char pattern[128];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "\"%s\"", key);
    const char *position = strstr(json, pattern);
    if (!position) return fallback;
    position += strlen(pattern);
    while (*position == ' ' || *position == '\t' || *position == '\r' || *position == '\n') position++;
    if (*position++ != ':') return fallback;
    while (*position == ' ' || *position == '\t' || *position == '\r' || *position == '\n') position++;
    return (int)strtol(position, NULL, 10);
}

static void json_escape(BUFFER *output, const char *input, size_t length)
{
    for (size_t index = 0; index < length; index++) {
        unsigned char value = (unsigned char)input[index];
        switch (value) {
            case '"': buffer_append(output, "\\\"", 2); break;
            case '\\': buffer_append(output, "\\\\", 2); break;
            case '\b': buffer_append(output, "\\b", 2); break;
            case '\f': buffer_append(output, "\\f", 2); break;
            case '\n': buffer_append(output, "\\n", 2); break;
            case '\r': buffer_append(output, "\\r", 2); break;
            case '\t': buffer_append(output, "\\t", 2); break;
            default:
                if (value < 0x20) {
                    char escaped[7];
                    _snprintf_s(escaped, sizeof(escaped), _TRUNCATE, "\\u%04x", value);
                    buffer_append(output, escaped, 6);
                } else {
                    buffer_append_char(output, (char)value);
                }
        }
    }
}

static BOOL read_output(const WCHAR *path, BUFFER *output)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return TRUE;
    LARGE_INTEGER size = {0};
    if (!GetFileSizeEx(file, &size)) {
        CloseHandle(file);
        return FALSE;
    }
    DWORD to_read = (DWORD)(size.QuadPart > MAX_OUTPUT ? MAX_OUTPUT : size.QuadPart);
    if (!buffer_reserve(output, to_read)) {
        CloseHandle(file);
        return FALSE;
    }
    DWORD read = 0;
    BOOL ok = ReadFile(file, output->data + output->length, to_read, &read, NULL);
    if (ok) {
        output->length += read;
        output->data[output->length] = 0;
        if (size.QuadPart > MAX_OUTPUT) {
            APPEND_LITERAL(output, "\r\n[Output truncated at 1 MiB]");
        }
    }
    CloseHandle(file);
    return ok;
}

static BOOL write_utf8_file(const WCHAR *path, const char *data, size_t length)
{
    HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD written = 0;
    BOOL ok = WriteFile(file, data, (DWORD)length, &written, NULL) && written == length;
    FlushFileBuffers(file);
    CloseHandle(file);
    return ok;
}

static BOOL write_powershell_script(const WCHAR *path, const char *command)
{
    static const unsigned char bom[] = {0xEF, 0xBB, 0xBF};
    static const char prelude[] =
        "[Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)\r\n"
        "$OutputEncoding = [Console]::OutputEncoding\r\n";
    HANDLE file = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD written;
    BOOL ok = WriteFile(file, bom, sizeof(bom), &written, NULL) &&
        WriteFile(file, prelude, sizeof(prelude) - 1, &written, NULL) &&
        WriteFile(file, command, (DWORD)strlen(command), &written, NULL);
    CloseHandle(file);
    return ok;
}

static BOOL enable_privilege(const WCHAR *name)
{
    HANDLE token = NULL;
    TOKEN_PRIVILEGES privileges = {0};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
        return FALSE;
    if (!LookupPrivilegeValueW(NULL, name, &privileges.Privileges[0].Luid)) {
        DWORD error = GetLastError();
        CloseHandle(token);
        SetLastError(error);
        return FALSE;
    }
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(ERROR_SUCCESS);
    BOOL adjusted = AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL);
    DWORD error = GetLastError();
    CloseHandle(token);
    if (!adjusted || error != ERROR_SUCCESS) {
        SetLastError(error);
        return FALSE;
    }
    return TRUE;
}

static BOOL enable_interactive_privileges(void)
{
    static const WCHAR *names[] = {
        L"SeTcbPrivilege",
        L"SeAssignPrimaryTokenPrivilege",
        L"SeIncreaseQuotaPrivilege",
    };
    for (size_t index = 0; index < _countof(names); index++) {
        if (!enable_privilege(names[index])) return FALSE;
    }
    return TRUE;
}

static BOOL create_interactive_process(WCHAR *command_line, DWORD creation_flags,
                                       STARTUPINFOW *startup, PROCESS_INFORMATION *process)
{
    interactive_failure_stage = 1;
    DWORD own_session = 0, active_session = WTSGetActiveConsoleSessionId();
    if (active_session != 0xFFFFFFFF && active_session != 0 &&
            ProcessIdToSessionId(GetCurrentProcessId(), &own_session) && own_session == active_session) {
        interactive_token_session_id = own_session;
        startup->lpDesktop = (LPWSTR)L"winsta0\\default";
        BOOL ok = CreateProcessW(NULL, command_line, NULL, NULL, FALSE, creation_flags,
            NULL, agent_config.work, startup, process);
        if (ok) interactive_failure_stage = 0;
        return ok;
    }
    if (!enable_interactive_privileges()) return FALSE;
    interactive_failure_stage = 2;
    DWORD session_id = WTSGetActiveConsoleSessionId();
    if (session_id == 0xFFFFFFFF) {
        SetLastError(ERROR_NO_SUCH_LOGON_SESSION);
        return FALSE;
    }

    HANDLE user_token = NULL;
    HANDLE primary_token = NULL;
    LPVOID environment = NULL;
    interactive_token_session_id = 0;
    interactive_failure_stage = 3;
    if (!WTSQueryUserToken(session_id, &user_token)) return FALSE;
    interactive_failure_stage = 4;
    if (!DuplicateTokenEx(user_token, TOKEN_ALL_ACCESS,
        NULL, SecurityImpersonation, TokenPrimary, &primary_token)) {
        DWORD error = GetLastError();
        CloseHandle(user_token);
        SetLastError(error);
        return FALSE;
    }
    CloseHandle(user_token);
    interactive_failure_stage = 5;
    DWORD token_session_size = sizeof(interactive_token_session_id);
    if (!GetTokenInformation(primary_token, TokenSessionId, &interactive_token_session_id,
            token_session_size, &token_session_size)) {
        DWORD error = GetLastError();
        CloseHandle(primary_token);
        SetLastError(error);
        return FALSE;
    }
    if (interactive_token_session_id != session_id &&
        !SetTokenInformation(primary_token, TokenSessionId, &session_id, sizeof(session_id))) {
        DWORD error = GetLastError();
        CloseHandle(primary_token);
        SetLastError(error);
        return FALSE;
    }
    interactive_token_session_id = session_id;
    interactive_failure_stage = 6;
    if (!CreateEnvironmentBlock(&environment, primary_token, FALSE)) {
        DWORD error = GetLastError();
        CloseHandle(primary_token);
        SetLastError(error);
        return FALSE;
    }

    startup->lpDesktop = (LPWSTR)L"winsta0\\default";
    interactive_failure_stage = 7;
    BOOL created = CreateProcessAsUserW(primary_token, NULL, command_line, NULL, NULL, FALSE,
        creation_flags | CREATE_UNICODE_ENVIRONMENT, environment, agent_config.work,
        startup, process);
    DWORD error = GetLastError();
    DestroyEnvironmentBlock(environment);
    CloseHandle(primary_token);
    if (created) interactive_failure_stage = 0;
    SetLastError(error);
    return created;
}

static BOOL execute_task(const char *id, const char *shell, const char *command,
                         int timeout_seconds, int *exit_code, BOOL *timed_out,
                         BUFFER *stdout_data, BUFFER *stderr_data)
{
    const char *bare = command;
    while (*bare == ' ' || *bare == '\t' || *bare == '\r' || *bare == '\n') bare++;
    size_t bare_length = strlen(bare);
    while (bare_length && (bare[bare_length - 1] == ' ' || bare[bare_length - 1] == '\t' ||
            bare[bare_length - 1] == '\r' || bare[bare_length - 1] == '\n')) bare_length--;
    BOOL winver = bare_length == 6 && _strnicmp(bare, "winver", 6) == 0 ||
        bare_length == 10 && _strnicmp(bare, "winver.exe", 10) == 0;
    if (_stricmp(shell, "launch") == 0 || winver) {
        int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, command, -1, NULL, 0);
        if (length <= 1 || length > 32767) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
        WCHAR *line = (WCHAR *)calloc((size_t)length, sizeof(WCHAR));
        if (!line) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, command, -1, line, length);
        STARTUPINFOW startup = {0}; startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESHOWWINDOW; startup.wShowWindow = SW_SHOWNORMAL;
        PROCESS_INFORMATION process = {0};
        BOOL ok = create_interactive_process(line, CREATE_NEW_PROCESS_GROUP, &startup, &process);
        DWORD error = ok ? ERROR_SUCCESS : GetLastError();
        free(line);
        if (ok) {
            char message[128];
            _snprintf_s(message, sizeof(message), _TRUNCATE,
                "Started desktop PID %lu in user session %lu.\r\n", process.dwProcessId, interactive_token_session_id);
            buffer_append(stdout_data, message, strlen(message));
            CloseHandle(process.hThread); CloseHandle(process.hProcess);
        }
        *exit_code = (int)error; *timed_out = FALSE; SetLastError(error);
        return ok;
    }
    BOOL interactive = _stricmp(shell, "interactive") == 0;
    WCHAR base[MAX_PATH * 2];
    _snwprintf_s(base, _countof(base), _TRUNCATE, L"%s\\%S", agent_config.work, id);
    WCHAR script[MAX_PATH * 2];
    WCHAR wrapper[MAX_PATH * 2];
    WCHAR full_command[MAX_PATH * 4];
    WCHAR output_path[MAX_PATH * 2];
    WCHAR error_path[MAX_PATH * 2];
    _snwprintf_s(script, _countof(script), _TRUNCATE, L"%s.%s", base,
        _stricmp(shell, "cmd") == 0 ? L"cmd" : L"ps1");
    _snwprintf_s(output_path, _countof(output_path), _TRUNCATE, L"%s.out", base);
    _snwprintf_s(error_path, _countof(error_path), _TRUNCATE, L"%s.err", base);

    if (_stricmp(shell, "cmd") == 0) {
        BUFFER script_data = {0};
        APPEND_LITERAL(&script_data, "@chcp 65001 >nul\r\n");
        buffer_append(&script_data, command, strlen(command));
        BOOL written = write_utf8_file(script, script_data.data, script_data.length);
        buffer_free(&script_data);
        if (!written) return FALSE;
        _snwprintf_s(full_command, _countof(full_command), _TRUNCATE,
            L"\"C:\\Windows\\System32\\cmd.exe\" /d /c \"\"%ls\"\"", script);
    } else {
        if (!write_powershell_script(script, command)) return FALSE;
        if (interactive) {
            _snwprintf_s(wrapper, _countof(wrapper), _TRUNCATE, L"%s.interactive.cmd", base);
            char wrapper_text[MAX_PATH * 8];
            _snprintf_s(wrapper_text, sizeof(wrapper_text), _TRUNCATE,
                "@echo off\r\n"
                "\"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe\" "
                "-NoProfile -ExecutionPolicy Bypass -File \"%ls\" "
                "> \"%ls\" 2> \"%ls\"\r\n"
                "exit /b %%errorlevel%%\r\n",
                script, output_path, error_path);
            if (!write_utf8_file(wrapper, wrapper_text, strlen(wrapper_text))) return FALSE;
            _snwprintf_s(full_command, _countof(full_command), _TRUNCATE,
                L"\"C:\\Windows\\System32\\cmd.exe\" /d /c \"\"%ls\"\"", wrapper);
        } else {
            _snwprintf_s(full_command, _countof(full_command), _TRUNCATE,
                L"\"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe\" "
                L"-NoProfile -ExecutionPolicy Bypass -File \"%ls\"", script);
        }
    }

    SECURITY_ATTRIBUTES attributes = {sizeof(attributes), NULL, TRUE};
    HANDLE output_file = INVALID_HANDLE_VALUE;
    HANDLE error_file = INVALID_HANDLE_VALUE;
    if (interactive) {
        DeleteFileW(output_path);
        DeleteFileW(error_path);
    } else {
        output_file = CreateFileW(output_path, GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, NULL);
        error_file = CreateFileW(error_path, GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, NULL);
        if (output_file == INVALID_HANDLE_VALUE || error_file == INVALID_HANDLE_VALUE) {
            if (output_file != INVALID_HANDLE_VALUE) CloseHandle(output_file);
            if (error_file != INVALID_HANDLE_VALUE) CloseHandle(error_file);
            return FALSE;
        }
        SetHandleInformation(output_file, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        SetHandleInformation(error_file, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    }

    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION process = {0};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    if (!interactive) {
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdInput = CreateFileW(L"NUL", GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL, NULL);
        startup.hStdOutput = output_file;
        startup.hStdError = error_file;
    }

    DWORD creation_flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP;
    BOOL created = interactive
        ? create_interactive_process(full_command, creation_flags, &startup, &process)
        : CreateProcessW(NULL, full_command, NULL, NULL, TRUE, creation_flags,
            NULL, agent_config.work, &startup, &process);
    if (!interactive) {
        CloseHandle(startup.hStdInput);
        CloseHandle(output_file);
        CloseHandle(error_file);
    }
    if (!created) {
        *exit_code = (int)GetLastError();
        return FALSE;
    }

    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    AssignProcessToJobObject(job, process.hProcess);
    ResumeThread(process.hThread);

    int timeout_ms = timeout_seconds < 1 ? 90000 : timeout_seconds * 1000;
    if (timeout_ms > 600000) timeout_ms = 600000;
    *timed_out = WaitForSingleObject(process.hProcess, (DWORD)timeout_ms) == WAIT_TIMEOUT;
    if (*timed_out) {
        TerminateJobObject(job, ERROR_TIMEOUT);
        WaitForSingleObject(process.hProcess, 5000);
    }
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    *exit_code = (int)code;
    if (interactive && !*timed_out) {
        /* A completed user script may have launched a GUI app that must outlive it. */
        limits.BasicLimitInformation.LimitFlags = 0;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }
    CloseHandle(job);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return read_output(output_path, stdout_data) && read_output(error_path, stderr_data);
}

static BOOL http_request(const WCHAR *base_url, const WCHAR *token, const WCHAR *method,
                         const WCHAR *path_suffix, const char *body, DWORD *status, BUFFER *response)
{
    WCHAR url[2048];
    _snwprintf_s(url, _countof(url), _TRUNCATE, L"%s%ls", base_url, path_suffix);
    URL_COMPONENTS parts = {0};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = (DWORD)-1;
    parts.dwUrlPathLength = (DWORD)-1;
    parts.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(url, 0, 0, &parts)) return FALSE;

    WCHAR host[256];
    WCHAR path[1024];
    if (parts.dwHostNameLength >= _countof(host) || parts.dwUrlPathLength >= _countof(path)) return FALSE;
    wcsncpy_s(host, _countof(host), parts.lpszHostName, parts.dwHostNameLength);
    wcsncpy_s(path, _countof(path), parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength) {
        wcsncat_s(path, _countof(path), parts.lpszExtraInfo, parts.dwExtraInfoLength);
    }

    HINTERNET session = WinHttpOpen(L"WinanVMAgent/1.0",
        WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_BYPASS, 0, 0);
    if (!session) return FALSE;
    if (wcscmp(path_suffix, L"/telemetry") == 0 || wcscmp(path_suffix, L"/heartbeat") == 0 || wcscmp(path_suffix, L"/clipboard") == 0 || wcscmp(path_suffix, L"/fusion/bootstrap") == 0)
        WinHttpSetTimeouts(session, 1000, 1500, 1500, 2000);
    else WinHttpSetTimeouts(session, 5000, 5000, 10000, 15000);
    HINTERNET connection = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = connection ? WinHttpOpenRequest(connection, method, path, NULL,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : NULL;
    BOOL ok = FALSE;
    if (request) {
        WCHAR auth[MAX_VALUE];
        WCHAR agent_header[] = L"X-WinanVM-Agent: 1\r\n";
        WCHAR version_header[] = L"X-WinanVM-Agent-Version: " AGENT_VERSION L"\r\n";
        _snwprintf_s(auth, _countof(auth), _TRUNCATE, L"Authorization: Bearer %ls\r\n", token);
        WinHttpAddRequestHeaders(request, auth, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
        WinHttpAddRequestHeaders(request, agent_header, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
        WinHttpAddRequestHeaders(request, version_header, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
        if (body) {
            WCHAR content_type[] = L"Content-Type: application/json; charset=utf-8\r\n";
            WinHttpAddRequestHeaders(request, content_type, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD);
        }
        DWORD body_length = body ? (DWORD)strlen(body) : 0;
        ok = WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            body ? (LPVOID)body : WINHTTP_NO_REQUEST_DATA, body_length, body_length, 0);
        ok = ok && WinHttpReceiveResponse(request, NULL);
        if (ok) {
            DWORD status_size = sizeof(*status);
            ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, status, &status_size, WINHTTP_NO_HEADER_INDEX);
        }
        while (ok) {
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available)) {
                ok = FALSE;
                break;
            }
            if (!available) break;
            if (response->length + available > MAX_RESPONSE) {
                ok = FALSE;
                break;
            }
            if (!buffer_reserve(response, available)) {
                ok = FALSE;
                break;
            }
            DWORD read = 0;
            if (!WinHttpReadData(request, response->data + response->length, available, &read)) {
                ok = FALSE;
                break;
            }
            response->length += read;
            response->data[response->length] = 0;
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connection) WinHttpCloseHandle(connection);
    WinHttpCloseHandle(session);
    return ok;
}

static BOOL validate_arm64_pe(const WCHAR *path)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    IMAGE_DOS_HEADER dos = {0};
    DWORD read = 0;
    BOOL valid = ReadFile(file, &dos, sizeof(dos), &read, NULL) &&
        read == sizeof(dos) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
        dos.e_lfanew > 0;
    IMAGE_NT_HEADERS64 nt = {0};
    if (valid) {
        LARGE_INTEGER offset;
        offset.QuadPart = dos.e_lfanew;
        valid = SetFilePointerEx(file, offset, NULL, FILE_BEGIN) &&
            ReadFile(file, &nt, sizeof(nt), &read, NULL) &&
            read == sizeof(nt) &&
            nt.Signature == IMAGE_NT_SIGNATURE &&
            nt.FileHeader.Machine == IMAGE_FILE_MACHINE_ARM64;
    }
    CloseHandle(file);
    if (!valid) SetLastError(ERROR_BAD_EXE_FORMAT);
    return valid;
}

static BOOL prepare_self_update(WCHAR *next_path, size_t capacity)
{
    WCHAR suffix[256];
    _snwprintf_s(suffix, _countof(suffix), _TRUNCATE, L"/agent/%ls", agent_config.token);
    _snwprintf_s(next_path, capacity, _TRUNCATE, L"%s\\WinanVMAgent.next.exe",
        agent_config.directory);
    DeleteFileW(next_path);

    BUFFER download = {0};
    DWORD status = 0;
    BOOL downloaded = http_request(agent_config.base_url, agent_config.token, L"GET",
        suffix, NULL, &status, &download) && status == 200 && download.length > 0;
    if (downloaded) {
        downloaded = write_utf8_file(next_path, download.data, download.length) &&
            validate_arm64_pe(next_path);
    }
    buffer_free(&download);
    if (!downloaded) {
        DeleteFileW(next_path);
        return FALSE;
    }
    return TRUE;
}

static BOOL launch_self_update(const WCHAR *next_path)
{
    WCHAR current_path[MAX_PATH * 2];
    DWORD length = GetModuleFileNameW(NULL, current_path, _countof(current_path));
    if (!length || length >= _countof(current_path)) return FALSE;
    WCHAR helper_path[MAX_PATH * 2];
    _snwprintf_s(helper_path, _countof(helper_path), _TRUNCATE,
        L"%s\\WinanVMAgent.update.exe", agent_config.directory);
    if (!CopyFileW(current_path, helper_path, TRUE)) return FALSE;

    WCHAR command[MAX_PATH * 8];
    _snwprintf_s(command, _countof(command), _TRUNCATE,
        L"\"%ls\" --apply-update \"%ls\" \"%ls\"",
        helper_path, current_path, next_path);
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION process = {0};
    startup.cb = sizeof(startup);
    BOOL created = CreateProcessW(NULL, command, NULL, NULL, FALSE,
        DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, NULL, agent_config.directory,
        &startup, &process);
    if (created) {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    return created;
}

static BOOL process_one_task(void)
{
    BUFFER response = {0};
    DWORD status = 0;
    if (!http_request(agent_config.base_url, agent_config.token, L"GET", L"/next", NULL,
                      &status, &response) || status != 200) {
        buffer_free(&response);
        return FALSE;
    }

    char id[33] = {0};
    char shell[32] = {0};
    char *command = (char *)calloc(1, MAX_OUTPUT);
    if (!command) {
        buffer_free(&response);
        return FALSE;
    }
    BOOL has_task = json_string(response.data, "id", id, sizeof(id)) &&
        json_string(response.data, "shell", shell, sizeof(shell)) &&
        json_string(response.data, "command", command, MAX_OUTPUT);
    if (!has_task) {
        free(command);
        buffer_free(&response);
        return FALSE;
    }
    int timeout = json_integer(response.data, "timeout_seconds", 90);
    log_line(L"task %S shell=%S timeout=%d", id, shell, timeout);

    int exit_code = 1;
    BOOL timed_out = FALSE;
    BUFFER stdout_data = {0};
    BUFFER stderr_data = {0};
    BOOL self_update = _stricmp(shell, "update") == 0;
    if (self_update) {
        InterlockedExchange(&update_scheduled, 1);
        HANDLE update_lock = CreateMutexW(NULL, FALSE, UPDATE_MUTEX);
        DWORD locked = update_lock ? WaitForSingleObject(update_lock, 30000) : WAIT_FAILED;
        if (locked != WAIT_OBJECT_0 && locked != WAIT_ABANDONED) {
            InterlockedExchange(&update_scheduled, 0);
            if (update_lock) CloseHandle(update_lock);
            free(command); buffer_free(&response);
            return FALSE;
        }
        WCHAR next_path[MAX_PATH * 2];
        BOOL prepared = prepare_self_update(next_path, _countof(next_path));
        DWORD prepare_error = prepared ? ERROR_SUCCESS : GetLastError();
        BOOL scheduled = prepared && launch_self_update(next_path);
        DWORD launch_error = scheduled ? ERROR_SUCCESS : GetLastError();
        exit_code = scheduled ? 0 : (int)(prepared ? launch_error : prepare_error);
        if (scheduled) {
            char message[256];
            _snprintf_s(message, sizeof(message), _TRUNCATE,
                "Self-update scheduled; service will restart automatically.");
            buffer_append(&stdout_data, message, strlen(message));
        } else {
            char message[256];
            _snprintf_s(message, sizeof(message), _TRUNCATE,
                "Self-update failed with Windows error %d.", exit_code);
            buffer_append(&stderr_data, message, strlen(message));
        }
        if (!scheduled) InterlockedExchange(&update_scheduled, 0);
        ReleaseMutex(update_lock); CloseHandle(update_lock);
    } else {
        BOOL executed = execute_task(id, shell, command, timeout, &exit_code, &timed_out,
            &stdout_data, &stderr_data);
        if (!executed) {
            exit_code = (int)GetLastError();
            if (_stricmp(shell, "interactive") == 0 || _stricmp(shell, "launch") == 0) {
                char message[256];
                _snprintf_s(message, sizeof(message), _TRUNCATE,
                    "Interactive process creation failed at stage %lu with Windows error %d; token session %lu.\r\n",
                    interactive_failure_stage, exit_code, interactive_token_session_id);
                buffer_append(&stderr_data, message, strlen(message));
            }
            APPEND_LITERAL(&stderr_data, "Failed to execute the task.");
        }
    }

    BUFFER result = {0};
    APPEND_LITERAL(&result, "{\"id\":\"");
    buffer_append(&result, id, strlen(id));
    char number[64];
    _snprintf_s(number, sizeof(number), _TRUNCATE, "\",\"exit_code\":%d,\"stdout\":\"", exit_code);
    buffer_append(&result, number, strlen(number));
    json_escape(&result, stdout_data.data ? stdout_data.data : "", stdout_data.length);
    APPEND_LITERAL(&result, "\",\"stderr\":\"");
    json_escape(&result, stderr_data.data ? stderr_data.data : "", stderr_data.length);
    APPEND_LITERAL(&result, "\",\"timed_out\":");
    buffer_append(&result, timed_out ? "true" : "false", timed_out ? 4 : 5);
    APPEND_LITERAL(&result, "}");

    BUFFER post_response = {0};
    DWORD post_status = 0;
    BOOL posted = http_request(agent_config.base_url, agent_config.token, L"POST", L"/result",
        result.data, &post_status, &post_response) && post_status == 200;
    log_line(L"task %S exit=%d timeout=%d posted=%d", id, exit_code, timed_out, posted);

    buffer_free(&post_response);
    buffer_free(&result);
    buffer_free(&stdout_data);
    buffer_free(&stderr_data);
    free(command);
    buffer_free(&response);
    return posted;
}

enum { TELEMETRY_PROCESSES = 1024, TELEMETRY_TOP = 16 };
typedef struct {
    DWORD pid, parent, threads;
    WCHAR name[MAX_PATH];
    ULONGLONG created, cpu, sampled_at, read_bytes, write_bytes, read_delta, write_delta;
    SIZE_T working_set, private_bytes;
    DWORD cpu_one_core_x100;
    USHORT machine;
    BOOL times_valid, cpu_valid, memory_valid, io_valid;
} PROCESS_SAMPLE;
static PROCESS_SAMPLE *previous_processes;
static unsigned previous_process_count;

static ULONGLONG filetime_value(FILETIME value)
{
    return (ULONGLONG)value.dwHighDateTime << 32 | value.dwLowDateTime;
}

static int compare_process_samples(const void *left, const void *right)
{
    const PROCESS_SAMPLE *a = (const PROCESS_SAMPLE *)left, *b = (const PROCESS_SAMPLE *)right;
    if (a->cpu_one_core_x100 != b->cpu_one_core_x100) return a->cpu_one_core_x100 < b->cpu_one_core_x100 ? 1 : -1;
    if (a->private_bytes != b->private_bytes) return a->private_bytes < b->private_bytes ? 1 : -1;
    return a->pid < b->pid ? -1 : a->pid != b->pid;
}

static void select_process(unsigned *selected, unsigned *count, unsigned index)
{
    for (unsigned i = 0; i < *count; i++) if (selected[i] == index) return;
    if (*count < TELEMETRY_TOP) selected[(*count)++] = index;
}

static BOOL collect_process_telemetry(BUFFER *body, ULONGLONG *duration)
{
    ULONGLONG started = GetTickCount64();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return FALSE;
    PROCESS_SAMPLE *rows = (PROCESS_SAMPLE *)calloc(TELEMETRY_PROCESSES, sizeof(*rows));
    if (!rows) { CloseHandle(snapshot); return FALSE; }
    unsigned count = 0, denied = 0;
    PROCESSENTRY32W entry = {0};
    entry.dwSize = sizeof(entry);
    BOOL more = Process32FirstW(snapshot, &entry);
    while (more && count < TELEMETRY_PROCESSES) {
        if (stop_event && WaitForSingleObject(stop_event, 0) != WAIT_TIMEOUT) break;
        PROCESS_SAMPLE *p = &rows[count++];
        p->pid = entry.th32ProcessID; p->parent = entry.th32ParentProcessID; p->threads = entry.cntThreads;
        wcsncpy_s(p->name, _countof(p->name), entry.szExeFile, _TRUNCATE);
        HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, p->pid);
        if (!process) process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p->pid);
        if (process) {
            FILETIME created, exited, kernel, user;
            p->times_valid = GetProcessTimes(process, &created, &exited, &kernel, &user);
            p->sampled_at = GetTickCount64();
            if (p->times_valid) { p->created = filetime_value(created); p->cpu = filetime_value(kernel) + filetime_value(user); }
            PROCESS_MEMORY_COUNTERS_EX memory = {0};
            memory.cb = sizeof(memory);
            p->memory_valid = GetProcessMemoryInfo(process, (PROCESS_MEMORY_COUNTERS *)&memory, sizeof(memory));
            if (p->memory_valid) { p->working_set = memory.WorkingSetSize; p->private_bytes = memory.PrivateUsage; }
            IO_COUNTERS io = {0};
            p->io_valid = GetProcessIoCounters(process, &io);
            if (p->io_valid) { p->read_bytes = io.ReadTransferCount; p->write_bytes = io.WriteTransferCount; }
            USHORT native = 0;
            if (IsWow64Process2(process, &p->machine, &native) && !p->machine) p->machine = native;
            CloseHandle(process);
            for (unsigned i = 0; i < previous_process_count; i++) {
                PROCESS_SAMPLE *old = &previous_processes[i];
                if (old->pid != p->pid || old->created != p->created || !old->times_valid || !p->times_valid) continue;
                ULONGLONG window = p->sampled_at - old->sampled_at;
                if (window && p->cpu >= old->cpu) {
                    ULONGLONG rate = (p->cpu - old->cpu) / window;
                    p->cpu_one_core_x100 = (DWORD)(rate > MAXDWORD ? MAXDWORD : rate);
                    p->cpu_valid = TRUE;
                }
                if (p->io_valid && old->io_valid) {
                    if (p->read_bytes >= old->read_bytes) p->read_delta = p->read_bytes - old->read_bytes;
                    if (p->write_bytes >= old->write_bytes) p->write_delta = p->write_bytes - old->write_bytes;
                }
                break;
            }
        } else denied++;
        more = Process32NextW(snapshot, &entry);
    }
    CloseHandle(snapshot);
    qsort(rows, count, sizeof(*rows), compare_process_samples);
    unsigned selected[TELEMETRY_TOP], picked = 0;
    for (unsigned i = 0; i < count && i < 8; i++) select_process(selected, &picked, i);
    unsigned memory_best = 0, io_best = 0;
    for (unsigned i = 0; i < count; i++) {
        if (rows[i].private_bytes > rows[memory_best].private_bytes) memory_best = i;
        if (rows[i].read_delta + rows[i].write_delta > rows[io_best].read_delta + rows[io_best].write_delta) io_best = i;
    }
    if (count) { select_process(selected, &picked, memory_best); select_process(selected, &picked, io_best); }
    for (unsigned i = 0; i < count; i++) {
        WCHAR lower[MAX_PATH];
        wcscpy_s(lower, _countof(lower), rows[i].name);
        _wcslwr_s(lower, _countof(lower));
        if (wcsstr(lower, L"cpuz") || wcsstr(lower, L"cpu-z") || rows[i].pid == GetCurrentProcessId())
            select_process(selected, &picked, i);
    }
    MEMORYSTATUSEX memory = {0}; memory.dwLength = sizeof(memory);
    BOOL memory_ok = GlobalMemoryStatusEx(&memory);
    SYSTEM_INFO system; GetNativeSystemInfo(&system);
    unsigned processors = system.dwNumberOfProcessors ? system.dwNumberOfProcessors : 1;
    char header[512];
    *duration = GetTickCount64() - started;
    _snprintf_s(header, sizeof(header), _TRUNCATE,
        "{\"schema\":1,\"agent_version\":\"1.4.0\",\"guest_uptime_ms\":%llu,\"collect_ms\":%llu,"
        "\"process_count\":%u,\"denied\":%u,\"truncated\":%s,\"processors\":%u,\"available_bytes\":%llu,\"processes\":[",
        GetTickCount64(), *duration, count, denied, more ? "true" : "false", processors,
        memory_ok ? memory.ullAvailPhys : 0ull);
    buffer_append(body, header, strlen(header));
    for (unsigned k = 0; k < picked; k++) {
        PROCESS_SAMPLE *p = &rows[selected[k]];
        if (k) buffer_append_char(body, ',');
        char name[MAX_PATH * 4];
        int length = WideCharToMultiByte(CP_UTF8, 0, p->name, -1, name, sizeof(name), NULL, NULL);
        if (length <= 0) { name[0] = 0; length = 1; }
        _snprintf_s(header, sizeof(header), _TRUNCATE, "{\"pid\":%lu,\"parent\":%lu,\"threads\":%lu,\"name\":", p->pid, p->parent, p->threads);
        buffer_append(body, header, strlen(header));
        buffer_append_char(body, '"');
        json_escape(body, name, (size_t)length - 1);
        buffer_append_char(body, '"');
        const char *arch = p->machine == IMAGE_FILE_MACHINE_ARM64 ? "arm64" :
            p->machine == IMAGE_FILE_MACHINE_AMD64 ? "x64" : p->machine == IMAGE_FILE_MACHINE_I386 ? "x86" :
            p->machine == 0xa641 ? "arm64ec" : "unknown";
        char fields[1024];
        _snprintf_s(fields, sizeof(fields), _TRUNCATE,
            ",\"arch\":\"%s\",\"cpu_valid\":%s,\"memory_valid\":%s,\"io_valid\":%s,"
            "\"cpu_one_core_x100\":%lu,\"cpu_total_x100\":%lu,\"cpu_ms\":%llu,\"working_set_bytes\":%llu,"
            "\"private_bytes\":%llu,\"read_bytes\":%llu,\"write_bytes\":%llu,\"read_delta_bytes\":%llu,\"write_delta_bytes\":%llu}",
            arch, p->cpu_valid ? "true" : "false", p->memory_valid ? "true" : "false", p->io_valid ? "true" : "false",
            p->cpu_one_core_x100, p->cpu_one_core_x100 / processors, p->cpu / 10000,
            (ULONGLONG)p->working_set, (ULONGLONG)p->private_bytes, p->read_bytes, p->write_bytes, p->read_delta, p->write_delta);
        buffer_append(body, fields, strlen(fields));
    }
    APPEND_LITERAL(body, "]}");
    free(previous_processes);
    previous_processes = rows;
    previous_process_count = count;
    return body->data != NULL;
}

#include "clipboard.h"
#include "fusion_service.h"

static DWORD WINAPI telemetry_thread(void *unused)
{
    (void)unused;
    ULONGLONG next_sample = 0;
    while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        BUFFER body = {0}, reply = {0};
        ULONGLONG duration = 0;
        if (GetTickCount64() >= next_sample && collect_process_telemetry(&body, &duration) &&
                WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
            DWORD status = 0;
            http_request(agent_config.base_url, agent_config.token, L"POST", L"/telemetry", body.data, &status, &reply);
            ULONGLONG delay = duration > 1000 ? duration * 10 : 10000;
            if (delay > 60000) delay = 60000;
            next_sample = GetTickCount64() + delay;
        }
        buffer_free(&body); buffer_free(&reply);
        DWORD status = 0;
        http_request(agent_config.base_url, agent_config.token, L"POST", L"/heartbeat",
            "{}", &status, &reply);
        buffer_free(&reply);
        WaitForSingleObject(stop_event, 3000);
    }
    return 0;
}

static DWORD WINAPI worker_thread(void *unused)
{
    (void)unused;
    HANDLE telemetry = CreateThread(NULL, 0, telemetry_thread, NULL, 0, NULL);
    HANDLE clipboard = CreateThread(NULL, 0, clipboard_supervisor, NULL, 0, NULL);
    HANDLE fusion = CreateThread(NULL, 0, fusion_supervisor, NULL, 0, NULL);
    HANDLE fusion_live = CreateThread(NULL, 0, fusion_live_supervisor, NULL, 0, NULL);
    while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        BOOL task = process_one_task();
        WaitForSingleObject(stop_event, task ? 100 : 3000);
    }
    if (telemetry) { WaitForSingleObject(telemetry, INFINITE); CloseHandle(telemetry); }
    if (clipboard) { WaitForSingleObject(clipboard, INFINITE); CloseHandle(clipboard); }
    if (fusion) { WaitForSingleObject(fusion, INFINITE); CloseHandle(fusion); }
    if (fusion_live) { WaitForSingleObject(fusion_live, INFINITE); CloseHandle(fusion_live); }
    return 0;
}

static DWORD WINAPI service_control(DWORD control, DWORD event_type,
                                    void *event_data, void *context)
{
    (void)event_type;
    (void)event_data;
    (void)context;
    if (control == SERVICE_CONTROL_STOP || control == SERVICE_CONTROL_SHUTDOWN) {
        service_status.dwCurrentState = SERVICE_STOP_PENDING;
        SetServiceStatus(service_status_handle, &service_status);
        SetEvent(stop_event);
    }
    return NO_ERROR;
}

static void WINAPI service_main(DWORD argc, WCHAR **argv)
{
    (void)argc;
    (void)argv;
    service_status_handle = RegisterServiceCtrlHandlerExW(SERVICE_NAME, service_control, NULL);
    if (!service_status_handle) return;
    service_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    service_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    service_status.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(service_status_handle, &service_status);

    stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!load_config() || !stop_event) {
        service_status.dwCurrentState = SERVICE_STOPPED;
        service_status.dwWin32ExitCode = ERROR_INVALID_PARAMETER;
        SetServiceStatus(service_status_handle, &service_status);
        return;
    }
    HANDLE worker = CreateThread(NULL, 0, worker_thread, NULL, 0, NULL);
    if (!worker) {
        service_status.dwCurrentState = SERVICE_STOPPED;
        service_status.dwWin32ExitCode = GetLastError();
        SetServiceStatus(service_status_handle, &service_status);
        return;
    }
    service_status.dwCurrentState = SERVICE_RUNNING;
    service_status.dwWin32ExitCode = NO_ERROR;
    SetServiceStatus(service_status_handle, &service_status);
    log_line(L"service started");
    HANDLE cleanup = CreateThread(NULL, 0, cleanup_thread, NULL, 0, NULL);
    if (cleanup) CloseHandle(cleanup);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker);
    service_status.dwCurrentState = SERVICE_STOPPED;
    SetServiceStatus(service_status_handle, &service_status);
    log_line(L"service stopped");
}

static BOOL module_paths(void)
{
    WCHAR executable[MAX_PATH * 2];
    DWORD length = GetModuleFileNameW(NULL, executable, _countof(executable));
    if (!length || length >= _countof(executable)) return FALSE;
    WCHAR *slash = wcsrchr(executable, L'\\');
    if (!slash) return FALSE;
    *slash = 0;
    _snwprintf_s(agent_config.directory, _countof(agent_config.directory), _TRUNCATE, L"%s", executable);
    _snwprintf_s(agent_config.config, _countof(agent_config.config), _TRUNCATE,
        L"%s\\agent.ini", executable);
    _snwprintf_s(agent_config.log, _countof(agent_config.log), _TRUNCATE,
        L"%s\\agent.log", executable);
    _snwprintf_s(agent_config.work, _countof(agent_config.work), _TRUNCATE,
        L"%s\\Work", executable);
    CreateDirectoryW(agent_config.work, NULL);
    return TRUE;
}

static void cleanup_update_artifacts(void)
{
    HANDLE update_lock = CreateMutexW(NULL, FALSE, UPDATE_MUTEX);
    DWORD locked = update_lock ? WaitForSingleObject(update_lock, 0) : WAIT_FAILED;
    if (locked != WAIT_OBJECT_0 && locked != WAIT_ABANDONED) {
        if (update_lock) CloseHandle(update_lock);
        return;
    }
    if (InterlockedCompareExchange(&update_scheduled, 0, 0)) {
        ReleaseMutex(update_lock); CloseHandle(update_lock);
        return;
    }
    static const WCHAR *names[] = {
        L"WinanVMAgent.previous.exe",
        L"WinanVMAgent.next.exe",
        L"WinanVMAgent.update.exe",
    };
    for (int attempt = 0; attempt < 30; attempt++) {
        BOOL pending = FALSE;
        for (size_t index = 0; index < _countof(names); index++) {
            WCHAR path[MAX_PATH * 2];
            _snwprintf_s(path, _countof(path), _TRUNCATE, L"%s\\%ls",
                agent_config.directory, names[index]);
            if (DeleteFileW(path) || GetLastError() == ERROR_FILE_NOT_FOUND) continue;
            pending = TRUE;
        }
        if (!pending) { ReleaseMutex(update_lock); CloseHandle(update_lock); return; }
        Sleep(1000);
    }
    for (size_t index = 0; index < _countof(names); index++) {
        WCHAR path[MAX_PATH * 2];
        _snwprintf_s(path, _countof(path), _TRUNCATE, L"%s\\%ls",
            agent_config.directory, names[index]);
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
            log_line(L"Could not remove update artifact %ls: %lu", path, GetLastError());
        }
    }
    ReleaseMutex(update_lock); CloseHandle(update_lock);
}

static BOOL delete_tree(const WCHAR *path)
{
    DWORD attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND ||
            GetLastError() == ERROR_PATH_NOT_FOUND;
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        SetFileAttributesW(path, attributes & ~FILE_ATTRIBUTE_READONLY);
        return DeleteFileW(path) || RemoveDirectoryW(path) ||
            GetLastError() == ERROR_FILE_NOT_FOUND ||
            GetLastError() == ERROR_PATH_NOT_FOUND;
    }

    WCHAR pattern[MAX_PATH * 2];
    _snwprintf_s(pattern, _countof(pattern), _TRUNCATE, L"%s\\*", path);
    WIN32_FIND_DATAW entry;
    HANDLE find = FindFirstFileW(pattern, &entry);
    if (find != INVALID_HANDLE_VALUE) {
        BOOL ok = TRUE;
        do {
            if (wcscmp(entry.cFileName, L".") == 0 ||
                wcscmp(entry.cFileName, L"..") == 0)
                continue;
            WCHAR child[MAX_PATH * 2];
            _snwprintf_s(child, _countof(child), _TRUNCATE, L"%s\\%ls",
                path, entry.cFileName);
            if (!delete_tree(child)) {
                ok = FALSE;
                break;
            }
        } while (FindNextFileW(find, &entry));
        FindClose(find);
        if (!ok) return FALSE;
    } else if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        return FALSE;
    }
    return RemoveDirectoryW(path) ||
        GetLastError() == ERROR_FILE_NOT_FOUND ||
        GetLastError() == ERROR_PATH_NOT_FOUND;
}

static void delete_tree_with_retry(const WCHAR *path)
{
    for (int attempt = 0; attempt < 60; attempt++) {
        if (delete_tree(path)) return;
        Sleep(500);
    }
    log_line(L"Could not remove legacy path %ls: %lu", path, GetLastError());
}

static void remove_legacy_service(void)
{
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) {
        log_line(L"Could not open SCM for legacy cleanup: %lu", GetLastError());
        return;
    }
    SC_HANDLE service = OpenServiceW(manager, LEGACY_SERVICE_NAME,
        SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!service) {
        DWORD error = GetLastError();
        if (error != ERROR_SERVICE_DOES_NOT_EXIST)
            log_line(L"Could not open legacy service: %lu", error);
        CloseServiceHandle(manager);
        return;
    }

    SERVICE_STATUS status = {0};
    if (QueryServiceStatus(service, &status) &&
        status.dwCurrentState != SERVICE_STOPPED) {
        if (!ControlService(service, SERVICE_CONTROL_STOP, &status))
            log_line(L"Could not stop legacy service: %lu", GetLastError());
        else if (!wait_for_service_state(service, SERVICE_STOPPED, 30000))
            log_line(L"Legacy service did not stop in time: %lu", GetLastError());
    }
    if (DeleteService(service)) {
        log_line(L"Removed legacy service %ls", LEGACY_SERVICE_NAME);
    } else {
        DWORD error = GetLastError();
        if (error != ERROR_SERVICE_MARKED_FOR_DELETE)
            log_line(L"Could not remove legacy service: %lu", error);
    }
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
}

static void delete_scheduled_task(const WCHAR *name)
{
    WCHAR system_directory[MAX_PATH];
    if (!GetSystemDirectoryW(system_directory, _countof(system_directory))) return;
    WCHAR command[MAX_PATH * 4];
    _snwprintf_s(command, _countof(command), _TRUNCATE,
        L"\"%s\\schtasks.exe\" /Delete /TN \"%ls\" /F", system_directory, name);
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION process = {0};
    startup.cb = sizeof(startup);
    if (!CreateProcessW(NULL, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                        NULL, NULL, &startup, &process)) {
        log_line(L"Could not launch task cleanup for %ls: %lu", name, GetLastError());
        return;
    }
    WaitForSingleObject(process.hProcess, 15000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

static void cleanup_legacy_installation(void)
{
    remove_legacy_service();
    delete_scheduled_task(SELF_UPDATE_TASK);
    delete_scheduled_task(LEGACY_UPDATE_TASK);
    delete_scheduled_task(LEGACY_PROBE_TASK);

    WCHAR program_data[MAX_PATH * 2];
    DWORD length = GetEnvironmentVariableW(L"ProgramData", program_data, _countof(program_data));
    if (length && length < _countof(program_data)) {
        WCHAR legacy_directory[MAX_PATH * 2];
        _snwprintf_s(legacy_directory, _countof(legacy_directory), _TRUNCATE,
            L"%s\\%ls", program_data, LEGACY_DATA_DIRECTORY);
        delete_tree_with_retry(legacy_directory);
    }

    WCHAR system_drive[MAX_PATH];
    if (GetEnvironmentVariableW(L"SystemDrive", system_drive, _countof(system_drive))) {
        WCHAR bootstrap[MAX_PATH * 2];
        _snwprintf_s(bootstrap, _countof(bootstrap), _TRUNCATE, L"%s\\%ls",
            system_drive, LEGACY_BOOTSTRAP_FILE);
        delete_tree(bootstrap);
    }
    log_line(L"Legacy installation cleanup completed");
}

static DWORD WINAPI cleanup_thread(void *unused)
{
    (void)unused;
    Sleep(5000);
    cleanup_update_artifacts();
    cleanup_legacy_installation();
    return 0;
}

static BOOL load_config(void)
{
    if (!module_paths()) return FALSE;
    GetPrivateProfileStringW(L"agent", L"url", L"", agent_config.base_url,
        _countof(agent_config.base_url), agent_config.config);
    GetPrivateProfileStringW(L"agent", L"token", L"", agent_config.token,
        _countof(agent_config.token), agent_config.config);
    while (wcslen(agent_config.base_url) &&
           agent_config.base_url[wcslen(agent_config.base_url) - 1] == L'/')
        agent_config.base_url[wcslen(agent_config.base_url) - 1] = 0;
    return wcsncmp(agent_config.base_url, L"http://", 7) == 0 &&
        wcslen(agent_config.token) == 48;
}

static BOOL write_config(const WCHAR *directory, const WCHAR *url, const WCHAR *token)
{
    WCHAR config[MAX_PATH * 2];
    _snwprintf_s(config, _countof(config), _TRUNCATE, L"%s\\agent.ini", directory);
    WCHAR text[2048];
    _snwprintf_s(text, _countof(text), _TRUNCATE, L"[agent]\r\nurl=%ls\r\ntoken=%ls\r\n",
        url, token);
    HANDLE file = CreateFileW(config, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    WORD bom = 0xFEFF;
    DWORD written;
    BOOL ok = WriteFile(file, &bom, sizeof(bom), &written, NULL) &&
        WriteFile(file, text, (DWORD)(wcslen(text) * sizeof(WCHAR)), &written, NULL);
    CloseHandle(file);
    return ok;
}

static int install_service(const WCHAR *url, const WCHAR *token)
{
    WCHAR program_data[MAX_PATH * 2];
    DWORD length = GetEnvironmentVariableW(L"ProgramData", program_data, _countof(program_data));
    if (!length || length >= _countof(program_data)) return 1;
    WCHAR directory[MAX_PATH * 2];
    _snwprintf_s(directory, _countof(directory), _TRUNCATE,
        L"%s\\WinanVMAgent", program_data);
    if (!CreateDirectoryW(directory, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return 2;
    WCHAR source[MAX_PATH * 2];
    WCHAR destination[MAX_PATH * 2];
    if (!GetModuleFileNameW(NULL, source, _countof(source))) return 3;
    _snwprintf_s(destination, _countof(destination), _TRUNCATE,
        L"%s\\WinanVMAgent.exe", directory);
    if (_wcsicmp(source, destination) != 0 && !CopyFileW(source, destination, FALSE)) return 4;
    if (!write_config(directory, url, token)) return 5;

    WCHAR command[MAX_PATH * 3];
    _snwprintf_s(command, _countof(command), _TRUNCATE,
        L"\"%s\" --service", destination);
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (!manager) return 6;
    SC_HANDLE service = CreateServiceW(manager, SERVICE_NAME, SERVICE_TITLE,
        SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
        SERVICE_ERROR_NORMAL, command, NULL, NULL, NULL, L"LocalSystem", NULL);
    if (!service && GetLastError() == ERROR_SERVICE_EXISTS) {
        service = OpenServiceW(manager, SERVICE_NAME, SERVICE_ALL_ACCESS);
        if (service && !ChangeServiceConfigW(service, SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, command, NULL, NULL, NULL,
            L"LocalSystem", NULL, SERVICE_TITLE)) {
            CloseServiceHandle(service);
            service = NULL;
        }
    }
    if (!service) {
        CloseServiceHandle(manager);
        return 7;
    }
    SERVICE_DESCRIPTIONW description = {(LPWSTR)SERVICE_DESCRIPTION};
    ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description);
    StartServiceW(service, 0, NULL);
    CloseServiceHandle(service);
    CloseServiceHandle(manager);
    return 0;
}

static int uninstall_service(void)
{
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) return 1;
    SC_HANDLE service = OpenServiceW(manager, SERVICE_NAME,
        SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (service) {
        SERVICE_STATUS status;
        ControlService(service, SERVICE_CONTROL_STOP, &status);
        DeleteService(service);
        CloseServiceHandle(service);
    }
    CloseServiceHandle(manager);
    return 0;
}

static void update_log(const WCHAR *directory, const WCHAR *format, ...)
{
    WCHAR path[MAX_PATH * 2];
    _snwprintf_s(path, _countof(path), _TRUNCATE, L"%s\\update.log", directory);
    HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    WCHAR message[2048];
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(message, _countof(message), _TRUNCATE, format, args);
    va_end(args);
    DWORD written = 0;
    WriteFile(file, message, (DWORD)(wcslen(message) * sizeof(WCHAR)), &written, NULL);
    WriteFile(file, L"\r\n", 2 * sizeof(WCHAR), &written, NULL);
    CloseHandle(file);
}

static BOOL wait_for_service_state(SC_HANDLE service, DWORD desired, DWORD timeout_ms)
{
    DWORD deadline = GetTickCount() + timeout_ms;
    SERVICE_STATUS status = {0};
    while (QueryServiceStatus(service, &status)) {
        if (status.dwCurrentState == desired) return TRUE;
        if (GetTickCount() > deadline) return FALSE;
        Sleep(250);
    }
    return FALSE;
}

static BOOL stop_service_for_update(SC_HANDLE manager)
{
    SC_HANDLE service = OpenServiceW(manager, SERVICE_NAME,
        SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!service) return FALSE;
    SERVICE_STATUS status = {0};
    BOOL requested = ControlService(service, SERVICE_CONTROL_STOP, &status);
    DWORD error = requested ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_SERVICE_NOT_ACTIVE) error = ERROR_SUCCESS;
    BOOL stopped = error == ERROR_SUCCESS &&
        wait_for_service_state(service, SERVICE_STOPPED, 30000);
    CloseServiceHandle(service);
    if (!stopped) SetLastError(error == ERROR_SUCCESS ? ERROR_TIMEOUT : error);
    return stopped;
}

static BOOL start_service_after_update(SC_HANDLE manager)
{
    SC_HANDLE service = OpenServiceW(manager, SERVICE_NAME,
        SERVICE_START | SERVICE_QUERY_STATUS);
    if (!service) return FALSE;
    BOOL requested = StartServiceW(service, 0, NULL);
    DWORD error = requested ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_SERVICE_ALREADY_RUNNING) error = ERROR_SUCCESS;
    BOOL running = error == ERROR_SUCCESS &&
        wait_for_service_state(service, SERVICE_RUNNING, 30000);
    CloseServiceHandle(service);
    if (!running) SetLastError(error == ERROR_SUCCESS ? ERROR_TIMEOUT : error);
    return running;
}

static BOOL replace_agent_file(const WCHAR *source, const WCHAR *target)
{
    DWORD last_error = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 40; attempt++) {
        if (MoveFileExW(source, target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return TRUE;
        last_error = GetLastError();
        if (last_error != ERROR_ACCESS_DENIED &&
            last_error != ERROR_SHARING_VIOLATION &&
            last_error != ERROR_LOCK_VIOLATION) {
            break;
        }
        Sleep(250);
    }
    if (last_error == ERROR_ACCESS_DENIED || last_error == ERROR_SHARING_VIOLATION ||
        last_error == ERROR_LOCK_VIOLATION) {
        if (DeleteFileW(target) &&
            MoveFileExW(source, target, MOVEFILE_WRITE_THROUGH)) {
            return TRUE;
        }
        last_error = GetLastError();
    }
    SetLastError(last_error);
    return FALSE;
}

static int apply_self_update_locked(const WCHAR *current_path, const WCHAR *next_path)
{
    WCHAR directory[MAX_PATH * 2];
    _snwprintf_s(directory, _countof(directory), _TRUNCATE, L"%ls", current_path);
    WCHAR *slash = wcsrchr(directory, L'\\');
    if (!slash) return 1;
    *slash = 0;
    WCHAR previous_path[MAX_PATH * 2];
    _snwprintf_s(previous_path, _countof(previous_path), _TRUNCATE,
        L"%s\\WinanVMAgent.previous.exe", directory);

    update_log(directory, L"update scheduled: current=%ls next=%ls", current_path, next_path);
    Sleep(5000);
    if (!CopyFileW(current_path, previous_path, FALSE)) {
        update_log(directory, L"backup failed: %lu", GetLastError());
        return 2;
    }
    SC_HANDLE manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!manager) {
        update_log(directory, L"OpenSCManager failed: %lu", GetLastError());
        return 3;
    }
    if (!stop_service_for_update(manager)) {
        update_log(directory, L"service stop failed: %lu", GetLastError());
        CloseServiceHandle(manager);
        return 4;
    }
    if (!replace_agent_file(next_path, current_path)) {
        DWORD error = GetLastError();
        update_log(directory, L"replace failed: %lu", error);
        start_service_after_update(manager);
        CloseServiceHandle(manager);
        return 5;
    }
    if (start_service_after_update(manager)) {
        update_log(directory, L"update completed");
        CloseServiceHandle(manager);
        return 0;
    }

    DWORD start_error = GetLastError();
    update_log(directory, L"new service failed to start: %lu; rolling back", start_error);
    stop_service_for_update(manager);
    if (!MoveFileExW(previous_path, current_path,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        update_log(directory, L"rollback replace failed: %lu", GetLastError());
        CloseServiceHandle(manager);
        return 6;
    }
    BOOL rolled_back = start_service_after_update(manager);
    update_log(directory, L"rollback service start: %d", rolled_back);
    CloseServiceHandle(manager);
    return rolled_back ? 7 : 8;
}

static int apply_self_update(const WCHAR *current_path, const WCHAR *next_path)
{
    HANDLE update_lock = CreateMutexW(NULL, FALSE, UPDATE_MUTEX);
    DWORD locked = update_lock ? WaitForSingleObject(update_lock, 30000) : WAIT_FAILED;
    if (locked != WAIT_OBJECT_0 && locked != WAIT_ABANDONED) {
        if (update_lock) CloseHandle(update_lock);
        return ERROR_TIMEOUT;
    }
    int result = apply_self_update_locked(current_path, next_path);
    ReleaseMutex(update_lock); CloseHandle(update_lock);
    return result;
}

static int run_interactive_script(const WCHAR *script_path, int timeout_seconds)
{
    if (!load_config()) return 1;
    BUFFER command = {0};
    if (!read_output(script_path, &command) || !command.length) {
        buffer_free(&command);
        return 2;
    }
    char id[33];
    _snprintf_s(id, sizeof(id), _TRUNCATE, "%lu-%lu",
        GetCurrentProcessId(), GetTickCount());
    int exit_code = 1;
    BOOL timed_out = FALSE;
    BUFFER stdout_data = {0};
    BUFFER stderr_data = {0};
    BOOL executed = execute_task(id, "interactive", command.data, timeout_seconds,
        &exit_code, &timed_out, &stdout_data, &stderr_data);
    if (!executed) {
        exit_code = (int)GetLastError();
        char message[256];
        _snprintf_s(message, sizeof(message), _TRUNCATE,
            "Interactive process creation failed at stage %lu with Windows error %d; token session %lu.\r\n",
            interactive_failure_stage, exit_code, interactive_token_session_id);
        buffer_append(&stderr_data, message, strlen(message));
    }
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE error = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written = 0;
    if (stdout_data.length) WriteFile(output, stdout_data.data, (DWORD)stdout_data.length, &written, NULL);
    if (stderr_data.length) WriteFile(error, stderr_data.data, (DWORD)stderr_data.length, &written, NULL);
    if (timed_out) {
        static const char timeout_message[] = "\r\nInteractive task timed out.\r\n";
        WriteFile(error, timeout_message, sizeof(timeout_message) - 1, &written, NULL);
    }
    buffer_free(&stderr_data);
    buffer_free(&stdout_data);
    buffer_free(&command);
    return exit_code;
}

int wmain(int argc, WCHAR **argv)
{
    if (argc == 2 && _wcsicmp(argv[1], L"--window-probe") == 0) return fusion_window_self_test();
    if (argc == 4 && _wcsicmp(argv[1], L"--window-session") == 0) {
        WCHAR *end = NULL;
        unsigned long server_pid = wcstoul(argv[3], &end, 10);
        if (!end || *end || !server_pid) return ERROR_INVALID_PARAMETER;
        return fusion_window_session(argv[2], (DWORD)server_pid);
    }
    if (argc == 2 && _wcsicmp(argv[1], L"--clipboard-self-test") == 0) return clipboard_self_test();
    if (argc == 2 && _wcsicmp(argv[1], L"--clipboard-session") == 0) {
        if (!load_config()) return 1;
        return clipboard_session();
    }
    if (argc == 4 && _wcsicmp(argv[1], L"--install") == 0)
        return install_service(argv[2], argv[3]);
    if (argc == 2 && _wcsicmp(argv[1], L"--uninstall") == 0)
        return uninstall_service();
    if (argc == 4 && _wcsicmp(argv[1], L"--apply-update") == 0)
        return apply_self_update(argv[2], argv[3]);
    if (argc == 2 && _wcsicmp(argv[1], L"--version") == 0) {
        wprintf(L"WinanVMAgent %ls\r\n", AGENT_VERSION);
        return 0;
    }
    if (argc == 2 && _wcsicmp(argv[1], L"--telemetry-once") == 0) {
        BUFFER body = {0}; ULONGLONG duration = 0;
        collect_process_telemetry(&body, &duration); buffer_free(&body);
        Sleep(250);
        if (!collect_process_telemetry(&body, &duration)) return 1;
        fwrite(body.data, 1, body.length, stdout); buffer_free(&body);
        return 0;
    }
    if ((argc == 3 || argc == 4) && _wcsicmp(argv[1], L"--interactive-script") == 0) {
        int timeout_seconds = argc == 4 ? _wtoi(argv[3]) : 120;
        return run_interactive_script(argv[2], timeout_seconds);
    }
    if (argc == 2 && _wcsicmp(argv[1], L"--run") == 0) {
        if (!load_config()) return 1;
        stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
        worker_thread(NULL);
        return 0;
    }

    SERVICE_TABLE_ENTRYW table[] = {
        {SERVICE_NAME, service_main},
        {NULL, NULL},
    };
    if (!StartServiceCtrlDispatcherW(table)) return (int)GetLastError();
    return 0;
}
