/* Windows platform: a window with an OpenGL 3.3 core context (WGL), keyboard/mouse and XInput controllers
 * mapped to a GameCube pad, and a high-resolution clock. */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
extern int g_volume, g_volume_changed;
#include <stdio.h>
#include <stdlib.h>
#include "plat.h"
#include "input.h"
#include <mmsystem.h>
#include <string.h>
#include <math.h>

static HWND g_wnd; static HDC g_dc; static HMODULE g_gl;
static int g_quit, g_w = 1280, g_h = 960;

/* Fullscreen on a display whose refresh rate isn't a multiple of 60 (144 Hz, 165 Hz...): the game's 60 frames a second
 * land on 2 or 3 refreshes in turn there (14 and 21 ms), which reads as stutter however evenly they are made. While
 * fullscreen, switch the display to the closest rate below that is a multiple of 60 at the same resolution (120 Hz on a
 * 144 Hz screen): every frame then stays up exactly two refreshes. Windows puts the old mode back when the window leaves
 * fullscreen or the game closes. MOHF_REFRESH=0 turns it off (for G-Sync/FreeSync screens, which don't need it); with
 * the uncapped frame rate on it isn't needed either. */
static void refresh_lock(HWND w, int on)
{
    static int locked; static WCHAR dev[CCHDEVICENAME];
    if (!on) { if (locked) { ChangeDisplaySettingsExW(dev, NULL, NULL, 0, NULL); locked = 0; fprintf(stderr, "display: back to the desktop's refresh rate\n"); } return; }
    const char *e = getenv("MOHF_REFRESH"); if (e && atoi(e) == 0) return;
    e = getenv("MOHF_UNCAP"); if (e && e[0] == '1') return;     /* uncapped: frames follow the screen's own rate */
    MONITORINFOEXW mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), (MONITORINFO *)&mi)) return;
    DEVMODEW cur; memset(&cur, 0, sizeof cur); cur.dmSize = sizeof cur;
    if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur) || cur.dmDisplayFrequency % 60 == 0 || cur.dmDisplayFrequency < 60) return;
    DEVMODEW best; memset(&best, 0, sizeof best); DWORD bf = 0;
    for (DWORD i = 0;; i++) {
        DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        if (!EnumDisplaySettingsW(mi.szDevice, i, &dm)) break;
        if (dm.dmPelsWidth != cur.dmPelsWidth || dm.dmPelsHeight != cur.dmPelsHeight || dm.dmBitsPerPel != cur.dmBitsPerPel) continue;
        DWORD f = dm.dmDisplayFrequency;
        if (f % 60 == 0 && f <= cur.dmDisplayFrequency && f > bf) { bf = f; best = dm; }
    }
    if (!bf) return;
    best.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    if (ChangeDisplaySettingsExW(mi.szDevice, &best, NULL, CDS_FULLSCREEN, NULL) == DISP_CHANGE_SUCCESSFUL) {
        locked = 1; memcpy(dev, mi.szDevice, sizeof dev); fprintf(stderr, "display: %lu Hz while fullscreen (was %lu Hz), so 60 fps divides evenly\n", bf, cur.dmDisplayFrequency); }
}
static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CLOSE: g_quit = 1; return 0;
    case WM_ACTIVATE: input_window_msg(m, wp, lp); return 0;   /* the cursor: input_win32.c shows / hides and holds it */
    case WM_SIZE: case WM_MOVE:
        if (m == WM_SIZE) { g_w = LOWORD(lp); g_h = HIWORD(lp); }
        input_window_msg(m, wp, lp);
        return 0;
    case WM_KEYDOWN:                                    /* - and = (or the numpad's - and +): master volume */
        input_window_msg(m, wp, lp);
        if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT) { g_volume -= 10; if (g_volume < 0) g_volume = 0; g_volume_changed = 1; }
        if (wp == VK_F9) { extern int g_shots; if (g_shots <= 0) g_shots = 12; }
        if (wp == VK_F1) { extern int g_menu_toggle; g_menu_toggle = 1; }      /* the PC settings screen */
        if (wp == VK_F5 || wp == VK_F7) { extern int g_state_req; g_state_req = wp == VK_F5 ? 1 : 2; }     /* save / load state */
        if (wp == VK_F6) { extern int g_state_req; g_state_req = 3; }                                      /* next slot */
        if (wp == VK_OEM_PLUS || wp == VK_ADD) { g_volume += 10; if (g_volume > 100) g_volume = 100; g_volume_changed = 1; }
        break;
    case WM_MOUSEWHEEL: input_window_msg(m, wp, lp); return 0;
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN: case WM_DEVICECHANGE:
        input_window_msg(m, wp, lp); break;
    case WM_SYSKEYDOWN: if (wp == VK_RETURN && (lp & (1 << 29))) {           /* Alt+Enter: borderless fullscreen */
            static WINDOWPLACEMENT prev = { sizeof prev }; LONG st = GetWindowLongW(w, GWL_STYLE);
            refresh_lock(w, (st & WS_OVERLAPPEDWINDOW) != 0);
            if (st & WS_OVERLAPPEDWINDOW) { MONITORINFO mi = { sizeof mi }; GetWindowPlacement(w, &prev);
                GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi);
                SetWindowLongW(w, GWL_STYLE, st & ~WS_OVERLAPPEDWINDOW);
                SetWindowPos(w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED); }
            else { SetWindowLongW(w, GWL_STYLE, st | WS_OVERLAPPEDWINDOW); SetWindowPlacement(w, &prev); SetWindowPos(w, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED); }
            return 0; }
        break;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static void *getproc(const char *n)
{
    void *p = (void *)wglGetProcAddress(n);
    if (!p || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1) p = (void *)GetProcAddress(g_gl, n);
    return p;
}

