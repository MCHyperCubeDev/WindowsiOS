#include <stddef.h>
#include "disk_overlay.h"
#include "dispatch.h"
#include "live_snapshot.h"
#include "platform.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int make_file(const char *path, const void *data, size_t size, off_t length) {
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return -1;
    int result = ftruncate(fd, length) || (size && write(fd, data, size) != (ssize_t)size);
    close(fd);
    return result;
}

static void *checkpoint_cpu(void *opaque) { return (void *)(intptr_t)hv_run(opaque); }

static uint64_t creation_tag_value = 0x435458324d4f434bull;
static int creation_fail_export, creation_fail_import;
static unsigned creation_destroyed, creation_imported;
static uint64_t creation_tag(void) { return creation_tag_value; }
static int creation_create(uint32_t id, uint32_t flags, uint32_t nlen, const char *name) {
    (void)id; (void)flags; (void)nlen; (void)name; return 0;
}
static void creation_destroy(uint32_t id) { (void)id; creation_destroyed++; }
static int creation_control(uint32_t id, int import, uint64_t tag, int fd) {
    uint64_t archive[3] = {0x4e50544352454154ull, id, tag}, loaded[3];
    if (!import) {
        if (creation_fail_export) return ENOTSUP;
        return pwrite(fd, archive, sizeof archive, 0) == sizeof archive ? 0 : EIO;
    }
    creation_imported++;
    if (creation_fail_import) return EIO;
    return pread(fd, loaded, sizeof loaded, 0) == sizeof loaded &&
        !memcmp(archive, loaded, sizeof archive) ? 0 : EINVAL;
}

