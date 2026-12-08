/* Root-only Gunyah capability probe. Does not modify device permissions,
 * SELinux, VM disks or the host's persistent configuration. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include "gunyah.h"

static int failure(const char *stage, int error) {
    printf("WIGUNYAH 1 ERROR uid=%lu stage=%s errno=%d\n",
        (unsigned long)geteuid(), stage, error);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 2 || strcmp(argv[1], "--probe")) return failure("arguments", EINVAL);
    if (geteuid() != 0) return failure("root", EACCES);
    /* su can outlive its Java client. A late grant must not start a new probe
     * after the client has timed out; stdin stays open as the client lease. */
    signal(SIGALRM, SIG_DFL);
    alarm(15);
    struct pollfd lease = {.fd = STDIN_FILENO, .events = POLLIN};
    unsigned char token = 0;
    if (poll(&lease, 1, 1000) != 1 || (lease.revents & (POLLHUP | POLLERR | POLLNVAL)) ||
        read(STDIN_FILENO, &token, 1) != 1 || token != 0x47)
        return failure("arguments", ECANCELED);
    lease.revents = 0;
    if (poll(&lease, 1, 0) < 0 || (lease.revents & (POLLHUP | POLLERR | POLLNVAL)))
        return failure("arguments", ECANCELED);
    int device = open("/dev/gunyah", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (device < 0) return failure("open", errno);
    HvGunyah vm;
    if (hv_gunyah_create_from_device(&vm, device)) return failure("create", errno);
    /* VM and its mm must belong to one process. Never hand this VM fd to an
     * app and then try registering the app's user pointers with this VM. */
    hv_gunyah_destroy(&vm);
    puts("WIGUNYAH 1 OK uid=0 create=1");
    return 0;
}
