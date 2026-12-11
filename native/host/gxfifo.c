/* GX command stream parser: the bytes the game writes to the graphics FIFO (and the display lists it
 * calls). Milestone 1 tracks the vertex format state so it can step over draws, and signals draw-done
 * and tokens back to the game. The renderer will hang off the same parser. */
#include "gxfifo.h"
#include "../gx/gxr.h"
int g_gxr_on;
#include <string.h>
#include <stdlib.h>

static u32 cp_vcd_lo, cp_vcd_hi, cp_vat[8][3];
static u8 *buf; static u32 len, cap, need, want;
double gx_t_parse; int gx_timing; double plat_time(void);
static u64 n_draws, n_verts, n_bp, n_xf, n_cp, n_dl, n_copies, n_bad;
static u32 bp_last[256];
static int g_raw;      /* the GX thread decodes the bytes itself (gxthread.c gxt_raw): here only framing and the interrupts */
int gxt_raw_mode(void); void gxt_raw(const u8 *, u32); void gxt_raw_set(const u8 *, u32); void gxt_bp_sync(u32);

static u32 rd32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static int comp(u32 fmt) { static const int s[8] = { 1, 1, 2, 2, 4, 0, 0, 0 }; return s[fmt & 7]; }
static int colsize(u32 fmt) { static const int s[8] = { 2, 3, 4, 2, 3, 4, 0, 0 }; return s[fmt & 7]; }
static int idxsize(u32 t) { return t == 2 ? 1 : t == 3 ? 2 : 0; }

static int vs_cache[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static int vertex_size_calc(int vat);
int gx_vertex_size(int vat) { int v = vs_cache[vat & 7]; return v >= 0 ? v : (vs_cache[vat & 7] = vertex_size_calc(vat & 7)); }
static int vertex_size_calc(int vat)
{
    u32 lo = cp_vcd_lo, hi = cp_vcd_hi, a = cp_vat[vat][0], b = cp_vat[vat][1], c = cp_vat[vat][2];
    int sz = 0;
    if (lo & 1) sz++;                                   /* position matrix index */
    for (int i = 0; i < 8; i++) if (lo & (2u << i)) sz++;
    u32 t = (lo >> 9) & 3;                              /* position */
    if (t == 1) sz += comp((a >> 1) & 7) * ((a & 1) ? 3 : 2); else sz += idxsize(t);
    t = (lo >> 11) & 3;                                 /* normal */
    if (t == 1) sz += comp((a >> 10) & 7) * (((a >> 9) & 1) ? 9 : 3);
    else if (t) sz += idxsize(t) * ((((a >> 9) & 1) && ((a >> 31) & 1)) ? 3 : 1);
    for (int k = 0; k < 2; k++) {                       /* colours */
        t = (lo >> (13 + 2 * k)) & 3;
        if (t == 1) sz += colsize((a >> (14 + 4 * k)) & 7); else sz += idxsize(t);
    }
    u32 tc[8][2] = {                                    /* tex coords: count bit, format */
        { (a >> 21) & 1, (a >> 22) & 7 }, { b & 1, (b >> 1) & 7 }, { (b >> 9) & 1, (b >> 10) & 7 }, { (b >> 18) & 1, (b >> 19) & 7 },
        { (b >> 27) & 1, (b >> 28) & 7 }, { (c >> 5) & 1, (c >> 6) & 7 }, { (c >> 14) & 1, (c >> 15) & 7 }, { (c >> 23) & 1, (c >> 24) & 7 } };
    for (int i = 0; i < 8; i++) {
        t = (hi >> (2 * i)) & 3;
        if (t == 1) sz += comp(tc[i][1]) * (tc[i][0] ? 2 : 1); else sz += idxsize(t);
    }
    return sz;
}

static void cp_reg(u8 r, u32 v)
{
    n_cp++;
    if (g_gxr_on && !g_raw) { extern void gxt_cp(u8, u32); gxt_cp(r, v); }
    if ((r >= 0x50 && r < 0x98)) for (int i = 0; i < 8; i++) vs_cache[i] = -1;
    if (r == 0x50) cp_vcd_lo = v; else if (r == 0x60) cp_vcd_hi = v;
    else if (r >= 0x70 && r < 0x78) cp_vat[r & 7][0] = v;
    else if (r >= 0x80 && r < 0x88) cp_vat[r & 7][1] = v;
    else if (r >= 0x90 && r < 0x98) cp_vat[r & 7][2] = v;
}
static void bp_reg(u32 v)
{
    u8 r = v >> 24; n_bp++; bp_last[r] = v & 0xFFFFFF;
    if (g_raw) gxt_bp_sync(v);
    else if (g_gxr_on) { extern void gxt_bp(u32); gxt_bp(v); }       /* waits for the GX thread at draw done / tokens */
    if (r == 0x45) gx_pe_finish();
    else if (r == 0x47) gx_pe_token((u16)v, 0);
    else if (r == 0x48) gx_pe_token((u16)v, 1);
    else if (r == 0x52) n_copies++;
}

/* parse one command at p (n bytes available); returns its length, 0 if incomplete */
static u32 parse(const u8 *p, u32 n, CPUState *c, int depth);
static void run_dl(u32 addr, u32 size, CPUState *c, int depth)
{
    n_dl++;
    u8 *m = get_ram_ptr(c, addr | 0x80000000u, size, NULL);
    if (!m || depth > 4) { n_bad++; return; }
    u32 o = 0;
    while (o < size) { u32 k = parse(m + o, size - o, c, depth + 1); if (!k) break; o += k; }
}
static u32 parse(const u8 *p, u32 n, CPUState *c, int depth)
{
    u8 op = p[0];
    if (op == 0x00 || op == 0x48 || op == 0x44) return 1;
    if (op == 0x08) { if (n < 6) return 0; cp_reg(p[1], rd32(p + 2)); return 6; }
    if (op == 0x10) { if (n < 5) return 0; u32 h = rd32(p + 1); u32 cnt = ((h >> 16) & 0xF) + 1; if (n < 5 + 4 * cnt) return 0; n_xf++;
        if (g_gxr_on && !g_raw) { extern void gxt_xf(u32, u32, const u8 *); gxt_xf(h & 0xFFFF, cnt, p + 5); } return 5 + 4 * cnt; }
    if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) { if (n < 5) return 0; if (g_gxr_on && !g_raw) { extern void gxt_xf_indexed(int, u32); gxt_xf_indexed((op - 0x20) >> 3, rd32(p + 1)); } return 5; }
    if (op == 0x40) { if (n < 9) return 0; run_dl(rd32(p + 1), rd32(p + 5), c, depth); return 9; }
    if (op == 0x61) { if (n < 5) return 0; bp_reg(rd32(p + 1)); return 5; }
    if (op >= 0x80 && op < 0xC0) {
        if (n < 3) return 0;
        u32 cnt = (u32)p[1] << 8 | p[2]; u32 vs = (u32)gx_vertex_size(op & 7);
        u32 total = 3 + cnt * vs;
        if (n < total) { want = total; return 0; }
        n_draws++; n_verts += cnt;
        /* a draw inside a display list in RAM is passed by address: the renderer caches those (geometry cache) */
        if (g_gxr_on && !g_raw) { extern void gxt_draw(u8, u32, const u8 *, u32, int); gxt_draw(op, cnt, p + 3, total - 3, p >= c->ram && p < c->ram + c->ram_size); }
        return total;
    }
    n_bad++;
    return 1;     /* unknown byte: skip it */
}

