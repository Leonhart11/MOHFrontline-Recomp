/* AX audio, high level: the command lists the game's audio microcode (Nintendo's AX) would run, done on the
 * CPU. Voices (parameter blocks in RAM) are decoded from ARAM (ADPCM, PCM8, PCM16), resampled, enveloped and
 * mixed into the main and aux buses, 5 ms (160 samples at 32 kHz) per command list; the main mix is written
 * back to RAM where the game's audio DMA plays it from. Follows the documented AX behaviour (as Dolphin's AX
 * HLE does), with linear resampling in place of the DSP ROM's polyphase table. */
#include <math.h>
#include <string.h>
#include "host.h"

static u8 *ar; static u32 ar_size;
void ax_init(u8 *aram, u32 aram_size) { ar = aram; ar_size = aram_size; }

#define NS 160
static int m_l[NS], m_r[NS], m_s[NS], aa_l[NS], aa_r[NS], aa_s[NS], ab_l[NS], ab_r[NS], ab_s[NS];

/* parameter block, as 16-bit words */
enum { PB_NEXT = 0, PB_SRC_TYPE = 4, PB_COEF = 5, PB_MIXCTL = 6, PB_RUNNING = 7, PB_STREAM = 8,
       PB_MIX = 9, PB_ITD = 27, PB_UPD = 34, PB_DPOP = 41, PB_VOL = 50, PB_ADDR = 55, PB_ADPCM = 63,
       PB_SRC = 83, PB_LOOPINFO = 90, PB_WORDS = 96 };
/* This game's (older) AX has three words after the volume envelope, not one, so the address block and
 * everything after it sit two words later than in later AX versions; there is no low-pass filter block
 * (found from the game's parameter blocks: loop/end/current addresses, ADPCM coefficients, ratio 1.0). */

static u16 rd16(CPUState *c, u32 a) { return mem_read16(c, a); }
static u32 hilo(const u16 *w, int i) { return (u32)w[i] << 16 | w[i + 1]; }
static void set_hilo(u16 *w, int i, u32 v) { w[i] = (u16)(v >> 16); w[i + 1] = (u16)v; }
static u8 arb(u32 a) { return a < ar_size ? ar[a] : 0; }
static s16 clamp16(s32 v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : (s16)v; }

static void setup(CPUState *c, u32 a)
{
    int *bufs[9] = { m_l, m_r, m_s, aa_l, aa_r, aa_s, ab_l, ab_r, ab_s };
    for (int b = 0; b < 9; b++) {
        s32 v = (s32)((u32)rd16(c, a + 6 * b) << 16 | rd16(c, a + 6 * b + 2)); s16 d = (s16)rd16(c, a + 6 * b + 4);
        for (int i = 0; i < NS; i++) { bufs[b][i] = v; v += d; }
    }
}

