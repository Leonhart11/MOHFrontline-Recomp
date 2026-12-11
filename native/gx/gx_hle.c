/* Render-level hooks, step 1: the game's GX library functions done natively (HLE). The recompiled library code
 * computes register words bit by bit as emulated PowerPC (a GXSetChanCtrl is ~110 instructions); these produce the
 * same command bytes into the write-gather pipe and the same writes to the library's state in RAM, natively.
 * Hooked from native/inject_native.txt at each function's entry. Off by default (measured no gain on Windows); MOHF_GXHLE=1: on;
 * MOHF_GXHLE=2: check mode, the emulated code runs and the native result is compared with the bytes it wrote
 * (counts printed at exit). */
#include "core/cpu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
void mohf_wgp_write(u64 v, int size);
extern u8 mohf_wgp_buf[64]; extern int mohf_wgp_n;

static int hle = -1;
static unsigned long long n_ok[8], n_bad[8], n_skip[8], n_native[8];
static u8 want[8][32]; static int want_n[8];
static void report(void)
{
    static const char *nm[8] = { "GXSetChanCtrl", "GXSetChanMatColor", "GXSetChanAmbColor", "GXCallDisplayList", "8012E33C (tex coord scale)", "8012F120 (TEV)", "GXBegin" };
    for (int i = 0; i < 8; i++) if (n_ok[i] | n_bad[i] | n_skip[i] | n_native[i])
        fprintf(stderr, "gx hle %s: %llu native, check %llu same, %llu different, %llu not checked\n", nm[i] ? nm[i] : "?", n_native[i], n_ok[i], n_bad[i], n_skip[i]);
}
static int mode(void)
{
    if (hle < 0) { const char *e = getenv("MOHF_GXHLE"); hle = e && e[0] == '1' ? 1 : e && e[0] == '2' ? 2 : 0;   /* off unless asked: measured no gain (HANDOFF) */ atexit(report); }
    return hle;
}
/* bytes in the order the pipe gets them; in check mode they are only noted */
static u8 *wp_; static void put(int k, u32 v, int size)
{
    if (hle == 2) { for (int i = size - 1; i >= 0; i--) *wp_++ = (u8)(v >> (8 * i)); want_n[k] += size; return; }
    mohf_wgp_write(v, size);
}
/* called at the function's return (blr) in check mode: the last bytes in the pipe are this call's */
void host_gx_check(CPUState *c, int k)
{
    (void)c;
    if (hle != 2 || !want_n[k]) return;
    int n = want_n[k]; want_n[k] = 0;
    if (mohf_wgp_n < n) { n_skip[k]++; return; }      /* the pipe sent a burst on the way: not comparable here */
    if (!memcmp(mohf_wgp_buf + mohf_wgp_n - n, want[k], (size_t)n)) n_ok[k]++;
    else { if (n_bad[k]++ < 10) { fprintf(stderr, "gx hle %d differs:", k); for (int i = 0; i < n; i++) fprintf(stderr, " %02X/%02X", want[k][i], mohf_wgp_buf[mohf_wgp_n - n + i]); fprintf(stderr, "\n"); } }
}

static int begin(int k);
/* GXSetChanCtrl(chan r3, enable r4, amb_src r5, mat_src r6, light_mask r7, diff_fn r8, attn_fn r9) at 8012D828 */
int host_gx_chanctrl(CPUState *c)
{
    if (!mode()) return 0;
    s32 chan = (s32)c->gpr[3]; u32 en = c->gpr[4], amb = c->gpr[5], mat = c->gpr[6], m = c->gpr[7], diff = c->gpr[8], attn = c->gpr[9];
    u32 idx = chan == 4 ? 0 : chan == 5 ? 1 : (u32)chan;
    u32 v = (((en << 1) & 0x1FE) | mat) & ~0x40u;
    v |= (amb << 6) & 0xFFFFFFC0u;
    v = (v & ~0x4u) | (u32)((m & 1) != 0) << 2;
    v = (v & ~0x8u) | (u32)((m & 2) != 0) << 3;
    v = (v & ~0x10u) | (u32)((m & 4) != 0) << 4;
    v = (v & ~0x20u) | (u32)((m & 8) != 0) << 5;
    v = (v & ~0x800u) | (u32)((m & 16) != 0) << 11;
    v = (v & ~0x1000u) | (u32)((m & 32) != 0) << 12;
    v = (v & ~0x2000u) | (u32)((m & 64) != 0) << 13;
    v = (v & ~0x4000u) | (u32)((m & 128) != 0) << 14;
    if (attn == 0) diff = 0;
    v = (v & ~0x180u) | ((diff << 7) & 0xFFFFFF80u);
    v = (v & ~0x200u) | (u32)(attn != 2) << 9;
    v = (v & ~0x400u) | (u32)(attn != 0) << 10;
    begin(0);
    put(0, 0x10, 1); put(0, 0x100E + idx, 4); put(0, v, 4);
    if (chan == 4) { put(0, 0x10, 1); put(0, 0x1010, 4); put(0, v, 4); }
    else if (chan == 5) { put(0, 0x10, 1); put(0, 0x1011, 4); put(0, v, 4); }
    if (hle == 2) return 0;
    u32 gd = mem_read32(c, c->gpr[13] - 29800);
    mem_write16(c, gd + 2, 1);
    c->downcount -= 110;
    n_native[0]++;
    return 1;
}

