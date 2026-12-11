// Uncapped frame rate for Medal of Honor: Frontline (experimental, MOHF_UNCAP=1).
//
// The game steps its world by a float "number of 1/60 s ticks" that main() works out from the vertical
// blank count CScreen::Wait returns (and GameLoop already scales it by 0.1 for its own slow motion, so the
// world code takes fractional steps). With this on, for the gameplay loop in main():
//   * CScreen::Wait no longer waits for a vertical blank,
//   * the step is the real time since the last frame, in ticks: 0.5 at 120 fps,
//   * the two places that turn the step into a whole number (level timer, pause menu) carry the fraction
//     over instead of dropping it,
//   * CScreen::Flip waits only to keep to a frame-rate cap (MOHF_MAX_FPS, default: the monitor's rate).
// Frames are shown when they are copied out (the launcher turns on Dolphin's immediate XFB), and the
// launcher raises the emulated CPU clock so the extra frames fit. Only frames in which the player is
// updated (missions) are uncapped; menus, movies and loading screens keep the original 60 Hz pacing.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
#endif
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define TB_PER_TICK 675000.0          /* 40.5 MHz time base / 60 */

static int g_uncap = -1;
static int g_active;                  /* the last CScreen::Wait came from the gameplay loop */
static uint32_t g_last_dt_tb, g_last_flip_tb;
static int g_have_dt, g_have_flip;
static uint32_t g_min_tb;             /* frame cap as a time-base interval; 0 = none */
static double g_acc[2];
static double g_tick_acc;            /* whole 1/60 s ticks crossed this frame, for the game's (int)step users */
static uint32_t g_ticks;
static int g_heavy;                  /* scene too heavy to run above 60: use the original 60 Hz pacing */
static double g_work_ema = 0.010;    /* seconds of game work per frame (player update .. frame copy) */
static double g_work_start;
static int g_work_open;
static double g_slow_until;          /* the PC could not keep up with uncapped: original 60 Hz pacing until then */
static unsigned g_spins;             /* frame-cap waits since the last stats line (the PC had time to spare) */
static int g_spun;                   /* a frame-cap wait since the last time sync */
static double host_seconds(void);
static int g_player_seen;            /* CPlayerObject::BeginUpdate ran since the last Wait: we are in a mission */
/* The native runtime (MOHF_UNCAP_EMU=1): the game's own clock (the emulated time base the hooks pass in) is the frame
 * clock. The host keeps that clock level with real time itself (it sleeps while the game is ahead, see host_uncap_wait),
 * so steps, the frame cap and the sound all follow one clock and nothing needs to be skipped or caught up. */
static int g_emu;
static uint32_t g_dt_tb, g_flip_tb;
static void init(void);
/* the PC settings screen: switch the uncapped frame rate on or off while the game runs */
void mohf_uncap_set_enabled(int on) { if (g_uncap < 0) init(); g_uncap = on ? 1 : 0; }
/* the host: this PC can't keep up with uncapped here; the console's 60 Hz pacing for a while */
void mohf_uncap_slow(double seconds) { g_slow_until = host_seconds() + seconds; }
void mohf_uncap_set_cap(double fps) { if (fps > 0.0 && fps < 30.0) fps = 30.0; g_min_tb = fps > 0.0 ? (uint32_t)(40500000.0 / fps) : 0u; }

static void init(void)
{
    const char *e = getenv("MOHF_UNCAP");
    g_uncap = (e && e[0] == '1') ? 1 : 0;
    { const char *x = getenv("MOHF_UNCAP_EMU"); g_emu = x && x[0] == '1'; }
    double cap = 0.0;
    const char *m = getenv("MOHF_MAX_FPS");
    if (m && m[0]) cap = atof(m);
#ifdef _WIN32
    if (cap <= 0.0) {
        DEVMODEW dm; ZeroMemory(&dm, sizeof(dm)); dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
            cap = (double)dm.dmDisplayFrequency;
    }
#endif
    if (cap > 0.0 && cap < 30.0) cap = 30.0;
    g_min_tb = cap > 0.0 ? (uint32_t)(40500000.0 / cap) : 0u;
}

