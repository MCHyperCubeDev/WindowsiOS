#include "gunyah.h"

#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

_Static_assert(sizeof(struct gh_userspace_memory_region) == 32, "memory ABI");
_Static_assert(sizeof(struct gh_vm_dtb_config) == 16, "DTB ABI");
_Static_assert(sizeof(struct gh_fn_desc) == 16, "function ABI");
_Static_assert(sizeof(struct gh_fn_irqfd_arg) == 16, "irqfd ABI");
_Static_assert(sizeof(struct gh_fn_ioeventfd_arg) == 32, "ioeventfd ABI");
_Static_assert(sizeof(struct gh_vcpu_run) == 40, "run ABI");
_Static_assert(sizeof(enum gh_vm_status) == 4, "status ABI");
_Static_assert(offsetof(struct gh_vcpu_run, exit_reason) == 8, "exit ABI");
_Static_assert(offsetof(struct gh_vcpu_run, mmio) == 16, "MMIO ABI");
_Static_assert(ATOMIC_CHAR_LOCK_FREE == 2, "immediate_exit must be lock-free");

static int fail(int error) { errno = error; return -1; }
static int system_ioctl(void *opaque, int fd, unsigned long request, uintptr_t arg) {
    (void)opaque;
    return ioctl(fd, request, arg);
}
static void *system_map(void *opaque, int fd, size_t length) {
    (void)opaque;
    return mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
}
static int system_unmap(void *opaque, void *address, size_t length) {
    (void)opaque;
    return munmap(address, length);
}
static int system_close(void *opaque, int fd) {
    (void)opaque;
    /* Never retry close on EINTR: Linux has already released the fd number. */
    return close(fd);
}
static HvGunyahOps system_ops(void) {
    long page = sysconf(_SC_PAGESIZE);
    HvGunyahOps ops = { system_ioctl, system_map, system_unmap, system_close,
                        page > 0 ? (size_t)page : 0 };
    return ops;
}
static int valid_ops(const HvGunyahOps *ops) {
    return ops && ops->ioctl && ops->map_run && ops->unmap_run && ops->close &&
           ops->page_size && !(ops->page_size & (ops->page_size - 1));
}
static int valid_vm(const HvGunyah *vm) {
    return vm && vm->initialized && vm->vm_fd >= 0;
}
static int configuring(const HvGunyah *vm) {
    if (!valid_vm(vm)) return fail(EBADF);
    return vm->started ? fail(EBUSY) : 0;
}
static HvGunyahVcpu *vcpu_at(HvGunyah *vm, size_t index) {
    if (!valid_vm(vm)) { errno = EBADF; return NULL; }
    if (index >= vm->vcpu_count) { errno = EINVAL; return NULL; }
    return &vm->vcpus[index];
}
static int vm_ioctl(HvGunyah *vm, unsigned long request, const void *arg) {
    return vm->ops.ioctl(vm->opaque, vm->vm_fd, request, (uintptr_t)arg);
}
static int function_ioctl(HvGunyah *vm, uint32_t type, const void *arg,
                           uint32_t size, int remove) {
    struct gh_fn_desc desc = { .type = type, .arg_size = size,
                               .arg = (uint64_t)(uintptr_t)arg };
    return vm_ioctl(vm, remove ? GH_VM_REMOVE_FUNCTION : GH_VM_ADD_FUNCTION, &desc);
}

int hv_gunyah_init_with_ops(HvGunyah *vm, int owned_vm_fd,
                            const HvGunyahOps *ops, void *opaque) {
    if (!vm) return fail(EINVAL); /* No object: caller still owns fd. */
    memset(vm, 0, sizeof(*vm));
    vm->vm_fd = -1;
    if (!valid_ops(ops)) {
        if (owned_vm_fd >= 0) {
            if (ops && ops->close) ops->close(opaque, owned_vm_fd);
            else system_close(NULL, owned_vm_fd);
        }
        return fail(EINVAL);
    }
    vm->ops = *ops;
    vm->opaque = opaque;
    if (owned_vm_fd < 0) return fail(EBADF);
    vm->vm_fd = owned_vm_fd;
    vm->initialized = 1;
    return 0;
}
int hv_gunyah_init(HvGunyah *vm, int owned_vm_fd) {
    HvGunyahOps ops = system_ops();
    return hv_gunyah_init_with_ops(vm, owned_vm_fd, &ops, NULL);
}
int hv_gunyah_create_from_device_with_ops(HvGunyah *vm, int owned_device_fd,
                                         const HvGunyahOps *ops, void *opaque) {
    if (!vm) return fail(EINVAL);
    /* First establish ownership/validation without ever treating device fd as
     * a VMfd. init emits no ioctls; swap in only the newly created VMfd. */
    if (hv_gunyah_init_with_ops(vm, owned_device_fd, ops, opaque)) return -1;
    int fd = vm->ops.ioctl(opaque, owned_device_fd, GH_CREATE_VM, 0);
    int error = errno;
    vm->ops.close(opaque, owned_device_fd);
    vm->vm_fd = fd;
    if (fd < 0) {
        vm->initialized = 0;
        return fail(error);
    }
    return 0;
}
int hv_gunyah_create_from_device(HvGunyah *vm, int owned_device_fd) {
    HvGunyahOps ops = system_ops();
    return hv_gunyah_create_from_device_with_ops(vm, owned_device_fd, &ops, NULL);
}

