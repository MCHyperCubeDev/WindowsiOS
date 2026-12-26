#include "display_sources.h"
#include "framebuffer.h"
#include "gpu_trace.h"
#include <assert.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static unsigned char guest_pixels[2 * 800 * 600 * 4];
static unsigned char gpu_pixel[4];
static const uint64_t base = 0x40000000;
_Atomic int hv_gpu_trace_active;

void hv_gpu_trace_record(enum HvGpuTraceEvent type, uint64_t a, uint64_t b,
    uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    (void)type; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
}

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t bytes) {
    (void)m;
    return pa >= base && bytes <= sizeof guest_pixels && pa - base <= sizeof guest_pixels - bytes ?
        guest_pixels + pa - base : NULL;
}

/* The device getter only selects an already allocated VirtIO framebuffer. */
HvFbDisplay *hv_virtio_gpu_output(HvVirtioGpu *gpu, unsigned id) {
    return gpu && id < HV_GPU_SCANOUTS ? (id ? gpu->outputs[id].fb : gpu->fb) : NULL;
}

typedef struct {
    uint64_t sequence;
    atomic_int started;
    int result;
} FrameWait;

static void *wait_for_frame(void *opaque) {
    FrameWait *wait = opaque;
    atomic_store(&wait->started, 1);
    wait->result = hv_fb_display_wait(wait->sequence, 100);
    return NULL;
}

static void frame_event_tests(HvFbDisplay *fb) {
    uint64_t sequence = hv_fb_display_sequence();
    assert(hv_fb_display_wait(sequence, 2) == 0);
    hv_fb_display_wake();
    assert(hv_fb_display_wait(sequence, 100) == 1); /* Update before wait cannot be lost. */
    for (int index = 0; index < 20; index++) {
        FrameWait wait = {.sequence = hv_fb_display_sequence()};
        pthread_t thread;
        assert(!pthread_create(&thread, NULL, wait_for_frame, &wait));
        while (!atomic_load(&wait.started)) usleep(50);
        if (index & 1) usleep(1000);
        hv_fb_display_flush_blob(fb);
        assert(!pthread_join(thread, NULL) && wait.result == 1);
    }
    sequence = hv_fb_display_sequence();
    hv_fb_display_clear_frame(fb);
    assert(hv_fb_display_wait(sequence, 100) == 1);
    sequence = hv_fb_display_sequence();
    assert(!hv_fb_display_set_frame(fb, base, guest_pixels, 800, 600, 3200, HV_FB_XR24));
    assert(hv_fb_display_wait(sequence, 100) == 1);
    puts("PASS: monotonic idle timeout, no lost notifications, concurrent flush, clear and new scanout wake");
}

int main(void) {
    alarm(5);
    static HvMachine machine;
    HvFbDisplay primary = {.m = &machine, .dma_fd = -1};
    HvFbDisplay second = {.dma_fd = -1}, ramfb = {.dma_fd = -1};
    HvVirtioGpu gpu = {.fb = &primary};
    gpu.vio.m = &machine;
    gpu.outputs[1].fb = &second;
    pthread_mutex_init(&machine.dev_mu, NULL);
    pthread_mutex_init(&primary.mu, NULL);
    pthread_mutex_init(&second.mu, NULL);
    pthread_mutex_init(&ramfb.mu, NULL);
    uint32_t config[7] = {__builtin_bswap32((uint32_t)(base >> 32)), __builtin_bswap32((uint32_t)base),
        __builtin_bswap32(HV_FB_XR24), 0, __builtin_bswap32(800), __builtin_bswap32(600), __builtin_bswap32(3200)};
    primary.ramfb_config = (uint8_t *)config;
    primary.active = 1;
    primary.fb_host = guest_pixels;
    primary.width = 800; primary.height = 600; primary.stride = 3200;
    assert(!hv_display_source_active(&primary, 0)); /* Boot fallback is not a GPU output. */
    assert(hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB) == &ramfb);
    assert(hv_display_source_active(&ramfb, HV_DISPLAY_RAMFB) && ramfb.fb_host == guest_pixels);
    assert(ramfb.width == 800 && ramfb.height == 600 && !ramfb.virtio_scanout && ramfb.dma_fd == -1);
    uint64_t generation = ramfb.generation;

    primary.virtio_scanout = 1;
    primary.fb_host = gpu_pixel;
    primary.width = 1366; primary.height = 768;
    primary.generation = 25; primary.updates = 22;
    assert(hv_display_source(&gpu, &ramfb, 0) == &primary);
    assert(hv_display_source(&gpu, &ramfb, 1) == &second);
    assert(hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB) == &ramfb);
    assert(ramfb.fb_host == guest_pixels && primary.fb_host == gpu_pixel);
    assert(ramfb.width == 800 && primary.width == 1366 && ramfb.generation == generation);
    assert(primary.generation == 25 && primary.updates == 22);
    HvFrameCache cache = {0};
    uint32_t first, end;
    assert(hv_frame_cache_update(&cache, ramfb.fb_host, 800, 600, 3200, HV_FB_XR24, &first, &end) == 1);
    guest_pixels[3200 + 4] = 81;
    hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB);
    assert(hv_frame_cache_update(&cache, ramfb.fb_host, 800, 600, 3200, HV_FB_XR24, &first, &end) == 1);
    assert(first == 1 && end == 2 && ramfb.generation == generation && primary.updates == 22);
    hv_frame_cache_clear(&cache);

    pthread_mutex_lock(&machine.dev_mu);
    assert(hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB) == &ramfb);
    assert(ramfb.width == 800);
    pthread_mutex_unlock(&machine.dev_mu);
    pthread_mutex_lock(&ramfb.mu);
    assert(hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB) == &ramfb);
    assert(pthread_mutex_trylock(&machine.dev_mu) == 0);
    pthread_mutex_unlock(&machine.dev_mu);
    pthread_mutex_unlock(&ramfb.mu);
    config[4] = __builtin_bswap32(640); config[5] = __builtin_bswap32(480);
    config[6] = __builtin_bswap32(2560);
    assert(hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB) == &ramfb);
    assert(ramfb.width == 640 && ramfb.height == 480 && ramfb.generation > generation);
    assert(primary.width == 1366 && primary.height == 768);
    memset(config, 0, sizeof config);
    hv_display_source(&gpu, &ramfb, HV_DISPLAY_RAMFB);
    assert(!hv_display_source_active(&ramfb, HV_DISPLAY_RAMFB) && !ramfb.fb_host);
    assert(hv_display_source_active(&primary, 0)); /* RAMFB reset leaves GPU untouched. */
    assert(!hv_display_source(&gpu, &ramfb, HV_DISPLAY_SOURCES));
    assert(!hv_display_source(NULL, &ramfb, HV_DISPLAY_RAMFB));
    frame_event_tests(&second);
    pthread_mutex_destroy(&ramfb.mu);
    pthread_mutex_destroy(&second.mu);
    pthread_mutex_destroy(&primary.mu);
    pthread_mutex_destroy(&machine.dev_mu);
    alarm(0);
    puts("PASS: separate RAMFB/VirtIO pixels and geometry, live RAMFB updates, busy device lock and reset");
    return 0;
}
