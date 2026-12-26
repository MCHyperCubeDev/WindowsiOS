/* Execute the production GLES presenter with real EGL rendering and pixel readback.
 * Android windows use pbuffers. Additional bridge tests substitute AHB/EGLImage
 * import and DMA source synchronization; they do not exercise device AHB/Vulkan. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <assert.h>
#include <stdlib.h>
#include <signal.h>
#include <stdint.h>
#include <unistd.h>

static int test_fence_busy;
static unsigned test_waits;
static GLenum test_client_wait(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    assert(sync && flags == 0 && timeout == 0);
    test_waits++;
    return test_fence_busy ? GL_TIMEOUT_EXPIRED : GL_CONDITION_SATISFIED;
}
static unsigned test_finishes;
static void test_finish(void) {
    test_finishes++;
    glFinish();
}
#define glFinish test_finish
#define glClientWaitSync test_client_wait
#include "../android/native/framebuffer.h"
static unsigned test_dma_reads;
static int test_dma_read_sync(int fd, int end) {
    (void)end;
    if (fd >= 0) test_dma_reads++;
    return 0; /* Only the synthetic bridge source has an fd in this test. */
}
#define hv_frame_dma_read_sync test_dma_read_sync

static EGLDisplay headless_display(EGLNativeDisplayType display);
static EGLBoolean pbuffer_config(EGLDisplay display, const EGLint *attributes,
    EGLConfig *configs, EGLint capacity, EGLint *count);
static EGLSurface pbuffer_surface(EGLDisplay display, EGLConfig config,
    EGLNativeWindowType window, const EGLint *attributes);
#define eglGetDisplay headless_display
#define eglChooseConfig pbuffer_config
#define eglCreateWindowSurface pbuffer_surface
#include "../android/native/gpu_present.c"
#undef eglGetDisplay
#undef eglChooseConfig
#undef eglCreateWindowSurface
#undef glClientWaitSync
#undef glFinish
#undef hv_frame_dma_read_sync

struct AHardwareBuffer { unsigned id; };
static struct AHardwareBuffer test_buffers[HV_GPU_BUFFER_COUNT];
static int test_copy_mode = 1;
static unsigned test_copy_calls;
static unsigned test_slots[32];
static unsigned test_acquires[HV_GPU_BUFFER_COUNT];
static unsigned test_releases[HV_GPU_BUFFER_COUNT];
static int source_released;

_Atomic int hv_gpu_trace_active = 1;
static EGLDisplay display;

void hv_gpu_trace_record(enum HvGpuTraceEvent type, uint64_t a, uint64_t b,
    uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    (void)a; (void)b; (void)c; (void)d; (void)e; (void)f;
    assert(type != GPU_TRACE_GL_ERROR && type != GPU_TRACE_EGL_ERROR);
}

void AHardwareBuffer_acquire(AHardwareBuffer *buffer) {
    assert(buffer >= test_buffers && buffer < test_buffers + HV_GPU_BUFFER_COUNT);
    test_acquires[buffer->id]++;
}
void AHardwareBuffer_release(AHardwareBuffer *buffer) {
    assert(buffer >= test_buffers && buffer < test_buffers + HV_GPU_BUFFER_COUNT);
    test_releases[buffer->id]++;
}
int hv_gpu_buffer_copy(const HvFbDisplay *fb, unsigned slot, HvGpuBufferFrame *frame) {
    (void)fb;
    assert(!source_released);
    assert(slot < HV_GPU_BUFFER_COUNT);
    assert(test_copy_calls < sizeof test_slots / sizeof *test_slots);
    test_slots[test_copy_calls++] = slot;
    if (test_copy_mode <= 0) return test_copy_mode;
    frame->buffer = &test_buffers[slot];
    frame->copy_ticks = 72;
    frame->wait_ticks = 48;
    return 1;
}
void hv_gpu_buffer_reset(void) {}

static EGLDisplay headless_display(EGLNativeDisplayType native) {
    assert(native == EGL_DEFAULT_DISPLAY);
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    assert(get_display);
    display = get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    assert(display != EGL_NO_DISPLAY);
    return display;
}

static EGLBoolean pbuffer_config(EGLDisplay dpy, const EGLint *attributes,
    EGLConfig *configs, EGLint capacity, EGLint *count) {
    EGLint adjusted[32];
    size_t i = 0;
    for (; attributes[i] != EGL_NONE; i += 2) {
        assert(i + 2 < sizeof adjusted / sizeof *adjusted);
        adjusted[i] = attributes[i];
        adjusted[i + 1] = attributes[i] == EGL_SURFACE_TYPE ? EGL_PBUFFER_BIT : attributes[i + 1];
    }
    adjusted[i] = EGL_NONE;
    return eglChooseConfig(dpy, adjusted, configs, capacity, count);
}

