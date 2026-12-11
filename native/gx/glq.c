/* Threaded OpenGL: the renderer's GL calls are recorded into a command queue and run on a render thread that
 * owns the context, so the game (and the GX decoding) run on one core while the driver works on another.
 * Every GL function the renderer uses is a pointer (glfuncs.h); glq_start() swaps them for the recording
 * stubs below. Object names are virtual (handed out at once, mapped to the real ones on the render thread);
 * calls that return something (queries, compile status, read-backs) wait for the render thread. */
#include "glfuncs.h"
#include "../host/plat.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
static void yield_(void) { SwitchToThread(); }
static void nap_(void) { Sleep(1); }
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
static void yield_(void) { sched_yield(); }
static void nap_(void) { struct timespec t = { 0, 500000 }; nanosleep(&t, NULL); }
#endif
double plat_time(void);

/* the real functions */
#define GLQ_REAL(ret, name, args) static PFN_##name r_##name;
GL_FUNCS(GLQ_REAL)
#undef GLQ_REAL

enum { OP_WRAP = 1, OP_VIEWPORT, OP_SCISSOR, OP_ENABLE, OP_DISABLE, OP_CLEARCOLOR, OP_CLEARDEPTH, OP_CLEAR, OP_COLORMASK, OP_DEPTHMASK,
       OP_DEPTHFUNC, OP_BLENDFUNC, OP_BLENDEQ, OP_CULLFACE, OP_FRONTFACE, OP_LOGICOP, OP_PIXELSTORE, OP_GENTEX, OP_DELTEX, OP_BINDTEX,
       OP_TEXIMAGE, OP_TEXPARAM, OP_ACTIVETEX, OP_COPYTEXSUB, OP_GENFB, OP_BINDFB, OP_FBTEX, OP_BLITFB, OP_GENBUF, OP_BINDBUF, OP_BUFDATA,
       OP_GENVAO, OP_BINDVAO, OP_ENABLEATTR, OP_ATTRPTR, OP_ATTRIPTR, OP_DRAWARRAYS, OP_DRAWELEMSBV, OP_CREATESHADER, OP_SHADERSRC, OP_COMPILE,
       OP_CREATEPROG, OP_ATTACH, OP_LINK, OP_USEPROG, OP_UNIF1I, OP_UNIF4FV, OP_UNIF4IV, OP_BINDATTRLOC, OP_BINDFRAGLOC, OP_UBBINDING,
       OP_MAPWRITE, OP_BINDBUFRANGE, OP_BINDBUFBASE, OP_BUFSUB, OP_SYNC, OP_PRESENT, OP_ATTRI4UI };

typedef struct { uint32_t op, size; } Hdr;
#define QSZ ((size_t)128 << 20)
static uint8_t *q;
static _Atomic size_t q_r, q_w;                 /* consumer / producer positions */
static _Atomic uint64_t q_done, presents_done;  /* commands and presents finished by the render thread */
static uint64_t q_seq, presents_sent;
static _Atomic int running;
static GLuint vmap[1 << 20]; static GLuint vnext = 1;
static double busy_s, swap_s;          /* the render thread's work; time spent holding and swapping frames (not counted as work) */
static double pr_last, pr_sum, pr_max, pr_min = 1e9; static int pr_n, pr_late;
/* swap gaps since the last call: average, shortest, longest (ms), and how many were longer than 20 ms */
void glq_pacing(double *avg, double *mn, double *mx, int *late) { *avg = pr_n ? pr_sum / pr_n : 0; *mn = pr_n ? pr_min : 0; *mx = pr_max; *late = pr_late; pr_n = 0; pr_sum = 0; pr_max = 0; pr_min = 1e9; pr_late = 0; }

static size_t al16(size_t n) { return (n + 15) & ~(size_t)15; }
static uint8_t *reserve(size_t n)
{
    n = al16(n);
    for (int spins = 0;; spins++) {
        size_t w = atomic_load_explicit(&q_w, memory_order_relaxed), r = atomic_load_explicit(&q_r, memory_order_acquire);
        if (w >= r) {
            if (QSZ - w >= n + sizeof(Hdr)) return q + w;
            if (r > n) { ((Hdr *)(q + w))->op = OP_WRAP; ((Hdr *)(q + w))->size = 0; atomic_store_explicit(&q_w, 0, memory_order_release); continue; }
        } else if (r - w > n) return q + w;
        if (spins > 64) yield_();
    }
}
static void publish(uint8_t *p, uint32_t op, size_t n)
{
    ((Hdr *)p)->op = op; ((Hdr *)p)->size = (uint32_t)al16(n);
    q_seq++;
    atomic_store_explicit(&q_w, (size_t)(p - q) + al16(n), memory_order_release);
}
static void wait_done(void) { for (int s = 0; atomic_load_explicit(&q_done, memory_order_acquire) < q_seq; s++) if (s > 64) yield_(); }
#define CMD(T) T *c = (T *)reserve(sizeof(T))
#define V(n) ((n) ? vmap[n] : 0)
static GLuint vnew(void) { return vnext < (1u << 20) - 1 ? vnext++ : 0; }

