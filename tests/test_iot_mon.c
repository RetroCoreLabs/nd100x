/*
 * test_iot_mon.c - IOT 161000B-161177B from a program: the CPU gives the privileged-instruction
 * interrupt and makes no monitor call itself.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * SINTRAN III's level-14 handler for a privileged instruction (IIC06) reads the instruction and,
 * when it is 161000B-161177B, runs monitor call (instruction AND 177B); NDInsight
 * SINTRAN/OS/13-INT14-HANDLER-DETAILED.md section 7.7. QED-1644L opens, reports and closes files
 * this way (IOT 161042B, 161064B, 161043B, measured on SINTRAN III VSX/500 L). That is the operating
 * system's work, not the CPU's: with paging on and ring 0 the CPU gives internal interrupt 6
 * (privileged instruction) and does not call the MON handler, even when one is set. A program run on
 * its own has the run library as its level 14 (nd100_run.c run_iot_monitor_call; tested in
 * test_run_end.c; nd-lang docs/ndmon-to-ndmonlib-2026-12-19.md step F).
 *
 * The instruction is run through the real dispatch table.
 */

#include <stdio.h>
#include <string.h>

#include "cpu_types.h"

static int s_failed = 0;
static int s_passed = 0;

#define CHECK(cond, msg)                                                                 \
    do                                                                                   \
    {                                                                                    \
        if (cond)                                                                        \
        {                                                                                \
            s_passed++;                                                                  \
        }                                                                                \
        else                                                                             \
        {                                                                                \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);                   \
            s_failed++;                                                                  \
        }                                                                                \
    } while (0)

static int s_calls = 0;
static uint16_t s_last = 0xFFFFu;

static void record_mon(uint16_t mon_number)
{
    s_calls++;
    s_last = mon_number;
}

/* A program: paging on (STS bit 14), PCR ring 0. */
static void run_iot(uint16_t op)
{
    memset(g_reg, 0, sizeof(*g_reg));
    g_reg->reg_STS = (uint16_t)(1u << STS_PAGING_ON);
    for (int lv = 0; lv < 16; lv++)
    {
        g_reg->reg_PCR[lv] = 0; /* ring 0 on every level */
    }
    gA = 011376;
    gT = 2;
    s_calls = 0;
    s_last = 0xFFFFu;
    g_instr_funcs[op](op);
}

int main(void)
{
    printf("=== IOT 161xxxB: the privileged-instruction interrupt, no monitor call from the CPU ===\n");
    cpu_instructions();
    cpu_set_mon_handler(record_mon);

    static const uint16_t ops[] = {0161042, 0161064, 0161177, 0161000};
    for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++)
    {
        run_iot(ops[i]);
        CHECK(s_calls == 0, "the CPU makes no monitor call for an IOT 161xxxB");
        CHECK((gIID & (1u << 6u)) != 0, "internal interrupt 6, privileged instruction, is given");
        CHECK(gA == 011376 && gT == 2u, "the registers are as they were");
    }

    cpu_set_mon_handler(NULL);
    printf("%d passed, %d failed\n", s_passed, s_failed);
    return s_failed == 0 ? 0 : 1;
}
