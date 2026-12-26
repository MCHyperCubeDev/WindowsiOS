/* Run save and restore as separate processes against an expendable scratch directory. */
#include "live_snapshot.h"
#include "dispatch.h"
#include "disk.h"
#include "mmu.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef HV_TEST_NEPTUNE_CONTEXTS
static unsigned context_creates, archive_exports, archive_imports;
static uint64_t archive_contract_tag(void) { return 0x4354583250524f43ull; }
static int archive_context(uint32_t id, int import, uint64_t tag, int fd) {
    assert(id == 17 || id == 22);
    uint64_t archive[3] = {0x4e50544352454154ull, id, archive_contract_tag()}, loaded[3];
    if (tag != archive_contract_tag()) return ENOTSUP;
    if (import) {
        archive_imports++;
        return pread(fd, loaded, sizeof loaded, 0) == sizeof loaded &&
            !memcmp(archive, loaded, sizeof archive) ? 0 : EINVAL;
    }
    archive_exports++;
    return pwrite(fd, archive, sizeof archive, 0) == sizeof archive ? 0 : EIO;
}
static int create_context(uint32_t id, uint32_t flags, uint32_t len, const char *name) {
    assert(flags == HV_GPU_CAPSET_NEPTUNE && len == 5 && !memcmp(name, "saved", 5));
    assert(id == 17 || id == 22);
    context_creates++;
    return 0;
}
static void destroy_context(uint32_t id) { assert(id == 17 || id == 22); }
static void reset_renderer(void) { }
#endif

static void create(const char *path, const void *data, size_t size, off_t bytes) {
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && !ftruncate(fd, bytes));
    if (size) assert(write(fd, data, size) == (ssize_t)size);
    assert(!close(fd));
}

int main(int argc, char **argv) {
    assert(argc == 3);
    int save = !strcmp(argv[1], "save");
    assert(save || !strcmp(argv[1], "restore"));
    char code[4096], vars[4096], raw[4096];
    snprintf(code, sizeof code, "%s/code.fd", argv[2]);
    snprintf(vars, sizeof vars, "%s/vars.fd", argv[2]);
    snprintf(raw, sizeof raw, "%s/windows.img", argv[2]);
    if (save) {
        uint32_t instruction = 0x14000000;
        create(code, &instruction, sizeof instruction, 4096);
        create(vars, NULL, 0, 0);
        create(raw, NULL, 0, 1u << 20);
    }
    static HvMachine machine;
    static HvCpu cpus[4];
    HvWinVirt board = {0};
    HvDisk disk = {.fd=-1};
    assert(!hv_machine_init(&machine, 4u << 20));
    machine.protected_session = 1;
    assert(!hv_disk_open(&disk, raw, 0, 1));
    assert(!hv_winvirt_create(&board, &machine, cpus, 4, 4u << 20, NULL, code, vars,
        &disk, NULL, NULL, 1, NULL));
    hv_winvirt_reset_cpu(&board);
#ifdef HV_TEST_NEPTUNE_CONTEXTS
    hv_virtio_gpu_stop(board.gpu);
    board.gpu->backend = (HvVirtioGpuBackend){.available=1, .capset_id=HV_GPU_CAPSET_NEPTUNE,
        .context_create_with_flags=create_context, .context_destroy=destroy_context,
        .reset=reset_renderer, .poll=reset_renderer,
        .neptune_creation_control=archive_context,
        .neptune_creation_contract_tag=archive_contract_tag};
    if (save) {
        HvGpuContext last = {.id=22, .flags=HV_GPU_CAPSET_NEPTUNE, .nlen=5, .name="saved"};
        HvGpuContext first = {.next=&last, .id=17, .flags=HV_GPU_CAPSET_NEPTUNE, .nlen=5, .name="saved"};
        assert(!hv_virtio_gpu_restore_contexts(board.gpu, &first));
    }
#endif
    if (save) {
        cpus[0].x[5] = 42;
        cpus[0].pc = WINVIRT_RAM_PA + 0x1000;
        *(uint32_t *)(board.ram + 0x1000) = 0x910004a5; /* add x5, x5, #1 */
        *(uint32_t *)(board.ram + 0x1004) = 0xf94003e6; /* ldr x6, [sp] */
        cpus[0].sp = cpus[0].sp_el1 = WINVIRT_RAM_PA + 0x8000;
        board.ram[0x8000] = 0x42;
        for (int i = 0; i < 4; i++) {
            uint64_t pa;
            assert(!hv_mmu_access(&cpus[i], cpus[0].sp, HV_ACC_READ, 1, &pa));
            cpus[i].read_window[1] = hv_tlb_ent(&cpus[i], (cpus[0].sp >> 12) & (HV_TLB_SIZE - 1), 1);
        }
        board.serial->port_ready = 1;
        assert(!hv_fb_display_set_frame(board.fb, WINVIRT_RAM_PA + 0x8000, board.ram + 0x8000,
            64, 64, 256, 0x34325258));
    }
    assert(!hv_live_snapshot(&board, &disk, argv[2], HV_PAUSE_SLOT, 11, save, NULL));
#ifdef HV_TEST_NEPTUNE_CONTEXTS
    assert(context_creates == 2 && board.gpu->contexts && board.gpu->contexts->id == 17 &&
        board.gpu->contexts->next && board.gpu->contexts->next->id == 22 &&
        !board.gpu->contexts->next->next && !board.gpu->checkpoint_dirty &&
        !board.gpu->contexts->archive_tag && !board.gpu->contexts->next->archive_tag &&
        archive_exports == (save ? 2u : 0u) && archive_imports == (save ? 0u : 2u));
    puts("PASS: CTX2 stores two 24-byte Neptune archives and imports their data in a fresh process (mock renderer)");
#endif
    if (!save) {
        const uint8_t *pixels;
        uint32_t w, h, stride;
        assert(cpus[0].x[5] == 42 && board.serial->port_ready && board.ram[0x8000] == 0x42);
        assert(!hv_fb_display_get_frame(board.fb, &pixels, &w, &h, &stride));
        assert(w == 64 && h == 64 && stride == 256 && pixels[0] == 0x42);
        assert(!hv_live_snapshot_consume_pause(argv[2]));
        for (int i = 0; i < 4; i++)
            for (int table = 0; table < 3; table++)
                assert(cpus[i].read_window[table] == hv_tlb_ent(&cpus[i], 0, table));
        machine.stop_pc = cpus[0].pc + 8;
        assert(hv_run(&cpus[0]) == HV_EXIT_HALT && cpus[0].x[5] == 43 && cpus[0].x[6] == 0x42);
    }
    hv_nvme_stop(board.nvme0);
    hv_nvme_stop(board.nvme1);
    hv_disk_close(&disk);
    hv_machine_free(&machine);
    puts(save ? "PASS: checkpoint persisted by first process" : "PASS: new process restores RAM, CPU, devices and frame, then executes next guest instruction");
    return 0;
}
