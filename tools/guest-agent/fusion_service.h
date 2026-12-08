#pragma once
#include <sddl.h>

static DWORD WINAPI fusion_live_supervisor(void *unused);

/* P0 only: one bounded catalog/probe exchange, never the existing task queue. */
static BOOL fusion_socket_io(SOCKET socket, void *bytes, int length, BOOL sending)
{
    char *cursor = (char *)bytes;
    while (length > 0 && WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        int count = sending ? send(socket, cursor, length, 0) : recv(socket, cursor, length, 0);
        if (count <= 0) return FALSE;
        cursor += count; length -= count;
    }
    return length == 0;
}

static BOOL fusion_socket_packet(SOCKET socket, const char *body, DWORD size)
{
    DWORD network = htonl(size);
    return size && size <= FUSION_REPORT_MAX &&
        fusion_socket_io(socket, &network, sizeof(network), TRUE) &&
        fusion_socket_io(socket, (void *)body, (int)size, TRUE);
}

static BOOL fusion_unlocked(DWORD session)
{
    WTSINFOEXW *info = NULL; DWORD bytes = 0;
    BOOL ok = WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx,
        (LPWSTR *)&info, &bytes) && bytes >= sizeof(*info) && info->Level == 1 &&
        info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
    if (info) WTSFreeMemory(info);
    return ok;
}

