/* Native host, milestone 1: run the recompiled game with no Dolphin, headless.
 * Boot state like the IPL leaves it, the disc read from the ISO, and just enough of the GameCube's
 * hardware (interrupts, video timing, disc, pads, EXI clock, audio/ARAM DMA, DSP mailbox, GX FIFO) for the
 * game's own code to run. Every hardware register the game touches is logged once (mmio.log). */
#define _GNU_SOURCE
#include <math.h>
#include "host.h"
#include "prompts.h"
#include "gxfifo.h"
#include "../gx/gxr.h"
#ifndef _WIN32
#include <zlib.h>
#endif
extern int g_gxr_on;
#include "plat.h"
#include <stdarg.h>
#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#endif
#include <signal.h>
#ifdef _WIN32
#include <windows.h>
#endif

int g_verbose;
static int g_window, g_quit, g_frame_ready; static double g_rt_start; static int g_render, g_dump_every = 60; static u64 g_dump_from, g_render_from;
static int g_press;
static u64 pc_hist[64]; static int pc_hi;
static void freeze_report(void);
static CPUState cpu;
static const StaticRecompModuleDesc *mod;
static FILE *mlog;
static u8 *aram;
#define ARAM_SIZE (16u << 20)
static u8 lcache[16384];
static void watch_dma(const char *who, u32 ram_off, u32 n);

/* ---------------- time ---------------- */
static int g_slice_break;
static u64 g_turbo_until;           /* run unthrottled until then (memory card wait screens) */
int g_menu_toggle; static u64 g_redirect_at, g_pick_at; static int g_redirect_n, g_pick_n; static u64 g_autosave_at; static int g_autosave_down; static int g_t_given; static int g_autopause; static u64 g_pause_seen; static float g_pitem[2][4]; static int g_psel; static float g_litem[4][4]; static int g_lsel; static u64 g_list_seen; static int g_ui_screen = -1;                  /* F1: the PC settings screen */
static u64 g_menu_test;             /* headless: -menu <s> opens it */
static u64 cycles;                 /* emulated CPU cycles (486 MHz) */
#ifdef __linux__
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
static unsigned long long *prof_buf; static volatile unsigned prof_n; static u64 prof_from;
static void prof_sig(int sig, siginfo_t *si, void *uc) { (void)sig; (void)si; if (cycles >= prof_from && prof_n < (1u << 22)) prof_buf[prof_n++] = (unsigned long long)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP]; }
static void prof_start(double from) { prof_buf = malloc(sizeof(unsigned long long) << 22); prof_from = (u64)(from * 486000000.0);
    struct sigaction sa = { 0 }; sa.sa_sigaction = prof_sig; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigaction(SIGPROF, &sa, NULL);
    struct itimerval it = { { 0, 500 }, { 0, 500 } }; setitimer(ITIMER_PROF, &it, NULL); }
static void prof_dump(void) { if (!prof_buf) return; FILE *f = fopen("prof.bin", "wb"); fwrite(prof_buf, 8, prof_n, f); fclose(f); fprintf(stderr, "profile: %u samples\n", prof_n); }
#endif
static u64 tb_frac;
#define CPU_HZ 486000000ull
#define TB_PER_SEC 40500000ull
static u32 dec_base; static u64 dec_tb; static int dec_armed;

/* Uncapped frame rate: while a mission frame runs uncapped, the game's CPU counts as MOHF_UNCAP_OC times faster
 * (default 3: a 1.46 GHz GameCube), so a frame's work takes a third of the game's time and up to about three times
 * as many frames fit in a second. Only the CPU: the clock, the display, sound and the disc keep their real rates,
 * and the game steps its world by the time that passed, so nothing runs fast. Menus and movies keep the console's speed. */
static int g_oc = 1, g_oc_on;
static double g_uncap_at;              /* the last uncapped frame's swap time (PC clock) */
static u64 g_uncap_field;              /* the field of the last uncapped frame */
/* the CPU speed-up follows the uncapped state (asked once per slice: cheap) */
static u64 g_rc_last;               /* when (cycles) the real clock was last looked at (a save state going back in time wraps the difference: looked at at once) */
static int g_realclock;              /* the game's clock follows the PC's (window mode; MOHF_REALCLOCK=0: the instruction count) */
static int g_rc_ratio = 1;          /* the real clock lets at most this many cycles pass per instruction the game ran (MOHF_RCRATIO, 0: no limit) */
static int g_rc_step = 1;           /* the real clock's catch-up stops at the next event (MOHF_RCSTEP=0: jumps past it, as before) */
static void uncap_oc_update(void)
{
    extern int mohf_uncap_active(void);
    g_oc_on = g_oc > 1 && mohf_uncap_active();
}
static void advance(u64 cyc)
{
    if (g_oc_on) { static u32 rem; if (cyc < 0x80000000u) { u32 c = (u32)cyc + rem, o = (u32)g_oc; rem = c % o; cyc = c / o; }   /* one 32-bit divide (a slice is far below 2^31 cycles) */
                   else { cyc += rem; rem = (u32)(cyc % (u64)g_oc); cyc /= (u64)g_oc; } }
    cycles += cyc;
    tb_frac += cyc;
    cpu.timebase += tb_frac / 12; tb_frac %= 12;
}
u32 dec_read(CPUState *c) { return dec_base - (u32)(c->timebase - dec_tb); }
void dec_write(CPUState *c, u32 v) { dec_base = v; dec_tb = c->timebase; dec_armed = 1; }

/* ---------------- events ---------------- */
typedef void (*EvFn)(u64 arg);
typedef struct { u64 when; EvFn fn; u64 arg; int used; } Ev;
static Ev evs[64];
static void schedule(u64 delay_cycles, EvFn fn, u64 arg)
{
    g_slice_break = 1;
    for (int i = 0; i < 64; i++) if (!evs[i].used) { evs[i] = (Ev){ cycles + delay_cycles, fn, arg, 1 }; return; }
    host_fatal(&cpu, "event queue full");
}
static int g_slice_prof; static u32 sp_pc[4096], sp_start[4096]; static u64 sp_n[4096], sp_used[4096];
static void slice_report(void)
{
    if (!g_slice_prof) return;
    for (int k = 0; k < 15; k++) { int b = 0; for (int i = 1; i < 4096; i++) if (sp_n[i] > sp_n[b]) b = i;
        if (!sp_n[b]) break; fprintf(stderr, "slice end %08X (from %08X): %llu slices, avg %llu cycles\n", sp_pc[b], sp_start[b], (unsigned long long)sp_n[b], (unsigned long long)(sp_used[b] / sp_n[b])); sp_n[b] = 0; }
}
static u64 next_event_time(void)
{
    u64 t = cycles + 20000;
    for (int i = 0; i < 64; i++) if (evs[i].used && evs[i].when < t) t = evs[i].when;
    if (dec_armed) { u64 d = cycles + (u64)((s64)(s32)dec_read(&cpu) < 0 ? 0 : (u64)(s32)dec_read(&cpu) * 12); if (d < t) t = d; }
    return t;
}
static u64 next_hw_event(void)     /* next_event_time without its 40 us cap: how far the real clock may jump */
{
    u64 t = ~0ull;
    for (int i = 0; i < 64; i++) if (evs[i].used && evs[i].when < t) t = evs[i].when;
    if (dec_armed) { u64 d = cycles + (u64)((s64)(s32)dec_read(&cpu) < 0 ? 0 : (u64)(s32)dec_read(&cpu) * 12); if (d < t) t = d; }
    return t;
}
static void run_events(void)
{
    for (int i = 0; i < 64; i++) if (evs[i].used && evs[i].when <= cycles) { evs[i].used = 0; evs[i].fn(evs[i].arg); }
}

/* ---------------- logging ---------------- */
void host_fatal(CPUState *c, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); fprintf(stderr, "FATAL: "); vfprintf(stderr, fmt, ap); va_end(ap);
    fprintf(stderr, "\n  pc=%08X lr=%08X msr=%08X r1=%08X r3=%08X cycles=%llu (%.2fs)\n", c->pc, c->lr, c->msr, c->gpr[1], c->gpr[3],
            (unsigned long long)cycles, cycles / (double)CPU_HZ);
    fprintf(stderr, "  recent slice starts:");
    for (int i = 0; i < 64; i++) fprintf(stderr, "%s%09llX", i % 8 ? " " : "\n    ", (unsigned long long)pc_hist[(pc_hi + i) & 63]);
    fprintf(stderr, "\n  srr0=%08X srr1=%08X\n", c->srr0, c->srr1);
    if (mlog) fflush(mlog);
    exit(1);
}
static u8 seen[0x10000];
static void mmio_log(const char *dir, u32 ea, u64 v, int size)
{
    u32 k = ea & 0xFFFF;
    if (seen[k] < 3 || g_verbose > 1) {
        if (seen[k] < 255) seen[k]++;
        if (mlog) fprintf(mlog, "%10.4f %s %08X size %d val %08llX  pc %08X lr %08X\n", cycles / (double)CPU_HZ, dir, ea, size, (unsigned long long)v, cpu.pc, cpu.lr);
    }
}

/* ---------------- PI: interrupts ---------------- */
enum { PI_ERR = 1 << 0, PI_RSW = 1 << 1, PI_DI = 1 << 2, PI_SI = 1 << 3, PI_EXI = 1 << 4, PI_AI = 1 << 5, PI_DSP = 1 << 6,
       PI_MEM = 1 << 7, PI_VI = 1 << 8, PI_PE_TOKEN = 1 << 9, PI_PE_FINISH = 1 << 10, PI_CP = 1 << 11, PI_HSP = 1 << 13 };
static u32 pi_cause, pi_mask, pi_fifo_base, pi_fifo_end, pi_fifo_wp;
static void pi_set(u32 bit, int on) { u32 o = pi_cause; if (on) pi_cause |= bit; else pi_cause &= ~bit; if (pi_cause != o) g_slice_break = 1; }

/* ---------------- VI ---------------- */
static u16 vi_regs[0x80];
static u32 vi_di[4];
static u64 vi_frame;
static u64 vi_frame_start;
int host_in_gameplay(void);
#define FRAME_CYCLES (CPU_HZ * 1001 / 60000)       /* 59.94 Hz */
static void si_poll_pads(void);
static u32 si_poll;
static void vi_update_int(void) { int on = 0; for (int i = 0; i < 4; i++) if ((vi_di[i] & 0x80000000u) && (vi_di[i] & 0x10000000u)) on = 1; pi_set(PI_VI, on); }
/* The VI counts 525 lines per frame: a full interlaced frame (two fields, 29.97 Hz), or one progressive
 * frame (59.94 Hz). Each enabled display interrupt fires when the count reaches its line, so with the
 * SDK's two interrupts (one per field) the game sees 59.94 retraces a second either way. */
/* top-field frame buffer address (VI TFBL, 0xCC00201C): 24-bit address, shifted by 5 when bit 28 is set */
static u32 vi_xfb_addr(void) { u32 v = (u32)vi_regs[0x1C >> 1] << 16 | vi_regs[(0x1C >> 1) + 1]; u32 a = v & 0xFFFFFF; if (v & (1u << 28)) a <<= 5; return a; }
static u64 vi_period(void) { return (vi_regs[1] & 4) ? CPU_HZ * 1001 / 60000 : CPU_HZ * 1001 / 30000; }
static void vi_di_fire(u64 i) { if (vi_di[i] & 0x10000000u) { vi_di[i] |= 0x80000000u; vi_update_int(); } }
static void vi_field(u64 n);
/* once a second, in the title bar and the console: speed, frames shown, and where the time went */
static double g_t_present, g_t_sleep, g_t_gx; static u64 g_presents;
extern double gx_t_parse; extern int gx_timing;
void plat_set_title(const char *t);
static const char *g_ini_path; static double g_vol_shown;
static void perf_line(double emu, double real)
{
    static double last_real, last_emu, lp, ls, lg, lx, lxf, lrt; static u64 lpres, lbat;
    extern double glq_busy(void); extern double gxt_busy(void); static double lgt, lw0, lw1, lw2; double wdd, wid, wfu;
    { extern void gxt_waits(double *, double *, double *); gxt_waits(&wdd, &wid, &wfu); }
    extern unsigned long long gxr_batch_count(void);
    if (real - last_real < 1.0) return;
    extern double t_xform, t_state, t_shader, t_tex, t_gl;
    double dt = real - last_real, de = emu - last_emu, gx = t_xform + t_state + t_shader + t_tex + t_gl;
    g_t_gx = gx_t_parse;
    double pres = g_t_present - lp, sl = g_t_sleep - ls, gxd = g_t_gx - lg; u64 fr = g_presents - lpres;
    char t[400]; u64 bat = gxr_batch_count();
    snprintf(t, sizeof t, "MOHF native | speed %3.0f%% | %llu fps | per second: game %3.0f ms, graphics %3.0f ms (vertices %3.0f, gpu calls %3.0f, %llu batches), present %3.0f ms, idle %3.0f ms | gx thread %3.0f ms (waits %3.0f/%3.0f/%3.0f) | render thread %3.0f ms",
             100 * de / dt, (unsigned long long)fr, (dt - pres - sl - gxd) * 1000, gxd * 1000, (t_xform - lxf) * 1000, (gx - lx - (t_xform - lxf)) * 1000,
             (unsigned long long)(bat - lbat), pres * 1000, sl * 1000, (gxt_busy() - lgt) * 1000, (wdd - lw0) * 1000, (wid - lw1) * 1000, (wfu - lw2) * 1000, (glq_busy() - lrt) * 1000);
    lw0 = wdd; lw1 = wid; lw2 = wfu;
    lgt = gxt_busy();
    lbat = bat; lxf = t_xform; lrt = glq_busy();
#ifdef _WIN32
    { extern int g_volume, g_volume_changed; char vs[24];
      if (g_volume_changed && g_ini_path) { g_volume_changed = 0; snprintf(vs, sizeof vs, "%d", g_volume); WritePrivateProfileStringA("Launcher", "Volume", vs, g_ini_path); g_vol_shown = real + 3; }
      if (real < g_vol_shown) { size_t l = strlen(t); snprintf(t + l, sizeof t - l, " | volume %d%% (- / =)", g_volume); }
      { extern double ss_shown(void); extern const char *ss_msg(void); if (real < ss_shown()) { size_t l = strlen(t); snprintf(t + l, sizeof t - l, " | %s", ss_msg()); } } }
#endif
    { extern void glq_pacing(double *, double *, double *, int *); double a, mn, mx; int late; glq_pacing(&a, &mn, &mx, &late);
      static int lg = -1; if (lg < 0) lg = getenv("MOHF_PACELOG") != NULL;
      if (lg) fprintf(stderr, "pacing: swap gap avg %.2f min %.2f max %.2f ms, %d over 20 ms\n", a, mn, mx, late); }
    plat_set_title(t); fprintf(stderr, "%s\n", t);
    last_real = real; last_emu = emu; lp = g_t_present; ls = g_t_sleep; lg = g_t_gx; lx = gx; lpres = g_presents;
}
static void vi_retrace(u64 n)
{
    vi_frame_start = cycles;
    u64 per = vi_period();
    for (int i = 0; i < 4; i++) if (vi_di[i] & 0x10000000u) {
        u32 line = (vi_di[i] >> 16) & 0x3FF; if (line < 1) line = 1; if (line > 525) line = 525;
        schedule((u64)(line - 1) * per / 525, vi_di_fire, (u64)i);
    }
    schedule(0, vi_field, 0);
    if (!(vi_regs[1] & 4)) schedule(per / 2, vi_field, 0);
    schedule(per, vi_retrace, n + 1);
}
static void vi_field(u64 n)
{
    (void)n;
    vi_frame++;
    { extern void host_menu_field(void); host_menu_field(); }
    if (g_window) {                                      /* real time: wait for the PC clock, handle the window */
        if (!plat_pump()) g_quit = 1;
        if (g_menu_toggle) {   /* F1 / the controller's View-Share-Minus button: the PC settings screen; in play, pause first */
            extern void menu_toggle(void); extern int menu_active(void); g_menu_toggle = 0;
            if (!menu_active() && host_in_gameplay()) g_autopause = 1; else menu_toggle();
        }
        double emu = cycles / (double)CPU_HZ, real = plat_time() - g_rt_start;
        int turbo = cycles < g_turbo_until;
        if (turbo) { g_rt_start = plat_time() - emu; real = emu; }   /* a card wait screen: no pacing, few presents (gxt_present) */
        if (turbo) {}
        else if (emu > real + 0.0005) { double ts = plat_time(); plat_sleep(emu - real); g_t_sleep += plat_time() - ts; }
        else if (vi_frame - g_uncap_field <= 3 && real > emu + 0.05) {        /* uncapped, and the PC can't keep up: 60 Hz for 10 s */
            extern void mohf_uncap_slow(double); mohf_uncap_slow(10.0); g_rt_start = plat_time() - emu;
            fprintf(stderr, "uncapped: the PC fell behind; the original 60 Hz for 10 s\n"); }
        else if (real > emu + 0.25) g_rt_start = plat_time() - emu;          /* fell behind: don't try to catch up */
        {   /* show the latest frame (on the GX thread, after the commands that drew it: gxthread.c) */
            double tp = plat_time();
            int ww, wh; plat_window_size(&ww, &wh);
            char shot[300]; shot[0] = 0;
            {   /* MOHF_SHOTS="t1 t2 ..." (emulated seconds) or MOHF_SHOT_EVERY=s: pictures of the window as shown, into shots\ (tests) */
                static int init; static double ts[64], every, next_every; static int nts, its;
                if (!init) { init = 1; const char *e = getenv("MOHF_SHOTS"); if (e) { const char *q = e; int u; while (nts < 64 && sscanf(q, "%lf%n", &ts[nts], &u) == 1) { nts++; q += u; } }
                             e = getenv("MOHF_SHOT_EVERY"); every = e ? atof(e) : 0; next_every = every; }
                double now = cycles / (double)CPU_HZ;
                if ((its < nts && now >= ts[its]) || (every > 0 && now >= next_every)) {
                    if (its < nts && now >= ts[its]) its++; if (every > 0 && now >= next_every) next_every += every;
#ifdef _WIN32
                    CreateDirectoryA("shots", NULL);
#endif
                    snprintf(shot, sizeof shot, "shots/win_%07.2f.bmp", now);
                } }
            extern void gxt_present(int, int, int, u32, double, const char *);
            /* the swap's time: this field's place on the PC clock plus a little for the GX and render threads */
            double at = turbo ? 0 : g_rt_start + emu + 0.005;
            /* uncapped: frames are shown as the game makes them (host_uncap_frame); the field shows only a picture asked for */
            if (vi_frame - g_uncap_field > 3) gxt_present(ww, wh, turbo && (vi_frame & 7), vi_xfb_addr(), at, shot[0] ? shot : NULL);
            else if (shot[0]) { extern char g_uncap_shot[300]; snprintf(g_uncap_shot, sizeof g_uncap_shot, "%s", shot); }
            g_t_present += plat_time() - tp;
        }
        perf_line(emu, real); freeze_report();
    }
    if (si_poll & 0xF0u) si_poll_pads();                 /* the SI polls the pads once a field */
    gx_vi_frame(vi_frame);
}
static u32 vi_line(void) { u64 c = cycles - vi_frame_start; return (u32)(1 + c * 525 / vi_period()); }

