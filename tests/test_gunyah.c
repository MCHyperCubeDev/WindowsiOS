/* Standalone Linux/Android test:
 * cc -std=c11 -Wall -Wextra -Werror -pedantic -Ihost host/gunyah.c \
 *    tests/test_gunyah.c -o /tmp/test_gunyah && /tmp/test_gunyah
 * No Gunyah device or root required; fake kernel enforces descriptor roles,
 * function persistence and MMIO completion on the following RUN.
 */
#include "gunyah.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define DEVICE_FD 10
#define VM_FD 20
#define VCPU_FD 30

typedef struct Fake {
    int device_closed, vm_closed, vcpu_closed, maps, unmaps;
    int function_live, removes, calls, creates, runs;
    int fail_create, fail_add, fail_size, fail_map, fail_remove, fail_start;
    int fail_memory, fail_run, short_size, unaligned_size;
    unsigned long last_request;
    struct gh_userspace_memory_region memory;
    struct gh_vm_dtb_config dtb;
    struct gh_fn_irqfd_arg irq;
    struct gh_fn_ioeventfd_arg ioevent;
    struct gh_vcpu_run *mapped;
    struct gh_vcpu_run next;
    int expect_read_completion;
    uint8_t expected_read[8];
} Fake;

static int fake_ioctl(void *opaque, int fd, unsigned long request, uintptr_t value) {
    Fake *f = opaque;
    ++f->calls;
    f->last_request = request;
    if (request == GH_CREATE_VM) {
        assert(fd == DEVICE_FD && !value);
        ++f->creates;
        if (f->fail_create) { errno = EACCES; return -1; }
        return VM_FD;
    }
    if (request == GH_VCPU_MMAP_SIZE) {
        assert(fd == VCPU_FD && !value && f->function_live);
        if (f->fail_size) { errno = ENODEV; return -1; }
        if (f->short_size) return 8;
        if (f->unaligned_size) return 4097;
        return 4096;
    }
    if (request == GH_VCPU_RUN) {
        assert(fd == VCPU_FD && !value && f->mapped);
        ++f->runs;
        if (f->fail_run) { errno = EAGAIN; return -1; }
        if (__atomic_load_n(&f->mapped->immediate_exit, __ATOMIC_ACQUIRE)) {
            errno = EINTR;
            return -1;
        }
        if (f->expect_read_completion) {
            assert(!memcmp(f->mapped->mmio.data, f->expected_read, 4));
            f->expect_read_completion = 0;
        }
        uint8_t immediate = f->mapped->immediate_exit;
        *f->mapped = f->next;
        f->mapped->immediate_exit = immediate;
        return 0;
    }
    assert(fd == VM_FD && !f->vm_closed);
    if (request == GH_VM_SET_USER_MEM_REGION || request == GH_VM_ANDROID_LEND_USER_MEM) {
        f->memory = *(const struct gh_userspace_memory_region *)value;
        if (f->fail_memory) { errno = EPERM; return -1; }
        return 0;
    }
    if (request == GH_VM_SET_DTB_CONFIG) {
        f->dtb = *(const struct gh_vm_dtb_config *)value;
        return 0;
    }
    if (request == GH_VM_START) {
        assert(!value);
        if (f->fail_start) { errno = EIO; return -1; }
        return 0;
    }
    assert(request == GH_VM_ADD_FUNCTION || request == GH_VM_REMOVE_FUNCTION);
    const struct gh_fn_desc *desc = (const struct gh_fn_desc *)value;
    const void *arg = (const void *)(uintptr_t)desc->arg;
    if (desc->type == GH_FN_VCPU) {
        assert(desc->arg_size == sizeof(struct gh_fn_vcpu_arg));
        assert(((const struct gh_fn_vcpu_arg *)arg)->id == 7);
        if (request == GH_VM_REMOVE_FUNCTION) {
            assert(f->function_live);
            ++f->removes;
            if (f->fail_remove) { errno = EIO; return -1; }
            f->function_live = 0;
            return 0;
        }
        if (f->fail_add) { errno = ENOSPC; return -1; }
        assert(!f->function_live);
        f->function_live = 1;
        return VCPU_FD;
    }
    if (desc->type == GH_FN_IRQFD) {
        assert(desc->arg_size == sizeof(f->irq));
        f->irq = *(const struct gh_fn_irqfd_arg *)arg;
        assert(f->irq.padding == 0);
        return 0;
    }
    assert(desc->type == GH_FN_IOEVENTFD);
    assert(desc->arg_size == sizeof(f->ioevent));
    f->ioevent = *(const struct gh_fn_ioeventfd_arg *)arg;
    assert(f->ioevent.padding == 0);
    return 0;
}
static void *fake_map(void *opaque, int fd, size_t size) {
    Fake *f = opaque;
    assert(fd == VCPU_FD && size == 4096);
    if (f->fail_map) { errno = ENOMEM; return MAP_FAILED; }
    ++f->maps;
    f->mapped = calloc(1, size);
    assert(f->mapped);
    return f->mapped;
}
static int fake_unmap(void *opaque, void *address, size_t size) {
    Fake *f = opaque;
    assert(address == f->mapped && size == 4096);
    ++f->unmaps;
    free(address);
    f->mapped = NULL;
    return 0;
}
static int fake_close(void *opaque, int fd) {
    Fake *f = opaque;
    if (fd == DEVICE_FD) ++f->device_closed;
    else if (fd == VM_FD) { ++f->vm_closed; f->function_live = 0; }
    else { assert(fd == VCPU_FD); ++f->vcpu_closed; }
    /* Cleanup must preserve the originating syscall's errno. */
    errno = EBADF;
    return 0;
}
static HvGunyahOps ops = { fake_ioctl, fake_map, fake_unmap, fake_close, 4096 };
static void init(HvGunyah *vm, Fake *f) {
    memset(f, 0, sizeof(*f));
    assert(hv_gunyah_init_with_ops(vm, VM_FD, &ops, f) == 0);
    assert(f->calls == 0); /* A supplied VMfd must never receive CREATE_VM. */
}
static void runnable(HvGunyah *vm, Fake *f) {
    init(vm, f);
    size_t index = 99;
    assert(hv_gunyah_add_vcpu(vm, 7, &index) == 0 && index == 0);
    assert(hv_gunyah_start(vm) == 0);
}
static void expect_error(int result, int error) {
    assert(result == -1);
    assert(errno == error);
}

