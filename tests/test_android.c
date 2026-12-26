#include "android_cpu.h"
#include "android_memory.h"
#include "dispatch.h"
#include "machine.h"
#include "mmu.h"
#include "platform.h"
#include "sysreg.h"
#include "translate.h"
#include "virtio.h"
#include "virtio_gpu.h"
#include "winvirt.h"
#include "xhci.h"

#include <asm/hwcap.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <unistd.h>

int test_usb_cdrom(HvMachine *machine);
int test_input_audio(HvMachine *machine);
int test_virtio_gpu(HvMachine *machine);
int test_virtio_serial(HvMachine *machine);
int test_live_snapshot(void);

static int check(int condition, const char *name) {
    printf("%s: %s\n", condition ? "PASS" : "FAIL", name);
    return !condition;
}

static atomic_int parallel_ready;

static void *run_cpu(void *opaque) {
    atomic_fetch_add(&parallel_ready, 1);
    while (atomic_load(&parallel_ready) < 4) sched_yield();
    return (void *)(intptr_t)hv_run(opaque);
}

static int pretranslate_tests(HvMachine *machine, HvCpu *cpu) {
    static _Alignas(16384) uint32_t rom[16384 / sizeof(uint32_t)] = {
        0x14000003, /* b +12, over bytes that are not code */
        0xffffffff,
        0xffffffff,
        0xd2800540, /* mov x0, #42 */
        0xb5000040, /* cbnz x0, +8 */
        0xffffffff,
        0x91000400, /* add x0, x0, #1 */
    };
    const uint64_t base = 0x20000;
    if (hv_machine_add_ram(machine, base, sizeof rom, rom, 1) != 0) return 1;
    hv_cpu_reset(cpu, machine);
    cpu->pc = base;
    machine->stop_pc = base + 28;
    uint64_t translations = machine->stats.translations;
    unsigned count = hv_pretranslate_reset(cpu);
    int failed = check(count == 2 && machine->stats.translations == translations + 2 &&
        cpu->pc == base && cpu->x[0] == 0, "pretranslation skips embedded data and does not execute the reset path");
    failed += check(hv_run(cpu) == HV_EXIT_HALT && cpu->x[0] == 43 &&
        machine->stats.translations == translations + 3, "dispatcher reuses reset blocks and translates past a conditional branch");
    return failed;
}

static int reboot_tests(HvMachine *machine, uint8_t *ram) {
    static HvCpu reboot_cpus[4];
    uint8_t dtb[] = {0xd0, 0x0d, 0xfe, 0xed};
    HvPflash flash = {.cmd=0x70, .wcycle=2, .status=0, .fd=-1};
    HvFwCfg config = {.cur_sel=42, .cur_off=99, .dma_hi=1};
    HvPcie bus = {.m=machine};
    HvXhci *usb = hv_xhci_create(machine, &bus);
    if (!usb) return check(0, "warm reboot USB controller creates");
    usb->pci.config[5] |= 4;
    hv_xhci_key(usb, 0x3a, 1);
    hv_xhci_tablet(usb, 123, 456, 1, 0);
    HvWinVirt board = {.m=machine, .cpu=reboot_cpus, .ncpus=4,
        .ram=ram, .ram_size=16384, .dtb=dtb, .dtb_size=sizeof dtb,
        .flash1=&flash, .fw_cfg=&config, .ged_events=2, .pcie=&bus, .usb=usb};
    machine->stop_pc = machine->stop_pc2 = 0;
    hv_flush_blocks(machine);
    hv_winvirt_reset_cpu(&board);
    const uint32_t hvc = 0xd4000002;
    memcpy(ram + 3072, &hvc, sizeof hvc);
    reboot_cpus[0].pc = 0x10c00;
    reboot_cpus[0].x[0] = 0x84000009;
    int reset = hv_run(&reboot_cpus[0]) == HV_EXIT_HALT;
    for (int i = 0; i < 4; i++) reset &= reboot_cpus[i].halted == 2;
    int failed = check(reset, "PSCI reset reports reboot for all four CPUs");
    hv_winvirt_reset_devices(&board);
    hv_winvirt_reset_cpu(&board);
    int restarted = reboot_cpus[0].pc == WINVIRT_FLASH0_PA &&
        !reboot_cpus[0].halted && !reboot_cpus[0].off &&
        !memcmp(ram, dtb, sizeof dtb) && flash.cmd == 0xff && flash.wcycle == 0 &&
        flash.status == 0x80 && !config.cur_sel && !config.cur_off && !config.dma_hi && !board.ged_events;
    for (int i = 1; i < 4; i++)
        restarted &= reboot_cpus[i].off && !reboot_cpus[i].halted;
    failed += check(restarted, "warm reboot restores firmware entry, DTB and device defaults");
    failed += check(!usb->rhead && !usb->rtail && !usb->thead && !usb->ttail &&
        !usb->state[0] && !usb->state[2] && !usb->tab_state[0],
        "warm reboot releases held function keys, pointer buttons and pending input");
    reboot_cpus[0].pc = 0x10c00;
    reboot_cpus[0].x[0] = 0x84000008;
    int shutdown = hv_run(&reboot_cpus[0]) == HV_EXIT_HALT;
    for (int i = 0; i < 4; i++) shutdown &= reboot_cpus[i].halted == 1;
    failed += check(shutdown, "PSCI system off remains shutdown rather than reboot");
    pthread_mutex_destroy(&usb->mu);
    free(usb);
    return failed;
}