/* ---------------- DI: disc ---------------- */
static u32 di_sr, di_cvr, di_cmd[3], di_mar, di_len, di_cr, di_imm, di_cfg;
static void di_update_int(void) { pi_set(PI_DI, ((di_sr & 0x10) && (di_sr & 0x08)) || ((di_sr & 0x04) && (di_sr & 0x02)) || ((di_cvr & 4) && (di_cvr & 2))); }
/* The disc, from an extracted copy (game/sys + game/files): disc offsets are mapped back to files with
 * the disc's own file table, so no ISO is needed. */
typedef struct { u64 off, size; char *path; } DiscFile;
static DiscFile *dfiles; static int n_dfiles;
static char disc_root[1024];
static FILE *dcache_f; static int dcache_i = -1;
const char *host_disc_root(void) { return disc_root; }
static void disc_add(u64 off, u64 size, const char *path)
{
    dfiles = realloc(dfiles, (n_dfiles + 1) * sizeof *dfiles);
    dfiles[n_dfiles++] = (DiscFile){ off, size, strdup(path) };
}
static void disc_open(const char *root)
{
    char p[1200]; snprintf(disc_root, sizeof disc_root, "%s", root);
    u8 hdr[0x440]; snprintf(p, sizeof p, "%s/sys/boot.bin", root);
    FILE *f = fopen(p, "rb"); if (!f || fread(hdr, 1, 0x440, f) != 0x440) host_fatal(&cpu, "no %s", p); fclose(f);
    u32 dol = (u32)hdr[0x420] << 24 | hdr[0x421] << 16 | hdr[0x422] << 8 | hdr[0x423];
    u32 fst = (u32)hdr[0x424] << 24 | hdr[0x425] << 16 | hdr[0x426] << 8 | hdr[0x427];
    u32 fsz = (u32)hdr[0x428] << 24 | hdr[0x429] << 16 | hdr[0x42A] << 8 | hdr[0x42B];
    snprintf(p, sizeof p, "%s/sys/boot.bin", root); disc_add(0, 0x440, p);
    snprintf(p, sizeof p, "%s/sys/bi2.bin", root); disc_add(0x440, 0x2000, p);
    snprintf(p, sizeof p, "%s/sys/apploader.img", root); disc_add(0x2440, 111844, p);
    snprintf(p, sizeof p, "%s/sys/fst.bin", root); disc_add(fst, fsz, p);
    snprintf(p, sizeof p, "%s/sys/main.dol", root); disc_add(dol, 0x800000, p);
    u8 *t = malloc(fsz); snprintf(p, sizeof p, "%s/sys/fst.bin", root);
    f = fopen(p, "rb"); if (!f || fread(t, 1, fsz, f) != fsz) host_fatal(&cpu, "fst"); fclose(f);
    u32 n = (u32)t[8] << 24 | t[9] << 16 | t[10] << 8 | t[11];
    const char *names = (const char *)t + n * 12;
    /* walk the tree, keeping the directory path */
    char path[64][256]; u32 dir_end[64]; int depth = 0; path[0][0] = 0; dir_end[0] = n;
    for (u32 i = 1; i < n; i++) {
        while (depth > 0 && i >= dir_end[depth]) depth--;
        const u8 *e = t + i * 12;
        u32 noff = (u32)e[1] << 16 | e[2] << 8 | e[3];
        u32 a = (u32)e[4] << 24 | e[5] << 16 | e[6] << 8 | e[7], b = (u32)e[8] << 24 | e[9] << 16 | e[10] << 8 | e[11];
        if (e[0]) { depth++; snprintf(path[depth], 256, "%s%s/", path[depth - 1], names + noff); dir_end[depth] = b; }
        else { snprintf(p, sizeof p, "%s/files/%s%s", root, path[depth], names + noff); disc_add(a, b, p); }
    }
    free(t);
    fprintf(stderr, "disc: %d files\n", n_dfiles);
}
static void disc_read(u64 off, u32 len, u8 *dst)
{
    while (len) {
        int i = -1;
        if (dcache_i >= 0 && off >= dfiles[dcache_i].off && off < dfiles[dcache_i].off + dfiles[dcache_i].size) i = dcache_i;
        else for (int k = 0; k < n_dfiles; k++) if (off >= dfiles[k].off && off < dfiles[k].off + dfiles[k].size) { i = k; break; }
        if (i < 0) { memset(dst, 0, len); if (g_verbose) fprintf(stderr, "disc read %llx outside any file\n", (unsigned long long)off); return; }
        if (i != dcache_i) { if (dcache_f) fclose(dcache_f); dcache_f = fopen(dfiles[i].path, "rb"); dcache_i = i;
            if (!dcache_f) host_fatal(&cpu, "cannot open %s", dfiles[i].path); }
        u64 in = off - dfiles[i].off; u32 k = (u32)((dfiles[i].size - in) < len ? (dfiles[i].size - in) : len);
        fseeko(dcache_f, (off_t)in, SEEK_SET);
        size_t got = fread(dst, 1, k, dcache_f); if (got < k) memset(dst + got, 0, k - got);
        off += k; dst += k; len -= k;
    }
}
static void di_done(u64 a) { (void)a; di_cr &= ~1u; di_len = 0; di_sr |= 0x10; di_update_int(); }
static u32 di_hist[16][4]; static u64 di_hist_t[16]; static int di_hn;
static void di_start(void)
{
    u32 cmd = di_cmd[0] >> 24;
    { int k = di_hn++ & 15; di_hist[k][0] = di_cmd[0]; di_hist[k][1] = di_cmd[1]; di_hist[k][2] = di_cmd[2]; di_hist[k][3] = di_mar; di_hist_t[k] = cycles; }
    u64 delay = CPU_HZ / 20000;                       /* 50 us */
    switch (cmd) {
    case 0xA8: {                                       /* read */
        u64 off = (u64)di_cmd[1] << 2; u32 len = di_cmd[2];
        if (len != di_len) len = di_len < len ? di_len : len;
        u8 *dst = cpu.ram + (di_mar & 0x01FFFFFFu);
        if ((di_mar & 0x01FFFFFFu) + len > cpu.ram_size) host_fatal(&cpu, "DI DMA out of RAM");
        if (di_cr & 2) { watch_dma("DI", di_mar & 0x01FFFFFFu, len); disc_read(off, len, dst); } else { u8 b[4]; disc_read(off, 4, b); di_imm = (u32)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]; }
        if (g_verbose) fprintf(stderr, "DI read %09llx len %x -> %08x\n", (unsigned long long)off, len, di_mar);
        di_mar += len;
        delay += (u64)len * (CPU_HZ / 200000000);     /* fast: the files are on the PC's drive */
        break; }
    case 0x12: { u8 *dst = cpu.ram + (di_mar & 0x01FFFFFFu); memset(dst, 0, 32); dst[2] = 0x20; dst[3] = 0x02; dst[4] = 0x04; dst[5] = 0x06; dst[6] = 0x19; break; }
    case 0xE0: di_imm = 0; break;                     /* request error: none */
    case 0xAB: case 0xE3: case 0xE1: case 0xE2: case 0xE4: break;
    default: if (g_verbose) fprintf(stderr, "DI command %08X\n", di_cmd[0]); break;
    }
    schedule(delay, di_done, 0);
}

/* ---------------- SI: pads ---------------- */
static u32 si_out[4], si_inh[4], si_inl[4], si_comcsr, si_sr, si_exilk;
static u8 si_buf[128];
static void si_update_int(void) { pi_set(PI_SI, ((si_comcsr & 0x80000000u) && (si_comcsr & 0x40000000u)) || ((si_comcsr & 0x10000000u) && (si_comcsr & 0x08000000u))); }
static void si_done(u64 a)
{
    (void)a;
    int ch = (si_comcsr >> 1) & 3;
    u8 cmd = si_buf[0];
    if (ch == 0) {
        if (cmd == 0x00 || cmd == 0xFF) { si_buf[0] = 0x09; si_buf[1] = 0x00; si_buf[2] = 0x00; }
        else if (cmd == 0x41 || cmd == 0x42) { u8 o[10] = { 0, 0x80, 0x80, 0x80, 0x80, 0x80, 0, 0, 0, 0 }; memcpy(si_buf, o, 10); }
        si_comcsr &= ~0x20000000u;                              /* no error */
    } else {
        si_comcsr |= 0x20000000u; si_sr |= 0x08u << (8 * (3 - ch));   /* no response */
    }
    si_comcsr &= ~1u; si_comcsr |= 0x80000000u;
    si_update_int();
}
static int n_keys; static u64 keyt_[64]; static u32 key_m[64];
static void parse_keys(const char *s)
{
    static const struct { const char *n; u32 m; } B[] = { {"A",0x100},{"B",0x200},{"X",0x400},{"Y",0x800},{"S",0x1000},{"Z",0x10},{"R",0x20},{"L",0x40},
        {"U",0x8},{"D",0x4},{"RT",0x2},{"LT",0x1} };
    while (*s && n_keys < 64) { double t; char b[8]; int used;
        if (sscanf(s, "%lf:%7[A-Z]%n", &t, b, &used) != 2) break; s += used; while (*s == ' ' || *s == ',') s++;
        for (unsigned i = 0; i < sizeof B / sizeof B[0]; i++) if (!strcmp(b, B[i].n)) { keyt_[n_keys] = (u64)(t * CPU_HZ); key_m[n_keys++] = B[i].m; } }
}
/* Uncapped: the game reads the pad once per frame, more often than the 60 polls a second the SI makes (si_poll_pads,
   once a field). Read the PC's controller then too, so input is as fresh as the frame. Only plain play: the settings
   screen, scripted test input and the host's own button presses (auto-pause, menu redirects) keep the per-field poll. */
static void pad_live(void)
{
    extern int mohf_uncap_active(void); extern int menu_active(void);
    if (!g_window || !mohf_uncap_active() || n_keys || menu_active() || g_autopause || g_redirect_at || g_pick_at || g_autosave_down) return;
    static int envs = -1; if (envs < 0) envs = getenv("MOHF_STICK") || getenv("MOHF_CSTICK") || getenv("MOHF_HOLDL");
    if (envs) return;
    u32 hi = 0x00808080u, lo = 0x80800000u; plat_pad(&hi, &lo);
    si_inh[0] = hi; si_inl[0] = lo;
}
static void si_poll_pads(void)
{
    si_inh[0] = 0x00808080u; si_inl[0] = 0x80800000u;            /* neutral pad on port 1 */
    if (g_window) plat_pad(&si_inh[0], &si_inl[0]);
    /* -press: tap A then Start alternately, every 2 s after 6 s (headless menu testing) */
    /* -keys "t:BTN t:BTN ...": scripted presses (0.15 s each); -press stops at the first one */
    for (int k = 0; k < n_keys; k++) if (cycles >= keyt_[k] && cycles < keyt_[k] + CPU_HZ * 15 / 100) { si_inh[0] |= key_m[k] << 16; if (key_m[k] == 0x20) si_inl[0] |= 0xFF; if (key_m[k] == 0x40) si_inl[0] |= 0xFF00; }
    if (g_press && cycles > 6 * CPU_HZ && (!n_keys || cycles < keyt_[0])) { u64 t = (cycles / (CPU_HZ / 4)) % 16; if (t == 0) si_inh[0] |= 0x01000000u; else if (t == 8) si_inh[0] |= 0x10000000u; }
    { static int st = -1; static double t0, t1; static int dx, dy;     /* MOHF_STICK="t0 t1 dx dy": hold the main stick (tests) */
      if (st < 0) { const char *e = getenv("MOHF_STICK"); st = e && sscanf(e, "%lf %lf %d %d", &t0, &t1, &dx, &dy) == 4; }
      if (st && cycles >= (u64)(t0 * CPU_HZ) && cycles < (u64)(t1 * CPU_HZ)) si_inh[0] = (si_inh[0] & 0xFFFF0000u) | (u32)(128 + dx) << 8 | (u32)(128 + dy); }
    { static int st = -1; static double t0, t1;                        /* MOHF_HOLDL="t0 t1": hold L (aim) fully (tests) */
      if (st < 0) { const char *e = getenv("MOHF_HOLDL"); st = e && sscanf(e, "%lf %lf", &t0, &t1) == 2; }
      if (st && cycles >= (u64)(t0 * CPU_HZ) && cycles < (u64)(t1 * CPU_HZ)) { si_inh[0] |= 0x00400000u; si_inl[0] |= 0xFF00u; } }
    { static int st = -1; static double t0, t1; static int dx, dy;     /* MOHF_CSTICK="t0 t1 dx dy": hold the C stick (tests) */
      if (st < 0) { const char *e = getenv("MOHF_CSTICK"); st = e && sscanf(e, "%lf %lf %d %d", &t0, &t1, &dx, &dy) == 4; }
      if (st && cycles >= (u64)(t0 * CPU_HZ) && cycles < (u64)(t1 * CPU_HZ)) si_inl[0] = (si_inl[0] & 0x0000FFFFu) | (u32)(128 + dx) << 24 | (u32)(128 + dy) << 16; }
    /* the PC settings screen takes the pad while it is open; the game sees a neutral pad */
    { extern int menu_active(void); extern void menu_input(u32); if (menu_active()) { menu_input(si_inh[0]); si_inh[0] = 0x00808080u; si_inl[0] = 0x80800000u; } }
    /* opening the settings screen in play: press Start for a moment (the game's pause), then open it over the pause menu */
    if (g_autopause) {
        if (g_autopause <= 6) si_inh[0] |= 0x10000000u;
        if (++g_autopause > 14) { extern void menu_open_now(void); g_autopause = 0; menu_open_now(); }
    }
    if (g_redirect_at && cycles >= g_redirect_at) {
        si_inh[0] |= 0x02000000u;                                  /* B: back out of the scheme screen */
        if (++g_redirect_n >= 4) { extern void menu_open_page(int); g_redirect_at = 0; g_redirect_n = 0; menu_open_page(-1); }
    }
    if (g_pick_at && cycles >= g_pick_at) { si_inh[0] |= 0x01000000u; if (++g_pick_n >= 4) { g_pick_at = 0; g_pick_n = 0; } }
    if (g_autosave_down) { if (g_autosave_down <= 4) si_inh[0] |= 0x00040000u; g_autosave_down--; }   /* after the auto-save: Save -> Continue */
    {   /* the pause menu's selection, as the game will see it: a fresh pause starts on CONTINUE */
        static u64 last_seen; static int lr_was;
        if (g_pause_seen && g_pause_seen - last_seen > 6) g_psel = 0;
        last_seen = g_pause_seen;
        int b1 = (int)(si_inh[0] >> 16) & 0xFF, sx = (int)(si_inh[0] >> 8) & 0xFF;
        int lr = (b1 & 0x01) || sx < 128 - 50 ? 1 : (b1 & 0x02) || sx > 128 + 50 ? 2 : 0;
        if (lr && lr != lr_was) g_psel = lr == 2;
        lr_was = lr;
        static int ud_was; int sy = (int)si_inh[0] & 0xFF;          /* vertical lists: up / down, held at the ends */
        int ud = (b1 & 0x08) || sy > 128 + 50 ? 1 : (b1 & 0x04) || sy < 128 - 50 ? 2 : 0;
        if (ud && ud != ud_was) { g_lsel += ud == 2 ? 1 : -1; if (g_lsel < 0) g_lsel = 0; if (g_lsel > 3) g_lsel = 3; }
        ud_was = ud;
    }
    si_sr |= 0x20000000u;                                          /* RDST0 */
    si_comcsr |= 0x10000000u;                                      /* RDSTINT: the SI handler reads the pads */
    si_update_int();
}

