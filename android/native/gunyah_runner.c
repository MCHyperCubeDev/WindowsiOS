/* Minimal root hardware-guest experiment, not a Windows VM runner.
 * Build as a standalone executable with host/gunyah{,_memory}.c and pthread.
 * Supply a raw boot payload and a real platform Gunyah RM/proxy-config DTB;
 * existing code.fd firmware is not asserted compatible. No DTB is synthesized.
 * stdin is a parent lease: send exactly 'G' and keep the pipe open throughout.
 * Allocation, GH_CREATE_VM, LEND and RUN all execute in this process/mm.
 */
#define _GNU_SOURCE
#include "gunyah.h"
#include "gunyah_memory.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#define RUN_BASE UINT64_C(0x80000000)
#define DTB_RESERVED ((size_t)2 << 20)
#define DEFAULT_DTB_OFFSET (UINT64_C(16) << 20)

typedef struct RunnerOptions {
    const char *image, *dtb;
    uint64_t memory, dtb_offset;
} RunnerOptions;

typedef struct RunnerFile {
    int fd;
    size_t size;
} RunnerFile;

static void event(const char *stage, int error, uint64_t value) {
    int saved = errno;
    printf("WIGUNYAH-RUN 1 stage=%s error=%d value=%" PRIu64 "\n",
           stage, error, value);
    fflush(stdout);
    errno = saved;
}
static int reject(int error) { errno = error; return -1; }
static int number(const char *text, int base, uint64_t *value) {
    if (!text || !*text || *text == '-' || *text == '+' || *text == ' ' ||
        *text == '\t' || *text == '\n') return reject(EINVAL);
    char *end;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, base);
    if (errno || *end) return reject(EINVAL);
    *value = parsed;
    return 0;
}
static int options(int argc, char **argv, RunnerOptions *out) {
    memset(out, 0, sizeof(*out));
    out->dtb_offset = DEFAULT_DTB_OFFSET;
    unsigned seen = 0;
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 == argc) return reject(EINVAL);
        unsigned flag;
        uint64_t n;
        if (!strcmp(argv[i], "--image")) {
            flag = 1; out->image = argv[i + 1];
        } else if (!strcmp(argv[i], "--dtb")) {
            flag = 2; out->dtb = argv[i + 1];
        } else if (!strcmp(argv[i], "--memory-mib")) {
            flag = 4;
            if (number(argv[i + 1], 10, &n) || n < 64 || n > 4096)
                return reject(EINVAL);
            out->memory = n << 20;
        } else if (!strcmp(argv[i], "--base")) {
            flag = 8;
            if (number(argv[i + 1], 0, &n) || n != RUN_BASE) return reject(EINVAL);
        } else if (!strcmp(argv[i], "--dtb-offset")) {
            flag = 16;
            if (number(argv[i + 1], 0, &out->dtb_offset)) return -1;
        } else return reject(EINVAL);
        if (seen & flag) return reject(EINVAL);
        seen |= flag;
    }
    if ((seen & 7) != 7 || out->image[0] != '/' || out->dtb[0] != '/' ||
        out->memory > SIZE_MAX) return reject(EINVAL);
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || DTB_RESERVED % (size_t)page ||
        out->memory % (size_t)page || out->dtb_offset % (size_t)page ||
        out->dtb_offset > out->memory ||
        DTB_RESERVED > out->memory - out->dtb_offset) return reject(EINVAL);
    return 0;
}

