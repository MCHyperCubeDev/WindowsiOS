#include "desktop_compat.h"
#include "sys/mman.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

static int error(void) {
    DWORD code = GetLastError();
    errno = code == ERROR_DISK_FULL ? ENOSPC : code == ERROR_ACCESS_DENIED ? EACCES : EIO;
    return -1;
}

static wchar_t *wide_path(const char *path) {
    int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!count) { errno = EINVAL; return NULL; }
    wchar_t *result = malloc((size_t)count * sizeof *result);
    if (!result) { errno = ENOMEM; return NULL; }
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, result, count)) {
        free(result); errno = EINVAL; return NULL;
    }
    return result;
}

int hv_win_open(const char *path, int flags, ...) {
    int mode = 0;
    if (flags & O_CREAT) {
        va_list arguments;
        va_start(arguments, flags);
        mode = va_arg(arguments, int);
        va_end(arguments);
    }
    wchar_t *name = wide_path(path);
    if (!name) return -1;
    int fd = _wopen(name, flags | _O_BINARY | _O_NOINHERIT, mode);
    free(name);
    return fd;
}

static ssize_t file_io(int fd, void *buffer, size_t length, off_t offset, int write) {
    if (offset < 0) { errno = EINVAL; return -1; }
    HANDLE handle = (HANDLE)_get_osfhandle(fd);
    if (handle == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED operation = {0};
    operation.Offset = (DWORD)(uint64_t)offset;
    operation.OffsetHigh = (DWORD)((uint64_t)offset >> 32);
    DWORD transferred = 0, bytes = length > MAXDWORD ? MAXDWORD : (DWORD)length;
    BOOL ok = write ? WriteFile(handle, buffer, bytes, &transferred, &operation)
                    : ReadFile(handle, buffer, bytes, &transferred, &operation);
    if (!ok) {
        if (!write && GetLastError() == ERROR_HANDLE_EOF) return 0;
        return error();
    }
    return (ssize_t)transferred;
}

ssize_t hv_win_pread(int fd, void *buffer, size_t length, off_t offset) {
    return file_io(fd, buffer, length, offset, 0);
}
ssize_t hv_win_pwrite(int fd, const void *buffer, size_t length, off_t offset) {
    return file_io(fd, (void *)buffer, length, offset, 1);
}
int hv_win_ftruncate(int fd, off_t size) {
    int result = _chsize_s(fd, size);
    if (result) { errno = result; return -1; }
    return 0;
}
int hv_win_fsync(int fd) { return _commit(fd); }

static DWORD page_access(int protection) {
    if (protection & PROT_EXEC)
        return protection & PROT_WRITE ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    return protection & PROT_WRITE ? PAGE_READWRITE : PAGE_READONLY;
}

void *mmap(void *address, size_t size, int protection, int flags, int fd, off_t offset) {
    void *result;
    if (!size || offset < 0) { errno = EINVAL; return MAP_FAILED; }
    if (flags & MAP_ANON) {
        result = VirtualAlloc(address, size, MEM_RESERVE | MEM_COMMIT, page_access(protection));
    } else {
        HANDLE file = (HANDLE)_get_osfhandle(fd);
        DWORD protect = flags & MAP_PRIVATE ? PAGE_WRITECOPY : page_access(protection);
        HANDLE mapping = CreateFileMappingW(file, NULL, protect, 0, 0, NULL);
        if (!mapping) { error(); return MAP_FAILED; }
        DWORD access = flags & MAP_PRIVATE ? FILE_MAP_COPY :
            protection & PROT_WRITE ? FILE_MAP_WRITE : FILE_MAP_READ;
        result = MapViewOfFileEx(mapping, access, (DWORD)((uint64_t)offset >> 32), (DWORD)offset, size, address);
        CloseHandle(mapping);
    }
    if (!result) { error(); return MAP_FAILED; }
    return result;
}
int munmap(void *address, size_t size) {
    (void)size;
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery(address, &info, sizeof info)) return error();
    BOOL ok = info.Type == MEM_MAPPED ? UnmapViewOfFile(address) : VirtualFree(address, 0, MEM_RELEASE);
    return ok ? 0 : error();
}
int mprotect(void *address, size_t size, int protection) {
    DWORD prior;
    return VirtualProtect(address, size, page_access(protection), &prior) ? 0 : error();
}
int msync(void *address, size_t size, int flags) {
    (void)flags;
    return FlushViewOfFile(address, size) ? 0 : error();
}