static void test_owned_lifecycle(void) {
    Fake f = {0};
    HvGunyah vm;
    assert(hv_gunyah_create_from_device_with_ops(&vm, DEVICE_FD, &ops, &f) == 0);
    assert(f.creates == 1 && f.device_closed == 1 && vm.vm_fd == VM_FD);
    hv_gunyah_destroy(&vm);
    hv_gunyah_destroy(&vm);
    assert(f.vm_closed == 1);
    memset(&f, 0, sizeof(f));
    f.fail_create = 1;
    expect_error(hv_gunyah_create_from_device_with_ops(&vm, DEVICE_FD, &ops, &f), EACCES);
    hv_gunyah_destroy(&vm);
    assert(f.device_closed == 1 && f.vm_closed == 0);
    HvGunyahOps bad_ops = ops;
    bad_ops.page_size = 0;
    memset(&f, 0, sizeof(f));
    expect_error(hv_gunyah_init_with_ops(&vm, VM_FD, &bad_ops, &f), EINVAL);
    hv_gunyah_destroy(&vm);
    assert(f.vm_closed == 1);
    expect_error(hv_gunyah_init_with_ops(&vm, -1, &ops, &f), EBADF);
    hv_gunyah_destroy(&vm);

    /* Exercise production close/ioctl adapters against harmless real fds. */
    int fd = open("/dev/null", O_RDWR);
    assert(fd >= 0 && hv_gunyah_init(&vm, fd) == 0);
    hv_gunyah_destroy(&vm);
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    fd = open("/dev/null", O_RDWR);
    assert(fd >= 0);
    expect_error(hv_gunyah_create_from_device(&vm, fd), ENOTTY);
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    hv_gunyah_destroy(&vm);
}