/* ---------------- EXI ---------------- */
static u32 exi_csr[3], exi_mar[3], exi_len[3], exi_cr[3], exi_data[3];
static u32 exi_ipl_addr; static int exi_ipl_cmd;
static void exi_update_int(void)
{
    int on = 0;
    for (int i = 0; i < 3; i++) if (((exi_csr[i] & 8) && (exi_csr[i] & 4)) || ((exi_csr[i] & 2) && (exi_csr[i] & 1))) on = 1;
    pi_set(PI_EXI, on);
}
static u8 sram[64]; static char g_build[1024] = ".";
static u32 exi_ipl_off;
/* the IPL chip on EXI 0 device 1: the clock and SRAM are all the game asks it for */
static u8 exi_ipl_byte(u32 cmd, u32 off)
{
    u32 c = cmd & 0x7FFFFFFFu;
    if (c == 0x20000000u) { u32 t = (u32)(time(NULL) - 946684800); return off < 4 ? (u8)(t >> (8 * (3 - off))) : 0; }
    if (c == 0x20000100u || c == 0x20004000u) return off < 64 ? sram[off] : 0;
    return 0;
}
#include "memcard.inc"
static void exi_transfer(int ch)
{
    u32 cr = exi_cr[ch];
    int dev = (exi_csr[ch] >> 7) & 7;               /* chip select: 1 = dev0, 2 = dev1, 4 = dev2 */
    int len = ((cr >> 4) & 3) + 1, type = (cr >> 2) & 3;
    if (ch == 0 && dev == 1 && mc_on) {              /* the memory card */
        if (cr & 2) {
            u32 n = exi_len[ch], a = exi_mar[ch] & 0x01FFFFFFu; u8 *p = cpu.ram + a;
            if (a + n <= cpu.ram_size) { if (type == 0) for (u32 i = 0; i < n; i++) p[i] = mc_xfer(0xFF, 1); else for (u32 i = 0; i < n; i++) mc_xfer(p[i], 0); }
        } else {
            u32 v = 0;
            for (int i = 0; i < len; i++) { u8 o = mc_xfer((u8)(exi_data[ch] >> (24 - 8 * i)), type != 1); v |= (u32)o << (24 - 8 * i); }
            if (type != 1) exi_data[ch] = v;
        }
    } else if (cr & 2) {                             /* DMA */
        u32 n = exi_len[ch]; u8 *p = cpu.ram + (exi_mar[ch] & 0x01FFFFFFu); if (type == 0) watch_dma("EXI", exi_mar[ch] & 0x01FFFFFFu, n);
        if (ch == 0 && dev == 2 && type == 0) { for (u32 i = 0; i < n; i++) p[i] = exi_ipl_byte(exi_ipl_addr, exi_ipl_off++); }
        else if (type == 0) memset(p, 0, n);
    } else if (ch == 0 && dev == 2) {
        if (type == 1 && !exi_ipl_cmd) { exi_ipl_addr = exi_data[ch]; exi_ipl_off = 0; exi_ipl_cmd = 1; }
        else if (type == 0) { u32 v = 0; for (int i = 0; i < len; i++) v |= (u32)exi_ipl_byte(exi_ipl_addr, exi_ipl_off++) << (24 - 8 * i); exi_data[ch] = v; }
    } else if (type == 0) exi_data[ch] = 0xFFFFFFFFu;  /* nothing attached */
    exi_cr[ch] &= ~1u;
    exi_csr[ch] |= 8;                                /* TCINT */
    exi_update_int();
}

/* ---------------- DSP, ARAM, AI ---------------- */
static u16 dsp_csr = 0, dsp_mbox_to[2], dsp_mbox_from[2];
static u32 ar_mm, ar_ar, ar_cnt, aid_start, aid_ctrl, aid_left;
static u16 ar_size, ar_mode;
static u32 ai_cr, ai_vr, ai_it;
static void dsp_update_int(void)
{
    int on = ((dsp_csr & 0x0008) && (dsp_csr & 0x0010)) || ((dsp_csr & 0x0020) && (dsp_csr & 0x0040)) || ((dsp_csr & 0x0080) && (dsp_csr & 0x0100));
    pi_set(PI_DSP, on);
}
static void dsp_mail_from(u32 m) { dsp_mbox_from[0] = (u16)(m >> 16) | 0x8000; dsp_mbox_from[1] = (u16)m; dsp_csr |= 0x80; dsp_update_int(); }
#include "dsp_hle.inc"
static void aid_done(u64 a);
static int aid_running;
static void aid_start_block(void)
{
    if (!(aid_ctrl & 0x8000)) return;
    u32 blocks = aid_ctrl & 0x7FFF;                  /* 32-byte blocks */
    {   /* the DMA plays this buffer: big-endian stereo, right then left, at 32 kHz; hand it to the PC */
        static s16 out[2 * 4096]; u32 frames = blocks * 32 / 4; if (frames > 4096) frames = 4096;
        u32 a = aid_start & 0x01FFFFE0u;
        if (a + frames * 4 <= cpu.ram_size) {
            for (u32 i = 0; i < frames; i++) { const u8 *p = cpu.ram + a + 4 * i;
                out[2 * i + 1] = (s16)(p[0] << 8 | p[1]); out[2 * i] = (s16)(p[2] << 8 | p[3]); }
            {   /* the full-precision mix for this buffer (ax.c), when the AX mixer made it: 160 frames per 5 ms block */
                static float fl[2 * 4096]; extern int ax_float_out(u32, float *); u32 k = 0;
                for (; k + 160 <= frames && ax_float_out((a + 4 * k) & 0x01FFFFFFu, fl + 2 * k); k += 160) {}
                int full = k == frames && frames;
                { static int said[2]; if (!said[full]) { said[full] = 1; fprintf(stderr, "audio: %s (DMA %u frames)\n", full ? "full-precision mix" : "16-bit buffer", frames); } }
                if (full) plat_audio_f(fl, (int)frames); else plat_audio(out, (int)frames);
            }
            {   /* MOHF_WAVDUMP=file: the sound as played (32 kHz stereo, raw 16-bit little-endian), for checking it */
                static FILE *wf; static int t = -1; if (t < 0) { const char *e = getenv("MOHF_WAVDUMP"); t = e != NULL; if (t) wf = fopen(e, "wb"); }
                if (wf) fwrite(out, 4, frames, wf); }
            { static int lg = -1; if (lg < 0) lg = getenv("MOHF_AUDLOG") != NULL;
              if (lg) { int pk = 0; for (u32 i = 0; i < 2 * frames; i++) { int v = out[i] < 0 ? -out[i] : out[i]; if (v > pk) pk = v; }
                        fprintf(stderr, "aud %.3f %u %d\n", (double)cycles / CPU_HZ, frames, pk); } }
        }
    }
    aid_left = blocks;
    u64 bytes = (u64)blocks * 32, samples = bytes / 4;
    schedule(samples * CPU_HZ / 32000, aid_done, 0);
}
/* one DMA chain at a time, however often the game toggles the enable bit */
static void aid_done(u64 a) { (void)a; aid_left = 0; dsp_csr |= 0x0008; dsp_update_int(); aid_running = 0; if (aid_ctrl & 0x8000) { aid_running = 1; aid_start_block(); } }
static void ar_dma(void)
{
    u32 n = ar_cnt & 0x7FFFFFFFu, mm = ar_mm & 0x01FFFFFFu, ar = ar_ar & (ARAM_SIZE - 1);
    if (mm + n > cpu.ram_size || ar + n > ARAM_SIZE) host_fatal(&cpu, "ARAM DMA out of range %08x %08x %x", ar_mm, ar_ar, n);
    if (ar_cnt & 0x80000000u) { watch_dma("ARAM", mm, n); memcpy(cpu.ram + mm, aram + ar, n); } else memcpy(aram + ar, cpu.ram + mm, n);
    ar_cnt &= 0x80000000u; dsp_csr |= 0x0020; dsp_update_int();
}

/* ---------------- CP / PE ---------------- */
static u16 cp_regs[0x40], pe_ctrl, pe_token;
void gx_pe_finish(void) { pe_ctrl |= 8; pi_set(PI_PE_FINISH, (pe_ctrl & 2) != 0); }
void gx_pe_token(u16 t, int irq) { pe_token = t; if (irq) { pe_ctrl |= 4; pi_set(PI_PE_TOKEN, (pe_ctrl & 1) != 0); } }
/* the write-gather pipe's buffer: the generated code appends to it itself while a store fits (optimize_chunks.py) */
u8 mohf_wgp_buf[64]; int mohf_wgp_n;
#define wgp mohf_wgp_buf
#define wgp_n mohf_wgp_n
static void wgp_flush(void)
{
    /* the CPU FIFO: data lands in RAM at the write pointer (display lists are built this way); when the
     * graphics FIFO is the same memory (immediate mode), the GPU side consumes it */
    u32 wp = pi_fifo_wp & 0x03FFFFE0u, base = pi_fifo_base & 0x03FFFFE0u, end = pi_fifo_end & 0x03FFFFE0u;
    int in_fifo = base && end > base && wp >= base && wp < end + 32 && wp + 32 <= cpu.ram_size;
    if (in_fifo) memcpy(cpu.ram + wp, wgp, 32);
    /* the graphics processor reads the FIFO only while it is linked to the CPU's FIFO (CP control: read enable
     * and GP link); while the game builds a display list it isn't, and the bytes only go to memory */
    if ((cp_regs[1] & 0x11) == 0x11) gx_fifo_bytes(wgp, 32, &cpu);      /* times itself (gx_t_parse) when it parses */
    if (in_fifo) {
        wp += 32;
        if (wp > end) wp = base;
        pi_fifo_wp = (pi_fifo_wp & 0x04000000u) | wp;
    }
    wgp_n -= 32; if (wgp_n) memmove(wgp, wgp + 32, (size_t)wgp_n);
}
/* the game's stores to the write-gather pipe: whole big-endian words, flushed every 32 bytes */
static inline void wgp_write(u64 v, int size)
{
    u8 *d = wgp + wgp_n;
    switch (size) {
    case 4: { u32 x = __builtin_bswap32((u32)v); memcpy(d, &x, 4); break; }
    case 1: *d = (u8)v; break;
    case 2: { u16 x = __builtin_bswap16((u16)v); memcpy(d, &x, 2); break; }
    default: { u64 x = __builtin_bswap64(v); memcpy(d, &x, 8); break; }
    }
    wgp_n += size;
    if (wgp_n >= 32) wgp_flush();
}

/* the generated code's stores to 0xCC008xxx come here directly (optimize_chunks.py) */
void mohf_wgp_write(u64 v, int size) { wgp_write(v, size); }

