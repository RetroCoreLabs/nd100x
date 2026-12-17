/*
 * test_guest_mon_dump.c - ND100X_GUEST_MON_DUMP and ND100X_GUEST_MON_DUMP_NTH.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * ND100X_GUEST_MON_DUMP=<call>[@<P>]:<file> writes the program's memory at a MON call. It used to
 * fire only at the first matching call; ND100X_GUEST_MON_DUMP_NTH=<n> picks the n-th one (needed
 * to see a program's memory at its LAST 322B, nd-lang core round 38). These checks run the real
 * cpu_run() with a MON handler set (as --shell does) and read the dump back:
 *   - no NTH: the dump is taken at the first MON 5 (word 20 = 1);
 *   - NTH=2: at the second (word 20 = 2);
 *   - NTH=3 with @P of the third MON: at the third (word 20 = 3);
 *   - NTH larger than the number of calls: no file;
 *   - NTH that is not a count from 1 up: no file.
 *
 * The program, at physical word 0 with paging off on level 0:
 *   0: SAA 1    1: STA 20    2: MON 5
 *   3: SAA 2    4: STA 20    5: MON 5
 *   6: SAA 3    7: STA 20   10: MON 5
 *  11: JMP *    (stays here)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "cpu_types.h"

#ifdef _WIN32
/* MinGW has no setenv/unsetenv; _putenv_s with an empty value removes the variable. */
static int setenv(const char *name, const char *value, int overwrite)
{
    (void)overwrite;
    return _putenv_s(name, value);
}
static int unsetenv(const char *name)
{
    return _putenv_s(name, "");
}
#endif

// clang-format off
#define OP_SAA(n)  (0170400 | (n))
#define OP_STA(d)  (0004000 | (d))   /* STA, P-relative displacement d */
#define OP_MON_5   0153005
#define OP_JMP_0   0124000           /* JMP *, P-relative displacement 0 */
// clang-format on

#define TEST_LOCAL_WORDS 0x10000
#define DUMP_FILE "test_guest_mon_dump.bin"

static int s_failed = 0;
static int s_checks = 0;
static int s_mon_calls = 0;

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

/* The MON handler: counts the calls and does nothing else, so the program goes on. */
static void mon_handler(uint16_t number)
{
    (void)number;
    s_mon_calls++;
}

static void load_program(void)
{
    static const uint16_t prog[] = {
        OP_SAA(1), OP_STA(017), OP_MON_5, /* STA at 1: 1 + 17B = 20B */
        OP_SAA(2), OP_STA(014), OP_MON_5, /* STA at 4: 4 + 14B = 20B */
        OP_SAA(3), OP_STA(011), OP_MON_5, /* STA at 7: 7 + 11B = 20B */
        OP_JMP_0,
    };
    for (unsigned i = 0; i < sizeof prog / sizeof prog[0]; i++)
    {
        mms_write_physical_memory(i, prog[i], true);
    }
    mms_write_physical_memory(020, 0, true);
    gPC = 0;
    gA = 0;
    s_mon_calls = 0;
    cpu_set_run_mode(CPU_RUNNING);
}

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
    cpu_set_mon_handler(mon_handler);
}

/* Runs the program with the given settings (NULL: unset) and returns word 20B of the dump's
 * first half (the program's fetch space), or -1 when no dump file was written. */
static int run_with(const char *dump, const char *nth)
{
    remove(DUMP_FILE);
    if (dump)
        setenv("ND100X_GUEST_MON_DUMP", dump, 1);
    else
        unsetenv("ND100X_GUEST_MON_DUMP");
    if (nth)
        setenv("ND100X_GUEST_MON_DUMP_NTH", nth, 1);
    else
        unsetenv("ND100X_GUEST_MON_DUMP_NTH");
    cpu_guest_dump_from_env();
    load_program();
    cpu_run(12);

    FILE *f = fopen(DUMP_FILE, "rb");
    if (!f)
        return -1;
    unsigned char w[2];
    int v = -2;
    if (fseek(f, 020L * 2, SEEK_SET) == 0 && fread(w, 1, 2, f) == 2)
        v = (w[0] << 8) | w[1];
    long size = (fseek(f, 0, SEEK_END) == 0) ? ftell(f) : -1;
    fclose(f);
    remove(DUMP_FILE);
    if (size != 2L * 2 * 0x10000)
        return -3;
    return v;
}

int main(void)
{
    printf("Guest MON dump tests\n");
    printf("====================\n\n");

    fixture();

    int v = run_with("5:" DUMP_FILE, NULL);
    CHECK(s_mon_calls == 3, "the program gives MON 5 three times");
    CHECK(v == 1, "no NTH: the dump is taken at the first MON 5");

    v = run_with("5:" DUMP_FILE, "2");
    CHECK(v == 2, "NTH=2: the dump is taken at the second MON 5");

    v = run_with("5@11:" DUMP_FILE, "1");
    CHECK(v == 3, "@P of the third MON (P after it = 11B), NTH=1: the third");

    v = run_with("5:" DUMP_FILE, "3");
    CHECK(v == 3, "NTH=3: the dump is taken at the third MON 5");

    v = run_with("5:" DUMP_FILE, "4");
    CHECK(v == -1, "NTH=4 with three calls: no dump");

    v = run_with("5:" DUMP_FILE, "0");
    CHECK(v == -1, "NTH=0 is not a count: no dump");

    v = run_with("5:" DUMP_FILE, "2x");
    CHECK(v == -1, "NTH=2x is not a count: no dump");

    unsetenv("ND100X_GUEST_MON_DUMP");
    unsetenv("ND100X_GUEST_MON_DUMP_NTH");
    cpu_guest_dump_from_env();

    printf("\n%d checks, %d failed\n", s_checks, s_failed);
    return s_failed == 0 ? 0 : 1;
}