static void test_configuration(void) {
    HvGunyah vm;
    Fake f;
    init(&vm, &f);
    void *memory = aligned_alloc(4096, 8192);
    assert(memory);
    uint32_t flags = GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE | GH_MEM_ALLOW_EXEC;
    assert(hv_gunyah_set_memory(&vm, 42, flags, 0x40000000, 8192, memory) == 0);
    assert(f.memory.label == 42 && f.memory.flags == flags);
    assert(f.memory.guest_phys_addr == 0x40000000 && f.memory.memory_size == 8192);
    assert(f.memory.userspace_addr == (uintptr_t)memory);
    int calls = f.calls;
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, 1, 4096, memory), EINVAL);
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, 0, 1, memory), EINVAL);
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, 0, 0, memory), EINVAL);
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, 0, 4096, (char *)memory + 1), EINVAL);
    expect_error(hv_gunyah_set_memory(&vm, 0, 8, 0, 4096, memory), EINVAL);
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, UINT64_MAX - 4095, 4096, memory), EOVERFLOW);
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, 0, 4096,
                                     (void *)(UINTPTR_MAX - 4095)), EOVERFLOW);
    assert(f.calls == calls);
    f.fail_memory = 1;
    expect_error(hv_gunyah_set_memory(&vm, 42, flags, 0, 4096, memory), EPERM);
    assert(hv_gunyah_set_dtb(&vm, 0x40001000, 4096) == 0);
    assert(f.dtb.guest_phys_addr == 0x40001000 && f.dtb.size == 4096);
    expect_error(hv_gunyah_set_dtb(&vm, UINT64_MAX, 2), EOVERFLOW);
    expect_error(hv_gunyah_set_dtb(&vm, 0, 0), EINVAL);
    expect_error(hv_gunyah_start(&vm), EINVAL);
    size_t index;
    expect_error(hv_gunyah_add_vcpu(&vm, 7, NULL), EINVAL);
    assert(hv_gunyah_add_vcpu(&vm, 7, &index) == 0 && index == 0);
    expect_error(hv_gunyah_add_vcpu(&vm, 7, &index), EEXIST);
    f.fail_start = 1;
    expect_error(hv_gunyah_start(&vm), EIO);
    assert(!vm.started);
    f.fail_start = 0;
    assert(hv_gunyah_start(&vm) == 0);
    expect_error(hv_gunyah_start(&vm), EBUSY);
    expect_error(hv_gunyah_set_dtb(&vm, 0, 4096), EBUSY);
    expect_error(hv_gunyah_set_memory(&vm, 0, flags, 0, 4096, memory), EBUSY);
    expect_error(hv_gunyah_add_vcpu(&vm, 8, &index), EBUSY);
    hv_gunyah_destroy(&vm);
    assert(f.maps == 1 && f.unmaps == 1 && f.vcpu_closed == 1 && f.vm_closed == 1);
    free(memory);
}

