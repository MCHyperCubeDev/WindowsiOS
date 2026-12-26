#include "framebuffer.h"
#include "fb_display.h"
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <errno.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>

int hv_frame_dma_read_sync(int fd, int end) {
    if (fd < 0) return 0;
    if (!end) {
        struct pollfd writer = {.fd = fd, .events = POLLIN};
        if (poll(&writer, 1, 0) != 1 || !(writer.revents & POLLIN) ||
            (writer.revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
    }
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_READ |
        (end ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START)};
    int result;
    do {
        result = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    } while (result < 0 && (errno == EINTR || errno == EAGAIN));
    return result;
}
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

int hv_frame_fits_buffer(uint32_t width, uint32_t height, uint32_t stride,
    uint64_t offset, uint64_t buffer_size) {
    uint64_t row_bytes = (uint64_t)width * 4;
    if (!width || !height || row_bytes > stride || offset > buffer_size) return 0;
    uint64_t available = buffer_size - offset;
    if (row_bytes > available) return 0;
    return height - 1 <= (available - row_bytes) / stride;
}

void hv_frame_cache_clear(HvFrameCache *cache) {
    free(cache->pixels);
    memset(cache, 0, sizeof *cache);
}

int hv_frame_cache_update(HvFrameCache *cache, const uint8_t *source,
    uint32_t width, uint32_t height, size_t stride, uint32_t fourcc,
    uint32_t *first, uint32_t *end) {
    size_t row_bytes = (size_t)width * 4;
    if (!width || !height || stride < row_bytes || height > SIZE_MAX / row_bytes) return -1;
    int reset = !cache->pixels || cache->width != width || cache->height != height ||
        cache->fourcc != fourcc;
    if (reset) {
        uint8_t *pixels = malloc(row_bytes * height);
        if (!pixels) return -1;
        hv_frame_cache_clear(cache);
        *cache = (HvFrameCache){pixels, width, height, fourcc};
    }
    *first = height;
    *end = 0;
    for (uint32_t row = 0; row < height; row++) {
        uint8_t *previous = cache->pixels + row * row_bytes;
        const uint8_t *current = source + row * stride;
        if (reset || memcmp(previous, current, row_bytes)) {
            /* Upload this copy: the guest can keep writing its framebuffer. */
            memcpy(previous, current, row_bytes);
            if (*first == height) *first = row;
            *end = row + 1;
        }
    }
    return *end != 0;
}

void hv_frame_copy_rgba(uint8_t *destination, size_t destination_stride,
    const uint8_t *source, size_t source_stride,
    uint32_t width, uint32_t height, uint32_t fourcc) {
    int bgra = fourcc == HV_FB_AR24 || fourcc == HV_FB_XR24;
    int rgb10 = fourcc == HV_FB_AB30;
#if defined(__aarch64__)
    const uint8x16_t swap = {2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15};
    const uint32x4_t alpha = vdupq_n_u32(0xff000000);
    const uint32x4_t mask = vdupq_n_u32(255);
#endif
    for (uint32_t row = 0; row < height; row++) {
        const uint8_t *in = source + row * source_stride;
        uint8_t *out = destination + row * destination_stride;
        uint32_t column = 0;
#if defined(__aarch64__)
        for (; column + 4 <= width; column += 4) {
            uint32x4_t pixels = vreinterpretq_u32_u8(vld1q_u8(in + column * 4));
            if (rgb10) {
                uint32x4_t red = vandq_u32(vshrq_n_u32(pixels, 2), mask);
                uint32x4_t green = vshlq_n_u32(vandq_u32(vshrq_n_u32(pixels, 12), mask), 8);
                uint32x4_t blue = vshlq_n_u32(vandq_u32(vshrq_n_u32(pixels, 22), mask), 16);
                pixels = vorrq_u32(vorrq_u32(red, green), blue);
            } else if (bgra) {
                pixels = vreinterpretq_u32_u8(vqtbl1q_u8(vreinterpretq_u8_u32(pixels), swap));
            }
            vst1q_u8(out + column * 4, vreinterpretq_u8_u32(vorrq_u32(pixels, alpha)));
        }
#endif
        for (; column < width; column++) {
            const uint8_t *pixel = in + column * 4;
            uint8_t *result = out + column * 4;
            if (rgb10) {
                uint32_t packed;
                memcpy(&packed, pixel, sizeof packed);
                result[0] = (packed >> 2) & 255;
                result[1] = (packed >> 12) & 255;
                result[2] = (packed >> 22) & 255;
            } else {
                result[0] = pixel[bgra ? 2 : 0];
                result[1] = pixel[1];
                result[2] = pixel[bgra ? 0 : 2];
            }
            result[3] = 255;
        }
    }
}
