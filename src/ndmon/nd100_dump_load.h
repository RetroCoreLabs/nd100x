/*
 * nd100_dump_load.h - the dump of an ended program read into a CPU, for the debugger.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The file is ndmonlib's (mon_dump.h, ndmonlib docs/dump-files.md); nd100_dump.c writes the CPU's
 * part. Built with ndmonlib only.
 */
#ifndef ND100_DUMP_LOAD_H
#define ND100_DUMP_LOAD_H

#include <stddef.h>
#include <stdint.h>

#include "cpu_types.h"

/* What nd100_dump_load gives; nd100_dump_unload takes it back. */
typedef struct Nd100LoadedDump
{
    char text[8192];  /* why the program ended, one line or several */
    char program[64]; /* its name */
    bool cut;         /* not all of its memory is here (the size limit) */
    Nd100Cpu *cpu;    /* the CPU it is in */
    uint8_t *here;    /* a bit for every physical page the dump holds (Nd100Cpu.pages_here) */
} Nd100LoadedDump;

/**
 * @brief Read a dump into the CPU the calling thread works with: memory, page tables, registers; P is
 *        the instruction that failed. The CPU is fresh (cpu_new, or nd100_run_machine_start) and has run
 *        nothing; it is left paused and runs nothing.
 *
 * @param path    The host path of the file.
 * @param out     What was read.
 * @param why     Filled when it is refused.
 * @param why_max Its size.
 * @return 0, or -1 (why; the CPU may hold a part of the dump and is to be ended).
 */
int nd100_dump_load(const char *path, Nd100LoadedDump *out, char *why, size_t why_max);

/**
 * @brief Give back what nd100_dump_load allocated.
 * @param d May be empty.
 */
void nd100_dump_unload(Nd100LoadedDump *d);

#endif /* ND100_DUMP_LOAD_H */
