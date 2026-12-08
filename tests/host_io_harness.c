/* Protocol-only host runner: guest RAM/interrupts are stubbed; device code is real. */
#include "winvirt.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HvRam regions[16];
static unsigned region_count;
int hv_machine_add_ram(HvMachine *m, uint64_t pa, uint64_t size, void *host, int readonly) {
    (void)m;
    if (region_count == 16) return -1;
    regions[region_count++] = (HvRam){.pa=pa, .size=size, .host=host, .readonly=readonly};
    return 0;
}
void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t length) {
    (void)m;
    for (unsigned i = 0; i < region_count; i++) {
        HvRam *r = &regions[i];
        if (pa >= r->pa && length <= r->size && pa - r->pa <= r->size - length)
            return r->host + pa - r->pa;
    }
    HvWindow *window = hv_window_of(m, pa);
    if (window && length <= window->size && pa - window->pa <= window->size - length)
        return (uint8_t *)window->host + pa - window->pa;
    return NULL;
}
int hv_phys_read(HvMachine *m, uint64_t pa, void *buffer, unsigned length) {
    void *source = hv_phys_ptr(m, pa, length);
    if (!source) { memset(buffer, 0, length); return -1; }
    memcpy(buffer, source, length);
    return 0;
}
int hv_phys_write(HvMachine *m, uint64_t pa, const void *buffer, unsigned length) {
    void *target = hv_phys_ptr(m, pa, length);
    if (!target) return -1;
    memcpy(target, buffer, length);
    return 0;
}
int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
    uint64_t (*read)(void *, uint64_t, unsigned),
    void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name) {
    (void)m; (void)pa; (void)size; (void)opaque; (void)read; (void)write; (void)name;
    return 0;
}
void hv_machine_wake(HvMachine *m) { (void)m; }
void hv_dev_lock(HvMachine *m) { pthread_mutex_lock(&m->dev_mu); }
void hv_dev_unlock(HvMachine *m) { pthread_mutex_unlock(&m->dev_mu); }
__thread HvCpu *hv_self;
uint64_t hv_cpu_post(HvCpu *target, uint32_t flags) {
    (void)target; (void)flags;
    abort();
}
void hv_cpu_sync(HvCpu *self, HvCpu *target, uint64_t sequence) {
    (void)self; (void)target; (void)sequence;
    abort();
}
void hv_cpu_sync_all(HvCpu *self, const uint64_t *sequences) {
    (void)self; (void)sequences;
    abort();
}
void hv_tlb_flush(HvCpu *cpu) { (void)cpu; abort(); }
void hv_machine_kick_all(HvMachine *m) { (void)m; }
void hv_gicv3_its_msi(HvGicIts *its, uint32_t device, uint32_t event) { (void)its; (void)device; (void)event; }
void hv_gicv3_set_irq(HvGic *gic, int id, int level) { (void)gic; (void)id; (void)level; }
void hv_gicv3_pend(HvGic *gic, int id) { (void)gic; (void)id; }
void hv_winvirt_reset_devices(HvWinVirt *board) {
    if (board->gpu) board->gpu->vio.pci.bar_write(&board->gpu->vio.pci, 4, 0x14, 0, 1);
    hv_pcie_reset(board->pcie);
    hv_fb_display_reset(board->fb);
}

int test_virtio_gpu(HvMachine *machine);
int test_input_audio(HvMachine *machine);
int test_display_snapshot(void);
int test_android_memory(void);
int test_guest_suspend(void);
int test_mapped_windows(HvMachine *machine);
int test_virtio_serial(HvMachine *machine);

int main(void) {
    static HvMachine machine;
    pthread_mutex_init(&machine.dev_mu, NULL);
    static unsigned char ram[16384];
    assert(!hv_machine_add_ram(&machine, 0x10000, sizeof ram, ram, 0));
#ifdef HV_TEST_VIRTIO_SERIAL
    int failed = test_virtio_serial(&machine);
#else
    int failed = test_mapped_windows(&machine) + test_virtio_gpu(&machine) + test_input_audio(&machine) + test_display_snapshot() +
        test_android_memory() + test_guest_suspend();
#endif
    hv_machine_free_windows(&machine);
    printf("Host I/O protocols: %d failure(s)\n", failed);
    return failed != 0;
}