static int virtio_pci_tests(HvMachine *machine) {
    HvVirtio transport;
    hv_virtio_init(&transport, machine, 16, 0x038000, 2, 0);
    int failed = check(hv_virtio_add_shared_memory(&transport, 2, 1ull << 33, NULL, NULL) == 0,
        "VirtIO GPU host-visible memory capability installs");
    const uint8_t *notify_cap = NULL;
    const uint8_t *shared_cap = NULL;
    unsigned previous_end = 0x40;
    unsigned count = 0;
    unsigned offset = transport.pci.config[0x34];
    int layout_ok = 1;
    while (offset && count < 8) {
        const uint8_t *cap = transport.pci.config + offset;
        if (offset < previous_end || offset + cap[2] > 0x100 || cap[2] < 16) {
            layout_ok = 0;
            break;
        }
        if (cap[3] == 2) notify_cap = cap;
        if (cap[3] == 8) shared_cap = cap;
        previous_end = offset + cap[2];
        offset = cap[1];
        count++;
    }
    failed += check(layout_ok && !offset && count == 5 && notify_cap && shared_cap,
        "VirtIO PCI capabilities do not overlap or cycle");
    if (notify_cap && shared_cap) {
        uint32_t multiplier, notify_length, length_low, length_high;
        memcpy(&multiplier, notify_cap + 16, sizeof multiplier);
        memcpy(&notify_length, notify_cap + 12, sizeof notify_length);
        memcpy(&length_low, shared_cap + 12, sizeof length_low);
        memcpy(&length_high, shared_cap + 20, sizeof length_high);
        transport.pci.bar_write(&transport.pci, 4, 0x16, 1, 2);
        uint64_t queue_offset = transport.pci.bar_read(&transport.pci, 4, 0x1e, 2);
        failed += check(multiplier == 4 && queue_offset * multiplier + 2 <= notify_length,
            "VirtIO GPU second queue notification stays inside its advertised region");
        failed += check(shared_cap[2] == 24 && shared_cap[4] == 2 && shared_cap[5] == 1 &&
            ((uint64_t)length_high << 32 | length_low) == (1ull << 33),
            "VirtIO GPU shared memory ID and 64-bit size survive capability chaining");
    }
    HvPcie bus = {.m = machine};
    HvVirtioGpu *gpu = hv_virtio_gpu_create(machine, &bus, NULL);
    failed += check(gpu && gpu->vio.pci.config[0x0a] == 0x80 &&
        gpu->vio.pci.config[0x0b] == 3,
        "VirtIO GPU identifies as a non-VGA display controller");
    if (gpu) {
        HvPciDev *pci = &gpu->vio.pci;
        failed += check(pci->msix_nvec == 3 &&
            pci->bar_size[4] == 0x8000 &&
            pci->msix_table_off >= 0x4000 &&
            pci->msix_pba_off >= pci->msix_table_off + 3 * 16 &&
            pci->bar_read(pci, 4, 0x10, 2) == 0xffff,
            "GPU MSI-X provides config and two queue vectors, initially unassigned");
        pci->bar_write(pci, 4, 0x10, 0, 2);
        pci->bar_write(pci, 4, 0x16, 0, 2);
        pci->bar_write(pci, 4, 0x1a, 1, 2);
        pci->bar_write(pci, 4, 0x16, 1, 2);
        pci->bar_write(pci, 4, 0x1a, 2, 2);
        failed += check(pci->bar_read(pci, 4, 0x10, 2) == 0 &&
            pci->bar_read(pci, 4, 0x1a, 2) == 2 && gpu->vio.q[0].msix_vector == 1,
            "GPU config and per-queue MSI-X assignments round-trip independently");
        pci->config[pci->msix_cap + 3] |= 0x80;
        hv_virtio_queue_interrupt(&gpu->vio, 0);
        hv_virtio_queue_interrupt(&gpu->vio, 1);
        failed += check(pci->msix_pba == 6 && !gpu->vio.isr,
            "GPU masked MSI-X completions pend the selected queue vectors");
        pci->bar_write(pci, 4, 0x1a, 3, 2);
        failed += check(pci->bar_read(pci, 4, 0x1a, 2) == 0xffff,
            "GPU rejects unavailable MSI-X vectors");
        pci->bar_write(pci, 4, 0x14, 0, 1);
        failed += check(pci->bar_read(pci, 4, 0x10, 2) == 0xffff &&
            gpu->vio.q[0].msix_vector == 0xffff && gpu->vio.q[1].msix_vector == 0xffff,
            "VirtIO reset clears config and queue MSI-X assignments");
        hv_virtio_gpu_backend_close(&gpu->backend);
        pthread_mutex_destroy(&gpu->fence_mu);
        free(gpu);
    }
    return failed;
}

static int smc_tests(HvMachine *machine, HvCpu *cpu, uint8_t *ram) {
    const uint32_t calls[] = {0xd4000003, 0xd4000023, 0xd4000002};
    const uint64_t functions[] = {0xc3000001, 0x84000000};
    int failed = 0;
    for (int stub = 0; stub <= 1; stub++) {
        machine->smc_stub = stub;
        for (int level = 0; level <= 1; level++) {
            for (size_t call = 0; call < sizeof calls / sizeof calls[0]; call++) {
                for (size_t function = 0; function < sizeof functions / sizeof functions[0]; function++) {
                    hv_flush_blocks(machine);
                    memcpy(ram + 1024, &calls[call], sizeof calls[call]);
                    hv_cpu_reset(cpu, machine);
                    cpu->pc = 0x10400;
                    cpu->sp = 0x13000;
                    cpu->el = cpu->spsel = (uint32_t)level;
                    cpu->vbar_el1 = 0x11000;
                    cpu->nzcv = 0xa0000000;
                    for (int reg = 0; reg < 31; reg++) cpu->x[reg] = 0x1200 + reg;
                    cpu->x[0] = functions[function];
                    machine->stop_pc = 0x10404;
                    machine->stop_pc2 = level ? 0x11200 : 0x11400;
                    int accepted = level && (call == 2 || (stub && call == 0));
                    int correct = hv_run(cpu) == HV_EXIT_HALT && cpu->nzcv == 0xa0000000 &&
                        cpu->pc == (accepted ? machine->stop_pc : machine->stop_pc2);
                    if (accepted)
                        correct &= cpu->sp == 0x13000 &&
                            cpu->x[0] == (call == 2 && function == 1 ? 0x10000 : UINT64_MAX);
                    else
                        correct &= cpu->elr_el1 == 0x10400 && cpu->esr_el1 == 0x02000000;
                    for (int reg = 1; reg < 31; reg++) correct &= cpu->x[reg] == (uint64_t)(0x1200 + reg);
                    char name[120];
                    snprintf(name, sizeof name, "SMCCC stub=%d EL%d call=%zu function=%zu preserves state and traps",
                        stub, level, call, function);
                    failed += check(correct, name);
                }
            }
        }
    }
    machine->smc_stub = 0;
    machine->stop_pc2 = 0;
    return failed;
}