static BOOL fusion_collect(BUFFER *report, BOOL probe, SOCKET live)
{
    DWORD session = WTSGetActiveConsoleSessionId();
    if (!session || session == 0xFFFFFFFF || !fusion_unlocked(session))
        return APPEND_LITERAL(report, "{\"protocolVersion\":1,\"type\":\"CAPABILITIES\",\"state\":\"no_user_session\"}");
    HANDLE token = NULL;
    if (!WTSQueryUserToken(session, &token)) return FALSE;
    DWORD token_bytes = 0;
    GetTokenInformation(token, TokenUser, NULL, 0, &token_bytes);
    TOKEN_USER *user = token_bytes ? (TOKEN_USER *)malloc(token_bytes) : NULL;
    LPWSTR sid = NULL;
    BOOL ok = user && GetTokenInformation(token, TokenUser, user, token_bytes, &token_bytes) &&
        ConvertSidToStringSidW(user->User.Sid, &sid);
    CloseHandle(token); free(user);
    WCHAR acl[512], name[160], line[MAX_PATH * 2 + 256], executable[MAX_PATH * 2];
    BYTE random[16];
    if (ok) {
        HCRYPTPROV provider = 0;
        ok = ok && CryptAcquireContextW(&provider, NULL, NULL, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT);
        if (ok) ok = CryptGenRandom(provider, sizeof(random), random);
        if (provider) CryptReleaseContext(provider, 0);
    }
    if (!ok) { if (sid) LocalFree(sid); return FALSE; }
    _snwprintf_s(acl, _countof(acl), _TRUNCATE, L"D:P(A;;GA;;;SY)(A;;GRGW;;;%ls)", sid);
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = NULL;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1, &descriptor, NULL)) return FALSE;
    _snwprintf_s(name, _countof(name), _TRUNCATE,
        L"\\\\.\\pipe\\WinanVMFusion-%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x",
        random[0], random[1], random[2], random[3], random[4], random[5], random[6], random[7],
        random[8], random[9], random[10], random[11], random[12], random[13], random[14], random[15]);
    SECURITY_ATTRIBUTES security = {sizeof(security), descriptor, FALSE};
    HANDLE pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
        FUSION_REPORT_MAX, FUSION_REPORT_MAX, 0, &security);
    LocalFree(descriptor);
    if (pipe == INVALID_HANDLE_VALUE) return FALSE;
    HANDLE job = NULL;
    PROCESS_INFORMATION child = {0};
    STARTUPINFOW startup = {0}; startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW; startup.wShowWindow = SW_HIDE;
    ok = GetModuleFileNameW(NULL, executable, _countof(executable)) > 0;
    if (ok) {
        _snwprintf_s(line, _countof(line), _TRUNCATE, L"\"%ls\" --window-session \"%ls\" %lu",
            executable, name, GetCurrentProcessId());
        ok = create_interactive_process(line, CREATE_NO_WINDOW | CREATE_SUSPENDED, &startup, &child);
    }
    if (ok) {
        job = CreateJobObjectW(NULL, NULL);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ok = job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
            AssignProcessToJobObject(job, child.hProcess) && ResumeThread(child.hThread) != (DWORD)-1;
    }
    ULONGLONG deadline = GetTickCount64() + 12000;
    BOOL streaming = live != INVALID_SOCKET;
    BOOL connected = FALSE; DWORD expected = 0;
    BUFFER wire = {0};
    while (ok && GetTickCount64() < deadline && WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        if (WTSGetActiveConsoleSessionId() != session || !fusion_unlocked(session)) { ok = FALSE; break; }
        if (!connected) {
            BOOL attached = ConnectNamedPipe(pipe, NULL);
            DWORD error = attached ? ERROR_SUCCESS : GetLastError();
            if (attached || error == ERROR_PIPE_CONNECTED) {
                ULONG pid = 0; DWORD actual_session = 0;
                connected = GetNamedPipeClientProcessId(pipe, &pid) && pid == child.dwProcessId &&
                    ProcessIdToSessionId(pid, &actual_session) && actual_session == session;
                if (!connected) { ok = FALSE; break; }
                BYTE command = streaming ? 2 : probe ? 1 : 0; DWORD written = 0;
                if (!WriteFile(pipe, &command, 1, &written, NULL) || written != 1) { ok = FALSE; break; }
            } else if (error != ERROR_PIPE_LISTENING && error != ERROR_NO_DATA) { ok = FALSE; break; }
        }
        DWORD available = 0;
        if (connected && PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL) && available) {
            char chunk[4096]; DWORD read = 0;
            if (!ReadFile(pipe, chunk, min(available, (DWORD)sizeof(chunk)), &read, NULL) ||
                wire.length + read > FUSION_REPORT_MAX + 4 || !buffer_append(&wire, chunk, read)) { ok = FALSE; break; }
            if (!expected && wire.length >= 4) {
                DWORD network; memcpy(&network, wire.data, 4); expected = ntohl(network);
                if (!expected || expected > FUSION_REPORT_MAX) { ok = FALSE; break; }
            }
            if (expected && wire.length == expected + 4) {
                if (!streaming) break;
                if (!fusion_socket_packet(live, wire.data + 4, expected)) { ok = FALSE; break; }
                DWORD reply_size = 0;
                char reply[1025];
                if (!fusion_socket_io(live, &reply_size, 4, FALSE)) { ok = FALSE; break; }
                reply_size = ntohl(reply_size);
                if (!reply_size || reply_size > 1024 || !fusion_socket_io(live, reply, (int)reply_size, FALSE)) {
                    ok = FALSE; break;
                }
                reply[reply_size] = 0;
                FUSION_COMMAND command = {0};
                command.action = (DWORD)json_integer(reply, "action", 0);
                command.window_id = (DWORD)json_integer(reply, "id", 0);
                command.x = json_integer(reply, "x", 0); command.y = json_integer(reply, "y", 0);
                command.buttons = (DWORD)json_integer(reply, "buttons", 0);
                command.key = (DWORD)json_integer(reply, "key", 0);
                command.frame = (DWORD)json_integer(reply, "frame", 0);
                DWORD written = 0;
                if (!WriteFile(pipe, &command, sizeof(command), &written, NULL) || written != sizeof(command)) {
                    ok = FALSE; break;
                }
                wire.length = 0; expected = 0; deadline = GetTickCount64() + 15000;
            }
        }
        WaitForSingleObject(stop_event, 20);
    }
    ok = !streaming && ok && connected && expected && wire.length == expected + 4 &&
        WTSGetActiveConsoleSessionId() == session && fusion_unlocked(session);
    if (ok) ok = buffer_append(report, wire.data + 4, expected);
    if (ok) {
        BYTE accepted = 1; DWORD written = 0;
        ok = WriteFile(pipe, &accepted, 1, &written, NULL) && written == 1;
    }
    buffer_free(&wire);
    CloseHandle(pipe);
    /* Closing the pipe lets the live worker release input and restore taskbars before its job closes. */
    if (streaming && child.hProcess) WaitForSingleObject(child.hProcess, 5000);
    if (!ok && child.hProcess && WaitForSingleObject(child.hProcess, 0) == WAIT_TIMEOUT)
        TerminateProcess(child.hProcess, ERROR_PROCESS_ABORTED);
    if (job) CloseHandle(job);
    if (child.hProcess) { WaitForSingleObject(child.hProcess, 1000); CloseHandle(child.hProcess); }
    if (child.hThread) CloseHandle(child.hThread);
    return ok;
}