/* one sample from the voice's current address (the DSP's "accelerator") */
static s16 acc_sample(u16 *pb, u32 *cur)
{
    u32 end = hilo(pb, PB_ADDR + 4), fmt = pb[PB_ADDR + 1];
    s32 v = 0;
    if (fmt == 0) {                         /* ADPCM, nibble addresses; a header byte starts each 8-byte frame */
        if ((*cur & 15) == 0) { pb[PB_ADPCM + 17] = arb(*cur >> 1); *cur += 2; }
        u32 ps = pb[PB_ADPCM + 17];
        s32 scale = 1 << (ps & 15), ci = (ps >> 4) & 7;
        s32 c1 = (s16)pb[PB_ADPCM + 2 * ci], c2 = (s16)pb[PB_ADPCM + 2 * ci + 1];
        u8 b = arb(*cur >> 1); s32 n = (*cur & 1) ? (b & 15) : (b >> 4); if (n >= 8) n -= 16;
        s32 yn1 = (s16)pb[PB_ADPCM + 18], yn2 = (s16)pb[PB_ADPCM + 19];
        v = scale * n + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
        if (v > 0x7FFF) v = 0x7FFF; if (v < -0x7FFF) v = -0x7FFF;
        pb[PB_ADPCM + 19] = (u16)yn1; pb[PB_ADPCM + 18] = (u16)v;
    } else if (fmt == 0x0A) {               /* PCM16, sample addresses */
        v = (s16)((arb(*cur * 2) << 8) | arb(*cur * 2 + 1));
        pb[PB_ADPCM + 19] = pb[PB_ADPCM + 18]; pb[PB_ADPCM + 18] = (u16)v;
    } else if (fmt == 0x19) {               /* PCM8 */
        v = (s16)(arb(*cur) << 8);
        pb[PB_ADPCM + 19] = pb[PB_ADPCM + 18]; pb[PB_ADPCM + 18] = (u16)v;
    }
    *cur += 1;
    if (*cur > end || (fmt == 0 && (*cur & 15) == 0 && *cur - 1 == end)) {
        if (pb[PB_ADDR]) {                  /* loop */
            *cur = hilo(pb, PB_ADDR + 2);
            if (fmt == 0 && !pb[PB_STREAM]) { pb[PB_ADPCM + 17] = pb[PB_LOOPINFO]; pb[PB_ADPCM + 18] = pb[PB_LOOPINFO + 1]; pb[PB_ADPCM + 19] = pb[PB_LOOPINFO + 2]; }
        } else { pb[PB_RUNNING] = 0; *cur = end; }
    }
    return (s16)v;
}

