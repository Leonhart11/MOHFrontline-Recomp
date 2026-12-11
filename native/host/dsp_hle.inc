/* DSP, high level. The DSP's boot ROM and the audio microcode the game uploads are answered here by mail,
 * the way the real ones talk to the CPU. Milestone 1: the boot handshake and the AX mail protocol, with the
 * command lists acknowledged but not mixed yet. Included from main.c. */
enum { DSP_ROM, DSP_AX };
static int dsp_state = DSP_ROM;
static u32 dsp_param, dsp_cmdlist_size, dsp_boot[8];
static u32 dsp_mail_queue[16]; static int dsp_mq_n;
static FILE *dsp_log;

static void dsp_push(u32 m, int irq)
{
    if (dsp_log) fprintf(dsp_log, "%10.4f DSP->CPU %08X\n", cycles / (double)CPU_HZ, m);
    if (!(dsp_mbox_from[0] & 0x8000)) { dsp_mbox_from[0] = (u16)(m >> 16) | 0x8000; dsp_mbox_from[1] = (u16)m; }
    else if (dsp_mq_n < 16) dsp_mail_queue[dsp_mq_n++] = m;
    if (irq) { dsp_csr |= 0x80; dsp_update_int(); }
}
static void dsp_hle_mail_read(void)
{
    if (dsp_mq_n) { u32 m = dsp_mail_queue[0]; memmove(dsp_mail_queue, dsp_mail_queue + 1, --dsp_mq_n * 4);
        dsp_mbox_from[0] = (u16)(m >> 16) | 0x8000; dsp_mbox_from[1] = (u16)m; }
}
static void dsp_hle_reset(void)
{
    { static int want = -1; if (want < 0) want = getenv("MOHF_DSPLOG") != NULL; if (!dsp_log && want) dsp_log = fopen("dsp.log", "w"); }   /* debugging only */
    dsp_state = DSP_ROM; dsp_param = 0; dsp_mq_n = 0; dsp_mbox_from[0] = 0;
    dsp_csr &= ~1u;
    dsp_push(0x8071FEED, 0);
}
static void dsp_hle_unhalt(void)
{
    /* out of reset and halt: the boot ROM greets the CPU again */
    if (dsp_state == DSP_ROM) { dsp_mq_n = 0; dsp_mbox_from[0] = 0; dsp_push(0x8071FEED, 0); }
}
void ax_cmdlist(CPUState *c, u32 a);
static void dsp_ax_cmdlist(u32 addr, u32 size)
{
    ax_cmdlist(&cpu, addr);
    static int n; n++;
    if (n == 18000 && dsp_log) {    /* ~12 s in: dump the voice list */
        u32 pb = 0;
        for (u32 i = 0; i + 1 < size / 2 && i < 64; i++) if (mem_read16(&cpu, addr + 2 * i) == 2) { pb = (u32)mem_read16(&cpu, addr + 2 * i + 2) << 16 | mem_read16(&cpu, addr + 2 * i + 4); break; }
        for (int k = 0; pb && k < 64; k++) {
            fprintf(dsp_log, "PB %08X:", pb);
            for (u32 i = 0; i < 0xC0; i += 2) fprintf(dsp_log, "%s%04X", i % 32 ? " " : "\n   ", mem_read16(&cpu, pb + i));
            fprintf(dsp_log, "\n");
            pb = (u32)mem_read16(&cpu, pb) << 16 | mem_read16(&cpu, pb + 2);
        }
    }
    if (n >= 3 || !dsp_log) return;
    fprintf(dsp_log, "cmdlist %08X size %X:", addr, size);
    for (u32 i = 0; i < 0x60; i += 2) fprintf(dsp_log, " %04X", mem_read16(&cpu, addr + i));
    fprintf(dsp_log, "\n");
}
static void dsp_hle_mail_to(u32 m)
{
    { static int want = -1; if (want < 0) want = getenv("MOHF_DSPLOG") != NULL; if (!dsp_log && want) dsp_log = fopen("dsp.log", "w"); }   /* debugging only */
    if (dsp_log) fprintf(dsp_log, "%10.4f CPU->DSP %08X\n", cycles / (double)CPU_HZ, m);
    dsp_mbox_to[0] &= 0x7FFF;
    if (dsp_state == DSP_ROM) {
        if (!dsp_param) { if ((m & 0xFFFF0000u) == 0x80F30000u) dsp_param = m; return; }
        switch (dsp_param) {
        case 0x80F3A001: dsp_boot[0] = m; break;            /* ucode in main memory */
        case 0x80F3A002: dsp_boot[1] = m & 0xFFFF; break;   /* its length */
        case 0x80F3B002: dsp_boot[2] = m & 0xFFFF; break;
        case 0x80F3C002: dsp_boot[3] = m & 0xFFFF; break;
        case 0x80F3D001: dsp_boot[4] = m & 0xFFFF;          /* start: run the microcode */
            if (dsp_log) fprintf(dsp_log, "boot ucode at %08X len %X iram %X dram %X pc %X\n", dsp_boot[0], dsp_boot[1], dsp_boot[3], dsp_boot[2], dsp_boot[4]);
            if (dsp_log) { FILE *u = fopen("ucode.bin", "wb"); if (u) { fwrite(cpu.ram + (dsp_boot[0] & 0x01FFFFFFu), 1, dsp_boot[1], u); fclose(u); } }
            dsp_state = DSP_AX; dsp_push(0xDCD10000, 1); break;
        }
        dsp_param = 0;
        return;
    }
    /* AX */
    if (dsp_cmdlist_size) { dsp_ax_cmdlist(m, dsp_cmdlist_size); dsp_cmdlist_size = 0; dsp_push(0xDCD10002, 1); return; }
    if ((m & 0xFFFF0000u) == 0xBABE0000u) { dsp_cmdlist_size = m & 0xFFFF; return; }
    if (m == 0xCDD10000u) { dsp_push(0xDCD10001, 1); return; }
}
