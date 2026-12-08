/* Root PIE supervisor. Java supplies LD_LIBRARY_PATH in ProcessBuilder.environment(),
 * execs this helper through su, writes one G, and keeps that stdin pipe open.
 * No shell, module loading, kernel tuning, or guest-boot claim is made here. */
#define _GNU_SOURCE
#include <elf.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/syscall.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef HV_GUNYAH_INIT_SECONDS
#define HV_GUNYAH_INIT_SECONDS 15
#endif
#if HV_GUNYAH_INIT_SECONDS > 15 || HV_GUNYAH_INIT_SECONDS < 1
#error initialization deadline must be 1..15 seconds
#endif
#if defined(HV_GUNYAH_TEST_ROOT) && !defined(HV_GUNYAH_TEST_EXEC)
#error test root override requires the explicitly non-production host test build
#endif
static volatile sig_atomic_t stopped;
static void stop_handler(int sig) { stopped = sig; }
static int error(const char *stage) {
    fprintf(stderr, "WIGUNYAH-LAUNCH 1 ERROR stage=%s errno=%d\n", stage, errno);
    return 125;
}
static int64_t millis(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static int poll_lease(int timeout, int initial) {
    struct pollfd p = { STDIN_FILENO, initial ? POLLIN : 0, 0 };
    int r = poll(&p, 1, timeout);
    if (r < 0) return errno == EINTR ? 0 : -1;
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL)) return -1;
    return initial && (p.revents & POLLIN) ? 1 : 0;
}
static int option_is(const char *arg, const char *name) {
    size_t n = strlen(name);
    return !strncmp(arg, name, n) && (!arg[n] || arg[n] == '=');
}
static int valid_args(int argc, char **argv) {
    if (argc < 5 || strcmp(argv[1], "--") || argc - 3 > 128 || strcmp(argv[3], "run")) return 0;
    size_t total = 0;
    /* Bound every string, including values consumed by the option parser. */
    for (int i = 2; i < argc; ++i) {
        size_t n = strnlen(argv[i], 4097);
        if (n > 4096 || (total += n + 1) > 65536) return 0;
    }
    int hypervisors = 0;
    for (int i = 4; i < argc; ++i) {
        const char *arg = argv[i];
        if (option_is(arg, "--hypervisor")) {
            const char *value = arg[12] == '=' ? arg + 13 : (++i < argc ? argv[i] : "");
            if (++hypervisors != 1 || strcmp(value, "gunyah")) return 0;
            continue;
        }
        /* The Java builder emits these typed options. Consume their values as
         * data: a disk/serial path containing help, tcg, or accel= is harmless. */
        const char *values[] = { "--mem", "--cpus", "--socket", "--serial",
            "--block", "--simplefb", "--vnc-server", "--swiotlb" };
        int value_option = 0;
        for (size_t j = 0; j < sizeof values / sizeof *values; ++j) {
            if (!option_is(arg, values[j])) continue;
            size_t n = strlen(values[j]);
            if (arg[n] == '=' ? !arg[n + 1] : (++i >= argc || !argv[i][0])) return 0;
            value_option = 1;
            break;
        }
        if (value_option) continue;
        if (!strcmp(arg, "--protected-vm-without-firmware") ||
            !strcmp(arg, "--disable-sandbox") || !strcmp(arg, "--no-balloon") ||
            !strcmp(arg, "--no-pmu") || !strcmp(arg, "--no-rng") ||
            !strcmp(arg, "--no-smt") || !strcmp(arg, "--no-usb")) continue;
        /* Only a final absolute payload path is positional. This also rejects
         * help/version, other control subcommands, repeated run, QEMU options,
         * and unknown options instead of letting them change the launch mode. */
        if (arg[0] != '/' || i != argc - 1) return 0;
    }
    return hypervisors == 1;
}
static int validate_binary(const char *path) {
    const char *base = strrchr(path, '/');
    if (path[0] != '/' || !base || strcmp(base + 1, "crosvm")) { errno = EINVAL; return -1; }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    Elf64_Ehdr h = {0};
    int valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && (st.st_mode & 0111) &&
        pread(fd, &h, sizeof h, 0) == sizeof h &&
        !memcmp(h.e_ident, ELFMAG, SELFMAG) && h.e_ident[EI_CLASS] == ELFCLASS64 &&
        h.e_ident[EI_DATA] == ELFDATA2LSB && h.e_ident[EI_VERSION] == EV_CURRENT &&
        h.e_version == EV_CURRENT && (h.e_type == ET_DYN || h.e_type == ET_EXEC) &&
        h.e_ehsize == sizeof h && h.e_phentsize == sizeof(Elf64_Phdr) &&
        h.e_phnum > 0 && h.e_phnum <= 1024 && h.e_phoff <= (uint64_t)st.st_size &&
        (uint64_t)h.e_phnum * sizeof(Elf64_Phdr) <= (uint64_t)st.st_size - h.e_phoff;
#ifndef HV_GUNYAH_TEST_EXEC
    valid = valid && h.e_machine == EM_AARCH64;
#endif
    int executable_load = 0;
    for (unsigned i = 0; valid && i < h.e_phnum; ++i) {
        Elf64_Phdr p;
        if (pread(fd, &p, sizeof p, (off_t)(h.e_phoff + i * sizeof p)) != sizeof p ||
            p.p_offset > (uint64_t)st.st_size || p.p_filesz > (uint64_t)st.st_size - p.p_offset ||
            (p.p_type == PT_LOAD && p.p_filesz > p.p_memsz)) { valid = 0; break; }
        if (p.p_type == PT_LOAD && (p.p_flags & PF_X)) executable_load = 1;
    }
    if (!valid || !executable_load) { close(fd); errno = ENOEXEC; return -1; }
    return fd;
}
/* A live, unreaped fork child owns this pid. Only signal its group after checking
 * setsid established that exact group; never derive a group from external input. */
