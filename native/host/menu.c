/* The PC settings screen: an in-game menu in the style of the game's own screens (its Garamond menu font and
 * small prompt font, read from the disc's DATA/SHELL/shell.viv; a dark backdrop, a yellow title, white
 * selected and grey other rows, button prompts at the bottom). Drawn as an overlay by the renderer (gxr_ov_*)
 * while the game keeps running underneath; the game gets a neutral pad while it is open.
 *
 * Settings apply at once where they can and are kept in launcher.ini (and GFX.ini for widescreen), the files
 * the launcher reads, so the launcher and the next start agree with what was chosen here. */
#include "host.h"
#include "plat.h"
#include "../gx/gxr.h"
#include "input.h"
#include "prompts.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#ifdef _WIN32
#include <windows.h>
#endif

const char *host_disc_root(void);
extern int g_state_slot;

/* ---- the kit's live settings (kit/module-src/mod: mouse, field of view, widescreen, crosshair) ---- */
#ifdef _WIN32
float mohf_get_sens(void); void mohf_set_sens(float deg);
float mohf_get_zoom(void); void mohf_set_zoom(float z);
int mohf_get_invert_x(void); int mohf_get_invert_y(void); void mohf_set_invert(int x, int y);
int mohf_get_wheel(void); void mohf_set_wheel(int on);
double mohf_fov(void); int mohf_widescreen(void); int mohf_widescreen_setting(void); int mohf_crosshair(void);
void mohf_set_fov(double f); void mohf_set_widescreen(int on); void mohf_set_crosshair(int on);
extern int g_volume;
#else
static float l_sens = 0.2f, l_zoom = 0.5f; static int l_ix, l_iy, l_wheel = 1, l_ws, l_cross; static double l_fov = 1.0;
static float mohf_get_sens(void) { return l_sens; } static void mohf_set_sens(float d) { l_sens = d; }
static float mohf_get_zoom(void) { return l_zoom; } static void mohf_set_zoom(float z) { l_zoom = z; }
static int mohf_get_invert_x(void) { return l_ix; } static int mohf_get_invert_y(void) { return l_iy; }
static void mohf_set_invert(int x, int y) { l_ix = x; l_iy = y; }
static int mohf_get_wheel(void) { return l_wheel; } static void mohf_set_wheel(int on) { l_wheel = on; }
static double mohf_fov(void) { return l_fov; } static int mohf_widescreen_setting(void) { static int init; if (!init) { init = 1; const char *e = getenv("MOHF_WIDESCREEN"); l_ws = e && e[0] == '1'; } return l_ws; } static int mohf_crosshair(void) { return l_cross; }
extern volatile int mohf_ws_off; static int mohf_widescreen(void) { return mohf_widescreen_setting() && !mohf_ws_off; }
static void mohf_set_fov(double f) { l_fov = f; } static void mohf_set_widescreen(int on) { l_ws = on; } static void mohf_set_crosshair(int on) { l_cross = on; }
static int g_volume = 70;
/* no keyboard/controller layer on Linux (headless tests) */
static const char *const l_act[] = { "Action (A)", "Melee (B)", "Crouch (X)", "Jump (Y)", "Reload (Z)", "Aim (L)", "Fire (R)", "Pause (Start)",
    "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "Move Forward", "Move Back", "Strafe Left", "Strafe Right", "Walk" };
const char *input_act_name(int a) { return a >= 0 && a < ACT_N ? l_act[a] : ""; }
int input_pad_family(void) { return PAD_NONE; } int input_active_kbm(void) { return 1; } const char *input_pad_family_name(void) { return "None connected"; }
const char *input_key_name(int a) { (void)a; return "-"; } const char *input_pad_name(int a) { (void)a; return "-"; }
void input_capture_begin(int pad) { (void)pad; } int input_capture_poll(int a) { (void)a; return -1; }
void input_reset(int pad) { (void)pad; } void input_save(void) {}
int input_mouse(int *x, int *y, int *c, int *w) { *x = *y = *c = *w = 0; return 0; }
#endif

/* ---------------- fonts (EA "FNTG": a glyph table and a 4-bit texture in the GameCube's tiled I4 layout) ---------------- */
typedef struct { int code, w, h, x, y, adv, xo, yo; } Glyph;
typedef struct { int tex, tw, th, line, n; Glyph g[256]; int ok; } Font;
static Font f_menu, f_small;
static u32 be32p(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static u16 be16p(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }

static u8 *viv_file(const u8 *v, u32 vsize, const char *name, u32 *size)   /* a file in an EA C0FB archive */
{
    if (vsize < 6 || v[0] != 0xC0 || v[1] != 0xFB) return NULL;
    u32 n = be16p(v + 4), p = 6;
    for (u32 i = 0; i < n && p + 7 < vsize; i++) {
        u32 off = (u32)v[p] << 16 | v[p + 1] << 8 | v[p + 2], sz = (u32)v[p + 3] << 16 | v[p + 4] << 8 | v[p + 5]; p += 6;
        const char *nm = (const char *)v + p; size_t l = strnlen(nm, vsize - p); p += (u32)l + 1;
        if (!strcmp(nm, name) && off + sz <= vsize) { *size = sz; return (u8 *)v + off; }
    }
    return NULL;
}
static int font_load(Font *f, const u8 *b, u32 n)
{
    if (n < 0x40 || memcmp(b, "FNTG", 4)) return 0;
    u32 goff = be32p(b + 0x14), koff = be32p(b + 0x18), toff = be32p(b + 0x1C);
    if (goff >= n || koff > n || toff + 16 > n || koff < goff) return 0;
    f->line = b[0x10];
    f->n = 0;
    for (u32 p = goff; p + 12 <= koff && f->n < 256; p += 12) {
        Glyph *g = &f->g[f->n++];
        g->code = be16p(b + p); g->w = b[p + 2]; g->h = b[p + 3]; g->x = be16p(b + p + 4); g->y = be16p(b + p + 6);
        g->adv = b[p + 8]; g->xo = (signed char)b[p + 9]; g->yo = (signed char)b[p + 10];
    }
    const u8 *t = b + toff; int w = be16p(t + 4), h = be16p(t + 6);
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024 || toff + 16 + (u32)(w * h / 2) > n) return 0;
    u8 *rgba = calloc((size_t)w * h, 4); const u8 *d = t + 16;
    for (int by = 0; by < h; by += 8) for (int bx = 0; bx < w; bx += 8)
        for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x += 2) {
            u8 v = *d++;
            for (int k = 0; k < 2; k++) { int px = bx + x + k, py = by + y; if (px >= w || py >= h) continue;
                u8 *o = rgba + ((size_t)py * w + px) * 4; o[0] = o[1] = o[2] = 255; o[3] = (u8)((k ? v & 15 : v >> 4) * 17); }
        }
    f->tex = gxr_ov_texture(rgba, w, h); f->tw = w; f->th = h; free(rgba);
    return f->ok = 1;
}
static const Glyph *glyph(const Font *f, int c) { for (int i = 0; i < f->n; i++) if (f->g[i].code == c) return &f->g[i]; return NULL; }
static float text_w(const Font *f, const char *s, float sc)
{
    float w = 0; for (; *s; s++) { const Glyph *g = glyph(f, (u8)*s); if (g) w += g->adv * sc; else if (*s == ' ') w += f->line * 0.3f * sc; }
    return w;
}
static void text(const Font *f, float x, float y, float sc, u32 col, const char *s, int align, int shadow)  /* align: 0 left, 1 centre, 2 right */
{
    if (!f->ok) return;
    if (align) x -= text_w(f, s, sc) * (align == 1 ? 0.5f : 1.0f);
    if (shadow) text(f, x + 2 * sc, y + 2 * sc, sc, (col & 0xFFu) * 3 / 4, s, 0, 0);
    for (; *s; s++) {
        const Glyph *g = glyph(f, (u8)*s);
        if (!g) { if (*s == ' ') x += f->line * 0.3f * sc; continue; }
        if (g->w && g->h)
            gxr_ov_quad(f->tex, x + g->xo * sc, y + g->yo * sc, g->w * sc, g->h * sc,
                        (float)g->x / f->tw, (float)g->y / f->th, (float)(g->x + g->w) / f->tw, (float)(g->y + g->h) / f->th, col);
        x += g->adv * sc;
    }
}
static int t_disc, t_ring;                     /* button icons: a filled disc and a ring, drawn here */
static void icons_init(void)
{
    enum { S = 64 }; static u8 a[S * S * 4], b[S * S * 4];
    for (int y = 0; y < S; y++) for (int x = 0; x < S; x++) {
        float dx = x + 0.5f - S / 2.f, dy = y + 0.5f - S / 2.f, r = sqrtf(dx * dx + dy * dy);
        float fa = r < S / 2.f - 1 ? 1.f : r < S / 2.f ? S / 2.f - r : 0.f;
        float fb = fabsf(r - (S / 2.f - 4)) < 2.5f ? 1.f : 0.f;
        u8 *p = a + (y * S + x) * 4, *q = b + (y * S + x) * 4;
        p[0] = p[1] = p[2] = 255; p[3] = (u8)(fa * 255); q[0] = q[1] = q[2] = 255; q[3] = (u8)(fb * 255);
    }
    t_disc = gxr_ov_texture(a, S, S); t_ring = gxr_ov_texture(b, S, S);
}
/* the prompts: the same pictures as on the game's own screens (prompts.c), for the device in use */
static int t_prompt[PK_N], v_prompt[PK_N];
static int prompt_tex(int kind)
{
    int v = prompts_version(), w, h;
    if (!v) return 0;
    if (v_prompt[kind] != v) { const u8 *px = prompts_rgba(kind, &w, &h);
        if (!t_prompt[kind]) t_prompt[kind] = gxr_ov_texture(px, w, h); else gxr_ov_texture_set(t_prompt[kind], px, w, h); v_prompt[kind] = v; }
    return t_prompt[kind];
}
static void button(float x, float y, float d, u32 col, const char *letter)
{
    int t = prompt_tex(!strcmp(letter, "A") ? PK_A : PK_B);
    if (t > 1) { gxr_ov_quad(t, x - 1, y - 1, d + 2, d + 2, 0, 0, 1, 1, 0xFFFFFFFF); return; }
    gxr_ov_quad(t_disc, x, y, d, d, 0, 0, 1, 1, col);
    if (letter) text(&f_small, x + d / 2, y + d * 0.18f, d / 16.f, 0xFFFFFFFF, letter, 1, 0);
}
static void dpad(float x, float y, float d)
{
    int t = prompt_tex(PK_DPAD);
    if (t > 1) { gxr_ov_quad(t, x - 2, y - 2, d + 4, d + 4, 0, 0, 1, 1, 0xFFFFFFFF); return; }
    gxr_ov_quad(1, x + d * 0.36f, y, d * 0.28f, d, 0, 0, 1, 1, 0xC8C8C8FF);
    gxr_ov_quad(1, x, y + d * 0.36f, d, d * 0.28f, 0, 0, 1, 1, 0xC8C8C8FF);
}