static DWORD WINAPI fusion_supervisor(void *unused)
{
    (void)unused;
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock)) return 1;
    char epoch[65];
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) { WSACleanup(); return 1; }
    _snprintf_s(epoch, sizeof(epoch), _TRUNCATE, "%08lx%08lx-%08lx",
        created.dwHighDateTime, created.dwLowDateTime, GetCurrentProcessId());
    while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        BUFFER bootstrap = {0}, report = {0};
        DWORD status = 0;
        BOOL ok = http_request(agent_config.base_url, agent_config.token, L"POST", L"/fusion/bootstrap", "{}", &status, &bootstrap) &&
            status == 200 && bootstrap.data && json_integer(bootstrap.data, "enabled", 0) == 1;
        if (ok) {
            char token[129], host[64]; int port = json_integer(bootstrap.data, "port", 0);
            ok = json_string(bootstrap.data, "token", token, sizeof(token)) &&
                json_string(bootstrap.data, "host", host, sizeof(host)) && !strcmp(host, "10.0.2.2") &&
                port > 0 && port <= 65535;
            for (size_t i = 0; ok && token[i]; i++) if (hex_value(token[i]) < 0) ok = FALSE;
            ok = ok && strlen(token) == 64;
            BOOL probe = json_integer(bootstrap.data, "probe", 0) == 1;
            if (ok && !fusion_collect(&report, probe, INVALID_SOCKET)) {
                buffer_free(&report);
                ok = APPEND_LITERAL(&report, "{\"protocolVersion\":1,\"type\":\"CAPABILITIES\",\"state\":\"session_error\"}");
                log_line(L"Window session diagnostic failed");
            }
            if (ok && report.length && report.data[report.length - 1] == '}') {
                char suffix[100];
                report.data[--report.length] = 0;
                int bytes = _snprintf_s(suffix, sizeof(suffix), _TRUNCATE, ",\"serviceEpoch\":\"%s\"}", epoch);
                ok = bytes > 0 && buffer_append(&report, suffix, (size_t)bytes);
            } else ok = FALSE;
            if (ok) {
                SOCKET connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (connection != INVALID_SOCKET) {
                    DWORD timeout = 2500;
                    setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
                    setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
                    u_long nonblocking = 1; ioctlsocket(connection, FIONBIO, &nonblocking);
                    struct sockaddr_in address = {0};
                    address.sin_family = AF_INET; address.sin_port = htons((u_short)port);
                    InetPtonA(AF_INET, host, &address.sin_addr);
                    int result = connect(connection, (struct sockaddr *)&address, sizeof(address));
                    fd_set writable; FD_ZERO(&writable);
#pragma warning(suppress: 4127)
                    FD_SET(connection, &writable);
                    struct timeval wait = {2, 0};
                    int error = 0, length = sizeof(error);
                    ok = (!result || (WSAGetLastError() == WSAEWOULDBLOCK &&
                        select(0, NULL, &writable, NULL, &wait) > 0)) &&
                        !getsockopt(connection, SOL_SOCKET, SO_ERROR, (char *)&error, &length) && !error;
                    nonblocking = 0; ioctlsocket(connection, FIONBIO, &nonblocking);
                    char hello[256];
                    int hello_bytes = _snprintf_s(hello, sizeof(hello), _TRUNCATE,
                        "{\"protocolVersion\":1,\"type\":\"HELLO\",\"token\":\"%s\",\"agentVersion\":\"%ls\"}", token, AGENT_VERSION);
                    ok = ok && hello_bytes > 0 && fusion_socket_packet(connection, hello, (DWORD)hello_bytes) &&
                        fusion_socket_packet(connection, report.data, (DWORD)report.length);
                    if (ok) {
                        DWORD reply_size = 0;
                        if (fusion_socket_io(connection, &reply_size, 4, FALSE)) {
                            reply_size = ntohl(reply_size);
                            char reply[1024];
                            if (reply_size && reply_size < sizeof(reply)) fusion_socket_io(connection, reply, (int)reply_size, FALSE);
                        }
                    }
                    closesocket(connection);
                }
            }
        }
        buffer_free(&report); buffer_free(&bootstrap);
        WaitForSingleObject(stop_event, 5000);
    }
    WSACleanup();
    return 0;
}

