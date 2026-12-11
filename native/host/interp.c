/* Small PowerPC (Gekko) interpreter for the code the recompiled module doesn't cover: the OS exception
 * vectors the game copies into low memory, and single instructions the generated code hands back
 * (mtspr/mfspr of system registers, mtdec, sync, cache ops...). Integer, branch, load/store, system and
 * the floating-point loads/stores the OS context code uses. Anything else stops the host with a message. */
#include "host.h"
#include <math.h>

u32 interp_sprg[4];                 /* SPRG0-3 (saved in save states) */
#define sprg interp_sprg

static inline u32 rotl(u32 v, u32 s) { s &= 31; return s ? (v << s) | (v >> (32 - s)) : v; }
static inline u32 mask(u32 mb, u32 me)
{
    u32 a = 0xFFFFFFFFu >> mb, b = me >= 31 ? 0xFFFFFFFFu : 0xFFFFFFFFu << (31 - me);
    return mb <= me ? (a & b) : (a | b);
}
static inline void set_cr_field(CPUState *c, int f, u32 v) { int sh = 28 - 4 * f; c->cr = (c->cr & ~(0xFu << sh)) | ((v & 0xF) << sh); }
static inline void cr0(CPUState *c, u32 r)
{
    u32 v = (s32)r < 0 ? 8 : (s32)r > 0 ? 4 : 2;
    set_cr_field(c, 0, v | ((c->xer >> 31) & 1));
}
static inline void cmp_s(CPUState *c, int f, s32 a, s32 b) { set_cr_field(c, f, (a < b ? 8 : a > b ? 4 : 2) | ((c->xer >> 31) & 1)); }
static inline void cmp_u(CPUState *c, int f, u32 a, u32 b) { set_cr_field(c, f, (a < b ? 8 : a > b ? 4 : 2) | ((c->xer >> 31) & 1)); }
static inline void set_ca(CPUState *c, int ca) { c->xer = ca ? (c->xer | 0x20000000u) : (c->xer & ~0x20000000u); }
static inline int get_ca(CPUState *c) { return (c->xer >> 29) & 1; }

/* address translation for the interpreter: with MSR[DR]/[IR] off, addresses are physical */
static inline u32 data_ea(CPUState *c, u32 ea) { if (!(c->msr & PPC_MSR_DR) && ea < 0x01800000u) ea |= 0x80000000u; return ea; }
u32 host_fetch(CPUState *c, u32 pc)
{
    u32 a = pc;
    if (!(c->msr & PPC_MSR_IR) && a < 0x01800000u) a |= 0x80000000u;
    return mem_read32(c, a);
}

static u32 rd32(CPUState *c, u32 ea) { return mem_read32(c, data_ea(c, ea)); }
static u16 rd16(CPUState *c, u32 ea) { return mem_read16(c, data_ea(c, ea)); }
static u8 rd8(CPUState *c, u32 ea) { return mem_read8(c, data_ea(c, ea)); }
static void wr32(CPUState *c, u32 ea, u32 v) { mem_write32(c, data_ea(c, ea), v); }
static void wr16(CPUState *c, u32 ea, u16 v) { mem_write16(c, data_ea(c, ea), v); }
static void wr8(CPUState *c, u32 ea, u8 v) { mem_write8(c, data_ea(c, ea), v); }

u32 host_spr_read(CPUState *c, u32 spr)
{
    switch (spr) {
    case 1: return c->xer;
    case 8: return c->lr;
    case 9: return c->ctr;
    case 18: return c->dsisr;
    case 19: return c->dar;
    case 22: return dec_read(c);
    case 26: return c->srr0;
    case 27: return c->srr1;
    case 268: return (u32)c->timebase;
    case 269: return (u32)(c->timebase >> 32);
    case 272: case 273: case 274: case 275: return sprg[spr - 272];
    case 282: return c->ear;
    case 287: return 0x00083214u;               /* PVR: Gekko */
    case 920: return c->hid2;
    case 912: case 913: case 914: case 915: case 916: case 917: case 918: case 919: return c->gqr[spr - 912];
    default: return host_misc_spr_read(spr);
    }
}

