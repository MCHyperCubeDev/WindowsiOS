/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "winvirt.h"

#include <errno.h>
#include <fcntl.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_error.h>
#include <mach/vm_map.h>
#include <pthread/qos.h>
#endif
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "mmu.h"
#include "timer.h"
#ifdef HV_CROSS_JIT
#include "desktop_log.h"
#endif

#if defined(__APPLE__)
extern kern_return_t mach_memory_entry_ownership(mach_port_t entry, task_t owner, int ledger_tag, int ledger_flags);

uint8_t *hv_alloc_no_footprint(uint64_t size) {
    enum {
        CHUNK = 128u << 20,
        MAP_MEM_LEDGER_TAGGED_ = 0x002000,
        MAP_MEM_NAMED_CREATE_ = 0x020000,
        LEDGER_TAG_DEFAULT = 1,
        LEDGER_NO_FOOTPRINT = 1,
    };
    vm_address_t base = 0;
    if (vm_allocate(mach_task_self(), &base, size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return NULL;
    for (uint64_t off = 0; off < size; off += CHUNK) {
        uint64_t len = size - off < CHUNK ? size - off : CHUNK;
        memory_object_size_t got = len;
        mach_port_t entry = MACH_PORT_NULL;
        kern_return_t kr = mach_make_memory_entry_64(
            mach_task_self(), &got, 0,
            MAP_MEM_NAMED_CREATE_ | MAP_MEM_LEDGER_TAGGED_ | VM_PROT_READ | VM_PROT_WRITE,
            &entry, MACH_PORT_NULL);
        if (kr == KERN_SUCCESS)
            kr = mach_memory_entry_ownership(entry, TASK_NULL, LEDGER_TAG_DEFAULT, LEDGER_NO_FOOTPRINT);
        if (kr == KERN_SUCCESS) {
            vm_address_t to = base + off;
            kr = vm_map(mach_task_self(), &to, len, 0, VM_FLAGS_OVERWRITE, entry, 0, FALSE,
                        VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
        }
        if (entry != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), entry);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "winvm: guest RAM outside footprint refused (%s), falling back\n", mach_error_string(kr));
            vm_deallocate(mach_task_self(), base, size);
            return NULL;
        }
    }
    fprintf(stderr, "winvm: guest RAM (%llu MB) allocated outside Jetsam footprint\n",
            (unsigned long long)(size >> 20));
    return (uint8_t *)base;
}
#endif

struct PrefaultArgs {
    uint8_t *ram;
    uint64_t size;
};

static void *prefault_thread(void *arg) {
    struct PrefaultArgs a = *(struct PrefaultArgs *)arg;
    free(arg);
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    for (uint64_t off = 0; off < a.size; off += 0x1000)
        __atomic_fetch_add((volatile uint64_t *)(a.ram + off), 0, __ATOMIC_RELAXED);
    return NULL;
}

/* ACPI0013 Generic Event Device (GED) at 0x09080000: read clears latched event bits. */
static uint64_t ged_read(void *opaque, uint64_t off, unsigned size) {
    (void)size;
    HvWinVirt *b = opaque;
    if (off == 0) {
        uint32_t ev = __atomic_exchange_n(&b->ged_events, 0, __ATOMIC_ACQ_REL);
        return ev;
    }
    return 0;
}

static void ged_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    (void)opaque;
    (void)off;
    (void)v;
    (void)size;
}

static uint64_t tick_locked(HvMachine *m, HvCpu *cpu) {
    HvWinVirt *b = m->tick_opaque;
    uint64_t deadline = hv_timer_update(b->gic, cpu);
    if (cpu->index != 0) return deadline;
    hv_nvme_poll(b->nvme0);
    hv_nvme_poll(b->nvme1);
    hv_pl031_tick(b->rtc);
    if (b->poll) b->poll();
    hv_xhci_poll(b->usb);
    hv_virtio_gpu_poll(b->gpu);
    if (b->hda) hv_hda_poll(b->hda);
    if (b->snd) hv_virtio_snd_poll(b->snd);
    return deadline;
}

