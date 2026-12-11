/* GX renderer.
 * State: CP (vertex formats, arrays), XF (matrices, lights, texgens, viewport), BP (TEV, textures, blend,
 * depth, copies). Vertices are decoded and transformed on the CPU (positions, lighting, texgen, the GX
 * viewport mapped onto GL clip space); the GPU rasterises them with a fragment shader generated from the
 * TEV configuration. The EFB is an offscreen 640x528 framebuffer; copies to textures stay on the GPU and
 * are found again by their RAM address, copies to the XFB end a frame. */
#include "gxr.h"
#include "glfuncs.h"
#include "prompts.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <stddef.h>

#define GL_DEF(ret, name, args) PFN_##name name;
GL_FUNCS(GL_DEF)
#undef GL_DEF
int gl_load(void *(*getproc)(const char *))
{
#define GL_LOAD(ret, name, args) name = (PFN_##name)getproc(#name); if (!name) { fprintf(stderr, "GL: no %s\n", #name); return 0; }
    GL_FUNCS(GL_LOAD)
#undef GL_LOAD
    return 1;
}

static u8 *ram; static u32 ram_size;
void (*gxr_on_frame)(int w, int h);
int gxr_skip;          /* keep the state but draw nothing (fast-forwarding headless runs) */

/* ---------------- state ---------------- */
static u32 cp_vcd_lo, cp_vcd_hi, cp_vat[8][3], cp_base[16], cp_stride[16], cp_matidx_a, cp_matidx_b;
static u32 xf_mem[0x1000];          /* matrices, normal matrices, post-transform matrices, lights */
static u32 xf_reg[0x100];           /* 0x1000.. */
static u32 bp[256];
static u8 tmem_tlut[0x80000];       /* palettes loaded with BP 0x64/0x65 */
/* Texture merging (MOHF_TEXMERGE=0 turns it off). Changing the texture was what ended most batches (BP 0x88/0x8C/0x64:
 * ~90% of them). When the TEV reads one texture map, a texture change no longer ends the batch: each draw's texture is
 * looked up as it is drawn and given one of 16 slots (texture units) of the batch, and the vertices carry the slot. */
static int tm_on = -1;
static struct { void *e; u32 m0; } tslot[16]; static int tslot_n; static u32 tslot_batch, tslot_cur; static int tex_dirty = 1;
static u32 tev_maps_c; static int tev_maps_ok;
static u32 g_slot;                  /* the slot of the draw being decoded (pack_idx) */
#include <time.h>
double t_xform, t_state, t_shader, t_tex, t_gl; double plat_time(void);
/* the renderer's own timers (the title bar's "vertices" and "gpu calls"): off unless MOHF_RTIME=1, since reading the
   clock thousands of times a frame cost more than some of what it measured */
static int rt_on = -1;
static double nowt(void) { if (rt_on < 0) { const char *e = getenv("MOHF_RTIME"); rt_on = e && e[0] == '1'; } return rt_on ? plat_time() : 0; }
static u64 st_draws, st_tris, st_shaders, st_textures, st_copies, st_frames;

static inline u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline u16 be16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static inline float xff(u32 a) { float f; memcpy(&f, &xf_mem[a & 0xFFF], 4); return f; }
static inline float xfr(u32 r) { float f; memcpy(&f, &xf_reg[r & 0xFF], 4); return f; }
static inline const u8 *ramp(u32 a, u32 n) { a &= 0x01FFFFFFu; return a + n <= ram_size ? ram + a : NULL; }
const u8 *gxr_ramp(u32 a, u32 n) { return ramp(a, n); }      /* gxthread.c: display lists the GX thread decodes */

