/*
 * test_ident.c - IDENT when no device answers.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * A is 0 and the IOX error is raised (internal interrupt 7, IID/IIE bit 7; ND-06.014 2.2.5).
 * That A is 0 is what Norsk Data's own test programs need. TPE-MON-100-B00 and B01 (word 000100B to
 * 000126B) set A to the IDENT instruction itself, do it with EXR up to 64 times until A is 0, and print
 * "Impossible to clear IDENT on level .." when it never is. ND-06.015.02 section 6.7.4 and ND-06.029.1 say
 * "the A register is unchanged" instead.
 * The IOX error is what SCSI-TV-B00 adapter test 4 needs (overlay 1 word 014126B): it does IDENT PL11 until
 * its IOX error flag is set, and does not look at A for that. With no device registered, every level
 * must behave the same.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu_types.h"

// clang-format off
#define OP_IDENT_PL11 0143611
#define OP_IDENT_PL13 0143643
#define IOX_ERROR_BIT (1 << 7)
#define LEVEL14_BIT   (1 << 14)
// clang-format on

#define TEST_LOCAL_WORDS 0x10000

static int s_failed = 0;
static int s_checks = 0;

#define CHECK(cond, msg)                                                                 \
    do                                                                                   \
    {                                                                                    \
        s_checks++;                                                                      \
        if (!(cond))                                                                     \
        {                                                                                \
            printf("  FAIL: %s (%s:%d)\n", (msg), __FILE__, __LINE__);                   \
            s_failed++;                                                                  \
        }                                                                                \
    } while (0)


/* The ND-110 vector test's setup: zeroed registers, local memory, MMS-1 tables
 * and the dispatch table. No device is registered, so nothing answers IDENT. */
static void fixture(void)
{
    memset(g_reg, 0, sizeof(*g_reg));
    g_nd_memsize = TEST_LOCAL_WORDS;
    mms_memory_banks_init();
    g_mms_type = MMS1;
    if (!mms_create_paging_tables())
    {
        printf("  FAIL: paging tables did not allocate\n");
        s_failed++;
    }
    cpu_instructions();
}

static void run_ident(uint16_t op, uint16_t iie)
{
    gA = 0072312;
    gIID = 0;
    gIIE = iie;
    gPID = 0;
    gPC = 1;
    g_instr_funcs[op](op);
}

int main(void)
{
    printf("IDENT with no device tests\n");
    printf("==========================\n\n");

    fixture();

    /* IOX error enabled: A unchanged, IID bit 7, level 14 requested. */
    run_ident(OP_IDENT_PL11, IOX_ERROR_BIT);
    CHECK(gA == 0, "IDENT PL11, nothing on level 11: A is 0");
    CHECK((gIID & IOX_ERROR_BIT) != 0, "IDENT PL11, nothing on level 11: IOX error in IID");
    CHECK((gPID & LEVEL14_BIT) != 0, "IDENT PL11 with IIE bit 7: level 14 requested");

    /* IOX error not enabled: IID still records it, but no level 14. */
    run_ident(OP_IDENT_PL11, 0);
    CHECK(gA == 0, "IDENT PL11, IOX error disabled: A is 0");
    CHECK((gIID & IOX_ERROR_BIT) != 0, "IDENT PL11, IOX error disabled: IID bit 7 still set");
    CHECK((gPID & LEVEL14_BIT) == 0, "IDENT PL11 without IIE bit 7: no level 14");

    /* Level 13 is no exception. */
    run_ident(OP_IDENT_PL13, IOX_ERROR_BIT);
    CHECK(gA == 0, "IDENT PL13, nothing on level 13: A is 0");
    CHECK((gIID & IOX_ERROR_BIT) != 0, "IDENT PL13, nothing on level 13: IOX error in IID");
    CHECK((gPID & LEVEL14_BIT) != 0, "IDENT PL13 with IIE bit 7: level 14 requested");

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    return s_failed == 0 ? 0 : 1;
}
