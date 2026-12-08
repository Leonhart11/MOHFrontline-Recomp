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
static int g_player_seen;            /* CPlayerObject::BeginUpdate ran since the last Wait: we are in a mission */

static void init(void)
{
    const char *e = getenv("MOHF_UNCAP");
    g_uncap = (e && e[0] == '1') ? 1 : 0;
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
    g_active = g_uncap && in_mission && !g_heavy && (lr == 0x800181C4u || lr == 0x800184B0u || lr == 0x800187C4u || lr == 0x800189C4u);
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
    if (g_uncap != 1 || !g_work_open) return;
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
    return 0.0;
#endif
}

double mohf_uncap_dt(uint32_t tbl)
{
    (void)tbl;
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
    (void)tbl;
    if (!g_active) return 0;
    static double last;
    double now = host_seconds();
    if (g_min_tb && g_have_flip && (now - last) < (double)g_min_tb / 40500000.0) return 1;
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
long long mohf_uncap_timesync(uint32_t tbl)
{
    static int have;
    static double t0;
    static uint32_t last_tb;
    static double emu_tb;            /* emulated time base ticks since t0 */
    static double oc = -1.0;
    static int on = -1;
    if (on < 0) { const char *e = getenv("MOHF_UNCAP_TIMESYNC"); on = !(e && e[0] == '0'); }
    if (!on) return 0;
    if (oc < 0.0) {
        const char *e = getenv("MOHF_UNCAP_OC");
        oc = (e && e[0]) ? atof(e) : 1.0;
        if (oc < 0.1 || oc > 8.0) oc = 1.0;
    }
    if (!g_active) { have = 0; return 0; }
    double now = host_seconds();
    if (!have) { have = 1; t0 = now; last_tb = tbl; emu_tb = 0.0; return 0; }
    emu_tb += (double)(uint32_t)(tbl - last_tb);
    last_tb = tbl;
    double behind = (now - t0) - emu_tb / 40500000.0;      /* seconds emulated time is behind */
    if (behind > 0.05) {                                   /* far behind (a stall, or the PC cannot keep up):
                                                             let the backlog go instead of catching it up in
                                                             big jumps, which made heavy scenes laggy */
        t0 = now - 0.01; emu_tb = 0.0;
        behind = 0.01;
    }
    if (behind < 0.0005) return 0;
    if (behind > 0.016) behind = 0.016;                    /* catch up at most 16 ms per frame */
    return (long long)(behind * 486000000.0 * oc);
}
