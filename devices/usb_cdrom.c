#include "usb_cdrom.h"

#include <string.h>

static uint32_t be32(const uint8_t *data) {
    return (uint32_t)data[0] << 24 | (uint32_t)data[1] << 16 | (uint32_t)data[2] << 8 | data[3];
}

static uint32_t le32(const uint8_t *data) {
    return (uint32_t)data[3] << 24 | (uint32_t)data[2] << 16 | (uint32_t)data[1] << 8 | data[0];
}

static void put_be32(uint8_t *data, uint32_t value) {
    data[0] = value >> 24;
    data[1] = value >> 16;
    data[2] = value >> 8;
    data[3] = value;
}

static void put_le32(uint8_t *data, uint32_t value) {
    data[0] = value;
    data[1] = value >> 8;
    data[2] = value >> 16;
    data[3] = value >> 24;
}

void hv_usb_cdrom_reset(HvUsbCdrom *cd) {
    HvDisk *disk = cd->disk;
    memset(cd, 0, sizeof *cd);
    cd->disk = disk;
}

static void fail(HvUsbCdrom *cd, uint8_t sense, uint8_t asc) {
    cd->sense = sense;
    cd->asc = asc;
    cd->status = 1;
    cd->available = 0;
}

static void toc_address(uint8_t *data, uint32_t block, int msf) {
    if (!msf) put_be32(data, block);
    else {
        block += 150;
        data[0] = 0;
        data[1] = block / (75 * 60);
        data[2] = block / 75 % 60;
        data[3] = block % 75;
    }
}

static void command(HvUsbCdrom *cd) {
    const uint8_t *cdb = cd->cbw + 15;
    uint8_t *reply = cd->reply;
    uint32_t blocks = (uint32_t)(cd->disk->size / 2048);
    uint32_t allocation = 0, required = 6;
    cd->length = le32(cd->cbw + 8);
    cd->input = !!(cd->cbw[12] & 0x80);
    cd->transferred = cd->available = cd->position = 0;
    cd->from_disk = cd->status = 0;
    memset(reply, 0, sizeof cd->reply);
    if ((cdb[0] >> 5) == 1 || (cdb[0] >> 5) == 2) required = 10;
    else if ((cdb[0] >> 5) == 5) required = 12;
    else if ((cdb[0] >> 5) == 4) required = 16;
    if (cd->cbw[14] < required) {
        fail(cd, 5, 0x24);
        goto phase;
    }
    switch (cdb[0]) {
    case 0x00:
    case 0x1b:
    case 0x1e:
        break;
    case 0x03:
        reply[0] = 0x70;
        reply[2] = cd->sense;
        reply[7] = 10;
        reply[12] = cd->asc;
        cd->available = 18;
        allocation = cdb[4];
        cd->sense = cd->asc = 0;
        break;
    case 0x12:
        if (cdb[1] & 1) {
            if (cdb[2]) { fail(cd, 5, 0x24); break; }
            reply[0] = 5;
            cd->available = 4;
        } else {
            reply[0] = 5;
            reply[1] = 0x80;
            reply[2] = 5;
            reply[3] = 2;
            reply[4] = 31;
            memcpy(reply + 8, "WinIOS  ARM64 Drivers   0001", 28);
            cd->available = 36;
        }
        allocation = cdb[4];
        break;
    case 0x25:
        put_be32(reply, blocks - 1);
        put_be32(reply + 4, 2048);
        cd->available = allocation = 8;
        break;
    case 0x28:
    case 0xa8: {
        uint32_t start = be32(cdb + 2);
        uint32_t count = cdb[0] == 0x28 ? (uint32_t)cdb[7] << 8 | cdb[8] : be32(cdb + 6);
        if (start > blocks || count > blocks - start || count > UINT32_MAX / 2048) {
            fail(cd, 5, 0x21);
            break;
        }
        cd->offset = (uint64_t)start * 2048;
        cd->available = allocation = count * 2048;
        cd->from_disk = 1;
        break;
    }
    case 0x1a:
    case 0x5a: {
        int header = cdb[0] == 0x5a ? 8 : 4;
        int page = cdb[2] & 0x3f;
        if (page != 0x2a && page != 0x3f && page != 0) {
            fail(cd, 5, 0x24);
            break;
        }
        cd->available = header;
        if (page) {
            reply[header] = 0x2a;
            reply[header + 1] = 0x12;
            reply[header + 2] = 1;
            reply[header + 4] = 0x71;
            reply[header + 5] = 3;
            reply[header + 6] = 0x29;
            cd->available += 20;
        }
        if (header == 8) {
            reply[1] = cd->available - 2;
            reply[3] = 0x80;
            allocation = (uint32_t)cdb[7] << 8 | cdb[8];
        } else {
            reply[0] = cd->available - 1;
            reply[2] = 0x80;
            allocation = cdb[4];
        }
        break;
    }
    case 0x43: {
        int format = cdb[2] & 15;
        if (format > 1 || (cdb[6] > 1 && cdb[6] != 0xaa)) {
            fail(cd, 5, 0x24);
            break;
        }
        reply[2] = reply[3] = 1;
        reply[5] = 0x14;
        reply[6] = format ? 1 : (cdb[6] == 0xaa ? 0xaa : 1);
        toc_address(reply + 8, reply[6] == 0xaa ? blocks : 0, cdb[1] & 2);
        cd->available = 12;
        if (!format && cdb[6] != 0xaa) {
            reply[13] = 0x14;
            reply[14] = 0xaa;
            toc_address(reply + 16, blocks, cdb[1] & 2);
            cd->available = 20;
        }
        reply[1] = cd->available - 2;
        allocation = (uint32_t)cdb[7] << 8 | cdb[8];
        break;
    }
    case 0x46:
        reply[3] = 4;
        reply[7] = 8;
        cd->available = 8;
        allocation = (uint32_t)cdb[7] << 8 | cdb[8];
        break;
    case 0x4a:
        reply[1] = 6;
        reply[2] = 4;
        reply[3] = 0x10;
        reply[4] = 0;
        reply[5] = 2;
        cd->available = 8;
        allocation = (uint32_t)cdb[7] << 8 | cdb[8];
        break;
    case 0x51:
        reply[1] = 32;
        reply[2] = 0x0e;
        reply[3] = reply[4] = reply[5] = reply[6] = 1;
        reply[7] = 0x20;
        cd->available = 34;
        allocation = (uint32_t)cdb[7] << 8 | cdb[8];
        break;
    case 0x2a:
    case 0xaa:
    case 0x15:
    case 0x55:
        fail(cd, 7, 0x27);
        break;
    default:
        fail(cd, 5, 0x20);
        break;
    }
    if (cd->available > allocation) cd->available = allocation;
    if (cd->available && (!cd->input || cd->length < cd->available)) {
        cd->status = 2;
        if (!cd->input) cd->available = 0;
    }
    if (cd->available > cd->length) cd->available = cd->length;
phase:
    cd->phase = cd->length ? (cd->input ? 1 : 2) : 3;
}

