#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <string.h>

static LONG WINAPI mock_set(UINT32, DISPLAYCONFIG_PATH_INFO *, UINT32, DISPLAYCONFIG_MODE_INFO *, UINT32);
static LONG WINAPI mock_sizes(UINT32, UINT32 *, UINT32 *);
static LONG WINAPI mock_query(UINT32, UINT32 *, DISPLAYCONFIG_PATH_INFO *, UINT32 *, DISPLAYCONFIG_MODE_INFO *, DISPLAYCONFIG_TOPOLOGY_ID *);
#define SetDisplayConfig mock_set
#define GetDisplayConfigBufferSizes mock_sizes
#define QueryDisplayConfig mock_query
#define wmain guest_display_main
#include "../tools/guest-display/guest-display.c"
#undef wmain

static Topology original, gpu_output;
static int scenario, applied, apply_calls, restore_calls, persist_calls, validates;

static LONG WINAPI mock_sizes(UINT32 flags, UINT32 *paths, UINT32 *modes) {
    assert(flags == QDC_ONLY_ACTIVE_PATHS);
    *paths = 1; *modes = 2;
    return 0;
}

static LONG WINAPI mock_query(UINT32 flags, UINT32 *paths, DISPLAYCONFIG_PATH_INFO *path,
    UINT32 *modes, DISPLAYCONFIG_MODE_INFO *mode, DISPLAYCONFIG_TOPOLOGY_ID *topology_id) {
    assert(flags == QDC_ONLY_ACTIVE_PATHS && *paths >= 1 && *modes >= 2 && !topology_id);
    const Topology *t = applied && scenario != 2 ? &gpu_output : &original;
    *paths = t->paths; *modes = t->modes;
    memcpy(path, t->path, t->paths * sizeof *path);
    memcpy(mode, t->mode, t->modes * sizeof *mode);
    return 0;
}

static LONG WINAPI mock_set(UINT32 paths, DISPLAYCONFIG_PATH_INFO *path, UINT32 modes,
    DISPLAYCONFIG_MODE_INFO *mode, UINT32 flags) {
    assert(paths == 1 && path && (flags & SDC_USE_SUPPLIED_DISPLAY_CONFIG));
    if (flags & SDC_VALIDATE) {
        validates++;
        return scenario == 3 && (flags & SDC_ALLOW_CHANGES) ? ERROR_BAD_CONFIGURATION : 0;
    }
    assert(flags & SDC_APPLY);
    assert(flags & SDC_NO_OPTIMIZATION);
    if (flags & SDC_ALLOW_CHANGES) {
        assert(!modes && !mode && !(flags & SDC_SAVE_TO_DATABASE));
        assert(same_target(path, &gpu_output.path[0]));
        apply_calls++;
        applied = 1;
        return scenario == 1 ? ERROR_GEN_FAILURE : 0;
    }
    assert(modes == 2 && mode && (flags & SDC_SAVE_TO_DATABASE));
    if (same_target(path, &original.path[0])) {
        restore_calls++;
        applied = 0;
        return 0;
    }
    assert(same_target(path, &gpu_output.path[0]));
    persist_calls++;
    return scenario == 4 ? ERROR_WRITE_FAULT : 0;
}

static void transaction_tests(void) {
    original.paths = 1; original.modes = 2;
    original.path[0].flags = DISPLAYCONFIG_PATH_ACTIVE;
    original.path[0].targetInfo.targetAvailable = TRUE;
    original.path[0].targetInfo.id = 40;
    original.path[0].targetInfo.modeInfoIdx = 1;
    original.mode[0].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    original.mode[1].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    original.mode[1].id = 40;
    gpu_output = original;
    gpu_output.path[0].targetInfo.id = 41;
    gpu_output.mode[1].id = 41;
    WCHAR temp[MAX_PATH], file[MAX_PATH];
    assert(GetTempPathW(MAX_PATH, temp));
    for (scenario = 0; scenario <= 4; scenario++) {
        assert(GetTempFileNameW(temp, L"wdt", 0, file));
        assert(DeleteFileW(file));
        applied = apply_calls = restore_calls = persist_calls = validates = 0;
        LONG rc = apply_target(&gpu_output.path[0], file);
        if (!scenario) {
            assert(!rc && applied && apply_calls == 1 && persist_calls == 1 && !restore_calls);
            assert(!restore_backup(file) && !applied && restore_calls == 1);
        } else if (scenario == 3) {
            assert(rc == ERROR_BAD_CONFIGURATION && !apply_calls && !restore_calls);
            assert(GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES);
        } else {
            assert(rc && !applied && apply_calls == 1 && restore_calls == 1);
        }
        if (scenario != 3) assert(DeleteFileW(file));
    }
    puts("PASS: backup before modeset, validation rejection, apply failure, wrong target and persistence failure rollback");
}

