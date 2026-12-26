#ifndef HENGEVM_USB_CDROM_H
#define HENGEVM_USB_CDROM_H

#include "disk.h"

typedef struct HvUsbCdrom {
    HvDisk *disk;
    uint8_t cbw[31], reply[128], csw[13];
    uint32_t cbw_used, length, transferred, available, position;
    uint64_t offset;
    int phase, from_disk, input, status;
    uint8_t sense, asc;
} HvUsbCdrom;

void hv_usb_cdrom_reset(HvUsbCdrom *cd);
int hv_usb_cdrom_out(HvUsbCdrom *cd, const uint8_t *data, uint32_t length);
int hv_usb_cdrom_in(HvUsbCdrom *cd, uint8_t *data, uint32_t length);

#endif
