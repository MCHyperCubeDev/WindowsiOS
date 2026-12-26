/* Exercise the optional checkpoint trailer without an ARM64 CPU or Android runtime. */
#define __ANDROID__ 1
#include <unistd.h>
#include <errno.h>
#include <assert.h>
#include <sys/wait.h>
static int fail_directory_sync;
static int checkpoint_fsync(int fd) {
    if (fail_directory_sync) { fail_directory_sync = 0; errno = EIO; return -1; }
    return fsync(fd);
}
#define fsync checkpoint_fsync
#include "../android/native/live_snapshot.c"
#undef fsync

int hv_snapshot_io(int fd, uint64_t offset, void *buffer, size_t bytes, int save) {
    return (save ? pwrite(fd, buffer, bytes, offset) : pread(fd, buffer, bytes, offset)) == (ssize_t)bytes ? 0 : -1;
}

static unsigned archive_creates, archive_destroys, archive_imports;
static int archive_fail_id;
static uint64_t archive_tag(void) { return 0x5445535441524348ull; }
static int archive_create(uint32_t id, uint32_t flags, uint32_t len, const char *name) {
    (void)id; (void)flags; (void)len; (void)name; archive_creates++; return 0;
}
static void archive_destroy(uint32_t id) { (void)id; archive_destroys++; }
static int archive_control(uint32_t id, int import, uint64_t tag, int fd) {
    uint64_t data[3] = {0x41524348, id, tag}, loaded[3];
    if (tag != archive_tag()) return ENOTSUP;
    if (!import) return pwrite(fd, data, sizeof data, 0) == sizeof data ? 0 : EIO;
    archive_imports++;
    if (id == (unsigned)archive_fail_id) return EIO;
    return pread(fd, loaded, sizeof loaded, 0) == sizeof loaded &&
        !memcmp(data, loaded, sizeof data) ? 0 : EINVAL;
}
static void archive_gpu_init(HvVirtioGpu *gpu) {
    pthread_mutex_init(&gpu->worker_mu, NULL);
    pthread_mutex_init(&gpu->resource_mu, NULL);
    pthread_mutex_init(&gpu->fence_mu, NULL);
    gpu->backend = (HvVirtioGpuBackend){.available=1, .capset_id=7,
        .context_create_with_flags=archive_create, .context_destroy=archive_destroy,
        .neptune_creation_control=archive_control, .neptune_creation_contract_tag=archive_tag};
}