static void status_packet(HvUsbCdrom *cd) {
    memcpy(cd->csw, "USBS", 4);
    memcpy(cd->csw + 4, cd->cbw + 4, 4);
    put_le32(cd->csw + 8, cd->length - cd->transferred);
    cd->csw[12] = cd->status;
}

int hv_usb_cdrom_out(HvUsbCdrom *cd, const uint8_t *data, uint32_t length) {
    if (!cd->disk || cd->phase < 0) return -1;
    if (cd->phase == 2) {
        uint32_t remaining = cd->length - cd->position;
        uint32_t count = length < remaining ? length : remaining;
        cd->position += count;
        if (cd->position == cd->length) cd->phase = 3;
        return (int)count;
    }
    if (cd->phase) return -1;
    uint32_t count = 31 - cd->cbw_used;
    if (count > length) count = length;
    memcpy(cd->cbw + cd->cbw_used, data, count);
    cd->cbw_used += count;
    if (cd->cbw_used == 31) {
        if (memcmp(cd->cbw, "USBC", 4) || cd->cbw[13] || !cd->cbw[14] ||
            cd->cbw[14] > 16 || (cd->cbw[12] & 0x7f) || count != length) {
            cd->phase = -1;
            return -1;
        }
        command(cd);
    }
    return (int)count;
}

int hv_usb_cdrom_in(HvUsbCdrom *cd, uint8_t *data, uint32_t length) {
    if (!cd->disk || cd->phase < 0 || cd->phase == 2) return -1;
    if (!cd->phase) return -2;
    if (cd->phase == 3) {
        if (length < 13) return -1;
        status_packet(cd);
        memcpy(data, cd->csw, 13);
        cd->phase = 0;
        cd->cbw_used = 0;
        return 13;
    }
    uint32_t count = cd->available - cd->position;
    if (count > length) count = length;
    if (count && cd->from_disk) {
        if (hv_disk_read(cd->disk, cd->offset + cd->position, data, count) != 0) {
            fail(cd, 3, 0x11);
            cd->phase = 3;
            return 0;
        }
    } else if (count) memcpy(data, cd->reply + cd->position, count);
    cd->position += count;
    cd->transferred += count;
    if (cd->position == cd->available) cd->phase = 3;
    return (int)count;
}
