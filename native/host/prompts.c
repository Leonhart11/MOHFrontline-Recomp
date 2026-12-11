/* PC button prompts in the game's own menus.
 *
 * The game shows GameCube buttons as small textures (the green A, the red B, the X and Y kidney buttons and the
 * D-pad, from DATA/SHELL/shell.viv and the levels' copies of the same pictures). The renderer asks prompts_match()
 * about every texture it decodes; the ones that are these button pictures are drawn with a picture made here
 * instead, for the device used last: keyboard keys, or the buttons of the controller in use (Xbox, PlayStation,
 * Nintendo or another pad), following the player's own bindings. When the device or a binding changes, the
 * version number changes and the renderer uploads the new pictures (prompts_version / prompts_rgba).
 *
 * The pictures are drawn in software: shapes with smooth edges, and text with Windows' own fonts (GDI) or, on
 * Linux test builds, with the game's prompt font. MOHF_PROMPTS=gc keeps the GameCube pictures; on Linux
 * MOHF_PROMPTS=kbm|xbox|ps|nin picks the style to show (tests). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "input.h"
#include "prompts.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32;

const char *host_disc_root(void);

/* ---------------- which textures are the button pictures ---------------- */
typedef struct { const char *file; int kind; int w, h; u8 head[64]; int ok; } Sig;
static Sig sigs[] = {
    { "X_button.gsh", PK_A }, { "Tri_button.gsh", PK_B }, { "Cir_button.gsh", PK_X }, { "Squ_button.gsh", PK_Y },
    { "DPad_blank.gsh", PK_DPAD }, { "DPad_Up.gsh", PK_DUP }, { "DPad_Down.gsh", PK_DDOWN },
    { "DPad_Left.gsh", PK_DLEFT }, { "DPad_Right.gsh", PK_DRIGHT },
    { "DPad_UpHL.gsh", PK_HUP }, { "DPad_DownHL.gsh", PK_HDOWN }, { "DPad_LeftHL.gsh", PK_HLEFT }, { "DPad_RightHL.gsh", PK_HRIGHT },
};
#define N_SIGS ((int)(sizeof sigs / sizeof sigs[0]))
static int g_loaded, g_off;
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static u16 be16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static const u8 *viv_find(const u8 *v, u32 n, const char *name, u32 *size)
{
    if (n < 6 || v[0] != 0xC0 || v[1] != 0xFB) return NULL;
    u32 cnt = be16(v + 4), p = 6;
    for (u32 i = 0; i < cnt && p + 7 < n; i++) {
        u32 off = (u32)v[p] << 16 | v[p + 1] << 8 | v[p + 2], sz = (u32)v[p + 3] << 16 | v[p + 4] << 8 | v[p + 5]; p += 6;
        const char *nm = (const char *)v + p; size_t l = strnlen(nm, n - p); p += (u32)l + 1;
        if (!strcmp(nm, name) && off + sz <= n) { *size = sz; return v + off; }
    }
    return NULL;
}
/* the game's prompt font (Linux test builds draw text with it) */
static u8 *f_alpha; static int f_w, f_h, f_n; static struct { int code, w, h, x, y, adv, xo, yo; } f_g[256];
static void font_read(const u8 *b, u32 n)
{
    if (n < 0x40 || memcmp(b, "FNTG", 4)) return;
    u32 goff = be32(b + 0x14), koff = be32(b + 0x18), toff = be32(b + 0x1C);
    if (goff >= n || koff > n || toff + 16 > n || koff < goff) return;
    for (u32 p = goff; p + 12 <= koff && f_n < 256; p += 12) {
        f_g[f_n].code = be16(b + p); f_g[f_n].w = b[p + 2]; f_g[f_n].h = b[p + 3]; f_g[f_n].x = be16(b + p + 4); f_g[f_n].y = be16(b + p + 6);
        f_g[f_n].adv = b[p + 8]; f_g[f_n].xo = (signed char)b[p + 9]; f_g[f_n].yo = (signed char)b[p + 10]; f_n++;
    }
    const u8 *t = b + toff; int w = be16(t + 4), h = be16(t + 6);
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024 || toff + 16 + (u32)(w * h / 2) > n) return;
    f_alpha = calloc((size_t)w * h, 1); f_w = w; f_h = h; const u8 *d = t + 16;
    for (int by = 0; by < h; by += 8) for (int bx = 0; bx < w; bx += 8)
        for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x += 2) {
            u8 v = *d++;
            for (int k = 0; k < 2; k++) { int px = bx + x + k, py = by + y; if (px < w && py < h) f_alpha[py * w + px] = (u8)((k ? v & 15 : v >> 4) * 17); }
        }
}
static void load(void)
{
    if (g_loaded) return; g_loaded = 1;
    const char *e = getenv("MOHF_PROMPTS"); if (e && !strcmp(e, "gc")) { g_off = 1; return; }
    char p[1300]; snprintf(p, sizeof p, "%s/files/DATA/SHELL/shell.viv", host_disc_root());
    FILE *f = fopen(p, "rb"); if (!f) { fprintf(stderr, "prompts: no %s\n", p); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *v = malloc((size_t)n);
    if (v && fread(v, 1, (size_t)n, f) == (size_t)n) {
        for (int i = 0; i < N_SIGS; i++) {
            u32 sz; const u8 *g = viv_find(v, (u32)n, sigs[i].file, &sz);
            if (!g || sz < 0x40 || memcmp(g, "SHPG", 4)) continue;
            u32 off = be32(g + 20);                   /* the first (only) picture: a 16-byte header, then the texels */
            if (off + 16 + 64 > sz || g[off] != 30) continue;
            sigs[i].w = be16(g + off + 4); sigs[i].h = be16(g + off + 6);
            memcpy(sigs[i].head, g + off + 16, 64); sigs[i].ok = 1;
        }
        u32 sz; const u8 *fn = viv_find(v, (u32)n, "Arial10_aliased_4bit_WesternEurope.gfn", &sz); if (fn) font_read(fn, sz);
    }
    free(v); fclose(f);
}
int prompts_match(const u8 *src, int n, int fmt, int w, int h)
{
    load();
    if (g_off || fmt != 14 || n < 64 || w > 64 || h > 64) return 0;
    for (int i = 0; i < N_SIGS; i++) if (sigs[i].ok && sigs[i].w == w && sigs[i].h == h && !memcmp(src, sigs[i].head, 64)) return sigs[i].kind;
    return 0;
}

/* ---------------- the style to show ---------------- */
static PromptInfo g_pi; static volatile int g_ver = 1;
static int pi_same(const PromptInfo *a, const PromptInfo *b) { return !memcmp(a, b, sizeof *a); }
void prompts_set(const PromptInfo *pi)          /* from the input code, each poll */
{
    if (pi_same(pi, &g_pi)) return;
    g_pi = *pi; g_ver++;
}
int prompts_version(void)
{
#ifndef _WIN32
    static int init; if (!init) { init = 1; const char *e = getenv("MOHF_PROMPTS"); PromptInfo pi; memset(&pi, 0, sizeof pi);
        pi.style = !e ? PS_KEYS : !strcmp(e, "xbox") ? PS_XBOX : !strcmp(e, "ps") ? PS_SONY : !strcmp(e, "nin") ? PS_NINTENDO : !strcmp(e, "pad") ? PS_GENERIC : PS_KEYS;
        for (int i = 0; i < 4; i++) { pi.ph[i] = pi.style == PS_NINTENDO ? (int[]){ 2, 1, 4, 3 }[i] : i + 1; }
        snprintf(pi.key[0], sizeof pi.key[0], "Enter"); snprintf(pi.key[1], sizeof pi.key[1], "Esc"); snprintf(pi.key[2], sizeof pi.key[2], "C"); snprintf(pi.key[3], sizeof pi.key[3], "Space");
        prompts_set(&pi); }
#endif
    return g_off ? 0 : g_ver;
}
void prompts_get(PromptInfo *pi) { *pi = g_pi; }

/* ---------------- drawing ---------------- */
#define S 64                                       /* the pictures' size: 64x64 */
typedef struct { float r, g, b, a; } C4;
static float cv[S * S][4];                        /* premultiplied colour */
static C4 rgb(u32 c) { C4 k = { ((c >> 16) & 255) / 255.f, ((c >> 8) & 255) / 255.f, (c & 255) / 255.f, 1 }; return k; }
static C4 rgba(u32 c, float a) { C4 k = rgb(c); k.a = a; return k; }
static void blend(int x, int y, C4 c, float cov)
{
    if (x < 0 || y < 0 || x >= S || y >= S || cov <= 0) return;
    float a = c.a * (cov > 1 ? 1 : cov), *p = cv[y * S + x];
    p[0] = c.r * a + p[0] * (1 - a); p[1] = c.g * a + p[1] * (1 - a); p[2] = c.b * a + p[2] * (1 - a); p[3] = a + p[3] * (1 - a);
}
static float clampf(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
/* signed distance shapes, coverage from the distance (about one pixel of smoothing) */
static float sd_rrect(float px, float py, float x0, float y0, float x1, float y1, float r)
{
    float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hx = (x1 - x0) / 2 - r, hy = (y1 - y0) / 2 - r;
    float dx = fabsf(px - cx) - hx, dy = fabsf(py - cy) - hy;
    float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0;
    return sqrtf(ox * ox + oy * oy) + (dx > dy ? (dx < 0 ? dx : 0) : (dy < 0 ? dy : 0)) - r;
}
static void fill_rrect(float x0, float y0, float x1, float y1, float r, C4 c)
{
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) blend(x, y, c, clampf(0.5f - sd_rrect(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r)));
}
static void fill_circle(float cx, float cy, float r, C4 c) { fill_rrect(cx - r, cy - r, cx + r, cy + r, r, c); }
static void ring(float cx, float cy, float r, float t, C4 c)
{
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        float d = sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
        blend(x, y, c, clampf(0.5f - (fabsf(d - r) - t / 2)));
    }
}
static float sd_seg(float px, float py, float ax, float ay, float bx, float by)
{
    float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay, t = (wx * vx + wy * vy) / (vx * vx + vy * vy);
    t = t < 0 ? 0 : t > 1 ? 1 : t; float dx = wx - t * vx, dy = wy - t * vy; return sqrtf(dx * dx + dy * dy);
}
static void line(float ax, float ay, float bx, float by, float t, C4 c)
{
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) blend(x, y, c, clampf(0.5f - (sd_seg(x + 0.5f, y + 0.5f, ax, ay, bx, by) - t / 2)));
}
static void tri_outline(float cx, float cy, float r, float t, C4 c)   /* pointing up */
{
    float ax = cx, ay = cy - r, bx = cx + r * 0.866f, by = cy + r * 0.5f, dx = cx - r * 0.866f, dy = cy + r * 0.5f;
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        float px = x + 0.5f, py = y + 0.5f, d = sd_seg(px, py, ax, ay, bx, by), e = sd_seg(px, py, bx, by, dx, dy), f = sd_seg(px, py, dx, dy, ax, ay);
        if (e < d) d = e; if (f < d) d = f; blend(x, y, c, clampf(0.5f - (d - t / 2)));
    }
}
static void tri_fill(float ax, float ay, float bx, float by, float dx, float dy, C4 c)
{
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        float px = x + 0.5f, py = y + 0.5f;
        float e0 = (bx - ax) * (py - ay) - (by - ay) * (px - ax), e1 = (dx - bx) * (py - by) - (dy - by) * (px - bx), e2 = (ax - dx) * (py - dy) - (ay - dy) * (px - dx);
        float l0 = sqrtf((bx - ax) * (bx - ax) + (by - ay) * (by - ay)), l1 = sqrtf((dx - bx) * (dx - bx) + (dy - by) * (dy - by)), l2 = sqrtf((ax - dx) * (ax - dx) + (ay - dy) * (ay - dy));
        float s = (e0 + e1 + e2) > 0 ? 1 : -1, m = s * e0 / l0; if (s * e1 / l1 < m) m = s * e1 / l1; if (s * e2 / l2 < m) m = s * e2 / l2;
        blend(x, y, c, clampf(m + 0.5f));
    }
}

