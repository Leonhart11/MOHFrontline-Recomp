/* Input on Windows: keyboard and mouse, Xbox controllers (XInput) and PlayStation, Nintendo and other controllers
 * (DirectInput), mapped onto the GameCube pad with bindings kept in launcher.ini [Controls]. Every device is read
 * every poll, so switching between them needs nothing; the one used last decides whether the mouse cursor shows
 * (keyboard/mouse in a menu: shown, and the mouse works the menu; in play: hidden and kept in the window). */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>
#include <dinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "input.h"
#include "prompts.h"

HWND plat_hwnd(void);
extern int menu_active(void);

/* ---------------- bindings ---------------- */
enum { PH_NONE, PH_SOUTH, PH_EAST, PH_WEST, PH_NORTH, PH_L1, PH_R1, PH_L2, PH_R2, PH_SELECT, PH_START, PH_L3, PH_R3,
       PH_DUP, PH_DDOWN, PH_DLEFT, PH_DRIGHT, PH_N };
static const char *const act_key[ACT_N] = { "A", "B", "X", "Y", "Z", "L", "R", "Start", "DUp", "DDown", "DLeft", "DRight",
                                            "Forward", "Back", "Left", "Right", "Walk" };
/* the game's default ("MOH Sharpshooter") meaning of each GameCube button */
static const char *const act_label[ACT_N] = { "Action (A)", "Melee (B)", "Crouch (X)", "Jump (Y)", "Reload (Z)", "Aim (L)", "Fire (R)",
    "Pause (Start)", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right", "Move Forward", "Move Back", "Strafe Left", "Strafe Right", "Walk" };
static const char *const fam_name[4] = { "Xbox", "PlayStation", "Nintendo", "Controller" };
static const char *const ph_name[4][PH_N] = {
    { "-", "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "View", "Menu", "LS", "RS", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right" },
    { "-", "Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "Share", "Options", "L3", "R3", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right" },
    { "-", "B", "A", "Y", "X", "L", "R", "ZL", "ZR", "Minus", "Plus", "L Stick", "R Stick", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right" },
    { "-", "Button 1", "Button 2", "Button 3", "Button 4", "L1", "R1", "L2", "R2", "Select", "Start", "L3", "R3", "D-Pad Up", "D-Pad Down", "D-Pad Left", "D-Pad Right" } };
/* the original controls on each kind of controller: by position on Xbox and PlayStation pads (the GameCube's big A
   at the bottom), by the printed letters on Nintendo pads */
static const unsigned char pad_default[4][ACT_PAD_N] = {
    { PH_SOUTH, PH_WEST, PH_EAST, PH_NORTH, PH_R1, PH_L2, PH_R2, PH_START, PH_DUP, PH_DDOWN, PH_DLEFT, PH_DRIGHT },
    { PH_SOUTH, PH_WEST, PH_EAST, PH_NORTH, PH_R1, PH_L2, PH_R2, PH_START, PH_DUP, PH_DDOWN, PH_DLEFT, PH_DRIGHT },
    { PH_EAST, PH_SOUTH, PH_NORTH, PH_WEST, PH_R1, PH_L2, PH_R2, PH_START, PH_DUP, PH_DDOWN, PH_DLEFT, PH_DRIGHT },
    { PH_SOUTH, PH_WEST, PH_EAST, PH_NORTH, PH_R1, PH_L2, PH_R2, PH_START, PH_DUP, PH_DDOWN, PH_DLEFT, PH_DRIGHT } };
static const unsigned char key_default[ACT_N] = { 'E', 'F', 'C', VK_SPACE, 'R', VK_RBUTTON, VK_LBUTTON, VK_ESCAPE, '1', '2', 'Z', 'X',
                                                  'W', 'S', 'A', 'D', VK_LSHIFT };
static unsigned char g_pad[4][ACT_PAD_N], g_key[ACT_N];
static int g_inited;

static const char *ini_path(void) { return getenv("MOHF_LAUNCHER_INI"); }
static void bindings_load(void)
{
    memcpy(g_pad, pad_default, sizeof g_pad); memcpy(g_key, key_default, sizeof g_key);
    const char *ini = ini_path(); if (!ini) return;
    char k[40];
    for (int a = 0; a < ACT_N; a++) {
        snprintf(k, sizeof k, "Key_%s", act_key[a]); int v = GetPrivateProfileIntA("Controls", k, -1, ini); if (v > 0 && v < 256) g_key[a] = (unsigned char)v;
        if (a < ACT_PAD_N) for (int f = 0; f < 4; f++) {
            snprintf(k, sizeof k, "Pad%s_%s", f == 0 ? "Xbox" : f == 1 ? "Sony" : f == 2 ? "Nintendo" : "Other", act_key[a]);
            v = GetPrivateProfileIntA("Controls", k, -1, ini); if (v >= 0 && v < PH_N) g_pad[f][a] = (unsigned char)v; }
    }
}
void input_save(void)
{
    const char *ini = ini_path(); if (!ini) return;
    char k[40], v[16];
    for (int a = 0; a < ACT_N; a++) {
        snprintf(k, sizeof k, "Key_%s", act_key[a]); snprintf(v, sizeof v, "%d", g_key[a]); WritePrivateProfileStringA("Controls", k, v, ini);
        if (a < ACT_PAD_N) for (int f = 0; f < 4; f++) {
            snprintf(k, sizeof k, "Pad%s_%s", f == 0 ? "Xbox" : f == 1 ? "Sony" : f == 2 ? "Nintendo" : "Other", act_key[a]);
            snprintf(v, sizeof v, "%d", g_pad[f][a]); WritePrivateProfileStringA("Controls", k, v, ini); }
    }
}

/* ---------------- controllers ---------------- */
typedef struct { unsigned ph; float lx, ly, rx, ry, lt, rt; int ok; } PadState;     /* sticks -1..1, up positive */

/* XInput, loaded at run time; slots with nothing in them are asked again only every 2 s (asking is slow) */
typedef struct { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XPad;
typedef struct { DWORD packet; XPad pad; } XState;
typedef DWORD (WINAPI *XGetState)(DWORD, XState *);
static XGetState xget; static int xtried; static int x_conn[4]; static DWORD x_retry[4];
static int read_xinput(PadState *p)
{
    if (!xtried) { xtried = 1; HMODULE m = LoadLibraryW(L"xinput1_4.dll"); if (!m) m = LoadLibraryW(L"xinput9_1_0.dll"); if (m) xget = (XGetState)GetProcAddress(m, "XInputGetState"); }
    if (!xget) return 0;
    int any = 0; DWORD now = GetTickCount();
    for (int i = 0; i < 4; i++) {
        if (!x_conn[i] && (int)(now - x_retry[i]) < 0) continue;
        XState x;
        if (xget((DWORD)i, &x) != 0) { x_conn[i] = 0; x_retry[i] = now + 2000; continue; }
        x_conn[i] = 1; any = 1;
        WORD b = x.pad.buttons;
        static const struct { WORD m; int ph; } M[] = { { 0x1000, PH_SOUTH }, { 0x2000, PH_EAST }, { 0x4000, PH_WEST }, { 0x8000, PH_NORTH },
            { 0x0100, PH_L1 }, { 0x0200, PH_R1 }, { 0x0020, PH_SELECT }, { 0x0010, PH_START }, { 0x0040, PH_L3 }, { 0x0080, PH_R3 },
            { 0x0001, PH_DUP }, { 0x0002, PH_DDOWN }, { 0x0004, PH_DLEFT }, { 0x0008, PH_DRIGHT } };
        for (unsigned k = 0; k < sizeof M / sizeof M[0]; k++) if (b & M[k].m) p->ph |= 1u << M[k].ph;
        float lt = x.pad.lt / 255.f, rt = x.pad.rt / 255.f;
        if (lt > p->lt) p->lt = lt; if (rt > p->rt) p->rt = rt;
        float lx = x.pad.lx / 32767.f, ly = x.pad.ly / 32767.f, rx = x.pad.rx / 32767.f, ry = x.pad.ry / 32767.f;
        if (fabsf(lx) + fabsf(ly) > fabsf(p->lx) + fabsf(p->ly)) { p->lx = lx; p->ly = ly; }
        if (fabsf(rx) + fabsf(ry) > fabsf(p->rx) + fabsf(p->ry)) { p->rx = rx; p->ry = ry; }
    }
    return any;
}

/* DirectInput controllers (anything that isn't an XInput pad): the first one found is used */
static IDirectInput8W *g_di; static IDirectInputDevice8W *g_dev; static int g_dev_fam = PAD_NONE, g_enum_due = 1;
/* Looking for controllers (DirectInput's EnumDevices) can take seconds with some USB/Bluetooth devices attached, and
   Windows asks for it again whenever a device comes or goes. It ran on the game's thread: the game froze for that long.
   It runs on its own thread now; the controller found is picked up on the next read. */
static volatile LONG g_enum_busy; static IDirectInputDevice8W *volatile g_dev_new; static volatile int g_dev_new_fam;
static unsigned g_xin_ids[16]; static int g_nxin;          /* VID/PID of XInput pads, skipped here */
static void collect_xinput_ids(void)
{
    g_nxin = 0; UINT n = 0;
    if (GetRawInputDeviceList(NULL, &n, sizeof(RAWINPUTDEVICELIST)) != 0 || !n) return;
    RAWINPUTDEVICELIST *l = calloc(n, sizeof *l); if (!l) return;
    UINT got = GetRawInputDeviceList(l, &n, sizeof(RAWINPUTDEVICELIST));
    for (UINT i = 0; i < got && i < n && g_nxin < 16; i++) {
        if (l[i].dwType != RIM_TYPEHID) continue;
        char name[512]; UINT len = sizeof name;
        if ((int)GetRawInputDeviceInfoA(l[i].hDevice, RIDI_DEVICENAME, name, &len) <= 0) continue;
        if (!strstr(name, "IG_") && !strstr(name, "ig_")) continue;     /* XInput pads show "IG_" in their device path */
        unsigned vid = 0, pid = 0; const char *v = strstr(name, "VID_"); if (!v) v = strstr(name, "vid_"); const char *pp = strstr(name, "PID_"); if (!pp) pp = strstr(name, "pid_");
        if (v) vid = (unsigned)strtoul(v + 4, NULL, 16); if (pp) pid = (unsigned)strtoul(pp + 4, NULL, 16);
        g_xin_ids[g_nxin++] = vid | pid << 16;
    }
    free(l);
}
static BOOL CALLBACK enum_cb(LPCDIDEVICEINSTANCEW inst, LPVOID ctx)
{
    (void)ctx;
    unsigned id = (unsigned)inst->guidProduct.Data1, vid = id & 0xFFFF;
    for (int i = 0; i < g_nxin; i++) if (g_xin_ids[i] == id) return DIENUM_CONTINUE;
    if (vid == 0x045E) return DIENUM_CONTINUE;                 /* Microsoft: an Xbox pad, read through XInput */
    IDirectInputDevice8W *d = NULL;
    if (FAILED(g_di->lpVtbl->CreateDevice(g_di, &inst->guidInstance, &d, NULL)) || !d) return DIENUM_CONTINUE;
    if (FAILED(d->lpVtbl->SetDataFormat(d, &c_dfDIJoystick2))) { d->lpVtbl->Release(d); return DIENUM_CONTINUE; }
    d->lpVtbl->SetCooperativeLevel(d, plat_hwnd(), DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    DIPROPRANGE r; memset(&r, 0, sizeof r); r.diph.dwSize = sizeof r; r.diph.dwHeaderSize = sizeof r.diph; r.diph.dwHow = DIPH_DEVICE; r.lMin = -32768; r.lMax = 32767;
    d->lpVtbl->SetProperty(d, DIPROP_RANGE, &r.diph);
    d->lpVtbl->Acquire(d);
    g_dev_new_fam = vid == 0x054C ? PAD_SONY : vid == 0x057E ? PAD_NINTENDO : PAD_GENERIC; g_dev_new = d;
    return DIENUM_STOP;
}
static DWORD WINAPI enum_thread(LPVOID arg)
{
    (void)arg;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (g_di || SUCCEEDED(DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void **)&g_di, NULL))) {
        collect_xinput_ids();
        g_di->lpVtbl->EnumDevices(g_di, DI8DEVCLASS_GAMECTRL, enum_cb, NULL, DIEDFL_ATTACHEDONLY);
    } else g_di = NULL;
    InterlockedExchange(&g_enum_busy, 0);
    return 0;
}
static void dinput_enum(void)
{
    if (g_enum_busy) return;                          /* still looking: ask again when it's done */
    g_enum_due = 0;
    if (g_dev) { g_dev->lpVtbl->Unacquire(g_dev); g_dev->lpVtbl->Release(g_dev); g_dev = NULL; g_dev_fam = PAD_NONE; }
    InterlockedExchange(&g_enum_busy, 1);
    HANDLE t = CreateThread(NULL, 0, enum_thread, NULL, 0, NULL);
    if (t) CloseHandle(t); else InterlockedExchange(&g_enum_busy, 0);
}
void input_devices_changed(void) { g_enum_due = 1; }
static float axis(LONG v) { float f = v / 32767.f; return f < -1 ? -1 : f > 1 ? 1 : f; }
static float trig(LONG v) { return (v + 32768) / 65535.f; }
static int read_dinput(PadState *p)
{
    if (!g_dev) return 0;
    DIJOYSTATE2 s;
    if (FAILED(g_dev->lpVtbl->Poll(g_dev)) || FAILED(g_dev->lpVtbl->GetDeviceState(g_dev, sizeof s, &s))) {
        if (FAILED(g_dev->lpVtbl->Acquire(g_dev))) { static int fails; if (++fails > 120) { fails = 0; g_enum_due = 1; } }
        return 0;
    }
    /* button numbers of the usual DirectInput layouts (DualShock 4 / DualSense; Switch Pro) */
    static const int sony[14] = { PH_WEST, PH_SOUTH, PH_EAST, PH_NORTH, PH_L1, PH_R1, PH_L2, PH_R2, PH_SELECT, PH_START, PH_L3, PH_R3, PH_NONE, PH_NONE };
    static const int nin[14] = { PH_SOUTH, PH_EAST, PH_WEST, PH_NORTH, PH_L1, PH_R1, PH_L2, PH_R2, PH_SELECT, PH_START, PH_L3, PH_R3, PH_NONE, PH_NONE };
    const int *M = g_dev_fam == PAD_NINTENDO ? nin : sony;
    for (int i = 0; i < 14; i++) if ((s.rgbButtons[i] & 0x80) && M[i] != PH_NONE) p->ph |= 1u << M[i];
    DWORD pov = s.rgdwPOV[0];
    if (LOWORD(pov) != 0xFFFF) {
        if (pov >= 31500 || pov <= 4500) p->ph |= 1u << PH_DUP;
        if (pov >= 4500 && pov <= 13500) p->ph |= 1u << PH_DRIGHT;
        if (pov >= 13500 && pov <= 22500) p->ph |= 1u << PH_DDOWN;
        if (pov >= 22500 && pov <= 31500) p->ph |= 1u << PH_DLEFT;
    }
    float lx = axis(s.lX), ly = -axis(s.lY);
    /* the right stick is Z/Rz on PlayStation-style pads and Rx/Ry on others: take the pair that is moved */
    float zx = axis(s.lZ), zy = -axis(s.lRz), rx2 = axis(s.lRx), ry2 = -axis(s.lRy), rx, ry;
    if (g_dev_fam == PAD_SONY) { rx = zx; ry = zy; float l2 = trig(s.lRx), r2 = trig(s.lRy); if (l2 > p->lt) p->lt = l2; if (r2 > p->rt) p->rt = r2; }
    else if (fabsf(rx2) + fabsf(ry2) > fabsf(zx) + fabsf(zy)) { rx = rx2; ry = ry2; } else { rx = zx; ry = zy; }
    if (fabsf(lx) + fabsf(ly) > fabsf(p->lx) + fabsf(p->ly)) { p->lx = lx; p->ly = ly; }
    if (fabsf(rx) + fabsf(ry) > fabsf(p->rx) + fabsf(p->ry)) { p->rx = rx; p->ry = ry; }
    if ((p->ph >> PH_L2) & 1) p->lt = 1; if ((p->ph >> PH_R2) & 1) p->rt = 1;
    return 1;
}
static int g_pad_fam = PAD_NONE;
static void read_pads(PadState *p)
{
    memset(p, 0, sizeof *p);
    if (g_enum_due) dinput_enum();
    if (!g_enum_busy && g_dev_new) { g_dev = g_dev_new; g_dev_fam = g_dev_new_fam; g_dev_new = NULL; }   /* a controller the search found */
    int x = read_xinput(p), d = read_dinput(p);
    p->ok = x || d;
    g_pad_fam = x ? PAD_XBOX : d ? g_dev_fam : PAD_NONE;
    if (p->lt > 0.5f) p->ph |= 1u << PH_L2;
    if (p->rt > 0.5f) p->ph |= 1u << PH_R2;
}
int input_pad_family(void) { return g_pad_fam; }
const char *input_pad_family_name(void) { return g_pad_fam == PAD_NONE ? "None connected" : fam_name[g_pad_fam]; }
static int fam_for_binding(void) { return g_pad_fam == PAD_NONE ? PAD_XBOX : g_pad_fam; }

/* ---------------- keyboard and mouse ---------------- */
static int g_kbm_active = 1, g_wheel_acc, g_clicks, g_win_active = 1, g_mouse_x, g_mouse_y, g_cursor_shown = -1;
static DWORD g_mouse_moved;          /* when the mouse last moved (hover follows the mouse only while it moves) */
static int fg(void) { return GetForegroundWindow() == plat_hwnd(); }
static int key(int vk) { return fg() && (GetAsyncKeyState(vk) & 0x8000); }
static int is_mouse_vk(int vk) { return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2; }
static int reserved_vk(int vk)     /* keys the runtime itself uses */
{
    return vk == VK_F1 || vk == VK_F5 || vk == VK_F6 || vk == VK_F7 || vk == VK_F9 || vk == VK_OEM_MINUS || vk == VK_OEM_PLUS ||
           vk == VK_SUBTRACT || vk == VK_ADD;
}
void input_window_msg(unsigned m, uintptr_t wp, intptr_t lp)
{
    switch (m) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: g_kbm_active = 1; break;
    case WM_LBUTTONDOWN: g_kbm_active = 1; g_clicks |= 1; break;
    case WM_RBUTTONDOWN: g_kbm_active = 1; g_clicks |= 2; break;
    case WM_MBUTTONDOWN: case WM_XBUTTONDOWN: g_kbm_active = 1; break;
    case WM_MOUSEWHEEL: g_kbm_active = 1; g_wheel_acc += (short)HIWORD(wp) / 120; break;
    case WM_MOUSEMOVE: { int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (abs(x - g_mouse_x) + abs(y - g_mouse_y) > 6) g_kbm_active = 1;
        if (x != g_mouse_x || y != g_mouse_y) g_mouse_moved = GetTickCount();
        g_mouse_x = x; g_mouse_y = y; break; }
    case WM_ACTIVATE: g_win_active = LOWORD(wp) != WA_INACTIVE; g_cursor_shown = -1; break;
    case WM_SIZE: case WM_MOVE: g_cursor_shown = -1; break;
    case WM_DEVICECHANGE: g_enum_due = 1; break;
    }
}
int input_active_kbm(void) { return g_kbm_active; }
int input_mouse(int *x, int *y, int *clicks, int *wheel)
{
    *x = g_mouse_x; *y = g_mouse_y; *clicks = g_clicks; *wheel = g_wheel_acc; g_clicks = 0; g_wheel_acc = 0;
    return g_kbm_active;
}
/* the cursor: shown in menus while keyboard/mouse is in use, otherwise hidden and held in the window */
static void cursor_policy(int gameplay)
{
    int want = !g_win_active || (g_kbm_active && !gameplay);
    if (want == g_cursor_shown) return;
    g_cursor_shown = want;
    if (want) { ClipCursor(NULL); while (ShowCursor(TRUE) < 0) {} }
    else { RECT rc; HWND w = plat_hwnd(); GetClientRect(w, &rc); MapWindowPoints(w, NULL, (POINT *)&rc, 2); ClipCursor(&rc); while (ShowCursor(FALSE) >= 0) {} }
}
const char *input_key_name(int act)
{
    static char b[64]; int vk = g_key[act];
    switch (vk) { case VK_LBUTTON: return "Left Mouse"; case VK_RBUTTON: return "Right Mouse"; case VK_MBUTTON: return "Middle Mouse";
                  case VK_XBUTTON1: return "Mouse 4"; case VK_XBUTTON2: return "Mouse 5"; case 0: return "-"; }
    UINT sc = MapVirtualKeyA((UINT)vk, 0 /* MAPVK_VK_TO_VSC */); LONG lp = (LONG)(sc << 16);
    if (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END ||
        vk == VK_PRIOR || vk == VK_NEXT || vk == VK_RCONTROL || vk == VK_RMENU || vk == VK_DIVIDE || vk == VK_NUMLOCK) lp |= 1 << 24;
    if (!GetKeyNameTextA(lp, b, sizeof b)) snprintf(b, sizeof b, "Key %d", vk);
    return b;
}
const char *input_pad_name(int act) { int f = fam_for_binding(); return act < ACT_PAD_N ? ph_name[f][g_pad[f][act]] : "-"; }
const char *input_act_name(int act) { return act >= 0 && act < ACT_N ? act_label[act] : ""; }
void input_reset(int pad)
{
    if (pad) { int f = fam_for_binding(); memcpy(g_pad[f], pad_default[f], ACT_PAD_N); }
    else memcpy(g_key, key_default, sizeof g_key);
    input_save();
}

/* ---------------- rebinding ---------------- */
static int g_cap = -1, g_cap_armed; static DWORD g_cap_t0; static PadState g_last_pad;
void input_capture_begin(int pad) { g_cap = pad; g_cap_armed = 0; g_cap_t0 = GetTickCount(); }
int input_capture_poll(int act)
{
    if (g_cap < 0) return -1;
    if (GetTickCount() - g_cap_t0 > 10000) { g_cap = -1; return -1; }
    if (g_cap == 0) {
        int down = -1;
        for (int vk = 1; vk < 255; vk++) if (key(vk)) { down = vk; break; }
        if (!g_cap_armed) { if (down < 0) g_cap_armed = 1; return 0; }       /* first everything let go */
        if (down < 0) return 0;
        if (down == VK_ESCAPE && act != ACT_START) { g_cap = -1; return -1; }
        if (reserved_vk(down) || down == VK_SHIFT || down == VK_CONTROL || down == VK_MENU) {
            if (down == VK_SHIFT) down = key(VK_RSHIFT) ? VK_RSHIFT : VK_LSHIFT;
            else if (down == VK_CONTROL) down = key(VK_RCONTROL) ? VK_RCONTROL : VK_LCONTROL;
            else if (down == VK_MENU) down = key(VK_RMENU) ? VK_RMENU : VK_LMENU;
            else return 0;
        }
        for (int a = 0; a < ACT_N; a++) if (a != act && g_key[a] == down) g_key[a] = g_key[act];   /* swap with the action that had it */
        g_key[act] = (unsigned char)down; g_cap = -1; input_save(); return 1;
    }
    if (act >= ACT_PAD_N) { g_cap = -1; return -1; }
    if (key(VK_ESCAPE)) { g_cap = -1; return -1; }
    unsigned ph = g_last_pad.ph & ~(1u << PH_NONE);
    if (!g_cap_armed) { if (!ph) g_cap_armed = 1; return 0; }
    if (!ph) return 0;
    int b = 0; while (!((ph >> b) & 1)) b++;
    int f = fam_for_binding();
    for (int a = 0; a < ACT_PAD_N; a++) if (a != act && g_pad[f][a] == b) g_pad[f][a] = g_pad[f][act];
    g_pad[f][act] = (unsigned char)b; g_cap = -1; input_save(); return 1;
}

/* ---------------- the button prompts in the game's menus (prompts.c) ---------------- */
static void prompts_update(void)
{
    PromptInfo pi; memset(&pi, 0, sizeof pi);
    int f = fam_for_binding();
    pi.style = g_kbm_active ? PS_KEYS : f == PAD_SONY ? PS_SONY : f == PAD_NINTENDO ? PS_NINTENDO : f == PAD_GENERIC ? PS_GENERIC : PS_XBOX;
    static const char *const shortn[4][PH_N] = {
        { "-", "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "View", "Menu", "LS", "RS", "Up", "Down", "Left", "Right" },
        { "-", "X", "O", "[]", "/\\", "L1", "R1", "L2", "R2", "Share", "Opt", "L3", "R3", "Up", "Down", "Left", "Right" },
        { "-", "B", "A", "Y", "X", "L", "R", "ZL", "ZR", "-", "+", "LS", "RS", "Up", "Down", "Left", "Right" },
        { "-", "1", "2", "3", "4", "L1", "R1", "L2", "R2", "Sel", "Start", "L3", "R3", "Up", "Down", "Left", "Right" } };
    for (int i = 0; i < 4; i++) {
        int ph = g_pad[f][ACT_A + i]; pi.ph[i] = ph; snprintf(pi.pad[i], sizeof pi.pad[i], "%s", ph < PH_N ? shortn[f][ph] : "-");
        int vk = g_key[ACT_A + i];
        if (i == 0 && vk != VK_RETURN) { int bound = 0; for (int a = 0; a < ACT_N; a++) if (g_key[a] == VK_RETURN) bound = 1; if (!bound) vk = VK_RETURN; }   /* Enter selects */
        if (i == 1 && g_key[ACT_START] == VK_ESCAPE) vk = VK_ESCAPE;      /* Esc goes back in the menus (input_pad) */
        const char *nm;
        switch (vk) { case VK_RETURN: nm = "Enter"; break; case VK_ESCAPE: nm = "Esc"; break; case VK_SPACE: nm = "Space"; break; case VK_BACK: nm = "Bksp"; break;
                      case VK_TAB: nm = "Tab"; break; case VK_LSHIFT: case VK_RSHIFT: case VK_SHIFT: nm = "Shift"; break; case VK_LCONTROL: case VK_RCONTROL: case VK_CONTROL: nm = "Ctrl"; break;
                      case VK_LMENU: case VK_RMENU: case VK_MENU: nm = "Alt"; break; case VK_LBUTTON: nm = "LMB"; break; case VK_RBUTTON: nm = "RMB"; break; case VK_MBUTTON: nm = "MMB"; break;
                      case VK_XBUTTON1: nm = "M4"; break; case VK_XBUTTON2: nm = "M5"; break;
                      default: { int a = ACT_A + i; int save = g_key[a]; g_key[a] = (unsigned char)vk; nm = input_key_name(a); g_key[a] = (unsigned char)save; } }
        snprintf(pi.key[i], sizeof pi.key[i], "%s", nm);
    }
    prompts_set(&pi);
}

/* ---------------- the pad the game sees ---------------- */
static int clampi(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static const unsigned gc_bit[ACT_PAD_N] = { 0x01000000, 0x02000000, 0x04000000, 0x08000000, 0x00100000, 0x00400000, 0x00200000,
                                            0x10000000, 0x00080000, 0x00040000, 0x00010000, 0x00020000 };
void input_pad(uint32_t *hi, uint32_t *lo, int gameplay)
{
    if (!g_inited) { g_inited = 1; bindings_load(); }
    uint32_t bits = 0x00800000u; int sx = 128, sy = 128, cx = 128, cy = 128, la = 0, ra = 0;
    PadState p; read_pads(&p);
    /* a controller in use takes over from the keyboard/mouse (and the other way round in input_window_msg) */
    if (p.ok && (p.ph || fabsf(p.lx) > 0.35f || fabsf(p.ly) > 0.35f || fabsf(p.rx) > 0.35f || fabsf(p.ry) > 0.35f || p.lt > 0.3f || p.rt > 0.3f)) g_kbm_active = 0;
    /* the controller's View / Share / Minus button (the GameCube pad has none): the PC settings screen, unless bound */
    {   static int was; int f = fam_for_binding(), bound = 0, now = (p.ph >> PH_SELECT) & 1;
        for (int a = 0; a < ACT_PAD_N; a++) if (g_pad[f][a] == PH_SELECT) bound = 1;
        if (now && !was && !bound && g_cap < 0) { extern int g_menu_toggle; g_menu_toggle = 1; }
        was = now; }
    g_last_pad = p;
    int capturing = g_cap >= 0;
    cursor_policy(gameplay);
    prompts_update();
    if (capturing) { *hi = 0x00808080u; *lo = 0x80800000u; return; }

    /* keyboard and mouse */
    int menu_mouse = !gameplay && g_kbm_active;            /* in the game's menus the mouse buttons work the menu */
    static int mouse_hold;                                 /* after a menu click: mouse buttons do nothing until let go */
    if (menu_mouse) mouse_hold = 1;
    else if (mouse_hold && !key(VK_LBUTTON) && !key(VK_RBUTTON) && !key(VK_MBUTTON)) mouse_hold = 0;
    unsigned used[8] = { 0 };
    for (int a = 0; a < ACT_N; a++) { int vk = g_key[a]; used[vk >> 5] |= 1u << (vk & 31); }
    for (int a = 0; a < ACT_PAD_N; a++) {
        int vk = g_key[a]; if (!vk) continue;
        if (is_mouse_vk(vk) && (menu_mouse || mouse_hold)) continue;
        if (key(vk)) { bits |= gc_bit[a]; if (a == ACT_L) la = 255; if (a == ACT_R) ra = 255; }
    }
    /* Esc (Start by default) goes back in the front-end menus, where Start has no use; in a level it still pauses */
    { extern int host_in_level(void); if (g_key[ACT_START] == VK_ESCAPE && !gameplay && !host_in_level() && key(VK_ESCAPE)) { bits &= ~gc_bit[ACT_START]; bits |= gc_bit[ACT_B]; } }
    /* fixed extras, where not bound to something else: Enter = A, Backspace = B, arrows move */
    #define FREE(vk) (!((used[(vk) >> 5] >> ((vk) & 31)) & 1))
    if (FREE(VK_RETURN) && key(VK_RETURN)) bits |= gc_bit[ACT_A];
    if (FREE(VK_BACK) && key(VK_BACK)) bits |= gc_bit[ACT_B];
    int fy = (key(g_key[ACT_FWD]) || (FREE(VK_UP) && key(VK_UP))) - (key(g_key[ACT_BACK]) || (FREE(VK_DOWN) && key(VK_DOWN)));
    int fx = (key(g_key[ACT_RIGHT]) || (FREE(VK_RIGHT) && key(VK_RIGHT))) - (key(g_key[ACT_LEFT]) || (FREE(VK_LEFT) && key(VK_LEFT)));
    #undef FREE
    /* walking: half the stick straight ahead or sideways; 32 per axis on a diagonal gives the same speed (the game
       has a wide dead zone on each axis) */
    int m = key(g_key[ACT_WALK]) ? (fx && fy ? 32 : 50) : 100;
    sy += fy * m; sx += fx * m;
    if (menu_mouse) {
        static int a_pulse, b_pulse, x_pulse, y_pulse, up_pulse, dn_pulse, l_pulse, r_pulse, a_after, want_click = -1; static DWORD nav_at, click_until;
        extern int host_menu_hit(float, float); extern int host_menu_sel(void); extern int host_menu_count(void); extern int host_menu_axis(void);
        /* the cursor in the game's 640x480 screen (as shown, letterboxed) */
        RECT rc; GetClientRect(plat_hwnd(), &rc); int ww = rc.right, wh = rc.bottom; extern int gxr_widescreen;
        float aspect = gxr_widescreen ? 16.f / 9.f : 4.f / 3.f; int dw = ww, dh = (int)(ww / aspect); if (dh > wh) { dh = wh; dw = (int)(wh * aspect); }
        float gx = dw ? (g_mouse_x - (ww - dw) / 2) * 640.f / dw : 0, gy = dh ? (g_mouse_y - (wh - dh) / 2) * 480.f / dh : 0;
        int hit = menu_active() ? -1 : host_menu_hit(gx, gy);
        static int last_hit = -1;
        DWORD now = GetTickCount(); int moving = now - g_mouse_moved < 400, busy = up_pulse || dn_pulse || l_pulse || r_pulse;
        if (hit == 0 || hit == 1) {                                    /* the pause menu: hover picks, click chooses */
            int sel = host_menu_sel();
            if (hit != sel && !l_pulse && !r_pulse && (hit != last_hit || (g_clicks & 1))) { if (hit == 0) l_pulse = 6; else r_pulse = 6; }
            if (g_clicks & 1) { if (hit == sel) a_pulse = 6; else a_after = 14; g_clicks &= ~1; }
        } else if (hit >= 20 && hit < 40) {                            /* a vertical list: hover steps the highlight there */
            int want = hit - 20, sel = host_menu_sel();
            if (want != sel && !busy && (moving || (g_clicks & 1))) { if (want < sel) up_pulse = 6; else dn_pulse = 6; }
            if (g_clicks & 1) { if (want == sel) a_pulse = 6; else a_after = 8 + 8 * abs(want - sel); g_clicks &= ~1; }
        } else if (hit >= 40 && hit < 50 && (g_clicks & 1)) {          /* a button prompt: its button */
            int k = hit - 40;
            if (k == PK_A) a_pulse = 6; else if (k == PK_B) b_pulse = 6; else if (k == PK_X) x_pulse = 6; else if (k == PK_Y) y_pulse = 6;
            g_clicks &= ~1;
        } else if (hit >= 50 && hit < 54 && (g_clicks & 1)) {          /* the D-pad prompt */
            int d = hit - 50; if (d == 0) up_pulse = 6; else if (d == 1) dn_pulse = 6; else if (d == 2) l_pulse = 6; else r_pulse = 6;
            g_clicks &= ~1;
        } else if (hit >= 100) {                                       /* an item of the screen's menu: hover moves the highlight there, click picks it */
            int want = hit - 100, sel = host_menu_sel(), n = host_menu_count();
            if (sel >= 0 && n > 0 && want != sel && !busy && (int)(now - nav_at) >= 0 && (moving || (g_clicks & 1) || want_click == want)) {
                int fwd = (want - sel + n) % n, back = n - fwd;
                if (host_menu_axis()) { if (fwd <= back) dn_pulse = 5; else up_pulse = 5; } else { if (fwd <= back) r_pulse = 5; else l_pulse = 5; }
                nav_at = now + 120;
            }
            if (g_clicks & 1) { if (want == sel) a_pulse = 6; else { want_click = want; click_until = now + 3000; } g_clicks &= ~1; }
        } else if (hit >= 10 && (g_clicks & 1)) {                      /* the main menu's sign: arrows browse, the sign selects */
            if (hit == 10) l_pulse = 6; else if (hit == 12) r_pulse = 6; else a_pulse = 6;
            g_clicks &= ~1;
        }
        if (want_click >= 0) {                                         /* a click on an item that wasn't selected: pick it once it is */
            if ((int)(now - click_until) > 0) want_click = -1;
            else if (!busy && (int)(now - nav_at) >= 0 && host_menu_sel() == want_click) { a_pulse = 6; want_click = -1; }
        }
        last_hit = hit;
        if (a_after && !--a_after) a_pulse = 6;
        if (g_clicks & 1) a_pulse = 6; if (g_clicks & 2) b_pulse = 6;
        if (l_pulse) { l_pulse--; bits |= gc_bit[ACT_DLEFT]; } if (r_pulse) { r_pulse--; bits |= gc_bit[ACT_DRIGHT]; }
        if (!menu_active()) {                                          /* the wheel browses the way the screen does (its D-pad prompt's lit arrows) */
            g_clicks = 0;
            if (g_wheel_acc) { int h = !host_menu_axis(); if (g_wheel_acc > 0) { if (h) l_pulse = 6; else up_pulse = 6; } else { if (h) r_pulse = 6; else dn_pulse = 6; } }
            g_wheel_acc = 0;
        }
        if (a_pulse) { a_pulse--; bits |= gc_bit[ACT_A]; } if (b_pulse) { b_pulse--; bits |= gc_bit[ACT_B]; }
        if (x_pulse) { x_pulse--; bits |= gc_bit[ACT_X]; } if (y_pulse) { y_pulse--; bits |= gc_bit[ACT_Y]; }
        if (up_pulse) { up_pulse--; bits |= gc_bit[ACT_DUP]; } if (dn_pulse) { dn_pulse--; bits |= gc_bit[ACT_DDOWN]; }
    } else if (!menu_active()) { g_clicks = 0; g_wheel_acc = 0; }

    /* controllers */
    if (p.ok) {
        int f = fam_for_binding();
        for (int a = 0; a < ACT_PAD_N; a++) {
            int ph = g_pad[f][a]; if (!ph || !((p.ph >> ph) & 1)) continue;
            bits |= gc_bit[a];
        }
        /* the analog triggers stay analog when L / R are on them */
        if (g_pad[f][ACT_L] == PH_L2 && p.lt > 0.12f) { la = (int)(p.lt * 255); if (p.lt < 0.8f) bits &= ~gc_bit[ACT_L]; }
        if (g_pad[f][ACT_L] == PH_R2 && p.rt > 0.12f) { la = (int)(p.rt * 255); if (p.rt < 0.8f) bits &= ~gc_bit[ACT_L]; }
        if (g_pad[f][ACT_R] == PH_R2 && p.rt > 0.12f) { ra = (int)(p.rt * 255); if (p.rt < 0.8f) bits &= ~gc_bit[ACT_R]; }
        if (g_pad[f][ACT_R] == PH_L2 && p.lt > 0.12f) { ra = (int)(p.lt * 255); if (p.lt < 0.8f) bits &= ~gc_bit[ACT_R]; }
        if (bits & gc_bit[ACT_L]) la = 255; if (bits & gc_bit[ACT_R]) ra = 255;
        const float dz = 0.24f;
        if (fabsf(p.lx) > dz || fabsf(p.ly) > dz) { sx = 128 + (int)(p.lx * 105); sy = 128 + (int)(p.ly * 105); }
        if (fabsf(p.rx) > dz || fabsf(p.ry) > dz) { cx = 128 + (int)(p.rx * 105); cy = 128 + (int)(p.ry * 105); }
    }
    *hi = bits | (uint32_t)clampi(sx) << 8 | (uint32_t)clampi(sy);
    *lo = (uint32_t)clampi(cx) << 24 | (uint32_t)clampi(cy) << 16 | (uint32_t)la << 8 | (uint32_t)ra;
}
#endif
