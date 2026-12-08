#include "virtio_gpu.h"
#include "winvirt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>

static uint8_t blob[4096];
static _Alignas(16384) uint8_t scanout_ram[2 * 64 * 64 * 4];
static uint8_t scanout_blob[64 * 64 * 4];
static unsigned transfer_reads;
static int readback_result;
static uint8_t readback_value = 0x42;
static unsigned maps, unmaps, resets, unrefs, rejected_fences;
static HvFbDisplay *checked_scanout;
static int scanout_was_live_on_unmap;
static uint32_t queried_capset, filled_capset, filled_version, created_context, created_flags;
static uint32_t fence_context, fence_ring;
static uint64_t fence_token;
static unsigned context_creates, context_fences, global_fences, submissions;
static unsigned context_destroys;
static uint32_t destroyed_context;
static int context_live;

static int check(int condition, const char *name) {
    printf("%s: GPU protocol %s\n", condition ? "PASS" : "FAIL", name);
    return !condition;
}

static int create_3d(HvGpuCreateArgs *args, struct iovec *iov, uint32_t count) {
    (void)iov; (void)count;
    return args->handle && args->width == 128 && args->height == 64 &&
        args->format == 67 ? 0 : -1;
}

static int create_blob(const HvGpuBlobArgs *args) {
    return args->size == sizeof blob ? 0 : -1;
}

static int map_blob(uint32_t id, void **ptr, uint64_t *size) {
    maps++;
    *ptr = id == 800 ? scanout_blob : blob;
    *size = id == 800 ? sizeof scanout_blob : sizeof blob;
    return 0;
}

static int unmap_blob(uint32_t id) {
    (void)id;
    if (checked_scanout) scanout_was_live_on_unmap = checked_scanout->fb_host == scanout_blob;
    unmaps++;
    return 0;
}

static int map_info(uint32_t id, uint32_t *info) {
    (void)id;
    *info = 1;
    return 0;
}

static int scanout_info(int id, HvGpuResourceInfo *info) {
    if (id != 800 && id != 256) return -1;
    if (id == 256) {
        info->virgl_format = 67;
        info->width = 64;
        info->height = 64;
        info->stride = 64 * 4;
        return 0;
    }
    info->virgl_format = 67;
    return 0;
}

static int read_3d(uint32_t id, uint32_t ctx_id, uint32_t level, uint32_t stride,
                   uint32_t layer_stride, HvGpuBox *box, uint64_t offset,
                   struct iovec *iov, int count) {
    if (id != 256 || ctx_id || level || offset || layer_stride ||
        stride != 128 * 4 || !box || box->x || box->y || box->z || box->depth != 1 ||
        box->width != 128 || box->height != 64 || count != 1 || !iov ||
        !iov[0].iov_base || iov[0].iov_len != 128 * 64 * 4) return -1;
    transfer_reads++;
    uint8_t *destination = iov[0].iov_base;
    for (unsigned index = 0; index < iov[0].iov_len; index += 4) {
        destination[index] = readback_value;
        destination[index + 1] = (index / 4) % 128;
        destination[index + 2] = (index / 4) / 128;
        destination[index + 3] = 255;
    }
    return readback_result;
}

static int attach_scanout_backing(int id, struct iovec *iov, int count) {
    return id == 256 && count == 1 && iov ? 0 : -1;
}

static void detach_scanout_backing(int id, struct iovec **iov, int *count) {
    (void)id;
    *iov = NULL;
    *count = 0;
}

static void reset_renderer(void) { resets++; }
static void unref(uint32_t id) { (void)id; unrefs++; }
static void poll_renderer(void) {}
static void bind_renderer(void) {}
static unsigned release_renderer(void) { return 1; }

static int reject_fence(int id, uint32_t ctx_id) {
    (void)id; (void)ctx_id;
    rejected_fences++;
    return -1;
}

static void capset_info(uint32_t id, uint32_t *version, uint32_t *size) {
    queried_capset = id;
    *version = id == 7 ? 1 : 0;
    *size = id == 7 ? 8 : id == 4 ? 24 : 0;
}

static void fill_capset(uint32_t id, uint32_t version, void *caps) {
    filled_capset = id;
    filled_version = version;
    memset(caps, id, id == 4 ? 24 : 8);
}

static int create_context(uint32_t id, uint32_t flags, uint32_t len, const char *name) {
    context_creates++;
    created_context = id;
    created_flags = flags;
    context_live = id && len == 5 && !memcmp(name, "venus", 5);
    return context_live ? 0 : -1;
}

static void destroy_context(uint32_t id) {
    context_destroys++;
    destroyed_context = id;
    context_live = 0;
}

static int submit_context(void *buffer, int ctx_id, int words) {
    (void)buffer;
    submissions++;
    return words == 1 && (ctx_id == 9 || ctx_id == 0) ? 0 : -1;
}

static int context_fence(uint32_t ctx_id, uint32_t flags, uint32_t ring, uint64_t token) {
    context_fences++;
    fence_context = ctx_id;
    fence_ring = ring;
    fence_token = token;
    return flags || !context_live ? -1 : 0;
}

static int global_fence(int token, uint32_t ctx_id) {
    (void)token;
    global_fences++;
    fence_context = ctx_id;
    return -1; /* NO_VIRGL has no GL timeline. */
}

static void setup_queue(HvVirtioGpu *gpu, uint8_t *ram) {
    memset(ram, 0, 4096);
    gpu->vio.q[0] = (HvVirtq){.size=8, .enabled=1, .desc=0x10000,
        .avail=0x10100, .used=0x10200, .msix_vector=0xffff};
}

static uint32_t command_buffer(HvVirtioGpu *gpu, uint8_t *ram, const uint32_t *request,
                               uint32_t length, uint32_t flags) {
    uint32_t type = request[0];
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } desc[] = {
        {0x10400, length, 1, 1}, {0x10800, type == 0x10a ? 1056 : type == 0x100 ? 408 : 64, 2, 0}
    };
    memcpy(ram, desc, sizeof desc);
    if (length <= 0x400) memcpy(ram + 0x400, request, length);
    else {
        uint8_t *large = hv_phys_ptr(gpu->vio.m, 0x14000, length);
        if (!large) return 0;
        memcpy(large, request, length);
        desc[0].addr = 0x14000;
        memcpy(ram, desc, sizeof desc);
    }
    memset(ram + 0x800, 0, 64);
    uint16_t *avail = (uint16_t *)(ram + 0x100);
    uint16_t *used = (uint16_t *)(ram + 0x200);
    avail[2 + avail[1] % 8] = 0;
    avail[1]++;
    gpu->vio.notify(&gpu->vio, 0);
    if (flags & 1) hv_virtio_gpu_poll(gpu);
    if (used[1] != avail[1]) return 0;
    uint32_t response;
    memcpy(&response, ram + 0x800, sizeof response);
    return response;
}

static uint32_t command_flags(HvVirtioGpu *gpu, uint8_t *ram, uint32_t type,
                              uint32_t id, uint64_t offset, uint32_t flags) {
    uint32_t request[18] = {type};
    request[1] = flags;
    request[6] = id;
    if (type == 0x101) {
        request[7] = 1;
        request[8] = request[9] = 64;
    } else if (type == 0x10c) {
        request[7] = 2;
        request[8] = 1;
        request[12] = sizeof blob;
    } else if (type == 0x204) {
        request[7] = 2;
        request[8] = 67;
        request[10] = 128;
        request[11] = 64;
        request[12] = request[13] = 1;
    } else if (type == 0x208) {
        request[8] = (uint32_t)offset;
        request[9] = offset >> 32;
    }
    return command_buffer(gpu, ram, request, sizeof request, flags);
}

static uint32_t command(HvVirtioGpu *gpu, uint8_t *ram, uint32_t type,
                        uint32_t id, uint64_t offset) {
    return command_flags(gpu, ram, type, id, offset, 0);
}

static struct {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_t owner;
    int owner_set, wrong_thread, blocked, entered, fences, reject, reset_count;
    uint64_t token;
} worker_test = {
    .mutex = PTHREAD_MUTEX_INITIALIZER,
    .condition = PTHREAD_COND_INITIALIZER
};

static void check_worker_thread(void) {
    pthread_mutex_lock(&worker_test.mutex);
    if (!worker_test.owner_set) {
        worker_test.owner = pthread_self();
        worker_test.owner_set = 1;
    } else if (!pthread_equal(worker_test.owner, pthread_self())) worker_test.wrong_thread++;
    pthread_mutex_unlock(&worker_test.mutex);
}

static void worker_bind(void) { check_worker_thread(); }
static void worker_poll(void) { check_worker_thread(); }
static void worker_reset(void) {
    check_worker_thread();
    pthread_mutex_lock(&worker_test.mutex);
    worker_test.reset_count++;
    pthread_mutex_unlock(&worker_test.mutex);
}

static int worker_submit(void *buffer, int ctx_id, int words) {
    (void)buffer; (void)ctx_id; (void)words;
    check_worker_thread();
    pthread_mutex_lock(&worker_test.mutex);
    worker_test.entered++;
    pthread_cond_broadcast(&worker_test.condition);
    while (worker_test.blocked) pthread_cond_wait(&worker_test.condition, &worker_test.mutex);
    pthread_mutex_unlock(&worker_test.mutex);
    return 0;
}

static int worker_fence(uint32_t ctx_id, uint32_t flags, uint32_t ring, uint64_t token) {
    (void)ctx_id; (void)flags; (void)ring;
    check_worker_thread();
    pthread_mutex_lock(&worker_test.mutex);
    worker_test.fences++;
    worker_test.token = token;
    int reject = worker_test.reject;
    pthread_cond_broadcast(&worker_test.condition);
    pthread_mutex_unlock(&worker_test.mutex);
    return reject ? -1 : 0;
}