/* the library's state block (__GXData, pointer at r13-29800) */
static u32 gxd(CPUState *c) { return mem_read32(c, c->gpr[13] - 29800); }
static int begin(int k) { mode(); wp_ = want[k]; want_n[k] = 0; return hle; }
static int done(CPUState *c, int k, int cycles) { if (hle == 2) return 0; c->downcount -= cycles; n_native[k]++; return 1; }

/* GXSetChanMatColor / GXSetChanAmbColor, their shared tails (8012D7A4 / 8012D63C): chan r3, colour r7 */
static int chan_color(CPUState *c, int k, u32 xf, u32 off)
{
    if (!begin(k)) return 0;
    u32 ch = c->gpr[3], col = c->gpr[7];
    put(k, 0x10, 1); put(k, xf + ch, 4); put(k, col, 4);
    if (hle == 2) return 0;
    u32 gd = gxd(c); mem_write16(c, gd + 2, 1); mem_write32(c, gd + ch * 4 + off, col);
    return done(c, k, 14);
}
int host_gx_matcolor(CPUState *c) { return chan_color(c, 1, 0x100C, 176); }
int host_gx_ambcolor(CPUState *c) { return chan_color(c, 2, 0x100A, 168); }

/* GXCallDisplayList(list r3, bytes r4) at 8012FF1C: native when there is no dirty state to send first */
int host_gx_calldl(CPUState *c)
{
    if (!begin(3)) return 0;
    u32 gd = gxd(c);
    if (mem_read32(c, gd + 1268) || !mem_read32(c, gd)) return 0;
    put(3, 0x40, 1); put(3, c->gpr[3], 4); put(3, c->gpr[4], 4);
    return done(c, 3, 20);
}
/* GXBegin(prim r3, vtxfmt r4, count r5) at 8012C3C8: native when there is no dirty state to send first */
int host_gx_begin(CPUState *c)
{
    if (!begin(6)) return 0;
    u32 gd = gxd(c);
    if (mem_read32(c, gd + 1268) || !mem_read32(c, gd)) return 0;
    put(6, (c->gpr[4] | c->gpr[3]) & 0xFF, 1); put(6, c->gpr[5] & 0xFFFF, 2);
    return done(c, 6, 24);
}
/* 8012E33C (coord r3, map r4): two BP texture-coordinate-scale words from the library's state */
int host_gx_e33c(CPUState *c)
{
    if (!begin(4)) return 0;
    u32 gd = gxd(c), o = c->gpr[4] * 4, o9 = c->gpr[3] * 4;
    u32 A = gd + o + 184, B = gd + o + 216;
    u32 r5 = mem_read32(c, gd + o9 + 1116);
    u32 a = (mem_read32(c, A) & 0xFFFF0000u) | (r5 & 0x3FF);
    u32 b = (mem_read32(c, B) & 0xFFFF0000u) | ((r5 >> 10) & 0x3FF);
    u32 r9 = mem_read32(c, gd + o9 + 1148);
    a = (a & ~0x10000u) | ((r9 & 3) == 1 ? 0x10000u : 0);
    b = (b & ~0x10000u) | (((r9 >> 2) & 3) == 1 ? 0x10000u : 0);
    put(4, 0x61, 1); put(4, a, 4); put(4, 0x61, 1); put(4, b, 4);
    if (hle == 2) return 0;
    mem_write32(c, A, a); mem_write32(c, B, b); mem_write16(c, gd + 2, 0);
    return done(c, 4, 50);
}
/* 8012F120 (stage r3, r4..r8): one TEV BP word kept at gd+304+stage*4 */
int host_gx_f120(CPUState *c)
{
    if (!begin(5)) return 0;
    u32 gd = gxd(c), P = gd + 304 + c->gpr[3] * 4;
    u32 r4 = c->gpr[4], r5 = c->gpr[5], r6 = c->gpr[6], r7 = c->gpr[7], r8 = c->gpr[8];
    u32 x = mem_read32(c, P);
    x = (x & ~0x40000u) | ((r4 & 1) << 18);
    if ((s32)r4 > 1) { x = (x & ~0x300000u) | ((r4 << 19) & 0x300000u); x = (x & ~0x30000u) | 0x30000u; }
    else { x = (x & ~0x300000u) | ((r6 << 20) & 0xFFF00000u); x = (x & ~0x30000u) | ((r5 << 16) & 0xFFFF0000u); }
    x = (x & ~0x80000u) | ((r7 << 19) & 0x07F80000u);
    x = (x & ~0xC00000u) | ((r8 << 22) & 0xFFC00000u);
    put(5, 0x61, 1); put(5, x, 4);
    if (hle == 2) return 0;
    mem_write32(c, P, x); mem_write16(c, gd + 2, 0);
    return done(c, 5, 45);
}