static int test_creation_snapshot(HvWinVirt *b, HvDisk *disk, const char *dir,
                                   const char *name, const char *path) {
    hv_virtio_gpu_stop(b->gpu);
    b->gpu->backend = (HvVirtioGpuBackend){.available=1, .capset_id=7,
        .context_create_with_flags=creation_create, .context_destroy=creation_destroy,
        .neptune_creation_control=creation_control, .neptune_creation_contract_tag=creation_tag};
    HvGpuContext second = {.id=102, .flags=7, .nlen=6, .name="second"};
    HvGpuContext first = {.next=&second, .id=101, .flags=7, .nlen=5, .name="first"};
    if (hv_virtio_gpu_restore_contexts(b->gpu, &first) ||
        hv_live_snapshot(b, disk, dir, name, 11, 1, NULL)) return 0;
    struct stat before, after;
    if (stat(path, &before)) return 0;
    creation_fail_export = 1;
    int rejected = hv_live_snapshot(b, disk, dir, name, 11, 1, NULL);
    creation_fail_export = 0;
    if (rejected != -1 || errno != ENOTSUP || stat(path, &after) ||
        before.st_ino != after.st_ino || before.st_size != after.st_size) return 0;
    b->gpu->checkpoint_dirty = 1;
    rejected = hv_live_snapshot(b, disk, dir, name, 11, 1, NULL);
    b->gpu->checkpoint_dirty = 0;
    if (rejected != -1 || errno != ENOTSUP) return 0;
    b->gpu->vio.reset(&b->gpu->vio);
    b->cpu[0].x[5] = 987;
    creation_tag_value++;
    rejected = hv_live_snapshot(b, disk, dir, name, 11, 0, NULL);
    creation_tag_value--;
    if (rejected != -1 || errno != ENOTSUP || b->gpu->contexts || b->cpu[0].x[5] != 987 ||
        creation_destroyed != 1 || creation_imported) return 0;
    creation_fail_import = 1;
    rejected = hv_live_snapshot(b, disk, dir, name, 11, 0, NULL);
    creation_fail_import = 0;
    if (rejected != -1 || errno != EIO || b->gpu->contexts || b->cpu[0].x[5] != 987 ||
        creation_destroyed != 2 || creation_imported != 1) return 0;
    pid_t child = fork();
    if (child < 0) return 0;
    if (!child) {
        creation_imported = 0;
        int result = hv_live_snapshot(b, disk, dir, name, 11, 0, NULL);
        _exit(result || creation_imported != 2 || !b->gpu->contexts ||
            b->gpu->contexts->id != 101 || !b->gpu->contexts->next ||
            b->gpu->contexts->next->id != 102 || b->gpu->contexts->archive_tag);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 0;
    if (hv_live_snapshot(b, disk, dir, name, 11, 0, NULL) || creation_imported != 3 ||
        !b->gpu->contexts || b->gpu->contexts->archive_tag) return 0;
    printf("PASS: CTX2 live snapshot stores 24-byte renderer archives per context; fresh-process restore, export/dirty/tag/import failure rollback\n");
    return 1;
}

int test_live_snapshot(void) {
    static HvMachine m;
    static HvCpu cpus[4];
    HvWinVirt board = {0};
    HvDisk disk = {.fd = -1};
    const char *name = "00000000-0000-0000-0000-000000000001";
    const char *tmp = getenv("TMPDIR");
    char dir[1024], raw[1100], code[1100], vars[1100], snapshot[1100];
    snprintf(dir, sizeof dir, "%s/windowsios-checkpoint-XXXXXX", tmp ? tmp : "/data/local/tmp");
    if (!mkdtemp(dir)) {
        perror("live snapshot scratch directory");
        return 1;
    }
    snprintf(raw, sizeof raw, "%s/base.img", dir);
    snprintf(code, sizeof code, "%s/code.fd", dir);
    snprintf(vars, sizeof vars, "%s/vars.fd", dir);
    snprintf(snapshot, sizeof snapshot, "%s/%s.hvs", dir, name);
    const uint32_t loop = 0x14000000; /* b . */
    const off_t disk_size = 65536 * 2 + 512;
    unsigned char before[1024], after[1024], readback[1024];
    memset(before, 0x13, sizeof before);
    memset(after, 0x79, sizeof after);
    int ok = 0, initialized = 0;
    if (make_file(raw, NULL, 0, disk_size) || make_file(code, &loop, sizeof loop, 4096) ||
        make_file(vars, NULL, 0, 0) || hv_disk_open(&disk, raw, 0, 1)) goto done;
    disk.overlay = hv_disk_overlay_open(&disk, dir);
    if (!disk.overlay || hv_machine_init(&m, 4u << 20)) goto done;
    initialized = 1;
    m.protected_session = 1;
    if (hv_winvirt_create(&board, &m, cpus, 4, 4u << 20, NULL, code, vars,
                         &disk, NULL, NULL, 0, NULL)) goto done;
    hv_winvirt_reset_cpu(&board);
    cpus[0].x[5] = 42;
    cpus[0].cntv_cval = 123456;
#ifdef __ANDROID__
    memset(cpus[0].cross_buffer, 0x12, sizeof cpus[0].cross_buffer);
    cpus[0].cross_first = 0x12345678;
    cpus[0].cross_second = 0x87654321;
    cpus[0].cross_meta = 0x33;
    memset(cpus[0].cross_vector_buffer, 0x23, 64);
#endif
    board.rtc->mr = 123456;
    board.ram[0x4000] = 0x85;
    board.flash1->data[4096] = 0x28;
    board.nvme0->sq[1].head = 4;
    board.usb->portsc[0] |= 0x20;
    board.serial->port_ready = 1;
    uint8_t *pixels = board.ram + 0x8000;
    pixels[0] = 0x42;
    if (board.gpu->backend.available || board.flash1->fd != -1 ||
        hv_fb_display_set_frame(board.fb, WINVIRT_RAM_PA + 0x8000, pixels, 64, 64, 256, 0x34325258) ||
        hv_disk_write(&disk, 65536 - 512, before, sizeof before) ||
        hv_disk_write(&disk, disk_size - 512, before, 512)) goto done;

    pthread_t active, off;
    if (pthread_create(&active, NULL, checkpoint_cpu, &cpus[0])) goto done;
    if (pthread_create(&off, NULL, checkpoint_cpu, &cpus[1])) {
        __atomic_store_n(&m.pause_requested, 1, __ATOMIC_RELEASE);
        hv_cpu_wake(&cpus[0]);
        pthread_join(active, NULL);
        goto done;
    }
    usleep(10000);
    __atomic_store_n(&m.pause_requested, 1, __ATOMIC_RELEASE);
    hv_cpu_wake(&cpus[0]);
    hv_cpu_wake(&cpus[1]);
    void *active_reason, *off_reason;
    pthread_join(active, &active_reason);
    pthread_join(off, &off_reason);
    if ((intptr_t)active_reason != HV_EXIT_PAUSE || (intptr_t)off_reason != HV_EXIT_PAUSE ||
        !cpus[1].off || hv_live_snapshot(&board, &disk, dir, name, 11, 1, NULL)) goto done;
    struct stat checkpoint_before, checkpoint_after;
    if (stat(snapshot, &checkpoint_before)) goto done;
    const uint64_t captured_register = cpus[0].x[5];
    board.gpu->backend_context_used = 1;
    errno = 0;
    int rejected = hv_live_snapshot(&board, &disk, dir, name, 11, 1, NULL);
    int rejection_errno = errno;
    if (rejected != -1 || rejection_errno != ENOTSUP ||
        !board.gpu->backend_context_used || cpus[0].x[5] != captured_register ||
        board.ram[0x4000] != 0x85 || stat(snapshot, &checkpoint_after) ||
        checkpoint_after.st_ino != checkpoint_before.st_ino ||
        checkpoint_after.st_size != checkpoint_before.st_size ||
        checkpoint_after.st_mtim.tv_sec != checkpoint_before.st_mtim.tv_sec ||
        checkpoint_after.st_mtim.tv_nsec != checkpoint_before.st_mtim.tv_nsec) goto done;
    board.gpu->backend_context_used = 0;
    const char *protocol_value = getenv("HV_GPU_PROTOCOL");
    char *saved_protocol = protocol_value ? strdup(protocol_value) : NULL;
    if (protocol_value && !saved_protocol) goto done;
    if (setenv("HV_GPU_PROTOCOL", protocol_value && !strcmp(protocol_value, "venus") ? "neptune" : "venus", 1)) {
        free(saved_protocol);
        goto done;
    }
    int mismatched = hv_live_snapshot(&board, &disk, dir, name, 11, 0, NULL);
    int restored_protocol = saved_protocol ? setenv("HV_GPU_PROTOCOL", saved_protocol, 1) : unsetenv("HV_GPU_PROTOCOL");
    free(saved_protocol);
    if (mismatched != -1 || restored_protocol || cpus[0].x[5] != captured_register ||
        board.ram[0x4000] != 0x85) goto done;
    cpus[0].x[5] = 9;
    cpus[0].cntv_cval = 0;
#ifdef __ANDROID__
    memset(cpus[0].cross_buffer, 0x67, sizeof cpus[0].cross_buffer);
    cpus[0].cross_first = 0x99887766;
    cpus[0].cross_second = 0x55667788;
    cpus[0].cross_meta = 0x99;
    memset(cpus[0].cross_vector_buffer, 0x89, 64);
#endif
    board.rtc->mr = 654321;
    board.ram[0x4000] = 0;
    board.flash1->data[4096] = 0;
    board.nvme0->sq[1].head = 8;
    board.serial->port_ready = 0;
    hv_fb_display_clear_frame(board.fb);
    if (hv_disk_write(&disk, 65536 - 512, after, sizeof after) ||
        hv_live_snapshot(&board, &disk, dir, name, 12, 0, NULL) != -1 ||
        cpus[0].x[5] != 9 ||
        hv_disk_read(&disk, 65536 - 512, readback, sizeof readback) ||
        memcmp(after, readback, sizeof after) ||
        hv_live_snapshot(&board, &disk, dir, name, 11, 0, NULL)) goto done;
    const uint8_t *restored_pixels;
    uint32_t width, height, stride;
    ok = cpus[0].x[5] == 42 && cpus[0].pc == 0 && cpus[1].off &&
        cpus[0].cntv_cval == 123456 && board.rtc->mr == 123456 && board.ram[0x4000] == 0x85 &&
        board.flash1->data[4096] == 0x28 && board.nvme0->sq[1].head == 4 &&
        board.serial->port_ready && (board.usb->portsc[0] & 0x20) &&
        hv_fb_display_get_frame(board.fb, &restored_pixels, &width, &height, &stride) == 0 &&
        width == 64 && height == 64 && stride == 256 && restored_pixels[0] == 0x42 &&
        hv_disk_read(&disk, 65536 - 512, readback, sizeof readback) == 0 &&
        memcmp(before, readback, sizeof before) == 0 &&
        hv_disk_read(&disk, disk_size - 512, readback, 512) == 0 &&
        memcmp(before, readback, 512) == 0 &&
        pread(disk.fd, readback, sizeof readback, 65536 - 512) == sizeof readback &&
        memcmp(readback, (unsigned char[1024]){0}, sizeof readback) == 0;
#ifdef __ANDROID__
    ok = ok && cpus[0].cross_first == 0x99887766 && cpus[0].cross_second == 0x55667788 &&
        cpus[0].cross_meta == 0x99 && cpus[0].cross_buffer[0] == 0x67 &&
        cpus[0].cross_vector_buffer == cpus[0].pc_state->cross_vector_buffer;
    for (unsigned i = 0; i < 64; i++) ok = ok && cpus[0].cross_vector_buffer[i] == 0x89;
#endif
    if (ok) {
        __atomic_store_n(&m.pause_requested, 0, __ATOMIC_RELEASE);
        m.stop_pc = 0; /* run a different instruction in the restored RAM, then halt */
        uint32_t *entry = (uint32_t *)(board.ram + 0x1000);
        *entry = 0x910004a5; /* add x5, x5, #1 */
        cpus[0].pc = WINVIRT_RAM_PA + 0x1000;
        m.stop_pc = cpus[0].pc + 4;
        ok = hv_run(&cpus[0]) == HV_EXIT_HALT && cpus[0].x[5] == 43;
    }
    if (ok) {
        int fd = open(snapshot, O_RDWR);
        uint8_t original = 0, changed;
        ok = fd >= 0 && pread(fd, &original, 1, 4096) == 1;
        changed = original ^ 1;
        ok = ok && pwrite(fd, &changed, 1, 4096) == 1 &&
            hv_live_snapshot(&board, &disk, dir, name, 11, 0, NULL) == -1 && cpus[0].x[5] == 43;
        if (fd >= 0) { ok = ok && pwrite(fd, &original, 1, 4096) == 1; close(fd); }
    }
    if (ok) {
        struct stat saved;
        ok = stat(snapshot, &saved) == 0 && saved.st_size > 0 &&
            truncate(snapshot, saved.st_size - 1) == 0 &&
            hv_live_snapshot(&board, &disk, dir, name, 11, 0, NULL) == -1 &&
            cpus[0].x[5] == 43 && *(uint32_t *)(board.ram + 0x1000) == 0x910004a5 &&
            hv_disk_read(&disk, 65536 - 512, readback, sizeof readback) == 0 &&
            memcmp(before, readback, sizeof before) == 0;
    }
    if (ok) {
        hv_disk_overlay_close(disk.overlay);
        disk.overlay = NULL;
        const uint64_t saved_register = cpus[0].x[5];
        ok = hv_disk_write(&disk, 0, before, sizeof before) == -1 &&
            hv_live_snapshot(&board, &disk, dir, HV_PAUSE_SLOT, 11, 1, NULL) == 0;
        cpus[0].x[5] = 0;
        ok = ok && hv_live_snapshot(&board, &disk, dir, HV_PAUSE_SLOT, 11, 0, NULL) == 0 &&
            cpus[0].x[5] == saved_register && !disk.overlay &&
            hv_live_snapshot_consume_pause(dir) == 0 &&
            hv_live_snapshot(&board, &disk, dir, HV_PAUSE_SLOT, 11, 0, NULL) == -1;
    }
    if (ok) ok = test_creation_snapshot(&board, &disk, dir, name, snapshot);
done:
    hv_live_snapshot_consume_pause(dir);
    hv_virtio_gpu_stop(board.gpu);
    hv_nvme_stop(board.nvme0);
    hv_nvme_stop(board.nvme1);
    hv_disk_close(&disk);
    if (initialized) hv_machine_free(&m);
    unlink(snapshot);
    unlink(vars);
    unlink(code);
    unlink(raw);
    rmdir(dir);
    printf("%s: live snapshot restores state, preserves the base and prior checkpoint on unsupported 3D save, and rejects truncation\n",
           ok ? "PASS" : "FAIL");
    return !ok;
}