/* count resampled input samples for one millisecond (32) */
/* Resampling with a proper low-pass (windowed sinc, 16 taps, 256 phases), like the DSP's polyphase filter: most of
   the game's sounds are 22 kHz played at 32 kHz, and a straight line or a cubic between samples leaves mirror images of
   the sound above 11 kHz (a fizzy, "fried" edge, loudest on gunfire). The filter needs the last 16 input samples of
   each voice, kept here by the voice's address. MOHF_AXSINC=0: the cubic one. */
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define SINC_TAPS 16
#define SINC_PH 256
static float sinc_tab[SINC_PH + 1][SINC_TAPS];
static void sinc_init(void)
{
    const double c = 0.47;                        /* cutoff: 0.47 of the input rate (just under its Nyquist) */
    for (int p = 0; p <= SINC_PH; p++) {
        double fr = (double)p / SINC_PH, sum = 0;
        for (int k = 0; k < SINC_TAPS; k++) {
            double x = (k - (SINC_TAPS / 2 - 1)) - fr;      /* tap k sits at x input samples from the output point */
            double t = 2 * c * x, sn = fabs(t) < 1e-9 ? 1.0 : sin(M_PI * t) / (M_PI * t);
            double w = 0.42 + 0.5 * cos(M_PI * x / (SINC_TAPS / 2)) + 0.08 * cos(2 * M_PI * x / (SINC_TAPS / 2));   /* Blackman */
            if (fabs(x) >= SINC_TAPS / 2) w = 0;
            sinc_tab[p][k] = (float)(2 * c * sn * w); sum += sinc_tab[p][k];
        }
        for (int k = 0; k < SINC_TAPS; k++) sinc_tab[p][k] = (float)(sinc_tab[p][k] / sum);
    }
}
typedef struct { u32 pba; s16 h[SINC_TAPS]; u64 used; } VHist;
static VHist vhist[96]; static u64 vhist_clock;
static s16 *voice_hist(u32 pba)
{
    VHist *old = &vhist[0];
    for (int i = 0; i < 96; i++) { if (vhist[i].pba == pba) { vhist[i].used = ++vhist_clock; return vhist[i].h; } if (vhist[i].used < old->used) old = &vhist[i]; }
    memset(old, 0, sizeof *old); old->pba = pba; old->used = ++vhist_clock; return old->h;
}
static u32 cur_pba;
static void input_samples(u16 *pb, s16 *out, int count)
{
    u32 cur = hilo(pb, PB_ADDR + 6);
    u32 ratio = hilo(pb, PB_SRC);           /* 16.16 */
    u32 frac = pb[PB_SRC + 2];
    s16 *last = (s16 *)&pb[PB_SRC + 3];     /* the last 4 input samples */
    if (pb[PB_SRC_TYPE] == 2 || ratio == 0x10000) {   /* no conversion */
        for (int i = 0; i < count; i++) {
            if (!pb[PB_RUNNING]) { out[i] = 0; continue; }
            out[i] = acc_sample(pb, &cur);
            last[0] = last[1]; last[1] = last[2]; last[2] = last[3]; last[3] = out[i];
        }
    } else {
        /* cubic (Catmull-Rom) interpolation over the last four inputs, between the middle two: much closer to the DSP's
           polyphase filter than a straight line, which left a gritty edge on resampled sound (the music is 22 kHz played
           at 32 kHz). One input sample later than linear; nothing to hear. MOHF_AXLINEAR=1: the old linear one. */
        static int lin = -1, snc = -1; if (lin < 0) { const char *e = getenv("MOHF_AXLINEAR"); lin = e && e[0] == '1'; e = getenv("MOHF_AXSINC"); snc = !(e && e[0] == '0'); if (snc) sinc_init(); }
        /* the filter for slowed-down and normal-speed voices (up to a slight speed-up); faster ones keep the cubic */
        s16 *hh = snc && !lin && ratio <= 0x10800 ? voice_hist(cur_pba) : NULL;
        for (int i = 0; i < count; i++) {
            frac += ratio;
            while (frac >= 0x10000) {
                frac -= 0x10000;
                s16 s = pb[PB_RUNNING] ? acc_sample(pb, &cur) : 0;
                last[0] = last[1]; last[1] = last[2]; last[2] = last[3]; last[3] = s;
                if (hh) { memmove(hh, hh + 1, (SINC_TAPS - 1) * sizeof *hh); hh[SINC_TAPS - 1] = s; }
            }
            if (hh) {   /* between hh[7] and hh[8]: eight input samples behind the newest */
                const float *k = sinc_tab[(frac * SINC_PH + 0x8000) >> 16]; float acc = 0;
                for (int t = 0; t < SINC_TAPS; t++) acc += k[t] * hh[t];
                out[i] = (s16)(acc > 32767 ? 32767 : acc < -32768 ? -32768 : acc); continue;
            }
            if (lin) { s32 a = last[2], b = last[3]; out[i] = (s16)(a + (((b - a) * (s32)frac) >> 16)); continue; }
            float t = (float)frac * (1.0f / 65536), p0 = last[0], p1 = last[1], p2 = last[2], p3 = last[3];
            float v = p1 + 0.5f * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
            out[i] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
    pb[PB_SRC + 2] = (u16)frac;
    set_hilo(pb, PB_ADDR + 6, cur);
}

/* The voice's samples carry their fraction through the volume envelope and the bus volume, and are rounded once
   where they land on the bus. Truncating after each of the two 16-bit multiplies (as written for the DSP) threw away
   up to 5 bits of a quiet voice (distant shots, music under a fade): an audible grain. MOHF_AXINT=1: the old integer way. */
static int ax_int = -1;
static void mix_add(int *outb, const float *in, int n, u16 *vol, s16 *dpop, int ramp)
{
    u16 v = vol[0]; s16 d = ramp ? (s16)vol[1] : 0;
    for (int i = 0; i < n; i++) {
        float f = ax_int ? (float)(((s32)lrintf(in[i]) * v) >> 15) : in[i] * (float)v * (1.0f / 32768);
        if (f > 32767) f = 32767; if (f < -32767) f = -32767;
        s32 s = ax_int ? (s32)f : (s32)lrintf(f);
        outb[i] += s; v += d; *dpop = (s16)s;
    }
    vol[0] = v;
}

static int newer_mixer = 0;     /* this game's AX: left/right always mixed, bit 0 aux A, bit 1 aux B, bit 2 surround, bit 3 ramp (the older layout) */
static void process_voice(u16 *pb, int ms, u32 pba)
{
    cur_pba = pba;
    if (!pb[PB_RUNNING]) return;
    s16 si[32]; float s[32];
    input_samples(pb, si, 32);
    /* volume envelope */
    if (ax_int < 0) { const char *e = getenv("MOHF_AXINT"); ax_int = e && e[0] == '1'; }
    u16 cv = pb[PB_VOL]; s16 cd = (s16)pb[PB_VOL + 1];
    for (int i = 0; i < 32; i++) {
        if (ax_int) s[i] = clamp16(((s32)si[i] * cv) >> 15);
        else { float f = si[i] * (float)cv * (1.0f / 32768); s[i] = f > 32767 ? 32767 : f < -32768 ? -32768 : f; }
        cv += cd;
    }
    pb[PB_VOL] = cv;
    /* low-pass filter */
    u32 mc = pb[PB_MIXCTL];
    int off = ms * 32;
    u16 *m = &pb[PB_MIX]; s16 *dp = (s16 *)&pb[PB_DPOP];
    if (newer_mixer) {
        int ramp = (mc & 8) != 0;
        if (mc & 0x0001) mix_add(m_l + off, s, 32, &m[0], &dp[0], ramp);
        if (mc & 0x0002) mix_add(m_r + off, s, 32, &m[2], &dp[3], ramp);
        if (mc & 0x0004) mix_add(m_s + off, s, 32, &m[14], &dp[6], ramp);
        if (mc & 0x0010) mix_add(aa_l + off, s, 32, &m[4], &dp[1], (mc & 0x40) != 0);
        if (mc & 0x0020) mix_add(aa_r + off, s, 32, &m[6], &dp[4], (mc & 0x40) != 0);
        if (mc & 0x0080) mix_add(aa_s + off, s, 32, &m[16], &dp[7], (mc & 0x100) != 0);
        if (mc & 0x0200) mix_add(ab_l + off, s, 32, &m[8], &dp[2], (mc & 0x800) != 0);
        if (mc & 0x0400) mix_add(ab_r + off, s, 32, &m[10], &dp[5], (mc & 0x800) != 0);
        if (mc & 0x1000) mix_add(ab_s + off, s, 32, &m[12], &dp[8], (mc & 0x2000) != 0);
    } else {
        int ramp = (mc & 8) != 0;
        mix_add(m_l + off, s, 32, &m[0], &dp[0], ramp); mix_add(m_r + off, s, 32, &m[2], &dp[3], ramp);
        if (mc & 1) { mix_add(aa_l + off, s, 32, &m[4], &dp[1], ramp); mix_add(aa_r + off, s, 32, &m[6], &dp[4], ramp); }
        if (mc & 2) { mix_add(ab_l + off, s, 32, &m[8], &dp[2], ramp); mix_add(ab_r + off, s, 32, &m[10], &dp[5], ramp); }
        if (mc & 4) mix_add(m_s + off, s, 32, &m[14], &dp[6], ramp);
    }
}

static u64 n_voices_mixed, ax_lists;
static int ax_dump_on(void) { static int v = -1; if (v < 0) v = getenv("MOHF_AXDUMP") != NULL; return v; }
static void process_list(CPUState *c, u32 pba)
{
    for (int guard = 0; pba && guard < 256; guard++) {
        u16 pb[PB_WORDS];
        for (int i = 0; i < PB_WORDS; i++) pb[i] = rd16(c, pba + 2 * i);
        u32 upd = hilo(pb, PB_UPD + 5);
        u32 start = 0;
        for (int ms = 0; ms < 5; ms++) {
            u32 n = pb[PB_UPD + ms];
            for (u32 i = start; i < start + n; i++) {
                u16 off = rd16(c, upd + 4 * i), val = rd16(c, upd + 4 * i + 2);
                if (off < PB_WORDS) pb[off] = val;
            }
            start += n;
            process_voice(pb, ms, pba);
        }
        if (pb[PB_RUNNING]) n_voices_mixed++;
        if (ax_dump_on() && pb[PB_RUNNING] && (ax_lists % 400) == 0)
            fprintf(stderr, "AXV %llu pb %08X mc %04X fmt %02X src %d ratio %08X vol %04X addr %08X-%08X cur %08X loop %d mix %04X %04X\n", (unsigned long long)ax_lists, pba, pb[PB_MIXCTL], pb[PB_ADDR + 1], pb[PB_SRC_TYPE], hilo(pb, PB_SRC), pb[PB_VOL],
                    hilo(pb, PB_ADDR + 2), hilo(pb, PB_ADDR + 4), hilo(pb, PB_ADDR + 6), pb[PB_ADDR], pb[PB_MIX], pb[PB_MIX + 2]);
        if (ax_dump_on() && pb[PB_RUNNING] && (ax_lists % 400) == 0) { for (int i = 0; i < PB_WORDS; i++) fprintf(stderr, "%s%04X", i % 16 ? " " : "\n  ", pb[i]); fprintf(stderr, "\n"); }
        if (g_verbose && pb[PB_RUNNING]) {
            static u32 seen[64]; static int ns; u32 key = pb[PB_MIXCTL] | (u32)pb[PB_ADDR + 1] << 16 | (u32)pb[PB_SRC_TYPE] << 24; int k;
            for (k = 0; k < ns && seen[k] != key; k++) {}
            if (k == ns && ns < 64) { seen[ns++] = key;
                fprintf(stderr, "AX voice: mixctl %04X fmt %02X src %d ratio %08X vol %04X stream %d mix:", pb[PB_MIXCTL], pb[PB_ADDR + 1], pb[PB_SRC_TYPE], hilo(pb, PB_SRC), pb[PB_VOL], pb[PB_STREAM]);
                for (int i = 0; i < 18; i++) fprintf(stderr, " %04X", pb[PB_MIX + i]); fprintf(stderr, "\n"); }
        }
        /* write the voice state back (the next pointer is the CPU's) */
        for (int i = 2; i < PB_WORDS; i++) mem_write16(c, pba + 2 * i, pb[i]);
        pba = hilo(pb, PB_NEXT);
    }
}

static void mix_aux(CPUState *c, int which, u32 ul, u32 dl)
{
    int *b[3]; if (which) { b[0] = ab_l; b[1] = ab_r; b[2] = ab_s; } else { b[0] = aa_l; b[1] = aa_r; b[2] = aa_s; }
    if (ul) for (int k = 0; k < 3; k++) for (int i = 0; i < NS; i++) mem_write32(c, ul + 4 * (k * NS + i), (u32)b[k][i]);
    if (dl) {
        for (int i = 0; i < NS; i++) m_l[i] += (s32)mem_read32(c, dl + 4 * i);
        for (int i = 0; i < NS; i++) m_r[i] += (s32)mem_read32(c, dl + 4 * (NS + i));
        for (int i = 0; i < NS; i++) m_s[i] += (s32)mem_read32(c, dl + 4 * (2 * NS + i));
    }
}

/* The finished mix in full precision, kept by the address the game's audio DMA will play it from: the host plays these
   (ax_float_out) instead of the 16-bit copy in RAM, so the sound reaches the PC without being cut to 16 bits at 32 kHz. */
typedef struct { u32 addr; int used; float s[NS * 2]; } FOut;
static FOut fout[32]; static int fout_next;
int ax_float_out(u32 addr, float *lr)
{
    for (int i = 0; i < 32; i++) if (fout[i].used && fout[i].addr == addr) { memcpy(lr, fout[i].s, sizeof fout[i].s); fout[i].used = 0; return 1; }
    return 0;
}
static void output(CPUState *c, u32 surround, u32 lr)
{
    FOut *fo = &fout[fout_next]; fout_next = (fout_next + 1) & 31; fo->addr = lr & 0x01FFFFFFu; fo->used = 1;
    if (surround) for (int i = 0; i < NS; i++) mem_write32(c, surround + 4 * i, (u32)m_s[i]);
    /* The mix can add up past full scale (loud music under gunfire, explosions), which the DSP clips hard: a harsh,
       "fried" crackle. Turn the whole mix down just enough instead, at once when a peak comes, and back up over about
       80 ms; below the knee (most of the time) nothing changes. MOHF_LIMITER=0: hard clipping as on the console. */
    static int lim = -1; static float g = 1.0f; static unsigned long long clipped, total;
    if (lim < 0) { const char *e = getenv("MOHF_LIMITER"); lim = !(e && e[0] == '0'); }
    for (int i = 0; i < NS; i++) {
        float l = (float)m_l[i], r = (float)m_r[i];
        if (lim) {
            float pk = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
            if (pk * g > 30000.0f) { g = 30000.0f / pk; clipped++; }
            l *= g; r *= g; g += (1.0f - g) * 0.0004f;
        } else if (m_l[i] > 32767 || m_l[i] < -32768 || m_r[i] > 32767 || m_r[i] < -32768) clipped++;
        mem_write16(c, lr + 4 * i, (u16)clamp16((s32)lrintf(r))); mem_write16(c, lr + 4 * i + 2, (u16)clamp16((s32)lrintf(l)));
        fo->s[2 * i] = l * (1.0f / 32768); fo->s[2 * i + 1] = r * (1.0f / 32768);
    }
    total += NS;
    if (total >= 32000 * 10) {       /* every 10 s of sound, when it happened: how often the mix went over */
        if (clipped) fprintf(stderr, "audio: mix over full scale in %.2f%% of samples (%s)\n", 100.0 * clipped / total, lim ? "limited" : "clipped");
        clipped = total = 0;
    }
}

static void set_lr(CPUState *c, u32 a)
{
    for (int i = 0; i < NS; i++) { s32 v = (s32)mem_read32(c, a + 4 * i); m_l[i] = v; m_r[i] = v; m_s[i] = 0; }
}

/* run one command list */
void ax_cmdlist(CPUState *c, u32 a)
{
    ax_lists++;
    u32 pb_addr = 0;
    for (int guard = 0; guard < 256; guard++) {
        u16 cmd = rd16(c, a); a += 2;
#define A32() (a += 4, (u32)rd16(c, a - 4) << 16 | rd16(c, a - 2))
        switch (cmd) {
        case 0x00: setup(c, A32()); break;
        case 0x01: a += 10; break;                                 /* download and volume mix: unused */
        case 0x02: pb_addr = A32(); break;
        case 0x03: process_list(c, pb_addr); break;
        case 0x04: { u32 ul = A32(), dl = A32(); mix_aux(c, 0, ul, dl); break; }
        case 0x05: { u32 ul = A32(), dl = A32(); mix_aux(c, 1, ul, dl); break; }
        case 0x06: { u32 ad = A32(); for (int i = 0; i < NS; i++) { mem_write32(c, ad + 4 * i, (u32)m_l[i]); mem_write32(c, ad + 4 * (NS + i), (u32)m_r[i]); mem_write32(c, ad + 4 * (2 * NS + i), (u32)m_s[i]); } break; }
        case 0x07: set_lr(c, A32()); break;
        case 0x08: a += 20; break;
        case 0x09: { u32 dl = A32(); mix_aux(c, 1, 0, dl); break; }
        case 0x0A: a += 4; break;
        case 0x0B: case 0x0C: a += 4; break;
        case 0x0D: a = A32(); break;                               /* continue at another list */
        case 0x0E: { u32 s = A32(), lr = A32(); output(c, s, lr); break; }
        case 0x0F: return;
        case 0x10: a += 8; break;
        case 0x11: a += 4; break;
        case 0x12: a += 2; break;
        case 0x13: a += 16; break;
        default: if (g_verbose) fprintf(stderr, "AX: unknown command %04X\n", cmd); return;
        }
#undef A32
    }
}
u64 ax_voices_mixed(void) { return n_voices_mixed; }
/* save states: the mix buffers (the voices themselves are in RAM) */
void ax_state(void (*io)(void *, size_t))
{
    io(m_l, sizeof m_l); io(m_r, sizeof m_r); io(m_s, sizeof m_s); io(aa_l, sizeof aa_l); io(aa_r, sizeof aa_r); io(aa_s, sizeof aa_s);
    io(ab_l, sizeof ab_l); io(ab_r, sizeof ab_r); io(ab_s, sizeof ab_s);
}
