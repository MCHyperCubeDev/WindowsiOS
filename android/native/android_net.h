#ifndef WINDOWS_IOS_ANDROID_NET_H
#define WINDOWS_IOS_ANDROID_NET_H

#include "machine.h"
#include "virtio_net.h"

int hv_android_net_attach(HvMachine *machine, HvVirtioNet *network);
void hv_android_net_poll(void);
void hv_android_net_stop(void);
int hv_android_net_dns_port(void);
void hv_android_net_set_dns_port(int port);

#define HV_ANDROID_NET_MAX_FORWARDS 32
typedef struct AndroidPortForward { int udp, host_port, guest_port, lan; } AndroidPortForward;
/* Changes are applied by the network thread; states: -2 stopped, -1 pending, 0 listening, errno on failure. */
int hv_android_net_forwards(const AndroidPortForward *rules, int count);
int hv_android_net_forward_states(int *states, int capacity);

#endif
