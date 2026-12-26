#include "virgl_fence.h"
#include "virgl_util.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/eventfd.h>

void virgl_logv(enum virgl_log_level_flags level, const char *format, va_list args)
{
    (void)level;
    vfprintf(stderr, format, args);
}

static int unsignalled;

static void *worker(void *opaque)
{
    uint64_t id = (uintptr_t)opaque;
    for (int i = 0; i < 1000; i++) {
        assert(!virgl_fence_table_init());
        assert(!virgl_fence_set_fd(id, unsignalled));
        int fd = virgl_fence_take_fd(id);
        assert(fd >= 0);
        close(fd);
        virgl_fence_table_cleanup();
    }
    return NULL;
}

int main(void)
{
    unsignalled = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(unsignalled >= 0);

    assert(!virgl_fence_table_init());
    assert(!virgl_fence_set_fd(1, unsignalled));
    assert(!virgl_fence_table_init());
    virgl_fence_table_cleanup();
    assert(!virgl_fence_set_fd(2, unsignalled));
    int fd = virgl_fence_get_fd(1);
    assert(fd >= 0);
    close(fd);
    virgl_fence_retire(2);
    assert(virgl_fence_get_fd(2) == -1);
    puts("PASS: worker teardown preserves the host fence table and mutex");
    fflush(stdout);

    pthread_t workers[4];
    for (uintptr_t i = 0; i < 4; i++)
        assert(!pthread_create(&workers[i], NULL, worker, (void *)(i + 100)));
    for (int i = 0; i < 4; i++)
        assert(!pthread_join(workers[i], NULL));
    fd = virgl_fence_get_fd(1);
    assert(fd >= 0);
    close(fd);
    virgl_fence_retire(1);
    puts("PASS: concurrent owner init/cleanup preserves the remaining owner");

    int signalled = eventfd(1, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(signalled >= 0);
    assert(!virgl_fence_set_fd(3, signalled));
    assert(!virgl_fence_set_fd(4, unsignalled));
    fd = virgl_fence_get_last_signalled_fence_fd();
    assert(fd >= 0);
    close(fd);
    close(signalled);
    virgl_fence_table_cleanup();
    assert(virgl_fence_get_last_signalled_fence_fd() == -1);
    assert(virgl_fence_get_fd(4) == -1);
    assert(virgl_fence_take_fd(4) == -1);
    assert(virgl_fence_set_fd(5, unsignalled) == -EINVAL);
    virgl_fence_retire(4);

    int survivor = eventfd(0, EFD_CLOEXEC);
    assert(survivor >= 0);
    virgl_fence_table_cleanup();
    assert(fcntl(survivor, F_GETFD) >= 0);
    assert(!virgl_fence_table_init());
    assert(virgl_fence_get_last_signalled_fence_fd() == -1);
    assert(!virgl_fence_set_fd(6, unsignalled));
    virgl_fence_table_cleanup();
    assert(fcntl(survivor, F_GETFD) >= 0);
    close(survivor);
    close(unsignalled);
    puts("PASS: final cleanup, fd ownership and renderer reinitialization");
    return 0;
}
