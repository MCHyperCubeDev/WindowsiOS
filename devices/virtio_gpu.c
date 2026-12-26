#include "virtio_gpu.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __ANDROID__
#include "gpu_trace.h"
#include "platform.h"
#include <unistd.h>
#endif

#define CTRLQ 0
#define CURSORQ 1

#define CMD_GET_DISPLAY_INFO 0x0100
#define CMD_RESOURCE_CREATE_2D 0x0101
#define CMD_RESOURCE_UNREF 0x0102
#define CMD_SET_SCANOUT 0x0103
#define CMD_RESOURCE_FLUSH 0x0104
#define CMD_TRANSFER_TO_HOST_2D 0x0105
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define CMD_RESOURCE_DETACH_BACKING 0x0107
#define CMD_GET_CAPSET_INFO 0x0108
#define CMD_GET_CAPSET 0x0109
#define CMD_GET_EDID 0x010a
#define CMD_RESOURCE_CREATE_BLOB 0x010c
#define CMD_SET_SCANOUT_BLOB 0x010d
#define CMD_RESOURCE_ASSIGN_UUID 0x010b
#define CMD_CTX_CREATE 0x0200
#define CMD_CTX_DESTROY 0x0201
#define CMD_CTX_ATTACH_RESOURCE 0x0202
#define CMD_CTX_DETACH_RESOURCE 0x0203
#define CMD_RESOURCE_CREATE_3D 0x0204
#define CMD_TRANSFER_TO_HOST_3D 0x0205
#define CMD_TRANSFER_FROM_HOST_3D 0x0206
#define CMD_SUBMIT_3D 0x0207
#define CMD_RESOURCE_MAP_BLOB 0x0208
#define CMD_RESOURCE_UNMAP_BLOB 0x0209
#define CMD_UPDATE_CURSOR 0x0300
#define CMD_MOVE_CURSOR 0x0301

#define RESP_OK_NODATA 0x1100
#define RESP_OK_DISPLAY_INFO 0x1101
#define RESP_OK_EDID 0x1104
#define RESP_OK_CAPSET_INFO 0x1102
#define RESP_OK_CAPSET 0x1103
#define RESP_OK_MAP_INFO 0x1106
#define RESP_ERR_UNSPEC 0x1200
#define RESP_ERR_INVALID_SCANOUT 0x1202
#define RESP_ERR_INVALID_RESOURCE 0x1203
#define RESP_ERR_INVALID_CONTEXT_ID 0x1204
#define RESP_ERR_INVALID_PARAMETER 0x1205

#define FEATURE_VIRGL (1ull << 0)
#define FEATURE_EDID (1ull << 1)
#define FEATURE_RESOURCE_BLOB (1ull << 3)
#define FEATURE_CONTEXT_INIT (1ull << 4)
#define FEATURE_DROIDVM_VRAM_BUDGET (1ull << 8)
#define CAPSET_VENUS 4
#define CAPSET_NEPTUNE 7
#define CONTEXT_CAPSET_MASK 0xffu
#define VRAM_BUDGET (512ull << 20)
#define SHMEM_SIZE (8ull << 30)
#define MAX_SUBMIT_SIZE (16u << 20)

#define FORMAT_B8G8R8A8 1
#define FORMAT_B8G8R8X8 2

static uint32_t scanout_fourcc(uint32_t format) {
    switch (format) {
    case FORMAT_B8G8R8A8: return HV_FB_AR24;
    case FORMAT_B8G8R8X8: return HV_FB_XR24;
    case 67: return HV_FB_AB24;  /* R8G8B8A8_UNORM */
    case 134: return HV_FB_XB24; /* R8G8B8X8_UNORM */
    case 8: return HV_FB_AB30;   /* R10G10B10A2_UNORM */
    default: return 0;
    }
}

#pragma pack(push, 1)
typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t ring_idx;
    uint8_t padding[3];
} GpuHdr;

typedef struct {
    struct {
        uint32_t x, y, width, height;
    } rect;
    uint32_t enabled;
    uint32_t flags;
} GpuDisplayOne;

typedef struct {
    GpuHdr hdr;
    GpuDisplayOne pmodes[16];
} GpuDisplayInfo;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} GpuCreate2d;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t padding;
} GpuResourceId;

typedef struct {
    GpuHdr hdr;
    struct {
        uint32_t x, y, width, height;
    } rect;
    uint32_t scanout_id;
    uint32_t resource_id;
} GpuSetScanout;

typedef struct {
    GpuHdr hdr;
    struct {
        uint32_t x, y, width, height;
    } rect;
    uint32_t resource_id;
    uint32_t padding;
} GpuFlush;

typedef struct {
    GpuHdr hdr;
    struct {
        uint32_t x, y, width, height;
    } rect;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} GpuTransfer2d;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
} GpuAttach;

typedef struct {
    GpuHdr hdr;
    uint32_t scanout;
    uint32_t padding;
} GpuGetEdid;

typedef struct {
    GpuHdr hdr;
    uint32_t size;
    uint32_t padding;
    uint8_t edid[1024];
} GpuEdid;

typedef struct {
    GpuHdr hdr;
    uint32_t capset_index;
    uint32_t padding;
} GpuCapsetInfo;

typedef struct {
    GpuHdr hdr;
    uint32_t capset_id;
    uint32_t max_version;
    uint32_t max_size;
    uint32_t padding;
} GpuCapsetInfoResp;

typedef struct {
    GpuHdr hdr;
    uint32_t capset_id;
    uint32_t capset_version;
} GpuCapset;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t blob_mem;
    uint32_t blob_flags;
    uint32_t nr_entries;
    uint64_t blob_id;
    uint64_t size;
} GpuCreateBlob;

typedef struct {
    GpuHdr hdr;
    uint32_t nlen;
    uint32_t context_init;
    uint8_t debug_name[64];
} GpuCtxCreate;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
} GpuCreate3d;

typedef struct {
    GpuHdr hdr;
    HvGpuBox box;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
} GpuTransfer3d;

typedef struct {
    GpuHdr hdr;
    uint32_t size;
    uint32_t padding;
} GpuSubmit;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t padding;
    uint64_t offset;
} GpuMapBlob;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t padding;
} GpuResourceCtx;

typedef struct {
    GpuHdr hdr;
    uint32_t resource_id;
    uint32_t padding;
} GpuAssignUuid;

typedef struct {
    GpuHdr hdr;
    struct { uint32_t x, y, width, height; } rect;
    uint32_t scanout_id;
    uint32_t resource_id;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t padding;
    uint32_t strides[4];
    uint32_t offsets[4];
} GpuSetScanoutBlob;
#pragma pack(pop)

_Static_assert(sizeof(GpuHdr) == 24, "virtio GPU control header ABI");
_Static_assert(sizeof(GpuDisplayOne) == 24, "virtio GPU display ABI");
_Static_assert(sizeof(GpuDisplayInfo) == 408, "virtio GPU display response ABI");
_Static_assert(sizeof(GpuCreateBlob) == 56, "virtio GPU blob ABI");
_Static_assert(sizeof(GpuCreate3d) == 72, "virtio GPU 3D ABI");
_Static_assert(sizeof(GpuTransfer3d) == 72, "virtio GPU transfer ABI");
_Static_assert(sizeof(GpuCtxCreate) == 96, "virtio GPU context ABI");
_Static_assert(sizeof(GpuSubmit) == 32, "virtio GPU submit ABI");
_Static_assert(sizeof(GpuMapBlob) == 40, "virtio GPU map ABI");

struct HvGpuPending {
    HvGpuPending *next;
    HvVirtqElem element;
    uint32_t token, ctx_id, ring_idx, length, command;
    int queue, context_fence, done;
    uint8_t response[];
};

static int begin_response(HvVirtioGpu *g) {
    if (!g->worker_started) return 1;
    hv_dev_lock(g->vio.m);
    if (g->worker_epoch == __atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE)) return 1;
    __atomic_fetch_add(&g->worker_stale, 1, __ATOMIC_RELAXED);
    hv_dev_unlock(g->vio.m);
    return 0;
}

static void end_response(HvVirtioGpu *g, int q) {
    if (!g->worker_started) return;
    hv_virtio_queue_interrupt(&g->vio, q);
    hv_dev_unlock(g->vio.m);
}

static int response_now(HvVirtio *v, int q, const HvVirtqElem *e, const void *response, uint32_t len) {
    HvVirtioGpu *g = v->dev;
    if (!begin_response(g)) return 0;
    uint32_t writable = hv_virtq_writable(e);
    GpuHdr error = { .type = RESP_ERR_INVALID_PARAMETER };
    uint32_t written = len;
    if (writable < len && len >= sizeof error) {
        memcpy(&error, response, sizeof error);
        error.type = RESP_ERR_INVALID_PARAMETER;
        response = &error;
        written = sizeof error;
    }
    if (writable < written) written = 0;
    if (written) written = hv_virtq_write(v, e, 0, response, written);
    hv_virtq_push(v, q, e, written);
    end_response(g, q);
    return 1;
}

static void fence_done_ctx0(void *cookie, uint32_t fence_id);

static uint32_t backend_capset_id(const HvVirtioGpu *g) {
    return g->backend.capset_id ? g->backend.capset_id : CAPSET_NEPTUNE;
}

static int backend_has_capset(const HvVirtioGpu *g, uint32_t id) {
    return g->backend.available && (id == backend_capset_id(g) ||
        (id == HV_GPU_CAPSET_VIRGL2 && g->backend.virgl2_size));
}

static void backend_capset_info(HvVirtioGpu *g, uint32_t id, uint32_t *version, uint32_t *size) {
    if (id == HV_GPU_CAPSET_VIRGL2) {
        *version = g->backend.virgl2_version;
        *size = g->backend.virgl2_size;
        return;
    }
    *version = g->backend.capset_version;
    *size = g->backend.capset_size;
    if (!*size && g->backend.get_cap_set)
        g->backend.get_cap_set(id, version, size);
}

uint16_t hv_virtio_gpu_subsystem(const HvVirtioGpu *g) {
    return g->backend.available && backend_capset_id(g) == CAPSET_VENUS ? 0x1100 : 0x0010;
}

static void configure_backend(HvVirtioGpu *g) {
    uint32_t capsets = g->backend.available ? 1u + (g->backend.virgl2_size != 0) : 0;
    uint16_t subsystem_device = hv_virtio_gpu_subsystem(g);
    memcpy(g->vio.pci.config + 0x2e, &subsystem_device, sizeof subsystem_device);
    g->vio.features &= ~(FEATURE_VIRGL | FEATURE_RESOURCE_BLOB | FEATURE_CONTEXT_INIT |
                         FEATURE_DROIDVM_VRAM_BUDGET);
    memset(g->vio.config + 16, 0, 48);
    if (capsets) {
        g->vio.features |= FEATURE_VIRGL | FEATURE_RESOURCE_BLOB | FEATURE_CONTEXT_INIT;
        if (backend_capset_id(g) == CAPSET_VENUS) {
            uint64_t budget = VRAM_BUDGET;
            g->vio.features |= FEATURE_DROIDVM_VRAM_BUDGET;
            memcpy(g->vio.config + 48, "DVMVRAM1", 8);
            memcpy(g->vio.config + 56, &budget, sizeof budget);
        }
    }
    memcpy(g->vio.config + 12, &capsets, sizeof capsets);
    g->vio.config_len = 64;
}

