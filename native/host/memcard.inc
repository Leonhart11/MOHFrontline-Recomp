/* ---------------- memory card in slot A ----------------
 * A 251-block card (16 Mbit) on EXI channel 0, device 0, at the hardware level: the game's own CARD library
 * formats, mounts, reads and writes it with the real commands (ID, status, read array, page program, sector
 * and chip erase, completion interrupt). The card reports itself unlocked, which the library accepts without
 * the DSP unlock handshake, once the console's SRAM holds a matching flash ID (Dolphin's SRAM.raw is used).
 *
 * Storage is a Dolphin GCI folder (user\GC\USA\Card A next to the exe): the card image is built from the .gci
 * files at start, and once the card has been idle for half a second after a write, every file on the card is
 * written back as a .gci (and files the game deleted are removed), so saves are shared with the Dolphin-based
 * build. MOHF_CARD_DIR overrides the folder. Included from main.c. */
#define MC_BLK 0x2000u
#define MC_MBITS 16u
#define MC_SIZE (MC_MBITS * 0x20000u)              /* 2 MB: 256 blocks, 5 for the system area */
#define MC_ID MC_MBITS                             /* EXI ID: size in Mbit, 8 KB sectors, 4 latency bytes */
static u8 *mc; static int mc_on; static char mc_dir[1200];
static u8 mc_cmd, mc_status = 0x41;                /* ready, unlocked */
static u32 mc_pos, mc_addr, mc_rd; static int mc_irq_en, mc_dirty, mc_cs; static u64 mc_last_write;
static struct { char name[96]; u8 key[40]; } mc_files[128]; static int mc_nfiles;   /* .gci files and the entry each holds */

static u16 mc_be16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static void mc_put16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void mc_sums(const u8 *p, u32 words, u8 *out)     /* additive and inverse checksums */
{
    u16 a = 0, b = 0;
    for (u32 i = 0; i < words; i++) { u16 w = mc_be16(p + 2 * i); a += w; b += (u16)~w; }
    if (a == 0xFFFF) a = 0; if (b == 0xFFFF) b = 0;
    mc_put16(out, a); mc_put16(out + 2, b);
}
static int mc_sums_ok(const u8 *p, u32 words, const u8 *at) { u8 s[4]; mc_sums(p, words, s); return !memcmp(s, at, 4); }

/* the console's SRAM: Dolphin's SRAM.raw (RTC bias + 64 bytes), or Dolphin's defaults */
static void sram_load(const char *build)
{
    static const u8 def[64] = { 0x00,0x2C,0xFF,0xD0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0x2C,
        'D','O','L','P','H','I','N','S','L','O','T','A', 'D','O','L','P','H','I','N','S','L','O','T','B',
        0,0,0,0, 0,0,0,0,0,0,0,0, 0,0, 0x6E,0x6D, 0,0,0,0 };
    memcpy(sram, def, 64);
    char p[1300]; snprintf(p, sizeof p, "%s/user/GC/SRAM.raw", build);
    FILE *f = fopen(p, "rb"); u8 b[68];
    if (f) { if (fread(b, 1, 68, f) == 68) memcpy(sram, b + 4, 64); fclose(f); }
}

static void mc_format(void)
{
    memset(mc, 0xFF, MC_SIZE);
    u8 *h = mc;                                     /* header: serial from the SRAM flash ID and the format time */
    u64 t = 0x2000000000ull, r = t;
    for (int i = 0; i < 12; i++) {
        r = (r * 0x41C64E6Dull + 0x3039) >> 16; h[i] = (u8)(sram[20 + i] + (u8)r);
        r = ((r * 0x41C64E6Dull + 0x3039) >> 16) & 0x7FFF;
    }
    for (int i = 0; i < 8; i++) h[12 + i] = (u8)(t >> (56 - 8 * i));
    memcpy(h + 0x14, sram + 12, 4);                 /* SRAM counter bias */
    memset(h + 0x18, 0, 4); h[0x1B] = sram[18];     /* language */
    memset(h + 0x1C, 0, 4); mc_put16(h + 0x20, 0); mc_put16(h + 0x22, MC_MBITS); mc_put16(h + 0x24, 0);
    mc_sums(h, 0xFE, h + 0x1FC);
    for (int k = 1; k <= 2; k++) {                  /* directory, two copies */
        u8 *d = mc + k * MC_BLK; mc_put16(d + 0x1FFA, 0); mc_sums(d, 0xFFE, d + 0x1FFC);
    }
    for (int k = 3; k <= 4; k++) {                  /* block allocation table, two copies */
        u8 *b = mc + k * MC_BLK; memset(b, 0, MC_BLK);
        mc_put16(b + 4, 0); mc_put16(b + 6, (u16)(MC_SIZE / MC_BLK - 5)); mc_put16(b + 8, 4);
        mc_sums(b + 4, 0xFFE, b);
    }
}
static int mc_cur(int a, int cnt_off, int sum_from, int sum_at)   /* the valid copy with the newer update counter */
{
    u8 *x = mc + a * MC_BLK, *y = mc + (a + 1) * MC_BLK;
    int okx = mc_sums_ok(x + sum_from, 0xFFE, x + sum_at), oky = mc_sums_ok(y + sum_from, 0xFFE, y + sum_at);
    if (okx && oky) return (s16)(mc_be16(y + cnt_off) - mc_be16(x + cnt_off)) > 0 ? a + 1 : a;
    return oky ? a + 1 : okx ? a : -1;
}
static void mc_safe_name(char *o, size_t n, const u8 *e)
{
    char fn[33]; memcpy(fn, e + 8, 32); fn[32] = 0;
    for (char *c = fn; *c; c++) if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_' || *c == '.')) *c = '_';
    snprintf(o, n, "%c%c-%c%c%c%c-%s.gci", e[4], e[5], e[0], e[1], e[2], e[3], fn);
}

