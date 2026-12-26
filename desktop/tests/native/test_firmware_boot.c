#include "dispatch.h"
#include "winvirt.h"
#include "desktop_log.h"
#include "mmu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HvMachine machine;
static HvCpu cpu;
static HvWinVirt board;
static uint64_t started, next_escape;
static uint64_t (*board_tick)(HvMachine *, HvCpu *);
static const char *image_path;
static int captured;
static uint64_t next_progress;

static int save_frame(void) {
    HvFbDisplay *fb = board.fb;
    pthread_mutex_lock(&fb->mu);
    if (!fb->active || !fb->fb_host || !fb->width || !fb->height) {
        pthread_mutex_unlock(&fb->mu);
        return 0;
    }
    FILE *image = fopen(image_path, "wb");
    if (!image) { pthread_mutex_unlock(&fb->mu); return -1; }
    fprintf(image, "P6\n%u %u\n255\n", fb->width, fb->height);
    for (unsigned y = 0; y < fb->height; y++) for (unsigned x = 0; x < fb->width; x++) {
        const uint8_t *pixel = fb->fb_host + (uint64_t)y * fb->stride + x*4;
        uint8_t rgb[3] = {pixel[2], pixel[1], pixel[0]};
        if (fb->fourcc == HV_FB_AB24 || fb->fourcc == HV_FB_XB24)
            rgb[0] = pixel[0], rgb[2] = pixel[2];
        fwrite(rgb, 1, 3, image);
    }
    int failed = fclose(image);
    fprintf(stderr, "UEFI framebuffer: %ux%u stride=%u fourcc=%08x saved=%s\n",
            fb->width, fb->height, fb->stride, fb->fourcc, image_path);
    pthread_mutex_unlock(&fb->mu);
    return failed ? -1 : 1;
}

static uint64_t tick(HvMachine *m, HvCpu *c) {
    uint64_t deadline = board_tick(m, c), now = hv_host_counter();
    if (now >= next_progress) {
        uint32_t instructions[4] = {0};
        uint64_t pa = 0;
        if (!hv_mmu_access(c, c->pc, HV_ACC_EXEC, c->el, &pa))
            hv_phys_read(m, pa, instructions, sizeof instructions);
        fprintf(stderr, "progress elapsed=%llu PC=%llx op=%08x %08x %08x %08x x0=%llx x1=%llx x2=%llx LR=%llx SP=%llx NZCV=%llx\n",
                (unsigned long long)((now-started)/24000000), (unsigned long long)c->pc,
                instructions[0], instructions[1], instructions[2], instructions[3],
                (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                (unsigned long long)c->x[30], (unsigned long long)c->sp, (unsigned long long)c->nzcv);
        if (getenv("HV_TEST_DUMP_CODE") && now-started > 8ull*24000000) {
            uint8_t bytes[4096];
            if (!hv_mmu_access(c, c->x[30] & ~4095ull, HV_ACC_EXEC, c->el, &pa) &&
                !hv_phys_read(m, pa, bytes, sizeof bytes)) {
                FILE *dump = fopen(getenv("HV_TEST_DUMP_CODE"), "wb");
                if (dump) { fwrite(bytes, 1, sizeof bytes, dump); fclose(dump); }
            }
        }
        next_progress = now+5*24000000;
    }
    /* Equivalent to pressing Escape on the emulated serial console. */
    if (now >= next_escape && now-started < 15ull*24000000 && getenv("HV_TEST_FIRMWARE_MENU")) {
        hv_dev_lock(m);
        hv_pl011_receive(board.uart, 27);
        hv_dev_unlock(m);
        next_escape = now + 24000000/2;
    }
    unsigned timeout = getenv("HV_TEST_TIMEOUT") ? (unsigned)atoi(getenv("HV_TEST_TIMEOUT")) : 180;
    if (now-started > (uint64_t)timeout*24000000) {
        captured = save_frame();
        c->halted = 1;
    }
    return deadline;
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: windowsios_firmware_test CODE.fd NEW_VARS.fd ISO OUTPUT.ppm\n");
        return 2;
    }
    image_path = argv[4];
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    if (hv_machine_init(&machine, 16u<<20)) return 2;
    machine.ncpus = 1;
    HvDisk iso = {.fd = -1};
    if (hv_disk_open(&iso, argv[3], 0, 1)) {
        fprintf(stderr, "failed to open read-only ISO %s\n", argv[3]);
        return 2;
    }
    if (hv_winvirt_create(&board, &machine, &cpu, 1, 2ull<<30, NULL,
        argv[1], argv[2], NULL, NULL, NULL, 0, NULL) ||
        hv_xhci_mount_cdrom(board.usb, 3, &iso)) {
        fprintf(stderr, "failed to attach read-only ISO\n");
        hv_disk_close(&iso);
        return 2;
    }
    hv_winvirt_reset_cpu(&board);
    board_tick = machine.tick; machine.tick = tick;
    started = hv_host_counter(); next_escape = started + 24000000;
    int result = hv_run(&cpu);
    if (!captured) captured = save_frame();
    char logs[16384];
    hv_desktop_log_read(logs, sizeof logs, NULL);
    fputs(logs, stderr);
    for (unsigned address = 0x7000; address < 0xb000; address += 0x1000) {
        uint64_t value = 0;
        hv_phys_read(&machine, address, &value, sizeof value);
        fprintf(stderr, "firmware table %x: %llx\n", address, (unsigned long long)value);
    }
    fprintf(stderr, "firmware exit=%d PC=%llx EL=%u ESR=%llx FAR=%llx frame=%d\n", result,
        (unsigned long long)cpu.pc, cpu.el, (unsigned long long)cpu.esr_el1,
        (unsigned long long)cpu.far_el1, captured);
    /* This test owns a fresh VM process; the OS closes board-owned handles. */
    hv_machine_free(&machine);
    hv_disk_close(&iso);
    return captured > 0 ? 0 : 1;
}
