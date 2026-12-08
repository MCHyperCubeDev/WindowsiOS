#ifndef HENGEVM_XHCI_H
#define HENGEVM_XHCI_H

#include <pthread.h>
#include <stdatomic.h>

#include "pcie.h"
#include "usb_cdrom.h"

/* xHCI 1.0 USB host controller (MSI-X + INTx) with:
   - Port 1: USB HID Boot Keyboard
   - Port 2: USB HID Absolute Tablet (0..32767 X/Y, L/R/M buttons, scroll wheel)
   - Port 3: read-only USB CD-ROM for the Windows installer
   - Port 4: read-only USB CD-ROM for ARM64 drivers
   - Port 5: USB HID multi-touch digitizer
   - Port 6: dynamically attached USB device (Android host bridge)
   Keyboard/tablet remain available independently of the touchscreen. */
#define HV_XHCI_SLOTS 8
#define HV_XHCI_PORTS 6
#define HV_XHCI_HOST_PORT 6
#define HV_XHCI_INTRS 4
#define HV_XHCI_EPS 32 /* device context index 1..31 */
#define HV_XHCI_REPORTS 256
#define HV_TOUCH_CONTACTS 5
#define HV_TOUCH_REPORT_SIZE (1 + HV_TOUCH_CONTACTS * 6 + 1)
#define HV_USB_HOST_DESCRIPTOR_MAX 4096
#define HV_USB_HOST_IN_MAX (64u << 10)

typedef int (*HvUsbHostControl)(void *opaque, uint8_t request_type, uint8_t request,
                                uint16_t value, uint16_t index, uint8_t *data,
                                uint16_t length);
typedef int (*HvUsbHostBulk)(void *opaque, uint8_t endpoint, const uint8_t *data,
                             uint16_t length);

typedef struct HvUsbHostDevice {
    uint8_t device_descriptor[18];
    uint8_t configuration_descriptor[HV_USB_HOST_DESCRIPTOR_MAX];
    uint32_t configuration_length;
    uint8_t interface_number;
    uint8_t bulk_in_endpoint;
    uint8_t bulk_out_endpoint;
    uint8_t speed;
    void *opaque;
    HvUsbHostControl control;
    HvUsbHostBulk bulk;
} HvUsbHostDevice;

typedef struct HvXhciRing {
    uint64_t dequeue; /* guest PA of the next TRB */
    int ccs;          /* consumer cycle state */
} HvXhciRing;

typedef struct HvXhciSlot {
    int used;
    int port;         /* 1 = keyboard, 2 = tablet, 5 = touch, 6 = host bridge */
    int configured;
    uint8_t protocol; /* 0 = boot, 1 = report */
    uint8_t idle;
    HvXhciRing ep[HV_XHCI_EPS];
    int ep_running[HV_XHCI_EPS];
} HvXhciSlot;

typedef struct HvXhci {
    HvPciDev pci;
    HvMachine *m;
    /* operational */
    uint32_t usbcmd, usbsts, dnctrl, config;
    uint64_t dcbaap;
    HvXhciRing cmd;
    int cmd_running;
    uint32_t portsc[HV_XHCI_PORTS];
    /* interrupters and their event rings */
    struct HvXhciIntr {
        uint32_t iman, imod, erstsz;
        uint64_t erstba, erdp;
        uint64_t seg_base;
        uint32_t seg_size, seg_index, index;
        int pcs;
    } intr[HV_XHCI_INTRS];

    HvXhciSlot slots[HV_XHCI_SLOTS + 1];
    int kbd_slot;
    int tab_slot;
    int touch_slot;
    HvUsbCdrom cdrom[2]; /* ports 3 and 4: installer and driver media */

    _Atomic unsigned keyboard_leds;

    pthread_mutex_t mu;
    /* Port 1 keyboard reports (8 bytes each) */
    uint8_t reports[HV_XHCI_REPORTS][8];
    uint32_t rhead, rtail;
    uint8_t state[8];
    /* Port 2 absolute tablet reports (6 bytes: buttons, x_lo, x_hi, y_lo, y_hi, wheel) */
    uint8_t tab_reports[HV_XHCI_REPORTS][6];
    uint32_t thead, ttail;
    uint8_t tab_state[6];
    uint8_t touch_reports[HV_XHCI_REPORTS][HV_TOUCH_REPORT_SIZE];
    uint32_t touch_head, touch_tail;
    uint8_t touch_state[HV_TOUCH_REPORT_SIZE];
    uint8_t touch_delivered[HV_TOUCH_REPORT_SIZE];
    uint64_t touch_next_report_ns;

    uint64_t delivered;

    /* Runtime host-device state. This is deliberately excluded from snapshots. */
    HvUsbHostDevice host_device;
    int host_connected;
    int host_slot;
    uint8_t host_in[HV_USB_HOST_IN_MAX];
    uint32_t host_in_head;
    uint32_t host_in_tail;
} HvXhci;

HvXhci *hv_xhci_create(HvMachine *m, HvPcie *bus);
/* Any thread: HID usage page 7 key down/up (e.g. 4 = A; 0xe0-0xe7 modifiers). */
void hv_xhci_key(HvXhci *x, uint8_t usage, int down);
void hv_xhci_release_keys(HvXhci *x);
int hv_xhci_keystroke(HvXhci *x, uint8_t usage, int shifted);
/* Any thread: Linux input key code down/up. */
void hv_xhci_key_linux(HvXhci *x, uint16_t code, int down);
/* Any thread: USB HID Absolute Tablet event (x, y in 0..32767; buttons bit0=L, bit1=R, bit2=M; wheel -127..127). */
void hv_xhci_tablet(HvXhci *x, int abs_x, int abs_y, uint8_t buttons, int8_t wheel);
/* Any thread: update up to five active touchscreen contacts. */
void hv_xhci_multitouch(HvXhci *x, const uint16_t *ids, const uint16_t *xs, const uint16_t *ys, unsigned count);
/* CPU thread: hand waiting keyboard & tablet reports to the guest. */
void hv_xhci_poll(HvXhci *x);
int hv_xhci_mount_cdrom(HvXhci *x, int port, HvDisk *disk);
int hv_xhci_attach_host_device(HvXhci *x, const HvUsbHostDevice *device);
void hv_xhci_detach_host_device(HvXhci *x);
int hv_xhci_host_usb_data(HvXhci *x, const uint8_t *data, uint32_t length);
void hv_xhci_host_usb_reconcile(HvXhci *x);

#endif
