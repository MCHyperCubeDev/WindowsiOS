#include "live_snapshot.h"

#include "disk_overlay.h"
#include "dispatch.h"
#include "mmu.h"
#include "sysreg.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <zlib.h>
#include <unistd.h>

typedef struct {
    uint64_t magic, ram, media, ticks, state, graphics, cores;
    uint64_t frame_pa;
    uint32_t width, height, stride, fourcc, frame_resource;
    uint32_t gpu_edid_queried; /* Uses the previous header's trailing padding. */
    uint64_t file_bytes;
    uint32_t checksum, gpu_flags;
    char build_id[64];
} SnapshotHeader;

_Static_assert(sizeof(SnapshotHeader) == 168, "checkpoint header ABI");
/* Bump when the serialized device layouts or checkpoint semantics change. */
static const uint64_t magic = 0x3250414e53565748ull; /* HVWSNAP2 */
#ifndef HV_SNAPSHOT_BUILD_ID
#define HV_SNAPSHOT_BUILD_ID "host-checkpoint-tests"
#endif
static const char build_id[65] = HV_SNAPSHOT_BUILD_ID;

/* The caller holds the system disk lock, so no other capture is in progress. */
void hv_live_snapshot_cleanup(const char *directory) {
    DIR *dir = opendir(directory);
    if (!dir) return;
    for (struct dirent *entry; (entry = readdir(dir));) {
        const char *name = entry->d_name;
        if (!strcmp(name, ".consumed-pause.hvs") || (!strncmp(name, ".saving-", 8) && strlen(name) == 14) ||
            (!strncmp(name, ".active-", 8) && strlen(name) == 14))
            unlinkat(dirfd(dir), name, 0);
    }
    closedir(dir);
}

int hv_live_snapshot_valid_name(const char *name) {
    return strlen(name) == 36 && strspn(name, "0123456789abcdef-") == 36;
}

static int snapshot_path(char *path, size_t size, const char *directory, const char *name) {
    if (strcmp(name, HV_PAUSE_SLOT) && !hv_live_snapshot_valid_name(name)) { errno = EINVAL; return -1; }
    int length = snprintf(path, size, "%s/%s.hvs", directory, name);
    if (length < 0 || (size_t)length >= size) { errno = ENAMETOOLONG; return -1; }
    return 0;
}

int hv_live_snapshot_consume_pause(const char *directory) {
    char path[4096];
    if (snapshot_path(path, sizeof path, directory, HV_PAUSE_SLOT)) return -1;
    int dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    char consumed[4096];
    int length = snprintf(consumed, sizeof consumed, "%s/.consumed-pause.hvs", directory);
    if (length < 0 || (size_t)length >= sizeof consumed) { close(dir); errno = ENAMETOOLONG; return -1; }
    if (rename(path, consumed)) {
        int missing = errno == ENOENT;
        close(dir);
        return missing ? 0 : -1;
    }
    if (fsync(dir)) {
        int failure = errno;
        /* No vCPU can write yet; put the unconsumed checkpoint back for retry. */
        if (!rename(consumed, path)) fsync(dir);
        close(dir);
        errno = failure;
        return -1;
    }
    /* The durable rename is the commit point. Leftovers are never offered for restore. */
    if (!unlink(consumed)) fsync(dir);
    close(dir);
    return 0;
}

static int valid_gpu_flags(uint32_t flags) {
    return !(flags & ~HV_SNAPSHOT_GPU_FLAGS) &&
        (!(flags & HV_SNAPSHOT_GPU_RESUME) || (flags & HV_SNAPSHOT_GPU_BACKEND)) &&
        (!(flags & HV_SNAPSHOT_GPU_CONTEXTS) ||
         ((flags & HV_SNAPSHOT_GPU_BACKEND) && !(flags & (HV_SNAPSHOT_GPU_VENUS | HV_SNAPSHOT_GPU_RESUME))));
}