static uint64_t tick(HvMachine *m, HvCpu *cpu) {
    if (cpu->index != 0) {
        HvWinVirt *b = m->tick_opaque;
        uint64_t deadline = hv_timer_update(b->gic, cpu);
        if ((hv_nvme_has_completions(b->nvme0) || hv_nvme_has_completions(b->nvme1)) &&
            pthread_mutex_trylock(&m->dev_mu) == 0) {
            hv_nvme_poll(b->nvme0);
            hv_nvme_poll(b->nvme1);
            pthread_mutex_unlock(&m->dev_mu);
        }
        return deadline;
    }
    hv_dev_lock(m);
    uint64_t deadline = tick_locked(m, cpu);
    hv_dev_unlock(m);
    return deadline;
}

static void uart_stdout_cb(void *opaque, uint8_t c) {
    (void)opaque;
    fputc(c, stderr);
    if (c == '\n') fflush(stderr);
}

int hv_winvirt_create(HvWinVirt *b, HvMachine *m, HvCpu *cpu, int ncpus, uint64_t ram_size,
                      void *prealloc_ram, const char *code_fd_path, const char *vars_fd_path,
                      HvDisk *disk0, HvDisk *disk1, const uint8_t mac[6], int enable_sound,
                      const HvPlatformInfo *platform) {
    memset(b, 0, sizeof *b);
    b->m = m;
    b->cpu = cpu;
    b->ncpus = ncpus < 1 ? 1 : ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : ncpus;
    b->ram_size = ram_size;
#ifdef HV_CROSS_JIT
    hv_desktop_log("VM", "creating ARM64 board: RAM=%llu MiB CPUs=%d firmware=%s",
                   (unsigned long long)(ram_size >> 20), b->ncpus,
                   code_fd_path ? code_fd_path : "(none)");
#endif

    /* 1. Allocate Guest RAM (pre-allocated ledger-exempt on iOS, debugger ledger-exempt, file-backed, or anon mmap) */
    const char *ram_file = getenv("HV_RAM_FILE");
    b->ram = prealloc_ram ? (uint8_t *)prealloc_ram : MAP_FAILED;
#if defined(__APPLE__)
    if (b->ram == MAP_FAILED && !getenv("HV_RAM_NO_LEDGER")) {
        uint8_t *p = hv_alloc_no_footprint(ram_size);
        if (p) b->ram = p;
    }
#endif
    if (b->ram == MAP_FAILED && ram_file && *ram_file) {
        int fd = open(ram_file, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            unlink(ram_file);
            if (ftruncate(fd, (off_t)ram_size) == 0)
                b->ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
        }
        if (b->ram != MAP_FAILED && !getenv("HV_RAM_NO_PREFAULT")) {
            struct PrefaultArgs *a = malloc(sizeof *a);
            if (a) {
                a->ram = b->ram;
                a->size = ram_size;
                pthread_t t;
                if (pthread_create(&t, NULL, prefault_thread, a) == 0) pthread_detach(t);
                else free(a);
            }
        }
    }
    if (b->ram == MAP_FAILED)
        b->ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (b->ram == MAP_FAILED) return -1;

    /* 2. Build Flattened Device Tree (placed at 0x40000000 on every reset) */
    b->dtb = hv_fdt_build_virt(b->ncpus, WINVIRT_RAM_PA, ram_size, &b->dtb_size, platform);
    if (!b->dtb || b->dtb_size > ram_size) return -1;

    /* 3. Flash banks: pflash0 (64 MB read-only UEFI code HvRam) & pflash1 (64 MB persistent CFI01 NVRAM) */
    b->flash0 = hv_pflash_create(m, WINVIRT_FLASH0_PA, code_fd_path, 1);
    if (!b->flash0) {
        fprintf(stderr, "winvm: failed to load UEFI firmware %s\n", code_fd_path ? code_fd_path : "(null)");
        return -1;
    }
    b->flash1 = hv_pflash_create(m, WINVIRT_FLASH1_PA, vars_fd_path, 0);
    if (!b->flash1) {
        fprintf(stderr, "winvm: failed to open UEFI NVRAM %s\n", vars_fd_path ? vars_fd_path : "(null)");
        return -1;
    }

    /* 4. Register Guest RAM at 0x40000000 */
    hv_machine_add_ram(m, WINVIRT_RAM_PA, ram_size, b->ram, 0);

    /* 5. Interrupt controller: GICv3 + GICv3 ITS (LPI MSI-X for NVMe, xHCI, VirtIO) */
    b->gic = hv_gicv3_create(m, WINVIRT_GIC_DIST_PA, WINVIRT_GIC_REDIST_PA);
    b->its = hv_gicv3_its_create(m, b->gic, WINVIRT_GIC_ITS_PA);

    /* 6. Platform MMIO peripherals: PL011 UART, PL031 RTC, PL061 GPIO, ACPI GED, fw_cfg + ACPI */
    b->uart = hv_pl011_create(m, b->gic, WINVIRT_UART_PA, WINVIRT_INTID_UART);
    if (getenv("HV_SERIAL_STDERR")) b->uart->output = uart_stdout_cb;
    b->rtc = hv_pl031_create(m, b->gic, WINVIRT_RTC_PA, WINVIRT_INTID_RTC);
    if (!b->rtc) return -1;
    b->gpio = hv_pl061_create(m, b->gic, WINVIRT_GPIO_PA, WINVIRT_INTID_GPIO);
    hv_machine_add_mmio(m, WINVIRT_GED_PA, 0x1000, b, ged_read, ged_write, "acpi-ged");

    b->fw_cfg = hv_fw_cfg_create(m, WINVIRT_FW_CFG_PA, (uint16_t)ncpus);
    b->fb = hv_fb_display_create(m, b->fw_cfg);
    hv_acpi_build_and_register(b->fw_cfg, b->ncpus, ram_size, 0, 0, platform);

    /* 7. PCIe Root Complex (GPEX):
     *    Slot 0: Host Bridge (1b36:0008)
     *    Slot 1: VirtIO-Net  (1af4:1000)
     *    Slot 2: NVMe 0      (1b36:0010, serial WIN11IOS01 -> matches UEFI Boot0001!)
     *    Slot 3: xHCI USB 3  (1b36:000d, Port 1 Keyboard + Port 2 Absolute Tablet)
     *    Slot 4: NVMe 1      (optional installer/secondary image)
     *    Slot 5: VirtIO-Snd  (optional audio) */
    b->pcie = hv_pcie_create(m, b->gic, WINVIRT_PCIE_ECAM_PA, WINVIRT_PCIE_ECAM_SZ,
                             WINVIRT_PCIE_MMIO_PA, WINVIRT_PCIE_MMIO_SZ, WINVIRT_INTID_PCIE);
    hv_pcie_add_pio(b->pcie, WINVIRT_PCIE_PIO_PA, WINVIRT_PCIE_PIO_SZ);
    hv_pcie_add_high_mmio(b->pcie, WINVIRT_PCIE_HIGH_PA, WINVIRT_PCIE_HIGH_SZ);
    hv_pcie_set_gpex_swizzle(b->pcie, 1);
    hv_pcie_set_its(b->pcie, b->its, WINVIRT_GIC_TRANSLATER);

    static const uint8_t default_mac[6] = {0x02, 0x57, 0x49, 0x4e, 0x00, 0x01};
    b->net = hv_virtio_net_create(m, b->pcie, mac ? mac : default_mac);
    b->serial = hv_virtio_serial_create(m, b->pcie);
    if (!b->serial) {
        fprintf(stderr, "winvm: failed to create VirtIO serial\n");
        return -1;
    }
    b->gpu = hv_virtio_gpu_create(m, b->pcie, b->fb);
    if (!b->gpu) {
#ifdef HV_CROSS_JIT
        hv_desktop_log("GPU", "VirtIO GPU creation failed");
#endif
        fprintf(stderr, "winvm: failed to create VirtIO GPU\n");
        return -1;
    }
#ifdef HV_CROSS_JIT
    hv_desktop_log("VM", "board devices initialized; firmware can start");
#endif
    if (disk0) b->nvme0 = hv_nvme_create(m, b->pcie, disk0, "WIN11IOS01");
    if (disk0 && !b->nvme0) return -1;
    b->usb = hv_xhci_create(m, b->pcie);
    b->hda = hv_hda_create(m, b->pcie);
    if (disk1) b->nvme1 = hv_nvme_create(m, b->pcie, disk1, "WIN11INST");
    if (disk1 && !b->nvme1) return -1;
    (void)enable_sound;

    m->tick = tick;
    m->tick_opaque = b;
    return 0;
}