static int worker_event(int *value, int expected) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 3;
    pthread_mutex_lock(&worker_test.mutex);
    while (*value < expected) {
        if (pthread_cond_timedwait(&worker_test.condition, &worker_test.mutex, &deadline) == ETIMEDOUT) break;
    }
    int result = *value >= expected;
    pthread_mutex_unlock(&worker_test.mutex);
    return result;
}

static int worker_used(HvVirtioGpu *gpu, uint8_t *ram, uint16_t expected) {
    struct timespec wait = {.tv_nsec=1000000};
    for (unsigned attempt = 0; attempt < 3000; attempt++) {
        hv_dev_lock(gpu->vio.m);
        uint16_t used = *(uint16_t *)(ram + 0x202);
        hv_dev_unlock(gpu->vio.m);
        if (used == expected) return 1;
        nanosleep(&wait, NULL);
    }
    return 0;
}

static HvGpuContext replayed[8];
static unsigned replay_count, replay_fail, replay_destroy_count;
static uint32_t replay_destroyed[8];
static int replay_worker;

static int replay_create(uint32_t id, uint32_t flags, uint32_t nlen, const char *name) {
    if (replay_worker) check_worker_thread();
    unsigned index = replay_count++;
    if (index < 8) {
        replayed[index] = (HvGpuContext){.id=id, .flags=flags, .nlen=nlen};
        memcpy(replayed[index].name, name, nlen);
    }
    return replay_count == replay_fail ? -1 : 0;
}

static void replay_destroy(uint32_t id) {
    if (replay_worker) check_worker_thread();
    if (replay_destroy_count < 8) replay_destroyed[replay_destroy_count] = id;
    replay_destroy_count++;
}

static int test_restore_contexts(HvVirtioGpu *gpu, uint8_t *ram) {
    gpu->vio.reset(&gpu->vio);
    gpu->backend.capset_id = 7;
    gpu->backend.available = 1;
    gpu->backend.virgl2_size = 0;
    gpu->backend.context_create_with_flags = replay_create;
    gpu->backend.context_destroy = replay_destroy;
    gpu->backend.submit_cmd = submit_context;
    HvGpuContext second = {.id=82, .flags=7, .nlen=64};
    memset(second.name, 'z', sizeof second.name);
    HvGpuContext first = {.next=&second, .id=81, .flags=7, .nlen=4, .name="test"};
    unsigned submits_before = submissions;
    replay_count = replay_destroy_count = 0;
    replay_fail = 2;
    int failed = check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 &&
        errno == EIO && !gpu->contexts && replay_count == 2 && replay_destroy_count == 1 &&
        replay_destroyed[0] == 81 && first.next == &second,
        "context replay failure rolls back only successful creates and keeps caller ownership");
    replay_count = replay_destroy_count = replay_fail = 0;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == 0 &&
        replay_count == 2 && replayed[0].id == first.id && replayed[0].flags == first.flags &&
        replayed[0].nlen == first.nlen && !memcmp(replayed[0].name, first.name, first.nlen) &&
        replayed[1].id == second.id && replayed[1].flags == second.flags &&
        replayed[1].nlen == 64 && !memcmp(replayed[1].name, second.name, 64) &&
        gpu->contexts != &first && gpu->contexts->next != &second &&
        submissions == submits_before && !gpu->checkpoint_dirty,
        "Neptune replay clones exact IDs flags and full length names without submit");
    gpu->vio.status = 4;
    failed += check(hv_virtio_gpu_snapshot_check(gpu) == 0,
        "pristine Neptune contexts support metadata-only snapshots");
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 && errno == EBUSY,
        "context replay rejects a nonempty destination");
    setup_queue(gpu, ram);
    uint32_t bad_submit[6] = {0x207};
    failed += check(command_buffer(gpu, ram, bad_submit, sizeof bad_submit, 0) == 0x1205 &&
        gpu->checkpoint_dirty && hv_virtio_gpu_snapshot_check(gpu) == -1 && errno == ENOTSUP &&
        submissions == submits_before, "even malformed SUBMIT_3D dirties checkpoint before dispatch");
    gpu->vio.reset(&gpu->vio);
    failed += check(!gpu->contexts && !gpu->checkpoint_dirty,
        "device reset frees context metadata and clears submission history");
    setup_queue(gpu, ram);
    failed += check(command_buffer(gpu, ram, bad_submit, sizeof(uint32_t), 0) == 0x1205 &&
        gpu->checkpoint_dirty, "even an opcode-only submit conservatively dirties checkpoint");
    gpu->vio.reset(&gpu->vio);
    for (unsigned fail = 0; fail < 2; fail++) {
        setup_queue(gpu, ram);
        uint32_t submit[9] = {0x207, 0, 0, 0, fail ? 99 : 9, 0, 4, 0, 0};
        failed += check(command_buffer(gpu, ram, submit, sizeof submit, 0) ==
            (fail ? 0x1200u : 0x1100u) && gpu->checkpoint_dirty &&
            hv_virtio_gpu_snapshot_check(gpu) == -1 && errno == ENOTSUP,
            "successful and renderer-rejected submits both prohibit checkpoint replay");
        gpu->vio.reset(&gpu->vio);
    }
    first.id = second.id;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 && errno == EINVAL,
        "context replay rejects duplicate IDs before renderer calls");
    first.id = 81;
    first.next = &first;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 && errno == EINVAL,
        "context replay rejects cyclic input");
    first.next = &second;
    for (unsigned invalid = 0; invalid < 3; invalid++) {
        first.id = invalid == 0 ? 0 : 81;
        first.flags = invalid == 1 ? 4 : 7;
        first.nlen = invalid == 2 ? 65 : 4;
        failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 && errno == EINVAL,
            "context replay validates ID capset flags and name length");
    }
    first.nlen = 4;
    HvVirtioGpuResource resource = {.id=1};
    gpu->resources = &resource;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 && errno == EBUSY,
        "context replay refuses resources even without host backing");
    gpu->resources = NULL;
    gpu->backend.capset_id = 4;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &first) == -1 && errno == ENOTSUP,
        "Venus context replay remains unsupported");
    return failed;
}

static unsigned owner_archive_calls;
static uint64_t owner_archive_tag(void) { check_worker_thread(); return 0x12345678; }
static int owner_archive_control(uint32_t id, int import, uint64_t tag, int fd) {
    check_worker_thread();
    owner_archive_calls++;
    return id == 83 && !import && tag == 0x12345678 && fd == 0 ? 0 : EINVAL;
}

static int test_worker(HvVirtioGpu *gpu, uint8_t *ram) {
    HvGpuCallbacks callbacks = gpu->backend.callbacks;
    gpu->backend = (HvVirtioGpuBackend){.available=1, .capset_id=4, .capset_size=24,
        .virgl2_size=8, .force_ctx_0=worker_bind, .release_egl_thread=release_renderer,
        .submit_cmd=worker_submit, .context_create_fence=worker_fence,
        .poll=worker_poll, .reset=worker_reset, .callbacks=callbacks,
        .context_create_with_flags=replay_create, .context_destroy=replay_destroy};
    setup_queue(gpu, ram);
    gpu->vio.status = 4;
    worker_test.blocked = 1;
    if (hv_virtio_gpu_start_worker(gpu)) return check(0, "dedicated worker starts");
    uint32_t submit[9] = {0x207, 0, 123, 0, 9, 5, 4, 0, 0};
    hv_dev_lock(gpu->vio.m);
    command_buffer(gpu, ram, submit, sizeof submit, 0);
    hv_dev_unlock(gpu->vio.m);
    int failed = check(worker_event(&worker_test.entered, 1), "worker receives the queued renderer submit");
    int unlocked = pthread_mutex_trylock(&gpu->vio.m->dev_mu) == 0;
    failed += check(unlocked, "a blocked GPU submit does not hold the device lock");
    if (unlocked) {
        gpu->vio.pci.bar_write(&gpu->vio.pci, 4, 0x14, 0, 1);
        setup_queue(gpu, ram);
        gpu->vio.status = 4;
        uint32_t display[6] = {0x100};
        command_buffer(gpu, ram, display, sizeof display, 0);
        pthread_mutex_unlock(&gpu->vio.m->dev_mu);
    }
    pthread_mutex_lock(&worker_test.mutex);
    worker_test.blocked = 0;
    pthread_cond_broadcast(&worker_test.condition);
    pthread_mutex_unlock(&worker_test.mutex);
    failed += check(unlocked && worker_used(gpu, ram, 1) &&
        *(uint32_t *)(ram + 0x800) == 0x1101 && gpu->worker_stale &&
        gpu->worker_resets == 1, "reset drops the old submit reply before completing the new queue");

    submit[1] = 3;
    hv_dev_lock(gpu->vio.m);
    command_buffer(gpu, ram, submit, sizeof submit, 0);
    hv_dev_unlock(gpu->vio.m);
    failed += check(worker_event(&worker_test.fences, 1), "worker registers an asynchronous context fence");
    hv_dev_lock(gpu->vio.m);
    failed += check(*(uint16_t *)(ram + 0x202) == 1, "an unfinished worker fence never reports success");
    hv_dev_unlock(gpu->vio.m);
    pthread_mutex_lock(&worker_test.mutex);
    uint64_t token = worker_test.token;
    pthread_mutex_unlock(&worker_test.mutex);
    gpu->backend.callbacks.write_context_fence(gpu, 9, 5, token);
    failed += check(worker_used(gpu, ram, 2) && *(uint32_t *)(ram + 0x800) == 0x1100,
        "worker polls and retires a real asynchronous fence");

    pthread_mutex_lock(&worker_test.mutex);
    worker_test.reject = 1;
    pthread_mutex_unlock(&worker_test.mutex);
    hv_dev_lock(gpu->vio.m);
    command_buffer(gpu, ram, submit, sizeof submit, 0);
    hv_dev_unlock(gpu->vio.m);
    failed += check(worker_used(gpu, ram, 3) && *(uint32_t *)(ram + 0x800) == 0x1200,
        "worker preserves a renderer fence creation failure");

    hv_virtio_gpu_pause_worker(gpu, 1);
    hv_dev_lock(gpu->vio.m);
    uint32_t display[6] = {0x100};
    command_buffer(gpu, ram, display, sizeof display, 0);
    failed += check(*(uint16_t *)(ram + 0x202) == 3 && hv_virtio_gpu_poll(gpu),
        "paused worker leaves queued descriptors untouched");
    hv_dev_unlock(gpu->vio.m);
    hv_virtio_gpu_restore_outputs(gpu);
    pthread_mutex_lock(&gpu->resource_mu);
    gpu->checkpoint_dirty = 0;
    gpu->backend.capset_id = 7;
    pthread_mutex_unlock(&gpu->resource_mu);
    HvGpuContext context = {.id=83, .flags=7, .nlen=6, .name="paused"};
    replay_worker = 1;
    HvGpuContext later = {.id=84, .flags=7};
    context.next = &later;
    replay_count = replay_destroy_count = 0;
    replay_fail = 2;
    int worker_submits = worker_test.entered;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &context) == -1 && errno == EIO &&
        !gpu->contexts && replay_count == 2 && replay_destroy_count == 1 &&
        replay_destroyed[0] == 83 && *(uint16_t *)(ram + 0x202) == 3 &&
        worker_test.entered == worker_submits,
        "paused worker rolls back failed replay without submit or guest queue processing");
    context.next = NULL;
    replay_count = replay_destroy_count = replay_fail = 0;
    failed += check(hv_virtio_gpu_restore_contexts(gpu, &context) == 0 &&
        replay_count == 1 && replayed[0].id == 83 && replayed[0].flags == 7 &&
        replayed[0].nlen == 6 && !memcmp(replayed[0].name, "paused", 6) &&
        gpu->contexts && gpu->contexts != &context && gpu->worker_paused &&
        *(uint16_t *)(ram + 0x202) == 3,
        "paused owner worker replays contexts without releasing queued guest descriptors");
    gpu->backend.neptune_creation_control = owner_archive_control;
    gpu->backend.neptune_creation_contract_tag = owner_archive_tag;
    uint64_t archive_tag = 0;
    failed += check(hv_virtio_gpu_context_archive(gpu, 83, 0, 0, &archive_tag) == -1 &&
        errno == EBUSY && !owner_archive_calls,
        "archive request rejects queued work before calling renderer");
    hv_virtio_gpu_pause_worker(gpu, 0);
    failed += check(worker_used(gpu, ram, 4) && *(uint32_t *)(ram + 0x800) == 0x1101,
        "resuming the worker processes the retained queue notification");
    hv_virtio_gpu_pause_worker(gpu, 1);
    failed += check(!hv_virtio_gpu_context_archive(gpu, 83, 0, 0, &archive_tag) &&
        archive_tag == 0x12345678 && owner_archive_calls == 1 && gpu->worker_paused,
        "paused archive export and contract query run on renderer owner thread");
    archive_tag++;
    failed += check(hv_virtio_gpu_context_archive(gpu, 83, 1, 0, &archive_tag) == -1 &&
        errno == ENOTSUP && owner_archive_calls == 1,
        "archive contract mismatch rejects before renderer import");
    hv_virtio_gpu_stop(gpu);
    replay_worker = 0;
    failed += check(!worker_test.wrong_thread && worker_test.owner_set &&
        !pthread_equal(worker_test.owner, pthread_self()) && worker_test.reset_count >= 2,
        "renderer bind, submit, fences, poll and reset share one thread, including paused shutdown");
    return failed;
}

