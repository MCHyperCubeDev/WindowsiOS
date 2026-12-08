#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <dwmapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <math.h>
#include <errno.h>
#if defined(_M_ARM64)
#include <arm64_neon.h>
#define ARCH "arm64"
#else
#include <emmintrin.h>
#define ARCH "x64"
#endif

#define MIB (1024u * 1024u)
#define MEMORY_BYTES (32u * MIB)
#define FILE_BYTES (8u * MIB)
#define CHUNK_BYTES MIB
#define SEED UINT64_C(0x123456789abcdef0)

typedef uint64_t (*Kernel)(uint64_t);
typedef struct {
    const char *name, *unit;
    Kernel run;
    uint64_t initial, maximum;
    double work_per_iteration, scale;
    int latency, nondeterministic, fixed;
} Bench;

static LARGE_INTEGER frequency;
static uint64_t *source, *destination;
static uint32_t *chase, *pages;
static HANDLE cached_file = INVALID_HANDLE_VALUE, direct_file = INVALID_HANDLE_VALUE;
static wchar_t scratch[MAX_PATH];
static volatile LONG64 atomic_value;
static int thread_count;

static void fail(const char *stage) {
    fprintf(stderr, "%s failed: Windows error %lu\n", stage, GetLastError());
    exit(1);
}
static double seconds(LARGE_INTEGER a, LARGE_INTEGER b) {
    return (double)(b.QuadPart - a.QuadPart) / (double)frequency.QuadPart;
}
static uint64_t cpu_time(void) {
    FILETIME created, exited, kernel, user;
    ULARGE_INTEGER k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) fail("GetProcessTimes");
    k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
    u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
    return k.QuadPart + u.QuadPart;
}
static uint64_t rotate(uint64_t x, unsigned bits) {
    return (x << bits) | (x >> (64 - bits));
}
__declspec(noinline) static uint64_t integer_dependency(uint64_t n) {
    uint64_t x = SEED;
    for (uint64_t i = 0; i < n; i++)
        x = rotate(x * UINT64_C(0x5851f42d4c957f2d) + i, 17) ^ UINT64_C(0x14057b7ef767814f);
    return x;
}
__declspec(noinline) static uint64_t integer_parallel(uint64_t n) {
    uint64_t a = SEED, b = SEED + 1, c = SEED + 2, d = SEED + 3;
    for (uint64_t i = 0; i < n; i++) {
        a = rotate(a * 33 + i, 7);
        b = rotate(b * 65 + i, 13);
        c = rotate(c * 129 + i, 19);
        d = rotate(d * 257 + i, 23);
    }
    return a ^ b ^ c ^ d;
}
__declspec(noinline) static uint64_t floating_point(uint64_t n) {
    double a = 1.1, b = 1.2, c = 1.3, d = 1.4;
    for (uint64_t i = 0; i < n; i++) {
        a = a * 1.000000001 + 0.0000001;
        b = b * 1.000000002 + 0.0000002;
        c = c * 1.000000003 + 0.0000003;
        d = d * 1.000000004 + 0.0000004;
    }
    double value = a + b + c + d;
    uint64_t bits;
    if (!isfinite(value)) fail("floating point result");
    memcpy(&bits, &value, sizeof bits);
    return bits;
}
__declspec(noinline) static uint64_t simd_float(uint64_t n) {
    float output[4];
#if defined(_M_ARM64)
    float32x4_t a = vdupq_n_f32(1.1f), b = vdupq_n_f32(1.2f);
    float32x4_t c = vdupq_n_f32(1.3f), d = vdupq_n_f32(1.4f);
    float32x4_t mul = vdupq_n_f32(1.000001f), add = vdupq_n_f32(0.000001f);
    for (uint64_t i = 0; i < n; i++) {
        a = vaddq_f32(vmulq_f32(a, mul), add);
        b = vaddq_f32(vmulq_f32(b, mul), add);
        c = vaddq_f32(vmulq_f32(c, mul), add);
        d = vaddq_f32(vmulq_f32(d, mul), add);
    }
    vst1q_f32(output, vaddq_f32(vaddq_f32(a, b), vaddq_f32(c, d)));
#else
    __m128 a = _mm_set1_ps(1.1f), b = _mm_set1_ps(1.2f);
    __m128 c = _mm_set1_ps(1.3f), d = _mm_set1_ps(1.4f);
    __m128 mul = _mm_set1_ps(1.000001f), add = _mm_set1_ps(0.000001f);
    for (uint64_t i = 0; i < n; i++) {
        a = _mm_add_ps(_mm_mul_ps(a, mul), add);
        b = _mm_add_ps(_mm_mul_ps(b, mul), add);
        c = _mm_add_ps(_mm_mul_ps(c, mul), add);
        d = _mm_add_ps(_mm_mul_ps(d, mul), add);
    }
    _mm_storeu_ps(output, _mm_add_ps(_mm_add_ps(a, b), _mm_add_ps(c, d)));
#endif
    uint64_t result = 0;
    for (int j = 0; j < 4; j++) {
        uint32_t bits;
        if (!isfinite(output[j])) fail("SIMD result");
        memcpy(&bits, &output[j], sizeof bits);
        result = rotate(result, 9) ^ bits;
    }
    return result;
}
static uint64_t memory_read(uint64_t n, size_t bytes) {
    uint64_t sum = 0;
    for (uint64_t pass = 0; pass < n; pass++)
        for (size_t j = 0; j < bytes / sizeof *source; j++) sum += source[j];
    return sum;
}
__declspec(noinline) static uint64_t cache_read(uint64_t n) { return memory_read(n, 256 * 1024); }
__declspec(noinline) static uint64_t ram_read(uint64_t n) { return memory_read(n, MEMORY_BYTES); }
__declspec(noinline) static uint64_t ram_copy(uint64_t n) {
    uint64_t result = 0;
    for (uint64_t i = 0; i < n; i++) {
        memcpy(destination, source, MEMORY_BYTES);
        result += destination[i % (MEMORY_BYTES / sizeof *destination)];
    }
    return result;
}
__declspec(noinline) static uint64_t pointer_chase(uint64_t n) {
    uint32_t at = 0;
    for (uint64_t i = 0; i < n; i++) at = chase[at];
    return at;
}
__declspec(noinline) static uint64_t page_chase(uint64_t n) {
    uint32_t at = 0;
    for (uint64_t i = 0; i < n; i++) at = pages[at];
    return at;
}
__declspec(noinline) static uint64_t timer_read(uint64_t n) {
    uint64_t sum = 0;
    LARGE_INTEGER t;
    for (uint64_t i = 0; i < n; i++) { QueryPerformanceCounter(&t); sum += (uint64_t)t.QuadPart; }
    return sum;
}
__declspec(noinline) static uint64_t atomics(uint64_t n) {
    atomic_value = 0;
    for (uint64_t i = 0; i < n; i++) InterlockedIncrement64(&atomic_value);
    return (uint64_t)atomic_value;
}
typedef struct { HANDLE start; uint64_t count, result; } CpuWorker;
static DWORD WINAPI cpu_worker(void *argument) {
    CpuWorker *worker = argument;
    if (WaitForSingleObject(worker->start, INFINITE) != WAIT_OBJECT_0) fail("worker start");
    worker->result = integer_dependency(worker->count);
    return 0;
}
static uint64_t parallel_cpu(uint64_t n) {
    CpuWorker workers[8] = {0};
    HANDLE handles[8];
    HANDLE start = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!start) fail("CPU start event");
    for (int i = 0; i < thread_count; i++) {
        workers[i].start = start; workers[i].count = n;
        handles[i] = CreateThread(NULL, 0, cpu_worker, &workers[i], 0, NULL);
        if (!handles[i]) fail("CPU thread");
    }
    if (!SetEvent(start)) fail("CPU start");
    if (WaitForMultipleObjects((DWORD)thread_count, handles, TRUE, 30000) != WAIT_OBJECT_0)
        fail("CPU worker completion");
    uint64_t result = 0;
    for (int i = 0; i < thread_count; i++) {
        if (i && workers[i].result != workers[0].result) fail("worker result mismatch");
        result += workers[i].result;
        CloseHandle(handles[i]);
    }
    CloseHandle(start);
    return result;
}
static uint64_t cpu_one(uint64_t n) { thread_count = 1; return parallel_cpu(n); }
static uint64_t cpu_two(uint64_t n) { thread_count = 2; return parallel_cpu(n); }
static uint64_t cpu_four(uint64_t n) { thread_count = 4; return parallel_cpu(n); }
typedef struct { HANDLE request, reply; uint64_t n; } Ping;
static DWORD WINAPI ping_worker(void *argument) {
    Ping *ping = argument;
    for (uint64_t i = 0; i < ping->n; i++) {
        if (WaitForSingleObject(ping->request, 30000) != WAIT_OBJECT_0) fail("ping request");
        if (!SetEvent(ping->reply)) fail("ping reply");
    }
    return 0;
}
static uint64_t event_pingpong(uint64_t n) {
    Ping ping = {CreateEventW(NULL, FALSE, FALSE, NULL), CreateEventW(NULL, FALSE, FALSE, NULL), n};
    if (!ping.request || !ping.reply) fail("ping events");
    HANDLE thread = CreateThread(NULL, 0, ping_worker, &ping, 0, NULL);
    if (!thread) fail("ping thread");
    for (uint64_t i = 0; i < n; i++) {
        if (!SetEvent(ping.request)) fail("ping signal");
        if (WaitForSingleObject(ping.reply, 30000) != WAIT_OBJECT_0) fail("ping response");
    }
    if (WaitForSingleObject(thread, 30000) != WAIT_OBJECT_0) fail("ping completion");
    CloseHandle(thread); CloseHandle(ping.request); CloseHandle(ping.reply);
    return n;
}
static uint64_t sleep_one(uint64_t n) { for (uint64_t i = 0; i < n; i++) Sleep(1); return n; }
static uint64_t sleep_ten(uint64_t n) { for (uint64_t i = 0; i < n; i++) Sleep(10); return n; }
static uint64_t process_spawn(uint64_t n) {
    wchar_t executable[MAX_PATH], command[MAX_PATH + 32];
    if (!GetModuleFileNameW(NULL, executable, MAX_PATH)) fail("self path");
    for (uint64_t i = 0; i < n; i++) {
        STARTUPINFOW startup = {0}; PROCESS_INFORMATION process = {0}; DWORD code;
        startup.cb = sizeof startup;
        _snwprintf_s(command, _countof(command), _TRUNCATE, L"\"%s\" --child", executable);
        if (!CreateProcessW(executable, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
            NULL, NULL, &startup, &process)) fail("process creation");
        if (WaitForSingleObject(process.hProcess, 30000) != WAIT_OBJECT_0) fail("process wait");
        if (!GetExitCodeProcess(process.hProcess, &code) || code != 0) fail("child exit");
        CloseHandle(process.hThread); CloseHandle(process.hProcess);
    }
    return n;
}
static void seek_file(HANDLE file, uint64_t offset) {
    LARGE_INTEGER position; position.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx(file, position, NULL, FILE_BEGIN)) fail("file seek");
}
static uint64_t file_read(uint64_t n, HANDLE file) {
    uint64_t sum = 0;
    for (uint64_t pass = 0; pass < n; pass++) {
        seek_file(file, 0);
        for (unsigned part = 0; part < FILE_BYTES / CHUNK_BYTES; part++) {
            DWORD got = 0;
            if (!ReadFile(file, destination, CHUNK_BYTES, &got, NULL) || got != CHUNK_BYTES)
                fail("file read");
            if (destination[0] != source[0] ||
                destination[CHUNK_BYTES / sizeof *destination - 1] != source[CHUNK_BYTES / sizeof *source - 1])
                fail("file data verification");
            sum += destination[0];
        }
    }
    return sum;
}
static uint64_t cached_read(uint64_t n) { return file_read(n, cached_file); }
static uint64_t direct_read(uint64_t n) { return file_read(n, direct_file); }
static uint64_t flush_write(uint64_t n) {
    for (uint64_t i = 0; i < n; i++) {
        DWORD written;
        seek_file(cached_file, (i * 4096) % FILE_BYTES);
        if (!WriteFile(cached_file, source, 4096, &written, NULL) || written != 4096)
            fail("4K write");
        if (!FlushFileBuffers(cached_file)) fail("file flush");
    }
    return n;
}

