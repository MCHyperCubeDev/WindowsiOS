#include "nvme.h"
#include "platform.h"
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <sched.h>
#include <stdatomic.h>
#include <unistd.h>

static int test_read(HvDisk *, uint64_t, void *, uint64_t);
static int test_write(HvDisk *, uint64_t, const void *, uint64_t);
static int test_flush(HvDisk *);
#define hv_disk_read test_read
#define hv_disk_write test_write
#define hv_disk_flush test_flush
#include "../devices/nvme.c"
#undef hv_disk_read
#undef hv_disk_write
#undef hv_disk_flush

static pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static int block_op = -1, fail_op = -1, entered, released;
static unsigned events[512], event_count;
static _Alignas(16384) uint8_t ram[1 << 20];
#define BASE 0x40000000ull

static int disk_event(int op) {
    pthread_mutex_lock(&gate_mu);
    assert(event_count < sizeof events / sizeof *events);
    events[event_count++] = op;
    if (block_op == op) {
        block_op = -1;
        entered = 1;
        pthread_cond_broadcast(&gate_cv);
        while (!released) pthread_cond_wait(&gate_cv, &gate_mu);
        entered = released = 0;
    }
    int fail = fail_op == op;
    if (fail) fail_op = -1;
    pthread_mutex_unlock(&gate_mu);
    return fail;
}
static int test_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    return disk_event(2) ? -1 : hv_disk_read(d, off, buf, len);
}
static int test_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len) {
    return disk_event(1) ? -1 : hv_disk_write(d, off, buf, len);
}
static int test_flush(HvDisk *d) {
    return disk_event(0) ? -1 : hv_disk_flush(d);
}
static void block_next(int op) {
    pthread_mutex_lock(&gate_mu);
    block_op = op;
    pthread_mutex_unlock(&gate_mu);
}
static void await_disk(void) {
    pthread_mutex_lock(&gate_mu);
    while (!entered) pthread_cond_wait(&gate_cv, &gate_mu);
    pthread_mutex_unlock(&gate_mu);
}
static void release_disk(void) {
    pthread_mutex_lock(&gate_mu);
    released = 1;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate_mu);
}
static void reg_write(HvNvme *nv, uint64_t off, uint32_t value) {
    hv_dev_lock(nv->m);
    nv->pci.bar_write(&nv->pci, 0, off, value, 4);
    hv_dev_unlock(nv->m);
}
static void configure(HvNvme *nv, unsigned cq_size) {
    reg_write(nv, 0x14, 0);
    nv->sq[1] = (HvNvmeSq){.pa=BASE+0x1000, .size=64, .cqid=1, .valid=1};
    nv->cq[1] = (HvNvmeCq){.pa=BASE+0x3000, .size=cq_size, .phase=1, .valid=1};
    nv->cc = nv->csts = 1;
    memset(ram + 0x3000, 0xcc, 1024);
}
static void submit(HvNvme *nv, unsigned op, uint16_t cid, uint32_t lba, uint32_t data, uint32_t flags) {
    NvmeCmd cmd = {.opc=op, .cid=cid, .nsid=1, .prp1=BASE+data, .cdw10=lba, .cdw12=flags};
    uint16_t tail = nv->sq[1].tail;
    memcpy(ram + 0x1000 + tail * 64, &cmd, sizeof cmd);
    reg_write(nv, 0x1008, (tail + 1) % nv->sq[1].size);
}
static NvmeCqe completion(unsigned index) {
    NvmeCqe cqe;
    memcpy(&cqe, ram + 0x3000 + index * sizeof cqe, sizeof cqe);
    return cqe;
}
static void ack(HvNvme *nv) { reg_write(nv, 0x100c, nv->cq[1].tail); }
static _Atomic int stop_entered;
static void *stop_controller(void *opaque) {
    atomic_store(&stop_entered, 1);
    hv_nvme_stop(opaque);
    return NULL;
}

