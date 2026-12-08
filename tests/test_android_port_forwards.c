#include "android_net.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static HvMachine machine;
static HvVirtioNet network;
static unsigned udp_received;
void hv_machine_wake(HvMachine *m) { (void)m; }

static unsigned checksum(const uint8_t *p, unsigned bytes) {
    unsigned sum = 0;
    for (unsigned i = 0; i < bytes; i += 2) sum += (unsigned)p[i] << 8 | p[i+1];
    while (sum >> 16) sum = (sum & 65535) + (sum >> 16);
    return (~sum) & 65535;
}

/* Tiny guest fixture: answer ARP and echo UDP through the real libslirp path. */
int hv_virtio_net_receive(HvVirtioNet *n, const uint8_t *frame, uint32_t length) {
    static const uint8_t mac[6] = {0x52, 0x54, 0, 0x12, 0x34, 0x56};
    uint8_t reply[1600];
    if (length > sizeof reply || length < 42) return 1;
    if (frame[12] == 8 && frame[13] == 6 && frame[20] == 0 && frame[21] == 1) {
        memcpy(reply, frame, 42);
        memcpy(reply, frame+6, 6); memcpy(reply+6, mac, 6);
        reply[21] = 2;
        memcpy(reply+32, frame+22, 6); memcpy(reply+38, frame+28, 4);
        memcpy(reply+22, mac, 6); memcpy(reply+28, frame+38, 4);
        n->transmit(n->opaque, reply, 42);
    } else if (frame[12] == 8 && !frame[13] && frame[23] == 17) {
        unsigned ihl = (frame[14] & 15) * 4, u = 14 + ihl;
        if (ihl < 20 || length < u+8) return 1;
        assert(((unsigned)frame[u+2] << 8 | frame[u+3]) == 12345);
        assert(length >= u+8+17 && !memcmp(frame+u+8, "port-forward-test", 17));
        udp_received++;
        memcpy(reply, frame, length);
        memcpy(reply, frame+6, 6); memcpy(reply+6, mac, 6);
        memcpy(reply+26, frame+30, 4); memcpy(reply+30, frame+26, 4);
        memcpy(reply+u, frame+u+2, 2); memcpy(reply+u+2, frame+u, 2);
        reply[u+6] = reply[u+7] = 0;
        reply[24] = reply[25] = 0;
        unsigned check = checksum(reply+14, ihl); reply[24] = check >> 8; reply[25] = check;
        n->transmit(n->opaque, reply, length);
    }
    return 1;
}

static int bind_port(int udp, int port, uint32_t address) {
    int s = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0); assert(s >= 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(address)};
    if (bind(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
    return s;
}
static int local_port(int socket) {
    struct sockaddr_in a; socklen_t size = sizeof a;
    assert(!getsockname(socket, (struct sockaddr *)&a, &size)); return ntohs(a.sin_port);
}
static int free_port(int udp) {
    int s = bind_port(udp, 0, INADDR_LOOPBACK), port = local_port(s); close(s); return port;
}
static void applied(int count, int last_failure) {
    for (unsigned i = 0; i < 400; i++) {
        int states[32]; int got = hv_android_net_forward_states(states, 32), ready = got == count;
        for (int j = 0; j < got; j++) ready &= (j == count-1 && last_failure) ? states[j] > 0 : states[j] == 0;
        if (ready) return;
        usleep(5000);
    }
    assert(!"port forwarding did not settle");
}

int main(void) {
    AndroidPortForward rules[] = {{0, free_port(0), 3389, 0}, {1, free_port(1), 12345, 0}, {0, 0, 80, 0}};
    assert(hv_android_net_forwards(NULL, 33) == EINVAL);
    assert(hv_android_net_forwards(rules, 3) == EINVAL);
    assert(!hv_android_net_forwards(rules, 2));
    int states[32]; assert(hv_android_net_forward_states(states, 32) == 2 && states[0] == -2);
    assert(!hv_android_net_attach(&machine, &network)); applied(2, 0);
    assert(bind_port(0, rules[0].host_port, INADDR_LOOPBACK) < 0);
    int other = bind_port(0, rules[0].host_port, 0x7f000002); assert(other >= 0); close(other);

    int client = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0); assert(client >= 0);
    struct sockaddr_in target = {.sin_family=AF_INET, .sin_port=htons(rules[1].host_port), .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    assert(sendto(client, "port-forward-test", 17, 0, (struct sockaddr *)&target, sizeof target) == 17);
    char echoed[32]; int received = -1;
    for (unsigned i = 0; i < 400; i++) {
        hv_android_net_poll(); received = recv(client, echoed, sizeof echoed, 0);
        if (received >= 0) break;
        usleep(5000);
    }
    assert(udp_received && received == 17 && !memcmp(echoed, "port-forward-test", 17)); close(client);
    rules[0].lan = 1;
    assert(!hv_android_net_forwards(rules, 2)); applied(2, 0);
    assert(bind_port(0, rules[0].host_port, 0x7f000002) < 0);
    int occupied = bind_port(0, 0, INADDR_LOOPBACK); assert(occupied >= 0); assert(!listen(occupied, 1));
    rules[2].host_port = local_port(occupied);
    assert(!hv_android_net_forwards(rules, 3)); applied(3, 1);
    close(occupied); assert(!hv_android_net_forwards(rules, 3)); applied(3, 0);
    AndroidPortForward duplicate[] = {rules[0], rules[0]}; duplicate[1].lan = 0;
    assert(hv_android_net_forwards(duplicate, 2) == EINVAL);
    assert(!hv_android_net_forwards(rules+1, 1)); applied(1, 0);
    int removed = bind_port(0, rules[0].host_port, INADDR_LOOPBACK); assert(removed >= 0); close(removed);
    hv_android_net_stop();
    assert(hv_android_net_forward_states(states, 32) == 1 && states[0] == -2);
    assert(!hv_android_net_attach(&machine, &network)); applied(1, 0);
    assert(!hv_android_net_forwards(NULL, 0)); applied(0, 0);
    hv_android_net_stop();
    puts("PASS: real libslirp UDP guest roundtrip, TCP listeners, live edits/deletion, LAN scope, conflicts/retry and restart restoration");
    return 0;
}