/* CScreen::Wait entry. lr is its return address; returns 1 when the gameplay path is uncapped. */
int mohf_uncap_enter(uint32_t lr)
{
    if (g_uncap < 0) init();
    int in_mission = g_player_seen;
    g_player_seen = 0;
    g_active = g_uncap && in_mission && !g_heavy && host_seconds() >= g_slow_until && (lr == 0x800181C4u || lr == 0x800184B0u || lr == 0x800187C4u || lr == 0x800189C4u);
    if (!g_active) { g_have_dt = 0; g_have_flip = 0; }
    return g_active;
}

int mohf_uncap_active(void) { return g_active; }

/* Uncapped mode switched on in the launcher (Dolphin shows frames as they are copied out), whether or not
 * this frame runs uncapped. */
int mohf_uncap_enabled(void) { if (g_uncap < 0) init(); return g_uncap == 1; }

/* Whole ticks crossed this frame (0, 1, sometimes 2). Several game systems take (int)step as a number of
 * ticks to advance (animation counters, AI and multiplayer timers); with fractional steps that is always 0
 * and they freeze. They get this instead, which adds up to the same count per second as at 60 fps. */
uint32_t mohf_uncap_ticks(void) { return g_ticks; }

/* Called from CPlayerObject::BeginUpdate. Only frames in which the player was updated are uncapped: the
 * front-end menus (their UI animation code) crashed with fractional steps. */
static double host_seconds(void);

void mohf_uncap_player_tick(void)
{
    g_player_seen = 1;
    if (g_uncap == 1) { g_work_start = host_seconds(); g_work_open = 1; }
}

/* Called where a finished frame is copied out (CScreen::Flip). Measures how long the game worked on the
 * frame and switches between uncapped and the original 60 Hz pacing: a scene that needs more than
 * about 15.5 ms per frame cannot go above 60 fps anyway, and uncapped there only made emulated time (and
 * the audio) fall behind; with the original pacing the audio stays right, as in normal mode. Back to
 * uncapped when frames take under 12 ms again. */
void mohf_uncap_frame_end(void)
{
    if (g_uncap != 1 || !g_work_open || g_emu) return;
    g_work_open = 0;
    double w = host_seconds() - g_work_start;
    if (w < 0.0 || w > 0.2) return;                  /* a pause or loading: ignore */
    g_work_ema += (w - g_work_ema) * 0.05;          /* about 20 frames of smoothing */
    if (!g_heavy && g_work_ema > 0.0155) g_heavy = 1;
    else if (g_heavy && g_work_ema < 0.012) g_heavy = 0;
}

/* The frame step in ticks. Real (host) time, not the emulated time base: when the emulator runs below
 * full speed, emulated time falls behind and the game went into slow motion. */
static double host_seconds(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
#endif
}

double mohf_uncap_dt(uint32_t tbl)
{
    if (g_emu) {
        double dt = g_have_dt ? (double)(uint32_t)(tbl - g_dt_tb) / TB_PER_TICK : 1.0;
        g_dt_tb = tbl; g_have_dt = 1;
        if (dt < 0.05) dt = 0.05;
        if (dt > 6.0) dt = 6.0;
        g_tick_acc += dt; g_ticks = (uint32_t)g_tick_acc; g_tick_acc -= (double)g_ticks;
        return dt;
    }
    static double last;
    double now = host_seconds();
    double dt = 1.0;
    if (g_have_dt) dt = (now - last) * 60.0;
    last = now; g_have_dt = 1;
    if (dt < 0.05) dt = 0.05;
    if (dt > 6.0) dt = 6.0;       /* a hitch (loading, a stall) steps no more than the original could */
    g_tick_acc += dt;
    g_ticks = (uint32_t)g_tick_acc;
    g_tick_acc -= (double)g_ticks;
    return dt;
}

