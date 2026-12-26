#include "direct_jit.h"
#include <windows.h>
#include <limits.h>
#include <string.h>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13 };
enum { CACHE = 5, MAX_INSNS = 128, CAPACITY = 32768 };
static const unsigned host_regs[CACHE] = { R8, R9, R10, RBX, R13 };
typedef struct {
    uint8_t bytes[CAPACITY];
    size_t used;
    struct { int guest, dirty; } slots[CACHE];
    unsigned victim;
    int overflow;
} Emitter;

static void emit8(Emitter *e, unsigned b) {
    if (e->used < CAPACITY) e->bytes[e->used++] = (uint8_t)b;
    else e->overflow = 1;
}
static void imm32(Emitter *e, uint32_t v) { for (unsigned i=0;i<4;i++) emit8(e,v>>(i*8)); }
static void imm64(Emitter *e, uint64_t v) { for (unsigned i=0;i<8;i++) emit8(e,(unsigned)(v>>(i*8))); }
static void rex(Emitter *e, int wide, unsigned reg, unsigned base) {
    unsigned r = 0x40 | (wide ? 8 : 0) | (reg >= 8 ? 4 : 0) | (base >= 8 ? 1 : 0);
    if (r != 0x40) emit8(e,r);
}
static void rr(Emitter *e, unsigned opcode, unsigned dst, unsigned src, int wide) {
    rex(e,wide,src,dst); emit8(e,opcode); emit8(e,0xc0 | (src&7)<<3 | (dst&7));
}
static void constant(Emitter *e, unsigned dst, uint64_t value, int wide) {
    rex(e,wide,0,dst); emit8(e,0xb8+(dst&7));
    if (wide) imm64(e,value); else imm32(e,(uint32_t)value);
}
static void state(Emitter *e, unsigned reg, size_t offset, int write) {
    rex(e,1,reg,R12); emit8(e,write ? 0x89 : 0x8b);
    emit8(e,0x84 | (reg&7)<<3); emit8(e,0x24); imm32(e,(uint32_t)offset);
}
static void shift(Emitter *e, unsigned reg, unsigned kind, unsigned amount, int wide) {
    if (!amount) return;
    rex(e,wide,0,reg); emit8(e,0xc1); emit8(e,0xc0 | kind<<3 | (reg&7)); emit8(e,amount);
}
static void immediate(Emitter *e, unsigned reg, unsigned kind, uint32_t value, int wide) {
    rex(e,wide,0,reg); emit8(e,0x81); emit8(e,0xc0 | kind<<3 | (reg&7)); imm32(e,value);
}
static size_t reg_offset(unsigned reg) { return reg < 31 ? offsetof(HvCpu,x)+reg*8 : offsetof(HvCpu,sp); }
static unsigned slot(Emitter *e, unsigned guest, int write) {
    for (unsigned i=0;i<CACHE;i++) if (e->slots[i].guest == (int)guest) {
        if (write) e->slots[i].dirty=1;
        return host_regs[i];
    }
    unsigned i=e->victim++ % CACHE;
    if (e->slots[i].guest >= 0 && e->slots[i].dirty)
        state(e,host_regs[i],reg_offset((unsigned)e->slots[i].guest),1);
    e->slots[i].guest=(int)guest; e->slots[i].dirty=write;
    if (!write) state(e,host_regs[i],reg_offset(guest),0);
    return host_regs[i];
}
static void read_reg(Emitter *e, unsigned dst, unsigned guest, int sp, int wide) {
    if (guest == 31 && !sp) constant(e,dst,0,wide);
    else rr(e,0x89,dst,slot(e,guest,0),wide);
}
static void write_reg(Emitter *e, unsigned guest, int sp, unsigned src, int wide) {
    if (guest == 31 && !sp) return;
    rr(e,0x89,slot(e,guest,1),src,wide);
}
static void flush(Emitter *e) {
    /* Both sides of a conditional exit must save the same live registers. */
    for (unsigned i=0;i<CACHE;i++) if (e->slots[i].guest >= 0 && e->slots[i].dirty)
        state(e,host_regs[i],reg_offset((unsigned)e->slots[i].guest),1);
}
static void nzcv(Emitter *e, int subtract) {
    emit8(e,0x9c); emit8(e,0x41); emit8(e,0x5b); /* pushfq; pop r11 */
    rr(e,0x89,RAX,R11,0); immediate(e,RAX,4,0xc0,0); shift(e,RAX,4,24,0);
    rr(e,0x89,RDX,R11,0); immediate(e,RDX,4,1,0);
    if (subtract) immediate(e,RDX,6,1,0); /* ARM subtraction C = !x86 CF */
    shift(e,RDX,4,29,0); rr(e,0x09,RAX,RDX,0);
    rr(e,0x89,RDX,R11,0); immediate(e,RDX,4,0x800,0);
    shift(e,RDX,4,17,0); rr(e,0x09,RAX,RDX,0);
    state(e,RAX,offsetof(HvCpu,nzcv),1);
}
static void exit_dynamic(Emitter *e, unsigned pc_reg, enum HvX64Exit reason) {
    state(e,pc_reg,offsetof(HvCpu,pc),1); flush(e);
    constant(e,RAX,reason,0);
    emit8(e,0x41); emit8(e,0x5d); emit8(e,0x41); emit8(e,0x5c); emit8(e,0x5b); emit8(e,0xc3);
}
static void exit_at(Emitter *e, uint64_t pc, enum HvX64Exit reason) {
    constant(e,RAX,pc,1); exit_dynamic(e,RAX,reason);
}
static int64_t signed_bits(uint64_t value, unsigned bits) {
    uint64_t sign=UINT64_C(1)<<(bits-1);
    return (int64_t)((value^sign)-sign);
}
static void conditional_exit(Emitter *e, unsigned cc, uint64_t yes, uint64_t no) {
    emit8(e,0x0f); emit8(e,0x80|cc); size_t patch=e->used; imm32(e,0);
    exit_at(e,no,HV_X64_BRANCH);
    uint32_t delta=(uint32_t)(e->used-patch-4);
    if (patch+4 <= CAPACITY) memcpy(e->bytes+patch,&delta,4);
    exit_at(e,yes,HV_X64_BRANCH);
}
/* Evaluate ARM conditions from architectural NZCV, independent of host flags. */
static unsigned condition(Emitter *e, unsigned cond) {
    state(e,RAX,offsetof(HvCpu,nzcv),0);
    if (cond < 8) {
        static const unsigned masks[]={30,29,31,28};
        immediate(e,RAX,4,1u<<masks[cond/2],0);
        return cond&1 ? 4 : 5; /* x86 Z/NZ */
    }
    if (cond < 10) {
        shift(e,RAX,5,29,0); immediate(e,RAX,4,3,0); immediate(e,RAX,7,1,0);
        return cond&1 ? 5 : 4;
    }
    rr(e,0x89,RDX,RAX,0); shift(e,RDX,5,3,0); rr(e,0x31,RDX,RAX,0);
    immediate(e,RDX,4,1u<<28,0);
    if (cond < 12) return cond&1 ? 5 : 4;
    shift(e,RDX,4,2,0); rr(e,0x09,RAX,RDX,0); immediate(e,RAX,4,1u<<30,0);
    return cond&1 ? 5 : 4;
}