/* text: centred in the box, scaled down to fit its width */
static void text(const char *s, float cx, float cy, float h, float maxw, C4 c, int bold)
{
    if (!s || !*s) return;
#ifdef _WIN32
    (void)bold;
    int H = (int)(h * 1.45f + 0.5f); if (H < 6) H = 6;
    HDC dc = CreateCompatibleDC(NULL);
    HFONT fo = CreateFontA(-H, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, VARIABLE_PITCH | FF_SWISS, "Arial");
    HGDIOBJ old = SelectObject(dc, fo);
    SIZE sz; GetTextExtentPoint32A(dc, s, (int)strlen(s), &sz);
    int bw = sz.cx + 4, bh = sz.cy + 4;
    BITMAPINFO bi; memset(&bi, 0, sizeof bi); bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = bw; bi.bmiHeader.biHeight = -bh;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL; HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (bm && bits) {
        HGDIOBJ ob = SelectObject(dc, bm); memset(bits, 0, (size_t)bw * bh * 4);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255)); TextOutA(dc, 2, 2, s, (int)strlen(s));
        GdiFlush();
        /* the ink's real height (caps): fit the box */
        int y0 = bh, y1 = -1; const u8 *px = bits;
        for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++) if (px[(y * bw + x) * 4 + 1] > 40) { if (y < y0) y0 = y; if (y > y1) y1 = y; }
        if (y1 >= y0) {
            float sc = h / (float)(y1 - y0 + 1); if (sz.cx * sc > maxw) sc = maxw / sz.cx;
            float ox = cx - (bw * sc) / 2, oy = cy - ((y0 + y1 + 1) / 2.f) * sc;
            for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {     /* sample the bitmap (box filter over the footprint) */
                float sx0 = (x - ox) / sc, sy0 = (y - oy) / sc, sx1 = (x + 1 - ox) / sc, sy1 = (y + 1 - oy) / sc, acc = 0, cnt = 0;
                for (float yy = sy0; yy < sy1; yy += (sy1 - sy0) / 3) for (float xx = sx0; xx < sx1; xx += (sx1 - sx0) / 3) {
                    int ix = (int)xx, iy = (int)yy; cnt++;
                    if (ix >= 0 && iy >= 0 && ix < bw && iy < bh) acc += px[(iy * bw + ix) * 4 + 1] / 255.f;
                }
                if (cnt) blend(x, y, c, acc / cnt);
            }
        }
        SelectObject(dc, ob); DeleteObject(bm);
    }
    SelectObject(dc, old); DeleteObject(fo); DeleteDC(dc);