static int test_capsets_and_fences(HvVirtioGpu *gpu, uint8_t *ram) {
    HvGpuCallbacks callbacks = gpu->backend.callbacks;
    hv_virtio_gpu_backend_close(&gpu->backend);
    gpu->backend = (HvVirtioGpuBackend){.available=1, .callbacks=callbacks,
        .get_cap_set=capset_info, .fill_caps=fill_capset,
        .context_create_with_flags=create_context, .context_destroy=destroy_context,
        .resource_create_blob=create_blob,
        .resource_unref=unref, .submit_cmd=submit_context,
        .create_fence=global_fence, .context_create_fence=context_fence,
        .reset=reset_renderer, .poll=poll_renderer};
    int failed = 0;
    uint32_t *response = (uint32_t *)(ram + 0x800);
    uint16_t *used = (uint16_t *)(ram + 0x200);
    uint8_t zeros[48] = {0};
    for (unsigned mode = 0; mode < 3; mode++) {
        uint32_t id = mode == 2 ? 4 : 7;
        gpu->backend.capset_id = mode == 0 ? 0 : id;
        gpu->backend.capset_version = mode == 2 ? 0 : 1;
        gpu->backend.capset_size = mode == 2 ? 24 : 8;
        gpu->vio.reset(&gpu->vio);
        setup_queue(gpu, ram);
        gpu->vio.pci.bar_write(&gpu->vio.pci, 4, 8, 0, 4);
        gpu->vio.pci.bar_write(&gpu->vio.pci, 4, 12, UINT32_MAX, 4);
        uint64_t budget = gpu->vio.pci.bar_read(&gpu->vio.pci, 4, 0x2038, 8);
        failed += check(gpu->vio.config_len == 64 &&
            gpu->vio.pci.config[0x2e] == (id == 4 ? 0 : 0x10) &&
            gpu->vio.pci.config[0x2f] == (id == 4 ? 0x11 : 0) &&
            gpu->vio.pci.bar_read(&gpu->vio.pci, 4, 0x200c, 4) == 1 &&
            (gpu->vio.driver_features & 0x1b) == 0x1b &&
            !(gpu->vio.features & ((1ull << 6) | (1ull << 7))) &&
            !memcmp(gpu->vio.config + 16, zeros, 32) &&
            (id == 4 ? ((gpu->vio.driver_features & (1ull << 8)) &&
                !memcmp(gpu->vio.config + 48, "DVMVRAM1", 8) && budget == (512ull << 20)) :
                (!(gpu->vio.features & (1ull << 8)) && !memcmp(gpu->vio.config + 48, zeros, 16))),
            mode == 0 ? "default Neptune handshake has one capset and no Venus extensions" :
            mode == 1 ? "explicit Neptune handshake remains compatible" :
            "Venus negotiates feature 8, 512 MiB budget and subsystem device 0x1100");
        uint32_t info[8] = {0x108};
        queried_capset = 0;
        failed += check(command_buffer(gpu, ram, info, sizeof info, 0) == 0x1102 &&
            response[6] == id && response[7] == gpu->backend.capset_version &&
            response[8] == gpu->backend.capset_size && !queried_capset,
            "capset index zero reports selected backend metadata including version zero");
        info[6] = 1;
        failed += check(command_buffer(gpu, ram, info, sizeof info, 0) == 0x1205 &&
            command_buffer(gpu, ram, info, sizeof info - 4, 0) == 0x1205,
            "single-mode enumeration rejects an extra index and truncated request");
        uint32_t caps[8] = {0x109, 0, 0, 0, 0, 0, id, gpu->backend.capset_version};
        filled_capset = 0;
        failed += check(command_buffer(gpu, ram, caps, sizeof caps, 0) == 0x1103 &&
            filled_capset == id && filled_version == caps[7] &&
            response[6] == id * 0x01010101u &&
            ((uint32_t *)(ram + 0x200))[2 + 2 * ((used[1] - 1) % 8)] ==
                24 + gpu->backend.capset_size,
            "GET_CAPSET returns selected protocol bytes and exact response length");
        caps[6] = id == 4 ? 7 : 4;
        filled_capset = 0;
        failed += check(command_buffer(gpu, ram, caps, sizeof caps, 0) == 0x1205 && !filled_capset,
            "GET_CAPSET rejects the unadvertised protocol before filling caps");
        caps[6] = id;
        caps[7]++;
        failed += check(command_buffer(gpu, ram, caps, sizeof caps, 0) == 0x1205,
            "GET_CAPSET rejects unsupported versions");
        uint32_t ctx[24] = {0x200, 0, 0, 0, 9, 0, 5, id};
        memcpy(ctx + 8, "venus", 5);
        context_creates = 0;
        failed += check(command_buffer(gpu, ram, ctx, sizeof ctx, 0) == 0x1100 &&
            context_creates == 1 && created_context == 9 && created_flags == id &&
            gpu->backend_context_used && gpu->contexts && gpu->contexts->id == 9 &&
            gpu->contexts->flags == id && gpu->contexts->nlen == 5 &&
            !memcmp(gpu->contexts->name, "venus", 5),
            "CTX_CREATE forwards and records the selected capset, context ID and debug name");
        failed += check(command_buffer(gpu, ram, ctx, sizeof ctx, 0) == 0x1204 &&
            context_creates == 1 && !gpu->contexts->next,
            "duplicate CTX_CREATE never replaces tracked metadata or calls the renderer");
        ctx[7] = id == 4 ? 7 : 4;
        failed += check(command_buffer(gpu, ram, ctx, sizeof ctx, 0) == 0x1205 && context_creates == 1,
            "CTX_CREATE rejects a protocol different from the advertised capset");
        ctx[7] = id | 0x100;
        failed += check(command_buffer(gpu, ram, ctx, sizeof ctx, 0) == 0x1205 &&
            command_buffer(gpu, ram, ctx, sizeof ctx - 4, 0) == 0x1205 && context_creates == 1,
            "CTX_CREATE rejects reserved flags and truncated names before backend dispatch");
    }
    gpu->backend.virgl2_version = 2;
    gpu->backend.virgl2_size = 8;
    gpu->backend.force_ctx_0 = bind_renderer;
    gpu->backend.release_egl_thread = release_renderer;
    gpu->vio.reset(&gpu->vio);
    setup_queue(gpu, ram);
    uint32_t dual_info[8] = {0x108, 0, 0, 0, 0, 0, 1, 0};
    uint32_t dual_caps[8] = {0x109, 0, 0, 0, 0, 0, 2, 2};
    failed += check(gpu->vio.pci.bar_read(&gpu->vio.pci, 4, 0x200c, 4) == 2 &&
        command_buffer(gpu, ram, dual_info, sizeof dual_info, 0) == 0x1102 &&
        response[6] == 2 && response[7] == 2 && response[8] == 8 &&
        command_buffer(gpu, ram, dual_caps, sizeof dual_caps, 0) == 0x1103 && filled_capset == 2,
        "Venus and VirGL2 are enumerated with distinct capability bytes");
    uint32_t virgl_ctx[24] = {0x200, 0, 0, 0, 10, 0, 5, 2};
    memcpy(virgl_ctx + 8, "venus", 5);
    failed += check(command_buffer(gpu, ram, virgl_ctx, sizeof virgl_ctx, 0) == 0x1100 &&
        created_context == 10 && created_flags == 2 && (gpu->diag_context_capsets & (1u << 2)),
        "Windows system context is routed to VirGL2 without changing the primary Venus capset");
    gpu->backend.virgl2_size = 0;
    gpu->backend.capset_size = 0;
    uint32_t info[8] = {0x108, 1, 0, 0, 0, 0, 0, 0};
    global_fences = context_fences = 0;
    failed += check(command_buffer(gpu, ram, info, sizeof info, 1) == 0x1102 &&
        queried_capset == 4 && response[6] == 4 && !global_fences && !context_fences,
        "Venus ctx0 capset control fence completes synchronously without a GL fence");
    gpu->backend.capset_size = (64u << 10) + 1;
    info[1] = 0;
    failed += check(command_buffer(gpu, ram, info, sizeof info, 0) == 0x1205,
        "oversized backend capsets are rejected at enumeration");
    gpu->backend.capset_size = 24;
    uint32_t destroy[6] = {0x201, 1, 0x89abcdef, 0x12345678, 9, 0};
    uint16_t before_destroy = used[1];
    context_destroys = 0;
    failed += check(command_buffer(gpu, ram, destroy, sizeof destroy, 1) == 0x1100 &&
        context_destroys == 1 && destroyed_context == 9 && !context_live &&
        !context_fences && !global_fences && !gpu->pending &&
        used[1] == (uint16_t)(before_destroy + 1) && response[1] == 1 &&
        response[2] == destroy[2] && response[3] == destroy[3] && response[4] == 9,
        "fenced CTX_DESTROY completes after synchronous teardown without fencing the deleted context");
    uint32_t recreate[24] = {0x200, 0, 0, 0, 9, 0, 5, 4};
    memcpy(recreate + 8, "venus", 5);
    failed += check(command_buffer(gpu, ram, recreate, sizeof recreate, 0) == 0x1100 && context_live,
        "the destroyed context ID can be created again");
    destroy[1] = 3; destroy[5] = 5;
    failed += check(command_buffer(gpu, ram, destroy, sizeof destroy, 1) == 0x1205 &&
        context_destroys == 1 && context_live && !context_fences && !global_fences && !gpu->pending,
        "CTX_DESTROY with INFO_RING_IDX is rejected before destroying or fencing the context");
    destroy[1] = 2;
    failed += check(command_buffer(gpu, ram, destroy, sizeof destroy, 0) == 0x1205 &&
        context_destroys == 1 && context_live,
        "CTX_DESTROY rejects INFO_RING_IDX even without the FENCE flag");
    for (unsigned explicit_ring = 0; explicit_ring < 2; explicit_ring++) {
        uint32_t submit[9] = {0x207, explicit_ring ? 3 : 1, 0x89abcdef, 0x12345678,
            9, explicit_ring ? 5 : 3, 4, 0, 0};
        uint16_t before = used[1];
        submissions = context_fences = 0;
        failed += check(command_buffer(gpu, ram, submit, sizeof submit, 1) == 0 &&
            submissions == 1 && context_fences == 1 && !global_fences &&
            fence_context == 9 && fence_ring == (explicit_ring ? 5u : 0u) &&
            used[1] == before && hv_virtio_gpu_poll(gpu),
            explicit_ring ? "Venus ring fence stays pending until its real callback" :
            "Venus fence without INFO_RING_IDX uses the context ring-zero timeline");
        callbacks.write_context_fence(gpu, 10, fence_ring, fence_token);
        callbacks.write_context_fence(gpu, 9, fence_ring + 1, fence_token);
        callbacks.write_context_fence(gpu, 9, fence_ring, fence_token + 1);
        failed += check(hv_virtio_gpu_poll(gpu) && used[1] == before,
            "unrelated context, ring and token callbacks cannot retire a fence");
        callbacks.write_context_fence(gpu, 9, fence_ring, fence_token);
        failed += check(!hv_virtio_gpu_poll(gpu) && used[1] == (uint16_t)(before + 1) &&
            response[0] == 0x1100 && response[1] == submit[1] &&
            response[2] == submit[2] && response[3] == submit[3] &&
            response[4] == 9 && response[5] == submit[5],
            "real callback retires once and preserves the guest's 64-bit fence and original header");
        callbacks.write_context_fence(gpu, 9, fence_ring, fence_token);
        failed += check(!hv_virtio_gpu_poll(gpu) && used[1] == (uint16_t)(before + 1),
            "duplicate callbacks do not complete descriptors twice");
    }
    setup_queue(gpu, ram);
    uint32_t queued_submit[9] = {0x207, 3, 0x89abcdef, 0x12345678, 9, 5, 4, 0, 0};
    destroy[1] = 1; destroy[5] = 0;
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } desc[] = {
        {0x10400, sizeof queued_submit, 1, 1}, {0x10800, 64, 2, 0},
        {0x10440, sizeof destroy, 1, 3}, {0x10840, 64, 2, 0}
    };
    memcpy(ram, desc, sizeof desc);
    memcpy(ram + 0x400, queued_submit, sizeof queued_submit);
    memcpy(ram + 0x440, destroy, sizeof destroy);
    uint16_t *avail = (uint16_t *)(ram + 0x100);
    avail[1] = 2; avail[2] = 0; avail[3] = 2;
    gpu->vio.notify(&gpu->vio, 0);
    failed += check(used[1] == 1 && used[2] == 2 &&
        *(uint32_t *)(ram + 0x840) == 0x1100 && gpu->pending,
        "CTX_DESTROY completes its own descriptor after cancelling its context's outstanding fence");
    failed += check(!hv_virtio_gpu_poll(gpu) && !gpu->pending && used[1] == 2 && used[6] == 0 &&
        used[8] == 24 && response[0] == 0x1204 && response[1] == queued_submit[1] &&
        response[2] == queued_submit[2] && response[3] == queued_submit[3] &&
        response[4] == 9 && response[5] == 5,
        "destroy then poll drains an unretired ring fence as INVALID_CONTEXT_ID without a callback");
    callbacks.write_context_fence(gpu, 9, 5, fence_token);
    failed += check(!hv_virtio_gpu_poll(gpu) && used[1] == 2 && response[0] == 0x1204,
        "a late callback cannot turn a cancelled fence into success or complete it twice");
    failed += check(command_buffer(gpu, ram, recreate, sizeof recreate, 0) == 0x1100 && context_live,
        "context creation works after fenced teardown with outstanding work");
    uint32_t submit[9] = {0x207, 1, 0, 0, 0, 0, 4, 0, 0};
    failed += check(command_buffer(gpu, ram, submit, sizeof submit, 1) == 0x1200 &&
        global_fences == 1 && fence_context == 0,
        "ctx0 SUBMIT_3D is never falsely completed as a synchronous control command");
    gpu->backend.capset_id = 7;
    gpu->vio.reset(&gpu->vio);
    setup_queue(gpu, ram);
    failed += check(gpu->vio.pci.config[0x2e] == 0x10 && !gpu->vio.pci.config[0x2f] &&
        !(gpu->vio.features & (1ull << 8)) && !memcmp(gpu->vio.config + 48, zeros, 16),
        "reset from Venus to Neptune restores subsystem device 0x0010 and clears the VRAM extension");
    uint32_t blob_request[14] = {0x10c, 1, 0, 0, 19, 0, 10001, 2, 1, 0, 0, 0, sizeof blob, 0};
    failed += check(command_buffer(gpu, ram, blob_request, sizeof blob_request, 1) == 0x1200 &&
        global_fences == 2 && fence_context == 19,
        "fallback global create_fence receives the request context ID, not the command type");
    gpu->backend.capset_id = 4;
    submit[1] = 3; submit[4] = 9;
    failed += check(command_buffer(gpu, ram, submit, sizeof submit, 1) == 0 && gpu->pending,
        "an asynchronous fence is pending before renderer reset");
    uint64_t stale = fence_token;
    gpu->vio.reset(&gpu->vio);
    setup_queue(gpu, ram);
    failed += check(!gpu->pending && !gpu->backend_context_used &&
        command_buffer(gpu, ram, submit, sizeof submit, 1) == 0 && fence_token != stale,
        "reset clears pending fences and does not reuse the previous token");
    callbacks.write_context_fence(gpu, 9, 0, stale);
    failed += check(hv_virtio_gpu_poll(gpu) && used[1] == 0,
        "a late pre-reset callback cannot retire a new request");
    callbacks.write_context_fence(gpu, 9, 0, fence_token);
    failed += check(!hv_virtio_gpu_poll(gpu) && used[1] == 1,
        "the post-reset request completes on its own callback");
    gpu->backend.available = 0;
    gpu->vio.reset(&gpu->vio);
    setup_queue(gpu, ram);
    failed += check(!(gpu->vio.features & (0x19ull | (1ull << 8))) &&
        !memcmp(gpu->vio.config + 12, zeros, 4) && !memcmp(gpu->vio.config + 16, zeros, 48) &&
        command_buffer(gpu, ram, info, sizeof info, 0) == 0x1205,
        "unavailable backend publishes no 3D capset or Venus VRAM descriptor");
    return failed;
}

