/*
 * test_ndmon_shell.c - MON in shell mode goes to ndmonlib; in normal execution it traps to level 14.
 *
 * nd100x - ND100 Virtual Machine
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (c) 2026 Ronny Hansen
 *
 * Small ND-100 programs run on the real CPU loop (cpu_run, the real instruction table, paging
 * off) with the shell-mode binding of src/frontend/nd100x/nd100x_ndmon.c. Each program does its
 * MON and then two jumps:
 *
 *     MON n
 *     JMP *+2    reached at P+1: the error return, "N"
 *     JMP *+3    reached at P+2: the skip return,  "S"
 *     MON 0      (N)  ends the run
 *     0
 *     MON 0      (S)  ends the run
 *
 * MON 0 has no ND-100 calling form in ndmonlib yet (its handler has no work part), so it stops the
 * run by name; where it stopped (P) says which way the call returned.
 *
 * The expected answers are what SINTRAN III VSX/500 L gave the same ND-100 calls (lane 2, nd100x
 * with SINTRAN):
 *   2B   nd-lang tests/moncall/golden/nd100/M2.out, cases 01-07;
 *   22B, 162B  nd-lang docs/measurements/moncalls-nd100-first-2026-11-30.md, probe MONP1 tests
 *        4 to 9.
 */

#include <stdio.h>
#include <string.h>

#include "cpu_types.h"
#include "nd100x_ndmon.h"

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

#define TEST_LOCAL_WORDS 0x00040000u /* 256 KW installed */

/* Instruction words (ND-100 Reference Manual ND-06.014): MON n = 153000B + n, JMP P-relative =
 * 124000B + displacement, SAA = 170400B + n, SAT = 171000B + n. */
#define OP_MON(n) ((uint16_t)(0153000u | ((n) & 0377u)))
#define OP_JMP_REL(d) ((uint16_t)(0124000u | ((d) & 0377u)))
#define OP_SAA(n) ((uint16_t)(0170400u | ((n) & 0377u)))
#define OP_SAT(n) ((uint16_t)(0171000u | ((n) & 0377u)))

#define PROG 0100u /* where each program starts */

static struct CpuRegs s_test_regs;

/* ---- what the program prints on its terminal ------------------------------------------ */
static char s_out[256];
static size_t s_out_len;
static void capture_char(void *ctx, int ch)
{
    (void)ctx;
    if (s_out_len + 1 < sizeof s_out)
    {
        s_out[s_out_len++] = (char)ch;
        s_out[s_out_len] = '\0';
    }
}