static int rvs_cache[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
void gxr_cp(u8 r, u32 v)
{
    if (r >= 0x50 && r < 0x98) for (int i = 0; i < 8; i++) rvs_cache[i] = -1;
    if (r == 0x50) cp_vcd_lo = v; else if (r == 0x60) cp_vcd_hi = v;
    else if (r == 0x30) cp_matidx_a = v; else if (r == 0x40) cp_matidx_b = v;
    else if (r >= 0x70 && r < 0x78) cp_vat[r & 7][0] = v;
    else if (r >= 0x80 && r < 0x88) cp_vat[r & 7][1] = v;
    else if (r >= 0x90 && r < 0x98) cp_vat[r & 7][2] = v;
    else if (r >= 0xA0 && r < 0xB0) cp_base[r & 15] = v;
    else if (r >= 0xB0 && r < 0xC0) cp_stride[r & 15] = v & 0xFF;
}
static void flush_batch(void);
static u32 mat_epoch = 1, st_epoch = 1, lt_epoch = 1; static int fr_why; static unsigned long fr_cnt[600];
static u32 xf_dirty_lo = 0, xf_dirty_hi = 0x1000; static int xf_reg_dirty = 1;
static void xf_dirty(u32 a) { if (a < xf_dirty_lo) xf_dirty_lo = a; if (a + 1 > xf_dirty_hi) xf_dirty_hi = a + 1; }
static void xf_mem_write(u32 a, u32 v)
{
    if (xf_mem[a] == v) return;
    if (a < 0x500) { xf_mem[a] = v; mat_epoch++; return; }
    if (a >= 0x600 && a < 0x680) { xf_mem[a] = v; lt_epoch++; return; }
    fr_why = 256 + (a >> 8); flush_batch(); xf_mem[a] = v; xf_dirty(a);
}
/* Widescreen (the picture is stretched from 4:3 to 16:9 when shown): the game's own camera is already widened by
 * the hook on its field of view (kit/inject.txt, 80079E7C), so the world shows more at the sides. Other perspective
 * projections the game sets up itself (the first-person hands and gun, pickups in the HUD, cut-in views) are 4:3
 * and would come out stretched: those are narrowed here by 3/4 so they keep their shape. Told apart by their
 * shape: a 4:3 projection has x scale / y scale = 0.75 (the widened camera has 0.5625). */
int gxr_widescreen;
static u32 proj_raw[7]; static int proj_wide_on;
static float u2f(u32 u) { float f; memcpy(&f, &u, 4); return f; } static u32 f2u(float f) { u32 u; memcpy(&u, &f, 4); return u; }
/* Widescreen: a small viewport to one side (the compass's turning card is drawn in perspective into its own little
 * viewport by the compass) sat where it is on 4:3 and so drifted off the compass, which the 2D HUD keeps by the edge.
 * Move its centre the way the 2D HUD on that side moves (hud_anchor); what is drawn into it is already narrowed with
 * its projection (proj_apply), so its size stays. Full-screen viewports are untouched. */
static u32 vp_raw[6];
static float hud_anchor(float lo, float hi, float h);
static void flush_batch(void);
static void vp_apply(void)
{
    u32 nv[6]; memcpy(nv, vp_raw, sizeof nv);
    float wd = u2f(vp_raw[0]), ht = u2f(vp_raw[1]), xo = u2f(vp_raw[3]) - 342;
    if (gxr_widescreen && wd > 0 && wd < 240) {
        float c = xo / 320.f - 1.f, hw = wd / 320.f;
        float a = hud_anchor(c - hw, c + hw, 2 * fabsf(ht) / 264.f);
        if (a != 0) nv[3] = f2u(342 + 320.f * (1.f + a + (c - a) * 0.75f));
    }
    if (memcmp(nv, &xf_reg[0x1A], sizeof nv)) { fr_why = 326; flush_batch(); memcpy(&xf_reg[0x1A], nv, sizeof nv); xf_reg_dirty = 1; }
}
static void proj_apply(void)
{
    for (int i = 0; i < 7; i++) xf_reg[0x20 + i] = proj_raw[i];
    proj_wide_on = gxr_widescreen;
    if (gxr_widescreen && proj_raw[6] == 0) {
        float sx = u2f(proj_raw[0]), sy = u2f(proj_raw[2]), r = sy != 0 ? sx / sy : 0;
        if (r < 0) r = -r;
        if (r > 0.70f && r < 0.80f) { xf_reg[0x20] = f2u(sx * 0.75f); xf_reg[0x21] = f2u(u2f(proj_raw[1]) * 0.75f); }
        { static int lg = -1; if (lg < 0) lg = getenv("MOHF_PROJLOG") != NULL;
          if (lg) { static float seen[64]; static int ns; int k; for (k = 0; k < ns; k++) if (seen[k] == r + u2f(proj_raw[1])) break;
                    if (k == ns && ns < 64) { seen[ns++] = r + u2f(proj_raw[1]); fprintf(stderr, "proj: x %.4f ox %.4f y %.4f oy %.4f ratio %.4f %s\n", sx, u2f(proj_raw[1]), sy, u2f(proj_raw[3]), r, r > 0.70f && r < 0.80f ? "(narrowed)" : ""); } } }
    }
}
void gxr_xf(u32 addr, u32 n, const u8 *w)
{
    int proj_changed = 0, vp_changed = 0;
    for (u32 i = 0; i < n; i++, addr++) {
        u32 v = be32(w + 4 * i);
        if (addr < 0x1000) xf_mem_write(addr, v);
        else if (addr >= 0x1020 && addr <= 0x1026) { if (proj_raw[addr - 0x1020] != v) { proj_raw[addr - 0x1020] = v; proj_changed = 1; } }
        else if (addr >= 0x101A && addr <= 0x101F) { vp_raw[addr - 0x101A] = v; vp_changed = 1; }
        else if (addr < 0x1100) { u32 r = addr - 0x1000; if (xf_reg[r] == v) continue;
            /* per-object state carried by the vertices (see pack_vertex) changes without ending the batch */
            if ((r >= 0x0A && r <= 0x11) || (r >= 0x20 && r <= 0x26)) { xf_reg[r] = v; xf_reg_dirty = 1; st_epoch++; continue; }
            if (r == 0x18 || r == 0x19) { xf_reg[r] = v; xf_reg_dirty = 1; continue; }  /* matrix indices: the CP copies are used */
            fr_why = 300 + r; flush_batch(); xf_reg[r] = v; xf_reg_dirty = 1; }
    }
    if (proj_changed || proj_wide_on != gxr_widescreen) { proj_apply(); xf_reg_dirty = 1; st_epoch++; }
    if (vp_changed) vp_apply();
}
void gxr_xf_indexed(int array, u32 v)
{
    u32 idx = v >> 16, n = ((v >> 12) & 0xF) + 1, addr = v & 0xFFF;
    const u8 *p = ramp(cp_base[12 + array] + idx * cp_stride[12 + array], n * 4);
    if (!p) return;
    for (u32 i = 0; i < n; i++) if (addr + i < 0x1000) { u32 a2 = addr + i, v2 = be32(p + 4 * i); if (xf_mem[a2] == v2) continue;
        xf_mem_write(a2, v2); }
}

/* ---------------- vertex formats ---------------- */
static int comp_size(u32 f) { static const int s[8] = { 1, 1, 2, 2, 4, 4, 4, 4 }; return s[f & 7]; }
static int col_size(u32 f) { static const int s[8] = { 2, 3, 4, 2, 3, 4, 4, 4 }; return s[f & 7]; }
static int idx_size(u32 t) { return t == 2 ? 1 : t == 3 ? 2 : 0; }
typedef struct { u32 cnt, fmt, shift; } AttrFmt;
static void tc_fmt(int vat, int i, AttrFmt *f)
{
    u32 a = cp_vat[vat][0], b = cp_vat[vat][1], c = cp_vat[vat][2];
    switch (i) {
    case 0: *f = (AttrFmt){ (a >> 21) & 1, (a >> 22) & 7, (a >> 25) & 31 }; break;
    case 1: *f = (AttrFmt){ b & 1, (b >> 1) & 7, (b >> 4) & 31 }; break;
    case 2: *f = (AttrFmt){ (b >> 9) & 1, (b >> 10) & 7, (b >> 13) & 31 }; break;
    case 3: *f = (AttrFmt){ (b >> 18) & 1, (b >> 19) & 7, (b >> 22) & 31 }; break;
    case 4: *f = (AttrFmt){ (b >> 27) & 1, (b >> 28) & 7, c & 31 }; break;
    case 5: *f = (AttrFmt){ (c >> 5) & 1, (c >> 6) & 7, (c >> 9) & 31 }; break;
    case 6: *f = (AttrFmt){ (c >> 14) & 1, (c >> 15) & 7, (c >> 18) & 31 }; break;
    default: *f = (AttrFmt){ (c >> 23) & 1, (c >> 24) & 7, (c >> 27) & 31 }; break;
    }
}
static int rvertex_size(int vat);
int gxr_vertex_size(int vat) { int v = rvs_cache[vat & 7]; return v >= 0 ? v : (rvs_cache[vat & 7] = rvertex_size(vat & 7)); }
static int rvertex_size(int vat)
{
    u32 lo = cp_vcd_lo, hi = cp_vcd_hi, a = cp_vat[vat][0];
    int sz = 0;
    if (lo & 1) sz++;
    for (int i = 0; i < 8; i++) if (lo & (2u << i)) sz++;
    u32 t = (lo >> 9) & 3;
    if (t == 1) sz += comp_size((a >> 1) & 7) * ((a & 1) ? 3 : 2); else sz += idx_size(t);
    t = (lo >> 11) & 3;
    if (t == 1) sz += comp_size((a >> 10) & 7) * (((a >> 9) & 1) ? 9 : 3);
    else if (t) sz += idx_size(t) * ((((a >> 9) & 1) && ((a >> 31) & 1)) ? 3 : 1);
    for (int k = 0; k < 2; k++) { t = (lo >> (13 + 2 * k)) & 3; if (t == 1) sz += col_size((a >> (14 + 4 * k)) & 7); else sz += idx_size(t); }
    for (int i = 0; i < 8; i++) {
        AttrFmt f; tc_fmt(vat, i, &f); t = (hi >> (2 * i)) & 3;
        if (t == 1) sz += comp_size(f.fmt) * (f.cnt ? 2 : 1); else sz += idx_size(t);
    }
    return sz;
}
static float rd_comp(const u8 *p, u32 fmt, float scale)
{
    switch (fmt) {
    case 0: return p[0] * scale; case 1: return (s8)p[0] * scale;
    case 2: return be16(p) * scale; case 3: return (s16)be16(p) * scale;
    default: { u32 v = be32(p); float f; memcpy(&f, &v, 4); return f; }
    }
}
static void rd_color(const u8 *p, u32 fmt, float *o)
{
    switch (fmt) {
    case 0: { u16 v = be16(p); o[0] = ((v >> 11) & 31) / 31.f; o[1] = ((v >> 5) & 63) / 63.f; o[2] = (v & 31) / 31.f; o[3] = 1; break; }
    case 1: case 2: o[0] = p[0] / 255.f; o[1] = p[1] / 255.f; o[2] = p[2] / 255.f; o[3] = 1; break;
    case 3: { u16 v = be16(p); o[0] = (v >> 12) / 15.f; o[1] = ((v >> 8) & 15) / 15.f; o[2] = ((v >> 4) & 15) / 15.f; o[3] = (v & 15) / 15.f; break; }
    case 4: { u32 v = (u32)p[0] << 16 | p[1] << 8 | p[2]; o[0] = ((v >> 18) & 63) / 63.f; o[1] = ((v >> 12) & 63) / 63.f; o[2] = ((v >> 6) & 63) / 63.f; o[3] = (v & 63) / 63.f; break; }
    default: o[0] = p[0] / 255.f; o[1] = p[1] / 255.f; o[2] = p[2] / 255.f; o[3] = p[3] / 255.f; break;
    }
}

typedef struct {
    float pos[3], nrm[3], bin[3], tan[3];
    float col[2][4];
    float tex[8][2];
    int has_col[2], has_nrm;
    u8 pmidx, tmidx[8];
} VIn;

/* texture coordinate formats for the current draw (set once per draw, not per vertex) */
static AttrFmt dv_tcf[8]; static float dv_tcs[8];
static void dv_prepare(int vat) { for (int i = 0; i < 8; i++) { tc_fmt(vat, i, &dv_tcf[i]); dv_tcs[i] = 1.f / (1 << dv_tcf[i].shift); } }
/* while a draw is being cached: the lowest and highest index read from each vertex array */
static u32 *trk_lo, *trk_hi;
#define TRK(a, i) do { if (trk_lo) { if ((i) < trk_lo[a]) trk_lo[a] = (i); if ((i) > trk_hi[a]) trk_hi[a] = (i); } } while (0)
/* decode one vertex; returns bytes used */
static int decode_vertex(int vat, const u8 *p, VIn *v)
{
    u32 lo = cp_vcd_lo, hi = cp_vcd_hi, a = cp_vat[vat][0];
    const u8 *s = p;
    v->pmidx = cp_matidx_a & 63;
    for (int i = 0; i < 8; i++) v->tmidx[i] = i < 4 ? (cp_matidx_a >> (6 + 6 * i)) & 63 : (cp_matidx_b >> (6 * (i - 4))) & 63;
    if (lo & 1) v->pmidx = *s++ & 63;
    for (int i = 0; i < 8; i++) if (lo & (2u << i)) v->tmidx[i] = *s++ & 63;
    /* position */
    { u32 t = (lo >> 9) & 3, fmt = (a >> 1) & 7, n = (a & 1) ? 3 : 2; float sc = 1.f / (1 << ((a >> 4) & 31));
      const u8 *q = s;
      if (t >= 2) { u32 idx = t == 2 ? s[0] : be16(s); TRK(0, idx); s += idx_size(t); q = ramp(cp_base[0] + idx * cp_stride[0], 12); }
      else if (t == 1) s += comp_size(fmt) * n;
      v->pos[2] = 0;
      if (t && q) for (u32 k = 0; k < n; k++) v->pos[k] = rd_comp(q + k * comp_size(fmt), fmt, sc);
    }
    /* normal */
    { u32 t = (lo >> 11) & 3, fmt = (a >> 10) & 7, nbt = (a >> 9) & 1, idx3 = (a >> 31) & 1;
      v->has_nrm = t != 0;
      float sc = fmt == 1 ? 1.f / 64 : fmt == 3 ? 1.f / 16384 : 1.f;
      int cs = comp_size(fmt);
      float *dst[3] = { v->nrm, v->bin, v->tan };
      if (t == 1) { for (u32 j = 0; j < (nbt ? 3u : 1u); j++) for (int k = 0; k < 3; k++) dst[j][k] = rd_comp(s + (j * 3 + k) * cs, fmt, sc); s += cs * (nbt ? 9 : 3); }
      else if (t) {
          int nidx = (nbt && idx3) ? 3 : 1;
          for (int j = 0; j < (nbt ? 3 : 1); j++) {
              u32 idx = t == 2 ? s[nbt && idx3 ? j : 0] : be16(s + 2 * (nbt && idx3 ? j : 0)); TRK(1, idx);
              const u8 *q = ramp(cp_base[1] + idx * cp_stride[1] + (nidx == 1 ? j * 3 * cs : 0), 3 * cs);
              if (q) for (int k = 0; k < 3; k++) dst[j][k] = rd_comp(q + k * cs, fmt, sc);
          }
          s += idx_size(t) * nidx;
      }
    }
    /* colours */
    for (int c = 0; c < 2; c++) {
        u32 t = (lo >> (13 + 2 * c)) & 3, fmt = (a >> (14 + 4 * c)) & 7;
        v->has_col[c] = t != 0;
        if (t == 1) { rd_color(s, fmt, v->col[c]); s += col_size(fmt); }
        else if (t) { u32 idx = t == 2 ? s[0] : be16(s); TRK(2 + c, idx); s += idx_size(t); const u8 *q = ramp(cp_base[2 + c] + idx * cp_stride[2 + c], 4); if (q) rd_color(q, fmt, v->col[c]); }
        else { v->col[c][0] = v->col[c][1] = v->col[c][2] = v->col[c][3] = 1; }
    }
    /* texture coordinates */
    for (int i = 0; i < 8; i++) {
        u32 t = (hi >> (2 * i)) & 3;
        v->tex[i][0] = v->tex[i][1] = 0;
        if (!t) continue;
        const AttrFmt f = dv_tcf[i];
        int n = f.cnt ? 2 : 1, cs = comp_size(f.fmt); float sc = dv_tcs[i];
        if (t == 1) { for (int k = 0; k < n; k++) v->tex[i][k] = rd_comp(s + k * cs, f.fmt, sc); s += cs * n; }
        else if (t) { u32 idx = t == 2 ? s[0] : be16(s); TRK(4 + i, idx); s += idx_size(t); const u8 *q = ramp(cp_base[4 + i] + idx * cp_stride[4 + i], 8);
            if (q) for (int k = 0; k < n; k++) v->tex[i][k] = rd_comp(q + k * cs, f.fmt, sc); }
    }
    return (int)(s - p);
}

/* the vertex as the GPU gets it: decoded attributes and matrix indices; the vertex shader transforms it */
typedef struct { float pos[3], nrm[3], c0[4], c1[4], tex[8][2]; u32 idx[7]; } GV;

/* Matrix palette. Objects load their matrices into XF memory between draws; flushing a batch for every
 * matrix change was the main cost (a few hundred to thousands of GPU calls a frame). Instead, the matrices
 * a vertex uses are copied into a per-batch palette (vec4 rows, a uniform buffer) and the vertex carries
 * palette offsets, so draws of different objects share a batch. */
#define PAL_MAX 4096
#define PAL_RING (8 << 20)
#define VB_RING (1u << 19)          /* vertices: 512K x 144 bytes = 72 MB */
static GLintptr pal_off, ubo_align = 256; static u32 vb_off, ib_off;
#define IB_RING (1u << 21)          /* indices: 2M x 4 bytes */
static u32 *pidx; static u32 pidx_n, pidx_cap;
static float pal[PAL_MAX][4]; static u32 pal_n, pal_cap = 1024, batch_id = 1;
typedef struct { u32 epoch, batch; u16 base; } PalSlot;
static PalSlot pal_pos[64], pal_nrm[32], pal_tex[64], pal_st, pal_lt;
static int pal_room(u32 rows) { return pal_n + rows <= pal_cap; }
static u16 pal_rows(const u32 *src, int stride, int rows)  /* rows of 4 (or 3 with stride 3) floats */
{
    u16 b = (u16)pal_n;
    for (int r = 0; r < rows; r++) { memcpy(pal[pal_n], src + r * stride, (size_t)(stride < 4 ? stride : 4) * 4); if (stride < 4) pal[pal_n][3] = 0; pal_n++; }
    return b;
}
static u16 pal_get(PalSlot *sl, u32 word, int stride)
{
    if (sl->epoch == mat_epoch && sl->batch == batch_id) return sl->base;
    sl->epoch = mat_epoch; sl->batch = batch_id; sl->base = pal_rows(&xf_mem[word & 0xFFF], stride, 3);
    return sl->base;
}
static u16 pal_state(void)          /* projection, channel controls, ambient and material colours: 4 rows */
{
    if (pal_st.epoch == st_epoch && pal_st.batch == batch_id) return pal_st.base;
    u32 rows[16] = { xf_reg[0x20], xf_reg[0x21], xf_reg[0x22], xf_reg[0x23], xf_reg[0x24], xf_reg[0x25], xf_reg[0x26], 0,
                     xf_reg[0x0E], xf_reg[0x0F], xf_reg[0x10], xf_reg[0x11], xf_reg[0x0A], xf_reg[0x0B], xf_reg[0x0C], xf_reg[0x0D] };
    pal_st.epoch = st_epoch; pal_st.batch = batch_id; pal_st.base = pal_rows(rows, 4, 4);
    return pal_st.base;
}
static u16 pal_lights(void)         /* the 8 lights, 32 rows, only when a channel has lighting on */
{
    if (!((xf_reg[0x0E] | xf_reg[0x0F] | xf_reg[0x10] | xf_reg[0x11]) & 2)) return 0;
    if (pal_lt.epoch == lt_epoch && pal_lt.batch == batch_id) return pal_lt.base;
    pal_lt.epoch = lt_epoch; pal_lt.batch = batch_id; pal_lt.base = pal_rows(&xf_mem[0x600], 4, 32);
    return pal_lt.base;
}
/* the palette offsets of the matrices and state a vertex uses */
static void pack_idx(const VIn *in, u32 *idx)   /* idx[7] */
{
    u32 pb = pal_get(&pal_pos[in->pmidx & 63], (in->pmidx & 63) * 4, 4);
    u32 nb = in->has_nrm ? pal_get(&pal_nrm[in->pmidx & 31], 0x400 + (in->pmidx & 31) * 3, 3) : 0;
    u16 tb[8] = { 0 }; u32 ngen = xf_reg[0x3F] & 15;
    for (u32 i = 0; i < ngen && i < 8; i++)
        if (((xf_reg[0x40 + i] >> 4) & 7) == 0) tb[i] = pal_get(&pal_tex[in->tmidx[i] & 63], (in->tmidx[i] & 63) * 4, 4);
    idx[0] = pb | nb << 16;
    idx[1] = tb[0] | (u32)tb[1] << 16; idx[2] = tb[2] | (u32)tb[3] << 16;
    idx[3] = tb[4] | (u32)tb[5] << 16; idx[4] = tb[6] | (u32)tb[7] << 16;
    idx[5] = (in->has_nrm ? 1u : 0) | (in->has_col[1] ? 2u : 0) | (u32)pal_lights() << 2 | (u32)pal_state() << 16;
    idx[6] = g_slot;
}
static void pack_vertex(const VIn *in, GV *g)
{
    memcpy(g->pos, in->pos, 12); memcpy(g->nrm, in->nrm, 12); memcpy(g->c0, in->col[0], 16); memcpy(g->c1, in->col[1], 16);
    memcpy(g->tex, in->tex, 64);
    pack_idx(in, g->idx);
}
/* triangles for a primitive: quads, triangles, strips and fans as an index list starting at vertex b */
static u32 *gen_tris(u32 prim, u32 count, u32 b, u32 *t)
{
    switch (prim) {
    case 0x80: case 0x88: for (u32 i = 0; i + 3 < count; i += 4) { *t++ = b + i; *t++ = b + i + 1; *t++ = b + i + 2; *t++ = b + i; *t++ = b + i + 2; *t++ = b + i + 3; } break;
    case 0x90: for (u32 i = 0; i + 2 < count; i += 3) { *t++ = b + i; *t++ = b + i + 1; *t++ = b + i + 2; } break;
    case 0x98: for (u32 i = 0; i + 2 < count; i++) { if (i & 1) { *t++ = b + i + 1; *t++ = b + i; } else { *t++ = b + i; *t++ = b + i + 1; } *t++ = b + i + 2; } break;
    case 0xA0: for (u32 i = 1; i + 1 < count; i++) { *t++ = b; *t++ = b + i; *t++ = b + i + 1; } break;
    }
    return t;
}

/* ---------------- transform, lighting, texgen (CPU reference, unused) ---------------- */
typedef struct { float clip[4]; float col[2][4]; float tc[8][3]; } VOut;

static void mtx34(u32 base, const float *in, float *o)          /* 3x4 matrix at XF memory base */
{
    for (int r = 0; r < 3; r++) o[r] = xff(base + 4 * r) * in[0] + xff(base + 4 * r + 1) * in[1] + xff(base + 4 * r + 2) * in[2] + xff(base + 4 * r + 3);
}
static void nmtx33(u32 base, const float *in, float *o)
{
    for (int r = 0; r < 3; r++) o[r] = xff(base + 3 * r) * in[0] + xff(base + 3 * r + 1) * in[1] + xff(base + 3 * r + 2) * in[2];
}
static void unpack_rgba(u32 v, float *o) { o[0] = (v >> 24) / 255.f; o[1] = ((v >> 16) & 255) / 255.f; o[2] = ((v >> 8) & 255) / 255.f; o[3] = (v & 255) / 255.f; }

/* one lighting channel (colour or alpha): GX lighting */
static void light_chan(u32 ctrl, const float *vcol, const float *pos, const float *nrm, u32 matreg, u32 ambreg, float *out, int alpha)
{
    float mat[4], amb[4];
    if (ctrl & 1) memcpy(mat, vcol, 16); else unpack_rgba(xf_reg[matreg], mat);
    if (!(ctrl & 2)) { if (alpha) out[3] = mat[3]; else memcpy(out, mat, 12); return; }
    if (ctrl & 0x40) memcpy(amb, vcol, 16); else unpack_rgba(xf_reg[ambreg], amb);
    float acc[4] = { amb[0], amb[1], amb[2], amb[3] };
    u32 mask = ((ctrl >> 2) & 15) | (((ctrl >> 11) & 15) << 4);
    u32 diffn = (ctrl >> 7) & 3, attn = (ctrl >> 9) & 3;   /* attn: bit9 = attenuation on, bit10 = spot (vs specular) */
    for (int l = 0; l < 8; l++) {
        if (!(mask & (1u << l))) continue;
        u32 L = 0x600 + 0x10 * l;
        float lc[4]; unpack_rgba(xf_mem[L + 3], lc);
        float lp[3] = { xff(L + 10), xff(L + 11), xff(L + 12) }, ld[3] = { xff(L + 13), xff(L + 14), xff(L + 15) };
        float a0 = xff(L + 4), a1 = xff(L + 5), a2 = xff(L + 6), k0 = xff(L + 7), k1 = xff(L + 8), k2 = xff(L + 9);
        float dv[3] = { lp[0] - pos[0], lp[1] - pos[1], lp[2] - pos[2] };
        float dist2 = dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2], dist = sqrtf(dist2);
        float ldir[3] = { dv[0], dv[1], dv[2] };
        if (dist > 0) { ldir[0] /= dist; ldir[1] /= dist; ldir[2] /= dist; }
        float att = 1;
        if (attn & 1) {
            if (attn & 2) {     /* spotlight */
                float cosa = -(ldir[0] * ld[0] + ldir[1] * ld[1] + ldir[2] * ld[2]); if (cosa < 0) cosa = 0;
                float num = a0 + a1 * cosa + a2 * cosa * cosa, den = k0 + k1 * dist + k2 * dist2;
                att = den != 0 ? num / den : 0; if (att < 0) att = 0;
            } else {            /* specular */
                float h = nrm[0] * ld[0] + nrm[1] * ld[1] + nrm[2] * ld[2];
                float ndl = nrm[0] * lp[0] + nrm[1] * lp[1] + nrm[2] * lp[2];
                if (ndl <= 0) h = 0; if (h < 0) h = 0;
                float num = a0 + a1 * h + a2 * h * h, den = k0 + k1 * h + k2 * h * h;
                att = den != 0 ? num / den : 0; if (att < 0) att = 0;
                memcpy(ldir, lp, 12);
            }
        }
        float d = nrm[0] * ldir[0] + nrm[1] * ldir[1] + nrm[2] * ldir[2];
        if (diffn == 0) d = 1; else if (diffn == 2 && d < 0) d = 0;
        for (int k = 0; k < 4; k++) acc[k] += lc[k] * d * att;
    }
    for (int k = 0; k < 4; k++) { if (acc[k] < 0) acc[k] = 0; if (acc[k] > 1) acc[k] = 1; }
    if (alpha) out[3] = mat[3] * acc[3]; else for (int k = 0; k < 3; k++) out[k] = mat[k] * acc[k];
}

