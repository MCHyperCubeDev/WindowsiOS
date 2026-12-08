#ifndef HV_GUNYAH_H
#define HV_GUNYAH_H

#include <stddef.h>
#include <stdint.h>
#include "gunyah_uapi.h"

/* Linux/Android C11 host backend. Pinned ABI:
 * android common android14-6.1-2025-05_r7, include/uapi/linux/gunyah.h,
 * blob a1919c75a489a720617dd1767223daacc5b60516 (vendored verbatim).
 * This ABI boots through DTB/RM; it has NO userspace register get/set ioctl.
 * It does not supply a Windows firmware, DTB, GIC or device integration.
 */

typedef struct HvGunyahOps {
    /* Return values/errno follow ioctl, mmap, munmap and close respectively.
     * map_run maps offset 0, PROT_READ|PROT_WRITE, MAP_SHARED in production.
     * All hooks and page_size must be supplied; copied during initialization.
     */
    int (*ioctl)(void *opaque, int fd, unsigned long request, uintptr_t arg);
    void *(*map_run)(void *opaque, int fd, size_t length);
    int (*unmap_run)(void *opaque, void *address, size_t length);
    int (*close)(void *opaque, int fd);
    size_t page_size;
} HvGunyahOps;

typedef struct HvGunyahVcpu {
    int fd;
    uint32_t id;
    struct gh_vcpu_run *run;
    size_t map_size;
    int failed;
} HvGunyahVcpu;

typedef struct HvGunyah {
    int vm_fd;
    int initialized;
    int started;
    HvGunyahOps ops;
    void *opaque;
    HvGunyahVcpu *vcpus;
    size_t vcpu_count;
} HvGunyah;

typedef struct HvGunyahMmio {
    /* Raw bytes in guest access order, not host-endian integer values.
     * Return 0 on success or -1 with errno. A failed callback faults this vCPU;
     * caller must stop it, rather than resume a read with an undefined value.
     */
    int (*read)(void *opaque, uint64_t gpa, uint8_t *data, uint32_t length);
    int (*write)(void *opaque, uint64_t gpa, const uint8_t *data, uint32_t length);
    void *opaque;
} HvGunyahMmio;

typedef struct HvGunyahStatus {
    enum gh_vm_status status;
    /* Reason bytes are copied without endian conversion or interpretation. */
    struct gh_vm_exit_info exit_info;
} HvGunyahStatus;

enum HvGunyahRunResult {
    HV_GUNYAH_MMIO_HANDLED = 0,
    HV_GUNYAH_VM_STATUS = 1
};

/* Initialize a fresh/destroyed object, never an active one. For a non-NULL vm,
 * ownership of every nonnegative fd transfers even on failure. init takes only
 * a VMfd, NEVER a /dev/gunyah fd; it does not call GH_CREATE_VM or guess fd type.
 * Critical android14-6.1 restriction: GH_CREATE_VM records current->mm and
 * Both SHARE and ANDROID_LEND_USER_MEM require that same mm (otherwise EPERM).
 * A VMfd
 * created by a separate broker cannot register the app's memory. Create,
 * register and run inside one helper/VMM process; device-fd handoff may precede
 * creation there. A VMfd passed to init must have been created in this mm.
 */
int hv_gunyah_init(HvGunyah *vm, int owned_vm_fd);
int hv_gunyah_init_with_ops(HvGunyah *vm, int owned_vm_fd,
                            const HvGunyahOps *ops, void *opaque);
/* Explicit device-fd alternative: consumes /dev/gunyah fd, creates a VM in
 * this process, closes device fd on every path, and owns the returned VMfd.
 */
int hv_gunyah_create_from_device(HvGunyah *vm, int owned_device_fd);
int hv_gunyah_create_from_device_with_ops(HvGunyah *vm, int owned_device_fd,
                                         const HvGunyahOps *ops, void *opaque);

/* Configuration/add_vcpu must precede start. Caller owns backing memory and
 * must retain it unchanged/mapped until destroy; labels/overlaps are checked
 * by the kernel. GPA, size and host pointer must be host-page aligned.
 * Both memory APIs submit exactly one region/parcel per call. In particular,
 * no automatic parcel splitting on SM8650 (RM may report NORESOURCE), retry,
 * or automatic SHARE/LEND fallback is performed. Kernel SCM assignment hooks
 * still apply: selecting LEND does not bypass a missing/failing platform hook.
 */
/* Explicit SHARE via GH_VM_SET_USER_MEM_REGION. */
int hv_gunyah_set_memory(HvGunyah *vm, uint32_t label, uint32_t flags,
                         uint64_t gpa, uint64_t size, void *host);
/* Explicit Android LEND via GH_VM_ANDROID_LEND_USER_MEM. Finish loading RAM,
 * firmware and DTB BEFORE lending/starting the VM. Once successfully lent,
 * the host must not access that memory until VM destruction AND completion
 * of the kernel's memory reclaim. VMfd close schedules asynchronous teardown;
 * returning from destroy alone is not a reclaim-completion notification.
 * This API exposes no independent reclaim operation or completion wait.
 */
int hv_gunyah_lend_memory(HvGunyah *vm, uint32_t label, uint32_t flags,
                          uint64_t gpa, uint64_t size, void *host);
/* DTB size includes room for RM overlays; DTB itself uses byte granularity. */
int hv_gunyah_set_dtb(HvGunyah *vm, uint64_t gpa, uint64_t size);
/* On success writes a stable local index (distinct from the DTB vCPU id).
 * On mmap failure, removes the newly added function and closes its fd.
 * A rollback REMOVE_FUNCTION failure destroys the VM to prevent orphan state.
 */
int hv_gunyah_add_vcpu(HvGunyah *vm, uint32_t id, size_t *index);
int hv_gunyah_start(HvGunyah *vm);
/* One GH_VCPU_RUN per call. MMIO data is committed on the NEXT call, matching
 * the kernel ABI. Returns HvGunyahRunResult, or -1/errno; EINTR is not retried.
 * status is required and zeroed before running. Unknown/malformed exits yield
 * EPROTO and fault this vCPU. Each vCPU has one run thread; other vCPUs may run
 * concurrently after all configuration is complete.
 */
int hv_gunyah_run(HvGunyah *vm, size_t index, const HvGunyahMmio *mmio,
                  HvGunyahStatus *status);
/* Only these two APIs may race a run call. request_exit atomically writes the
 * ABI's immediate_exit byte; it DOES NOT wake a blocked ioctl. Caller must
 * also signal the run thread (non-SA_RESTART handler) and join it before
 * destroy. Never clear an exit request implicitly when entering run.
 */
int hv_gunyah_request_exit(HvGunyah *vm, size_t index);
int hv_gunyah_clear_exit(HvGunyah *vm, size_t index);
/* Stop/join all workers before calling. Idempotent after init or failed init.
 * Closes every owned fd, unmaps every run page, and frees local storage.
 */
void hv_gunyah_destroy(HvGunyah *vm);

/* Eventfds remain caller-owned; kernel obtains its own reference. remove=0
 * adds, remove=1 removes using the same function arguments. VM close removes
 * remaining functions. Padding is always zero. */
int hv_gunyah_irqfd(HvGunyah *vm, int event_fd, uint32_t label,
                    uint32_t flags, int remove);
int hv_gunyah_ioeventfd(HvGunyah *vm, int event_fd, uint64_t gpa,
                        uint32_t length, uint64_t datamatch,
                        uint32_t flags, int remove);

#endif
