#include "android_net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libslirp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ANDROID_NET_QUEUE 256
#define ANDROID_NET_MAX_FRAME 65550
#define ANDROID_NET_MAX_TIMERS 64
#define ANDROID_NET_MAX_POLL 1024

typedef struct AndroidNetFrame {
    uint8_t *data;
    uint32_t length;
} AndroidNetFrame;

typedef struct AndroidNetQueue {
    AndroidNetFrame frames[ANDROID_NET_QUEUE];
    uint32_t head;
    uint32_t tail;
    pthread_mutex_t mutex;
} AndroidNetQueue;

typedef struct AndroidNetTimer {
    int used;
    SlirpTimerId id;
    void *callback_opaque;
    int64_t expire_ms;
} AndroidNetTimer;

static Slirp *slirp;
static HvMachine *machine;
static HvVirtioNet *network;
static AndroidNetQueue to_guest = {.mutex = PTHREAD_MUTEX_INITIALIZER};
static AndroidNetQueue to_host = {.mutex = PTHREAD_MUTEX_INITIALIZER};
static int wake_pipe[2] = {-1, -1};
static struct pollfd poll_fds[ANDROID_NET_MAX_POLL];
static int poll_count;
static pthread_t network_thread;
static _Atomic int stopping;
static int attached;
static _Atomic int dns_port;
static AndroidNetTimer timers[ANDROID_NET_MAX_TIMERS];
static pthread_mutex_t forward_mutex = PTHREAD_MUTEX_INITIALIZER;
static AndroidPortForward desired[HV_ANDROID_NET_MAX_FORWARDS], active[HV_ANDROID_NET_MAX_FORWARDS];
static int desired_count, active_count, forward_states[HV_ANDROID_NET_MAX_FORWARDS];
static int forwards_pending, network_ready;

static void notify(void *opaque);

static int same_forward(AndroidPortForward a, AndroidPortForward b) {
    return a.udp == b.udp && a.host_port == b.host_port && a.guest_port == b.guest_port && a.lan == b.lan;
}

int hv_android_net_forwards(const AndroidPortForward *rules, int count) {
    if (count < 0 || count > HV_ANDROID_NET_MAX_FORWARDS || (count && !rules)) return EINVAL;
    for (int i = 0; i < count; i++) {
        if ((rules[i].udp != 0 && rules[i].udp != 1) || (rules[i].lan != 0 && rules[i].lan != 1) ||
            rules[i].host_port < 1 || rules[i].host_port > 65535 ||
            rules[i].guest_port < 1 || rules[i].guest_port > 65535) return EINVAL;
        for (int j = 0; j < i; j++)
            if (rules[i].udp == rules[j].udp && rules[i].host_port == rules[j].host_port) return EINVAL;
    }
    pthread_mutex_lock(&forward_mutex);
    if (count) memcpy(desired, rules, (size_t)count * sizeof *rules);
    desired_count = count;
    for (int i = 0; i < count; i++) forward_states[i] = network_ready ? -1 : -2;
    forwards_pending = 1;
    if (network_ready) notify(NULL);
    pthread_mutex_unlock(&forward_mutex);
    return 0;
}

int hv_android_net_forward_states(int *states, int capacity) {
    pthread_mutex_lock(&forward_mutex);
    int count = desired_count < capacity ? desired_count : capacity;
    if (count > 0) memcpy(states, forward_states, (size_t)count * sizeof *states);
    pthread_mutex_unlock(&forward_mutex);
    return count;
}

/* Only the network thread mutates libslirp sockets, between poll iterations. */
static void apply_forwards(void) {
    pthread_mutex_lock(&forward_mutex);
    if (!forwards_pending) { pthread_mutex_unlock(&forward_mutex); return; }
    for (int i = 0; i < active_count;) {
        int keep = 0;
        for (int j = 0; j < desired_count; j++) keep |= same_forward(active[i], desired[j]);
        if (keep) { i++; continue; }
        struct in_addr host = {.s_addr = htonl(active[i].lan ? INADDR_ANY : INADDR_LOOPBACK)};
        slirp_remove_hostfwd(slirp, active[i].udp, host, active[i].host_port);
        active[i] = active[--active_count];
    }
    for (int i = 0; i < desired_count; i++) {
        int found = 0;
        for (int j = 0; j < active_count; j++) found |= same_forward(active[j], desired[i]);
        if (found) { forward_states[i] = 0; continue; }
        struct in_addr host = {.s_addr = htonl(desired[i].lan ? INADDR_ANY : INADDR_LOOPBACK)};
        struct in_addr guest = {0}; /* libslirp's configured DHCP guest: 10.0.2.15 */
        errno = 0;
        if (slirp_add_hostfwd(slirp, desired[i].udp, host, desired[i].host_port, guest, desired[i].guest_port)) {
            forward_states[i] = errno ? errno : EIO;
            fprintf(stderr, "windowsandroid: forwarding %s port %d failed: %s\n",
                desired[i].udp ? "UDP" : "TCP", desired[i].host_port, strerror(forward_states[i]));
        } else {
            active[active_count++] = desired[i];
            forward_states[i] = 0;
        }
    }
    forwards_pending = 0;
    pthread_mutex_unlock(&forward_mutex);
}

