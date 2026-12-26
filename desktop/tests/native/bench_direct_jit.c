#include "direct_jit.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static HvCpu cpu;
static uint32_t words[4096];
static size_t word_count;
static uint64_t base;
static size_t fetch(void *opaque, uint64_t pc, uint32_t *out, size_t capacity) {
    (void)opaque;
    if (pc < base || (pc-base)&3 || (pc-base)/4 >= word_count) return 0;
    size_t offset=(size_t)((pc-base)/4), count=word_count-offset;
    if (count > capacity) count=capacity;
    memcpy(out,words+offset,count*4);
    return count;
}
static double now(void) {
    LARGE_INTEGER value, frequency;
    QueryPerformanceCounter(&value); QueryPerformanceFrequency(&frequency);
    return (double)value.QuadPart/frequency.QuadPart;
}
static uint64_t execute(HvX64Engine *engine, uint64_t pc, uint64_t loops, unsigned kind) {
    memset(&cpu,0,sizeof cpu);
    cpu.pc=pc; cpu.x[1]=loops; cpu.x[30]=base+sizeof words;
    uint64_t blocks=loops*(kind == 4 ? 8 : 1)+1;
    assert(hv_x64_engine_run(engine,&cpu,0,fetch,NULL,blocks) == HV_X64_RUN_BUDGET);
    assert(cpu.pc == cpu.x[30] && cpu.x[1] == 0);
    return cpu.x[0];
}
int main(int argc, char **argv) {
    if (argc != 11) {
        fprintf(stderr,"usage: bench binary base offsets(5) iterations kind repeats\n");
        return 2;
    }
    FILE *file=fopen(argv[1],"rb"); assert(file);
    word_count=fread(words,4,sizeof words/4,file); assert(word_count && feof(file));
    fclose(file);
    base=strtoull(argv[2],NULL,0);
    unsigned kind=(unsigned)strtoul(argv[9],NULL,0), repeats=(unsigned)strtoul(argv[10],NULL,0);
    assert(kind < 5 && repeats >= 1 && repeats <= 20);
    uint64_t pc=base+strtoull(argv[3+kind],NULL,0), iterations=strtoull(argv[8],NULL,0);
    assert(iterations && iterations <= 1000000000);
    HvX64Engine *engine=hv_x64_engine_create(1024); assert(engine);
    double start=now();
    uint64_t cold_value=execute(engine,pc,1,kind);
    double cold=(now()-start)*1000;
    printf("COLD %u %.9f %016llx\n",kind,cold,(unsigned long long)cold_value);
    execute(engine,pc,10000,kind);
    for (unsigned r=0; r<repeats; r++) {
        start=now();
        uint64_t value=execute(engine,pc,iterations,kind);
        double milliseconds=(now()-start)*1000;
        printf("WARM %u %u %.9f %016llx\n",kind,r,milliseconds,(unsigned long long)value);
    }
    HvX64Stats stats=hv_x64_engine_stats(engine);
    printf("STATS %llu %llu %llu %llu\n",(unsigned long long)stats.blocks,
        (unsigned long long)stats.translations,(unsigned long long)stats.edge_hits,
        (unsigned long long)stats.host_bytes);
    hv_x64_engine_destroy(engine);
    return 0;
}