/* ---------------- settings ---------------- */
enum { K_HEAD, K_BOOL, K_INT, K_LINK, K_INFO };
typedef struct Item {
    const char *label; int kind; int v, lo, hi, step; const char *(*fmt)(const struct Item *); void (*apply)(int); const char *note;
} Item;
static const char *f_scale(const Item *it) { static char b[32]; snprintf(b, sizeof b, "%dx (%dx%d)", it->v, 640 * it->v, 480 * it->v); return b; }
static const char *f_pct(const Item *it) { static char b[16]; snprintf(b, sizeof b, "%d%%", it->v); return b; }
static const char *f_sens(const Item *it) { static char b[16]; snprintf(b, sizeof b, "%d", it->v); return b; }
static const char *f_slot(const Item *it) { static char b[16]; snprintf(b, sizeof b, "%d", it->v); return b; }
static const char *f_dd(const Item *it) { static char b[16]; if (it->v == 100) return "Original"; snprintf(b, sizeof b, "%d%%", it->v); return b; }
static const char *f_cross(const Item *it) { return it->v ? "Always on" : "Game default"; }
static const char *f_fps(const Item *it) { return it->v ? "Uncapped" : "60 (original)"; }
static const char *f_padkind(const Item *it) { (void)it; return input_pad_family_name(); }
static const char *f_link(const Item *it) { (void)it; return "..."; }
void gxt_sync(void);
static void a_scale(int v) { gxt_sync(); gxr_set_scale(v); }
static void a_ws(int v) { mohf_set_widescreen(v); }
static void a_fov(int v) { mohf_set_fov(v / 100.0); }
static void a_cross(int v) { mohf_set_crosshair(v); }
void mohf_uncap_set_enabled(int on); static void a_fps(int v) { mohf_uncap_set_enabled(v); }
static void a_sens(int v) { mohf_set_sens(v * 0.05f); }
static void a_zoom(int v) { mohf_set_zoom(v / 100.0f); }
static void a_wheel(int v) { mohf_set_wheel(v); }
static void a_vol(int v) { g_volume = v; }
static void a_slot(int v) { g_state_slot = v; }
static void a_none(int v) { (void)v; }
extern int g_draw_dist; static void a_dd(int v) { g_draw_dist = v; }
enum { I_SCALE = 1, I_WS, I_FOV, I_DD, I_CROSS, I_FPS, I_SENS = 8, I_ZOOM, I_INVX, I_INVY, I_WHEEL, I_DIRECT, I_VOL = 15, I_SKIP = 17, I_AUTOSAVE, I_SLOT,
       I_PADKIND = 21, I_MAPKB, I_MAPPAD };