static EGLSurface pbuffer_surface(EGLDisplay dpy, EGLConfig config,
    EGLNativeWindowType native, const EGLint *attributes) {
    assert(!attributes);
    ANativeWindow *window = native;
    const EGLint size[] = {EGL_WIDTH, window->width, EGL_HEIGHT, window->height, EGL_NONE};
    return eglCreatePbufferSurface(dpy, config, size);
}

static void fill(HvFbDisplay *fb, uint8_t r, uint8_t g, uint8_t b) {
    int bgra = fb->fourcc == HV_FB_AR24 || fb->fourcc == HV_FB_XR24;
    for (uint32_t y = 0; y < fb->height; y++)
        for (uint32_t x = 0; x < fb->width; x++) {
            uint8_t *p = (uint8_t *)fb->fb_host + y * fb->stride + x * 4;
            p[0] = bgra ? b : r;
            p[1] = g;
            p[2] = bgra ? r : b;
            p[3] = 0; /* Presenter must make the visible frame opaque. */
        }
}

static void release_test_source(void *opaque) {
    HvFbDisplay *fb = opaque;
    assert(!source_released);
    source_released = 1;
    /* A producer may immediately replace/free every field after releasing its lock. */
    fb->fb_host = NULL;
    fb->width = fb->height = fb->stride = fb->fourcc = 0;
    fb->dma_fd = -1;
    fb->generation = UINT64_MAX;
}

static int draw_checked(ANativeWindow *window, HvFbDisplay *fb) {
    HvFbDisplay saved = *fb;
    source_released = 0;
    HvGpuDraw draw = {.release_source = release_test_source, .opaque = fb};
    int path = hv_android_gpu_draw(window, fb, &draw);
    if (path == 0 || path == 2) assert(source_released);
    if (path == -2) assert(!source_released);
    if (path == 2) assert(draw.copy_ticks == 72 && draw.copy_wait_ticks == 48);
    *fb = saved;
    return path;
}

