#include "npt_platform_win32.h"
#include <errno.h>
#include "util/anon_file.h"
#include "npt_com.h"

static SRWLOCK event_lock = SRWLOCK_INIT;
enum handle_kind { HANDLE_EVENT, HANDLE_SHM, HANDLE_TEXTURE };
static struct {
    HANDLE handle;
    void *owner;
    bool nt_handle;
    unsigned generation;
    enum handle_kind kind;
    uint64_t size;
} events[8192];
static const unsigned event_base = 1u << 28;

static int handle_insert(HANDLE handle, void *owner, bool nt_handle, enum handle_kind kind, uint64_t size)
{
    AcquireSRWLockExclusive(&event_lock);
    for (unsigned i = 0; i < 8192; i++) {
        if (!events[i].handle && events[i].generation < 200000) {
            unsigned generation = ++events[i].generation;
            events[i].handle = handle;
            events[i].owner = owner;
            events[i].nt_handle = nt_handle;
            events[i].kind = kind;
            events[i].size = size;
            ReleaseSRWLockExclusive(&event_lock);
            return (int)(event_base + generation * 8192 + i);
        }
    }
    ReleaseSRWLockExclusive(&event_lock);
    if (nt_handle) CloseHandle(handle);
    if (owner) npt_com_release(owner);
    errno = EMFILE;
    return -1;
}

int npt_win32_event_create(void)
{
    HANDLE handle = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!handle) { errno = ENOMEM; return -1; }
    return handle_insert(handle, NULL, true, HANDLE_EVENT, 0);
}

void *npt_win32_event_handle(int fd)
{
    if (fd < 0 || (unsigned)fd < event_base) return NULL;
    unsigned key = (unsigned)fd - event_base, slot = key % 8192;
    AcquireSRWLockShared(&event_lock);
    HANDLE handle = events[slot].generation == key / 8192 && events[slot].kind == HANDLE_EVENT
                        ? events[slot].handle : NULL;
    ReleaseSRWLockShared(&event_lock);
    return handle;
}

unsigned npt_win32_descriptor_count(void)
{
    unsigned count = 0;
    AcquireSRWLockShared(&event_lock);
    for (unsigned i = 0; i < 8192; i++) count += events[i].handle != NULL;
    ReleaseSRWLockShared(&event_lock);
    return count;
}

void npt_win32_event_close(int fd)
{
    npt_win32_fd_close(fd);
}

void npt_win32_fd_close(int fd)
{
    if (fd < 0) return;
    if ((unsigned)fd < event_base) { _close(fd); return; }
    unsigned key = (unsigned)fd - event_base, slot = key % 8192;
    AcquireSRWLockExclusive(&event_lock);
    HANDLE handle = events[slot].generation == key / 8192 ? events[slot].handle : NULL;
    void *owner = handle ? events[slot].owner : NULL;
    bool nt_handle = handle && events[slot].nt_handle;
    if (handle) events[slot].handle = NULL;
    ReleaseSRWLockExclusive(&event_lock);
    if (nt_handle) CloseHandle(handle);
    if (owner) npt_com_release(owner);
}

int npt_win32_event_dup(int fd)
{
    return npt_win32_fd_dup(fd);
}

int npt_win32_fd_dup(int fd)
{
    if (fd < 0) return -1;
    if ((unsigned)fd < event_base) return _dup(fd);
    unsigned key = (unsigned)fd - event_base, slot = key % 8192;
    AcquireSRWLockShared(&event_lock);
    HANDLE handle = events[slot].generation == key / 8192 ? events[slot].handle : NULL;
    void *owner = handle ? events[slot].owner : NULL;
    bool nt_handle = handle && events[slot].nt_handle;
    enum handle_kind kind = events[slot].kind;
    uint64_t size = events[slot].size;
    if (owner) npt_com_add_ref(owner);
    HANDLE copy = NULL;
    bool duplicated = handle && (!nt_handle || DuplicateHandle(GetCurrentProcess(), handle,
                         GetCurrentProcess(), &copy, 0, FALSE, DUPLICATE_SAME_ACCESS));
    if (!nt_handle) copy = handle;
    ReleaseSRWLockShared(&event_lock);
    if (!duplicated) {
        if (owner) npt_com_release(owner);
        errno = EBADF;
        return -1;
    }
    return handle_insert(copy, owner, nt_handle, kind, size);
}

int npt_win32_shared_register(void *handle, void *owner, bool nt_handle)
{
    if (!handle || !owner) return -1;
    npt_com_add_ref(owner);
    return handle_insert(handle, owner, nt_handle, HANDLE_TEXTURE, 0);
}

void *npt_win32_shared_handle(int fd, bool *nt_handle)
{
    if (fd < 0 || (unsigned)fd < event_base) return NULL;
    unsigned key = (unsigned)fd - event_base, slot = key % 8192;
    AcquireSRWLockShared(&event_lock);
    HANDLE handle = events[slot].generation == key / 8192 && events[slot].kind == HANDLE_TEXTURE
                        ? events[slot].handle : NULL;
    if (nt_handle) *nt_handle = handle && events[slot].nt_handle;
    ReleaseSRWLockShared(&event_lock);
    return handle;
}

int npt_win32_event_wait(int fd, int timeout_ms)
{
    if (fd < 0) return -1;
    DWORD result = WaitForSingleObject(npt_win32_event_handle(fd),
                                      timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
    return result == WAIT_TIMEOUT ? 0 : result == WAIT_OBJECT_0 ? 1 : -1;
}

bool npt_win32_event_drain(int fd)
{
    HANDLE event = npt_win32_event_handle(fd);
    if (!event || WaitForSingleObject(event, 0) != WAIT_OBJECT_0) return false;
    return ResetEvent(event) != 0;
}

int os_create_anonymous_file(off_t size, const char *debug_name)
{
    (void)debug_name;
    if (size <= 0) { errno = EINVAL; return -1; }
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
        (DWORD)((uint64_t)size >> 32), (DWORD)size, NULL);
    if (!section) { errno = ENOMEM; return -1; }
    return handle_insert(section, NULL, true, HANDLE_SHM, (uint64_t)size);
}

void *npt_win32_mmap(void *address, size_t length, int protection, int flags, int fd, intptr_t offset)
{
    if (fd < 0 || (unsigned)fd < event_base)
        return mmap(address, length, protection, flags, fd, offset);
    unsigned key = (unsigned)fd - event_base, slot = key % 8192;
    AcquireSRWLockShared(&event_lock);
    bool valid = events[slot].generation == key / 8192 && events[slot].kind == HANDLE_SHM &&
        events[slot].handle && offset >= 0 && length != 0 &&
        (uint64_t)offset <= events[slot].size && length <= events[slot].size - (uint64_t)offset &&
        !(protection & ~(PROT_READ | PROT_WRITE)) && (flags & MAP_SHARED) && !(flags & MAP_FIXED);
    void *mapped = NULL;
    if (valid)
        mapped = MapViewOfFile(events[slot].handle,
            protection & PROT_WRITE ? FILE_MAP_WRITE : FILE_MAP_READ,
            (DWORD)((uint64_t)offset >> 32), (DWORD)offset, length);
    ReleaseSRWLockShared(&event_lock);
    if (!mapped) { errno = EINVAL; return MAP_FAILED; }
    return mapped;
}