static const Bench benches[] = {
    {"integer_dependency", "Miter/s", integer_dependency, 4096, 8000000, 1, 1e-6, 0, 0, 0},
    {"integer_independent", "Miter/s", integer_parallel, 4096, 8000000, 1, 1e-6, 0, 0, 0},
    {"float64", "MFLOP/s", floating_point, 4096, 8000000, 8, 1e-6, 0, 0, 0},
    {"simd_float32", "MFLOP/s", simd_float, 4096, 8000000, 32, 1e-6, 0, 0, 0},
    {"cache_read_256k", "MiB/s", cache_read, 1, 1024, 256 * 1024, 1.0 / MIB, 0, 0, 0},
    {"memory_read_32m", "MiB/s", ram_read, 1, 8, MEMORY_BYTES, 1.0 / MIB, 0, 0, 0},
    {"memory_copy_32m", "MiB/s", ram_copy, 1, 8, MEMORY_BYTES, 1.0 / MIB, 0, 0, 0},
    {"pointer_chase_4m", "ns/access", pointer_chase, 4096, 2000000, 1, 1e9, 1, 0, 0},
    {"page_chase_32m", "ns/access", page_chase, 4096, 1000000, 1, 1e9, 1, 0, 0},
    {"qpc_read", "ns/call", timer_read, 128, 1000000, 1, 1e9, 1, 1, 0},
    {"atomic_single", "Mop/s", atomics, 4096, 2000000, 1, 1e-6, 0, 0, 0},
    {"cpu_threads_1", "Miter/s", cpu_one, 4096, 8000000, 1, 1e-6, 0, 0, 0},
    {"cpu_threads_2", "Miter/s", cpu_two, 4096, 8000000, 2, 1e-6, 0, 0, 0},
    {"cpu_threads_4", "Miter/s", cpu_four, 4096, 8000000, 4, 1e-6, 0, 0, 0},
    {"event_pingpong", "ms/roundtrip", event_pingpong, 4, 512, 1, 1000, 1, 0, 0},
    {"sleep_1ms", "ms/call", sleep_one, 4, 4, 1, 1000, 1, 0, 1},
    {"sleep_10ms", "ms/call", sleep_ten, 4, 4, 1, 1000, 1, 0, 1},
    {"process_spawn", "ms/process", process_spawn, 2, 2, 1, 1000, 1, 0, 1},
    {"file_cached_read_8m", "MiB/s", cached_read, 1, 8, FILE_BYTES, 1.0 / MIB, 0, 0, 0},
    {"file_direct_read_8m", "MiB/s", direct_read, 1, 8, FILE_BYTES, 1.0 / MIB, 0, 0, 0},
    {"file_write_flush_4k", "ms/write+flush", flush_write, 1, 64, 1, 1000, 1, 0, 0},
};

