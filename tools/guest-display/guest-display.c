/* Repair the console topology without replacing the signed GPU driver. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#define MAX_PATHS 256
#define MAX_MODES 512
#define BACKUP_MAGIC 0x31504457u

typedef struct {
    UINT32 paths, modes;
    DISPLAYCONFIG_PATH_INFO path[MAX_PATHS];
    DISPLAYCONFIG_MODE_INFO mode[MAX_MODES];
} Topology;

typedef struct {
    DWORD magic, bytes;
    ULONGLONG boot_time;
    Topology topology;
} Backup;

static int same_luid(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

static int same_target(const DISPLAYCONFIG_PATH_INFO *a, const DISPLAYCONFIG_PATH_INFO *b) {
    return same_luid(a->targetInfo.adapterId, b->targetInfo.adapterId) &&
        a->targetInfo.id == b->targetInfo.id;
}

static LONG query_topology(Topology *out, UINT32 flags) {
    for (int attempt = 0; attempt < 4; attempt++) {
        UINT32 paths = 0, modes = 0;
        LONG rc = GetDisplayConfigBufferSizes(flags, &paths, &modes);
        if (rc) return rc;
        if (paths > MAX_PATHS || modes > MAX_MODES) return ERROR_BUFFER_OVERFLOW;
        out->paths = MAX_PATHS;
        out->modes = MAX_MODES;
        rc = QueryDisplayConfig(flags, &out->paths, out->path, &out->modes, out->mode, NULL);
        if (rc != ERROR_INSUFFICIENT_BUFFER) return rc;
    }
    return ERROR_RETRY;
}

static int virtio_adapter(const DISPLAYCONFIG_PATH_INFO *path) {
    DISPLAYCONFIG_ADAPTER_NAME name = {0};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    name.header.size = sizeof name;
    name.header.adapterId = path->targetInfo.adapterId;
    if (DisplayConfigGetDeviceInfo(&name.header)) return 0;
    static const WCHAR prefix[] = L"\\\\?\\PCI#VEN_1AF4&DEV_1050&";
    return _wcsnicmp(name.adapterDevicePath, prefix, _countof(prefix) - 1) == 0;
}

/* ALL_PATHS contains alternative sources for the same target, not extra monitors. */
static LONG select_target(const Topology *all, const int *virtio, UINT32 *chosen) {
    UINT32 pick = MAX_PATHS;
    for (UINT32 i = 0; i < all->paths; i++) {
        if (!virtio[i] || !all->path[i].targetInfo.targetAvailable) continue;
        if (pick != MAX_PATHS && !same_target(&all->path[pick], &all->path[i]))
            return ERROR_DUP_NAME;
        if (pick == MAX_PATHS || (all->path[i].flags & DISPLAYCONFIG_PATH_ACTIVE))
            pick = i;
    }
    if (pick == MAX_PATHS) return ERROR_NOT_FOUND;
    *chosen = pick;
    return ERROR_SUCCESS;
}

static int single_target(const Topology *current, const DISPLAYCONFIG_PATH_INFO *chosen) {
    return current->paths == 1 &&
        (current->path[0].flags & DISPLAYCONFIG_PATH_ACTIVE) &&
        current->path[0].targetInfo.targetAvailable &&
        same_target(&current->path[0], chosen);
}

static DISPLAYCONFIG_PATH_INFO prepare_path(const DISPLAYCONFIG_PATH_INFO *original) {
    DISPLAYCONFIG_PATH_INFO path = *original;
    path.flags = DISPLAYCONFIG_PATH_ACTIVE;
    path.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    path.targetInfo.refreshRate.Numerator = 0;
    path.targetInfo.refreshRate.Denominator = 0;
    path.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
    return path;
}

static ULONGLONG boot_time(void) {
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    ULARGE_INTEGER value = {.LowPart = time.dwLowDateTime, .HighPart = time.dwHighDateTime};
    return value.QuadPart - GetTickCount64() * 10000;
}

