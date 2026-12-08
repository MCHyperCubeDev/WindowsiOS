/* Standalone mapping experiment; does not enable fastmem in the VM. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define GUEST_PAGE 4096u
#define ARENA_BYTES (64u << 20)

static sigjmp_buf fault_return;
static volatile sig_atomic_t expecting_fault;
static uintptr_t fault_first, fault_last;

static void fault_handler(int sig, siginfo_t *info, void *context) {
    (void)context;
    uintptr_t address = (uintptr_t)info->si_addr;
    if (!expecting_fault || address < fault_first || address >= fault_last) _exit(128 + sig);
    expecting_fault = 0;
    siglongjmp(fault_return, 1);
}

static void expect_fault(volatile uint8_t *address, int write) {
    fault_first = (uintptr_t)address;
    fault_last = fault_first + 1;
    if (!sigsetjmp(fault_return, 1)) {
        expecting_fault = 1;
        if (write) *address = 99;
        else (void)*address;
        abort();
    }
    assert(!expecting_fault);
}

static void map_at(uint8_t *arena, size_t slot, size_t page, int fd, size_t offset) {
    assert(slot <= ARENA_BYTES && page <= ARENA_BYTES - slot);
    assert(!(slot % page) && !(offset % page));
    assert(mmap(arena + slot, page, PROT_READ | PROT_WRITE,
                MAP_FIXED | MAP_SHARED, fd, (off_t)offset) == arena + slot);
}

static uint64_t now_ns(void) {
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}

/* Model only: a host page must not merge different guest mappings or guards. */
typedef struct Page {
    uint64_t pa;
    unsigned read, write, normal_ram, code, watched;
} Page;

static int coalesces(const Page *pages, size_t count, size_t host_page) {
    if (host_page < GUEST_PAGE || host_page % GUEST_PAGE ||
        count != host_page / GUEST_PAGE || pages[0].pa % host_page) return 0;
    for (size_t i = 0; i < count; i++) {
        const Page *p = &pages[i];
        if (p->pa != pages[0].pa + i * GUEST_PAGE || !p->normal_ram || !p->read ||
            p->write != pages[0].write || p->code || p->watched) return 0;
    }
    return 1;
}

static void granule_model(void) {
    Page pages[4];
    for (size_t i = 0; i < 4; i++)
        pages[i] = (Page){.pa = 0x400000 + i * GUEST_PAGE, .read = 1, .write = 1, .normal_ram = 1};
    assert(coalesces(pages, 1, 4096));
    assert(coalesces(pages, 4, 16384));
    pages[2].write = 0;
    assert(!coalesces(pages, 4, 16384));
    pages[2].write = 1;
    pages[2].pa += GUEST_PAGE;
    assert(!coalesces(pages, 4, 16384));
    pages[2].pa -= GUEST_PAGE;
    pages[2].normal_ram = 0;
    assert(!coalesces(pages, 4, 16384));
    pages[2].normal_ram = 1;
    pages[2].code = 1;
    assert(!coalesces(pages, 4, 16384));
    pages[2].code = 0;
    pages[2].watched = 1;
    assert(!coalesces(pages, 4, 16384));
    pages[2].watched = 0;
    for (size_t i = 0; i < 4; i++) pages[i].write = 0;
    assert(coalesces(pages, 4, 16384));
    assert(!coalesces(pages, 3, 16384));
    assert(!coalesces(pages, 4, 65536));
    puts("PASS: 4K/16K eligibility model rejects mixed permissions, discontinuity, MMIO, code and watch guards");
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    long system_page = sysconf(_SC_PAGESIZE);
    assert(system_page > 0 && ARENA_BYTES % (size_t)system_page == 0);
    size_t page = (size_t)system_page;
    printf("HOST page=%zu pointer_bits=%zu uid=%lu\n", page, sizeof(void *) * 8, (unsigned long)getuid());
    granule_model();

    stack_t stack = {.ss_size = 64u << 10};
    stack.ss_sp = mmap(NULL, stack.ss_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(stack.ss_sp != MAP_FAILED && !sigaltstack(&stack, NULL));
    struct sigaction action = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    struct sigaction old_segv, old_bus;
    assert(!sigaction(SIGSEGV, &action, &old_segv));
    assert(!sigaction(SIGBUS, &action, &old_bus));

    int fd = (int)syscall(SYS_memfd_create, "windowsios-fastmem-probe", 1u /* MFD_CLOEXEC */);
    if (fd < 0) { perror("memfd_create"); return 1; }
    assert(!ftruncate(fd, (off_t)(page * 2)));
    uint8_t *ram = mmap(NULL, page * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    uint8_t *views[2];
    assert(ram != MAP_FAILED);
    for (size_t i = 0; i < 2; i++) {
        views[i] = mmap(NULL, ARENA_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(views[i] != MAP_FAILED);
        map_at(views[i], page, page, fd, i * page);
    }
    volatile uint8_t *a = views[0] + page, *b = views[1] + page;
    ram[0] = 11;
    ram[page] = 22;
    assert(*a == 11 && *b == 22);
    *a = 33;
    assert(ram[0] == 33 && *b == 22);
    puts("PASS: shared backing without copying; separate views keep different mappings at the same slot");

    assert(!mprotect(views[0] + page, page, PROT_READ));
    expect_fault(a, 1);
    ram[0] = 44;
    assert(*a == 44);
    *b = 55;
    assert(ram[page] == 55);
    expect_fault(views[0], 0);
    expect_fault(views[0] + page * 2, 0);
    puts("PASS: alias write protection and unmapped guards; canonical backing remains writable");

    assert(mmap(views[0] + page, page, PROT_NONE,
                MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == views[0] + page);
    expect_fault(a, 0);
    expect_fault(a, 1);
    assert(*b == 55);
    map_at(views[0], page, page, fd, page);
    assert(*a == 55);
    *a = 66;
    assert(*b == 66 && ram[page] == 66 && ram[0] == 44);
    puts("PASS: revoke and remap one view without replacing another view");

    const size_t iterations = 2048;
    uint64_t start = now_ns();
    for (size_t i = 0; i < iterations; i++) map_at(views[0], page, page, fd, (i & 1) * page);
    uint64_t map_ns = now_ns() - start;
    start = now_ns();
    for (size_t i = 0; i < iterations; i++)
        assert(!mprotect(views[0] + page, page, i & 1 ? PROT_READ | PROT_WRITE : PROT_NONE));
    uint64_t protect_ns = now_ns() - start;
    printf("COST mapping_replace_ns=%.1f protection_change_ns=%.1f iterations=%zu\n",
           (double)map_ns / iterations, (double)protect_ns / iterations, iterations);
    puts("NOTE: primitive costs only; neither JIT throughput nor Android device performance");
    assert(!close(fd));
    assert(*a == 66 && *b == 66);
    puts("PASS: existing aliases survive fd close; new remapping requires retaining a backing fd");

    for (size_t i = 0; i < 2; i++) assert(!munmap(views[i], ARENA_BYTES));
    assert(!munmap(ram, page * 2));
    assert(!sigaction(SIGSEGV, &old_segv, NULL));
    assert(!sigaction(SIGBUS, &old_bus, NULL));
    stack_t disabled = {.ss_flags = SS_DISABLE};
    assert(!sigaltstack(&disabled, NULL));
    assert(!munmap(stack.ss_sp, stack.ss_size));
    puts("PASS: isolated fastmem mapping probe; no VM integration");
    return 0;
}