static void transform(const VIn *in, VOut *o)
{
    float vp[3], vn[3] = { 0, 0, 1 }, vb[3] = { 0 }, vt[3] = { 0 };
    float p4[3] = { in->pos[0], in->pos[1], in->pos[2] };
    mtx34(in->pmidx * 4, p4, vp);
    if (in->has_nrm) {
        u32 nb = 0x400 + (in->pmidx & 31) * 3;
        nmtx33(nb, in->nrm, vn); nmtx33(nb, in->bin, vb); nmtx33(nb, in->tan, vt);
        float l = sqrtf(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]); if (l > 0) { vn[0] /= l; vn[1] /= l; vn[2] /= l; }
    }
    /* projection */
    float p[7]; for (int i = 0; i < 7; i++) p[i] = xfr(0x20 + i);
    float c[4];
    if (xf_reg[0x26] == 0) { c[0] = p[0] * vp[0] + p[1] * vp[2]; c[1] = p[2] * vp[1] + p[3] * vp[2]; c[2] = p[4] * vp[2] + p[5]; c[3] = -vp[2]; }
    else { c[0] = p[0] * vp[0] + p[1]; c[1] = p[2] * vp[1] + p[3]; c[2] = p[4] * vp[2] + p[5]; c[3] = 1; }
    /* the GX viewport onto GL clip space for a 640x528 target */
    float wd = xfr(0x1A), ht = xfr(0x1B), zr = xfr(0x1C), xo = xfr(0x1D) - 342, yo = xfr(0x1E) - 342, fz = xfr(0x1F);
    o->clip[0] = (xo / 320.f - 1.f) * c[3] + (wd / 320.f) * c[0];
    o->clip[1] = (1.f - yo / 264.f) * c[3] - (ht / 264.f) * c[1];
    o->clip[2] = (2.f * fz / 16777216.f - 1.f) * c[3] + (2.f * zr / 16777216.f) * c[2];
    o->clip[3] = c[3];
    /* colour channels */
    u32 nchan = xf_reg[0x09] & 3;
    for (int ch = 0; ch < 2; ch++) {
        const float *vc = in->has_col[ch] ? in->col[ch] : in->col[0];
        if ((u32)ch >= nchan) { o->col[ch][0] = o->col[ch][1] = o->col[ch][2] = 0; o->col[ch][3] = 0; continue; }
        light_chan(xf_reg[0x0E + ch], vc, vp, vn, 0x0C + ch, 0x0A + ch, o->col[ch], 0);
        light_chan(xf_reg[0x10 + ch], vc, vp, vn, 0x0C + ch, 0x0A + ch, o->col[ch], 1);
    }
    /* texgen */
    u32 ngen = xf_reg[0x3F] & 15;
    for (int i = 0; i < 8; i++) {
        float *t = o->tc[i]; t[0] = t[1] = 0; t[2] = 1;
        if ((u32)i >= ngen) continue;
        u32 g = xf_reg[0x40 + i];
        u32 proj = (g >> 1) & 1, inform = (g >> 2) & 1, type = (g >> 4) & 7, row = (g >> 7) & 31;
        float src[4] = { 0, 0, 1, 1 };
        switch (row) {
        case 0: src[0] = in->pos[0]; src[1] = in->pos[1]; src[2] = in->pos[2]; break;
        case 1: memcpy(src, in->nrm, 12); break;
        case 2: memcpy(src, o->col[0], 12); break;
        case 3: memcpy(src, in->bin, 12); break;
        case 4: memcpy(src, in->tan, 12); break;
        default: if (row >= 5 && row <= 12) { src[0] = in->tex[row - 5][0]; src[1] = in->tex[row - 5][1]; src[2] = 1; } break;
        }
        if (inform == 0) src[2] = 1;         /* AB11: (s, t, 1, 1) */
        if (type == 0) {                      /* regular */
            u32 m = in->tmidx[i] * 4;
            float in3[3] = { src[0], src[1], src[2] };
            t[0] = xff(m) * in3[0] + xff(m + 1) * in3[1] + xff(m + 2) * in3[2] + xff(m + 3);
            t[1] = xff(m + 4) * in3[0] + xff(m + 5) * in3[1] + xff(m + 6) * in3[2] + xff(m + 7);
            t[2] = proj ? xff(m + 8) * in3[0] + xff(m + 9) * in3[1] + xff(m + 10) * in3[2] + xff(m + 11) : 1;
        } else if (type == 2 || type == 3) {  /* colour strgb: s,t from colour channel */
            const float *cc = o->col[type - 2]; t[0] = cc[0]; t[1] = cc[1];
        } else { t[0] = in->tex[0][0]; t[1] = in->tex[0][1]; }   /* emboss: approximate */
        /* dual texture transform */
        if (xf_reg[0x18] & 1) {
            u32 pt = xf_reg[0x50 + i];
            float s3[3] = { t[0], t[1], t[2] };
            if (pt & 0x100) { float l = sqrtf(s3[0] * s3[0] + s3[1] * s3[1] + s3[2] * s3[2]); if (l > 0) { s3[0] /= l; s3[1] /= l; s3[2] /= l; } }
            u32 m = 0x500 + (pt & 63) * 4;
            float r[3]; mtx34(m, s3, r); t[0] = r[0]; t[1] = r[1]; t[2] = r[2];
        }
        if (!proj && !(xf_reg[0x18] & 1)) t[2] = 1;
    }
}

/* ---------------- textures ---------------- */
static int shader_uses_map(int i);
static GLuint efb_fbo;
#define EFB_W 640
#define EFB_H 528
static int scale_px = 1;
static u64 hmem(const u8 *p, size_t n, u64 h);
#include "gx_tex.inc"

/* ---------------- shaders ---------------- */
#include "gx_shader.inc"

/* ---------------- GL target ---------------- */
static GLuint svao, svbo, sibo;          /* cached geometry (see the geometry cache) */
static GLuint efb_col, efb_depth, vao, vbo, ibo, ubo_mem, ubo_reg, ubo_pal, xfb_fbo, xfb_tex;
/* External framebuffers, one per RAM address the game copies a frame to. The game copies two frames per frame
 * in places (one without the gun and HUD, to a buffer it does not display), so what is shown is the copy at
 * the address the video interface is pointed at, not simply the latest copy. */
#define XS 4
static GLuint xs_fbo[XS], xs_tex[XS], disp_fbo, disp_tex; static u32 disp_rect[4]; static u64 disp_frame; static u32 xs_addr[XS], xs_rect[XS][4]; static u64 xs_when[XS]; static int xs_last;

