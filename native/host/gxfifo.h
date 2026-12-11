#ifndef MOHF_GXFIFO_H
#define MOHF_GXFIFO_H
#include "core/cpu.h"
#include <stdio.h>
void gx_fifo_bytes(const u8 *p, u32 n, CPUState *c);
void gx_vi_frame(u64 frame);
void gx_report(FILE *f);
void gx_pe_finish(void);
void gx_pe_token(u16 t, int irq);
#endif