/* ---- argument records ---- */
typedef struct { Hdr h; int a[4]; } C4i;
typedef struct { Hdr h; float f[4]; } C4f;
typedef struct { Hdr h; double d; } C1d;
typedef struct { Hdr h; int a[12]; const void *p; size_t n; } CBig;   /* followed by n bytes of data when copied */

#define STUB0(name, OP) static void GLAPIENTRY s_##name(void) { CMD(C4i); publish((uint8_t *)c, OP, sizeof *c); }
#define STUB1(name, OP, T1) static void GLAPIENTRY s_##name(T1 a) { CMD(C4i); c->a[0] = (int)a; publish((uint8_t *)c, OP, sizeof *c); }
#define STUB2(name, OP, T1, T2) static void GLAPIENTRY s_##name(T1 a, T2 b) { CMD(C4i); c->a[0] = (int)a; c->a[1] = (int)b; publish((uint8_t *)c, OP, sizeof *c); }
#define STUB3(name, OP, T1, T2, T3) static void GLAPIENTRY s_##name(T1 a, T2 b, T3 d) { CMD(C4i); c->a[0] = (int)a; c->a[1] = (int)b; c->a[2] = (int)d; publish((uint8_t *)c, OP, sizeof *c); }
#define STUB4(name, OP, T1, T2, T3, T4) static void GLAPIENTRY s_##name(T1 a, T2 b, T3 d, T4 e) { CMD(C4i); c->a[0] = (int)a; c->a[1] = (int)b; c->a[2] = (int)d; c->a[3] = (int)e; publish((uint8_t *)c, OP, sizeof *c); }
STUB4(glViewport, OP_VIEWPORT, GLint, GLint, GLsizei, GLsizei)
STUB4(glScissor, OP_SCISSOR, GLint, GLint, GLsizei, GLsizei)
STUB1(glEnable, OP_ENABLE, GLenum) STUB1(glDisable, OP_DISABLE, GLenum)
static void GLAPIENTRY s_glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { CMD(C4f); c->f[0] = r; c->f[1] = g; c->f[2] = b; c->f[3] = a; publish((uint8_t *)c, OP_CLEARCOLOR, sizeof *c); }
static void GLAPIENTRY s_glClearDepth(double d) { CMD(C1d); c->d = d; publish((uint8_t *)c, OP_CLEARDEPTH, sizeof *c); }
STUB1(glClear, OP_CLEAR, GLbitfield)
STUB4(glColorMask, OP_COLORMASK, GLboolean, GLboolean, GLboolean, GLboolean)
STUB1(glDepthMask, OP_DEPTHMASK, GLboolean) STUB1(glDepthFunc, OP_DEPTHFUNC, GLenum)
STUB2(glBlendFunc, OP_BLENDFUNC, GLenum, GLenum) STUB1(glBlendEquation, OP_BLENDEQ, GLenum)
STUB1(glCullFace, OP_CULLFACE, GLenum) STUB1(glFrontFace, OP_FRONTFACE, GLenum) STUB1(glLogicOp, OP_LOGICOP, GLenum)
STUB2(glPixelStorei, OP_PIXELSTORE, GLenum, GLint)
STUB2(glBindTexture, OP_BINDTEX, GLenum, GLuint)
STUB3(glTexParameteri, OP_TEXPARAM, GLenum, GLenum, GLint) STUB1(glActiveTexture, OP_ACTIVETEX, GLenum)
STUB2(glBindFramebuffer, OP_BINDFB, GLenum, GLuint)
STUB2(glBindBuffer, OP_BINDBUF, GLenum, GLuint) STUB1(glBindVertexArray, OP_BINDVAO, GLuint)
STUB1(glEnableVertexAttribArray, OP_ENABLEATTR, GLuint)
STUB3(glDrawArrays, OP_DRAWARRAYS, GLenum, GLint, GLsizei)
STUB1(glCompileShader, OP_COMPILE, GLuint) STUB2(glAttachShader, OP_ATTACH, GLuint, GLuint) STUB1(glLinkProgram, OP_LINK, GLuint)
STUB1(glUseProgram, OP_USEPROG, GLuint) STUB2(glUniform1i, OP_UNIF1I, GLint, GLint)
STUB3(glUniformBlockBinding, OP_UBBINDING, GLuint, GLuint, GLuint)
STUB3(glBindBufferBase, OP_BINDBUFBASE, GLenum, GLuint, GLuint)

