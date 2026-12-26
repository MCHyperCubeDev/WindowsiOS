#include "disk_overlay.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { BLOCK = 64 * 1024, STRIPES = 32 };

struct HvDiskOverlay {
    int fd;
    uint64_t blocks;
    size_t map_bytes;
    /* One lock per stripe of 64 KB blocks. A block is read from the base image and written
       back whole, so two requests for the same block must not interleave; requests for
       different stripes proceed in parallel (the NVMe device runs several at once). The
       presence bits themselves are only touched atomically: eight blocks share a byte. */
    pthread_mutex_t stripe[STRIPES];
    uint8_t map[];
};

int hv_snapshot_io(int fd, uint64_t offset, void *data, size_t size, int write) {
    uint8_t *bytes = data;
    while (size) {
        size_t request = size > (8u << 20) ? (8u << 20) : size;
        ssize_t done = write ? pwrite(fd, bytes, request, (off_t)offset)
                             : pread(fd, bytes, request, (off_t)offset);
        if (done < 0 && errno == EINTR) continue;
        if (done == 0) errno = EIO;
        if (done <= 0) return -1;
        bytes += done;
        offset += (uint64_t)done;
        size -= (size_t)done;
    }
    return 0;
}

struct HvDiskOverlay *hv_disk_overlay_open(const HvDisk *disk, const char *directory) {
    uint64_t blocks = (disk->size + BLOCK - 1) / BLOCK;
    size_t bytes = (blocks + 7) / 8;
    struct HvDiskOverlay *overlay = calloc(1, sizeof *overlay + bytes);
    if (!overlay) return NULL;
    char path[4096];
    int length = snprintf(path, sizeof path, "%s/.active-XXXXXX", directory);
    if (length < 0 || (size_t)length >= sizeof path) {
        free(overlay);
        errno = ENAMETOOLONG;
        return NULL;
    }
    overlay->fd = mkstemp(path);
    if (overlay->fd >= 0 && unlink(path) != 0) {
        close(overlay->fd);
        overlay->fd = -1;
    }
    if (overlay->fd < 0) {
        free(overlay);
        return NULL;
    }
    overlay->blocks = blocks;
    overlay->map_bytes = bytes;
    for (int i = 0; i < STRIPES; i++) pthread_mutex_init(&overlay->stripe[i], NULL);
    return overlay;
}

void hv_disk_overlay_close(struct HvDiskOverlay *overlay) {
    if (!overlay) return;
    close(overlay->fd);
    for (int i = 0; i < STRIPES; i++) pthread_mutex_destroy(&overlay->stripe[i]);
    free(overlay);
}

int hv_disk_overlay_sync(struct HvDiskOverlay *overlay) {
    return fdatasync(overlay->fd);
}

/* Several requests may be in flight at once (one per NVMe worker): each 64 KB block is held
   by its stripe, and the presence bits are updated atomically because eight blocks share one
   byte. Snapshots access the overlay with all vCPUs stopped. */
int hv_disk_overlay_io(HvDisk *disk, uint64_t offset, void *data, uint64_t size, int write) {
    struct HvDiskOverlay *overlay = disk->overlay;
    uint8_t *bytes = data;
    while (size) {
        uint64_t index = offset / BLOCK;
        uint64_t start = index * BLOCK;
        size_t within = offset - start;
        size_t count = size < BLOCK - within ? size : BLOCK - within;
        uint8_t mask = (uint8_t)(1u << (index % 8));
        uint8_t *present = &overlay->map[index / 8];
        pthread_mutex_t *stripe = &overlay->stripe[index % STRIPES];
        int failed = 0;
        pthread_mutex_lock(stripe);
        int on_overlay = (__atomic_load_n(present, __ATOMIC_ACQUIRE) & mask) != 0;
        if (!on_overlay && write) {
            uint8_t block[BLOCK] = {0};
            size_t available = disk->size - start < BLOCK ? disk->size - start : BLOCK;
            if ((within != 0 || count != available) &&
                hv_snapshot_io(disk->fd, disk->offset + start, block, available, 0) != 0) {
                failed = 1;
            } else {
                memcpy(block + within, bytes, count);
                if (hv_snapshot_io(overlay->fd, start, block, sizeof block, 1) != 0) failed = 1;
                else __atomic_fetch_or(present, mask, __ATOMIC_RELEASE);
            }
        } else if (hv_snapshot_io(on_overlay ? overlay->fd : disk->fd,
                                  (on_overlay ? 0 : disk->offset) + offset, bytes, count, write) != 0) {
            failed = 1;
        }
        pthread_mutex_unlock(stripe);
        if (failed) return -1;
        bytes += count;
        offset += count;
        size -= count;
    }
    return 0;
}

int hv_disk_overlay_snapshot(struct HvDiskOverlay *overlay, int fd, uint64_t offset, int write) {
    if (hv_snapshot_io(fd, offset, overlay->map, overlay->map_bytes, write) != 0) return -1;
    offset += overlay->map_bytes;
    uint8_t block[BLOCK];
    for (uint64_t i = 0; i < overlay->blocks; i++) {
        if (!(overlay->map[i / 8] & (1u << (i % 8)))) continue;
        int input = write ? overlay->fd : fd;
        int output = write ? fd : overlay->fd;
        if (hv_snapshot_io(input, write ? i * BLOCK : offset, block, sizeof block, 0) != 0 ||
            hv_snapshot_io(output, write ? offset : i * BLOCK, block, sizeof block, 1) != 0)
            return -1;
        offset += BLOCK;
    }
    struct stat stat;
    if (fstat(fd, &stat) != 0) return -1;
    if ((uint64_t)stat.st_size != offset) { errno = EINVAL; return -1; }
    return 0;
}