static void mc_load(const char *build)
{
    mc = malloc(MC_SIZE); if (!mc) return;
    const char *e = getenv("MOHF_CARD_DIR");
    if (e && e[0]) snprintf(mc_dir, sizeof mc_dir, "%s", e); else snprintf(mc_dir, sizeof mc_dir, "%s/user/GC/USA/Card A", build);
    mc_format();
    u8 *dir = mc + MC_BLK, *bat = mc + 3 * MC_BLK; int nd = 0; u32 next = 5;
#ifdef _WIN32
    char pat[1300]; snprintf(pat, sizeof pat, "%s\\*.gci", mc_dir); WIN32_FIND_DATAA fd; HANDLE hf = FindFirstFileA(pat, &fd);
    for (int more = hf != INVALID_HANDLE_VALUE; more; more = FindNextFileA(hf, &fd)) { const char *nm = fd.cFileName;
#else
    DIR *dd = opendir(mc_dir); struct dirent *de;
    while (dd && (de = readdir(dd))) { const char *nm = de->d_name; size_t l = strlen(nm); if (l < 5 || strcmp(nm + l - 4, ".gci")) continue;
#endif
        char p[1400]; snprintf(p, sizeof p, "%s/%s", mc_dir, nm);
        FILE *f = fopen(p, "rb"); if (!f) continue;
        u8 ent[64]; u32 blocks = 0;
        if (fread(ent, 1, 64, f) == 64) blocks = mc_be16(ent + 0x38);
        if (blocks && nd < 127 && next + blocks <= MC_SIZE / MC_BLK) {
            u32 got = (u32)fread(mc + next * MC_BLK, 1, blocks * MC_BLK, f);
            if (got == blocks * MC_BLK) {
                mc_put16(ent + 0x36, (u16)next);
                memcpy(dir + 64 * nd, ent, 64); nd++;
                for (u32 b = 0; b < blocks; b++) mc_put16(bat + 2 * (next + b), b + 1 < blocks ? (u16)(next + b + 1) : 0xFFFF);
                next += blocks;
                if (mc_nfiles < 128) { snprintf(mc_files[mc_nfiles].name, 96, "%s", nm); memcpy(mc_files[mc_nfiles].key, ent, 40); mc_nfiles++; }
            }
        }
        fclose(f);
    }
#ifdef _WIN32
    if (hf != INVALID_HANDLE_VALUE) FindClose(hf);
#else
    if (dd) closedir(dd);
#endif
    mc_put16(bat + 6, (u16)(MC_SIZE / MC_BLK - next)); mc_put16(bat + 8, (u16)(next - 1));
    mc_sums(dir, 0xFFE, dir + 0x1FFC); mc_sums(bat + 4, 0xFFE, bat);
    memcpy(mc + 2 * MC_BLK, dir, MC_BLK); memcpy(mc + 4 * MC_BLK, bat, MC_BLK);
    /* the console's flash ID for slot A from the card header, as Dolphin does (the header was made from it) */
    { u64 r = 0; for (int i = 0; i < 8; i++) r = r << 8 | mc[12 + i]; u8 cs = 0;
      for (int i = 0; i < 12; i++) { r = (r * 0x41C64E6Dull + 0x3039) >> 16; sram[20 + i] = (u8)(mc[i] - (u8)r); cs += sram[20 + i];
          r = ((r * 0x41C64E6Dull + 0x3039) >> 16) & 0x7FFF; }
      sram[58] = (u8)~cs; }
    mc_on = 1;
    fprintf(stderr, "memory card: %d saves from %s\n", nd, mc_dir);
}

/* every file on the card back to the folder as .gci; files no longer on the card are removed */
/* auto-save (main.c): the game's save to overwrite, the newest "MOHFLx<n>" file on the card; its number and the name
   the player gave it (the comment's second line, "Save: <name>"). -1 when there is none yet. */
static int mc_autosave_target(char *name, size_t n)
{
    name[0] = 0;
    if (!mc) return -1;
    int d = mc_cur(1, 0x1FFA, 0, 0x1FFC); if (d < 0) return -1;
    const u8 *dir = mc + d * MC_BLK; int best = -1; u32 best_t = 0;
    for (int i = 0; i < 127; i++) {
        const u8 *e = dir + i * 64;
        if (memcmp(e, "GMFE", 4) || memcmp(e + 8, "MOHFLx", 6)) continue;
        u32 t = (u32)e[0x28] << 24 | e[0x29] << 16 | e[0x2A] << 8 | e[0x2B];
        if (best >= 0 && t < best_t) continue;
        int num = atoi((const char *)e + 14); best = num; best_t = t;
        u32 blk = mc_be16(e + 0x36), co = (u32)e[0x3C] << 24 | e[0x3D] << 16 | e[0x3E] << 8 | e[0x3F];
        u32 at = blk * MC_BLK + co + 32;
        if (at + 32 <= MC_SIZE) { char c[33]; memcpy(c, mc + at, 32); c[32] = 0; const char *p = strncmp(c, "Save: ", 6) ? c : c + 6;
            snprintf(name, n, "%s", p); for (char *q = name; *q; q++) if ((u8)*q < 32) { *q = 0; break; } }
    }
    return best;
}
static void mc_export(void)
{
    mc_dirty = 0;
    if (getenv("MOHF_CARDDUMP")) { FILE *f = fopen(getenv("MOHF_CARDDUMP"), "wb"); if (f) { fwrite(mc, 1, MC_SIZE, f); fclose(f); } }
    int d = mc_cur(1, 0x1FFA, 0, 0x1FFC), b = mc_cur(3, 4, 4, 0);
    if (d < 0 || b < 0) return;                        /* mid-update or unformatted: next time */
    const u8 *dir = mc + d * MC_BLK, *bat = mc + b * MC_BLK;
#ifdef _WIN32
    CreateDirectoryA(mc_dir, NULL);
#else
    mkdir(mc_dir, 0777);
#endif
    /* the first time the native build writes to this folder: a copy of the saves as they were, in native_backup */
    { char b[1300]; snprintf(b, sizeof b, "%s/native_backup", mc_dir); FILE *t; char probe[1400]; snprintf(probe, sizeof probe, "%s/.done", b);
      if (!(t = fopen(probe, "rb"))) {
#ifdef _WIN32
          CreateDirectoryA(b, NULL);
#else
          mkdir(b, 0777);
#endif
          for (int j = 0; j < mc_nfiles; j++) {
              char src[1400], dst[1400]; snprintf(src, sizeof src, "%s/%s", mc_dir, mc_files[j].name); snprintf(dst, sizeof dst, "%s/%s", b, mc_files[j].name);
              FILE *fi = fopen(src, "rb"), *fo = fi ? fopen(dst, "wb") : NULL; u8 tb[8192]; size_t r;
              if (fi && fo) while ((r = fread(tb, 1, sizeof tb, fi)) > 0) fwrite(tb, 1, r, fo);
              if (fi) fclose(fi); if (fo) fclose(fo);
          }
          if ((t = fopen(probe, "wb"))) fclose(t);
      } else fclose(t); }
    int keep[128] = { 0 };
    for (int i = 0; i < 127; i++) {
        const u8 *e = dir + 64 * i;
        if (e[0] == 0xFF && e[1] == 0xFF && e[2] == 0xFF && e[3] == 0xFF) continue;
        u32 n = mc_be16(e + 0x38), blk = mc_be16(e + 0x36);
        if (!n || n > 256) continue;
        u8 *buf = malloc(64 + (size_t)n * MC_BLK); if (!buf) continue;
        memcpy(buf, e, 64); int ok = 1;
        for (u32 k = 0; k < n; k++) {
            if (blk < 5 || blk >= MC_SIZE / MC_BLK) { ok = 0; break; }
            memcpy(buf + 64 + (size_t)k * MC_BLK, mc + blk * MC_BLK, MC_BLK); blk = mc_be16(bat + 2 * blk);
        }
        char name[96] = ""; int fi = -1;
        for (int j = 0; j < mc_nfiles; j++) if (!memcmp(mc_files[j].key, e, 40)) { fi = j; snprintf(name, sizeof name, "%s", mc_files[j].name); break; }
        if (fi < 0) { mc_safe_name(name, sizeof name, e); if (mc_nfiles < 128) { fi = mc_nfiles++; snprintf(mc_files[fi].name, 96, "%s", name); memcpy(mc_files[fi].key, e, 40); } }
        if (fi >= 0) keep[fi] = 1;
        if (ok) {
            char p[1400], tmp[1410]; snprintf(p, sizeof p, "%s/%s", mc_dir, name); snprintf(tmp, sizeof tmp, "%s.tmp", p);
            FILE *f = fopen(tmp, "wb");
            if (f) { size_t w = fwrite(buf, 1, 64 + (size_t)n * MC_BLK, f); fclose(f);
                if (w == 64 + (size_t)n * MC_BLK) {
#ifdef _WIN32
                    MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING);
#else
                    rename(tmp, p);
#endif
                } else remove(tmp); }
        }
        free(buf);
    }
    for (int j = 0; j < mc_nfiles; j++) if (!keep[j]) {      /* deleted on the card (unless a file on the card now has its name) */
        int used = 0; for (int k = 0; k < mc_nfiles; k++) if (keep[k] && !strcmp(mc_files[k].name, mc_files[j].name)) used = 1;
        if (!used) { char p[1400]; snprintf(p, sizeof p, "%s/%s", mc_dir, mc_files[j].name); remove(p); }
        mc_files[j] = mc_files[--mc_nfiles]; keep[j] = keep[mc_nfiles]; j--;
    }
    fprintf(stderr, "memory card: saved to %s\n", mc_dir);
}