static HGLRC g_ctx;
typedef HGLRC (WINAPI *CreateCtxARB)(HDC, HGLRC, const int *);
typedef BOOL (WINAPI *SwapInterval)(int);
void *(*plat_init(int w, int h, int headless))(const char *)
{
    (void)headless;
    g_w = w; g_h = h;
    timeBeginPeriod(1);
    WNDCLASSW wc = { 0 }; wc.style = CS_OWNDC; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); wc.lpszClassName = L"MOHFNative";
    RegisterClassW(&wc);
    RECT r = { 0, 0, w, h }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g_wnd = CreateWindowW(L"MOHFNative", L"Medal of Honor: Frontline (native)", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                          CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    g_dc = GetDC(g_wnd);
    PIXELFORMATDESCRIPTOR pfd = { sizeof pfd, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
    pfd.cDepthBits = 24; pfd.cStencilBits = 8;
    SetPixelFormat(g_dc, ChoosePixelFormat(g_dc, &pfd), &pfd);
    HGLRC tmp = wglCreateContext(g_dc); wglMakeCurrent(g_dc, tmp);
    CreateCtxARB cc = (CreateCtxARB)wglGetProcAddress("wglCreateContextAttribsARB");
    const int attr[] = { 0x2091, 3, 0x2092, 3, 0x9126, 1, 0 };
    HGLRC ctx = cc ? cc(g_dc, NULL, attr) : NULL;
    if (!ctx) { MessageBoxW(g_wnd, L"OpenGL 3.3 is not available.", L"MOHF native", MB_ICONERROR); return NULL; }
    wglMakeCurrent(g_dc, ctx); wglDeleteContext(tmp); g_ctx = ctx;
    SwapInterval si = (SwapInterval)wglGetProcAddress("wglSwapIntervalEXT");
    if (si) si(0);                                  /* the host paces frames itself */
    { DEVMODEW dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
      if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm)) fprintf(stderr, "display: %lux%lu at %lu Hz\n", dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency); }
    g_gl = LoadLibraryW(L"opengl32.dll");
    return getproc;
}

int plat_pump(void)
{
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
    return !g_quit;
}

/* the pad: keyboard, mouse and controllers (input_win32.c) */
HWND plat_hwnd(void) { return g_wnd; }
void plat_pad(uint32_t *hi, uint32_t *lo)
{
    extern int host_in_gameplay(void);
    input_pad(hi, lo, host_in_gameplay());
}