static int counter_tests(HvMachine *machine, HvCpu *cpu, uint8_t *ram) {
    const uint32_t program[] = {
        0xd53b9d0f, 0xaa0f03e5,
        0xd53be042, 0xd53be026, 0xd53be0cf, 0xd53be0a7,
        0xd53be052, 0xd53be05c, 0xd53b9d03, 0xd53b9d13,
        0x14000001,
    };
    const int registers[] = {2, 6, 15, 7, 18, 28, 3, 19, 5};
    const uint64_t frequencies[] = {0, 19200000, 24000000};
    uint64_t saved_frequency = hv_android_counter_hz;
    int failed = 0;
    memcpy(ram + 512, program, sizeof program);
    machine->stats_interval = 3600;
    for (size_t variant = 0; variant < sizeof frequencies / sizeof frequencies[0]; variant++) {
        hv_android_counter_hz = frequencies[variant];
        hv_flush_blocks(machine);
        for (unsigned resume = 0; resume < 3; resume++) {
            /* Reuse the cold-compiled blocks after each stopped-vCPU bias update. */
            machine->counter_bias = resume * 240000ull;
            for (int level = 0; level <= 1; level++) {
                hv_cpu_reset(cpu, machine);
                cpu->pc = 0x10200;
                cpu->sp = 0x13000;
                cpu->el = (uint32_t)level;
                cpu->spsel = (uint32_t)level;
                cpu->cntkctl_el1 = cpu->el0_cnt = 3;
                cpu->cntvoff = 12345;
                cpu->nzcv = 0xa0000000;
                cpu->x[16] = 0x1234;
                cpu->x[17] = 0x5678;
                machine->stop_pc = 0x10200 + sizeof program;
                uint64_t calls = machine->stats.helper[HV_OP_MRS];
                uint64_t before = hv_counter() - machine->counter_bias;
                int reason = hv_run(cpu);
                uint64_t after = hv_counter() - machine->counter_bias;
                int correct = reason == HV_EXIT_HALT && cpu->nzcv == 0xa0000000 &&
                    cpu->x[16] == 0x1234 && cpu->x[17] == 0x5678;
                for (size_t index = 0; index < sizeof registers / sizeof registers[0]; index++) {
                    uint64_t value = cpu->x[registers[index]];
                    if (index >= 6) value >>= 7;
                    else if (index != 1 && index != 3) value += cpu->cntvoff;
                    correct &= value >= before && value <= after;
                }
                correct &= machine->stats.helper[HV_OP_MRS] - calls == (frequencies[variant] ? 0 : 9);
                char name[128];
                snprintf(name, sizeof name, "counter %llu Hz EL%d resume %u: values, offsets, flags, stolen registers and helper calls",
                    (unsigned long long)frequencies[variant], level, resume);
                failed += check(correct, name);
            }
        }
        int permissions_ok = 1;
        const uint32_t reads[] = {0xd53be042, 0xd53be026, 0xd53be05f, 0xd53be03f};
        for (unsigned enables = 0; enables < 4; enables++) {
            for (size_t index = 0; index < sizeof reads / sizeof reads[0]; index++) {
                hv_flush_blocks(machine);
                memcpy(ram + 768, &reads[index], sizeof reads[index]);
                hv_cpu_reset(cpu, machine);
                cpu->pc = 0x10300;
                cpu->sp = 0x13000;
                cpu->el = cpu->spsel = 0;
                cpu->cntkctl_el1 = cpu->el0_cnt = enables;
                cpu->vbar_el1 = 0x11000;
                machine->stop_pc = 0x10304;
                machine->stop_pc2 = 0x11400;
                int allowed = (enables & (index & 1 ? 1 : 2)) != 0;
                permissions_ok &= hv_run(cpu) == HV_EXIT_HALT &&
                    cpu->pc == (allowed ? 0x10304 : 0x11400) &&
                    (allowed || (cpu->el == 1 && cpu->elr_el1 == 0x10300 && cpu->esr_el1 == 0x02000000));
            }
        }
        char name[100];
        snprintf(name, sizeof name, "counter %llu Hz: EL0 access gates including XZR",
            (unsigned long long)frequencies[variant]);
        failed += check(permissions_ok, name);
    }
    hv_android_counter_hz = saved_frequency;
    machine->counter_bias = 0;
    hv_flush_blocks(machine);
    machine->stats_interval = 0;
    machine->stop_pc2 = ~0ull;
    return failed;
}

