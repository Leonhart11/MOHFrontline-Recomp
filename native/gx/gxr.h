/* GX renderer: the GameCube graphics state (CP, XF, BP registers) and draws, on OpenGL 3.3. */
#ifndef MOHF_GXR_H
#define MOHF_GXR_H
#include <stdint.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32;

int gxr_init(void *(*getproc)(const char *), u8 *ram, u32 ram_size);
void gxr_cp(u8 reg, u32 v);
void gxr_xf(u32 addr, u32 n, const u8 *be_words);           /* LOAD_XF_REG */
void gxr_xf_indexed(int array, u32 v);                      /* LOAD_INDX_A..D */
void gxr_bp(u32 v);
void gxr_draw(u8 op, u32 count, const u8 *data);            /* op = 0x80..0xBF */
int gxr_vertex_size(int vat);
/* called on each copy to the external framebuffer (a finished frame) */
extern void (*gxr_on_frame)(int w, int h);
extern int gxr_skip;
void gxr_read_efb(u8 *rgba, int w, int h);
void gxr_read_xfb(u8 *rgba);
int gxr_ov_texture(const u8 *rgba, int w, int h);  /* overlay (the settings screen): an RGBA image; returns its number */
void gxr_ov_texture_set(int num, const u8 *rgba, int w, int h);
extern int gxr_ov_anchor;    /* widescreen: overlay quads narrow about the centre (0) or the left/right edge (-1/1) */
void gxr_ov_quad(int tex, float x, float y, float w, float h, float u0, float v0, float u1, float v1, u32 rgba);  /* 640x480 space; tex 1 = plain */
int gxr_ov_pending(void);
void gxr_ov_into_frame(void);                     /* headless tests: draw the overlay into the shown frame */
void gxr_set_scale(int sc); int gxr_get_scale(void);
void gxr_commit(u32 vi_addr);                   /* the game has pointed the VI at this frame buffer */
void gxr_present(u32 vi_addr, int ww, int wh, int wide);   /* show the XFB copy at the VI's frame buffer address */
extern int last_copy[4];                  /* the last finished frame */
void gxr_stats(char *out, int n);
#endif