static void signal_child(pid_t child, int sig) {
    if (child <= 0) return;
    if (getpgid(child) == child) (void)kill(-child, sig);
    else (void)kill(child, sig);
}
/* Keep the no-kernel-module contract even if an external VMM tries to load
 * one. This filter survives exec and is inherited by its child processes. */
static int forbid_modules(void) {
    struct sock_filter instructions[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
#if defined(__aarch64__)
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0),
#elif defined(HV_GUNYAH_TEST_EXEC) && defined(__x86_64__)
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
#elif defined(__x86_64__)
        /* Production host build used only for rejection tests, not shipping. */
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
#else
#error unsupported seccomp architecture
#endif
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
#ifdef __NR_init_module
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_init_module, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
#endif
#ifdef __NR_finit_module
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_finit_module, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
#endif
#ifdef __NR_delete_module
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_delete_module, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
#endif
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
    };
    struct sock_fprog program = {
        .len = (unsigned short)(sizeof instructions / sizeof *instructions),
        .filter = instructions
    };
    return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program);
}

static int mapped_status(int status) {
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status) <= 255 ? 128 + WTERMSIG(status) : 255;
    return 125;
}
int main(int argc, char **argv) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = stop_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) || sigaction(SIGINT, &sa, NULL) ||
        sigaction(SIGHUP, &sa, NULL) || sigaction(SIGALRM, &sa, NULL)) return error("signals");
    signal(SIGPIPE, SIG_IGN);
    alarm(HV_GUNYAH_INIT_SECONDS);
#ifndef HV_GUNYAH_TEST_ROOT
    if (geteuid() != 0) { errno = EPERM; return error("root"); }
