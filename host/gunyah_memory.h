#ifndef HV_GUNYAH_MEMORY_H
#define HV_GUNYAH_MEMORY_H

#include <stddef.h>

#define HV_GUNYAH_MEMORY_ALIGNMENT ((size_t)2097152)

typedef struct HvGunyahMemory {
    int fd;
    void *address;
    size_t size;
    int hugepage_hint_errno;
    int collapse_errno;
    int locked;
} HvGunyahMemory;

/* Called synchronously before allocation (completed=0), then after each bounded
 * prefault chunk and attempted collapse span (completed may repeat total).
 * Return nonzero to cancel with ECANCELED. The callback must
 * not access/close the object or modify its mapping. NULL disables callbacks.
 * Cancellation is checked between chunks, not during a kernel operation.
 */
typedef int (*HvGunyahMemoryProgress)(void *opaque, size_t completed, size_t total);

/* Linux/Android userspace backing for one candidate RAM parcel. size must be a
 * nonzero multiple of the host page size. Initialize a fresh/closed object,
 * never an active one. On failure the object is empty (fd=-1) and errno is set.
 * lock_required requests strict mlock: failure releases all resources.
 * HUGEPAGE/COLLAPSE are best effort; diagnostic fields hold the first errno
 * (ENOTSUP if the build lacks the advice). Zero means no failed advice, not
 * proof it was attempted or that physical memory is contiguous/stable.
 * The returned MAP_SHARED mapping is zero-filled and write-prefaulted.
 * No VM ioctl, parcel splitting, kernel tuning or physical guarantee is made.
 * Finish loading RAM before LEND. Following successful LEND, do not access
 * backing memory until VM destruction AND kernel reclaim completion. VMfd
 * close may initiate asynchronous reclaim; this allocator cannot observe it.
 * Stop/join VM workers, destroy VM, establish reclaim completion, then close
 * memory. The allocator is independent of VM lifetime and requires external
 * synchronization; it does not change JIT or executable memory mappings.
 */
int hv_gunyah_memory_open(HvGunyahMemory *memory, size_t size,
                         int lock_required, HvGunyahMemoryProgress progress,
                         void *opaque);
/* Idempotent after open (including failed open); preserves errno. */
void hv_gunyah_memory_close(HvGunyahMemory *memory);

#endif
