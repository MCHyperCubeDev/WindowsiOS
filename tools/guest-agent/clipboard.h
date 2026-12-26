#pragma once

/* Runs inside the interactive user's window station, never in service session 0. */
#define CLIPBOARD_MAX_BYTES 65536
#define CLIPBOARD_BASE64_MAX 87384

static BOOL clipboard_encode(const WCHAR *text, size_t count, BUFFER *encoded)
{
    WCHAR *normalized = (WCHAR *)calloc(count + 1, sizeof(WCHAR));
    if (!normalized) return FALSE;
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if (text[i] == L'\r') { normalized[used++] = L'\n'; if (i + 1 < count && text[i+1] == L'\n') i++; }
        else normalized[used++] = text[i];
    }
    int bytes = used ? WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, normalized, (int)used, NULL, 0, NULL, NULL) : 0;
    if ((used && !bytes) || bytes > CLIPBOARD_MAX_BYTES) { free(normalized); return FALSE; }
    BUFFER utf8 = {0};
    if (!buffer_reserve(&utf8, (size_t)bytes)) { free(normalized); return FALSE; }
    if (bytes) WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, normalized, (int)used, utf8.data, bytes, NULL, NULL);
    free(normalized);
    if (!bytes) { buffer_free(&utf8); return buffer_append(encoded, "", 0); }
    DWORD length = 0;
    BOOL ok = CryptBinaryToStringA((BYTE *)utf8.data, (DWORD)bytes, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &length);
    ok = ok && buffer_reserve(encoded, length) && CryptBinaryToStringA((BYTE *)utf8.data, (DWORD)bytes,
        CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded->data, &length);
    if (ok) encoded->length = strlen(encoded->data);
    buffer_free(&utf8);
    return ok;
}

static WCHAR *clipboard_decode(const char *encoded)
{
    size_t length = strlen(encoded);
    if (length > CLIPBOARD_BASE64_MAX) return NULL;
    if (!length) return (WCHAR *)calloc(1, sizeof(WCHAR));
    DWORD bytes = 0;
    if (!CryptStringToBinaryA(encoded, (DWORD)length, CRYPT_STRING_BASE64, NULL, &bytes, NULL, NULL) || bytes > CLIPBOARD_MAX_BYTES)
        return NULL;
    BYTE *utf8 = (BYTE *)malloc(bytes ? bytes : 1);
    if (!utf8) return NULL;
    if (!CryptStringToBinaryA(encoded, (DWORD)length, CRYPT_STRING_BASE64, utf8, &bytes, NULL, NULL)) { free(utf8); return NULL; }
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (char *)utf8, (int)bytes, NULL, 0);
    WCHAR *wide = count ? (WCHAR *)calloc((size_t)count + 1, sizeof(WCHAR)) : NULL;
    if (wide) {
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (char *)utf8, (int)bytes, wide, count);
        if (wmemchr(wide, 0, (size_t)count)) { free(wide); wide = NULL; }
    }
    free(utf8);
    return wide;
}

static BOOL clipboard_read(HWND owner, BUFFER *encoded, DWORD *sequence)
{
    if (!OpenClipboard(owner)) return FALSE;
    BOOL ok = FALSE;
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    SIZE_T bytes = data ? GlobalSize(data) : 0;
    const WCHAR *text = bytes && bytes <= (CLIPBOARD_MAX_BYTES + 1) * sizeof(WCHAR) ? (const WCHAR *)GlobalLock(data) : NULL;
    if (text) {
        size_t capacity = bytes / sizeof(WCHAR), count = wcsnlen(text, capacity);
        if (count < capacity) ok = clipboard_encode(text, count, encoded);
        GlobalUnlock(data);
    }
    *sequence = GetClipboardSequenceNumber();
    CloseClipboard();
    return ok;
}

