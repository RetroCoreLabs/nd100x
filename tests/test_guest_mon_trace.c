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

/* cpu_instr.c: the call the level-1 program gave last and the address after it. */
extern uint16_t g_guest_mon_return;
extern int g_guest_mon_number;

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
    CHECK(g_guest_mon_number == 0200, "the answer to MON 200B is waited for");

    /* SINTRAN has answered: level 1 runs at the address after the MON. One SAA 0 there. */
    mms_write_physical_memory((int)g_guest_mon_return, 0170400u, true);
    g_reg->reg_STS = (uint16_t)(1u << 8);
    gPC = g_guest_mon_return;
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

    mms_destroy_paging_tables();
    printf("guest MON trace: %d passed, %d failed\n", s_passed, s_failed);
    return s_failed == 0 ? 0 : 1;
}
