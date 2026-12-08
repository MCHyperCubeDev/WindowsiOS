/* One-shot root helper. No persistent service, cgroup writes or process-wide affinity.
 * stdin must be a live pipe: the caller writes G and holds its writer open until
 * DONE/error. A closed lease rejects delayed root authorization. Failures can
 * leave earlier THREAD operations applied; this is deliberately not a transaction.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define MAX_THREADS 64
#define CPU_TEXT_SIZE (CPU_SETSIZE * 12 + 1)

typedef struct { pid_t tid; uint64_t start; } Thread;
typedef struct {
    pid_t pid;
    uid_t uid;
    uint64_t start;
    cpu_set_t cpus;
    Thread threads[MAX_THREADS];
    unsigned count;
} Request;

static int failure(const char *stage, int error, pid_t tid) {
    printf("WIAFFINITY 1 ERROR stage=%s errno=%d tid=%d\n", stage,
           error ? error : EINVAL, (int)tid);
    fflush(stdout);
    return 1;
}

static void timeout_handler(int signal_number) {
    (void)signal_number;
    static const char text[] = "WIAFFINITY 1 ERROR stage=timeout errno=110 tid=0\n";
    /* A caller that stops draining stdout must not defeat the 15-second cap.
     * fcntl/write/_exit are async-signal-safe; make this last write nonblocking. */
    int flags = fcntl(STDOUT_FILENO, F_GETFL);
    if (flags >= 0 && fcntl(STDOUT_FILENO, F_SETFL, flags | O_NONBLOCK) >= 0) {
        ssize_t written = write(STDOUT_FILENO, text, sizeof(text) - 1);
        (void)written;
    }
    _exit(1);
}

/* Bounded, decimal-only, checked accumulation (also used for procfs values). */
static int number(const char *text, size_t length, uint64_t maximum, uint64_t *out) {
    uint64_t value = 0;
    if (!length || length > 20) return -1;
    for (size_t i = 0; i < length; ++i) {
        unsigned digit = (unsigned char)text[i] - '0';
        if (digit > 9 || value > (maximum - digit) / 10 || digit > maximum) return -1;
        value = value * 10 + digit;
    }
    *out = value;
    return 0;
}

static int argument_number(const char *text, uint64_t maximum, uint64_t *out) {
    size_t length = strnlen(text, 21);
    return number(text, length, maximum, out);
}

static int cpu_list(const char *text, cpu_set_t *set, int ranges) {
    size_t length = strnlen(text, CPU_TEXT_SIZE);
    if (!length || length >= CPU_TEXT_SIZE) return -1;
    CPU_ZERO(set);
    const char *p = text, *end = text + length;
    unsigned count = 0;
    while (p < end) {
        const char *begin = p;
        while (p < end && *p >= '0' && *p <= '9') ++p;
        uint64_t first, last;
        if (number(begin, (size_t)(p - begin), CPU_SETSIZE - 1, &first)) return -1;
        last = first;
        if (ranges && p < end && *p == '-') {
            begin = ++p;
            while (p < end && *p >= '0' && *p <= '9') ++p;
            if (number(begin, (size_t)(p - begin), CPU_SETSIZE - 1, &last) || last < first)
                return -1;
        }
        for (uint64_t cpu = first; cpu <= last; ++cpu) {
            if (CPU_ISSET((int)cpu, set) || ++count > CPU_SETSIZE) return -1;
            CPU_SET((int)cpu, set);
        }
        if (p == end) break;
        if (ranges && (*p == '\n' || *p == '\r')) {
            while (p < end && (*p == '\n' || *p == '\r')) ++p;
            if (p != end) return -1;
            break;
        }
        if (*p++ != ',' || p == end) return -1;
    }
    return count ? 0 : -1;
}

static int arguments(int argc, char **argv, Request *request) {
    memset(request, 0, sizeof(*request));
    unsigned seen = 0;
    if (argc < 11 || argc > 9 + 2 * MAX_THREADS || !(argc & 1)) return -1;
    for (int i = 1; i < argc; i += 2) {
        uint64_t value;
        const char *key = argv[i], *text = argv[i + 1];
        unsigned flag = 0;
        if (!strcmp(key, "--pid")) {
            flag = 1;
            if (argument_number(text, INT_MAX, &value) || !value) return -1;
            request->pid = (pid_t)value;
        } else if (!strcmp(key, "--uid")) {
            flag = 2;
            if (argument_number(text, UINT_MAX, &value)) return -1;
            request->uid = (uid_t)value;
        } else if (!strcmp(key, "--start")) {
            flag = 4;
            if (argument_number(text, UINT64_MAX, &value) || !value) return -1;
            request->start = value;
        } else if (!strcmp(key, "--cpus")) {
            flag = 8;
            if (cpu_list(text, &request->cpus, 0)) return -1;
        } else if (!strcmp(key, "--thread")) {
            if (request->count == MAX_THREADS || strnlen(text, 33) >= 33) return -1;
            const char *colon = strchr(text, ':');
            if (!colon || number(text, (size_t)(colon - text), INT_MAX, &value) || !value)
                return -1;
            Thread *thread = &request->threads[request->count];
            thread->tid = (pid_t)value;
            if (argument_number(colon + 1, UINT64_MAX, &thread->start) || !thread->start)
                return -1;
            for (unsigned j = 0; j < request->count; ++j)
                if (request->threads[j].tid == thread->tid) return -1;
            ++request->count;
        } else return -1;
        if (flag && (seen & flag)) return -1;
        seen |= flag;
    }
    return seen == 15 && request->count ? 0 : -1;
}

