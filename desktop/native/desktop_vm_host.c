#include "dispatch.h"
#include "winvirt.h"
#include "desktop_log.h"
#include "desktop_channel.h"
#include "mmu.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static HvMachine machine;
static HvCpu cpu;
static HvWinVirt board;
static HvDesktopChannel *channel;
static HANDLE mutex, parent;
static uint64_t started, next_frame, next_log, next_progress, next_escape;
static uint64_t (*board_tick)(HvMachine *, HvCpu *);
static int menu;
static HvDisk disk = {.fd = -1};

static int lock_channel(DWORD timeout) {
    DWORD status = WaitForSingleObject(mutex, timeout);
    return status == WAIT_OBJECT_0 || status == WAIT_ABANDONED;
}
static void update_channel(int final_state, int result) {
    uint64_t now = hv_host_counter();
    if (!lock_channel(final_state >= 0 ? 1000 : 0)) return;
    channel->pc = cpu.pc;
    channel->uptime_ms = (now - started) / 24000;
    if (final_state >= 0) {
        channel->state = (unsigned)final_state;
        channel->exit_code = (unsigned)result;
    }
    if (now >= next_log || final_state >= 0) {
        channel->log_length = (uint32_t)hv_desktop_log_read(channel->log,
            sizeof channel->log, &channel->log_sequence);
        next_log = now + 24000000 / 4;
    }
    if (now >= next_frame && board.fb) {
        HvFbDisplay *fb = board.fb;
        pthread_mutex_lock(&fb->mu);
        uint64_t bytes = (uint64_t)fb->width * fb->height * 4;
        if (fb->active && fb->fb_host && fb->width && fb->height &&
            fb->width <= 4096 && fb->height <= 4096 &&
            fb->stride >= fb->width * 4 && bytes <= sizeof channel->pixels) {
            for (unsigned y = 0; y < fb->height; y++)
                memcpy(channel->pixels + (size_t)y * fb->width * 4,
                       fb->fb_host + (size_t)y * fb->stride, fb->width * 4);
            channel->width = fb->width;
            channel->height = fb->height;
            channel->stride = fb->width * 4;
            channel->fourcc = fb->fourcc;
            channel->frames++;
        }
        pthread_mutex_unlock(&fb->mu);
        next_frame = now + 24000000 / 120;
    }
    if (channel->stop) cpu.halted = 1;
    while (channel->command_tail != channel->command_head) {
        HvDesktopCommand command = channel->commands[channel->command_tail % HV_CHANNEL_COMMANDS];
        channel->command_tail++;
        switch (command.type) {
        case HV_INPUT_KEY:
            if (command.a <= 255 && command.b <= 1)
                hv_xhci_key(board.usb, (uint8_t)command.a, command.b);
            break;
        case HV_INPUT_TABLET:
            if (command.a <= 32767 && command.b <= 32767 && command.c <= 7)
                hv_xhci_tablet(board.usb, command.a, command.b, command.c, (int8_t)command.d);
            break;
        case HV_INPUT_RELEASE: hv_xhci_release_keys(board.usb); break;
        case HV_INPUT_ESCAPE:
            hv_pl011_receive(board.uart, 27);
            hv_xhci_keystroke(board.usb, 0x29, 0);
            break;
        }
    }
    ReleaseMutex(mutex);
}
static uint64_t tick(HvMachine *m, HvCpu *c) {
    uint64_t deadline = board_tick(m, c), now = hv_host_counter();
    if (WaitForSingleObject(parent, 0) != WAIT_TIMEOUT) c->halted = 1;
    if (menu && now >= next_escape && now-started < 30ull * 24000000) {
        char log[4096];
        hv_desktop_log_read(log, sizeof log, NULL);
        if (strstr(log, "\"UiApp\"")) menu = 0;
        else if (!board.uart->rx_count) hv_pl011_receive(board.uart, 27);
        next_escape = now + 24000000/2;
    }
    if (now >= next_progress) {
        hv_desktop_log("VM", "PC=%llx EL=%u uptime=%llu ms framebuffer=%ux%u",
            (unsigned long long)c->pc, c->el,
            (unsigned long long)((now-started)/24000), board.fb->width, board.fb->height);
        if (getenv("HV_DESKTOP_TRACE_REGS")) {
            for (unsigned i = 0; i < 31; i++)
                hv_desktop_log("REG", "x%u=%llx", i, (unsigned long long)c->x[i]);
            const uint64_t addresses[] = {c->pc, c->x[30]};
            for (unsigned i = 0; i < 2; i++) {
                HvWalk walk;
                uint32_t code[8] = {0};
                hv_mmu_walk(c, addresses[i], HV_ACC_EXEC, c->el, &walk);
                if (!walk.fsc && !hv_phys_read(m, walk.pa, code, sizeof code))
                    hv_desktop_log("CODE", "%llx: %08x %08x %08x %08x %08x %08x %08x %08x",
                        (unsigned long long)addresses[i], code[0], code[1], code[2], code[3],
                        code[4], code[5], code[6], code[7]);
            }
        }
        next_progress = now + 5 * 24000000;
    }
    update_channel(-1, 0);
    return deadline;
}
static char *utf8(const wchar_t *text) {
    int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, NULL, 0, NULL, NULL);
    char *result = bytes > 0 ? malloc((size_t)bytes) : NULL;
    if (result && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, result, bytes, NULL, NULL)) {
        free(result); return NULL;
    }
    return result;
}
static int number(const wchar_t *text, unsigned minimum, unsigned maximum, unsigned multiple, unsigned *value) {
    if (!text || !*text || *text == L'-' || *text == L'+') return -1;
    wchar_t *end;
    unsigned long parsed = wcstoul(text, &end, 10);
    if (*end || parsed < minimum || parsed > maximum || parsed % multiple) return -1;
    *value = (unsigned)parsed;
    return 0;
}
int wmain(int argc, wchar_t **argv) {
    /* Only this process owns guest devices. A stopped session never reuses them. */
    if (argc < 8) { fputs("VM host: missing session arguments\n", stderr); return 2; }
    unsigned ram_mib = 2048, jit_mib = 256, readonly = 1;
    const wchar_t *disk_path = L"";
    for (int i = 8; i < argc; i += 2) {
        if (i + 1 == argc) { fputs("VM host: option requires a value\n", stderr); return 2; }
        int valid = 0;
        if (!wcscmp(argv[i], L"--ram-mib")) valid = !number(argv[i+1], 512, 65536, 64, &ram_mib);
        else if (!wcscmp(argv[i], L"--jit-mib")) valid = !number(argv[i+1], 32, 2048, 16, &jit_mib);
        else if (!wcscmp(argv[i], L"--disk-readonly")) valid = !number(argv[i+1], 0, 1, 1, &readonly);
        else if (!wcscmp(argv[i], L"--disk")) { disk_path = argv[i+1]; valid = 1; }
        if (!valid) { fputs("VM host: invalid option/value\n", stderr); return 2; }
    }
    HANDLE mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, argv[4]);
    mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, argv[5]);
    unsigned long parent_id = wcstoul(argv[6], NULL, 10);
    parent = OpenProcess(SYNCHRONIZE, FALSE, parent_id);
    if (!mapping || !mutex || !parent) {
        fprintf(stderr, "VM host: cannot open session channel/parent (Win32 %lu)\n", GetLastError());
        return 2;
    }
    channel = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *channel);
    if (!channel || !lock_channel(5000)) return 2;
    int valid = channel->magic == HV_CHANNEL_MAGIC && channel->version == HV_CHANNEL_VERSION;
    ReleaseMutex(mutex);
    if (!valid) return 2;
    menu = !wcscmp(argv[7], L"menu");
    char *firmware = utf8(argv[1]), *vars = utf8(argv[2]), *iso_path = utf8(argv[3]), *disk_utf8 = utf8(disk_path);
    if (!firmware || !vars || !iso_path || !disk_utf8) return 2;
    started = hv_host_counter();
    HvDisk iso = {.fd = -1};
    int result = HV_EXIT_UNSUPPORTED;
    if (hv_machine_init(&machine, 16u<<20)) goto failed;
    machine.cross_jit_cache_bytes = jit_mib << 20;
    machine.ncpus = 1;
    if (*iso_path && hv_disk_open(&iso, iso_path, 0, 1)) {
        hv_desktop_log("VM", "Cannot open read-only ISO: %s", iso_path);
        goto failed;
    }
    if (*disk_utf8 && hv_disk_open(&disk, disk_utf8, 0, readonly)) {
        hv_desktop_log("VM", "Cannot open system disk: %s", disk_utf8);
        goto failed;
    }
    hv_desktop_log("VM", "configuration: RAM=%u MiB vCPU=1 TCG=%u MiB disk=%s readonly=%u",
                   ram_mib, jit_mib, *disk_utf8 ? disk_utf8 : "(none)", readonly);
    if (hv_winvirt_create(&board, &machine, &cpu, 1, (uint64_t)ram_mib<<20, NULL,
            firmware, vars, disk.fd >= 0 ? &disk : NULL, NULL, NULL, 0, NULL)) {
        hv_desktop_log("VM", "Board creation failed"); goto failed;
    }
    if (iso.fd >= 0 && hv_xhci_mount_cdrom(board.usb, 3, &iso)) {
        hv_desktop_log("VM", "Read-only CD-ROM attachment failed"); goto failed;
    }
    hv_desktop_log("VM", "x64 TCG JIT; ISO read-only; system disk=%s; 3D backend not connected",
                   disk.fd < 0 ? "absent" : readonly ? "read-only" : "read-write");
    hv_winvirt_reset_cpu(&board);
    board_tick = machine.tick; machine.tick = tick;
    next_escape = started + 24000000;
    update_channel(HV_VM_RUNNING, 0);
    result = hv_run(&cpu);
    if (hv_disk_sync(&disk)) {
        hv_desktop_log("VM", "System disk flush failed");
        result = HV_EXIT_UNSUPPORTED;
    }
    hv_desktop_log("VM", "Stopped: reason=%d PC=%llx", result, (unsigned long long)cpu.pc);
    update_channel(result == HV_EXIT_HALT ? HV_VM_STOPPED : HV_VM_FAILED, result);
    hv_disk_close(&disk);
    hv_disk_close(&iso);
    return result == HV_EXIT_HALT ? 0 : 1;
failed:
    update_channel(HV_VM_FAILED, result);
    return 1;
}