static int edid_matches_rate(const uint8_t *timing, unsigned width, unsigned height, unsigned refresh) {
    unsigned hactive = timing[2] | ((timing[4] & 0xf0) << 4);
    unsigned vactive = timing[5] | ((timing[7] & 0xf0) << 4);
    unsigned htotal = hactive + timing[3] + ((timing[4] & 0x0f) << 8);
    unsigned vtotal = vactive + timing[6] + ((timing[7] & 0x0f) << 8);
    uint64_t clock = (timing[0] | timing[1] << 8) * 10000ull;
    uint64_t expected = (uint64_t)htotal * vtotal * refresh;
    return hactive == width && vactive == height &&
        clock + 5000 >= expected && clock <= expected + 5000;
}

static int displayid_matches_rate(const uint8_t *timing, unsigned width, unsigned height, unsigned refresh) {
    unsigned hactive = (timing[4] | timing[5] << 8) + 1;
    unsigned vactive = (timing[12] | timing[13] << 8) + 1;
    unsigned htotal = hactive + (timing[6] | timing[7] << 8) + 1;
    unsigned vtotal = vactive + (timing[14] | timing[15] << 8) + 1;
    uint64_t clock = ((timing[0] | timing[1] << 8 | timing[2] << 16) + 1) * 10000ull;
    uint64_t expected = (uint64_t)htotal * vtotal * refresh;
    return hactive == width && vactive == height &&
        clock + 5000 >= expected && clock <= expected + 5000;
}