static int lease_alive(int timeout) {
    struct pollfd p = { .fd = STDIN_FILENO, .events = POLLIN };
    int rc = poll(&p, 1, timeout);
    if (rc < 0) return -1;
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) return reject(ECANCELED);
    return rc;
}
static int lease_start(void) {
    if (lease_alive(1000) != 1) return reject(ECANCELED);
    unsigned char token;
    if (read(STDIN_FILENO, &token, 1) != 1 || token != 'G')
        return reject(ECANCELED);
    /* In particular reject a buffered G followed by a closed pipe (late su). */
    if (lease_alive(0) < 0) return -1;
    return 0;
}
static void *lease_watch(void *unused) {
    (void)unused;
    for (;;) {
        int rc = lease_alive(100);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) break;
        if (rc > 0) {
            unsigned char unexpected;
            ssize_t n = read(STDIN_FILENO, &unexpected, 1);
            if (n < 0 && errno == EINTR) continue;
            /* EOF or extra protocol input revokes the lease. */
            break;
        }
    }
    kill(getpid(), SIGKILL);
    _exit(125);
}
static int kernel_profile(void) {
    struct utsname name;
    if (uname(&name)) return -1;
    unsigned major, minor;
    char separator;
    if (sscanf(name.release, "%u.%u%c", &major, &minor, &separator) != 3 ||
        major != 6 || minor != 1 || separator != '.') return reject(ENOTSUP);
    /* A version gate, not verification of a vendor's ioctl ABI compatibility. */
    event("abi-profile-android14-6.1", 0, 1);
    return 0;
}
static int file_open(const char *path, size_t limit, RunnerFile *file) {
    file->fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (file->fd < 0) return -1;
    struct stat st;
    if (fstat(file->fd, &st)) return -1;
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > limit) return reject(EINVAL);
    file->size = (size_t)st.st_size;
    return 0;
}
static int read_exact(int fd, void *address, size_t length) {
    size_t expected = length;
    unsigned char *p = address;
    while (length) {
        ssize_t n = read(fd, p, length > (size_t)SSIZE_MAX ? (size_t)SSIZE_MAX : length);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (!n) return reject(EIO);
        p += n; length -= (size_t)n;
    }
    /* Reject truncation/growth relative to the size checked before loading. */
    unsigned char extra;
    ssize_t n;
    do { n = read(fd, &extra, 1); } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    if (n) return reject(EINVAL);
    struct stat st;
    if (fstat(fd, &st)) return -1;
    if (st.st_size < 0 || (uint64_t)st.st_size != expected) return reject(EINVAL);
    return 0;
}
static uint32_t be32(const unsigned char *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
           (uint32_t)p[2] << 8 | p[3];
}
static int range(uint32_t off, uint32_t len, size_t total) {
    return off >= 40 && off <= total && len <= total - off;
}
static int intersects(size_t a, size_t alen, size_t b, size_t blen) {
    return a < b + blen && b < a + alen;
}
/* Check the FDT v17 header, bounded sections and reservation terminator. This
 * validates container bounds, not RM semantics or platform boot compatibility.
 * One whole host page remains in the 2MiB window for RM overlays. */
static int dtb_validate(const unsigned char *p, size_t size, size_t page) {
    if (size < 40 || size > DTB_RESERVED - page || be32(p) != UINT32_C(0xd00dfeed) ||
        be32(p + 4) != size || be32(p + 20) != 17 || be32(p + 24) > 17)
        return reject(EINVAL);
    uint32_t structure = be32(p + 8), strings = be32(p + 12), reserve = be32(p + 16);
    uint32_t strings_size = be32(p + 32), structure_size = be32(p + 36);
    if ((structure & 3) || (reserve & 7) || !structure_size || (structure_size & 3) ||
        !range(structure, structure_size, size) || !range(strings, strings_size, size) ||
        !range(reserve, 16, size) ||
        intersects(structure, structure_size, strings, strings_size)) return reject(EINVAL);
    size_t end = reserve;
    for (;;) {
        if (end > size || size - end < 16) return reject(EINVAL);
        int zero = 1;
        for (size_t i = 0; i < 16; ++i) if (p[end + i]) zero = 0;
        end += 16;
        if (zero) break;
    }
    if (intersects(reserve, end - reserve, structure, structure_size) ||
        intersects(reserve, end - reserve, strings, strings_size)) return reject(EINVAL);
    return 0;
}
static int console_write(void *opaque, uint64_t address, const uint8_t *data, uint32_t length) {
    (void)opaque;
    if (address != UINT64_C(0x10000000) ||
        (length != 1 && length != 2 && length != 4 && length != 8)) return reject(ENOSYS);
    uint64_t value = 0;
    for (uint32_t i = 0; i < length; ++i) value |= (uint64_t)data[i] << (8 * i);
    /* Numeric guest diagnostic event only; no raw guest strings/terminal codes. */
    event("console-write-bytes", 0, length);
    event("console-write", 0, value);
    return 0;
}