/* Whole ticks for the integer users of the step; the fraction is kept for the next frame. */
uint32_t mohf_uncap_int(int slot, double dt)
{
    if (dt < 0.0) dt = 0.0;
    g_acc[slot & 1] += dt;
    uint32_t n = (uint32_t)g_acc[slot & 1];
    g_acc[slot & 1] -= (double)n;
    return n;
}

/* CScreen::Flip, before the copy: 1 = keep waiting (too soon for the frame cap). */
int mohf_uncap_hold(uint32_t tbl)
{
    if (!g_active) return 0;
    if (g_emu) {
        if (g_min_tb && g_have_flip && (uint32_t)(tbl - g_flip_tb) < g_min_tb) return 1;
        g_flip_tb = tbl; g_have_flip = 1;
        return 0;
    }
    static double last;
    double now = host_seconds();
    if (g_min_tb && g_have_flip && (now - last) < (double)g_min_tb / 40500000.0) { g_spins++; g_spun = 1; return 1; }
    last = now; g_have_flip = 1;
    return 0;
}

/* Diagnostics for the "player floats into the sky" bug in uncapped mode. Called at the start of
 * CPlayerObject::BeginUpdate with the player's position (648..656), velocity (600..608), the crouch rate
 * (676), its state bytes (916..919) and the step. Writes mohf_trace.log in the working folder: every frame
 * on which the player moves up or has upward velocity, plus one line a second otherwise. */
#include <stdio.h>
void mohf_uncap_trace(double dt, float x, float y, float z, float vx, float vy, float vz, float crouch,
                      uint32_t flags)
{
    static FILE *f;
    static int lines;
    static float last_z;
    static int have;
    static unsigned frame;
    if (!g_uncap) return;
    frame++;
    if (!f) { f = fopen("mohf_trace.log", "w"); if (!f) return; fprintf(f, "frame active dt x y z dz vx vy vz crouch flags916\n"); }
    float dz = have ? z - last_z : 0.0f;
    last_z = z; have = 1;
    if (lines > 20000) return;
    if (dz > 0.002f || vz > 0.002f || (frame % 120) == 0) {
        fprintf(f, "%u %d %.3f %.2f %.2f %.3f %.4f %.4f %.4f %.4f %.4f %08X\n", frame, g_active, dt, x, y, z, dz, vx, vy, vz, crouch, flags);
        lines++;
        if ((lines & 63) == 0) fflush(f);
    }
}

/* Flicker fix: set at GXCopyDisp entry when called for the mid-frame depth clear (see kit/inject.txt). */
static int g_midcopy;
void mohf_set_midcopy(int on) { g_midcopy = on; }
int mohf_get_midcopy(void) { return g_midcopy; }

/* Time sync (uncapped mode). Dolphin moves emulated time forward by the game instructions it runs. The
 * original game spends its spare time in a wait loop, which kept emulated time level with real time; when
 * uncapped it never waits, and in heavy scenes emulated time fell behind (VPS under 60, stretched audio).
 * Called once per frame before the frame is shown: returns how many CPU cycles to skip so that emulated
 * time catches up with real time, like the wait loop would have (0 when it is not behind).
 * tbl is the emulated time base (40.5 MHz); MOHF_UNCAP_OC is the emulated CPU clock factor. */
/* Once-a-second stats for uncapped mode (mohf_uncap.log in the working folder), to find what goes wrong
 * with the sound from the second mission on. */
