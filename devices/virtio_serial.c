#include "virtio_serial.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FEATURE_MULTIPORT (1ull << 1)
#define DATA_RXQ 4
#define DATA_TXQ 5
#define CONTROL_RXQ 2
#define CONTROL_TXQ 3
#define PORT_ID 1

#define DEVICE_READY 0
#define PORT_ADD 1
#define PORT_READY 3
#define PORT_OPEN 6
#define PORT_NAME 7

typedef struct {
    uint32_t id;
    uint16_t event;
    uint16_t value;
} __attribute__((packed)) SerialControl;

static int active(const HvVirtio *v) {
    return (v->status & 0xc4) == 4 && (v->driver_features & FEATURE_MULTIPORT);
}

static void close_port(HvVirtioSerial *s) {
    int was_open = s->guest_open;
    s->guest_open = 0;
    if (was_open && s->disconnected) s->disconnected(s->opaque);
}

static void reset_serial(HvVirtio *v) {
    HvVirtioSerial *s = v->dev;
    if (!s) return;
    close_port(s);
    s->device_ready = 0;
    s->port_added = 0;
    s->port_ready = 0;
    s->port_name_sent = 0;
    s->host_open_sent = 0;
}

static int send_control(HvVirtioSerial *s, uint32_t id, uint16_t event,
                        uint16_t value, const char *name) {
    HvVirtio *v = &s->vio;
    if (!v->q[CONTROL_RXQ].enabled) return 0;
    SerialControl control = {id, event, value};
    uint32_t name_len = name ? (uint32_t)strlen(name) + 1 : 0;
    uint32_t len = sizeof control + name_len;
    for (unsigned attempt = 0; attempt < v->q[CONTROL_RXQ].size; attempt++) {
        HvVirtqElem e;
        int result = hv_virtq_pop(v, CONTROL_RXQ, &e);
        if (!result) return 0;
        int sent = result > 0 && hv_virtq_writable(&e) >= len &&
            hv_virtq_write(v, &e, 0, &control, sizeof control) == sizeof control &&
            (!name_len || hv_virtq_write(v, &e, sizeof control, name, name_len) == name_len);
        hv_virtq_push(v, CONTROL_RXQ, &e, sent ? len : 0);
        hv_virtio_queue_interrupt(v, CONTROL_RXQ);
        if (!sent) continue;
        fprintf(stderr, "virtio-serial: control id=%u event=%u value=%u%s%s\n",
                id, event, value, name ? " name=" : "", name ? name : "");
        return 1;
    }
    return 0;
}

static void pump_control(HvVirtioSerial *s) {
    if (!s->device_ready) return;
    if (!s->port_added) {
        if (!send_control(s, PORT_ID, PORT_ADD, 1, NULL)) return;
        s->port_added = 1;
    }
    if (!s->port_ready) return;
    if (!s->port_name_sent) {
        if (!send_control(s, PORT_ID, PORT_NAME, 1, "AndroidTools")) return;
        s->port_name_sent = 1;
    }
    if (!s->host_open_sent && send_control(s, PORT_ID, PORT_OPEN, 1, NULL)) {
        s->host_open_sent = 1;
        fprintf(stderr, "virtio-serial: AndroidTools port ready\n");
    }
}

static void receive_data(HvVirtioSerial *s, const HvVirtqElem *element) {
    for (int index = 0; index < element->nseg; index++) {
        const HvVirtqSeg *segment = &element->seg[index];
        if (segment->write) continue;
        for (uint32_t offset = 0; offset < segment->len;) {
            uint32_t length = segment->len - offset;
            if (length > 4096) length = 4096;
            if (segment->addr > UINT64_MAX - offset) return;
            const uint8_t *bytes = hv_phys_ptr(s->vio.m, segment->addr + offset, length);
            if (!bytes) return;
            s->rx_bytes += length;
            if (s->receive) s->receive(s->opaque, bytes, length);
            offset += length;
        }
    }
}

