"""Remove PowerPC bookkeeping from the generated C that a native build does not need (used by apply_inject.py).

1. Floating point availability. DolRecomp puts `if (!ppc_fp_available_inline(ctx, pc)) return;` in front of every
   FPU instruction (62,000 of them), so the GameCube OS can switch FP registers between threads lazily. MSR[FP] can
   only change inside a chunk function through mtmsr, rfi, sc, an interpreted instruction or a call into other
   code, so each function now checks once and remembers the answer in a local (fp_ok) until one of those happens.
2. Float conversions. The single-precision load/store conversions are bit exact but were out-of-line calls; they
   become inline, with the common case (normal numbers and zero) a plain float->double conversion.
3. Loads and stores: main RAM first, against a RAM pointer and size kept in locals (no MEM2 check: a GameCube has
   none; no write journal or lwarx reservation: the native host installs no journal and the game never uses
   lwarx/stwcx), then for stores the GX write-gather pipe straight to the host's FIFO (the game streams vertices
   through it), then the generic MMIO path.
4. fctiwz (float to int, toward zero) takes an inline fast path for in-range values; NaN, out of range and the
   first inexact result (which sets FPSCR flags) still go to the full version."""
import re

VERSION = "mohf-opt-13"

def chunk(s):
    if VERSION in s: return s
    s = "// " + VERSION + "\n" + s
    s = re.sub(r'^((?:static void loop|void func)_[0-9A-F]{8}\(CPUState\* ctx\) \{)$', r'\1\n    int fp_ok = 0; u8* const mram_ = ctx->ram; const u32 mrsz_ = ctx->ram_size;', s, flags=re.M)
    s = re.sub(r'if \(!ppc_fp_available_inline\(ctx, (0x[0-9A-F]+u)\)\) return;',
               r'if (!fp_ok) { if (!ppc_fp_available_inline(ctx, \1)) return; fp_ok = 1; }', s)
    # anything that may change MSR[FP] forgets the answer
    s = re.sub(r'(\bfunc_[0-9A-F]{8}\(ctx\));', r'\1, fp_ok = 0;', s)
    s = re.sub(r'((?:ppc_fallback_instruction|ppc_rfi|ppc_system_call_exception)\([^;]*\));', r'\1, fp_ok = 0;', s)
    # mtmsr: an interrupt that is pending when the game turns interrupts back on is taken at once, as on the real
    # CPU (the host otherwise only looks between slices, and a loop that keeps a critical section open most of the
    # time - the card wait loop polling OSGetResetButtonState - never got its interrupt)
    s = re.sub(r'// ([0-9A-F]{8}): mtmsr[^\n]*\n(\s*)(ctx->msr = [^;]*);',
               lambda m: '// %s: mtmsr\n%s%s, fp_ok = 0;\n%sif ((ctx->msr & 0x8000u) && mohf_irq_pending()) { ctx->pc = 0x%08Xu; return; }'
               % (m.group(1), m.group(2), m.group(3), m.group(2), int(m.group(1), 16) + 4), s)
    s = re.sub(r'(ctx->msr = (?:(?!fp_ok)[^;])*);', r'\1, fp_ok = 0;', s)
    # every instruction can be entered: an exception returns to the instruction that raised it (FP unavailable
    # comes back to the FPU instruction itself), and an interrupt taken after mtmsr resumes at the next one.
    # Addresses missing from the entry switch otherwise fell to the host's small interpreter one at a time.
    i = s.find('\nvoid func_')
    if i >= 0:
        sw = s.find('    switch (ctx->pc) {', i); d = s.find('    default:', sw)
        if sw >= 0 and d >= 0:
            have = set(re.findall(r'case 0x([0-9A-F]{8})u: goto label_', s[sw:d]))
            labels = re.findall(r'^label_([0-9A-F]{8}):', s[i:], flags=re.M)
            add = ''.join('    case 0x%su: goto label_%s;\n' % (l, l) for l in dict.fromkeys(labels) if l not in have)
            s = s[:d] + add + s[d:]
    s = s.replace('ppc_fctiw(ctx, ', 'mohf_fctiw(ctx, ')
    # paired-single loads/stores (psq_l/psq_st) and float compares: their fast paths through the same RAM pointer
    s = s.replace('ppc_psq_load_inline(ctx, ', 'mohf_psql(ctx, mram_, mrsz_, ')
    s = s.replace('ppc_psq_store_inline(ctx, ', 'mohf_psqs(ctx, mram_, mrsz_, ')
    s = s.replace('ppc_fcmp(ctx, ', 'mohf_fcmp(ctx, ')
    for w in ('8', '16', '32', '64'):
        s = s.replace('mem_write%s(ctx, ' % w, 'mohf_w%s(ctx, mram_, mrsz_, ' % w)
        s = s.replace('mem_read%s(ctx, ' % w, 'mohf_r%s(ctx, mram_, mrsz_, ' % w)
    return s

