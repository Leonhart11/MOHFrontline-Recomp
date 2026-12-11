/* ---------------- save states ----------------
 * The whole machine at a point between two slices (no guest code is running, every register is in the CPU
 * struct): CPU, main RAM, ARAM, the locked cache, and every piece of hardware state the host keeps (timers and
 * scheduled events, PI/VI/SI/DI/EXI/DSP/AI/ARAM registers, the DSP mail state, the GX FIFO and GX registers, the
 * memory card's command state). The memory card's contents are not part of a state (as in Dolphin): loading an
 * old state does not undo saves. F5 saves, F7 loads, F6 picks the slot (1-9); files in states\ next to the exe.
 * Included from main.c. */
#define SS_VERSION 1
static FILE *ss_f; static int ss_save, ss_ok;
static void ss_io(void *p, size_t n)
{
    if (!ss_ok || !n) return;
    if (ss_save) { if (fwrite(p, 1, n, ss_f) != n) ss_ok = 0; } else if (fread(p, 1, n, ss_f) != n) ss_ok = 0;
}
#define SSV(x) ss_io(&(x), sizeof(x))
static EvFn const ss_fns[] = { vi_di_fire, vi_field, vi_retrace, mc_done, si_done, di_done, aid_done };
int g_state_req, g_state_slot = 1; static double g_state_shown; static char g_state_msg[64];
extern u32 interp_sprg[4];
void ax_state(void (*io)(void *, size_t));
void gx_fifo_state(void (*io)(void *, size_t), int save);
void gxr_state(void (*io)(void *, size_t), int save);

static void ss_body(void)
{
    /* CPU: the data part of the struct (everything before the host's callbacks and pointers), the cycle counter */
    ss_io(&cpu, offsetof(CPUState, external_read)); SSV(cpu.downcount); SSV(cpu.cycle_budget);
    ss_io(cpu.ram, cpu.ram_size); ss_io(aram, ARAM_SIZE); ss_io(lcache, sizeof lcache);
    SSV(cycles); SSV(tb_frac); SSV(dec_base); SSV(dec_tb); SSV(dec_armed);
    for (int i = 0; i < 64; i++) {              /* events: the handler as an index */
        int fi = -1; if (ss_save) for (unsigned k = 0; k < sizeof ss_fns / sizeof ss_fns[0]; k++) if (evs[i].fn == ss_fns[k]) fi = (int)k;
        SSV(evs[i].when); SSV(evs[i].arg); SSV(evs[i].used); SSV(fi);
        if (!ss_save) evs[i].fn = fi >= 0 && fi < (int)(sizeof ss_fns / sizeof ss_fns[0]) ? ss_fns[fi] : NULL;
        if (!ss_save && !evs[i].fn) evs[i].used = 0;
    }
    SSV(pi_cause); SSV(pi_mask); SSV(pi_fifo_base); SSV(pi_fifo_end); SSV(pi_fifo_wp);
    SSV(vi_regs); SSV(vi_di); SSV(vi_frame); SSV(vi_frame_start);
    SSV(si_poll); SSV(si_out); SSV(si_inh); SSV(si_inl); SSV(si_comcsr); SSV(si_sr); SSV(si_exilk); SSV(si_buf);
    SSV(di_sr); SSV(di_cvr); SSV(di_cmd); SSV(di_mar); SSV(di_len); SSV(di_cr); SSV(di_imm); SSV(di_cfg);
    SSV(exi_csr); SSV(exi_mar); SSV(exi_len); SSV(exi_cr); SSV(exi_data); SSV(exi_ipl_addr); SSV(exi_ipl_cmd); SSV(exi_ipl_off); SSV(sram);
    SSV(dsp_csr); SSV(dsp_mbox_to); SSV(dsp_mbox_from); SSV(ar_mm); SSV(ar_ar); SSV(ar_cnt); SSV(aid_start); SSV(aid_ctrl); SSV(aid_left);
    SSV(ar_size); SSV(ar_mode); SSV(ai_cr); SSV(ai_vr); SSV(ai_it); SSV(aid_running);
    SSV(dsp_state); SSV(dsp_param); SSV(dsp_cmdlist_size); SSV(dsp_boot); SSV(dsp_mail_queue); SSV(dsp_mq_n);
    SSV(cp_regs); SSV(pe_ctrl); SSV(pe_token); SSV(wgp); SSV(wgp_n); SSV(misc_spr);
    SSV(mc_cmd); SSV(mc_status); SSV(mc_pos); SSV(mc_addr); SSV(mc_rd); SSV(mc_irq_en); SSV(mc_cs);
    SSV(interp_sprg);
    ax_state(ss_io);
    gx_fifo_state(ss_io, ss_save);
    if (g_gxr_on) { extern void gxt_sync(void); gxt_sync(); gxr_state(ss_io, ss_save); }
}
static void ss_path(char *p, size_t n, int slot)
{
    const char *e = getenv("MOHF_STATE_DIR");
    if (e && e[0]) { snprintf(p, n, "%s/state%d.mohfs", e, slot); return; }
#ifdef _WIN32
    snprintf(p, n, "%s\\states", g_build); CreateDirectoryA(p, NULL); snprintf(p, n, "%s\\states\\state%d.mohfs", g_build, slot);
#else
    snprintf(p, n, "%s/states", g_build); mkdir(p, 0777); snprintf(p, n, "%s/states/state%d.mohfs", g_build, slot);
#endif
}
/* the header: the format version and the sizes a state depends on (a state from another build of the runtime
 * with a different layout is refused rather than loaded wrong) */