static void present_path(ANativeWindow *window, HvFbDisplay *fb, int path, uint8_t r, uint8_t g, uint8_t b) {
    assert(draw_checked(window, fb) == path);
    size_t bytes = (size_t)window->width * window->height * 4;
    uint8_t *pixels = malloc(bytes);
    assert(pixels);
    glReadPixels(0, 0, window->width, window->height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    assert(glGetError() == GL_NO_ERROR);
    for (size_t i = 0; i < bytes; i += 4)
        assert(pixels[i] == r && pixels[i + 1] == g && pixels[i + 2] == b && pixels[i + 3] == 255);
    free(pixels);
    assert(hv_android_gpu_swap());
}

static void present(ANativeWindow *window, HvFbDisplay *fb, uint8_t r, uint8_t g, uint8_t b) {
    present_path(window, fb, 0, r, g, b);
}

static unsigned test_imports, test_destroys;
static EGLClientBuffer EGLAPIENTRY mock_native_buffer(const AHardwareBuffer *buffer) {
    return (EGLClientBuffer)buffer;
}
static EGLImageKHR EGLAPIENTRY mock_import_image(EGLDisplay dpy, EGLContext ctx,
    EGLenum target, EGLClientBuffer buffer, const EGLint *attributes) {
    (void)dpy; (void)attributes;
    assert(ctx == EGL_NO_CONTEXT && target == EGL_NATIVE_BUFFER_ANDROID);
    assert(source_released); /* Lock is released before EGL import, not after draw. */
    test_imports++;
    return (EGLImageKHR)buffer;
}
static EGLBoolean EGLAPIENTRY mock_destroy_image(EGLDisplay dpy, EGLImageKHR image) {
    (void)dpy;
    assert(image);
    test_destroys++;
    return EGL_TRUE;
}
static void mock_bind_image(GLenum target, EGLImageKHR image) {
    /* Substitute only AHB import: the production shader samples a real texture. */
    const AHardwareBuffer *buffer = (const AHardwareBuffer *)image;
    const uint8_t colors[HV_GPU_BUFFER_COUNT][4] = {{255, 0, 0, 0}, {0, 255, 0, 0}, {0, 0, 255, 0}};
    assert(target == GL_TEXTURE_2D && buffer->id < HV_GPU_BUFFER_COUNT);
    glTexImage2D(target, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, colors[buffer->id]);
}

static void multibuffer_tests(ANativeWindow *window, HvFbDisplay *source) {
    assert(HV_GPU_BUFFER_COUNT == 3);
    for (unsigned i = 0; i < HV_GPU_BUFFER_COUNT; i++) test_buffers[i].id = i;
    /* Keep the existing real context; substitute the platform import boundary. */
    gpu.dmabuf_supported = 0;
    gpu.import_image = mock_import_image;
    gpu.destroy_image = mock_destroy_image;
    gpu.get_native_buffer = mock_native_buffer;
    gpu.bind_image = mock_bind_image;
    HvFbDisplay fb = *source;
    fb.dma_fd = 123;
    fb.fourcc = HV_FB_AB24;
    unsigned finishes = test_finishes;
    test_fence_busy = 1;
    present_path(window, &fb, 2, 255, 0, 0);
    present_path(window, &fb, 2, 0, 255, 0);
    present_path(window, &fb, 2, 0, 0, 255);
    assert(test_copy_calls == 3 && test_imports == 3);
    for (unsigned i = 0; i < HV_GPU_BUFFER_COUNT; i++) {
        assert(test_slots[i] == i && test_acquires[i] == 1);
        assert(gpu.frames[i].released && gpu.frames[i].texture && gpu.frames[i].image);
    }
    unsigned waits = test_waits;
    assert(draw_checked(window, &fb) == -2);
    assert(test_waits == waits + HV_GPU_BUFFER_COUNT);
    assert(test_copy_calls == 3 && test_dma_reads == 0); /* All busy: never CPU upload. */
    test_fence_busy = 0;
    present_path(window, &fb, 2, 255, 0, 0);
    assert(test_slots[3] == 0 && test_imports == 3); /* Reuse imported texture. */
    test_copy_mode = 0;
    assert(draw_checked(window, &fb) == -2);
    assert(test_copy_calls == 5 && test_dma_reads == 0); /* Producer busy: skip. */
    test_copy_mode = -1;
    present_path(window, &fb, 0, 0, 255, 0); /* Unavailable: actual CPU upload. */
    assert(test_dma_reads == 2);
    test_copy_mode = 1;
    assert(test_finishes == finishes); /* No per-frame full GPU drain. */
    hv_android_gpu_surface_changed();
    assert(test_finishes == finishes + 1); /* Teardown drains once. */
    assert(test_destroys == 3);
    for (unsigned i = 0; i < HV_GPU_BUFFER_COUNT; i++) {
        assert(test_releases[i] == test_acquires[i]);
        assert(!gpu.frames[i].released && !gpu.frames[i].image && !gpu.frames[i].texture);
    }
    assert(gpu.next_frame == 0);
    puts("PASS: three-slot rotation, real texture sampling, reuse, deterministic busy skip, fallback and cleanup (mock AHB import)");
}

int main(void) {
    alarm(20);
    static uint8_t ram_pixels[64 * (64 * 4 + 32)], first_pixels[96 * 64 * 4], second_pixels[64 * 96 * 4];
    HvFbDisplay ramfb = {.fb_host = ram_pixels, .width = 64, .height = 64, .stride = 64 * 4 + 32,
        .fourcc = HV_FB_XR24, .active = 1, .dma_fd = -1, .generation = 1};
    HvFbDisplay first = {.fb_host = first_pixels, .width = 96, .height = 64, .stride = 96 * 4,
        .fourcc = HV_FB_AB24, .active = 1, .virtio_scanout = 1, .dma_fd = -1, .generation = 25, .updates = 22};
    HvFbDisplay second = {.fb_host = second_pixels, .width = 64, .height = 96, .stride = 64 * 4,
        .fourcc = HV_FB_AR24, .active = 1, .virtio_scanout = 1, .dma_fd = -1, .generation = 25, .updates = 22};
    ANativeWindow window = {96, 64}, replacement = {120, 80};
    fill(&ramfb, 255, 0, 0);
    fill(&first, 0, 255, 0);
    fill(&second, 0, 0, 255);
    for (int i = 0; i < 20; i++) {
        present(&window, &ramfb, 255, 0, 0);
        assert(draw_checked(&window, &ramfb) == -2); /* Unchanged RAMFB is skipped. */
        present(&window, &first, 0, 255, 0);
        present(&window, &second, 0, 0, 255); /* Same counters, different framebuffer. */
    }
    present(&window, &ramfb, 255, 0, 0);
    fill(&ramfb, 255, 255, 0); /* Live CPU writes, without a VirtIO flush. */
    present(&window, &ramfb, 255, 255, 0);
    assert(ramfb.generation == 1 && first.generation == 25 && first.updates == 22);
    present(&replacement, &ramfb, 255, 255, 0);
    present(&replacement, &first, 0, 255, 0);
    hv_android_gpu_surface_changed();
    present(&replacement, &second, 0, 0, 255);
    multibuffer_tests(&replacement, &first);
    hv_android_gpu_surface_changed();
    assert(eglTerminate(display));
    alarm(0);
    puts("PASS: real EGL pixel readback across 60 source switches, RAMFB CPU writes and surface recreation");
    return 0;
}