static int valid_backup(const Backup *backup) {
    const Topology *t = &backup->topology;
    ULONGLONG now = boot_time();
    ULONGLONG delta = now > backup->boot_time ? now - backup->boot_time : backup->boot_time - now;
    if (backup->magic != BACKUP_MAGIC || backup->bytes != sizeof *backup ||
        delta > 600000000ull || !t->paths || t->paths > MAX_PATHS || t->modes > MAX_MODES)
        return 0;
    for (UINT32 i = 0; i < t->paths; i++) {
        const DISPLAYCONFIG_PATH_INFO *p = &t->path[i];
        UINT32 s = p->sourceInfo.modeInfoIdx, d = p->targetInfo.modeInfoIdx;
        if (!(p->flags & DISPLAYCONFIG_PATH_ACTIVE) || s >= t->modes || d >= t->modes)
            return 0;
        if (t->mode[s].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
            t->mode[s].id != p->sourceInfo.id ||
            !same_luid(t->mode[s].adapterId, p->sourceInfo.adapterId) ||
            t->mode[d].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET ||
            t->mode[d].id != p->targetInfo.id ||
            !same_luid(t->mode[d].adapterId, p->targetInfo.adapterId)) return 0;
    }
    return 1;
}

static LONG save_backup(const WCHAR *file, const Topology *current) {
    Backup *backup = calloc(1, sizeof *backup);
    if (!backup) return ERROR_NOT_ENOUGH_MEMORY;
    backup->magic = BACKUP_MAGIC;
    backup->bytes = sizeof *backup;
    backup->boot_time = boot_time();
    backup->topology = *current;
    LONG rc = ERROR_INVALID_DATA;
    if (valid_backup(backup)) {
        HANDLE out = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        rc = out == INVALID_HANDLE_VALUE ? (LONG)GetLastError() : ERROR_SUCCESS;
        if (out != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (!WriteFile(out, backup, sizeof *backup, &written, NULL) || written != sizeof *backup ||
                !FlushFileBuffers(out)) rc = ERROR_WRITE_FAULT;
            CloseHandle(out);
        }
    }
    free(backup);
    return rc;
}

static LONG set_topology(Topology *topology) {
    LONG rc = SetDisplayConfig(topology->paths, topology->path, topology->modes, topology->mode,
        SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG);
    if (!rc) rc = SetDisplayConfig(topology->paths, topology->path, topology->modes, topology->mode,
        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE | SDC_NO_OPTIMIZATION);
    return rc;
}