void hv_winvirt_reset_devices(HvWinVirt *b) {
    if (b->gpu) b->gpu->vio.pci.bar_write(&b->gpu->vio.pci, 4, 0x14, 0, 1);
    if (b->net) b->net->vio.pci.bar_write(&b->net->vio.pci, 4, 0x14, 0, 1);
    if (b->serial) b->serial->vio.pci.bar_write(&b->serial->vio.pci, 4, 0x14, 0, 1);
    if (b->snd) b->snd->vio.pci.bar_write(&b->snd->vio.pci, 4, 0x14, 0, 1);
    if (b->usb) {
        HvXhci *x = b->usb;
        x->pci.bar_write(&x->pci, 0, 0x40, 2, 4);
        pthread_mutex_lock(&x->mu);
        x->rhead = x->rtail = x->thead = x->ttail = 0;
        memset(x->state, 0, sizeof x->state);
        memset(x->tab_state, 0, sizeof x->tab_state);
        pthread_mutex_unlock(&x->mu);
    }
    HvNvme *drives[] = {b->nvme0, b->nvme1};
    for (size_t i = 0; i < sizeof drives / sizeof drives[0]; i++)
        if (drives[i]) {
            drives[i]->pci.bar_write(&drives[i]->pci, 0, 0x14, 0, 4);
            (void)hv_nvme_drain(drives[i]);
        }
    hv_pcie_reset(b->pcie);
    if (b->gic) {
        HvGic *g = b->gic;
        pthread_mutex_lock(&g->mu);
        g->ctlr = 0;
        memset(g->group, 0, sizeof g->group);
        memset(g->grpmod, 0, sizeof g->grpmod);
        memset(g->enabled, 0, sizeof g->enabled);
        memset(g->latch, 0, sizeof g->latch);
        memset(g->level, 0, sizeof g->level);
        memset(g->active, 0, sizeof g->active);
        memset(g->priority, 0, sizeof g->priority);
        memset(g->edge, 0, sizeof g->edge);
        memset(g->route, 0, sizeof g->route);
        memset(g->spi_on, 0, sizeof g->spi_on);
        memset(g->cpu, 0, sizeof g->cpu);
        for (int c = 0; c < HV_MAX_CPUS; c++) {
            g->cpu[c].waker = 6;
            for (int irq = 0; irq < 16; irq++) g->cpu[c].edge[irq] = 1;
            b->m->percpu[c].irq_line = 0;
            b->m->percpu[c].fiq_line = 0;
        }
        pthread_mutex_unlock(&g->mu);
    }
    hv_gicv3_its_reset(b->its);
    HvPflash *flashes[] = {b->flash0, b->flash1};
    for (size_t i = 0; i < sizeof flashes / sizeof flashes[0]; i++) {
        if (!flashes[i]) continue;
        flashes[i]->cmd = 0xff;
        flashes[i]->wcycle = 0;
        flashes[i]->status = 0x80;
    }
    if (b->fw_cfg) {
        b->fw_cfg->cur_sel = 0;
        b->fw_cfg->cur_off = 0;
        b->fw_cfg->dma_hi = 0;
    }
    b->ged_events = 0;
    hv_fb_display_reset(b->fb);
}

void hv_winvirt_reset_cpu(HvWinVirt *b) {
    /* Place fresh DTB at 0x40000000 for EDK2 ArmVirtQemu PrePi entry */
    if (b->ram && b->dtb && b->dtb_size <= b->ram_size) {
        memcpy(b->ram, b->dtb, b->dtb_size);
    }
    for (int i = 0; i < b->ncpus; i++) {
        HvCpu *c = &b->cpu[i];
        hv_cpu_reset_index(c, b->m, (uint32_t)i);
        c->mpidr = 0x80000000ULL | (uint32_t)i;
        c->pc = WINVIRT_FLASH0_PA;
        c->x[0] = WINVIRT_RAM_PA; /* DTB physical address convention */
        c->off = (i != 0);
        c->halted = 0;
    }
}

void hv_winvirt_power_button(HvWinVirt *b) {
    if (!b || !b->gic) return;
    __atomic_fetch_or(&b->ged_events, 0x2U, __ATOMIC_ACQ_REL);
    hv_gicv3_pend(b->gic, WINVIRT_INTID_GED);
}
