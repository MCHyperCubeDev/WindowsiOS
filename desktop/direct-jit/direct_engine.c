#include "direct_jit.h"
#include <stdlib.h>

typedef struct {
    HvX64Block block;
    uint64_t pc, context, serial;
    size_t edges[2];
    unsigned replace;
    int valid;
} Entry;
struct HvX64Engine {
    Entry *entries;
    size_t count;
    uint64_t serial;
    HvX64Stats stats;
};
HvX64Engine *hv_x64_engine_create(size_t slots) {
    if (slots < 16 || slots > 4096 || (slots&(slots-1))) return NULL;
    HvX64Engine *engine=calloc(1,sizeof(*engine));
    if (!engine) return NULL;
    engine->entries=calloc(slots,sizeof(*engine->entries));
    if (!engine->entries) { free(engine); return NULL; }
    engine->count=slots; return engine;
}
void hv_x64_engine_invalidate(HvX64Engine *engine) {
    if (!engine) return;
    for (size_t i=0;i<engine->count;i++) {
        hv_x64_release(&engine->entries[i].block);
        engine->entries[i].valid=0;
    }
    engine->stats.host_bytes=0;
}
void hv_x64_engine_destroy(HvX64Engine *engine) {
    if (!engine) return;
    hv_x64_engine_invalidate(engine);
    free(engine->entries); free(engine);
}
HvX64Stats hv_x64_engine_stats(const HvX64Engine *engine) {
    return engine ? engine->stats : (HvX64Stats){0};
}
static int matches(const Entry *entry, uint64_t pc, uint64_t context) {
    return entry->valid && entry->pc == pc && entry->context == context;
}
static Entry *lookup(HvX64Engine *engine, uint64_t pc, uint64_t context,
    HvX64Fetch fetch, void *opaque)
{
    size_t slot=((pc>>2)^(pc>>12)^context)&(engine->count-1);
    Entry *entry=&engine->entries[slot];
    if (matches(entry,pc,context)) { engine->stats.cache_hits++; return entry; }
    uint32_t words[128];
    size_t count=fetch(opaque,pc,words,128);
    if (!count || count > 128) return NULL;
    HvX64Block block={0};
    if (hv_x64_compile(&block,pc,words,count)) return NULL;
    engine->stats.host_bytes-=entry->block.host_bytes;
    hv_x64_release(&entry->block);
    *entry=(Entry){.block=block,.pc=pc,.context=context,.valid=1,.serial=++engine->serial};
    entry->edges[0]=entry->edges[1]=engine->count;
    engine->stats.host_bytes+=block.host_bytes;
    engine->stats.translations++;
    return entry;
}
enum HvX64RunExit hv_x64_engine_run(HvX64Engine *engine, HvCpu *cpu, uint64_t context,
    HvX64Fetch fetch, void *opaque, uint64_t block_budget)
{
    if (!engine || !cpu || !fetch) return HV_X64_RUN_FETCH;
    Entry *entry=NULL;
    for (uint64_t i=0;i<block_budget;i++) {
        if (__atomic_load_n(&cpu->exit_req,__ATOMIC_ACQUIRE)) return HV_X64_RUN_REQUEST;
        if (!entry) entry=lookup(engine,cpu->pc,context,fetch,opaque);
        if (!entry) return HV_X64_RUN_FETCH;
        uint32_t reason=entry->block.entry(cpu);
        engine->stats.blocks++;
        if (reason == HV_X64_UNSUPPORTED) return HV_X64_RUN_UNSUPPORTED;
        if (i+1 == block_budget) break;
        Entry *next=NULL;
        for (unsigned edge=0;edge<2;edge++) if (entry->edges[edge] < engine->count) {
            Entry *candidate=&engine->entries[entry->edges[edge]];
            if (matches(candidate,cpu->pc,context)) {
                next=candidate; engine->stats.edge_hits++; break;
            }
        }
        if (!next) {
            uint64_t serial=entry->serial;
            next=lookup(engine,cpu->pc,context,fetch,opaque);
            if (!next) return HV_X64_RUN_FETCH;
            if (entry->serial == serial)
                entry->edges[(entry->replace++)&1]=(size_t)(next-engine->entries);
        }
        entry=next;
    }
    return HV_X64_RUN_BUDGET;
}