int main(void) {
    alarm(30);
    static HvMachine m;
    assert(!hv_machine_init(&m, 4u << 20));
    assert(!hv_machine_add_ram(&m, BASE, sizeof ram, ram, 0));
    HvPcie bus = {.m=&m};
    char path[1024];
    snprintf(path, sizeof path, "%s/nvme-async-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : ".");
    int fd = mkstemp(path);
    assert(fd >= 0 && !ftruncate(fd, 1 << 20));
    unlink(path);
    HvDisk disk = {.fd=fd, .size=1 << 20};
    HvNvme *nv = hv_nvme_create(&m, &bus, &disk, "ASYNC-TEST");
    assert(nv);
    configure(nv, 64);

    memset(ram + 0x8000, 0x5a, 512);
    block_next(1);
    submit(nv, 1, 10, 0, 0x8000, 0);
    await_disk();
    assert(!pthread_mutex_trylock(&m.dev_mu));
    pthread_mutex_unlock(&m.dev_mu);
    assert(!pthread_mutex_trylock(&nv->mu));
    pthread_mutex_unlock(&nv->mu);
    assert(__atomic_load_n(&nv->io_started_at, __ATOMIC_ACQUIRE) && !nv->cq[1].used);
    memset(ram + 0x8000, 0xa5, 512);
    submit(nv, 0, 11, 0, 0, 0);
    submit(nv, 2, 12, 0, 0x9000, 0);
    release_disk();
    assert(!hv_nvme_drain(nv));
    assert(event_count == 3 && events[0] == 1 && events[1] == 0 && events[2] == 2);
    for (unsigned i = 0; i < 512; i++) assert(ram[0x9000+i] == 0x5a);
    for (unsigned i = 0; i < 3; i++) {
        NvmeCqe c = completion(i);
        assert(c.cid == 10+i && !(c.status >> 1) && c.sq_head == i+1);
    }
    ack(nv);
    puts("PASS: blocked disk holds neither device lock; write capture, Flush and read order");

    unsigned before = event_count;
    submit(nv, 1, 20, 1, 0x8000, 1u << 30);
    assert(!hv_nvme_drain(nv));
    assert(events[before] == 1 && events[before+1] == 0);
    ack(nv);
    fail_op = 2;
    memset(ram + 0x9000, 0x77, 512);
    submit(nv, 2, 21, 0, 0x9000, 0);
    assert(!hv_nvme_drain(nv) && completion(4).status >> 1 == 4 && ram[0x9000] == 0x77);
    ack(nv);
    fail_op = 0;
    submit(nv, 0, 22, 0, 0, 0);
    assert(!hv_nvme_drain(nv) && completion(5).status >> 1 == 4);
    ack(nv);
    disk.readonly = 1;
    submit(nv, 1, 23, 0, 0x8000, 0);
    assert(!hv_nvme_drain(nv) && completion(6).status >> 1 == 4);
    disk.readonly = 0;
    ack(nv);
    submit(nv, 8, 24, 0, 0, 1u << 30);
    submit(nv, 2, 25, 0, 0x9000, 0);
    assert(!hv_nvme_drain(nv));
    for (unsigned i = 0; i < 512; i++) assert(!ram[0x9000+i]);
    ack(nv);
    puts("PASS: FUA, read/flush/write errors, readonly disk and Write Zeroes");

    configure(nv, 64);
    block_next(2);
    submit(nv, 2, 100, 0, 0xa000, 0);
    await_disk();
    for (unsigned i = 1; i < 40; i++) submit(nv, 2, 100+i, 0, 0xa000+i*512, 0);
    assert(nv->async->tail - nv->async->head == NVME_IO_JOBS &&
           nv->sq[1].head != nv->sq[1].tail);
    release_disk();
    assert(!hv_nvme_drain(nv) && nv->cq[1].used == 40);
    for (unsigned i = 0; i < 40; i++) assert(completion(i).cid == 100+i);
    ack(nv);
    uint8_t *buffers[NVME_IO_JOBS];
    for (unsigned i = 0; i < NVME_IO_JOBS; i++) buffers[i] = nv->async->jobs[i].buffer;
    for (unsigned i = 0; i < NVME_IO_JOBS; i++) submit(nv, 2, 150+i, 0, 0xa000+i*512, 0);
    assert(!hv_nvme_drain(nv));
    for (unsigned i = 0; i < NVME_IO_JOBS; i++) assert(buffers[i] == nv->async->jobs[i].buffer);
    ack(nv);
    puts("PASS: bounded host queue applies backpressure without dropping guest requests");
    puts("PASS: completed request buffers are reused instead of allocated for every I/O");

    configure(nv, 2);
    for (unsigned i = 0; i < 3; i++) submit(nv, 2, 200+i, 0, 0xa000+i*512, 0);
    assert(hv_nvme_drain(nv) == -1 && errno == EBUSY && nv->cq[1].used == 2);
    assert(completion(0).cid == 200 && completion(1).cid == 201);
    ack(nv);
    assert(!hv_nvme_drain(nv) && nv->cq[1].used == 1 && completion(0).cid == 202);
    ack(nv);
    puts("PASS: full completion queue retains results until the guest acknowledges space");

    configure(nv, 64);
    block_next(2);
    memset(ram + 0x9000, 0x77, 512);
    submit(nv, 2, 300, 0, 0x9000, 0);
    await_disk();
    configure(nv, 64);
    release_disk();
    assert(!hv_nvme_drain(nv) && !nv->cq[1].used && ram[0x9000] == 0x77);
    block_next(2);
    submit(nv, 2, 301, 0, 0x9000, 0);
    await_disk();
    NvmeCmd del = {.opc=0, .cdw10=1};
    process_admin_cmd(nv, &nv->sq[0], &del);
    NvmeCmd create = {.opc=1, .prp1=BASE+0x1000, .cdw10=1|(63u<<16), .cdw11=1u<<16};
    process_admin_cmd(nv, &nv->sq[0], &create);
    release_disk();
    assert(!hv_nvme_drain(nv) && !nv->cq[1].used && ram[0x9000] == 0x77);
    puts("PASS: controller reset and queue recreation reject stale read DMA and completions");

    configure(nv, 64);
    uint8_t pattern[8704], result[8704];
    for (unsigned i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(i * 17 + 3);
    assert(!hv_disk_write(&disk, 0, pattern, sizeof pattern));
    uint64_t pages[] = {BASE+0x1a000, BASE+0x1b000, BASE+0x1c000};
    memcpy(ram+0x18000, pages, sizeof pages);
    NvmeCmd large = {.opc=2, .cid=350, .nsid=1, .prp1=BASE+0xbff0,
        .prp2=BASE+0x18000, .cdw12=16};
    memcpy(ram+0x1000, &large, sizeof large);
    reg_write(nv, 0x1008, 1);
    assert(!hv_nvme_drain(nv));
    assert(!nvme_dma_prp(nv, large.prp1, large.prp2, result, sizeof result, 0));
    assert(!memcmp(pattern, result, sizeof result));
    ack(nv);
    nv->sq[2] = (HvNvmeSq){.pa=BASE+0x5000, .size=64, .cqid=1, .valid=1};
    block_next(2);
    submit(nv, 2, 351, 0, 0x9000, 0);
    await_disk();
    NvmeCmd other = {.opc=2, .cid=352, .nsid=1, .prp1=BASE+0x9400};
    memcpy(ram+0x5000, &other, sizeof other);
    reg_write(nv, 0x1010, 1);
    release_disk();
    assert(!hv_nvme_drain(nv) && completion(1).cid == 351 && completion(2).cid == 352 &&
        completion(2).sq_id == 2 && !memcmp(ram+0x9000, ram+0x9400, 512));
    ack(nv);
    puts("PASS: unaligned PRP lists and two submission queues sharing one completion queue");

    configure(nv, 64);
    block_next(1);
    submit(nv, 1, 400, 0, 0x8000, 0);
    await_disk();
    reg_write(nv, 0x14, 1 | (1u << 14));
    assert((nv->csts & (3u << 2)) == 1u << 2);
    release_disk();
    assert(!hv_nvme_drain(nv) && (nv->csts & (3u << 2)) == 2u << 2);
    assert(events[event_count-1] == 0 && nv->io_flush_ops && nv->io_max_ticks);
    assert(nv->io_queue_ticks && nv->io_completion_ticks && nv->io_completion_max_ticks);
    puts("PASS: shutdown returns immediately and acknowledges only after the final Flush");

    configure(nv, 64);
    fail_op = 0;
    reg_write(nv, 0x14, 1 | (1u << 14));
    assert(!hv_nvme_drain(nv) && (nv->csts & 2) &&
        (nv->csts & (3u << 2)) != 2u << 2);
    puts("PASS: shutdown Flush errors set CFS instead of claiming durable shutdown");

    configure(nv, 64);
    static HvCpu origin_cpus[2];
    hv_cpu_reset_index(&origin_cpus[0], &m, 0);
    hv_cpu_reset_index(&origin_cpus[1], &m, 1);
    m.ncpus = 2;
    hv_self = &origin_cpus[1];
    submit(nv, 2, 450, 0, 0x9000, 0);
    hv_self = NULL;
    uint64_t completion_deadline = hv_host_counter() + 3 * 24000000;
    int notified = 0;
    do {
        pthread_mutex_lock(&origin_cpus[1].pc_state->wake_mu);
        notified = origin_cpus[1].pc_state->wake_pending;
        pthread_mutex_unlock(&origin_cpus[1].pc_state->wake_mu);
        if (!notified) sched_yield();
    } while (!notified && hv_host_counter() < completion_deadline);
    assert(notified && hv_nvme_has_completions(nv));
    hv_dev_lock(&m);
    hv_self = &origin_cpus[1];
    hv_nvme_poll(nv);
    hv_self = NULL;
    hv_dev_unlock(&m);
    assert(completion(0).cid == 450 && !hv_nvme_has_completions(nv));
    ack(nv);
    puts("PASS: completion wakes the submitting secondary vCPU and can publish without CPU0");

    configure(nv, 64);
    block_next(1);
    submit(nv, 1, 500, 0, 0x8000, 0);
    await_disk();
    pthread_t closer;
    assert(!pthread_create(&closer, NULL, stop_controller, nv));
    while (!atomic_load(&stop_entered)) sched_yield();
    release_disk();
    pthread_join(closer, NULL);
    assert(!nv->async);
    hv_disk_close(&disk);
    pthread_mutex_destroy(&nv->mu);
    free(nv);
    hv_machine_free(&m);
    alarm(0);
    puts("PASS: shutdown joins the I/O worker before releasing disk/controller state");
    return 0;
}