static int counter_benchmark(HvMachine *machine, HvCpu *cpu, uint8_t *ram) {
    uint64_t saved_frequency = hv_android_counter_hz;
    if (!saved_frequency) return 0;
    int failed = 0;
    const uint32_t program[] = {0xd53be041, 0xd53b9d02, 0xf1000400, 0x54ffffa1, 0x14000001};
    memcpy(ram + 1024, program, sizeof program);
    for (int native = 0; native <= 1; native++) {
        hv_android_counter_hz = native ? saved_frequency : 0;
        hv_flush_blocks(machine);
        hv_cpu_reset(cpu, machine);
        cpu->pc = 0x10400;
        cpu->sp = 0x13000;
        cpu->x[0] = 100000;
        machine->stop_pc = 0x10400 + sizeof program;
        struct timespec before, after;
        clock_gettime(CLOCK_MONOTONIC, &before);
        int reason = hv_run(cpu);
        clock_gettime(CLOCK_MONOTONIC, &after);
        double milliseconds = (after.tv_sec - before.tv_sec) * 1000.0 +
            (after.tv_nsec - before.tv_nsec) / 1000000.0;
        printf("Counter benchmark (%s): %.3f ms\n", native ? "native JIT" : "helper", milliseconds);
        failed += check(reason == HV_EXIT_HALT && cpu->x[0] == 0,
            native ? "native counter loop completes 100000 iterations" : "helper counter loop completes 100000 iterations");
    }
    hv_android_counter_hz = saved_frequency;
    hv_flush_blocks(machine);
    return failed;
}

static int native_state_tests(HvMachine *machine, HvCpu *cpu, uint8_t *ram) {
    int failed = 0;
    machine->stats_interval = 3600;
    for (int level = 0; level <= 1; level++) {
        int correct = 1;
        for (unsigned option = 0; option < 16; option++) {
            uint32_t program[] = {0xd503305fu | option << 8, 0xc8037c22u, 0x14000001u};
            hv_flush_blocks(machine);
            memcpy(ram + 1536, program, sizeof program);
            hv_cpu_reset(cpu, machine);
            cpu->pc = 0x10600;
            cpu->sp = 0x13f00;
            cpu->el = cpu->spsel = (uint32_t)level;
            cpu->nzcv = 0xa0000000;
            for (unsigned reg = 0; reg < 31; reg++) cpu->x[reg] = 0x123400 + reg;
            cpu->x[1] = cpu->excl_addr = 0x12000;
            cpu->x[2] = 0x88776655;
            cpu->excl_size = 8;
            cpu->excl_val[0] = 0x11223344;
            memcpy(ram + 0x2000, &cpu->excl_val[0], 8);
            machine->stop_pc = 0x10600 + sizeof program;
            uint64_t helpers = machine->stats.helper[HV_OP_CLREX];
            correct &= hv_run(cpu) == HV_EXIT_HALT && cpu->x[3] == 1 &&
                cpu->excl_addr == UINT64_MAX && cpu->nzcv == 0xa0000000 && cpu->sp == 0x13f00 &&
                machine->stats.helper[HV_OP_CLREX] == helpers;
            uint64_t value;
            memcpy(&value, ram + 0x2000, 8);
            correct &= value == 0x11223344;
            for (unsigned reg = 0; reg < 31; reg++)
                if (reg != 1 && reg != 2 && reg != 3) correct &= cpu->x[reg] == 0x123400 + reg;
        }
        char name[120];
        snprintf(name, sizeof name, "native CLREX EL%d: all immediate options, STXR failure, registers and flags, zero helper calls", level);
        failed += check(correct, name);
    }
    const unsigned registers[] = {1, 6, 7, 15, 18, 28};
    uint64_t dczid;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
    printf("DC ZVA host block: %llu bytes, prohibited=%llu\n",
        4ull << (dczid & 15), (unsigned long long)((dczid >> 4) & 1));
    for (int slow = 0; slow <= 1; slow++) {
        machine->slow_mem = slow;
        for (int level = 0; level <= 1; level++) {
            for (int enabled = 0; enabled <= 1; enabled++) {
                int correct = 1;
                for (unsigned i = 0; i < sizeof registers / sizeof *registers; i++) {
                    unsigned rt = registers[i];
                    uint32_t program[] = {0xd50b7420u | rt, 0x14000001u};
                    hv_flush_blocks(machine);
                    memcpy(ram + 1536, program, sizeof program);
                    memset(ram + 0x2000, 0x5a, 256);
                    hv_cpu_reset(cpu, machine);
                    cpu->pc = 0x10600;
                    cpu->sp = 0x13f00;
                    cpu->el = cpu->spsel = (uint32_t)level;
                    cpu->sctlr_el1 = enabled ? 1u << 14 : 0;
                    cpu->nzcv = 0xa0000000;
                    cpu->vbar_el1 = 0x11000;
                    for (unsigned reg = 0; reg < 31; reg++) cpu->x[reg] = 0x123400 + reg;
                    cpu->x[rt] = 0x1207f; /* Last byte of a 64-byte block. */
                    uint64_t pa;
                    int refill = (int)hv_mmu_access(cpu, 0x12040, HV_ACC_WRITE, level, &pa);
                    machine->stop_pc = 0x10600 + sizeof program;
                    machine->stop_pc2 = level ? 0x11200 : 0x11400;
                    uint64_t helpers = machine->stats.helper[HV_OP_SYS];
                    int allowed = level || enabled;
                    int reason = hv_run(cpu);
                    int trial = refill == 0 && reason == HV_EXIT_HALT && cpu->nzcv == 0xa0000000 &&
                        cpu->pc == (allowed ? machine->stop_pc : machine->stop_pc2) &&
                        machine->stats.helper[HV_OP_SYS] - helpers == (uint64_t)(slow || !allowed);
                    if (!allowed) trial &= cpu->elr_el1 == 0x10600 && cpu->esr_el1 == 0x02000000;
                    for (unsigned byte = 0; byte < 256; byte++)
                        trial &= ram[0x2000 + byte] == (allowed && byte >= 64 && byte < 128 ? 0 : 0x5a);
                    for (unsigned reg = 0; reg < 31; reg++)
                        trial &= cpu->x[reg] == (reg == rt ? 0x1207f : 0x123400 + reg);
                    if (!trial) printf("DC ZVA diagnostic slow=%d EL%d DZE=%d rt=%u refill=%d reason=%d pc=%llx esr=%llx helpers=%llu nzcv=%llx block=%u guard=%u\n",
                        slow, level, enabled, rt, refill, reason, (unsigned long long)cpu->pc,
                        (unsigned long long)cpu->esr_el1, (unsigned long long)(machine->stats.helper[HV_OP_SYS] - helpers),
                        (unsigned long long)cpu->nzcv, ram[0x2040], ram[0x2080]);
                    correct &= trial;
                }
                char name[130];
                snprintf(name, sizeof name, "DC ZVA %s EL%d DZE=%d: exact 64-byte range, permissions, registers and helper calls",
                    slow ? "helper" : "native", level, enabled);
                failed += check(correct, name);
            }
        }
    }
    machine->slow_mem = 0;
    machine->stats_interval = 0;
    machine->stop_pc2 = ~0ull;
    hv_flush_blocks(machine);
    return failed;
}

