/*
 * test_rdiv.c - RDIV (141600) with a negative dividend in AD.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * RDIV divides the 32-bit signed number in AD (A high, D low) by the source
 * register, quotient in A, remainder in D; the remainder has the sign of the
 * dividend (ND-100 Reference Manual, RDIV).
 *
 * The dividend was built as ((int)A << 16) | D. With A >= 100000B that shift
 * moves a 1 into the sign bit of int, which is undefined behaviour in C. The CI
 * sanitizer build (-fsanitize=undefined -fno-sanitize-recover) stopped on it in
 * nd120_tpe_pipe on commit dbb5604. Run under that build, this test stops on
 * the same line if the shift comes back.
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

#define OP_RDIV_B 0141630 /* RDIV with source field 3 = B */

static struct CpuRegs s_test_regs;

static void run_rdiv(uint32_t ad, uint16_t divisor)
{
    memset(&s_test_regs, 0, sizeof(s_test_regs));
    g_reg = &s_test_regs;
    gA = (uint16_t)(ad >> 16);
    gD = (uint16_t)(ad & 0xFFFFu);
    gB = divisor;
    g_instr_funcs[OP_RDIV_B]((uint16_t)OP_RDIV_B);
}

static int z_set(void)
{
    return (int)((g_reg->reg[gPIL][_STS] >> STS_ERROR_INDICATOR) & 1u);
}

int main(void)
{
    cpu_instructions();

    printf("RDIV: -7 / 2\n");
    run_rdiv(0xFFFFFFF9u, 2u);
    CHECK(gA == 0xFFFDu, "quotient -3");
    CHECK(gD == 0xFFFFu, "remainder -1, the sign of the dividend");
    CHECK(z_set() == 0, "Z not set");

    printf("RDIV: -100000 / 7\n");
    run_rdiv((uint32_t)-100000, 7u);
    CHECK(gA == (uint16_t)-14285, "quotient -14285");
    CHECK(gD == (uint16_t)-5, "remainder -5");
    CHECK(z_set() == 0, "Z not set");

    printf("RDIV: -100000 / -7\n");
    run_rdiv((uint32_t)-100000, (uint16_t)-7);
    CHECK(gA == 14285u, "quotient 14285");
    CHECK(gD == (uint16_t)-5, "remainder -5");

    printf("RDIV: 100000 / -7\n");
    run_rdiv(100000u, (uint16_t)-7);
    CHECK(gA == (uint16_t)-14285, "quotient -14285");
    CHECK(gD == 5u, "remainder 5");

    printf("RDIV: -2^31 / 1 overflows\n");
    run_rdiv(0x80000000u, 1u);
    CHECK(z_set() == 1, "Z set on overflow");

    printf("%d passed, %d failed\n", s_passed, s_failed);
    return (s_failed == 0) ? 0 : 1;
}
