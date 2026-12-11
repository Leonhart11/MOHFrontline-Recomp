/* The GX worker: the renderer's work (decoding the game's graphics commands into batches, vertex decoding, the
 * geometry cache, texture decoding, and handing GL calls to the render thread) runs on its own thread, the way
 * the GameCube's graphics processor runs beside its CPU. The game thread still frames the command stream itself
 * (gxfifo.c: command lengths, vertex formats, the draw-done and token interrupts), so the game sees exactly the
 * timing it saw before; it hands each command to this thread through a queue. At a draw-done or interrupting
 * token the game thread waits until this thread has caught up, as the real CPU waits for the real GPU, so the
 * game never overwrites vertex data the GPU has not read yet. Everything else that touches the renderer from
 * the game thread (save states, settings, the frame dump) first waits with gxt_sync().
 * MOHF_GXTHREAD=0 runs everything on the game thread as before. */
#include "host.h"
#include "../gx/gxr.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdatomic.h>
#ifdef _WIN32
#include <windows.h>
static void yield_(void) { SwitchToThread(); }
static void nap_(void) { Sleep(1); }
#else
#include <pthread.h>
#include <sched.h>
#include <time.h>
static void yield_(void) { sched_yield(); }
static void nap_(void) { struct timespec t = { 0, 300000 }; nanosleep(&t, NULL); }
#endif
double plat_time(void);
void gxt_present_job(int ww, int wh, int skip, u32 xfb, double at, const char *shot);   /* main.c: shows a frame (runs here) */
int glq_active(void);

enum { R_WRAP = 1, R_CP, R_BP, R_XF, R_XFI, R_DRAW, R_DRAWP, R_COMMIT, R_PRESENT, R_RAW, R_RAWSET };
typedef struct { uint32_t type, len, a, b; } Rec;              /* followed by len bytes */
#define QSZ ((size_t)32 << 20)
static uint8_t *q;
/* the producer's and the consumer's positions on separate cache lines; each side publishes once per batch, so
   the two cores don't fight over one line for every command */
static _Alignas(64) _Atomic size_t q_w; static size_t w_local; static uint64_t q_seq;      /* game thread */
static _Alignas(64) _Atomic size_t q_r; static _Atomic uint64_t q_done; static _Atomic uint64_t busy_ns;   /* GX thread */
static _Alignas(64) int g_on = -1; static int g_drop;   /* MOHF_GXTHREAD=2: the worker drops everything (a timing test) */
static double t_wait[3]; static uint64_t n_wait[3];          /* time the game thread waited: at draw done, at the idle, queue full */

static size_t al8(size_t n) { return (n + 7) & ~(size_t)7; }
static Rec *raw_open;     /* the raw-bytes record still being filled (not yet published) */
static void publish(void) { raw_open = NULL; if (atomic_load_explicit(&q_w, memory_order_relaxed) != w_local) atomic_store_explicit(&q_w, w_local, memory_order_release); }
static uint8_t *reserve(size_t n)
{
    double t0 = 0;
    static size_t r_cache;          /* the worker's position as last seen: re-read only when it says there is no room */
    for (int spins = 0;; spins++) {
        size_t w = w_local, r = spins ? (r_cache = atomic_load_explicit(&q_r, memory_order_acquire)) : r_cache;
        if (w >= r) {
            if (QSZ - w >= n + sizeof(Rec)) { if (t0 != 0) { t_wait[2] += plat_time() - t0; n_wait[2]++; } return q + w; }
            if (r > n) { ((Rec *)(q + w))->type = R_WRAP; w_local = 0; publish(); continue; }
        } else if (r - w > n) { if (t0 != 0) { t_wait[2] += plat_time() - t0; n_wait[2]++; } return q + w; }
        if (t0 == 0) { t0 = plat_time(); publish(); }         /* full: let the worker see everything, then wait */
        if (spins > 64) yield_();
    }
}
static uint64_t g_wait_seq;     /* lazy sync: before queueing anything more, wait for the worker to pass this */
static int g_sync_mode = -1;    /* 1: wait at draw done; 2 (default): wait when the game next waits for the screen */
static void wait_seq_k(uint64_t seq, int k)
{
    publish();
    if (atomic_load_explicit(&q_done, memory_order_acquire) >= seq) return;
    double t0 = plat_time();
    for (int s = 0; atomic_load_explicit(&q_done, memory_order_acquire) < seq; s++) if (s > 64) yield_();
    t_wait[k] += plat_time() - t0; n_wait[k]++;
}
#define wait_seq(s) wait_seq_k(s, 0)
void gxt_waits(double *dd, double *idle, double *full) { *dd = t_wait[0]; *idle = t_wait[1]; *full = t_wait[2]; }
static void push(uint32_t type, uint32_t a, uint32_t b, const void *data, uint32_t len)
{
    size_t n = al8(sizeof(Rec) + len);
    uint8_t *p = reserve(n);
    Rec *r = (Rec *)p; r->type = type; r->len = len; r->a = a; r->b = b;
    if (len) memcpy(p + sizeof(Rec), data, len);
    q_seq++;
    w_local = (size_t)(p - q) + n;
    raw_open = NULL;
    if ((q_seq & 63) == 0) publish();
    else if (type == R_RAW && (len & 7) == 0) raw_open = (Rec *)r;
}
static int g_raw = -1;
/* the end of a burst from the game (gxfifo.c, after each block of FIFO bytes): let the worker see it. Raw mode
   too: holding the bytes back until a record filled left the worker asleep (Sleep(1) can be 15 ms on Windows),
   and on one core a light menu dropped from 60 to 30 fps */