static int sysreg_inline_tests(HvMachine *machine, HvCpu *cpu, uint8_t *ram) {
#define TEST_SR(a,b,c,d,e) ((a) << 14 | (b) << 11 | (c) << 7 | (d) << 3 | (e))
    enum { PRIVILEGED, FREQUENCY, CACHE, PHYSICAL_CVAL, VIRTUAL_CVAL };
    const struct {
        const char *name;
        uint32_t reg;
        size_t offset;
        uint64_t constant;
        int gate;
    } cases[] = {
        {"CNTFRQ", TEST_SR(3,3,14,0,0), 0, HV_GUEST_CNTFRQ, FREQUENCY},
        {"CTR", TEST_SR(3,3,0,0,1), 0, HV_GUEST_CTR, CACHE},
        {"CNTP_CVAL", TEST_SR(3,3,14,2,2), offsetof(HvCpu, cntp_cval), 0, PHYSICAL_CVAL},
        {"CNTV_CVAL", TEST_SR(3,3,14,3,2), offsetof(HvCpu, cntv_cval), 0, VIRTUAL_CVAL},
        {"MPIDR", TEST_SR(3,0,0,0,5), offsetof(HvCpu, mpidr), 0, PRIVILEGED},
        {"CNTKCTL", TEST_SR(3,0,14,1,0), offsetof(HvCpu, cntkctl_el1), 0, PRIVILEGED},
        {"CPACR", TEST_SR(3,0,1,0,2), offsetof(HvCpu, cpacr_el1), 0, PRIVILEGED},
        {"TCR", TEST_SR(3,0,2,0,2), offsetof(HvCpu, tcr_el1), 0, PRIVILEGED},
        {"MAIR", TEST_SR(3,0,10,2,0), offsetof(HvCpu, mair_el1), 0, PRIVILEGED},
    };
#undef TEST_SR
    const unsigned registers[] = {0, 6, 7, 15, 18, 28, 31};
    int failed = 0;
    machine->stats_interval = 3600;
    for (unsigned test = 0; test < sizeof cases / sizeof *cases; test++) {
        for (int level = 0; level <= 1; level++) {
            int correct = 1;
            for (unsigned r = 0; r < sizeof registers / sizeof *registers; r++) {
                unsigned rt = registers[r];
                uint32_t program[] = {0xd5200000u | cases[test].reg << 5 | rt, 0x14000001u};
                hv_flush_blocks(machine);
                memcpy(ram + 1792, program, sizeof program);
                /* Reuse translations while permissions and backing values change. */
                for (unsigned enables = 0; enables < 4; enables++) {
                    for (unsigned phase = 0; phase < 2; phase++) {
                        hv_cpu_reset(cpu, machine);
                        cpu->pc = 0x10700;
                        cpu->sp = 0x13f00;
                        cpu->sp_el1 = 0x13f00;
                        cpu->el = cpu->spsel = (uint32_t)level;
                        cpu->vbar_el1 = 0x11000;
                        cpu->sctlr_el1 = enables & 1 ? 1u << 15 : 0;
                        cpu->cntkctl_el1 = 0xdead0000ull | enables |
                            (enables & 1u) << 9 | (enables & 2u) << 7;
                        cpu->el0_cnt = enables;
                        cpu->cntp_cval = 0xfedcba9876543210ull + phase;
                        cpu->cntv_cval = 0x8877665544332211ull + phase;
                        cpu->mpidr = 0x80000100ull + phase;
                        cpu->cpacr_el1 = 3u << 20 | phase << 28;
                        cpu->tcr_el1 = 0x1234567800000000ull + phase;
                        cpu->mair_el1 = 0xff4400aa55001122ull + phase;
                        cpu->nzcv = 0xa0000000;
                        for (unsigned reg = 0; reg < 31; reg++) cpu->x[reg] = 0x123400 + reg;
                        int allowed = level || (cases[test].gate == FREQUENCY && enables != 0) ||
                            (cases[test].gate == CACHE && (enables & 1)) ||
                            (cases[test].gate == PHYSICAL_CVAL && (enables & 1)) ||
                            (cases[test].gate == VIRTUAL_CVAL && (enables & 2));
                        uint64_t expected = cases[test].constant;
                        if (cases[test].offset) memcpy(&expected, (uint8_t *)cpu + cases[test].offset, 8);
                        machine->stop_pc = 0x10700 + sizeof program;
                        machine->stop_pc2 = level ? 0x11200 : 0x11400;
                        uint64_t calls = machine->stats.helper[HV_OP_MRS];
                        int trial = hv_run(cpu) == HV_EXIT_HALT && cpu->nzcv == 0xa0000000 &&
                            cpu->sp == 0x13f00 && cpu->pc == (allowed ? machine->stop_pc : machine->stop_pc2) &&
                            machine->stats.helper[HV_OP_MRS] - calls == (uint64_t)!allowed;
                        if (!allowed) trial &= cpu->elr_el1 == 0x10700 && cpu->esr_el1 == 0x02000000;
                        for (unsigned reg = 0; reg < 31; reg++)
                            trial &= cpu->x[reg] == (allowed && reg == rt ? expected : 0x123400 + reg);
                        if (!trial) printf("MRS diagnostic %s EL%d rt=%u enables=%u phase=%u pc=%llx calls=%llu\n",
                            cases[test].name, level, rt, enables, phase, (unsigned long long)cpu->pc,
                            (unsigned long long)(machine->stats.helper[HV_OP_MRS] - calls));
                        correct &= trial;
                    }
                }
            }
            char name[150];
            snprintf(name, sizeof name, "inline %s EL%d: values, all permission combinations, XZR/stolen registers and cached-block reuse",
                cases[test].name, level);
            failed += check(correct, name);
        }
    }
    for (unsigned test = 0; test < 5; test++) {
        int correct = 1;
        for (int level = 0; level <= 1; level++) {
            uint32_t program[] = {0xd5000000u | cases[test].reg << 5 | 18u, 0x14000001u};
            hv_flush_blocks(machine);
            memcpy(ram + 1792, program, sizeof program);
            hv_cpu_reset(cpu, machine);
            cpu->pc = 0x10700;
            cpu->sp = 0x13f00;
            cpu->el = cpu->spsel = (uint32_t)level;
            cpu->vbar_el1 = 0x11000;
            cpu->cntkctl_el1 = 3u << 8;
            cpu->x[18] = 0xaabbccddeeff0011ull;
            machine->stop_pc = 0x10700 + sizeof program;
            machine->stop_pc2 = level ? 0x11200 : 0x11400;
            int writable = cases[test].gate == PHYSICAL_CVAL || cases[test].gate == VIRTUAL_CVAL;
            uint64_t calls = machine->stats.helper[HV_OP_MSR];
            correct &= hv_run(cpu) == HV_EXIT_HALT && cpu->x[18] == 0xaabbccddeeff0011ull &&
                cpu->pc == (writable ? machine->stop_pc : machine->stop_pc2) &&
                machine->stats.helper[HV_OP_MSR] - calls == 1;
            if (writable) {
                uint64_t value;
                memcpy(&value, (uint8_t *)cpu + cases[test].offset, 8);
                correct &= value == 0xaabbccddeeff0011ull;
            } else correct &= cpu->elr_el1 == 0x10700 && cpu->esr_el1 == 0x02000000;
        }
        char name[120];
        snprintf(name, sizeof name, "%s writes retain helper semantics and read-only exceptions", cases[test].name);
        failed += check(correct, name);
    }
    machine->stats_interval = 0;
    machine->stop_pc2 = ~0ull;
    hv_flush_blocks(machine);
    return failed;
}

