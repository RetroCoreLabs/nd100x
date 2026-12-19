/*
 * cpu_guest_mon_debug.h - the guest MON trace and dump, for comparing a program under SINTRAN III
 * with the same program in the shell (ND100X_GUEST_MON_TRACE, ND100X_GUEST_MON_DUMP). Debug output
 * only: no instruction depends on it. Taken out of the MON instruction and the CPU loop (nd-lang
 * docs/ndmon-to-ndmonlib-2026-12-19.md step G).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef ND100X_CPU_GUEST_MON_DEBUG_H
#define ND100X_CPU_GUEST_MON_DEBUG_H

#include <stdint.h>

/* The call a level-1 program gave last (-1: no answer waited for) and the address after it, with its
 * A, D and T. cpu_run tests g_guest_mon_number before it calls cpu_guest_mon_trace_return. */
extern uint16_t g_guest_mon_return;
extern int g_guest_mon_number;
extern uint16_t g_guest_mon_a;
extern uint16_t g_guest_mon_d;
extern uint16_t g_guest_mon_t;

/* MON 200B (XMSG): D bytes of the user buffer at A, on stderr with the tag. */
void cpu_guest_mon_xmsg_bytes(const char *tag, uint16_t a, uint16_t d);

/* ND100X_GUEST_MON_DUMP: at the chosen MON (operand is the MON instruction), the program's memory to
 * the file. Called by the MON instruction before the call is answered. */
void cpu_guest_mon_dump_at(uint16_t operand);

/* ND100X_GUEST_MON_TRACE: the call on stderr, for a MON a level-1 program gives under SINTRAN III. */
void cpu_guest_mon_trace_call(uint16_t operand);

/* ND100X_GUEST_MON_TRACE: the answer, when level 1 runs again after the call (pre_pc and pre_pil:
 * P and the level before the next instruction). */
void cpu_guest_mon_trace_return(uint16_t pre_pc, uint16_t pre_pil);

#endif /* ND100X_CPU_GUEST_MON_DEBUG_H */
