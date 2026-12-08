#include "jit_profile.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static HvJitProfile profile;

int main(void) {
    uint32_t code[] = {0x910004c6, 0x910004c6};
    uint64_t va = 0x10000, key;
    do { va += 4; key = hv_jit_profile_key(va, va, 1); } while (key & 63);
    hv_jit_profile_note(&profile, key | 1, va, va, 1, 0, code, 2, 100);
    assert(!profile.sampled);
    hv_jit_profile_note(&profile, key, va, va, 1, 0, code, 2, 100);
    hv_jit_profile_note(&profile, key, va, va, 1, 0, code, 2, 200);
    assert(profile.sampled == 2 && profile.repeats == 1 && !profile.after_flush && profile.repeat_ticks == 200);
    hv_jit_profile_note(&profile, key, va, va, 1, 1, code, 2, 300);
    assert(profile.after_flush == 1 && profile.after_flush_ticks == 300);
    code[0]++;
    hv_jit_profile_note(&profile, key, va, va, 1, 2, code, 2, 400);
    assert(profile.changed == 1 && profile.repeats == 2 && profile.compile_ticks == 1000);
    hv_jit_profile_note(&profile, key, va + 4096, va, 1, 2, code, 2, 1);
    assert(profile.collisions == 1 && profile.repeats == 2);
    hv_jit_profile_note(&profile, key, va + 4096, va, 3, 2, code, 2, 1);
    assert(profile.collisions == 2 && profile.repeats == 2);
    memset(&profile, 0, sizeof profile);
    hv_jit_profile_note(&profile, key, va, va, 1, 0, code, 2, 1);
    assert(profile.sampled == 1 && !profile.repeats && !profile.after_flush);
    puts("PASS: deterministic sampling, unchanged code, reset reuse, content changes, collisions and session isolation");
    return 0;
}