/* vertex layout: GV. Cached geometry has no per-vertex matrix offsets: they come per draw (generic attributes 8, 9). */
static void vattribs(int with_idx)
{
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, pos));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, nrm));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, c0));
    glEnableVertexAttribArray(3); glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, c1));
    for (int i = 0; i < 4; i++) { glEnableVertexAttribArray(4 + i); glVertexAttribPointer(4 + i, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)(offsetof(GV, tex) + 16 * (size_t)i)); }
    if (!with_idx) return;
    glEnableVertexAttribArray(8); glVertexAttribIPointer(8, 3, GL_UNSIGNED_INT, sizeof(GV), (void *)offsetof(GV, idx));
    glEnableVertexAttribArray(9); glVertexAttribIPointer(9, 4, GL_UNSIGNED_INT, sizeof(GV), (void *)(offsetof(GV, idx) + 12));
}
static void gc_init(void);
int gxr_init(void *(*getproc)(const char *), u8 *r, u32 rs)
{
    ram = r; ram_size = rs;
    if (!gl_load(getproc)) return 0;
    { const char *e = getenv("MOHF_TEXMERGE"); tm_on = !(e && e[0] == '0'); }
    { const char *e = getenv("MOHF_NATIVE_SCALE");     /* internal resolution: 1 = 640x528, 2 = 1280x1056... */
      int sc = e && e[0] ? atoi(e) : 1; if (sc >= 1 && sc <= 6) scale_px = sc; }
    glGenFramebuffers(1, &efb_fbo); glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glGenTextures(1, &efb_col); glBindTexture(GL_TEXTURE_2D, efb_col);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * scale_px, EFB_H * scale_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, efb_col, 0);
    glGenTextures(1, &efb_depth); glBindTexture(GL_TEXTURE_2D, efb_depth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, EFB_W * scale_px, EFB_H * scale_px, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, efb_depth, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "GX: EFB incomplete\n"); return 0; }
    /* the external framebuffer: each finished frame is copied here, and shown from here at the next field */
    for (int i = 0; i < XS; i++) {
        glGenFramebuffers(1, &xs_fbo[i]); glBindFramebuffer(GL_FRAMEBUFFER, xs_fbo[i]);
        glGenTextures(1, &xs_tex[i]); glBindTexture(GL_TEXTURE_2D, xs_tex[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * scale_px, EFB_H * scale_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, xs_tex[i], 0);
        xs_addr[i] = ~0u;
    }
    xfb_fbo = xs_fbo[0];
    glGenFramebuffers(1, &disp_fbo); glBindFramebuffer(GL_FRAMEBUFFER, disp_fbo);
    glGenTextures(1, &disp_tex); glBindTexture(GL_TEXTURE_2D, disp_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * scale_px, EFB_H * scale_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, disp_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glGenBuffers(1, &ibo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)IB_RING * 4, NULL, GL_STREAM_DRAW);
    vattribs(1);
    if (0) {
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, pos));
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, nrm));
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, c0));
    glEnableVertexAttribArray(3); glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)offsetof(GV, c1));
    for (int i = 0; i < 4; i++) { glEnableVertexAttribArray(4 + i); glVertexAttribPointer(4 + i, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)(offsetof(GV, tex) + 16 * (size_t)i)); }
    glEnableVertexAttribArray(8); glVertexAttribIPointer(8, 3, GL_UNSIGNED_INT, sizeof(GV), (void *)offsetof(GV, idx));
    glEnableVertexAttribArray(9); glVertexAttribIPointer(9, 3, GL_UNSIGNED_INT, sizeof(GV), (void *)(offsetof(GV, idx) + 12));
    }
    { GLint mx = 16384; glGetIntegerv(0x8A30 /* GL_MAX_UNIFORM_BLOCK_SIZE */, &mx); pal_cap = (u32)(mx / 16); if (pal_cap > PAL_MAX) pal_cap = PAL_MAX; if (pal_cap < 512) pal_cap = 512; }
    { GLint al = 256; glGetIntegerv(0x8A34 /* GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT */, &al); if (al > 0) ubo_align = al; }
    glGenBuffers(1, &ubo_pal); glBindBuffer(GL_UNIFORM_BUFFER, ubo_pal); glBufferData(GL_UNIFORM_BUFFER, PAL_RING, NULL, GL_STREAM_DRAW);
    glBindBufferRange(GL_UNIFORM_BUFFER, 2, ubo_pal, 0, (GLsizeiptr)pal_cap * 16);
    glBindBuffer(GL_ARRAY_BUFFER, vbo); glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)VB_RING * sizeof(GV), NULL, GL_STREAM_DRAW);
    gc_init();
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glGenBuffers(1, &ubo_mem); glBindBuffer(GL_UNIFORM_BUFFER, ubo_mem); glBufferData(GL_UNIFORM_BUFFER, sizeof xf_mem, xf_mem, GL_DYNAMIC_DRAW);
    glGenBuffers(1, &ubo_reg); glBindBuffer(GL_UNIFORM_BUFFER, ubo_reg); glBufferData(GL_UNIFORM_BUFFER, sizeof xf_reg, xf_reg, GL_DYNAMIC_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo_mem); glBindBufferBase(GL_UNIFORM_BUFFER, 1, ubo_reg);
    glViewport(0, 0, EFB_W * scale_px, EFB_H * scale_px);
    glClearColor(0, 0, 0, 1); glClearDepth(1); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    return 1;
}

/* ---------------- pipeline state from BP ---------------- */
static int gl_dirty = 1;          /* something other than flush_batch changed GL state (copies, present) */
static void apply_state(void)
{
    u32 gen = bp[0x00], cm0 = bp[0x41], zm = bp[0x40];
    static u32 last[5]; u32 key[5] = { gen & 0xC000, cm0, zm, bp[0x20], bp[0x21] };
    static int blendlog = -1; if (blendlog < 0) blendlog = getenv("MOHF_BLENDLOG") != NULL;
    if (blendlog) { static u32 seen[64]; static int ns; u32 k = (cm0 & 0xFFF) | (bp[0x43] & 7) << 12 | (zm & 0x1F) << 16; int i;
        for (i = 0; i < ns && seen[i] != k; i++) {} if (i == ns && ns < 64) { seen[ns++] = k; fprintf(stderr, "BLEND cm0 %03X pe43 %06X zm %02X cm1 %06X\n", cm0 & 0xFFF, bp[0x43], zm, bp[0x42]); } }
    if (!gl_dirty && !memcmp(key, last, sizeof key)) return;    /* the same as the last batch: nothing to set */
    memcpy(last, key, sizeof key);
    /* cull: GX back = clockwise on screen after the y flip */
    u32 cull = (gen >> 14) & 3;
    if (!cull) glDisable(GL_CULL_FACE);
    else { glEnable(GL_CULL_FACE); glFrontFace(GL_CW); glCullFace(cull == 1 ? GL_BACK : cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK); }
    /* depth */
    static const GLenum zf[8] = { 0x0200, 0x0201, 0x0202, 0x0203, 0x0204, 0x0205, 0x0206, 0x0207 };
    if (zm & 1) { glEnable(GL_DEPTH_TEST); glDepthFunc(zf[(zm >> 1) & 7]); } else glDisable(GL_DEPTH_TEST);
    glDepthMask((zm & 1) && (zm & 0x10) ? GL_TRUE : GL_FALSE);
    /* blend */
    static const GLenum bsrc[8] = { GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
    static const GLenum bdst[8] = { GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA };
    if (cm0 & 1) {
        glEnable(GL_BLEND);
        if (cm0 & 0x800) { glBlendEquation(GL_FUNC_REVERSE_SUBTRACT); glBlendFunc(GL_ONE, GL_ONE); }
        else { glBlendEquation(GL_FUNC_ADD); glBlendFunc(bsrc[(cm0 >> 8) & 7], bdst[(cm0 >> 5) & 7]); }
    } else glDisable(GL_BLEND);
    glColorMask((cm0 & 8) ? 1 : 0, (cm0 & 8) ? 1 : 0, (cm0 & 8) ? 1 : 0, (cm0 & 0x10) ? 1 : 0);
    /* scissor: BP 0x20/0x21 with the 342 offset, and the 0x59 scissor offset */
    u32 s0 = bp[0x20], s1 = bp[0x21];
    int x0 = (int)(s0 >> 12 & 0x7FF) - 342, y0 = (int)(s0 & 0x7FF) - 342, x1 = (int)(s1 >> 12 & 0x7FF) - 342 + 1, y1 = (int)(s1 & 0x7FF) - 342 + 1;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > EFB_W) x1 = EFB_W; if (y1 > EFB_H) y1 = EFB_H;
    if (x1 > x0 && y1 > y0) { glEnable(GL_SCISSOR_TEST); glScissor(x0 * scale_px, (EFB_H - y1) * scale_px, (x1 - x0) * scale_px, (y1 - y0) * scale_px); }
    else glDisable(GL_SCISSOR_TEST);
}

/* ---------------- draws ---------------- */
static GV *vbuf; static u32 vcap;
static GV *tris; static u32 tcap;
/* Draws with the same state are batched: triangles collect in one buffer and go to the GPU in one call when
 * anything that affects how they are drawn changes (a BP or XF register to a new value), before EFB
 * copies, and at the end of a frame. The game issues thousands of small draws a frame (particles, text). */
static GV *pend; static u32 pend_n, pend_cap;
/* ---------------- geometry cache ----------------
 * Most of the game's geometry comes from display lists: models stored in the GameCube vertex format, mostly as
 * indices into vertex arrays in RAM. Decoding them every frame was the largest graphics cost. A draw from RAM is
 * decoded once and kept on the GPU (or, when its vertices pick their own matrices, decoded on the CPU side), and
 * decoded again only when its bytes, its vertex format or the array data it reads change. Draws whose data keeps
 * changing (geometry the CPU animates) go back to plain decoding. MOHF_GEOCACHE=0 turns it off. */
#define GC_N (1u << 15)
#define SV_CAP (1u << 19)          /* cached vertices on the GPU: 512K x 144 bytes */
#define SI_CAP (1u << 22)          /* cached triangle indices */
typedef struct {
    u32 addr, count, vs, gen; u8 op, used, vol, pv, has_nrm, has_c1; u16 bad;
    u32 fmt[5], abase[12], astride[12], alo[12], ahi[12], amask;
    u64 hdata, harr, bframe;
    u8 *sd, *sa; u32 sa_n;          /* copies of the draw's bytes and of the array data it reads (exact check, faster than hashing) */
    u32 sv, si, ni;
    GV *cv; u32 *ct;
} GEnt;
static GEnt *gc; static int gc_on; static u32 gc_gen = 1, sv_n, si_n;
static unsigned long long gc_hit, gc_built, gc_skip, gc_hitv;
/* a batch in drawing order: runs of ring triangles (st 0: pidx[a .. a+n)) and cached draws (st 1) */
typedef struct { u32 st, a, n, b, idx[7]; } Seg;
static Seg *segs; static u32 seg_n, seg_cap;
static Seg *seg_new(void) { if (seg_n == seg_cap) { seg_cap = seg_cap ? seg_cap * 2 : 256; segs = realloc(segs, seg_cap * sizeof(Seg)); } return &segs[seg_n++]; }
static void seg_ring(u32 start, u32 n)
{
    if (!n) return;
    if (seg_n && segs[seg_n - 1].st == 0 && segs[seg_n - 1].a + segs[seg_n - 1].n == start) { segs[seg_n - 1].n += n; return; }
    Seg *s = seg_new(); s->st = 0; s->a = start; s->n = n;
}
static void gc_init(void)
{
    const char *e = getenv("MOHF_GEOCACHE"); gc_on = !(e && e[0] == '0');
    if (!gc_on) return;
    gc = calloc(GC_N, sizeof(GEnt)); if (!gc) { gc_on = 0; return; }
    glGenVertexArrays(1, &svao); glBindVertexArray(svao);
    glGenBuffers(1, &svbo); glBindBuffer(GL_ARRAY_BUFFER, svbo); glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)SV_CAP * sizeof(GV), NULL, GL_STATIC_DRAW);
    glGenBuffers(1, &sibo); glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, sibo); glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)SI_CAP * 4, NULL, GL_STATIC_DRAW);
    vattribs(0);
}
static u64 hmem(const u8 *p, size_t n, u64 h)      /* four independent lanes: several times the throughput */
{
    const u64 M = 0x9E3779B97F4A7C15ull;
    if (n >= 32) {
        u64 a = h ^ M, b = h + n, c = h * 31 + 7, d = ~h;
        do { u64 w[4]; memcpy(w, p, 32);
             a = (a ^ w[0]) * M; b = (b ^ w[1]) * M; c = (c ^ w[2]) * M; d = (d ^ w[3]) * M;
             a ^= a >> 29; b ^= b >> 29; c ^= c >> 29; d ^= d >> 29; p += 32; n -= 32; } while (n >= 32);
        h = a ^ (b << 17 | b >> 47) ^ (c << 31 | c >> 33) ^ (d << 47 | d >> 17);
    }
    while (n >= 8) { u64 v; memcpy(&v, p, 8); h = (h ^ v) * M; h ^= h >> 31; p += 8; n -= 8; }
    while (n--) h = (h ^ *p++) * 0x100000001B3ull;
    return h;
}
/* Checking a cached draw: its bytes and the array data it reads are compared with copies taken when it was built
   (memcmp runs several times faster than the hash did, and is exact). MOHF_GCHASH=1: the old hashes. */
