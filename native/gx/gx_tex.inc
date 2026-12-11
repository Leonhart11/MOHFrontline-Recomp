/* GameCube texture formats to RGBA8, a texture cache keyed by RAM address, and EFB copies kept on the GPU.
 * Included from gx_render.c. */
static int tex_bytes(int fmt, int w, int h)
{
    int bw, bh, bb;
    switch (fmt) {
    case 0: case 8: bw = 8; bh = 8; bb = 32; break;           /* I4, CI4 */
    case 1: case 2: case 9: bw = 8; bh = 4; bb = 32; break;   /* I8, IA4, CI8 */
    case 3: case 4: case 5: case 10: bw = 4; bh = 4; bb = 32; break;
    case 6: bw = 4; bh = 4; bb = 64; break;                   /* RGBA8 */
    case 14: bw = 8; bh = 8; bb = 32; break;                  /* CMPR */
    default: bw = 4; bh = 4; bb = 32; break;
    }
    return ((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bb;
}
static void px565(u16 v, u8 *o) { o[0] = (u8)(((v >> 11) & 31) * 255 / 31); o[1] = (u8)(((v >> 5) & 63) * 255 / 63); o[2] = (u8)((v & 31) * 255 / 31); o[3] = 255; }
static void px5a3(u16 v, u8 *o)
{
    if (v & 0x8000) { o[0] = (u8)(((v >> 10) & 31) * 255 / 31); o[1] = (u8)(((v >> 5) & 31) * 255 / 31); o[2] = (u8)((v & 31) * 255 / 31); o[3] = 255; }
    else { o[0] = (u8)(((v >> 8) & 15) * 17); o[1] = (u8)(((v >> 4) & 15) * 17); o[2] = (u8)((v & 15) * 17); o[3] = (u8)(((v >> 12) & 7) * 255 / 7); }
}
static void pal_px(const u8 *pal, int tfmt, u32 idx, u8 *o)
{
    u16 v = be16(pal + 2 * idx);
    if (tfmt == 0) { o[0] = o[1] = o[2] = (u8)(v & 255); o[3] = (u8)(v >> 8); }        /* IA8 */
    else if (tfmt == 1) px565(v, o); else px5a3(v, o);
}
static void decode_tex(const u8 *s, int fmt, int w, int h, const u8 *pal, int tfmt, u8 *out)
{
#define PX(x, y) (out + ((size_t)(y) * w + (x)) * 4)
#define IN(x, y) ((x) < w && (y) < h)
    switch (fmt) {
    case 0: for (int by = 0; by < h; by += 8) for (int bx = 0; bx < w; bx += 8) for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x += 2) {
            u8 b = *s++; u8 a = (u8)((b >> 4) * 17), c = (u8)((b & 15) * 17);
            if (IN(bx + x, by + y)) { u8 *o = PX(bx + x, by + y); o[0] = o[1] = o[2] = o[3] = a; }
            if (IN(bx + x + 1, by + y)) { u8 *o = PX(bx + x + 1, by + y); o[0] = o[1] = o[2] = o[3] = c; } } break;
    case 1: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 8) for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) {
            u8 b = *s++; if (IN(bx + x, by + y)) { u8 *o = PX(bx + x, by + y); o[0] = o[1] = o[2] = o[3] = b; } } break;
    case 2: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 8) for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) {
            u8 b = *s++; if (IN(bx + x, by + y)) { u8 *o = PX(bx + x, by + y); o[0] = o[1] = o[2] = (u8)((b & 15) * 17); o[3] = (u8)((b >> 4) * 17); } } break;
    case 3: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4) for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            u8 a = s[0], l = s[1]; s += 2; if (IN(bx + x, by + y)) { u8 *o = PX(bx + x, by + y); o[0] = o[1] = o[2] = l; o[3] = a; } } break;
    case 4: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4) for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            u16 v = be16(s); s += 2; if (IN(bx + x, by + y)) px565(v, PX(bx + x, by + y)); } break;
    case 5: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4) for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            u16 v = be16(s); s += 2; if (IN(bx + x, by + y)) px5a3(v, PX(bx + x, by + y)); } break;
    case 6: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4) {
            for (int i = 0; i < 16; i++) { int x = bx + (i & 3), y = by + (i >> 2);
                if (IN(x, y)) { u8 *o = PX(x, y); o[3] = s[2 * i]; o[0] = s[2 * i + 1]; o[1] = s[32 + 2 * i]; o[2] = s[32 + 2 * i + 1]; } }
            s += 64; } break;
    case 8: for (int by = 0; by < h; by += 8) for (int bx = 0; bx < w; bx += 8) for (int y = 0; y < 8; y++) for (int x = 0; x < 8; x += 2) {
            u8 b = *s++; if (IN(bx + x, by + y)) pal_px(pal, tfmt, b >> 4, PX(bx + x, by + y)); if (IN(bx + x + 1, by + y)) pal_px(pal, tfmt, b & 15, PX(bx + x + 1, by + y)); } break;
    case 9: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 8) for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) {
            u8 b = *s++; if (IN(bx + x, by + y)) pal_px(pal, tfmt, b, PX(bx + x, by + y)); } break;
    case 10: for (int by = 0; by < h; by += 4) for (int bx = 0; bx < w; bx += 4) for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
            u16 b = be16(s) & 0x3FFF; s += 2; if (IN(bx + x, by + y)) pal_px(pal, tfmt, b & 0x3FF, PX(bx + x, by + y)); } break;
    case 14: for (int by = 0; by < h; by += 8) for (int bx = 0; bx < w; bx += 8) for (int sb = 0; sb < 4; sb++) {
            int ox = bx + (sb & 1) * 4, oy = by + (sb >> 1) * 4;
            u16 c0 = be16(s), c1 = be16(s + 2); u8 pc[4][4]; px565(c0, pc[0]); px565(c1, pc[1]);
            if (c0 > c1) { for (int k = 0; k < 4; k++) { pc[2][k] = (u8)((2 * pc[0][k] + pc[1][k]) / 3); pc[3][k] = (u8)((pc[0][k] + 2 * pc[1][k]) / 3); } }
            else { for (int k = 0; k < 4; k++) { pc[2][k] = (u8)((pc[0][k] + pc[1][k]) / 2); pc[3][k] = 0; } pc[2][3] = 255; }
            for (int y = 0; y < 4; y++) { u8 b = s[4 + y]; for (int x = 0; x < 4; x++) { int ix = (b >> (6 - 2 * x)) & 3; if (IN(ox + x, oy + y)) memcpy(PX(ox + x, oy + y), pc[ix], 4); } }
            s += 8; } break;
    default: memset(out, 255, (size_t)w * h * 4); break;
    }