int hv_android_net_dns_port(void) {
    return atomic_load(&dns_port);
}

void hv_android_net_set_dns_port(int port) {
    atomic_store(&dns_port, port > 0 && port <= 65535 ? port : 0);
}

static int queue_push(AndroidNetQueue *queue, const uint8_t *data, uint32_t length) {
    if (!data || !length || length > ANDROID_NET_MAX_FRAME) return 0;
    pthread_mutex_lock(&queue->mutex);
    if (queue->tail - queue->head >= ANDROID_NET_QUEUE) {
        pthread_mutex_unlock(&queue->mutex);
        return 0;
    }
    AndroidNetFrame *frame = &queue->frames[queue->tail++ % ANDROID_NET_QUEUE];
    frame->data = malloc(length);
    if (!frame->data) {
        queue->tail--;
        pthread_mutex_unlock(&queue->mutex);
        return 0;
    }
    memcpy(frame->data, data, length);
    frame->length = length;
    pthread_mutex_unlock(&queue->mutex);
    return 1;
}

static int queue_pop(AndroidNetQueue *queue, AndroidNetFrame *frame) {
    pthread_mutex_lock(&queue->mutex);
    if (queue->head == queue->tail) {
        pthread_mutex_unlock(&queue->mutex);
        return 0;
    }
    *frame = queue->frames[queue->head++ % ANDROID_NET_QUEUE];
    pthread_mutex_unlock(&queue->mutex);
    return 1;
}

static void queue_clear(AndroidNetQueue *queue) {
    AndroidNetFrame frame;
    while (queue_pop(queue, &frame)) free(frame.data);
}

static slirp_ssize_t send_packet(const void *data, size_t length, void *opaque) {
    (void)opaque;
    if (queue_push(&to_guest, data, (uint32_t)length) && machine) hv_machine_wake(machine);
    return (slirp_ssize_t)length;
}

static void guest_error(const char *message, void *opaque) {
    (void)opaque;
    fprintf(stderr, "windowsandroid: network: %s\n", message);
}

