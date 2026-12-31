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
 * A routine can also go back with a plain P-relative JMP or a conditional jump to a fixed address, or
 * the JPL can have its own return address as its target (to get the address of the words after it).
 * That closes the innermost call too, with one exception: when the same routine is open further out.
 * A routine that calls itself may jump past that JPL, to the return address of its own caller, and
 * that jump is inside the routine. A routine with several callers cannot go back to a fixed address
 * anyway.
 *
 * What is not seen: that a routine is open further out, when the debugger attached after that call.
 * Such a jump then closes the inner call too early.
 *
 * Used on the CPU's own thread, and by the debugger thread only while it holds the CPU. */

/* One open call. The number grows with every call of the run and is never used again. */
typedef struct
{
    uint64_t number;
    int32_t pcr;   /* the program: PCR of the level, ring bits removed (BKPT_PCR_MASK) */
    uint16_t link; /* the return address, what JPL put into L */
    uint16_t pc;   /* where the JPL is */
    uint16_t entry; /* where it went */
} CpuCall;

/**
 * @brief Forget all calls.
 * @param from_start true when the program starts now, so that no call is open; false when it has
 *        run without being followed (the debugger attaches to it) and calls may be open unseen.
 */
void cpu_calls_reset(bool from_start);

/**
 * @brief Whether an instruction can open or close a call at all: a test of its opcode group that is
 *        cheap enough for every instruction.
 * @param operand The instruction.
 * @return true for JMP (0124000), the conditional jumps (0130000), JPL (0134000), the group of
 *         LEAVE, ELEAV and EXR (0140000) and the register operations (0144000), which follow each
 *         other; false when cpu_calls_follow has nothing to do.
 */
static inline bool cpu_calls_concerns(uint16_t operand)
{
    return (uint16_t)(operand - 0124000u) < 0024000u;
}

/**
 * @brief Follow one instruction that has been carried out. Called for every one that
 *        cpu_calls_concerns names while the debugger is on.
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