int main(void) {
    Topology *topology = calloc(1, sizeof *topology);
    Backup *backup = calloc(1, sizeof *backup);
    assert(topology && backup);
    topology->paths = 4;
    int virtio[MAX_PATHS] = {0, 1, 1, 1};
    UINT32 chosen = 99;
    topology->path[0].targetInfo.targetAvailable = TRUE; /* BasicDisplay */
    topology->path[1].targetInfo.targetAvailable = TRUE;
    topology->path[2].targetInfo.targetAvailable = TRUE;
    topology->path[2].sourceInfo.id = 1; /* Alternative source, same GPU monitor */
    topology->path[2].flags = DISPLAYCONFIG_PATH_ACTIVE;
    topology->path[3].targetInfo.id = 1; /* Unplugged spare GPU output */
    assert(!select_target(topology, virtio, &chosen) && chosen == 2);
    topology->path[3].targetInfo.targetAvailable = TRUE;
    assert(select_target(topology, virtio, &chosen) == ERROR_DUP_NAME);
    topology->path[3].targetInfo.id = 0;
    topology->path[3].targetInfo.adapterId.LowPart = 7;
    assert(select_target(topology, virtio, &chosen) == ERROR_DUP_NAME);
    topology->path[3].targetInfo.targetAvailable = FALSE;
    topology->path[1].targetInfo.targetAvailable = FALSE;
    topology->path[2].targetInfo.targetAvailable = FALSE;
    assert(select_target(topology, virtio, &chosen) == ERROR_NOT_FOUND);

    topology->path[2].sourceInfo.modeInfoIdx = 10;
    topology->path[2].targetInfo.modeInfoIdx = 20;
    topology->path[2].targetInfo.refreshRate.Numerator = 120;
    DISPLAYCONFIG_PATH_INFO prepared = prepare_path(&topology->path[2]);
    assert(prepared.sourceInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID);
    assert(prepared.targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID);
    assert(prepared.flags == DISPLAYCONFIG_PATH_ACTIVE && !prepared.targetInfo.refreshRate.Numerator);
    assert(topology->path[2].sourceInfo.modeInfoIdx == 10);
    topology->paths = 1;
    topology->path[0] = prepared;
    topology->path[0].targetInfo.targetAvailable = TRUE;
    assert(single_target(topology, &prepared));
    topology->paths = 2;
    assert(!single_target(topology, &prepared));

    backup->magic = BACKUP_MAGIC;
    backup->bytes = sizeof *backup;
    backup->boot_time = boot_time();
    backup->topology.paths = 1;
    backup->topology.modes = 2;
    backup->topology.path[0].flags = DISPLAYCONFIG_PATH_ACTIVE;
    backup->topology.path[0].targetInfo.modeInfoIdx = 1;
    backup->topology.mode[0].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    backup->topology.mode[1].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
    assert(valid_backup(backup));
    backup->topology.path[0].sourceInfo.modeInfoIdx = MAX_MODES;
    assert(!valid_backup(backup));
    backup->topology.path[0].sourceInfo.modeInfoIdx = 0;
    backup->topology.mode[1].id = 10;
    assert(!valid_backup(backup));
    backup->topology.mode[1].id = 0;
    backup->boot_time -= 1200000000ull;
    assert(!valid_backup(backup));
    free(backup); free(topology);
    transaction_tests();
    puts("PASS: alternative paths, disconnected outputs, ambiguous GPUs, modeset and rollback identity");
    return 0;
}