int test_display_snapshot(void) {
    char path[] = "/tmp/windowsios-screen-state-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    unlink(path);
    int scratch = archive_temp("/tmp");
    assert(scratch >= 0);
    struct stat scratch_status;
    assert(!fstat(scratch, &scratch_status) && scratch_status.st_nlink == 0 &&
        (fcntl(scratch, F_GETFD) & FD_CLOEXEC));
    assert(!close(scratch));
    errno = 0;
    assert(archive_temp("/no-such-neptune-archive-directory") == -1 && errno == ENOENT);
    HvVirtioGpu gpu = {0};
    gpu.scanout_resource = 10;
    gpu.outputs[0].width = 800; gpu.outputs[0].height = 600;
    gpu.outputs[1] = (HvGpuScanout){.resource=11, .pending=12, .x=8, .width=640, .height=480,
        .pending_width=1024, .pending_height=768};
    ScreenState saved = {0}, loaded = {0};
    uint64_t at = 0;
    assert(!screen_state_io(fd, &at, 0, &gpu, &saved, 1) && at == sizeof saved);
    at = 0;
    assert(!screen_state_io(fd, &at, sizeof saved, &gpu, &loaded, 0) && !memcmp(&saved, &loaded, sizeof saved));
    HvVirtioGpuResource pending = {.id=12, .width=1024, .height=768};
    HvVirtioGpuResource second = {.id=11, .width=800, .height=600, .next=&pending};
    HvVirtioGpuResource first = {.id=10, .width=800, .height=600, .next=&second};
    assert(valid_screens(&loaded, &first));
    loaded.output[1][0] = 99;
    assert(!valid_screens(&loaded, &first));
    loaded = saved;
    loaded.output[1][6] = 1;
    assert(!valid_screens(&loaded, &first));
    loaded = (ScreenState){0};
    at = 0;
    assert(!screen_state_io(fd, &at, 0, &gpu, &loaded, 0) && !loaded.magic && valid_screens(&loaded, NULL));
    at = 0;
    assert(screen_state_io(fd, &at, sizeof saved - 1, &gpu, &loaded, 0) == -1);
    HvGpuContext context2 = {.id=22, .flags=HV_GPU_CAPSET_NEPTUNE, .nlen=4, .name="last"};
    HvGpuContext context1 = {.next=&context2, .id=17, .flags=HV_GPU_CAPSET_NEPTUNE,
        .nlen=64};
    memset(context1.name, 'N', sizeof context1.name);
    HvGpuContext *original_contexts = &context1, *loaded_contexts = NULL;
    archive_gpu_init(&gpu);
    gpu.contexts = original_contexts;
    HvGpuContext *archives = NULL;
    assert(!prepare_archives(&gpu, "/tmp", &archives));
    original_contexts = archives;
    at = 0;
    assert(!contexts_io(fd, &at, 0, &original_contexts, 1, "/tmp"));
    uint64_t context_bytes = at;
    at = 0;
    assert(!contexts_io(fd, &at, context_bytes, &loaded_contexts, 0, "/tmp"));
    assert(loaded_contexts->id == 17 && loaded_contexts->nlen == 64 &&
        !memcmp(loaded_contexts->name, context1.name, 64) &&
        loaded_contexts->next->id == 22 && !loaded_contexts->next->next);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        HvVirtioGpu destination = {0}; archive_gpu_init(&destination);
        archive_fail_id = 22;
        assert(hv_virtio_gpu_restore_contexts(&destination, loaded_contexts) == -1 && errno == EIO);
        assert(!destination.contexts && archive_creates == 2 && archive_destroys == 2);
        archive_fail_id = 0;
        assert(!hv_virtio_gpu_restore_contexts(&destination, loaded_contexts));
        assert(destination.contexts && !destination.contexts->archive_tag && archive_imports == 4);
        uint64_t tag = 0;
        destination.checkpoint_dirty = 1;
        assert(hv_virtio_gpu_context_archive(&destination, 17, 0, fd, &tag) == -1 && errno == ENOTSUP);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    free_contexts(loaded_contexts);
    loaded_contexts = NULL;
    at = 0;
    assert(contexts_io(fd, &at, context_bytes - 1, &loaded_contexts, 0, "/tmp") == -1);
    free_contexts(loaded_contexts);
    loaded_contexts = NULL;
    at = 0;
    assert(contexts_io(fd, &at, context_bytes + 1, &loaded_contexts, 0, "/tmp") == -1);
    free_contexts(loaded_contexts); loaded_contexts = NULL;
    const uint32_t invalid_context[][2] = {{0, 0}, {4, HV_GPU_CAPSET_VENUS}, {8, 65}};
    for (unsigned i = 0; i < sizeof invalid_context / sizeof *invalid_context; i++) {
        at = 0;
        assert(!contexts_io(fd, &at, 0, &original_contexts, 1, "/tmp"));
        assert(!hv_snapshot_io(fd, 8 + invalid_context[i][0],
            (void *)&invalid_context[i][1], sizeof(uint32_t), 1));
        at = 0;
        assert(contexts_io(fd, &at, context_bytes, &loaded_contexts, 0, "/tmp") == -1 && !loaded_contexts);
    }
    at = 0;
    assert(!contexts_io(fd, &at, 0, &original_contexts, 1, "/tmp"));
    uint32_t duplicate = 17;
    assert(!hv_snapshot_io(fd, 8 + sizeof(ContextState) + 16 + 24, &duplicate, sizeof duplicate, 1));
    at = 0;
    assert(contexts_io(fd, &at, context_bytes, &loaded_contexts, 0, "/tmp") == -1);
    free_contexts(loaded_contexts);
    loaded_contexts = NULL;
    uint32_t invalid_count = 4097;
    assert(!hv_snapshot_io(fd, 4, &invalid_count, sizeof invalid_count, 1));
    at = 0;
    assert(contexts_io(fd, &at, context_bytes, &loaded_contexts, 0, "/tmp") == -1 && !loaded_contexts);
    free_contexts(archives);
    gpu.contexts = NULL;
    SnapshotHeader header = {.magic=magic, .ram=6144ull << 20, .cores=4, .file_bytes=sizeof header + 4096};
    memcpy(header.build_id, build_id, sizeof header.build_id);
    assert(!ftruncate(fd, header.file_bytes));
    assert(!hv_snapshot_io(fd, 0, &header, sizeof header, 1));
    uint32_t expected, actual;
    assert(!snapshot_checksum(fd, header.file_bytes, &expected, NULL));
    assert(!hv_snapshot_io(fd, offsetof(SnapshotHeader, checksum), &expected, sizeof expected, 1));
    assert(!snapshot_checksum(fd, header.file_bytes, &actual, NULL) && actual == expected);
    unsigned char corrupt = 1;
    assert(!hv_snapshot_io(fd, sizeof header + 17, &corrupt, 1, 1));
    assert(!snapshot_checksum(fd, header.file_bytes, &actual, NULL) && actual != expected);

    char directory[] = "/tmp/windowsios-checkpoint-header-XXXXXX";
    assert(mkdtemp(directory));
    char checkpoint[512];
    snprintf(checkpoint, sizeof checkpoint, "%s/paused.hvs", directory);
    int settings_fd = open(checkpoint, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(settings_fd >= 0);
    header.file_bytes = header.ram + sizeof header;
    assert(!ftruncate(settings_fd, header.file_bytes));
    assert(!hv_snapshot_io(settings_fd, 0, &header, sizeof header, 1));
    uint64_t memory;
    int cores;
    uint32_t gpu_flags;
    assert(!hv_live_snapshot_settings(directory, HV_PAUSE_SLOT, &memory, &cores, &gpu_flags) &&
        memory == 6144 && cores == 4 && !gpu_flags);
    for (uint32_t flags = 0; flags < 32; flags++) {
        header.gpu_flags = flags;
        assert(!hv_snapshot_io(settings_fd, 0, &header, sizeof header, 1));
        int valid = !(flags & ~HV_SNAPSHOT_GPU_FLAGS) &&
            (!(flags & HV_SNAPSHOT_GPU_RESUME) || (flags & HV_SNAPSHOT_GPU_BACKEND)) &&
            (!(flags & HV_SNAPSHOT_GPU_CONTEXTS) ||
             ((flags & HV_SNAPSHOT_GPU_BACKEND) && !(flags & (HV_SNAPSHOT_GPU_VENUS | HV_SNAPSHOT_GPU_RESUME))));
        int result = hv_live_snapshot_settings(directory, HV_PAUSE_SLOT, &memory, &cores, &gpu_flags);
        assert(valid ? !result && gpu_flags == flags : result == -1);
    }
    header.gpu_flags = 0;
    header.build_id[0] ^= 1;
    assert(!hv_snapshot_io(settings_fd, 0, &header, sizeof header, 1));
    assert(hv_live_snapshot_settings(directory, HV_PAUSE_SLOT, &memory, &cores, &gpu_flags) == -1);
    header.build_id[0] ^= 1;
    assert(!hv_snapshot_io(settings_fd, 0, &header, sizeof header, 1));
    assert(!ftruncate(settings_fd, sizeof header - 1));
    assert(hv_live_snapshot_settings(directory, HV_PAUSE_SLOT, &memory, &cores, &gpu_flags) == -1);
    close(settings_fd);
    fail_directory_sync = 1;
    assert(hv_live_snapshot_consume_pause(directory) == -1 && !access(checkpoint, F_OK));
    assert(!hv_live_snapshot_consume_pause(directory));
    assert(!hv_live_snapshot_consume_pause(directory));
    char consumed[512];
    snprintf(consumed, sizeof consumed, "%s/.consumed-pause.hvs", directory);
    settings_fd = open(consumed, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(settings_fd >= 0);
    close(settings_fd);
    hv_live_snapshot_cleanup(directory);
    assert(access(consumed, F_OK) == -1 && access(checkpoint, F_OK) == -1);
    rmdir(directory);
    close(fd);
    puts("PASS: checkpoint screen trailer roundtrip, pending geometry, legacy screen trailers, corruption, >4 GiB metadata and incompatible/truncated files");
    return 0;
}
