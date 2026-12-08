/* MOHFrontline.exe -- launcher for the Medal of Honor: Frontline (Recompiled) kit.
 *
 * Player data (the game files, the built module, settings and saves) lives outside the app folder,
 * so a launcher update that replaces the app folder cannot wipe it. The first run asks where to put
 * it (default %LOCALAPPDATA%\MOHFrontline-Recomp); the choice is remembered in
 * %LOCALAPPDATA%\MOHFrontline-Recomp\location.txt. A file named portable.txt beside
 * MOHFrontline.exe keeps everything in the app folder instead.
 *
 * 1. Runs kit\setup.ps1 when the game has not been built for this kit's build inputs yet (it asks
 *    for the disc the first time).
 * 2. Shows a settings window (resolution, graphics, fullscreen, widescreen, controls), unless the
 *    player turned it off; holding Shift while starting shows it again.
 * 3. Starts runtime\moderngekko-run.exe with the built module, maximized and focused, at raised
 *    priority. Other arguments are passed to the runtime unchanged.
 *
 * Usage: MOHFrontline.exe            play (sets up first if needed)
 *        MOHFrontline.exe --setup    choose another disc
 *        MOHFrontline.exe --rebuild  rebuild the game from the disc
 * GPL-3.0, see LICENSE. */
#define _WIN32_WINNT 0x0A00
#define COBJMACROS
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define KIT_STR_(x) #x
#define KIT_STR(x) KIT_STR_(x)
#define KIT_WIDE_(s) L##s
#define KIT_WIDE(s) KIT_WIDE_(s)
#ifdef KIT_VER
#define KIT_VERSION KIT_WIDE(KIT_STR(KIT_VER))
#else
#define KIT_VERSION L"dev"
#endif
#define PATHMAX 32768
#define TITLE L"Medal of Honor: Frontline"

static wchar_t root[PATHMAX];   /* app folder: MOHFrontline.exe, kit\, runtime\ */
static wchar_t data[PATHMAX];   /* data folder: game\, module\, user\, tools\, build\ */

static void path(wchar_t *out, const wchar_t *rel) { swprintf(out, PATHMAX, L"%ls\\%ls", data, rel); }
static int exists(const wchar_t *rel) { wchar_t p[PATHMAX]; path(p, rel); return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES; }
static int is_dir(const wchar_t *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }

static void note(const wchar_t *msg) {   /* appends to launcher.log in the data folder */
    wchar_t p[PATHMAX]; path(p, L"launcher.log");
    FILE *f = _wfopen(p, L"a, ccs=UTF-8"); if (!f) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fwprintf(f, L"%04u-%02u-%02u %02u:%02u:%02u %ls\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, msg);
    fclose(f);
}
static void fail(const wchar_t *msg) { note(msg); MessageBoxW(NULL, msg, TITLE, MB_ICONERROR); }

/* Reads the first line of a small text file into out (trimmed); returns 0 if missing. */
static int read_line(const wchar_t *file, wchar_t *out, size_t cap) {
    FILE *f = _wfopen(file, L"r, ccs=UTF-8");
    if (!f) return 0;
    out[0] = 0;
    if (!fgetws(out, (int)cap, f)) out[0] = 0;
    fclose(f);
    size_t n = wcslen(out);
    while (n && (out[n - 1] == L'\n' || out[n - 1] == L'\r' || out[n - 1] == L' ')) out[--n] = 0;
    return 1;
}
static void write_line(const wchar_t *file, const wchar_t *text) {
    FILE *f = _wfopen(file, L"w, ccs=UTF-8"); if (!f) return;
    fwprintf(f, L"%ls\n", text); fclose(f);
}

/* ------------------------------------------------------------------ install folder */

static int pick_folder(wchar_t *out) {
    IFileOpenDialog *dlg = NULL; int ok = 0;
    if (FAILED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&dlg)))
        return 0;
    DWORD opts = 0;
    IFileOpenDialog_GetOptions(dlg, &opts);
    IFileOpenDialog_SetOptions(dlg, opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    IFileOpenDialog_SetTitle(dlg, L"Choose where to install Medal of Honor: Frontline (about 3 GB)");
    if (SUCCEEDED(IFileOpenDialog_Show(dlg, NULL))) {
        IShellItem *item = NULL;
        if (SUCCEEDED(IFileOpenDialog_GetResult(dlg, &item))) {
            PWSTR p = NULL;
            if (SUCCEEDED(IShellItem_GetDisplayName(item, SIGDN_FILESYSPATH, &p))) {
                wcsncpy(out, p, PATHMAX - 1); out[PATHMAX - 1] = 0; ok = 1; CoTaskMemFree(p);
            }
            IShellItem_Release(item);
        }
    }
    IFileOpenDialog_Release(dlg);
    return ok;
}