static int gc_cmp = -1;
static int gc_arrays_snap(GEnt *e)
{
    u32 n = 0; for (int a = 0; a < 12; a++) if (e->amask >> a & 1) n += e->ahi[a] - e->alo[a];
    free(e->sa); e->sa = malloc(n ? n : 1); e->sa_n = n; if (!e->sa) return 0;
    u8 *d = e->sa;
    for (int a = 0; a < 12; a++) if (e->amask >> a & 1) { u32 k = e->ahi[a] - e->alo[a]; const u8 *p = ramp(e->abase[a] + e->alo[a], k); if (!p) return 0; memcpy(d, p, k); d += k; }
    return 1;
}
static int gc_arrays_same(const GEnt *e)
{
    const u8 *d = e->sa;
    for (int a = 0; a < 12; a++) if (e->amask >> a & 1) { u32 k = e->ahi[a] - e->alo[a]; const u8 *p = ramp(e->abase[a] + e->alo[a], k); if (!p || memcmp(d, p, k)) return 0; d += k; }
    return 1;
}
static int gc_arrays(const GEnt *e, u64 *h)         /* hash of the array data the draw reads */
{
    u64 x = 7;
    for (int a = 0; a < 12; a++) if (e->amask >> a & 1) {
        u32 n = e->ahi[a] - e->alo[a]; const u8 *p = ramp(e->abase[a] + e->alo[a], n);
        if (!p) return 0;
        x = hmem(p, n, x + (u64)a);
    }
    *h = x; return 1;
}
static GEnt *gc_slot(u32 addr, u8 op, u32 count)
{
    u32 h = addr * 2654435761u ^ count * 40503u ^ op; h = (h ^ h >> 15) & (GC_N - 1);
    GEnt *fr = NULL;
    for (u32 k = 0; k < 8; k++) {
        GEnt *e = &gc[(h + k) & (GC_N - 1)];
        if (e->used && e->addr == addr && e->op == op && e->count == count) return e;
        if (!e->used && !fr) fr = e;
    }
    GEnt *e = fr ? fr : &gc[h];
    free(e->cv); free(e->ct); free(e->sd); free(e->sa); memset(e, 0, sizeof *e);
    e->addr = addr; e->op = op; e->count = count; e->used = 1;
    return e;
}
static void draw_vin(VIn *in, int has_nrm, int has_c1)  /* the matrices of a draw whose vertices carry none */
{
    in->pmidx = cp_matidx_a & 63;
    for (int i = 0; i < 8; i++) in->tmidx[i] = i < 4 ? (cp_matidx_a >> (6 + 6 * i)) & 63 : (cp_matidx_b >> (6 * (i - 4))) & 63;
    in->has_nrm = has_nrm; in->has_col[1] = has_c1;
}
static int gc_build(GEnt *e, int vat, const u8 *data, const u32 *fmt)
{
    u32 count = e->count; int vs = gxr_vertex_size(vat);
    if (vs <= 0 || (u64)e->addr + (u64)count * (u32)vs > ram_size) return 0;
    static GV *tmp; static u32 tmp_cap; static u32 *tt; static u32 tt_cap;
    if (count > tmp_cap) { tmp_cap = count * 2; tmp = realloc(tmp, tmp_cap * sizeof(GV)); }
    if (count * 3 + 6 > tt_cap) { tt_cap = count * 6 + 12; tt = realloc(tt, tt_cap * 4); }
    u32 lo[12], hi[12]; for (int a = 0; a < 12; a++) { lo[a] = ~0u; hi[a] = 0; }
    trk_lo = lo; trk_hi = hi;
    dv_prepare(vat);
    VIn in; memset(&in, 0, sizeof in);
    for (u32 i = 0; i < count; i++) {
        decode_vertex(vat, data + (size_t)i * (u32)vs, &in); GV *g = &tmp[i];
        memcpy(g->pos, in.pos, 12); memcpy(g->nrm, in.nrm, 12); memcpy(g->c0, in.col[0], 16); memcpy(g->c1, in.col[1], 16); memcpy(g->tex, in.tex, 64);
        memset(g->idx, 0, sizeof g->idx); g->idx[0] = in.pmidx;
    }
    trk_lo = trk_hi = NULL;
    e->has_nrm = (u8)in.has_nrm; e->has_c1 = (u8)in.has_col[1];
    u32 ni = (u32)(gen_tris(e->op & 0xF8, count, 0, tt) - tt);
    static const u32 extra[12] = { 12, 36, 4, 4, 8, 8, 8, 8, 8, 8, 8, 8 };
    e->amask = 0;
    for (int a = 0; a < 12; a++) {
        if (lo[a] > hi[a]) continue;
        e->amask |= 1u << a; e->abase[a] = cp_base[a]; e->astride[a] = cp_stride[a];
        e->alo[a] = lo[a] * cp_stride[a]; e->ahi[a] = hi[a] * cp_stride[a] + extra[a];
    }
    if (gc_cmp < 0) { const char *ev = getenv("MOHF_GCHASH"); gc_cmp = !(ev && ev[0] == '1'); }
    if (gc_cmp) { size_t nb = (size_t)count * (u32)vs; if (!gc_arrays_snap(e)) return 0; free(e->sd); e->sd = malloc(nb ? nb : 1); if (!e->sd) return 0; memcpy(e->sd, data, nb); }
    else if (!gc_arrays(e, &e->harr)) return 0;
    memcpy(e->fmt, fmt, 20); e->vs = (u32)vs; if (!gc_cmp) e->hdata = hmem(data, (size_t)count * (u32)vs, 1);
    e->pv = (u8)(cp_vcd_lo & 1);
    free(e->cv); free(e->ct); e->cv = NULL; e->ct = NULL;
    if (!e->pv) {
        if (count > SV_CAP || ni > SI_CAP) return 0;
        if (sv_n + count > SV_CAP || si_n + ni > SI_CAP) {      /* full: start over in new storage (batches so far keep the old) */
            flush_batch();
            glBindVertexArray(svao);
            glBindBuffer(GL_ARRAY_BUFFER, svbo); glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)SV_CAP * sizeof(GV), NULL, GL_STATIC_DRAW);
            glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)SI_CAP * 4, NULL, GL_STATIC_DRAW);
            sv_n = si_n = 0; gc_gen++;
        }
        glBindVertexArray(svao); glBindBuffer(GL_ARRAY_BUFFER, svbo);
        glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)sv_n * (GLintptr)sizeof(GV), (GLsizeiptr)count * (GLsizeiptr)sizeof(GV), tmp);
        if (ni) glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)si_n * 4, (GLsizeiptr)ni * 4, tt);
        e->sv = sv_n; e->si = si_n; sv_n += count; si_n += ni;
    } else {
        e->cv = malloc((size_t)count * sizeof(GV)); e->ct = malloc((size_t)(ni ? ni : 1) * 4);
        if (!e->cv || !e->ct) return 0;
        memcpy(e->cv, tmp, (size_t)count * sizeof(GV)); memcpy(e->ct, tt, (size_t)ni * 4);
    }
    e->ni = ni; e->gen = gc_gen; e->bframe = cur_frame;
    return 1;
}
/* a draw whose data is in RAM (a display list): from the cache if it can be; 0 = decode it the usual way */
static int gc_draw(u8 op, u32 count, const u8 *data)
{
    int vat = op & 7;
    GEnt *e = gc_slot((u32)(data - ram), op, count);
    if (e->vol) { gc_skip++; return 0; }
    u32 fmt[5] = { cp_vcd_lo, cp_vcd_hi, cp_vat[vat][0], cp_vat[vat][1], cp_vat[vat][2] };
    int ok = e->gen == gc_gen && !memcmp(e->fmt, fmt, sizeof fmt);
    if (ok && (gc_cmp ? memcmp(data, e->sd, (size_t)count * e->vs) != 0 : hmem(data, (size_t)count * e->vs, 1) != e->hdata)) ok = 0;
    if (ok) for (int a = 0; a < 12; a++) if ((e->amask >> a & 1) && (e->abase[a] != cp_base[a] || e->astride[a] != cp_stride[a])) { ok = 0; break; }
    if (ok) { if (gc_cmp) ok = gc_arrays_same(e); else { u64 h; ok = gc_arrays(e, &h) && h == e->harr; } }
    if (!ok) {
        if (e->gen && e->gen == gc_gen) {           /* it changed: something animates it; give up on it if it keeps changing */
            if (cur_frame - e->bframe > 120) e->bad = 0;
            if (++e->bad > 3) { e->vol = 1; free(e->cv); free(e->ct); free(e->sd); free(e->sa); e->cv = NULL; e->ct = NULL; e->sd = e->sa = NULL; gc_skip++; return 0; }
        }
        double t0 = nowt();
        int r = gc_build(e, vat, data, fmt);
        t_xform += nowt() - t0;
        if (!r) { e->vol = 1; gc_skip++; return 0; }
        gc_built++;
    } else gc_hit++;
    gc_hitv += count;
    VIn in; draw_vin(&in, e->has_nrm, e->has_c1);
    if (!e->pv) {
        if (!e->ni) return 1;
        Seg *s = seg_new(); s->st = 1; s->a = e->si; s->n = e->ni; s->b = e->sv; pack_idx(&in, s->idx);
        st_tris += e->ni / 3;
        return 1;
    }
    GV *v = pend + pend_n; memcpy(v, e->cv, (size_t)count * sizeof(GV));
    u32 idx[7], last = ~0u;
    for (u32 i = 0; i < count; i++) {
        u32 pm = v[i].idx[0];
        if (pm != last) { in.pmidx = (u8)pm; pack_idx(&in, idx); last = pm; }
        memcpy(v[i].idx, idx, sizeof idx);
    }
    u32 b = pend_n, st = pidx_n, *t = pidx + pidx_n;
    for (u32 k = 0; k < e->ni; k++) t[k] = e->ct[k] + b;
    pidx_n += e->ni; pend_n += count; seg_ring(st, e->ni);
    return 1;
}

