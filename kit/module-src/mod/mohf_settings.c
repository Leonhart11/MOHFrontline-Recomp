// In-game settings window for Medal of Honor: Frontline. Press F10 in the game to open or close it.
//
// Changes apply at once: look and zoom-aim sensitivity, field of view, invert left/right and up/down,
// crosshair always visible, mouse wheel scope zoom. They are saved to launcher.ini (MOHF_LAUNCHER_INI,
// set by the launcher) when the window closes, so the launcher shows them next time.
// The game keeps running while the window is open; mouse movement over the window does not turn the view.
//
// This file also owns the live values of the field of view, widescreen and crosshair settings that the
// hooks in kit/inject.txt read (mohf_fov, mohf_widescreen, mohf_crosshair).

#include <stdlib.h>
#include <stdio.h>

static int g_init;
static double g_fov = 1.0;
static int g_ws, g_cross;

static void settings_init(void);

double mohf_fov(void) { if (!g_init) settings_init(); return g_fov; }
volatile int mohf_ws_off;   /* the native runtime: the front-end menus are made for 4:3 and stay 4:3 */
int mohf_widescreen(void) { if (!g_init) settings_init(); return g_ws && !mohf_ws_off; }
int mohf_widescreen_setting(void) { if (!g_init) settings_init(); return g_ws; }
int mohf_crosshair(void) { if (!g_init) settings_init(); return g_cross; }
/* setters for the native runtime's in-game settings screen (native/host/menu.c) */
void mohf_set_fov(double f) { if (!g_init) settings_init(); if (f >= 0.5 && f <= 3.0) g_fov = f; }
void mohf_set_widescreen(int on) { if (!g_init) settings_init(); g_ws = on != 0; }
void mohf_set_crosshair(int on) { if (!g_init) settings_init(); g_cross = on != 0; }

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>

float mohf_get_sens(void); void mohf_set_sens(float deg);
float mohf_get_zoom(void); void mohf_set_zoom(float z);
int mohf_get_invert_x(void); int mohf_get_invert_y(void); void mohf_set_invert(int x, int y);
int mohf_get_wheel(void); void mohf_set_wheel(int on);

enum { IDS_SENS = 200, IDS_SENSV, IDS_ZOOM, IDS_ZOOMV, IDS_FOV, IDS_FOVV, IDS_INVX, IDS_INVY, IDS_CROSS, IDS_WHEEL, IDS_CLOSE };

static volatile HWND g_hwnd;
static HFONT g_font;

HWND mohf_settings_hwnd(void) { return g_hwnd; }

static HWND add(HWND p, const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, p, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}

static int pos(HWND w, int id) { return (int)SendDlgItemMessageW(w, id, TBM_GETPOS, 0, 0); }
static int chk(HWND w, int id) { return SendDlgItemMessageW(w, id, BM_GETCHECK, 0, 0) == BST_CHECKED; }

static void labels(HWND w)
{
    wchar_t t[32];
    swprintf(t, 32, L"%.2f deg/count", pos(w, IDS_SENS) * 0.05); SetDlgItemTextW(w, IDS_SENSV, t);
    swprintf(t, 32, L"%d%%", pos(w, IDS_ZOOM)); SetDlgItemTextW(w, IDS_ZOOMV, t);
    swprintf(t, 32, L"%d%%", pos(w, IDS_FOV)); SetDlgItemTextW(w, IDS_FOVV, t);
}

static void apply(HWND w)
{
    mohf_set_sens(pos(w, IDS_SENS) * 0.05f);
    mohf_set_zoom(pos(w, IDS_ZOOM) / 100.0f);
    g_fov = pos(w, IDS_FOV) / 100.0;
    mohf_set_invert(chk(w, IDS_INVX), chk(w, IDS_INVY));
    g_cross = chk(w, IDS_CROSS);
    mohf_set_wheel(chk(w, IDS_WHEEL));
    labels(w);
}

static void save(HWND w)
{
    wchar_t ini[MAX_PATH], v[16];
    if (!GetEnvironmentVariableW(L"MOHF_LAUNCHER_INI", ini, MAX_PATH)) return;
    swprintf(v, 16, L"%d", pos(w, IDS_SENS)); WritePrivateProfileStringW(L"Launcher", L"DirectSens", v, ini);
    swprintf(v, 16, L"%d", pos(w, IDS_ZOOM)); WritePrivateProfileStringW(L"Launcher", L"ZoomSens", v, ini);
    swprintf(v, 16, L"%d", pos(w, IDS_FOV)); WritePrivateProfileStringW(L"Launcher", L"Fov", v, ini);
    WritePrivateProfileStringW(L"Launcher", L"InvertX", chk(w, IDS_INVX) ? L"1" : L"0", ini);
    WritePrivateProfileStringW(L"Launcher", L"InvertY", chk(w, IDS_INVY) ? L"1" : L"0", ini);
    WritePrivateProfileStringW(L"Launcher", L"Crosshair", chk(w, IDS_CROSS) ? L"1" : L"0", ini);
    WritePrivateProfileStringW(L"Launcher", L"WheelZoom", chk(w, IDS_WHEEL) ? L"1" : L"0", ini);
}