void gxt_flush(void) { if (g_on == 1) publish(); }
/* raw mode (the default; MOHF_GXRAW=0 turns it off): the game thread only frames the command stream (lengths,
   vertex formats, draw done and tokens) and passes the FIFO bytes on as they came; this thread decodes them
   itself, display lists included, so the game thread no longer builds a record for every command */
const u8 *gxr_ramp(u32 a, u32 n);
static u8 *rb; static u32 rb_len, rb_cap, rb_need, rb_want;
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u32 rcmd(const u8 *p, u32 n, int depth);
static void rdl(u32 addr, u32 size, int depth)
{
    const u8 *m = gxr_ramp(addr, size);
    if (!m || depth > 4) return;
    u32 o = 0;
    while (o < size) { u32 k = rcmd(m + o, size - o, depth + 1); if (!k) break; o += k; }
}
static u32 rcmd(const u8 *p, u32 n, int depth)
{
    u8 op = p[0];
    if (op == 0x00 || op == 0x48 || op == 0x44) return 1;
    if (op == 0x08) { if (n < 6) return 0; gxr_cp(p[1], be32(p + 2)); return 6; }
    if (op == 0x10) { if (n < 5) return 0; u32 h = be32(p + 1), cnt = ((h >> 16) & 0xF) + 1; if (n < 5 + 4 * cnt) return 0; gxr_xf(h & 0xFFFF, cnt, p + 5); return 5 + 4 * cnt; }
    if (op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) { if (n < 5) return 0; gxr_xf_indexed((op - 0x20) >> 3, be32(p + 1)); return 5; }
    if (op == 0x40) { if (n < 9) return 0; rdl(be32(p + 1), be32(p + 5), depth); return 9; }
    if (op == 0x61) { if (n < 5) return 0; gxr_bp(be32(p + 1)); return 5; }
    if (op >= 0x80 && op < 0xC0) {
        if (n < 3) return 0;
        u32 cnt = (u32)p[1] << 8 | p[2], total = 3 + cnt * (u32)gxr_vertex_size(op & 7);
        if (n < total) { rb_want = total; return 0; }
        gxr_draw(op, cnt, p + 3);
        return total;
    }
    return 1;
}
static void raw_bytes(const u8 *p, u32 n)
{
    if (rb_len + n > rb_cap) { rb_cap = (rb_len + n) * 2 + 4096; rb = realloc(rb, rb_cap); }
    memcpy(rb + rb_len, p, n); rb_len += n;
    if (rb_len < rb_need) return;
    u32 o = 0; rb_want = 0;
    while (o < rb_len) { u32 k = rcmd(rb + o, rb_len - o, 0); if (!k) break; o += k; rb_want = 0; }
    rb_need = rb_want;
    if (o) { memmove(rb, rb + o, rb_len - o); rb_len -= o; }
}
static void run(const Rec *r)
{
    const uint8_t *d = (const uint8_t *)(r + 1);
    switch (r->type) {
    case R_CP: gxr_cp((u8)r->a, r->b); break;
    case R_BP: gxr_bp(r->a); break;
    case R_XF: gxr_xf(r->a, r->b, d); break;
    case R_XFI: gxr_xf_indexed((int)r->a, r->b); break;
    case R_DRAW: gxr_draw((u8)r->a, r->b, d); break;
    case R_DRAWP: { const u8 *p; memcpy(&p, d, sizeof p); gxr_draw((u8)r->a, r->b, p); break; }
    case R_COMMIT: gxr_commit(r->a); break;
    case R_RAW: raw_bytes(d, r->len); break;
    case R_RAWSET: rb_len = rb_need = rb_want = 0; raw_bytes(d, r->len); break;
    case R_PRESENT: { double at; memcpy(&at, d, 8); gxt_present_job((int)(r->a & 0xFFFF), (int)((r->a >> 16) & 0x7FFF), (int)(r->a >> 31), r->b, at, r->len > 8 ? (const char *)d + 8 : NULL); break; }
    }
}
#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID unused)
#else
static void *thread_main(void *unused)
#endif
{
    (void)unused;
    double idle_since = plat_time();
    for (int spins = 0;;) {
        size_t r = atomic_load_explicit(&q_r, memory_order_relaxed), w = atomic_load_explicit(&q_w, memory_order_acquire);
        if (r == w) {
            if (++spins > 200) { if (plat_time() - idle_since > 0.002) nap_(); else yield_(); }
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
            else __builtin_ia32_pause();
#endif
            continue;
        }
        double t0 = spins ? plat_time() : idle_since; uint64_t done = 0;
        spins = 0;
        while (r != w) {                                     /* everything published so far, then publish once */
            const Rec *h = (const Rec *)(q + r);
            if (h->type == R_WRAP) { r = 0; continue; }
            if (!g_drop || h->type == R_PRESENT) run(h); done++;
            r += al8(sizeof(Rec) + h->len);
        }
        double t1 = plat_time(); idle_since = t1;
        atomic_fetch_add_explicit(&busy_ns, (uint64_t)((t1 - t0) * 1e9), memory_order_relaxed);
        atomic_store_explicit(&q_r, r, memory_order_release);
        atomic_fetch_add_explicit(&q_done, done, memory_order_release);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}
static int start(void)
{
    const char *e = getenv("MOHF_GXTHREAD");
    g_on = 0;
    if (e && e[0] == '0') return 0;
    if (!glq_active()) return 0;                             /* GL calls must go to the render thread */
    g_drop = e && e[0] == '2';
    q = malloc(QSZ); if (!q) return 0;
#ifdef _WIN32
    if (!CreateThread(NULL, 0, thread_main, NULL, 0, NULL)) return 0;
#else
    pthread_t t; if (pthread_create(&t, NULL, thread_main, NULL)) return 0;
#endif
    g_on = 1;
    fprintf(stderr, "GX thread: on\n");
    return 1;
}
int gxt_on(void) { if (g_on < 0) start(); return g_on; }
/* wait until the worker has done everything queued */
void gxt_sync(void)
{
    if (g_on != 1) return;
    g_wait_seq = 0; publish();
    for (int s = 0; atomic_load_explicit(&q_done, memory_order_acquire) < q_seq; s++) if (s > 64) yield_();
}
/* the game waits for the next screen refresh (the frame-pace idle loop): a free moment to let the GPU finish the
   frame it was given, before the game's logic for the next frame starts changing vertex data */
void gxt_idle(void) { if (g_wait_seq) { wait_seq_k(g_wait_seq, 1); g_wait_seq = 0; } }
double gxt_busy(void) { return atomic_load(&busy_ns) / 1e9; }

/* the renderer entry points as the game thread calls them */
void gxt_cp(u8 r, u32 v) { if (gxt_on()) push(R_CP, r, v, NULL, 0); else gxr_cp(r, v); }
void gxt_bp(u32 v)
{
    extern void host_uncap_frame(void);
    u8 r = (u8)(v >> 24);
    /* a finished frame copied out (copy to XFB): uncapped, it is shown at once (main.c host_uncap_frame) */
    int frame = r == 0x52 && (v & 0x4000);
    if (!gxt_on()) { gxr_bp(v); if (frame) host_uncap_frame(); return; }
    push(R_BP, v, 0, NULL, 0);
    if (frame) host_uncap_frame();
    /* draw done / interrupting token: the CPU waits for the GPU before it sends anything more (the frame's game
       logic runs meanwhile, while the GPU finishes the frame; vertex data a draw uses is read by then) */
    if (r == 0x45 || r == 0x48) {
        if (g_sync_mode < 0) { const char *e = getenv("MOHF_GXSYNC"); g_sync_mode = e && e[0] == '1' ? 1 : 2; }
        if (g_sync_mode == 1) gxt_sync();
        else { if (g_wait_seq) wait_seq(g_wait_seq); g_wait_seq = q_seq; }   /* at most one frame queued */
    }
}
int gxt_raw_mode(void)
{
    if (g_raw < 0) { const char *e = getenv("MOHF_GXRAW"); g_raw = gxt_on() && !(e && e[0] == '0'); if (g_raw) fprintf(stderr, "GX thread: raw commands\n"); }
    return g_raw;
}
/* raw FIFO bytes for the worker to decode; consecutive writes go into one record */
void gxt_raw(const u8 *p, u32 n)
{
    if (raw_open && raw_open->len + n <= 4096 && (n & 7) == 0) {
        Rec *o = raw_open;
        size_t end = (size_t)((u8 *)o - q) + sizeof(Rec) + o->len;
        if (end == w_local) {
            u8 *w = reserve(n);
            if (raw_open == o && w == q + end) { memcpy(w, p, n); o->len += n; w_local = end + n; return; }
        }
    }
    publish();                            /* a full record: let the worker start on it */
    push(R_RAW, 0, 0, p, n);
}
/* after a save state is loaded: the bytes of a command still arriving */
void gxt_raw_set(const u8 *p, u32 n) { if (g_raw == 1) { push(R_RAWSET, 0, 0, p, n); publish(); } }
/* raw mode: what gxt_bp does on the game thread, without passing the register on (it is in the raw bytes) */
void gxt_bp_sync(u32 v)
{
    extern void host_uncap_frame(void);
    u8 r = (u8)(v >> 24);
    if (r == 0x52 && (v & 0x4000)) host_uncap_frame();
    if (r == 0x45 || r == 0x48) {
        if (g_sync_mode < 0) { const char *e = getenv("MOHF_GXSYNC"); g_sync_mode = e && e[0] == '1' ? 1 : 2; }
        if (g_sync_mode == 1) gxt_sync();
        else { if (g_wait_seq) wait_seq(g_wait_seq); g_wait_seq = q_seq; }
    }
}
void gxt_xf(u32 addr, u32 n, const u8 *w) { if (gxt_on()) push(R_XF, addr, n, w, 4 * n); else gxr_xf(addr, n, w); }
void gxt_xf_indexed(int array, u32 v) { if (gxt_on()) push(R_XFI, (u32)array, v, NULL, 0); else gxr_xf_indexed(array, v); }
void gxt_draw(u8 op, u32 cnt, const u8 *p, u32 bytes, int in_ram)
{
    if (!gxt_on()) { gxr_draw(op, cnt, p); return; }
    if (in_ram) push(R_DRAWP, op, cnt, &p, sizeof p);         /* read where it is (the GPU reads RAM too; draw done waits) */
    else push(R_DRAW, op, cnt, p, bytes);
}
void gxt_commit(u32 addr) { if (gxt_on()) { push(R_COMMIT, addr, 0, NULL, 0); publish(); } else gxr_commit(addr); }
/* a field: show the latest frame if one is ready (in order with the commands that drew it) */
void gxt_present(int ww, int wh, int skip, u32 xfb, double at, const char *shot)
{
    if (gxt_on()) {
        u8 buf[8 + 300]; memcpy(buf, &at, 8); u32 n = 8; if (shot) { size_t l = strlen(shot) + 1; if (l > 300) l = 300; memcpy(buf + 8, shot, l); n += (u32)l; }
        push(R_PRESENT, (u32)(ww & 0xFFFF) | (u32)(wh & 0x7FFF) << 16 | (u32)(skip != 0) << 31, xfb, buf, n); publish();
    } else gxt_present_job(ww, wh, skip, xfb, at, shot);
}