static int test_snapshot_check(void) {
    HvVirtioGpu gpu = {0};
    pthread_mutex_init(&gpu.worker_mu, NULL);
    pthread_mutex_init(&gpu.resource_mu, NULL);
    pthread_mutex_init(&gpu.fence_mu, NULL);
    int failed = check(hv_virtio_gpu_snapshot_check(&gpu) == 0,
        "empty software GPU supports durable snapshots");
    uint8_t pixels[64 * 64 * 4] = {0x73};
    HvGpuBacking backing = {.addr = 0x14000, .len = sizeof pixels};
    HvVirtioGpuResource resource = {.id = 8, .format = 1, .width = 64, .height = 64,
        .stride = 256, .shadow = pixels, .shadow_size = sizeof pixels,
        .nbacking = 1, .backing = &backing};
    gpu.resources = &resource;
    gpu.vio.status = 4;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == 0,
        "active software 2D backing and shadow are serializable");
    HvVirtioGpuResource saved_resource = resource;
    resource.backend = 1;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == ENOTSUP &&
        resource.shadow == pixels && pixels[0] == 0x73 && gpu.resources == &resource,
        "host resources reject durable save without discarding pixels or resources");
    resource = saved_resource;
    resource.mapped = 1;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == ENOTSUP &&
        resource.mapped == 1,
        "mapped resources cannot masquerade as serializable software shadows");
    resource = saved_resource;
    resource.shadow_size--;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == ENOTSUP,
        "incomplete software shadows reject before snapshot IO");
    resource = saved_resource;
    gpu.pending = (HvGpuPending *)&saved_resource;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == EBUSY &&
        gpu.pending == (HvGpuPending *)&saved_resource && !memcmp(&resource, &saved_resource, sizeof resource),
        "pending fences reject even without a backend and preserve all state");
    gpu.pending = NULL;
    gpu.resources = NULL;
    gpu.vio.status = 0;
    gpu.backend.available = 1;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == 0,
        "unused 3D backend has no host state to serialize");
    gpu.vio.status = 4;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == ENOTSUP,
        "negotiated 3D device rejects unsupported host context persistence");
    gpu.vio.status = 0;
    gpu.backend_context_used = 1;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == ENOTSUP,
        "host context use cannot be hidden by releasing every resource");
    gpu.backend.capset_id = 7;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == ENOTSUP,
        "Neptune historical context use without live metadata remains unsupported");
    gpu.backend_context_used = 0;
    gpu.worker_started = 1;
    errno = 0;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == EBUSY,
        "running worker must be paused before durable save");
    gpu.worker_paused = gpu.worker_idle = 1;
    failed += check(hv_virtio_gpu_snapshot_check(&gpu) == 0,
        "paused idle worker supports empty snapshots");
    for (unsigned state = 0; state < 5; state++) {
        gpu.worker_kicks = state == 0;
        gpu.worker_busy = state == 1;
        gpu.worker_fences = state == 2;
        gpu.epoch = state == 3;
        gpu.worker_restore = state == 4;
        errno = 0;
        failed += check(hv_virtio_gpu_snapshot_check(&gpu) == -1 && errno == EBUSY,
            "queued commands, busy work, fences and pending resets must not be lost");
    }
    pthread_mutex_destroy(&gpu.fence_mu);
    pthread_mutex_destroy(&gpu.resource_mu);
    pthread_mutex_destroy(&gpu.worker_mu);
    return failed;
}

