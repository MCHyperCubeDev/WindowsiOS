#include "jit_region.h"

#include <stdio.h>
#include <stdlib.h>

/* Both shapes: macOS MAP_JIT, and the iOS split mapping (RX plus an RW alias). */
static int one(const char *what) {
    HvJitRegion region;
    if (hv_jit_region_open(&region, 1 << 20) != 0) {
        printf("%s: could not map the JIT region\n", what);
        return 1;
    }
    uint32_t *code = hv_jit_reserve(&region, 1026);
    uint32_t *cold = code + 1024;
    uint32_t branch = 0x14000400; /* b cold */
    uint32_t body[2] = {0xd2800540, 0xd65f03c0}; /* mov x0, #42; ret */
    hv_jit_write(&region, code, &branch, sizeof branch);
    hv_jit_write(&region, cold, body, sizeof body);
    hv_jit_finish_block(&region, code, 1, cold, 2);
    long (*fn)(void) = (long (*)(void))code;
    long got = fn();
    body[0] = 0xd2800560; /* mov x0, #43 */
    hv_jit_write(&region, cold, body, sizeof body[0]);
    hv_jit_finish(&region, cold, 1);
    long patched = fn();
    printf("%s: jit region returned %ld, then %ld after patching\n", what, got, patched);
    hv_jit_region_close(&region);
    return got != 42 || patched != 43;
}

int main(void) {
    int bad = one("MAP_JIT");
    setenv("HV_JIT_SPLIT", "1", 1);
    bad |= one("split");
    return bad;
}