static void gen(GLsizei n, GLuint *out, int op) { CMD(CBig); c->a[0] = n; for (int i = 0; i < n && i < 8; i++) { out[i] = vnew(); c->a[1 + i] = (int)out[i]; } publish((uint8_t *)c, op, sizeof *c); }
static void GLAPIENTRY s_glGenTextures(GLsizei n, GLuint *o) { gen(n, o, OP_GENTEX); }
static void GLAPIENTRY s_glGenFramebuffers(GLsizei n, GLuint *o) { gen(n, o, OP_GENFB); }
static void GLAPIENTRY s_glGenBuffers(GLsizei n, GLuint *o) { gen(n, o, OP_GENBUF); }
static void GLAPIENTRY s_glGenVertexArrays(GLsizei n, GLuint *o) { gen(n, o, OP_GENVAO); }
static void GLAPIENTRY s_glDeleteTextures(GLsizei n, const GLuint *t) { CMD(CBig); c->a[0] = n; for (int i = 0; i < n && i < 8; i++) c->a[1 + i] = (int)t[i]; publish((uint8_t *)c, OP_DELTEX, sizeof *c); }
static GLuint GLAPIENTRY s_glCreateShader(GLenum t) { CMD(C4i); GLuint v = vnew(); c->a[0] = (int)t; c->a[1] = (int)v; publish((uint8_t *)c, OP_CREATESHADER, sizeof *c); return v; }
static GLuint GLAPIENTRY s_glCreateProgram(void) { CMD(C4i); GLuint v = vnew(); c->a[0] = (int)v; publish((uint8_t *)c, OP_CREATEPROG, sizeof *c); return v; }

static void big(int op, const int *a, int na, const void *data, size_t n)
{
    CBig *c = (CBig *)reserve(sizeof(CBig) + n);
    memcpy(c->a, a, sizeof(int) * (size_t)na); c->n = data ? n : 0; c->p = NULL;
    if (data && n) memcpy(c + 1, data, n);
    publish((uint8_t *)c, op, sizeof(CBig) + (data ? n : 0));
}
static void GLAPIENTRY s_glTexImage2D(GLenum t, GLint l, GLint f, GLsizei w, GLsizei h, GLint b, GLenum fm, GLenum ty, const void *d)
{ int a[8] = { (int)t, l, f, w, h, b, (int)fm, (int)ty }; big(OP_TEXIMAGE, a, 8, d, (size_t)w * h * 4); }
static void GLAPIENTRY s_glCopyTexSubImage2D(GLenum t, GLint l, GLint xo, GLint yo, GLint x, GLint y, GLsizei w, GLsizei h)
{ int a[8] = { (int)t, l, xo, yo, x, y, w, h }; big(OP_COPYTEXSUB, a, 8, NULL, 0); }
static void GLAPIENTRY s_glFramebufferTexture2D(GLenum t, GLenum at, GLenum tt, GLuint tex, GLint l)
{ int a[5] = { (int)t, (int)at, (int)tt, (int)tex, l }; big(OP_FBTEX, a, 5, NULL, 0); }
static void GLAPIENTRY s_glBlitFramebuffer(GLint a0, GLint a1, GLint a2, GLint a3, GLint b0, GLint b1, GLint b2, GLint b3, GLbitfield m, GLenum f)
{ int a[10] = { a0, a1, a2, a3, b0, b1, b2, b3, (int)m, (int)f }; big(OP_BLITFB, a, 10, NULL, 0); }
static void GLAPIENTRY s_glBufferData(GLenum t, GLsizeiptr n, const void *d, GLenum u)
{ CBig *c = (CBig *)reserve(sizeof(CBig) + (d ? (size_t)n : 0)); c->a[0] = (int)t; c->a[1] = (int)u; c->n = (size_t)n; c->p = d;
  if (d) memcpy(c + 1, d, (size_t)n); publish((uint8_t *)c, OP_BUFDATA, sizeof(CBig) + (d ? (size_t)n : 0)); }
static void GLAPIENTRY s_glBufferSubData(GLenum t, GLintptr o, GLsizeiptr n, const void *d)
{ CBig *c = (CBig *)reserve(sizeof(CBig) + (size_t)n); c->a[0] = (int)t; c->a[1] = (int)o; c->n = (size_t)n; memcpy(c + 1, d, (size_t)n); publish((uint8_t *)c, OP_BUFSUB, sizeof(CBig) + (size_t)n); }
static void GLAPIENTRY s_glVertexAttribPointer(GLuint i, GLint s, GLenum t, GLboolean nm, GLsizei st, const void *p)
{ CBig *c = (CBig *)reserve(sizeof(CBig)); c->a[0] = (int)i; c->a[1] = s; c->a[2] = (int)t; c->a[3] = nm; c->a[4] = st; c->p = p; publish((uint8_t *)c, OP_ATTRPTR, sizeof(CBig)); }
static void GLAPIENTRY s_glVertexAttribIPointer(GLuint i, GLint s, GLenum t, GLsizei st, const void *p)
{ CBig *c = (CBig *)reserve(sizeof(CBig)); c->a[0] = (int)i; c->a[1] = s; c->a[2] = (int)t; c->a[4] = st; c->p = p; publish((uint8_t *)c, OP_ATTRIPTR, sizeof(CBig)); }
static void GLAPIENTRY s_glDrawElementsBaseVertex(GLenum m, GLsizei n, GLenum t, const void *o, GLint bv)
{ CBig *c = (CBig *)reserve(sizeof(CBig)); c->a[0] = (int)m; c->a[1] = n; c->a[2] = (int)t; c->a[3] = bv; c->p = o; publish((uint8_t *)c, OP_DRAWELEMSBV, sizeof(CBig)); }
static void GLAPIENTRY s_glVertexAttribI4ui(GLuint i, GLuint x, GLuint y, GLuint z, GLuint w)
{ CBig *c = (CBig *)reserve(sizeof(CBig)); c->a[0] = (int)i; c->a[1] = (int)x; c->a[2] = (int)y; c->a[3] = (int)z; c->a[4] = (int)w; publish((uint8_t *)c, OP_ATTRI4UI, sizeof(CBig)); }
static void GLAPIENTRY s_glShaderSource(GLuint s, GLsizei n, const GLchar *const *str, const GLint *len)
{ size_t tot = 0; for (int i = 0; i < n; i++) tot += len ? (size_t)len[i] : strlen(str[i]);
  CBig *c = (CBig *)reserve(sizeof(CBig) + tot + 1); c->a[0] = (int)s; c->n = tot; char *d = (char *)(c + 1);
  for (int i = 0; i < n; i++) { size_t l = len ? (size_t)len[i] : strlen(str[i]); memcpy(d, str[i], l); d += l; } *d = 0;
  publish((uint8_t *)c, OP_SHADERSRC, sizeof(CBig) + tot + 1); }
