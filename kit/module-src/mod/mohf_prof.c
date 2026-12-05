// Performance profiler for Medal of Honor: Frontline (opt-in).
//
// Off by default. Set MOHF_PROFILE=1 (the launcher has a checkbox) and the game writes
// mohf_prof_<date>_<time>.txt (one file per play session) in its working folder every 10 seconds. It holds:
//   * how long each game frame took (a histogram, plus the worst frame in each bucket),
//   * where the game's CPU thread was while it ran: inside the recompiled game code or inside host code
//     (Dolphin's GPU command handling, audio, ...) and which game function it was in at the time,
//   * the same, only for frames that took longer than 20 ms (the slow ones),
//   * how much CPU each thread of the process used, with its name.
// tools\prof_report.py turns the file into a readable report.
//
// How it works: a helper thread wakes about every 2 ms, briefly suspends the game's CPU thread, reads
// its instruction pointer and the game's own program counter (ctx->pc), and resumes it. The frame hook
// is injected at the start of CPlayerObject::BeginUpdate (once per frame). Sampling slows the game a
// little, so use it for finding problems, not for normal play.

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define TAB_BITS 17
#define TAB_SIZE (1u << TAB_BITS)
#define FRAME_BUF 64
#define MAX_MODS 48
#define SLOW_MS 20.0

typedef struct { uint32_t key, cnt; } Slot;

static char g_path[80] = "mohf_prof.txt";      /* one file per play session: mohf_prof_YYYYMMDD_HHMMSS.txt */
static char g_tmp[84] = "mohf_prof.txt.tmp";

static Slot g_guest[TAB_SIZE];     /* samples inside recompiled game code, by guest pc */
static Slot g_host[TAB_SIZE];      /* samples inside host code, by the guest pc that called out */
static Slot g_slow_guest[TAB_SIZE];
static Slot g_slow_host[TAB_SIZE];

static HMODULE g_mod_h[MAX_MODS];
static uint32_t g_mod_cnt[MAX_MODS];
static int g_mod_n;
static uint32_t g_mod_unknown;

static HMODULE g_self;
static volatile LONG g_started;
static HANDLE g_cpu_thread;
static const volatile uint32_t *g_pc_ptr;

static volatile LONG g_frame_count;
static volatile double g_last_dt_ms;
static LARGE_INTEGER g_freq, g_prev_frame;
static uint32_t g_hist[8];         /* <=17.5, <=20, <=25, <=34, <=50, <=100, >100 ms */
static double g_worst[8];
static uint32_t g_frames;
static double g_sum_ms;

static uint32_t g_total_samples, g_guest_samples, g_host_samples, g_slow_samples;

static void tab_add(Slot *t, uint32_t key)
{
    uint32_t h = (key * 2654435761u) >> (32 - TAB_BITS);
    for (uint32_t i = 0; i < TAB_SIZE; i++) {
        Slot *s = &t[(h + i) & (TAB_SIZE - 1)];
        if (s->key == key) { s->cnt++; return; }
        if (s->key == 0) { s->key = key; s->cnt = 1; return; }
    }
}

static void tab_dump(FILE *f, const char *name, const Slot *t)
{
    fprintf(f, "[%s]\n", name);
    for (uint32_t i = 0; i < TAB_SIZE; i++)
        if (t[i].key) fprintf(f, "%08X %u\n", t[i].key, t[i].cnt);
}

static void note_module(HMODULE m)
{
    if (!m) { g_mod_unknown++; return; }
    for (int i = 0; i < g_mod_n; i++)
        if (g_mod_h[i] == m) { g_mod_cnt[i]++; return; }
    if (g_mod_n < MAX_MODS) { g_mod_h[g_mod_n] = m; g_mod_cnt[g_mod_n] = 1; g_mod_n++; }
}

typedef HRESULT (WINAPI *GetThreadDescription_t)(HANDLE, PWSTR *);

/* CPU use per thread since the last dump. */
typedef struct { DWORD id; ULONGLONG t100ns; } ThreadPrev;
static ThreadPrev g_prev[512];
static int g_prev_n;
static ULONGLONG g_prev_wall;