static void make_cycle(uint32_t *buffer, uint32_t count, uint32_t stride) {
    uint32_t *order = malloc((size_t)count * sizeof *order);
    uint32_t random = 0x12345678;
    if (!order) fail("cycle allocation");
    for (uint32_t i = 0; i < count; i++) order[i] = i;
    for (uint32_t i = count - 1; i > 0; i--) {
        random ^= random << 13; random ^= random >> 17; random ^= random << 5;
        uint32_t j = random % (i + 1), swap = order[i];
        order[i] = order[j]; order[j] = swap;
    }
    for (uint32_t i = 0; i < count; i++)
        buffer[order[i] * stride] = order[(i + 1) % count] * stride;
    free(order);
}
static void prepare(const char *name, const wchar_t *workdir) {
    if (strstr(name, "read_") || strstr(name, "copy_") || strstr(name, "file_")) {
        source = VirtualAlloc(NULL, MEMORY_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        destination = VirtualAlloc(NULL, MEMORY_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!source || !destination) fail("memory allocation");
        for (size_t i = 0; i < MEMORY_BYTES / sizeof *source; i++) {
            source[i] = (uint64_t)i * 37 + 11;
            destination[i] = ~source[i];
        }
    }
    if (strstr(name, "chase_")) {
        uint32_t bytes = !strcmp(name, "page_chase_32m") ? MEMORY_BYTES : 4 * MIB;
        uint32_t stride = !strcmp(name, "page_chase_32m") ? 4096 / 4 : 64 / 4;
        uint32_t *buffer = VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!buffer) fail("pointer allocation");
        memset(buffer, 0, bytes);
        make_cycle(buffer, bytes / sizeof *buffer / stride, stride);
        if (stride == 16) chase = buffer; else pages = buffer;
    }
    if (!strncmp(name, "file_", 5)) {
        if (!CreateDirectoryW(workdir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) fail("scratch directory");
        if (!GetTempFileNameW(workdir, L"WVB", 0, scratch)) fail("scratch name");
        cached_file = CreateFileW(scratch, GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        if (cached_file == INVALID_HANDLE_VALUE) fail("scratch open");
        for (unsigned i = 0; i < FILE_BYTES / CHUNK_BYTES; i++) {
            DWORD written;
            if (!WriteFile(cached_file, source, CHUNK_BYTES, &written, NULL) || written != CHUNK_BYTES)
                fail("scratch initialization");
        }
        if (!FlushFileBuffers(cached_file)) fail("scratch preparation flush");
        if (!strcmp(name, "file_direct_read_8m")) {
            direct_file = CreateFileW(scratch, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
                FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
            if (direct_file == INVALID_HANDLE_VALUE) fail("unbuffered open");
            FILE_STORAGE_INFO storage = {0};
            if (!GetFileInformationByHandleEx(direct_file, FileStorageInfo, &storage, sizeof storage))
                fail("storage alignment query");
            DWORD alignment = storage.PhysicalBytesPerSectorForPerformance;
            if (storage.LogicalBytesPerSector > alignment) alignment = storage.LogicalBytesPerSector;
            if (!alignment || alignment > 65536 || CHUNK_BYTES % alignment ||
                (uintptr_t)destination % alignment) fail("unbuffered alignment");
        }
    }
}
static void cleanup(void) {
    if (direct_file != INVALID_HANDLE_VALUE) CloseHandle(direct_file);
    if (cached_file != INVALID_HANDLE_VALUE) CloseHandle(cached_file);
    cached_file = direct_file = INVALID_HANDLE_VALUE;
    if (source) VirtualFree(source, 0, MEM_RELEASE);
    if (destination) VirtualFree(destination, 0, MEM_RELEASE);
    if (chase) VirtualFree(chase, 0, MEM_RELEASE);
    if (pages) VirtualFree(pages, 0, MEM_RELEASE);
    source = destination = NULL; chase = pages = NULL;
}
static void run_bench(const Bench *bench, unsigned rounds, unsigned target_ms, const wchar_t *workdir) {
    prepare(bench->name, workdir);
    uint64_t n = bench->initial, expected;
    for (unsigned attempt = 0;; attempt++) {
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        expected = bench->run(n);
        QueryPerformanceCounter(&end);
        double ms = seconds(start, end) * 1000;
        if (bench->fixed || ms >= target_ms || n >= bench->maximum || attempt >= 5) break;
        double multiple = ms > 0 ? target_ms / ms : 16;
        if (multiple > 16) multiple = 16;
        if (multiple < 2) multiple = 2;
        uint64_t next = (uint64_t)((double)n * multiple);
        n = next < bench->maximum ? next : bench->maximum;
    }
    for (unsigned round = 0; round < rounds; round++) {
        uint64_t cpu_start = cpu_time(), tick_start = GetTickCount64();
        LARGE_INTEGER start, end;
        QueryPerformanceCounter(&start);
        uint64_t checksum = bench->run(n);
        QueryPerformanceCounter(&end);
        uint64_t ticks = GetTickCount64() - tick_start, cpu = cpu_time() - cpu_start;
        double elapsed = seconds(start, end), work = (double)n * bench->work_per_iteration;
        if (elapsed <= 0) fail("nonpositive elapsed time");
        int valid = bench->nondeterministic || checksum == expected;
        double value = bench->latency ? elapsed * bench->scale / work : work * bench->scale / elapsed;
        printf("{\"type\":\"sample\",\"case\":\"%s\",\"round\":%u,\"iterations\":%llu,"
            "\"work_units\":%.0f,\"seconds\":%.9f,\"guest_tick_ms\":%llu,\"process_cpu_ms\":%.4f,"
            "\"value\":%.6f,\"unit\":\"%s\",\"higher_is_better\":%s,\"checksum\":\"%016llx\",\"valid\":%s}\n",
            bench->name, round + 1, (unsigned long long)n, work, elapsed,
            (unsigned long long)ticks, (double)cpu / 10000, value, bench->unit,
            bench->latency ? "false" : "true", (unsigned long long)checksum, valid ? "true" : "false");
        fflush(stdout);
        if (!valid) fail("checksum changed");
    }
    if (!strcmp(bench->name, "memory_copy_32m") && memcmp(source, destination, MEMORY_BYTES))
        fail("copy verification");
    cleanup();
}

static BOOL is_settings_process(HWND window) {
    DWORD id; wchar_t path[MAX_PATH]; DWORD length = MAX_PATH;
    GetWindowThreadProcessId(window, &id);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
    if (!process) return FALSE;
    BOOL queried = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);
    if (!queried) return FALSE;
    wchar_t *name = wcsrchr(path, L'\\');
    return _wcsicmp(name ? name + 1 : path, L"SystemSettings.exe") == 0;
}
static BOOL CALLBACK settings_child(HWND window, LPARAM parameter) {
    if (!is_settings_process(window)) return TRUE;
    *(BOOL *)parameter = TRUE;
    return FALSE;
}
static BOOL CALLBACK settings_window(HWND window, LPARAM parameter) {
    if (!IsWindowVisible(window)) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && cloaked)
        return TRUE;
    wchar_t title[256]; GetWindowTextW(window, title, _countof(title));
    BOOL found = is_settings_process(window) || !wcscmp(title, L"Settings") || !wcscmp(title, L"\x8bbe\x7f6e");
    if (!found) EnumChildWindows(window, settings_child, (LPARAM)&found);
    if (!found) return TRUE;
    *(HWND *)parameter = window;
    return FALSE;
}
static HWND find_settings(void) {
    HWND window = NULL; EnumWindows(settings_window, (LPARAM)&window); return window;
}
static void settings_launch(void) {
    DWORD session;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0) {
        fprintf(stderr, "Settings requires a logged-in user session; use agent shell=interactive.\n");
        exit(2);
    }
    HWND previous = find_settings();
    if (previous) {
        PostMessageW(previous, WM_CLOSE, 0, 0);
        ULONGLONG deadline = GetTickCount64() + 15000;
        while (find_settings() && GetTickCount64() < deadline) Sleep(100);
        if (find_settings()) fail("closing existing Settings");
        Sleep(1000);
    }
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    SHELLEXECUTEINFOW launch = {0};
    launch.cbSize = sizeof launch;
    launch.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    launch.lpFile = L"ms-settings:"; launch.nShow = SW_SHOWNORMAL;
    LARGE_INTEGER start, dispatched, visible, ready;
    QueryPerformanceCounter(&start);
    if (!ShellExecuteExW(&launch)) fail("Settings activation");
    QueryPerformanceCounter(&dispatched);
    HWND window = NULL; unsigned responses = 0;
    double first_visible = -1, first_ready = -1;
    for (;;) {
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (seconds(start, now) > 60) break;
        window = find_settings();
        if (window) {
            if (first_visible < 0) { QueryPerformanceCounter(&visible); first_visible = seconds(start, visible); }
            DWORD_PTR result;
            if (SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT, 100, &result)) {
                QueryPerformanceCounter(&ready);
                if (first_ready < 0) first_ready = seconds(start, ready);
                if (++responses >= 3) break;
            } else responses = 0;
        } else responses = 0;
        Sleep(100);
    }
    LARGE_INTEGER end; QueryPerformanceCounter(&end);
    printf("{\"type\":\"sample\",\"case\":\"settings_launch\",\"round\":1,\"iterations\":1,"
        "\"work_units\":1,\"seconds\":%.9f,\"value\":%.6f,\"unit\":\"ms/window_response\","
        "\"higher_is_better\":false,\"valid\":%s,\"launch_dispatch_seconds\":%.6f,"
        "\"visible_seconds\":%.6f,\"first_response_seconds\":%.6f,\"session_id\":%lu,"
        "\"closed_existing_window\":%s,\"content_ready_measured\":false}\n",
        seconds(start, end), seconds(start, end) * 1000, responses >= 3 ? "true" : "false",
        seconds(start, dispatched), first_visible, first_ready, session, previous ? "true" : "false");
    CoUninitialize();
    if (responses < 3) exit(1);
}
static int self_test(void) {
    volatile uint64_t reference = SEED;
    for (uint64_t i = 0; i < 257; i++)
        reference = rotate(reference * UINT64_C(0x5851f42d4c957f2d) + i, 17) ^ UINT64_C(0x14057b7ef767814f);
    if (integer_dependency(257) != reference || atomics(257) != 257) return 1;
    thread_count = 2;
    if (parallel_cpu(257) != reference * 2) return 1;
    if (event_pingpong(4) != 4) return 1;
    uint32_t cycle[1024] = {0}; make_cycle(cycle, 64, 16);
    uint32_t at = 0; unsigned char seen[64] = {0};
    for (unsigned i = 0; i < 64; i++) {
        if (at >= 1024 || at % 16 || seen[at / 16]++) return 1;
        at = cycle[at];
    }
    if (at != 0 || !floating_point(16) || !simd_float(16)) return 1;
    puts("{\"type\":\"self_test\",\"valid\":true}");
    return 0;
}
static unsigned parse_number(const wchar_t *text, unsigned minimum, unsigned maximum) {
    wchar_t *end; errno = 0;
    unsigned long value = wcstoul(text, &end, 10);
    if (errno || !*text || *end || value < minimum || value > maximum) {
        fprintf(stderr, "Invalid numeric argument\n"); exit(2);
    }
    return (unsigned)value;
}
int wmain(int argc, wchar_t **argv) {
    const wchar_t *selected = L"all", *workdir = NULL;
    wchar_t default_work[MAX_PATH]; unsigned rounds = 3, target_ms = 150;
    if (!QueryPerformanceFrequency(&frequency) || !frequency.QuadPart) fail("QPC frequency");
    if (argc == 2 && !wcscmp(argv[1], L"--child")) return 0;
    if (argc == 2 && !wcscmp(argv[1], L"--self-test")) return self_test();
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--list")) {
            for (size_t j = 0; j < _countof(benches); j++) puts(benches[j].name);
            puts("settings_launch"); return 0;
        } else if (!wcscmp(argv[i], L"--case") && i + 1 < argc) selected = argv[++i];
        else if (!wcscmp(argv[i], L"--rounds") && i + 1 < argc) rounds = parse_number(argv[++i], 1, 9);
        else if (!wcscmp(argv[i], L"--target-ms") && i + 1 < argc) target_ms = parse_number(argv[++i], 5, 1000);
        else if (!wcscmp(argv[i], L"--work-dir") && i + 1 < argc) workdir = argv[++i];
        else {
            fprintf(stderr, "Usage: winanvm-bench --case NAME|all --rounds 1..9 --target-ms 5..1000 [--work-dir DIR]\n");
            return 2;
        }
    }
    if (!workdir) {
        wchar_t temp[MAX_PATH];
        DWORD length = GetTempPathW(MAX_PATH, temp);
        if (!length || length > MAX_PATH - 32) fail("temp path");
        _snwprintf_s(default_work, _countof(default_work), _TRUNCATE, L"%sWinanVMBench", temp);
        workdir = default_work;
    }
    if (wcslen(workdir) > MAX_PATH - 32) { fprintf(stderr, "Work directory too long\n"); return 2; }
    MEMORYSTATUSEX memory = {sizeof memory}; SYSTEM_INFO system;
    GlobalMemoryStatusEx(&memory); GetSystemInfo(&system);
    printf("{\"type\":\"metadata\",\"schema\":1,\"architecture\":\"%s\",\"logical_processors\":%lu,"
        "\"available_memory_bytes\":%llu,\"qpc_hz\":%lld,\"rounds\":%u,\"target_ms\":%u,"
        "\"timing_scope\":\"guest_QPC\",\"cpu_threads_include_creation\":true}\n",
        ARCH, system.dwNumberOfProcessors, (unsigned long long)memory.ullAvailPhys,
        (long long)frequency.QuadPart, rounds, target_ms);
    fflush(stdout);
    if (!wcscmp(selected, L"settings_launch")) { settings_launch(); return 0; }
    int matched = 0;
    for (size_t i = 0; i < _countof(benches); i++) {
        wchar_t name[64]; size_t converted;
        mbstowcs_s(&converted, name, _countof(name), benches[i].name, _TRUNCATE);
        if (wcscmp(selected, L"all") && wcscmp(selected, name)) continue;
        matched = 1; run_bench(&benches[i], rounds, target_ms, workdir);
    }
    if (!matched) { fprintf(stderr, "Unknown benchmark case\n"); return 2; }
    return 0;
}