static void GLAPIENTRY s_glUniform4fv(GLint l, GLsizei n, const GLfloat *v) { int a[2] = { l, n }; big(OP_UNIF4FV, a, 2, v, (size_t)n * 16); }
static void GLAPIENTRY s_glUniform4iv(GLint l, GLsizei n, const GLint *v) { int a[2] = { l, n }; big(OP_UNIF4IV, a, 2, v, (size_t)n * 16); }
static void GLAPIENTRY s_glBindAttribLocation(GLuint p, GLuint i, const GLchar *nm) { int a[2] = { (int)p, (int)i }; big(OP_BINDATTRLOC, a, 2, nm, strlen(nm) + 1); }
static void GLAPIENTRY s_glBindFragDataLocation(GLuint p, GLuint i, const GLchar *nm) { int a[2] = { (int)p, (int)i }; big(OP_BINDFRAGLOC, a, 2, nm, strlen(nm) + 1); }
static void GLAPIENTRY s_glBindBufferRange(GLenum t, GLuint i, GLuint b, GLintptr o, GLsizeiptr s)
{ CBig *c = (CBig *)reserve(sizeof(CBig)); c->a[0] = (int)t; c->a[1] = (int)i; c->a[2] = (int)b; c->a[3] = (int)o; c->n = (size_t)s; publish((uint8_t *)c, OP_BINDBUFRANGE, sizeof(CBig)); }

/* map for writing: the data goes into the queue, the render thread copies it into a real mapping */
static CBig *map_cmd;
static void *GLAPIENTRY s_glMapBufferRange(GLenum t, GLintptr o, GLsizeiptr n, GLbitfield f)
{ map_cmd = (CBig *)reserve(sizeof(CBig) + (size_t)n); map_cmd->a[0] = (int)t; map_cmd->a[1] = (int)o; map_cmd->a[2] = (int)f; map_cmd->n = (size_t)n; return map_cmd + 1; }
static GLboolean GLAPIENTRY s_glUnmapBuffer(GLenum t) { (void)t; if (map_cmd) publish((uint8_t *)map_cmd, OP_MAPWRITE, sizeof(CBig) + map_cmd->n); map_cmd = NULL; return 1; }