int hv_live_snapshot_settings(const char *directory, const char *name, uint64_t *memory_mb, int *cores,
                             uint32_t *gpu_flags) {
    char path[4096];
    if (snapshot_path(path, sizeof path, directory, name)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    SnapshotHeader h = {0};
    int result = hv_snapshot_io(fd, 0, &h, sizeof h, 0);
    struct stat st;
    int invalid = fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        h.file_bytes != (uint64_t)st.st_size;
    close(fd);
    if (result || invalid || memcmp(h.build_id, build_id, sizeof h.build_id) || h.magic != magic || h.ram < (1024ull << 20) || !hv_winvirt_ram_layout_valid(h.ram) ||
        !valid_gpu_flags(h.gpu_flags) ||
        (h.ram & ((1u << 20) - 1)) || h.cores < 4 || h.cores > HV_MAX_CPUS) return -1;
    *memory_mb = h.ram >> 20;
    *cores = h.cores;
    *gpu_flags = h.gpu_flags;
    return 0;
}

typedef struct {
    struct iovec parts[192];
    unsigned count;
    size_t size;
} State;

static void part(State *state, void *data, size_t size) {
    if (state->count == sizeof state->parts / sizeof *state->parts) abort();
    state->parts[state->count++] = (struct iovec){data, size};
    state->size += size;
}

#define FIELD(p, name) part(state, &(p)->name, sizeof (p)->name)
#define RANGE(p, from, to) part(state, &(p)->from, (char *)&(p)->to - (char *)&(p)->from)
#define TAIL(p, from) part(state, &(p)->from, sizeof *(p) - ((char *)&(p)->from - (char *)(p)))

/* Save guest state only. Locks, translated code, FDs and runtime pointers stay live. */
static void device_state(HvWinVirt *b, State *state) {
    for (int i = 0; i < b->ncpus; i++) {
        HvCpu *c = &b->cpu[i];
        RANGE(c, x, exit_routine);
        RANGE(c, v, helper_routine);
        RANGE(c, tpidr_el0, exit_req);
        FIELD(c, el0_cnt);
        RANGE(c, excl_addr, host_sp);
#ifdef __ANDROID__
        RANGE(c, ttbr0_el1, cross_buffer); /* exclude derived cross-page host pointers and scratch */
#else
        RANGE(c, ttbr0_el1, tlb);
#endif
        RANGE(c, el, sctlr_seen);
        RANGE(c, cntv_ctl, mpidr);
        FIELD(c, off);
    }
    TAIL(b->gic, ctlr);
    size_t its_size;
    void *its = hv_gicv3_its_state(b->its, &its_size);
    part(state, its, its_size);
    RANGE(b->uart, cr, output);
    TAIL(b->rtc, mr);
    TAIL(b->gpio, data);
    TAIL(b->flash1, cmd);
    RANGE(b->fw_cfg, cur_sel, fixed);
    for (int i = 0; i < b->fw_cfg->nfiles; i++)
        if (b->fw_cfg->files[i].writable)
            part(state, b->fw_cfg->files[i].data, b->fw_cfg->files[i].len);
    FIELD(b, ged_events);
    FIELD(b->pcie, line_count);
    for (int i = 0; i < HV_PCI_SLOTS; i++) {
        HvPciDev *pci = b->pcie->dev[i];
        if (!pci) continue;
        FIELD(pci, config);
        FIELD(pci, intx);
        RANGE(pci, msix_pba, opaque);
    }
    HvPciDev *bridge = &b->pcie->bridge;
    FIELD(bridge, config);
    HvNvme *drives[] = {b->nvme0, b->nvme1};
    for (unsigned i = 0; i < 2; i++)
        if (drives[i]) RANGE(drives[i], intms, io_buf);
    RANGE(b->usb, usbcmd, cdrom);
    for (int i = 0; i < 2; i++) TAIL(&b->usb->cdrom[i], cbw);
    RANGE(b->usb, reports, host_device);
    HvVirtio *virtio[] = {&b->net->vio, &b->gpu->vio, &b->serial->vio};
    for (unsigned i = 0; i < sizeof virtio / sizeof *virtio; i++)
        RANGE(virtio[i], driver_features, notify);
    TAIL(b->serial, device_ready);
    FIELD(b->gpu, scanout_resource);
    FIELD(b->gpu, pending_scanout_resource);
    FIELD(b->gpu, next_fence);
    if (b->hda) RANGE(b->hda, gctl, tx_ring);
}

#undef FIELD
#undef RANGE
#undef TAIL

typedef struct {
    uint32_t id, format, width, height, backing_count;
    uint32_t reserved;
} Graphic;

static void free_graphics(HvVirtioGpuResource *head) {
    while (head) {
        HvVirtioGpuResource *next = head->next;
        free(head->backing);
        free(head->iov);
        free(head->shadow);
        free(head);
        head = next;
    }
}

static int graphics_io(int fd, uint64_t *offset, uint64_t end,
                       HvVirtioGpuResource **head, int save) {
    HvVirtioGpuResource **link = head;
    for (;;) {
        HvVirtioGpuResource *r = *link;
        Graphic g = {0};
        if (save && r) {
            if (r->backend || !r->shadow) { errno = ENOTSUP; return -1; }
            g = (Graphic){r->id, r->format, r->width, r->height, r->nbacking, 0};
        }
        if ((!save && (end < *offset || end - *offset < sizeof g)) ||
            hv_snapshot_io(fd, *offset, &g, sizeof g, save) != 0) return -1;
        *offset += sizeof g;
        if (!g.id) return 0;
        if (!save) {
            if (g.width < 64 || g.width > 8192 || g.height < 64 || g.height > 8192 ||
                (g.format != 1 && g.format != 2) || g.backing_count > HV_GPU_MAX_BACKING) return -1;
            r = calloc(1, sizeof *r);
            if (!r) return -1;
            *link = r;
            r->id = g.id;
            r->format = g.format;
            r->width = g.width;
            r->height = g.height;
            r->stride = g.width * 4;
            r->shadow_size = r->stride * g.height;
            r->nbacking = g.backing_count;
        }
        size_t backing_size = r->nbacking * sizeof r->backing[0];
        if (!save) {
            if (end - *offset < backing_size + r->shadow_size) return -1;
            if (backing_size && !(r->backing = malloc(backing_size))) return -1;
            r->shadow = malloc(r->shadow_size);
            if (!r->shadow) return -1;
        }
        if (backing_size && hv_snapshot_io(fd, *offset, r->backing, backing_size, save) != 0) return -1;
        *offset += backing_size;
        if (hv_snapshot_io(fd, *offset, r->shadow, r->shadow_size, save) != 0) return -1;
        *offset += r->shadow_size;
        link = &r->next;
    }
}

typedef struct {
    uint32_t magic, count;
    uint32_t output[HV_GPU_SCANOUTS][10];
} ScreenState;

/* Optional trailer keeps existing single-display checkpoints readable. */
static int screen_state_io(int fd, uint64_t *at, uint64_t end, HvVirtioGpu *gpu,
                            ScreenState *screens, int save) {
    if (save) {
        screens->magic = 0x32524353; /* SCR2 */
        screens->count = HV_GPU_SCANOUTS;
        for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
            HvGpuScanout *out = &gpu->outputs[i];
            uint32_t *v = screens->output[i];
            v[0] = i ? out->resource : gpu->scanout_resource;
            v[1] = i ? out->pending : gpu->pending_scanout_resource;
            v[2] = out->x; v[3] = out->y; v[4] = out->width; v[5] = out->height;
            v[6] = out->pending_x; v[7] = out->pending_y;
            v[8] = out->pending_width; v[9] = out->pending_height;
        }
    } else if (*at == end) return 0;
    else if (*at > end || end - *at != sizeof *screens) return -1;
    if (hv_snapshot_io(fd, *at, screens, sizeof *screens, save)) return -1;
    *at += sizeof *screens;
    if (screens->magic != 0x32524353 || screens->count != HV_GPU_SCANOUTS) return -1;
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
        uint32_t *v = screens->output[i];
        for (unsigned j = 2; j < 10; j++) if (v[j] > 8192) return -1;
    }
    return 0;
}

