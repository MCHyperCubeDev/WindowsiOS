#include "xhci.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int check(int condition, const char *name) {
    printf("%s: USB CD-ROM %s\n", condition ? "PASS" : "FAIL", name);
    return !condition;
}

static void cbw(uint8_t *packet, uint8_t operation, uint32_t length, int input) {
    memset(packet, 0, 31);
    memcpy(packet, "USBCtest", 8);
    memcpy(packet + 8, &length, 4);
    packet[12] = input ? 0x80 : 0;
    packet[14] = 12;
    packet[15] = operation;
}

static int finish(HvUsbCdrom *cd, uint32_t residue, int status) {
    uint8_t packet[13];
    return hv_usb_cdrom_in(cd, packet, sizeof packet) == 13 &&
        !memcmp(packet, "USBStest", 8) && !memcmp(packet + 8, &residue, 4) &&
        packet[12] == status && !cd->phase;
}

static void trb(uint8_t *ram, uint32_t offset, uint64_t address, uint32_t length, uint32_t control) {
    uint32_t words[] = {(uint32_t)address, (uint32_t)(address >> 32), length, control};
    memcpy(ram + offset, words, sizeof words);
}

int test_usb_cdrom(HvMachine *machine) {
    int failed = 0;
    char filename[] = "/data/local/tmp/windowsios/cdrom-XXXXXX";
    int descriptor = mkstemp(filename);
    if (descriptor < 0) return check(0, "temporary image");
    uint8_t original[8192], buffer[8192], packet[31];
    for (size_t index = 0; index < sizeof original; index++) original[index] = (uint8_t)(index * 17);
    if (write(descriptor, original, sizeof original) != sizeof original) {
        close(descriptor);
        unlink(filename);
        return check(0, "temporary image write");
    }
    close(descriptor);
    HvDisk disk = {.fd = -1};
    if (hv_disk_open(&disk, filename, 0, 1) != 0) { unlink(filename); return 1; }
    unlink(filename);
    HvUsbCdrom cd = {.disk = &disk};
    cbw(packet, 0x12, 64, 1);
    packet[19] = 36;
    failed += check(hv_usb_cdrom_out(&cd, packet, 10) == 10 &&
        hv_usb_cdrom_out(&cd, packet + 10, 21) == 21 &&
        hv_usb_cdrom_in(&cd, buffer, 64) == 36 && buffer[0] == 5 &&
        finish(&cd, 28, 0), "fragmented CBW, inquiry and CSW residue");
    cbw(packet, 0x25, 8, 1);
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 8) == 8 && buffer[3] == 3 &&
        buffer[6] == 8 && finish(&cd, 0, 0), "2048-byte optical capacity");
    cbw(packet, 0x28, 4096, 1);
    packet[20] = 1;
    packet[23] = 2;
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 1000) == 1000 &&
        hv_usb_cdrom_in(&cd, buffer + 1000, 3096) == 3096 &&
        !memcmp(buffer, original + 2048, 4096) && finish(&cd, 0, 0), "streamed READ(10)");
    cbw(packet, 0xa8, 8192, 1);
    packet[24] = 4;
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 8192) == 8192 &&
        !memcmp(buffer, original, 8192) && finish(&cd, 0, 0), "READ(12)");
    cbw(packet, 0x28, 2048, 1);
    packet[20] = 4;
    packet[23] = 1;
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 2048) == 0 && finish(&cd, 2048, 1), "out-of-range read rejected");
    cbw(packet, 3, 18, 1);
    packet[19] = 18;
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 18) == 18 &&
        buffer[2] == 5 && buffer[12] == 0x21 && finish(&cd, 0, 0), "request sense");
    cbw(packet, 0x2a, 2048, 0);
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_out(&cd, original, 2048) == 2048 && finish(&cd, 2048, 1) &&
        hv_disk_read(&disk, 0, buffer, 8192) == 0 && !memcmp(buffer, original, 8192),
        "write rejected without changing media");
    cbw(packet, 0x43, 20, 1);
    packet[23] = 20;
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 20) == 20 &&
        buffer[6] == 1 && buffer[14] == 0xaa && buffer[19] == 4 && finish(&cd, 0, 0),
        "table of contents and lead-out");
    cbw(packet, 0x25, 4, 1);
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        hv_usb_cdrom_in(&cd, buffer, 4) == 4 && finish(&cd, 0, 2), "phase mismatch");
    cbw(packet, 0, 0, 0);
    packet[0] = 0;
    failed += check(hv_usb_cdrom_out(&cd, packet, 31) == -1 &&
        hv_usb_cdrom_in(&cd, buffer, 13) == -1, "invalid CBW stalls until reset");
    hv_usb_cdrom_reset(&cd);
    cbw(packet, 0, 0, 0);
    failed += check(cd.disk == &disk && hv_usb_cdrom_out(&cd, packet, 31) == 31 &&
        finish(&cd, 0, 0), "BOT reset preserves media");
    uint8_t *ram = calloc(1, 65536);
    HvPcie bus = {.m = machine};
    HvXhci *usb = hv_xhci_create(machine, &bus);
    if (!ram || !usb || hv_machine_add_ram(machine, 0x20000, 65536, ram, 0) != 0) return failed + 1;
    usb->usbcmd = 1;
    usb->intr[0].seg_base = 0x26000;
    usb->intr[0].seg_size = 128;
    usb->intr[0].pcs = 1;
    usb->intr[0].erstsz = 1;
    uint32_t keyboard_port = usb->portsc[0], tablet_port = usb->portsc[1];
    int two_ports = !(usb->portsc[2] & 1) && !(usb->portsc[3] & 1) &&
        !hv_xhci_mount_cdrom(usb, 3, &disk) &&
        !hv_xhci_mount_cdrom(usb, 4, &disk) &&
        hv_xhci_mount_cdrom(usb, 3, &disk) != 0 &&
        (usb->portsc[2] & 1) && (usb->portsc[3] & 1) &&
        usb->portsc[0] == keyboard_port && usb->portsc[1] == tablet_port;
    if (!two_ports) fprintf(stderr, "two ports: sc=%08x/%08x/%08x/%08x\n",
        usb->portsc[0], usb->portsc[1], usb->portsc[2], usb->portsc[3]);
    failed += check(two_ports, "two runtime optical ports and unchanged HID ports");
    usb->slots[1].used = 1;
    usb->slots[1].port = 4;
    usb->slots[1].ep_running[2] = usb->slots[1].ep_running[5] = 1;
    usb->slots[1].ep[2] = (HvXhciRing){0x20000, 1};
    usb->slots[1].ep[5] = (HvXhciRing){0x22000, 1};
    usb->dcbaap = 0x25000;
    uint64_t context = 0x24000;
    memcpy(ram + 0x5008, &context, 8);
    cbw(packet, 0x12, 36, 1);
    packet[19] = 36;
    memcpy(ram + 0x1000, packet, 31);
    trb(ram, 0, 0x21000, 31, 1 | 1 << 10 | 1 << 4);
    trb(ram, 16, 0x1234, 0, 1 | 7 << 10 | 1 << 5);
    trb(ram, 0x2000, 0x23000, 36, 1 | 1 << 10 | 1 << 4);
    trb(ram, 0x2010, 0x5678, 0, 1 | 7 << 10 | 1 << 5);
    trb(ram, 0x2020, 0x23040, 13, 1 | 1 << 10 | 1 << 5);
    hv_xhci_poll(usb);
    int bulk_ok = ram[0x3000] == 5 && !memcmp(ram + 0x3040, "USBStest", 8) &&
        usb->slots[1].ep[2].dequeue == 0x20020 && usb->slots[1].ep[5].dequeue == 0x22030 &&
        ram[0x6020] == 0x34 && ram[0x6030] == 0x78;
    if (!bulk_ok) fprintf(stderr, "bulk: %02x/%.*s deq=%llx/%llx ed=%02x/%02x phase=%d/%d\n",
        ram[0x3000], 8, ram + 0x3040,
        (unsigned long long)usb->slots[1].ep[2].dequeue,
        (unsigned long long)usb->slots[1].ep[5].dequeue,
        ram[0x6010], ram[0x6020], usb->cdrom[0].phase, usb->cdrom[1].phase);
    failed += check(bulk_ok, "bulk rings, Event Data and CSW");
    usb->pci.bar_write(&usb->pci, 0, 0x40, 2, 4);
    int reset_ok = usb->cdrom[0].disk == &disk && usb->cdrom[1].disk == &disk &&
        (usb->portsc[2] & 1) && (usb->portsc[3] & 1) &&
        !usb->slots[1].used && !usb->cdrom[0].phase && !usb->cdrom[1].phase;
    if (!reset_ok) fprintf(stderr, "reset: disk=%p/%p want=%p ports=%08x/%08x slot=%d phase=%d/%d\n",
        (void *)usb->cdrom[0].disk, (void *)usb->cdrom[1].disk, (void *)&disk,
        usb->portsc[2], usb->portsc[3], usb->slots[1].used,
        usb->cdrom[0].phase, usb->cdrom[1].phase);
    failed += check(reset_ok, "controller reset preserves both mounted optical media");
    pthread_mutex_destroy(&usb->mu);
    free(usb);
    hv_disk_close(&disk);
    return failed;
}
