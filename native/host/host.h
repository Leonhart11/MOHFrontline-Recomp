/* Native host for the recompiled game: no Dolphin. */
#ifndef MOHF_HOST_H
#define MOHF_HOST_H
#include "core/cpu.h"
#include "StaticRecompABI.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* interp.c */
int interp_one(CPUState *c, u32 raw, u32 cia);
int interp_run(CPUState *c, int n, const StaticRecompModuleDesc *m);
void host_instruction_fallback(CPUState *c, u32 raw, u32 cia);
u32 host_spr_read(CPUState *c, u32 spr);
void host_spr_write(CPUState *c, u32 spr, u32 v);
u32 host_fetch(CPUState *c, u32 pc);

/* main.c */
void host_fatal(CPUState *c, const char *fmt, ...) __attribute__((noreturn));
int host_covered(u32 pc);
u32 dec_read(CPUState *c);
void dec_write(CPUState *c, u32 v);
u32 host_misc_spr_read(u32 spr);
void host_misc_spr_write(CPUState *c, u32 spr, u32 v);
void host_cache_op(CPUState *c, u32 xo, u32 ea);
extern int g_verbose;
const StaticRecompModuleDesc *staticrecomp_get_module(void);
#endif