typedef struct {
    uint32_t id, flags, nlen;
    char name[64];
} ContextState;

static void free_contexts(HvGpuContext *contexts) {
    while (contexts) {
        HvGpuContext *next = contexts->next;
        if (contexts->archive_tag) close(contexts->archive_fd);
        free(contexts);
        contexts = next;
    }
}

/* CTX2 is ContextState followed by tag, byte length, and renderer archive.
 * CTX1 remains readable as pristine metadata-only contexts. Limit all archives
 * together to 256 MiB so malformed snapshots cannot exhaust scratch storage. */
#define CONTEXT_ARCHIVE_LIMIT (256ull << 20)
static int archive_temp(const char *directory) {
    char path[4096];
    if (snprintf(path, sizeof path, "%s/.gpu-archive-XXXXXX", directory) >= (int)sizeof path) {
        errno = ENAMETOOLONG; return -1;
    }
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    if (unlink(path) || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        int failure = errno;
        close(fd);
        unlink(path);
        errno = failure;
        return -1;
    }
    return fd;
}

static int archive_copy(int snapshot, uint64_t *at, int archive, uint64_t bytes, int save) {
    uint8_t buffer[65536];
    for (uint64_t pos = 0; pos < bytes;) {
        size_t size = bytes - pos < sizeof buffer ? bytes - pos : sizeof buffer;
        if (hv_snapshot_io(save ? archive : snapshot, save ? pos : *at, buffer, size, 0) ||
            hv_snapshot_io(save ? snapshot : archive, save ? *at : pos, buffer, size, 1)) return -1;
        pos += size; *at += size;
    }
    return 0;
}