int main(int argc, char **argv) {
    /* Bound the entire experiment, including lease, file IO and kernel calls.
     * Default SIGALRM terminates the process. No attempt at guest resume/reclaim.
     * Kernel uninterruptible waits may defer signal delivery. */
    struct sigaction action = {0};
    action.sa_handler = SIG_DFL;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL)) return 1;
    sigset_t alarms;
    sigemptyset(&alarms); sigaddset(&alarms, SIGALRM);
    if (pthread_sigmask(SIG_UNBLOCK, &alarms, NULL)) return 1;
    alarm(30);
    setvbuf(stdout, NULL, _IONBF, 0);
    event("begin", 0, 1);
    const char *stage = "arguments";
    RunnerOptions opt;
    RunnerFile image = {.fd = -1}, dtb = {.fd = -1};
    unsigned char *dtb_data = NULL;
    HvGunyahMemory memory = {.fd = -1};
    HvGunyah vm = {.vm_fd = -1};
    int lent = 0, result = 1, error = 0;
    if (options(argc, argv, &opt)) goto failed;
    stage = "root";
    if (geteuid()) { errno = EACCES; goto failed; }
    stage = "lease";
    if (lease_start()) goto failed;
    pthread_t watchdog;
    error = pthread_create(&watchdog, NULL, lease_watch, NULL);
    if (error) { errno = error; goto failed; }
    pthread_detach(watchdog); /* Returning main exits the entire process. */
    stage = "kernel";
    if (kernel_profile()) goto failed;
    stage = "image";
    if (file_open(opt.image, (size_t)opt.memory, &image)) goto failed;
    if (image.size > opt.dtb_offset) { errno = EINVAL; goto failed; }
    stage = "dtb";
    if (file_open(opt.dtb, DTB_RESERVED, &dtb)) goto failed;
    dtb_data = malloc(dtb.size);
    if (!dtb_data || read_exact(dtb.fd, dtb_data, dtb.size) ||
        dtb_validate(dtb_data, dtb.size, (size_t)sysconf(_SC_PAGESIZE))) goto failed;
    /* Validate all inputs and overlap before touching /dev/gunyah. */
    stage = "memory";
    if (hv_gunyah_memory_open(&memory, (size_t)opt.memory, 1, NULL, NULL)) goto failed;
    stage = "load";
    if (read_exact(image.fd, memory.address, image.size)) goto failed;
    memcpy((unsigned char *)memory.address + opt.dtb_offset, dtb_data, dtb.size);
    free(dtb_data); dtb_data = NULL;
    close(image.fd); image.fd = -1;
    close(dtb.fd); dtb.fd = -1;
    event("loaded", 0, image.size);
    stage = "open";
    int device = open("/dev/gunyah", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (device < 0) goto failed;
    stage = "create";
    if (hv_gunyah_create_from_device(&vm, device)) goto failed;
    event("create", 0, 1);
    stage = "lend";
    /* Primary parcel label 0 must agree with the supplied RM config. */
    if (hv_gunyah_lend_memory(&vm, 0, GH_MEM_ALLOW_READ | GH_MEM_ALLOW_WRITE |
                              GH_MEM_ALLOW_EXEC, RUN_BASE, opt.memory, memory.address)) goto failed;
    lent = 1;
    /* From this point RAM is never accessed/unmapped/reused by userspace.
     * Process teardown owns its mapping/fd; VM close alone does not prove reclaim. */
    event("lend", 0, opt.memory);
    stage = "set-dtb";
    if (hv_gunyah_set_dtb(&vm, RUN_BASE + opt.dtb_offset, DTB_RESERVED)) goto failed;
    event("set-dtb", 0, DTB_RESERVED);
    stage = "vcpu0";
    size_t cpu;
    if (hv_gunyah_add_vcpu(&vm, 0, &cpu)) goto failed;
    event("vcpu0", 0, 1);
    stage = "start";
    if (hv_gunyah_start(&vm)) goto failed;
    event("start", 0, 1);
    HvGunyahMmio mmio = {.write = console_write}; /* Reads fail ENOSYS. */
    for (;;) {
        HvGunyahStatus status;
        stage = "run";
        event("run", 0, 1);
        int rc = hv_gunyah_run(&vm, cpu, &mmio, &status);
        if (rc < 0) goto failed;
        if (rc == HV_GUNYAH_MMIO_HANDLED) continue; /* Commit on next RUN. */
        event("status", 0, (uint64_t)status.status);
        if (status.status != GH_VM_STATUS_EXITED) { errno = EIO; goto failed; }
        result = 0;
        goto cleanup;
    }
failed:
    error = errno;
    event(stage, error, 0);
cleanup:
    if (image.fd >= 0) close(image.fd);
    if (dtb.fd >= 0) close(dtb.fd);
    free(dtb_data);
    hv_gunyah_destroy(&vm);
    if (!lent) hv_gunyah_memory_close(&memory);
    event("exit", error, (uint64_t)result);
    errno = error;
    return result; /* main return terminates watchdog and releases process fds. */
}