void plat_present(void) { SwapBuffers(g_dc); }
void plat_gl_release(void) { wglMakeCurrent(NULL, NULL); }
void plat_gl_acquire(void) { wglMakeCurrent(g_dc, g_ctx); }
void plat_set_title(const char *t) { SetWindowTextA(g_wnd, t); }
void plat_window_size(int *w, int *h) { *w = g_w; *h = g_h; }
double plat_time(void) { static LARGE_INTEGER f; LARGE_INTEGER c; if (!f.QuadPart) QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / f.QuadPart; }
void plat_sleep(double s)
{   /* sleep most of it, then wait out the rest exactly, so frames are evenly spaced */
    double end = plat_time() + s;
    if (s > 0.003) Sleep((DWORD)((s - 0.002) * 1000));
    while (plat_time() < end) YieldProcessor();
}
/* audio: waveOut at 32 kHz with a small queue of buffers */
int g_volume = 100, g_volume_changed;
#define AQ 24
#define AFRAMES 640           /* 20 ms buffers, up to ~0.5 s queued */
static HWAVEOUT g_wo; static WAVEHDR g_wh[AQ]; static int16_t g_ab[AQ][AFRAMES * 2]; static int g_ai, g_afill;
/* WASAPI (shared mode, Windows converting our 32 kHz to the device's rate): a short queue we can see and keep
   short. The older waveOut path adds a few hundred milliseconds inside Windows, which put gunshots audibly
   behind the muzzle flash; it stays as the fallback. MOHF_AUDIO_MS sets the queue (default 50 ms). */
#include <mmdeviceapi.h>
#include <audioclient.h>
static const GUID m_CLSID_MMDeviceEnumerator = { 0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E } };
static const GUID m_IID_IMMDeviceEnumerator = { 0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 } };
static const GUID m_IID_IAudioClient = { 0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 } };
static const GUID m_IID_IAudioRenderClient = { 0xF294ACFC, 0x3146, 0x4483, { 0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2 } };
static IAudioClient *g_ac; static IAudioRenderClient *g_rc; static UINT32 g_abuf, g_target; static int g_wtried, g_wstarted;
static int g_wf48;      /* the stream is 48 kHz float (the full-quality path, wasapi_write_f), else 32 kHz 16-bit */
static int wasapi_init(void)
{
    g_wtried = 1;
    if (getenv("MOHF_WAVEOUT")) return 0;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL; IMMDevice *dev = NULL;
    if (FAILED(CoCreateInstance(&m_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &m_IID_IMMDeviceEnumerator, (void **)&en))) return 0;
    HRESULT hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev); en->lpVtbl->Release(en);
    if (FAILED(hr)) return 0;
    hr = dev->lpVtbl->Activate(dev, &m_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&g_ac); dev->lpVtbl->Release(dev);
    if (FAILED(hr)) return 0;
    /* full quality: 48 kHz float, the PC's own rate; the game's 32 kHz mix is converted here with a proper filter
       (wasapi_write_f). MOHF_AUDIO32=1: the old 32 kHz 16-bit stream that Windows converts. */
    const char *e32 = getenv("MOHF_AUDIO32");
    WAVEFORMATEX wf = { 3 /* WAVE_FORMAT_IEEE_FLOAT */, 2, 48000, 48000 * 8, 8, 32, 0 };
    if (e32 && e32[0] == '1') { WAVEFORMATEX w16 = { WAVE_FORMAT_PCM, 2, 32000, 128000, 4, 16, 0 }; wf = w16; }
    hr = g_ac->lpVtbl->Initialize(g_ac, AUDCLNT_SHAREMODE_SHARED, 0x80000000 /* AUTOCONVERTPCM */ | 0x08000000 /* SRC_DEFAULT_QUALITY */,
                                  2000000 /* 200 ms of room */, 0, &wf, NULL);
    g_wf48 = wf.nSamplesPerSec == 48000;
    if (FAILED(hr) || FAILED(g_ac->lpVtbl->GetBufferSize(g_ac, &g_abuf)) ||
        FAILED(g_ac->lpVtbl->GetService(g_ac, &m_IID_IAudioRenderClient, (void **)&g_rc))) { g_ac->lpVtbl->Release(g_ac); g_ac = NULL; return 0; }
    const char *e = getenv("MOHF_AUDIO_MS"); int ms = e && e[0] ? atoi(e) : 60; if (ms < 15) ms = 15; if (ms > 180) ms = 180;
    g_target = (UINT32)((g_wf48 ? 48 : 32) * ms); if (g_target > g_abuf) g_target = g_abuf;
    fprintf(stderr, "audio: WASAPI %s\n", g_wf48 ? "48 kHz float" : "32 kHz 16-bit");
    return 1;
}
/* 32 kHz -> 48 kHz with a windowed-sinc filter (64 taps, 512 phases), plus the same gentle drift correction as below.
   The filter also cuts everything above 10.6 kHz. In missions the game mixes its music and most sounds itself, on the
   CPU, from 22 kHz sources to 32 kHz with straight-line interpolation; that leaves mirror images of the sound between
   11 and 16 kHz (a fizzy, crackly edge that follows the music, loudest on bright passages). The sources have nothing
   real above 11 kHz, so cutting there removes the images and nothing else. MOHF_AUDIOLP=<Hz> sets the cut-off;
   MOHF_AUDIOLP=0 is the old filter (15.4 kHz). */