static int synchronous_control(uint32_t type) {
    switch (type) {
    case CMD_GET_DISPLAY_INFO:
    case CMD_RESOURCE_CREATE_2D:
    case CMD_RESOURCE_UNREF:
    case CMD_SET_SCANOUT:
    case CMD_RESOURCE_FLUSH:
    case CMD_TRANSFER_TO_HOST_2D:
    case CMD_RESOURCE_ATTACH_BACKING:
    case CMD_RESOURCE_DETACH_BACKING:
    case CMD_GET_CAPSET_INFO:
    case CMD_GET_CAPSET:
    case CMD_GET_EDID:
    case CMD_RESOURCE_ASSIGN_UUID:
    case CMD_RESOURCE_CREATE_BLOB:
    case CMD_SET_SCANOUT_BLOB:
    case CMD_RESOURCE_MAP_BLOB:
    case CMD_RESOURCE_UNMAP_BLOB:
        return 1;
    default:
        return 0;
    }
}

static void record_response(HvVirtioGpu *g, uint32_t command, uint32_t response) {
    if (response >= RESP_ERR_UNSPEC) {
        __atomic_store_n(&g->diag_last_error, ((uint64_t)command << 32) | response, __ATOMIC_RELAXED);
        return;
    }
    /* These bits record observed successful replies for the Android report. */
    uint32_t stage;
    switch (command) {
    case CMD_GET_CAPSET: stage = 1u << 0; break;
    case CMD_CTX_CREATE: stage = 1u << 1; break;
    case CMD_RESOURCE_CREATE_BLOB: stage = 1u << 2; break;
    case CMD_RESOURCE_MAP_BLOB: stage = 1u << 3; break;
    case CMD_SUBMIT_3D: stage = 1u << 4; break;
    case CMD_SET_SCANOUT_BLOB: stage = 1u << 5; break;
    case CMD_SET_SCANOUT: stage = 1u << 6; break;
    default: return;
    }
    uint32_t stages = __atomic_load_n(&g->diag_stages, __ATOMIC_RELAXED);
    if (!(stages & stage))
        __atomic_store_n(&g->diag_stages, stages | stage, __ATOMIC_RELAXED);
}

static void put_response(HvVirtio *v, int q, const HvVirtqElem *e, const void *data, uint32_t length) {
    HvVirtioGpu *g = v->dev;
    if (g->worker_started &&
        g->worker_epoch != __atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g->worker_stale, 1, __ATOMIC_RELAXED);
        return;
    }
    GpuHdr request = {0}, response;
    memcpy(&response, data, sizeof response);
    if (hv_virtq_read(v, e, 0, &request, sizeof request) != sizeof request) {
        response_now(v, q, e, data, length);
        return;
    }
    response.flags = request.flags & 3;
    response.fence_id = request.fence_id;
    response.ctx_id = request.ctx_id;
    response.ring_idx = request.ring_idx;
#ifdef __ANDROID__
    if (q == CTRLQ)
        GPU_TRACE(COMMAND, request.type, response.type, request.ctx_id, request.flags,
                  request.fence_id, request.ring_idx);
#endif
    if (q == CTRLQ && response.type < RESP_ERR_UNSPEC && g->backend.available &&
        (request.flags & 1) && request.type != CMD_CTX_DESTROY && hv_virtq_writable(e) >= length) {
        HvGpuPending *pending = calloc(1, sizeof *pending + length);
        if (pending) {
            pending->element = *e;
            pending->length = length;
            pending->queue = q;
            pending->command = request.type;
            pending->ctx_id = request.ctx_id;
            pending->ring_idx = request.ring_idx;
            pending->context_fence = !!(request.flags & 2);
            if (backend_capset_id(g) == CAPSET_VENUS && !pending->context_fence && request.ctx_id) {
                pending->context_fence = 1;
                pending->ring_idx = 0;
            }
            memcpy(pending->response, data, length);
            memcpy(pending->response, &response, sizeof response);
            pthread_mutex_lock(&g->fence_mu);
            pending->token = ++g->next_fence;
            if (g->pending_tail) g->pending_tail->next = pending;
            else g->pending = pending;
            g->pending_tail = pending;
#ifdef __ANDROID__
            GPU_TRACE(FENCE_BEGIN, pending->token, request.ctx_id, request.ring_idx,
                      request.fence_id, request.type, 0);
#endif
            pthread_mutex_unlock(&g->fence_mu);
            int result;
            if (pending->context_fence)
                result = g->backend.context_create_fence(
                    pending->ctx_id, 0, pending->ring_idx, pending->token);
            else if (g->backend.global_fence_synchronous ||
                     (backend_capset_id(g) == CAPSET_VENUS && !request.ctx_id &&
                      synchronous_control(request.type))) {
                fence_done_ctx0(g, pending->token);
                result = 0;
            } else {
                result = g->backend.create_fence((int)pending->token, request.ctx_id);
            }
            if (result) {
                pthread_mutex_lock(&g->fence_mu);
                ((GpuHdr *)pending->response)->type = RESP_ERR_UNSPEC;
                pending->done = 1;
                pthread_mutex_unlock(&g->fence_mu);
            }
            return;
        }
        response.type = RESP_ERR_UNSPEC;
        record_response(g, request.type, response.type);
        response_now(v, q, e, &response, sizeof response);
        return;
    }
    if (!begin_response(g)) return;
    uint32_t written = hv_virtq_write(v, e, 0, &response, sizeof response);
    if (written == sizeof response && length > sizeof response && hv_virtq_writable(e) >= length) {
        written += hv_virtq_write(v, e, sizeof response, (const uint8_t *)data + sizeof response,
                                  length - sizeof response);
        hv_virtq_push(v, q, e, written);
    } else if (length == sizeof response) {
        hv_virtq_push(v, q, e, written);
    } else {
        response.type = RESP_ERR_INVALID_PARAMETER;
        written = hv_virtq_write(v, e, 0, &response, sizeof response);
        hv_virtq_push(v, q, e, written);
    }
    if (q == CTRLQ)
        record_response(g, request.type, written == length ? response.type : RESP_ERR_INVALID_PARAMETER);
    end_response(g, q);
}

static HvVirtioGpuResource *resource(HvVirtioGpu *g, uint32_t id) {
    for (HvVirtioGpuResource *r = g->resources; r; r = r->next)
        if (r->id == id) return r;
    return NULL;
}

static HvVirtioGpuResource *new_resource(HvVirtioGpu *g, uint32_t id) {
    HvVirtioGpuResource *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->id = id;
    pthread_mutex_lock(&g->map_mu);
    r->next = g->resources;
    g->resources = r;
    pthread_mutex_unlock(&g->map_mu);
    return r;
}

static void free_backing(HvVirtioGpuResource *r) {
    free(r->backing);
    free(r->iov);
    r->backing = NULL;
    r->iov = NULL;
    r->nbacking = 0;
}

static void free_resource(HvVirtioGpu *g, HvVirtioGpuResource *r) {
    pthread_mutex_lock(&g->map_mu);
    HvVirtioGpuResource **link = &g->resources;
    while (*link && *link != r) link = &(*link)->next;
    if (*link) *link = r->next;
    pthread_mutex_unlock(&g->map_mu);
    free_backing(r);
    free(r->shadow);
    free(r->readback);
    free(r);
}

static uint32_t read_backing(HvVirtio *v, const HvVirtqElem *e, HvVirtioGpuResource *r,
                             uint32_t offset, uint32_t count, int need_iov,
                             uint32_t *bytes, uint32_t *bad_index, uint32_t *bad_length) {
    if (count > HV_GPU_MAX_BACKING) return RESP_ERR_INVALID_PARAMETER;
    if (!count) return RESP_OK_NODATA;
    HvGpuBacking *backing = malloc(count * sizeof *backing);
    struct iovec *iov = need_iov ? malloc(count * sizeof *iov) : NULL;
    uint32_t response = RESP_ERR_UNSPEC;
    if (!backing || (need_iov && !iov)) goto done;
    response = RESP_ERR_INVALID_PARAMETER;
    *bytes = hv_virtq_read(v, e, offset, backing, count * sizeof *backing);
    if (*bytes != count * sizeof *backing) goto done;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t addr = backing[i].addr;
        uint32_t len = backing[i].len;
        void *ptr = len && len <= UINT64_MAX - addr ? hv_phys_ptr(v->m, addr, len) : NULL;
        if (!ptr) {
            *bad_index = i;
            *bad_length = len;
            goto done;
        }
        if (iov) iov[i] = (struct iovec){ptr, len};
    }
    r->backing = backing;
    r->iov = iov;
    r->nbacking = count;
    return RESP_OK_NODATA;
done:
    free(backing);
    free(iov);
    return response;
}

static uint64_t shm_base(const HvVirtioGpu *g);

static void remove_map(HvVirtioGpu *g, HvVirtioGpuResource *r) {
    pthread_mutex_lock(&g->map_mu);
    int mapped = r->mapped;
    uint64_t offset = r->map_offset;
    r->mapped = 0;
    r->map_ptr = NULL;
    r->map_offset = r->map_size = 0;
    pthread_mutex_unlock(&g->map_mu);
    if (mapped) {
        if (g->worker_started) hv_dev_lock(g->vio.m);
        uint64_t base = shm_base(g);
        if (g->worker_started) hv_dev_unlock(g->vio.m);
        if (base) hv_machine_unmap_window(g->vio.m, base + offset);
    }
}

static void release_resource_map(HvVirtioGpu *g, HvVirtioGpuResource *r) {
    int mapped = r->mapped;
    int scanout_mapped = r->scanout_mapped;
    if (!mapped && !scanout_mapped) return;
    if (mapped) remove_map(g, r);
    if (scanout_mapped) {
        r->scanout_ptr = NULL;
        r->scanout_size = 0;
        r->scanout_mapped = 0;
    }
    g->backend.resource_unmap(r->id);
}

HvFbDisplay *hv_virtio_gpu_output(HvVirtioGpu *g, unsigned id) {
    return g && id < HV_GPU_SCANOUTS ? (id ? g->outputs[id].fb : g->fb) : NULL;
}

static uint32_t *output_resource(HvVirtioGpu *g, unsigned id) {
    return id ? &g->outputs[id].resource : &g->scanout_resource;
}

static uint32_t *output_pending(HvVirtioGpu *g, unsigned id) {
    return id ? &g->outputs[id].pending : &g->pending_scanout_resource;
}

static int resource_displayed(HvVirtioGpu *g, uint32_t id) {
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++)
        if (*output_resource(g, i) == id) return 1;
    return 0;
}

static void release_scanout_map(HvVirtioGpu *g, HvVirtioGpuResource *r) {
    if (!r || !r->scanout_mapped || resource_displayed(g, r->id)) return;
    if (!r->mapped) g->backend.resource_unmap(r->id);
    r->scanout_ptr = NULL;
    r->scanout_size = 0;
    r->scanout_mapped = 0;
}

static uint64_t shm_read(HvVirtio *v, uint64_t off, unsigned size) {
    (void)v; (void)off; (void)size;
    return ~0ull;
}

static void shm_write(HvVirtio *v, uint64_t off, uint64_t value, unsigned size) {
    (void)v; (void)off; (void)value; (void)size;
}

