/* HQ music: the game's music, replaced with the soundtrack as the game decodes it.
 *
 * The game decodes its EA-XA music streams on the CPU (80168A60 decodes one channel into floats; 80168A28
 * hands the decoder each block's channel data). tools/music/build_hq.py lines the soundtrack up with
 * every music piece, sample for sample at the game's 22050 Hz, and writes hqmusic/<piece>.pcm plus
 * hqmusic/index.bin: the first 32 bytes of each block's channel data -> piece, channel, sample position.
 * Here: when a block is handed to the decoder, look its bytes up; when the decoder returns, overwrite
 * what it produced with the soundtrack's samples for the same position. The game's own volume, fades,
 * pausing and music changes all still apply, because they act on what comes out of the decoder.
 * Pieces the soundtrack doesn't have aren't in the index, so they play as before.
 * launcher.ini [Launcher] HQMusic=0 turns it off. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#pragma pack(push, 1)
typedef struct { uint64_t hash; uint16_t file; uint8_t ch, amb; uint32_t pos, n; } Entry;
#pragma pack(pop)
typedef struct { char name[32]; uint32_t frames; const int16_t *pcm; int tried; } File;
typedef struct { uint32_t state; int file, ch; uint32_t start, n; uint32_t out, pos; int pending, fixok; uint32_t pre[2]; } Slot;

static int g_on = -1;
static File *g_files; static uint32_t g_nfiles;
static Entry *g_ent; static uint32_t g_nent;
static Slot g_slot[64];
static float g_buf[8192];
static FILE *g_log;
/* diagnostics (mohf_music.log, every 5 s of decoding): how many decoder calls got the soundtrack, and why the others didn't */
static unsigned long long d_calls, d_hq, d_noslot, d_nopend, d_left, d_range, d_jump, d_blk, d_blkmiss, d_blkamb, d_nmis; static uint32_t d_lastend[64]; static int d_lastfile[64];
static void diag(void)
{
    if (d_calls < 2000) return;
    if (g_log) { fprintf(g_log, "calls %llu: soundtrack %llu | kept original: no slot %llu, not set up %llu (left>n %llu), past end %llu | position jumps %llu | blocks %llu: not found %llu, ambiguous %llu, length mismatch %llu\n",
                         d_calls, d_hq, d_noslot, d_nopend, d_left, d_range, d_jump, d_blk, d_blkmiss, d_blkamb, d_nmis); fflush(g_log); }
    d_calls = d_hq = d_noslot = d_nopend = d_left = d_range = d_jump = d_blk = d_blkmiss = d_blkamb = d_nmis = 0;
}

static void logf_(const char *fmt, ...)
{
    if (!g_log) return;
    va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap); fflush(g_log);
}

static char g_dir[1024];
static void init(void)
{
    g_on = 0;
#ifdef _WIN32
    const char *e = getenv("MOHF_HQMUSIC");
    const char *ini = getenv("MOHF_LAUNCHER_INI");
    int want = 1;
    if (e && e[0]) want = e[0] != '0';
    else if (ini && ini[0]) want = GetPrivateProfileIntA("Launcher", "HQMusic", 1, ini) != 0;
    if (!want) return;
#endif
    /* the folder: MOHF_HQMUSIC_DIR (the native runtime sets it), else hqmusic\ beside the running program */
    { const char *d = getenv("MOHF_HQMUSIC_DIR"); snprintf(g_dir, sizeof g_dir, "%s", d && d[0] ? d : "hqmusic"); }
    char ip[1100]; snprintf(ip, sizeof ip, "%s/index.bin", g_dir);
    FILE *f = fopen(ip, "rb");
    if (!f) return;
    g_log = fopen("mohf_music.log", "w");
    char magic[4]; uint32_t ver, nf, ne;
    if (fread(magic, 4, 1, f) != 1 || memcmp(magic, "MOHQ", 4) || fread(&ver, 4, 1, f) != 1 || fread(&nf, 4, 1, f) != 1 ||
        fread(&ne, 4, 1, f) != 1 || ver != 1) { fclose(f); logf_("bad index\n"); return; }
    g_files = calloc(nf, sizeof(File)); g_ent = malloc((size_t)ne * sizeof(Entry));
    for (uint32_t i = 0; i < nf; i++)
        if (fread(g_files[i].name, 32, 1, f) != 1 || fread(&g_files[i].frames, 4, 1, f) != 1) { fclose(f); return; }
    if (fread(g_ent, sizeof(Entry), ne, f) != ne) { fclose(f); logf_("short index\n"); return; }
    fclose(f);
    g_nfiles = nf; g_nent = ne; g_on = 1;
    logf_("HQ music: %u pieces, %u blocks\n", nf, ne);
}

