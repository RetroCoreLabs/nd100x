/*
 * nd100_dump.h - the CPU's part of the dump of a program that a fault ended.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * The file and its form are ndmonlib's (mon_dump.h, ndmonlib docs/dump-files.md);
 * nd100_run_execute makes the dump (docs/RUN-PROGRAM-LIBRARY.md). Built with ndmonlib only.
 */
#ifndef ND100_DUMP_H
#define ND100_DUMP_H

#include <stdint.h>

#include <ndmon/mon_dump.h>

#include "nd100_run.h"

/* The form of the MAP block (docs/RUN-PROGRAM-LIBRARY.md item 12). Version 1 had no F entry. */
#define ND100_DUMP_MAP_VERSION 2u

/**
 * @brief Give the dump the registers of all levels, the tables and the memory.
 *
 * On the thread that ran the CPU, after it has stopped. Makes no ndmonlib call that touches a
 * session.
 *
 * @param d    The dump.
 * @param res  The run's result: end and text are used.
 * @param at   Address of the instruction that ended the program.
 */
void nd100_dump_cpu(MonDump *d, const Nd100RunResult *res, uint16_t at);

#endif /* ND100_DUMP_H */
