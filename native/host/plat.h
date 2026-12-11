/* What the host needs from the platform: a GL context, a window to present to, input and a clock. */
#ifndef MOHF_PLAT_H
#define MOHF_PLAT_H
#include <stdint.h>
void *(*plat_init(int w, int h, int headless))(const char *);    /* returns the GL GetProcAddress */
int plat_pump(void);                                  /* handle window messages; 0 = quit */
void plat_pad(uint32_t *hi, uint32_t *lo);            /* GameCube pad state (SI poll response words) */
void plat_present(void);
void plat_gl_release(void);                           /* the GL context is no longer current on this thread */
void plat_gl_acquire(void);                           /* make the GL context current on this thread */                              /* show the default framebuffer */
void plat_window_size(int *w, int *h);
double plat_time(void);                               /* seconds */
void plat_sleep(double s);
void plat_audio(const int16_t *lr, int frames);
void plat_audio_f(const float *lr, int frames);           /* the same, full precision (-1..1) */           /* 32 kHz stereo, interleaved left/right */
#endif
