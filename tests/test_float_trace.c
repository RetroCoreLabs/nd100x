/*
 * test_float_trace.c - the float instruction log ([runtime] trace_float).
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * cpu_trace_float_set() makes the CPU write one line for every float
 * instruction it finishes: the operands going in, the result coming out and
 * the status bits. These checks run a short program through the real
 * cpu_run() and read the log file back:
 *   - each of LDF, FAD, DNZ, NLZ and STF gives one line, in execution order;
 *   - the line holds the address, the instruction word, the effective
 *     address, the memory words, T A D before and after;
 *   - an instruction that is not a float instruction gives no line;
 *   - after cpu_trace_float_close() nothing more is written.
 *
 * The program, at physical word 0 with paging off on level 0, 48-bit floats
 * (T = sign and exponent biased by 040000, A and D = the 32-bit mantissa;
 * ND-06.014 section 3.1.2.5):
 *   0: LDF *+10    load 1.0 from word 10          -> 040001 100000 000000
 *   1: FAD *+12    add 2.0 from word 13           -> 040002 140000 000000 (3.0)
 *   2: DNZ -16     to a whole number              -> A = 3, T = D = 0
 *   3: NLZ +16     back to a float                -> 040002 140000 000000
 *   4: STF *+12    store at word 16
 *   5: SAA 1       (not a float instruction)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu_types.h"

// clang-format off
#define OP_LDF_P10   0034010   /* LDF, P-relative displacement +010 */
#define OP_FAD_P12   0100012   /* FAD, P-relative displacement +012 */
#define OP_DNZ_M16   0152360   /* DNZ, scale -16 */
#define OP_NLZ_P16   0151420   /* NLZ, scale +16 */
#define OP_STF_P12   0030012   /* STF, P-relative displacement +012 */
#define OP_SAA_1     0170401
// clang-format on

#define TEST_LOCAL_WORDS 0x10000
#define LOG_FILE "test_float_trace.log"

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

/* The same setup the CPU trace ring test uses: zeroed registers, local memory,
 * MMS-1 paging tables and the dispatch table. */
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
    g_current_fpp_type = FPP48;

    mms_write_physical_memory(0, OP_LDF_P10, true);
    mms_write_physical_memory(1, OP_FAD_P12, true);
    mms_write_physical_memory(2, OP_DNZ_M16, true);
    mms_write_physical_memory(3, OP_NLZ_P16, true);
    mms_write_physical_memory(4, OP_STF_P12, true);
    mms_write_physical_memory(5, OP_SAA_1, true);
    mms_write_physical_memory(6, OP_SAA_1, true);
    /* 1.0 at word 010, 2.0 at word 013, room for the result at word 016. */
    mms_write_physical_memory(010, 0040001, true);
    mms_write_physical_memory(011, 0100000, true);
    mms_write_physical_memory(012, 0000000, true);
    mms_write_physical_memory(013, 0040002, true);
    mms_write_physical_memory(014, 0100000, true);
    mms_write_physical_memory(015, 0000000, true);
    gPC = 0;
    cpu_set_run_mode(CPU_RUNNING);
}

/* The part of a log line after the instruction count, which depends on how
 * many instructions ran before: from " pil=" to the end, without the newline. */
static const char *after_count(char *line)
{
    char *nl = strchr(line, '\n');
    if (nl != NULL)
    {
        *nl = '\0';
    }
    char *p = strstr(line, " pil=");
    return p != NULL ? p : "";
}

int main(void)
{
    printf("Float instruction log tests\n");
    printf("===========================\n\n");

    fixture();
    remove(LOG_FILE);

    CHECK(cpu_trace_float_set(LOG_FILE) == 0, "the log file opens");
    cpu_run(6); /* the five float instructions and one SAA */
    cpu_trace_float_close();

    static const char *want[5] = {
        " pil=0 pcr=000000 p=000000 op=034010 LDF ea=000010 apt=0 mem=040001 100000 000000 "
        "in=000000 000000 000000 out=040001 100000 000000 sts=000,000",
        " pil=0 pcr=000000 p=000001 op=100012 FAD ea=000013 apt=0 mem=040002 100000 000000 "
        "in=040001 100000 000000 out=040002 140000 000000 sts=000,000",
        " pil=0 pcr=000000 p=000002 op=152360 DNZ sc=-16 in=040002 140000 000000 "
        "out=000000 000003 000000 sts=000,000",
        " pil=0 pcr=000000 p=000003 op=151420 NLZ sc=16 in=000000 000003 000000 "
        "out=040002 140000 000000 sts=000,000",
        " pil=0 pcr=000000 p=000004 op=030012 STF ea=000016 apt=0 mem=040002 140000 000000 "
        "in=040002 140000 000000 out=040002 140000 000000 sts=000,000",
    };

    FILE *f = fopen(LOG_FILE, "r");
    CHECK(f != NULL, "the log file exists");
    int lines = 0;
    if (f != NULL)
    {
        char line[512];
        while (fgets(line, sizeof line, f) != NULL)
        {
            bool starts = strncmp(line, "FLT n=", 6) == 0;
            const char *rest = after_count(line);
            if (lines < 5)
            {
                bool same = starts && strcmp(rest, want[lines]) == 0;
                if (!same)
                {
                    printf("    line %d is:       %s\n    expected: FLT n=..%s\n", lines + 1, line,
                           want[lines]);
                }
                CHECK(same, "the line holds the operands and the result of the instruction");
            }
            lines++;
        }
        fclose(f);
    }
    CHECK(lines == 5, "five float instructions, five lines; SAA gives none");
    CHECK(mms_read_physical_memory(016, true) == 0040002 &&
              mms_read_physical_memory(017, true) == 0140000 &&
              mms_read_physical_memory(020, true) == 0,
          "the program itself ran unchanged: 3.0 stored at word 016");

    /* ---- log off: the same program writes nothing ---- */
    remove(LOG_FILE);
    gPC = 0;
    cpu_run(6);
    f = fopen(LOG_FILE, "r");
    CHECK(f == NULL, "no log file while the log is off");
    if (f != NULL)
    {
        fclose(f);
    }
    remove(LOG_FILE);

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    return s_failed == 0 ? 0 : 1;
}