static int read_text(const char *path, char *text, size_t capacity) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    size_t used = 0;
    for (;;) {
        ssize_t size = read(fd, text + used, capacity - 1 - used);
        if (size < 0 && errno == EINTR) continue;
        if (size < 0) { int error = errno; close(fd); errno = error; return -1; }
        if (!size) break;
        used += (size_t)size;
        if (used == capacity - 1) { close(fd); errno = EOVERFLOW; return -1; }
    }
    close(fd);
    text[used] = 0;
    if (!used) { errno = EINVAL; return -1; }
    return 0;
}

static int lease_live(void) {
    struct pollfd fd = {.fd = STDIN_FILENO, .events = POLLIN};
    int result;
    do { result = poll(&fd, 1, 0); } while (result < 0 && errno == EINTR);
    if (result < 0) return -1;
    if (fd.revents & (POLLHUP | POLLERR | POLLNVAL)) { errno = EPIPE; return -1; }
    /* After G, any further bytes are outside this single-operation protocol. */
    if (fd.revents & POLLIN) { errno = EPROTO; return -1; }
    return 0;
}

static int lease_begin(void) {
    struct stat info;
    if (fstat(STDIN_FILENO, &info)) return -1;
    if (!S_ISFIFO(info.st_mode)) { errno = EINVAL; return -1; }
    struct pollfd fd = {.fd = STDIN_FILENO, .events = POLLIN};
    int result;
    do { result = poll(&fd, 1, 15000); } while (result < 0 && errno == EINTR);
    if (result < 0) return -1;
    if (!result) { errno = ETIMEDOUT; return -1; }
    /* Check HUP before consuming G: a buffered G from a dead caller is stale. */
    if (fd.revents & (POLLHUP | POLLERR | POLLNVAL)) { errno = EPIPE; return -1; }
    char go;
    if (read(STDIN_FILENO, &go, 1) != 1 || go != 'G') { errno = EPROTO; return -1; }
    return lease_live();
}

static int stat_start(const char *path, pid_t expected_pid, uint64_t expected_start) {
    char text[8192];
    if (read_text(path, text, sizeof(text))) return -1;
    char *open_paren = strchr(text, '('), *close_paren = strrchr(text, ')');
    uint64_t value;
    if (!open_paren || !close_paren || open_paren <= text || close_paren <= open_paren ||
        open_paren[-1] != ' ' ||
        number(text, (size_t)(open_paren - text - 1), INT_MAX, &value) ||
        value != (uint64_t)expected_pid) { errno = ESTALE; return -1; }
    char *p = close_paren + 1;
    /* Field 3 (state) follows the LAST ')'; field 22 is starttime. */
    for (int field = 3; field <= 22; ++field) {
        while (*p == ' ') ++p;
        char *begin = p;
        while (*p && *p != ' ' && *p != '\n') ++p;
        if (p == begin) { errno = EINVAL; return -1; }
        if (field == 22) {
            if (number(begin, (size_t)(p - begin), UINT64_MAX, &value) || value != expected_start) {
                errno = ESTALE; return -1;
            }
        }
    }
    return 0;
}

static int status_identity(const char *path, pid_t pid, uid_t uid) {
    char text[16384];
    if (read_text(path, text, sizeof(text))) return -1;
    int have_uid = 0, have_tgid = 0;
    for (char *line = text; line && *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        if (!strncmp(line, "Uid:", 4) || !strncmp(line, "Tgid:", 5)) {
            int is_uid = line[0] == 'U';
            char *p = line + (is_uid ? 4 : 5);
            for (int column = 0; column < (is_uid ? 2 : 1); ++column) {
                while (*p == ' ' || *p == '\t') ++p;
                char *begin = p;
                while (*p >= '0' && *p <= '9') ++p;
                uint64_t value;
                if (number(begin, (size_t)(p - begin), UINT_MAX, &value) ||
                    (*p && *p != ' ' && *p != '\t') ||
                    value != (uint64_t)(is_uid ? uid : (unsigned)pid)) {
                    errno = EPERM; return -1;
                }
            }
            if (is_uid) have_uid = 1; else have_tgid = 1;
        }
        line = end ? end + 1 : NULL;
    }
    if (!have_uid || !have_tgid) { errno = EINVAL; return -1; }
    return 0;
}