/* ---------------- MMIO dispatch ---------------- */
static u64 mmio_read(CPUState *c, u32 ea, u8 size)
{
    (void)c;
    u32 a = ea & 0xFFFFFFFFu;
    u64 v = 0;
    if (a >= 0xE0000000u && a < 0xE0004000u) {      /* locked cache */
        u32 o = a - 0xE0000000u;
        for (int i = 0; i < size; i++) v = v << 8 | lcache[(o + i) & 0x3FFF];
        return v;
    }
    a &= 0x0FFFFFFFu;
    switch (a & 0xFFFFF000u) {
    case 0x0C000000: v = (a & 0xFFF) == 0 ? 0x0C : cp_regs[((a & 0xFF) >> 1) & 0x3F];   /* CP status: GP idle */
        if ((a & 0xFF) >= 0x20 && (a & 0xFF) < 0x40) {      /* fifo pointers: read ptr follows the write ptr */
            u32 r = (a & 0xFF);
            if (r == 0x38 || r == 0x3A) { u32 rp = pi_fifo_wp & 0x03FFFFE0u; v = r == 0x38 ? rp & 0xFFFF : rp >> 16; }
            if (r == 0x34 || r == 0x36) { u32 wp = pi_fifo_wp & 0x03FFFFE0u; v = r == 0x34 ? wp & 0xFFFF : wp >> 16; }
            if (r == 0x30 || r == 0x32) v = 0;                    /* read/write distance */
        }
        break;
    case 0x0C001000: if ((a & 0xFF) == 0x0A) v = pe_ctrl; else if ((a & 0xFF) == 0x0E) v = pe_token; break;
    case 0x0C002000: {
        u32 r = a & 0xFF;
        if (r >= 0x30 && r < 0x40) { u32 d = vi_di[(r - 0x30) >> 2]; v = size == 4 ? d : (r & 2) ? (d & 0xFFFF) : d >> 16; }
        else if (r == 0x2C) v = size == 4 ? (vi_line() << 16 | 1) : vi_line();    /* current line */
        else if (r == 0x2E) v = 1;
        else { v = vi_regs[r >> 1]; if (size == 4) v = v << 16 | vi_regs[(r >> 1) + 1]; }
        break; }
    case 0x0C003000:
        switch (a & 0xFF) {
        case 0x00: v = pi_cause | 0x10000u; break; case 0x04: v = pi_mask; break;   /* bit 16: the reset button is not pressed */
        case 0x0C: v = pi_fifo_base; break; case 0x10: v = pi_fifo_end; break; case 0x14: v = pi_fifo_wp; break;
        case 0x2C: v = 0x246500B1u; break;            /* Flipper revision */
        default: v = 0; }
        break;
    case 0x0C004000: v = 0; break;
    case 0x0C005000: {
        u32 r = a & 0xFF;
        switch (r) {
        case 0x00: v = dsp_mbox_to[0]; if (size == 4) v = v << 16 | dsp_mbox_to[1]; break;
        case 0x02: v = dsp_mbox_to[1]; break;
        case 0x04: v = dsp_mbox_from[0]; if (size == 4) { v = v << 16 | dsp_mbox_from[1]; dsp_mbox_from[0] &= 0x7FFF; } break;
        case 0x06: v = dsp_mbox_from[1]; dsp_mbox_from[0] &= 0x7FFF; dsp_hle_mail_read(); break;
        case 0x0A: v = dsp_csr; break;
        case 0x12: v = ar_size; break; case 0x16: v = ar_mode | 1; break; case 0x1A: v = 0; break;
        case 0x20: v = ar_mm >> 16; if (size == 4) v = ar_mm; break; case 0x22: v = ar_mm & 0xFFFF; break;
        case 0x24: v = ar_ar >> 16; if (size == 4) v = ar_ar; break; case 0x26: v = ar_ar & 0xFFFF; break;
        case 0x28: v = ar_cnt >> 16; if (size == 4) v = ar_cnt; break; case 0x2A: v = ar_cnt & 0xFFFF; break;
        case 0x30: v = aid_start >> 16; break; case 0x32: v = aid_start & 0xFFFF; break;
        case 0x36: v = aid_ctrl; break; case 0x3A: v = aid_left; break;
        default: v = 0; }
        break; }
    case 0x0C006000:
        if (a < 0x0C006400) {
            switch (a & 0x3F) { case 0x00: v = di_sr; break; case 0x04: v = di_cvr; break; case 0x08: v = di_cmd[0]; break;
            case 0x0C: v = di_cmd[1]; break; case 0x10: v = di_cmd[2]; break; case 0x14: v = di_mar; break; case 0x18: v = di_len; break;
            case 0x1C: v = di_cr; break; case 0x20: v = di_imm; break; case 0x24: v = di_cfg; break; }
        } else if (a < 0x0C006800) {
            u32 r = a & 0xFF;
            if (r == 4) pad_live();
            if (r < 0x30) { int ch = r / 12; int k = r % 12; v = k == 0 ? si_out[ch] : k == 4 ? si_inh[ch] : si_inl[ch]; if (k == 4) { si_sr &= ~(0x20000000u >> (8 * ch)); if (!(si_sr & 0x20202020u)) { si_comcsr &= ~0x10000000u; si_update_int(); } } }
            else if (r == 0x30) v = si_poll; else if (r == 0x34) v = si_comcsr; else if (r == 0x38) v = si_sr; else if (r == 0x3C) v = si_exilk;
            else if (r >= 0x80) { u32 o = r - 0x80; v = (u32)si_buf[o] << 24 | si_buf[o + 1] << 16 | si_buf[o + 2] << 8 | si_buf[o + 3]; }
        } else if (a < 0x0C006C00) {
            u32 r = a & 0xFF; int ch = r / 0x14, k = r % 0x14;
            /* the card has been in slot A since power-on: the EXI library's 300 ms insertion delay (it keeps the time of
             * the first look at 0x800030C0, in 100 ms units of the time base) has long passed */
            if (ch == 0 && k == 0 && mc_on && mem_read32(&cpu, 0x800030C0u) == 0) mem_write32(&cpu, 0x800030C0u, (u32)((s32)(cpu.timebase / 40500 / 100) + 1 - 10));
            if (ch < 3) { v = k == 0 ? (exi_csr[ch] | (ch == 0 && mc_on ? 0x1000u : 0)) : k == 4 ? exi_mar[ch] : k == 8 ? exi_len[ch] : k == 12 ? exi_cr[ch] : exi_data[ch]; }
            { static int lg = -1; if (lg < 0) lg = getenv("MOHF_CARDLOG2") != NULL; if (lg > 0 && ch < 1 && (k || lg++ < 40)) fprintf(stderr, "EXI%d R %d %08X  30C0=%08X  (%.3f s)\n", ch, k, (u32)v, mem_read32(&cpu, 0x800030C0u), cycles / (double)CPU_HZ); }
        } else {
            switch (a & 0x1F) { case 0x00: v = ai_cr; break; case 0x04: v = ai_vr; break;
            case 0x08: v = (u32)(cycles * 48000 / CPU_HZ); break; case 0x0C: v = ai_it; break; }
        }
        break;
    default: v = 0;
    }
    mmio_log("R", ea, v, size);
    return v;
}

static void mmio_write(CPUState *c, u32 ea, u64 v, u8 size)
{
    (void)c;
    u32 a = ea;
    /* the GX write-gather pipe and the locked cache are the hot paths: no slice break (a GX interrupt they raise
     * breaks the slice through pi_set) */
    if ((a & 0x0FFFF000u) == 0x0C008000u) { wgp_write(v, size); return; }
    if (a >= 0xE0000000u && a < 0xE0004000u) { u32 o = a - 0xE0000000u; for (int i = size - 1; i >= 0; i--) lcache[(o + (size - 1 - i)) & 0x3FFF] = (u8)(v >> (8 * i)); return; }
    g_slice_break = 1;
    a &= 0x0FFFFFFFu;
    mmio_log("W", ea, v, size);
    switch (a & 0xFFFFF000u) {
    case 0x0C000000: { u32 r = (a & 0xFF) >> 1; if (r < 0x40) { cp_regs[r] = (u16)v; if (size == 4 && r + 1 < 0x40) { cp_regs[r] = (u16)(v >> 16); cp_regs[r + 1] = (u16)v; } } break; }
    case 0x0C001000:
        if ((a & 0xFF) == 0x0A) { u16 w = (u16)v; pe_ctrl = (pe_ctrl & ~3u) | (w & 3); if (w & 4) pe_ctrl &= ~4u; if (w & 8) pe_ctrl &= ~8u;
            pi_set(PI_PE_TOKEN, (pe_ctrl & 4) && (pe_ctrl & 1)); pi_set(PI_PE_FINISH, (pe_ctrl & 8) && (pe_ctrl & 2)); }
        break;
    case 0x0C002000: {
        u32 r = a & 0xFF;
        if (r >= 0x30 && r < 0x40) {
            int i = (r - 0x30) >> 2;
            if (size == 4) vi_di[i] = (u32)v;
            else if (r & 2) vi_di[i] = (vi_di[i] & 0xFFFF0000u) | (u16)v;
            else vi_di[i] = (vi_di[i] & 0xFFFFu) | ((u32)(u16)v << 16);
            vi_update_int();
        } else if (size == 4) { vi_regs[r >> 1] = (u16)(v >> 16); vi_regs[(r >> 1) + 1] = (u16)v; } else vi_regs[r >> 1] = (u16)v;
        if (r >= 0x1C && r < 0x20 && g_gxr_on) { extern void gxt_commit(u32); gxt_commit(vi_xfb_addr()); }     /* top-field frame buffer set: that frame is done */
        break; }
    case 0x0C003000:
        switch (a & 0xFF) {
        case 0x00: pi_cause &= ~((u32)v & (PI_RSW | PI_ERR | PI_HSP)); break;
        case 0x04: pi_mask = (u32)v; break;
        case 0x0C: pi_fifo_base = (u32)v; break; case 0x10: pi_fifo_end = (u32)v; break; case 0x14: pi_fifo_wp = (u32)v; break;
        }
        break;
    case 0x0C005000: {
        u32 r = a & 0xFF;
        switch (r) {
        case 0x00: if (size == 4) { dsp_mbox_to[0] = (u16)(v >> 16); dsp_mbox_to[1] = (u16)v; dsp_hle_mail_to((u32)v); } else dsp_mbox_to[0] = (u16)v; break;
        case 0x02: dsp_mbox_to[1] = (u16)v; dsp_hle_mail_to((u32)dsp_mbox_to[0] << 16 | (u16)v); break;
        case 0x0A: { u16 w = (u16)v; int was_halted = dsp_csr & 0x0004;
            if (w & 0x0008) dsp_csr &= ~0x0008; if (w & 0x0020) dsp_csr &= ~0x0020; if (w & 0x0080) dsp_csr &= ~0x0080;
            dsp_csr = (dsp_csr & ~(0x0010 | 0x0040 | 0x0100 | 0x0004 | 0x0002)) | (w & (0x0010 | 0x0040 | 0x0100 | 0x0004 | 0x0002));
            if (w & 1) { dsp_hle_reset(); }
            else if (was_halted && !(w & 0x0004)) dsp_hle_unhalt();     /* the DSP starts running */
            dsp_update_int(); break; }
        case 0x12: ar_size = (u16)v; break; case 0x16: ar_mode = (u16)v; break;
        case 0x20: if (size == 4) ar_mm = (u32)v; else ar_mm = (ar_mm & 0xFFFF) | ((u32)v << 16); break;
        case 0x22: ar_mm = (ar_mm & 0xFFFF0000u) | (u16)v; break;
        case 0x24: if (size == 4) ar_ar = (u32)v; else ar_ar = (ar_ar & 0xFFFF) | ((u32)v << 16); break;
        case 0x26: ar_ar = (ar_ar & 0xFFFF0000u) | (u16)v; break;
        case 0x28: if (size == 4) { ar_cnt = (u32)v; ar_dma(); } else ar_cnt = (ar_cnt & 0xFFFF) | ((u32)v << 16); break;
        case 0x2A: ar_cnt = (ar_cnt & 0xFFFF0000u) | (u16)v; ar_dma(); break;
        case 0x30: aid_start = (aid_start & 0xFFFF) | ((u32)v << 16); break; case 0x32: aid_start = (aid_start & 0xFFFF0000u) | (u16)v; break;
        case 0x36: aid_ctrl = (u16)v; if ((aid_ctrl & 0x8000) && !aid_running) { aid_running = 1; aid_start_block(); } break;
        }
        break; }
    case 0x0C006000:
        if (a < 0x0C006400) {
            switch (a & 0x3F) {
            case 0x00: { u32 w = (u32)v; di_sr = (di_sr & ~0x2Au) | (w & 0x2A); if (w & 0x10) di_sr &= ~0x10u; if (w & 0x04) di_sr &= ~0x04u; if (w & 0x40) di_sr &= ~0x40u; di_update_int(); break; }
            case 0x04: { u32 w = (u32)v; di_cvr = (di_cvr & ~2u) | (w & 2); if (w & 4) di_cvr &= ~4u; di_update_int(); break; }
            case 0x08: di_cmd[0] = (u32)v; break; case 0x0C: di_cmd[1] = (u32)v; break; case 0x10: di_cmd[2] = (u32)v; break;
            case 0x14: di_mar = (u32)v; break; case 0x18: di_len = (u32)v; break;
            case 0x1C: di_cr = (u32)v; if (di_cr & 1) di_start(); break;
            case 0x20: di_imm = (u32)v; break; case 0x24: di_cfg = (u32)v; break;
            }
        } else if (a < 0x0C006800) {
            u32 r = a & 0xFF;
            if (r < 0x30) { int ch = r / 12, k = r % 12; if (k == 0) si_out[ch] = (u32)v; }
            else if (r == 0x30) si_poll = (u32)v;
            else if (r == 0x34) { u32 w = (u32)v; if (w & 0x80000000u) si_comcsr &= ~0x80000000u;
                si_comcsr = (si_comcsr & 0x90000000u) | (w & 0x6FFFFFFFu);    /* TCINT, RDSTINT are status */
                if (w & 1) schedule(CPU_HZ / 50000, si_done, 0); si_update_int(); }
            else if (r == 0x38) { si_sr &= ~((u32)v & 0x0F0F0F0Fu); }
            else if (r == 0x3C) si_exilk = (u32)v;
            else if (r >= 0x80) { u32 o = r - 0x80; for (int i = 0; i < size; i++) si_buf[o + i] = (u8)(v >> (8 * (size - 1 - i))); }
        } else if (a < 0x0C006C00) {
            u32 r = a & 0xFF; int ch = r / 0x14, k = r % 0x14;
            if (ch < 3) {
                { static int lg = -1; if (lg < 0) lg = getenv("MOHF_CARDLOG2") != NULL; if (lg > 0 && ch < 1) fprintf(stderr, "EXI%d W %d %08X  (%.3f s)\n", ch, k, (u32)v, cycles / (double)CPU_HZ); }
                if (k == 0) { u32 w = (u32)v; exi_csr[ch] = (exi_csr[ch] & 0x80Au & ~(w & 0x80Au)) | (w & ~0x80Au & 0x3FFFu);
                    if (((exi_csr[ch] >> 7) & 7) == 0) exi_ipl_cmd = 0;
                    if (ch == 0 && mc_on) { int cs = (exi_csr[0] >> 7) & 1; if (cs && !mc_cs) mc_select(); else if (!cs && mc_cs) mc_deselect(); mc_cs = cs; }
                    exi_update_int(); }
                else if (k == 4) exi_mar[ch] = (u32)v; else if (k == 8) exi_len[ch] = (u32)v;
                else if (k == 12) { exi_cr[ch] = (u32)v; if (v & 1) exi_transfer(ch); }
                else exi_data[ch] = (u32)v;
            }
        } else {
            switch (a & 0x1F) { case 0x00: { u32 w = (u32)v; ai_cr = w & ~0x28u; pi_set(PI_AI, 0); break; } case 0x04: ai_vr = (u32)v; break; case 0x0C: ai_it = (u32)v; break; }
        }
        break;
    }
}

/* ---------------- SPRs, cache ---------------- */
static u32 misc_spr[1024];
u32 host_misc_spr_read(u32 spr) { return misc_spr[spr & 1023]; }
void host_misc_spr_write(CPUState *c, u32 spr, u32 v)
{
    misc_spr[spr & 1023] = v;
    if (spr == 923 && (v & 2)) {                    /* locked-cache DMA */
        u32 u = misc_spr[922]; u32 mem = u & 0xFFFFFFE0u, lc = v & 0xFFFFFFE0u;
        u32 lines = ((u & 0x1F) << 2) | ((v >> 2) & 3); if (!lines) lines = 128;
        u8 *m = get_ram_ptr(c, mem, lines * 32, NULL);
        if (m) { if (v & 0x10) memcpy(lcache + (lc & 0x3FFF), m, lines * 32); else memcpy(m, lcache + (lc & 0x3FFF), lines * 32); }
        misc_spr[923] &= ~2u;
    }
}
void host_cache_op(CPUState *c, u32 xo, u32 ea) { (void)c; (void)xo; (void)ea; }
static void cache_control(CPUState *c, u8 op, u32 ea, u32 cia) { (void)c; (void)op; (void)ea; (void)cia; }
static u32 spr_read_cb(CPUState *c, u16 spr, u32 cia) { (void)cia; return host_spr_read(c, spr); }
static void spr_write_cb(CPUState *c, u16 spr, u32 v, u32 cia) { (void)cia; g_slice_break = 1; host_spr_write(c, spr, v); }

int host_covered(u32 pc)
{
    for (u32 i = 0; i < mod->num_code_ranges; i++) if (pc >= mod->code_ranges[i].start && pc < mod->code_ranges[i].end) return 1;
    return 0;
}