static BOOL clipboard_write(HWND owner, const char *encoded, DWORD expected_sequence, DWORD *sequence)
{
    WCHAR *wide = clipboard_decode(encoded);
    if (!wide) return FALSE;
    size_t count = wcslen(wide), extra = 0;
    for (size_t i = 0; i < count; i++) if (wide[i] == L'\n' && (!i || wide[i-1] != L'\r')) extra++;
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, (count + extra + 1) * sizeof(WCHAR));
    WCHAR *text = data ? (WCHAR *)GlobalLock(data) : NULL;
    if (!text) { if (data) GlobalFree(data); free(wide); return FALSE; }
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if (wide[i] == L'\n' && (!i || wide[i-1] != L'\r')) text[used++] = L'\r';
        text[used++] = wide[i];
    }
    text[used] = 0; GlobalUnlock(data); free(wide);
    if (!OpenClipboard(owner)) { GlobalFree(data); return FALSE; }
    if (GetClipboardSequenceNumber() != expected_sequence) { CloseClipboard(); GlobalFree(data); return FALSE; }
    BOOL ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data) != NULL;
    *sequence = GetClipboardSequenceNumber();
    CloseClipboard();
    if (!ok) GlobalFree(data);
    return ok;
}

static int clipboard_session(void)
{
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || !session) return ERROR_NO_SUCH_LOGON_SESSION;
    HANDLE unique = CreateMutexW(NULL, FALSE, L"Local\\WinanVMClipboardSession");
    if (!unique) return (int)GetLastError();
    if (GetLastError() == ERROR_ALREADY_EXISTS) { CloseHandle(unique); return 0; }
    HWND owner = CreateWindowExW(0, L"STATIC", L"WinanVM clipboard", 0, 0, 0, 0, 0,
        HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    if (!owner) { CloseHandle(unique); return (int)GetLastError(); }
    char epoch[65] = "";
    int revision = -1, enabled = 0;
    DWORD sequence = 0;
    BOOL have_sequence = FALSE;
    BUFFER pending = {0};
    for (;;) {
        MSG message;
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&message); DispatchMessageW(&message); }
        if (session != WTSGetActiveConsoleSessionId()) break;
        if (enabled && (!have_sequence || GetClipboardSequenceNumber() != sequence)) {
            BUFFER value = {0}; DWORD read_sequence = 0;
            if (clipboard_read(owner, &value, &read_sequence)) {
                buffer_free(&pending); pending = value; sequence = read_sequence; have_sequence = TRUE;
            } else { buffer_free(&value); buffer_free(&pending); }
        }
        BUFFER body = {0}, response = {0};
        char prefix[160];
        BOOL changed = enabled && pending.data != NULL;
        DWORD request_sequence = changed && have_sequence ? sequence : GetClipboardSequenceNumber();
        _snprintf_s(prefix, sizeof(prefix), _TRUNCATE, "{\"epoch\":\"%s\",\"revision\":%d,\"changed\":%d", epoch, revision, changed);
        buffer_append(&body, prefix, strlen(prefix));
        if (changed) { APPEND_LITERAL(&body, ",\"text\":\""); buffer_append(&body, pending.data, pending.length); buffer_append_char(&body, '"'); }
        buffer_append_char(&body, '}');
        DWORD status = 0;
        BOOL ok = http_request(agent_config.base_url, agent_config.token, L"POST", L"/clipboard", body.data, &status, &response) && status == 200;
        if (ok && response.data) {
            char next_epoch[65]; int next_revision = json_integer(response.data, "revision", -1);
            enabled = json_integer(response.data, "enabled", 0) == 1;
            char *remote = (char *)calloc(CLIPBOARD_BASE64_MAX + 1, 1);
            BOOL has_text = remote && json_string(response.data, "text", remote, CLIPBOARD_BASE64_MAX + 1);
            BOOL accepted = json_integer(response.data, "accepted", 0) == 1;
            if (json_string(response.data, "epoch", next_epoch, sizeof(next_epoch)) && next_revision >= 0) {
                BOOL raced = request_sequence != GetClipboardSequenceNumber();
                BOOL needs_write = enabled && has_text && !raced && !(changed && accepted && !strcmp(remote, pending.data));
                BOOL applied = !needs_write || clipboard_write(owner, remote, request_sequence, &sequence);
                if (applied) {
                    strcpy_s(epoch, sizeof(epoch), next_epoch); revision = next_revision;
                    if (enabled && !raced && (accepted || has_text)) {
                        buffer_free(&pending);
                        if (!needs_write) sequence = request_sequence;
                        have_sequence = TRUE;
                    }
                }
            }
            free(remote);
        }
        buffer_free(&body); buffer_free(&response);
        Sleep(ok && enabled ? 750 : 3000);
    }
    buffer_free(&pending); DestroyWindow(owner); CloseHandle(unique);
    return 0;
}