static DWORD WINAPI fusion_live_supervisor(void *unused)
{
    (void)unused;
    WSADATA winsock;
    if (WSAStartup(MAKEWORD(2, 2), &winsock)) return 1;
    while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        SOCKET connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (connection != INVALID_SOCKET) {
            u_long nonblocking = 1;
            ioctlsocket(connection, FIONBIO, &nonblocking);
            struct sockaddr_in address = {0};
            address.sin_family = AF_INET; address.sin_port = htons(8771);
            InetPtonA(AF_INET, "10.0.2.2", &address.sin_addr);
            int result = connect(connection, (struct sockaddr *)&address, sizeof(address));
            fd_set writable; FD_ZERO(&writable);
#pragma warning(suppress: 4127)
            FD_SET(connection, &writable);
            struct timeval wait = {1, 0};
            int error = 0, error_size = sizeof(error);
            BOOL ok = (!result || (WSAGetLastError() == WSAEWOULDBLOCK &&
                select(0, NULL, &writable, NULL, &wait) > 0)) &&
                !getsockopt(connection, SOL_SOCKET, SO_ERROR, (char *)&error, &error_size) && !error;
            nonblocking = 0; ioctlsocket(connection, FIONBIO, &nonblocking);
            DWORD timeout = 5000;
            setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, (char *)&timeout, sizeof(timeout));
            setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, (char *)&timeout, sizeof(timeout));
            if (ok) {
                char hello[320], response[128];
                int length = _snprintf_s(hello, sizeof(hello), _TRUNCATE,
                    "{\"protocolVersion\":2,\"type\":\"HELLO\",\"agentVersion\":\"%ls\",\"token\":\"%ls\"}",
                    AGENT_VERSION, agent_config.token);
                DWORD bytes = 0;
                ok = length > 0 && fusion_socket_packet(connection, hello, (DWORD)length) &&
                    fusion_socket_io(connection, &bytes, 4, FALSE);
                bytes = ntohl(bytes);
                ok = ok && bytes && bytes < sizeof(response) && fusion_socket_io(connection, response, (int)bytes, FALSE);
                if (ok) {
                    response[bytes] = 0;
                    if (json_integer(response, "accepted", 0) == 1) {
                        BUFFER report = {0};
                        fusion_collect(&report, FALSE, connection);
                        buffer_free(&report);
                    }
                }
            }
            closesocket(connection);
        }
        WaitForSingleObject(stop_event, 2000);
    }
    WSACleanup();
    return 0;
}
