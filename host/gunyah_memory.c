#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "gunyah_memory.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/memfd.h>
#include <sys/types.h>
#include <unistd.h>

static int hv_memfd_create(const char *name, unsigned flags) {
#if defined(__ANDROID__)
    return (int)syscall(__NR_memfd_create, name, flags);
#else
    return memfd_create(name, flags);
#endif
}

static void empty(HvGunyahMemory *memory) {
    memset(memory, 0, sizeof(*memory));
    memory->fd = -1;
}

void hv_gunyah_memory_close(HvGunyahMemory *memory) {
    if (!memory) return;
    int saved = errno;
    if (memory->size) {
        if (memory->locked) (void)munlock(memory->address, memory->size);
        (void)munmap(memory->address, memory->size);
    }
    if (memory->fd >= 0) (void)close(memory->fd);
    empty(memory);
    errno = saved;
}

int hv_gunyah_memory_open(HvGunyahMemory *memory, size_t size,
                         int lock_required, HvGunyahMemoryProgress progress,
                         void *opaque) {
    const size_t alignment = HV_GUNYAH_MEMORY_ALIGNMENT;
    void *reservation = MAP_FAILED;
    size_t reserved_size = 0;
    int error;
    if (!memory) { errno = EINVAL; return -1; }
    empty(memory);
    long page_value = sysconf(_SC_PAGESIZE);
    if (page_value <= 0 || (size_t)page_value > alignment ||
        alignment % (size_t)page_value || !size || size % (size_t)page_value) {
        errno = EINVAL;
        return -1;
    }
    off_t file_size = (off_t)size;
    if (size > SIZE_MAX - alignment || file_size <= 0 ||
        (uintmax_t)file_size != (uintmax_t)size) {
        errno = EOVERFLOW;
        return -1;
    }
    if (progress && progress(opaque, 0, size)) {
        errno = ECANCELED;
        return -1;
    }
    memory->fd = hv_memfd_create("gunyah-ram", MFD_CLOEXEC);
    if (memory->fd < 0) goto failed;
    if (ftruncate(memory->fd, file_size)) goto failed;
    reserved_size = size + alignment;
    reservation = mmap(NULL, reserved_size, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reservation == MAP_FAILED) goto failed;
    uintptr_t base = (uintptr_t)reservation;
    if (base > UINTPTR_MAX - reserved_size || base > UINTPTR_MAX - (alignment - 1)) {
        errno = EOVERFLOW;
        goto failed;
    }
    uintptr_t aligned = (base + alignment - 1) & ~(uintptr_t)(alignment - 1);
    size_t prefix = (size_t)(aligned - base);
    if (prefix > reserved_size || size > reserved_size - prefix ||
        aligned > UINTPTR_MAX - size) {
        errno = EOVERFLOW;
        goto failed;
    }
    /* MAP_FIXED replaces only a checked subrange of our live reservation. */
    void *mapped = mmap((void *)aligned, size, PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_FIXED, memory->fd, 0);
    if (mapped == MAP_FAILED) goto failed;
    /* Track the still-owned interval after each trim, so rollback never
     * unmaps a released prefix another thread may have reused. */
    if (prefix) {
        if (munmap(reservation, prefix)) goto failed;
        reservation = mapped;
        reserved_size -= prefix;
    }
    size_t suffix = reserved_size - size;
    if (suffix && munmap((unsigned char *)mapped + size, suffix)) goto failed;
    reservation = MAP_FAILED;
    reserved_size = 0;
    memory->address = mapped;
    memory->size = size;
#ifdef MADV_HUGEPAGE
    if (madvise(mapped, size, MADV_HUGEPAGE)) memory->hugepage_hint_errno = errno;
#else
    memory->hugepage_hint_errno = ENOTSUP;
#endif
    /* A volatile store faults in each page without a size-proportional memset.
     * Chunks bound userspace work between cancellation/progress callbacks. */
    for (size_t completed = 0; completed < size;) {
        size_t chunk = size - completed;
        if (chunk > alignment) chunk = alignment;
        volatile unsigned char *bytes = (volatile unsigned char *)mapped + completed;
        for (size_t offset = 0; offset < chunk; offset += (size_t)page_value)
            bytes[offset] = 0;
        completed += chunk;
        if (progress && progress(opaque, completed, size)) {
            errno = ECANCELED;
            goto failed;
        }
    }
#ifdef MADV_COLLAPSE
    /* Only complete aligned hugepage spans are eligible. One bounded span per
     * call; success still does not promise stable physical placement to SCM. */
    for (size_t offset = 0; size - offset >= alignment; offset += alignment) {
        if (madvise((unsigned char *)mapped + offset, alignment, MADV_COLLAPSE)) {
            if (!memory->collapse_errno) memory->collapse_errno = errno;
            /* Unsupported kernels need no repeated probes. */
            if (errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) break;
        }
        if (progress && progress(opaque, size, size)) {
            errno = ECANCELED;
            goto failed;
        }
    }
#else
    memory->collapse_errno = ENOTSUP;
#endif
    if (lock_required) {
        if (mlock(mapped, size)) goto failed;
        memory->locked = 1;
    }
    return 0;

failed:
    error = errno;
    if (reservation != MAP_FAILED) (void)munmap(reservation, reserved_size);
    hv_gunyah_memory_close(memory);
    errno = error;
    return -1;
}
