#define _POSIX_C_SOURCE 200809L
#include "virtio_gpu_backend.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static atomic_int completed;
static void fence(void *cookie, uint32_t id) { (void)cookie; (void)id; }
static void context_fence(void *cookie, uint32_t ctx, uint32_t ring, uint64_t id) {
    (void)cookie;
    if (ring == 0 && ctx == 17 && id == 1) atomic_fetch_or(&completed, 1);
    if (ring == 0 && ctx == 18 && id == 2) atomic_fetch_or(&completed, 2);
}

/* Tests the real renderer's transport without modifying or booting a guest disk. */
int main(void) {
    HvVirtioGpuBackend b;
    void *map = NULL;
    uint64_t size = 0;
    uint32_t map_info = 0;
    int context = 0, gl_context = 0, resource = 0, mapped = 0, result = 1;
    setenv("HV_GPU_PROTOCOL", "venus", 1);
    if (hv_virtio_gpu_backend_open(&b, &b, fence, context_fence)) return 1;
    if (!b.virgl2_size) {
        fputs("VirGL2/EGL did not initialize\n", stderr);
        hv_virtio_gpu_backend_close(&b);
        return 1;
    }
    hv_gpu_backend_enter(&b);
    uint32_t *caps = calloc(1, b.capset_size);
    if (!caps) goto done;
    b.fill_caps(b.capset_id, b.capset_version, caps);
    printf("Venus capset: size=%u wire=%u VulkanXML=0x%x\n", b.capset_size, caps[0], caps[1]);
    free(caps);
    if (b.context_create_with_flags(17, HV_GPU_CAPSET_VENUS, 5, "probe")) goto done;
    context = 1;
    const HvGpuBlobArgs args = {.res_handle=31, .ctx_id=17, .blob_mem=2,
        .blob_flags=1, .blob_id=0, .size=4096};
    if (b.resource_create_blob(&args)) goto done;
    resource = 1;
    if (b.resource_map(31, &map, &size) || !map) goto done;
    mapped = 1;
    if (size < 4096 || b.resource_get_map_info(31, &map_info)) goto done;
    memset(map, 0x5a, 4096);
    if (b.context_create_fence(17, 0, 0, 1)) goto done;
    if (b.context_create_with_flags(18, HV_GPU_CAPSET_VIRGL2, 8, "probe-gl")) goto done;
    gl_context = 1;
    uint32_t nop = 0; /* VIRGL_CCMD_NOP */
    if (b.submit_cmd(&nop, 18, 1) || b.context_create_fence(18, 0, 0, 2)) goto done;
    for (unsigned i = 0; i < 500 && atomic_load(&completed) != 3; i++) {
        const struct timespec delay = {.tv_nsec=10000000};
        b.poll();
        nanosleep(&delay, NULL);
    }
    if (atomic_load(&completed) != 3) goto done;
    printf("PASS: real VirGL2 and Venus contexts, host blob mapping (%llu bytes, cache=%u), both ring-0 fences\n",
           (unsigned long long)size, map_info);
    result = 0;
done:
    if (mapped) b.resource_unmap(31);
    if (resource) b.resource_unref(31);
    if (gl_context) b.context_destroy(18);
    if (context) b.context_destroy(17);
    hv_gpu_backend_leave(&b);
    hv_virtio_gpu_backend_close(&b);
    if (result) fputs("FAIL: Venus transport probe\n", stderr);
    return result;
}