void host_spr_write(CPUState *c, u32 spr, u32 v)
{
    switch (spr) {
    case 1: c->xer = v; break;
    case 8: c->lr = v; break;
    case 9: c->ctr = v; break;
    case 18: c->dsisr = v; break;
    case 19: c->dar = v; break;
    case 22: dec_write(c, v); break;
    case 26: c->srr0 = v; break;
    case 27: c->srr1 = v; break;
    case 284: c->timebase = (c->timebase & 0xFFFFFFFF00000000ull) | v; break;
    case 285: c->timebase = (c->timebase & 0xFFFFFFFFull) | ((u64)v << 32); break;
    case 272: case 273: case 274: case 275: sprg[spr - 272] = v; break;
    case 282: c->ear = v; break;
    case 920: c->hid2 = v; break;
    case 912: case 913: case 914: case 915: case 916: case 917: case 918: case 919: c->gqr[spr - 912] = v; break;
    default: host_misc_spr_write(c, spr, v); break;
    }
}

static f64 single_to_f64(u32 b) { float f; memcpy(&f, &b, 4); return (f64)f; }
static u32 f64_to_single(f64 d) { float f = (float)d; u32 b; memcpy(&b, &f, 4); return b; }

/* Execute one instruction at cia. Returns 0 if it isn't implemented. Sets c->pc to the next instruction. */
int interp_one(CPUState *c, u32 raw, u32 cia)
{
    u32 op = raw >> 26, rd = (raw >> 21) & 31, ra = (raw >> 16) & 31, rb = (raw >> 11) & 31;
    u32 simm = (u32)(s32)(s16)(raw & 0xFFFF), uimm = raw & 0xFFFF;
    u32 *r = c->gpr;
    u32 next = cia + 4;
#define RA0 (ra ? r[ra] : 0)
    /* FPU instructions with MSR[FP] off raise FP unavailable: the OS swaps FP registers between threads then */
    if (((op >= 48 && op <= 63 && op != 58 && op != 62) || (op == 4 && ((raw >> 1) & 0x3FF) != 1014)) && !(c->msr & PPC_MSR_FP)) {
        ppc_take_exception(c, PPC_EXC_FP_UNAVAILABLE, PPC_VECTOR_FP_UNAVAILABLE, cia, 0); return 1; }
    switch (op) {
    case 7: r[rd] = (u32)((s32)r[ra] * (s32)simm); break;
    case 8: { u64 s = (u64)(u32)~r[ra] + simm + 1; r[rd] = (u32)s; set_ca(c, (int)(s >> 32)); break; }
    case 10: cmp_u(c, rd >> 2, r[ra], uimm); break;
    case 11: cmp_s(c, rd >> 2, (s32)r[ra], (s32)simm); break;
    case 12: case 13: { u32 a = r[ra]; r[rd] = a + simm; set_ca(c, r[rd] < a); if (op == 13) cr0(c, r[rd]); break; }
    case 14: r[rd] = RA0 + simm; break;
    case 15: r[rd] = RA0 + (uimm << 16); break;
    case 16: case 18: case 19: {
        u32 bo, bi, target = 0; int link = raw & 1, take = 1;
        if (op == 18) { s32 li = (s32)(raw << 6) >> 6; li &= ~3; target = (raw & 2) ? (u32)li : cia + li; if (link) c->lr = next; c->pc = target; return 1; }
        if (op == 19) {
            u32 xo = (raw >> 1) & 1023;
            if (xo == 50) { ppc_rfi(c, cia); return 1; }                 /* rfi */
            if (xo == 150) { c->pc = next; return 1; }                   /* isync */
            if (xo == 0) { set_cr_field(c, rd >> 2, (c->cr >> (28 - 4 * (ra >> 2))) & 0xF); c->pc = next; return 1; } /* mcrf */
            if (xo == 16 || xo == 528) {
                bo = rd; bi = ra;
                if (!(bo & 4)) { c->ctr--; if (((c->ctr != 0) ^ ((bo >> 1) & 1)) == 0) take = 0; }
                if (!(bo & 16) && (((c->cr >> (31 - bi)) & 1) != ((bo >> 3) & 1))) take = 0;
                target = (xo == 16 ? c->lr : c->ctr) & ~3u;
                if (link) c->lr = next;
                c->pc = take ? target : next; return 1;
            }
            /* condition register logic */
            u32 ba = (c->cr >> (31 - ra)) & 1, bb = (c->cr >> (31 - rb)) & 1, v;
            switch (xo) {
            case 257: v = ba & bb; break; case 129: v = ba & !bb; break; case 289: v = !(ba ^ bb); break;
            case 225: v = !(ba & bb); break; case 33: v = !(ba | bb); break; case 449: v = ba | bb; break;
            case 417: v = ba | !bb; break; case 193: v = ba ^ bb; break;
            default: return 0;
            }
            c->cr = (c->cr & ~(1u << (31 - rd))) | (v << (31 - rd)); break;
        }
        bo = rd; bi = ra;
        if (!(bo & 4)) { c->ctr--; if (((c->ctr != 0) ^ ((bo >> 1) & 1)) == 0) take = 0; }
        if (!(bo & 16) && (((c->cr >> (31 - bi)) & 1) != ((bo >> 3) & 1))) take = 0;
        { s32 bd = (s16)(raw & 0xFFFC); target = (raw & 2) ? (u32)bd : cia + bd; }
        if (link) c->lr = next;
        c->pc = take ? target : next; return 1;
    }
    case 17: ppc_system_call_exception(c, cia); return 1;
    case 20: { u32 m = mask((raw >> 6) & 31, (raw >> 1) & 31); r[ra] = (rotl(r[rd], rb) & m) | (r[ra] & ~m); if (raw & 1) cr0(c, r[ra]); break; }
    case 21: r[ra] = rotl(r[rd], rb) & mask((raw >> 6) & 31, (raw >> 1) & 31); if (raw & 1) cr0(c, r[ra]); break;
    case 23: r[ra] = rotl(r[rd], r[rb]) & mask((raw >> 6) & 31, (raw >> 1) & 31); if (raw & 1) cr0(c, r[ra]); break;
    case 24: r[ra] = r[rd] | uimm; break;
    case 25: r[ra] = r[rd] | (uimm << 16); break;
    case 26: r[ra] = r[rd] ^ uimm; break;
    case 27: r[ra] = r[rd] ^ (uimm << 16); break;
    case 28: r[ra] = r[rd] & uimm; cr0(c, r[ra]); break;
    case 29: r[ra] = r[rd] & (uimm << 16); cr0(c, r[ra]); break;
    case 32: r[rd] = rd32(c, RA0 + simm); break;
    case 33: r[rd] = rd32(c, r[ra] + simm); r[ra] += simm; break;
    case 34: r[rd] = rd8(c, RA0 + simm); break;
    case 35: r[rd] = rd8(c, r[ra] + simm); r[ra] += simm; break;
    case 36: wr32(c, RA0 + simm, r[rd]); break;
    case 37: wr32(c, r[ra] + simm, r[rd]); r[ra] += simm; break;
    case 38: wr8(c, RA0 + simm, (u8)r[rd]); break;
    case 39: wr8(c, r[ra] + simm, (u8)r[rd]); r[ra] += simm; break;
    case 40: r[rd] = rd16(c, RA0 + simm); break;
    case 41: r[rd] = rd16(c, r[ra] + simm); r[ra] += simm; break;
    case 42: r[rd] = (u32)(s32)(s16)rd16(c, RA0 + simm); break;
    case 43: r[rd] = (u32)(s32)(s16)rd16(c, r[ra] + simm); r[ra] += simm; break;
    case 44: wr16(c, RA0 + simm, (u16)r[rd]); break;
    case 45: wr16(c, r[ra] + simm, (u16)r[rd]); r[ra] += simm; break;
    case 46: { u32 ea = RA0 + simm; for (u32 i = rd; i < 32; i++, ea += 4) r[i] = rd32(c, ea); break; }
    case 47: { u32 ea = RA0 + simm; for (u32 i = rd; i < 32; i++, ea += 4) wr32(c, ea, r[i]); break; }
    case 48: c->fpr[rd] = c->ps1[rd] = single_to_f64(rd32(c, RA0 + simm)); break;
    case 50: { u32 ea = RA0 + simm; u64 v = ((u64)rd32(c, ea) << 32) | rd32(c, ea + 4); memcpy(&c->fpr[rd], &v, 8); break; }
    case 52: wr32(c, RA0 + simm, f64_to_single(c->fpr[rd])); break;
    case 54: { u32 ea = RA0 + simm; u64 v; memcpy(&v, &c->fpr[rd], 8); wr32(c, ea, (u32)(v >> 32)); wr32(c, ea + 4, (u32)v); break; }
    case 56: { /* psq_l (unquantised only) */
        u32 ea = RA0 + (u32)(s32)((s16)((raw & 0xFFF) << 4) >> 4); int w = (raw >> 15) & 1;
        c->fpr[rd] = single_to_f64(rd32(c, ea)); c->ps1[rd] = w ? 1.0 : single_to_f64(rd32(c, ea + 4)); break; }
    case 60: { u32 ea = RA0 + (u32)(s32)((s16)((raw & 0xFFF) << 4) >> 4); int w = (raw >> 15) & 1;
        wr32(c, ea, f64_to_single(c->fpr[rd])); if (!w) wr32(c, ea + 4, f64_to_single(c->ps1[rd])); break; }
    case 63: { u32 xo = (raw >> 1) & 1023;
        if (xo == 72) { c->fpr[rd] = c->fpr[rb]; break; }                     /* fmr */
        if (xo == 583) { u64 v = c->fpscr; memcpy(&c->fpr[rd], &v, 8); break; } /* mffs */
        if (xo == 711) { u64 v; memcpy(&v, &c->fpr[rb], 8); c->fpscr = (u32)v; ppc_fpscr_updated(c); break; } /* mtfsf (all) */
        return 0; }
    case 31: {
        u32 xo = (raw >> 1) & 1023, rc = raw & 1, a = r[ra], b = r[rb];
        switch (xo) {
        case 0: cmp_s(c, rd >> 2, (s32)a, (s32)b); break;
        case 32: cmp_u(c, rd >> 2, a, b); break;
        case 4: break;                                                         /* tw: never traps here */
        case 8: case 520: r[rd] = b - a; set_ca(c, b >= a); if (rc) cr0(c, r[rd]); break;    /* subfc */
        case 10: case 522: r[rd] = a + b; set_ca(c, r[rd] < a); if (rc) cr0(c, r[rd]); break; /* addc */
        case 11: r[rd] = (u32)(((u64)a * b) >> 32); if (rc) cr0(c, r[rd]); break;
        case 75: r[rd] = (u32)(((s64)(s32)a * (s32)b) >> 32); if (rc) cr0(c, r[rd]); break;
        case 19: r[rd] = c->cr; break;
        case 20: r[rd] = rd32(c, RA0 + b); c->reserve_addr = RA0 + b; c->reserve_valid = 1; break;
        case 150: { u32 ea = RA0 + b; int ok = c->reserve_valid; if (ok) wr32(c, ea, r[rd]); c->reserve_valid = 0;
            set_cr_field(c, 0, (ok ? 2 : 0) | ((c->xer >> 31) & 1)); break; }
        case 23: r[rd] = rd32(c, RA0 + b); break;
        case 55: r[rd] = rd32(c, a + b); r[ra] = a + b; break;
        case 87: r[rd] = rd8(c, RA0 + b); break;
        case 119: r[rd] = rd8(c, a + b); r[ra] = a + b; break;
        case 279: r[rd] = rd16(c, RA0 + b); break;
        case 311: r[rd] = rd16(c, a + b); r[ra] = a + b; break;
        case 343: r[rd] = (u32)(s32)(s16)rd16(c, RA0 + b); break;
        case 151: wr32(c, RA0 + b, r[rd]); break;
        case 183: wr32(c, a + b, r[rd]); r[ra] = a + b; break;
        case 215: wr8(c, RA0 + b, (u8)r[rd]); break;
        case 247: wr8(c, a + b, (u8)r[rd]); r[ra] = a + b; break;
        case 407: wr16(c, RA0 + b, (u16)r[rd]); break;
        case 439: wr16(c, a + b, (u16)r[rd]); r[ra] = a + b; break;
        case 534: r[rd] = __builtin_bswap32(rd32(c, RA0 + b)); break;
        case 662: wr32(c, RA0 + b, __builtin_bswap32(r[rd])); break;
        case 24: r[ra] = (b & 32) ? 0 : r[rd] << (b & 31); if (rc) cr0(c, r[ra]); break;
        case 536: r[ra] = (b & 32) ? 0 : r[rd] >> (b & 31); if (rc) cr0(c, r[ra]); break;
        case 792: { u32 s = b & 63; s32 v = (s32)r[rd]; if (s >= 32) { r[ra] = v < 0 ? 0xFFFFFFFFu : 0; set_ca(c, v < 0); }
            else { r[ra] = (u32)(v >> s); set_ca(c, v < 0 && (r[rd] & ((1u << s) - 1))); } if (rc) cr0(c, r[ra]); break; }
        case 824: { u32 s = rb; s32 v = (s32)r[rd]; r[ra] = (u32)(v >> s); set_ca(c, v < 0 && s && (r[rd] & ((1u << s) - 1))); if (rc) cr0(c, r[ra]); break; }
        case 26: r[ra] = r[rd] ? __builtin_clz(r[rd]) : 32; if (rc) cr0(c, r[ra]); break;
        case 28: r[ra] = r[rd] & b; if (rc) cr0(c, r[ra]); break;
        case 60: r[ra] = r[rd] & ~b; if (rc) cr0(c, r[ra]); break;
        case 124: r[ra] = ~(r[rd] | b); if (rc) cr0(c, r[ra]); break;
        case 284: r[ra] = ~(r[rd] ^ b); if (rc) cr0(c, r[ra]); break;
        case 316: r[ra] = r[rd] ^ b; if (rc) cr0(c, r[ra]); break;
        case 412: r[ra] = r[rd] | ~b; if (rc) cr0(c, r[ra]); break;
        case 444: r[ra] = r[rd] | b; if (rc) cr0(c, r[ra]); break;
        case 476: r[ra] = ~(r[rd] & b); if (rc) cr0(c, r[ra]); break;
        case 922: r[ra] = (u32)(s32)(s16)r[rd]; if (rc) cr0(c, r[ra]); break;
        case 954: r[ra] = (u32)(s32)(s8)r[rd]; if (rc) cr0(c, r[ra]); break;
        case 40: case 552: r[rd] = b - a; if (rc) cr0(c, r[rd]); break;
        case 104: case 616: r[rd] = (u32)-(s32)a; if (rc) cr0(c, r[rd]); break;
        case 136: case 648: { u64 s = (u64)(u32)~a + b + get_ca(c); r[rd] = (u32)s; set_ca(c, s >> 32); if (rc) cr0(c, r[rd]); break; }
        case 138: case 650: { u64 s = (u64)a + b + get_ca(c); r[rd] = (u32)s; set_ca(c, s >> 32); if (rc) cr0(c, r[rd]); break; }
        case 200: case 712: { u64 s = (u64)(u32)~a + get_ca(c); r[rd] = (u32)s; set_ca(c, s >> 32); if (rc) cr0(c, r[rd]); break; }
        case 202: case 714: { u64 s = (u64)a + get_ca(c); r[rd] = (u32)s; set_ca(c, s >> 32); if (rc) cr0(c, r[rd]); break; }
        case 234: case 746: { u64 s = (u64)a + get_ca(c) + 0xFFFFFFFFull; r[rd] = (u32)s; set_ca(c, s >> 32); if (rc) cr0(c, r[rd]); break; }
        case 235: case 747: r[rd] = (u32)((s32)a * (s32)b); if (rc) cr0(c, r[rd]); break;
        case 266: case 778: r[rd] = a + b; if (rc) cr0(c, r[rd]); break;
        case 459: case 971: r[rd] = b ? a / b : 0; if (rc) cr0(c, r[rd]); break;
        case 491: case 1003: r[rd] = (b && !(a == 0x80000000u && b == 0xFFFFFFFFu)) ? (u32)((s32)a / (s32)b) : 0; if (rc) cr0(c, r[rd]); break;
        case 83: r[rd] = c->msr; break;
        case 146: c->msr = r[rd]; break;
        case 144: { u32 crm = (raw >> 12) & 0xFF, m = 0; for (int i = 0; i < 8; i++) if (crm & (0x80 >> i)) m |= 0xF0000000u >> (4 * i);
            c->cr = (c->cr & ~m) | (r[rd] & m); break; }
        case 339: case 371: r[rd] = host_spr_read(c, ((raw >> 16) & 31) | (((raw >> 11) & 31) << 5)); break;
        case 467: host_spr_write(c, ((raw >> 16) & 31) | (((raw >> 11) & 31) << 5), r[rd]); break;
        case 210: case 242: case 595: case 659: if (xo == 595 || xo == 659) r[rd] = c->sr[xo == 595 ? ra & 15 : r[rb] >> 28];
            else c->sr[xo == 210 ? ra & 15 : r[rb] >> 28] = r[rd]; break;
        case 1014: { u32 ea = (RA0 + b) & ~31u; for (int i = 0; i < 32; i += 4) wr32(c, ea + i, 0); break; }      /* dcbz */
        case 54: case 86: case 246: case 278: case 470: case 982: case 598: case 854: case 306: case 566: /* cache, sync, tlb */
            if (xo == 982 || xo == 86 || xo == 470 || xo == 54) host_cache_op(c, xo, RA0 + b);
            break;
        default: return 0;
        }
        break;
    }
    case 4: {   /* paired singles subset: dcbz_l */
        u32 xo = (raw >> 1) & 1023;
        if (xo == 1014) { ppc_dcbz_l(c, RA0 + r[rb], cia); break; }
        if (((raw >> 1) & 31) == 0 || xo == 72) { c->fpr[rd] = c->fpr[rb]; c->ps1[rd] = c->ps1[rb]; break; } /* ps_mr */
        return 0;
    }
    default: return 0;
    }
#undef RA0
    c->pc = next;
    return 1;
}

/* the generated code hands back one instruction it doesn't translate */
void host_instruction_fallback(CPUState *c, u32 raw, u32 cia)
{
    if (!interp_one(c, raw, cia)) host_fatal(c, "unhandled instruction %08X at %08X (fallback)", raw, cia);
}

/* run uncovered code: up to n instructions or until the pc lands on recompiled code */
int interp_run(CPUState *c, int n, const StaticRecompModuleDesc *m)
{
    int i = 0;
    for (; i < n; i++) {
        u32 pc = c->pc;
        if (i && (c->msr & PPC_MSR_IR) && host_covered(pc)) break;
        u32 raw = host_fetch(c, pc);
        if (!interp_one(c, raw, pc)) host_fatal(c, "unhandled instruction %08X at %08X", raw, pc);
        if (c->exception) break;
    }
    (void)m;
    return i + 1;
}