static int register_memory(HvGunyah *vm, unsigned long request,
                           uint32_t label, uint32_t flags,
                           uint64_t gpa, uint64_t size, void *host) {
    if (configuring(vm)) return -1;
    uintptr_t address = (uintptr_t)host;
    uint64_t mask = (uint64_t)vm->ops.page_size - 1;
    if (!host || !size || (gpa & mask) || (size & mask) || (address & mask) ||
        (flags & ~(GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE | GH_MEM_ALLOW_EXEC)))
        return fail(EINVAL);
    if (size > UINT64_MAX - gpa || size > UINTPTR_MAX - address)
        return fail(EOVERFLOW);
    struct gh_userspace_memory_region region = {
        .label = label, .flags = flags, .guest_phys_addr = gpa,
        .memory_size = size, .userspace_addr = address
    };
    /* Exactly one parcel per call: no splitting, retry or SHARE/LEND fallback. */
    return vm_ioctl(vm, request, &region);
}
int hv_gunyah_set_memory(HvGunyah *vm, uint32_t label, uint32_t flags,
                         uint64_t gpa, uint64_t size, void *host) {
    return register_memory(vm, GH_VM_SET_USER_MEM_REGION, label, flags, gpa, size, host);
}
int hv_gunyah_lend_memory(HvGunyah *vm, uint32_t label, uint32_t flags,
                          uint64_t gpa, uint64_t size, void *host) {
    return register_memory(vm, GH_VM_ANDROID_LEND_USER_MEM, label, flags, gpa, size, host);
}
int hv_gunyah_set_dtb(HvGunyah *vm, uint64_t gpa, uint64_t size) {
    if (configuring(vm)) return -1;
    if (!size) return fail(EINVAL);
    if (size > UINT64_MAX - gpa) return fail(EOVERFLOW);
    struct gh_vm_dtb_config dtb = { .guest_phys_addr = gpa, .size = size };
    return vm_ioctl(vm, GH_VM_SET_DTB_CONFIG, &dtb);
}
int hv_gunyah_add_vcpu(HvGunyah *vm, uint32_t id, size_t *index) {
    if (configuring(vm)) return -1;
    if (!index) return fail(EINVAL);
    for (size_t i = 0; i < vm->vcpu_count; ++i)
        if (vm->vcpus[i].id == id) return fail(EEXIST);
    if (vm->vcpu_count >= SIZE_MAX / sizeof(*vm->vcpus)) return fail(EOVERFLOW);
    HvGunyahVcpu *list = realloc(vm->vcpus, (vm->vcpu_count + 1) * sizeof(*list));
    if (!list) return -1;
    vm->vcpus = list;
    struct gh_fn_vcpu_arg arg = { .id = id };
    int fd = function_ioctl(vm, GH_FN_VCPU, &arg, sizeof(arg), 0);
    if (fd < 0) return -1;
    int size = vm->ops.ioctl(vm->opaque, fd, GH_VCPU_MMAP_SIZE, 0);
    int error;
    if (size < 0) { error = errno; goto rollback; }
    if ((size_t)size < sizeof(struct gh_vcpu_run) ||
        (size_t)size % vm->ops.page_size) { error = EPROTO; goto rollback; }
    void *mapping = vm->ops.map_run(vm->opaque, fd, (size_t)size);
    if (mapping == MAP_FAILED) { error = errno; goto rollback; }
    HvGunyahVcpu cpu = { .fd = fd, .id = id, .run = mapping,
                         .map_size = (size_t)size, .failed = 0 };
    vm->vcpus[vm->vcpu_count] = cpu;
    *index = vm->vcpu_count++;
    return 0;
rollback:
    /* A function lives on the VM independently of its vCPU fd. Closing just
     * the fd would leave a registered id and make a retry fail with EEXIST. */
    size = function_ioctl(vm, GH_FN_VCPU, &arg, sizeof(arg), 1);
    vm->ops.close(vm->opaque, fd);
    if (size < 0) hv_gunyah_destroy(vm);
    return fail(error);
}
int hv_gunyah_start(HvGunyah *vm) {
    if (configuring(vm)) return -1;
    if (!vm->vcpu_count) return fail(EINVAL);
    int result = vm_ioctl(vm, GH_VM_START, NULL);
    if (!result) vm->started = 1;
    return result;
}

