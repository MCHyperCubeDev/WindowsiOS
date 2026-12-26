#include "disk.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>

static HvDisk disk;
static int failed;
static void *worker(void *opaque) {
    unsigned id = (unsigned)(uintptr_t)opaque;
    unsigned char out[4096], in[4096];
    for (unsigned n = 0; n < 256; n++) {
        memset(out, (id * 31 + n) & 255, sizeof out);
        memcpy(out, &n, sizeof n);
        uint64_t offset = (4ull << 30) + (uint64_t)id * (2u << 20) + (uint64_t)n * sizeof out;
        if (hv_disk_write(&disk, offset, out, sizeof out) ||
            hv_disk_read(&disk, offset, in, sizeof in) || memcmp(in, out, sizeof out))
            __atomic_store_n(&failed, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}
int wmain(int argc, wchar_t **argv) {
    assert(argc == 2);
    wchar_t path[32768];
    assert(swprintf(path, 32768, L"%ls\\disk-中文-%lu.img", argv[1], GetCurrentProcessId()) > 0);
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(file != INVALID_HANDLE_VALUE);
    DWORD bytes;
    assert(DeviceIoControl(file, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &bytes, NULL));
    LARGE_INTEGER size; size.QuadPart = 5ull << 30;
    assert(SetFilePointerEx(file, size, NULL, FILE_BEGIN) && SetEndOfFile(file));
    CloseHandle(file);
    char utf8[131072];
    assert(WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8, sizeof utf8, NULL, NULL));
    assert(!hv_disk_open(&disk, utf8, 0, 0));
    assert(disk.size == 5ull << 30);
    pthread_t threads[8];
    for (unsigned i = 0; i < 8; i++) assert(!pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i));
    for (unsigned i = 0; i < 8; i++) pthread_join(threads[i], NULL);
    assert(!failed && !hv_disk_sync(&disk));
    unsigned char block[512];
    assert(hv_disk_read(&disk, disk.size - 1, block, sizeof block) < 0);
    assert(hv_disk_write(&disk, UINT64_MAX, block, sizeof block) < 0);
    hv_disk_close(&disk);
    assert(!hv_disk_open(&disk, utf8, 0, 1));
    assert(hv_disk_write(&disk, 0, block, sizeof block) < 0);
    assert(!hv_disk_read(&disk, 4ull << 30, block, sizeof block));
    hv_disk_close(&disk);
    puts("PASS: Unicode disk, 5 GiB size, 8 concurrent workers, 2048 offset write/read pairs, boundaries and read-only protection");
    return 0;
}