/* calls that need an answer: run on the render thread while this one waits */
enum { SY_GETSHADERIV, SY_SHADERLOG, SY_GETPROGIV, SY_PROGLOG, SY_UNIFLOC, SY_UBINDEX, SY_FBSTATUS, SY_GETERROR, SY_FINISH, SY_GETINTV, SY_READPIXELS };
typedef struct { Hdr h; int k; int a[8]; const void *p0; void *out; int ret; } CSync;
static int sync_call(int k, const int *a, int na, const void *p0, void *out)
{
    CSync *c = (CSync *)reserve(sizeof(CSync)); c->k = k; if (na) memcpy(c->a, a, sizeof(int) * (size_t)na); c->p0 = p0; c->out = out; c->ret = 0;
    publish((uint8_t *)c, OP_SYNC, sizeof(CSync));
    wait_done();                       /* the slot is not reused before this thread writes again */
    return *(volatile int *)&c->ret;
}
static void GLAPIENTRY s_glGetShaderiv(GLuint s, GLenum p, GLint *o) { int a[2] = { (int)s, (int)p }; sync_call(SY_GETSHADERIV, a, 2, NULL, o); }
static void GLAPIENTRY s_glGetShaderInfoLog(GLuint s, GLsizei n, GLsizei *l, GLchar *o) { int a[2] = { (int)s, n }; sync_call(SY_SHADERLOG, a, 2, l, o); }
static void GLAPIENTRY s_glGetProgramiv(GLuint s, GLenum p, GLint *o) { int a[2] = { (int)s, (int)p }; sync_call(SY_GETPROGIV, a, 2, NULL, o); }
static void GLAPIENTRY s_glGetProgramInfoLog(GLuint s, GLsizei n, GLsizei *l, GLchar *o) { int a[2] = { (int)s, n }; sync_call(SY_PROGLOG, a, 2, l, o); }
static GLint GLAPIENTRY s_glGetUniformLocation(GLuint p, const GLchar *n) { int a[1] = { (int)p }; return sync_call(SY_UNIFLOC, a, 1, n, NULL); }
static GLuint GLAPIENTRY s_glGetUniformBlockIndex(GLuint p, const GLchar *n) { int a[1] = { (int)p }; return (GLuint)sync_call(SY_UBINDEX, a, 1, n, NULL); }
static GLenum GLAPIENTRY s_glCheckFramebufferStatus(GLenum t) { int a[1] = { (int)t }; return (GLenum)sync_call(SY_FBSTATUS, a, 1, NULL, NULL); }
static GLenum GLAPIENTRY s_glGetError(void) { return (GLenum)sync_call(SY_GETERROR, NULL, 0, NULL, NULL); }
static void GLAPIENTRY s_glFinish(void) { sync_call(SY_FINISH, NULL, 0, NULL, NULL); }
static void GLAPIENTRY s_glGetIntegerv(GLenum p, GLint *o) { int a[1] = { (int)p }; sync_call(SY_GETINTV, a, 1, NULL, o); }
static void GLAPIENTRY s_glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, void *o)
{ int a[6] = { x, y, w, h, (int)f, (int)t }; sync_call(SY_READPIXELS, a, 6, NULL, o); }

/* GPU time: a GL_TIME_ELAPSED query around each frame's commands (present to present), read back a few frames
   later so the render thread never waits for it. Once a second the render thread logs its GL work, the GPU's time
   and the swap wait (MOHF_GPULOG=0: off). */