/* Guest physical base of the shared-memory BAR, or 0 when it is not enabled. */
static uint64_t shm_base(const HvVirtioGpu *g) {
    if (!g || !g->vio.shm_enabled) return 0;
    return hv_pci_bar_addr((HvPciDev *)&g->vio.pci, g->vio.shm_bar);
}

static void use_ramfb(HvVirtioGpu *g, unsigned id) {
    if (g->worker_started) hv_dev_lock(g->vio.m);
    hv_fb_display_use_ramfb(hv_virtio_gpu_output(g, id));
    if (g->worker_started) hv_dev_unlock(g->vio.m);
}

static int add_map(HvVirtioGpu *g, HvVirtioGpuResource *r, uint64_t offset, void *ptr, uint64_t size) {
    if (!ptr || !size || offset + size < offset || offset + size > g->vio.shm_size) return -1;
    const uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
    if ((offset | size) & page_mask) return -1;
    for (HvVirtioGpuResource *other = g->resources; other; other = other->next)
        if (other->mapped && offset < other->map_offset + other->map_size &&
            other->map_offset < offset + size) return -1;
    if (g->worker_started) hv_dev_lock(g->vio.m);
    uint64_t base = shm_base(g);
    if (g->worker_started) hv_dev_unlock(g->vio.m);
    if (!base || (base & page_mask) || offset > UINT64_MAX - base ||
        hv_machine_map_window(g->vio.m, base + offset, ptr, size)) {
        fprintf(stderr, "virtio-gpu: fast mapping failed res=%u offset=%llu size=%llu\n",
                r->id, (unsigned long long)offset, (unsigned long long)size);
        return -1;
    }
    pthread_mutex_lock(&g->map_mu);
    r->mapped = 1;
    r->map_ptr = ptr;
    r->map_offset = offset;
    r->map_size = size;
    pthread_mutex_unlock(&g->map_mu);
    return 0;
}

static void backend_unref(HvVirtioGpu *g, HvVirtioGpuResource *r) {
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
        if (*output_resource(g, i) == r->id) {
            use_ramfb(g, i);
            *output_resource(g, i) = 0;
        }
        if (*output_pending(g, i) == r->id) *output_pending(g, i) = 0;
    }
    if (!r->backend || !g->backend.available) return;
    release_resource_map(g, r);
    if (r->nbacking) {
        struct iovec *unused = NULL;
        int count = 0;
        g->backend.resource_detach_iov(r->id, &unused, &count);
    }
    g->backend.resource_unref(r->id);
}

static void clear_scanout(HvVirtioGpu *g, unsigned id) {
    if (!g) return;
    uint32_t old = *output_resource(g, id);
    use_ramfb(g, id);
    *output_resource(g, id) = 0;
    *output_pending(g, id) = 0;
    g->outputs[id].x = g->outputs[id].y = 0;
    g->outputs[id].width = g->outputs[id].height = 0;
    g->outputs[id].pending_x = g->outputs[id].pending_y = 0;
    g->outputs[id].pending_width = g->outputs[id].pending_height = 0;
    release_scanout_map(g, resource(g, old));
}

static void clear_response(HvVirtioGpu *g, int q, const HvVirtqElem *e, uint32_t type) {
    GpuHdr response = { .type = type };
    put_response(&g->vio, q, e, &response, sizeof response);
}

static void fence_done_ctx0(void *cookie, uint32_t fence_id) {
    HvVirtioGpu *g = cookie;
    pthread_mutex_lock(&g->fence_mu);
    for (HvGpuPending *pending = g->pending; pending; pending = pending->next)
        if (!pending->context_fence && pending->token == fence_id)
            pending->done = 1;
    pthread_mutex_unlock(&g->fence_mu);
}

static void fence_done(void *cookie, uint32_t ctx_id, uint32_t ring_idx, uint64_t fence_id) {
    HvVirtioGpu *g = cookie;
    pthread_mutex_lock(&g->fence_mu);
    for (HvGpuPending *pending = g->pending; pending; pending = pending->next)
        if (pending->context_fence && pending->ctx_id == ctx_id &&
            pending->ring_idx == ring_idx && pending->token == fence_id)
            pending->done = 1;
    pthread_mutex_unlock(&g->fence_mu);
}

static int copy_2d_backing(HvVirtioGpu *g, HvVirtioGpuResource *r, uint8_t *destination) {
    uint64_t needed = (uint64_t)r->stride * (r->height - 1) + (uint64_t)r->width * 4;
    uint32_t copied = 0;
    for (uint32_t i = 0; i < r->nbacking; i++) {
        uint8_t *ptr = hv_phys_ptr(g->vio.m, r->backing[i].addr, r->backing[i].len);
        if (!ptr || copied > r->shadow_size) return -1;
        uint32_t available = r->shadow_size - copied;
        uint32_t length = r->backing[i].len < available ? r->backing[i].len : available;
        if (!length)
            return -1;
        memcpy(destination + copied, ptr, length);
        copied += length;
        if (copied >= needed) break;
    }
    return copied < needed ? -1 : 0;
}

static int resource_frame(HvVirtioGpu *g, HvVirtioGpuResource *r, uint64_t offset,
                          const uint8_t **pixels) {
    if (!r->shadow || offset != r->backing[0].addr || copy_2d_backing(g, r, r->shadow) != 0)
        return -1;
    *pixels = r->shadow;
    return 0;
}

static int prepare_3d_scanout(HvVirtioGpuResource *res) {
    if (!res->backend_3d || !scanout_fourcc(res->format) ||
        res->width < 64 || res->height < 64 ||
        res->width > 8192 || res->height > 8192)
        return -1;
    if (res->shadow) return 0;
    uint32_t size = res->width * res->height * 4;
    uint8_t *shadow = calloc(1, size);
    uint8_t *readback = malloc(size);
    if (!shadow || !readback) {
        free(shadow);
        free(readback);
        return -1;
    }
    res->stride = res->width * 4;
    res->shadow_size = size;
    res->shadow = shadow;
    res->readback = readback;
    return 0;
}

static int readback_3d_scanout(HvVirtioGpu *gpu, HvVirtioGpuResource *res) {
    if (!res->readback || !res->shadow || !gpu->backend.transfer_read_iov) return -1;
    HvGpuBox box = {.width = res->width, .height = res->height, .depth = 1};
    struct iovec destination = {res->readback, res->shadow_size};
    int result = gpu->backend.transfer_read_iov(res->id, 0, 0, res->stride, 0,
                                               &box, 0, &destination, 1);
    __atomic_store_n(&gpu->readback_resource, res->id, __ATOMIC_RELAXED);
    __atomic_store_n(&gpu->readback_error, result, __ATOMIC_RELAXED);
    if (result) {
        __atomic_fetch_add(&gpu->readback_errors, 1, __ATOMIC_RELAXED);
        return result;
    }
    for (unsigned index = 0; index < HV_GPU_SCANOUTS; index++)
        pthread_mutex_lock(&hv_virtio_gpu_output(gpu, index)->mu);
    memcpy(res->shadow, res->readback, res->shadow_size);
    for (unsigned index = HV_GPU_SCANOUTS; index > 0; index--)
        pthread_mutex_unlock(&hv_virtio_gpu_output(gpu, index - 1)->mu);
    __atomic_fetch_add(&gpu->readback_frames, 1, __ATOMIC_RELAXED);
    __atomic_fetch_or(&gpu->diag_stages, 1u << 7, __ATOMIC_RELAXED);
    return 0;
}

static void show_resource(HvVirtioGpu *g, HvVirtioGpuResource *r, unsigned id) {
    HvFbDisplay *fb = hv_virtio_gpu_output(g, id);
    HvGpuScanout *out = &g->outputs[id];
    if (!fb || !r || !r->shadow || (!r->backend_3d && !r->nbacking)) return;
    // Imported EDK2 can submit from its BLT-only GOP while the boot menu uses RAMFB.
    if (!id && !g->scanout_resource && !g->edid_queried &&
        !((g->worker_started ? g->worker_features : g->vio.driver_features) &
          (FEATURE_EDID | FEATURE_VIRGL | FEATURE_RESOURCE_BLOB | FEATURE_CONTEXT_INIT))) {
        pthread_mutex_lock(&g->fb->mu);
        int has_boot_frame = g->fb->active && !g->fb->ramfb_boot_console;
        pthread_mutex_unlock(&g->fb->mu);
        if (has_boot_frame) return;
    }
    int pending = *output_pending(g, id) == r->id;
    uint32_t x = pending ? out->pending_x : out->x;
    uint32_t y = pending ? out->pending_y : out->y;
    uint32_t width = pending ? out->pending_width : out->width;
    uint32_t height = pending ? out->pending_height : out->height;
    if (!width) width = r->width;
    if (!height) height = r->height;
    uint64_t offset = (uint64_t)y * r->stride + (uint64_t)x * 4;
    if ((uint64_t)x + width > r->width || (uint64_t)y + height > r->height) return;
    uint64_t address = r->backend_3d ? 0 : r->backing[0].addr + offset;
    if (hv_fb_display_set_frame(fb, address, r->shadow + offset,
                                width, height, r->stride, scanout_fourcc(r->format)) == 0) {
        out->x = x; out->y = y; out->width = width; out->height = height;
        uint32_t old = *output_resource(g, id);
        *output_resource(g, id) = r->id;
        release_scanout_map(g, resource(g, old));
        if (*output_pending(g, id) == r->id) *output_pending(g, id) = 0;
    }
}

static void restore_outputs(HvVirtioGpu *g) {
    if (!g->worker_started) hv_gpu_backend_enter(&g->backend);
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
        HvVirtioGpuResource *r = resource(g, *output_resource(g, i));
        if (r) {
            uint32_t pending = *output_pending(g, i);
            *output_pending(g, i) = 0;
            show_resource(g, r, i);
            *output_pending(g, i) = pending;
        } else if (i) hv_fb_display_clear_frame(hv_virtio_gpu_output(g, i));
    }
    if (!g->worker_started) hv_gpu_backend_leave(&g->backend);
}

void hv_virtio_gpu_restore_outputs(HvVirtioGpu *g) {
    if (!g->worker_started) {
        restore_outputs(g);
        return;
    }
    pthread_mutex_lock(&g->worker_mu);
    g->worker_restore = 1;
    pthread_cond_signal(&g->worker_cv);
    while (g->worker_restore && !g->worker_stop)
        pthread_cond_wait(&g->worker_cv, &g->worker_mu);
    pthread_mutex_unlock(&g->worker_mu);
}

#ifdef __ANDROID__
int hv_virtio_gpu_copy_2d_backing(HvVirtioGpu *gpu, HvVirtioGpuResource *resource, uint8_t *pixels) {
    if (resource->backend_3d && resource->shadow) {
        memcpy(pixels, resource->shadow, resource->shadow_size);
        return 0;
    }
    return copy_2d_backing(gpu, resource, pixels);
}

int hv_virtio_gpu_pending_image(HvVirtioGpu *gpu, HvFbImage *image) {
    HvVirtioGpuResource *pending = resource(gpu, gpu->pending_scanout_resource);
    if (!pending || !pending->shadow || (!pending->backend_3d && !pending->nbacking)) return -1;
    *image = (HvFbImage){pending->shadow, pending->width, pending->height, pending->stride,
                         scanout_fourcc(pending->format)};
    return 0;
}
#endif