/* Decode one A64 instruction and immediately emit x64 bytes. */
static int instruction(Emitter *e, uint32_t w, uint64_t pc) {
    unsigned rd=w&31, rn=(w>>5)&31, rm=(w>>16)&31, wide=w>>31;
    if (w == 0xd503201f) return 1;
    if ((w&0x1f800000u) == 0x12800000u) { /* MOVN/Z/K */
        unsigned op=(w>>29)&3, sh=((w>>21)&3)*16;
        if (op == 1 || (!wide && sh >= 32)) return 0;
        uint64_t value=(uint64_t)((w>>5)&65535)<<sh;
        if (op == 3) {
            read_reg(e,RAX,rd,0,wide);
            constant(e,RDX,~(UINT64_C(65535)<<sh),wide); rr(e,0x21,RAX,RDX,wide);
            constant(e,RDX,value,wide); rr(e,0x09,RAX,RDX,wide);
        } else constant(e,RAX,op == 0 ? ~value : value,wide);
        write_reg(e,rd,0,RAX,wide); return 1;
    }
    if ((w&0x1f000000u) == 0x11000000u) { /* ADD/SUB immediate */
        if (w&(1u<<23)) return 0;
        unsigned sub=(w>>30)&1, flags=(w>>29)&1;
        if (rd == rn && (rd != 31 || !flags)) {
            unsigned host=slot(e,rn,0);
            immediate(e,host,sub ? 5 : 0,((w>>10)&4095)<<(((w>>22)&1)*12),wide);
            (void)slot(e,rd,1);
        } else {
            read_reg(e,RAX,rn,1,wide);
            immediate(e,RAX,sub ? 5 : 0,((w>>10)&4095)<<(((w>>22)&1)*12),wide);
            write_reg(e,rd,!flags,RAX,wide);
        }
        if (flags) nzcv(e,sub);
        return 1;
    }
    if ((w&0x1f200000u) == 0x0b000000u) { /* ADD/SUB shifted register */
        unsigned sh=(w>>22)&3, amount=(w>>10)&63, sub=(w>>30)&1, flags=(w>>29)&1;
        if (sh == 3 || (!wide && amount >= 32)) return 0;
        read_reg(e,RAX,rn,0,wide); read_reg(e,RDX,rm,0,wide);
        shift(e,RDX,sh == 0 ? 4 : sh == 1 ? 5 : 7,amount,wide);
        rr(e,sub ? 0x29 : 0x01,RAX,RDX,wide);
        write_reg(e,rd,0,RAX,wide); if (flags) nzcv(e,sub);
        return 1;
    }
    if ((w&0x1f000000u) == 0x0a000000u) { /* AND/ORR/EOR/ANDS shifted */
        unsigned op=(w>>29)&3, sh=(w>>22)&3, amount=(w>>10)&63;
        if (!wide && amount >= 32) return 0;
        read_reg(e,RAX,rn,0,wide); read_reg(e,RDX,rm,0,wide);
        shift(e,RDX,sh == 0 ? 4 : sh == 1 ? 5 : sh == 2 ? 7 : 1,amount,wide);
        if ((w>>21)&1) { rex(e,wide,0,RDX); emit8(e,0xf7); emit8(e,0xd0|RDX); }
        rr(e,op == 1 ? 0x09 : op == 2 ? 0x31 : 0x21,RAX,RDX,wide);
        write_reg(e,rd,0,RAX,wide); if (op == 3) nzcv(e,0);
        return 1;
    }
    if ((w&0x1f000000u) == 0x10000000u) { /* ADR/ADRP */
        int64_t delta=signed_bits(((uint64_t)(w>>5)&0x7ffff)<<2 | ((w>>29)&3),21);
        uint64_t target=wide ? (pc&~UINT64_C(4095))+(uint64_t)(delta*4096) : pc+(uint64_t)delta;
        constant(e,RAX,target,1); write_reg(e,rd,0,RAX,1); return 1;
    }
    if ((w&0x7c000000u) == 0x14000000u) { /* B/BL */
        if (wide) { constant(e,RAX,pc+4,1); write_reg(e,30,0,RAX,1); }
        exit_at(e,pc+(uint64_t)(signed_bits(w&0x3ffffff,26)*4),HV_X64_BRANCH); return 2;
    }
    if ((w&0xff000010u) == 0x54000000u) { /* B.cond; BC.cond is not exposed */
        unsigned cond=w&15;
        uint64_t target=pc+(uint64_t)(signed_bits((w>>5)&0x7ffff,19)*4);
        if (cond >= 14) exit_at(e,target,HV_X64_BRANCH);
        else conditional_exit(e,condition(e,cond),target,pc+4);
        return 2;
    }
    if ((w&0x7e000000u) == 0x34000000u) { /* CBZ/CBNZ */
        read_reg(e,RAX,rd,0,wide); rr(e,0x85,RAX,RAX,wide);
        conditional_exit(e,(w>>24)&1 ? 5 : 4,
            pc+(uint64_t)(signed_bits((w>>5)&0x7ffff,19)*4),pc+4); return 2;
    }
    if ((w&0x7e000000u) == 0x36000000u) { /* TBZ/TBNZ */
        unsigned bit=wide*32+((w>>19)&31);
        read_reg(e,RAX,rd,0,1); rex(e,1,0,RAX); emit8(e,0x0f); emit8(e,0xba); emit8(e,0xe0); emit8(e,bit);
        conditional_exit(e,(w>>24)&1 ? 2 : 3,
            pc+(uint64_t)(signed_bits((w>>5)&0x3fff,14)*4),pc+4); return 2;
    }
    uint32_t branch=w&0xfffffc1fu;
    if (branch == 0xd61f0000u || branch == 0xd63f0000u || branch == 0xd65f0000u) {
        if (rn == 31) return 0;
        read_reg(e,RDX,rn,0,1);
        if (branch == 0xd63f0000u) { constant(e,RAX,pc+4,1); write_reg(e,30,0,RAX,1); }
        exit_dynamic(e,RDX,HV_X64_BRANCH); return 2;
    }
    return 0;
}