static struct { double t; int calls, active, heavy, resets; double burn, behind_max, ema; } g_st;
static void stats(double now, int active, double burn_s, double behind, int reset)
{
    static FILE *f; static int tried; static double start;
    if (!tried) { tried = 1; f = fopen("mohf_uncap.log", "w"); start = now;
        if (f) fprintf(f, "time  frames active heavy  work_ms  catchup_ms behind_max_ms resets\n"); }
    if (!f) return;
    if (g_st.t == 0.0) g_st.t = now;
    g_st.calls++; g_st.active += active; g_st.heavy += g_heavy; g_st.burn += burn_s; g_st.resets += reset;
    if (behind > g_st.behind_max) g_st.behind_max = behind;
    if (now - g_st.t >= 1.0) {
        fprintf(f, "%7.1f %5d %5d %5d %8.2f %10.1f %12.1f %5d\n", now - start, g_st.calls, g_st.active, g_st.heavy,
                g_work_ema * 1000.0, g_st.burn * 1000.0, g_st.behind_max * 1000.0, g_st.resets);
        fflush(f);
        /* A whole second with no frame-cap wait and emulated time slipping more than 20 ms behind: the PC
         * can't run this scene uncapped. Use the original 60 Hz pacing for 10 s, then try again. */
        if (g_spins == 0 && (g_st.resets > 0 || g_st.behind_max > 0.02)) { g_slow_until = now + 10.0; fprintf(f, "        too slow for uncapped: 60 Hz for 10 s\n"); }
        memset(&g_st, 0, sizeof g_st); g_st.t = now; g_spins = 0;
    }
}

long long mohf_uncap_timesync(uint32_t tbl)
{
    static int have;
    static double t0;
    static uint32_t last_tb;
    static double emu_tb;            /* emulated time base ticks since t0 */
    static double oc = -1.0;
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("MOHF_UNCAP_TIMESYNC");
        on = !(e && e[0] == '0');
#ifdef _WIN32
        const char *ini = getenv("MOHF_LAUNCHER_INI");   /* also read here, so no launcher rebuild is needed */
        if (ini && ini[0] && GetPrivateProfileIntA("Launcher", "UncapTimeSync", 1, ini) == 0) on = 0;
#endif
    }
    if (g_emu) return 0;
    if (!on) { stats(host_seconds(), g_active, 0, 0, 0); return 0; }
    if (oc < 0.0) {
        const char *e = getenv("MOHF_UNCAP_OC");
        oc = (e && e[0]) ? atof(e) : 1.0;
        if (oc < 0.1 || oc > 8.0) oc = 1.0;
    }
    double now = host_seconds();
    if (!g_active) { have = 0; stats(now, 0, 0, 0, 0); return 0; }
    if (!have) { have = 1; t0 = now; last_tb = tbl; emu_tb = 0.0; stats(now, 1, 0, 0, 0); return 0; }
    emu_tb += (double)(uint32_t)(tbl - last_tb);
    last_tb = tbl;
    double behind = (now - t0) - emu_tb / 40500000.0;      /* seconds emulated time is behind */
    int reset = 0;
    double behind_raw = behind;
    if (behind > 0.05) {
        reset = 1;                                   /* far behind (a stall, or the PC cannot keep up):
                                                             let the backlog go instead of catching it up in
                                                             big jumps, which made heavy scenes laggy */
        t0 = now - 0.01; emu_tb = 0.0;
        behind = 0.01;
    }
    /* Only catch up while waiting for the frame cap, i.e. with time to spare. When the PC is flat out, the
     * skipped cycles come out of the game's own work, sound streaming included (crackling, "fried" sound);
     * Dolphin's own speed control then also pushed back, and the two fought for the rest of the session. */
    int spun = g_spun; g_spun = 0;
    if (behind < 0.0005 || !spun) { stats(now, 1, 0, behind_raw, reset); return 0; }
    /* Catch up at most 1 ms at a time. Each catch-up returns to the dispatcher, which runs any interrupt
     * that came due, so the game's audio interrupts (one every few ms, which feed the sound voices and
     * stream the music) still run on time. Jumps of up to 16 ms skipped some of them: crackling music
     * and, after a big jump, "fried" sound. */
    if (behind > 0.001) behind = 0.001;
    stats(now, 1, behind, behind_raw, reset);
    return (long long)(behind * 486000000.0 * oc);
}
