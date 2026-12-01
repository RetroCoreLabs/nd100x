/*
 * test_iot_mon.c - shell mode: IOT 161000B-161177B from a program is a monitor call.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * SINTRAN III's level-14 handler for a privileged instruction (IIC06) reads the instruction and,
 * when it is 161000B-161177B, runs monitor call (instruction AND 177B); NDInsight
 * SINTRAN/OS/13-INT14-HANDLER-DETAILED.md section 7.7. QED-1644L opens, reports and closes files
 * this way (IOT 161042B, 161064B, 161043B, measured on SINTRAN III VSX/500 L). In the shell, with
 * a MON handler set, paging on and ring 0, the same IOT goes to the handler with that number.
 * Outside 161000B-161177B it does not.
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

static struct CpuRegs s_test_regs;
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
    memset(&s_test_regs, 0, sizeof(s_test_regs));
    g_reg = &s_test_regs;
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
    printf("=== IOT 161xxxB as a monitor call (shell mode) ===\n");
    cpu_instructions();
    cpu_set_mon_handler(record_mon);

    run_iot(0161042);
    CHECK(s_calls == 1 && s_last == 042u, "IOT 161042B is monitor call 42B");
    CHECK(gA == 011376 && gT == 2u, "the registers go to the call as they are");

    run_iot(0161064);
    CHECK(s_calls == 1 && s_last == 064u, "IOT 161064B is monitor call 64B");

    run_iot(0161177);
    CHECK(s_calls == 1 && s_last == 0177u, "IOT 161177B is monitor call 177B");

    run_iot(0161000);
    CHECK(s_calls == 1 && s_last == 0u, "IOT 161000B is monitor call 0");

    run_iot(0161200);
    CHECK(s_calls == 0, "IOT 161200B is not a monitor call");

    cpu_set_mon_handler(NULL);
    printf("%d passed, %d failed\n", s_passed, s_failed);
    return s_failed == 0 ? 0 : 1;
}