int hv_x64_compile(HvX64Block *block, uint64_t pc, const uint32_t *code, size_t count) {
    if (!block || !code || !count || (pc&3) || count > MAX_INSNS) return -1;
    Emitter e={0};
    for (unsigned i=0;i<CACHE;i++) e.slots[i].guest=-1;
    /* Windows x64 ABI: preserve RBX/R12/R13; all other used registers are volatile. */
    emit8(&e,0x53); emit8(&e,0x41); emit8(&e,0x54); emit8(&e,0x41); emit8(&e,0x55);
    rr(&e,0x89,R12,RCX,1);
    HvX64Block result={0};
    int ended=0;
    for (size_t i=0;i<count;i++) {
        int translated=instruction(&e,code[i],pc+i*4);
        if (!translated) {
            result.unsupported_insn=code[i];
            exit_at(&e,pc+i*4,HV_X64_UNSUPPORTED); ended=1; break;
        }
        result.guest_insns++;
        if (translated == 2) { ended=1; break; }
    }
    if (!ended) exit_at(&e,pc+count*4,HV_X64_NEXT);
    if (e.overflow) return -1;
    void *memory=VirtualAlloc(NULL,e.used,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    if (!memory) return -1;
    memcpy(memory,e.bytes,e.used);
    DWORD prior;
    if (!VirtualProtect(memory,e.used,PAGE_EXECUTE_READ,&prior) ||
        !FlushInstructionCache(GetCurrentProcess(),memory,e.used)) {
        VirtualFree(memory,0,MEM_RELEASE); return -1;
    }
    result.allocation=memory; result.host_bytes=e.used;
    _Static_assert(sizeof(result.entry)==sizeof(memory),"x64 code pointer size");
    memcpy(&result.entry,&memory,sizeof(memory));
    *block=result;
    return 0;
}
void hv_x64_release(HvX64Block *block) {
    if (!block) return;
    if (block->allocation) VirtualFree(block->allocation,0,MEM_RELEASE);
    memset(block,0,sizeof(*block));
}
