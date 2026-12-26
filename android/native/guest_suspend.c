#include "guest_suspend.h"

#include <errno.h>
#include <string.h>

static void queue(HvGuestSuspend *bridge, uint32_t operation, uint32_t request, uint64_t now) {
    bridge->outgoing = (HvSuspendMessage){HV_SUSPEND_MAGIC, operation, request, 0};
    bridge->sent = 0;
    bridge->deadline = now + 30ull * 24000000;
    bridge->error = 0;
}

static void receive(void *opaque, const uint8_t *bytes, uint32_t length) {
    HvGuestSuspend *bridge = opaque;
    for (uint32_t index = 0; index < length; index++) {
        bridge->incoming[bridge->received++] = bytes[index];
        if (bridge->received < sizeof(HvSuspendMessage)) continue;
        HvSuspendMessage message;
        memcpy(&message, bridge->incoming, sizeof message);
        if (message.magic != HV_SUSPEND_MAGIC) {
            memmove(bridge->incoming, bridge->incoming + 1, --bridge->received);
            continue;
        }
        bridge->received = 0;
        if (message.operation == HV_SUSPEND_HELLO) {
            bridge->connected = 1;
        } else if (bridge->state == HV_GUEST_PREPARING && message.request == bridge->sequence) {
            if (message.operation == HV_SUSPEND_READY) bridge->state = HV_GUEST_PREPARED;
            else if (message.operation == HV_SUSPEND_ERROR) {
                bridge->error = message.error;
                bridge->state = HV_GUEST_FAILED;
            }
        } else if (bridge->state == HV_GUEST_RESUMING && message.request == 0) {
            if (message.operation == HV_SUSPEND_RUNNING) bridge->state = HV_GUEST_IDLE;
            else if (message.operation == HV_SUSPEND_ERROR) {
                bridge->error = message.error;
                bridge->state = HV_GUEST_RESUME_FAILED;
            }
        }
    }
}

static void disconnected(void *opaque) {
    HvGuestSuspend *bridge = opaque;
    bridge->connected = 0;
    bridge->received = 0;
    if (bridge->state == HV_GUEST_PREPARING || bridge->state == HV_GUEST_RESUMING) {
        bridge->error = ENOTCONN;
        bridge->state = bridge->state == HV_GUEST_PREPARING ? HV_GUEST_FAILED : HV_GUEST_RESUME_FAILED;
    }
}

void hv_guest_suspend_init(HvGuestSuspend *bridge, HvVirtioSerial *serial) {
    memset(bridge, 0, sizeof *bridge);
    bridge->serial = serial;
    serial->receive = receive;
    serial->disconnected = disconnected;
    serial->opaque = bridge;
}

int hv_guest_suspend_prepare(HvGuestSuspend *bridge, uint64_t now) {
    if (bridge->state != HV_GUEST_IDLE || !bridge->connected || !bridge->serial->guest_open) return -1;
    if (!++bridge->sequence) ++bridge->sequence;
    queue(bridge, HV_SUSPEND_PREPARE, bridge->sequence, now);
    bridge->state = HV_GUEST_PREPARING;
    return 0;
}

void hv_guest_suspend_continue(HvGuestSuspend *bridge, uint64_t now) {
    queue(bridge, HV_SUSPEND_CONTINUE, 0, now);
    bridge->state = HV_GUEST_RESUMING;
}

void hv_guest_suspend_poll(HvGuestSuspend *bridge, uint64_t now) {
    if (bridge->state != HV_GUEST_PREPARING && bridge->state != HV_GUEST_RESUMING) return;
    if (now >= bridge->deadline) {
        bridge->error = ETIMEDOUT;
        bridge->state = bridge->state == HV_GUEST_PREPARING ? HV_GUEST_FAILED : HV_GUEST_RESUME_FAILED;
        return;
    }
    if (bridge->sent < sizeof bridge->outgoing) {
        const uint8_t *bytes = (const uint8_t *)&bridge->outgoing;
        bridge->sent += hv_virtio_serial_send(bridge->serial, bytes + bridge->sent,
            sizeof bridge->outgoing - bridge->sent);
    }
}
