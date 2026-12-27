/*
 * test_guest_mon_trace.c - ND100X_GUEST_MON_TRACE: the XMSG buffer bytes of MON 200B XFWRI and XFREA.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * With ND100X_GUEST_MON_TRACE set, a MON given by a program on level 1 under SINTRAN (no shell
 * handler) prints one [GMON] line on stderr, and cpu_run prints [GRET] when level 1 runs again
 * after it. For MON 200B (XMSG) the function number is T bits 5-0, A the user buffer and D the
 * byte count (COSMOS Programmer Guide ND-60.164.3 appendix A; ndmonlib mon_200B_XMSGFunction.c):
 * XFWRI (7) prints the D bytes at A when it is called ([GXFWRI]), XFREA (6) when it has been
 * answered ([GXFREA]), read in level 1's D space.
 *
 * The instruction is run through the real dispatch table and the answer through cpu_run.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cpu_types.h"

#include "cpu_guest_mon_debug.h"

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

#define TEST_LOCAL_WORDS (64u * 1024u)
#define BUF_WORD 01000u
#define CODE_WORD 02000u

static FILE *s_err = NULL;
static int s_saved_stderr = -1;

/* stderr goes to a temporary file while one step runs. */
static void capture_begin(void)
{
    fflush(stderr);
    s_err = tmpfile();
    s_saved_stderr = dup(fileno(stderr));
    (void)dup2(fileno(s_err), fileno(stderr));
}

static void capture_end(char *out, size_t size)
{
    fflush(stderr);
    (void)dup2(s_saved_stderr, fileno(stderr));
    close(s_saved_stderr);
    rewind(s_err);
    size_t n = fread(out, 1, size - 1u, s_err);
    out[n] = '\0';
    fclose(s_err);
    s_err = NULL;
}

static bool s_tables = false;

static void setup(void)
{
    if (s_tables)
    {
        mms_destroy_paging_tables();
        s_tables = false;
    }
    memset(g_reg, 0, sizeof(*g_reg));
    g_nd_memsize = TEST_LOCAL_WORDS;
    mms_memory_banks_init();
    g_mms_type = MMS1;
    if (!mms_create_paging_tables())
    {
        printf("  FAIL: paging tables did not allocate\n");
        s_failed++;
    }
    s_tables = true;
    /* "HELLO!" at BUF_WORD, two bytes a word, left byte first. */
    mms_write_physical_memory((int)BUF_WORD, 0x4845u, true);
    mms_write_physical_memory((int)BUF_WORD + 1, 0x4C4Cu, true);
    mms_write_physical_memory((int)BUF_WORD + 2, 0x4F21u, true);
}

/* MON 200B given on level 1 with paging off, T = the XMSG function. */
static void give_mon200(uint16_t function)
{
    g_reg->reg_STS = (uint16_t)(1u << 8); /* level 1 */
    gA = (uint16_t)BUF_WORD;
    gD = 6;
    gT = function;
    gPC = (uint16_t)(CODE_WORD + 1u); /* P is past the MON when it runs */
    g_instr_funcs[0153200](0153200);
}

/* A MON given on level 1 by one program: its PCR (page table and ring) and its B register. */
static void give_mon_as(uint16_t instr, uint16_t pcr, uint16_t b, uint16_t a)
{
    g_reg->reg_STS = (uint16_t)(1u << 8);
    g_reg->reg_PCR[1] = pcr;
    gB = b;
    gA = a;
    gD = 0;
    gT = 0;
    gPC = (uint16_t)(CODE_WORD + 1u);
    capture_begin();
    g_instr_funcs[instr](instr);
    char discard[1024];
    capture_end(discard, sizeof discard);
}

/* Level 1 runs one instruction at p as the program with this PCR and B, with A as SINTRAN set it;
 * stderr in out. */
static void run_level1_at(uint16_t p, uint16_t pcr, uint16_t b, uint16_t a, char *out, size_t size)
{
    g_reg->reg_STS = (uint16_t)(1u << 8);
    g_reg->reg_PCR[1] = pcr;
    gB = b;
    gA = a;
    gPC = p;
    cpu_set_run_mode(CPU_RUNNING);
    capture_begin();
    (void)cpu_run(1);
    capture_end(out, size);
}