static void flush_batch_(void);
static int in_flush;
static void flush_batch(void) { if (in_flush) return; in_flush = 1; flush_batch_(); in_flush = 0; }
static int tex_in_batch(const TexEnt *e) { if (tslot_batch != batch_id) return 0; for (int k = 0; k < tslot_n; k++) if (tslot[k].e == e) return 1; return 0; }
/* the batch's texture slots onto units 0..n-1 */
static void textures_bind_slots(void)
{
    for (int k = 0; k < tslot_n; k++) {
        TexEnt *e = tslot[k].e;
        glActiveTexture(GL_TEXTURE0 + k);
        if (!e) { glBindTexture(GL_TEXTURE_2D, 0); continue; }
        glBindTexture(GL_TEXTURE_2D, e->tex); tex_params(e, tslot[k].m0);
    }
    glActiveTexture(GL_TEXTURE0);
}
static u32 tev_maps(void)           /* the texture maps the TEV reads */
{
    if (tev_maps_ok) return tev_maps_c;
    int st = ((bp[0x00] >> 10) & 15) + 1; u32 m = 0;
    for (int s = 0; s < st; s++) { u32 ord = bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0); if ((ord >> 6) & 1) m |= 1u << (ord & 7); }
    tev_maps_ok = 1; return tev_maps_c = m;
}
static int tev_one_map(void) { u32 m = tev_maps(); return m && !(m & (m - 1)); }
/* the slot of the texture the next draw uses (0 when not merging) */
static u32 tex_slot(void)
{
    if (!tm_on || !tev_one_map()) return 0;
    if (!tex_dirty && tslot_batch == batch_id) return tslot_cur;
    int M = __builtin_ctz(tev_maps()), flip;
    TexEnt *e = tex_resolve(M, &flip);                  /* (may end the batch: a texture in it changed) */
    u32 m0 = bp[0x80 + (M < 4 ? 0 : 0x20) + (M & 3)] & 0xFF;
    if (tslot_batch != batch_id) { tslot_n = 0; tslot_batch = batch_id; }
    int k; for (k = 0; k < tslot_n; k++) if (tslot[k].e == e) break;
    if ((k < tslot_n && tslot[k].m0 != m0) || k == 16) { fr_why = 597; flush_batch(); tslot_n = 0; tslot_batch = batch_id; k = 0; }
    if (k == tslot_n) { tslot[k].e = e; tslot[k].m0 = m0; tslot_n++; }
    tex_dirty = 0; tslot_cur = (u32)k | (u32)flip << 4;
    return tslot_cur;
}
static void flush_batch_(void)
{
    if (!pidx_n && !seg_n) { pend_n = 0; pal_n = 0; batch_id++; return; }
    st_draws++; fr_cnt[fr_why]++; fr_why = 599; st_tris += pidx_n / 3;
    double t1 = nowt();
    if (gl_dirty) { glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo); glViewport(0, 0, EFB_W * scale_px, EFB_H * scale_px); }
    apply_state(); gl_dirty = 0;
    double t2 = nowt(); t_state += t2 - t1;
    shader_bind();
    double t3 = nowt(); t_shader += t3 - t2;
    if (cur_prog->slotted) { if (tslot_batch == batch_id) textures_bind_slots(); } else textures_bind();
    shader_flips();
    double t4 = nowt(); t_tex += t4 - t3;
    /* new storage each time (orphaning) rather than updating in place: an in-place update of a buffer the
     * GPU is still reading from makes the driver wait for it, which serialises CPU and GPU every batch */
    if (xf_dirty_hi > xf_dirty_lo) { glBindBuffer(GL_UNIFORM_BUFFER, ubo_mem); glBufferData(GL_UNIFORM_BUFFER, sizeof xf_mem, xf_mem, GL_STREAM_DRAW);
        xf_dirty_lo = 0x1000; xf_dirty_hi = 0; }
    if (xf_reg_dirty) { glBindBuffer(GL_UNIFORM_BUFFER, ubo_reg); glBufferData(GL_UNIFORM_BUFFER, sizeof xf_reg, xf_reg, GL_STREAM_DRAW); xf_reg_dirty = 0; }
    /* vertices and palette go into big ring buffers, written unsynchronised at increasing offsets (the
     * buffer is only orphaned when it wraps), so a batch costs no allocation and never waits for the GPU */
    {
        GLintptr blk = ((GLintptr)pal_cap * 16 + ubo_align - 1) / ubo_align * ubo_align;
        if (pal_off + blk > PAL_RING) { glBindBuffer(GL_UNIFORM_BUFFER, ubo_pal); glBufferData(GL_UNIFORM_BUFFER, PAL_RING, NULL, GL_STREAM_DRAW); pal_off = 0; }
        glBindBuffer(GL_UNIFORM_BUFFER, ubo_pal);
        void *m = glMapBufferRange(GL_UNIFORM_BUFFER, pal_off, (GLsizeiptr)pal_n * 16 + 16, 0x0002 | 0x0004 | 0x0020);  /* WRITE | INVALIDATE_RANGE | UNSYNCHRONIZED */
        if (m) { memcpy(m, pal, (size_t)pal_n * 16); glUnmapBuffer(GL_UNIFORM_BUFFER); }
        glBindBufferRange(GL_UNIFORM_BUFFER, 2, ubo_pal, pal_off, (GLsizeiptr)pal_cap * 16);
        pal_off += blk;
    }
    /* unique vertices plus a triangle index list (strips and fans are not expanded on the CPU) */
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    int ring = pend_n && pidx_n && pend_n <= VB_RING && pidx_n <= IB_RING;
    if (ring) {
        if (vb_off + pend_n > VB_RING) { glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)VB_RING * sizeof(GV), NULL, GL_STREAM_DRAW); vb_off = 0; }
        if (ib_off + pidx_n > IB_RING) { glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)IB_RING * 4, NULL, GL_STREAM_DRAW); ib_off = 0; }
        void *m = glMapBufferRange(GL_ARRAY_BUFFER, (GLintptr)vb_off * sizeof(GV), (GLsizeiptr)pend_n * sizeof(GV), 0x0002 | 0x0004 | 0x0020);
        if (m) { memcpy(m, pend, pend_n * sizeof(GV)); glUnmapBuffer(GL_ARRAY_BUFFER); }
        m = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)ib_off * 4, (GLsizeiptr)pidx_n * 4, 0x0002 | 0x0004 | 0x0020);
        if (m) { memcpy(m, pidx, pidx_n * 4); glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER); }
    }
    /* in drawing order: runs of ring triangles, and cached draws with their matrix offsets as generic attributes */
    { static u32 lidx[7]; static int lset; int cur = 0;
      for (u32 k = 0; k < seg_n; k++) {
          Seg *sg = &segs[k];
          if (sg->st == 0) {
              if (!ring) continue;
              if (cur) { glBindVertexArray(vao); cur = 0; }
              glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)sg->n, GL_UNSIGNED_INT, (void *)((size_t)(ib_off + sg->a) * 4), (GLint)vb_off);
          } else {
              if (!cur) { glBindVertexArray(svao); cur = 1; }
              if (!lset || memcmp(lidx, sg->idx, sizeof lidx)) {
                  glVertexAttribI4ui(8, sg->idx[0], sg->idx[1], sg->idx[2], 0); glVertexAttribI4ui(9, sg->idx[3], sg->idx[4], sg->idx[5], sg->idx[6]);
                  memcpy(lidx, sg->idx, sizeof lidx); lset = 1;
              }
              glDrawElementsBaseVertex(GL_TRIANGLES, (GLsizei)sg->n, GL_UNSIGNED_INT, (void *)((size_t)sg->a * 4), (GLint)sg->b);
          }
      }
    }
    if (ring) { vb_off += pend_n; ib_off += pidx_n; }
    seg_n = 0;
    t_gl += nowt() - t4;
    pend_n = 0; pidx_n = 0; pal_n = 0; batch_id++;
}
void gxr_flush(void) { flush_batch(); }
unsigned long long gxr_batch_count(void) { return st_draws; }

/* where a 2D point goes in widescreen, in clip space (-1..1 across the 4:3 picture that is stretched to 16:9). Every piece
 * (one draw: a line of text, a sprite, a quad strip) keeps its shape, narrowed by 3/4 about one anchor:
 *  - a piece that reaches a screen edge (the scope's black surround) has its edge points left at the edge and the rest
 *    narrowed about the centre, so it still covers the widened side and meets what is drawn in the middle;
 *  - a tall piece (the scope's lens, panels; more than about half the screen's height) or a centred one (titles,
 *    messages) is narrowed about the centre, so the scope stays round and in one piece;
 *  - otherwise the piece keeps its distance from the side it is aligned to: starting in the left quarter, from the left
 *    edge (the compass, lists of objectives: all their lines start at the same place, so they stay aligned); ending in
 *    the right quarter, from the right edge (ammo, weapon name, QUIT); a small piece whose middle is in the outer
 *    quarter goes with it too (the compass's needle, radar dots and hit marks stay inside the compass); the rest from
 *    the centre (the button prompts under the pause menu stay together). */
static float hud_anchor(float lo, float hi, float h)
{
    if (h > 0.9f || fabsf(lo + hi) < 0.08f) return 0;
    float m = (lo + hi) * 0.5f;
    return lo < -0.5f || m < -0.45f ? -1.f : hi > 0.5f || m > 0.45f ? 1.f : 0.f;
}
/* edge: the piece lies along a screen edge (two or more points on it, like the scope's black surround), not just a
   corner of a turning piece poking past it (the compass's inner disc as it rotates) */
static float hud_map(float c, float lo, float hi, float h, int edge)
{
    float a;
    if (edge) { if (c <= -0.985f || c >= 0.985f) return c; a = 0; }
    else a = hud_anchor(lo, hi, h);
    return a + (c - a) * 0.75f;
}
float gxr_hud_map(float c, float lo, float hi) { return hud_map(c, lo, hi, 0, lo <= -0.985f || hi >= 0.985f); }
/* A piece that overlaps or nearly touches one already kept by a side (this frame or the last) goes with it: the compass's card slides
 * out of the compass toward the middle, and on its own it would be placed from the centre, apart from the compass. */
static float hud_box[2][32][5]; static int hud_nbox[2]; static u64 hud_box_frame;
static float hud_group(float a, float lo, float hi, float yl, float yh)
{
    if (hud_box_frame != cur_frame) {                /* a new frame: this frame's boxes become the last frame's */
        memcpy(hud_box[1], hud_box[0], sizeof hud_box[0]); hud_nbox[1] = hud_nbox[0]; hud_nbox[0] = 0; hud_box_frame = cur_frame; }
    if (a == 0)
        for (int f = 0; f < 2 && a == 0; f++) for (int i = 0; i < hud_nbox[f]; i++) { const float *b = hud_box[f][i];
            if (lo < b[1] + 0.12f && hi > b[0] - 0.12f && yl < b[3] && yh > b[2]) { a = b[4]; break; } }   /* touching, or nearly (the card turns) */
    if (a != 0 && hud_nbox[0] < 32) { float *b = hud_box[0][hud_nbox[0]++]; b[0] = lo; b[1] = hi; b[2] = yl; b[3] = yh; b[4] = a; }
    return a;
}
/* pmv: each vertex's own position matrix (draws with per-vertex matrices: the compass's turning card), else pm for all */
static void hud_narrow(GV *v, u32 count, u32 pm, const u8 *pmv)
{
    if (!gxr_widescreen || proj_raw[6] != 1 || !count) return;
    float p0 = u2f(proj_raw[0]), p1 = u2f(proj_raw[1]), q0 = u2f(proj_raw[2]), q1 = u2f(proj_raw[3]);
    if (p0 == 0) return;
    float lo = 1e30f, hi = -1e30f, yl = 1e30f, yh = -1e30f; int nl = 0, nr = 0;
    for (u32 i = 0; i < count; i++) {
        u32 m = ((pmv ? pmv[i] : pm) & 63) * 4;
        float c = p0 * (xff(m) * v[i].pos[0] + xff(m + 1) * v[i].pos[1] + xff(m + 2) * v[i].pos[2] + xff(m + 3)) + p1;
        float d = q0 * (xff(m + 4) * v[i].pos[0] + xff(m + 5) * v[i].pos[1] + xff(m + 6) * v[i].pos[2] + xff(m + 7)) + q1;
        if (c < lo) lo = c; if (c > hi) hi = c; if (d < yl) yl = d; if (d > yh) yh = d;
        nl += c <= -0.985f; nr += c >= 0.985f;
    }
    { static int lg = -1; if (lg < 0) { const char *e = getenv("MOHF_HUDLOG"); lg = e ? atoi(e) : 0; }    /* 1: every 30th frame, 2: all */
      if (lg == 2 || (lg && (cur_frame % 30) == 0)) fprintf(stderr, "HUD f%llu n%u%s x %.3f..%.3f y %.3f..%.3f tex %08X\n", (unsigned long long)cur_frame, count, pmv ? " pv" : "", lo, hi, yl, yh, bp[0x94] << 5); }
    if (hi - lo > 1.8f) return;                       /* nearly the whole width: leave it */
    /* along a screen edge: the scope's surround, which also runs most of the screen's height (the compass's card, turning,
       can reach the left edge with two corners for a moment: it must not switch to edge mode then) */
    int edge = (nl >= 2 || nr >= 2) && yh - yl > 1.2f;
    float h = yh - yl, an = 0;
    if (!edge) { an = hud_anchor(lo, hi, h); if (h <= 0.9f && fabsf(lo + hi) >= 0.08f) an = hud_group(an, lo, hi, yl, yh); }
    for (u32 i = 0; i < count; i++) {
        u32 m = ((pmv ? pmv[i] : pm) & 63) * 4; float m0 = xff(m);
        if (fabsf(m0) < 1e-6f) continue;
        float vx = m0 * v[i].pos[0] + xff(m + 1) * v[i].pos[1] + xff(m + 2) * v[i].pos[2] + xff(m + 3), c = p0 * vx + p1;
        float nv = ((edge ? hud_map(c, lo, hi, h, 1) : an + (c - an) * 0.75f) - p1) / p0;
        v[i].pos[0] += (nv - vx) / m0;
    }
}
/* Where the game's button pictures (prompts.c) were drawn, in the 640x480 picture as shown: the mouse can click them
 * (main.c host_menu_hit). Collected per frame; the last finished frame's list is published with a sequence number. */