/* Returns 0 if the player cancelled the first-run choice. */
static int find_data(void) {
    wchar_t p[PATHMAX], local[PATHMAX], home[PATHMAX], pointer[PATHMAX], saved[PATHMAX];
    swprintf(p, PATHMAX, L"%ls\\portable.txt", root);
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, PATHMAX);
    if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES || !n || n >= PATHMAX) { wcscpy(data, root); return 1; }
    swprintf(home, PATHMAX, L"%ls\\MOHFrontline-Recomp", local);
    swprintf(pointer, PATHMAX, L"%ls\\location.txt", home);
    if (read_line(pointer, saved, PATHMAX) && saved[0] && (is_dir(saved) || CreateDirectoryW(saved, NULL))) {
        wcscpy(data, saved); return 1;
    }
    /* An install from before the folder choice existed keeps its place. */
    wchar_t probe[PATHMAX];
    swprintf(probe, PATHMAX, L"%ls\\module", home);
    if (is_dir(probe)) { wcscpy(data, home); return 1; }

    swprintf(p, PATHMAX,
        L"Medal of Honor: Frontline needs about 3 GB for the game files and its build.\n\n"
        L"Install it here?\n%ls\n\nYes: install here\nNo: choose another folder", home);
    int answer = MessageBoxW(NULL, p, TITLE, MB_YESNOCANCEL | MB_ICONQUESTION);
    if (answer == IDCANCEL) return 0;
    CreateDirectoryW(home, NULL);
    if (answer == IDNO) {
        wchar_t chosen[PATHMAX];
        if (!pick_folder(chosen)) return 0;
        size_t len = wcslen(chosen);
        if (len && chosen[len - 1] == L'\\') chosen[len - 1] = 0;
        swprintf(data, PATHMAX, L"%ls\\MOHFrontline-Recomp", chosen);
        if (!is_dir(data) && !CreateDirectoryW(data, NULL)) {
            swprintf(p, PATHMAX, L"Could not create\n%ls", data); fail(p); return 0;
        }
        write_line(pointer, data);
        return 1;
    }
    wcscpy(data, home);
    write_line(pointer, data);
    return 1;
}

/* module\.kit-build holds the build version setup built for (kit\build-version.txt). Kit updates
 * that do not change the build keep it, so they do not cost a rebuild. */
static int built_for_this_kit(void) {
    wchar_t p[PATHMAX], want[64] = L"", have[64] = L"";
    swprintf(p, PATHMAX, L"%ls\\kit\\build-version.txt", root);
    if (!read_line(p, want, 64) || !want[0]) wcscpy(want, KIT_VERSION);
    path(p, L"module\\.kit-build");
    if (!read_line(p, have, 64) || wcscmp(have, want)) return 0;
    return exists(L"module\\gGMFE69_recomp.dll") && exists(L"game\\sys\\main.dol") &&
           exists(L"game\\files\\Moh2RelGC.elf");
}

static int run_setup(const wchar_t *extra) {
    static wchar_t cmd[3 * PATHMAX];
    STARTUPINFOW si = {0}; PROCESS_INFORMATION pi = {0}; si.cb = sizeof si;
    swprintf(cmd, sizeof cmd / sizeof *cmd,
        L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"%ls\\kit\\setup.ps1\" -Root \"%ls\" -Data \"%ls\" %ls",
        root, root, data, extra);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, root, &si, &pi)) {
        fail(L"Could not start the setup (PowerShell is required)."); return 0;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess);
    if (code) {
        swprintf(cmd, PATHMAX, L"Setup did not finish. The details are in\n%ls\\setup.log\n\nRun Medal of Honor: Frontline again to retry.", data);
        fail(cmd);
    }
    return code == 0;
}

/* Copies kit\user files that are missing from the data folder's user\ (never overwrites), so
 * defaults added by a kit update -- like a new per-game INI -- reach installs that do not rebuild. */
static void add_missing_defaults(const wchar_t *src, const wchar_t *dst) {
    wchar_t pattern[PATHMAX], s[PATHMAX], d[PATHMAX];
    swprintf(pattern, PATHMAX, L"%ls\\*", src);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    CreateDirectoryW(dst, NULL);
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        swprintf(s, PATHMAX, L"%ls\\%ls", src, fd.cFileName);
        swprintf(d, PATHMAX, L"%ls\\%ls", dst, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) add_missing_defaults(s, d);
        else CopyFileW(s, d, TRUE);   /* TRUE: keep the player's file if it exists */
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

/* ------------------------------------------------------------------ settings window */

enum { ID_RES = 100, ID_BACKEND, ID_FULLSCREEN, ID_WIDE, ID_FPS, ID_SKIP, ID_PLAY, ID_QUIT, ID_DISC,
       ID_REBUILD, ID_OPEN, ID_RESETPAD, ID_AUDIO, ID_MOUSE,
       ID_DIRECT, ID_MSENS, ID_MSENSVAL, ID_ZSENS, ID_ZSENSVAL, ID_INVX, ID_INVY, ID_SKIPINTRO, ID_FOV, ID_FOVVAL, ID_CROSSHAIR, ID_WHEELZOOM, ID_PROFILE, ID_FRAMEPACE, ID_UNCAP, ID_VSYNC };
enum { CHOICE_QUIT, CHOICE_PLAY, CHOICE_DISC, CHOICE_REBUILD };

static const wchar_t *res_values[] = { L"640x528", L"1280x1056", L"1920x1584", L"2560x2112" };
static const wchar_t *res_names[] = { L"Native (640 x 528), fastest", L"2x: sharp on a 1080p screen", L"3x: sharp on 1440p", L"4x: sharp on 4K (needs a strong GPU)" };
static const wchar_t *backend_values[] = { L"D3D11", L"Vulkan", L"OpenGL" };
static const wchar_t *backend_names[] = { L"Direct3D 11 (recommended)", L"Vulkan", L"OpenGL" };

static wchar_t cfg_ini[PATHMAX], gfx_ini[PATHMAX], dolphin_ini[PATHMAX], launcher_ini[PATHMAX], game_ini[PATHMAX];
static int g_choice = CHOICE_QUIT;
static HFONT g_font;
static int g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }

static void ini_get(const wchar_t *file, const wchar_t *sec, const wchar_t *key, const wchar_t *def, wchar_t *out, DWORD cap) {
    GetPrivateProfileStringW(sec, key, def, out, cap, file);
}
static int ini_bool(const wchar_t *file, const wchar_t *sec, const wchar_t *key, int def) {
    wchar_t v[16]; ini_get(file, sec, key, def ? L"true" : L"false", v, 16);
    return !_wcsicmp(v, L"true") || !wcscmp(v, L"1");
}