static void test_explicit_memory_modes(void) {
    /* Exercise identical argument validation through both public APIs, and
     * prove an error never retries, splits the region or switches ABI mode. */
    typedef int (*MemoryApi)(HvGunyah *, uint32_t, uint32_t, uint64_t, uint64_t, void *);
    const MemoryApi apis[] = { hv_gunyah_set_memory, hv_gunyah_lend_memory };
    const unsigned long requests[] = { GH_VM_SET_USER_MEM_REGION, GH_VM_ANDROID_LEND_USER_MEM };
    for (size_t mode = 0; mode < sizeof(apis) / sizeof(apis[0]); ++mode) {
        HvGunyah vm;
        Fake f;
        init(&vm, &f);
        void *memory = aligned_alloc(4096, 8192);
        assert(memory);
        uint32_t flags = GH_MEM_ALLOW_READ | GH_MEM_ALLOW_EXEC;
        int calls = f.calls;
        assert(apis[mode](&vm, 73, flags, 0x80000000, 8192, memory) == 0);
        assert(f.calls == calls + 1 && f.last_request == requests[mode]);
        assert(f.memory.label == 73 && f.memory.flags == flags);
        assert(f.memory.guest_phys_addr == 0x80000000 && f.memory.memory_size == 8192);
        assert(f.memory.userspace_addr == (uintptr_t)memory);
        calls = f.calls;
        expect_error(apis[mode](&vm, 0, flags, 1, 4096, memory), EINVAL);
        expect_error(apis[mode](&vm, 0, flags, 0, 1, memory), EINVAL);
        expect_error(apis[mode](&vm, 0, flags, 0, 0, memory), EINVAL);
        expect_error(apis[mode](&vm, 0, flags, 0, 4096, NULL), EINVAL);
        expect_error(apis[mode](&vm, 0, flags, 0, 4096, (char *)memory + 1), EINVAL);
        expect_error(apis[mode](&vm, 0, 8, 0, 4096, memory), EINVAL);
        expect_error(apis[mode](&vm, 0, flags, UINT64_MAX - 4095, 4096, memory), EOVERFLOW);
        expect_error(apis[mode](&vm, 0, flags, 0, 4096,
                                (void *)(UINTPTR_MAX - 4095)), EOVERFLOW);
        assert(f.calls == calls);
        f.fail_memory = 1;
        expect_error(apis[mode](&vm, 91, flags, 0x80000000, 8192, memory), EPERM);
        assert(f.calls == calls + 1 && f.last_request == requests[mode]);
        assert(f.memory.label == 91 && f.memory.flags == flags);
        assert(f.memory.memory_size == 8192);
        size_t index;
        assert(hv_gunyah_add_vcpu(&vm, 7, &index) == 0);
        assert(hv_gunyah_start(&vm) == 0);
        calls = f.calls;
        expect_error(apis[mode](&vm, 0, flags, 0, 4096, memory), EBUSY);
        assert(f.calls == calls);
        hv_gunyah_destroy(&vm);
        expect_error(apis[mode](&vm, 0, flags, 0, 4096, memory), EBADF);
        free(memory); /* This fake kernel never actually lends physical pages. */
    }
}

static void test_vcpu_rollback(void) {
    for (int step = 0; step < 6; ++step) {
        HvGunyah vm;
        Fake f;
        init(&vm, &f);
        if (step == 0) f.fail_add = 1;
        if (step == 1) f.fail_size = 1;
        if (step == 2) f.short_size = 1;
        if (step == 3) f.unaligned_size = 1;
        if (step >= 4) f.fail_map = 1;
        if (step == 5) f.fail_remove = 1;
        int error = step == 0 ? ENOSPC : step == 1 ? ENODEV :
                    step < 4 ? EPROTO : ENOMEM;
        size_t index = 99;
        expect_error(hv_gunyah_add_vcpu(&vm, 7, &index), error);
        assert(index == 99 && vm.vcpu_count == 0 && f.maps == 0 && f.unmaps == 0);
        assert(f.vcpu_closed == (step != 0));
        assert(f.removes == (step != 0));
        assert(!f.function_live);
        if (step == 5) assert(!vm.initialized && f.vm_closed == 1);
        else {
            f.fail_add = f.fail_size = f.short_size = f.unaligned_size = f.fail_map = 0;
            assert(hv_gunyah_add_vcpu(&vm, 7, &index) == 0 && index == 0);
        }
        hv_gunyah_destroy(&vm);
        assert(f.vm_closed == 1 && f.maps == f.unmaps);
    }
}