int test_virtio_gpu(HvMachine *machine) {
    uint8_t *ram = hv_phys_ptr(machine, 0x10000, 4096);
    if (!ram) return check(0, "test RAM exists");
    if (hv_machine_add_ram(machine, 0x14000, sizeof scanout_ram, scanout_ram, 0) != 0)
        return check(0, "scanout test RAM installs");
    HvPcie bus = {.m=machine};
    HvFwCfg fw_cfg = {0};
    HvFbDisplay *fb = hv_fb_display_create(machine, &fw_cfg);
    HvVirtioGpu *gpu = hv_virtio_gpu_create(machine, &bus, fb);
    if (!gpu) {
        pthread_mutex_destroy(&fb->mu);
        free(fw_cfg.files[0].data);
        free(fw_cfg.dir_blob);
        free(fb);
        return check(0, "device creates");
    }
    hv_virtio_gpu_stop(gpu);
    gpu->vio.pci.config[5] |= 4; /* This isolated device has no interrupt controller. */
    setup_queue(gpu, ram);
    int edid_failed = check((gpu->vio.features & (1ull << 1)) != 0,
        "monitor EDID feature is advertised to the guest");
    edid_failed += check(command(gpu, ram, 0x100, 0, 0) == 0x1101 &&
        ((uint32_t *)(ram + 0x800))[8] == 1024 &&
        ((uint32_t *)(ram + 0x800))[9] == 768 &&
        ((uint32_t *)(ram + 0x800))[10] == 1 &&
        ((uint32_t *)(ram + 0x800))[16] == 0,
        "only the primary output is connected by default");
    edid_failed += check(command(gpu, ram, 0x10a, 0, 0) == 0x1104,
        "monitor EDID command succeeds");
    const uint8_t *edid = ram + 0x820;
    unsigned checksum = 0;
    for (unsigned index = 0; index < 128; index++) checksum += edid[index];
    edid_failed += check(edid[18] == 1 && edid[19] == 3 && !(checksum & 255),
        "monitor EDID has a valid version and checksum");
    unsigned hactive = edid[56] | ((edid[58] & 0xf0) << 4);
    unsigned htotal = hactive + edid[57] + ((edid[58] & 0x0f) << 8);
    unsigned vactive = edid[59] | ((edid[61] & 0xf0) << 4);
    unsigned vtotal = vactive + edid[60] + ((edid[61] & 0x0f) << 8);
    uint64_t pixel_clock = (edid[54] | edid[55] << 8) * 10000ull;
    uint64_t raster = (uint64_t)htotal * vtotal;
    edid_failed += check(hactive == 1024 && vactive == 768 &&
        pixel_clock > raster * 119 && pixel_clock < raster * 121,
        "preferred monitor timing advertises 1024x768 at 120 Hz");
    edid_failed += check(edid_matches_rate(edid + 72, 1024, 768, 60),
        "default EDID also advertises 1024x768 at 60 Hz");
    gpu->preferred_refresh_hz = 60;
    edid_failed += check(command(gpu, ram, 0x10a, 0, 0) == 0x1104 &&
        edid_matches_rate(edid + 54, 1024, 768, 60) &&
        edid_matches_rate(edid + 72, 1024, 768, 120),
        "host preference makes 60 Hz first without losing 120 Hz");
    gpu->preferred_refresh_hz = 120;
    uint8_t first_edid[128];
    memcpy(first_edid, edid, 128);
    uint32_t second_edid[8] = {0x10a, 0, 0, 0, 0, 0, 1, 0};
    edid_failed += check(command_buffer(gpu, ram, second_edid, sizeof second_edid, 0) == 0x1104 &&
        memcmp(first_edid + 12, ram + 0x82c, 4), "each screen has a unique monitor identity");
    edid_failed += check(hv_virtio_gpu_resize(gpu, 1, 1440, 1800) == 1 &&
        hv_virtio_gpu_resize(gpu, 1, 1440, 1800) == 0 &&
        hv_virtio_gpu_resize(gpu, HV_GPU_SCANOUTS, 1440, 1800) == -1 &&
        hv_virtio_gpu_resize(gpu, 1, 0, 1800) == -1,
        "resize validates screen and geometry and avoids duplicate notifications");
    edid_failed += check(command_buffer(gpu, ram, second_edid, sizeof second_edid, 0) == 0x1104 &&
        (edid[56] | ((edid[58] & 0xf0) << 4)) == 1440 &&
        (edid[59] | ((edid[61] & 0xf0) << 4)) == 1800,
        "portrait card dimensions become the monitor's preferred EDID timing");
    checksum = 0;
    for (unsigned i = 0; i < 128; i++) checksum += edid[i];
    edid_failed += check(!(checksum & 255) && gpu->vio.config[0] == 1,
        "resized EDID keeps its checksum and publishes the display-change event");
    uint64_t mode_clock = (edid[54] | edid[55] << 8) * 10000ull;
    uint32_t mode_height = 1800 + edid[60] + ((edid[61] & 15) << 8);
    const uint8_t *range = edid + 108;
    edid_failed += check(range[3] == 0xfd && range[5] == 60 && range[6] == 120 &&
        mode_clock <= (uint64_t)range[9] * 10000000ull &&
        (uint64_t)mode_height * 120 <= (uint64_t)range[8] * 1000 &&
        edid_matches_rate(edid + 72, 1440, 1800, 60),
        "portrait timings fit the advertised frequency and pixel-clock limits");
    gpu->vio.config_write(&gpu->vio, 4, 1, 4);
    edid_failed += check(!gpu->vio.config[0] && command(gpu, ram, 0x100, 0, 0) == 0x1101 &&
        ((uint32_t *)(ram + 0x800))[14] == 0 && ((uint32_t *)(ram + 0x800))[15] == 0 &&
        ((uint32_t *)(ram + 0x800))[16] == 0,
        "resizing a disconnected output does not create a second desktop and events support write-to-clear");
    edid_failed += check(hv_virtio_gpu_resize(gpu, 1, 1440, 2560) == 1 &&
        command_buffer(gpu, ram, second_edid, sizeof second_edid, 0) == 0x1104 &&
        edid_matches_rate(edid + 54, 1440, 2560, 120) &&
        edid_matches_rate(edid + 72, 1440, 2560, 60) && edid[111] == 0x10,
        "tall portrait mode keeps 120 Hz without an invalid range descriptor");
    edid_failed += check(hv_virtio_gpu_resize(gpu, 1, 3840, 2160) == 1 &&
        command_buffer(gpu, ram, second_edid, sizeof second_edid, 0) == 0x1104 &&
        ((uint32_t *)(ram + 0x800))[6] == 256 && edid[126] == 1 &&
        !edid[54] && !edid[55] && edid[128] == 0x70 && edid[135] == 40 &&
        (edid[139] & 0x80) && displayid_matches_rate(edid + 136, 3840, 2160, 120) &&
        displayid_matches_rate(edid + 156, 3840, 2160, 60),
        "4K prefers 120 Hz through DisplayID and advertises 60 Hz as alternate");
    unsigned extension_sum = 0, section_sum = 0;
    for (unsigned i = 128; i < 256; i++) extension_sum += edid[i];
    for (unsigned i = 129; i < 177; i++) section_sum += edid[i];
    edid_failed += check(!(extension_sum & 255) && !(section_sum & 255),
        "DisplayID extension and inner section checksums are valid");
    gpu->preferred_refresh_hz = 60;
    edid_failed += check(command_buffer(gpu, ram, second_edid, sizeof second_edid, 0) == 0x1104 &&
        edid_matches_rate(edid + 54, 3840, 2160, 60) && edid[126] == 1 &&
        displayid_matches_rate(edid + 136, 3840, 2160, 120),
        "4K prefers 60 Hz in the base block and keeps 120 Hz in DisplayID");
    gpu->preferred_refresh_hz = 120;
    hv_virtio_gpu_resize(gpu, 1, 1024, 768);
    gpu->vio.reset(&gpu->vio);
    setup_queue(gpu, ram);
    gpu->vio.driver_features = HV_VIRTIO_F_VERSION_1;
    uint32_t large_attach[8 + 768 * 4] = {0x106, 0, 0, 0, 0, 0, 701, 768};
    for (unsigned index = 0; index < 768; index++) {
        large_attach[8 + 4 * index] = 0x18000;
        large_attach[10 + 4 * index] = 4096;
    }
    uint32_t create_large[10] = {0x101, 0, 0, 0, 0, 0, 701, 2, 1024, 768};
    edid_failed += check(command_buffer(gpu, ram, create_large, sizeof create_large, 0) == 0x1100 &&
        command_buffer(gpu, ram, large_attach, sizeof large_attach - 16, 0) == 0x1205 &&
        command_buffer(gpu, ram, large_attach, sizeof large_attach, 0) == 0x1100 &&
        gpu->resources->nbacking == 768 &&
        command(gpu, ram, 0x107, 701, 0) == 0x1100 &&
        command(gpu, ram, 0x102, 701, 0) == 0x1100,
        "1024x768 backing accepts 768 entries after rejecting a truncated list");
    uint8_t *framebuffer = hv_phys_ptr(machine, 0x14000, 64 * 64 * 4);
    uint8_t *backing = hv_phys_ptr(machine, 0x18000, 64 * 64 * 4);
    uint32_t config[] = {0, __builtin_bswap32(0x14000), __builtin_bswap32(0x34325258),
        0, __builtin_bswap32(64), __builtin_bswap32(64), __builtin_bswap32(256)};
    int scanout_failed = check(framebuffer && backing, "scanout test memory exists");
    if (framebuffer && backing) {
        memset(framebuffer, 0x12, 64 * 64 * 4);
        memset(backing, 0x34, 64 * 64 * 4);
        memcpy(fw_cfg.files[0].data, config, sizeof config);
        fw_cfg.files[0].on_write(fb, fw_cfg.files[0].data, sizeof config);
        scanout_failed += check(fb->active && fb->fb_host == framebuffer, "RAMFB scanout is active");
        scanout_failed += check(command(gpu, ram, 0x101, 700, 0) == 0x1100,
            "Boot Manager resource creates");
        uint32_t attach[12] = {0x106, 0, 0, 0, 0, 0, 700, 1,
            0x18000, 0, 64 * 64 * 4, 0};
        scanout_failed += check(command_buffer(gpu, ram, attach, sizeof attach, 0) == 0x1100,
            "Boot Manager resource attaches memory");
#ifdef __ANDROID__
        HvVirtioGpuResource *candidate = gpu->resources;
        uint8_t candidate_pixels[64 * 64 * 4];
        scanout_failed += check(candidate && candidate->id == 700 && !gpu->scanout_resource &&
            hv_virtio_gpu_copy_2d_backing(gpu, candidate, candidate_pixels) == 0 &&
            candidate_pixels[0] == 0x34 && candidate->shadow[0] == 0,
            "diagnostics copy unattached scanout candidates without changing the renderer shadow");
#endif
        uint32_t set_scanout[12] = {0x103, 0, 0, 0, 0, 0, 0, 0, 64, 64, 0, 700};
        scanout_failed += check(command_buffer(gpu, ram, set_scanout, sizeof set_scanout, 0) == 0x1100,
            "Boot Manager selects its scanout");
        const uint8_t *pixels = NULL;
        uint32_t width, height, stride;
        scanout_failed += check(hv_fb_display_get_frame(fb, &pixels, &width, &height, &stride) == 0 &&
            pixels == framebuffer, "scanout selection preserves the visible RAMFB frame");
#ifdef __ANDROID__
        HvFbImage diagnostic;
        scanout_failed += check(hv_virtio_gpu_pending_image(gpu, &diagnostic) == 0 &&
            diagnostic.pixels[0] == 0x34 && diagnostic.width == 64 && diagnostic.stride == 256,
            "diagnostics read pending VirtIO pixels before changing the active output");
#endif
        uint32_t transfer[14] = {0x105, 0, 0, 0, 0, 0, 0, 0, 64, 64, 0, 0, 700, 0};
        scanout_failed += check(command_buffer(gpu, ram, transfer, sizeof transfer, 0) == 0x1100,
            "Boot Manager transfers its first frame");
        framebuffer[0] = 0x75;
        uint32_t flush[12] = {0x104, 0, 0, 0, 0, 0, 0, 0, 64, 64, 700, 0};
        scanout_failed += check(command_buffer(gpu, ram, flush, sizeof flush, 0) == 0x1100 &&
            hv_fb_display_get_frame(fb, &pixels, &width, &height, &stride) == 0 &&
            pixels == framebuffer && pixels[0] == 0x75,
            "firmware transfers and flushes do not cover the live boot menu");
        scanout_failed += check(command(gpu, ram, 0x10a, 0, 0) == 0x1104 &&
            command_buffer(gpu, ram, transfer, sizeof transfer, 0) == 0x1100,
            "Windows 2D driver queries EDID and transfers a frame");
        scanout_failed += check(hv_fb_display_get_frame(fb, &pixels, &width, &height, &stride) == 0 &&
            pixels != framebuffer && pixels[0] == 0x34,
            "Windows 2D driver takes over the display");
#ifdef __ANDROID__
        scanout_failed += check(hv_fb_display_ramfb_image(fb, &diagnostic) == 0 &&
            diagnostic.pixels == framebuffer && diagnostic.pixels[0] == 0x75 &&
            hv_virtio_gpu_pending_image(gpu, &diagnostic) != 0,
            "diagnostics still read RAMFB after VirtIO takes over");
#endif
        uint32_t second_scanout[12] = {0x103, 0, 0, 0, 0, 0, 0, 0, 64, 64, 1, 700};
        HvFbDisplay *second = hv_virtio_gpu_output(gpu, 1);
        const uint8_t *first_pixels = fb->fb_host;
        scanout_failed += check(command_buffer(gpu, ram, second_scanout, sizeof second_scanout, 0) == 0x1100 &&
            command_buffer(gpu, ram, transfer, sizeof transfer, 0) == 0x1100 &&
            second && second->active && second->fb_host == first_pixels && fb->fb_host == first_pixels,
            "a resource can drive both screens without stealing the primary scanout");
        second_scanout[11] = 0;
        scanout_failed += check(command_buffer(gpu, ram, second_scanout, sizeof second_scanout, 0) == 0x1100 &&
            !second->active && fb->active && fb->fb_host == first_pixels,
            "disabling the second screen preserves the primary");
        second_scanout[10] = HV_GPU_SCANOUTS;
        scanout_failed += check(command_buffer(gpu, ram, second_scanout, sizeof second_scanout, 0) == 0x1202,
            "out-of-range screen IDs are rejected");
        set_scanout[11] = 0;
        scanout_failed += check(command_buffer(gpu, ram, set_scanout, sizeof set_scanout, 0) == 0x1100 &&
            hv_fb_display_get_frame(fb, &pixels, &width, &height, &stride) == 0 &&
            pixels == framebuffer && pixels[0] == 0x75,
            "disabling VirtIO 2D returns to the live RAMFB contents");
        gpu->edid_queried = 0;
        config[3] = __builtin_bswap32(HV_RAMFB_BOOT_CONSOLE);
        memcpy(fw_cfg.files[0].data, config, sizeof config);
        fw_cfg.files[0].on_write(fb, fw_cfg.files[0].data, sizeof config);
        set_scanout[11] = 700;
        scanout_failed += check(command_buffer(gpu, ram, set_scanout, sizeof set_scanout, 0) == 0x1100 &&
            fb->fb_host == framebuffer &&
            command_buffer(gpu, ram, transfer, sizeof transfer, 0) == 0x1100 &&
            fb->fb_host != framebuffer && fb->fb_host[0] == 0x34,
            "RAMFB-only firmware hands off to the first VirtIO 2D frame without EDID");
        set_scanout[11] = 0;
        scanout_failed += check(command_buffer(gpu, ram, set_scanout, sizeof set_scanout, 0) == 0x1100 &&
            fb->fb_host == framebuffer, "RAMFB-only firmware remains the fallback");
    }
    edid_failed += scanout_failed;
    edid_failed += test_capsets_and_fences(gpu, ram);
    hv_virtio_gpu_backend_close(&gpu->backend);
    gpu->backend = (HvVirtioGpuBackend){.available=1, .resource_create=create_3d,
        .resource_create_blob=create_blob, .resource_map=map_blob,
        .resource_unmap=unmap_blob, .resource_get_map_info=map_info,
        .resource_get_info=scanout_info,
        .transfer_read_iov=read_3d,
        .resource_attach_iov=attach_scanout_backing,
        .resource_detach_iov=detach_scanout_backing,
        .resource_unref=unref, .create_fence=reject_fence, .poll=poll_renderer,
        .reset=reset_renderer};
    int failed = edid_failed + test_snapshot_check();
    if (!gpu->vio.shm_enabled)
        failed += check(hv_virtio_add_shared_memory(&gpu->vio, 2, 8ull << 30,
            gpu->vio.shm_read, gpu->vio.shm_write) == 0, "host-visible memory installs");
    failed += check(gpu->vio.shm_size == (8ull << 30),
        "Neptune host-visible window provides 8 GiB of address space");
    const uint32_t shared_bar[2] = {4, 0xfe};
    memcpy(gpu->vio.pci.config + 0x18, shared_bar, sizeof shared_bar);
    const uint64_t shared_base = 0xfe00000000ull;
    maps = unmaps = resets = unrefs = rejected_fences = 0;
    setup_queue(gpu, ram);
    failed += check(command(gpu, ram, 0x101, UINT32_MAX, 0) == 0x1100 &&
        command(gpu, ram, 0x101, UINT32_MAX, 0) == 0x1205 &&
        command(gpu, ram, 0x102, UINT32_MAX, 0) == 0x1100,
        "2D accepts full-width IDs, rejects duplicates and releases");
    int created = 1;
    for (uint32_t id = 1; id <= 300; id++)
        created &= command(gpu, ram, 0x204, id, 0) == 0x1100;
    failed += check(created && command(gpu, ram, 0x204, 0, 0) == 0x1205,
        "more than 255 live resources, with ID zero rejected");
    failed += check(command(gpu, ram, 0x10c, 0x80000000, 0) == 0x1100 &&
        command(gpu, ram, 0x208, 0x80000000, 0x2000) == 0x1106,
        "blob accepts a high ID and maps");
    uint64_t delivered_before = gpu->fence_delivered, failed_before = gpu->fence_failed;
    failed += check(command_flags(gpu, ram, 0x10c, 1001, 0, 1) == 0x1200 &&
        rejected_fences == 1,
        "global fence failures still reject the command when the backend is asynchronous");
    gpu->backend.global_fence_synchronous = 1;
    failed += check(command_flags(gpu, ram, 0x10c, 1002, 0, 1) == 0x1100 &&
        rejected_fences == 1,
        "Neptune control fences retire after the synchronous command completes");
    failed += check((gpu->diag_stages & 0x0c) == 0x0c && gpu->diag_active_cmd == 0 &&
        gpu->diag_last_error == ((uint64_t)0x10c << 32 | 0x1200) &&
        gpu->fence_delivered == delivered_before + 1 && gpu->fence_failed == failed_before + 1,
        "GPU sampling distinguishes completed maps and failed fence replies");
    setup_queue(gpu, ram);
    struct { uint64_t addr; uint32_t len; uint16_t flags, next; } descriptors[] = {
        {0x10400, 24, 1, 1}, {0x10800, 64, 2, 0},
        {0x10440, 24, 1, 3}, {0x10840, 64, 2, 0}
    };
    /* Use commands with a header-only response so two fences can retire together. */
    const uint32_t fenced_unref[8] = {0x102, 1, 0, 0, 0, 0, 1, 0};
    const uint32_t second_unref[8] = {0x102, 1, 0, 0, 0, 0, 2, 0};
    descriptors[0].len = descriptors[2].len = sizeof fenced_unref;
    memcpy(ram, descriptors, sizeof descriptors);
    memcpy(ram + 0x400, fenced_unref, sizeof fenced_unref);
    memcpy(ram + 0x440, second_unref, sizeof second_unref);
    uint16_t *avail = (uint16_t *)(ram + 0x100);
    avail[1] = 2;
    avail[2] = 0;
    avail[3] = 2;
    gpu->vio.notify(&gpu->vio, 0);
    uint16_t *used = (uint16_t *)(ram + 0x200);
    failed += check(used[1] == 0 && !hv_virtio_gpu_poll(gpu) &&
        used[1] == 2 && used[2] == 0 && used[6] == 2,
        "ready fences retire in submission order");
    unrefs = 0;
    uint64_t bar_value = 0x123456789abcdef0ull, bar_read = 0;
    failed += check(!hv_phys_write(machine, shared_base + 0x2000, &bar_value, sizeof bar_value) &&
        !hv_phys_read(machine, shared_base + 0x2000, &bar_read, sizeof bar_read) &&
        bar_read == bar_value &&
        gpu->vio.shm_read(&gpu->vio, 0x1000, 8) == UINT64_MAX,
        "BAR reads and writes reach the backing through a real fast window");
    gpu->vio.shm_write(&gpu->vio, 0x2000, 0, 8);
    failed += check(gpu->vio.shm_read(&gpu->vio, 0x2000, 8) == UINT64_MAX &&
        !hv_phys_read(machine, shared_base + 0x2000, &bar_read, sizeof bar_read) &&
        bar_read == bar_value, "GPU MMIO callbacks never copy mapped pixels or command data");
    failed += check(command(gpu, ram, 0x10c, 301, 0) == 0x1100 &&
        command(gpu, ram, 0x208, 301, 0x2800) == 0x1205 &&
        maps == 2 && unmaps == 1 &&
        command(gpu, ram, 0x208, 301, 0x3000) == 0x1106,
        "overlapping maps roll back and an adjacent retry succeeds");
    failed += check(command(gpu, ram, 0x10c, 302, 0) == 0x1100 &&
        command(gpu, ram, 0x208, 302, UINT64_MAX - 10) == 0x1205 &&
        command(gpu, ram, 0x208, 302, gpu->vio.shm_size - 2048) == 0x1205 &&
        unmaps == 3, "overflow and BAR-end violations release backend maps");
    uint64_t high_offset = (4ull << 30) + 0x8000;
    failed += check(command(gpu, ram, 0x10c, 303, 0) == 0x1100 &&
        command(gpu, ram, 0x208, 303, high_offset) == 0x1106,
        "blob mapping above 4 GiB preserves the complete 64-bit offset");
    bar_value = 0xabcddcba11223344ull;
    failed += check(!hv_phys_write(machine, shared_base + high_offset, &bar_value, sizeof bar_value) &&
        !hv_phys_read(machine, shared_base + high_offset, &bar_read, sizeof bar_read) &&
        bar_read == bar_value,
        "high BAR reads and writes reach mapped backing");
    int mapped = 1;
    for (uint32_t id = 400; id < 470; id++)
        mapped &= command(gpu, ram, 0x10c, id, 0) == 0x1100 &&
            command(gpu, ram, 0x208, id, 0x10000 + (id - 400) * 4096) == 0x1106;
    for (uint32_t id = 400; id < 470; id++)
        mapped &= hv_phys_ptr(machine, shared_base + 0x10000 + (id - 400) * 4096,
                              sizeof blob) == blob;
    failed += check(mapped && machine->nwindows >= 73,
        "more than 64 live blob mappings all install actual fast windows");
    failed += check(command(gpu, ram, 0x10c, 471, 0) == 0x1100,
        "mapping rollback resource exists");
    int windows_before_failure = machine->nwindows;
    failed += check(!hv_machine_map_window(machine, shared_base + 0x100000, blob, sizeof blob) &&
        command(gpu, ram, 0x208, 471, 0x100000) == 0x1205 &&
        machine->nwindows == windows_before_failure + 1,
        "engine fast-map failure is rejected instead of reporting a fake successful GPU map");
    hv_machine_unmap_window(machine, shared_base + 0x100000);
    failed += check(command(gpu, ram, 0x208, 471, 0x100000) == 0x1106 &&
        hv_phys_ptr(machine, shared_base + 0x100000, sizeof blob) == blob,
        "failed fast-map request rolls back and permits a real fast retry");
    failed += check(command(gpu, ram, 0x101, 500, 0) == 0x1100,
        "2D shadow exists before reset");
    HvWinVirt board = {.m=machine, .gpu=gpu, .fb=fb};
    hv_winvirt_reset_devices(&board);
    failed += check(!gpu->resources && !machine->nwindows && resets == 1 && maps == unmaps &&
        gpu->vio.shm_read(&gpu->vio, 0x2000, 8) == UINT64_MAX,
        "reset releases mappings and clears all resource records");
    hv_fb_display_use_ramfb(fb);
    failed += check(!fb->active && fb->fb_host == NULL, "warm reboot clears the previous RAMFB");
    memcpy(fw_cfg.files[0].data, config, sizeof config);
    fw_cfg.files[0].on_write(fb, fw_cfg.files[0].data, sizeof config);
    setup_queue(gpu, ram);
    failed += check(command(gpu, ram, 0x204, 256, 0) == 0x1100 &&
        command(gpu, ram, 0x102, 256, 0) == 0x1100 && unrefs == 1,
        "resource ID can be used again after renderer reset");
    failed += check(command(gpu, ram, 0x204, 256, 0) == 0x1100 &&
        transfer_reads == 0, "plain 3D resource creates after renderer reset");
    unsigned maps_before_scanout = maps;
    uint32_t plain_3d_scanout[12] = {0x103, 0, 0, 0, 0, 0, 0, 0, 64, 64, 0, 256};
    uint32_t plain_3d_flush[12] = {0x104, 0, 0, 0, 0, 0, 0, 0, 64, 64, 256, 0};
    failed += check(command_buffer(gpu, ram, plain_3d_scanout,
                                   sizeof plain_3d_scanout, 0) == 0x1100 &&
        fb->fb_host == framebuffer && maps == maps_before_scanout &&
        transfer_reads == 0 && gpu->pending_scanout_resource == 256,
        "plain 3D scanout preserves RAMFB without mapping a GPU texture");
    memset(scanout_blob, 0, sizeof scanout_blob);
    failed += check(command_buffer(gpu, ram, plain_3d_flush,
                                   sizeof plain_3d_flush, 0) == 0x1100 &&
        fb->active && fb->fb_host != scanout_blob && fb->fourcc == HV_FB_AB24 &&
        fb->fb_host[0] == 0x42 && transfer_reads == 1,
        "plain 3D flush reads into an explicit host buffer and takes over the display");
    const uint8_t *first_3d_frame = fb->fb_host;
    plain_3d_scanout[8] = 0;
    failed += check(command_buffer(gpu, ram, plain_3d_scanout,
                                   sizeof plain_3d_scanout, 0) == 0x1205 &&
        fb->fb_host == first_3d_frame && gpu->scanout_resource == 256,
        "zero-size 3D scanout cannot replace a valid display");
    plain_3d_scanout[8] = 64;
    plain_3d_scanout[6] = 65;
    failed += check(command_buffer(gpu, ram, plain_3d_scanout,
                                   sizeof plain_3d_scanout, 0) == 0x1205 &&
        fb->fb_host == first_3d_frame,
        "3D scanout rejects an out-of-bounds crop before touching the live frame");
    plain_3d_scanout[6] = 32;
    failed += check(command_buffer(gpu, ram, plain_3d_scanout,
                                   sizeof plain_3d_scanout, 0) == 0x1100 &&
        command_buffer(gpu, ram, plain_3d_flush, sizeof plain_3d_flush, 0) == 0x1100 &&
        fb->fb_host == first_3d_frame + 32 * 4 && fb->fb_host[1] == 32 &&
        fb->stride == 128 * 4 && fb->width == 64,
        "3D scanout cropping uses the resource stride and requested source origin");
    readback_result = 5;
    readback_value = 0xee;
    failed += check(command_buffer(gpu, ram, plain_3d_flush,
                                   sizeof plain_3d_flush, 0) == 0x1200 &&
        fb->fb_host[0] == 0x42 && gpu->scanout_resource == 256 &&
        gpu->readback_frames == 2 && gpu->readback_errors == 1 &&
        gpu->readback_resource == 256 && gpu->readback_error == 5,
        "failed readback reports an error and preserves the last completed pixels");
    readback_result = 0;
    readback_value = 0x73;
    uint32_t attach_3d[12] = {0x106, 0, 0, 0, 0, 0, 256, 1,
        0x14000, 0, sizeof scanout_ram, 0};
    failed += check(command_buffer(gpu, ram, attach_3d, sizeof attach_3d, 0) == 0x1100 &&
        command_buffer(gpu, ram, plain_3d_scanout, sizeof plain_3d_scanout, 0) == 0x1100 &&
        command_buffer(gpu, ram, plain_3d_flush, sizeof plain_3d_flush, 0) == 0x1100 &&
        fb->fb_host[0] == 0x73 && gpu->readback_frames == 3 && gpu->readback_error == 0,
        "3D resources with guest backing still display GPU output and recover after readback failure");
    HvFbDisplay *second_3d = hv_virtio_gpu_output(gpu, 1);
    plain_3d_scanout[6] = 64;
    plain_3d_scanout[10] = 1;
    unsigned reads_before_mirror = transfer_reads;
    failed += check(command_buffer(gpu, ram, plain_3d_scanout,
                                   sizeof plain_3d_scanout, 0) == 0x1100 &&
        command_buffer(gpu, ram, plain_3d_flush, sizeof plain_3d_flush, 0) == 0x1100 &&
        transfer_reads == reads_before_mirror + 1 &&
        fb->fb_host[1] == 32 && second_3d->fb_host[1] == 64,
        "two 3D outputs keep independent crops with one readback per flush");
    hv_virtio_gpu_restore_outputs(gpu);
    failed += check(fb->fb_host[0] == 0x73 && second_3d->fb_host[1] == 64,
        "restoring display surfaces retains the last complete 3D frames");
    uint32_t detach_3d[8] = {0x107, 0, 0, 0, 0, 0, 256, 0};
    failed += check(command_buffer(gpu, ram, detach_3d, sizeof detach_3d, 0) == 0x1100 &&
        command_buffer(gpu, ram, plain_3d_flush, sizeof plain_3d_flush, 0) == 0x1100 &&
        fb->fb_host[0] == 0x73,
        "detaching guest backing leaves host 3D display readback operational");
    unsigned unmaps_before_unref = unmaps;
    failed += check(command(gpu, ram, 0x102, 256, 0) == 0x1100 &&
        fb->fb_host == framebuffer && !second_3d->active &&
        unmaps == unmaps_before_unref,
        "3D unref detaches both displays before freeing readback buffers without blob unmaps");
    uint32_t blob_scanout[24] = {0x10d, 0, 0, 0, 0, 0,
        0, 0, 64, 64, 0, 800, 64, 64, 2, 0, 256};
    memcpy(gpu->vio.pci.config + 0x18, shared_bar, sizeof shared_bar);
    if (command(gpu, ram, 0x10c, 800, 0) == 0x1100 &&
        command(gpu, ram, 0x208, 800, 0x8000) == 0x1106) {
        failed += check(command_buffer(gpu, ram, blob_scanout, sizeof blob_scanout, 0) == 0x1100 &&
            fb->active && fb->fb_host == scanout_blob && fb->fourcc == HV_FB_AB24,
            "3D blob binds using the exporter's RGBA format over the guest's BGRX");
        fw_cfg.files[0].on_write(fb, fw_cfg.files[0].data, sizeof config);
        failed += check(fb->fb_host == scanout_blob,
            "RAMFB reconfiguration does not steal a VirtIO scanout");
#ifdef __ANDROID__
        uint32_t blob_flush[12] = {0x104, 0, 0, 0, 0, 0, 0, 0, 64, 64, 800, 0};
        uint64_t updates_before_flush = fb->updates, generation_before_flush = fb->generation;
        failed += check(fb->blob_waiting_for_flush &&
            command_buffer(gpu, ram, blob_flush, sizeof blob_flush, 0) == 0x1100 &&
            !fb->blob_waiting_for_flush && fb->fb_host == scanout_blob &&
            fb->updates == updates_before_flush + 1 && fb->generation == generation_before_flush,
            "3D scanout becomes presentable on resource flush");
        failed += check(command_buffer(gpu, ram, blob_flush, sizeof blob_flush, 0) == 0x1100 &&
            fb->updates == updates_before_flush + 2 && fb->generation == generation_before_flush,
            "second flush publishes new pixels without reimporting the scanout");
#endif
        blob_scanout[10] = 1;
        unsigned shared_unmaps = unmaps;
        HvFbDisplay *second_blob = hv_virtio_gpu_output(gpu, 1);
        failed += check(command_buffer(gpu, ram, blob_scanout, sizeof blob_scanout, 0) == 0x1100 &&
            second_blob->fb_host == scanout_blob && fb->fb_host == scanout_blob,
            "both screens can share one mapped 3D resource");
        blob_scanout[11] = 0;
        failed += check(command_buffer(gpu, ram, blob_scanout, sizeof blob_scanout, 0) == 0x1100 &&
            !second_blob->active && fb->fb_host == scanout_blob && unmaps == shared_unmaps,
            "disabling a mirrored screen keeps shared 3D memory mapped");
        blob_scanout[10] = 0;
        blob_scanout[11] = 800;
        unsigned previous_unmaps = unmaps;
        failed += check(command(gpu, ram, 0x209, 800, 0) == 0x1100 &&
            fb->active && fb->fb_host == scanout_blob && unmaps == previous_unmaps &&
            gpu->vio.shm_read(&gpu->vio, 0x8000, 8) == UINT64_MAX,
            "unmapping the guest BAR preserves the live scanout");
        blob_scanout[11] = 0;
        checked_scanout = fb;
        scanout_was_live_on_unmap = -1;
        failed += check(command_buffer(gpu, ram, blob_scanout, sizeof blob_scanout, 0) == 0x1100 &&
            scanout_was_live_on_unmap == 0 && fb->active && fb->fb_host == framebuffer &&
            unmaps == previous_unmaps + 1, "3D disable returns to RAMFB before unmapping the blob");
        checked_scanout = NULL;
    } else failed += check(0, "3D blob created and mapped for scanout test");
    gpu->vio.reset(&gpu->vio);
    failed += test_restore_contexts(gpu, ram);
    failed += test_worker(gpu, ram);
    hv_virtio_gpu_destroy(gpu);
    pthread_mutex_destroy(&fb->mu);
    free(fw_cfg.files[0].data);
    free(fw_cfg.dir_blob);
    free(fb);
    return failed;
}
