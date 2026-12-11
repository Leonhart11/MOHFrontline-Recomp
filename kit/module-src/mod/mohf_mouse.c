// Direct mouse look for Medal of Honor: Frontline (experimental).
//
// Reads the mouse through DirectInput (relative, unaccelerated, background, non-exclusive) on a small
// helper thread and hands the movement to the injected hooks in kit/inject.txt, which add it to the
// player's view angles. This replaces the stick-style path (Dolphin's RelativeMouse -> C-stick ->
// the game's fixed turn rate).
//
// DirectInput is what Dolphin itself uses for the mouse, so the two coexist. (A first version used Raw
// Input; registering for raw mouse input in this process broke the mouse buttons.)
//
// Settings are environment variables, read once at start, so they can be changed without a rebuild:
//   MOHF_MOUSE_DIRECT=0     turn direct mouse look off (on by default)
//   MOHF_MOUSE_SENS=0.20    degrees of turn per mouse count (default 0.20)
//   MOHF_MOUSE_ZOOM=0.50    zoom-aim sensitivity as a fraction of the above (default 0.50)
//   MOHF_MOUSE_INVERT_X=1   flip left/right
//   MOHF_MOUSE_INVERT_Y=1   flip up/down
// The launcher sets all of these from its settings window.
// A one-line status is written to mohf_mouse.log in the working folder when direct mode starts.

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

static volatile LONG g_dx, g_dy, g_wheel, g_wheel_seen;
static int g_log_lines;
static int g_wheel_on = 1;
static float g_wheel_sign = 1.0f;   /* scroll up -> zoom in */
static volatile LONG g_started;
static LARGE_INTEGER g_freq, g_last_take;
static float g_yaw_cache;

static int g_direct = -1;
static float g_rad_per_count = 0.20f * 3.14159265f / 180.0f;
static float g_zoom = 0.5f;
static float g_pitch_cache;
static float g_yaw_sign = -1.0f;    /* mouse right -> turn right (the game's yaw grows to the left) */
static float g_pitch_sign = 1.0f;   /* mouse up (negative dy) -> look up (checked in play: -1 was inverted) */

static void mohf_log(const char *msg, long code)
{
    if (g_log_lines++ > 200) return;
    FILE *f = fopen("mohf_mouse.log", "a");
    if (f) { fprintf(f, "%s (0x%lx)\n", msg, code); fclose(f); }
}

static LRESULT CALLBACK mohf_wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    return DefWindowProcW(h, m, w, l);
}

static DWORD WINAPI mohf_thread(LPVOID unused)
{
    (void)unused;
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc = mohf_wndproc;
    wc.hInstance = inst;
    wc.lpszClassName = L"MOHFMouseSink";
    RegisterClassW(&wc);
    /* A hidden, never-shown top-level window: DirectInput needs one for the cooperative level. */
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, NULL, NULL, inst, NULL);
    if (!hwnd) { mohf_log("direct mouse: CreateWindow failed", (long)GetLastError()); return 1; }

    IDirectInput8W *di = NULL;
    HRESULT hr = DirectInput8Create(inst, DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void **)&di, NULL);
    if (FAILED(hr) || !di) { mohf_log("direct mouse: DirectInput8Create failed", (long)hr); return 2; }
    IDirectInputDevice8W *dev = NULL;
    hr = di->lpVtbl->CreateDevice(di, &GUID_SysMouse, &dev, NULL);
    if (FAILED(hr) || !dev) { mohf_log("direct mouse: CreateDevice failed", (long)hr); return 3; }
    hr = dev->lpVtbl->SetDataFormat(dev, &c_dfDIMouse2);
    if (FAILED(hr)) { mohf_log("direct mouse: SetDataFormat failed", (long)hr); return 4; }
    hr = dev->lpVtbl->SetCooperativeLevel(dev, hwnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    if (FAILED(hr)) { mohf_log("direct mouse: SetCooperativeLevel failed", (long)hr); return 5; }
    mohf_log("direct mouse: started (DirectInput)", 0);

    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        DIMOUSESTATE2 st;
        hr = dev->lpVtbl->GetDeviceState(dev, sizeof(st), &st);
        if (FAILED(hr)) {
            dev->lpVtbl->Acquire(dev);          /* lost on focus change; try again next round */
        } else {
            DWORD pid = 0;
            HWND fg = GetForegroundWindow();
            if (fg) GetWindowThreadProcessId(fg, &pid);
            extern HWND mohf_settings_hwnd(void);
            if (pid == GetCurrentProcessId() && fg != mohf_settings_hwnd()) {   /* only while the game is the active window */
                if (g_direct == 1) InterlockedExchangeAdd(&g_dx, st.lX);
                if (g_direct == 1) InterlockedExchangeAdd(&g_dy, st.lY);
                InterlockedExchangeAdd(&g_wheel, st.lZ);
                if (st.lZ != 0) InterlockedExchange(&g_wheel_seen, 1);
            }
        }
        Sleep(1);
    }
    return 0;
}