HELPERS = r'''
/* ---- native build: inline fast paths (optimize_chunks.py) ---- */
static inline __attribute__((always_inline)) void mohf_wr8(u8* p, u8 v) { *p = v; }
static inline __attribute__((always_inline)) f64 dolrecomp_f32_from_bits(u32 bits) {
    if (__builtin_expect(((bits >> 23) & 0xFFu) - 1u < 254u || (bits << 1) == 0, 1)) { float f; memcpy(&f, &bits, 4); return (f64)f; }
    return dolrecomp_f32_from_bits_slow(bits);
}
void mohf_wgp_write(u64 v, int size);
extern u8 mohf_wgp_buf[64]; extern int mohf_wgp_n;
/* a store to the write-gather pipe (vertex data, a few hundred thousand a second): appended in place while it doesn't
   complete 32 bytes; the host flushes full blocks to the graphics FIFO */
#define MOHF_WGP(N, T, BE) \
static inline __attribute__((always_inline)) void mohf_wgp##N(T v) { \
    int n = mohf_wgp_n; \
    if (__builtin_expect(n + (N / 8) < 32, 1)) { BE(mohf_wgp_buf + n, v); mohf_wgp_n = n + (N / 8); return; } \
    mohf_wgp_write(v, N / 8); }
int mohf_irq_pending(void);
/* everything but RAM in one out-of-line function per size, so each of the game's ~100,000 store sites stays small */
#define MOHF_WSLOW(N, T) \
static __attribute__((noinline)) void mohf_w##N##_slow(CPUState* c, u32 ea, T v) { \
    if ((ea >> 12) == 0xCC008u) { mohf_wgp##N(v); return; } \
    mem_write##N(c, ea, v); }
#define MOHF_W(N, T, BE) \
static inline __attribute__((always_inline)) void mohf_w##N(CPUState* c, u8* ram, u32 rsz, u32 ea, T v) { \
    u32 o = (ea & ~0x40000000u) - 0x80000000u; \
    if (__builtin_expect(o <= rsz - (N / 8), 1)) { BE(ram + o, v); return; } \
    mohf_w##N##_slow(c, ea, v); }
#define MOHF_R(N, T, BE) \
static inline __attribute__((always_inline)) T mohf_r##N(CPUState* c, u8* ram, u32 rsz, u32 ea) { \
    u32 o = (ea & ~0x40000000u) - 0x80000000u; \
    if (__builtin_expect(o <= rsz - (N / 8), 1)) return BE(ram + o); \
    return mem_read##N(c, ea); }
static inline __attribute__((always_inline)) u8 mohf_rd8(const u8* p) { return *p; }
MOHF_WGP(8, u8, mohf_wr8) MOHF_WGP(16, u16, write_be16) MOHF_WGP(32, u32, write_be32) MOHF_WGP(64, u64, write_be64)
MOHF_WSLOW(8, u8) MOHF_WSLOW(16, u16) MOHF_WSLOW(32, u32) MOHF_WSLOW(64, u64)
MOHF_W(8, u8, mohf_wr8) MOHF_W(16, u16, write_be16) MOHF_W(32, u32, write_be32) MOHF_W(64, u64, write_be64)
MOHF_R(8, u8, mohf_rd8) MOHF_R(16, u16, read_be16) MOHF_R(32, u32, read_be32) MOHF_R(64, u64, read_be64)
/* psq_l / psq_st, unquantised (GQR type 0: plain singles, most of the game's vector maths): two RAM accesses through
   the fast path above instead of the generic memory functions; quantised types and the rest go to the full version */
static inline __attribute__((always_inline)) bool mohf_psql(CPUState* c, u8* ram, u32 rsz, u8 frD, u32 ea, bool w, u8 gi, bool indexed, u32 cia) {
    const u32 gqr = c->gqr[gi & 7u];
    if (__builtin_expect(((gqr >> 16) & 7u) == 0u && (indexed || (c->hid2 & PPC_HID2_LSQE) != 0u), 1)) {
        c->fpr[frD] = dolrecomp_f32_from_bits(mohf_r32(c, ram, rsz, ea));
        c->ps1[frD] = w ? 1.0 : dolrecomp_f32_from_bits(mohf_r32(c, ram, rsz, ea + 4u));
        return true;
    }
    return ppc_psq_load(c, frD, ea, w, gi, indexed, cia);
}
static inline __attribute__((always_inline)) bool mohf_psqs(CPUState* c, u8* ram, u32 rsz, u8 frS, u32 ea, bool w, u8 gi, bool indexed, u32 cia) {
    const u32 gqr = c->gqr[gi & 7u];
    if (__builtin_expect((gqr & 7u) == 0u && (indexed || (c->hid2 & PPC_HID2_LSQE) != 0u), 1)) {
        mohf_w32(c, ram, rsz, ea, convert_to_single_ftz(f64_bits(c->fpr[frS])));
        if (!w) mohf_w32(c, ram, rsz, ea + 4u, convert_to_single_ftz(f64_bits(c->ps1[frS])));
        return true;
    }
    return ppc_psq_store(c, frS, ea, w, gi, indexed, cia);
}
/* fcmpu / fcmpo with no NaN (nearly always): the result straight into CR and FPSCR[FPCC], as ppc_fcmp sets them */
static inline __attribute__((always_inline)) void mohf_fcmp(CPUState* c, u8 crfd, f64 a, f64 b, bool ordered) {
    if (__builtin_expect(a == a && b == b, 1)) {
        u32 cmp = a < b ? 0x8u : a > b ? 0x4u : 0x2u, sh = 4u * (7u - crfd);
        c->fpscr = (c->fpscr & ~(0xFu << 12)) | (cmp << 12);
        c->cr = (c->cr & ~(0xFu << sh)) | (cmp << sh);
        return;
    }
    ppc_fcmp(c, crfd, a, b, ordered);
}
static inline __attribute__((always_inline)) bool mohf_fctiw(CPUState* cpu, f64 v, bool toward_zero, u64* out) {
    if (toward_zero && v > -2147483648.0 && v < 2147483648.0) {
        f64 r = __builtin_trunc(v); s32 i = (s32)r; u32 res = (u32)i;
        if (r == v) cpu->fpscr &= ~0x00060000u;                       /* exact: FI, FR clear */
        else if (cpu->fpscr & 0x02000000u) cpu->fpscr = (cpu->fpscr & ~0x00060000u) | 0x00020000u;  /* inexact, XX already set: FI */
        else return ppc_fctiw(cpu, v, toward_zero, out);
        *out = 0xFFF8000000000000ull | res | ((res == 0 && __builtin_signbit(v)) ? 0x100000000ull : 0ull);
        return true;
    }
    return ppc_fctiw(cpu, v, toward_zero, out);
}
'''

