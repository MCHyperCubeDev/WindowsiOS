#define _POSIX_C_SOURCE 200809L
#include "framebuffer.h"
#include "fb_display.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef HV_TEST_DMA_SYNC
#include <errno.h>
#include <linux/dma-buf.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

static void reference(uint8_t *out, size_t out_stride, const uint8_t *in, size_t in_stride,
    uint32_t width, uint32_t height, uint32_t fourcc) {
    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t *pixel = in + y * in_stride + x * 4;
            uint8_t *target = out + y * out_stride + x * 4;
            if (fourcc == HV_FB_AB30) {
                uint32_t value;
                memcpy(&value, pixel, 4);
                target[0] = (value & 1023) / 4;
                target[1] = ((value >> 10) & 1023) / 4;
                target[2] = ((value >> 20) & 1023) / 4;
            } else {
                int swap = fourcc == HV_FB_AR24 || fourcc == HV_FB_XR24;
                target[0] = pixel[swap ? 2 : 0];
                target[1] = pixel[1];
                target[2] = pixel[swap ? 0 : 2];
            }
            target[3] = 255;
        }
    }
}

#ifdef HV_TEST_DMA_SYNC
static uint64_t expected_sync_flags;
static int sync_calls, next_error;

int __wrap_ioctl(int fd, unsigned long request, ...) {
    assert(fd >= 0 && request == DMA_BUF_IOCTL_SYNC);
    va_list args;
    va_start(args, request);
    struct dma_buf_sync *sync = va_arg(args, struct dma_buf_sync *);
    va_end(args);
    assert(sync->flags == expected_sync_flags);
    sync_calls++;
    if (!next_error) return 0;
    errno = next_error;
    next_error = 0;
    return -1;
}

static void dma_sync_tests(void) {
    int endpoints[2];
    assert(pipe(endpoints) == 0);
    assert(hv_frame_dma_read_sync(-1, 0) == 0);
    assert(hv_frame_dma_read_sync(-1, 1) == 0);
    assert(hv_frame_dma_read_sync(endpoints[0], 0) == -1 && sync_calls == 0);
    assert(write(endpoints[1], "x", 1) == 1);
    expected_sync_flags = DMA_BUF_SYNC_READ | DMA_BUF_SYNC_START;
    next_error = EINTR;
    assert(hv_frame_dma_read_sync(endpoints[0], 0) == 0 && sync_calls == 2);
    expected_sync_flags = DMA_BUF_SYNC_READ | DMA_BUF_SYNC_END;
    next_error = EAGAIN;
    assert(hv_frame_dma_read_sync(endpoints[0], 1) == 0 && sync_calls == 4);
    expected_sync_flags = DMA_BUF_SYNC_READ | DMA_BUF_SYNC_START;
    next_error = EIO;
    assert(hv_frame_dma_read_sync(endpoints[0], 0) == -1 && sync_calls == 5);
    close(endpoints[1]);
    assert(hv_frame_dma_read_sync(endpoints[0], 0) == -1 && sync_calls == 5);
    close(endpoints[0]);
    puts("PASS: DMA-BUF avoids busy or invalid reads and brackets CPU access with READ sync");
}
#endif

static void buffer_bounds_tests(void) {
    /* A crop can change while the Vulkan import for this allocation is reused. */
    assert(hv_frame_fits_buffer(8, 4, 64, 16, 240));
    assert(!hv_frame_fits_buffer(8, 4, 64, 20, 240));
    assert(!hv_frame_fits_buffer(8, 5, 64, 16, 240));
    assert(!hv_frame_fits_buffer(8, 4, 68, 16, 240));
    assert(!hv_frame_fits_buffer(8, 4, 28, 0, 240));
    assert(!hv_frame_fits_buffer(0, 4, 64, 0, 240));
    assert(!hv_frame_fits_buffer(8, 0, 64, 0, 240));
    assert(hv_frame_fits_buffer(8, 1, 64, 16, 48));
    assert(!hv_frame_fits_buffer(1, 2, 4, UINT64_MAX - 3, UINT64_MAX));
    puts("PASS: scanout bounds cover cached-buffer crop and pitch changes");
}