static int64_t clock_get_ns(void *opaque) {
    (void)opaque;
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static int64_t monotonic_ms(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void *timer_new_opaque(SlirpTimerId id, void *callback_opaque, void *opaque) {
    (void)opaque;
    for (int index = 0; index < ANDROID_NET_MAX_TIMERS; index++) {
        if (!timers[index].used) {
            timers[index] = (AndroidNetTimer){1, id, callback_opaque, -1};
            return &timers[index];
        }
    }
    return NULL;
}

static void timer_free(void *timer, void *opaque) {
    (void)opaque;
    if (timer) ((AndroidNetTimer *)timer)->used = 0;
}

static void timer_mod(void *timer, int64_t expire_ms, void *opaque) {
    (void)opaque;
    if (timer) ((AndroidNetTimer *)timer)->expire_ms = expire_ms;
}

static void register_poll_socket(slirp_os_socket socket, void *opaque) {
    (void)socket;
    (void)opaque;
}

static void unregister_poll_socket(slirp_os_socket socket, void *opaque) {
    (void)socket;
    (void)opaque;
}

static void notify(void *opaque) {
    (void)opaque;
    if (wake_pipe[1] >= 0) {
        char byte = 0;
        (void)write(wake_pipe[1], &byte, 1);
    }
}

static int add_poll(slirp_os_socket socket, int events, void *opaque) {
    (void)opaque;
    if (poll_count >= ANDROID_NET_MAX_POLL) return -1;
    short flags = 0;
    if (events & SLIRP_POLL_IN) flags |= POLLIN;
    if (events & SLIRP_POLL_OUT) flags |= POLLOUT;
    if (events & SLIRP_POLL_PRI) flags |= POLLPRI;
    poll_fds[poll_count] = (struct pollfd){socket, flags, 0};
    return poll_count++;
}

static int get_revents(int index, void *opaque) {
    (void)opaque;
    short flags = poll_fds[index].revents;
    int events = 0;
    if (flags & POLLIN) events |= SLIRP_POLL_IN;
    if (flags & POLLOUT) events |= SLIRP_POLL_OUT;
    if (flags & POLLPRI) events |= SLIRP_POLL_PRI;
    if (flags & (POLLERR | POLLNVAL)) events |= SLIRP_POLL_ERR;
    if (flags & POLLHUP) events |= SLIRP_POLL_HUP;
    return events;
}

static const SlirpCb callbacks = {
    .send_packet = send_packet,
    .guest_error = guest_error,
    .clock_get_ns = clock_get_ns,
    .timer_free = timer_free,
    .timer_mod = timer_mod,
    .notify = notify,
    .timer_new_opaque = timer_new_opaque,
    .register_poll_socket = register_poll_socket,
    .unregister_poll_socket = unregister_poll_socket,
};

static void *network_loop(void *opaque) {
    (void)opaque;
    while (!atomic_load_explicit(&stopping, memory_order_acquire)) {
        apply_forwards();
        uint32_t timeout = 1000;
        int64_t now = monotonic_ms();
        for (int index = 0; index < ANDROID_NET_MAX_TIMERS; index++) {
            if (!timers[index].used || timers[index].expire_ms < 0) continue;
            int64_t remaining = timers[index].expire_ms - now;
            if (remaining < 0) remaining = 0;
            if ((uint64_t)remaining < timeout) timeout = (uint32_t)remaining;
        }
        poll_count = 0;
        poll_fds[poll_count++] = (struct pollfd){wake_pipe[0], POLLIN, 0};
        slirp_pollfds_fill_socket(slirp, &timeout, add_poll, NULL);
        int result = poll(poll_fds, (nfds_t)poll_count, (int)timeout);
        if (poll_fds[0].revents & POLLIN) {
            char buffer[64];
            while (read(wake_pipe[0], buffer, sizeof buffer) > 0) {}
        }
        slirp_pollfds_poll(slirp, result < 0, get_revents, NULL);
        now = monotonic_ms();
        for (int index = 0; index < ANDROID_NET_MAX_TIMERS; index++) {
            if (timers[index].used && timers[index].expire_ms >= 0 && timers[index].expire_ms <= now) {
                timers[index].expire_ms = -1;
                slirp_handle_timer(slirp, timers[index].id, timers[index].callback_opaque);
            }
        }
        AndroidNetFrame frame;
        while (queue_pop(&to_host, &frame)) {
            slirp_input(slirp, frame.data, (int)frame.length);
            free(frame.data);
        }
    }
    return NULL;
}

static void transmit(void *opaque, const uint8_t *frame, uint32_t length) {
    (void)opaque;
    if (queue_push(&to_host, frame, length)) notify(NULL);
}

int hv_android_net_attach(HvMachine *new_machine, HvVirtioNet *new_network) {
    if (!new_machine || !new_network || attached) return -1;
    machine = new_machine;
    network = new_network;
    memset(timers, 0, sizeof timers);
    if (pipe2(wake_pipe, O_NONBLOCK | O_CLOEXEC) != 0) goto fail;
    SlirpConfig config = {0};
    config.version = 6;
    config.in_enabled = true;
    inet_pton(AF_INET, "10.0.2.0", &config.vnetwork);
    inet_pton(AF_INET, "255.255.255.0", &config.vnetmask);
    inet_pton(AF_INET, "10.0.2.2", &config.vhost);
    inet_pton(AF_INET, "10.0.2.15", &config.vdhcp_start);
    inet_pton(AF_INET, "10.0.2.3", &config.vnameserver);
    config.vhostname = "windowsandroid";
    config.if_mtu = 1500;
    config.if_mru = 1500;
    slirp = slirp_new(&config, &callbacks, NULL);
    if (!slirp) goto fail;
    atomic_store_explicit(&stopping, 0, memory_order_release);
    pthread_mutex_lock(&forward_mutex);
    network_ready = 1;
    forwards_pending = 1;
    active_count = 0;
    for (int i = 0; i < desired_count; i++) forward_states[i] = -1;
    pthread_mutex_unlock(&forward_mutex);
    if (pthread_create(&network_thread, NULL, network_loop, NULL) != 0) {
        pthread_mutex_lock(&forward_mutex);
        network_ready = 0;
        for (int i = 0; i < desired_count; i++) forward_states[i] = -2;
        pthread_mutex_unlock(&forward_mutex);
        slirp_cleanup(slirp);
        slirp = NULL;
        goto fail;
    }
    network->transmit = transmit;
    attached = 1;
    return 0;
fail:
    if (wake_pipe[0] >= 0) close(wake_pipe[0]);
    if (wake_pipe[1] >= 0) close(wake_pipe[1]);
    wake_pipe[0] = wake_pipe[1] = -1;
    network = NULL;
    machine = NULL;
    return -1;
}

void hv_android_net_poll(void) {
    if (!attached || !network) return;
    for (;;) {
        pthread_mutex_lock(&to_guest.mutex);
        if (to_guest.head == to_guest.tail) {
            pthread_mutex_unlock(&to_guest.mutex);
            return;
        }
        AndroidNetFrame *frame = &to_guest.frames[to_guest.head % ANDROID_NET_QUEUE];
        int delivered = hv_virtio_net_receive(network, frame->data, frame->length);
        if (delivered) {
            to_guest.head++;
            free(frame->data);
        }
        pthread_mutex_unlock(&to_guest.mutex);
        if (!delivered) return;
    }
}

void hv_android_net_stop(void) {
    if (!attached) return;
    network->transmit = NULL;
    atomic_store_explicit(&stopping, 1, memory_order_release);
    notify(NULL);
    pthread_join(network_thread, NULL);
    pthread_mutex_lock(&forward_mutex);
    network_ready = 0;
    active_count = 0;
    for (int i = 0; i < desired_count; i++) forward_states[i] = -2;
    slirp_cleanup(slirp);
    slirp = NULL;
    queue_clear(&to_guest);
    queue_clear(&to_host);
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    wake_pipe[0] = wake_pipe[1] = -1;
    pthread_mutex_unlock(&forward_mutex);
    attached = 0;
    network = NULL;
    machine = NULL;
}