static float env_float(const char *name, float fallback)
{
    const char *e = getenv(name);
    return (e && e[0]) ? (float)atof(e) : fallback;
}

static void mohf_init(void)
{
    const char *e = getenv("MOHF_MOUSE_DIRECT");
    g_direct = (e && e[0] == '0') ? 0 : 1;
    const char *we = getenv("MOHF_WHEEL_ZOOM");
    g_wheel_on = (we && we[0] == '0') ? 0 : 1;
    const char *wi = getenv("MOHF_WHEEL_INVERT");
    if (wi && wi[0] == '1') g_wheel_sign = -1.0f;
    if (!g_direct && !g_wheel_on) return;
    float deg = env_float("MOHF_MOUSE_SENS", 0.20f);
    g_rad_per_count = deg * 3.14159265f / 180.0f;
    g_zoom = env_float("MOHF_MOUSE_ZOOM", 0.5f);
    const char *ix = getenv("MOHF_MOUSE_INVERT_X");
    const char *iy = getenv("MOHF_MOUSE_INVERT_Y");
    if (ix && ix[0] == '1') g_yaw_sign = -g_yaw_sign;
    if (iy && iy[0] == '1') g_pitch_sign = -g_pitch_sign;
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_last_take);
    if (InterlockedCompareExchange(&g_started, 1, 0) == 0) {
        HANDLE t = CreateThread(NULL, 0, mohf_thread, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
}

/* Scope zoom with the mouse wheel (scoped rifles only). Called every frame while in scope view, with the
 * scope's field of view (the same value the game's own 1 / 2 zoom keys change, 5..35 degrees). Each wheel
 * notch zooms about 20% in or out. Scrolling outside scope view is dropped. */
static float g_wheel_rem;

float mohf_scope_wheel(float fov)
{
    if (g_direct < 0) mohf_init();
    LONG w = InterlockedExchange(&g_wheel, 0);
    static ULONGLONG last_call;
    ULONGLONG now_ms = GetTickCount64();
    if (now_ms - last_call > 250) { w = 0; g_wheel_rem = 0.0f; }
    last_call = now_ms;
    if (!g_wheel_on || w == 0 || !(fov > 0.5f)) return fov;
    float notches = g_wheel_rem + (float)w / 120.0f * g_wheel_sign;   /* positive = zoom in */
    float f = fov;
    while (notches >= 1.0f)  { f *= 0.8f;  notches -= 1.0f; }
    while (notches <= -1.0f) { f *= 1.25f; notches += 1.0f; }
    g_wheel_rem = notches;
    if (f < 5.0f) f = 5.0f;
    if (f > 35.0f) f = 35.0f;
    if (f != fov) mohf_log("scope: wheel zoom, field of view x100", (long)(f * 100.0f));
    return f;
}

/* Diagnostics for the scope zoom: logs the weapon's zoom class each time it changes while aiming, and
 * whether the mouse wheel reaches the game at all. */
void mohf_scope_debug(unsigned int cls)
{
    static unsigned int last = 0xFFFFFFFFu;
    if (cls != last) { last = cls; mohf_log("scope: aiming, weapon zoom class", (long)cls); }
    if (InterlockedExchange(&g_wheel_seen, 0)) mohf_log("scope: mouse wheel moved", 0);
}

/* Look sensitivity follows the zoom: scale by the current field of view (degrees, 1068(player)) against
 * the game's normal 35, so a scope at 5 degrees turns 7x slower and the view moves the same distance on
 * screen per mouse count at any magnification. */
float mohf_fov_scale(float fov)
{
    if (!(fov > 0.5f && fov < 170.0f)) return 1.0f;
    const float k = 3.14159265f / 360.0f;
    float s = tanf(fov * k) / tanf(35.0f * k);
    if (s < 0.02f) s = 0.02f;
    if (s > 1.5f) s = 1.5f;
    return s;
}

/* Live settings (the in-game settings window, kit/module-src/mod/mohf_settings.c). */
float mohf_get_sens(void) { if (g_direct < 0) mohf_init(); return g_rad_per_count * 180.0f / 3.14159265f; }
void mohf_set_sens(float deg) { g_rad_per_count = deg * 3.14159265f / 180.0f; }
float mohf_get_zoom(void) { if (g_direct < 0) mohf_init(); return g_zoom; }
void mohf_set_zoom(float z) { g_zoom = z; }
int mohf_get_invert_x(void) { if (g_direct < 0) mohf_init(); return g_yaw_sign > 0.0f; }
int mohf_get_invert_y(void) { if (g_direct < 0) mohf_init(); return g_pitch_sign < 0.0f; }
void mohf_set_invert(int x, int y) { g_yaw_sign = x ? 1.0f : -1.0f; g_pitch_sign = y ? -1.0f : 1.0f; }
int mohf_get_wheel(void) { if (g_direct < 0) mohf_init(); return g_wheel_on; }
void mohf_set_wheel(int on) { g_wheel_on = on; }

/* 1 when direct mouse look is on. Cheap: called every frame from the injected hook. */
int mohf_mouse_direct(void)
{
    if (g_direct < 0) mohf_init();
    return g_direct;
}

/* Takes the mouse movement collected since the last call and returns it as yaw and pitch changes in
 * radians, times `scale`. Movement that piled up while the game was not asking (paused, a menu) is
 * dropped, so the view never jumps when play resumes. */
volatile long mohf_mouse_suspended;   /* set by the native runtime while its settings screen is open */
static void mohf_take_frame(float scale, float *yaw, float *pitch)
{
    LONG dx = InterlockedExchange(&g_dx, 0);
    LONG dy = InterlockedExchange(&g_dy, 0);
    if (mohf_mouse_suspended) { dx = 0; dy = 0; }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double gap = (double)(now.QuadPart - g_last_take.QuadPart) / (double)g_freq.QuadPart;
    g_last_take = now;
    if (gap > 0.25) { dx = 0; dy = 0; }
    *yaw = (float)dx * g_rad_per_count * g_yaw_sign * scale;
    *pitch = (float)dy * g_rad_per_count * g_pitch_sign * scale;
}

/* Free aim. The pitch hook runs first each frame: it takes the movement and returns the pitch change;
 * the yaw change is kept for mohf_mouse_yaw(). */
float mohf_mouse_pitch(void)
{
    float pitch = 0.0f;
    if (mohf_mouse_direct() != 1) return 0.0f;
    mohf_take_frame(1.0f, &g_yaw_cache, &pitch);
    return pitch;
}

float mohf_mouse_yaw(void)
{
    float y = g_yaw_cache;
    g_yaw_cache = 0.0f;
    return y;
}

/* Zoom aim (the crosshair moves inside its limits). Here the yaw hook runs first. */
float mohf_mouse_zoom_yaw(void)
{
    float yaw = 0.0f;
    if (mohf_mouse_direct() != 1) return 0.0f;
    mohf_take_frame(g_zoom, &yaw, &g_pitch_cache);
    return yaw;
}

float mohf_mouse_zoom_pitch(void)
{
    float p = g_pitch_cache;
    g_pitch_cache = 0.0f;
    return p;
}

#else  /* not Windows: direct mouse look unavailable */
int mohf_mouse_direct(void) { return 0; }
float mohf_scope_wheel(float fov) { return fov; }
void mohf_scope_debug(unsigned int cls) { (void)cls; }
float mohf_fov_scale(float fov) { (void)fov; return 1.0f; }
float mohf_mouse_pitch(void) { return 0.0f; }
float mohf_mouse_yaw(void) { return 0.0f; }
float mohf_mouse_zoom_yaw(void) { return 0.0f; }
float mohf_mouse_zoom_pitch(void) { return 0.0f; }
#endif
