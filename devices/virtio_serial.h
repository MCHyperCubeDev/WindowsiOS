#ifndef HENGEVM_VIRTIO_SERIAL_H
#define HENGEVM_VIRTIO_SERIAL_H

#include <stdint.h>

#include "virtio.h"

/* Port 1 is exposed by vioser.sys as the AndroidTools DOS device.
   Queues 0/1 are reserved for the unadvertised port 0. */
typedef struct HvVirtioSerial {
    HvVirtio vio;
    void (*receive)(void *opaque, const uint8_t *data, uint32_t len);
    void (*disconnected)(void *opaque);
    void *opaque;
    uint8_t device_ready, port_added, port_ready, port_name_sent;
    uint8_t host_open_sent, guest_open;
    uint64_t rx_bytes, tx_bytes;
} HvVirtioSerial;

HvVirtioSerial *hv_virtio_serial_create(HvMachine *m, HvPcie *bus);

/* Returns bytes sent, which may be less than len. The caller retries the
   remaining bytes when the guest posts more receive buffers. */
uint32_t hv_virtio_serial_send(HvVirtioSerial *s, const void *data, uint32_t len);

#endif
