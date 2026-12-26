#include "guest_suspend.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static uint8_t sent[sizeof(HvSuspendMessage)];
static unsigned sent_bytes, maximum_write;

uint32_t hv_virtio_serial_send(HvVirtioSerial *serial, const void *data, uint32_t length) {
    (void)serial;
    if (length > maximum_write) length = maximum_write;
    assert(sent_bytes + length <= sizeof sent);
    memcpy(sent + sent_bytes, data, length);
    sent_bytes += length;
    return length;
}

static void reply(HvVirtioSerial *serial, uint32_t operation, uint32_t request, uint32_t error) {
    HvSuspendMessage message = {HV_SUSPEND_MAGIC, operation, request, error};
    const uint8_t *bytes = (const uint8_t *)&message;
    for (unsigned index = 0; index < sizeof message; index++) serial->receive(serial->opaque, bytes + index, 1);
}

int test_guest_suspend(void) {
    HvVirtioSerial serial = {.guest_open=1};
    HvGuestSuspend bridge;
    hv_guest_suspend_init(&bridge, &serial);
    assert(hv_guest_suspend_prepare(&bridge, 0) == -1);
    uint8_t junk[19] = {0};
    serial.receive(serial.opaque, junk, sizeof junk);
    reply(&serial, HV_SUSPEND_HELLO, 0, 0);
    assert(!hv_guest_suspend_prepare(&bridge, 10));
    maximum_write = 0;
    hv_guest_suspend_poll(&bridge, 10);
    assert(!bridge.sent && bridge.state == HV_GUEST_PREPARING);
    maximum_write = 3;
    for (unsigned count = 0; count < 6; count++) hv_guest_suspend_poll(&bridge, 11);
    HvSuspendMessage message;
    memcpy(&message, sent, sizeof message);
    assert(message.magic == HV_SUSPEND_MAGIC && message.operation == HV_SUSPEND_PREPARE &&
        message.request == bridge.sequence && sent_bytes == sizeof message);
    reply(&serial, HV_SUSPEND_READY, bridge.sequence + 1, 0);
    assert(bridge.state == HV_GUEST_PREPARING);
    reply(&serial, HV_SUSPEND_READY, bridge.sequence, 0);
    assert(bridge.state == HV_GUEST_PREPARED);
    assert(hv_guest_suspend_prepare(&bridge, 20) == -1);
    hv_guest_suspend_continue(&bridge, 20);
    sent_bytes = 0;
    maximum_write = sizeof sent;
    hv_guest_suspend_poll(&bridge, 20);
    memcpy(&message, sent, sizeof message);
    assert(message.operation == HV_SUSPEND_CONTINUE && !message.request);
    reply(&serial, HV_SUSPEND_RUNNING, 99, 0);
    assert(bridge.state == HV_GUEST_RESUMING);
    reply(&serial, HV_SUSPEND_RUNNING, 0, 0);
    assert(bridge.state == HV_GUEST_IDLE);
    assert(!hv_guest_suspend_prepare(&bridge, 30));
    reply(&serial, HV_SUSPEND_ERROR, bridge.sequence, 42);
    assert(bridge.state == HV_GUEST_FAILED && bridge.error == 42);
    hv_guest_suspend_continue(&bridge, 40);
    hv_guest_suspend_poll(&bridge, 40 + 30ull * 24000000);
    assert(bridge.state == HV_GUEST_RESUME_FAILED && bridge.error == ETIMEDOUT);
    hv_guest_suspend_init(&bridge, &serial);
    hv_guest_suspend_continue(&bridge, 50);
    reply(&serial, HV_SUSPEND_RUNNING, 0, 0);
    assert(bridge.state == HV_GUEST_IDLE);
    reply(&serial, HV_SUSPEND_HELLO, 0, 0);
    assert(!hv_guest_suspend_prepare(&bridge, 60));
    hv_guest_suspend_poll(&bridge, 60 + 30ull * 24000000);
    assert(bridge.state == HV_GUEST_FAILED && bridge.error == ETIMEDOUT);
    hv_guest_suspend_init(&bridge, &serial);
    reply(&serial, HV_SUSPEND_HELLO, 0, 0);
    assert(!hv_guest_suspend_prepare(&bridge, 70));
    serial.receive(serial.opaque, junk, 5);
    assert(bridge.received == 5);
    serial.disconnected(serial.opaque);
    assert(!bridge.connected && !bridge.received && bridge.state == HV_GUEST_FAILED &&
        bridge.error == ENOTCONN);
    hv_guest_suspend_init(&bridge, &serial);
    assert(hv_guest_suspend_prepare(&bridge, 80) == -1);
    hv_guest_suspend_continue(&bridge, 80);
    serial.disconnected(serial.opaque);
    assert(bridge.state == HV_GUEST_RESUME_FAILED && bridge.error == ENOTCONN);
    hv_guest_suspend_init(&bridge, &serial);
    reply(&serial, HV_SUSPEND_HELLO, 0, 0);
    assert(!hv_guest_suspend_prepare(&bridge, 90));
    puts("PASS: serial GPU suspend handshake, partial I/O, stale replies, errors, timeout, disconnect and fresh-host continue");
    return 0;
}