static void copy_tests(void) {
    const uint32_t formats[] = {HV_FB_AR24, HV_FB_XR24, HV_FB_AB24, HV_FB_XB24, HV_FB_AB30};
    for (unsigned format = 0; format < sizeof formats / sizeof *formats; format++) {
        for (uint32_t width = 1; width <= 65; width++) {
            size_t src_stride = width * 4 + 7, dst_stride = width * 4 + 13;
            size_t src_size = 1 + src_stride * 5, dst_size = 3 + dst_stride * 5;
            uint8_t *source = malloc(src_size), *saved = malloc(src_size);
            uint8_t *actual = malloc(dst_size), *expected = malloc(dst_size);
            assert(source && saved && actual && expected);
            for (size_t i = 0; i < src_size; i++) source[i] = (i * 73 + i / 7) & 255;
            memcpy(saved, source, src_size);
            memset(actual, 0x5a, dst_size);
            memset(expected, 0x5a, dst_size);
            reference(expected + 3, dst_stride, source + 1, src_stride, width, 5, formats[format]);
            hv_frame_copy_rgba(actual + 3, dst_stride, source + 1, src_stride, width, 5, formats[format]);
            assert(!memcmp(expected, actual, dst_size));
            assert(!memcmp(source, saved, src_size));
            free(source); free(saved); free(actual); free(expected);
        }
    }
    puts("PASS: five pixel formats, SIMD tails, unaligned rows, padding and opaque alpha");
}

static void cache_tests(void) {
    HvFrameCache cache = {0};
    uint8_t source[4 * 44] = {0};
    uint32_t first, end;
    assert(hv_frame_cache_update(&cache, source, 9, 4, 44, HV_FB_XR24, &first, &end) == 1);
    assert(first == 0 && end == 4);
    assert(!hv_frame_cache_update(&cache, source, 9, 4, 44, HV_FB_XR24, &first, &end));
    source[36] = 42; /* Row padding must not trigger an upload. */
    assert(!hv_frame_cache_update(&cache, source, 9, 4, 44, HV_FB_XR24, &first, &end));
    source[44 + 3] = 63;
    assert(hv_frame_cache_update(&cache, source, 9, 4, 44, HV_FB_XR24, &first, &end) == 1);
    assert(first == 1 && end == 2 && cache.pixels[36 + 3] == 63);
    source[2] = 7; source[3 * 44] = 8;
    assert(hv_frame_cache_update(&cache, source, 9, 4, 44, HV_FB_XR24, &first, &end) == 1);
    assert(first == 0 && end == 4);
    for (unsigned row = 0; row < 4; row++) assert(!memcmp(cache.pixels + row * 36, source + row * 44, 36));
    assert(hv_frame_cache_update(&cache, source, 9, 4, 44, HV_FB_AB24, &first, &end) == 1);
    assert(first == 0 && end == 4);
    assert(hv_frame_cache_update(&cache, source, 8, 3, 44, HV_FB_AB24, &first, &end) == 1);
    assert(first == 0 && end == 3);
    uint8_t *saved = cache.pixels;
    assert(hv_frame_cache_update(&cache, source, 0, 3, 44, HV_FB_AB24, &first, &end) == -1);
    assert(hv_frame_cache_update(&cache, source, 9, 3, 35, HV_FB_AB24, &first, &end) == -1);
    assert(cache.pixels == saved);
    hv_frame_cache_clear(&cache);
    assert(!cache.pixels && !cache.width);
    assert(hv_frame_cache_update(&cache, source, 8, 3, 44, HV_FB_AB24, &first, &end) == 1);
    assert(first == 0 && end == 3);
    hv_frame_cache_clear(&cache);
    hv_frame_cache_clear(&cache);
    puts("PASS: full first frame, unchanged pixels, dirty rows, format/size changes and cache reset");
}