static int protocol_error(HvGunyahVcpu *cpu, int error) {
    cpu->failed = 1;
    return fail(error);
}
static int mmio_length(uint32_t length) {
    return length == 1 || length == 2 || length == 4 || length == 8;
}
int hv_gunyah_run(HvGunyah *vm, size_t index, const HvGunyahMmio *mmio,
                  HvGunyahStatus *status) {
    if (!status) return fail(EINVAL);
    memset(status, 0, sizeof(*status));
    HvGunyahVcpu *cpu = vcpu_at(vm, index);
    if (!cpu) return -1;
    if (!vm->started) return fail(EINVAL);
    if (cpu->failed) return fail(EIO);
    if (vm->ops.ioctl(vm->opaque, cpu->fd, GH_VCPU_RUN, 0) < 0) return -1;
    struct gh_vcpu_run *run = cpu->run;
    if (run->exit_reason == GH_VCPU_EXIT_MMIO) {
        uint32_t length = run->mmio.len;
        uint64_t address = run->mmio.phys_addr;
        uint8_t data[8] = {0};
        if (!mmio_length(length) || run->mmio.is_write > 1 ||
            address > UINT64_MAX - length)
            return protocol_error(cpu, EPROTO);
        if (!mmio || (run->mmio.is_write ? !mmio->write : !mmio->read))
            return protocol_error(cpu, ENOSYS);
        int result;
        errno = 0;
        if (run->mmio.is_write) {
            memcpy(data, run->mmio.data, length);
            result = mmio->write(mmio->opaque, address, data, length);
        } else {
            result = mmio->read(mmio->opaque, address, data, length);
            if (!result) memcpy(run->mmio.data, data, length);
        }
        if (result) return protocol_error(cpu, errno ? errno : EIO);
        return HV_GUNYAH_MMIO_HANDLED;
    }
    if (run->exit_reason == GH_VCPU_EXIT_STATUS) {
        enum gh_vm_status state = run->status.status;
        if (state != GH_VM_STATUS_LOAD_FAILED && state != GH_VM_STATUS_EXITED &&
            state != GH_VM_STATUS_CRASHED)
            return protocol_error(cpu, EPROTO);
        if (state == GH_VM_STATUS_EXITED &&
            run->status.exit_info.reason_size > GH_VM_MAX_EXIT_REASON_SIZE)
            return protocol_error(cpu, EPROTO);
        status->status = state;
        if (state == GH_VM_STATUS_EXITED) status->exit_info = run->status.exit_info;
        return HV_GUNYAH_VM_STATUS;
    }
    return protocol_error(cpu, EPROTO);
}
int hv_gunyah_request_exit(HvGunyah *vm, size_t index) {
    HvGunyahVcpu *cpu = vcpu_at(vm, index);
    if (!cpu) return -1;
    __atomic_store_n(&cpu->run->immediate_exit, 1, __ATOMIC_RELEASE);
    return 0;
}
int hv_gunyah_clear_exit(HvGunyah *vm, size_t index) {
    HvGunyahVcpu *cpu = vcpu_at(vm, index);
    if (!cpu) return -1;
    __atomic_store_n(&cpu->run->immediate_exit, 0, __ATOMIC_RELEASE);
    return 0;
}
void hv_gunyah_destroy(HvGunyah *vm) {
    if (!vm || !vm->initialized) return;
    int error = errno;
    for (size_t i = vm->vcpu_count; i > 0; --i) {
        HvGunyahVcpu *cpu = &vm->vcpus[i - 1];
        vm->ops.unmap_run(vm->opaque, cpu->run, cpu->map_size);
        vm->ops.close(vm->opaque, cpu->fd);
    }
    free(vm->vcpus);
    vm->vcpus = NULL;
    vm->vcpu_count = 0;
    /* Last VMfd close tears down all remaining VM functions in the kernel. */
    vm->ops.close(vm->opaque, vm->vm_fd);
    vm->vm_fd = -1;
    vm->initialized = 0;
    vm->started = 0;
    errno = error;
}

int hv_gunyah_irqfd(HvGunyah *vm, int event_fd, uint32_t label,
                    uint32_t flags, int remove) {
    if (!valid_vm(vm)) return fail(EBADF);
    if (event_fd < 0 || (flags & ~GH_IRQFD_FLAGS_LEVEL) ||
        (remove != 0 && remove != 1)) return fail(EINVAL);
    struct gh_fn_irqfd_arg arg = { .fd = (uint32_t)event_fd,
                                  .label = label, .flags = flags };
    return function_ioctl(vm, GH_FN_IRQFD, &arg, sizeof(arg), remove);
}
int hv_gunyah_ioeventfd(HvGunyah *vm, int event_fd, uint64_t gpa,
                        uint32_t length, uint64_t datamatch,
                        uint32_t flags, int remove) {
    if (!valid_vm(vm)) return fail(EBADF);
    if (event_fd < 0 || (length && !mmio_length(length)) ||
        (flags & ~GH_IOEVENTFD_FLAGS_DATAMATCH) || (remove != 0 && remove != 1))
        return fail(EINVAL);
    if (gpa > UINT64_MAX - length) return fail(EOVERFLOW);
    struct gh_fn_ioeventfd_arg arg = { .datamatch = datamatch, .addr = gpa,
                                      .len = length, .fd = event_fd, .flags = flags };
    return function_ioctl(vm, GH_FN_IOEVENTFD, &arg, sizeof(arg), remove);
}