int main(void)
{
    char text[4096];

    printf("=== guest MON trace: XMSG buffer bytes ===\n");
    /* putenv, not setenv: MinGW (the Windows build) has no setenv. The string must stay. */
    static char trace_on[] = "ND100X_GUEST_MON_TRACE=1";
    (void)putenv(trace_on);
    cpu_instructions();
    setup();

    /* XFWRI: the bytes at the call. */
    capture_begin();
    give_mon200(7);
    capture_end(text, sizeof text);
    CHECK(strstr(text, "[GMON 200B]") != NULL, "the MON itself is traced");
    CHECK(strstr(text, "[GXFWRI] 6 bytes at 001000: 48 45 4C 4C 4F 21\n") != NULL,
          "XFWRI prints the D bytes at A when it is called");

    /* XFREA: nothing at the call, the bytes when level 1 runs again after the MON. */
    setup();
    capture_begin();
    give_mon200(6);
    capture_end(text, sizeof text);
    CHECK(strstr(text, "GXFREA") == NULL, "XFREA prints nothing at the call");
    CHECK(g_guest_mon_pending == 1, "the answer to MON 200B is waited for");

    /* SINTRAN has answered: level 1 runs at the address after the MON. One SAA 0 there. */
    mms_write_physical_memory((int)CODE_WORD + 1, 0170400u, true);
    g_reg->reg_STS = (uint16_t)(1u << 8);
    gPC = (uint16_t)(CODE_WORD + 1u);
    cpu_set_run_mode(CPU_RUNNING);
    capture_begin();
    (void)cpu_run(1);
    capture_end(text, sizeof text);
    CHECK(strstr(text, "[GRET 200B] P+1") != NULL, "the answer is traced");
    CHECK(strstr(text, "[GXFREA] 6 bytes at 001000: 48 45 4C 4C 4F 21\n") != NULL,
          "XFREA prints the D bytes at A when it has been answered");

    /* Another XMSG function prints no bytes. */
    setup();
    capture_begin();
    give_mon200(4);
    capture_end(text, sizeof text);
    CHECK(strstr(text, "[GXF") == NULL, "function 4 prints no buffer");

    /* BUGS G1: the answer belongs to the program that gave the MON. Two programs run the same
     * code (a shared segment): same P, another PCR and B. Program 1 gives MON 0, program 2 runs at
     * the address after it - that is not program 1's answer and prints nothing. */
    setup();
    /* The calls above that were never answered still wait (a program of PCR 0 and B 0); the
     * counts below are relative to them. */
    int before = g_guest_mon_pending;
    mms_write_physical_memory((int)CODE_WORD + 1, 0170400u, true); /* SAA 0 after the MON */
    mms_write_physical_memory((int)CODE_WORD + 2, 0170400u, true);
    give_mon_as(0153000u, 0x0400u, 0100u, 1u); /* program 1: MON 0, PCR 1 (page table 1), B 100B */
    run_level1_at(CODE_WORD + 1u, 0x0800u, 0200u, 2u, text, sizeof text); /* program 2 */
    CHECK(strstr(text, "[GRET") == NULL, "another program at the same address is not the answer");
    CHECK(g_guest_mon_pending == before + 1, "program 1's call is still waited for");
    run_level1_at(CODE_WORD + 1u, 0x0400u, 0100u, 5u, text, sizeof text); /* program 1 */
    CHECK(strstr(text, "[GRET 0B] P+1 A=000005") != NULL, "program 1's own answer is traced");
    CHECK(g_guest_mon_pending == before, "nothing waited for after it");

    /* A second program's MON while the first one waits: both answers are kept and traced. */
    setup();
    before = g_guest_mon_pending;
    mms_write_physical_memory((int)CODE_WORD + 1, 0170400u, true);
    give_mon_as(0153033u, 0x0400u, 0100u, 1u); /* program 1: MON 33B */
    give_mon_as(0153017u, 0x0800u, 0200u, 2u); /* program 2: MON 17B, same code */
    CHECK(g_guest_mon_pending == before + 2, "two calls waited for");
    run_level1_at(CODE_WORD + 1u, 0x0800u, 0200u, 7u, text, sizeof text);
    CHECK(strstr(text, "[GRET 17B] P+1 A=000007") != NULL, "program 2's answer under its own MON");
    run_level1_at(CODE_WORD + 1u, 0x0400u, 0100u, 0177777u, text, sizeof text);
    CHECK(strstr(text, "[GRET 33B] P+1 A=177777") != NULL, "program 1's answer is not lost");
    CHECK(g_guest_mon_pending == before, "both answered");

    /* BUGS G2: MON 33B (AltPageTable) and 34B (NormalPageTable) change the page-table fields of the
     * program's PCR on level 1 (APT bits 7-8, PT bits 9-10; 16-page-table mode: APT bits 7-10, PT bits
     * 11-14, cpu_mms.c pcr_page_table). The program runs again at the address after the MON with the new
     * PCR: that is still its answer and is traced (lane 2 boot 339: 7055 MON 33B, no answer traced). */
    setup();
    before = g_guest_mon_pending;
    mms_write_physical_memory((int)CODE_WORD + 1, 0170400u, true);
    give_mon_as(0153033u, 0x0400u, 0100u, 1u);                           /* MON 33B, PCR 0x0400 */
    run_level1_at(CODE_WORD + 1u, 0x0500u, 0100u, 3u, text, sizeof text); /* APT field now 2 */
    CHECK(strstr(text, "[GRET 33B] P+1 A=000003") != NULL, "the answer of a MON that changed the APT field is traced");
    CHECK(g_guest_mon_pending == before, "nothing waited for after the 33B answer");
    setup();
    before = g_guest_mon_pending;
    mms_write_physical_memory((int)CODE_WORD + 1, 0170400u, true);
    give_mon_as(0153034u, 0x4904u, 0100u, 1u);                            /* MON 34B, 16-page-table mode */
    run_level1_at(CODE_WORD + 1u, 0x4884u, 0100u, 4u, text, sizeof text); /* PT and APT fields changed */
    CHECK(strstr(text, "[GRET 34B] P+1 A=000004") != NULL, "the answer of a MON that changed the PT field is traced");
    CHECK(g_guest_mon_pending == before, "nothing waited for after the 34B answer");

    mms_destroy_paging_tables();
    printf("guest MON trace: %d passed, %d failed\n", s_passed, s_failed);
    return s_failed == 0 ? 0 : 1;
}