#else
    if (!f_alpha) return;
    float w = 0; int top = 99, bot = -99;
    for (const char *q = s; *q; q++) for (int i = 0; i < f_n; i++) if (f_g[i].code == (u8)*q) { w += f_g[i].adv; if (f_g[i].yo < top) top = f_g[i].yo; if (f_g[i].yo + f_g[i].h > bot) bot = f_g[i].yo + f_g[i].h; break; }
    if (w <= 0 || bot <= top) return;
    float sc = h / (float)(bot - top); if (w * sc > maxw) sc = maxw / w;
    float x = cx - w * sc / 2, oy = cy - (top + bot) / 2.f * sc;
    for (const char *q = s; *q; q++) {
        int gi = -1; for (int i = 0; i < f_n; i++) if (f_g[i].code == (u8)*q) { gi = i; break; }
        if (gi < 0) continue;
        for (int y = 0; y < S; y++) for (int xx = 0; xx < S; xx++) {
            float gx = (xx + 0.5f - x) / sc - f_g[gi].xo, gy = (y + 0.5f - oy) / sc - f_g[gi].yo;
            if (gx < 0 || gy < 0 || gx >= f_g[gi].w || gy >= f_g[gi].h) continue;
            int ix = f_g[gi].x + (int)gx, iy = f_g[gi].y + (int)gy;
            float a = f_alpha[iy * f_w + ix] / 255.f; if (bold) a = clampf(a * 1.6f);
            blend(xx, y, c, a);
        }
        x += f_g[gi].adv * sc;
    }