typedef struct Bus { int reads, writes, fail; } Bus;
static int bus_read(void *opaque, uint64_t address, uint8_t *data, uint32_t length) {
    Bus *bus = opaque;
    assert(address == 0x90000000 && length == 4);
    ++bus->reads;
    if (bus->fail) { errno = EFAULT; return -1; }
    const uint8_t bytes[] = { 0x12, 0x34, 0x56, 0x78 };
    memcpy(data, bytes, sizeof(bytes));
    return 0;
}
static int bus_write(void *opaque, uint64_t address, const uint8_t *data, uint32_t length) {
    Bus *bus = opaque;
    assert(address == 0x90000000 && length == 4);
    assert(data[0] == 0xa5 && data[3] == 0x5a);
    ++bus->writes;
    return 0;
}
static void next_mmio(Fake *f, int write) {
    memset(&f->next, 0, sizeof(f->next));
    f->next.exit_reason = GH_VCPU_EXIT_MMIO;
    f->next.mmio.phys_addr = 0x90000000;
    f->next.mmio.len = 4;
    f->next.mmio.is_write = (uint8_t)write;
    f->next.mmio.data[0] = 0xa5;
    f->next.mmio.data[3] = 0x5a;
}
static void test_mmio_status_exit(void) {
    HvGunyah vm;
    Fake f;
    Bus bus = {0};
    HvGunyahMmio mmio = { bus_read, bus_write, &bus };
    HvGunyahStatus status;
    runnable(&vm, &f);
    next_mmio(&f, 0);
    assert(hv_gunyah_run(&vm, 0, &mmio, &status) == HV_GUNYAH_MMIO_HANDLED);
    assert(bus.reads == 1 && status.status == 0);
    memcpy(f.expected_read, f.mapped->mmio.data, 4);
    f.expect_read_completion = 1;
    next_mmio(&f, 1);
    assert(hv_gunyah_run(&vm, 0, &mmio, &status) == HV_GUNYAH_MMIO_HANDLED);
    assert(bus.writes == 1 && !f.expect_read_completion);
    assert(hv_gunyah_request_exit(&vm, 0) == 0);
    assert(f.mapped->immediate_exit == 1);
    expect_error(hv_gunyah_run(&vm, 0, &mmio, &status), EINTR);
    assert(f.mapped->immediate_exit == 1); /* run never loses a stop request */
    assert(hv_gunyah_clear_exit(&vm, 0) == 0);
    f.fail_run = 1;
    expect_error(hv_gunyah_run(&vm, 0, &mmio, &status), EAGAIN);
    f.fail_run = 0;
    memset(&f.next, 0, sizeof(f.next));
    f.next.exit_reason = GH_VCPU_EXIT_STATUS;
    for (int state = GH_VM_STATUS_LOAD_FAILED; state <= GH_VM_STATUS_CRASHED; ++state) {
        f.next.status.status = (enum gh_vm_status)state;
        f.next.status.exit_info.type = 0x1234;
        f.next.status.exit_info.reason_size = 4;
        memcpy(f.next.status.exit_info.reason, "abcd", 4);
        assert(hv_gunyah_run(&vm, 0, NULL, &status) == HV_GUNYAH_VM_STATUS);
        assert(status.status == (enum gh_vm_status)state);
        if (state == GH_VM_STATUS_EXITED) {
            assert(status.exit_info.type == 0x1234 && status.exit_info.reason_size == 4);
            assert(!memcmp(status.exit_info.reason, "abcd", 4));
        } else assert(status.exit_info.reason_size == 0);
    }
    expect_error(hv_gunyah_request_exit(&vm, 1), EINVAL);
    expect_error(hv_gunyah_run(&vm, 1, &mmio, &status), EINVAL);
    expect_error(hv_gunyah_run(&vm, 0, &mmio, NULL), EINVAL);
    hv_gunyah_destroy(&vm);
    expect_error(hv_gunyah_run(&vm, 0, &mmio, &status), EBADF);
    expect_error(hv_gunyah_request_exit(&vm, 0), EBADF);
}
static void test_malformed_exits(void) {
    for (int scenario = 0; scenario < 10; ++scenario) {
        HvGunyah vm;
        Fake f;
        Bus bus = {0};
        HvGunyahMmio mmio = { bus_read, bus_write, &bus };
        HvGunyahStatus status;
        runnable(&vm, &f);
        next_mmio(&f, 0);
        int error = EPROTO;
        if (scenario == 0) f.next.mmio.len = 0;
        if (scenario == 1) f.next.mmio.len = 9;
        if (scenario == 2) f.next.mmio.len = 3;
        if (scenario == 3) f.next.mmio.is_write = 2;
        if (scenario == 4) f.next.mmio.phys_addr = UINT64_MAX;
        if (scenario == 5) f.next.exit_reason = 0xdead;
        if (scenario == 6) {
            f.next.exit_reason = GH_VCPU_EXIT_STATUS;
            f.next.status.status = GH_VM_STATUS_EXITED;
            f.next.status.exit_info.reason_size = GH_VM_MAX_EXIT_REASON_SIZE + 1;
        }
        if (scenario == 7) { mmio.read = NULL; error = ENOSYS; }
        if (scenario == 8) { bus.fail = 1; error = EFAULT; }
        if (scenario == 9) {
            f.next.exit_reason = GH_VCPU_EXIT_STATUS;
            f.next.status.status = (enum gh_vm_status)99;
        }
        expect_error(hv_gunyah_run(&vm, 0, &mmio, &status), error);
        assert(status.status == 0);
        int runs = f.runs;
        expect_error(hv_gunyah_run(&vm, 0, &mmio, &status), EIO);
        assert(f.runs == runs); /* Never resume an uncompleted MMIO read. */
        hv_gunyah_destroy(&vm);
    }
}
static void test_eventfds(void) {
    HvGunyah vm;
    Fake f;
    init(&vm, &f);
    assert(hv_gunyah_irqfd(&vm, 99, 21, GH_IRQFD_FLAGS_LEVEL, 0) == 0);
    assert(f.irq.fd == 99 && f.irq.label == 21 && f.irq.flags == GH_IRQFD_FLAGS_LEVEL);
    assert(hv_gunyah_irqfd(&vm, 99, 21, GH_IRQFD_FLAGS_LEVEL, 1) == 0);
    assert(f.last_request == GH_VM_REMOVE_FUNCTION);
    assert(hv_gunyah_ioeventfd(&vm, 98, 0x9000, 8, 0x1234,
                              GH_IOEVENTFD_FLAGS_DATAMATCH, 0) == 0);
    assert(f.ioevent.fd == 98 && f.ioevent.addr == 0x9000 && f.ioevent.len == 8);
    assert(f.ioevent.datamatch == 0x1234 && f.ioevent.flags == GH_IOEVENTFD_FLAGS_DATAMATCH);
    assert(hv_gunyah_ioeventfd(&vm, 98, 0x9000, 8, 0x1234,
                              GH_IOEVENTFD_FLAGS_DATAMATCH, 1) == 0);
    assert(f.last_request == GH_VM_REMOVE_FUNCTION);
    assert(hv_gunyah_ioeventfd(&vm, 98, 0x9000, 0, 0, 0, 0) == 0);
    int calls = f.calls;
    expect_error(hv_gunyah_irqfd(&vm, -1, 0, 0, 0), EINVAL);
    expect_error(hv_gunyah_irqfd(&vm, 99, 0, 2, 0), EINVAL);
    expect_error(hv_gunyah_irqfd(&vm, 99, 0, 0, 2), EINVAL);
    expect_error(hv_gunyah_ioeventfd(&vm, 98, 0, 3, 0, 0, 0), EINVAL);
    expect_error(hv_gunyah_ioeventfd(&vm, 98, 0, 1, 0, 2, 0), EINVAL);
    expect_error(hv_gunyah_ioeventfd(&vm, 98, UINT64_MAX, 8, 0, 0, 0), EOVERFLOW);
    assert(f.calls == calls);
    hv_gunyah_destroy(&vm); /* Eventfds 98/99 must not be closed by userspace. */
    assert(f.vm_closed == 1 && f.vcpu_closed == 0);
}

int main(void) {
    test_owned_lifecycle();
    test_configuration();
    test_explicit_memory_modes();
    test_vcpu_rollback();
    test_mmio_status_exit();
    test_malformed_exits();
    test_eventfds();
    puts("gunyah: lifecycle, ownership, rollback, MMIO, status, exit and eventfd tests passed");
    return 0;
}
