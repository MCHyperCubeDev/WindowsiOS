#include "machine.h"
#include "pcie.h"
#include "virtio_serial.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DESC_NEXT 1
#define DESC_WRITE 2
#define NOTIFY 0x3000
#define NOTIFY_MULT 4

typedef struct {
    uint32_t id;
    uint16_t event;
    uint16_t value;
} __attribute__((packed)) SerialControl;

static int check(int condition, const char *name) {
    printf("%s: %s\n", condition ? "PASS" : "FAIL", name);
    return !condition;
}

static void setup_queue(HvVirtq *q, uint64_t desc, uint64_t avail, uint64_t used, uint16_t vector) {
    memset(q, 0, sizeof *q);
    q->size = 8;
    q->enabled = 1;
    q->desc = desc;
    q->avail = avail;
    q->used = used;
    q->msix_vector = vector;
}

static void add_queue_buffer(HvMachine *machine, HvVirtq *q, uint16_t head,
                             uint64_t address, uint32_t length, int writable) {
    uint8_t *desc = hv_phys_ptr(machine, q->desc + 16u * head, 16);
    uint8_t *avail = hv_phys_ptr(machine, q->avail, 4 + 2u * q->size);
    uint16_t flags = writable ? DESC_WRITE : 0;
    uint16_t next = 0;
    uint16_t index = 0;
    memcpy(desc, &address, 8);
    memcpy(desc + 8, &length, 4);
    memcpy(desc + 12, &flags, 2);
    memcpy(desc + 14, &next, 2);
    memcpy(&index, avail + 2, sizeof index);
    memcpy(avail + 4 + 2u * (index % q->size), &head, 2);
    index++;
    memcpy(avail + 2, &index, 2);
}

static void queue_control(HvMachine *machine, HvVirtioSerial *serial,
                          uint32_t id, uint16_t event, uint16_t value) {
    SerialControl control = {id, event, value};
    uint16_t index = 0;
    memcpy(&index, hv_phys_ptr(machine, serial->vio.q[3].avail + 2, 2), 2);
    uint16_t head = index % serial->vio.q[3].size;
    uint64_t buffer = 0x11000 + 16u * head;
    memcpy(hv_phys_ptr(machine, buffer, sizeof control), &control, sizeof control);
    add_queue_buffer(machine, &serial->vio.q[3], head, buffer, sizeof control, 0);
}

static void notify_queue(HvVirtioSerial *serial, int queue) {
    serial->vio.pci.bar_write(&serial->vio.pci, 4, NOTIFY + NOTIFY_MULT * queue, queue, 2);
}

static uint16_t used_index(HvMachine *machine, HvVirtq *q) {
    uint16_t index = 0;
    memcpy(&index, hv_phys_ptr(machine, q->used + 2, 2), sizeof index);
    return index;
}

static uint32_t used_length(HvMachine *machine, HvVirtq *queue, uint16_t index) {
    uint32_t length = 0;
    memcpy(&length, hv_phys_ptr(machine, queue->used + 8 + 8u * (index % queue->size), 4), 4);
    return length;
}

typedef struct {
    uint8_t bytes[12288];
    uint32_t length, disconnects;
} SerialCapture;

static void disconnected(void *opaque) {
    SerialCapture *received = opaque;
    received->disconnects++;
}

static void capture(void *opaque, const uint8_t *bytes, uint32_t length) {
    SerialCapture *received = opaque;
    if (received->length <= sizeof received->bytes &&
        length <= sizeof received->bytes - received->length)
        memcpy(received->bytes + received->length, bytes, length);
    received->length += length;
}

