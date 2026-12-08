#ifndef HV_ANDROID_FRAMEBUFFER_H
#define HV_ANDROID_FRAMEBUFFER_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *pixels;
    uint32_t width, height, fourcc;
} HvFrameCache;

#ifdef __linux__
/* START checks implicit write fences without waiting. END is required after
 * a successful START. A negative fd denotes ordinary host memory. */
int hv_frame_dma_read_sync(int fd, int end);
#endif

/* A packed 32-bit frame need not include padding after its last row. */
int hv_frame_fits_buffer(uint32_t width, uint32_t height, uint32_t stride,
    uint64_t offset, uint64_t buffer_size);

void hv_frame_cache_clear(HvFrameCache *cache);
/* Returns 1 for changed rows [first, end), 0 for identical pixels, -1 on allocation failure. */
int hv_frame_cache_update(HvFrameCache *cache, const uint8_t *source,
    uint32_t width, uint32_t height, size_t stride, uint32_t fourcc,
    uint32_t *first, uint32_t *end);
void hv_frame_copy_rgba(uint8_t *destination, size_t destination_stride,
    const uint8_t *source, size_t source_stride,
    uint32_t width, uint32_t height, uint32_t fourcc);

#endif