#if defined(__aarch64__)
/* Previous Android CPU presenter, retained here only for the A/B benchmark. */
static void legacy(uint8_t *out, size_t out_stride, const uint8_t *in, size_t in_stride,
    uint32_t width, uint32_t height, uint32_t fourcc) {
    int bgra = fourcc == HV_FB_AR24 || fourcc == HV_FB_XR24;
    for (uint32_t y = 0; y < height; y++) {
        uint32_t x = 0;
        for (; fourcc != HV_FB_AB30 && x + 8 <= width; x += 8) {
            uint8x8x4_t p = vld4_u8(in + y * in_stride + x * 4);
            uint8x8x4_t q = {{p.val[bgra ? 2 : 0], p.val[1], p.val[bgra ? 0 : 2], vdup_n_u8(255)}};
            vst4_u8(out + y * out_stride + x * 4, q);
        }
        reference(out + y * out_stride + x * 4, out_stride,
            in + y * in_stride + x * 4, in_stride, width - x, 1, fourcc);
    }
}
#endif

static double now(void) {
    struct timespec time;
    assert(!clock_gettime(CLOCK_MONOTONIC, &time));
    return time.tv_sec + time.tv_nsec * 1e-9;
}

static void benchmark(void) {
    const uint32_t width = 1920, height = 1080, count = 240;
    size_t stride = width * 4, size = stride * height;
    uint8_t *source = malloc(size), *out = malloc(size);
    assert(source && out);
    for (size_t i = 0; i < size; i++) source[i] = (i * 73 + i / 7) & 255;
    for (unsigned format = 0; format < 2; format++) {
        uint32_t fourcc = format ? HV_FB_AB30 : HV_FB_XR24;
#if defined(__aarch64__)
        double start = now();
        for (unsigned i = 0; i < count; i++) legacy(out, stride, source, stride, width, height, fourcc);
        printf("1080p %s previous CPU conversion: %.3f ms/frame\n",
            format ? "RGB10" : "BGRX", (now() - start) * 1000 / count);
#endif
        double current = now();
        for (unsigned i = 0; i < count; i++)
            hv_frame_copy_rgba(out, stride, source, stride, width, height, fourcc);
        printf("1080p %s current CPU conversion: %.3f ms/frame; pixel=%u\n",
            format ? "RGB10" : "BGRX", (now() - current) * 1000 / count, out[size / 2]);
    }
    HvFrameCache cache = {0};
    uint32_t first, end;
    assert(hv_frame_cache_update(&cache, source, width, height, stride, HV_FB_XR24, &first, &end) == 1);
    for (unsigned changing = 0; changing < 3; changing++) {
        uint64_t uploaded = 0;
        double start = now();
        for (unsigned i = 0; i < count; i++) {
            if (changing == 1) source[(height / 2) * stride] ^= 1;
            if (changing == 2) {
                for (uint32_t row = 0; row < height; row++) source[row * stride] ^= 1;
            }
            int changed = hv_frame_cache_update(&cache, source, width, height, stride, HV_FB_XR24, &first, &end);
            assert(changed == (changing != 0));
            if (changed) uploaded += (uint64_t)(end - first) * stride;
        }
        printf("1080p RAMFB %s: %.3f ms/sample, %.3f MiB/upload\n",
            changing == 0 ? "idle" : changing == 1 ? "one dirty row" : "all dirty rows",
            (now() - start) * 1000 / count, (double)uploaded / count / (1 << 20));
    }
    hv_frame_cache_clear(&cache);
    free(source); free(out);
}

int main(int argc, char **argv) {
#ifdef HV_TEST_DMA_SYNC
    dma_sync_tests();
#endif
    buffer_bounds_tests();
    copy_tests();
    cache_tests();
    if (argc == 2 && !strcmp(argv[1], "--bench")) benchmark();
    return 0;
}