#endif
    if (!valid_args(argc, argv)) { errno = EINVAL; return error("argv"); }
    int binary = validate_binary(argv[2]);
    if (binary < 0) return error("binary");
    int lease = 0;
    while (!stopped && !(lease = poll_lease(50, 1))) {}
    char grant = 0;
    if (stopped || lease < 0 || read(STDIN_FILENO, &grant, 1) != 1 || grant != 'G' || poll_lease(0, 0) < 0) {
        close(binary); errno = ECANCELED; return error("lease");
    }
    int report[2];
    if (pipe2(report, O_CLOEXEC | O_NONBLOCK)) { close(binary); return error("pipe"); }
    pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) { close(binary); close(report[0]); close(report[1]); return error("fork"); }
    if (!child) {
        close(report[0]);
        /* Restore default signals before setting the parent-death contract. */
        signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL); signal(SIGHUP, SIG_DFL);
        signal(SIGALRM, SIG_DFL); signal(SIGPIPE, SIG_DFL);
        if (setsid() < 0 || prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent) goto child_error;
        if (poll_lease(0, 0) < 0) { errno = ECANCELED; goto child_error; }
        /* Match the validated inode again immediately before execv. The fixed
         * app-private runtime directory must remain owned by the application. */
        struct stat opened, named;
        if (fstat(binary, &opened) || lstat(argv[2], &named) || !S_ISREG(named.st_mode) ||
            opened.st_dev != named.st_dev || opened.st_ino != named.st_ino) { errno = ESTALE; goto child_error; }
        close(binary);
        if (forbid_modules()) goto child_error;
        close(STDIN_FILENO);
        if (open("/dev/null", O_RDONLY) != STDIN_FILENO) goto child_error;
        execv(argv[2], argv + 2);
child_error:;
        int failure = errno ? errno : ECHILD;
        (void)write(report[1], &failure, sizeof failure);
        _exit(126);
    }
    close(binary); close(report[1]);
    int status = 0, running = 0, terminating = 0, killed = 0;
    int64_t deadline = 0;
    for (;;) {
        if (!running && !terminating) {
            int failure = 0;
            ssize_t n = read(report[0], &failure, sizeof failure);
            if (n == 0) {
                running = 1; alarm(0);
                printf("WIGUNYAH-LAUNCH 1 START pid=%ld\n", (long)child); fflush(stdout);
            } else if (n > 0) {
                fprintf(stderr, "WIGUNYAH-LAUNCH 1 ERROR stage=exec errno=%d\n", failure);
                stopped = SIGTERM;
            } else if (errno != EAGAIN && errno != EINTR) stopped = SIGTERM;
        }
        if (!terminating && (stopped || poll_lease(0, 0) < 0)) {
            terminating = 1; alarm(0); deadline = millis() + 2000;
            fprintf(stderr, "WIGUNYAH-LAUNCH 1 STOP stage=lease-or-signal signal=%d\n", (int)stopped);
            signal_child(child, SIGTERM);
        }
        if (terminating && !killed && millis() >= deadline) {
            signal_child(child, SIGKILL); killed = 1;
        }
        pid_t done = waitpid(child, &status, WNOHANG);
        if (done == child) {
            /* A short-lived exec can exit between the nonblocking report read
             * and waitpid. Its closed report is now final, so drain it before
             * deciding whether the launch reached exec. */
            if (!running && !terminating) {
                int failure = 0;
                ssize_t n = read(report[0], &failure, sizeof failure);
                if (n > 0)
                    fprintf(stderr, "WIGUNYAH-LAUNCH 1 ERROR stage=exec errno=%d\n", failure);
                else if (n == 0) {
                    printf("WIGUNYAH-LAUNCH 1 START pid=%ld\n", (long)child); fflush(stdout);
                }
            }
            break;
        }
        if (done < 0 && errno != EINTR) { close(report[0]); return error("wait"); }
        /* Lease-only monitoring: subsequent bytes are never commands. */
        if (terminating) (void)poll(NULL, 0, 50);
        else if (poll_lease(50, 0) < 0) stopped = SIGHUP;
    }
    close(report[0]); alarm(0);
    int result = mapped_status(status);
    fprintf(stderr, "WIGUNYAH-LAUNCH 1 EXIT stage=crosvm status=%d\n", result);
    return result;
}