static void slider(HWND w, int id, int lo, int hi, int v)
{
    SendDlgItemMessageW(w, id, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
    SendDlgItemMessageW(w, id, TBM_SETPOS, TRUE, v);
}

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_CREATE: {
        add(w, L"STATIC", L"Look sensitivity:", 0, 12, 16, 120, 20, -1);
        add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | WS_TABSTOP, 130, 10, 200, 30, IDS_SENS);
        add(w, L"STATIC", L"", 0, 336, 16, 110, 20, IDS_SENSV);
        add(w, L"STATIC", L"Zoom aim:", 0, 12, 52, 120, 20, -1);
        add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | WS_TABSTOP, 130, 46, 200, 30, IDS_ZOOM);
        add(w, L"STATIC", L"", 0, 336, 52, 110, 20, IDS_ZOOMV);
        add(w, L"STATIC", L"Field of view:", 0, 12, 88, 120, 20, -1);
        add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | WS_TABSTOP, 130, 82, 200, 30, IDS_FOV);
        add(w, L"STATIC", L"", 0, 336, 88, 110, 20, IDS_FOVV);
        add(w, L"BUTTON", L"Invert left/right", BS_AUTOCHECKBOX | WS_TABSTOP, 12, 124, 200, 22, IDS_INVX);
        add(w, L"BUTTON", L"Invert up/down", BS_AUTOCHECKBOX | WS_TABSTOP, 220, 124, 200, 22, IDS_INVY);
        add(w, L"BUTTON", L"Crosshair always visible", BS_AUTOCHECKBOX | WS_TABSTOP, 12, 150, 200, 22, IDS_CROSS);
        add(w, L"BUTTON", L"Mouse wheel zooms the scope", BS_AUTOCHECKBOX | WS_TABSTOP, 220, 150, 220, 22, IDS_WHEEL);
        add(w, L"STATIC", L"Changes apply at once and are saved for next time.", 0, 12, 186, 300, 20, -1);
        add(w, L"BUTTON", L"Close (F10)", BS_DEFPUSHBUTTON | WS_TABSTOP, 340, 180, 100, 28, IDS_CLOSE);
        int sens = (int)(mohf_get_sens() / 0.05f + 0.5f);
        slider(w, IDS_SENS, 1, 40, sens < 1 ? 1 : sens);
        slider(w, IDS_ZOOM, 10, 100, (int)(mohf_get_zoom() * 100.0f + 0.5f));
        slider(w, IDS_FOV, 100, 150, (int)(g_fov * 100.0 + 0.5));
        CheckDlgButton(w, IDS_INVX, mohf_get_invert_x() ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(w, IDS_INVY, mohf_get_invert_y() ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(w, IDS_CROSS, g_cross ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(w, IDS_WHEEL, mohf_get_wheel() ? BST_CHECKED : BST_UNCHECKED);
        labels(w);
        return 0;
    }
    case WM_HSCROLL: apply(w); return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == IDS_CLOSE) { DestroyWindow(w); return 0; }
        if (HIWORD(wp) == BN_CLICKED) apply(w);
        return 0;
    case WM_CLOSE: DestroyWindow(w); return 0;
    case WM_DESTROY: save(w); g_hwnd = NULL; return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

static void open_window(void)
{
    static int registered;
    HINSTANCE inst = GetModuleHandleW(NULL);
    if (!registered) {
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES };
        InitCommonControlsEx(&icc);
        WNDCLASSW wc; ZeroMemory(&wc, sizeof(wc));
        wc.lpfnWndProc = wndproc; wc.hInstance = inst; wc.lpszClassName = L"MOHFSettings";
        wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512))  /* IDC_ARROW; the module is not built with UNICODE */; wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
        RegisterClassW(&wc);
        NONCLIENTMETRICSW ncm = { sizeof(ncm) };
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        g_font = CreateFontIndirectW(&ncm.lfMessageFont);
        registered = 1;
    }
    RECT r = { 0, 0, 452, 220 };
    DWORD style = WS_CAPTION | WS_SYSMENU | WS_POPUP;
    AdjustWindowRect(&r, style, FALSE);
    int w = r.right - r.left, h = r.bottom - r.top;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;
    HWND hw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"MOHFSettings", L"Medal of Honor: Frontline - settings",
                              style | WS_VISIBLE, x, y, w, h, NULL, NULL, inst, NULL);
    if (!hw) return;
    g_hwnd = hw;
    ClipCursor(NULL);                    /* the game keeps the cursor inside its window; free it */
    SetForegroundWindow(hw);
}

static DWORD WINAPI settings_thread(LPVOID unused)
{
    (void)unused;
    int was_down = 0;
    for (;;) {
        MsgWaitForMultipleObjects(0, NULL, FALSE, 30, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (!g_hwnd || !IsDialogMessageW(g_hwnd, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        }
        int down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
        if (down && !was_down) {
            DWORD pid = 0;
            HWND fg = GetForegroundWindow();
            if (fg) GetWindowThreadProcessId(fg, &pid);
            if (pid == GetCurrentProcessId()) {          /* only from the game (or this window) */
                if (g_hwnd) DestroyWindow(g_hwnd);
                else open_window();
            }
        }
        was_down = down;
    }
    return 0;
}

static void settings_init(void)
{
    if (InterlockedCompareExchange((volatile LONG *)&g_init, 1, 0) != 0) return;
    const char *e = getenv("MOHF_FOV");
    g_fov = e && e[0] ? atof(e) : 1.0;
    if (g_fov < 0.5 || g_fov > 3.0) g_fov = 1.0;
    e = getenv("MOHF_WIDESCREEN"); g_ws = e && e[0] == '1';
    e = getenv("MOHF_CROSSHAIR"); g_cross = e && e[0] == '1';
    HANDLE t = CreateThread(NULL, 0, settings_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

#else
static void settings_init(void)
{
    g_init = 1;
    const char *e = getenv("MOHF_FOV");
    g_fov = e && e[0] ? atof(e) : 1.0;
    if (g_fov < 0.5 || g_fov > 3.0) g_fov = 1.0;
    e = getenv("MOHF_WIDESCREEN"); g_ws = e && e[0] == '1';
    e = getenv("MOHF_CROSSHAIR"); g_cross = e && e[0] == '1';
}
void *mohf_settings_hwnd(void) { return 0; }
#endif