#define RS_TAPS 64
#define RS_PH 512
static float rs_tab[RS_PH + 1][RS_TAPS];
static void rs_init(void)
{
    const char *e = getenv("MOHF_AUDIOLP"); double hz = e && e[0] ? atof(e) : 15400;   /* default: the old 15.4 kHz (10.6 kHz sounded worse in play) */
    if (hz <= 0 || hz > 15400) hz = 15400;
    const double c = hz / 32000;      /* of the 32 kHz input rate */
    for (int p = 0; p <= RS_PH; p++) {
        double fr = (double)p / RS_PH, sum = 0;
        for (int k = 0; k < RS_TAPS; k++) {
            double x = (k - (RS_TAPS / 2 - 1)) - fr, t = 2 * c * x;
            double sn = fabs(t) < 1e-9 ? 1.0 : sin(3.14159265358979 * t) / (3.14159265358979 * t);
            double w = fabs(x) >= RS_TAPS / 2 ? 0 : 0.42 + 0.5 * cos(3.14159265358979 * x / (RS_TAPS / 2)) + 0.08 * cos(2 * 3.14159265358979 * x / (RS_TAPS / 2));
            rs_tab[p][k] = (float)(2 * c * sn * w); sum += rs_tab[p][k];
        }
        for (int k = 0; k < RS_TAPS; k++) rs_tab[p][k] = (float)(rs_tab[p][k] / sum);
    }
}
/* Keeping the queue from running dry. The game's sound arrives in bursts tied to the game thread (a frame's worth at
   a time). After a stall of more than a quarter second (a load, an auto-save, a long shader compile) the game's clock
   skips ahead instead of catching up, so the sound the PC played during the stall is never made up: the queue sits near
   empty and the drift correction (0.5% at most) needs over ten seconds to refill it. Meanwhile every frame's burst
   arrives just too late and the card plays a few samples of silence between them, many times a second: the crackly,
   "fried" sound in missions. So when the queue is found nearly empty (under a quarter of the target), put back one
   short stretch of quiet (fading out from the last sample, the new sound fading in after it) so the queue is at its
   target again: one barely audible gap instead of crackle. MOHF_AUDIOREFILL=0: the old behaviour. The counts are
   logged every 10 s (wasapi_stats). */
