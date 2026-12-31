/*
 * cpu_calls.h - Which routine calls are open, for the debugger's step over and step out.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * This file is originated from the nd100x project.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program (in the main directory of the nd100em
 * distribution in the file COPYING); if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef CPU_CALLS_H
#define CPU_CALLS_H

#include <stdbool.h>
#include <stdint.h>

/* The ND-100 has no call stack in hardware: JPL puts the return address in the L register, and a
 * routine that calls another one saves L itself, each language in its own way. A step over a
 * routine that calls itself comes past the return address once for every inner return, and only
 * the last one ends the step. So the calls are followed while the debugger is on: a JPL opens a
 * call, and a jump to a computed address (EXIT and every other register operation that writes P,
 * LEAVE, ELEAV, EXR, a JMP that is indirect, indexed or B-relative) that lands at the return
 * address of an open call, or one word after it (a skip return), closes it and all calls inside it.
 *
 * What is not seen: a routine that goes back with a plain P-relative JMP to a fixed address. Such a
 * jump is not told apart from a jump inside the routine, so its call stays open until a routine
 * outside it goes back.
 *
 * Used on the CPU's own thread, and by the debugger thread only while it holds the CPU. */

/* One open call. The number grows with every call of the run and is never used again. */
typedef struct
{
    uint64_t number;
    int32_t pcr;   /* the program: PCR of the level, ring bits removed (BKPT_PCR_MASK) */
    uint16_t link; /* the return address, what JPL put into L */
    uint16_t pc;   /* where the JPL is */
} CpuCall;

/**
 * @brief Forget all calls.
 * @param from_start true when the program starts now, so that no call is open; false when it has
 *        run without being followed (the debugger attaches to it) and calls may be open unseen.
 */
void cpu_calls_reset(bool from_start);

/**
 * @brief Follow one instruction that has been carried out. Called for every one while the debugger is on.
 * @param pc Where the instruction is.
 * @param pil The level it ran on, 0-15.
 * @param operand The instruction.
 */
void cpu_calls_follow(uint16_t pc, int pil, uint16_t operand);

/**
 * @brief The number the next call will get.
 * @return That number: every call opened from now on has it or a higher one.
 */
uint64_t cpu_calls_next_number(void);

/**
 * @brief The innermost open call of a program.
 * @param pil Its level, 0-15.
 * @param pcr Its PCR, ring bits removed.
 * @param call Receives the call; not written when there is none.
 * @return true when one is open.
 */
bool cpu_calls_innermost(int pil, int32_t pcr, CpuCall *call);

/**
 * @brief Whether a call with this number or a higher one is open in a program.
 * @param pil Its level, 0-15.
 * @param pcr Its PCR, ring bits removed.
 * @param number The number.
 * @return true when one is open.
 */
bool cpu_calls_open_from(int pil, int32_t pcr, uint64_t number);

/**
 * @brief Whether it is certain that no call at all is open on a level.
 * @param pil The level, 0-15.
 * @return true when the level has been followed from its start and has no open call; false when one
 *         is open, or may be unseen.
 */
bool cpu_calls_none(int pil);

#endif /* CPU_CALLS_H */