static void fixture(void)
{
    memset(&s_test_regs, 0, sizeof(s_test_regs));
    g_reg = &s_test_regs;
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

static void put(uint16_t addr, uint16_t w)
{
    mms_write_physical_memory(addr, w, true);
}

/* Two bytes a word, left byte first (MAC text). */
static void put_text(uint16_t at, const char *s)
{
    size_t n = strlen(s);
    for (size_t i = 0; i < n; i += 2)
    {
        uint16_t hi = (uint8_t)s[i];
        uint16_t lo = (i + 1 < n) ? (uint8_t)s[i + 1] : 0u;
        put((uint16_t)(at + i / 2), (uint16_t)((hi << 8) | lo));
    }
}

/* The call at PROG + k, then the N/S tail. Returns the address of the MON. */
static uint16_t put_call_tail(uint16_t at, uint16_t mon)
{
    put(at, OP_MON(mon));
    put((uint16_t)(at + 1), OP_JMP_REL(2)); /* -> at + 3 */
    put((uint16_t)(at + 2), OP_JMP_REL(3)); /* -> at + 5 */
    put((uint16_t)(at + 3), OP_MON(0));     /* N: stops, P = at + 4 */
    put((uint16_t)(at + 4), 0);
    put((uint16_t)(at + 5), OP_MON(0)); /* S: stops, P = at + 6 */
    return at;
}

/* Runs from PROG until the run stops (MON 0) or 200 instructions. 'N', 'S' or '?' */
static char run_program(void)
{
    s_out_len = 0;
    s_out[0] = '\0';
    gPC = PROG;
    cpu_set_run_mode(CPU_RUNNING);
    for (int i = 0; i < 200 && cpu_get_run_mode() != CPU_SHUTDOWN; i++)
    {
        (void)cpu_run(1);
    }
    return '?';
}

static char returned_where(uint16_t mon_at)
{
    if (cpu_get_run_mode() != CPU_SHUTDOWN)
    {
        return '?';
    }
    if (gPC == (uint16_t)(mon_at + 4))
    {
        return 'N';
    }
    if (gPC == (uint16_t)(mon_at + 6))
    {
        return 'S';
    }
    return '?';
}

/* One 2B case of M2: T and A set by SAT/SAA where they fit in 8 bits, else directly. */
static void case_2b(const char *name, uint16_t t, uint16_t a, char want_ret, uint16_t want_a,
                    const char *want_out)
{
    uint16_t mon_at;
    gA = a;
    gT = t;
    if (t <= 0377u && a <= 0377u)
    {
        put(PROG, OP_SAT(t)); /* real instructions load T and A */
        put(PROG + 1, OP_SAA(a));
        gA = 0;
        gT = 0;
        mon_at = put_call_tail(PROG + 2, 2);
    }
    else
    {
        mon_at = put_call_tail(PROG, 2);
    }
    (void)run_program();
    char got = returned_where(mon_at);
    printf("  2B %s: %c A=%06o T=%06o out=\"%s\"\n", name, got, gA, gT, s_out);
    CHECK(got == want_ret, "2B: return direction as SINTRAN III (M2)");
    CHECK(gA == want_a, "2B: A as SINTRAN III (M2)");
    CHECK(gT == t, "2B: T unchanged (M2)");
    CHECK(strcmp(s_out, want_out) == 0, "2B: terminal output as SINTRAN III (M2)");
}

static void test_2b(void)
{
    printf("2B OutByte in shell mode (nd-lang tests/moncall/golden/nd100/M2.out)\n");
    case_2b("01 own terminal 'A'", 1, 0101, 'S', 0101, "A");
    case_2b("02 no device 777B", 0777, 0102, 'N', 0123, "");
    case_2b("03 scratch file 100B", 0100, 0103, 'N', 0123, "");
    case_2b("04 file 101B not open", 0101, 0104, 'N', 0123, "");
    case_2b("05 device 0", 0, 0105, 'S', 0105, "");
    case_2b("06 device 177777B", 0177777, 0106, 'N', 0123, "");
    case_2b("07 A=1102B, the right byte", 1, 01102, 'S', 01102, "B");
}

static void test_22b(void)
{
    printf("22B OutUpTo8Bytes in shell mode (MONP1 tests 4, 5, 9)\n");

    uint16_t mon_at = put_call_tail(PROG, 022);
    gT = 1;
    gA = 040502; /* AB */
    gD = 041504; /* CD */
    gL = 042506; /* EF */
    gX = 043510; /* GH */
    (void)run_program();
    char got = returned_where(mon_at);
    printf("  22B test 4: %c A=%06o D=%06o T=%06o X=%06o out=\"%s\"\n", got, gA, gD, gT, gX, s_out);
    CHECK(got == 'S', "22B ABCDEFGH: skip return (MONP1 4S)");
    CHECK(strcmp(s_out, "ABCDEFGH") == 0, "22B prints ABCDEFGH (MONP1 test 4)");
    CHECK(gA == 040502 && gD == 041504 && gT == 1 && gX == 043510,
          "22B: A D T X unchanged (MONP1 4S 040502 041504 000001 043510)");

    mon_at = put_call_tail(PROG, 022);
    gT = 0777;
    (void)run_program();
    got = returned_where(mon_at);
    printf("  22B test 5: %c A=%06o out=\"%s\"\n", got, gA, s_out);
    CHECK(got == 'N', "22B to 777B: no skip (MONP1 5N)");
    CHECK(gA == 0240, "22B to 777B: 240B in A, ILLEGAL DEVICE TYPE (MONP1 5N 000240)");
    CHECK(s_out_len == 0, "22B to 777B prints nothing (MONP1 test 5)");

    mon_at = put_call_tail(PROG, 022);
    gT = 1;
    gA = 054131; /* XY */
    gD = 000132; /* 0, Z */
    gL = 053526; /* WV */
    gX = 052524; /* UT */
    (void)run_program();
    got = returned_where(mon_at);
    printf("  22B test 9: %c A=%06o D=%06o X=%06o out=\"%s\"\n", got, gA, gD, gX, s_out);
    CHECK(got == 'S', "22B XY,0,...: skip return (MONP1 9S)");
    CHECK(strcmp(s_out, "XY") == 0, "22B stops at the 0 byte: prints XY (MONP1 test 9)");
    CHECK(gA == 054131 && gD == 000132 && gT == 1 && gX == 052524,
          "22B: A D T X unchanged (MONP1 9S 054131 000132 000001 052524)");
}

static void test_162b(void)
{
    printf("162B OutString in shell mode (MONP1 test 6)\n");
    /* A -> list {address of device, address of text, address of count} */
    put(0200, 0210);
    put(0201, 0220);
    put(0202, 0211);
    put(0210, 1);
    put(0211, 5);
    put_text(0220, "KLMNOPQ");
    uint16_t mon_at = put_call_tail(PROG, 0162);
    gA = 0200;
    gD = 041504;
    gT = 1;
    gX = 043510;
    (void)run_program();
    char got = returned_where(mon_at);
    printf("  162B test 6: %c A=%06o D=%06o T=%06o X=%06o out=\"%s\"\n", got, gA, gD, gT, gX, s_out);
    CHECK(got == 'N', "162B: no skip return (MONP1 6N)");
    CHECK(gA == 0, "162B: status 0 in A (MONP1 6N 000000)");
    CHECK(gD == 041504 && gT == 1 && gX == 043510, "162B: D T X unchanged (MONP1 6N)");
    CHECK(strcmp(s_out, "KLMNO") == 0, "162B prints the 5 bytes counted: KLMNO (MONP1 test 6)");

    /* tests 7 and 8: DEVNO 777B and 100B (the scratch file) - nothing printed, no skip, 140002B */
    static const uint16_t devs[2] = {0777, 0100};
    for (int k = 0; k < 2; k++)
    {
        put(0210, devs[k]);
        mon_at = put_call_tail(PROG, 0162);
        gA = 0200;
        (void)run_program();
        got = returned_where(mon_at);
        printf("  162B test %d: %c A=%06o out=\"%s\"\n", 7 + k, got, gA, s_out);
        CHECK(got == 'N', "162B to a device it cannot write: no skip (MONP1 7N, 8N)");
        CHECK(gA == 0140002, "162B to a device it cannot write: 140002B in A (MONP1 7N, 8N)");
        CHECK(s_out_len == 0, "162B to a device it cannot write: nothing printed (MONP1 7, 8)");
    }
}

static void test_no_form_stops(void)
{
    printf("A call with no ND-100 calling form stops the run by name\n");
    put(PROG, OP_MON(0377));
    put(PROG + 1, OP_MON(0));
    gA = 012345;
    (void)run_program();
    CHECK(cpu_get_run_mode() == CPU_SHUTDOWN && gPC == PROG + 1,
          "MON 377B: the run stops at the call, the next instruction is not run");
    CHECK(gA == 012345, "MON 377B: A as it was");
}

/* Normal execution: no handler set, MON traps to level 14 exactly as before shell mode existed. */
static void test_normal_mode_traps_to_level_14(void)
{
    printf("Normal execution: MON goes to level 14 (SINTRAN), never to ndmonlib\n");
    nd100x_ndmon_disable();
    memset(&s_test_regs, 0, sizeof(s_test_regs));
    s_out_len = 0;
    s_out[0] = '\0';
    gT = 1;
    gA = 0101;
    gPC = PROG + 1; /* P already past the MON, as the CPU loop leaves it */
    g_instr_funcs[OP_MON(2)](OP_MON(2));
    CHECK(g_reg->reg[14][_T] == 2, "MON 2: the call number is in T of level 14");
    CHECK((gIID & (1u << 1)) != 0, "MON 2: internal interrupt 14, monitor call, is requested");
    CHECK(gA == 0101 && gT == 1 && gPC == PROG + 1, "MON 2: A, T and P of the caller unchanged");
    CHECK(s_out_len == 0, "MON 2: nothing printed - ndmonlib was not called");
}

int main(void)
{
    printf("=== MON through ndmonlib in shell mode ===\n");
    fixture();

    if (!nd100x_ndmon_available())
    {
        printf("FAIL: this build has no ndmonlib (external/ndmonlib not checked out)\n");
        return 1;
    }

    test_normal_mode_traps_to_level_14();

    nd100x_ndmon_enable(capture_char, NULL, NULL, NULL);
    test_2b();
    test_22b();
    test_162b();
    test_no_form_stops();

    /* Back to normal: the handler is gone again. */
    test_normal_mode_traps_to_level_14();

    printf("\n%d passed, %d failed\n", s_passed, s_failed);
    return (s_failed == 0) ? 0 : 1;
}