static const int16_t *pcm(int fid)
{
    File *fl = &g_files[fid];
    if (fl->pcm || fl->tried) return fl->pcm;
    fl->tried = 1;
#ifdef _WIN32
    char path[1100]; snprintf(path, sizeof path, "%s/%.31s.pcm", g_dir, fl->name);
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) { logf_("missing %s\n", path); return NULL; }
    LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
    if ((uint64_t)sz.QuadPart < (uint64_t)fl->frames * 4) { CloseHandle(h); logf_("short %s\n", path); return NULL; }
    HANDLE m = CreateFileMappingA(h, NULL, PAGE_READONLY, 0, 0, NULL);
    if (m) fl->pcm = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(h);
    logf_("playing %s\n", fl->name);
#endif
    return fl->pcm;
}

static const Entry *find(uint64_t h)
{
    uint32_t lo = 0, hi = g_nent;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (g_ent[mid].hash < h) lo = mid + 1; else hi = mid; }
    return lo < g_nent && g_ent[lo].hash == h ? &g_ent[lo] : NULL;
}

static Slot *slot(uint32_t state, int make)
{
    for (int i = 0; i < 64; i++) if (g_slot[i].state == state) return &g_slot[i];
    if (!make) return NULL;
    for (int i = 0; i < 64; i++) if (!g_slot[i].state) { memset(&g_slot[i], 0, sizeof(Slot)); g_slot[i].state = state; g_slot[i].file = -1; return &g_slot[i]; }
    return NULL;
}

/* 80168A28: the decoder is handed a block. w = the first 32 bytes of its channel data, n = its samples. */
void mohf_music_block(uint32_t state, const uint32_t *w, uint32_t n)
{
    if (g_on < 0) init();
    if (!g_on) return;
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 8; i++)
        for (int k = 3; k >= 0; k--) { h ^= (w[i] >> (8 * k)) & 0xFF; h *= 0x100000001b3ull; }
    const Entry *e = find(h);
    d_blk++; if (!e) d_blkmiss++; else if (e->amb) d_blkamb++; else if (e->n != n) d_nmis++;
    Slot *s = slot(state, e != NULL);
    if (!s) return;
    if (e && !e->amb && e->n == n) { s->file = e->file; s->ch = e->ch; s->start = e->pos; s->n = n; return; }
    /* the same bytes in several places (silence): carry on from the block before, if it was music */
    if (e && e->amb && s->file >= 0 && s->start + s->n + n <= g_files[s->file].frames) { s->start += s->n; s->n = n; return; }
    s->file = -1;
}

/* 80168A60: the decoder is asked for samples into out; left = samples of the block not yet decoded. */
void mohf_music_dec_begin(uint32_t state, uint32_t out, uint32_t left)
{
    if (g_on <= 0) return;
    Slot *s = slot(state, 0);
    if (s && s->file >= 0 && left > s->n) d_left++;
    if (!s || s->file < 0 || left > s->n) { if (s) s->pending = s->fixok = 0; return; }
    s->out = out; s->pos = s->start + (s->n - left); s->pending = s->fixok = 1;
}

/* The decoder (80168828) puts its predictor history, its last two decoded samples, in front of where it
 * decodes whole frames: out[-2] and out[-1] when it starts on a fresh frame. The resampler that called it
 * keeps its own last input samples there (801671B8), here the soundtrack's, so the game's own samples got
 * back into the music once every few frames: the crackle. Native hooks (inject_native.txt) note those two
 * words when the decoder starts (mohf_music_pre) and, when it returns, put back any it changed while the
 * soundtrack plays for that stream (mohf_music_fixpre gives the addresses and the words noted). */
void mohf_music_pre(uint32_t state, uint32_t m2, uint32_t m1)
{
    if (g_on <= 0) return;
    Slot *s = slot(state, 0);
    if (s) { s->pre[0] = m2; s->pre[1] = m1; }
}

int mohf_music_fixpre(uint32_t state, uint32_t *addr, uint32_t *old)
{
    if (g_on <= 0) return 0;
    Slot *s = slot(state, 0);
    if (!s || !s->fixok) return 0;
    s->fixok = 0;
    for (int k = 0; k < 2; k++) { addr[k] = s->out - 8 + 4 * k; old[k] = s->pre[k]; }
    return 2;
}

/* the decoder returns n samples: the soundtrack's samples to write over them (floats as bits), or NULL */
const uint32_t *mohf_music_dec_end(uint32_t state, uint32_t n, uint32_t *out)
{
    if (g_on <= 0) return NULL;
    Slot *s = slot(state, 0);
    d_calls++; diag();
    if (!s) { d_noslot++; return NULL; }
    if (!s->pending) { d_nopend++; return NULL; }
    s->pending = 0;
    if (n == 0 || n > 8192) return NULL;
    const int16_t *p = pcm(s->file);
    if (!p || s->pos + n > g_files[s->file].frames) { d_range++; return NULL; }
    { int si = (int)(s - g_slot); if (d_lastfile[si] == s->file + 1 && d_lastend[si] != s->pos) d_jump++; d_lastfile[si] = s->file + 1; d_lastend[si] = s->pos + n; }
    d_hq++;
    for (uint32_t i = 0; i < n; i++) g_buf[i] = (float)p[2 * (s->pos + i) + s->ch];
    *out = s->out;
    return (const uint32_t *)g_buf;
}