typedef struct { int kind; float x0, y0, x1, y1; } IconBox;
static IconBox ib_cur[24]; static int ib_ncur;
static IconBox ib_pub[24]; static volatile int ib_npub, ib_seq;
static void icon_publish(void) { ib_seq++; memcpy(ib_pub, ib_cur, sizeof ib_cur); ib_npub = ib_ncur; ib_seq++; ib_ncur = 0; }   /* at the end of a frame */
static void icon_box(int kind, GV *v, u32 count, u32 pm, const u8 *pmv)
{
    if (proj_raw[6] != 1 || ib_ncur >= 24 || !count) return;
    float p0 = u2f(proj_raw[0]), p1 = u2f(proj_raw[1]), q0 = u2f(proj_raw[2]), q1 = u2f(proj_raw[3]);
    float lo = 1e30f, hi = -1e30f, yl = 1e30f, yh = -1e30f;
    for (u32 i = 0; i < count; i++) {
        u32 m = ((pmv ? pmv[i] : pm) & 63) * 4;
        float c = p0 * (xff(m) * v[i].pos[0] + xff(m + 1) * v[i].pos[1] + xff(m + 2) * v[i].pos[2] + xff(m + 3)) + p1;
        float d = q0 * (xff(m + 4) * v[i].pos[0] + xff(m + 5) * v[i].pos[1] + xff(m + 6) * v[i].pos[2] + xff(m + 7)) + q1;
        if (c < lo) lo = c; if (c > hi) hi = c; if (d < yl) yl = d; if (d > yh) yh = d;
    }
    extern int last_copy[4]; float H = last_copy[3] > 0 ? (float)last_copy[3] : 480;   /* in the EFB's pixels (the front end's is 640x448) */
    IconBox *b = &ib_cur[ib_ncur++]; b->kind = kind;
    b->x0 = (lo + 1) * 320; b->x1 = (hi + 1) * 320; b->y0 = (1 - yh) * H / 2; b->y1 = (1 - yl) * H / 2;
}
int gxr_icon_boxes(int *kind, float (*box)[4], int max)    /* (any thread) the last frame's button pictures */
{
    for (int tries = 0; tries < 4; tries++) {
        int s0 = ib_seq; if (s0 & 1) continue;
        int n = ib_npub < max ? ib_npub : max;
        for (int i = 0; i < n; i++) { kind[i] = ib_pub[i].kind; box[i][0] = ib_pub[i].x0; box[i][1] = ib_pub[i].y0; box[i][2] = ib_pub[i].x1; box[i][3] = ib_pub[i].y1; }
        if (ib_seq == s0) return n;
    }
    return 0;
}
void gxr_draw(u8 op, u32 count, const u8 *data)
{
    int vat = op & 7, prim = op & 0xF8;
    if (count == 0 || gxr_skip) return;
    if (prim >= 0xA8) return;           /* lines and points: later */
    if (!pal_room(256) || pend_n + count > VB_RING || pidx_n + count * 3 + 6 > IB_RING) { fr_why = 598; flush_batch(); }
    if (pend_n + count > pend_cap) { pend_cap = (pend_n + count) * 2; pend = realloc(pend, pend_cap * sizeof(GV)); }
    if (pidx_n + count * 3 + 6 > pidx_cap) { pidx_cap = (pidx_n + count * 3 + 6) * 2; pidx = realloc(pidx, pidx_cap * 4); }
    g_slot = tex_slot();
    int icon = (tm_on && tev_one_map() && tslot_batch == batch_id && (g_slot & 15) < (u32)tslot_n && tslot[g_slot & 15].e) ? ((TexEnt *)tslot[g_slot & 15].e)->icon : 0;
    /* (widescreen 2D draws are narrowed as they are decoded: not from the cache; nor are the button pictures, whose places are noted) */
    if (gc_on && data >= ram && data < ram + ram_size && !(cp_vcd_lo & 0x1FE) && !(gxr_widescreen && proj_raw[6] == 1) && !icon && gc_draw(op, count, data)) return;
    double t0 = nowt();
    int vs = gxr_vertex_size(vat);
    GV *v = pend + pend_n;
    u32 a0 = cp_vat[vat][0];
    if (cp_vcd_lo == 0x2200 && cp_vcd_hi == 1 && (a0 & 0xF) == 9 && ((a0 >> 14) & 7) == 5 && ((a0 >> 21) & 0xF) == 9 && vs == 24) {
        /* the particle format (position: 3 floats, colour: RGBA8, texture coordinate: 2 floats), straight */
        VIn in; draw_vin(&in, 0, 0); u32 idx[7]; pack_idx(&in, idx);
        for (u32 i = 0; i < count; i++) {
            const u8 *q = data + (size_t)i * 24; GV *g = &v[i]; u32 w;
            w = be32(q); memcpy(&g->pos[0], &w, 4); w = be32(q + 4); memcpy(&g->pos[1], &w, 4); w = be32(q + 8); memcpy(&g->pos[2], &w, 4);
            g->nrm[0] = g->nrm[1] = g->nrm[2] = 0;
            g->c0[0] = q[12] * (1.f / 255); g->c0[1] = q[13] * (1.f / 255); g->c0[2] = q[14] * (1.f / 255); g->c0[3] = q[15] * (1.f / 255);
            g->c1[0] = g->c1[1] = g->c1[2] = g->c1[3] = 1;
            memset(g->tex, 0, sizeof g->tex);
            w = be32(q + 16); memcpy(&g->tex[0][0], &w, 4); w = be32(q + 20); memcpy(&g->tex[0][1], &w, 4);
            memcpy(g->idx, idx, sizeof idx);
        }
        hud_narrow(v, count, in.pmidx, NULL);
        if (icon) icon_box(icon, v, count, in.pmidx, NULL);
    } else if (!(cp_vcd_lo & 0x1FF)) {
        /* no per-vertex matrices: the matrix offsets are the same for the whole draw */
        dv_prepare(vat);
        VIn in; u32 idx[7]; int first = 1;
        for (u32 i = 0; i < count; i++) {
            decode_vertex(vat, data + (size_t)i * vs, &in); GV *g = &v[i];
            memcpy(g->pos, in.pos, 12); memcpy(g->nrm, in.nrm, 12); memcpy(g->c0, in.col[0], 16); memcpy(g->c1, in.col[1], 16); memcpy(g->tex, in.tex, 64);
            if (first) { pack_idx(&in, idx); first = 0; }
            memcpy(g->idx, idx, sizeof idx);
        }
        hud_narrow(v, count, cp_matidx_a & 63, NULL);
        if (icon) icon_box(icon, v, count, cp_matidx_a & 63, NULL);
    } else {
        dv_prepare(vat);
        static u8 *pmv; static u32 pmv_cap;
        if (count > pmv_cap) { pmv_cap = count * 2; pmv = realloc(pmv, pmv_cap); }
        for (u32 i = 0; i < count; i++) { VIn in; decode_vertex(vat, data + (size_t)i * vs, &in); pack_vertex(&in, &v[i]); pmv[i] = in.pmidx; }
        hud_narrow(v, count, 0, pmv);
        if (icon) icon_box(icon, v, count, 0, pmv);
    }
    t_xform += nowt() - t0;
    u32 st = pidx_n, *t = gen_tris((u32)prim, count, pend_n, pidx + pidx_n);
    pidx_n = (u32)(t - pidx); pend_n += count; seg_ring(st, pidx_n - st);
}

/* ---------------- BP ---------------- */
static void efb_copy(u32 v);
static u32 mask = 0xFFFFFF;                  /* BP 0xFE: mask for the next write */
void gxr_bp(u32 v)
{
    u8 r = v >> 24; u32 d = v & 0xFFFFFF;
    /* masked write: BP 0xFE sets the mask for the next write */
    if (r == 0xFE) { mask = d; return; }
    u32 nv = (bp[r] & ~mask) | (d & mask);
    int texreg = (r >= 0x80 && r < 0xC0) || r == 0x64 || r == 0x65;
    if (texreg && (nv != bp[r] || r == 0x65)) tex_dirty = 1;
    if (r >= 0x30 && r < 0x40) {}                   /* texture coordinate scales: GL coordinates are normalised already */
    else if (texreg && tm_on && (tev_maps() == 0 || tev_one_map())) {}   /* texture merging: the next draw picks up the new texture */
    else if (nv != bp[r] || r == 0x52 || r == 0x65 || r == 0x45) { fr_why = r; flush_batch(); }
    if (r == 0x00 || (r >= 0x28 && r < 0x30)) tev_maps_ok = 0;
    bp[r] = nv;
    mask = 0xFFFFFF;
    if (r == 0x52) efb_copy(bp[r]);
    else if (r == 0x65) {              /* load a palette into TMEM */
        u32 src = bp[0x64] << 5, tmem = (d & 0x3FF) << 9, cnt = ((d >> 10) & 0x3FF) * 32;
        const u8 *p = ramp(src, cnt);
        if (p && tmem + cnt <= sizeof tmem_tlut) memcpy(tmem_tlut + tmem, p, cnt);
        tex_tlut_changed();
    }
}

static u8 *frame_rgba;
int last_copy[4] = { 0, 0, 640, 480 };
static void efb_copy(u32 v)
{
    gl_dirty = 1;
    u32 tl = bp[0x49], wh = bp[0x4A];
    int x = tl & 0x3FF, y = (tl >> 10) & 0x3FF, w = (wh & 0x3FF) + 1, h = ((wh >> 10) & 0x3FF) + 1;
    u32 dest = bp[0x4B] << 5;
    int to_xfb = (v >> 14) & 1, clear = (v >> 11) & 1;
    if (gxr_skip) return;
    st_copies++;
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    if (to_xfb) {
        st_frames++; cur_frame++; icon_publish();
        last_copy[0] = x; last_copy[1] = y; last_copy[2] = w; last_copy[3] = h;
        int sl = -1, old = 0;
        for (int i = 0; i < XS; i++) { if (xs_addr[i] == (dest & 0x01FFFFFFu)) sl = i; if (xs_when[i] < xs_when[old]) old = i; }
        if (sl < 0) { sl = old; xs_addr[sl] = dest & 0x01FFFFFFu; }
        { static int lg = -1; if (lg < 0) lg = getenv("MOHF_XFBLOG") != NULL; if (lg) fprintf(stderr, "XFB copy %llu -> %08X slot %d clear %d cm0 %03X zm %02X\n", (unsigned long long)cur_frame, dest, sl, clear, bp[0x41] & 0xFFF, bp[0x40] & 0xFF); }
        xs_when[sl] = cur_frame; xs_rect[sl][0] = x; xs_rect[sl][1] = y; xs_rect[sl][2] = w; xs_rect[sl][3] = h; xs_last = sl;
        xfb_fbo = xs_fbo[sl];
        glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, xfb_fbo);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, 0, EFB_W * scale_px, EFB_H * scale_px, 0, 0, EFB_W * scale_px, EFB_H * scale_px, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
        if (gxr_on_frame) gxr_on_frame(w, h);
    } else {
        int half = (v >> 9) & 1;
        tex_from_efb(dest, x, y, w, h, half, (v >> 4) & 15 | ((v >> 3) & 1) << 4);
    }
    if (clear) {
        u32 ar = bp[0x4F], gb = bp[0x50], z = bp[0x51];
        glDisable(GL_SCISSOR_TEST); glEnable(GL_SCISSOR_TEST);
        glScissor(x * scale_px, (EFB_H - y - h) * scale_px, w * scale_px, h * scale_px);
        u32 cm0 = bp[0x41], zm = bp[0x40];
        glColorMask((cm0 & 8) ? 1 : 0, (cm0 & 8) ? 1 : 0, (cm0 & 8) ? 1 : 0, (cm0 & 0x10) ? 1 : 0);
        glDepthMask((zm & 0x10) ? 1 : 0);
        glClearColor(((ar) & 255) / 255.f, ((gb >> 8) & 255) / 255.f, (gb & 255) / 255.f, ((ar >> 8) & 255) / 255.f);
        glClearDepth((z & 0xFFFFFF) / 16777215.0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
    }
}

/* show the copied region of the EFB in the window, letterboxed to 4:3 (or 16:9 when the game is widened) */

/* ---------------- overlay ----------------
 * Textured, coloured quads in the game's 640x480 screen space, drawn over the presented frame (the PC settings
 * screen, host/menu.c). Built on the main thread during a field, drawn and cleared by gxr_present. */
typedef struct { float x, y, u, v; u32 c; } OvV;
static OvV *ovv; static int ov_n, ov_cap; static int ov_run_tex[256], ov_run_first[256], ov_run_n;
static GLuint ov_prog, ov_vao, ov_vbo, ov_tex[32]; static int ov_ntex;
static void ov_init(void)
{
    static const char *vs = "#version 330 core\nlayout(location=0) in vec2 p; layout(location=1) in vec2 uv; layout(location=2) in vec4 c;\n"
        "out vec2 t; out vec4 col; void main() { gl_Position = vec4(p.x / 320.0 - 1.0, 1.0 - p.y / 240.0, 0.0, 1.0); t = uv; col = c; }\n";
    static const char *fs = "#version 330 core\nin vec2 t; in vec4 col; out vec4 o; uniform sampler2D tex; void main() { o = texture(tex, t) * col; }\n";
    ov_prog = glCreateProgram(); glAttachShader(ov_prog, compile(GL_VERTEX_SHADER, vs)); glAttachShader(ov_prog, compile(GL_FRAGMENT_SHADER, fs));
    glBindFragDataLocation(ov_prog, 0, "o"); glLinkProgram(ov_prog);
    glUseProgram(ov_prog); glUniform1i(glGetUniformLocation(ov_prog, "tex"), 0); glUseProgram(0); cur_prog = NULL;
    glGenVertexArrays(1, &ov_vao); glBindVertexArray(ov_vao);
    glGenBuffers(1, &ov_vbo); glBindBuffer(GL_ARRAY_BUFFER, ov_vbo); glBufferData(GL_ARRAY_BUFFER, 1 << 20, NULL, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(OvV), (void *)0);
    glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(OvV), (void *)8);
    glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(OvV), (void *)16);
    gxr_ov_texture(NULL, 0, 0);                    /* makes sure texture 1 (plain) exists */
}
int gxr_ov_texture(const u8 *rgba, int w, int h)      /* RGBA8 image; returns its overlay texture number */
{
    static int white; if (!white) { white = 1; u8 px[4] = { 255, 255, 255, 255 }; gxr_ov_texture(px, 1, 1); }   /* number 1: plain fills */
    if (ov_ntex >= 32 || !rgba) return 1;
    GLuint t; glGenTextures(1, &t); glBindTexture(GL_TEXTURE_2D, t); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    ov_tex[ov_ntex++] = t; return ov_ntex;
}
void gxr_ov_texture_set(int num, const u8 *rgba, int w, int h)   /* new pixels for an overlay texture */
{
    if (num < 2 || num > ov_ntex || !rgba) return;
    glBindTexture(GL_TEXTURE_2D, ov_tex[num - 1]); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}