static int ss_header(void)
{
    char magic[8] = "MOHFSS"; u32 h[6] = { SS_VERSION, (u32)offsetof(CPUState, external_read), cpu.ram_size, ARAM_SIZE, (u32)sizeof evs, (u32)g_gxr_on };
    char m2[8]; u32 h2[6];
    if (ss_save) { ss_io(magic, 8); ss_io(h, sizeof h); return ss_ok; }
    ss_io(m2, 8); ss_io(h2, sizeof h2);
    return ss_ok && !memcmp(m2, magic, 8) && !memcmp(h, h2, sizeof h);
}
static void state_save(int slot)
{
    char p[1200], tmp[1210]; ss_path(p, sizeof p, slot); snprintf(tmp, sizeof tmp, "%s.tmp", p);
    ss_f = fopen(tmp, "wb"); ss_save = 1; ss_ok = ss_f != NULL;
    if (ss_ok) { ss_header(); ss_body(); if (fclose(ss_f)) ss_ok = 0; }
    if (ss_ok) {
#ifdef _WIN32
        ss_ok = MoveFileExA(tmp, p, MOVEFILE_REPLACE_EXISTING) != 0;
#else
        ss_ok = rename(tmp, p) == 0;
#endif
    } else remove(tmp);
    snprintf(g_state_msg, sizeof g_state_msg, ss_ok ? "state %d saved" : "state %d: could not save", slot);
    fprintf(stderr, "%s (%s)\n", g_state_msg, p);
}
static void state_load(int slot)
{
    char p[1200]; ss_path(p, sizeof p, slot);
    ss_f = fopen(p, "rb"); ss_save = 0; ss_ok = ss_f != NULL;
    if (!ss_ok) { snprintf(g_state_msg, sizeof g_state_msg, "state %d: none saved", slot); fprintf(stderr, "%s\n", g_state_msg); return; }
    if (!ss_header()) { fclose(ss_f); snprintf(g_state_msg, sizeof g_state_msg, "state %d: from another version", slot); fprintf(stderr, "%s\n", g_state_msg); return; }
    if (g_gxr_on) { extern void glq_finish(void); extern int glq_active(void); if (glq_active()) glq_finish(); }
    ss_body(); fclose(ss_f);
    if (!ss_ok) { snprintf(g_state_msg, sizeof g_state_msg, "state %d: damaged file", slot); fprintf(stderr, "%s\n", g_state_msg); host_fatal(&cpu, "save state %d could not be read completely", slot); }
    /* host-side bookkeeping that follows the emulated clock */
    if (g_window) g_rt_start = plat_time() - cycles / (double)CPU_HZ;
    g_last_copy_cycles = cycles; dcache_i = -1; g_slice_break = 1;
    snprintf(g_state_msg, sizeof g_state_msg, "state %d loaded", slot); fprintf(stderr, "%s\n", g_state_msg);
}
static void state_requests(void)
{
    int r = g_state_req; if (!r) return; g_state_req = 0;
    if (r == 1) state_save(g_state_slot);
    else if (r == 2) state_load(g_state_slot);
    else { g_state_slot = g_state_slot % 9 + 1; snprintf(g_state_msg, sizeof g_state_msg, "state slot %d (F5 save, F7 load)", g_state_slot); }
    g_state_shown = (g_window ? plat_time() - g_rt_start : 0) + 3;
}
double ss_shown(void) { return g_state_shown; }
const char *ss_msg(void) { return g_state_msg; }