static ULONGLONG ft_to_u64(FILETIME f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }

static void dump_threads(FILE *f)
{
    GetThreadDescription_t gtd = (GetThreadDescription_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription");
    FILETIME now; GetSystemTimeAsFileTime(&now);
    ULONGLONG wall = ft_to_u64(now);
    double span = g_prev_wall ? (double)(wall - g_prev_wall) : 0.0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    fprintf(f, "[threads]\n");
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te; te.dwSize = sizeof(te);
        static ThreadPrev cur[512];
        int cur_n = 0;
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != GetCurrentProcessId() || cur_n >= 512) continue;
                HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!th) continue;
                FILETIME c, e, k, u;
                if (GetThreadTimes(th, &c, &e, &k, &u)) {
                    ULONGLONG t = ft_to_u64(k) + ft_to_u64(u);
                    ULONGLONG before = 0;
                    for (int i = 0; i < g_prev_n; i++) if (g_prev[i].id == te.th32ThreadID) before = g_prev[i].t100ns;
                    char name[96] = "";
                    if (gtd) {
                        PWSTR d = NULL;
                        if (SUCCEEDED(gtd(th, &d)) && d) {
                            WideCharToMultiByte(CP_UTF8, 0, d, -1, name, (int)sizeof(name) - 1, NULL, NULL);
                            LocalFree(d);
                        }
                    }
                    double pct = (span > 0 && before) ? 100.0 * (double)(t - before) / span : -1.0;
                    fprintf(f, "%lu %.1f %.2f \"%s\"\n", (unsigned long)te.th32ThreadID, pct, (double)t / 1e7, name);
                    cur[cur_n].id = te.th32ThreadID; cur[cur_n].t100ns = t; cur_n++;
                }
                CloseHandle(th);
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
        memcpy(g_prev, cur, sizeof(ThreadPrev) * (size_t)cur_n);
        g_prev_n = cur_n;
    }
    g_prev_wall = wall;
}

static void write_report(void)
{
    FILE *f = fopen(g_tmp, "w");
    if (!f) return;
    fprintf(f, "MOHF-PROF 1\n");
    fprintf(f, "[summary]\nframes %u\nsum_ms %.1f\nsamples %u\nguest %u\nhost %u\nslow_samples %u\nunknown_module %u\n",
            g_frames, g_sum_ms, g_total_samples, g_guest_samples, g_host_samples, g_slow_samples, g_mod_unknown);
    fprintf(f, "[frame_hist]\n");
    static const char *names[7] = { "<=17.5ms", "<=20ms", "<=25ms", "<=34ms", "<=50ms", "<=100ms", ">100ms" };
    for (int i = 0; i < 7; i++) fprintf(f, "%s %u worst %.1f\n", names[i], g_hist[i], g_worst[i]);
    fprintf(f, "[host_modules]\n");
    for (int i = 0; i < g_mod_n; i++) {
        wchar_t path[MAX_PATH]; char name[MAX_PATH] = "?";
        if (GetModuleFileNameW(g_mod_h[i], path, MAX_PATH))
            WideCharToMultiByte(CP_UTF8, 0, path, -1, name, MAX_PATH - 1, NULL, NULL);
        const char *base = strrchr(name, '\\');
        fprintf(f, "%u \"%s\"\n", g_mod_cnt[i], base ? base + 1 : name);
    }
    tab_dump(f, "guest_pc", g_guest);
    tab_dump(f, "host_caller_pc", g_host);
    tab_dump(f, "slow_guest_pc", g_slow_guest);
    tab_dump(f, "slow_host_caller_pc", g_slow_host);
    dump_threads(f);
    fclose(f);
    remove(g_path);
    rename(g_tmp, g_path);
}