int gxr_ov_anchor;
void gxr_ov_quad(int tex, float x, float y, float w, float h, float u0, float v0, float u1, float v1, u32 rgba)  /* rgba = 0xRRGGBBAA */
{
    if (tex < 1 || tex > ov_ntex) return;
    /* widescreen: the overlay keeps its shape, narrowed by 3/4 about one anchor for the whole of it (gxr_ov_anchor: the
       centre for the settings screen, so it sits in the middle 4:3 as one piece; the right edge for the corner prompt);
       anything as wide as the screen still covers all of it */
    if (gxr_widescreen && !(x <= 0 && w >= 640)) {
        float a = (float)gxr_ov_anchor, lo = x / 320 - 1, hi = (x + w) / 320 - 1;
        lo = a + (lo - a) * 0.75f; hi = a + (hi - a) * 0.75f; x = (lo + 1) * 320; w = (hi - lo) * 320; }
    if (ov_n + 6 > ov_cap) { ov_cap = ov_cap ? ov_cap * 2 : 4096; ovv = realloc(ovv, (size_t)ov_cap * sizeof(OvV)); }
    if (!ov_run_n || ov_run_tex[ov_run_n - 1] != tex) { if (ov_run_n == 256) return; ov_run_tex[ov_run_n] = tex; ov_run_first[ov_run_n++] = ov_n; }
    u32 c = (rgba >> 24) | ((rgba >> 8) & 0xFF00) | ((rgba << 8) & 0xFF0000) | (rgba << 24);      /* bytes R, G, B, A in memory */
    OvV q[4] = { { x, y, u0, v0, c }, { x + w, y, u1, v0, c }, { x + w, y + h, u1, v1, c }, { x, y + h, u0, v1, c } };
    static const int ix[6] = { 0, 1, 2, 0, 2, 3 };
    for (int i = 0; i < 6; i++) ovv[ov_n++] = q[ix[i]];
}
int gxr_ov_pending(void) { return ov_n; }
/* draw the quads into the bound draw framebuffer, the game image being at (dx, dy, dw, dh) of it */
static void ov_draw(int dx, int dy, int dw, int dh)
{
    if (!ov_n) return;
    if (!ov_prog) ov_init();
    glViewport(dx, dy, dw, dh); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDepthMask(GL_FALSE);
    glEnable(GL_BLEND); glBlendEquation(GL_FUNC_ADD); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glColorMask(1, 1, 1, 1);
    glUseProgram(ov_prog); cur_prog = NULL;
    glBindVertexArray(ov_vao); glBindBuffer(GL_ARRAY_BUFFER, ov_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)ov_n * (GLsizeiptr)sizeof(OvV), ovv, GL_STREAM_DRAW);
    glActiveTexture(GL_TEXTURE0);
    for (int r = 0; r < ov_run_n; r++) {
        int end = r + 1 < ov_run_n ? ov_run_first[r + 1] : ov_n;
        glBindTexture(GL_TEXTURE_2D, ov_tex[ov_run_tex[r] - 1]);
        glDrawArrays(GL_TRIANGLES, ov_run_first[r], end - ov_run_first[r]);
    }
    gl_dirty = 1;
}
static void ov_clear(void) { ov_n = 0; ov_run_n = 0; }
/* headless tests: the overlay drawn into the EFB just before it is read for a frame dump */
void gxr_ov_into_frame(void)
{
    if (!ov_n) return;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, efb_fbo);
    ov_draw(0, (EFB_H - 480) * scale_px, 640 * scale_px, 480 * scale_px);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo); ov_clear();
}
/* the internal resolution, changed while running (the settings screen) */
void gxr_set_scale(int sc)
{
    if (sc < 1 || sc > 6 || sc == scale_px) return;
    flush_batch(); scale_px = sc;
    glBindTexture(GL_TEXTURE_2D, efb_col); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * sc, EFB_H * sc, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindTexture(GL_TEXTURE_2D, efb_depth); glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, EFB_W * sc, EFB_H * sc, 0, GL_DEPTH_COMPONENT, GL_FLOAT, NULL);
    for (int i = 0; i < XS; i++) { glBindTexture(GL_TEXTURE_2D, xs_tex[i]); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * sc, EFB_H * sc, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL); }
    glBindTexture(GL_TEXTURE_2D, disp_tex); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, EFB_W * sc, EFB_H * sc, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    for (int i = 0; i < n_tcache; i++) if (tcache[i].efb) tcache[i].hash = 0;     /* EFB copies are made again at the new size */
    disp_frame = 0; gl_dirty = 1;
}
int gxr_get_scale(void) { return scale_px; }

/* The game points the video interface at a finished frame (VI frame buffer registers, written in its retrace
 * handler once the frame is complete). Take the copy at that address then; mid-frame copies made later
 * (the game copies a half-drawn frame to clear depth before drawing the gun) are not shown. */
void gxr_commit(u32 vi_addr)
{
    if (gxr_skip) return;
    int sl = -1;
    for (int i = 0; i < XS; i++) if (xs_addr[i] == (vi_addr & 0x01FFFFFFu) && xs_when[i]) sl = i;
    { static int lg = -1; if (lg < 0) lg = getenv("MOHF_XFBLOG") != NULL; if (lg) fprintf(stderr, "commit %08X slot %d (copy %llu)\n", vi_addr, sl, (unsigned long long)cur_frame); }
    if (sl < 0) return;
    gl_dirty = 1;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, xs_fbo[sl]); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, disp_fbo);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, EFB_W * scale_px, EFB_H * scale_px, 0, 0, EFB_W * scale_px, EFB_H * scale_px, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    memcpy(disp_rect, xs_rect[sl], sizeof disp_rect); disp_frame = cur_frame;
}
char gxr_capture_path[300];
void gxr_present(u32 vi_addr, int ww, int wh, int wide)
{
    gl_dirty = 1;
    int sl = xs_last;
    for (int i = 0; i < XS; i++) if (xs_addr[i] == (vi_addr & 0x01FFFFFFu) && xs_when[i]) sl = i;
    int sx = (int)xs_rect[sl][0], sy = (int)xs_rect[sl][1], sw = (int)xs_rect[sl][2], sh = (int)xs_rect[sl][3];
    xfb_fbo = xs_fbo[sl];
    /* a committed frame, unless the game has stopped committing (then the latest copy); ~0: the latest copy (uncapped
       frames are shown as they are copied, main.c host_uncap_frame) */
    if (vi_addr != 0xFFFFFFFFu && disp_frame && cur_frame - disp_frame < 30) { xfb_fbo = disp_fbo; sx = (int)disp_rect[0]; sy = (int)disp_rect[1]; sw = (int)disp_rect[2]; sh = (int)disp_rect[3]; }
    if (!sw || !sh) { sw = 640; sh = 480; }
    float aspect = wide ? 16.f / 9.f : 4.f / 3.f;
    int dw = ww, dh = (int)(ww / aspect); if (dh > wh) { dh = wh; dw = (int)(wh * aspect); }
    int dx = (ww - dw) / 2, dy = (wh - dh) / 2;
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glColorMask(1, 1, 1, 1);
    glViewport(0, 0, ww, wh); glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, xfb_fbo);
    glBlitFramebuffer(sx * scale_px, (EFB_H - sy - sh) * scale_px, (sx + sw) * scale_px, (EFB_H - sy) * scale_px,
                      dx, dy, dx + dw, dy + dh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    /* the overlay over the game image (its 640x480 space stretched over the picture) */
    if (ov_n) { glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0); ov_draw(dx, dy, dw, dh); ov_clear(); }
    if (gxr_capture_path[0]) {   /* a picture of the window exactly as shown (tests: MOHF_SHOTS) */
        static u8 *px; static size_t cap; size_t need = (size_t)ww * wh * 4; if (need > cap) { free(px); px = malloc(need); cap = need; }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0); glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, ww, wh, GL_RGBA, GL_UNSIGNED_BYTE, px);
        FILE *f = fopen(gxr_capture_path, "wb");
        if (f) {
            u32 W = (u32)ww, H = (u32)wh, rs = (W * 3 + 3) & ~3u, sz = 54 + rs * H;
            u8 hd[54] = { 'B', 'M', (u8)sz, (u8)(sz >> 8), (u8)(sz >> 16), (u8)(sz >> 24), 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0,
                          (u8)W, (u8)(W >> 8), (u8)(W >> 16), 0, (u8)H, (u8)(H >> 8), (u8)(H >> 16), 0, 1, 0, 24, 0 };
            fwrite(hd, 1, 54, f); u8 *row = calloc(rs, 1);
            for (u32 y = 0; y < H; y++) { const u8 *q = px + (size_t)y * W * 4; for (u32 x = 0; x < W; x++) { row[3 * x] = q[4 * x + 2]; row[3 * x + 1] = q[4 * x + 1]; row[3 * x + 2] = q[4 * x]; } fwrite(row, 1, rs, f); }
            free(row); fclose(f);
        }
        gxr_capture_path[0] = 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
}

/* the last XFB copy, scaled down to 640x528 (every scale_px-th pixel), bottom-up rows */
void gxr_read_xfb(u8 *rgba)
{
    static u8 *big; int W = EFB_W * scale_px, H = EFB_H * scale_px;
    if (!big) big = malloc((size_t)W * H * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, disp_frame ? disp_fbo : xfb_fbo); glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, big);
    for (int y = 0; y < EFB_H; y++) for (int x = 0; x < EFB_W; x++)
        memcpy(rgba + ((size_t)y * EFB_W + x) * 4, big + (((size_t)y * scale_px) * W + (size_t)x * scale_px) * 4, 4);
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo); gl_dirty = 1;
}
void gxr_read_efb(u8 *rgba, int w, int h)
{
    glBindFramebuffer(GL_FRAMEBUFFER, efb_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    (void)frame_rgba;
}

/* save states: the GX registers (the batch is drawn first); on load every cache that depends on RAM or on the
 * registers is invalidated: textures (except EFB copies) are checked again, cached geometry is rebuilt */
void gxr_state(void (*io)(void *, size_t), int save)
{
    flush_batch();
    io(&cp_vcd_lo, 4); io(&cp_vcd_hi, 4); io(&cp_matidx_a, 4); io(&cp_matidx_b, 4); io(cp_vat, sizeof cp_vat); io(cp_base, sizeof cp_base); io(cp_stride, sizeof cp_stride);
    io(bp, sizeof bp); io(xf_reg, sizeof xf_reg); io(proj_raw, sizeof proj_raw); io(xf_mem, sizeof xf_mem); io(tmem_tlut, sizeof tmem_tlut);
    io(tev_konst, sizeof tev_konst); io(tev_reg, sizeof tev_reg); io(&mask, 4); io(last_copy, sizeof last_copy);
    if (save) return;
    mat_epoch++; st_epoch++; lt_epoch++; gl_dirty = 1; tex_dirty = 1; tev_maps_ok = 0; xf_dirty_lo = 0; xf_dirty_hi = 0x1000; xf_reg_dirty = 1;
    for (int i = 0; i < 8; i++) rvs_cache[i] = -1;
    for (int i = 0; i < n_tcache; i++) if (!tcache[i].efb) { tcache[i].hash = 0; tcache[i].frame_checked = 0; }
    tex_tlut_changed();
    if (gc_on) gc_gen++;
}
void gxr_stats(char *out, int n)
{
    for (int k = 0; k < 14; k++) { int b = 0; for (int i = 1; i < 600; i++) if (fr_cnt[i] > fr_cnt[b]) b = i; if (!fr_cnt[b]) break;
        fprintf(stderr, "flush %s %X: %lu\n", b < 256 ? "BP" : b < 300 ? "XFmem" : b < 598 ? "XFreg" : "other", b < 256 ? b : b < 300 ? (b - 256) << 8 : b < 598 ? b - 300 : b, fr_cnt[b]); fr_cnt[b] = 0; }
    fprintf(stderr, "geometry cache: %llu draws from the cache (%llu vertices), %llu built, %llu left to decoding\n", gc_hit, gc_hitv, gc_built, gc_skip);
    fprintf(stderr, "renderer time: transform %.1fs, state %.1fs, shader %.1fs, textures %.1fs, gl %.1fs\n", t_xform, t_state, t_shader, t_tex, t_gl);
    snprintf(out, n, "%llu frames, %llu draws, %llu tris, %llu shaders, %llu textures, %llu copies",
             (unsigned long long)st_frames, (unsigned long long)st_draws, (unsigned long long)st_tris,
             (unsigned long long)st_shaders, (unsigned long long)st_textures, (unsigned long long)st_copies);
}
