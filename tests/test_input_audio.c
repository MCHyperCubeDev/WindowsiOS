#include "hda.h"
#include "xhci.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int check(int condition, const char *name) {
    printf("%s: input/audio %s\n", condition ? "PASS" : "FAIL", name);
    return !condition;
}

static int host_control_stub(void *opaque, uint8_t request_type, uint8_t request,
                             uint16_t value, uint16_t index, uint8_t *data, uint16_t length) {
    (void)opaque; (void)request_type; (void)request; (void)value; (void)index; (void)data;
    return (int)length;
}

typedef struct HostBulkCapture {
    unsigned calls, length;
    uint8_t endpoint, data[8192];
} HostBulkCapture;

static int host_bulk_stub(void *opaque, uint8_t endpoint, const uint8_t *data, uint16_t length) {
    HostBulkCapture *capture = opaque;
    if (length > sizeof capture->data - capture->length) return -1;
    memcpy(capture->data + capture->length, data, length);
    capture->endpoint = endpoint;
    capture->length += length;
    capture->calls++;
    return (int)length;
}

int test_input_audio(HvMachine *machine) {
    int failed = 0;
    static _Alignas(16384) uint8_t ram[16384];
    if (hv_machine_add_ram(machine, 0x50000, sizeof ram, ram, 0)) return 1;
    HvXhci keys = {.m = machine};
    pthread_mutex_init(&keys.mu, NULL);
    for (unsigned i = 0; i < HV_XHCI_REPORTS + 4; i++) hv_xhci_key(&keys, 0xe0, 1);
    hv_xhci_key(&keys, 0xe0, 0);
    failed += check(keys.rtail - keys.rhead == HV_XHCI_REPORTS &&
        keys.reports[(keys.rtail - 1) % HV_XHCI_REPORTS][0] == 0,
        "a full HID ring retains the final key release");
    hv_xhci_key(&keys, 0xe3, 1);
    hv_xhci_key(&keys, 4, 1);
    hv_xhci_release_keys(&keys);
    failed += check(keys.rtail - keys.rhead == 1 &&
        !memcmp(keys.state, (uint8_t[8]){0}, 8) &&
        !memcmp(keys.reports[keys.rhead % HV_XHCI_REPORTS], keys.state, 8),
        "release-all cancels pending input and releases modifiers");

    HvUsbHostDevice printer = {0};
    const uint8_t printer_device[18] = {
        18, 1, 0x10, 0x01, 0, 0, 0, 64, 0x34, 0x12, 0x78, 0x56,
        0x00, 0x01, 0, 0, 0, 1,
    };
    const uint8_t printer_configuration[32] = {
        9, 2, 32, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 2, 7, 1, 2, 0,
        7, 5, 0x01, 2, 64, 0, 0,
        7, 5, 0x81, 2, 64, 0, 0,
    };
    memcpy(printer.device_descriptor, printer_device, sizeof printer_device);
    memcpy(printer.configuration_descriptor, printer_configuration, sizeof printer_configuration);
    printer.configuration_length = sizeof printer_configuration;
    printer.interface_number = 0;
    printer.bulk_in_endpoint = 0x81;
    printer.bulk_out_endpoint = 0x01;
    printer.speed = 3;
    HostBulkCapture capture = {0};
    printer.opaque = &capture;
    printer.control = host_control_stub;
    printer.bulk = host_bulk_stub;
    const uint8_t report[] = {1, 2, 3, 4};
    failed += check(hv_xhci_attach_host_device(&keys, &printer) == 0 &&
        keys.host_connected && (keys.portsc[HV_XHCI_HOST_PORT - 1] & 1) &&
        hv_xhci_host_usb_data(&keys, report, sizeof report) == 0 &&
        keys.host_in_tail - keys.host_in_head == sizeof report,
        "host USB attaches a printer and queues bulk IN data");

    keys.usbcmd = 1;
    keys.host_slot = 1;
    keys.slots[1].used = 1;
    keys.slots[1].port = HV_XHCI_HOST_PORT;
    keys.dcbaap = 0x50100;
    uint64_t output_context = 0x50200;
    memcpy(ram + 0x108, &output_context, sizeof output_context);
    keys.intr[0].erstsz = 1;
    keys.intr[0].seg_base = 0x50800;
    keys.intr[0].seg_size = 32;
    keys.intr[0].pcs = 1;
    uint32_t *events = (uint32_t *)(ram + 0x800);
    uint32_t transfer[8] = {
        0x51000, 0, 6144, (1u << 10) | (1u << 4) | 1,
        0x12345678, 0, 0, (7u << 10) | (1u << 5) | 1,
    };
    for (unsigned i = 0; i < 6144; i++) ram[4096 + i] = (uint8_t)i;
    memcpy(ram, transfer, sizeof transfer);
    keys.slots[1].ep[2] = (HvXhciRing){.dequeue = 0x50000, .ccs = 1};
    keys.slots[1].ep_running[2] = 1;
    hv_xhci_poll(&keys);
    failed += check(capture.calls == 2 && capture.endpoint == 0x01 &&
        capture.length == 6144 && !memcmp(capture.data, ram + 4096, 6144) &&
        events[0] == 0x12345678 && events[2] == (1u << 24 | 6144) && (events[3] & 4),
        "host USB forwards guest bulk OUT bytes and completes Event Data");

    memset(&capture, 0, sizeof capture);
    transfer[0] = 0x04030201;
    transfer[1] = 0x08070605;
    transfer[2] = 8;
    transfer[3] |= 1u << 6; /* IDT stores bytes in the TRB, not at a guest address. */
    memcpy(ram, transfer, sizeof transfer);
    keys.slots[1].ep[2].dequeue = 0x50000;
    keys.slots[1].ep_running[2] = 1;
    hv_xhci_poll(&keys);
    failed += check(capture.calls == 1 && capture.length == 8 &&
        !memcmp(capture.data, (uint8_t[]){1, 2, 3, 4, 5, 6, 7, 8}, 8) &&
        events[6] == (1u << 24 | 8) && keys.slots[1].ep_running[2],
        "host USB forwards immediate bulk OUT bytes instead of halting the printer");

    memset(&capture, 0, sizeof capture);
    transfer[2] = 9;
    memcpy(ram, transfer, sizeof transfer);
    keys.slots[1].ep[2].dequeue = 0x50000;
    keys.slots[1].ep_running[2] = 1;
    hv_xhci_poll(&keys);
    failed += check(!capture.calls && !keys.slots[1].ep_running[2] &&
        events[10] == (5u << 24 | 9),
        "host USB rejects immediate payloads larger than eight bytes");

    transfer[2] = 4;
    memcpy(ram, transfer, sizeof transfer);
    keys.slots[1].ep[3] = (HvXhciRing){.dequeue = 0x50000, .ccs = 1};
    keys.slots[1].ep_running[3] = 1;
    hv_xhci_poll(&keys);
    failed += check(!keys.slots[1].ep_running[3] && events[14] == (5u << 24 | 4) &&
        keys.host_in_tail - keys.host_in_head == sizeof report,
        "host USB rejects immediate IN without consuming printer data");

    hv_xhci_detach_host_device(&keys);
    failed += check(!keys.host_connected &&
        hv_xhci_host_usb_data(&keys, report, sizeof report) != 0,
        "host USB detach clears the stale Android connection");
    pthread_mutex_destroy(&keys.mu);

    HvPcie bus = {.m = machine};
    HvHda *hda = hv_hda_create(machine, &bus);
    if (!hda) return failed + 1;
    hda->pci.config[5] |= 4;
    hda->gctl = 1;
    failed += check(hda->pci.config[0] == 0x86 && hda->pci.config[1] == 0x80 &&
        atomic_load(&hda->out_channels) == 2 && atomic_load(&hda->out_rate_hz) == 48000,
        "HDA exposes a stereo 48 kHz speaker device");
    struct { uint64_t address; uint32_t length, flags; } bdl = {0x51000, 8192, 0};
    memcpy(ram, &bdl, sizeof bdl);
    int16_t *samples = (int16_t *)(ram + 4096);
    for (int i = 0; i < 2048; i++) { samples[2 * i] = 1200; samples[2 * i + 1] = -2400; }
    HvHdaStream *stream = &hda->st[HV_HDA_ISS];
    stream->running = 1; stream->fmt = 0x11;
    stream->bdpl = 0x50000; stream->cbl = 8192;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t ns = (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
    stream->last_ns = ns - 2000000;
    hv_hda_poll(hda);
    int16_t output[32];
    uint32_t read = hv_hda_pull_playback(hda, output, sizeof output);
    int stereo = read == sizeof output;
    for (int i = 0; i < 16; i++) stereo &= output[2 * i] == 1200 && output[2 * i + 1] == -2400;
    failed += check(stereo, "guest DMA reaches playback with left and right channels intact");
    atomic_store(&hda->tx_consumed, atomic_load(&hda->tx_written));
    hda->dac_amp_l = 0x80;
    stream->last_ns -= 2000000;
    hv_hda_poll(hda);
    read = hv_hda_pull_playback(hda, output, sizeof output);
    stereo = read == sizeof output;
    for (int i = 0; i < 16; i++) stereo &= output[2 * i] == 0 && output[2 * i + 1] == -2400;
    failed += check(stereo, "Windows left-channel mute preserves the right channel");
    atomic_store(&hda->tx_consumed, atomic_load(&hda->tx_written));
    memset(output, 0x7f, sizeof output);
    failed += check(!hv_hda_pull_playback(hda, output, sizeof output) &&
        !memcmp(output, (uint8_t[sizeof output]){0}, sizeof output), "underrun emits silence");
    free(hda->tx_ring); free(hda->rx_ring); free(hda);
    return failed;
}