static int prepare_archives(HvVirtioGpu *gpu, const char *directory, HvGpuContext **contexts) {
    HvGpuContext **tail = contexts;
    uint64_t total = 0;
    unsigned count = 0;
    for (HvGpuContext *c = gpu->contexts; c; c = c->next) {
        if (++count > 4096) { errno = EOVERFLOW; return -1; }
        HvGpuContext *copy = calloc(1, sizeof *copy);
        if (!copy) return -1;
        *copy = *c; copy->next = NULL; copy->archive_tag = 0;
        *tail = copy; tail = &copy->next;
        copy->archive_fd = archive_temp(directory);
        if (copy->archive_fd < 0) return -1;
        if (hv_virtio_gpu_context_archive(gpu, c->id, 0, copy->archive_fd, &copy->archive_tag)) {
            close(copy->archive_fd); copy->archive_fd = -1; return -1;
        }
        struct stat st;
        if (fstat(copy->archive_fd, &st) || st.st_size < 24 ||
            (uint64_t)st.st_size > CONTEXT_ARCHIVE_LIMIT - total) {
            errno = EOVERFLOW; return -1;
        }
        total += st.st_size;
    }
    return 0;
}

static int contexts_io(int fd, uint64_t *at, uint64_t end,
                       HvGpuContext **contexts, int save, const char *directory) {
    uint32_t header[2] = {0x32585443u, 0}; /* CTX2 */
    if (save) {
        for (HvGpuContext *c = *contexts; c; c = c->next)
            if (++header[1] > 4096) { errno = EOVERFLOW; return -1; }
    } else if (*at > end || end - *at < sizeof header) return -1;
    if (hv_snapshot_io(fd, *at, header, sizeof header, save)) return -1;
    *at += sizeof header;
    int archives = header[0] == 0x32585443u;
    if ((!archives && header[0] != 0x31585443u) || !header[1] || header[1] > 4096) return -1;
    HvGpuContext **link = contexts;
    uint64_t total = 0;
    for (uint32_t i = 0; i < header[1]; i++) {
        HvGpuContext *c = *link;
        ContextState record = {0};
        if (save) {
            record.id = c->id; record.flags = c->flags; record.nlen = c->nlen;
            if (record.nlen > sizeof record.name) return -1;
            memcpy(record.name, c->name, record.nlen);
        }
        if ((!save && (*at > end || end - *at < sizeof record)) ||
            hv_snapshot_io(fd, *at, &record, sizeof record, save)) return -1;
        *at += sizeof record;
        if (!record.id || record.flags != HV_GPU_CAPSET_NEPTUNE || record.nlen > sizeof record.name)
            return -1;
        if (!save) {
            for (HvGpuContext *previous = *contexts; previous; previous = previous->next)
                if (previous->id == record.id) return -1;
            c = calloc(1, sizeof *c);
            if (!c) return -1;
            c->archive_fd = -1;
            c->id = record.id; c->flags = record.flags; c->nlen = record.nlen;
            memcpy(c->name, record.name, record.nlen);
            *link = c;
        }
        if (archives) {
            uint64_t info[2] = {c->archive_tag, 0};
            if (save) {
                struct stat st;
                if (fstat(c->archive_fd, &st) || st.st_size < 0) return -1;
                info[1] = st.st_size;
            }
            if ((!save && (*at > end || end - *at < sizeof info)) ||
                hv_snapshot_io(fd, *at, info, sizeof info, save)) return -1;
            *at += sizeof info;
            if (!info[0] || info[1] < 24 || info[1] > CONTEXT_ARCHIVE_LIMIT - total ||
                (!save && (*at > end || info[1] > end - *at))) return -1;
            total += info[1];
            if (!save) {
                c->archive_fd = archive_temp(directory);
                if (c->archive_fd < 0) return -1;
                c->archive_tag = info[0];
            }
            if (archive_copy(fd, at, c->archive_fd, info[1], save) ||
                lseek(c->archive_fd, 0, SEEK_SET) < 0) return -1;
        }
        link = &c->next;
    }
    return save || *at == end ? 0 : -1;
}