static DWORD WINAPI prof_thread(LPVOID unused)
{
    (void)unused;
    typedef UINT (WINAPI *tbp_t)(UINT);
    HMODULE wm = LoadLibraryW(L"winmm.dll");
    if (wm) { tbp_t tbp = (tbp_t)GetProcAddress(wm, "timeBeginPeriod"); if (tbp) tbp(1); }
    uint32_t pcs_g[FRAME_BUF], pcs_h[FRAME_BUF];
    int ng = 0, nh = 0;
    LONG seen = g_frame_count;
    ULONGLONG last_dump = GetTickCount64();
    for (;;) {
        Sleep(2);
        /* frame boundary: file the previous frame's samples as "slow" if it was */
        LONG fc = g_frame_count;
        if (fc != seen) {
            if (g_last_dt_ms > SLOW_MS) {
                for (int i = 0; i < ng; i++) tab_add(g_slow_guest, pcs_g[i]);
                for (int i = 0; i < nh; i++) tab_add(g_slow_host, pcs_h[i]);
                g_slow_samples += (uint32_t)(ng + nh);
            }
            ng = nh = 0;
            seen = fc;
        }
        if (g_cpu_thread && g_pc_ptr) {
            CONTEXT ctx;
            ZeroMemory(&ctx, sizeof(ctx));
            ctx.ContextFlags = CONTEXT_CONTROL;
            uint32_t gpc = 0;
            BOOL ok = FALSE;
            /* nothing between suspend and resume may allocate or take a lock */
            if (SuspendThread(g_cpu_thread) != (DWORD)-1) {
                ok = GetThreadContext(g_cpu_thread, &ctx);
                gpc = *g_pc_ptr;
                ResumeThread(g_cpu_thread);
            }
            if (ok && gpc) {
                HMODULE m = NULL;
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)(uintptr_t)ctx.Rip, &m);
                g_total_samples++;
                if (m == g_self) {
                    g_guest_samples++;
                    tab_add(g_guest, gpc);
                    if (ng < FRAME_BUF) pcs_g[ng++] = gpc;
                } else {
                    g_host_samples++;
                    note_module(m);
                    tab_add(g_host, gpc);
                    if (nh < FRAME_BUF) pcs_h[nh++] = gpc;
                }
            }
        }
        ULONGLONG t = GetTickCount64();
        if (t - last_dump >= 10000) { last_dump = t; write_report(); }
    }
    return 0;
}

static int g_prof = -1;

/* Injected at the start of CPlayerObject::BeginUpdate (once per frame). pc points at the guest program
 * counter in the CPU context. */
void mohf_prof_frame(const volatile uint32_t *pc)
{
    if (g_prof < 0) {
        const char *e = getenv("MOHF_PROFILE");
        g_prof = (e && e[0] == '1') ? 1 : 0;
        if (g_prof) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            snprintf(g_path, sizeof(g_path), "mohf_prof_%04d%02d%02d_%02d%02d%02d.txt", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
            snprintf(g_tmp, sizeof(g_tmp), "%s.tmp", g_path);
            QueryPerformanceFrequency(&g_freq);
            QueryPerformanceCounter(&g_prev_frame);
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)(uintptr_t)&mohf_prof_frame, &g_self);
            g_pc_ptr = pc;
            HANDLE h = NULL;
            if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
                g_cpu_thread = h;
            if (InterlockedCompareExchange(&g_started, 1, 0) == 0) {
                HANDLE t = CreateThread(NULL, 0, prof_thread, NULL, 0, NULL);
                if (t) CloseHandle(t);
            }
            return;
        }
    }
    if (g_prof != 1) return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double dt = 1000.0 * (double)(now.QuadPart - g_prev_frame.QuadPart) / (double)g_freq.QuadPart;
    g_prev_frame = now;
    /* gaps over a second are menus, loading or a pause: not frames */
    if (dt < 1000.0) {
        int b = dt <= 17.5 ? 0 : dt <= 20.0 ? 1 : dt <= 25.0 ? 2 : dt <= 34.0 ? 3 : dt <= 50.0 ? 4 : dt <= 100.0 ? 5 : 6;
        g_hist[b]++;
        if (dt > g_worst[b]) g_worst[b] = dt;
        g_frames++;
        g_sum_ms += dt;
        g_last_dt_ms = dt;
        InterlockedIncrement(&g_frame_count);
    }
}

#else
#include <stdint.h>
void mohf_prof_frame(const volatile uint32_t *pc) { (void)pc; }
#endif