static void free_contexts(HvGpuContext *contexts) {
    while (contexts) {
        HvGpuContext *next = contexts->next;
        free(contexts);
        contexts = next;
    }
}

/* resource_mu held; renderer owner thread. The renderer performs its own
 * whitelist check; host dirty remains mandatory until all submitted object,
 * binding, resource and synchronization state is covered by the archive. */
static int context_archive(HvVirtioGpu *g, uint32_t id, int import, int fd, uint64_t *tag) {
    if (g->checkpoint_dirty || g->resources || g->pending) return ENOTSUP;
    if (!g->backend.available || g->backend.capset_id != 7 ||
        !g->backend.neptune_creation_control || !g->backend.neptune_creation_contract_tag)
        return ENOTSUP;
    uint64_t contract = g->backend.neptune_creation_contract_tag();
    if (!contract || (import && *tag != contract)) return ENOTSUP;
    int result = g->backend.neptune_creation_control(id, !!import, contract, fd);
    if (!result) *tag = contract;
    return result > 0 ? result : result ? EIO : 0;
}

int hv_virtio_gpu_context_archive(HvVirtioGpu *g, uint32_t id, int import,
                                  int fd, uint64_t *tag) {
    if (!g || !id || fd < 0 || !tag || (import && !*tag)) { errno = EINVAL; return -1; }
    if (hv_virtio_gpu_snapshot_check(g)) return -1;
    int result;
    if (g->worker_started) {
        pthread_mutex_lock(&g->worker_mu);
        if (!g->worker_paused || !g->worker_idle || g->worker_stop ||
            g->worker_archive || g->worker_restore || g->worker_restore_contexts ||
            g->worker_kicks || g->worker_fences || g->worker_epoch != g->epoch)
            result = EBUSY;
        else {
            g->worker_archive_id = id; g->worker_archive_import = !!import;
            g->worker_archive_fd = fd; g->worker_archive_tag = *tag;
            g->worker_archive = 1;
            pthread_cond_broadcast(&g->worker_cv);
            while (g->worker_archive == 1) pthread_cond_wait(&g->worker_cv, &g->worker_mu);
            result = g->worker_archive_result;
            if (!result) *tag = g->worker_archive_tag;
            g->worker_archive = 0;
        }
        pthread_mutex_unlock(&g->worker_mu);
    } else {
        pthread_mutex_lock(&g->resource_mu);
        hv_gpu_backend_enter(&g->backend);
        result = context_archive(g, id, import, fd, tag);
        hv_gpu_backend_leave(&g->backend);
        pthread_mutex_unlock(&g->resource_mu);
    }
    if (result) { errno = result; return -1; }
    return 0;
}

/* resource_mu held; renderer owner thread (or synchronous host mock). */
static int restore_contexts(HvVirtioGpu *g, HvGpuContext *contexts) {
    if (g->contexts || g->resources || g->pending || g->checkpoint_dirty) return EBUSY;
    if (!g->backend.available || g->backend.capset_id != 7 ||
        !g->backend.context_create_with_flags || !g->backend.context_destroy) return ENOTSUP;
    HvGpuContext *context;
    for (context = contexts; context; context = context->next) {
        char name[65] = {0};
        memcpy(name, context->name, context->nlen);
        int result = g->backend.context_create_with_flags(context->id, context->flags,
                                                          context->nlen, name) ? EIO : 0;
        int created = !result;
        if (!result && context->archive_tag)
            result = context_archive(g, context->id, 1, context->archive_fd, &context->archive_tag);
        if (result) {
            if (created) g->backend.context_destroy(context->id);
            for (HvGpuContext *done = contexts; done != context; done = done->next)
                g->backend.context_destroy(done->id);
            return result;
        }
    }
    for (context = contexts; context; context = context->next) {
        context->archive_tag = 0;
        context->archive_fd = -1;
    }
    g->contexts = contexts;
    if (contexts) {
        g->backend_context_used = 1;
        __atomic_fetch_or(&g->diag_context_capsets, 1u << 7, __ATOMIC_RELAXED);
    }
    return 0;
}

int hv_virtio_gpu_restore_contexts(HvVirtioGpu *g, const HvGpuContext *contexts) {
    if (!g) { errno = EINVAL; return -1; }
    /* Reject cycles before cloning or checking duplicate IDs. */
    const HvGpuContext *slow = contexts, *fast = contexts;
    while (fast && fast->next) {
        slow = slow->next;
        fast = fast->next->next;
        if (slow == fast) { errno = EINVAL; return -1; }
    }
    HvGpuContext *clone = NULL, **tail = &clone;
    int result = 0;
    for (const HvGpuContext *c = contexts; c; c = c->next) {
        if (!c->id || c->flags != 7 || c->nlen > sizeof c->name ||
            (c->archive_tag && c->archive_fd < 0)) {
            result = EINVAL;
            break;
        }
        for (const HvGpuContext *prior = contexts; prior != c; prior = prior->next)
            if (prior->id == c->id) { result = EINVAL; break; }
        if (result) break;
        *tail = malloc(sizeof **tail);
        if (!*tail) { result = ENOMEM; break; }
        **tail = *c;
        (*tail)->next = NULL;
        tail = &(*tail)->next;
    }
    for (HvGpuContext *c = clone; c && !result; c = c->next)
        if (c->archive_tag && hv_virtio_gpu_snapshot_check(g)) result = errno;
    if (!result && g->worker_started) {
        pthread_mutex_lock(&g->worker_mu);
        if (!g->worker_paused || !g->worker_idle || g->worker_stop || g->worker_restore_contexts || g->worker_archive)
            result = EBUSY;
        else {
            g->worker_contexts = clone;
            g->worker_restore_contexts = 1;
            pthread_cond_broadcast(&g->worker_cv);
            while (g->worker_restore_contexts == 1)
                pthread_cond_wait(&g->worker_cv, &g->worker_mu);
            result = g->worker_restore_contexts_result;
            g->worker_restore_contexts = 0;
        }
        pthread_mutex_unlock(&g->worker_mu);
    } else if (!result) {
        pthread_mutex_lock(&g->resource_mu);
        hv_gpu_backend_enter(&g->backend);
        result = restore_contexts(g, clone);
        hv_gpu_backend_leave(&g->backend);
        pthread_mutex_unlock(&g->resource_mu);
    }
    if (result) { free_contexts(clone); errno = result; return -1; }
    return 0;
}

static int handle_submit(HvVirtioGpu *g, const HvVirtqElem *e) {
    HvVirtio *v = &g->vio;
    GpuSubmit request;
    if (!g->backend.available || hv_virtq_read(v, e, 0, &request, sizeof request) != sizeof request ||
        request.size > MAX_SUBMIT_SIZE || (request.size & 3)) {
        return RESP_ERR_INVALID_PARAMETER;
    }
    uint8_t *buffer = request.size ? malloc(request.size) : NULL;
    if (request.size && !buffer) return RESP_ERR_UNSPEC;
    if (request.size && hv_virtq_read(v, e, sizeof request, buffer, request.size) != request.size) {
        free(buffer);
        return RESP_ERR_INVALID_PARAMETER;
    }
#ifdef __ANDROID__
    uint64_t start = atomic_load_explicit(&hv_gpu_trace_active, memory_order_relaxed) ?
        hv_host_counter() : 0;
#endif
    int rc = g->backend.submit_cmd(buffer, request.hdr.ctx_id, (int)(request.size / 4));
#ifdef __ANDROID__
    if (start)
        GPU_TRACE(SUBMIT_3D, request.hdr.ctx_id, request.size, rc != 0,
                  (hv_host_counter() - start) / 24, 0, 0);
#endif
    free(buffer);
    return rc ? RESP_ERR_UNSPEC : RESP_OK_NODATA;
}

enum { EDID_HBLANK = 160, EDID_VBLANK = 28 };

static uint32_t edid_clock(uint32_t width, uint32_t height, uint32_t refresh) {
    return ((uint64_t)(width + EDID_HBLANK) * (height + EDID_VBLANK) * refresh + 5000) / 10000;
}

static void edid_base_timing(uint8_t *timing, uint32_t width, uint32_t height, uint32_t clock) {
    memset(timing, 0, 18);
    timing[0] = clock;
    timing[1] = clock >> 8;
    timing[2] = width;
    timing[3] = EDID_HBLANK;
    timing[4] = (width >> 8) << 4;
    timing[5] = height;
    timing[6] = EDID_VBLANK;
    timing[7] = (height >> 8) << 4;
    timing[8] = 48;
    timing[9] = 32;
    timing[10] = 0x35;
    timing[17] = 0x1e;
}

static void edid_displayid_timing(uint8_t *timing, uint32_t width, uint32_t height,
                                  uint32_t clock, int preferred) {
    uint32_t raw_clock = clock - 1;
    timing[0] = raw_clock;
    timing[1] = raw_clock >> 8;
    timing[2] = raw_clock >> 16;
    timing[3] = 0x08 | (preferred ? 0x80 : 0);
    const uint16_t fields[] = {width - 1, EDID_HBLANK - 1, 0x8000 | (48 - 1), 32 - 1,
                               height - 1, EDID_VBLANK - 1, 0x8000 | (3 - 1), 5 - 1};
    for (unsigned index = 0; index < sizeof fields / sizeof fields[0]; index++) {
        timing[4 + index * 2] = fields[index];
        timing[5 + index * 2] = fields[index] >> 8;
    }
}

static void edid_checksum(uint8_t *bytes, unsigned length) {
    bytes[length - 1] = 0;
    for (unsigned index = 0; index + 1 < length; index++) bytes[length - 1] -= bytes[index];
}