/* ---------------- boot ---------------- */
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void w32(u32 a, u32 v) { mem_write32(&cpu, a, v); }
static void load_dol(const char *path)
{
    FILE *f = fopen(path, "rb"); if (!f) host_fatal(&cpu, "no %s", path);
    u8 h[0x100]; if (fread(h, 1, 0x100, f) != 0x100) host_fatal(&cpu, "short dol");
    /* the DOL's bss range covers .sdata/.sdata2 too: clear it first, then load the sections */
    u32 bss = be32(h + 0xD8), bsz = be32(h + 0xDC);
    memset(cpu.ram + (bss & 0x01FFFFFFu), 0, bsz);
    for (int i = 0; i < 18; i++) {
        u32 off = be32(h + 4 * i), addr = be32(h + 0x48 + 4 * i), sz = be32(h + 0x90 + 4 * i);
        if (!sz) continue;
        fseek(f, off, SEEK_SET);
        if (fread(cpu.ram + (addr & 0x01FFFFFFu), 1, sz, f) != sz) host_fatal(&cpu, "dol section");
    }
    cpu.pc = be32(h + 0xE0);
    fclose(f);
}
static void boot(void)
{
    u8 hdr[0x440]; disc_read(0, sizeof hdr, hdr);
    memcpy(cpu.ram, hdr, 0x20);                     /* game id, maker, disc, version, magic */
    w32(0x80000020, 0x0D15EA5E); w32(0x80000024, 1);
    w32(0x80000028, 0x01800000); w32(0x8000002C, 0x00000003);
    w32(0x800000CC, 0);                             /* NTSC */
    w32(0x800000D0, ARAM_SIZE);
    w32(0x800000F0, 0x01800000);
    w32(0x800000F8, 162000000); w32(0x800000FC, 486000000);
    w32(0x80000300, 0x4C000064); w32(0x80000800, 0x4C000064); w32(0x80000C00, 0x4C000064);   /* rfi */
    /* the FST at the top of memory, as the apploader leaves it */
    u32 fst_off = be32(hdr + 0x424), fst_size = be32(hdr + 0x428), fst_max = be32(hdr + 0x42C);
    u32 fst_addr = (0x81800000u - fst_max) & ~31u;
    disc_read(fst_off, fst_size, cpu.ram + (fst_addr & 0x01FFFFFFu));
    w32(0x80000038, fst_addr); w32(0x8000003C, fst_max);
    w32(0x80000034, fst_addr);                      /* arena high */
    u64 t = (u64)(time(NULL) - 946684800) * TB_PER_SEC;
    w32(0x800030D8, (u32)(t >> 32)); w32(0x800030DC, (u32)t);
    cpu.timebase = t;
    cpu.msr = PPC_MSR_FP | PPC_MSR_IR | PPC_MSR_DR | PPC_MSR_ME | PPC_MSR_RI;
    cpu.hid2 = 0;
}

/* ---------------- frame dumps ---------------- */
#ifdef _WIN32
static void png_write(const char *path, const u8 *rgba, int w, int h) { (void)path; (void)rgba; (void)w; (void)h; }
#else
static void png_write(const char *path, const u8 *rgba, int w, int h)
{
    FILE *f = fopen(path, "wb"); if (!f) return;
    size_t rl = (size_t)w * 3 + 1; u8 *raw = malloc(rl * h);
    for (int y = 0; y < h; y++) { u8 *r = raw + rl * y; r[0] = 0; const u8 *s = rgba + (size_t)(h - 1 - y) * w * 4;
        for (int x = 0; x < w; x++) { r[1 + 3 * x] = s[4 * x]; r[2 + 3 * x] = s[4 * x + 1]; r[3 + 3 * x] = s[4 * x + 2]; } }
    uLongf zl = compressBound(rl * h); u8 *z = malloc(zl); compress(z, &zl, raw, rl * h);
    static const u8 sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 }; fwrite(sig, 1, 8, f);
    #define CHUNK(t, d, n) do { u8 hd[8]; u32 L = (u32)(n); hd[0] = L >> 24; hd[1] = L >> 16; hd[2] = L >> 8; hd[3] = L; memcpy(hd + 4, t, 4); fwrite(hd, 1, 8, f); \
        if (n) fwrite(d, 1, n, f); u32 c = crc32(0, hd + 4, 4); c = crc32(c, (const u8 *)(d), (uInt)(n)); u8 cc[4] = { c >> 24, c >> 16, c >> 8, c }; fwrite(cc, 1, 4, f); } while (0)
    u8 ih[13] = { w >> 24, w >> 16, w >> 8, w, h >> 24, h >> 16, h >> 8, h, 8, 2, 0, 0, 0 };
    CHUNK("IHDR", ih, 13); CHUNK("IDAT", z, zl); CHUNK("IEND", "", 0);
    fclose(f); free(raw); free(z);
}
#endif
int g_shots;                              /* F9 on Windows: save the next frames as BMPs (shots\) */
static void shot_bmp(int idx)
{
    static u8 buf[640 * 528 * 4]; gxr_read_xfb(buf);
    char p[96]; snprintf(p, sizeof p, "shots/shot_%03d_%07.2f.bmp", idx, cycles / (double)CPU_HZ);
    FILE *f = fopen(p, "wb"); if (!f) return;
    u32 W = 640, H = 528, sz = 54 + W * H * 3;
    u8 hd[54] = { 'B', 'M', (u8)sz, (u8)(sz >> 8), (u8)(sz >> 16), (u8)(sz >> 24), 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0,
                  (u8)W, (u8)(W >> 8), 0, 0, (u8)H, (u8)(H >> 8), 0, 0, 1, 0, 24, 0 };
    fwrite(hd, 1, 54, f);
    static u8 row[640 * 3];
    for (u32 y = 0; y < H; y++) { for (u32 x = 0; x < W; x++) { const u8 *q = buf + (y * W + x) * 4; row[3 * x] = q[2]; row[3 * x + 1] = q[1]; row[3 * x + 2] = q[0]; } fwrite(row, 1, W * 3, f); }
    fclose(f);
}
static u64 g_last_copy_cycles;
/* a frozen game (nothing drawn for 6 s): print where it is waiting, once, for the log */
static void freeze_report(void)
{
    static int done; if (done || cycles - g_last_copy_cycles < 6 * (u64)CPU_HZ) return; done = 1;
    fprintf(stderr, "FREEZE: nothing drawn for 6 s at %.2f s; pc %08X lr %08X; stack:", cycles / (double)CPU_HZ, cpu.pc, cpu.lr);
    u32 sp = cpu.gpr[1];
    for (int i = 0; i < 24 && sp >= 0x80000000u && sp < 0x81800000u; i++) { u32 next = mem_read32(&cpu, sp); u32 lr = mem_read32(&cpu, next + 4); fprintf(stderr, " %08X", lr); if (next <= sp) break; sp = next; }
    fprintf(stderr, "\nFREEZE: last DVD commands:");
    for (int i = 0; i < 16; i++) { int k = (di_hn + i) & 15; if (!di_hist_t[k]) continue; fprintf(stderr, "\n   %.2f s: %08X %08X %08X -> %08X", di_hist_t[k] / (double)CPU_HZ, di_hist[k][0], di_hist[k][1], di_hist[k][2], di_hist[k][3]); }
    fprintf(stderr, "\nFREEZE: recent pcs:"); for (int i = 0; i < 64; i++) fprintf(stderr, "%s%09llX", i % 8 ? " " : "\n   ", (unsigned long long)pc_hist[(pc_hi + i) & 63]);
    fprintf(stderr, "\n");
}
static void on_frame(int w, int h)
{
    static u64 n; n++;
    g_last_copy_cycles = cycles;
    { extern int menu_widescreen(void); extern int gxr_widescreen; gxr_widescreen = menu_widescreen(); }
    if (g_window) g_frame_ready = 1;      /* shown at the next field, evenly paced */
    { static int lg = -1; if (lg < 0) lg = getenv("MOHF_XFBLOG") != NULL; if (lg) fprintf(stderr, "   VI shows %08X at %.4f\n", vi_xfb_addr(), cycles / (double)CPU_HZ); }
    if (g_shots > 0) { static int idx; if (g_shots == 12) {
#ifdef _WIN32
        CreateDirectoryA("shots", NULL);
#endif
        } shot_bmp(idx++); g_shots--; }
    {   /* MOHF_DUMPAT="t1 t2 ...": -render frame dumps at those times instead (tests) */
        static int init; static double ts[256]; static int nts, its;
        if (!init) { init = 1; const char *e = getenv("MOHF_DUMPAT"); if (e) { const char *q = e; int u; while (nts < 256 && sscanf(q, "%lf%n", &ts[nts], &u) == 1) { nts++; q += u; } } }
        if (nts) { if (its >= nts || cycles < (u64)(ts[its] * CPU_HZ)) return; its++; goto dump; }
    }
    if (cycles < g_dump_from || (n % (u64)g_dump_every)) return;
    dump:
    (void)w; (void)h;
    { extern void menu_draw(void); menu_draw(); gxr_ov_into_frame(); }
    static u8 buf[640 * 528 * 4]; { static int xv = -1; if (xv < 0) xv = getenv("MOHF_DUMPXFB") != NULL; if (xv) gxr_read_xfb(buf); else gxr_read_efb(buf, 640, 528); }
    char p[64]; snprintf(p, sizeof p, "frame_%06.2f.png", cycles / (double)CPU_HZ); png_write(p, buf, 640, 528);
}

/* ---------------- write watch (debugging) ---------------- */
static u32 watch_lo, watch_hi;
static void watch_cb(u32 off, u32 size, void *user)
{
    (void)user;
    if (off + size > watch_lo && off < watch_hi)
        fprintf(stderr, "WATCH write %08X size %u at pc %08X lr %08X (%.4fs)\n", 0x80000000u + off, size, cpu.pc, cpu.lr, cycles / (double)CPU_HZ);
}
static void watch_dma(const char *who, u32 ram_off, u32 n)
{
    if (watch_hi && ram_off + n > watch_lo && ram_off < watch_hi) fprintf(stderr, "WATCH %s DMA %08X+%X\n", who, 0x80000000u + ram_off, n);
}
/* ---------------- run ---------------- */
static volatile int g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

/* an external interrupt or the decrementer is waiting for MSR[EE] (the generated code asks after mtmsr) */
int mohf_irq_pending(void) { int p = (pi_cause & pi_mask) || (dec_armed && (s32)dec_read(&cpu) < 0); if (p) g_slice_break = 1; return p; }
static void interrupts(void)
{
    if (!(cpu.msr & PPC_MSR_EE)) return;
    if (pi_cause & pi_mask) {
        pc_hist[pc_hi++ & 63] = 0x500000000ull | cpu.pc; ppc_take_exception(&cpu, 0, 0x500, cpu.pc, 0); cpu.exception = 0; return; }
    if (dec_armed && (s32)dec_read(&cpu) < 0) { dec_armed = 0; pc_hist[pc_hi++ & 63] = 0x900000000ull | cpu.pc; ppc_take_exception(&cpu, 0, 0x900, cpu.pc, 0); cpu.exception = 0; }
}

#include "savestate.inc"
static u64 ss_saves[16], ss_test_load; static int n_ss_saves, ss_next;