#undef PX
#undef IN
}

typedef struct { u32 addr; int fmt, w, h; u64 hash; u32 tlut; u64 frame_checked; GLuint tex; int efb; u32 params; int icon, icon_ver; } TexEnt;
static TexEnt tcache[4096]; static int n_tcache;
static u64 cur_frame;
static u8 *tex_scratch; static size_t tex_scratch_n;
static void tex_tlut_changed(void) {}
static u64 hash_bytes(const u8 *p, size_t n)
{
    u64 h = 0xcbf29ce484222325ull;
    if (n > 8192) { for (size_t i = 0; i < n; i += 61) { h ^= p[i]; h *= 0x100000001b3ull; } h ^= n; return h; }
    return hmem(p, n, h);
}
/* address -> cache entry, open addressing */
static int tmap[8192];
static TexEnt *tex_find(u32 addr)
{
    for (u32 h = (addr >> 5) * 2654435761u >> 19, k = 0; k < 8192; k++, h = (h + 1) & 8191) {
        int i = tmap[h]; if (!i) return NULL; if (tcache[i - 1].addr == addr) return &tcache[i - 1];
    }
    return NULL;
}
static TexEnt *tex_new(u32 addr)
{
    TexEnt *e = tex_find(addr);
    if (e) return e;
    if (n_tcache == 4096) {                 /* full: start over (draws queued with these textures go first) */
        flush_batch();
        for (int i = 0; i < n_tcache; i++) glDeleteTextures(1, &tcache[i].tex);
        n_tcache = 0; memset(tmap, 0, sizeof tmap);
    }
    e = &tcache[n_tcache++]; memset(e, 0, sizeof *e); e->addr = addr; glGenTextures(1, &e->tex);
    u32 h = (addr >> 5) * 2654435761u >> 19; while (tmap[h]) h = (h + 1) & 8191; tmap[h] = n_tcache;
    return e;
}
/* the EFB region becomes a texture at its RAM address */
static void tex_from_efb(u32 dest, int x, int y, int w, int h, int half, int fmt)
{
    (void)fmt;
    TexEnt *e = tex_new(dest & 0x01FFFFFFu);
    int tw = half ? w / 2 : w, th = half ? h / 2 : h;
    e->fmt = -1; e->w = tw; e->h = th; e->efb = 1; e->frame_checked = cur_frame; e->params = 0;
    glBindTexture(GL_TEXTURE_2D, e->tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w * scale_px, h * scale_px, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, efb_fbo);
    glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, x * scale_px, (EFB_H - y - h) * scale_px, w * scale_px, h * scale_px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
}
static int tex_flipped[8];      /* EFB copies are stored bottom-up */
static int tex_in_batch(const TexEnt *e);     /* gx_render.c: a texture the pending batch's slots use */
/* the texture texture map i uses now (decoded and uploaded if it is new or its bytes changed); *flip: an EFB copy */
static TexEnt *tex_resolve(int i, int *flip)
{
    int g = i < 4 ? 0 : 0x20, k = i & 3;
    u32 im0 = bp[0x88 + g + k], im3 = bp[0x94 + g + k], tl = bp[0x98 + g + k];
    int w = (im0 & 0x3FF) + 1, h = ((im0 >> 10) & 0x3FF) + 1, fmt = (im0 >> 20) & 15;
    u32 addr = (im3 & 0xFFFFFF) << 5;
    *flip = 0;
    TexEnt *e = tex_find(addr & 0x01FFFFFFu);
    if (e && e->efb) { *flip = 1; return e; }
    int n = tex_bytes(fmt, w, h);
    const u8 *src = ramp(addr, (u32)n);
    if (!src) return NULL;
    u32 tlutaddr = (tl & 0x3FF) << 9; int tfmt = (tl >> 10) & 3;
    const u8 *pal = tmem_tlut + (tlutaddr < sizeof tmem_tlut - 0x8000 ? tlutaddr : 0);
    if (!e || e->frame_checked != cur_frame || e->fmt != fmt || e->w != w || e->h != h) {
        u64 hsh = hash_bytes(src, (size_t)n) ^ ((u64)fmt << 56) ^ ((u64)w << 40) ^ ((u64)h << 24);
        if (fmt >= 8 && fmt <= 10) hsh ^= hash_bytes(pal, fmt == 8 ? 32 : fmt == 9 ? 512 : 0x2000) * 31 + tfmt;
        if (!e || e->hash != hsh) {
            if (e && tex_in_batch(e)) flush_batch();      /* draws already queued in this batch show the old picture */
            e = tex_new(addr & 0x01FFFFFFu);
            size_t need = (size_t)w * h * 4; if (need > tex_scratch_n) { tex_scratch_n = need; tex_scratch = realloc(tex_scratch, need); }
            decode_tex(src, fmt, w, h, pal, tfmt, tex_scratch);
#ifndef _WIN32
            {   static int td = -1; if (td < 0) td = getenv("MOHF_TEXDUMP") != NULL;   /* debugging: every new texture as raw RGBA */
                if (td) { char p[96]; snprintf(p, sizeof p, "tex/%016llx_%dx%d_f%d.rgba", (unsigned long long)hsh, w, h, fmt); FILE *f = fopen(p, "wb"); if (f) { fwrite(tex_scratch, 1, (size_t)w * h * 4, f); fclose(f); } p[strlen(p) - 4] = 0; strcat(p, "src"); f = fopen(p, "wb"); if (f) { fwrite(src, 1, (size_t)n, f); fclose(f); } } }
#endif
            glBindTexture(GL_TEXTURE_2D, e->tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_scratch);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            e->hash = hsh; e->fmt = fmt; e->w = w; e->h = h; e->efb = 0; e->params = 0; st_textures++;
            e->icon = prompts_match(src, n, fmt, w, h); e->icon_ver = 0;     /* a GameCube button picture (prompts.c) */
        }
        e->frame_checked = cur_frame;
    }
    if (e->icon) {                                     /* drawn for the device in use; again when that changes */
        int v = prompts_version();
        if (e->icon_ver != v) {
            if (tex_in_batch(e)) flush_batch();
            int pw, ph; const u8 *px = v ? prompts_rgba(e->icon, &pw, &ph) : NULL;
            glBindTexture(GL_TEXTURE_2D, e->tex); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            if (px) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
            else { size_t need = (size_t)w * h * 4; if (need > tex_scratch_n) { tex_scratch_n = need; tex_scratch = realloc(tex_scratch, need); }
                   decode_tex(src, fmt, w, h, pal, tfmt, tex_scratch); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex_scratch); }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
            e->params = 0; e->icon_ver = v;
        }
    }
    return e;
}
/* sampler state (wrap, filter) of the bound texture, kept on the texture object: set only when it changes */
static void tex_params(TexEnt *e, u32 m0)
{
    static const GLint wrap[4] = { GL_CLAMP_TO_EDGE, GL_REPEAT, GL_MIRRORED_REPEAT, GL_REPEAT };
    u32 pk = (m0 & 0xFF) | 0x80000000u; if (e->params == pk) return; e->params = pk;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap[m0 & 3]); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap[(m0 >> 2) & 3]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, (m0 & 0x10) ? GL_LINEAR : GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, ((m0 >> 5) & 7) >= 4 ? GL_LINEAR : GL_NEAREST);
}
static void textures_bind(void)
{
    for (int i = 0; i < 8; i++) {
        if (!shader_uses_map(i)) continue;
        int flip; TexEnt *e = tex_resolve(i, &flip);
        glActiveTexture(GL_TEXTURE0 + i);
        tex_flipped[i] = flip;
        if (!e) { glBindTexture(GL_TEXTURE_2D, 0); continue; }
        glBindTexture(GL_TEXTURE_2D, e->tex);
        tex_params(e, bp[0x80 + (i < 4 ? 0 : 0x20) + (i & 3)]);
    }
    glActiveTexture(GL_TEXTURE0);
}