static int sysreg_read_benchmark(HvMachine *machine, HvCpu *cpu, uint8_t *ram) {
    const uint32_t program[] = {0xd53be001, 0xd53b0022, 0xf1000400, 0x54ffffa1, 0x14000001};
    hv_flush_blocks(machine);
    memcpy(ram + 2048, program, sizeof program);
    hv_cpu_reset(cpu, machine);
    cpu->pc = 0x10800;
    cpu->sp = 0x13f00;
    cpu->x[0] = 100000;
    machine->stop_pc = 0x10800 + sizeof program;
    machine->stats_interval = 3600;
    uint64_t calls = machine->stats.helper[HV_OP_MRS];
    struct timespec before, after;
    clock_gettime(CLOCK_MONOTONIC, &before);
    int reason = hv_run(cpu);
    clock_gettime(CLOCK_MONOTONIC, &after);
    printf("Sysreg read benchmark: %.3f ms, %llu MRS helpers for 200000 reads\n",
        (after.tv_sec - before.tv_sec) * 1000.0 + (after.tv_nsec - before.tv_nsec) / 1000000.0,
        (unsigned long long)(machine->stats.helper[HV_OP_MRS] - calls));
    int failed = check(reason == HV_EXIT_HALT && cpu->x[0] == 0 &&
        cpu->x[1] == HV_GUEST_CNTFRQ && cpu->x[2] == HV_GUEST_CTR,
        "100000 iterations of frequency/cache reads retain exact values");
    machine->stats_interval = 0;
    hv_flush_blocks(machine);
    return failed;
}