int test_virtio_serial(HvMachine *machine) {
    HvPcie bus = {.m = machine};
    HvVirtioSerial *serial = hv_virtio_serial_create(machine, &bus);
    if (!serial) return check(0, "VirtIO serial device creates");

    int failed = 0;
    uint32_t max_ports = 0;
    memcpy(&max_ports, serial->vio.config + 4, sizeof max_ports);
    failed += check(serial->vio.pci.config[2] == 0x43 &&
        serial->vio.pci.config[3] == 0x10 && serial->vio.nq == 6 &&
        serial->vio.pci.msix_nvec == 2 && max_ports == 2 &&
        serial->vio.pci.bar_size[4] == 0x8000 &&
        (serial->vio.features & (1ull << 1)) != 0,
        "VirtIO serial exposes the modern multiport PCI contract");

    memset(hv_phys_ptr(machine, 0x10000, 0x1000), 0, 0x1000);
    memset(hv_phys_ptr(machine, 0x11000, 0x2000), 0, 0x2000);
    setup_queue(&serial->vio.q[2], 0x10000, 0x10100, 0x10200, 0);
    setup_queue(&serial->vio.q[3], 0x10300, 0x10400, 0x10500, 1);
    setup_queue(&serial->vio.q[4], 0x10600, 0x10700, 0x10800, 1);
    setup_queue(&serial->vio.q[5], 0x10900, 0x10a00, 0x10b00, 1);
    serial->vio.status = 0x0f;
    serial->vio.driver_features = serial->vio.features;
    serial->vio.pci.config[serial->vio.pci.msix_cap + 3] |= 0x80;

    add_queue_buffer(machine, &serial->vio.q[2], 0, 0x12000, 64, 1);
    notify_queue(serial, 2);
    failed += check(used_index(machine, &serial->vio.q[2]) == 0 &&
        serial->vio.q[2].last_avail == 0,
        "control receive notification preserves buffers until an event is pending");
    queue_control(machine, serial, 0, 0, 1);
    notify_queue(serial, 3);

    SerialControl add = {0};
    memcpy(&add, hv_phys_ptr(machine, 0x12000, sizeof add), sizeof add);
    int add_ok = serial->device_ready && serial->port_added &&
        add.id == 1 && add.event == 1 && add.value == 1 &&
        (serial->vio.pci.msix_pba & 3) == 3 && !serial->vio.isr &&
        used_index(machine, &serial->vio.q[2]) == 1 &&
        used_index(machine, &serial->vio.q[3]) == 1;
    if (!add_ok) {
        fprintf(stderr,
                "serial port-add mismatch: ready=%u added=%u id=%u event=%u value=%u rx_used=%u tx_used=%u\n",
                serial->device_ready, serial->port_added, add.id, add.event, add.value,
                used_index(machine, &serial->vio.q[2]), used_index(machine, &serial->vio.q[3]));
    }
    failed += check(add_ok,
        "device-ready posts port-add and completes both control rings");

    add_queue_buffer(machine, &serial->vio.q[2], 1, 0x12040, 64, 1);
    add_queue_buffer(machine, &serial->vio.q[2], 2, 0x12080, 64, 1);
    queue_control(machine, serial, 1, 3, 1);
    notify_queue(serial, 3);

    SerialControl name = {0}, open = {0};
    memcpy(&name, hv_phys_ptr(machine, 0x12040, sizeof name), sizeof name);
    memcpy(&open, hv_phys_ptr(machine, 0x12080, sizeof open), sizeof open);
    char port_name[32] = {0};
    memcpy(port_name, hv_phys_ptr(machine, 0x12048, sizeof port_name - 1), sizeof port_name - 1);
    int ready_ok = serial->port_ready && serial->port_name_sent && serial->host_open_sent &&
        name.id == 1 && name.event == 7 && name.value == 1 && !strcmp(port_name, "AndroidTools") &&
        open.id == 1 && open.event == 6 && open.value == 1;
    if (!ready_ok) {
        fprintf(stderr,
                "serial port-ready mismatch: ready=%u named=%u opened=%u "
                "name=(%u,%u,%u,%s) open=(%u,%u,%u)\n",
                serial->port_ready, serial->port_name_sent, serial->host_open_sent,
                name.id, name.event, name.value, port_name, open.id, open.event, open.value);
    }
    failed += check(ready_ok,
        "port-ready posts the name and host-open events in order");

    queue_control(machine, serial, 1, 6, 1);
    notify_queue(serial, 3);
    add_queue_buffer(machine, &serial->vio.q[4], 0, 0x12100, 64, 1);
    notify_queue(serial, 4);
    failed += check(!used_index(machine, &serial->vio.q[4]) &&
        !serial->vio.q[4].last_avail,
        "data receive notification preserves guest buffers until host sends");
    const char message[] = "serial-data";
    uint32_t sent = hv_virtio_serial_send(serial, message, sizeof message);
    char guest_received[sizeof message] = {0};
    memcpy(guest_received, hv_phys_ptr(machine, 0x12100, sizeof guest_received), sizeof guest_received);
    failed += check(serial->guest_open && sent == sizeof message &&
        !memcmp(guest_received, message, sizeof message) &&
        used_index(machine, &serial->vio.q[4]) == 1,
        "guest port-open enables host-to-guest data");

    add_queue_buffer(machine, &serial->vio.q[4], 1, 0x12140, 3, 1);
    add_queue_buffer(machine, &serial->vio.q[4], 2, 0x12180, 64, 1);
    uint32_t first = hv_virtio_serial_send(serial, message, sizeof message);
    uint32_t second = hv_virtio_serial_send(serial, message + first, sizeof message - first);
    failed += check(first == 3 && second == sizeof message - 3 &&
        used_length(machine, &serial->vio.q[4], 1) == 3 &&
        used_length(machine, &serial->vio.q[4], 2) == sizeof message - 3 &&
        !memcmp(hv_phys_ptr(machine, 0x12140, 3), message, 3) &&
        !memcmp(hv_phys_ptr(machine, 0x12180, second), message + first, second) &&
        serial->tx_bytes == 2 * sizeof message,
        "host send reports partial progress across guest buffers without duplicating bytes");

    SerialCapture received = {0};
    serial->receive = capture;
    serial->disconnected = disconnected;
    serial->opaque = &received;
    static uint8_t payload[12288];
    if (hv_machine_add_ram(machine, 0x90000, sizeof payload, payload, 0)) {
        free(serial);
        return failed + 1;
    }
    for (uint32_t index = 0; index < sizeof payload; index++)
        payload[index] = (uint8_t)(index * 37u + index / 257u);
    add_queue_buffer(machine, &serial->vio.q[5], 0, 0x90000, sizeof payload, 0);
    notify_queue(serial, 5);
    failed += check(received.length == sizeof payload &&
        !memcmp(received.bytes, payload, sizeof payload) && serial->rx_bytes == sizeof payload &&
        used_index(machine, &serial->vio.q[5]) == 1 &&
        used_length(machine, &serial->vio.q[5], 0) == 0,
        "guest writes larger than 4 KiB arrive intact and complete once");

    add_queue_buffer(machine, &serial->vio.q[5], 1, 0x90000, 4093, 0);
    add_queue_buffer(machine, &serial->vio.q[5], 2, 0x90000 + 4093, 37, 1);
    add_queue_buffer(machine, &serial->vio.q[5], 3, 0x90000 + 4130, 8158, 0);
    uint8_t *descriptor = hv_phys_ptr(machine, serial->vio.q[5].desc + 16, 48);
    uint16_t flags = DESC_NEXT, next = 2;
    memcpy(descriptor + 12, &flags, 2);
    memcpy(descriptor + 14, &next, 2);
    flags = DESC_NEXT | DESC_WRITE;
    next = 3;
    memcpy(descriptor + 28, &flags, 2);
    memcpy(descriptor + 30, &next, 2);
    uint8_t *avail = hv_phys_ptr(machine, serial->vio.q[5].avail, 4);
    uint16_t avail_index = 2;
    memcpy(avail + 2, &avail_index, 2);
    received.length = 0;
    notify_queue(serial, 5);
    failed += check(received.length == sizeof payload - 37 &&
        !memcmp(received.bytes, payload, 4093) &&
        !memcmp(received.bytes + 4093, payload + 4130, 8158) &&
        used_index(machine, &serial->vio.q[5]) == 2,
        "chained guest writes stream across segments and skip writable descriptors");

    add_queue_buffer(machine, &serial->vio.q[5], 4, 0x90000, 8, 0);
    descriptor = hv_phys_ptr(machine, serial->vio.q[5].desc + 16u * 4, 16);
    flags = DESC_NEXT;
    next = serial->vio.q[5].size;
    memcpy(descriptor + 12, &flags, 2);
    memcpy(descriptor + 14, &next, 2);
    add_queue_buffer(machine, &serial->vio.q[5], 5, 0x90000, 16, 0);
    received.length = 0;
    notify_queue(serial, 5);
    failed += check(received.length == 16 && !memcmp(received.bytes, payload, 16) &&
        used_index(machine, &serial->vio.q[5]) == 4 &&
        !serial->vio.q[5].out[4] && !serial->vio.q[5].out[5],
        "broken guest descriptor completes once and does not stall the following write");

    queue_control(machine, serial, 1, 6, 0);
    notify_queue(serial, 3);
    add_queue_buffer(machine, &serial->vio.q[4], 3, 0x12200, 64, 1);
    failed += check(received.disconnects == 1 && !hv_virtio_serial_send(serial, message, sizeof message) &&
        used_index(machine, &serial->vio.q[4]) == 3,
        "guest close stops host writes without consuming receive buffers");
    queue_control(machine, serial, 1, 6, 1);
    notify_queue(serial, 3);
    failed += check(hv_virtio_serial_send(serial, message, sizeof message) == sizeof message,
        "guest reopen resumes host writes using the original receive buffer");

    add_queue_buffer(machine, &serial->vio.q[4], 4, 0x12340, 0, 1);
    add_queue_buffer(machine, &serial->vio.q[4], 5, 0x12340, 64, 0);
    add_queue_buffer(machine, &serial->vio.q[4], 6, 0x12340, 3, 1);
    add_queue_buffer(machine, &serial->vio.q[4], 7, UINT64_MAX - 1, 4, 1);
    descriptor = hv_phys_ptr(machine, serial->vio.q[4].desc + 16u * 6, 16);
    flags = DESC_NEXT | DESC_WRITE;
    next = 7;
    memcpy(descriptor + 12, &flags, 2);
    memcpy(descriptor + 14, &next, 2);
    avail = hv_phys_ptr(machine, serial->vio.q[4].avail, 4);
    avail_index = 7;
    memcpy(avail + 2, &avail_index, 2);
    failed += check(!hv_virtio_serial_send(serial, NULL, sizeof message) &&
        used_index(machine, &serial->vio.q[4]) == 4,
        "null host data does not consume guest buffers");
    first = hv_virtio_serial_send(serial, message, sizeof message);
    failed += check(first == 3 && used_index(machine, &serial->vio.q[4]) == 7 &&
        used_length(machine, &serial->vio.q[4], 4) == 0 &&
        used_length(machine, &serial->vio.q[4], 5) == 0 &&
        used_length(machine, &serial->vio.q[4], 6) == 3 &&
        !memcmp(hv_phys_ptr(machine, 0x12340, 3), message, 3),
        "empty and read-only receive buffers are skipped and partial mapped writes report exact progress");
    add_queue_buffer(machine, &serial->vio.q[4], 7, 0x12380, 64, 1);
    second = hv_virtio_serial_send(serial, message + first, sizeof message - first);
    failed += check(second == sizeof message - 3 &&
        !memcmp(hv_phys_ptr(machine, 0x12380, second), message + first, second) &&
        serial->vio.q[4].last_avail == 8 && used_index(machine, &serial->vio.q[4]) == 8,
        "receive ring wraps and retries only the unsent tail after a partial mapping");

    queue_control(machine, serial, UINT32_MAX, 0, 0);
    notify_queue(serial, 3);
    failed += check(!serial->device_ready && !serial->port_added && !serial->port_ready &&
        !serial->port_name_sent && !serial->host_open_sent && !serial->guest_open &&
        received.disconnects == 2 &&
        !hv_virtio_serial_send(serial, message, sizeof message),
        "device-ready failure invalidates the previous handshake");

    queue_control(machine, serial, 1, 3, 1);
    queue_control(machine, serial, 1, 6, 1);
    notify_queue(serial, 3);
    failed += check(!serial->port_ready && !serial->guest_open,
        "out-of-order port events cannot reopen an unready device");

    queue_control(machine, serial, UINT32_MAX, 0, 1);
    notify_queue(serial, 3);
    failed += check(serial->device_ready && !serial->port_added,
        "port-add remains pending while the guest control receive ring is empty");
    add_queue_buffer(machine, &serial->vio.q[2], 3, 0x12240, 64, 1);
    notify_queue(serial, 2);
    memcpy(&add, hv_phys_ptr(machine, 0x12240, sizeof add), sizeof add);
    failed += check(serial->port_added && add.event == 1 && add.id == 1 &&
        used_index(machine, &serial->vio.q[2]) == 4,
        "replenishing the control receive ring retries a pending port-add");
    add_queue_buffer(machine, &serial->vio.q[2], 4, 0x12280, 4, 1);
    add_queue_buffer(machine, &serial->vio.q[2], 5, 0x122c0, 64, 1);
    queue_control(machine, serial, 1, 3, 1);
    notify_queue(serial, 3);
    memcpy(&name, hv_phys_ptr(machine, 0x122c0, sizeof name), sizeof name);
    failed += check(serial->port_name_sent && !serial->host_open_sent &&
        name.event == 7 && name.id == 1 &&
        used_length(machine, &serial->vio.q[2], 4) == 0,
        "short control buffers are returned and the same event uses the next buffer");
    add_queue_buffer(machine, &serial->vio.q[2], 6, 0x12300, 64, 1);
    notify_queue(serial, 2);
    failed += check(serial->host_open_sent && used_index(machine, &serial->vio.q[2]) == 7,
        "host-open retries when its receive buffer arrives later");

    queue_control(machine, serial, 1, 6, 1);
    notify_queue(serial, 3);
    queue_control(machine, serial, 1, 3, 0);
    notify_queue(serial, 3);
    failed += check(!serial->port_ready && !serial->guest_open &&
        !serial->port_name_sent && !serial->host_open_sent && received.disconnects == 3,
        "port-ready failure clears port state for a later reinitialization");

    add_queue_buffer(machine, &serial->vio.q[2], 7, 0x123c0, 64, 1);
    add_queue_buffer(machine, &serial->vio.q[2], 0, 0x12000, 64, 1);
    queue_control(machine, serial, 1, 3, 1);
    notify_queue(serial, 3);
    queue_control(machine, serial, 1, 6, 1);
    notify_queue(serial, 3);
    serial->vio.pci.bar_write(&serial->vio.pci, 4, 0x14, 0, 1);
    failed += check(!serial->device_ready && !serial->port_added && !serial->port_ready &&
        !serial->port_name_sent && !serial->host_open_sent && !serial->guest_open &&
        received.disconnects == 4 && serial->receive == capture && serial->opaque == &received,
        "VirtIO reset disconnects the open port and preserves host callbacks");

    memset(hv_phys_ptr(machine, 0x10000, 0x1000), 0, 0x1000);
    setup_queue(&serial->vio.q[2], 0x10000, 0x10100, 0x10200, 0);
    setup_queue(&serial->vio.q[3], 0x10300, 0x10400, 0x10500, 1);
    serial->vio.status = 0x0f;
    add_queue_buffer(machine, &serial->vio.q[2], 0, 0x12000, 64, 1);
    queue_control(machine, serial, UINT32_MAX, 0, 1);
    notify_queue(serial, 3);
    failed += check(!serial->device_ready && !serial->vio.q[3].last_avail &&
        !used_index(machine, &serial->vio.q[2]),
        "multiport control queues require negotiated multiport support");
    serial->vio.driver_features = serial->vio.features;
    serial->vio.status |= 0x80;
    notify_queue(serial, 3);
    failed += check(!serial->device_ready && !serial->vio.q[3].last_avail,
        "failed devices leave queued control messages untouched");
    serial->vio.status = 0x0f;
    serial->vio.q[2].enabled = 0;
    notify_queue(serial, 3);
    failed += check(serial->device_ready && !serial->port_added &&
        !serial->vio.q[2].last_avail,
        "disabled control receive queues retain pending port announcements");
    serial->vio.q[2].enabled = 1;
    serial->vio.pci.msix_pba = 0;
    serial->vio.pci.config[serial->vio.pci.msix_cap + 3] &= ~0x80;
    notify_queue(serial, 2);
    failed += check(serial->port_added && serial->vio.isr == 1 &&
        used_index(machine, &serial->vio.q[2]) == 1,
        "control queue completion also works with legacy INTx interrupts");
    serial->vio.pci.bar_read(&serial->vio.pci, 4, 0x1000, 1);
    failed += check(!serial->vio.isr && !serial->vio.pci.intx,
        "reading the ISR acknowledges and clears the INTx interrupt");
    serial->vio.pci.bar_write(&serial->vio.pci, 4, NOTIFY + (1ull << 32) * NOTIFY_MULT, 0, 2);
    failed += check(used_index(machine, &serial->vio.q[2]) == 1,
        "out-of-range queue notification cannot wrap into a valid queue");

    free(serial);
    return failed;
}
