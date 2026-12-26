#include "jit_region.h"
#include "sys/mman.h"
#include <string.h>

/* Cross-architecture machine metadata retains its cache capacity. The TCG
   backend owns the executable translations; this region never executes A64. */
int hv_jit_region_open(HvJitRegion *region, size_t bytes) {
    memset(region, 0, sizeof *region);
    region->base = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (region->base == MAP_FAILED) { region->base = NULL; return -1; }
    region->capacity = bytes / 4;
    region->owned = 1;
    return 0;
}
int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes) {
    memset(region, 0, sizeof *region);
    region->base = rx;
    region->rw_diff = (char *)rw - (char *)rx;
    region->capacity = bytes / 4;
    return rx && bytes ? 0 : -1;
}
void hv_jit_region_close(HvJitRegion *region) {
    if (region->owned && region->base) munmap(region->base, region->capacity * 4);
    memset(region, 0, sizeof *region);
}
void hv_jit_reset(HvJitRegion *region) { region->used = 0; }
void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *source, size_t bytes) {
    memcpy((char *)start + region->rw_diff, source, bytes);
}
void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words) {
    (void)region; (void)start; (void)words;
}
void hv_jit_finish_block(HvJitRegion *region, uint32_t *hot, size_t hot_words, uint32_t *cold, size_t cold_words) {
    (void)region; (void)hot; (void)hot_words; (void)cold; (void)cold_words;
}