static DWORD WINAPI clipboard_supervisor(void *unused)
{
    (void)unused;
    HANDLE process = NULL, job = NULL;
    DWORD session = 0;
    while (WaitForSingleObject(stop_event, 0) == WAIT_TIMEOUT) {
        DWORD active = WTSGetActiveConsoleSessionId();
        if (process && (active != session || WaitForSingleObject(process, 0) != WAIT_TIMEOUT)) {
            CloseHandle(job); CloseHandle(process); job = process = NULL;
        }
        if (!process && active && active != 0xFFFFFFFF) {
            WCHAR executable[MAX_PATH * 2], line[MAX_PATH * 2 + 80];
            if (GetModuleFileNameW(NULL, executable, _countof(executable))) {
                _snwprintf_s(line, _countof(line), _TRUNCATE, L"\"%ls\" --clipboard-session", executable);
                STARTUPINFOW startup = {0}; startup.cb = sizeof(startup); startup.dwFlags = STARTF_USESHOWWINDOW; startup.wShowWindow = SW_HIDE;
                PROCESS_INFORMATION child = {0};
                if (create_interactive_process(line, CREATE_NO_WINDOW | CREATE_SUSPENDED, &startup, &child)) {
                    job = CreateJobObjectW(NULL, NULL);
                    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0}; limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                    if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
                            AssignProcessToJobObject(job, child.hProcess) && ResumeThread(child.hThread) != (DWORD)-1) {
                        process = child.hProcess; session = active;
                        log_line(L"Clipboard helper started in user session %lu", session);
                    } else {
                        TerminateProcess(child.hProcess, ERROR_PROCESS_ABORTED); CloseHandle(child.hProcess);
                        if (job) CloseHandle(job); job = NULL;
                    }
                    CloseHandle(child.hThread);
                }
            }
        }
        WaitForSingleObject(stop_event, 3000);
    }
    if (job) CloseHandle(job);
    if (process) { WaitForSingleObject(process, 3000); CloseHandle(process); }
    return 0;
}

static int clipboard_self_test(void)
{
    const WCHAR sample[] = L"\x4e2d\x6587 \xD83D\xDE00\r\nC:\\test\\file\t\"quoted\"";
    const WCHAR expected[] = L"\x4e2d\x6587 \xD83D\xDE00\nC:\\test\\file\t\"quoted\"";
    BUFFER encoded = {0};
    if (!clipboard_encode(sample, wcslen(sample), &encoded)) return 1;
    WCHAR *decoded = clipboard_decode(encoded.data);
    BOOL ok = decoded && wcscmp(decoded, expected) == 0;
    free(decoded); buffer_free(&encoded);
    if (!clipboard_encode(L"", 0, &encoded)) return 2;
    decoded = clipboard_decode(encoded.data); ok = ok && decoded && !decoded[0];
    free(decoded); buffer_free(&encoded);
    WCHAR *large = (WCHAR *)calloc(CLIPBOARD_MAX_BYTES + 2, sizeof(WCHAR));
    if (!large) return 3;
    wmemset(large, L'A', CLIPBOARD_MAX_BYTES + 1);
    ok = ok && !clipboard_encode(large, CLIPBOARD_MAX_BYTES + 1, &encoded);
    free(large); buffer_free(&encoded);
    if (!ok) return 4;
    puts("PASS: clipboard Unicode/emoji, line endings, escaped text, empty text and size limit");
    return 0;
}