static int valid_screens(const ScreenState *screens, HvVirtioGpuResource *resources) {
    if (!screens->magic) return 1;
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
        const uint32_t *v = screens->output[i];
        for (unsigned j = 0; j < 2; j++) {
            if (!v[j]) continue;
            HvVirtioGpuResource *r = resources;
            while (r && r->id != v[j]) r = r->next;
            unsigned rect = j ? 6 : 2;
            if (!r || !v[rect + 2] || !v[rect + 3] ||
                (uint64_t)v[rect] + v[rect + 2] > r->width ||
                (uint64_t)v[rect + 1] + v[rect + 3] > r->height) return 0;
        }
    }
    return 1;
}

static void save_frame(HvWinVirt *b, SnapshotHeader *header) {
    HvFbDisplay *fb = b->fb;
    if (!fb->active) return;
    header->frame_pa = fb->fb_pa;
    header->width = fb->width;
    header->height = fb->height;
    header->stride = fb->stride;
    header->fourcc = fb->fourcc;
    for (HvVirtioGpuResource *r = b->gpu->resources; r; r = r->next)
        if (r->shadow && (uintptr_t)fb->fb_host >= (uintptr_t)r->shadow &&
            (uintptr_t)fb->fb_host - (uintptr_t)r->shadow < r->shadow_size)
            header->frame_resource = r->id;
}

static const uint8_t *frame_pixels(HvWinVirt *b, SnapshotHeader *h, HvVirtioGpuResource *resources) {
    if (!h->width || !h->height || h->width > 8192 || h->height > 8192 ||
        h->stride < h->width * 4 || h->stride > 8192 * 4) return NULL;
    uint64_t bytes = (uint64_t)h->stride * (h->height - 1) + (uint64_t)h->width * 4;
    if (!h->frame_resource) return hv_phys_ptr(b->m, h->frame_pa, bytes);
    for (HvVirtioGpuResource *r = resources; r; r = r->next)
        if (r->id == h->frame_resource) {
            uint64_t offset = r->nbacking && h->frame_pa >= r->backing[0].addr ?
                h->frame_pa - r->backing[0].addr : 0;
            if (offset <= r->shadow_size && bytes <= r->shadow_size - offset) return r->shadow + offset;
        }
    return NULL;
}

static int snapshot_checksum(int fd, uint64_t bytes, uint32_t *checksum,
                             HvSnapshotProgress progress) {
    uint8_t *buffer = malloc(1u << 20);
    if (!buffer) return -1;
    uLong crc = crc32(0, Z_NULL, 0);
    const uint64_t field = offsetof(SnapshotHeader, checksum);
    for (uint64_t at = 0; at < bytes;) {
        size_t count = bytes - at < (1u << 20) ? bytes - at : (1u << 20);
        if (hv_snapshot_io(fd, at, buffer, count, 0)) { free(buffer); return -1; }
        for (size_t i = 0; i < sizeof(uint32_t); i++)
            if (field + i >= at && field + i - at < count) buffer[field + i - at] = 0;
        crc = crc32(crc, buffer, (uInt)count);
        at += count;
        if (progress) progress("校验暂停文件", at, bytes);
    }
    free(buffer);
    *checksum = (uint32_t)crc;
    return 0;
}

