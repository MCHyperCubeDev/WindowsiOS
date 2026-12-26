#ifndef HV_GUEST_SUSPEND_H
#define HV_GUEST_SUSPEND_H

#include "guest_suspend_protocol.h"
#include "virtio_serial.h"

enum {
    HV_GUEST_IDLE,
    HV_GUEST_PREPARING,
    HV_GUEST_PREPARED,
    HV_GUEST_FAILED,
    HV_GUEST_RESUMING,
    HV_GUEST_RESUME_FAILED
};

typedef struct {
    HvVirtioSerial *serial;
    HvSuspendMessage outgoing;
    uint8_t incoming[sizeof(HvSuspendMessage)];
    unsigned received, sent;
    int state, connected;
    uint32_t sequence, error;
    uint64_t deadline;
} HvGuestSuspend;

void hv_guest_suspend_init(HvGuestSuspend *bridge, HvVirtioSerial *serial);
int hv_guest_suspend_prepare(HvGuestSuspend *bridge, uint64_t now);
void hv_guest_suspend_continue(HvGuestSuspend *bridge, uint64_t now);
void hv_guest_suspend_poll(HvGuestSuspend *bridge, uint64_t now);

#endif