def header(s):
    if VERSION in s: return s
    a = 'static inline f64 dolrecomp_f32_from_bits(u32 bits) {'
    b = 'static inline u32 dolrecomp_f32_to_bits(f64 value) {'
    assert a in s and b in s, "generated.h layout changed"
    s = s.replace(a, 'static __attribute__((noinline)) f64 dolrecomp_f32_from_bits_slow(u32 bits) {')
    s = s.replace(b, HELPERS + 'static inline __attribute__((always_inline)) u32 dolrecomp_f32_to_bits(f64 value) {')
    return "// " + VERSION + "\n" + s

# ---------------- register promotion for hot loops ----------------
# The generated code keeps every PowerPC register in the CPUState struct, so each instruction loads and stores
# memory and the C compiler can keep nothing in host registers. For the hottest loops a copy of the generated
# code is made with the registers as local variables: loaded once when the loop is entered, written back on
# every way out (a branch out of the region, a return to the host, a call, a helper that reads or writes
# registers through ctx). The original code stays for every other entry point, so behaviour is unchanged.
# Measured on the particle loop (CParticleSystem::RenderSystem, 8007E154-8007E7BC): ~3% for that loop once the
# memory accessors above were in place, so no region is promoted for now; the pass stays for later use.
REGIONS = []
SAFE_CTX_CALLS = {'mohf_r8', 'mohf_r16', 'mohf_r32', 'mohf_r64', 'mohf_w8', 'mohf_w16', 'mohf_w32', 'mohf_w64',
                  'mohf_fctiw', 'ppc_fp_available_inline'}

def _wrap_calls(t):
    """(WB, call, RL) around every call that gets ctx and may touch registers"""
    out = []; i = 0
    pat = re.compile(r'\b([A-Za-z_][A-Za-z0-9_]*)\(ctx\b')
    while True:
        m = pat.search(t, i)
        if not m: out.append(t[i:]); break
        name = m.group(1)
        if name in SAFE_CTX_CALLS or name.startswith('void'):
            out.append(t[i:m.end()]); i = m.end(); continue
        depth = 0; j = m.start() + len(name)
        while True:
            c = t[j]
            if c == '(': depth += 1
            elif c == ')':
                depth -= 1
                if depth == 0: break
            j += 1
        out.append(t[i:m.start()] + '(MOHF_WB, ' + t[m.start():j + 1] + ', MOHF_RL)'); i = j + 1
    return ''.join(out)