int main(int argc, char **argv)
{
#ifdef _WIN32
    {   /* started from Explorer or the launcher (no console, nothing catching its messages): keep them in native.log beside
           the program, so a problem can be looked at afterwards */
        HANDLE h = GetStdHandle(STD_ERROR_HANDLE); DWORD ft = h && h != INVALID_HANDLE_VALUE ? GetFileType(h) : FILE_TYPE_UNKNOWN;
        if (ft != FILE_TYPE_DISK && ft != FILE_TYPE_PIPE) {   /* a console window or nothing: to the file */
            char p[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
            while (n && p[n - 1] != '\\') n--; p[n] = 0; strncat(p, "native.log", MAX_PATH - n - 1);
            if (freopen(p, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
        }
    }
#endif
    const char *dol = "generated/main.dol", *isop = NULL; double secs = 30;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_verbose++;
        else if (!strcmp(argv[i], "-press")) g_press = 1;
        else if (!strcmp(argv[i], "-keys") && i + 1 < argc) parse_keys(argv[++i]);
        else if (!strcmp(argv[i], "-render")) g_render = 1;
        else if (!strcmp(argv[i], "-slices")) g_slice_prof = 1;
#ifdef __linux__
        else if (!strcmp(argv[i], "-prof") && i + 1 < argc) prof_start(atof(argv[++i]));
#endif
        else if (!strcmp(argv[i], "-dump") && i + 2 < argc) { g_dump_from = (u64)(atof(argv[i + 1]) * CPU_HZ); g_dump_every = atoi(argv[i + 2]); i += 2;
            g_render_from = g_dump_from > CPU_HZ ? g_dump_from - CPU_HZ : 0; }
        else if (!strcmp(argv[i], "-t") && i + 1 < argc) { secs = atof(argv[++i]); g_t_given = 1; }
        else if (!strcmp(argv[i], "-savestate") && i + 1 < argc) { if (n_ss_saves < 16) ss_saves[n_ss_saves++] = (u64)(atof(argv[i + 1]) * CPU_HZ); i++; }  /* headless tests: states 1, 2, ... */
        else if (!strcmp(argv[i], "-menu") && i + 1 < argc) g_menu_test = (u64)(atof(argv[++i]) * CPU_HZ);
        else if (!strcmp(argv[i], "-loadstate") && i + 1 < argc) ss_test_load = (u64)(atof(argv[++i]) * CPU_HZ);
        else if (!strcmp(argv[i], "-dol") && i + 1 < argc) dol = argv[++i];
        else if (!strcmp(argv[i], "-watch") && i + 2 < argc) { watch_lo = strtoul(argv[i + 1], 0, 16) & 0x01FFFFFFu; watch_hi = watch_lo + strtoul(argv[i + 2], 0, 16); i += 2; }
        else isop = argv[i];
    }
#ifdef _WIN32
    static char exedir[1024];
    if (!isop) { GetModuleFileNameA(NULL, exedir, sizeof exedir); char *sl = strrchr(exedir, '\\'); if (sl) *sl = 0; isop = exedir; }
#endif
    if (!isop) { fprintf(stderr, "usage: host [-v] [-t seconds] [-dol main.dol] <build folder, or extracted game folder with sys/ and files/>\n"); return 2; }
    /* a build folder (game/, module/) instead of the game folder: use its DOL, disc and module */
    static char gdir[1024], dolp[1024], modp[1024];
    {
        char t[1100]; snprintf(t, sizeof t, "%s/game/sys/boot.bin", isop);
        FILE *tf = fopen(t, "rb");
        if (tf) { fclose(tf); snprintf(g_build, sizeof g_build, "%s", isop); snprintf(gdir, sizeof gdir, "%s/game", isop); snprintf(dolp, sizeof dolp, "%s/game/sys/main.dol", isop);
            snprintf(modp, sizeof modp, "%s/module/gGMFE69_recomp.dll", isop); isop = gdir; if (!strcmp(dol, "generated/main.dol")) dol = dolp; }
    }
    disc_open(isop);
    if (getenv("MOHF_MMIOLOG")) mlog = fopen("mmio.log", "w");      /* debugging only: off in normal play */
    signal(SIGINT, on_sig);
#ifdef MOHF_NATIVE_DLL
    {   /* the game module the kit built (the same one ModernGekko runs) */
        if (!getenv("MOHF_MOUSE_DIRECT")) _putenv("MOHF_MOUSE_DIRECT=1");
        if (!getenv("MOHF_NATIVE_SCALE")) _putenv("MOHF_NATIVE_SCALE=3");
        HMODULE m = LoadLibraryA(modp[0] ? modp : "gGMFE69_recomp.dll");
        if (!m) { fprintf(stderr, "cannot load %s\n", modp); return 1; }
        const StaticRecompModuleDesc *(*get)(void) = (const StaticRecompModuleDesc *(*)(void))GetProcAddress(m, "staticrecomp_get_module");
        if (!get) { fprintf(stderr, "not a game module\n"); return 1; }
        mod = get();
    }
#else
#ifdef _WIN32
    {   /* the launcher's settings (launcher.ini, the Dolphin graphics ini for the aspect ratio), as it passes them */
        static char ini[1100], gfx[1100], e[64][160]; int ne = 0;
        snprintf(ini, sizeof ini, "%s\\..\\launcher.ini", isop); snprintf(gfx, sizeof gfx, "%s\\..\\user\\Config\\GFX.ini", isop);
        #define SETENV(fmt, ...) do { snprintf(e[ne], 160, fmt, __VA_ARGS__); _putenv(e[ne]); ne++; } while (0)
        SETENV("MOHF_LAUNCHER_INI=%s", ini); SETENV("MOHF_GFX_INI=%s", gfx);
        /* the HQ music (kit/module-src/mod/mohf_music.c): hqmusic\ beside the build, else the release's runtime\hqmusic */
        if (!getenv("MOHF_HQMUSIC_DIR")) {
            static char hq[1100]; const char *cand[2] = { "%s\\..\\hqmusic", "%s\\..\\..\\..\\runtime\\hqmusic" };   /* isop is the game\\ folder */
            for (int k = 0; k < 2; k++) { char t[1200]; snprintf(hq, sizeof hq, cand[k], isop); snprintf(t, sizeof t, "%s\\index.bin", hq);
                if (GetFileAttributesA(t) != INVALID_FILE_ATTRIBUTES) { static char ev[1200]; snprintf(ev, sizeof ev, "MOHF_HQMUSIC_DIR=%s", hq); _putenv(ev); break; } }
        }
        { extern int g_draw_dist; int dd = GetPrivateProfileIntA("Launcher", "DrawDistance", 200, ini); g_draw_dist = dd >= 100 && dd <= 400 ? dd : 200; }
        SETENV("MOHF_AUTOSAVE=%d", GetPrivateProfileIntA("Launcher", "AutoSave", 1, ini) ? 1 : 0);
        if (!getenv("MOHF_NATIVE_SCALE")) { int sc = GetPrivateProfileIntA("Launcher", "NativeScale", 3, ini); SETENV("MOHF_NATIVE_SCALE=%d", sc >= 1 && sc <= 6 ? sc : 3); }
        SETENV("MOHF_MOUSE_DIRECT=%d", GetPrivateProfileIntA("Launcher", "DirectMouse", 1, ini) ? 1 : 0);
        SETENV("MOHF_MOUSE_SENS=%.2f", GetPrivateProfileIntA("Launcher", "DirectSens", 4, ini) * 0.05);
        SETENV("MOHF_MOUSE_ZOOM=%.2f", GetPrivateProfileIntA("Launcher", "ZoomSens", 50, ini) / 100.0);
        if (GetPrivateProfileIntA("Launcher", "InvertX", 0, ini)) SETENV("%s", "MOHF_MOUSE_INVERT_X=1");
        if (GetPrivateProfileIntA("Launcher", "InvertY", 0, ini)) SETENV("%s", "MOHF_MOUSE_INVERT_Y=1");
        SETENV("MOHF_SKIP_INTRO=%d", GetPrivateProfileIntA("Launcher", "SkipIntro", 1, ini) ? 1 : 0);
        SETENV("MOHF_CROSSHAIR=%d", GetPrivateProfileIntA("Launcher", "Crosshair", 0, ini) ? 1 : 0);
        SETENV("MOHF_WHEEL_ZOOM=%d", GetPrivateProfileIntA("Launcher", "WheelZoom", 1, ini) ? 1 : 0);
        SETENV("MOHF_FRAMEPACE=%d", GetPrivateProfileIntA("Launcher", "FramePace", 1, ini) ? 1 : 0);
        /* uncapped frame rate in missions (kit/module-src/mod/mohf_frame.c, run on the game's own clock here: host_uncap_*) */
        if (!getenv("MOHF_UNCAP")) SETENV("MOHF_UNCAP=%d", GetPrivateProfileIntA("Launcher", "Uncapped", 0, ini) ? 1 : 0);
        if (!getenv("MOHF_MAX_FPS")) { int mf = GetPrivateProfileIntA("Launcher", "MaxFps", 0, ini); if (mf > 0) SETENV("MOHF_MAX_FPS=%d", mf); }
        if (!getenv("MOHF_UNCAP_OC")) SETENV("MOHF_UNCAP_OC=%d", GetPrivateProfileIntA("Launcher", "UncapOverclock", 1, ini) ? 3 : 1);
        SETENV("MOHF_FOV=%.2f", GetPrivateProfileIntA("Launcher", "Fov", 100, ini) / 100.0);
        { extern int g_volume; g_volume = GetPrivateProfileIntA("Launcher", "Volume", 70, ini); if (g_volume < 0 || g_volume > 100) g_volume = 70; g_ini_path = ini; }
        if (GetPrivateProfileIntA("Settings", "AspectRatio", 1, gfx) != 0) SETENV("%s", "MOHF_WIDESCREEN=1");
        if (!getenv("MOHF_NATIVE_SCALE")) SETENV("%s", "MOHF_NATIVE_SCALE=3");
        #undef SETENV
    }
#endif
    mod = staticrecomp_get_module();
#endif
    /* uncapped frame rate: the kit's code steps and caps frames by the game's own clock here (host_uncap_wait) */
#ifdef _WIN32
    _putenv("MOHF_UNCAP_EMU=1");
#else
    setenv("MOHF_UNCAP_EMU", "1", 1);
#endif
    { const char *e = getenv("MOHF_UNCAP_OC"); g_oc = e ? atoi(e) : 1; if (g_oc < 1) g_oc = 1; if (g_oc > 4) g_oc = 4; }
    /* Real clock (window mode): the game's time is the PC's time. After every slice the clock is moved up to the PC's
       clock when it is behind, so the display, sound and timers run on real time and a busy stretch (a heavy frame, a
       slow PC) doesn't slow the game down; idle time is still slept away at the next event. Headless test runs keep the instruction
       count (repeatable). MOHF_REALCLOCK=0: the instruction count in window mode too. */
    { const char *e = getenv("MOHF_REALCLOCK"); g_realclock = !(e && e[0] == '0'); }
    { const char *e = getenv("MOHF_RCSTEP"); g_rc_step = !(e && e[0] == '0'); }
    { const char *e = getenv("MOHF_RCRATIO"); if (e && e[0]) g_rc_ratio = atoi(e); }
    /* (Charging code 1/16 everywhere let the game's CPU outrun its disc and sound hardware 16 to 1: the sound code then
       read banks that weren't in place yet and spun on them for seconds, freezing the game every half minute or so.
       The CPU keeps the console's speed outside uncapped mission frames.) */
    if (!cpu_init(&cpu)) return 1;
    aram = calloc(1, ARAM_SIZE);
    cpu.external_read = mmio_read; cpu.external_write = mmio_write;
    cpu.instruction_fallback = host_instruction_fallback;
    cpu.spr_read = spr_read_cb; cpu.spr_write = spr_write_cb; cpu.cache_control = cache_control;
    /* lazy FP on (the default): an FPU instruction with MSR[FP] off raises FP unavailable, and the GameCube OS
     * saves the last owner's FP registers and loads the current thread's then. Off, FP registers leaked between
     * threads and interrupt handlers (random NaNs in game physics: the MG turret freeze, collision crashes). */
    if (getenv("MOHF_GXTIME")) gx_timing = 1;
    ppc_lazy_fp_set_enabled(getenv("MOHF_LAZYFP") == NULL || getenv("MOHF_LAZYFP")[0] != '0');
#ifdef _WIN32
    g_window = 1; gx_timing = 1; g_render = 1; g_dump_every = 1 << 30; g_dump_from = ~0ull;
#else
    if (getenv("MOHF_WINDOW")) { g_window = 1; gx_timing = 1; g_render = 1; }   /* Linux tests of window-mode timing (Xvfb) */
#endif
    if (g_render) {
        void *(*gp)(const char *) = plat_init(1280, 960, !g_window);
        if (!gp || !gxr_init(gp, cpu.ram, cpu.ram_size)) { fprintf(stderr, "no renderer\n"); return 1; }
        g_gxr_on = 1; gxr_on_frame = on_frame;
        /* GL on its own thread (MOHF_GLTHREAD=0 turns it off) */
        { extern int glq_start(void); const char *e = getenv("MOHF_GLTHREAD"); if (!(e && e[0] == '0') && !glq_start()) fprintf(stderr, "GL thread: not started\n"); }
    }
    { void ax_init(u8 *, u32); ax_init(aram, ARAM_SIZE); }
    sram_load(g_build);
    { const char *e = getenv("MOHF_CARD"); if (!(e && e[0] == '0')) mc_load(g_build); }
    load_dol(dol);
    boot();
    if (watch_hi) { extern void ppc_set_mem_write_journal(PPCMemWriteJournal, void *); ppc_set_mem_write_journal(watch_cb, NULL); }
    di_cvr = 0;                                      /* lid closed */
    dsp_csr = 0;
    schedule(CPU_HZ / 1000, vi_retrace, 0);
    fprintf(stderr, "entry %08X, %u code ranges, running %.0f emulated seconds\n", cpu.pc, mod->num_code_ranges, secs);
    u64 limit = (u64)(secs * CPU_HZ), native = 0, interp = 0, next_sample = 0, next_beat = CPU_HZ;
    static u32 samples[65536]; u32 n_samples = 0;
    clock_t t0 = clock();
    g_rt_start = g_window ? plat_time() : 0;
    if (g_window && !g_t_given) limit = ~0ull;     /* a window runs until closed, unless -t was given (tests) */
    while (cycles < limit && !g_stop && !g_quit) {
        run_events();
        if (mc_dirty && cycles - mc_last_write > CPU_HZ / 2) mc_export();
        if (ss_next < n_ss_saves && cycles >= ss_saves[ss_next]) { g_state_slot = ss_next + 1; ss_next++; g_state_req = 1; }
        if (ss_test_load && cycles >= ss_test_load) { ss_test_load = 0; g_state_req = 2; }
        if (g_state_req) state_requests();
        if (g_menu_test && cycles >= g_menu_test) { extern void menu_open_now(void); g_menu_test = 0; menu_open_now(); }
        {   /* MOHF_RAMDUMP="t1 t2 ...": main RAM to ram_<t>.bin at those times (debugging: finding game variables) */
            static const char *rd = (const char *)1; static double rdt[16]; static int rdn, rdi;
            if (rd == (const char *)1) { rd = getenv("MOHF_RAMDUMP"); if (rd) { char *e; const char *q = rd; while (rdn < 16) { double v = strtod(q, &e); if (e == q) break; rdt[rdn++] = v; q = e; } } }
            if (rdi < rdn && cycles >= (u64)(rdt[rdi] * CPU_HZ)) { char p[64]; snprintf(p, sizeof p, "ram_%.2f.bin", rdt[rdi]); FILE *f = fopen(p, "wb"); if (f) { fwrite(cpu.ram, 1, cpu.ram_size, f); fclose(f); } rdi++; }
        }
        interrupts();
        cpu.exception = 0;
        u32 pc = cpu.pc;
        pc_hist[pc_hi++ & 63] = pc;
        if (cycles >= next_sample) { next_sample = cycles + CPU_HZ / 2000; samples[n_samples++ % 65536] = pc; }
        gxr_skip = cycles < g_render_from;
        if (cycles >= next_beat) { next_beat = cycles - cycles % CPU_HZ + CPU_HZ; if (getenv("MOHF_PLAYLOG")) fprintf(stderr, "gameplay %d ", host_in_gameplay()); fprintf(stderr, "[%5.1fs] pc %08X lr %08X r3 %08X r4 %08X r27 %08X r29 %08X r31 %08X r2 %08X r13 %08X f30 %g f31 %g ", cycles / (double)CPU_HZ, pc, cpu.lr, cpu.gpr[3], cpu.gpr[4], cpu.gpr[27], cpu.gpr[29], cpu.gpr[31], cpu.gpr[2], cpu.gpr[13], cpu.fpr[30], cpu.fpr[31]); gx_report(stderr); }
        /* run the game until the next hardware event is due (at most 40 us): the generated code counts its
         * cycles down from this budget and returns once it is spent */
        s64 budget = (s64)(next_event_time() - cycles);
        if (budget > 20000) budget = 20000; if (budget < 200) budget = 200;
        uncap_oc_update(); if (g_oc_on) budget *= g_oc;      /* the faster CPU gets as many more cycles before the event */
        cpu.downcount = budget;
        g_slice_break = 0;
        if ((cpu.msr & PPC_MSR_IR) && mod->dispatch(&cpu, pc)) {
            /* the generated code returns to us on every call or return that leaves its chunk, so keep
             * dispatching here until the budget is spent, rather than going round the whole loop each time.
             * Anything that may need the outer loop (an MMIO write, a new event, an MSR change, an exception)
             * ends the slice. */
            u32 msr0 = cpu.msr; s64 last = budget;
            for (;;) {
                native++;
                if (g_slice_prof) { u32 h = (cpu.pc >> 2) & 4095; sp_pc[h] = cpu.pc; sp_n[h]++; sp_used[h] += (u64)(last - cpu.downcount); sp_start[h] = pc; }
                s64 used = last - cpu.downcount; if (used < 1) used = 1;
                advance((u64)used); last = cpu.downcount;
                /* the real clock: catch up with the PC's. Reading the PC's clock (QueryPerformanceCounter) on every
                   dispatch - a few million times a second - cost several percent of the game thread, so look at most once
                   every 10 us of game time */
                /* The catch-up stops at the next hardware event, so every event still happens at its own time, with the
                   game running in between; the rest is caught up at the next look. It used to jump past events: the
                   event then ran late, and the audio DMA (which starts its next block from when it ran) lost that time
                   on every catch-up. In missions that was a large share of the sound (the queue to the sound card ran
                   dry many times a second: the "fried" crackle). It also waits while the game has interrupts off (in an
                   interrupt handler, such as the sound one setting up the next audio block). MOHF_RCSTEP=0: the old jump. */
                if (g_realclock && g_window && cycles >= g_turbo_until && cycles - g_rc_last >= CPU_HZ / 100000 && (!g_rc_step || (cpu.msr & 0x8000))) {
                    u64 ran = cycles - g_rc_last;           /* the game's own cycles since the last look */
                    g_rc_last = cycles;
                    double now = plat_time() - g_rt_start;
                    u64 rc = now > 0 ? (u64)(now * CPU_HZ) : 0;
                    if (rc > cycles) {
                        u64 d = rc - cycles;
                        if (d > CPU_HZ / 4) { g_rt_start += (double)(d - CPU_HZ / 100) / CPU_HZ; d = CPU_HZ / 100; }   /* a stall (loading): go on from here */
                        if (g_rc_step) { u64 ne = next_hw_event(); if (ne <= cycles) break; if (d > ne - cycles) d = ne - cycles; }
                        /* When the PC is behind (busy frames), time used to jump ahead without the game running: the game's
                           sound thread, which mixes the music and most sounds itself, then missed its 5 ms deadline and
                           whole blocks of the mix came out silent or repeated (a 100 Hz crackle in missions; AX replays the
                           last buffer when the frame's work isn't done). So the game's time may pass at most one cycle per
                           instruction the game has run (MOHF_RCRATIO cycles per instruction, default 1; the GameCube's CPU does
                           about that). Time spent idle counts as run, so an idle game still follows the PC's clock; a busy
                           game that the PC can't run fast enough slows a little instead (the uncapped 60 Hz fallback in
                           vi_field may step in). MOHF_RCRATIO=0: no limit (the old behaviour). */
                        if (g_rc_ratio) { u64 instr = ran * (u64)(g_oc_on ? g_oc : 1), lim = instr * (u64)g_rc_ratio > ran ? instr * (u64)g_rc_ratio - ran : 0; if (d > lim) d = lim; }
                        int on = g_oc_on; g_oc_on = 0; advance(d); g_oc_on = on; g_rc_last += d;   /* (the jump isn't the game's own running) */
                        if (next_event_time() <= cycles) break;     /* something came due: back to the event loop */
                    }
                }
                if (cpu.downcount <= 0 || g_slice_break || cpu.msr != msr0 || cpu.exception) break;
                pc = cpu.pc;
                if (!mod->dispatch(&cpu, pc)) break;
            }
            pc_hist[pc_hi++ & 63] = 0x100000000ull | cpu.pc;      /* where the slice ended */
        } else {
            static int il = -1; if (il < 0) il = getenv("MOHF_INTERPLOG") != NULL;
            if (il) { static u32 ipc[4096], icnt[4096], imsr[4096]; static u64 tot; u32 h = (pc >> 2) & 4095; ipc[h] = pc; icnt[h]++; imsr[h] = cpu.msr;
                      if (++tot % 3000 == 0) { fprintf(stderr, "interp top:"); for (int k = 0; k < 12; k++) { u32 b = 0; for (u32 j = 1; j < 4096; j++) if (icnt[j] > icnt[b]) b = j; if (!icnt[b]) break; fprintf(stderr, " %08X x%u msr %X;", ipc[b], icnt[b], imsr[b]); icnt[b] = 0; } fprintf(stderr, "\n"); } }
            int n = interp_run(&cpu, 200, mod); interp += n; advance((u64)n * 2);
        }
    }
    if (mc_dirty) mc_export();                       /* a save still waiting to be written */
    if (getenv("MOHF_ENDLOG")) { fprintf(stderr, "events:"); for (int i = 0; i < 64; i++) if (evs[i].used) fprintf(stderr, " [%d %p %.4f]", i, (void *)evs[i].fn, evs[i].when / (double)CPU_HZ); fprintf(stderr, "\nnow %.4f msr %08X pi %08X/%08X cp1 %04X\n", cycles / (double)CPU_HZ, cpu.msr, pi_cause, pi_mask, cp_regs[1]); }
    if (getenv("MOHF_ENDLOG")) { u32 sp = cpu.gpr[1]; fprintf(stderr, "stack:"); for (int i = 0; i < 24 && sp >= 0x80000000u && sp < 0x81800000u; i++) { u32 nx = mem_read32(&cpu, sp); fprintf(stderr, " %08X", mem_read32(&cpu, nx + 4)); if (nx <= sp) break; sp = nx; } fprintf(stderr, "\n"); }
    if (getenv("MOHF_ENDLOG")) fprintf(stderr, "end: msr %08X pi_cause %08X pi_mask %08X exi0 %08X srr0 %08X os mask C4 %08X C8 %08X\n", cpu.msr, pi_cause, pi_mask, exi_csr[0], cpu.srr0, mem_read32(&cpu, 0x800000C4u), mem_read32(&cpu, 0x800000C8u));
    slice_report();
#ifdef __linux__
    prof_dump();
#endif
    double host = (double)(clock() - t0) / CLOCKS_PER_SEC;
    fprintf(stderr, "stopped at %.2f emulated s (%.2f host s), pc=%08X lr=%08X, %llu native slices, %llu interpreted, vi frames %llu, gx: ",
            cycles / (double)CPU_HZ, host, cpu.pc, cpu.lr, (unsigned long long)native, (unsigned long long)interp, (unsigned long long)vi_frame);
    gx_report(stderr);
    { extern double gx_t_parse; extern double gxt_busy(void); if (getenv("MOHF_GXTIME")) fprintf(stderr, "gx: game thread %.3f s, gx thread %.3f s\n", gx_t_parse, gxt_busy()); }
    if (g_render) { extern void gxt_sync(void); gxt_sync(); char st[256]; gxr_stats(st, sizeof st); fprintf(stderr, "%s\n", st); }
    { extern u64 host_counts[16]; fprintf(stderr, "counts:"); for (int i = 0; i < 8; i++) fprintf(stderr, " %llu", (unsigned long long)host_counts[i]); fprintf(stderr, "\n"); }
    if (mlog) fclose(mlog);
    FILE *sf = getenv("MOHF_SAMPLES") ? fopen("samples.txt", "w") : NULL;
    if (sf) { for (u32 i = 0; i < n_samples && i < 65536; i++) fprintf(sf, "%08X\n", samples[i]); fclose(sf); }
    return 0;
}

/* ---------------- hooks from native/inject_native.txt ---------------- */
/* text the game draws: printed once each time it changes */
/* The memory card "please wait" screens (checking the card at boot, auto-loading, saving, formatting) are shown
 * for a fixed time; the card itself is instant here. While one of them is drawn the game runs unthrottled and the
 * message is hidden, so they pass in a fraction of a second. */
static int is_card_wait_text(const char *s)
{
    static const char *const w[] = { "Checking for Memory Card", "Auto-loading, do not touch", "Saving ", "Formatting Memory Card",
                                     "Formatting the Memory Card", "Please do not touch", "Card or POWER Button", "Memory Card or POWER" };
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) if (!strncmp(s, w[i], strlen(w[i]))) return 1;
    return 0;
}
/* the culling frustum (see inject_native.txt): camera +36 near, +40 far, +44 / +48 horizontal / vertical half-angle tangents */
int g_draw_dist = 200;                                /* percent of the game's far culling distance */
static u32 cull_s40, cull_s44, cull_s48, cull_on;
static float f_of(u32 u) { float f; memcpy(&f, &u, 4); return f; } static u32 u_of(float f) { u32 u; memcpy(&u, &f, 4); return u; }
void host_cull_begin(CPUState *c, u32 cam)
{
    extern int menu_widescreen(void);
    cull_s40 = mem_read32(c, cam + 40); cull_s44 = mem_read32(c, cam + 44); cull_s48 = mem_read32(c, cam + 48); cull_on = 1;
    float side = menu_widescreen() ? 1.25f : 1.10f, fr = f_of(cull_s40) * (g_draw_dist / 100.0f);
    if (fr > 990.0f) fr = f_of(cull_s40) > 990.0f ? f_of(cull_s40) : 990.0f;   /* the picture's own far clip is 1000 */
    mem_write32(c, cam + 44, u_of(f_of(cull_s44) * side)); mem_write32(c, cam + 48, u_of(f_of(cull_s48) * 1.10f));
    if (g_draw_dist != 100) mem_write32(c, cam + 40, u_of(fr));
}
void host_cull_end(CPUState *c, u32 cam)
{
    if (!cull_on) return; cull_on = 0;
    mem_write32(c, cam + 40, cull_s40); mem_write32(c, cam + 44, cull_s44); mem_write32(c, cam + 48, cull_s48);
}
int host_text(CPUState *c, u32 p)                    /* CFont::DrawText(Centered); 1 = don't draw it */
{
    char s[128]; int i = 0;
    for (; i < 127; i++) { u8 ch = mem_read8(c, p + i); if (!ch) break; s[i] = (char)ch; }
    s[i] = 0;
    int wait = is_card_wait_text(s);
    {   /* short texts (the prompts' labels: SELECT, GO BACK...) and where they are, for the mouse (host_menu_hit) */
        extern void host_note_text(const char *, float, float, int); if (i > 0 && i < 24) host_note_text(s, (float)c->fpr[1], (float)c->fpr[2], i);
    }
    /* the pause menu's two items, CONTINUE and QUIT, are drawn as text: their places, for the mouse */
    if (!strcmp(s, "QUIT") || !strcmp(s, "CONTINUE")) {
        int k = s[0] == 'Q'; if (k) g_pause_seen = vi_frame;
        g_pitem[k][0] = (float)c->fpr[1]; g_pitem[k][1] = (float)c->fpr[2]; g_pitem[k][2] = 16.f * (float)i; g_pitem[k][3] = 24;
    }
    /* the end-of-level list (Save / Continue / Replay Level / Return to War Room), top to bottom */
    if (g_ui_screen == 15) {
        static const char *const L[4] = { "Save", "Continue", "Replay Level", "Return to War Room" };
        for (int k = 0; k < 4; k++) if (!strcmp(s, L[k])) { g_litem[k][0] = (float)c->fpr[1]; g_litem[k][1] = (float)c->fpr[2]; g_litem[k][2] = 13.f * (float)i; g_litem[k][3] = 30; g_list_seen = vi_frame; }
    }
    if (wait) g_turbo_until = cycles + CPU_HZ / 5;
    if (g_window) return wait;
    for (int k = 0; k < i; k++) if ((u8)s[k] < 32 || (u8)s[k] >= 127) s[k] = '.';
    static char last[64][128]; static int n;
    for (int k = 0; k < 64; k++) if (!strcmp(last[k], s)) return 0;
    snprintf(last[n++ & 63], 128, "%s", s);
    fprintf(stderr, "TEXT [%6.2fs] %s\n", cycles / (double)CPU_HZ, s);
    return 0;
}
/* a field's present, run on the GX thread (or here when it is off): the latest committed frame with the settings
 * screen over it */
/* Uncapped (kit/module-src/mod/mohf_frame.c): the frame-cap wait at the end of a frame. The game's clock runs ahead of
   the PC's in a burst between fields otherwise; sleep while it is ahead, so frames come out evenly in real time. */
void host_uncap_wait(void)
{
    if (!g_window || cycles < g_turbo_until) return;
    double emu = cycles / (double)CPU_HZ, real = plat_time() - g_rt_start;
    if (emu > real + 0.0005) { double ts = plat_time(); plat_sleep(emu - real); g_t_sleep += plat_time() - ts; }
}
/* Uncapped: the game just copied a finished frame out (gxthread.c, at the copy): show it now, at its time on the PC
   clock (the render thread holds it until then), instead of waiting for the next field. */
char g_uncap_shot[300];
void host_uncap_frame(void)
{
    extern int mohf_uncap_active(void);
    if (!g_window || !mohf_uncap_active() || cycles < g_turbo_until) return;
    double at = g_rt_start + cycles / (double)CPU_HZ + 0.005, now = plat_time();
    if (at < g_uncap_at) at = g_uncap_at;
    if (at > now + 0.05) at = now + 0.005;         /* the clock moved (a stall, a clock reset): don't hold frames back */
    g_uncap_at = at; g_uncap_field = vi_frame;
    int ww, wh; plat_window_size(&ww, &wh);
    extern void gxt_present(int, int, int, u32, double, const char *);
    gxt_present(ww, wh, 0, 0xFFFFFFFFu, at, g_uncap_shot[0] ? g_uncap_shot : NULL); g_uncap_shot[0] = 0;
}
void gxt_present_job(int ww, int wh, int skip, u32 xfb, double at, const char *shot)
{
    static char pending[300];                      /* a picture asked for on a field that showed nothing: the next one */
    if (shot) snprintf(pending, sizeof pending, "%s", shot);
    if (skip) g_frame_ready = 0;
    if (!g_frame_ready) return;
    g_frame_ready = 0;
    extern void menu_draw(void); menu_draw();
    if (pending[0]) { extern char gxr_capture_path[300]; snprintf(gxr_capture_path, sizeof gxr_capture_path, "%s", pending); pending[0] = 0; }
    extern int menu_widescreen(void); extern int gxr_widescreen; gxr_widescreen = menu_widescreen();
    gxr_present(xfb, ww, wh, gxr_widescreen);
    extern int glq_active(void); extern void glq_present_at(double); if (glq_active()) glq_present_at(at); else plat_present();
    g_presents++;
}
/* in gameplay (not a menu, not paused): the player object updated within the last few frames */
static u64 g_player_frame;
static int g_in_level;              /* the player has updated since the last front-end screen was loaded */
void host_player_tick(void) { g_player_frame = vi_frame; if (!g_in_level) { extern volatile int mohf_ws_off; g_in_level = 1; mohf_ws_off = 0; } }
/* where the "PC SETTINGS" hint shows: 1 the pause menu (its items are drawn as text), 2 the main menu */
int host_hint_where(void)
{
    if (vi_frame - g_pause_seen < 6) return 1;
    if (g_ui_screen == 0 && (!g_player_frame || vi_frame - g_player_frame > 120)) return 2;
    return 0;
}
/* ---------------- the mouse in the game's own menus (input_win32.c) ----------------
 * host_menu_hit(): what is under the cursor, in the game's 640x480 picture as shown:
 *   0 / 1     the pause menu's CONTINUE / QUIT (the selected one is tracked from the pad: left = CONTINUE, right = QUIT)
 *   10..12    the main menu's sign: its left arrow, the sign, its right arrow
 *   20..      the end-of-level list's items
 *   40 + PK_A..PK_Y   a button prompt (its picture or its label): that button
 *   50..53    the D-pad prompt: up, down, left, right (its label: the "next" way)
 *   100 + i   item i of the screen's menu (the desk screens: the tables below; selection from the game's UIS control)
 * host_menu_sel(): the selected item of the same list; host_menu_count(): how many; host_menu_axis(): 0 the D-pad's
 * left/right browses this screen, 1 up/down (from the lit arrows the game draws on its D-pad prompt). */
static u32 g_uis;
static int ram_ok(u32 a) { return a >= 0x80000000u && a - 0x80000000u < cpu.ram_size - 0x100; }
static u32 uis_ctrl(void)      /* the screen's control (a node of the screen's data): at UIS+0x1114 or, once the screen has had input, +0x1118 */
{
    if (!ram_ok(g_uis)) return 0;
    for (u32 o = 0x1110; o <= 0x1120; o += 4) { u32 c = mem_read32(&cpu, g_uis + o); if (ram_ok(c) && mem_read32(&cpu, c) == 1 && mem_read32(&cpu, c + 4) == 1) return c; }
    return 0;
}
static int uis_sel(void) { u32 c = uis_ctrl(); return c ? (int)mem_read32(&cpu, c + 0x74) : -1; }
/* the desk screens' items: where each is in the 4:3 picture (first match wins: smaller ones first) */
typedef struct { int screen, item; short x0, y0, x1, y1; } MenuSpot;
static const MenuSpot spots[] = {
    /* 0: the main menu's desk (0 Options, 1 Multiplayer, 2 Play, 3 Next Mission, 4 Personal Records, 5 Credits) */
    { 0, 3, 335, 118, 492, 198 },     /* the pistol */
    { 0, 1, 0, 45, 168, 150 },        /* the toy soldiers */
    { 0, 0, 0, 150, 150, 294 },       /* the headphones */
    { 0, 2, 152, 140, 402, 270 },     /* the envelope */
    { 0, 4, 372, 0, 612, 150 },       /* the medal case */
    { 0, 5, 518, 112, 640, 282 },     /* the film reel */
    /* 1: Options, the radio desk (0 Passwords, 1 Bonus, 2 Controller, 3 Audio, 4 Difficulty, 5 Subtitles) */
    { 1, 1, 80, 318, 152, 372 },      /* the card in front of the coding machine */
    { 1, 4, 370, 334, 552, 412 },     /* the notebook */
    { 1, 5, 428, 262, 582, 358 },     /* the right-hand radio */
    { 1, 2, 160, 262, 302, 342 },     /* the radio with the screen */
    { 1, 3, 280, 200, 466, 280 },     /* the wide radio */
    { 1, 0, 4, 168, 158, 372 },       /* the coding machine */
    /* 3: Personal Records has no spots: root +0x74 does not track its selection (see HANDOFF) */
};
#define N_SPOTS ((int)(sizeof spots / sizeof spots[0]))
static int spots_screen(void) { for (int i = 0; i < N_SPOTS; i++) if (spots[i].screen == g_ui_screen) return 1; return 0; }
int host_in_level(void) { return g_in_level; }
/* the prompts' labels drawn lately (host_text) */
typedef struct { float x, y, w; char s[24]; u64 f; } NoteText;
static NoteText g_nt[48];
void host_note_text(const char *s, float x, float y, int len)
{
    int k = -1, old = 0;
    for (int i = 0; i < 48; i++) { if (g_nt[i].f && g_nt[i].x == x && g_nt[i].y == y && !strcmp(g_nt[i].s, s)) { k = i; break; } if (g_nt[i].f < g_nt[old].f) old = i; }
    if (k < 0) { k = old; snprintf(g_nt[k].s, sizeof g_nt[k].s, "%s", s); g_nt[k].x = x; g_nt[k].y = y; g_nt[k].w = 7.2f * len; }
    g_nt[k].f = vi_frame;
}
static int menu_axis = 0;
int host_menu_axis(void) { return menu_axis; }
int host_menu_hit(float x, float y)
{
    extern int gxr_widescreen; extern int last_copy[4];
    if (last_copy[3] > 0) y = y * last_copy[3] / 480.f;     /* into the EFB's pixels, as the game draws (the front end's picture is 448 high, shown at full height) */
    int where = host_hint_where();
    if (where == 1) for (int k = 0; k < 2; k++) {
        float x0 = g_pitem[k][0], x1 = x0 + g_pitem[k][2], y0 = g_pitem[k][1] - 4, y1 = y0 + g_pitem[k][3] + 8;
        if (gxr_widescreen) { extern float gxr_hud_map(float, float, float); float lo = x0 / 320 - 1, hi = x1 / 320 - 1; x0 = (gxr_hud_map(lo, lo, hi) + 1) * 320; x1 = (gxr_hud_map(hi, lo, hi) + 1) * 320; }   /* as drawn (gxr_hud_map) */
        if (x >= x0 - 6 && x < x1 + 6 && y >= y0 && y < y1) return k;
    }
    if (g_ui_screen == 15 && vi_frame - g_list_seen < 6) for (int k = 0; k < 4; k++) {     /* 20.. : the end-of-level list */
        float x0 = g_litem[k][0], x1 = x0 + g_litem[k][2], y0 = g_litem[k][1] - 6, y1 = y0 + g_litem[k][3];
        if (gxr_widescreen) { extern float gxr_hud_map(float, float, float); float lo = x0 / 320 - 1, hi = x1 / 320 - 1; x0 = (gxr_hud_map(lo, lo, hi) + 1) * 320; x1 = (gxr_hud_map(hi, lo, hi) + 1) * 320; }   /* as drawn (gxr_hud_map) */
        if (x >= x0 - 8 && x < x1 + 8 && y >= y0 && y < y1) return 20 + k;
    }
    /* the button prompts: the pictures the renderer saw (gxr_icon_boxes), each with the label drawn just right of it */
    {
        extern int gxr_icon_boxes(int *, float (*)[4], int);
        int kind[24]; float bx[24][4]; int n = gxr_icon_boxes(kind, bx, 24), hl_h = 0, hl_v = 0;
        for (int i = 0; i < n; i++) { if (kind[i] == PK_HLEFT || kind[i] == PK_HRIGHT) hl_h = 1; if (kind[i] == PK_HUP || kind[i] == PK_HDOWN) hl_v = 1; }
        if (hl_h != hl_v) menu_axis = hl_v;
        for (int i = 0; i < n; i++) {
            if (kind[i] >= PK_HUP || bx[i][2] - bx[i][0] > 80) continue;
            float x0 = bx[i][0], y0 = bx[i][1], x1 = bx[i][2], y1 = bx[i][3], cy = (y0 + y1) / 2, lx1 = x1;
            for (int t = 0; t < 48; t++) { NoteText *q = &g_nt[t];
                if (!q->f || vi_frame - q->f > 6) continue;
                if (q->x >= x1 - 4 && q->x <= x1 + 24 && fabsf(q->y + 6 - cy) < 12 && q->x + q->w > lx1) lx1 = q->x + q->w; }
            if (y < y0 - 2 || y >= y1 + 2 || x < x0 - 2 || x >= lx1 + 4) continue;
            if (kind[i] >= PK_DPAD) {
                if (x >= x1) return 50 + (menu_axis ? 1 : 3);          /* the label: the next item */
                float dx = x - (x0 + x1) / 2, dy = y - cy;
                return fabsf(dx) > fabsf(dy) ? (dx < 0 ? 52 : 53) : (dy < 0 ? 50 : 51);
            }
            return 40 + kind[i];
        }
    }
    if (spots_screen() && uis_sel() >= 0)
        for (int i = 0; i < N_SPOTS; i++) { const MenuSpot *m = &spots[i];
            if (m->screen == g_ui_screen && x >= m->x0 && x < m->x1 && y >= m->y0 && y < m->y1) {
                if (g_ui_screen == 0 && y >= 52 && y < 104 && x >= 150 && x < 345) break;     /* the sign, below */
                return 100 + m->item; } }
    if (where == 2 && y >= 52 && y < 104) {
        float x0 = 150, x1 = 345;   /* the main menu is shown 4:3 */
        float aw = (x1 - x0) * 0.14f;
        if (x >= x0 && x < x0 + aw) return 10; if (x >= x1 - aw && x < x1) return 12; if (x >= x0 && x < x1) return 11;
    }
    return -1;
}
int host_menu_sel(void) { int w = host_hint_where(); if (w == 1) return g_psel; if (g_ui_screen == 15) return g_lsel; return spots_screen() ? uis_sel() : g_lsel; }
int host_menu_count(void) { int n = 0; for (int i = 0; i < N_SPOTS; i++) if (spots[i].screen == g_ui_screen && spots[i].item + 1 > n) n = spots[i].item + 1; return n; }
void host_menu_field(void)
{
    static int on = -1; if (on < 0) on = getenv("MOHF_SELLOG") != NULL; if (!on) return;
    extern int last_copy[4];
    if (vi_frame % 120 == 0) {   /* the button pictures seen, and what the mouse would hit across the prompt row */
        extern int gxr_icon_boxes(int *, float (*)[4], int); int kind[24]; float bx[24][4]; int n = gxr_icon_boxes(kind, bx, 24);
        for (int i = 0; i < n; i++) fprintf(stderr, "ICON [%6.2fs] kind %d %.0f,%.0f..%.0f,%.0f\n", cycles / (double)CPU_HZ, kind[i], bx[i][0], bx[i][1], bx[i][2], bx[i][3]);
        if (spots_screen()) { fprintf(stderr, "SPOTS: sel %d n %d axis %d:", host_menu_sel(), host_menu_count(), menu_axis);
            float H = last_copy[3] > 0 ? last_copy[3] : 480;
            for (int i = 0; i < N_SPOTS; i++) if (spots[i].screen == g_ui_screen) fprintf(stderr, " %d->%d", spots[i].item, host_menu_hit((spots[i].x0 + spots[i].x1) / 2.f, (spots[i].y0 + spots[i].y1) / 2.f * 480.f / H));
            fprintf(stderr, "\n"); }
        if (n) { fprintf(stderr, "HITS:"); for (int i = 0; i < n; i++) if (kind[i] < PK_HUP) { float cy = (bx[i][1] + bx[i][3]) / 2; for (float x = bx[i][0] - 4; x < bx[i][2] + 80; x += 8) fprintf(stderr, " %.0f:%d", x, host_menu_hit(x, cy * 480.f / (last_copy[3] > 0 ? last_copy[3] : 480))); fprintf(stderr, " |"); } fprintf(stderr, "\n"); }
    }
    static int ls = -2, lsc = -2; static u32 lc;
    u32 c = uis_ctrl(); int s = uis_sel();
    if (s != ls || c != lc || g_ui_screen != lsc) { fprintf(stderr, "SEL [%6.2fs] screen %d ctrl %08X sel %d\n", cycles / (double)CPU_HZ, g_ui_screen, c, s); ls = s; lc = c; lsc = g_ui_screen; }
}
int host_in_gameplay(void) { extern int menu_active(void); return vi_frame - g_player_frame < 6 && !menu_active(); }
/* event counters for debugging (native/inject_native.txt) */
u64 host_counts[16];
void host_uilog(CPUState *c, int k)                 /* MOHF_UILOG=1: UIS calls with their first arguments */
{
    if (k == 4) { g_ui_screen = (int)c->gpr[5]; g_uis = c->gpr[3]; }   /* InternalLoadScreen: which shell screen (0 = the main menu), the UIS object */
    if (k == 4) { extern volatile int mohf_ws_off; g_in_level = 0; mohf_ws_off = 1; }
    /* the GameCube controller-scheme screens: Options > Controller (11) goes back at once and opens the PC button
       settings instead; the scheme pick at a first new game (39) takes the default (the layout the PC bindings follow) */
    if (k == 4 && c->gpr[5] == 11) g_redirect_at = cycles + CPU_HZ / 6;
    if (k == 4 && c->gpr[5] == 39) g_pick_at = cycles + CPU_HZ / 3;   /* the front end: 4:3 (its screens and animations are 4:3) */
    if (k == 4) g_lsel = 0;                          /* a list starts on its first item */
    if (k == 4 && c->gpr[5] == 15) { extern int menu_autosave(void); if (menu_autosave()) g_autosave_at = cycles + CPU_HZ / 2; }   /* after a level */
    static int on = -1; if (on < 0) on = getenv("MOHF_UILOG") != NULL; if (!on) return;
    static const char *const nm[] = { "UISLoadScreen", "UISSetScreenActive", "ActivateScreen", "ActivateControl", "InternalLoadScreen", "UISProcessEvent" };
    if (k == 5 && on < 2) return;
    fprintf(stderr, "UI [%6.2fs] %-18s r3 %08X r4 %08X r5 %08X r6 %08X r7 %08X r8 %08X lr %08X\n", cycles / (double)CPU_HZ, nm[k], c->gpr[3], c->gpr[4], c->gpr[5], c->gpr[6], c->gpr[7], c->gpr[8], c->lr);
}
void host_report(CPUState *c)                       /* MOHF_REPORT=1: the game's debug printf / OSReport (format and the first args) */
{
    static int on = -1; if (on < 0) on = getenv("MOHF_REPORT") != NULL; if (!on) return;
    char f[256]; int i; for (i = 0; i < 255; i++) { f[i] = (char)mem_read8(c, c->gpr[3] + i); if (!f[i]) break; } f[i] = 0;
    for (char *p = f; *p; p++) if (*p == '\n') *p = ' ';
    fprintf(stderr, "REPORT [%6.2fs] %s  | %08X %08X %08X\n", cycles / (double)CPU_HZ, f, c->gpr[4], c->gpr[5], c->gpr[6]);
}
/* Sound bank header parse (EA SNDI): the two parsers (8015E3A4: header pointer at 0(r3); 8015F120: header in r5) are
   noted on entry, so that when the tag reader runs off the end of RAM (the guard at 8015E29C) the log says which header
   it was, who asked for it and what the DVD was doing. MOHF_SNDLOG=1 also logs every parse. */
static u32 snd_start, snd_lr, snd_stack[8]; static int snd_kind; static u64 snd_t; static int snd_fires;
void host_sndparse(CPUState *c, int kind)
{
    snd_kind = kind; snd_lr = c->lr; snd_t = cycles;
    snd_start = kind == 0 ? mem_read32(c, c->gpr[3]) : c->gpr[5];
    u32 sp = c->gpr[1];
    for (int i = 0; i < 8; i++) { snd_stack[i] = 0; if (sp < 0x80000000u || sp >= 0x81800000u) continue; u32 nx = mem_read32(c, sp); snd_stack[i] = (nx >= 0x80000000u && nx < 0x81800000u) ? mem_read32(c, nx + 4) : 0; if (nx <= sp) sp = 0; else sp = nx; }
    static int on = -1; if (on < 0) on = getenv("MOHF_SNDLOG") != NULL;
    if (on) fprintf(stderr, "SND [%7.3fs] parse%d hdr %08X lr %08X | %08X %08X\n", cycles / (double)CPU_HZ, kind, snd_start, snd_lr, snd_start - 0x80000000u < c->ram_size ? mem_read32(c, snd_start) : 0, snd_start + 4 - 0x80000000u < c->ram_size ? mem_read32(c, snd_start + 4) : 0);
}
void host_sndguard(CPUState *c, u32 pos)
{
    snd_fires++; if (snd_fires > 12) return;
    fprintf(stderr, "SNDGUARD [%7.3fs] tag reader at %08X (outside RAM), info %08X, lr %08X; parse%d of header %08X began %.3f s ago, lr %08X, stack",
            cycles / (double)CPU_HZ, pos, c->gpr[3], c->lr, snd_kind, snd_start, (cycles - snd_t) / (double)CPU_HZ, snd_lr);
    for (int i = 0; i < 8 && snd_stack[i]; i++) fprintf(stderr, " %08X", snd_stack[i]);
    fprintf(stderr, "\nSNDGUARD   header bytes:");
    for (int i = 0; i < 32; i++) { u32 a = snd_start + i; fprintf(stderr, " %02X", a - 0x80000000u < c->ram_size ? mem_read8(c, a) : 0xEE); }
    fprintf(stderr, "\nSNDGUARD   recent DVD reads:");
    for (int i = 0; i < 16; i++) { int k = (di_hn + i) & 15; if (!di_hist_t[k]) continue; fprintf(stderr, "\n     %.3f s: %08X %08X %08X -> %08X", di_hist_t[k] / (double)CPU_HZ, di_hist[k][0], di_hist[k][1], di_hist[k][2], di_hist[k][3]); }
    fprintf(stderr, "\n");
}
int host_test_save(CPUState *c)                    /* MOHF_TEST_SAVE=<seconds>: one game save at that time (inject_native.txt) */
{
    {   /* auto-save after a level (PC settings, on by default): when the "Save / Continue / Replay Level" screen comes up,
           the game's own save (CShellMenu::MemoryCardSaveGame) overwrites the save in use, or makes one, without the
           save screens; the highlight then moves to Continue */
        static int ast; static u32 alr, ar3;
        if (ast == 1) { ast = 0; c->lr = alr; int ok = (int)c->gpr[3]; c->gpr[3] = ar3;
            extern void menu_toast(const char *); menu_toast(ok ? "PROGRESS SAVED" : "AUTO-SAVE FAILED");
            fprintf(stderr, "auto-save: done (%d)\n", ok); g_autosave_down = ok ? 8 : 0; return 0; }
        if (g_autosave_at && cycles >= g_autosave_at) {
            g_autosave_at = 0;
            char name[40]; int id = mc_autosave_target(name, sizeof name);
            if (!name[0]) snprintf(name, sizeof name, "Autosave");
            /* the name goes into a debug message's text (never shown) as the game expects a string in its memory */
            u32 buf = 0x801765F8u; for (int k = 0; k < 31; k++) { mem_write8(c, buf + k, (u8)name[k]); if (!name[k]) break; } mem_write8(c, buf + 31, 0);
            fprintf(stderr, "auto-save: save %d \"%s\"\n", id, name);
            ast = 1; alr = c->lr; ar3 = c->gpr[3];
            c->gpr[3] = 0x80195090u; c->gpr[4] = 0; c->gpr[5] = (u32)id; c->gpr[6] = buf; c->lr = 0x8001BA5Cu; c->pc = 0x800E4C9Cu;
            return 1;
        }
    }
    {   /* MOHF_TEST_ENDLEVEL=<seconds>: what the level script's EndLevel (BIFunc_EndLevel) does, as a success, for tests */
        static int est; static double eat = -1; static u32 elr;
        if (eat < 0) { const char *e = getenv("MOHF_TEST_ENDLEVEL"); eat = e ? atof(e) : 0; }
        if (eat > 0 && est == 1) { est = 2; c->lr = elr;
            mem_write8(c, 0x80195090u + 15, 1); mem_write32(c, c->gpr[13] - 29376u, mem_read32(c, c->gpr[13] - 29376u) | 1);
            fprintf(stderr, "test: level ended (success)\n"); return 0; }
        if (eat > 0 && !est && cycles >= (u64)(eat * CPU_HZ)) { est = 1; elr = c->lr; c->lr = 0x8001BA5Cu; c->pc = 0x80058CCCu; return 1; }
    }
    static int st; static double at = -1; static u32 lr, r3;
    if (at < 0) { const char *e = getenv("MOHF_TEST_SAVE"); at = e ? atof(e) : 0; }
    if (at <= 0) return 0;               /* off */
    if (st == 1) { st = 2; fprintf(stderr, "test: save returned %d\n", (int)c->gpr[3]); c->lr = lr; c->gpr[3] = r3; return 0; }
    if (st || cycles < (u64)(at * CPU_HZ)) return 0;
    st = 1; lr = c->lr; r3 = c->gpr[3]; fprintf(stderr, "test: saving the game\n");
    c->gpr[3] = 0x80195090u; c->gpr[4] = 0; c->gpr[5] = 1; c->gpr[6] = 0x80178DB8u; c->lr = 0x8001BA5Cu; c->pc = 0x800E4C9Cu;
    return 1;
}
void host_count(int i) { host_counts[i & 15]++; }
void host_dump16(const char *what, CPUState *c, u32 a, int n)
{
    fprintf(stderr, "%s %08X (%.2fs):", what, a, cycles / (double)CPU_HZ);
    for (int i = 0; i < n; i++) fprintf(stderr, "%s%04X", i % 16 ? " " : "\n   ", mem_read16(c, a + 2 * i));
    fprintf(stderr, "\n");
}