static unsigned long long ws_calls, ws_under, ws_refill, ws_drop; static UINT32 ws_minpad = 0xFFFFFFFF; static double ws_padsum;
static void wasapi_stats(void)
{
    static double last; double now = plat_time();
    if (last == 0) { last = now; return; }
    if (now - last < 10) return;
    last = now;
    if (ws_calls) fprintf(stderr, "audio out: queue avg %.1f ms, min %.1f ms (target %.0f ms); ran dry %llu, refilled %llu, dropped %llu\n",
                          ws_padsum / ws_calls / 48.0, ws_minpad / 48.0, g_target / 48.0, ws_under, ws_refill, ws_drop);
    ws_calls = ws_under = ws_refill = ws_drop = 0; ws_minpad = 0xFFFFFFFF; ws_padsum = 0;
}
static void wasapi_write_f(const float *lr, int frames)
{
    static float hist[RS_TAPS][2]; static double pos; static double avg = -1; static int inited, refill = -1, fadein;
    static float in[RS_TAPS + 8192][2], lastout[2];
    if (!inited) { rs_init(); inited = 1; }
    if (refill < 0) { const char *e = getenv("MOHF_AUDIOREFILL"); refill = !(e && e[0] == '0'); }
    UINT32 pad = 0; if (FAILED(g_ac->lpVtbl->GetCurrentPadding(g_ac, &pad))) return;
    if (g_wstarted) {
        ws_calls++; ws_padsum += pad; if (pad < ws_minpad) ws_minpad = pad;
        if (pad < 48) ws_under++;
        if (refill && pad < g_target / 4) {
            UINT32 add = g_target - pad, room0 = g_abuf - pad; if (add > room0) add = room0;
            BYTE *d0;
            if (add && SUCCEEDED(g_rc->lpVtbl->GetBuffer(g_rc, add, &d0))) {
                float *o0 = (float *)d0;
                for (UINT32 j = 0; j < add; j++) {       /* fade the last sample out over 2 ms, then quiet */
                    float g = j < 96 ? 1.0f - j / 96.0f : 0.0f;
                    o0[2 * j] = lastout[0] * g; o0[2 * j + 1] = lastout[1] * g;
                }
                g_rc->lpVtbl->ReleaseBuffer(g_rc, add, 0);
                pad += add; ws_refill++; fadein = 96;
                avg = pad;      /* the queue is at its target again: don't let the old low average keep slowing the sound */
            }
        }
    }
    wasapi_stats();
    if (avg < 0) avg = pad;
    avg += (pad - avg) * 0.02;
    double drift = 1.0 + (avg - g_target) / g_target * 0.01; if (drift > 1.005) drift = 1.005; if (drift < 0.995) drift = 0.995;
    double step = (32000.0 / 48000.0) * drift;          /* input samples per output sample */
    if (frames > 8192) frames = 8192;
    memcpy(in, hist, sizeof hist); memcpy(in + RS_TAPS, lr, (size_t)frames * 2 * sizeof(float));
    /* output point at input position pos (relative to the first new sample), using taps around it; the filter sits
       RS_TAPS/2 samples back so every tap is already here */
    UINT32 room = g_abuf - pad, n = (UINT32)((frames - pos) / step) + 1; if (n > room) { n = room; ws_drop++; }
    if (!n) { memcpy(hist, in + frames, sizeof hist); pos -= frames; if (pos < 0) pos = 0; return; }
    BYTE *d; if (FAILED(g_rc->lpVtbl->GetBuffer(g_rc, n, &d))) return;
    float *o = (float *)d, vol = g_volume / 100.0f; UINT32 k = 0;
    for (; k < n; k++, pos += step) {
        int i = (int)pos; if (i >= frames) break;
        double f = pos - i; const float *kt = rs_tab[(int)(f * RS_PH + 0.5)];
        const float (*src)[2] = in + i + RS_TAPS - (RS_TAPS - 1);     /* taps k: input samples i-(RS_TAPS-1)+k .. i */
        float l = 0, r = 0;
        for (int t = 0; t < RS_TAPS; t++) { l += kt[t] * src[t][0]; r += kt[t] * src[t][1]; }
        l *= vol; r *= vol;
        if (fadein) { float g = 1.0f - fadein / 96.0f; l *= g; r *= g; fadein--; }
        o[2 * k] = l > 1 ? 1 : l < -1 ? -1 : l; o[2 * k + 1] = r > 1 ? 1 : r < -1 ? -1 : r;
    }
    if (k) { lastout[0] = o[2 * (k - 1)]; lastout[1] = o[2 * (k - 1) + 1]; }
    {   /* MOHF_OUTDUMP=file: exactly what goes to the sound card (48 kHz stereo float, raw), for finding crackle in the waveform */
        static FILE *od; static int t = -1; if (t < 0) { const char *e2 = getenv("MOHF_OUTDUMP"); t = e2 && e2[0]; if (t) od = fopen(e2, "wb"); }
        if (od && k) fwrite(o, 8, k, od);
    }
    pos -= frames; if (pos < 0) pos = 0;
    memcpy(hist, in + frames, sizeof hist);
    g_rc->lpVtbl->ReleaseBuffer(g_rc, k, 0);
    if (!g_wstarted && pad + k >= g_target / 2) { g_ac->lpVtbl->Start(g_ac); g_wstarted = 1; }
}
static void wasapi_write(const int16_t *lr, int frames)
{
    /* The game's sound arrives in bursts (the emulated machine runs a field's worth at once, then waits for the clock),
       so the queue swings by about a field. Instead of cutting samples when it runs long (which crackled), play the
       sound very slightly faster or slower (up to 0.5%, inaudible) to hold the queue's average at the target. */
    UINT32 pad = 0; if (FAILED(g_ac->lpVtbl->GetCurrentPadding(g_ac, &pad))) return;
    static double avg = -1, pos; static int16_t prev[3][2];      /* the last three samples of the previous call */
    if (avg < 0) avg = pad;
    avg += (pad - avg) * 0.02;
    double ratio = 1.0 + (avg - g_target) / g_target * 0.01; if (ratio > 1.005) ratio = 1.005; if (ratio < 0.995) ratio = 0.995;
    UINT32 room = g_abuf - pad;
    UINT32 n = (UINT32)((frames - pos) / ratio) + 1; if (n > room) n = room;    /* only a full buffer loses sound */
    if (!n) return;
    BYTE *d; if (FAILED(g_rc->lpVtbl->GetBuffer(g_rc, n, &d))) return;
    int16_t *o = (int16_t *)d; int v = g_volume * 256 / 100; UINT32 k = 0;
    for (; k < n; k++, pos += ratio) {
        int i = (int)pos; if (i >= frames) break;
        double f = pos - i;
        for (int c = 0; c < 2; c++) {
            /* cubic between the sample before and this one (a straight line dulled the treble by a varying amount as
               the rate drifted) */
            #define S_(j) ((j) >= 0 ? (double)lr[2 * (j) + c] : (double)prev[3 + (j)][c])
            double p0 = S_(i - 2), p1 = S_(i - 1), p2 = S_(i), p3 = i + 1 < frames ? S_(i + 1) : p2;
            #undef S_
            double y = p1 + 0.5 * f * (p2 - p0 + f * (2 * p0 - 5 * p1 + 4 * p2 - p3 + f * (3 * (p1 - p2) + p3 - p0)));
            int iy = (int)y; if (iy > 32767) iy = 32767; if (iy < -32768) iy = -32768;
            o[2 * k + c] = (int16_t)((iy * v) >> 8);
        }
    }
    pos -= frames; if (pos < 0) pos = 0;
    for (int j = 0; j < 3; j++) for (int c = 0; c < 2; c++) {
        int src = frames - 3 + j;
        prev[j][c] = src >= 0 ? lr[2 * src + c] : prev[j + frames][c];
    }
    g_rc->lpVtbl->ReleaseBuffer(g_rc, k, 0);
    if (!g_wstarted && pad + k >= g_target / 2) { g_ac->lpVtbl->Start(g_ac); g_wstarted = 1; }
}
void plat_audio_f(const float *lr, int frames)
{
    if (!g_wtried && !g_wo) wasapi_init();
    if (g_ac && g_wf48) { wasapi_write_f(lr, frames); return; }
    static int16_t b[2 * 8192]; if (frames > 8192) frames = 8192;
    for (int i = 0; i < 2 * frames; i++) { float v = lr[i] * 32768; b[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
    plat_audio(b, frames);
}
void plat_audio(const int16_t *lr, int frames)
{
    if (!g_wtried && !g_wo) wasapi_init();
    if (g_ac && g_wf48) { static float f[2 * 8192]; if (frames > 8192) frames = 8192; for (int i = 0; i < 2 * frames; i++) f[i] = lr[i] * (1.0f / 32768); wasapi_write_f(f, frames); return; }
    if (g_ac) { wasapi_write(lr, frames); return; }
    if (!g_wo) {
        WAVEFORMATEX wf = { WAVE_FORMAT_PCM, 2, 32000, 128000, 4, 16, 0 };
        if (waveOutOpen(&g_wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { g_wo = (HWAVEOUT)1; return; }
        for (int i = 0; i < AQ; i++) { g_wh[i].lpData = (LPSTR)g_ab[i]; g_wh[i].dwBufferLength = AFRAMES * 4; g_wh[i].dwFlags = WHDR_DONE; }
    }
    if (g_wo == (HWAVEOUT)1) return;
    while (frames > 0) {
        WAVEHDR *h = &g_wh[g_ai];
        if (!(h->dwFlags & WHDR_DONE)) return;          /* all buffers queued: drop (the game is ahead) */
        /* keep at most ~100 ms queued: when the game runs a little ahead of the sound card the queue would otherwise fill to
           its end and stay there, putting every sound half a second late */
        if (g_afill == 0) { int q = 0; for (int i = 0; i < AQ; i++) if (!(g_wh[i].dwFlags & WHDR_DONE)) q++; if (q >= 5) return; }
        int n = AFRAMES - g_afill; if (n > frames) n = frames;
        { int16_t *d = g_ab[g_ai] + 2 * g_afill; int v = g_volume * 256 / 100;
          for (int i = 0; i < 2 * n; i++) d[i] = (int16_t)((lr[i] * v) >> 8); }
        g_afill += n; lr += 2 * n; frames -= n;
        if (g_afill == AFRAMES) {
            if (h->dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, h, sizeof *h);
            h->dwFlags = 0; waveOutPrepareHeader(g_wo, h, sizeof *h);
            /* start with ~80 ms queued so short hiccups don't run the device dry */
            static int started, held; if (!started) { waveOutPause(g_wo); if (++held >= 4) { started = 1; } }
            waveOutWrite(g_wo, h, sizeof *h);
            if (started == 1) { waveOutRestart(g_wo); started = 2; }
            g_ai = (g_ai + 1) % AQ; g_afill = 0;
        }
    }
}
#endif