static LONG apply_target(const DISPLAYCONFIG_PATH_INFO *target, const WCHAR *backup_file) {
    Topology *before = calloc(1, sizeof *before), *after = calloc(1, sizeof *after);
    if (!before || !after) {
        free(before); free(after);
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    DISPLAYCONFIG_PATH_INFO chosen = prepare_path(target);
    LONG rc = query_topology(before, QDC_ONLY_ACTIVE_PATHS);
    if (!rc) rc = SetDisplayConfig(1, &chosen, 0, NULL,
        SDC_VALIDATE | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
    if (!rc) rc = save_backup(backup_file, before);
    if (!rc) {
        wprintf(L"Backup=%ls\n", backup_file);
        fflush(stdout);
        rc = SetDisplayConfig(1, &chosen, 0, NULL,
            SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_NO_OPTIMIZATION);
        if (!rc) rc = query_topology(after, QDC_ONLY_ACTIVE_PATHS);
        if (!rc && !single_target(after, &chosen)) rc = ERROR_INVALID_STATE;
        if (!rc) rc = set_topology(after);
        if (!rc) rc = query_topology(after, QDC_ONLY_ACTIVE_PATHS);
        if (!rc && !single_target(after, &chosen)) rc = ERROR_INVALID_STATE;
        if (rc) {
            LONG restored = set_topology(before);
            wprintf(L"Apply failed=%ld rollback=%ld\n", rc, restored);
        } else {
            wprintf(L"Selected one VirtIO console output: source=%u target=%u. GPU pixels require live verification.\n",
                after->path[0].sourceInfo.id, after->path[0].targetInfo.id);
        }
    }
    free(before); free(after);
    return rc;
}

static LONG restore_backup(const WCHAR *file) {
    Backup *backup = calloc(1, sizeof *backup);
    if (!backup) return ERROR_NOT_ENOUGH_MEMORY;
    HANDLE in = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    LONG rc = in == INVALID_HANDLE_VALUE ? (LONG)GetLastError() : ERROR_INVALID_DATA;
    if (in != INVALID_HANDLE_VALUE) {
        DWORD got = 0;
        if (GetFileSize(in, NULL) == sizeof *backup &&
            ReadFile(in, backup, sizeof *backup, &got, NULL) && got == sizeof *backup &&
            valid_backup(backup)) rc = set_topology(&backup->topology);
        CloseHandle(in);
    }
    free(backup);
    wprintf(L"Restore result=%ld\n", rc);
    return rc;
}

static void describe(const Topology *topology, const int *virtio) {
    for (UINT32 i = 0; i < topology->paths; i++) {
        const DISPLAYCONFIG_PATH_INFO *p = &topology->path[i];
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {0};
        source.header = (DISPLAYCONFIG_DEVICE_INFO_HEADER){
            DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof source, p->sourceInfo.adapterId, p->sourceInfo.id};
        LONG rc = DisplayConfigGetDeviceInfo(&source.header);
        wprintf(L"Path %u source=%ls:%u target=%u active=%u available=%u virtio=%d name_rc=%ld\n",
            i, rc ? L"?" : source.viewGdiDeviceName, p->sourceInfo.id, p->targetInfo.id,
            !!(p->flags & DISPLAYCONFIG_PATH_ACTIVE), !!p->targetInfo.targetAvailable, virtio[i], rc);
    }
}

static LONG run_action(const WCHAR *action, const WCHAR *backup_file) {
    DWORD session = 0, console = WTSGetActiveConsoleSessionId();
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return (LONG)GetLastError();
    wprintf(L"Display probe session=%lu console=%lu remote=%d\n", session, console, GetSystemMetrics(SM_REMOTESESSION));
    if (console == 0xffffffff || session != console || GetSystemMetrics(SM_REMOTESESSION))
        return ERROR_ACCESS_DENIED;
    if (wcscmp(action, L"--query") && GetSystemMetrics(SM_CLEANBOOT))
        return ERROR_NOT_SUPPORTED;
    HDESK previous = GetThreadDesktop(GetCurrentThreadId());
    HDESK input = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
    if (!input) return (LONG)GetLastError();
    LONG rc = ERROR_SUCCESS;
    if (!SetThreadDesktop(input)) rc = (LONG)GetLastError();
    Topology *all = calloc(1, sizeof *all);
    if (!all) rc = ERROR_NOT_ENOUGH_MEMORY;
    if (!rc && !wcscmp(action, L"--restore")) {
        rc = restore_backup(backup_file);
    } else if (!rc) {
        rc = query_topology(all, QDC_ALL_PATHS);
        int virtio[MAX_PATHS] = {0};
        UINT32 selected = 0;
        if (!rc) {
            for (UINT32 i = 0; i < all->paths; i++) virtio[i] = virtio_adapter(&all->path[i]);
            describe(all, virtio);
            rc = select_target(all, virtio, &selected);
        }
        if (!rc && !wcscmp(action, L"--apply")) {
            rc = apply_target(&all->path[selected], backup_file);
        }
    }
    free(all);
    if (SetThreadDesktop(previous)) CloseDesktop(input);
    return rc;
}

static LONG enable_privilege(HANDLE token, const WCHAR *name) {
    TOKEN_PRIVILEGES state = {.PrivilegeCount = 1};
    if (!LookupPrivilegeValueW(NULL, name, &state.Privileges[0].Luid)) return (LONG)GetLastError();
    state.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    SetLastError(ERROR_SUCCESS);
    if (!AdjustTokenPrivileges(token, FALSE, &state, 0, NULL, NULL)) return (LONG)GetLastError();
    return (LONG)GetLastError();
}

/* The debug service already runs as SYSTEM; relaunch only this fixed operation. */
static LONG console_child(const WCHAR *action, const WCHAR *backup) {
    HANDLE token = NULL, child_token = NULL;
    LONG rc = ERROR_SUCCESS;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_PRIVILEGES | TOKEN_DUPLICATE, &token))
        return (LONG)GetLastError();
    BYTE user_data[256];
    DWORD bytes = 0;
    if (!GetTokenInformation(token, TokenUser, user_data, sizeof user_data, &bytes))
        rc = (LONG)GetLastError();
    if (!rc && !IsWellKnownSid(((TOKEN_USER *)user_data)->User.Sid, WinLocalSystemSid))
        rc = ERROR_PRIVILEGE_NOT_HELD;
    const WCHAR *privileges[] = {SE_TCB_NAME, SE_ASSIGNPRIMARYTOKEN_NAME, SE_INCREASE_QUOTA_NAME};
    for (unsigned i = 0; !rc && i < sizeof privileges / sizeof *privileges; i++)
        rc = enable_privilege(token, privileges[i]);
    if (!rc && !DuplicateTokenEx(token, MAXIMUM_ALLOWED, NULL, SecurityImpersonation, TokenPrimary, &child_token))
        rc = (LONG)GetLastError();
    DWORD console = WTSGetActiveConsoleSessionId();
    if (!rc && (console == 0xffffffff || !SetTokenInformation(child_token, TokenSessionId, &console, sizeof console)))
        rc = console == 0xffffffff ? ERROR_NO_SUCH_LOGON_SESSION : (LONG)GetLastError();
    WCHAR exe[MAX_PATH], temp[MAX_PATH], output[MAX_PATH] = {0}, command[3 * MAX_PATH + 128];
    DWORD exe_size = GetModuleFileNameW(NULL, exe, MAX_PATH);
    DWORD temp_size = GetTempPathW(MAX_PATH, temp);
    if (!rc && (!exe_size || exe_size >= MAX_PATH || !temp_size || temp_size >= MAX_PATH))
        rc = ERROR_BUFFER_OVERFLOW;
    if (!rc && !GetTempFileNameW(temp, L"wdp", 0, output)) rc = (LONG)GetLastError();
    if (!rc && _snwprintf_s(command, _countof(command), _TRUNCATE, L"\"%ls\" %ls \"%ls\" --result \"%ls\"",
        exe, action, backup, output) < 0) rc = ERROR_BUFFER_OVERFLOW;
    if (!rc) {
        STARTUPINFOW startup = {.cb = sizeof startup, .lpDesktop = L"winsta0\\default"};
        PROCESS_INFORMATION process = {0};
        if (!CreateProcessAsUserW(child_token, exe, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
            NULL, NULL, &startup, &process)) rc = (LONG)GetLastError();
        else {
            DWORD wait = WaitForSingleObject(process.hProcess, 120000);
            DWORD exit_code = ERROR_GEN_FAILURE;
            if (wait == WAIT_OBJECT_0 && GetExitCodeProcess(process.hProcess, &exit_code)) rc = (LONG)exit_code;
            else {
                /* Do not kill a process halfway through a modeset/rollback. */
                rc = ERROR_TIMEOUT;
                wprintf(L"Console operation still running; inspect %ls before retrying.\n", output);
            }
            CloseHandle(process.hThread); CloseHandle(process.hProcess);
        }
    }
    if (output[0]) {
        FILE *log = NULL;
        if (!_wfopen_s(&log, output, L"rb")) {
            char chunk[2048];
            size_t got;
            while ((got = fread(chunk, 1, sizeof chunk, log)) != 0) fwrite(chunk, 1, got, stdout);
            fclose(log);
        }
        if (rc != ERROR_TIMEOUT) DeleteFileW(output);
    }
    if (child_token) CloseHandle(child_token);
    CloseHandle(token);
    return rc;
}

int wmain(int argc, WCHAR **argv) {
    if (argc != 3 && argc != 5) {
        fwprintf(stderr, L"Usage: guest-display.exe --query|--apply|--restore BACKUP_FILE\n");
        return ERROR_INVALID_PARAMETER;
    }
    if (wcscmp(argv[1], L"--query") && wcscmp(argv[1], L"--apply") && wcscmp(argv[1], L"--restore"))
        return ERROR_INVALID_PARAMETER;
    if (wcschr(argv[2], L'"')) return ERROR_INVALID_PARAMETER;
    int child = argc == 5;
    if (child && wcscmp(argv[3], L"--result")) return ERROR_INVALID_PARAMETER;
    FILE *result = NULL;
    if (child && _wfreopen_s(&result, argv[4], L"wb", stdout)) return ERROR_OPEN_FAILED;
    DWORD own = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &own)) return (int)GetLastError();
    LONG rc = own == WTSGetActiveConsoleSessionId() ? run_action(argv[1], argv[2]) :
        child ? ERROR_ACCESS_DENIED : console_child(argv[1], argv[2]);
    wprintf(L"Display operation result=%ld\n", rc);
    return (int)rc;
}