static Item items[] = {
    { "GRAPHICS", K_HEAD },
    { "Resolution", K_INT, 3, 1, 6, 1, f_scale, a_scale, "The game's internal resolution" },
    { "Widescreen", K_BOOL, 0, 0, 1, 1, NULL, a_ws, "16:9 picture" },
    { "Field of View", K_INT, 100, 50, 150, 5, f_pct, a_fov, NULL },
    { "Draw Distance", K_INT, 200, 100, 400, 25, f_dd, a_dd, "How far away things are still drawn" },
    { "Crosshair", K_INT, 0, 0, 1, 1, f_cross, a_cross, NULL },
    { "Frame Rate", K_INT, 0, 0, 1, 1, f_fps, a_fps, "Uncapped: missions run at your screen's refresh rate" },
    { "CONTROLS", K_HEAD },
    { "Mouse Sensitivity", K_INT, 4, 1, 40, 1, f_sens, a_sens, NULL },
    { "Zoomed Sensitivity", K_INT, 50, 5, 100, 5, f_pct, a_zoom, "Mouse speed while aiming or zoomed in" },
    { "Invert Left/Right", K_BOOL, 0, 0, 1, 1, NULL, NULL, NULL },
    { "Invert Up/Down", K_BOOL, 0, 0, 1, 1, NULL, NULL, NULL },
    { "Mouse Wheel Zoom", K_BOOL, 1, 0, 1, 1, NULL, a_wheel, "The wheel zooms scoped weapons" },
    { "Direct Mouse Aim", K_BOOL, 1, 0, 1, 1, NULL, a_none, "Takes effect the next time the game starts" },
    { "AUDIO", K_HEAD },
    { "Volume", K_INT, 70, 0, 100, 5, f_pct, a_vol, NULL },
    { "GAME", K_HEAD },
    { "Skip Intro Movies", K_BOOL, 1, 0, 1, 1, NULL, a_none, "Takes effect the next time the game starts" },
    { "Auto-Save After Missions", K_BOOL, 1, 0, 1, 1, NULL, a_none, "Saves progress without the save screens" },
    { "Save State Slot", K_INT, 1, 1, 9, 1, f_slot, a_slot, "F5 saves a state, F7 loads it" },
    { "BUTTONS", K_HEAD },
    { "Controller", K_INFO, 0, 0, 0, 0, f_padkind, NULL, "Xbox, PlayStation and Nintendo controllers are found by themselves" },
    { "Keyboard & Mouse Buttons", K_LINK, 0, 0, 0, 0, f_link, NULL, "Choose the key or mouse button for each action" },
    { "Controller Buttons", K_LINK, 0, 0, 0, 0, f_link, NULL, "Choose the controller button for each action" },
};
#define N_ITEMS ((int)(sizeof items / sizeof items[0]))