static int process_identity(const Request *request) {
    char path[128];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)request->pid);
    if (stat_start(path, request->pid, request->start)) return -1;
    snprintf(path, sizeof(path), "/proc/%d/status", (int)request->pid);
    return status_identity(path, request->pid, request->uid);
}

static int thread_identity(const Request *request, const Thread *thread) {
    char path[128], name[64];
    snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", (int)request->pid, (int)thread->tid);
    if (stat_start(path, thread->tid, thread->start)) return -1;
    snprintf(path, sizeof(path), "/proc/%d/task/%d/status", (int)request->pid, (int)thread->tid);
    if (status_identity(path, request->pid, request->uid)) return -1;
    snprintf(path, sizeof(path), "/proc/%d/task/%d/comm", (int)request->pid, (int)thread->tid);
    if (read_text(path, name, sizeof(name))) return -1;
    size_t length = strlen(name);
    if (length && name[length - 1] == '\n') name[--length] = 0;
    uint64_t index;
    if (length < 10 || strncmp(name, "win-vcpu-", 9) ||
        number(name + 9, length - 9, MAX_THREADS - 1, &index) ||
        (length > 10 && name[9] == '0')) { errno = EPERM; return -1; }
    return 0;
}

static int online_cpus(const cpu_set_t *requested) {
    char text[CPU_TEXT_SIZE];
    cpu_set_t online;
    if (read_text("/sys/devices/system/cpu/online", text, sizeof(text))) return -1;
    if (cpu_list(text, &online, 1)) { errno = EINVAL; return -1; }
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu)
        if (CPU_ISSET(cpu, requested) && !CPU_ISSET(cpu, &online)) { errno = ENODEV; return -1; }
    return 0;
}

static void report_thread(pid_t tid, const cpu_set_t *actual, const cpu_set_t *requested) {
    printf("WIAFFINITY 1 THREAD tid=%d cpus=", (int)tid);
    int first = 1;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, actual)) continue;
        printf("%s%d", first ? "" : ",", cpu);
        first = 0;
    }
    printf(" exact=%d\n", CPU_EQUAL(actual, requested) ? 1 : 0);
    fflush(stdout);
}

int main(int argc, char **argv) {
    Request request;
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction timeout;
    memset(&timeout, 0, sizeof(timeout));
    timeout.sa_handler = timeout_handler;
    sigemptyset(&timeout.sa_mask);
    sigaction(SIGALRM, &timeout, NULL);
    alarm(15);
    if (arguments(argc, argv, &request)) return failure("args", EINVAL, 0);
    if (geteuid() != 0) return failure("root", EPERM, 0);
    if (lease_begin()) return failure("lease", errno, 0);
    if (online_cpus(&request.cpus)) return failure("online", errno, 0);
    /* Preflight all identities before applying anything; still recheck each one
     * immediately around its syscall because /proc is not an identity lock. */
    if (process_identity(&request)) return failure("process", errno, 0);
    for (unsigned i = 0; i < request.count; ++i)
        if (thread_identity(&request, &request.threads[i]))
            return failure("thread", errno, request.threads[i].tid);
    for (unsigned i = 0; i < request.count; ++i) {
        Thread *thread = &request.threads[i];
        cpu_set_t actual;
        if (lease_live()) return failure("lease", errno, thread->tid);
        if (online_cpus(&request.cpus)) return failure("online", errno, thread->tid);
        if (process_identity(&request)) return failure("process", errno, thread->tid);
        if (thread_identity(&request, thread)) return failure("thread", errno, thread->tid);
        if (lease_live()) return failure("lease", errno, thread->tid);
        if (sched_setaffinity(thread->tid, sizeof(request.cpus), &request.cpus))
            return failure("set", errno, thread->tid);
        CPU_ZERO(&actual);
        if (sched_getaffinity(thread->tid, sizeof(actual), &actual))
            return failure("get", errno, thread->tid);
        if (process_identity(&request)) return failure("process_after", errno, thread->tid);
        if (thread_identity(&request, thread)) return failure("thread_after", errno, thread->tid);
        if (lease_live()) return failure("lease", errno, thread->tid);
        report_thread(thread->tid, &actual, &request.cpus);
    }
    if (lease_live()) return failure("lease", errno, 0);
    printf("WIAFFINITY 1 DONE count=%u\n", request.count);
    alarm(0);
    return 0;
}