void gx_fifo_bytes(const u8 *p, u32 n, CPUState *c)
{
    static int raw_known;
    if (!raw_known && g_gxr_on) { raw_known = 1; g_raw = gxt_raw_mode(); }
    if (g_raw) gxt_raw(p, n);
    if (len + n > cap) { cap = (len + n) * 2 + 4096; buf = realloc(buf, cap); }
    memcpy(buf + len, p, n); len += n;
    if (len < need) return;          /* the draw at the front is still arriving */
    /* the clock is read on one call in 16 and counted 16 times: on some PCs reading it costs about a microsecond,
       which on every 32-byte write was most of what it measured */
    static unsigned tick; int timed = gx_timing && !(tick++ & 15);
    double t0 = timed ? plat_time() : 0;
    u32 o = 0; want = 0;
    while (o < len) { u32 k = parse(buf + o, len - o, c, 0); if (!k) break; o += k; want = 0; }
    need = want;
    { extern void gxt_flush(void); gxt_flush(); }
    if (timed) gx_t_parse += (plat_time() - t0) * 16;
    /* only when something was consumed: a large draw arrives 32 bytes at a time, and moving the unfinished part
     * every time made streaming it quadratic (particle systems send thousands of vertices in one draw) */
    if (o) { memmove(buf, buf + o, len - o); len -= o; }
}

/* save states: the vertex formats and the bytes of a command still arriving */
void gx_fifo_state(void (*io)(void *, size_t), int save)
{
    io(&cp_vcd_lo, 4); io(&cp_vcd_hi, 4); io(cp_vat, sizeof cp_vat); io(&need, 4); io(&want, 4);
    u32 n = len; io(&n, 4);
    if (!save) { if (n > cap) { cap = n + 4096; buf = realloc(buf, cap); } len = n; for (int i = 0; i < 8; i++) vs_cache[i] = -1; }
    if (len) io(buf, len);
    if (!save && g_raw) gxt_raw_set(buf, len);
}
static u64 last_draws, last_frame;
void gx_vi_frame(u64 frame) { (void)frame; }
void gx_report(FILE *f)
{
    fprintf(f, "%llu draws, %llu vertices, %llu BP, %llu XF, %llu CP, %llu display lists, %llu copies, %llu bad bytes\n",
            (unsigned long long)n_draws, (unsigned long long)n_verts, (unsigned long long)n_bp, (unsigned long long)n_xf,
            (unsigned long long)n_cp, (unsigned long long)n_dl, (unsigned long long)n_copies, (unsigned long long)n_bad);
    (void)last_draws; (void)last_frame;
}