static GLuint gq[8]; static int gq_on = -1, gq_cur, gq_pend[8]; static double gpu_s, gpu_t0, gpu_l, busy_l, swap_l; static int gpu_frames;
static void gpu_frame(void)
{
    if (gq_on < 0) { const char *e = getenv("MOHF_GPULOG"); gq_on = !(e && e[0] == '0') && r_glGenQueries && r_glBeginQuery; if (gq_on) { r_glGenQueries(8, gq); r_glBeginQuery(GL_TIME_ELAPSED, gq[0]); gq_pend[0] = 1; gpu_t0 = plat_time(); } return; }
    if (!gq_on) return;
    r_glEndQuery(GL_TIME_ELAPSED);
    for (int i = 0; i < 8; i++) if (gq_pend[i] && i != gq_cur) {
        GLint av = 0; r_glGetQueryObjectiv(gq[i], GL_QUERY_RESULT_AVAILABLE, &av);
        if (av) { uint64_t ns = 0; r_glGetQueryObjectui64v(gq[i], GL_QUERY_RESULT, &ns); gpu_s += ns * 1e-9; gq_pend[i] = 0; }
    }
    int nx = (gq_cur + 1) & 7;
    if (gq_pend[nx]) { uint64_t ns = 0; r_glGetQueryObjectui64v(gq[nx], GL_QUERY_RESULT, &ns); gpu_s += ns * 1e-9; gq_pend[nx] = 0; }  /* (8 behind: waits) */
    gq_cur = nx; r_glBeginQuery(GL_TIME_ELAPSED, gq[gq_cur]); gq_pend[gq_cur] = 1; gpu_frames++;
    double t = plat_time();
    if (t - gpu_t0 >= 1.0) {
        double dt = t - gpu_t0;
        fprintf(stderr, "render: %d frames, gpu %.0f ms/s (%.2f ms a frame), gl calls %.0f ms/s, swap wait %.0f ms/s\n", gpu_frames,
                (gpu_s - gpu_l) * 1000 / dt, gpu_frames ? (gpu_s - gpu_l) * 1000 / gpu_frames : 0, (busy_s - swap_s - busy_l) * 1000 / dt, (swap_s - swap_l) * 1000 / dt);
        gpu_l = gpu_s; busy_l = busy_s - swap_s; swap_l = swap_s; gpu_frames = 0; gpu_t0 = t;
    }
}
/* ---- the render thread ---- */
static void run(const uint8_t *p)
{
    const Hdr *h = (const Hdr *)p; const C4i *c = (const C4i *)p; const CBig *b = (const CBig *)p; const int *a = c->a;
    switch (h->op) {
    case OP_VIEWPORT: r_glViewport(a[0], a[1], a[2], a[3]); break;
    case OP_SCISSOR: r_glScissor(a[0], a[1], a[2], a[3]); break;
    case OP_ENABLE: r_glEnable((GLenum)a[0]); break;
    case OP_DISABLE: r_glDisable((GLenum)a[0]); break;
    case OP_CLEARCOLOR: { const C4f *f = (const C4f *)p; r_glClearColor(f->f[0], f->f[1], f->f[2], f->f[3]); break; }
    case OP_CLEARDEPTH: r_glClearDepth(((const C1d *)p)->d); break;
    case OP_CLEAR: r_glClear((GLbitfield)a[0]); break;
    case OP_COLORMASK: r_glColorMask((GLboolean)a[0], (GLboolean)a[1], (GLboolean)a[2], (GLboolean)a[3]); break;
    case OP_DEPTHMASK: r_glDepthMask((GLboolean)a[0]); break;
    case OP_DEPTHFUNC: r_glDepthFunc((GLenum)a[0]); break;
    case OP_BLENDFUNC: r_glBlendFunc((GLenum)a[0], (GLenum)a[1]); break;
    case OP_BLENDEQ: r_glBlendEquation((GLenum)a[0]); break;
    case OP_CULLFACE: r_glCullFace((GLenum)a[0]); break;
    case OP_FRONTFACE: r_glFrontFace((GLenum)a[0]); break;
    case OP_LOGICOP: r_glLogicOp((GLenum)a[0]); break;
    case OP_PIXELSTORE: r_glPixelStorei((GLenum)a[0], a[1]); break;
    case OP_GENTEX: case OP_GENFB: case OP_GENBUF: case OP_GENVAO: {
        GLuint t[8]; int n = b->a[0] > 8 ? 8 : b->a[0];
        if (h->op == OP_GENTEX) r_glGenTextures(n, t); else if (h->op == OP_GENFB) r_glGenFramebuffers(n, t);
        else if (h->op == OP_GENBUF) r_glGenBuffers(n, t); else r_glGenVertexArrays(n, t);
        for (int i = 0; i < n; i++) vmap[b->a[1 + i]] = t[i];
        break; }
    case OP_DELTEX: { GLuint t[8]; int n = b->a[0] > 8 ? 8 : b->a[0]; for (int i = 0; i < n; i++) t[i] = V(b->a[1 + i]); r_glDeleteTextures(n, t); break; }
    case OP_BINDTEX: r_glBindTexture((GLenum)a[0], V(a[1])); break;
    case OP_TEXIMAGE: r_glTexImage2D((GLenum)b->a[0], b->a[1], b->a[2], b->a[3], b->a[4], b->a[5], (GLenum)b->a[6], (GLenum)b->a[7], b->n ? (const void *)(b + 1) : NULL); break;
    case OP_TEXPARAM: r_glTexParameteri((GLenum)a[0], (GLenum)a[1], a[2]); break;
    case OP_ACTIVETEX: r_glActiveTexture((GLenum)a[0]); break;
    case OP_COPYTEXSUB: r_glCopyTexSubImage2D((GLenum)b->a[0], b->a[1], b->a[2], b->a[3], b->a[4], b->a[5], b->a[6], b->a[7]); break;
    case OP_BINDFB: r_glBindFramebuffer((GLenum)a[0], V(a[1])); break;
    case OP_FBTEX: r_glFramebufferTexture2D((GLenum)b->a[0], (GLenum)b->a[1], (GLenum)b->a[2], V(b->a[3]), b->a[4]); break;
    case OP_BLITFB: r_glBlitFramebuffer(b->a[0], b->a[1], b->a[2], b->a[3], b->a[4], b->a[5], b->a[6], b->a[7], (GLbitfield)b->a[8], (GLenum)b->a[9]); break;
    case OP_BINDBUF: r_glBindBuffer((GLenum)a[0], V(a[1])); break;
    case OP_BUFDATA: r_glBufferData((GLenum)b->a[0], (GLsizeiptr)b->n, b->p ? (const void *)(b + 1) : NULL, (GLenum)b->a[1]); break;
    case OP_BUFSUB: r_glBufferSubData((GLenum)b->a[0], (GLintptr)b->a[1], (GLsizeiptr)b->n, b + 1); break;
    case OP_MAPWRITE: { void *m = r_glMapBufferRange((GLenum)b->a[0], (GLintptr)b->a[1], (GLsizeiptr)b->n, (GLbitfield)b->a[2]);
        if (m) { memcpy(m, b + 1, b->n); r_glUnmapBuffer((GLenum)b->a[0]); } break; }
    case OP_BINDVAO: r_glBindVertexArray(V(a[0])); break;
    case OP_ENABLEATTR: r_glEnableVertexAttribArray((GLuint)a[0]); break;
    case OP_ATTRPTR: r_glVertexAttribPointer((GLuint)b->a[0], b->a[1], (GLenum)b->a[2], (GLboolean)b->a[3], b->a[4], b->p); break;
    case OP_ATTRIPTR: r_glVertexAttribIPointer((GLuint)b->a[0], b->a[1], (GLenum)b->a[2], b->a[4], b->p); break;
    case OP_DRAWARRAYS: r_glDrawArrays((GLenum)a[0], a[1], a[2]); break;
    case OP_ATTRI4UI: r_glVertexAttribI4ui((GLuint)b->a[0], (GLuint)b->a[1], (GLuint)b->a[2], (GLuint)b->a[3], (GLuint)b->a[4]); break;
    case OP_DRAWELEMSBV: r_glDrawElementsBaseVertex((GLenum)b->a[0], b->a[1], (GLenum)b->a[2], b->p, b->a[3]); break;
    case OP_CREATESHADER: vmap[a[1]] = r_glCreateShader((GLenum)a[0]); break;
    case OP_SHADERSRC: { const GLchar *s = (const GLchar *)(b + 1); r_glShaderSource(V(b->a[0]), 1, &s, NULL); break; }
    case OP_COMPILE: r_glCompileShader(V(a[0])); break;
    case OP_CREATEPROG: vmap[a[0]] = r_glCreateProgram(); break;
    case OP_ATTACH: r_glAttachShader(V(a[0]), V(a[1])); break;
    case OP_LINK: r_glLinkProgram(V(a[0])); break;
    case OP_USEPROG: r_glUseProgram(V(a[0])); break;
    case OP_UNIF1I: r_glUniform1i(a[0], a[1]); break;
    case OP_UNIF4FV: r_glUniform4fv(b->a[0], b->a[1], (const GLfloat *)(b + 1)); break;
    case OP_UNIF4IV: r_glUniform4iv(b->a[0], b->a[1], (const GLint *)(b + 1)); break;
    case OP_BINDATTRLOC: r_glBindAttribLocation(V(b->a[0]), (GLuint)b->a[1], (const GLchar *)(b + 1)); break;
    case OP_BINDFRAGLOC: r_glBindFragDataLocation(V(b->a[0]), (GLuint)b->a[1], (const GLchar *)(b + 1)); break;
    case OP_UBBINDING: r_glUniformBlockBinding(V(a[0]), (GLuint)a[1], (GLuint)a[2]); break;
    case OP_BINDBUFRANGE: r_glBindBufferRange((GLenum)b->a[0], (GLuint)b->a[1], V(b->a[2]), (GLintptr)b->a[3], (GLsizeiptr)b->n); break;
    case OP_BINDBUFBASE: r_glBindBufferBase((GLenum)a[0], (GLuint)a[1], V(a[2])); break;
    case OP_SYNC: { CSync *s = (CSync *)p;
        switch (s->k) {
        case SY_GETSHADERIV: r_glGetShaderiv(V(s->a[0]), (GLenum)s->a[1], (GLint *)s->out); break;
        case SY_SHADERLOG: r_glGetShaderInfoLog(V(s->a[0]), s->a[1], (GLsizei *)s->p0, (GLchar *)s->out); break;
        case SY_GETPROGIV: r_glGetProgramiv(V(s->a[0]), (GLenum)s->a[1], (GLint *)s->out); break;
        case SY_PROGLOG: r_glGetProgramInfoLog(V(s->a[0]), s->a[1], (GLsizei *)s->p0, (GLchar *)s->out); break;
        case SY_UNIFLOC: s->ret = r_glGetUniformLocation(V(s->a[0]), (const GLchar *)s->p0); break;
        case SY_UBINDEX: s->ret = (int)r_glGetUniformBlockIndex(V(s->a[0]), (const GLchar *)s->p0); break;
        case SY_FBSTATUS: s->ret = (int)r_glCheckFramebufferStatus((GLenum)s->a[0]); break;
        case SY_GETERROR: s->ret = (int)r_glGetError(); break;
        case SY_FINISH: r_glFinish(); break;
        case SY_GETINTV: r_glGetIntegerv((GLenum)s->a[0], (GLint *)s->out); break;
        case SY_READPIXELS: r_glReadPixels(s->a[0], s->a[1], s->a[2], s->a[3], (GLenum)s->a[4], (GLenum)s->a[5], s->out); break;
        }
        break; }
    case OP_PRESENT: { double ts = plat_time();
        /* even frame pacing: hold the swap until the frame's time (the game thread's clock for that field, plus the
           time the pipeline needs), so frames reach the screen at steady 1/60 s steps however the work was spread */
        { double at; memcpy(&at, a, sizeof at);
          /* never hold a frame more than 50 ms: a swap time far ahead (the clock jumped) froze the picture while the game ran on */
          if (at > 0) { double now = plat_time(); if (at - now > 0.05) { static int lg; if (lg++ < 20) fprintf(stderr, "present: swap time %.3f s ahead, shown now\n", at - now); at = now; }
                        if (at - now > 0.0025) plat_sleep(at - now - 0.0015); while (plat_time() < at) {} } }
        gpu_frame();
        plat_present(); atomic_fetch_add(&presents_done, 1);
        /* pacing statistics for the title line: the gaps between buffer swaps */
        double t = plat_time(); if (pr_last > 0) { double g = (t - pr_last) * 1000; pr_n++; pr_sum += g; if (g > pr_max) pr_max = g; if (g < pr_min) pr_min = g; if (g > 20) pr_late++; }
        pr_last = t; swap_s += t - ts; break; }
    }
}
#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID unused)
#else
static void *thread_main(void *unused)
#endif
{
    (void)unused;
    plat_gl_acquire();
    double idle_since = plat_time();
    for (int spins = 0;;) {
        size_t r = atomic_load_explicit(&q_r, memory_order_relaxed), w = atomic_load_explicit(&q_w, memory_order_acquire);
        if (r == w) {
            if (!atomic_load(&running)) break;
            if (++spins > 2000) { if (plat_time() - idle_since > 0.002) nap_(); else yield_(); }
            continue;
        }
        /* everything queued so far, then the positions once; the clock is read once per run of commands (reading it
           can cost about a microsecond on some PCs, and once per command was a large part of this thread's time) */
        double t0 = spins ? plat_time() : idle_since; spins = 0; uint64_t done = 0;
        while (r != w) {
            const Hdr *h = (const Hdr *)(q + r);
            if (h->op == OP_WRAP) { r = 0; continue; }
            run(q + r);
            r += h->size; done++;
            if ((done & 255) == 0) { atomic_store_explicit(&q_r, r, memory_order_release); atomic_fetch_add_explicit(&q_done, 256, memory_order_release); done = 0; }
        }
        atomic_store_explicit(&q_r, r, memory_order_release);
        atomic_fetch_add_explicit(&q_done, done, memory_order_release);
        double t1 = plat_time(); busy_s += t1 - t0; idle_since = t1;
    }
    return 0;
}