static int m_open, m_sel = 1, m_inited, m_hold_neutral, m_rep, m_last;
static int m_page, m_rsel, m_capture;             /* page 0: settings; 1: keyboard buttons; 2: controller buttons */
static float m_scroll;                             /* rows scrolled up out of view (settings page) */
#define N_HIT 40
static float hit_y0[N_HIT], hit_y1[N_HIT]; static int hit_idx[N_HIT], n_hit;   /* rows on screen, for the mouse */
static int page_rows(void) { return (m_page == 1 ? ACT_N : ACT_PAD_N) + 2; }   /* the actions, "Reset to Defaults", "Back" */
static int selectable(int i) { return items[i].kind != K_HEAD && items[i].kind != K_INFO; }
static int m_live;   /* the screen has been opened once: its values are the live ones */
static int env_i(const char *n, int d);
int menu_autosave(void) { return m_live ? items[I_AUTOSAVE].v : env_i("MOHF_AUTOSAVE", 1); }
int menu_widescreen(void) { return mohf_widescreen(); }
int menu_active(void) { return m_open || m_hold_neutral; }

static int env_i(const char *n, int d) { const char *e = getenv(n); return e && e[0] ? atoi(e) : d; }
static void menu_init(void)
{
    if (m_inited) return; m_inited = 1;
    /* fonts and icons from the game's front-end archive */
    char p[1300]; snprintf(p, sizeof p, "%s/files/DATA/SHELL/shell.viv", host_disc_root());
    FILE *f = fopen(p, "rb");
    if (f) { fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET); u8 *v = malloc((size_t)n);
        if (v && fread(v, 1, (size_t)n, f) == (size_t)n) { u32 sz;
            u8 *g = viv_file(v, (u32)n, "SecretCodesFont_Garamond18.gfn", &sz); if (g) font_load(&f_menu, g, sz);
            g = viv_file(v, (u32)n, "Arial10_aliased_4bit_WesternEurope.gfn", &sz); if (g) font_load(&f_small, g, sz); }
        free(v); fclose(f); }
    if (!f_menu.ok) fprintf(stderr, "settings screen: no font in %s\n", p);
    icons_init();
}
static void read_live(void)
{
    m_live = 1;
    items[I_SCALE].v = gxr_get_scale(); items[I_WS].v = mohf_widescreen_setting() ? 1 : 0;
    items[I_FOV].v = (int)(mohf_fov() * 100 + 0.5); items[I_CROSS].v = mohf_crosshair() ? 1 : 0; items[I_DD].v = g_draw_dist; items[I_FPS].v = env_i("MOHF_UNCAP", 0) ? 1 : 0;
    items[I_SENS].v = (int)(mohf_get_sens() / 0.05f + 0.5f); items[I_ZOOM].v = (int)(mohf_get_zoom() * 100 + 0.5f);
    items[I_INVX].v = mohf_get_invert_x(); items[I_INVY].v = mohf_get_invert_y(); items[I_WHEEL].v = mohf_get_wheel();
    items[I_DIRECT].v = env_i("MOHF_MOUSE_DIRECT", 1) ? 1 : 0; items[I_VOL].v = g_volume;
    items[I_SKIP].v = env_i("MOHF_SKIP_INTRO", 1) ? 1 : 0; items[I_AUTOSAVE].v = env_i("MOHF_AUTOSAVE", 1) ? 1 : 0; items[I_SLOT].v = g_state_slot;
    for (int i = 0; i < N_ITEMS; i++) { Item *it = &items[i]; if (it->kind == K_INT) { if (it->v < it->lo) it->v = it->lo; if (it->v > it->hi) it->v = it->hi; } }
}
static void save_ini(void)
{
#ifdef _WIN32
    const char *ini = getenv("MOHF_LAUNCHER_INI"), *gfx = getenv("MOHF_GFX_INI"); char b[32];
    if (ini) {
        #define W(k, v) do { snprintf(b, sizeof b, "%d", (int)(v)); WritePrivateProfileStringA("Launcher", k, b, ini); } while (0)
        W("NativeScale", items[I_SCALE].v); W("Fov", items[I_FOV].v); W("Crosshair", items[I_CROSS].v);
        W("DirectSens", items[I_SENS].v); W("ZoomSens", items[I_ZOOM].v); W("InvertX", items[I_INVX].v); W("InvertY", items[I_INVY].v);
        W("WheelZoom", items[I_WHEEL].v); W("DirectMouse", items[I_DIRECT].v); W("Volume", items[I_VOL].v);
        W("SkipIntro", items[I_SKIP].v); W("DrawDistance", items[I_DD].v); W("AutoSave", items[I_AUTOSAVE].v); W("Uncapped", items[I_FPS].v);
        #undef W
    }
    if (gfx) WritePrivateProfileStringA("Settings", "AspectRatio", items[I_WS].v ? "1" : "0", gfx);
#endif
}
#ifdef _WIN32
extern volatile long mohf_mouse_suspended;        /* mouse look off while the screen is open */
#else
static volatile long mohf_mouse_suspended;
#endif
void menu_open_now(void) { gxt_sync(); menu_init(); if (!m_open) { read_live(); m_open = 1; m_sel = 1; m_page = 0; m_capture = 0; m_last = ~0; mohf_mouse_suspended = 1; } }
static void menu_close(void) { m_open = 0; m_hold_neutral = 1; m_capture = 0; mohf_mouse_suspended = 0; save_ini(); }
/* open on a button page: 1 keyboard and mouse, 2 controller, -1 whichever is in use */
void menu_open_page(int page)
{
    menu_open_now();
    if (page < 0) page = input_active_kbm() || input_pad_family() == PAD_NONE ? 1 : 2;
    m_page = page; m_rsel = 0;
}
void menu_toggle(void) { if (m_open) menu_close(); else menu_open_now(); }