static void notify(HvVirtio *v, int q) {
    HvVirtioSerial *s = v->dev;
    if (!active(v)) return;
    if (q == CONTROL_RXQ) {
        pump_control(s);
        return;
    }
    if (q != CONTROL_TXQ && q != DATA_TXQ) return;
    int completed = 0;
    for (unsigned attempt = 0; attempt < v->q[q].size; attempt++) {
        HvVirtqElem e;
        int result = hv_virtq_pop(v, q, &e);
        if (!result) break;
        if (result > 0 && q == CONTROL_TXQ) {
            SerialControl control;
            uint32_t len = hv_virtq_read(v, &e, 0, &control, sizeof control);
            if (len == sizeof control) {
                fprintf(stderr, "virtio-serial: guest control id=%u event=%u value=%u\n",
                        control.id, control.event, control.value);
                if (control.event == DEVICE_READY && control.value <= 1) {
                    reset_serial(v);
                    s->device_ready = control.value;
                } else if (s->device_ready && s->port_added &&
                           control.id == PORT_ID && control.event == PORT_READY &&
                           control.value <= 1) {
                    s->port_ready = control.value != 0;
                    if (!s->port_ready) {
                        close_port(s);
                        s->port_name_sent = 0;
                        s->host_open_sent = 0;
                    }
                } else if (s->port_ready && control.id == PORT_ID &&
                           control.event == PORT_OPEN && control.value <= 1) {
                    if (!control.value) close_port(s);
                    s->guest_open = control.value != 0;
                }
            }
        } else if (result > 0 && q == DATA_TXQ && s->guest_open) {
            receive_data(s, &e);
        }
        hv_virtq_push(v, q, &e, 0);
        completed = 1;
    }
    if (completed) hv_virtio_queue_interrupt(v, q);
    if (q == CONTROL_TXQ) pump_control(s);
}

HvVirtioSerial *hv_virtio_serial_create(HvMachine *m, HvPcie *bus) {
    HvVirtioSerial *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    hv_virtio_init(&s->vio, m, 3, 0x078000, 6, FEATURE_MULTIPORT);
    s->vio.pci.config[0x2e] = 0x00;
    s->vio.pci.config[0x2f] = 0x11;
    uint16_t cols = 80, rows = 24;
    uint32_t max_ports = 2;
    memcpy(s->vio.config, &cols, sizeof cols);
    memcpy(s->vio.config + 2, &rows, sizeof rows);
    memcpy(s->vio.config + 4, &max_ports, sizeof max_ports);
    s->vio.config_len = 8;
    s->vio.dev = s;
    s->vio.notify = notify;
    s->vio.reset = reset_serial;
    hv_pci_add_bar(&s->vio.pci, 4, 0x8000, 1);
    hv_pci_add_msix(&s->vio.pci, 0xa0, 4, 0x4000, 0x5000, 2);
    if (hv_pcie_attach(bus, &s->vio.pci) < 0) {
        free(s);
        return NULL;
    }
    fprintf(stderr, "virtio-serial: vioser device created\n");
    return s;
}

uint32_t hv_virtio_serial_send(HvVirtioSerial *s, const void *data, uint32_t len) {
    if (!s || !data || !len || !active(&s->vio) ||
        !s->device_ready || !s->port_ready || !s->host_open_sent || !s->guest_open ||
        !s->vio.q[DATA_RXQ].enabled)
        return 0;
    for (unsigned attempt = 0; attempt < s->vio.q[DATA_RXQ].size; attempt++) {
        HvVirtqElem e;
        int result = hv_virtq_pop(&s->vio, DATA_RXQ, &e);
        if (!result) return 0;
        uint32_t written = result > 0 ? hv_virtq_write(&s->vio, &e, 0, data, len) : 0;
        hv_virtq_push(&s->vio, DATA_RXQ, &e, written);
        hv_virtio_queue_interrupt(&s->vio, DATA_RXQ);
        s->tx_bytes += written;
        if (written) return written;
    }
    return 0;
}