#endif
}

/* ---------------- the pictures ---------------- */
enum { PH_SOUTH = 1, PH_EAST, PH_WEST, PH_NORTH, PH_L1, PH_R1, PH_L2, PH_R2, PH_SELECT, PH_START, PH_L3, PH_R3 };
static void face_xbox(int ph)
{
    static const u32 col[5] = { 0, 0x4CAF32, 0xE0412F, 0x2A77DD, 0xF0B214 };
    static const char *const lt[5] = { "", "A", "B", "X", "Y" };
    fill_circle(32, 33.5f, 29, rgba(0x000000, 0.45f));                 /* shadow */
    fill_circle(32, 32, 29, rgb(col[ph]));
    fill_circle(32, 24, 22, rgba(0xFFFFFF, 0.16f));                    /* gloss */
    ring(32, 32, 28, 2.2f, rgba(0x000000, 0.35f));
    text(lt[ph], 32, 33, 30, 44, rgba(0x000000, 0.35f), 1);
    text(lt[ph], 32, 32, 30, 44, rgb(0xFFFFFF), 1);
}
static void face_sony(int ph)
{
    fill_circle(32, 33.5f, 29, rgba(0x000000, 0.45f));
    fill_circle(32, 32, 29, rgb(0x26272B));
    ring(32, 32, 28, 2.2f, rgba(0x9A9AA0, 0.9f));
    if (ph == PH_SOUTH) { C4 c = rgb(0x8FB4F0); line(20, 20, 44, 44, 5, c); line(44, 20, 20, 44, 5, c); }
    else if (ph == PH_EAST) ring(32, 32, 13, 5, rgb(0xF0606E));
    else if (ph == PH_WEST) { C4 c = rgb(0xE59AD6); line(20, 20, 44, 20, 5, c); line(44, 20, 44, 44, 5, c); line(44, 44, 20, 44, 5, c); line(20, 44, 20, 20, 5, c); }
    else tri_outline(32, 35, 15, 5, rgb(0x46CDA6));
}
static void face_letter(const char *l, u32 disc, u32 fg)
{
    fill_circle(32, 33.5f, 29, rgba(0x000000, 0.45f));
    fill_circle(32, 32, 29, rgb(disc));
    ring(32, 32, 28, 2.2f, rgba(0xFFFFFF, 0.35f));
    text(l, 32, 32, 28, 46, rgb(fg), 1);
}
static void pill(const char *l)                    /* shoulders, triggers, sticks, Start/Select */
{
    fill_rrect(3, 12.5f, 61, 54.5f, 12, rgba(0x000000, 0.45f));
    fill_rrect(3, 11, 61, 53, 12, rgb(0x2E2F33));
    fill_rrect(5, 13, 59, 30, 10, rgba(0xFFFFFF, 0.12f));
    text(l, 32, 32, 20, 50, rgb(0xFFFFFF), 1);
}
static void keycap(float x0, float y0, float x1, float y1, const char *l, float th, int lit)
{
    float r = (x1 - x0) * 0.16f; if (r > 7) r = 7;
    fill_rrect(x0, y0 + 2, x1, y1 + 2, r, rgba(0x000000, 0.5f));
    fill_rrect(x0, y0, x1, y1, r, rgb(lit ? 0xFFFFFF : 0xB9BCC2));
    fill_rrect(x0 + 2.5f, y0 + 1.5f, x1 - 2.5f, y1 - 4.5f, r * 0.8f, rgb(lit ? 0xFFFFFF : 0xE9EAEC));
    if (l) text(l, (x0 + x1) / 2, (y0 + y1) / 2 - 1.5f, th, (x1 - x0) - 9, rgb(0x1C1C1C), 1);
}
static void arrow(float cx, float cy, float s, int dir, C4 c)   /* 0 up 1 down 2 left 3 right */
{
    float ax[4][6] = { { 0, -1, 1, 0.8f, -1, 0.8f }, { 0, 1, -1, -0.8f, 1, -0.8f }, { -1, 0, 0.8f, -1, 0.8f, 1 }, { 1, 0, -0.8f, 1, -0.8f, -1 } };
    float *a = ax[dir];
    tri_fill(cx + a[0] * s, cy + a[1] * s, cx + a[2] * s, cy + a[3] * s, cx + a[4] * s, cy + a[5] * s, c);
}
static void keys_dpad(int lit)                     /* the arrow keys, as an inverted T */
{
    const float k = 19, g = 2, x0 = 32 - 1.5f * k - g, y0 = 32 - k - g / 2 + 1;
    keycap(x0 + k + g, y0, x0 + 2 * k + g, y0 + k, NULL, 0, lit == 1);
    keycap(x0, y0 + k + g, x0 + k, y0 + 2 * k + g, NULL, 0, lit == 3);
    keycap(x0 + k + g, y0 + k + g, x0 + 2 * k + g, y0 + 2 * k + g, NULL, 0, lit == 2);
    keycap(x0 + 2 * k + 2 * g, y0 + k + g, x0 + 3 * k + 2 * g, y0 + 2 * k + g, NULL, 0, lit == 4);
    C4 c = rgb(0x1C1C1C);
    arrow(x0 + 1.5f * k + g, y0 + k / 2 - 1, 4.5f, 0, c); arrow(x0 + k / 2, y0 + 1.5f * k + g - 1, 4.5f, 2, c);
    arrow(x0 + 1.5f * k + g, y0 + 1.5f * k + g - 1, 4.5f, 1, c); arrow(x0 + 2.5f * k + 2 * g, y0 + 1.5f * k + g - 1, 4.5f, 3, c);
}
static void pad_dpad(int lit)                      /* a controller's D-pad; lit: the direction shown pressed (1 up 2 down 3 left 4 right) */
{
    const float a = 11, l = 29;
    fill_rrect(32 - a, 32 - l + 1.5f, 32 + a, 32 + l + 1.5f, 4, rgba(0x000000, 0.45f));
    fill_rrect(32 - l, 32 - a + 1.5f, 32 + l, 32 + a + 1.5f, 4, rgba(0x000000, 0.45f));
    fill_rrect(32 - a, 32 - l, 32 + a, 32 + l, 4, rgb(0x2E2F33));
    fill_rrect(32 - l, 32 - a, 32 + l, 32 + a, 4, rgb(0x2E2F33));
    fill_circle(32, 32, 6, rgba(0x000000, 0.35f));
    C4 on = rgb(0xFFFFFF), off = rgb(0x8E9096);
    arrow(32, 32 - l + 9, 5, 0, lit == 1 ? on : off); arrow(32, 32 + l - 9, 5, 1, lit == 2 ? on : off);
    arrow(32 - l + 9, 32, 5, 2, lit == 3 ? on : off); arrow(32 + l - 9, 32, 5, 3, lit == 4 ? on : off);
}
static void controller_button(const PromptInfo *pi, int i)
{
    int ph = pi->ph[i];
    if (ph >= PH_SOUTH && ph <= PH_NORTH) {
        if (pi->style == PS_XBOX) face_xbox(ph);
        else if (pi->style == PS_SONY) face_sony(ph);
        else if (pi->style == PS_NINTENDO) { static const char *const n[5] = { "", "B", "A", "Y", "X" }; face_letter(n[ph], 0x3A3B40, 0xFFFFFF); }
        else { static const char *const n[5] = { "", "1", "2", "3", "4" }; face_letter(n[ph], 0x4A4B50, 0xFFFFFF); }
    } else pill(pi->pad[i]);
}
static void draw_kind(const PromptInfo *pi, int kind)
{
    memset(cv, 0, sizeof cv);
    int dir = kind == PK_DUP ? 1 : kind == PK_DDOWN ? 2 : kind == PK_DLEFT ? 3 : kind == PK_DRIGHT ? 4 : 0;
    if (kind >= PK_HUP) {                          /* a lit arrow over the D-pad: on a controller's pad, a white arrow; the keys show none */
        if (pi->style == PS_KEYS) return;
        int d = kind - PK_HUP; arrow(32, 32, 26, d, rgba(0x000000, 0.6f)); arrow(32, 32, 20, d, rgb(0xFFFFFF));
        return;
    }
    if (pi->style == PS_KEYS) {
        if (kind >= PK_DPAD) { keys_dpad(dir); return; }
        const char *l = pi->key[kind - PK_A];
        float w = strlen(l) <= 1 ? 50 : strlen(l) <= 3 ? 58 : 62;
        keycap(32 - w / 2, 9, 32 + w / 2, 53, l, strlen(l) <= 1 ? 22 : 15, 0);
        return;
    }
    if (kind >= PK_DPAD) { pad_dpad(dir); return; }
    controller_button(pi, kind - PK_A);
}
/* the picture for one kind of button in the style shown now: 64x64 RGBA (straight alpha) */
const u8 *prompts_rgba(int kind, int *w, int *h)
{
    static u8 out[PK_N][S * S * 4]; static int made[PK_N];
    int ver = prompts_version();
    if (kind <= 0 || kind >= PK_N) return NULL;
    if (made[kind] != ver) {
        PromptInfo pi = g_pi;
        draw_kind(&pi, kind);
        for (int i = 0; i < S * S; i++) {
            float a = cv[i][3]; u8 *o = out[kind] + i * 4;
            if (a > 0.0001f) { o[0] = (u8)(clampf(cv[i][0] / a) * 255 + 0.5f); o[1] = (u8)(clampf(cv[i][1] / a) * 255 + 0.5f); o[2] = (u8)(clampf(cv[i][2] / a) * 255 + 0.5f); }
            else o[0] = o[1] = o[2] = 0;
            o[3] = (u8)(clampf(a) * 255 + 0.5f);
        }
        made[kind] = ver;
    }
    *w = S; *h = S;
    return out[kind];
}