static void change(int dir)
{
    Item *it = &items[m_sel];
    if (it->kind == K_LINK) { m_page = m_sel == I_MAPKB ? 1 : 2; m_rsel = 0; return; }
    if (it->kind != K_BOOL && it->kind != K_INT) return;
    if (it->kind == K_BOOL) it->v = !it->v;
    else { it->v += dir * it->step; if (it->v > it->hi) it->v = it->lo; if (it->v < it->lo) it->v = it->hi; }
    if (m_sel == I_INVX || m_sel == I_INVY) mohf_set_invert(items[I_INVX].v, items[I_INVY].v);
    else if (it->apply) it->apply(it->v);
}
/* the pad while the screen is open: hi = the SI's first word (buttons, stick) */
void menu_input(u32 hi)
{
    int b0 = (int)(hi >> 24), b1 = (int)(hi >> 16) & 0xFF, sx = (int)(hi >> 8) & 0xFF, sy = (int)hi & 0xFF;
    int up = (b1 & 0x08) || sy > 128 + 50, down = (b1 & 0x04) || sy < 128 - 50, left = (b1 & 0x01) || sx < 128 - 50, right = (b1 & 0x02) || sx > 128 + 50;
    int a = b0 & 0x01, b = (b0 & 0x02) || (b0 & 0x10);
    int now = up | down << 1 | left << 2 | right << 3 | a << 4 | b << 5;
    if (m_hold_neutral) { if (!now) m_hold_neutral = 0; m_last = now; return; }
    if (!m_open) return;
    if (m_capture) {                                     /* waiting for the new key / button */
        int r = input_capture_poll(m_rsel);
        if (r) { m_capture = 0; m_last = ~0; }           /* then wait for everything to be let go */
        return;
    }
    int press = now & ~m_last;
    if (now && now == m_last) { if (++m_rep > 20 && (m_rep - 20) % 5 == 0) press = now & 0x0F; } else m_rep = 0;
    m_last = now;
    /* the mouse: hover selects, left click changes / opens, right click goes back, the wheel scrolls */
    int mx, my, clicks, wheel, hover = -1;
    if (input_mouse(&mx, &my, &clicks, &wheel)) {
        int ww, wh; plat_window_size(&ww, &wh);
        float aspect = menu_widescreen() ? 16.f / 9.f : 4.f / 3.f;
        int dw = ww, dh = (int)(ww / aspect); if (dh > wh) { dh = wh; dw = (int)(wh * aspect); }
        float x = (mx - (ww - dw) / 2) * 640.f / dw, y = (my - (wh - dh) / 2) * 480.f / dh;
        if (menu_widescreen()) x = 320 + (x - 320) / 0.75f;          /* the screen is drawn in the middle 4:3 (gxr_ov_quad) */
        static float lx, ly; int moved = fabsf(x - lx) + fabsf(y - ly) > 1; lx = x; ly = y;
        for (int k = 0; k < n_hit; k++) if (y >= hit_y0[k] && y < hit_y1[k] && x > 90 && x < 550) hover = hit_idx[k];
        if (hover >= 0 && (moved || clicks)) { if (m_page) m_rsel = hover; else m_sel = hover; }
        if (clicks & 1 && hover >= 0) press |= x < 330 && !m_page && items[hover].kind == K_INT ? 4 : 16;
        if (clicks & 2) press |= 32;
        if (wheel > 0) press |= 1; if (wheel < 0) press |= 2;
    }
    if (m_page) {                                        /* a button page */
        int n = page_rows();
        if (press & 1) m_rsel = (m_rsel + n - 1) % n;
        if (press & 2) m_rsel = (m_rsel + 1) % n;
        if (press & 16) {
            if (m_rsel == n - 1) m_page = 0;
            else if (m_rsel == n - 2) input_reset(m_page == 2);
            else { m_capture = 1; input_capture_begin(m_page == 2); }
        }
        if (press & 32) m_page = 0;
        return;
    }
    if (press & 1) { do m_sel = (m_sel + N_ITEMS - 1) % N_ITEMS; while (!selectable(m_sel)); }
    if (press & 2) { do m_sel = (m_sel + 1) % N_ITEMS; while (!selectable(m_sel)); }
    if (press & 4) change(-1);
    if (press & 8) change(+1);
    if (press & 16) change(+1);
    if (press & 32) menu_close();
}
/* the screen for this field */
/* the way in, on the pause menu and the main menu: a prompt in the corner like the game's own */
static char m_toast[48]; static int m_toast_frames;
void menu_toast(const char *t) { snprintf(m_toast, sizeof m_toast, "%s", t); m_toast_frames = 180; }
static void draw_toast(void)
{
    if (m_toast_frames <= 0 || !f_menu.ok) return;
    m_toast_frames--;
    u32 a = m_toast_frames < 30 ? (u32)(m_toast_frames * 255 / 30) : 255;
    float w = text_w(&f_menu, m_toast, 0.8f) + 28;
    gxr_ov_quad(1, 320 - w / 2, 4, w, 26, 0, 0, 1, 1, 0x00000000u | (a * 3 / 4));
    text(&f_menu, 320, 7, 0.8f, 0xE6D45A00u | a, m_toast, 1, 1);
}
static void draw_hint(void)
{
    extern int host_hint_where(void);
    int where = host_hint_where(); if (!where || !f_small.ok) return;
    int fam = input_pad_family();
    const char *key = input_active_kbm() || fam == PAD_NONE ? "F1" : fam == PAD_SONY ? "SHARE" : fam == PAD_NINTENDO ? "-" : "VIEW";
    float x = 600 - text_w(&f_small, "PC SETTINGS", 1.0f), y = where == 1 ? 434 : 436;   /* in line with the game's own prompts */
    float kw = text_w(&f_small, key, 1.0f) + 10;
    gxr_ov_anchor = 1;                      /* widescreen: stays by the right edge, next to the game's QUIT */
    gxr_ov_quad(1, x - kw - 6, y - 2, kw, 15, 0, 0, 1, 1, 0x404040C0);
    text(&f_small, x - kw / 2 - 6, y + 1, 1.0f, 0xFFFFFFFF, key, 1, 0);
    text(&f_small, x, y + 1, 1.0f, 0xFFFFFFFF, "PC SETTINGS", 0, 0);
    gxr_ov_anchor = 0;
}
void menu_draw(void)
{
    if (!m_open) { if (!m_inited) menu_init(); draw_hint(); draw_toast(); return; }
    gxr_ov_quad(1, 0, 0, 640, 480, 0, 0, 1, 1, 0x000000C0);
    const u32 yellow = 0xE6D45AFF, white = 0xFFFFFFFF, grey = 0x9A9A9AFF;
    const float rowh = 18.5f, top = 72, bottom = 404;
    n_hit = 0;
    if (m_page) {                                        /* the button pages */
        text(&f_menu, 320, 34, 1.5f, yellow, m_page == 1 ? "KEYBOARD & MOUSE" : "CONTROLLER BUTTONS", 1, 1);
        if (m_page == 2) text(&f_small, 320, 60, 1.0f, grey, input_pad_family_name(), 1, 0);
        int n = page_rows(); float y = top + 6;
        float h = n * rowh > bottom - y ? (bottom - y) / n : rowh;
        for (int i = 0; i < n; i++) {
            int sel = i == m_rsel; u32 c = sel ? white : grey; float sc = h < rowh ? 0.75f : 0.85f;
            if (sel) gxr_ov_quad(1, 104, y - 1, 432, h, 0, 0, 1, 1, 0xFFFFFF18);
            const char *l = i == n - 1 ? "Back" : i == n - 2 ? "Reset to Defaults" : input_act_name(i);
            text(&f_menu, 116, y, sc, c, l, 0, 1);
            if (i < n - 2) {
                const char *v = sel && m_capture ? (m_page == 1 ? "Press a key..." : "Press a button...") : m_page == 1 ? input_key_name(i) : input_pad_name(i);
                text(&f_menu, 524, y, sc, sel && m_capture ? yellow : c, v, 2, 1);
            }
            if (n_hit < N_HIT) { hit_y0[n_hit] = y - 1; hit_y1[n_hit] = y - 1 + h; hit_idx[n_hit++] = i; }
            y += h;
        }
        text(&f_small, 320, 416, 1.0f, grey, m_capture ? "Esc cancels" : "Choose an action, then press the new key or button", 1, 0);
    } else {
        text(&f_menu, 320, 34, 1.5f, yellow, "PC SETTINGS", 1, 1);
        /* the rows' places, scrolled so the selected one is in view */
        float ys[N_ITEMS], y = 0;
        for (int i = 0; i < N_ITEMS; i++) { if (items[i].kind == K_HEAD && i) y += 6; ys[i] = y; y += rowh; }
        float view = bottom - top;
        if (ys[m_sel] - m_scroll < rowh * 1.5f) m_scroll = ys[m_sel] - rowh * 1.5f;
        if (ys[m_sel] + rowh - m_scroll > view - rowh * 0.5f) m_scroll = ys[m_sel] + rowh - view + rowh * 0.5f;
        if (m_scroll > y - view) m_scroll = y - view; if (m_scroll < 0) m_scroll = 0;
        for (int i = 0; i < N_ITEMS; i++) {
            Item *it = &items[i]; float yy = top + ys[i] - m_scroll;
            if (yy < top - 2 || yy + rowh > bottom + 2) continue;
            if (it->kind == K_HEAD) { text(&f_menu, 96, yy, 0.8f, yellow, it->label, 0, 1); continue; }
            int sel = i == m_sel; u32 c = sel ? white : it->kind == K_INFO ? 0xC8C8C8FF : grey;
            if (sel) gxr_ov_quad(1, 104, yy - 1, 432, rowh, 0, 0, 1, 1, 0xFFFFFF18);
            text(&f_menu, 116, yy, 0.85f, c, it->label, 0, 1);
            const char *v = it->kind == K_BOOL ? (it->v ? "On" : "Off") : it->fmt(it);
            text(&f_menu, sel && it->kind != K_LINK ? 510 : 524, yy, 0.85f, c, v, 2, 1);
            if (sel && it->kind != K_LINK) { text(&f_menu, 510 - text_w(&f_menu, v, 0.85f) - 10, yy, 0.85f, yellow, "<", 2, 1); text(&f_menu, 516, yy, 0.85f, yellow, ">", 0, 1); }
            if (selectable(i) && n_hit < N_HIT) { hit_y0[n_hit] = yy - 1; hit_y1[n_hit] = yy - 1 + rowh; hit_idx[n_hit++] = i; }
        }
        if (m_scroll > 0) text(&f_small, 320, top - 12, 1.0f, grey, "more above", 1, 0);
        if (m_scroll < y - view - 1) text(&f_small, 320, bottom + 1, 1.0f, grey, "more below", 1, 0);
    }
    const char *note = m_page ? NULL : items[m_sel].note;
    if (note) text(&f_small, 320, 416, 1.0f, grey, note, 1, 0);
    /* prompts, as on the game's screens */
    float px = 96, py = 440;
    dpad(px, py, 16); text(&f_small, px + 22, py + 2, 1.0f, white, "BROWSE", 0, 0); px += 22 + text_w(&f_small, "BROWSE", 1.0f) + 26;
    button(px, py - 1, 18, 0x10A060FF, "A"); text(&f_small, px + 24, py + 2, 1.0f, white, "CHANGE", 0, 0); px += 24 + text_w(&f_small, "CHANGE", 1.0f) + 26;
    button(px, py - 1, 18, 0xC02020FF, "B"); text(&f_small, px + 24, py + 2, 1.0f, white, "GO BACK", 0, 0);
}