static void handle_control(HvVirtioGpu *g, const HvVirtqElem *e) {
    HvVirtio *v = &g->vio;
    uint8_t command[8192];
    GpuHdr peek = {0};
    uint32_t header_length = hv_virtq_read(v, e, 0, &peek, sizeof peek);
    /* Recognizing the opcode is enough, including a truncated submit header. */
    if (header_length >= sizeof peek.type && peek.type == CMD_SUBMIT_3D)
        g->checkpoint_dirty = 1;
    if (header_length != sizeof peek) {
        clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
        return;
    }
    __atomic_store_n(&g->diag_active_cmd, peek.type, __ATOMIC_RELAXED);
    if (peek.type == CMD_SUBMIT_3D) {
        GpuSubmit request = {0};
        if (hv_virtq_read(v, e, 0, &request, sizeof request) != sizeof request) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        clear_response(g, CTRLQ, e, handle_submit(g, e));
        return;
    }
    uint32_t length = hv_virtq_read(v, e, 0, command, sizeof command);
    if (length < sizeof(GpuHdr)) {
        clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
        return;
    }

    GpuHdr *hdr = (GpuHdr *)command;
    switch (hdr->type) {
    case CMD_GET_DISPLAY_INFO: {
        GpuDisplayInfo response = {0};
        response.hdr.type = RESP_OK_DISPLAY_INFO;
        response.pmodes[0].rect.width = __atomic_load_n(&g->preferred_width[0], __ATOMIC_RELAXED);
        response.pmodes[0].rect.height = __atomic_load_n(&g->preferred_height[0], __ATOMIC_RELAXED);
        response.pmodes[0].enabled = 1;
        put_response(v, CTRLQ, e, &response, sizeof response);
        return;
    }
    case CMD_RESOURCE_CREATE_2D: {
        if (length < sizeof(GpuCreate2d)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        GpuCreate2d *request = (GpuCreate2d *)command;
        if (!request->resource_id ||
            resource(g, request->resource_id) || request->width < 64 || request->height < 64 ||
            request->width > 8192 || request->height > 8192 ||
            (request->format != FORMAT_B8G8R8A8 && request->format != FORMAT_B8G8R8X8)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        HvVirtioGpuResource *r = new_resource(g, request->resource_id);
        if (!r) {
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        r->format = request->format;
        r->width = request->width;
        r->height = request->height;
        r->stride = request->width * 4;
        r->shadow_size = (uint32_t)((uint64_t)r->stride * request->height);
        r->shadow = calloc(1, r->shadow_size);
        if (!r->shadow) {
            free_resource(g, r);
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_RESOURCE_UNREF:
    case CMD_RESOURCE_DETACH_BACKING: {
        if (length < sizeof(GpuResourceId)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        GpuResourceId *request = (GpuResourceId *)command;
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        if (!r) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_RESOURCE);
            return;
        }
        if (hdr->type == CMD_RESOURCE_UNREF) {
            backend_unref(g, r);
            free_resource(g, r);
        } else {
            if (r->backend) {
                struct iovec *unused = NULL;
                int count = 0;
                g->backend.resource_detach_iov(r->id, &unused, &count);
            }
            free_backing(r);
        }
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_RESOURCE_ATTACH_BACKING: {
        if (length < sizeof(GpuAttach)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        GpuAttach *request = (GpuAttach *)command;
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        uint32_t bytes = 0, bad_index = UINT32_MAX, bad_length = 0;
        uint32_t response = r ? RESP_ERR_INVALID_PARAMETER : RESP_ERR_INVALID_RESOURCE;
        int backend_rejected = 0;
        if (r && !r->nbacking && request->nr_entries) {
            response = read_backing(v, e, r, sizeof *request, request->nr_entries,
                                    r->backend, &bytes, &bad_index, &bad_length);
            if (response == RESP_OK_NODATA && r->backend &&
                g->backend.resource_attach_iov((int)r->id, r->iov, (int)r->nbacking)) {
                free_backing(r);
                response = RESP_ERR_UNSPEC;
                backend_rejected = 1;
            }
        }
        if (response != RESP_OK_NODATA && !g->logged_attach_failure) {
            fprintf(stderr, "virtio-gpu: attach backing failed res=%u entries=%u bytes=%u response=0x%x invalid_entry=%u length=%u backend=%d\n",
                    request->resource_id, request->nr_entries, bytes, response, bad_index, bad_length, backend_rejected);
            g->logged_attach_failure = 1;
        } else if (response == RESP_OK_NODATA && request->nr_entries > 256 && !g->logged_large_attach) {
            fprintf(stderr, "virtio-gpu: attached large backing res=%u entries=%u bytes=%u\n",
                    request->resource_id, request->nr_entries, bytes);
            g->logged_large_attach = 1;
        }
#ifdef __ANDROID__
        GPU_TRACE(ATTACH, request->resource_id, request->nr_entries, bytes,
                  response == RESP_OK_NODATA ? 0 : backend_rejected ? 3 : bad_index != UINT32_MAX ? 2 : 1,
                  bad_index == UINT32_MAX ? 0 : bad_index, bad_length);
#endif
        clear_response(g, CTRLQ, e, response);
        return;
    }
    case CMD_SET_SCANOUT: {
        if (length < sizeof(GpuSetScanout)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        GpuSetScanout *request = (GpuSetScanout *)command;
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        const uint8_t *pixels = NULL;
        if (request->scanout_id >= HV_GPU_SCANOUTS) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_SCANOUT);
            return;
        }
        if (!request->resource_id) {
            clear_scanout(g, request->scanout_id);
            clear_response(g, CTRLQ, e, RESP_OK_NODATA);
            return;
        }
        if (!r || request->rect.width < 64 || request->rect.height < 64 ||
            (uint64_t)request->rect.x + request->rect.width > r->width ||
            (uint64_t)request->rect.y + request->rect.height > r->height) {
            clear_response(g, CTRLQ, e, r ? RESP_ERR_INVALID_PARAMETER : RESP_ERR_INVALID_RESOURCE);
            return;
        }
        if (r->backend_3d ? prepare_3d_scanout(r) != 0 :
            (!r->nbacking || resource_frame(g, r, r->backing[0].addr, &pixels) != 0)) {
            clear_response(g, CTRLQ, e, r ? RESP_ERR_INVALID_PARAMETER : RESP_ERR_INVALID_RESOURCE);
            return;
        }
        /*
         * EDK2 may connect VirtioGpuDxe while the active UEFI console still
         * draws through RAMFB. Keep the last proven scanout until this resource
         * receives a transfer, so Boot Manager is not replaced by an empty
         * VirtIO backing store.
         */
        HvGpuScanout *out = &g->outputs[request->scanout_id];
        out->pending_x = request->rect.x; out->pending_y = request->rect.y;
        out->pending_width = request->rect.width; out->pending_height = request->rect.height;
        *output_pending(g, request->scanout_id) = r->id;
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_TRANSFER_TO_HOST_2D:
    case CMD_RESOURCE_FLUSH: {
        if (length < (hdr->type == CMD_TRANSFER_TO_HOST_2D ? sizeof(GpuTransfer2d) : sizeof(GpuFlush))) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        uint32_t id = hdr->type == CMD_TRANSFER_TO_HOST_2D ?
            ((GpuTransfer2d *)command)->resource_id : ((GpuFlush *)command)->resource_id;
        HvVirtioGpuResource *r = resource(g, id);
        if (!r) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_RESOURCE);
            return;
        }
        int copied = 0;
        if (hdr->type == CMD_TRANSFER_TO_HOST_2D && r->backend) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (hdr->type == CMD_TRANSFER_TO_HOST_2D && r->nbacking) {
            const uint8_t *ignored;
            copied = resource_frame(g, r, r->backing[0].addr, &ignored) == 0;
        }
        int readback_done = 0;
        for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
            if (id != *output_pending(g, i) && id != *output_resource(g, i)) continue;
            if (r->backend_3d && !readback_done) {
                if (readback_3d_scanout(g, r) != 0) {
                    clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
                    return;
                }
                readback_done = 1;
            }
            if (hdr->type == CMD_TRANSFER_TO_HOST_2D) {
                if (copied) show_resource(g, r, i);
            } else {
#ifdef __ANDROID__
                if (r->scanout_mapped && id == *output_resource(g, i))
                    hv_fb_display_flush_blob(hv_virtio_gpu_output(g, i));
                else
#endif
                    show_resource(g, r, i);
            }
        }
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_GET_EDID: {
        GpuEdid response = {0};
        if (length < sizeof(GpuGetEdid) || ((GpuGetEdid *)command)->scanout >= HV_GPU_SCANOUTS) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        response.hdr.type = RESP_OK_EDID;
        /* The Windows driver derives its VSync period from the preferred timing. */
        static const uint8_t edid[128] = {
            0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x5d, 0x2f, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x01, 0x24, 0x01, 0x03, 0x80, 0x20, 0x18, 0x78, 0x0a, 0xee, 0x95, 0xa3, 0x54, 0x4c, 0x99, 0x26,
            0x0f, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
            0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
            [54 + 3] = 0x10,
            [72 + 3] = 0x10,
            [90] = 0x00, 0x00, 0x00, 0xfc, 0x00, 'W', 'i', 'n', 'd', 'o', 'w', 's', 'i', 'O', 'S', '\n', ' ', ' ',
            [108 + 3] = 0x10
        };
        response.size = sizeof edid;
        memcpy(response.edid, edid, sizeof edid);
        uint32_t monitor = ((GpuGetEdid *)command)->scanout;
        response.edid[12] += monitor;
        uint32_t width = __atomic_load_n(&g->preferred_width[monitor], __ATOMIC_RELAXED);
        uint32_t height = __atomic_load_n(&g->preferred_height[monitor], __ATOMIC_RELAXED);
        uint32_t preferred = g->preferred_refresh_hz;
        uint32_t alternate = preferred == 120 ? 60 : 120;
        uint32_t first_clock = edid_clock(width, height, preferred);
        uint32_t second_clock = edid_clock(width, height, alternate);
        if (first_clock <= UINT16_MAX) {
            edid_base_timing(response.edid + 54, width, height, first_clock);
            response.edid[24] |= 0x02;
            if (second_clock <= UINT16_MAX)
                edid_base_timing(response.edid + 72, width, height, second_clock);
        }
        if (first_clock > UINT16_MAX || second_clock > UINT16_MAX) {
            uint8_t *displayid = response.edid + 128;
            response.size += 128;
            response.edid[126] = 1;
            displayid[0] = 0x70;
            displayid[1] = 0x13;
            displayid[2] = first_clock > UINT16_MAX ? 43 : 23;
            displayid[3] = 0x03;
            displayid[5] = 0x03;
            displayid[7] = displayid[2] - 3;
            if (first_clock > UINT16_MAX) {
                edid_displayid_timing(displayid + 8, width, height, first_clock, 1);
                edid_displayid_timing(displayid + 28, width, height, second_clock, 0);
            } else {
                edid_displayid_timing(displayid + 8, width, height, second_clock, 0);
            }
            edid_checksum(displayid + 1, displayid[2] + 5);
            edid_checksum(displayid, 128);
        }
        uint32_t max_h_khz = ((height + EDID_VBLANK) * 120 + 999) / 1000;
        if (max_h_khz <= 255) {
            uint8_t *range = response.edid + 108;
            range[3] = 0xfd;
            range[5] = 60;
            range[6] = 120;
            range[7] = (height + EDID_VBLANK) * 60 / 1000;
            range[8] = max_h_khz;
            range[9] = (edid_clock(width, height, 120) + 999) / 1000;
            range[11] = '\n';
            memset(range + 12, ' ', 6);
        }
        edid_checksum(response.edid, 128);
        g->edid_queried = 1;
        put_response(v, CTRLQ, e, &response, sizeof response);
        return;
    }
    case CMD_GET_CAPSET_INFO: {
        GpuCapsetInfoResp response = {0};
        GpuCapsetInfo *request = (GpuCapsetInfo *)command;
        uint32_t version = 0, size = 0;
        if (length < sizeof *request || !g->backend.available ||
            request->capset_index > (g->backend.virgl2_size ? 1u : 0u)) {
            response.hdr.type = RESP_ERR_INVALID_PARAMETER;
            put_response(v, CTRLQ, e, &response, sizeof response);
            return;
        }
        uint32_t id = request->capset_index ? HV_GPU_CAPSET_VIRGL2 : backend_capset_id(g);
        backend_capset_info(g, id, &version, &size);
        if (!size || size > (64u << 10)) {
            response.hdr.type = RESP_ERR_INVALID_PARAMETER;
            put_response(v, CTRLQ, e, &response, sizeof response);
            return;
        }
        response.hdr.type = RESP_OK_CAPSET_INFO;
        response.capset_id = id;
        response.max_version = version;
        response.max_size = size;
        put_response(v, CTRLQ, e, &response, sizeof response);
        return;
    }
    case CMD_GET_CAPSET: {
        if (length < sizeof(GpuCapset) || !g->backend.available) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        GpuCapset *request = (GpuCapset *)command;
        uint32_t max_version = 0, max_size = 0;
        if (!backend_has_capset(g, request->capset_id)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        backend_capset_info(g, request->capset_id, &max_version, &max_size);
        if (!max_size ||
            request->capset_version > max_version || max_size > (64u << 10)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        uint8_t *response = calloc(1, sizeof(GpuHdr) + max_size);
        if (!response) {
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        ((GpuHdr *)response)->type = RESP_OK_CAPSET;
        g->backend.fill_caps(request->capset_id, request->capset_version, response + sizeof(GpuHdr));
        put_response(v, CTRLQ, e, response, sizeof(GpuHdr) + max_size);
        free(response);
        return;
    }
    case CMD_RESOURCE_ASSIGN_UUID: {
        GpuAssignUuid *request = (GpuAssignUuid *)command;
        struct { GpuHdr hdr; uint8_t uuid[16]; } response = {0};
        if (length < sizeof *request || !resource(g, request->resource_id)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_RESOURCE);
            return;
        }
        response.hdr.type = 0x1105;
        memcpy(response.uuid, "HENGEVM-VIRTIOGPU", 16);
        memcpy(response.uuid + 12, &request->resource_id, 4);
        put_response(v, CTRLQ, e, &response, sizeof response);
        return;
    }
    case CMD_SET_SCANOUT_BLOB: {
        GpuSetScanoutBlob *request = (GpuSetScanoutBlob *)command;
        if (length < sizeof *request || request->scanout_id >= HV_GPU_SCANOUTS) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_SCANOUT);
            return;
        }
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        void *pixels = NULL;
        uint64_t size = 0;
        uint32_t stride = request->strides[0];
        uint32_t fourcc;
        uint32_t display_width = request->rect.width;
        uint32_t display_height = request->rect.height;
        uint64_t data_offset;
        uint64_t end;
        int mapped_here = 0;
        if (!request->resource_id) {
            clear_scanout(g, request->scanout_id);
            clear_response(g, CTRLQ, e, RESP_OK_NODATA);
            return;
        }
        if (!r || !r->backend || !request->width || !request->height ||
            request->width > 8192 || request->height > 8192 ||
            !display_width || !display_height || display_width > 8192 ||
            display_height > 8192 ||
            (uint64_t)request->rect.x + display_width > request->width ||
            (uint64_t)request->rect.y + display_height > request->height ||
            stride < request->width * 4u) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_SCANOUT);
            return;
        }
        /* Like UTM, prefer the format of the exported texture to the KMD's guess. */
        HvGpuResourceInfo info = {0};
        uint32_t format = request->format;
        if (g->backend.resource_get_info &&
            g->backend.resource_get_info(r->id, &info) == 0 && info.virgl_format)
            format = info.virgl_format;
        fourcc = scanout_fourcc(format);
        if (!fourcc || (stride & 3u)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_SCANOUT);
            return;
        }
        if (r->mapped) {
            pixels = r->map_ptr;
            size = r->map_size;
        } else if (!r->scanout_mapped &&
                   g->backend.resource_map(r->id, &r->scanout_ptr, &r->scanout_size) == 0) {
            r->scanout_mapped = 1;
            mapped_here = 1;
        }
        if (!pixels && r->scanout_mapped) {
            pixels = r->scanout_ptr;
            size = r->scanout_size;
        }
        data_offset = request->offsets[0] + (uint64_t)request->rect.y * stride +
                       (uint64_t)request->rect.x * 4;
        end = data_offset + (uint64_t)stride * (display_height - 1) +
              (uint64_t)display_width * 4;
        if (!pixels || end > size) {
            if (mapped_here) {
                g->backend.resource_unmap(r->id);
                r->scanout_ptr = NULL;
                r->scanout_size = 0;
                r->scanout_mapped = 0;
            }
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_SCANOUT);
            return;
        }
        const uint8_t *frame = (const uint8_t *)pixels + data_offset;
        int result;
#ifdef __ANDROID__
        int fd = -1;
        uint32_t fd_type = 0;
        if (g->backend.resource_export_blob && data_offset <= INT32_MAX)
            if (g->backend.resource_export_blob(r->id, &fd_type, &fd) != 0 ||
                fd_type != HV_GPU_BLOB_FD_TYPE_DMABUF) {
                if (fd >= 0) close(fd);
                fd = -1;
            }
        result = hv_fb_display_set_dma_frame(hv_virtio_gpu_output(g, request->scanout_id), frame, display_width, display_height,
                                            stride, fourcc, fd, (uint32_t)data_offset);
        if (result && fd >= 0) close(fd);
#else
        result = hv_fb_display_set_frame(hv_virtio_gpu_output(g, request->scanout_id), 0, frame, display_width, display_height, stride, fourcc);
#endif
        if (result != 0) {
            if (mapped_here) {
                g->backend.resource_unmap(r->id);
                r->scanout_ptr = NULL;
                r->scanout_size = 0;
                r->scanout_mapped = 0;
            }
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_SCANOUT);
            return;
        }
        if (r->mapped) {
            r->scanout_ptr = pixels;
            r->scanout_size = size;
            r->scanout_mapped = 1;
        }
        uint32_t old = *output_resource(g, request->scanout_id);
        *output_resource(g, request->scanout_id) = r->id;
        *output_pending(g, request->scanout_id) = 0;
        HvGpuScanout *out = &g->outputs[request->scanout_id];
        out->x = request->rect.x; out->y = request->rect.y;
        out->width = display_width; out->height = display_height;
        release_scanout_map(g, resource(g, old));
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_CTX_CREATE: {
        GpuCtxCreate *request = (GpuCtxCreate *)command;
        char name[65] = {0};
        if (length < sizeof *request || request->nlen > 64 ||
            (request->context_init & ~CONTEXT_CAPSET_MASK)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        uint32_t capset = request->context_init;
        if (!backend_has_capset(g, capset)) {
            __atomic_store_n(&g->diag_rejected_capset, capset, __ATOMIC_RELAXED);
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        HvGpuContext *context;
        for (context = g->contexts; context; context = context->next)
            if (context->id == request->hdr.ctx_id) break;
        if (!request->hdr.ctx_id || context || !g->backend.context_create_with_flags) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_CONTEXT_ID);
            return;
        }
        context = calloc(1, sizeof *context);
        if (!context) {
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        context->id = request->hdr.ctx_id;
        context->flags = request->context_init;
        context->nlen = request->nlen;
        memcpy(context->name, request->debug_name, request->nlen);
        memcpy(name, request->debug_name, request->nlen);
        int rc = g->backend.context_create_with_flags(request->hdr.ctx_id, request->context_init,
                                                      request->nlen, name);
        if (!rc) {
            context->next = g->contexts;
            g->contexts = context;
            g->backend_context_used = 1;
            __atomic_fetch_or(&g->diag_context_capsets, 1u << capset, __ATOMIC_RELAXED);
        }
        if (rc) free(context);
        clear_response(g, CTRLQ, e, rc ? RESP_ERR_INVALID_PARAMETER : RESP_OK_NODATA);
        return;
    }
    case CMD_CTX_DESTROY:
        /* Teardown has no surviving timeline on which to register a ring fence. */
        if (hdr->flags & 2) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (!g->backend.available) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_CONTEXT_ID);
            return;
        }
        g->backend.context_destroy(hdr->ctx_id);
        for (HvGpuContext **link = &g->contexts; *link; link = &(*link)->next) {
            if ((*link)->id != hdr->ctx_id) continue;
            HvGpuContext *context = *link;
            *link = context->next;
            free(context);
            break;
        }
        /* Proxy teardown drops unretired fences without invoking their callbacks. */
        pthread_mutex_lock(&g->fence_mu);
        for (HvGpuPending *pending = g->pending; pending; pending = pending->next) {
            if (pending->ctx_id != hdr->ctx_id || pending->done) continue;
            ((GpuHdr *)pending->response)->type = RESP_ERR_INVALID_CONTEXT_ID;
            pending->length = sizeof(GpuHdr);
            pending->done = 1;
        }
        pthread_mutex_unlock(&g->fence_mu);
        /* Complete after backend teardown returns, without registering a deleted timeline. */
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    case CMD_CTX_ATTACH_RESOURCE:
    case CMD_CTX_DETACH_RESOURCE: {
        GpuResourceCtx *request = (GpuResourceCtx *)command;
        HvVirtioGpuResource *r;
        if (length < sizeof *request || !g->backend.available ||
            !(r = resource(g, request->resource_id)) || !r->backend) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (hdr->type == CMD_CTX_ATTACH_RESOURCE)
            g->backend.ctx_attach_resource(hdr->ctx_id, request->resource_id);
        else
            g->backend.ctx_detach_resource(hdr->ctx_id, request->resource_id);
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_RESOURCE_CREATE_3D: {
        GpuCreate3d *request = (GpuCreate3d *)command;
        HvGpuCreateArgs args = {0};
        if (length < sizeof *request || !g->backend.available ||
            !request->resource_id ||
            resource(g, request->resource_id)) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        args.handle = request->resource_id;
        args.target = request->target;
        args.format = request->format;
        args.bind = request->bind;
        args.width = request->width;
        args.height = request->height;
        args.depth = request->depth;
        args.array_size = request->array_size;
        args.last_level = request->last_level;
        args.nr_samples = request->nr_samples;
        args.flags = request->flags;
        HvVirtioGpuResource *r = new_resource(g, request->resource_id);
        if (!r) {
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        r->format = request->format;
        r->width = request->width;
        r->height = request->height;
        r->stride = request->width * 4;
        if (g->backend.resource_create(&args, NULL, 0) != 0) {
            free_resource(g, r);
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        r->backend = 1;
        r->backend_3d = 1;
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_RESOURCE_CREATE_BLOB: {
        GpuCreateBlob *request = (GpuCreateBlob *)command;
        HvGpuBlobArgs args = {0};
        HvVirtioGpuResource *r;
        if (length < sizeof *request || !g->backend.available ||
            !request->resource_id ||
            resource(g, request->resource_id) || !request->size) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        r = new_resource(g, request->resource_id);
        if (!r) {
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        uint32_t bytes = 0, bad_index = UINT32_MAX, bad_length = 0;
        uint32_t response = read_backing(v, e, r, sizeof *request, request->nr_entries,
                                         1, &bytes, &bad_index, &bad_length);
        if (response != RESP_OK_NODATA) {
            free_resource(g, r);
            clear_response(g, CTRLQ, e, response);
            return;
        }
        args.res_handle = request->resource_id;
        args.ctx_id = hdr->ctx_id;
        args.blob_mem = request->blob_mem;
        args.blob_flags = request->blob_flags;
        args.blob_id = request->blob_id;
        args.size = request->size;
        args.iovecs = r->nbacking ? r->iov : NULL;
        args.num_iovs = r->nbacking;
        int backend_result = g->backend.resource_create_blob(&args);
        if (backend_result != 0) {
            fprintf(stderr,
                    "virtio-gpu: create blob failed: res=%u ctx=%u mem=%u flags=0x%x "
                    "blob=%llu size=%llu entries=%u result=%d\n",
                    args.res_handle, args.ctx_id, args.blob_mem, args.blob_flags,
                    (unsigned long long)args.blob_id, (unsigned long long)args.size,
                    args.num_iovs, backend_result);
            free_resource(g, r);
            clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
            return;
        }
        r->backend = 1;
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_RESOURCE_MAP_BLOB: {
        GpuMapBlob *request = (GpuMapBlob *)command;
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        void *ptr = NULL;
        uint64_t size = 0;
        uint32_t info = 0;
        if (length < sizeof *request || !r || !r->backend || r->mapped) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (r->scanout_mapped) {
            ptr = r->scanout_ptr;
            size = r->scanout_size;
        } else if (g->backend.resource_map(r->id, &ptr, &size) != 0) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (g->backend.resource_get_map_info(r->id, &info) != 0 ||
            add_map(g, r, request->offset, ptr, size) != 0) {
            if (!r->scanout_mapped) g->backend.resource_unmap(r->id);
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        struct { GpuHdr hdr; uint32_t map_info; uint32_t padding; } response = {
            .hdr = {.type = RESP_OK_MAP_INFO}, .map_info = info
        };
        put_response(v, CTRLQ, e, &response, sizeof response);
        return;
    }
    case CMD_RESOURCE_UNMAP_BLOB: {
        GpuResourceId *request = (GpuResourceId *)command;
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        if (length < sizeof *request || !r || !r->backend) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        if (r->mapped) {
            remove_map(g, r);
            if (!r->scanout_mapped) g->backend.resource_unmap(r->id);
        }
        clear_response(g, CTRLQ, e, RESP_OK_NODATA);
        return;
    }
    case CMD_TRANSFER_TO_HOST_3D:
    case CMD_TRANSFER_FROM_HOST_3D: {
        GpuTransfer3d *request = (GpuTransfer3d *)command;
        HvVirtioGpuResource *r = resource(g, request->resource_id);
        if (length < sizeof *request || !r || !r->backend) {
            clear_response(g, CTRLQ, e, RESP_ERR_INVALID_PARAMETER);
            return;
        }
        int count = (int)r->nbacking;
        int rc = hdr->type == CMD_TRANSFER_TO_HOST_3D ?
            g->backend.transfer_write_iov(r->id, hdr->ctx_id, request->level,
                                          request->stride, request->layer_stride, &request->box,
                                          request->offset, r->iov, count) :
            g->backend.transfer_read_iov(r->id, hdr->ctx_id, request->level,
                                         request->stride, request->layer_stride, &request->box,
                                         request->offset, r->iov, count);
        clear_response(g, CTRLQ, e, rc ? RESP_ERR_UNSPEC : RESP_OK_NODATA);
        return;
    }
    default:
        clear_response(g, CTRLQ, e, RESP_ERR_UNSPEC);
        return;
    }
}

static void notify(HvVirtio *v, int q) {
    HvVirtioGpu *g = v->dev;
    if (g->worker_started) {
        pthread_mutex_lock(&g->worker_mu);
        g->worker_kicks |= 1u << q;
        pthread_cond_signal(&g->worker_cv);
        pthread_mutex_unlock(&g->worker_mu);
        return;
    }
    HvVirtqElem element;
    int completed = 0;
    while (hv_virtq_pop(v, q, &element) > 0) {
        if (q == CTRLQ) {
            if (!completed) hv_gpu_backend_enter(&g->backend);
            handle_control(g, &element);
            __atomic_store_n(&g->diag_active_cmd, 0, __ATOMIC_RELAXED);
        } else clear_response(g, q, &element, RESP_OK_NODATA);
        completed = 1;
    }
    if (completed && q == CTRLQ) hv_gpu_backend_leave(&g->backend);
    if (completed) hv_virtio_queue_interrupt(v, q);
}

static void config_write(HvVirtio *v, uint32_t off, uint64_t value, unsigned size) {
    if (off == 4 && size == 4) {
        uint32_t events;
        memcpy(&events, v->config, 4);
        events &= ~(uint32_t)value;
        memcpy(v->config, &events, 4);
    }
}

int hv_virtio_gpu_resize(HvVirtioGpu *g, unsigned id, uint32_t width, uint32_t height) {
    if (!g || id >= HV_GPU_SCANOUTS || width < 320 || width > 4095 || height < 200 || height > 4095) return -1;
    if (__atomic_load_n(&g->preferred_width[id], __ATOMIC_RELAXED) == width &&
        __atomic_load_n(&g->preferred_height[id], __ATOMIC_RELAXED) == height) return 0;
    __atomic_store_n(&g->preferred_width[id], width, __ATOMIC_RELAXED);
    __atomic_store_n(&g->preferred_height[id], height, __ATOMIC_RELAXED);
    uint32_t events = 1;
    memcpy(g->vio.config, &events, 4);
    g->vio.config_gen++;
    if (g->vio.status & 4) {
        if (hv_pci_msix_enabled(&g->vio.pci))
            hv_pci_msix_notify(&g->vio.pci, g->vio.config_msix_vector);
        else {
            g->vio.isr |= 2;
            hv_pci_set_intx(&g->vio.pci, 1);
        }
    }
    hv_machine_wake(g->vio.m);
    return 1;
}

static void reset_resources(HvVirtioGpu *g) {
    if (!g->worker_started) hv_gpu_backend_enter(&g->backend);
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) clear_scanout(g, i);
    for (HvVirtioGpuResource *r = g->resources; r; r = r->next)
        if (r->backend) release_resource_map(g, r);
    if (g->backend.available && g->backend.reset)
        g->backend.reset();
    g->edid_queried = 0;
    g->backend_context_used = 0;
    g->checkpoint_dirty = 0;
    while (g->contexts) {
        HvGpuContext *context = g->contexts;
        g->contexts = context->next;
        free(context);
    }
    while (g->resources) free_resource(g, g->resources);
    if (!g->worker_started) hv_gpu_backend_leave(&g->backend);
    pthread_mutex_lock(&g->fence_mu);
    while (g->pending) {
        HvGpuPending *pending = g->pending;
        g->pending = pending->next;
        free(pending);
    }
    g->pending_tail = NULL;
    pthread_mutex_unlock(&g->fence_mu);
}

static void reset_backend(HvVirtio *v) {
    HvVirtioGpu *g = v->dev;
    if (!g) return;
    if (g->worker_started) {
        __atomic_fetch_add(&g->epoch, 1, __ATOMIC_RELEASE);
        pthread_mutex_lock(&g->worker_mu);
        g->worker_kicks |= 3u;
        pthread_cond_signal(&g->worker_cv);
        pthread_mutex_unlock(&g->worker_mu);
    } else reset_resources(g);
    configure_backend(g);
}

static int poll_renderer(HvVirtioGpu *gpu);

static void *gpu_worker(void *opaque) {
    HvVirtioGpu *g = opaque;
    g->backend.cookie = g;
    g->backend.callbacks.write_fence = fence_done_ctx0;
    g->backend.callbacks.write_context_fence = fence_done;
#ifdef __ANDROID__
    pthread_setname_np(pthread_self(), "virtio-gpu");
#endif
    if (!g->backend.available) {
#ifdef __ANDROID__
        if (!g->vio.m->protected_session || g->vio.m->restore_gpu_backend)
#endif
            hv_virtio_gpu_backend_open(&g->backend, g, fence_done_ctx0, fence_done);
    }
    hv_gpu_backend_enter(&g->backend);
    pthread_mutex_lock(&g->worker_mu);
    g->worker_ready = 1;
    pthread_cond_broadcast(&g->worker_cv);
    for (;;) {
        while (!g->worker_stop) {
            int reset = g->worker_epoch != __atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE);
            if (g->worker_restore || g->worker_restore_contexts == 1 || g->worker_archive == 1 || (!g->worker_paused && (g->worker_kicks || reset))) break;
            g->worker_idle = 1;
            __atomic_store_n(&g->worker_busy, 0, __ATOMIC_RELEASE);
            pthread_cond_broadcast(&g->worker_cv);
            if (!g->worker_paused && __atomic_load_n(&g->worker_fences, __ATOMIC_ACQUIRE)) {
                struct timespec deadline;
                clock_gettime(CLOCK_REALTIME, &deadline);
                deadline.tv_nsec += 1000000;
                if (deadline.tv_nsec >= 1000000000) {
                    deadline.tv_sec++;
                    deadline.tv_nsec -= 1000000000;
                }
                int result = pthread_cond_timedwait(&g->worker_cv, &g->worker_mu, &deadline);
                if (result == ETIMEDOUT) break;
            } else pthread_cond_wait(&g->worker_cv, &g->worker_mu);
        }
        if (g->worker_stop) break;
        int restore = g->worker_restore;
        int contexts = g->worker_restore_contexts == 1;
        int context_result = 0;
        int archive = g->worker_archive == 1, archive_result = 0;
        unsigned kicks = g->worker_paused ? 0 : g->worker_kicks;
        if (!g->worker_paused) g->worker_kicks = 0;
        g->worker_idle = 0;
        __atomic_store_n(&g->worker_busy, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g->worker_mu);

        pthread_mutex_lock(&g->resource_mu);
        uint64_t epoch = __atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE);
        if (g->worker_epoch != epoch) {
            reset_resources(g);
            __atomic_store_n(&g->worker_epoch, epoch, __ATOMIC_RELEASE);
            __atomic_fetch_add(&g->worker_resets, 1, __ATOMIC_RELAXED);
        }
        if (archive) archive_result = context_archive(g, g->worker_archive_id,
            g->worker_archive_import, g->worker_archive_fd, &g->worker_archive_tag);
        if (contexts) context_result = restore_contexts(g, (HvGpuContext *)g->worker_contexts);
        if (restore) restore_outputs(g);
        for (int q = 0; q < g->vio.nq; q++) {
            if (!(kicks & (1u << q))) continue;
            for (unsigned count = 0; count < 64; count++) {
                HvVirtqElem element;
                hv_dev_lock(g->vio.m);
                int valid = epoch == __atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE);
                int got = valid && (g->vio.status & 4) && g->vio.q[q].enabled ?
                    hv_virtq_pop(&g->vio, q, &element) : 0;
                g->worker_features = g->vio.driver_features;
                hv_dev_unlock(g->vio.m);
                if (got <= 0) break;
                hv_gpu_backend_enter(&g->backend);
                if (q == CTRLQ) handle_control(g, &element);
                else clear_response(g, q, &element, RESP_OK_NODATA);
                __atomic_store_n(&g->diag_active_cmd, 0, __ATOMIC_RELAXED);
                __atomic_fetch_add(&g->worker_commands, 1, __ATOMIC_RELAXED);
                if (count == 63) {
                    pthread_mutex_lock(&g->worker_mu);
                    g->worker_kicks |= 1u << q;
                    pthread_mutex_unlock(&g->worker_mu);
                }
                pthread_mutex_lock(&g->worker_mu);
                int leave = g->worker_stop || g->worker_paused;
                if (leave) g->worker_kicks |= kicks;
                pthread_mutex_unlock(&g->worker_mu);
                if (leave) break;
            }
        }
        int fences = poll_renderer(g);
        __atomic_store_n(&g->worker_fences, fences, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g->resource_mu);

        pthread_mutex_lock(&g->worker_mu);
        if (archive) {
            g->worker_archive_result = archive_result;
            g->worker_archive = 2;
            pthread_cond_broadcast(&g->worker_cv);
        }
        if (contexts) {
            g->worker_contexts = NULL;
            g->worker_restore_contexts_result = context_result;
            g->worker_restore_contexts = 2;
            pthread_cond_broadcast(&g->worker_cv);
        }
        if (restore) {
            g->worker_restore = 0;
            pthread_cond_broadcast(&g->worker_cv);
        }
    }
    if (g->worker_archive == 1) {
        g->worker_archive_result = ECANCELED;
        g->worker_archive = 2;
        pthread_cond_broadcast(&g->worker_cv);
    }
    if (g->worker_restore_contexts == 1) {
        g->worker_contexts = NULL;
        g->worker_restore_contexts_result = ECANCELED;
        g->worker_restore_contexts = 2;
        pthread_cond_broadcast(&g->worker_cv);
    }
    pthread_mutex_unlock(&g->worker_mu);
    pthread_mutex_lock(&g->resource_mu);
    reset_resources(g);
    hv_virtio_gpu_backend_close(&g->backend);
    pthread_mutex_unlock(&g->resource_mu);
    return NULL;
}

int hv_virtio_gpu_start_worker(HvVirtioGpu *g) {
    if (!g || g->worker_started) return -1;
    g->worker_stop = g->worker_ready = g->worker_paused = g->worker_idle = 0;
    g->worker_kicks = 0;
    g->worker_started = 1;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    int result = pthread_attr_setstacksize(&attributes, 8u << 20);
    if (!result) result = pthread_create(&g->worker, &attributes, gpu_worker, g);
    pthread_attr_destroy(&attributes);
    if (result) {
        g->worker_started = 0;
        return -1;
    }
    pthread_mutex_lock(&g->worker_mu);
    while (!g->worker_ready) pthread_cond_wait(&g->worker_cv, &g->worker_mu);
    pthread_mutex_unlock(&g->worker_mu);
    return 0;
}

void hv_virtio_gpu_pause_worker(HvVirtioGpu *g, int pause) {
    if (!g || !g->worker_started) return;
    pthread_mutex_lock(&g->worker_mu);
    g->worker_paused = !!pause;
    pthread_cond_broadcast(&g->worker_cv);
    while (pause && !g->worker_idle && !g->worker_stop)
        pthread_cond_wait(&g->worker_cv, &g->worker_mu);
    pthread_mutex_unlock(&g->worker_mu);
}

int hv_virtio_gpu_snapshot_check(HvVirtioGpu *g) {
    if (!g) { errno = ENOTSUP; return -1; }
    pthread_mutex_lock(&g->worker_mu);
    int busy = g->worker_started &&
        (!g->worker_paused || !g->worker_idle || g->worker_stop || g->worker_restore || g->worker_restore_contexts || g->worker_archive || g->worker_kicks ||
         __atomic_load_n(&g->worker_busy, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&g->worker_fences, __ATOMIC_ACQUIRE) ||
         __atomic_load_n(&g->worker_epoch, __ATOMIC_ACQUIRE) !=
         __atomic_load_n(&g->epoch, __ATOMIC_ACQUIRE));
    pthread_mutex_unlock(&g->worker_mu);
    if (busy) { errno = EBUSY; return -1; }
    pthread_mutex_lock(&g->resource_mu);
    pthread_mutex_lock(&g->fence_mu);
    busy = g->pending != NULL;
    pthread_mutex_unlock(&g->fence_mu);
    int neptune = g->backend.available && g->backend.capset_id == 7;
    int unsupported = g->checkpoint_dirty ||
        (neptune ? (g->resources != NULL || (g->backend_context_used && !g->contexts)) :
         (g->contexts != NULL || g->backend_context_used ||
          (g->backend.available && (g->vio.status || g->resources))));
    for (HvGpuContext *c = g->contexts; c && !unsupported; c = c->next)
        unsupported = !c->id || c->flags != 7 || c->nlen > sizeof c->name;
    for (HvVirtioGpuResource *r = g->resources; r && !unsupported; r = r->next) {
        unsupported = r->backend || r->backend_3d || r->mapped || r->map_ptr ||
            r->scanout_mapped || r->scanout_ptr || r->blob_size || r->blob_flags ||
            !r->id || !r->shadow || r->width < 64 || r->width > 8192 ||
            r->height < 64 || r->height > 8192 ||
            (r->format != 1 && r->format != 2) || r->stride != r->width * 4 ||
            r->shadow_size != r->stride * r->height ||
            r->nbacking > HV_GPU_MAX_BACKING || (r->nbacking && !r->backing);
    }
    pthread_mutex_unlock(&g->resource_mu);
    if (busy || unsupported) {
        errno = busy ? EBUSY : ENOTSUP;
        return -1;
    }
    return 0;
}

void hv_virtio_gpu_stop(HvVirtioGpu *g) {
    if (!g || !g->worker_started) return;
    pthread_mutex_lock(&g->worker_mu);
    g->worker_stop = 1;
    pthread_cond_broadcast(&g->worker_cv);
    pthread_mutex_unlock(&g->worker_mu);
    pthread_join(g->worker, NULL);
    g->worker_started = 0;
}

void hv_virtio_gpu_destroy(HvVirtioGpu *g) {
    if (!g) return;
    if (g->worker_started) hv_virtio_gpu_stop(g);
    else {
        reset_resources(g);
        hv_virtio_gpu_backend_close(&g->backend);
    }
    for (unsigned i = 1; i < HV_GPU_SCANOUTS; i++) {
        pthread_mutex_destroy(&g->outputs[i].fb->mu);
        free(g->outputs[i].fb);
    }
    pthread_mutex_destroy(&g->resource_mu);
    pthread_mutex_destroy(&g->map_mu);
    pthread_mutex_destroy(&g->worker_mu);
    pthread_cond_destroy(&g->worker_cv);
    pthread_mutex_destroy(&g->fence_mu);
    free(g);
}

HvVirtioGpu *hv_virtio_gpu_create(HvMachine *m, HvPcie *bus, HvFbDisplay *fb) {
    HvVirtioGpu *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->diag_rejected_capset = UINT32_MAX;
    g->fb = fb;
    g->outputs[0].fb = fb;
    g->preferred_refresh_hz = 120;
    for (unsigned i = 0; i < HV_GPU_SCANOUTS; i++) {
        g->preferred_width[i] = 1024;
        g->preferred_height[i] = 768;
    }
    for (unsigned i = 1; i < HV_GPU_SCANOUTS; i++) {
        g->outputs[i].fb = hv_fb_display_create(m, NULL);
        if (!g->outputs[i].fb) { free(g); return NULL; }
    }
    pthread_mutex_init(&g->fence_mu, NULL);
    pthread_mutex_init(&g->resource_mu, NULL);
    pthread_mutex_init(&g->map_mu, NULL);
    pthread_mutex_init(&g->worker_mu, NULL);
    pthread_cond_init(&g->worker_cv, NULL);
    hv_virtio_init(&g->vio, m, 16, 0x038000, 2, FEATURE_EDID);
    g->vio.dev = g;
    int backend = 0;
#ifdef __ANDROID__
    if (hv_virtio_gpu_start_worker(g)) {
        hv_virtio_gpu_destroy(g);
        return NULL;
    }
    backend = g->backend.available;
#else
    backend = hv_virtio_gpu_backend_open(&g->backend, g, fence_done_ctx0, fence_done) == 0;
#endif
    g->backend.cookie = g;
    g->backend.callbacks.write_fence = fence_done_ctx0;
    g->backend.callbacks.write_context_fence = fence_done;
    if (backend) {
        fprintf(stderr, "virtio-gpu: capset id=%u version=%u size=%u\n",
                backend_capset_id(g), g->backend.capset_version, g->backend.capset_size);
    }
    uint32_t scanouts = HV_GPU_SCANOUTS;
    memcpy(g->vio.config + 8, &scanouts, sizeof scanouts);
    g->vio.dev = g;
    g->vio.notify = notify;
    g->vio.reset = reset_backend;
    g->vio.config_write = config_write;
    g->vio.shm_read = shm_read;
    g->vio.shm_write = shm_write;
    if (backend && hv_virtio_add_shared_memory(&g->vio, 2, SHMEM_SIZE, shm_read, shm_write) != 0) {
        if (g->worker_started) hv_virtio_gpu_stop(g);
        else hv_virtio_gpu_backend_close(&g->backend);
        g->backend.init_status = HV_GPU_INIT_SHARED_BAR;
    }
    configure_backend(g);
    hv_pci_add_bar(&g->vio.pci, 4, 0x8000, 1);
    hv_pci_add_msix(&g->vio.pci, 0xa0, 4, 0x4000, 0x5000, 3);
    if (hv_pcie_attach(bus, &g->vio.pci) < 0) {
        hv_virtio_gpu_destroy(g);
        return NULL;
    }
    fprintf(stderr, "virtio-gpu: 3D backend %s\n", g->backend.available ? "enabled" : "2D only");
    return g;
}

static int poll_renderer(HvVirtioGpu *gpu) {
    if (!gpu || !gpu->backend.available) return 0;
    if (gpu->backend.virgl2_size && !gpu->pending) return 0;
    if (!gpu->worker_started) hv_gpu_backend_enter(&gpu->backend);
    gpu->backend.poll();
    if (!gpu->worker_started) hv_gpu_backend_leave(&gpu->backend);
    __atomic_fetch_add(&gpu->worker_polls, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&gpu->fence_mu);
    HvGpuPending **link = &gpu->pending;
    gpu->pending_tail = NULL;
    unsigned completed = 0;
    while (*link) {
        HvGpuPending *pending = *link;
        if (!pending->done) {
            gpu->pending_tail = pending;
            link = &pending->next;
            continue;
        }
        *link = pending->next;
        const GpuHdr *response = (const GpuHdr *)pending->response;
        int delivered = response_now(&gpu->vio, pending->queue, &pending->element,
                                     pending->response, pending->length);
        if (delivered) {
            if (response->type >= RESP_ERR_UNSPEC) gpu->fence_failed++;
            else gpu->fence_delivered++;
            record_response(gpu, pending->command, response->type);
        }
#ifdef __ANDROID__
        GPU_TRACE(FENCE_END, pending->token, pending->ctx_id, pending->ring_idx,
                  response->fence_id, response->type, 0);
#endif
        completed |= 1u << pending->queue;
        free(pending);
    }
    int pending = gpu->pending != NULL;
    pthread_mutex_unlock(&gpu->fence_mu);
    if (!gpu->worker_started && (completed & (1u << CTRLQ))) hv_virtio_queue_interrupt(&gpu->vio, CTRLQ);
    return pending;
}

int hv_virtio_gpu_poll(HvVirtioGpu *gpu) {
    if (!gpu) return 0;
    if (!gpu->worker_started) return poll_renderer(gpu);
    pthread_mutex_lock(&gpu->worker_mu);
    int pending = gpu->worker_kicks || __atomic_load_n(&gpu->worker_busy, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gpu->worker_fences, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gpu->worker_epoch, __ATOMIC_ACQUIRE) !=
        __atomic_load_n(&gpu->epoch, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&gpu->worker_mu);
    return pending;
}