int main(void) {
    char error[256];
    if (hv_android_cpu_check(error, sizeof error) != 0) {
        fprintf(stderr, "%s\n", error);
        return 1;
    }
    int failed = 0;
    const uint64_t mib = 1024ull * 1024;
    AndroidMemoryPlan plan;
    size_t jit_size;
    failed += check(hv_android_jit_size(256, &jit_size) == 0 && jit_size == 256 * mib &&
        hv_android_jit_size(257, &jit_size) == 0 && jit_size == 257 * mib &&
        hv_android_jit_size(513, &jit_size) == 0 && jit_size == 513 * mib &&
        hv_android_jit_size(2048, &jit_size) == 0 && jit_size == 2048 * mib &&
        hv_android_jit_size(0, &jit_size) != 0 && hv_android_jit_size(255, &jit_size) != 0 &&
        hv_android_jit_size(2049, &jit_size) != 0 && hv_android_jit_size(UINT64_MAX, &jit_size) != 0,
        "custom JIT preserves exact MiB and rejects values outside 256–2048 MiB");
    failed += check(hv_android_memory_plan(12 * 1024 * mib, 10 * 1024 * mib, 4096, &plan) == 0 &&
        plan.ram_bytes == 4096 * mib && plan.jit_bytes == 2048 * mib,
        "memory plan grows JIT to 2 GiB with headroom");
    failed += check(hv_android_memory_plan(12 * 1024 * mib, 4 * 1024 * mib, 4096, &plan) == 0 &&
        plan.ram_bytes == 4096 * mib && plan.jit_bytes == 512 * mib,
        "memory plan keeps requested RAM without a free-memory budget gate");
    failed += check(hv_android_memory_plan(16 * 1024 * mib, 14 * 1024 * mib, 6144, &plan) == 0 &&
        plan.ram_bytes == 6144 * mib, "memory plan supports more than 4 GiB");
    failed += check(hv_android_memory_plan(32 * 1024 * mib, 30 * 1024 * mib, 1537, &plan) == 0 &&
        plan.ram_bytes == 1537 * mib, "memory plan preserves arbitrary MiB requests");
    uint64_t minimum_available = 768 * mib + 384 * mib + 1024 * mib +
        ((1024 * mib) >> HV_TLB_PAGE_BITS) * (5 + 8 * HV_MAX_CPUS) +
        hv_android_jit_budget(512 * mib);
    failed += check(hv_android_memory_plan(4 * 1024 * mib, minimum_available, 1024, &plan) == 0 &&
        plan.ram_bytes == 1024 * mib && plan.jit_bytes == 512 * mib &&
        hv_android_memory_plan(4 * 1024 * mib, minimum_available - 1, 1024, &plan) == 0 &&
        plan.ram_bytes == 1024 * mib && plan.jit_bytes == 512 * mib,
        "memory plan retains minimum JIT even below the old budget threshold");
    failed += check(hv_android_memory_plan(4 * 1024 * mib, 1024 * mib, 4096, &plan) == 0 &&
        hv_android_memory_plan(0, 0, 4096, &plan) == 0 &&
        hv_android_memory_plan(4 * 1024 * mib, 5 * 1024 * mib, 4096, &plan) == 0 &&
        hv_android_memory_plan(1024 * mib, 0, 8192, &plan) == 0 &&
        plan.ram_bytes == 8192 * mib && plan.jit_bytes == 512 * mib,
        "memory statistics do not reject RAM requests even when missing or smaller than requested RAM");
    failed += check(hv_android_memory_plan(UINT64_MAX, UINT64_MAX, UINT64_MAX, &plan) != 0 &&
        hv_android_memory_plan(UINT64_MAX, UINT64_MAX, 262144, &plan) != 0 &&
        hv_android_memory_plan(4 * 1024 * mib, 3 * 1024 * mib, 1023, &plan) != 0,
        "memory plan rejects invalid requests and physical address overlap");
    size_t sample_bytes = 2u << 20;
    uint8_t *sample_ram = hv_android_ram_open(sample_bytes);
    _Atomic int cancelled = 0;
    if (sample_ram == MAP_FAILED) {
        perror("Guest RAM memfd");
        return 1;
    }
    failed += check(hv_android_ram_prefault(sample_ram, sample_bytes, &cancelled) == 0 &&
        sample_ram[0] == 0 && sample_ram[sample_bytes - 1] == 0, "memfd RAM allocation and prefault");
    sample_ram[sample_bytes - 1] = 42;
    atomic_store(&cancelled, 1);
    failed += check(hv_android_ram_prefault(sample_ram, sample_bytes, &cancelled) != 0 &&
        sample_ram[sample_bytes - 1] == 42, "RAM prefault honors cancellation");
    atomic_store(&cancelled, 0);
    failed += check(hv_android_ram_prefault(sample_ram, sample_bytes, &cancelled) == 0 &&
        sample_ram[0] == 0 && sample_ram[sample_bytes - 1] == 42,
        "RAM prefault retries without a pressure gate or clearing existing page contents");
    munmap(sample_ram, sample_bytes);
    failed += check(((hv_android_isar1() >> 36) & 15) == !!(getauxval(AT_HWCAP) & HWCAP_SB),
        "guest speculation barrier capability matches host");
    uint64_t before = hv_counter();
    usleep(20000);
    uint64_t elapsed = hv_counter() - before;
    failed += check(elapsed >= 240000 && elapsed < 24000000, "24 MHz counter");

    HvJitRegion region;
    if (hv_jit_region_open(&region, 65536) != 0) {
        perror("JIT dual mapping");
        return 1;
    }
    uint32_t *code = hv_jit_reserve(&region, 2);
    uint32_t body[] = {0xd2800540, 0xd65f03c0};
    hv_jit_write(&region, code, body, sizeof body);
    hv_jit_finish(&region, code, 2);
    long (*function)(void) = (long (*)(void))code;
    failed += check(function() == 42, "execute RX alias");
    body[0] = 0xd2800a80;
    hv_jit_write(&region, code, body, sizeof body);
    hv_jit_finish(&region, code, 2);
    failed += check(function() == 84, "update code and synchronize caches");
    region.limit = 15;
    size_t want = 32;
    failed += check(!hv_jit_reserve(&region, 14) && region.used == 2 &&
        hv_jit_reserve_up_to(&region, 3, &want) == code + 2 &&
        want == 12 && region.used == 14 && !hv_jit_reserve(&region, 1) && region.used == 14,
        "failed reservations leave space available for an aligned JIT tail");
    hv_jit_region_close(&region);
    if (hv_jit_region_open(&region, (size_t)2048 << 20) != 0) {
        perror("2 GiB JIT mapping");
        return 1;
    }
    code = region.base + region.capacity - 2;
    hv_jit_write(&region, code, body, sizeof body);
    hv_jit_finish(&region, code, 2);
    function = (long (*)(void))code;
    failed += check(function() == 84, "execute at far end of 2 GiB JIT mapping");
    hv_jit_region_close(&region);

    static HvMachine machine;
    static HvCpu cpu;
    if (hv_android_jit_size(256, &jit_size) != 0 || hv_machine_init(&machine, jit_size) != 0) {
        fprintf(stderr, "Cannot initialize translated CPU.\n");
        return 1;
    }
    uint8_t *ram = aligned_alloc(16384, 16384);
    if (!ram) return 1;
    memset(ram, 0, 16384);
    const uint32_t program[] = {
        0xd2800500,
        0x91000800,
        0xd28006f2,
        0x91000644,
        0xd53be001,
        0xd2824690,
        0xd28acf11,
        0xd53be042,
        0xd53bd043,
        0xf90007e0, /* str x0, [sp, #8] */
        0xf94007e5, /* ldr x5, [sp, #8] */
        0xf8686be9, /* ldr x9, [sp, x8] */
        0x14000001,
    };
    memcpy(ram, program, sizeof program);
    if (hv_machine_add_ram(&machine, 0x10000, 16384, ram, 0) != 0) return 1;
    hv_cpu_reset(&cpu, &machine);
    cpu.pc = 0x10000;
    cpu.sp = 0x12fe0;
    cpu.x[8] = 30;
    const uint64_t cross_page = 0x123456789abcdef0ull;
    memcpy(ram + 0x2ffe, &cross_page, sizeof cross_page);
    cpu.tpidr_el0 = 0x12345678;
    machine.stop_pc = 0x10000 + sizeof program;
    int reason = hv_run(&cpu);
    failed += check(reason == HV_EXIT_HALT, "translated program exits");
    failed += check(cpu.x[0] == 42, "translated arithmetic");
    failed += check(cpu.x[18] == 55 && cpu.x[4] == 56, "guest x18 stays separate from Android x18");
    failed += check(cpu.x[1] == 24000000, "guest CNTFRQ");
    failed += check(cpu.x[2] >= before && cpu.x[2] <= hv_counter(), "guest CNTVCT shares timer timebase");
    failed += check(cpu.x[3] == 0x12345678, "guest TLS");
    failed += check(cpu.x[16] == 0x1234 && cpu.x[17] == 0x5678,
        "shared-library helper preserves guest x16/x17");
    failed += check(cpu.x[5] == 42 && cpu.x[9] == cross_page && cpu.sp == 0x12fe0,
        "stack loads and stores, including a cross-page indexed load");
    HvXhci keyboard = {.m = &machine};
    pthread_mutex_init(&keyboard.mu, NULL);
    const uint8_t pressed[8] = {2, 0, 4};
    const uint8_t released[8] = {0};
    keyboard.rhead = keyboard.rtail = HV_XHCI_REPORTS - 1;
    failed += check(hv_xhci_keystroke(&keyboard, 4, 1) &&
        keyboard.rtail == HV_XHCI_REPORTS + 1 &&
        !memcmp(keyboard.reports[HV_XHCI_REPORTS - 1], pressed, 8) &&
        !memcmp(keyboard.reports[0], released, 8) &&
        !memcmp(keyboard.state, released, 8), "text key press/release and ring wrap");
    failed += check(!hv_xhci_keystroke(&keyboard, 5, 0) &&
        keyboard.rtail == HV_XHCI_REPORTS + 1, "text waits for pending reports without dropping keys");
    keyboard.rhead = keyboard.rtail;
    keyboard.state[0] = 1;
    failed += check(!hv_xhci_keystroke(&keyboard, 5, 0) &&
        keyboard.state[0] == 1, "text does not disturb held physical keys");
    keyboard.state[0] = 0;
    failed += check(!hv_xhci_keystroke(&keyboard, 0xe1, 0) &&
        hv_xhci_keystroke(&keyboard, 5, 0) &&
        keyboard.reports[(HV_XHCI_REPORTS + 1) % HV_XHCI_REPORTS][0] == 0 &&
        keyboard.reports[(HV_XHCI_REPORTS + 1) % HV_XHCI_REPORTS][2] == 5,
        "text validates usage and resumes without Shift");
    pthread_mutex_destroy(&keyboard.mu);
    uint32_t solo_slots = machine.nslots;
    int solo_blocks = machine.nblocks;
    hv_flush_blocks(&machine);
    uint64_t flushes = machine.stats.block_flushes;
    machine.jit.limit = 4096; /* less than one translator chunk */
    static HvCpu parallel_cpus[4];
    pthread_t threads[4];
    for (int index = 0; index < 4; index++) {
        hv_cpu_reset_index(&parallel_cpus[index], &machine, (uint32_t)index);
        parallel_cpus[index].pc = 0x10000;
        parallel_cpus[index].sp = 0x13010 + 32 * index;
        parallel_cpus[index].tpidr_el0 = 0x12345678;
    }
    for (int index = 0; index < 4; index++) {
        if (pthread_create(&threads[index], NULL, run_cpu, &parallel_cpus[index]) != 0) return 1;
    }
    int parallel_ok = 1;
    for (int index = 0; index < 4; index++) {
        void *result;
        pthread_join(threads[index], &result);
        parallel_ok &= (intptr_t)result == HV_EXIT_HALT && parallel_cpus[index].x[0] == 42 &&
            parallel_cpus[index].x[16] == 0x1234 && parallel_cpus[index].x[17] == 0x5678;
    }
    failed += check(parallel_ok, "four concurrent translated vCPUs preserve independent registers");
    failed += check(machine.nslots == solo_slots && machine.nblocks == solo_blocks &&
        machine.jit.used == 4096 && machine.stats.block_flushes == flushes,
        "four cold vCPUs share one translation within a partial JIT chunk");
    failed += smc_tests(&machine, &cpu, ram);
    failed += counter_tests(&machine, &cpu, ram);
    failed += counter_benchmark(&machine, &cpu, ram);
    failed += native_state_tests(&machine, &cpu, ram);
    failed += sysreg_inline_tests(&machine, &cpu, ram);
    failed += sysreg_read_benchmark(&machine, &cpu, ram);
    failed += test_usb_cdrom(&machine);
    failed += virtio_pci_tests(&machine);
    failed += test_virtio_serial(&machine);
    failed += test_virtio_gpu(&machine);
    failed += test_input_audio(&machine);
    failed += reboot_tests(&machine, ram);
    failed += pretranslate_tests(&machine, &cpu);
    hv_machine_free(&machine);
    free(ram);
    failed += test_live_snapshot();
    printf("Android core: %d failure(s), host page size %ld.\n", failed, sysconf(_SC_PAGESIZE));
    return failed != 0;
}
