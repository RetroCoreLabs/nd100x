/*
 * cpu_calls.c - Which routine calls are open, for the debugger's step over and step out.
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

#include "cpu_calls.h"

#include <string.h>

#include "cpu_types.h"

#define CALL_LEVELS 16
#define CALLS_MAX   256 /* open calls kept for a level; the outermost goes when there are more */

typedef struct
{
    CpuCall calls[CALLS_MAX]; /* the innermost is the last one */
    int count;
    bool whole; /* followed from the start, and none dropped: a call that is open is here */
} LevelCalls;

/* One set for the process, as the breakpoints (g_breakpoint_mgr): the debugger is on one CPU. */
static LevelCalls s_levels[CALL_LEVELS];
static uint64_t s_next_number = 1;

void cpu_calls_reset(bool from_start)
{
    for (int i = 0; i < CALL_LEVELS; i++)
    {
        s_levels[i].count = 0;
        s_levels[i].whole = from_start;
    }
}

/// @brief Whether an instruction sets P to an address it has computed or fetched
static bool is_computed_jump(uint16_t operand)
{
    if ((operand & 0xF800u) == 0124000)
    {
        return (operand & 03400u) != 0; /* JMP with ,X or I or ,B */
    }
    if ((operand & 0174000u) == 0144000)
    {
        return (operand & 7u) ==
               2u; /* a register operation (COPY, RADD, ...) with P as destination */
    }
    return operand == 0140136 || operand == 0140137 /* LEAVE, ELEAV */
           || (operand & 0177707u) == 0140600;      /* EXR: the instruction is in a register */
}

/// @brief Whether an instruction jumps to a fixed address near it: JMP without ,X I ,B, or a conditional jump
static bool is_fixed_jump(uint16_t operand)
{
    return (operand & 0177400u) == 0124000 /* JMP */
           || (operand & 0174000u) == 0130000; /* JAP, JAN, JAZ, JAF, JPC, JNC, JXZ, JXN */
}

/// @brief Whether an address is where a call comes back: its link, or one word after it (a skip return)
static bool is_return_of(const CpuCall *call, uint16_t to)
{
    return to == call->link || to == (uint16_t)(call->link + 1);
}

/// @brief Close the innermost call of a program when a jump to a fixed address is its return
static void follow_fixed_jump(LevelCalls *level, int32_t pcr, uint16_t to)
{
    int inner = level->count - 1;
    while (inner >= 0 && level->calls[inner].pcr != pcr)
    {
        inner--;
    }
    if (inner < 0 || !is_return_of(&level->calls[inner], to) || to == level->calls[inner].entry)
    {
        return; /* a routine that starts one word after the link may jump back to its start */
    }
    for (int i = inner - 1; i >= 0; i--)
    {
        if (level->calls[i].pcr == pcr && level->calls[i].entry == level->calls[inner].entry)
        {
            return; /* the routine calls itself: a jump inside it (cpu_calls.h) */
        }
    }
    level->count--;
    memmove(&level->calls[inner], &level->calls[inner + 1],
            (size_t)(level->count - inner) * sizeof(level->calls[0]));
}

void cpu_calls_follow(uint16_t pc, int pil, uint16_t operand)
{
    LevelCalls *const level = &s_levels[pil & 15];

    const uint16_t to = g_reg->reg[pil][_P];
    const int32_t pcr = (int32_t)(g_reg->reg_PCR[pil] & BKPT_PCR_MASK);

    if ((operand & 0xF800u) == 0134000) /* JPL */
    {
        if (level->count == CALLS_MAX)
        {
            memmove(&level->calls[0], &level->calls[1], (CALLS_MAX - 1) * sizeof(level->calls[0]));
            level->count--;
            level->whole = false;
        }
        CpuCall *const call = &level->calls[level->count++];
        call->number = s_next_number++;
        call->pcr = pcr;
        call->link = (uint16_t)(pc + 1);
        call->pc = pc;
        call->entry = to;
        if (to == call->link)
        {
            level->count--; /* it is at its return address already (one word on may be a routine) */
        }
        return;
    }
    if (level->count == 0)
    {
        return;
    }
    if (is_fixed_jump(operand))
    {
        follow_fixed_jump(level, pcr, to);
        return;
    }
    if (!is_computed_jump(operand))
    {
        return;
    }
    for (int i = level->count - 1; i >= 0; i--)
    {
        const CpuCall *const call = &level->calls[i];
        if (call->pcr == pcr && is_return_of(call, to))
        {
            /* The calls inside it are over too, but only those of this program: another program on
             * the same level (its own page tables) has its own calls. */
            int kept = i;
            for (int k = i + 1; k < level->count; k++)
            {
                if (level->calls[k].pcr != pcr)
                {
                    level->calls[kept++] = level->calls[k];
                }
            }
            level->count = kept;
            return;
        }
    }
}

uint64_t cpu_calls_next_number(void)
{
    return s_next_number;
}

bool cpu_calls_innermost(int pil, int32_t pcr, CpuCall *call)
{
    const LevelCalls *const level = &s_levels[pil & 15];
    for (int i = level->count - 1; i >= 0; i--)
    {
        if (level->calls[i].pcr == pcr)
        {
            *call = level->calls[i];
            return true;
        }
    }
    return false;
}

bool cpu_calls_open_from(int pil, int32_t pcr, uint64_t number)
{
    const LevelCalls *const level = &s_levels[pil & 15];
    /* the numbers grow towards the innermost call */
    for (int i = level->count - 1; i >= 0 && level->calls[i].number >= number; i--)
    {
        if (level->calls[i].pcr == pcr)
        {
            return true;
        }
    }
    return false;
}

bool cpu_calls_none(int pil)
{
    const LevelCalls *const level = &s_levels[pil & 15];
    return level->whole && level->count == 0;
}