static int active;
int glq_active(void) { return active; }
/* the render thread's time in GL calls (the time it holds a frame for its swap time and in the swap itself is left out:
   with vsync or a frame cap it is waiting, and counting it made the thread look busy all the time) */
double glq_busy(void) { return busy_s - swap_s; }
double glq_swap(void) { return swap_s; }
/* move the context to the render thread and route the GL calls through the queue */
int glq_start(void)
{
    q = malloc(QSZ); if (!q) return 0;
#define GLQ_SAVE(ret, name, args) r_##name = name;
    GL_FUNCS(GLQ_SAVE)
#undef GLQ_SAVE
    /* virtual names for the objects created so far are their real names */
    for (GLuint i = 0; i < (1u << 20); i++) vmap[i] = i;
    vnext = 1u << 16;                                       /* well above anything created during init */
#define SW(name) name = s_##name;
    SW(glViewport) SW(glScissor) SW(glEnable) SW(glDisable) SW(glClearColor) SW(glClearDepth) SW(glClear) SW(glColorMask) SW(glDepthMask)
    SW(glDepthFunc) SW(glBlendFunc) SW(glBlendEquation) SW(glCullFace) SW(glFrontFace) SW(glLogicOp) SW(glReadPixels) SW(glPixelStorei)
    SW(glGenTextures) SW(glDeleteTextures) SW(glBindTexture) SW(glTexImage2D) SW(glTexParameteri) SW(glActiveTexture) SW(glCopyTexSubImage2D)
    SW(glGenFramebuffers) SW(glBindFramebuffer) SW(glFramebufferTexture2D) SW(glCheckFramebufferStatus) SW(glBlitFramebuffer)
    SW(glGenBuffers) SW(glBindBuffer) SW(glBufferData) SW(glGenVertexArrays) SW(glBindVertexArray) SW(glEnableVertexAttribArray)
    SW(glVertexAttribPointer) SW(glDrawArrays) SW(glDrawElementsBaseVertex) SW(glCreateShader) SW(glShaderSource) SW(glCompileShader)
    SW(glGetShaderiv) SW(glGetShaderInfoLog) SW(glCreateProgram) SW(glAttachShader) SW(glLinkProgram) SW(glGetProgramiv) SW(glGetProgramInfoLog)
    SW(glUseProgram) SW(glGetUniformLocation) SW(glUniform1i) SW(glUniform4fv) SW(glUniform4iv) SW(glBindAttribLocation) SW(glBindFragDataLocation)
    SW(glGetError) SW(glFinish) SW(glGetUniformBlockIndex) SW(glUniformBlockBinding) SW(glMapBufferRange) SW(glUnmapBuffer) SW(glBindBufferRange)
    SW(glBindBufferBase) SW(glBufferSubData) SW(glVertexAttribIPointer) SW(glGetIntegerv) SW(glVertexAttribI4ui)
#undef SW
    plat_gl_release();
    atomic_store(&running, 1); active = 1;
#ifdef _WIN32
    if (!CreateThread(NULL, 0, thread_main, NULL, 0, NULL)) return 0;
#else
    pthread_t t; if (pthread_create(&t, NULL, thread_main, NULL)) return 0;
#endif
    return 1;
}
/* present on the render thread; keep at most two frames in flight */
void glq_present_at(double at)          /* at: when to swap (plat_time), 0 = at once */
{
    CMD(C4i); memcpy(c->a, &at, sizeof at); publish((uint8_t *)c, OP_PRESENT, sizeof *c); presents_sent++;
    for (int s = 0; presents_sent - atomic_load(&presents_done) > 2; s++) if (s > 64) yield_();
}
void glq_present(void) { glq_present_at(0); }
void glq_finish(void) { wait_done(); }
