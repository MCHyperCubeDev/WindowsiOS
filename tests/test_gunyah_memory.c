#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../host/gunyah_memory.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fd_count(void) {
    DIR *directory = opendir("/proc/self/fd");
    assert(directory);
    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)))
        if (entry->d_name[0] != '.') ++count;
    assert(closedir(directory) == 0);
    return count;
}

static void is_empty(const HvGunyahMemory *memory) {
    assert(memory->fd == -1);
    assert(memory->address == NULL);
    assert(memory->size == 0);
    assert(memory->locked == 0);
    assert(memory->hugepage_hint_errno == 0);
    assert(memory->collapse_errno == 0);
}

typedef struct Progress {
    size_t previous;
    size_t max_chunk;
    size_t cancel_at;
    unsigned calls;
} Progress;

static int progress(void *opaque, size_t completed, size_t total) {
    Progress *state = opaque;
    assert(completed <= total && completed >= state->previous);
    size_t delta = completed - state->previous;
    if (delta > state->max_chunk) state->max_chunk = delta;
    state->previous = completed;
    ++state->calls;
    return completed >= state->cancel_at;
}

static void allocation_test(size_t size) {
    int before = fd_count();
    HvGunyahMemory memory;
    Progress state = { .cancel_at = SIZE_MAX };
    assert(hv_gunyah_memory_open(&memory, size, 0, progress, &state) == 0);
    assert(memory.fd >= 0 && memory.address && memory.size == size);
    assert(((uintptr_t)memory.address % HV_GUNYAH_MEMORY_ALIGNMENT) == 0);
    assert((fcntl(memory.fd, F_GETFD) & FD_CLOEXEC) != 0);
    assert(!memory.locked);
    assert(state.calls >= 2 && state.previous == size);
    assert(state.max_chunk <= HV_GUNYAH_MEMORY_ALIGNMENT);
    struct stat info;
    assert(fstat(memory.fd, &info) == 0 && (uintmax_t)info.st_size == size);
    unsigned char *bytes = memory.address;
    for (size_t i = 0; i < size; ++i) assert(bytes[i] == 0);
    unsigned char *alias = mmap(NULL, size, PROT_READ | PROT_WRITE,
                               MAP_SHARED, memory.fd, 0);
    assert(alias != MAP_FAILED);
    bytes[0] = 0x12;
    bytes[size - 1] = 0x34;
    assert(alias[0] == 0x12 && alias[size - 1] == 0x34);
    alias[size / 2] = 0x56;
    assert(bytes[size / 2] == 0x56);
    assert(munmap(alias, size) == 0);
    printf("allocation %zu bytes: HUGEPAGE errno=%d COLLAPSE errno=%d\n",
           size, memory.hugepage_hint_errno, memory.collapse_errno);
    errno = EDOM;
    hv_gunyah_memory_close(&memory);
    assert(errno == EDOM);
    is_empty(&memory);
    hv_gunyah_memory_close(&memory);
    assert(fd_count() == before);
}

static void failure_tests(size_t page) {
    int before = fd_count();
    HvGunyahMemory memory;
    assert(hv_gunyah_memory_open(NULL, page, 0, NULL, NULL) == -1 && errno == EINVAL);
    const size_t invalid[] = { 0, page - 1, SIZE_MAX - (page - 1) };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(hv_gunyah_memory_open(&memory, invalid[i], 0, NULL, NULL) == -1);
        assert(errno == EINVAL || errno == EOVERFLOW);
        is_empty(&memory);
        hv_gunyah_memory_close(&memory);
    }
    for (unsigned i = 0; i < 12; ++i) {
        Progress state = { .cancel_at = (i & 1u) ? HV_GUNYAH_MEMORY_ALIGNMENT : 0 };
        assert(hv_gunyah_memory_open(&memory, 2 * HV_GUNYAH_MEMORY_ALIGNMENT,
                                    0, progress, &state) == -1);
        assert(errno == ECANCELED);
        is_empty(&memory);
        assert(fd_count() == before);
    }
    assert(fd_count() == before);
}

static void lock_failure_test(size_t page) {
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct rlimit limit = { 0, 0 };
        if (setrlimit(RLIMIT_MEMLOCK, &limit)) _exit(77);
        int before = fd_count();
        HvGunyahMemory memory;
        if (hv_gunyah_memory_open(&memory, page, 1, NULL, NULL) == 0) {
            /* A process retaining CAP_IPC_LOCK may bypass RLIMIT_MEMLOCK. */
            assert(memory.locked);
            hv_gunyah_memory_close(&memory);
            assert(fd_count() == before);
            _exit(77);
        }
        assert(errno == EPERM || errno == ENOMEM || errno == EAGAIN);
        is_empty(&memory);
        assert(fd_count() == before);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status));
    assert(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 77);
    puts(WEXITSTATUS(status) == 77 ? "mlock rlimit test: SKIP (limits/capability)" :
                                   "mlock rlimit failure cleanup: PASS");
}

int main(void) {
    long page_value = sysconf(_SC_PAGESIZE);
    assert(page_value > 0);
    size_t page = (size_t)page_value;
    allocation_test(page);
    allocation_test(HV_GUNYAH_MEMORY_ALIGNMENT + page);
    failure_tests(page);
    lock_failure_test(page);
    puts("Gunyah memory tests: PASS");
    return 0;
}