static void exi_update_int(void);
static void mc_done(u64 a) { (void)a; if (getenv("MOHF_CARDLOG")) fprintf(stderr, "card done: irq %d csr %08X pi_mask %08X msr %08X (%.3f s)\n", mc_irq_en, exi_csr[0], pi_mask, cpu.msr, cycles / (double)CPU_HZ); mc_status = (u8)((mc_status | 1) & ~0x80); if (mc_irq_en) { exi_csr[0] |= 2; exi_update_int(); } }
static void mc_busy(void) { mc_status = (u8)((mc_status | 0x80) & ~1); mc_dirty = 1; mc_last_write = cycles; schedule(CPU_HZ / 4000, mc_done, 0); }
static void mc_select(void) { mc_pos = 0; mc_rd = 0; }
static void mc_deselect(void)
{
    if (!mc_pos) return;
    { static int lg = -1; if (lg < 0) lg = getenv("MOHF_CARDLOG") != NULL; if (lg) fprintf(stderr, "card %02X addr %06X bytes %u read %u status %02X irq %d (%.3f s)\n", mc_cmd, mc_addr, mc_pos, mc_rd, mc_status, mc_irq_en, cycles / (double)CPU_HZ); }
    switch (mc_cmd) {
    case 0x89: mc_status &= (u8)~0x18; break;                                  /* clear status */
    case 0xF1: if (mc_pos >= 3) { memset(mc + (mc_addr % MC_SIZE & ~(MC_BLK - 1)), 0xFF, MC_BLK); mc_busy(); } break;   /* sector erase */
    case 0xF4: memset(mc, 0xFF, MC_SIZE); mc_busy(); break;                    /* chip erase */
    case 0xF2: if (mc_pos > 5) mc_busy(); break;                               /* page program */
    }
    mc_pos = 0;
}
/* one byte each way; read = the CPU is reading this byte */
static u8 mc_xfer(u8 in, int read)
{
    u8 out = 0xFF; u32 p = mc_pos++;
    if (p == 0) { mc_cmd = in; return out; }
    switch (mc_cmd) {
    case 0x00: if (p >= 2 && p < 6) out = (u8)(MC_ID >> (24 - 8 * (p - 2))); break;     /* EXI ID */
    case 0x83: if (p >= 2) out = mc_status; break;                                      /* status */
    case 0x81: if (p == 1) mc_irq_en = in & 1; break;                                   /* interrupt enable */
    case 0x52: case 0xF2: case 0xF1:
        if (p == 1) mc_addr = (u32)(in & 0x7F) << 17;
        else if (p == 2) mc_addr |= (u32)in << 9;
        else if (p == 3 && mc_cmd != 0xF1) mc_addr |= (u32)(in & 3) << 7;
        else if (p == 4 && mc_cmd != 0xF1) mc_addr |= in & 0x7Fu;
        else if (p >= 5 && mc_cmd == 0x52 && read) out = mc[(mc_addr + mc_rd++) % MC_SIZE];                       /* read array */
        else if (p >= 5 && mc_cmd == 0xF2 && !read) mc[((mc_addr & ~0x7Fu) | ((mc_addr + p - 5) & 0x7F)) % MC_SIZE] = in;  /* page program */
        break;
    }
    return out;
}