static HWND add(HWND parent, const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), parent,
                             (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    return c;
}
static void check(HWND w, int id, int on) { SendDlgItemMessageW(w, id, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }
static int checked(HWND w, int id) { return SendDlgItemMessageW(w, id, BM_GETCHECK, 0, 0) == BST_CHECKED; }
static int mouse_sensitivity(void);

static int slider(HWND w, int id) { return (int)SendDlgItemMessageW(w, id, TBM_GETPOS, 0, 0); }
/* Shows the current value next to each slider. */
static void update_labels(HWND w) {
    wchar_t t[64];
    swprintf(t, 64, L"%.2f deg per count", slider(w, ID_MSENS) * 0.05);
    SetDlgItemTextW(w, ID_MSENSVAL, t);
    swprintf(t, 64, L"%d%% of normal", slider(w, ID_ZSENS));
    SetDlgItemTextW(w, ID_ZSENSVAL, t);
    int fov = slider(w, ID_FOV);
    swprintf(t, 64, fov == 100 ? L"100%% (original)" : L"%d%% of original", fov);
    SetDlgItemTextW(w, ID_FOVVAL, t);
}

static void load_settings(HWND w) {
    wchar_t v[64];
    ini_get(cfg_ini, L"Video", L"resolution", L"640x528", v, 64);
    int r = 0; for (int i = 0; i < 4; i++) if (!_wcsicmp(v, res_values[i])) r = i;
    SendDlgItemMessageW(w, ID_RES, CB_SETCURSEL, r, 0);
    ini_get(cfg_ini, L"Video", L"backend", L"D3D11", v, 64);
    int b = 0; for (int i = 0; i < 3; i++) if (!_wcsicmp(v, backend_values[i])) b = i;
    SendDlgItemMessageW(w, ID_BACKEND, CB_SETCURSEL, b, 0);
    check(w, ID_FULLSCREEN, ini_bool(cfg_ini, L"Video", L"fullscreen", 0));
    check(w, ID_FPS, ini_bool(cfg_ini, L"Video", L"show_fps_in_title", 1));
    ini_get(gfx_ini, L"Settings", L"AspectRatio", L"1", v, 64);
    check(w, ID_WIDE, wcscmp(v, L"0") != 0);   /* v0.2.5: widescreen is the game's own (Hor+), see play() */
    check(w, ID_SKIP, ini_bool(launcher_ini, L"Launcher", L"SkipSettings", 0));
    /* Accurate audio = Dolphin's DSP LLE; HLE drops sound effects in this game. */
    check(w, ID_AUDIO, !ini_bool(game_ini, L"Core", L"DSPHLE", 0));
    SendDlgItemMessageW(w, ID_MOUSE, TBM_SETRANGE, TRUE, MAKELPARAM(1, 10));
    SendDlgItemMessageW(w, ID_MOUSE, TBM_SETPOS, TRUE, mouse_sensitivity());
    check(w, ID_DIRECT, ini_bool(launcher_ini, L"Launcher", L"DirectMouse", 1));
    SendDlgItemMessageW(w, ID_MSENS, TBM_SETRANGE, TRUE, MAKELPARAM(1, 40));
    SendDlgItemMessageW(w, ID_MSENS, TBM_SETPOS, TRUE, GetPrivateProfileIntW(L"Launcher", L"DirectSens", 4, launcher_ini));
    SendDlgItemMessageW(w, ID_ZSENS, TBM_SETRANGE, TRUE, MAKELPARAM(10, 100));
    SendDlgItemMessageW(w, ID_ZSENS, TBM_SETPOS, TRUE, GetPrivateProfileIntW(L"Launcher", L"ZoomSens", 50, launcher_ini));
    check(w, ID_INVX, ini_bool(launcher_ini, L"Launcher", L"InvertX", 0));
    check(w, ID_INVY, ini_bool(launcher_ini, L"Launcher", L"InvertY", 0));
    check(w, ID_SKIPINTRO, ini_bool(launcher_ini, L"Launcher", L"SkipIntro", 1));
    check(w, ID_CROSSHAIR, ini_bool(launcher_ini, L"Launcher", L"Crosshair", 0));
    check(w, ID_WHEELZOOM, ini_bool(launcher_ini, L"Launcher", L"WheelZoom", 1));
    check(w, ID_PROFILE, ini_bool(launcher_ini, L"Launcher", L"Profile", 0));
    check(w, ID_FRAMEPACE, ini_bool(launcher_ini, L"Launcher", L"FramePace", 1));
    check(w, ID_UNCAP, ini_bool(launcher_ini, L"Launcher", L"Uncapped", 0));
    check(w, ID_VSYNC, ini_bool(launcher_ini, L"Launcher", L"VSync", 1));
    SendDlgItemMessageW(w, ID_FOV, TBM_SETRANGE, TRUE, MAKELPARAM(100, 150));
    SendDlgItemMessageW(w, ID_FOV, TBM_SETPOS, TRUE, GetPrivateProfileIntW(L"Launcher", L"Fov", 100, launcher_ini));
    update_labels(w);
}

static void save_settings(HWND w) {
    int r = (int)SendDlgItemMessageW(w, ID_RES, CB_GETCURSEL, 0, 0);
    int b = (int)SendDlgItemMessageW(w, ID_BACKEND, CB_GETCURSEL, 0, 0);
    WritePrivateProfileStringW(L"Video", L"resolution", res_values[r < 0 ? 0 : r], cfg_ini);
    WritePrivateProfileStringW(L"Video", L"backend", backend_values[b < 0 ? 0 : b], cfg_ini);
    WritePrivateProfileStringW(L"Video", L"fullscreen", checked(w, ID_FULLSCREEN) ? L"true" : L"false", cfg_ini);
    WritePrivateProfileStringW(L"Video", L"show_fps_in_title", checked(w, ID_FPS) ? L"true" : L"false", cfg_ini);
    int wide = checked(w, ID_WIDE);
    WritePrivateProfileStringW(L"Settings", L"AspectRatio", wide ? L"1" : L"0", gfx_ini);
    WritePrivateProfileStringW(L"Settings", L"wideScreenHack", L"False", gfx_ini);
    WritePrivateProfileStringW(L"Launcher", L"SkipSettings", checked(w, ID_SKIP) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Core", L"DSPHLE", checked(w, ID_AUDIO) ? L"False" : L"True", game_ini);
    wchar_t sens[8]; swprintf(sens, 8, L"%d", (int)SendDlgItemMessageW(w, ID_MOUSE, TBM_GETPOS, 0, 0));
    WritePrivateProfileStringW(L"Launcher", L"MouseSensitivity", sens, launcher_ini);
    wchar_t num[16];
    WritePrivateProfileStringW(L"Launcher", L"DirectMouse", checked(w, ID_DIRECT) ? L"1" : L"0", launcher_ini);
    swprintf(num, 16, L"%d", slider(w, ID_MSENS));
    WritePrivateProfileStringW(L"Launcher", L"DirectSens", num, launcher_ini);
    swprintf(num, 16, L"%d", slider(w, ID_ZSENS));
    WritePrivateProfileStringW(L"Launcher", L"ZoomSens", num, launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"InvertX", checked(w, ID_INVX) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"InvertY", checked(w, ID_INVY) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"SkipIntro", checked(w, ID_SKIPINTRO) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"Crosshair", checked(w, ID_CROSSHAIR) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"WheelZoom", checked(w, ID_WHEELZOOM) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"Profile", checked(w, ID_PROFILE) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"FramePace", checked(w, ID_FRAMEPACE) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"Uncapped", checked(w, ID_UNCAP) ? L"1" : L"0", launcher_ini);
    WritePrivateProfileStringW(L"Launcher", L"VSync", checked(w, ID_VSYNC) ? L"1" : L"0", launcher_ini);
    swprintf(num, 16, L"%d", slider(w, ID_FOV));
    WritePrivateProfileStringW(L"Launcher", L"Fov", num, launcher_ini);
}

/* Mouse look. Dolphin's `RelativeMouse` input is the mouse movement since the previous controller
 * poll. The game polls far more often than a mouse moves between polls, so mapped straight onto the
 * C-stick the game saw mostly 0 with short bursts of full tilt (measured: 0 in ~90% of reads, 121
 * in the rest): a stop-start, "robotic" turn. The curve written here instead
 *   s = smooth(min(1, delta * gain), 0, 0.15)   holds the latest movement for up to 150 ms,
 *   tilt = min(1, (s > 0.02) * 0.55 + s * 0.6)  starts at 0.55 because the game ignores smaller
 *                                                 tilts (0.6 reached it as 23 of 121),
 * which reads as a steady tilt while the mouse moves (slow: ~42, medium and fast: 121) and 0 when it
 * stops. The sensitivity slider sets the gain. Dolphin functions are bare names; "$name" is a
 * variable, which silently reads 0. Only lines that still use the mouse (the kit's old or new
 * default) are rewritten, so a player's own mapping is left alone. */
static int mouse_sensitivity(void) {
    wchar_t v[16]; ini_get(launcher_ini, L"Launcher", L"MouseSensitivity", L"5", v, 16);
    int n = _wtoi(v); return n < 1 ? 1 : n > 10 ? 10 : n;
}
static void apply_mouse_look(int sens) {
    static const wchar_t *keys[4] = { L"C-Stick/Up", L"C-Stick/Down", L"C-Stick/Left", L"C-Stick/Right" };
    static const wchar_t *axes[4] = { L"RelativeMouse Y-", L"RelativeMouse Y+", L"RelativeMouse X-", L"RelativeMouse X+" };
    static const wchar_t generated[] = L"min(1, (smooth(min(1, `RelativeMouse";
    static const wchar_t generated_end[] = L", 0, 0.15) * 0.6)";
    wchar_t pad[PATHMAX], v[1024], mine[512], out[1024];
    path(pad, L"user\\Config\\GCPadNew.ini");
    double gain = 0.02 * sens;
    for (int i = 0; i < 4; i++) {
        GetPrivateProfileStringW(L"GCPad1", keys[i], L"", v, 1024, pad);
        wchar_t old_plain[64]; swprintf(old_plain, 64, L"`%ls`", axes[i]);
        const wchar_t *rest;
        if (!wcsncmp(v, old_plain, wcslen(old_plain))) rest = v + wcslen(old_plain);
        else if (!wcsncmp(v, generated, wcslen(generated))) {
            rest = wcsstr(v, generated_end);                   /* end of the generated expression */
            if (!rest) continue;
            rest += wcslen(generated_end);
        } else continue;                                       /* remapped by the player: keep it */
        swprintf(mine, 512, L"min(1, (smooth(min(1, `%ls` * %.3f), 0, 0.15) > 0.02) * 0.55 + "
                            L"smooth(min(1, `%ls` * %.3f), 0, 0.15) * 0.6)", axes[i], gain, axes[i], gain);
        swprintf(out, 1024, L"%ls%ls", mine, rest);
        WritePrivateProfileStringW(L"GCPad1", keys[i], out, pad);
    }
    /* Mouse look needs the cursor kept in the window; older installs never got this key. */
    wchar_t lock[16]; ini_get(dolphin_ini, L"Interface", L"LockCursor", L"", lock, 16);
    if (!lock[0]) WritePrivateProfileStringW(L"Interface", L"LockCursor", L"True", dolphin_ini);
}

/* Puts the kit's default controls back (controller + keyboard and mouse) and locks the mouse
 * cursor to the game window, which mouse look needs. */
static void reset_controls(HWND w) {
    wchar_t src[PATHMAX], dst[PATHMAX];
    swprintf(src, PATHMAX, L"%ls\\kit\\user\\Config\\GCPadNew.ini", root);
    path(dst, L"user\\Config\\GCPadNew.ini");
    if (CopyFileW(src, dst, FALSE)) {
        WritePrivateProfileStringW(L"Interface", L"LockCursor", L"True", dolphin_ini);
        MessageBoxW(w, L"The controls are back to the kit's defaults (see the README for the layout).", TITLE, MB_ICONINFORMATION);
    } else {
        MessageBoxW(w, L"Could not reset the controls.", TITLE, MB_ICONERROR);
    }
}

static LRESULT CALLBACK settings_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_PLAY: save_settings(w); g_choice = CHOICE_PLAY; DestroyWindow(w); return 0;
        case ID_QUIT: case IDCANCEL: g_choice = CHOICE_QUIT; DestroyWindow(w); return 0;
        case ID_DISC: save_settings(w); g_choice = CHOICE_DISC; DestroyWindow(w); return 0;
        case ID_REBUILD:
            if (MessageBoxW(w, L"Rebuild the game from your disc? This takes as long as the first setup.", TITLE,
                            MB_YESNO | MB_ICONQUESTION) == IDYES) { save_settings(w); g_choice = CHOICE_REBUILD; DestroyWindow(w); }
            return 0;
        case ID_OPEN: ShellExecuteW(w, L"open", data, NULL, NULL, SW_SHOWNORMAL); return 0;
        case ID_RESETPAD: reset_controls(w); return 0;
        }
        break;
    case WM_HSCROLL: update_labels(w); return 0;
    case WM_CLOSE: g_choice = CHOICE_QUIT; DestroyWindow(w); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static int settings_window(void) {
    NONCLIENTMETRICSW ncm; memset(&ncm, 0, sizeof ncm); ncm.cbSize = sizeof ncm;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    g_dpi = (int)GetDpiForSystem();
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_BAR_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = settings_proc; wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"MOHFrontlineSettings";
    wc.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassW(&wc);

    RECT r = { 0, 0, S(460), S(790) };
    AdjustWindowRect(&r, WS_CAPTION | WS_SYSMENU, FALSE);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    HWND w = CreateWindowExW(0, wc.lpszClassName, TITLE, WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        (GetSystemMetrics(SM_CXSCREEN) - ww) / 2, (GetSystemMetrics(SM_CYSCREEN) - wh) / 2, ww, wh,
        NULL, NULL, wc.hInstance, NULL);

    wchar_t where[PATHMAX + 32];
    swprintf(where, sizeof where / sizeof *where, L"Game files: %ls", data);
    add(w, L"STATIC", where, SS_PATHELLIPSIS | SS_NOPREFIX, 16, 14, 340, 20, -1);
    add(w, L"BUTTON", L"Open folder", BS_PUSHBUTTON | WS_TABSTOP, 364, 10, 80, 26, ID_OPEN);

    add(w, L"BUTTON", L"Video and sound", BS_GROUPBOX, 12, 44, 436, 196, -1);
    add(w, L"STATIC", L"Resolution:", 0, 28, 72, 110, 20, -1);
    HWND res = add(w, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 140, 68, 292, 200, ID_RES);
    for (int i = 0; i < 4; i++) SendMessageW(res, CB_ADDSTRING, 0, (LPARAM)res_names[i]);
    add(w, L"STATIC", L"Graphics:", 0, 28, 106, 110, 20, -1);
    HWND be = add(w, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 140, 102, 292, 200, ID_BACKEND);
    for (int i = 0; i < 3; i++) SendMessageW(be, CB_ADDSTRING, 0, (LPARAM)backend_names[i]);
    add(w, L"BUTTON", L"Fullscreen", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 138, 200, 22, ID_FULLSCREEN);
    add(w, L"BUTTON", L"Widescreen 16:9 (menus are stretched)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 162, 400, 22, ID_WIDE);
    add(w, L"BUTTON", L"Show speed in the title bar", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 186, 400, 22, ID_FPS);
    add(w, L"BUTTON", L"Accurate audio (all sound effects; slightly slower)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 210, 400, 22, ID_AUDIO);

    add(w, L"BUTTON", L"Controls", BS_GROUPBOX, 12, 248, 436, 218, -1);
    add(w, L"STATIC", L"Controller, or keyboard and mouse (WASD, mouse look, click to fire). See the README.",
        0, 28, 268, 300, 36, -1);
    add(w, L"BUTTON", L"Reset controls", BS_PUSHBUTTON | WS_TABSTOP, 336, 272, 100, 26, ID_RESETPAD);
    add(w, L"BUTTON", L"Direct mouse look (no turn-speed limit; a controller stick does nothing while aiming freely)",
        BS_AUTOCHECKBOX | WS_TABSTOP | BS_MULTILINE, 28, 308, 410, 34, ID_DIRECT);
    add(w, L"STATIC", L"Look sensitivity:", 0, 28, 350, 110, 20, -1);
    add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 140, 344, 190, 30, ID_MSENS);
    add(w, L"STATIC", L"", 0, 336, 350, 106, 20, ID_MSENSVAL);
    add(w, L"STATIC", L"Zoom aim:", 0, 28, 382, 110, 20, -1);
    add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 140, 376, 190, 30, ID_ZSENS);
    add(w, L"STATIC", L"", 0, 336, 382, 106, 20, ID_ZSENSVAL);
    add(w, L"BUTTON", L"Invert left/right", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 410, 160, 22, ID_INVX);
    add(w, L"BUTTON", L"Invert up/down", BS_AUTOCHECKBOX | WS_TABSTOP, 200, 410, 160, 22, ID_INVY);
    add(w, L"STATIC", L"Stick-style mouse:", 0, 28, 440, 110, 20, -1);
    add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 140, 434, 292, 30, ID_MOUSE);

    add(w, L"BUTTON", L"View and gameplay", BS_GROUPBOX, 12, 474, 436, 230, -1);
    add(w, L"BUTTON", L"Skip the intro movies", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 494, 300, 22, ID_SKIPINTRO);
    add(w, L"STATIC", L"Field of view:", 0, 28, 528, 110, 20, -1);
    add(w, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 140, 522, 190, 30, ID_FOV);
    add(w, L"STATIC", L"", 0, 336, 528, 106, 20, ID_FOVVAL);
    add(w, L"BUTTON", L"Crosshair always visible (not only when zoom aiming)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 556, 410, 22, ID_CROSSHAIR);
    add(w, L"BUTTON", L"Mouse wheel zooms the scope (Springfield, Gewehr)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 580, 410, 22, ID_WHEELZOOM);
    add(w, L"BUTTON", L"Record a performance profile (mohf_prof.txt; slows the game a little)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 604, 410, 22, ID_PROFILE);
    add(w, L"BUTTON", L"Smoother frame rate in heavy scenes (no drop to 30 fps)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 628, 410, 22, ID_FRAMEPACE);
    add(w, L"BUTTON", L"Uncapped frame rate, up to your monitor's refresh rate (experimental)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 652, 410, 22, ID_UNCAP);
    add(w, L"BUTTON", L"VSync (no screen tearing)", BS_AUTOCHECKBOX | WS_TABSTOP, 28, 676, 410, 22, ID_VSYNC);

    add(w, L"BUTTON", L"Don't show this window (hold Shift when starting to see it again)", BS_AUTOCHECKBOX | WS_TABSTOP,
        16, 712, 430, 22, ID_SKIP);
    add(w, L"BUTTON", L"Change disc...", BS_PUSHBUTTON | WS_TABSTOP, 12, 748, 100, 30, ID_DISC);
    add(w, L"BUTTON", L"Rebuild...", BS_PUSHBUTTON | WS_TABSTOP, 118, 748, 84, 30, ID_REBUILD);
    add(w, L"BUTTON", L"Quit", BS_PUSHBUTTON | WS_TABSTOP, 268, 748, 84, 30, ID_QUIT);
    HWND play = add(w, L"BUTTON", L"Play", BS_DEFPUSHBUTTON | WS_TABSTOP, 358, 748, 90, 30, ID_PLAY);

    load_settings(w);
    ShowWindow(w, SW_SHOWNORMAL);
    SetForegroundWindow(w);
    SetFocus(play);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_RETURN && IsWindow(w) && GetFocus() &&
            GetParent(GetFocus()) == w && GetDlgCtrlID(GetFocus()) != ID_RES && GetDlgCtrlID(GetFocus()) != ID_BACKEND) {
            int id = GetDlgCtrlID(GetFocus());
            SendMessageW(w, WM_COMMAND, (id == ID_QUIT || id == ID_DISC || id == ID_REBUILD || id == ID_OPEN || id == ID_RESETPAD) ? id : ID_PLAY, 0);
            continue;
        }
        if (IsWindow(w) && IsDialogMessageW(w, &m)) continue;
        TranslateMessage(&m); DispatchMessageW(&m);
    }
    DeleteObject(g_font);
    return g_choice;
}

/* ------------------------------------------------------------------ game */

/* Raises the game's priority and opts it out of Windows' power throttling. It is deliberately NOT
 * pinned to the "fast" cores the Baroque/deSPIRIA launchers use: the runtime runs the guest CPU,
 * the GPU and the DSP on separate threads, and on a 2 P-core laptop (i7-1355U) pinning them to the
 * P-cores' four hyperthreads measured 12-14 points slower in Mission 1 than leaving placement to
 * Windows. */
static void tune_process(HANDLE process) {
    SetPriorityClass(process, ABOVE_NORMAL_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE t = { PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                          PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0 };
    SetProcessInformation(process, ProcessPowerThrottling, &t, sizeof t);
}

/* The runtime always faults in a window-teardown callback after it has shut down cleanly
 * (0xC000041D, STATUS_FATAL_USER_CALLBACK_EXCEPTION). Its log then ends with the static
 * recompiler's "shutdown:" line; only a fault without that line is a real crash. */
static int clean_shutdown(const wchar_t *log) {
    FILE *f = _wfopen(log, L"rb");
    if (!f) return 0;
    static char buf[1 << 16];
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, size > (long)sizeof buf - 1 ? size - (long)(sizeof buf - 1) : 0, SEEK_SET);
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return strstr(buf, "[staticrecomp] shutdown:") != NULL;
}

static DWORD g_pid;
static HWND g_window;
static BOOL CALLBACK find_window(HWND w, LPARAM lp) {
    (void)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid == g_pid && IsWindowVisible(w) && GetWindow(w, GW_OWNER) == NULL) { g_window = w; return FALSE; }
    return TRUE;
}

/* Drops this launcher's own switches; everything else goes to the runtime. */
static void runtime_args(const wchar_t *args, wchar_t *out, size_t cap) {
    out[0] = 0;
    wchar_t buf[PATHMAX]; wcsncpy(buf, args ? args : L"", PATHMAX - 1); buf[PATHMAX - 1] = 0;
    wchar_t *ctx = NULL;
    for (wchar_t *t = wcstok(buf, L" ", &ctx); t; t = wcstok(NULL, L" ", &ctx)) {
        if (!wcscmp(t, L"--setup") || !wcscmp(t, L"--rebuild")) continue;
        if (wcslen(out) + wcslen(t) + 2 < cap) { wcscat(out, L" "); wcscat(out, t); }
    }
}

static int play(const wchar_t *args) {
    static wchar_t exe[PATHMAX], dir[PATHMAX], game[PATHMAX], user[PATHMAX], mod[PATHMAX], log[PATHMAX],
        cmd[4 * PATHMAX], extra[PATHMAX];
    swprintf(exe, PATHMAX, L"%ls\\runtime\\moderngekko-run.exe", root);
    swprintf(dir, PATHMAX, L"%ls\\runtime", root);
    path(game, L"game"); path(user, L"user"); path(mod, L"module\\gGMFE69_recomp.dll"); path(log, L"game.log");
    runtime_args(args, extra, PATHMAX);
    swprintf(cmd, sizeof cmd / sizeof *cmd,
        L"\"%ls\" --game \"%ls\" --user-dir \"%ls\" --module \"%ls\" --title \"Medal of Honor: Frontline\"%ls",
        exe, game, user, mod, extra);

    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE out = CreateFileW(log, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si = {0}; PROCESS_INFORMATION pi = {0}; si.cb = sizeof si;
    if (out != INVALID_HANDLE_VALUE && in != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = out; si.hStdError = out; si.hStdInput = in;
    }
    /* The runtime's DLLs (MSVC runtime, the time-zone shim) sit beside it, where Windows looks first. */
    /* Widescreen (v0.2.5): the recompiled game widens its own camera, horizontally (Hor+), when
     * MOHF_WIDESCREEN=1 (kit\inject.txt), and Dolphin only shows the picture at 16:9. Dolphin's
     * widescreen hack stays off: it widened the picture without the game knowing, so the game kept
     * culling everything outside its 4:3 view and objects near the sides popped in and out. */
    {
        wchar_t ar[16]; ini_get(gfx_ini, L"Settings", L"AspectRatio", L"1", ar, 16);
        const int wide = wcscmp(ar, L"0") != 0;
        WritePrivateProfileStringW(L"Settings", L"wideScreenHack", L"False", gfx_ini);
        SetEnvironmentVariableW(L"MOHF_WIDESCREEN", wide ? L"1" : NULL);
    }
    /* Direct mouse look, field of view and intro skipping: kit\inject.txt and kit\module-src\mod\mohf_mouse.c
     * read these environment variables. The launcher's settings are the source of truth. */
    {
        wchar_t v[32];
        SetEnvironmentVariableW(L"MOHF_MOUSE_DIRECT", ini_bool(launcher_ini, L"Launcher", L"DirectMouse", 1) ? L"1" : L"0");
        swprintf(v, 32, L"%.2f", GetPrivateProfileIntW(L"Launcher", L"DirectSens", 4, launcher_ini) * 0.05);
        SetEnvironmentVariableW(L"MOHF_MOUSE_SENS", v);
        swprintf(v, 32, L"%.2f", GetPrivateProfileIntW(L"Launcher", L"ZoomSens", 50, launcher_ini) / 100.0);
        SetEnvironmentVariableW(L"MOHF_MOUSE_ZOOM", v);
        SetEnvironmentVariableW(L"MOHF_MOUSE_INVERT_X", ini_bool(launcher_ini, L"Launcher", L"InvertX", 0) ? L"1" : NULL);
        SetEnvironmentVariableW(L"MOHF_MOUSE_INVERT_Y", ini_bool(launcher_ini, L"Launcher", L"InvertY", 0) ? L"1" : NULL);
        SetEnvironmentVariableW(L"MOHF_SKIP_INTRO", ini_bool(launcher_ini, L"Launcher", L"SkipIntro", 1) ? L"1" : L"0");
        SetEnvironmentVariableW(L"MOHF_CROSSHAIR", ini_bool(launcher_ini, L"Launcher", L"Crosshair", 0) ? L"1" : L"0");
        SetEnvironmentVariableW(L"MOHF_WHEEL_ZOOM", ini_bool(launcher_ini, L"Launcher", L"WheelZoom", 1) ? L"1" : L"0");
        SetEnvironmentVariableW(L"MOHF_PROFILE", ini_bool(launcher_ini, L"Launcher", L"Profile", 0) ? L"1" : NULL);
        SetEnvironmentVariableW(L"MOHF_FRAMEPACE", ini_bool(launcher_ini, L"Launcher", L"FramePace", 1) ? L"1" : L"0");
        /* Uncapped frame rate (kit/module-src/mod/mohf_frame.c): frames are shown as they are copied out
         * (immediate XFB) and the emulated CPU runs faster so more frames fit. Kept in the game's own ini. */
        const int uncap = ini_bool(launcher_ini, L"Launcher", L"Uncapped", 0);
        SetEnvironmentVariableW(L"MOHF_UNCAP", uncap ? L"1" : L"0");
        WritePrivateProfileStringW(L"Video_Hacks", L"ImmediateXFBEnable", uncap ? L"True" : L"False", game_ini);
        WritePrivateProfileStringW(L"Core", L"OverclockEnable", uncap ? L"True" : L"False", game_ini);
        { wchar_t oc[16]; ini_get(launcher_ini, L"Launcher", L"UncapOverclock", L"1", oc, 16); WritePrivateProfileStringW(L"Core", L"Overclock", uncap ? oc : L"1", game_ini); SetEnvironmentVariableW(L"MOHF_UNCAP_OC", oc); }
        /* The audio DSP stays on the CPU thread (faster, see DspInline below). Running it on its own thread in
         * uncapped mode left the sound distorted from the second mission on, until the game was restarted.
         * UncapDSPThread=1 brings the thread back for testing. */
        WritePrivateProfileStringW(L"DSP", L"DSPThread", (uncap && ini_bool(launcher_ini, L"Launcher", L"UncapDSPThread", 0)) ? L"True" : L"False", game_ini);
        /* UncapTimeSync=0 turns off the uncapped time sync (mohf_frame.c), for testing. */
        SetEnvironmentVariableW(L"MOHF_UNCAP_TIMESYNC", ini_bool(launcher_ini, L"Launcher", L"UncapTimeSync", 1) ? L"1" : L"0");
        /* A bigger audio buffer rides out the moments the emulator dips below full speed (uncapped only). */
        WritePrivateProfileStringW(L"Core", L"AudioBufferSize", uncap ? L"120" : NULL, game_ini);
        /* The in-game settings window (F10) saves its changes here. */
        SetEnvironmentVariableW(L"MOHF_LAUNCHER_INI", launcher_ini);
        /* VSync: no tearing (the frame cap in uncapped mode is the monitor's refresh rate, so it costs little). */
        WritePrivateProfileStringW(L"Hardware", L"VSync", ini_bool(launcher_ini, L"Launcher", L"VSync", 1) ? L"True" : L"False", gfx_ini);
        wchar_t mf[16]; ini_get(launcher_ini, L"Launcher", L"MaxFps", L"", mf, 16);
        SetEnvironmentVariableW(L"MOHF_MAX_FPS", mf[0] ? mf : NULL);
        swprintf(v, 32, L"%.2f", GetPrivateProfileIntW(L"Launcher", L"Fov", 100, launcher_ini) / 100.0);
        SetEnvironmentVariableW(L"MOHF_FOV", v);
    }
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, NULL, dir, &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (in != INVALID_HANDLE_VALUE) CloseHandle(in);
    if (!ok) { fail(L"The game could not start. Run MOHFrontline.exe --rebuild to rebuild it."); return 1; }
    tune_process(pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    /* Launched from a launcher, the window can otherwise come up without keyboard focus. Shader
     * loading can take a while on the first start, so wait up to a minute for the window. */
    AllowSetForegroundWindow(pi.dwProcessId);
    g_pid = pi.dwProcessId;
    for (int i = 0; i < 600 && !g_window; i++) {
        if (WaitForSingleObject(pi.hProcess, 100) != WAIT_TIMEOUT) break;
        EnumWindows(find_window, 0);
    }
    /* A fullscreen game window is already the size of the screen; maximizing it would shrink it
     * to the work area (the taskbar showing through). */
    if (g_window) {
        if (!ini_bool(cfg_ini, L"Video", L"fullscreen", 0)) ShowWindow(g_window, SW_MAXIMIZE);
        SetForegroundWindow(g_window);
    }
    WaitForSingleObject(pi.hProcess, INFINITE);

    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code); CloseHandle(pi.hProcess);
    if (code == 0xC000041Du && clean_shutdown(log)) code = 0;
    if (code) {
        swprintf(cmd, PATHMAX, L"Medal of Honor: Frontline stopped with an error (exit code 0x%08lX). The details are in\n%ls\n\n"
                               L"If you moved your disc, choose it again with Change disc in the launcher.", code, log);
        fail(cmd);
    }
    return (int)code;
}

int WINAPI wWinMain(HINSTANCE a, HINSTANCE b, PWSTR args, int show) {
    (void)a; (void)b; (void)show;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!GetModuleFileNameW(NULL, root, PATHMAX)) return 1;
    wchar_t *slash = wcsrchr(root, L'\\'); if (!slash) return 1; *slash = 0;
    if (!find_data()) return 0;
    path(cfg_ini, L"user\\config.ini"); path(gfx_ini, L"user\\Config\\GFX.ini");
    path(dolphin_ini, L"user\\Config\\Dolphin.ini"); path(launcher_ini, L"launcher.ini");
    path(game_ini, L"user\\GameSettings\\GMFE69.ini");

    int shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (wcsstr(args, L"--rebuild")) { if (!run_setup(L"-Rebuild")) return 1; }
    else if (wcsstr(args, L"--setup")) { if (!run_setup(L"-ChooseDisc")) return 1; }
    else if (!built_for_this_kit()) { if (!run_setup(L"")) return 1; }
    {
        wchar_t src[PATHMAX], dst[PATHMAX];
        swprintf(src, PATHMAX, L"%ls\\kit\\user", root);
        path(dst, L"user");
        add_missing_defaults(src, dst);
    }

    for (;;) {
        if (!shift && ini_bool(launcher_ini, L"Launcher", L"SkipSettings", 0)) break;
        int choice = settings_window();
        if (choice == CHOICE_QUIT) return 0;
        if (choice == CHOICE_PLAY) break;
        if (choice == CHOICE_DISC) {
            run_setup(L"-ChooseDisc");   /* cancelling the picker keeps the current disc */
        } else if (choice == CHOICE_REBUILD) {
            run_setup(L"-Rebuild");
        }
        shift = 1;   /* back to the window after a disc change or rebuild */
    }
    if (!built_for_this_kit()) { fail(L"The game is not built yet. Choose your disc with Change disc."); return 1; }
    apply_mouse_look(mouse_sensitivity());
    /* v0.2.4: run the audio DSP on the CPU thread. Dolphin used to choose a separate DSP thread
     * itself on CPUs with more than 4 cores (ignoring this setting); with Accurate audio that made
     * the CPU thread wait on, and wake, the DSP thread on every slice and every mailbox read.
     * Inline measured 93% vs 73% in Mission 1 gameplay. The runtime now honours the setting.
     * Done once, so a player who turns the thread back on in Dolphin.ini keeps it. */
    if (!ini_bool(launcher_ini, L"Launcher", L"DspInline", 0)) {
        WritePrivateProfileStringW(L"DSP", L"DSPThread", L"False", dolphin_ini);
        WritePrivateProfileStringW(L"Launcher", L"DspInline", L"1", launcher_ini);
    }
    /* v0.2.4, also once: keep the sound's pitch when the game runs below full speed (it dropped
     * in pitch before, which players heard as "terrible" sound). */
    if (!ini_bool(launcher_ini, L"Launcher", L"Pitch024", 0)) {
        WritePrivateProfileStringW(L"Core", L"AudioPreservePitch", L"True", dolphin_ini);
        WritePrivateProfileStringW(L"Launcher", L"Pitch024", L"1", launcher_ini);
    }
    return play(args);
}