static int ram_io(int fd, uint64_t at, uint8_t *ram, uint64_t bytes, int save,
                  HvSnapshotProgress progress) {
    for (uint64_t done = 0; done < bytes;) {
        size_t count = bytes - done < (8u << 20) ? bytes - done : (8u << 20);
        if (hv_snapshot_io(fd, at + done, ram + done, count, save)) return -1;
        done += count;
        if (progress) progress(save ? "保存虚拟机内存" : "恢复虚拟机内存", done, bytes);
    }
    return 0;
}

int hv_live_snapshot(HvWinVirt *b, HvDisk *disk, const char *directory, const char *name,
                     uint64_t media_id, int save, HvSnapshotProgress progress) {
    if (hv_nvme_drain(b->nvme0) || hv_nvme_drain(b->nvme1)) return -1;
    char path[4096], temporary[4096];
    if (snapshot_path(path, sizeof path, directory, name)) return -1;
    if (snprintf(temporary, sizeof temporary, "%s/.saving-XXXXXX", directory) >= (int)sizeof temporary) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = save ? mkstemp(temporary) : open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    int worker_paused = 0;
    if (b->gpu->worker_started) {
        pthread_mutex_lock(&b->gpu->worker_mu);
        worker_paused = b->gpu->worker_paused;
        pthread_mutex_unlock(&b->gpu->worker_mu);
        hv_virtio_gpu_pause_worker(b->gpu, 1);
    }
    int result = -1;
    State state = {0};
    device_state(b, &state);
    const char *protocol = getenv("HV_GPU_PROTOCOL");
    int venus = protocol && !strcmp(protocol, "venus");
    SnapshotHeader h = {.magic = magic, .ram = b->ram_size, .media = media_id,
        .ticks = hv_counter() - b->m->counter_bias, .state = state.size, .cores = b->ncpus,
        .gpu_flags = (b->gpu->backend.available ? HV_SNAPSHOT_GPU_BACKEND : 0u) |
                     (b->gpu_resume_required ? HV_SNAPSHOT_GPU_RESUME : 0u) |
                     (venus ? HV_SNAPSHOT_GPU_VENUS : 0u) |
                     (save && b->gpu->contexts ? HV_SNAPSHOT_GPU_CONTEXTS : 0u)};
    memcpy(h.build_id, build_id, sizeof h.build_id);
    SnapshotHeader loaded;
    ScreenState screens = {0};
    struct HvDiskOverlay *replacement = NULL;
    HvVirtioGpuResource *graphics = NULL;
    HvGpuContext *contexts = NULL;
    uint8_t *small = NULL;
    uint64_t at = sizeof h;
    uint64_t ram_at = at + state.size + b->flash1->size;
    uint64_t graphics_at = ram_at + b->ram_size;
    errno = EINVAL;
    if (save) {
        if (hv_virtio_gpu_snapshot_check(b->gpu) ||
            ((h.gpu_flags & HV_SNAPSHOT_GPU_CONTEXTS) &&
             prepare_archives(b->gpu, directory, &contexts))) goto done;
        struct statvfs space;
        uint64_t needed = graphics_at + sizeof(Graphic) + sizeof(ScreenState);
        if (h.gpu_flags & HV_SNAPSHOT_GPU_CONTEXTS) {
            unsigned count = 0;
            needed += sizeof(uint32_t) * 2;
            for (HvGpuContext *c = contexts; c; c = c->next) {
                if (++count > 4096) { errno = EOVERFLOW; goto done; }
                struct stat archive;
                if (fstat(c->archive_fd, &archive)) goto done;
                needed += sizeof(ContextState) + 2 * sizeof(uint64_t) + archive.st_size;
            }
        }
        for (HvVirtioGpuResource *r = b->gpu->resources; r; r = r->next) {
            if (r->backend || !r->shadow) { errno = ENOTSUP; goto done; }
            needed += sizeof(Graphic) + r->nbacking * sizeof r->backing[0] + r->shadow_size;
        }
        if (statvfs(directory, &space)) goto done;
        if (space.f_frsize && needed / space.f_frsize + !!(needed % space.f_frsize) > space.f_bavail) {
            errno = ENOSPC;
            goto done;
        }
        pthread_mutex_lock(&b->usb->mu);
        save_frame(b, &h);
        h.gpu_edid_queried = !!b->gpu->edid_queried;
        small = malloc(state.size);
        if (!small) {
            pthread_mutex_unlock(&b->usb->mu);
            goto done;
        }
        size_t position = 0;
        for (unsigned i = 0; i < state.count; i++) {
            struct iovec *p = &state.parts[i];
            memcpy(small + position, p->iov_base, p->iov_len);
            position += p->iov_len;
        }
        pthread_mutex_unlock(&b->usb->mu);
        if (hv_snapshot_io(fd, at, small, state.size, 1) ||
            hv_snapshot_io(fd, at + state.size, b->flash1->data, b->flash1->size, 1) ||
            ram_io(fd, ram_at, b->ram, b->ram_size, 1, progress)) goto done;
        at = graphics_at;
        if (graphics_io(fd, &at, 0, &b->gpu->resources, 1) ||
            screen_state_io(fd, &at, 0, b->gpu, &screens, 1) ||
            ((h.gpu_flags & HV_SNAPSHOT_GPU_CONTEXTS) &&
             contexts_io(fd, &at, 0, &contexts, 1, directory)) ||
            (disk->overlay && hv_disk_overlay_snapshot(disk->overlay, fd, at, 1))) goto done;
        h.graphics = at - graphics_at;
        struct stat complete;
        if (fstat(fd, &complete)) goto done;
        h.file_bytes = complete.st_size;
        if (hv_snapshot_io(fd, 0, &h, sizeof h, 1) ||
            snapshot_checksum(fd, h.file_bytes, &h.checksum, progress) ||
            hv_snapshot_io(fd, offsetof(SnapshotHeader, checksum), &h.checksum, sizeof h.checksum, 1) ||
            fsync(fd)) goto done;
        int dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) goto done;
        if (rename(temporary, path) == 0) {
            result = fsync(dir);
            if (result && !strcmp(name, HV_PAUSE_SLOT)) {
                int sync_error = errno;
                unlink(path);
                errno = sync_error;
            }
        }
        close(dir);
    } else {
        struct stat stat;
        if (fstat(fd, &stat) || !S_ISREG(stat.st_mode) || (uint64_t)stat.st_size < graphics_at ||
            hv_snapshot_io(fd, 0, &loaded, sizeof loaded, 0) ||
            loaded.magic != h.magic || loaded.media != h.media || loaded.cores != h.cores ||
            loaded.file_bytes != (uint64_t)stat.st_size ||
            memcmp(loaded.build_id, build_id, sizeof loaded.build_id) ||
            !valid_gpu_flags(loaded.gpu_flags) ||
            ((loaded.gpu_flags ^ h.gpu_flags) & (HV_SNAPSHOT_GPU_BACKEND | HV_SNAPSHOT_GPU_VENUS)) ||
            loaded.ram != h.ram || loaded.state != h.state ||
            loaded.graphics > (uint64_t)stat.st_size - graphics_at) goto done;
        uint32_t checksum;
        if (snapshot_checksum(fd, loaded.file_bytes, &checksum, progress) || checksum != loaded.checksum) {
            errno = EILSEQ;
            goto done;
        }
        small = malloc(state.size);
        if (disk->overlay) {
            replacement = hv_disk_overlay_open(disk, directory);
            if (!replacement) goto done;
        }
        if (!small || hv_snapshot_io(fd, at, small, state.size, 0)) goto done;
        at = graphics_at;
        uint64_t graphics_end = graphics_at + loaded.graphics;
        if (graphics_io(fd, &at, graphics_end, &graphics, 0)) goto done;
        int has_contexts = !!(loaded.gpu_flags & HV_SNAPSHOT_GPU_CONTEXTS);
        if (has_contexts && (graphics || at > graphics_end || graphics_end - at < sizeof screens)) goto done;
        if (screen_state_io(fd, &at, has_contexts ? at + sizeof screens : graphics_end,
                            b->gpu, &screens, 0) ||
            (has_contexts && contexts_io(fd, &at, graphics_end, &contexts, 0, directory)) ||
            !valid_screens(&screens, graphics) ||
            (replacement ? hv_disk_overlay_snapshot(replacement, fd, at, 0) : at != (uint64_t)stat.st_size))
            goto done;
        const uint8_t *frame = frame_pixels(b, &loaded, graphics);
        if (loaded.width && !frame) goto done;
        if (has_contexts && hv_virtio_gpu_restore_contexts(b->gpu, contexts)) goto done;
        result = -2;
        if (hv_snapshot_io(fd, sizeof h + state.size, b->flash1->data, b->flash1->size, 0) ||
            ram_io(fd, ram_at, b->ram, b->ram_size, 0, progress)) goto done;
        size_t position = 0;
        pthread_mutex_lock(&b->usb->mu);
        for (unsigned i = 0; i < state.count; i++) {
            struct iovec *p = &state.parts[i];
            memcpy(p->iov_base, small + position, p->iov_len);
            position += p->iov_len;
        }
        pthread_mutex_unlock(&b->usb->mu);
        hv_fb_display_use_ramfb(b->fb);
        for (unsigned i = 1; i < HV_GPU_SCANOUTS; i++)
            hv_fb_display_clear_frame(hv_virtio_gpu_output(b->gpu, i));
        free_graphics(b->gpu->resources);
        b->gpu->resources = graphics;
        b->gpu->edid_queried = loaded.gpu_edid_queried == 1;
        b->gpu_resume_required = !!(loaded.gpu_flags & HV_SNAPSHOT_GPU_RESUME);
        graphics = NULL;
        if (frame && (loaded.frame_resource || !b->fb->active || b->fb->fb_pa != loaded.frame_pa))
            hv_fb_display_set_frame(b->fb, loaded.frame_pa, frame, loaded.width,
                loaded.height, loaded.stride, loaded.fourcc);
        for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
            HvGpuScanout *out = &b->gpu->outputs[i];
            uint32_t *v = screens.output[i];
            out->resource = v[0]; out->pending = v[1];
            out->x = v[2]; out->y = v[3]; out->width = v[4]; out->height = v[5];
            out->pending_x = v[6]; out->pending_y = v[7];
            out->pending_width = v[8]; out->pending_height = v[9];
        }
        hv_virtio_gpu_restore_outputs(b->gpu);
        if (b->hda) {
            atomic_store(&b->hda->tx_written, 0);
            atomic_store(&b->hda->tx_consumed, 0);
            atomic_store(&b->hda->rx_written, 0);
            atomic_store(&b->hda->rx_consumed, 0);
            struct timespec audio_time;
            clock_gettime(CLOCK_MONOTONIC, &audio_time);
            uint64_t ns = (uint64_t)audio_time.tv_sec * 1000000000ull + audio_time.tv_nsec;
            for (int i = 0; i < HV_HDA_NSTREAMS; i++) b->hda->st[i].last_ns = ns;
        }
        hv_xhci_release_keys(b->usb);
        hv_xhci_host_usb_reconcile(b->usb);
        hv_disk_overlay_close(disk->overlay);
        disk->overlay = replacement;
        replacement = NULL;
        b->m->counter_bias = hv_counter() - loaded.ticks;
        hv_flush_blocks(b->m);
        for (int i = 0; i < b->ncpus; i++) hv_tlb_flush(&b->cpu[i]);
        hv_gicv3_update(b->gic);
        result = 0;
    }
done:;
    int saved_errno = errno;
    close(fd);
    if (save && result != 0) unlink(temporary);
    free(small);
    hv_disk_overlay_close(replacement);
    free_graphics(graphics);
    free_contexts(contexts);
    if (!worker_paused) hv_virtio_gpu_pause_worker(b->gpu, 0);
    errno = saved_errno;
    return result;
}
