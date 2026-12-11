/* Linux test platform: an OpenGL 3.3 core context on an X display (Xvfb for headless runs), drawing
 * offscreen. Only for developing the renderer; the Windows build uses plat_win32.c. */
#include <X11/Xlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../host/plat.h"
typedef struct __GLXFBConfigRec *GLXFBConfig; typedef struct __GLXcontextRec *GLXContext; typedef XID GLXDrawable;
extern GLXFBConfig *glXChooseFBConfig(Display *, int, const int *, int *);
extern void (*glXGetProcAddressARB(const unsigned char *))(void);
extern Bool glXMakeContextCurrent(Display *, GLXDrawable, GLXDrawable, GLXContext);
extern GLXDrawable glXCreatePbuffer(Display *, GLXFBConfig, const int *);
typedef GLXContext (*CreateCtx)(Display *, GLXFBConfig, GLXContext, Bool, const int *);

static Display *g_d; static GLXDrawable g_pb; static GLXContext g_ctx;
void plat_gl_release(void) { glXMakeContextCurrent(g_d, 0, 0, NULL); }
void plat_gl_acquire(void) { glXMakeContextCurrent(g_d, g_pb, g_pb, g_ctx); }
static void *getproc(const char *n) { return (void *)glXGetProcAddressARB((const unsigned char *)n); }
void *(*plat_init(int w, int h, int headless))(const char *)
{
    (void)w; (void)h; (void)headless;
    Display *d = XOpenDisplay(NULL);
    if (!d) { fprintf(stderr, "GL: no X display (run under xvfb-run)\n"); return NULL; }
    const int fa[] = { 0x8010, 4, 0x8011, 1, 8, 8, 9, 8, 10, 8, 11, 8, 12, 24, 0 };
    int n = 0; GLXFBConfig *fc = glXChooseFBConfig(d, DefaultScreen(d), fa, &n);
    if (!fc || !n) { fprintf(stderr, "GL: no framebuffer config\n"); return NULL; }
    CreateCtx cc = (CreateCtx)glXGetProcAddressARB((const unsigned char *)"glXCreateContextAttribsARB");
    const int ca[] = { 0x2091, 3, 0x2092, 3, 0x9126, 1, 0 };
    GLXContext ctx = cc(d, fc[0], NULL, True, ca);
    const int pa[] = { 0x8041, 64, 0x8040, 64, 0 };
    GLXDrawable pb = glXCreatePbuffer(d, fc[0], pa);
    if (!ctx || !glXMakeContextCurrent(d, pb, pb, ctx)) { fprintf(stderr, "GL: no 3.3 core context\n"); return NULL; }
    g_d = d; g_pb = pb; g_ctx = ctx;
    return getproc;
}
int plat_pump(void) { return 1; }
void plat_pad(uint32_t *hi, uint32_t *lo) { *hi = 0x00808080u; *lo = 0x80800000u; }
void plat_present(void) {}
void plat_window_size(int *w, int *h) { *w = 64; *h = 64; }
double plat_time(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
void plat_sleep(double s) { struct timespec t = { (time_t)s, (long)((s - (time_t)s) * 1e9) }; nanosleep(&t, NULL); }
/* audio: written to out.wav when MOHF_WAV=1 (for checking the mixer) */
#include <stdlib.h>
void plat_audio_f(const float *lr, int frames)
{   /* tests: as 16-bit */
    static int16_t b[2 * 4096]; extern void plat_audio(const int16_t *, int); if (frames > 4096) frames = 4096;
    for (int i = 0; i < 2 * frames; i++) { float v = lr[i] * 32768; b[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
    plat_audio(b, frames);
}
void plat_audio(const int16_t *lr, int frames)
{
    static FILE *f; static long total; static int on = -1;
    if (on < 0) { const char *e = getenv("MOHF_WAV"); on = e && e[0] == '1'; if (on) { f = fopen("out.wav", "wb"); if (f) fseek(f, 44, SEEK_SET); } }
    if (!f) return;
    fwrite(lr, 4, frames, f); total += frames;
    long pos = ftell(f);
    unsigned h[11] = { 0x46464952, 36 + total * 4, 0x45564157, 0x20746D66, 16, 0x00020001, 32000, 128000, 0x00100004, 0x61746164, total * 4 };
    fseek(f, 0, SEEK_SET); fwrite(h, 4, 11, f); fseek(f, pos, SEEK_SET);
}
void plat_set_title(const char *t) { (void)t; }