def promote(s, start, end):
    a = 'label_%08X:\n' % start; b = 'label_%08X:\n' % end
    i = s.find(a); j = s.find(b)
    if i < 0 or j < 0 or j < i: return s
    body = s[i:j]
    inside = set(int(x, 16) for x in re.findall(r'^label_([0-9A-F]{8}):', body, flags=re.M))
    g = sorted(set(int(x) for x in re.findall(r'ctx->gpr\[(\d+)\]', body)))
    f = sorted(set(int(x) for x in re.findall(r'ctx->(?:fpr|ps1)\[(\d+)\]', body)))
    t = body
    t = re.sub(r'^(label_[0-9A-F]{8}:\n)    ctx->pc = 0x[0-9A-F]+u;\n', r'\1', t, flags=re.M)
    t = re.sub(r'ctx->gpr\[(\d+)\]', r'r_\1', t)
    t = re.sub(r'ctx->fpr\[(\d+)\]', r'f_\1', t)
    t = re.sub(r'ctx->ps1\[(\d+)\]', r'p_\1', t)
    t = re.sub(r'ctx->cr\b', 'cr_', t)
    t = _wrap_calls(t)
    t = re.sub(r'\breturn;', '{ MOHF_WB; return; }', t)
    def go(m):
        x = int(m.group(1), 16)
        return 'goto fl_%08X;' % x if x in inside else '{ MOHF_WB; goto label_%08X; }' % x
    t = re.sub(r'goto label_([0-9A-F]{8});', go, t)
    t = re.sub(r'^label_([0-9A-F]{8}):', r'fl_\1:', t, flags=re.M)
    wb = ', '.join(['ctx->gpr[%d] = r_%d' % (n, n) for n in g] + ['ctx->fpr[%d] = f_%d, ctx->ps1[%d] = p_%d' % (n, n, n, n) for n in f] + ['ctx->cr = cr_'])
    rl = ', '.join(['r_%d = ctx->gpr[%d]' % (n, n) for n in g] + ['f_%d = ctx->fpr[%d], p_%d = ctx->ps1[%d]' % (n, n, n, n) for n in f] + ['cr_ = ctx->cr'])
    decl = '        u32 cr_%s; f64 %s;\n' % (''.join(', r_%d' % n for n in g), ', '.join('f_%d, p_%d' % (n, n) for n in f) or 'unused_f_')
    block = ('    { /* registers in locals: %08X-%08X (optimize_chunks.py) */\n' % (start, end) + decl +
             '#define MOHF_WB (%s)\n#define MOHF_RL (%s)\n' % (wb, rl) +
             '        MOHF_RL;\n' + t + '    MOHF_WB; goto label_%08X;\n#undef MOHF_WB\n#undef MOHF_RL\n    }\n' % end)
    return s[:i] + a + block + s[i + len(a):]

# Idle skip: the frame-pace wait (kit/inject.txt at 8001BACC) spun in place until the slice budget ran out, calling
# its hooks thousands of times per slice (about a third of the game thread's time). Waiting does nothing until the
# next hardware event (the retrace interrupt clears the flag), so spend the rest of the slice at once and go back
# to the host, which advances straight to that event.
IDLE_OLD = ("if (dr_fp && mem_read8(ctx, ctx->gpr[13] - 29248u) == 1) { if (ctx->downcount <= -(s64)DOLRECOMP_C_LOOP_CYCLE_BUDGET) "
            "{ ctx->pc = 0x8001BACCu; return; } goto label_8001BACC; }")
IDLE_NEW = ("if (dr_fp && mem_read8(ctx, ctx->gpr[13] - 29248u) == 1) { extern void gxt_idle(void); gxt_idle(); if (ctx->downcount > 0) ctx->downcount = 0; "
            "ctx->pc = 0x8001BACCu; return; }")
# Uncapped frame rate (kit/module-src/mod/mohf_frame.c, MOHF_UNCAP_EMU): the frame-cap wait spun the same way. Go back to
# the host at once too; host_uncap_wait sleeps while the game's clock is ahead of the PC's, so the cap holds in real time.
HOLD_OLD = ("if (mohf_uncap_hold(ppc_mftb(ctx, 268u, 0x8001BACCu))) { if (ctx->downcount <= -(s64)DOLRECOMP_C_LOOP_CYCLE_BUDGET) "
            "{ ctx->pc = 0x8001BACCu; return; } goto label_8001BACC; }")
HOLD_NEW = ("if (mohf_uncap_hold(ppc_mftb(ctx, 268u, 0x8001BACCu))) { extern void host_uncap_wait(void); host_uncap_wait(); "
            "if (ctx->downcount > 0) ctx->downcount = 0; ctx->pc = 0x8001BACCu; return; }")
_orig_chunk = chunk
def chunk(s):
    if VERSION in s: return s
    s = s.replace(IDLE_OLD, IDLE_NEW)
    s = s.replace(HOLD_OLD, HOLD_NEW)
    s = _orig_chunk(s)
    for a, b in REGIONS:
        s = promote(s, a, b)
    return s
